/* Deterministic virtual clocks, progress deadlines and reply attribution. */
#define TELNETTY_IMPLEMENTATION
#include "telnetty_core.h"
#include <stdio.h>
#include <stdlib.h>
static void check(bool ok,const char* msg) {
    if(!ok) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); }
}
typedef struct { unsigned stalled,rate,timeout,failed; size_t data; } obs_t;
static void event(telnetty_context_t* ctx,telnetty_event_type_t ev,
    const telnetty_event_data_union_t* d,void* ud) {
    (void)ctx;
    obs_t* o=(obs_t*)ud;
    if(ev==TELNETTY_EVENT_ERROR) {
        if(d->error.code==TELNETTY_ERR_OUTPUT_STALL) ++o->stalled;
        if(d->error.code==TELNETTY_ERR_RATE_LIMIT) ++o->rate;
        if(d->error.code==TELNETTY_ERR_TIMEOUT) ++o->timeout;
    } else if(ev==TELNETTY_EVENT_DATA) o->data+=d->data.length;
}
static void flow(telnetty_context_t* ctx,unsigned mask,void* ud) {
    obs_t* o=(obs_t*)ud;
    if(mask&TELNETTY_OUTPUT_FAILED) {
        check(telnetty_output_failed(ctx),"failed visible to callback");
        ++o->failed;
    }
}
static void deadline(telnetty_context_t* c,uint64_t want) {
    uint64_t got=0; check(telnetty_output_stall_deadline(c,&got)&&got==want,"deadline");
}
static void stalls(void) {
    obs_t o={0,0,0,0,0};
    uint8_t a[32],b[32],sb[32],data[24]; memset(data,'q',sizeof(data));
    telnetty_context_t* c=telnetty_create_fixed(event,&o,a,b,32,sb,32);
    check(c && telnetty_output_flow_configure(c,8,20,8,flow,&o)==0 &&
        telnetty_output_set_stall_timeout(c,100)==0,"stall config");
    uint64_t d;
    check(!telnetty_output_stall_deadline(c,&d),"idle no deadline");
    check(telnetty_send(c,data,20)==20,"queued before clock");
    check(!telnetty_output_stall_deadline(c,&d),"no clock no deadline");
    telnetty_tick(c,0); deadline(c,100);
    check(telnetty_output_arm(c,1)==0,"parked producer");
    telnetty_output_view_t v;
    check(telnetty_output_acquire(c,&v)==1,"writer lease");
    telnetty_tick(c,60);
    check(telnetty_output_consume(c,&v,0)==0,"zero ack");
    check(telnetty_send_command(c,TELNETTY_NOP)==0,"control appended");
    deadline(c,100);
    telnetty_tick(c,50); deadline(c,100); /* backward ignored */
    check(telnetty_output_consume(c,&v,1)==0,"positive ack");
    deadline(c,160);
    check(telnetty_output_consume(c,&v,1)==-1,"stale ack");
    telnetty_tick(c,159); check(!o.failed,"not expired");
    telnetty_tick(c,160); check(o.failed==1 && o.stalled==1,"expire");
    check(telnetty_output_acquire(c,&v)<0 && telnetty_send(c,data,1)<0,"retired output");
    check(!telnetty_output_stall_deadline(c,&d),"retired no deadline");
    telnetty_tick(c,900); check(o.failed==1 && o.stalled==1,"one-shot timeout");
    telnetty_destroy(c);
    c=telnetty_create(event,&o);
    check(c && telnetty_output_enable(c,32,32)==0 &&
        telnetty_output_set_stall_timeout(c,100)==0,"idle setup");
    telnetty_tick(c,1000); check(telnetty_send(c,data,1)==1,"new batch"); deadline(c,1100);
    check(telnetty_output_acquire(c,&v)==1 && telnetty_output_consume(c,&v,1)==0,"complete");
    check(!telnetty_output_stall_deadline(c,&d),"empty cancels");
    telnetty_tick(c,UINT64_MAX-10); check(telnetty_send(c,data,1)==1,"near max");
    deadline(c,UINT64_MAX);
    check(telnetty_output_set_stall_timeout(c,0)==0,"disable");
    telnetty_tick(c,UINT64_MAX); check(!telnetty_output_failed(c),"disabled doesn't expire");
    telnetty_destroy(c);
}
static telnetty_context_t* rx(obs_t* o,uint16_t credit,uint32_t bytes,uint32_t iacs) {
    telnetty_context_t* c=telnetty_create(event,o);
    check(c!=NULL,"create");
    telnetty_set_negotiation_timeout(c,100);
    check(telnetty_receive_credit_configure(c,credit)==0,"strict configure");
    telnetty_set_rate_limit(c,bytes,iacs);
    telnetty_tick(c,0);
    return c;
}
static int reply(telnetty_context_t* c,uint8_t cmd,uint8_t opt,size_t chunk) {
    const uint8_t frame[]={255,cmd,opt};
    for(size_t i=0;i<3;) {
        size_t n=chunk<3-i?chunk:3-i;
        int rc=telnetty_process(c,frame+i,n);
        if(rc<0) return rc;
        check(rc==(int)n,"reply accepted");
        i+=n;
    }
    return 3;
}
static void credits(size_t chunk) {
    obs_t o={0,0,0,0,0};
    telnetty_context_t* c=rx(&o,2,1,1);
    check(telnetty_send_option(c,TELNETTY_WILL,24)==0 &&
        telnetty_send_option(c,TELNETTY_DO,24)==0,"both directions");
    check(telnetty_send_option(c,TELNETTY_DO,24)==0 &&
        telnetty_receive_reply_credit(c)==2,"duplicate offer not minted");
    check(reply(c,TELNETTY_WILL,24,chunk)==3 &&
        telnetty_receive_reply_credit(c)==1,"peer reply credit");
    check(reply(c,TELNETTY_DONT,24,chunk)==3 &&
        telnetty_receive_reply_credit(c)==0,"refusal counts");
    check(telnetty_receive_reply_used(c)==2 && c->bytes_tokens==1 && c->iac_tokens==1,
        "base credits untouched");
    uint8_t x='x'; check(telnetty_process(c,&x,1)==1 && o.data==1,"normal data credit");
    check(reply(c,TELNETTY_WILL,24,chunk)<0 && o.rate==1 &&
        telnetty_receive_failed(c),"duplicate response ordinary budget");
    check(telnetty_process(c,&x,1)<0 && o.rate==1,"failed sticky");
    telnetty_destroy(c);
    c=rx(&o,1,3,1);
    check(telnetty_send_option(c,TELNETTY_DO,24)==0 &&
        telnetty_send_option(c,TELNETTY_DO,31)==0,"cap offers");
    check(telnetty_receive_reply_credit(c)==1,"cap enforced");
    check(reply(c,TELNETTY_WILL,31,chunk)==3 && telnetty_receive_reply_credit(c)==1 &&
        c->bytes_tokens==0,"uncredited matching reply pays");
    check(reply(c,TELNETTY_WILL,24,chunk)==3 &&
        telnetty_receive_reply_used(c)==1,"reserved matching reply");
    telnetty_destroy(c);
    c=rx(&o,1,1,1);
    check(telnetty_send_option(c,TELNETTY_WILL,24)==0,"offer local");
    check(reply(c,TELNETTY_WILL,24,chunk)<0 &&
        telnetty_receive_reply_used(c)==0 && telnetty_receive_reply_credit(c)==1,
        "wrong direction cannot spend credit");
    telnetty_destroy(c);
}
static void lifecycle(void) {
    obs_t o={0,0,0,0,0};
    telnetty_context_t* c=rx(&o,1,1,1);
    check(telnetty_send_option(c,TELNETTY_DO,24)==0 &&
        telnetty_send_option(c,TELNETTY_DONT,24)==0 &&
        telnetty_is_negotiating(c,24),"opposite queued");
    check(reply(c,TELNETTY_WILL,24,1)==3 &&
        c->options[24]->him==TELNETTY_Q_WANTNO &&
        telnetty_receive_reply_credit(c)==1,"followup re-mints");
    check(reply(c,TELNETTY_WONT,24,1)==3 &&
        telnetty_receive_reply_used(c)==2 &&
        telnetty_receive_reply_credit(c)==0,"settle opposite");
    check(telnetty_send_option(c,TELNETTY_DO,24)==0,"next offer");
    telnetty_tick(c,100);
    check(o.timeout==1 && !telnetty_receive_reply_credit(c),"expiry revokes");
    check(reply(c,TELNETTY_WILL,24,3)<0,"late reply ordinary");
    telnetty_destroy(c);
    c=rx(&o,2,3,1);
    check(telnetty_send_option(c,TELNETTY_DO,24)==0,"offer");
    telnetty_set_negotiation_timeout(c,0);
    check(!telnetty_receive_reply_credit(c),"disable revokes");
    telnetty_destroy(c);
    c=telnetty_create(event,&o);
    check(c && telnetty_receive_credit_configure(c,1)==-1,"require bounded lifetime");
    telnetty_destroy(c);
    c=telnetty_create(event,&o);
    check(c && telnetty_output_enable(c,3,1)==0,"small output");
    telnetty_set_negotiation_timeout(c,100);
    check(telnetty_receive_credit_configure(c,2)==0 &&
        telnetty_send_option(c,TELNETTY_DO,24)==0 &&
        telnetty_send_option(c,TELNETTY_DO,31)<0 &&
        telnetty_receive_reply_credit(c)==1,"failed enqueue no credit");
    telnetty_destroy(c);
}
static void refills(void) {
    obs_t o={0,0,0,0,0};
    telnetty_context_t* c=rx(&o,0,3,2);
    uint8_t abc[]={'a','b','c'};
    check(telnetty_process(c,abc,3)==3 && c->bytes_tokens==0,"consume base");
    /* 1 ms ticks retain fractional credit. 334 ms at 3 B/s => 1 byte. */
    for(uint64_t i=1;i<=334;++i) telnetty_tick(c,i);
    check(c->bytes_tokens==1 && c->bytes_fraction==2,"fractional refill");
    check(telnetty_process(c,abc,1)==1,"single refill byte");
    telnetty_tick(c,UINT64_MAX);
    check(c->bytes_tokens==3 && c->iac_tokens==2,"large elapsed saturates");
    telnetty_tick(c,1); check(c->now_ms==UINT64_MAX,"backward ignored");
    telnetty_destroy(c);
    /* IAC pairs / SB payload always pay both dimensions. */
    c=rx(&o,1,4,1);
    check(telnetty_send_option(c,TELNETTY_DO,24)==0,"offer");
    const uint8_t esc[]={255,255};
    check(telnetty_process(c,esc,1)==1 &&
        telnetty_process(c,esc+1,1)<0 && telnetty_receive_reply_used(c)==0,"escaped IAC charged");
    telnetty_destroy(c);
    c=rx(&o,1,3,1);
    check(telnetty_send_option(c,TELNETTY_DO,24)==0,"offer");
    const uint8_t sb[]={255,250,24,'x',255,240};
    check(telnetty_process(c,sb,sizeof(sb))<0 && telnetty_receive_reply_used(c)==0,
        "SB does not spend negotiation credit");
    telnetty_destroy(c);
}
/* Differential model: enabling credit cannot change successful Q-method
 * decisions or wire order when both inputs have sufficient base budget. */
static uint32_t rng=UINT32_C(0x327a08de);
static uint32_t next(void) { rng^=rng<<13; rng^=rng>>17; return rng^=rng<<5; }
static void differential(void) {
    obs_t o1={0,0,0,0,0},o2={0,0,0,0,0};
    telnetty_context_t* a=rx(&o1,5,UINT32_MAX,UINT32_MAX);
    telnetty_context_t* b=rx(&o2,0,UINT32_MAX,UINT32_MAX);
    uint64_t now=0;
    const uint8_t cmds[]={TELNETTY_WILL,TELNETTY_WONT,TELNETTY_DO,TELNETTY_DONT};
    for(unsigned step=0;step<100000u;++step) {
        uint32_t r=next(); uint8_t cmd=cmds[r%4u],opt=(uint8_t)((r>>4)%8u);
        switch((r>>8)%5u) {
        case 0:
            now+=(r>>16)%150u; telnetty_tick(a,now); telnetty_tick(b,now); break;
        case 1: case 2:
            check(telnetty_send_option(a,cmd,opt)==telnetty_send_option(b,cmd,opt),"model send"); break;
        default:
            {
                size_t chunk=1u+((r>>12)%3u);
                check(reply(a,cmd,opt,chunk)==reply(b,cmd,opt,chunk),"model receive");
                break;
            }
        }
        unsigned live=0;
        for(unsigned j=0;j<8u;++j) {
            telnetty_option_t* x=a->options[j]; telnetty_option_t* y=b->options[j];
            check((x!=NULL)==(y!=NULL),"model option presence");
            if(!x) continue;
            check(x->us==y->us && x->him==y->him && x->deadline_ms==y->deadline_ms,"model Q state");
            if(x->reply_credit&TELNETTY__REPLY_US) {
                ++live; check(telnetty__q_pending(x->us),"model US pending");
            }
            if(x->reply_credit&TELNETTY__REPLY_HIM) {
                ++live; check(telnetty__q_pending(x->him),"model HIM pending");
            }
        }
        check(live<=5 && live==telnetty_receive_reply_credit(a) &&
            !telnetty_receive_reply_credit(b),"model counted credit");
        telnetty_buffer_t* av=telnetty_get_output_buffer(a);
        telnetty_buffer_t* bv=telnetty_get_output_buffer(b);
        check(av->length==bv->length && !memcmp(av->data,bv->data,av->length),"model output FIFO");
        check(telnetty_flush(a)==0 && telnetty_flush(b)==0,"model flush");
        check(o1.timeout==o2.timeout && !o1.rate && !o2.rate,"model events");
    }
    telnetty_destroy(a); telnetty_destroy(b);
}
int main(void) {
    stalls(); credits(1); credits(2); credits(3); lifecycle(); refills(); differential();
    puts("progress deadlines, fractional refill, exact reply credit / lifecycle / fragmentation; 100000 Q-method differential operations OK");
    return 0;
}
