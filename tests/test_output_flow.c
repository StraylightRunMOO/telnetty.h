/* One-owner flow policy, FIFO reference, and allocator fault injection. */
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
static size_t allocations, fail_at;
static void* alloc(size_t n) { return ++allocations == fail_at ? NULL : malloc(n); }
static void* resize(void* p,size_t n) { return ++allocations == fail_at ? NULL : realloc(p,n); }
#define TELNETTY_MALLOC alloc
#define TELNETTY_REALLOC resize
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_MUD_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#define TELNETTY_DEBUG_OUT_HOOK
#include "telnetty_mud.h"
#include "telnetty_compression.h"

static void check(bool ok,const char* msg) {
    if (!ok) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); }
}
typedef struct { unsigned events, high, low, ready, failed; } notice_t;
static void notice(telnetty_context_t* ctx,unsigned events,void* ud) {
    notice_t* n=(notice_t*)ud;
    n->events |= events;
    if (events&TELNETTY_OUTPUT_HIGH) {
        ++n->high; check(telnetty_output_application_credit(ctx)==0,"high closes gate");
    }
    if (events&TELNETTY_OUTPUT_LOW) ++n->low;
    if (events&TELNETTY_OUTPUT_WRITABLE) {
        ++n->ready; check(telnetty_output_application_credit(ctx)>0,"ready has credit");
    }
    if (events&TELNETTY_OUTPUT_FAILED) {
        ++n->failed; check(telnetty_output_failed(ctx),"failure retires");
    }
}
static void take(telnetty_context_t* ctx,size_t count) {
    while(count) {
        telnetty_output_view_t v;
        check(telnetty_output_acquire(ctx,&v)==1,"acquire");
        size_t n=count<v.length?count:v.length;
        check(telnetty_output_consume(ctx,&v,n)==0,"consume");
        count-=n;
    }
}
static void deterministic(void) {
    uint8_t a[32],b[32],sb[64],data[32];
    memset(data,'x',sizeof(data));
    notice_t n={0,0,0,0,0};
    telnetty_context_t* c=telnetty_create_fixed(NULL,NULL,a,b,sizeof(a),sb,sizeof(sb));
    check(c!=NULL,"fixed");
    check(telnetty_output_flow_configure(c,33,20,8,notice,&n)==-1,"bad reserve");
    check(telnetty_output_flow_configure(c,8,25,8,notice,&n)==-1,"bad high");
    check(telnetty_output_flow_configure(c,8,20,20,notice,&n)==-1,"bad low");
    check(telnetty_output_flow_configure(c,8,20,8,notice,&n)==0,"configure");
    check(telnetty_output_flow_configure(c,8,20,8,notice,&n)==-1,"configure once");
    check(telnetty_output_arm(c,20)==1 && telnetty_output_arm(c,25)==-1,"arm immediate/impossible");
    check(telnetty_send(c,data,19)==19,"below high");
    telnetty_output_result_t r=telnetty_output_send(c,data,10);
    check(r.status==TELNETTY_OUTPUT_WOULD_BLOCK && r.needed==10,"exact waiter below high");
    check(telnetty_output_arm(c,r.needed)==0,"arm below high");
    check(telnetty_output_arm(c,1)==-1,"single waiter");
    take(c,5);
    check(n.ready==1 && !n.high && !n.low,"exact credit edge without watermark");
    check(telnetty_output_send(c,data,10).status==TELNETTY_OUTPUT_OK,"fill");
    check(n.high==1 && telnetty_output_pending(c)==24,"high crossed atomically");
    check(telnetty_output_arm(c,22)==0,"arm bigger than low edge");
    check(telnetty_send(c,data,1)==-1,"legacy app gate");
    check(telnetty_gmcp_send(c,"Core","Hello",NULL)==-1,"GMCP app gate");
    check(telnetty_output_send_sb(c,24,data,1,TELNETTY_OUTPUT_APPLICATION).status==
        TELNETTY_OUTPUT_WOULD_BLOCK,"application SB gate");
    check(telnetty_send_subnegotiation(c,24,data,1)==0,"protocol SB reserve");
    check(telnetty_send_command(c,TELNETTY_NOP)==0,"protocol command reserve");
    check(telnetty_output_pending(c)==32 && !telnetty_output_credit(c),"full not overshoot");
    check(telnetty_send_option(c,TELNETTY_WILL,1)==-1,"exhausted reserve");
    check(c->options[1] && c->options[1]->us==TELNETTY_Q_NO,"failed offer not committed");
    take(c,23); check(n.ready==1 && n.low==0,"still high");
    take(c,1); check(n.low==1 && n.ready==1,"low but frame cannot fit");
    take(c,6); check(n.ready==2,"exact wake after low");
    take(c,2); check(n.ready==2,"no duplicate wake");
    memset(data,TELNETTY_IAC,sizeof(data));
    r=telnetty_output_send(c,data,13);
    check(r.status==TELNETTY_OUTPUT_TOO_LARGE && telnetty_output_pending(c)==0,"escaped too large");
    r=telnetty_output_send_sb(c,24,data,9,TELNETTY_OUTPUT_APPLICATION);
    check(r.status==TELNETTY_OUTPUT_OK && r.wire_bytes==23,"escaped SB exact");
    check(telnetty_output_arm(c,1)==0,"park");
    telnetty_output_cancel_wait(c);
    take(c,23); check(n.ready==2,"cancel prevents wake");
    telnetty_destroy(c);
}
/* A parser-generated refusal must fit while a writer holds an immutable
 * view at the application limit. Control stays behind the old batch. */
static void held_writer(void) {
    uint8_t a[32],b[32],sb[32],data[24];
    memset(data,'q',sizeof(data));
    notice_t n={0,0,0,0,0};
    telnetty_context_t* c=telnetty_create_fixed(NULL,NULL,a,b,32,sb,32);
    check(c && telnetty_output_flow_configure(c,8,20,8,notice,&n)==0,"held init");
    check(telnetty_send(c,data,sizeof(data))==(int)sizeof(data),"held fill");
    telnetty_output_view_t v;
    check(telnetty_output_acquire(c,&v)==1 && v.length==sizeof(data),"held lease");
    const uint8_t offer[]={255,TELNETTY_WILL,200};
    const uint8_t reply[]={255,TELNETTY_DONT,200};
    check(telnetty_process(c,offer,sizeof(offer))==(int)sizeof(offer),"held parser reply");
    check(v.length==sizeof(data) && memcmp(v.data,data,sizeof(data))==0,"held immutable");
    check(telnetty_output_pending(c)==27 && telnetty_output_credit(c)==5,"held reserve");
    check(telnetty_output_consume(c,&v,sizeof(data))==0,"held consume");
    check(telnetty_output_acquire(c,&v)==1 && v.length==sizeof(reply) &&
        memcmp(v.data,reply,sizeof(reply))==0,"held reply FIFO");
    check(telnetty_output_consume(c,&v,sizeof(reply))==0,"held consume reply");
    telnetty_destroy(c);
}
static uint32_t seed=UINT32_C(123456789);
static uint32_t random32(void) { seed^=seed<<13; seed^=seed>>17; seed^=seed<<5; return seed; }
static void model(void) {
    enum { CAP=128, APP=96, HIGH=80, LOW=24, STEPS=200000 };
    uint8_t a[CAP],b[CAP],sb[64],fifo[CAP],data[120],frame[245];
    notice_t n={0,0,0,0,0};
    telnetty_context_t* c=telnetty_create_fixed(NULL,NULL,a,b,CAP,sb,sizeof(sb));
    check(c && telnetty_output_flow_configure(c,CAP-APP,HIGH,LOW,notice,&n)==0,"model init");
    size_t len=0, armed=0;
    bool paused=false; unsigned high=0,low=0,ready=0;
    size_t no_alloc=allocations;
    for(unsigned i=0;i<STEPS;++i) {
        uint32_t op=random32()%7u;
        if (op<4u) {
            bool control=op==0u, is_sb=op<2u;
            size_t bytes=1+random32()%sizeof(data), wire=0;
            if (is_sb) { frame[wire++]=255; frame[wire++]=250; frame[wire++]=24; }
            for(size_t j=0;j<bytes;++j) {
                data[j]=(uint8_t)(random32()%5u==0u?255u:random32()%255u);
                frame[wire++]=data[j]; if(data[j]==255) frame[wire++]=255;
            }
            if (is_sb) { frame[wire++]=255; frame[wire++]=240; }
            size_t cap=control?CAP:APP;
            telnetty_output_status_t expected=wire>cap?TELNETTY_OUTPUT_TOO_LARGE:
                ((!control&&paused)||len>cap-wire?TELNETTY_OUTPUT_WOULD_BLOCK:TELNETTY_OUTPUT_OK);
            telnetty_output_result_t r=is_sb?
                telnetty_output_send_sb(c,24,data,bytes,control?TELNETTY_OUTPUT_PROTOCOL:TELNETTY_OUTPUT_APPLICATION):
                telnetty_output_send(c,data,bytes);
            check(r.status==expected,"model send status");
            if (expected==TELNETTY_OUTPUT_OK) {
                check(r.wire_bytes==wire,"model wire");
                memcpy(fifo+len,frame,wire); len+=wire;
            } else if (expected==TELNETTY_OUTPUT_WOULD_BLOCK)
                check(r.needed==wire,"model exact need");
        } else if(op==4u || op==5u) {
            telnetty_output_view_t v;
            int rc=telnetty_output_acquire(c,&v);
            check(rc==(len!=0?1:0),"model acquire");
            if(rc==1) {
                check(v.length<=len && memcmp(v.data,fifo,v.length)==0,"FIFO entire view");
                size_t count=random32()%(v.length+1u);
                check(telnetty_output_consume(c,&v,count)==0,"model consume");
                memmove(fifo,fifo+count,len-count); len-=count;
            }
        } else if (armed) {
            telnetty_output_cancel_wait(c); armed=0;
        } else {
            size_t want=1+random32()%APP;
            bool fits=!paused && len<=APP-want;
            check(telnetty_output_arm(c,want)==(fits?1:0),"model arm");
            if(!fits) armed=want;
        }
        if(!paused&&len>=HIGH) { paused=true; ++high; }
        else if(paused&&len<=LOW) { paused=false; ++low; }
        if(armed&&!paused&&len<=APP-armed) { armed=0; ++ready; }
        check(telnetty_output_pending(c)==len && telnetty_output_credit(c)==CAP-len,"model credits");
        check(telnetty_output_application_credit(c)==(!paused&&len<APP?APP-len:0),"model gate");
        check(n.high==high && n.low==low && n.ready==ready,"model events");
    }
    check(allocations==no_alloc,"allocation-free fixed hot path");
    telnetty_destroy(c);
}
static int expanding(telnetty_context_t* ctx,const uint8_t* data,size_t len) {
    if(telnetty_buffer_append(ctx->out_buffer,data,len)<0) return -1;
    return telnetty_buffer_append(ctx->out_buffer,data,len)<0?-1:(int)len;
}
static void faults(void) {
    uint8_t data[32]; memset(data,'z',sizeof(data));
    notice_t n={0,0,0,0,0};
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c && telnetty_output_enable(c,32,1)==0 &&
        telnetty_output_flow_configure(c,8,20,8,notice,&n)==0,"dynamic");
    fail_at=allocations+1;
    check(telnetty_output_send(c,data,10).status==TELNETTY_OUTPUT_NO_MEMORY,"OOM status");
    check(telnetty_output_pending(c)==0 && telnetty_output_credit(c)==32,"OOM atomic");
    fail_at=0;
    check(telnetty_output_send(c,data,12).status==TELNETTY_OUTPUT_OK,"retry OOM");
    check(telnetty_output_arm(c,20)==0,"wait before filter failure");
    telnetty_set_out_hook(c,expanding);
    check(telnetty_output_send(c,data,8).status==TELNETTY_OUTPUT_FATAL,"filter partial failure fatal");
    check(telnetty_output_pending(c)==20 && n.failed==1,"filter stops before reserve");
    check(telnetty_output_send(c,data,1).status==TELNETTY_OUTPUT_FATAL && n.failed==1,"no retry");
    telnetty_destroy(c);
}
#ifdef TELNETTY_HAVE_ZLIB
static void mccp(void) {
    notice_t n={0,0,0,0,0};
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c && telnetty_output_enable(c,128,1)==0 &&
        telnetty_output_flow_configure(c,64,48,16,notice,&n)==0 &&
        telnetty_enable_mccp2(c,6)==0,"MCCP flow init");
    const uint8_t accept[]={255,253,86};
    check(telnetty_process(c,accept,sizeof(accept))==(int)sizeof(accept) &&
        telnetty_is_mccp2_enabled(c),"MCCP start");
    const uint8_t text[]="hello hello hello hello";
    size_t before=telnetty_output_pending(c);
    telnetty_output_result_t r=telnetty_output_send(c,text,sizeof(text)-1u);
    check(r.status==TELNETTY_OUTPUT_OK && r.wire_bytes==telnetty_output_pending(c)-before,
        "MCCP actual wire credit");
    take(c,telnetty_output_pending(c));
    uint8_t noise[256];
    for(size_t i=0;i<sizeof(noise);++i) noise[i]=(uint8_t)(random32()&127u);
    r=telnetty_output_send(c,noise,sizeof(noise));
    check(r.status==TELNETTY_OUTPUT_TOO_LARGE && n.failed==0 &&
        telnetty_output_pending(c)<=64,"MCCP expansion cannot spend reserve");
    telnetty_destroy(c);
}
#endif
int main(void) {
    deterministic(); held_writer(); model(); faults();
#ifdef TELNETTY_HAVE_ZLIB
    mccp();
#endif
    puts("flow: reserve, exact waiter, 200000 FIFO model operations, allocation and filter failures OK");
    return 0;
}
