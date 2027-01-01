/* Paired protocol sessions, deterministic FIFO oracle and fault injection. */
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
static size_t allocations, fail_at, live;
static void* alloc(size_t n) {
    if (++allocations == fail_at) return NULL;
    void* p = malloc(n); if (p) ++live; return p;
}
static void* resize(void* p, size_t n) {
    if (++allocations == fail_at) return NULL;
    bool was_null = p == NULL;
    void* q = realloc(p,n); if (q && was_null) ++live; return q;
}
static void release(void* p) {
    if (p) { if (!live) abort(); --live; free(p); }
}
#define TELNETTY_MALLOC alloc
#define TELNETTY_REALLOC resize
#define TELNETTY_FREE release
#define TELNETTY_OPTIONS_MALLOC alloc
#define TELNETTY_OPTIONS_REALLOC resize
#define TELNETTY_OPTIONS_FREE release
#define TELNETTY_MUD_MALLOC alloc
#define TELNETTY_MUD_REALLOC resize
#define TELNETTY_MUD_FREE release
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_OPTIONS_IMPLEMENTATION
#define TELNETTY_MUD_IMPLEMENTATION
#define TELNETTY_TERMINAL_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#define TELNETTY_DEBUG_OUT_HOOK
#include "telnetty_terminal.h"
#include "telnetty_compression.h"
static void check(bool ok, const char* msg) { if (!ok) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); } }
static void feed(telnetty_context_t* c, const uint8_t* p, size_t n) {
    check(telnetty_process(c,p,n) == (int)n,"feed");
}
static bool transfer(telnetty_context_t* a,telnetty_context_t* b,size_t chunk) {
    telnetty_output_view_t v;
    int rc=telnetty_output_acquire(a,&v); check(rc>=0,"acquire");
    if (!rc) return false;
    size_t n=v.length<chunk?v.length:chunk;
    feed(b,v.data,n);
    check(telnetty_output_consume(a,&v,n)==0,"consume");
    return true;
}
static void pump(telnetty_context_t* a,telnetty_context_t* b,size_t chunk) {
    for (unsigned i=0;i<512;++i) {
        bool ab=transfer(a,b,chunk),ba=transfer(b,a,chunk);
        if (!ab && !ba) return;
    }
    check(false,"quiesce");
}
typedef struct { uint64_t changes; telnetty_terminal_snapshot_t last; } obs_t;
static void change(telnetty_context_t* ctx,const telnetty_terminal_snapshot_t* s,
                   uint32_t mask,uint64_t gen,void* ud) {
    obs_t* o=(obs_t*)ud; telnetty_terminal_snapshot_t now;
    check(telnetty_terminal_snapshot(ctx,&now)==0 &&
          !telnetty_terminal_changed(s,&now) &&
          telnetty_terminal_changed(&o->last,s)==mask &&
          gen==++o->changes,"coherent exact change");
    o->last=*s;
}
static void test_snapshot(size_t chunk,uint64_t flags) {
    telnetty_context_t* a=telnetty_create_compact(NULL,NULL,1,1);
    telnetty_context_t* b=telnetty_create_compact(NULL,NULL,1,1);
    check(a&&b&&telnetty_output_enable(a,1024,1)==0&&telnetty_output_enable(b,1024,1)==0,"pair");
    obs_t o={0}; telnetty_terminal_watch_t w;
    check(telnetty_terminal_watch(a,&w,change,&o)==0&&w.generation==0,"silent initial watch");
    uint32_t required=TELNETTY_TERM_CHANGED_TYPE|TELNETTY_TERM_CHANGED_CHARSET;
    const char* sets[]={"UTF-8","US-ASCII"}, *client[]={"US-ASCII"};
    check(!telnetty_terminal_ready(&w.snapshot,required),"not requested");
    check(telnetty_enable_mtts_server(a)==0&&telnetty_enable_mtts_client(b)==0&&
          telnetty_mtts_set_client_profile(b,"CLIENT","TERM",flags)==0&&
          telnetty_enable_charset(a,sets,2)==0&&telnetty_enable_charset_client(b,client,1)==0&&
          telnetty_enable_naws(a)==0&&telnetty_set_option_support(b,TELNETTY_TELOPT_NAWS,1,0)==0,"enable");
    check(w.snapshot.type_status==TELNETTY_TERM_PENDING&&w.snapshot.charset_status==TELNETTY_TERM_PENDING,"pending");
    pump(a,b,chunk);
    check(telnetty_terminal_ready(&w.snapshot,required)&&w.snapshot.mtts_known&&
          w.snapshot.mtts_flags==flags&&w.snapshot.color==(flags?TELNETTY_TERM_COLOR_RGB24:TELNETTY_TERM_COLOR_MONO)&&
          !strcmp(w.snapshot.charset,"US-ASCII")&& (w.snapshot.known_features&TELNETTY_TERM_UTF8)&&
          !!(w.snapshot.features&TELNETTY_TERM_UTF8)==(flags!=0),"flags known, encoding separate");
    check(w.snapshot.size_status==TELNETTY_TERM_PENDING,"no invented dimensions");
    check(telnetty_send_window_size(b,255,0)==0,"first size"); pump(a,b,chunk);
    check(w.snapshot.size_status==TELNETTY_TERM_KNOWN&&w.snapshot.columns==255&&!w.snapshot.rows,"zero known");
    uint64_t gen=w.generation;
    check(telnetty_send_window_size(b,255,0)==0,"duplicate"); pump(a,b,chunk);
    check(w.generation==gen,"duplicate suppressed");
    check(telnetty_send_window_size(b,120,40)==0,"resize"); pump(a,b,chunk);
    check(w.generation==gen+1&&w.snapshot.columns==120,"one change");
    check(telnetty_send_option(b,TELNETTY_WONT,TELNETTY_TELOPT_NAWS)==0,"withdraw size"); pump(a,b,chunk);
    check(w.snapshot.size_status==TELNETTY_TERM_UNAVAILABLE&&!w.snapshot.columns&&!w.snapshot.rows,"size cleared");
    check(telnetty_send_option(b,TELNETTY_WONT,TELNETTY_TELOPT_TTYPE)==0,"withdraw ttype"); pump(a,b,chunk);
    check(!w.snapshot.mtts_known&&w.snapshot.color==TELNETTY_TERM_COLOR_UNKNOWN&&!w.snapshot.known_features,"evidence cleared");
    check(telnetty_terminal_unwatch(a,&w)==0,"detach"); gen=w.generation;
    check(telnetty_enable_naws(a)==0,"retry"); pump(a,b,chunk);
    check(w.generation==gen,"no detached callback");
    telnetty_destroy(a); telnetty_destroy(b); check(!live,"pair freed");
}
static void test_drain(void) {
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c&&telnetty_output_enable(c,16,1)==0,"dynamic setup");
    check(!telnetty_get_output_buffer(c)&&telnetty_flush(c)<0,"legacy disabled");
    telnetty_output_view_t a,b;
    const uint8_t first[]={'a',255,'b'}, encoded[]={'a',255,255,'b'}, second[]="0123456789ab";
    check(telnetty_output_acquire(c,&a)==0,"empty");
    check(telnetty_send(c,first,sizeof(first))==4&&telnetty_output_acquire(c,&a)==1&&a.length==4,"detach");
    check(telnetty_send(c,second,12)==12&&!memcmp(a.data,encoded,4),"pinned through realloc");
    check(telnetty_output_pending(c)==16&&!telnetty_output_credit(c)&&telnetty_send(c,first,1)<0,"aggregate bound");
    check(telnetty_send_option(c,TELNETTY_DO,TELNETTY_TELOPT_NAWS)<0&&
          telnetty_get_option_state(c,TELNETTY_TELOPT_NAWS,false)==TELNETTY_Q_NO,"Q unchanged");
    check(telnetty_output_consume(c,&a,5)<0&&telnetty_output_consume(c,&a,0)==0&&
          telnetty_output_consume(c,&a,2)==0&&telnetty_output_credit(c)==2,"partial, invalid");
    check(telnetty_output_consume(c,&a,1)<0,"stale partial");
    check(telnetty_send(c,first,1)==1&&telnetty_output_acquire(c,&b)==1&&b.data==a.data+2&&b.length==2,"same batch");
    check(telnetty_output_consume(c,&b,2)==0&&telnetty_output_acquire(c,&b)==1&&b.generation!=a.generation&&
          b.length==13&&!memcmp(b.data,second,12)&&b.data[12]=='a',"FIFO");
    check(telnetty_output_consume(c,&a,1)<0&&telnetty_output_consume(c,&b,13)==0&&
          telnetty_output_acquire(c,&b)==0&&telnetty_output_credit(c)==16,"stale generation");
    telnetty_destroy(c); check(!live,"dynamic cleanup");
}
static uint32_t rng=UINT32_C(0xdeadbeef);
static uint32_t random_u32(void) { rng^=rng<<13; rng^=rng>>17; rng^=rng<<5; return rng; }
static void test_model(bool fixed) {
    uint8_t a[259],b[259],sb[66],model[257];
    memset(a,0x55,sizeof(a)); memset(b,0x55,sizeof(b)); memset(sb,0x55,sizeof(sb));
    telnetty_context_t* c=fixed?telnetty_create_fixed(NULL,NULL,a+1,b+1,257,sb+1,64):
        telnetty_create_compact(NULL,NULL,1,1);
    check(c&&(fixed||telnetty_output_enable(c,sizeof(model),1)==0),"model setup");
    size_t count=0,start=allocations; bool held=false; telnetty_output_view_t v={0};
    for (unsigned step=0;step<100000;++step) {
        if (random_u32()%4u<2u) {
            uint8_t input[33],encoded[66]; size_t n=1u+random_u32()%sizeof(input),wire=0;
            for(size_t i=0;i<n;++i) {
                input[i]=random_u32()%5u==0?255u:(uint8_t)random_u32();
                encoded[wire++]=input[i]; if(input[i]==255) encoded[wire++]=255;
            }
            int rc=telnetty_send(c,input,n);
            if(wire<=sizeof(model)-count) {
                check(rc==(int)wire,"model success"); memcpy(model+count,encoded,wire); count+=wire;
            } else check(rc<0,"model pressure");
            if(held) check(!memcmp(model,v.data,v.length),"pinned prefix");
        } else if(!held) {
            int rc=telnetty_output_acquire(c,&v); check(rc==(count?1:0),"model acquire");
            held=rc==1; if(held) check(v.length<=count&&!memcmp(v.data,model,v.length),"model bytes");
        } else {
            size_t n=1u+random_u32()%v.length;
            check(!memcmp(v.data,model,n)&&telnetty_output_consume(c,&v,n)==0,"model consume");
            memmove(model,model+n,count-n);count-=n;held=false;
        }
        check(telnetty_output_pending(c)==count&&telnetty_output_credit(c)==sizeof(model)-count,"model credit");
    }
    while(count) {
        check(telnetty_output_acquire(c,&v)==1&&v.length<=count&&!memcmp(model,v.data,v.length),"model remainder");
        size_t n=v.length; check(telnetty_output_consume(c,&v,n)==0,"model drain");
        memmove(model,model+n,count-n);count-=n;
    }
    if(fixed) {
        uint8_t frame[72];frame[0]=255;frame[1]=250;frame[2]=31;memset(frame+3,'z',66);frame[69]=255;frame[70]=240;frame[71]='x';
        feed(c,frame,sizeof(frame));
        check(c->state==TELNETTY_STATE_DATA&&telnetty_last_error(c)==TELNETTY_ERR_SB_OVERFLOW,"fixed SB cap");
        check(allocations==start,"no fixed allocations on hot path");
    }
    telnetty_destroy(c);
    check(!live&&a[0]==0x55&&a[258]==0x55&&b[0]==0x55&&b[258]==0x55&&sb[0]==0x55&&sb[65]==0x55,"retained canaries");
}
static void test_oom(void) {
    uint8_t a[32],b[32],sb[32];
    for(size_t i=1;i<=4;++i) {
        fail_at=allocations+i; check(!telnetty_create_fixed(NULL,NULL,a,b,32,sb,32)&&!live,"fixed OOM");
    }
    fail_at=0; telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c!=NULL,"OOM dynamic");
    for(size_t i=1;i<=2;++i) {
        fail_at=allocations+i;
        check(telnetty_output_enable(c,32,1)<0&&!c->out_drain&&telnetty_get_output_buffer(c),"enable OOM");
    }
    fail_at=0; telnetty_destroy(c); check(!live,"OOM cleanup");
}
#ifdef TELNETTY_HAVE_ZLIB
static void test_mccp(void) {
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,0,0);
    check(c&&telnetty_output_enable(c,128,1)==0&&telnetty_enable_mccp2(c,6)==0,"MCCP enable");
    telnetty_output_view_t v; check(telnetty_output_acquire(c,&v)==1&&v.length==3,"WILL pinned");
    uint8_t dodo[]={255,253,86}; feed(c,dodo,sizeof(dodo));
    const uint8_t msg[]="HelloHelloHello", marker[]={255,250,86,255,240};
    check(telnetty_is_mccp2_enabled(c)&&telnetty_send(c,msg,sizeof(msg)-1)>0&&v.data[0]==255&&v.data[1]==251,"compress while parked");
    check(telnetty_output_consume(c,&v,v.length)==0&&telnetty_output_acquire(c,&v)==1&&v.length>5&&!memcmp(v.data,marker,5),"marker ordered");
    z_stream z; memset(&z,0,sizeof(z)); check(inflateInit(&z)==Z_OK,"inflate init");
    uint8_t decoded[64]; z.next_in=(Bytef*)(v.data+5);z.avail_in=(uInt)(v.length-5);z.next_out=decoded;z.avail_out=sizeof(decoded);
    int ir=inflate(&z,Z_SYNC_FLUSH);
    check((ir==Z_OK||ir==Z_BUF_ERROR)&&sizeof(decoded)-z.avail_out==sizeof(msg)-1&&!memcmp(decoded,msg,sizeof(msg)-1),"MCCP round trip");inflateEnd(&z);
    telnetty_destroy(c);check(!live,"MCCP cleanup");
    c=telnetty_create_compact(NULL,NULL,1,1);
    check(c&&telnetty_output_enable(c,4,1)==0&&telnetty_enable_mccp2(c,6)==0,"small budget");
    check(telnetty_output_acquire(c,&v)==1,"pinned WILL");
    feed(c,dodo,sizeof(dodo));check(telnetty_output_failed(c)&&telnetty_output_acquire(c,&v)<0,"failed transition retires stream");
    telnetty_destroy(c);check(!live,"failed transition cleanup");
}
#endif
int main(void) {
    test_snapshot(1,269);test_snapshot(7,0);test_snapshot(1024,269);test_drain();
    test_model(false);test_model(true);test_oom();
#ifdef TELNETTY_HAVE_ZLIB
    test_mccp();
#endif
    puts("terminal snapshot, delta watcher; 200000 FIFO model operations; fixed/dynamic drain and OOM OK");
    return 0;
}
