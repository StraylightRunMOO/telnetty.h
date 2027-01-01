/* Retry safety across both MCCP directions, detached leases and stream end. */
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
static unsigned fail_copy, fail_resize;
static void* buffer_resize(void* p,size_t n) {
    if (fail_resize) { --fail_resize; return NULL; }
    return realloc(p,n);
}
#define TELNETTY_REALLOC buffer_resize
static void* compression_alloc(size_t n) {
    if (fail_copy) { --fail_copy; return NULL; }
    return malloc(n);
}
#define TELNETTY_COMPRESSION_MALLOC compression_alloc
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#define TELNETTY_DEBUG_OUT_HOOK
#include "telnetty_compression.h"

#ifdef TELNETTY_HAVE_ZLIB
static void check(bool ok,const char* msg) {
    if (!ok) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); }
}
typedef struct { uint8_t bytes[4096]; size_t n; } wire_t;
static void drain(telnetty_context_t* c, wire_t* w, size_t n) {
    while(n) {
        telnetty_output_view_t v;
        check(telnetty_output_acquire(c,&v)==1,"acquire");
        size_t count=n<v.length?n:v.length;
        if(count>7) count=7;
        check(count<=sizeof(w->bytes)-w->n,"wire capacity");
        memcpy(w->bytes+w->n,v.data,count); w->n+=count;
        check(telnetty_output_consume(c,&v,count)==0,"consume");
        n-=count;
    }
}
static void all(telnetty_context_t* c,wire_t* w) {
    drain(c,w,telnetty_output_pending(c));
}
static telnetty_context_t* start(unsigned version, size_t cap, size_t reserve) {
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c && telnetty_output_enable(c,cap,1)==0 &&
        telnetty_output_flow_configure(c,reserve,cap-reserve,1,NULL,NULL)==0,"create");
    const uint8_t accept[]={255,version==2?253:251,version==2?86:87};
    check((version==2?telnetty_enable_mccp2(c,6):telnetty_accept_mccp3(c,6))==0,"enable");
    check(telnetty_process(c,accept,sizeof(accept))==(int)sizeof(accept) &&
        c->out_frame_hook && !telnetty_output_failed(c),"start");
    return c;
}
static uint32_t rng(uint32_t* x) {
    *x^=*x<<13; *x^=*x>>17; *x^=*x<<5; return *x;
}
static void scenario(unsigned version, bool mirror) {
    telnetty_context_t* c=start(version,96,24),*ref=start(version,96,24);
    wire_t w={{0},0},rw={{0},0};
    check(telnetty_compression_set_mirror(c,mirror)==0,"mirror policy");
    uint8_t data[40],noise[400],sb[]={3,255,5,255,255,7};
    uint32_t seed=1234;
    for(size_t i=0;i<sizeof(data);++i) data[i]=(uint8_t)rng(&seed);
    for(size_t i=0;i<sizeof(noise);++i) noise[i]=(uint8_t)rng(&seed);
    data[2]=255;
    telnetty_output_view_t lease;
    check(telnetty_output_acquire(c,&lease)==1 && lease.length==8,"marker parked");
    check(telnetty_output_send(c,data,sizeof(data)).status==TELNETTY_OUTPUT_OK,"initial data");
    check(telnetty_output_send(ref,data,sizeof(data)).status==TELNETTY_OUTPUT_OK,"ref data");
    size_t before=telnetty_output_pending(c);
    telnetty_stats_t stats=c->stats;
    telnetty_output_result_t r=telnetty_output_send(c,noise,sizeof(noise));
    check(r.status==TELNETTY_OUTPUT_TOO_LARGE && telnetty_output_pending(c)==before,"oversize atomic");
    check(c->stats.bytes_sent==stats.bytes_sent && !telnetty_output_failed(c),"no stats or failure");
    r=telnetty_output_send(c,noise,35);
    check(r.status==TELNETTY_OUTPUT_WOULD_BLOCK && r.needed>telnetty_output_application_credit(c),"exact credit");
    size_t need=r.needed;
    check(telnetty_output_pending(c)==before && lease.data[0]==255 && !telnetty_output_failed(c),"lease unchanged");
    all(c,&w); all(ref,&rw);
    fail_copy=1;
    r=telnetty_output_send(c,noise,35);
    check(r.status==TELNETTY_OUTPUT_NO_MEMORY && !telnetty_output_pending(c),"clone OOM atomic");
    r=telnetty_output_send(c,noise,35);
    check(r.status==TELNETTY_OUTPUT_OK && r.wire_bytes==need,"exact retry");
    check(telnetty_output_send(ref,noise,35).status==TELNETTY_OUTPUT_OK,"ref retry");
    all(c,&w); all(ref,&rw);
    check(telnetty_output_send_sb(c,201,sb,sizeof(sb),TELNETTY_OUTPUT_APPLICATION).status==TELNETTY_OUTPUT_OK,"SB frame");
    check(telnetty_output_send_sb(ref,201,sb,sizeof(sb),TELNETTY_OUTPUT_APPLICATION).status==TELNETTY_OUTPUT_OK,"ref SB");
    check(telnetty_send_command(c,TELNETTY_NOP)==0 && telnetty_send_command(ref,TELNETTY_NOP)==0,"raw command");
    all(c,&w); all(ref,&rw);
    /* Fill protocol lane until trailer cannot fit; transaction must not
     * change the stream even if the peer is currently holding a lease. */
    bool blocked=false;
    for(unsigned i=0;i<100;++i) {
        r=telnetty_output_send_sb(c,201,noise,1,TELNETTY_OUTPUT_PROTOCOL);
        if(r.status==TELNETTY_OUTPUT_WOULD_BLOCK) { blocked=true; break; }
        check(r.status==TELNETTY_OUTPUT_OK,"fill protocol");
        check(telnetty_output_send_sb(ref,201,noise,1,TELNETTY_OUTPUT_PROTOCOL).status==TELNETTY_OUTPUT_OK,"ref protocol");
    }
    check(blocked,"protocol pressure");
    all(c,&w); all(ref,&rw);
    check(telnetty_compression_finish_output(c).status==TELNETTY_OUTPUT_OK && !c->out_hook,"finish retry");
    check(telnetty_compression_finish_output(ref).status==TELNETTY_OUTPUT_OK,"ref finish");
    check(telnetty_compression_finish_output(c).wire_bytes==0,"finish idempotent");
    const uint8_t plain[]="plain";
    check(telnetty_send(c,plain,sizeof(plain)-1)==(int)sizeof(plain)-1 &&
        telnetty_send(ref,plain,sizeof(plain)-1)==(int)sizeof(plain)-1,"plain after finish");
    all(c,&w); all(ref,&rw);
    check(w.n==rw.n && !memcmp(w.bytes,rw.bytes,w.n),"rejected trials leave exact wire unchanged");
    z_stream z; memset(&z,0,sizeof(z));
    check(inflateInit(&z)==Z_OK,"inflate");
    uint8_t decoded[4096];
    z.next_in=w.bytes+8; z.avail_in=(uInt)(w.n-8);
    z.next_out=decoded; z.avail_out=sizeof(decoded);
    check(inflate(&z,Z_FINISH)==Z_STREAM_END,"single valid zlib stream");
    check(z.avail_in==sizeof(plain)-1 && !memcmp(z.next_in,plain,sizeof(plain)-1),"plain suffix boundary");
    check(z.total_out>sizeof(data)+35+sizeof(sb) && decoded[2]==255 && decoded[3]==255,"IAC escaped");
    inflateEnd(&z);
    telnetty_destroy(c); telnetty_destroy(ref);
}
int main(void) {
    scenario(2,false); scenario(3,false); scenario(2,true); scenario(3,true);
    for(unsigned version=2;version<=3;++version) {
        telnetty_context_t* c=start(version,1024,128),*ref=start(version,1024,128);
        wire_t w={{0},0},rw={{0},0};
        uint8_t noise[400]; uint32_t seed=987;
        for(size_t i=0;i<sizeof(noise);++i) noise[i]=(uint8_t)rng(&seed);
        size_t before=telnetty_output_pending(c);
        fail_resize=1;
        telnetty_output_result_t r=telnetty_output_send(c,noise,sizeof(noise));
        check(r.status==TELNETTY_OUTPUT_NO_MEMORY && !fail_resize &&
            telnetty_output_pending(c)==before && !telnetty_output_failed(c),"producer realloc OOM");
        check(telnetty_output_send(c,noise,sizeof(noise)).status==TELNETTY_OUTPUT_OK &&
            telnetty_output_send(ref,noise,sizeof(noise)).status==TELNETTY_OUTPUT_OK,"OOM retry");
        all(c,&w); all(ref,&rw);
        check(w.n==rw.n && !memcmp(w.bytes,rw.bytes,w.n),"OOM byte-identical");
        telnetty_destroy(c); telnetty_destroy(ref);
    }
    for(unsigned version=2;version<=3;++version) {
        telnetty_context_t* c=start(version,8,1);
        wire_t w={{0},0};
        telnetty_output_result_t r=telnetty_compression_finish_output(c);
        check(r.status==TELNETTY_OUTPUT_WOULD_BLOCK && r.needed==8 &&
            telnetty_output_pending(c)==8 && c->out_frame_hook,"finish blocked");
        check(telnetty_compression_cleanup(c)==-1 && !telnetty_output_failed(c),"cleanup retryable");
        all(c,&w);
        r=telnetty_compression_finish_output(c);
        check(r.status==TELNETTY_OUTPUT_OK && r.wire_bytes==8 && !c->out_hook,"finish retry");
        all(c,&w);
        telnetty_destroy(c);
    }
    puts("MCCP2/3: exact retry, clone OOM, detached lease, escaped SB, atomic finish, byte-identical reference OK");
    return 0;
}
#else
int main(void) {
    (void)compression_alloc; puts("MCCP flow: skipped (no zlib)"); return 0;
}
#endif
