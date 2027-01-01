/* Logical FIFO: bounded ownership, resumable wire pump, codec barriers. */
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
static size_t allocations;
static unsigned fail_alloc, fail_resize, fail_compression;
static void* mem_alloc(size_t n) {
    ++allocations;
    if (fail_alloc) { --fail_alloc; return NULL; }
    return malloc(n);
}
static void* mem_resize(void* p,size_t n) {
    ++allocations;
    if (fail_resize) { --fail_resize; return NULL; }
    return realloc(p,n);
}
static void* compression_alloc(size_t n) {
    ++allocations;
    if (fail_compression) { --fail_compression; return NULL; }
    return malloc(n);
}
#define TELNETTY_MALLOC mem_alloc
#define TELNETTY_REALLOC mem_resize
#define TELNETTY_COMPRESSION_MALLOC compression_alloc
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#define TELNETTY_DEBUG_OUT_HOOK
#include "telnetty_compression.h"

static void check(bool ok,const char* msg) {
    if (!ok) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); }
}
typedef struct { unsigned work, writable, failed; } notice_t;
static void notice(telnetty_context_t* c,unsigned ev,void* user) {
    notice_t* n=(notice_t*)user;
    if(ev&TELNETTY_SUBMIT_WORK) {
        check(telnetty_output_submit_pending(c)>0,"work observed after commit");
        ++n->work;
    }
    if(ev&TELNETTY_SUBMIT_WRITABLE) {
        check(telnetty_output_submit_credit(c,TELNETTY_OUTPUT_APPLICATION)>0,"credit observed");
        ++n->writable;
    }
    if(ev&TELNETTY_SUBMIT_FAILED) {
        check(telnetty_output_failed(c),"fatal state observed");
        ++n->failed;
    }
}
static uint32_t rng(uint32_t* x) {
    *x^=*x<<13; *x^=*x>>17; *x^=*x<<5; return *x;
}
typedef struct { uint8_t data[262144]; size_t n; } bytes_t;
static bytes_t expected, actual;
static void add(bytes_t* w,const uint8_t* data,size_t n) {
    check(n<=sizeof(w->data)-w->n,"reference capacity");
    if(n) memcpy(w->data+w->n,data,n);
    w->n+=n;
}
static void add_frame(bytes_t* w,const uint8_t* data,size_t n,bool sb,uint8_t opt) {
    const uint8_t h[]={255,250,opt},t[]={255,240};
    if(sb) add(w,h,sizeof(h));
    for(size_t i=0;i<n;++i) {
        add(w,data+i,1);
        if(data[i]==255) add(w,data+i,1);
    }
    if(sb) add(w,t,sizeof(t));
}
static size_t take(telnetty_context_t* c,bytes_t* w,size_t count) {
    telnetty_output_view_t v;
    int rc=telnetty_output_acquire(c,&v);
    check(rc>=0,"acquire");
    if(!rc) return 0;
    if(count>v.length) count=v.length;
    add(w,v.data,count);
    check(telnetty_output_consume(c,&v,count)==0,"consume");
    if(count && count<v.length)
        check(telnetty_output_consume(c,&v,1)<0,"old lease rejected");
    return count;
}
static void drain(telnetty_context_t* c,bytes_t* w,size_t step) {
    size_t guard=0;
    while(telnetty_output_submit_pending(c)||telnetty_output_pending(c)) {
        size_t before=telnetty_output_submit_pending(c);
        telnetty_output_result_t r=telnetty_output_pump(c);
        check(r.status==TELNETTY_OUTPUT_OK||r.status==TELNETTY_OUTPUT_WOULD_BLOCK,"pump progress");
        size_t n=take(c,w,step);
        check(n||telnetty_output_submit_pending(c)<before,"no deadlock");
        check(++guard<1000000,"bounded pump");
    }
}
static void plain(void) {
    uint8_t a[31],b[31],sb[128],logical[97],data[40];
    notice_t n={0,0,0};
    memset(data,'a',sizeof(data));
    telnetty_context_t* c=telnetty_create_fixed(NULL,NULL,a,b,sizeof(a),sb,sizeof(sb));
    check(c&&telnetty_output_flow_configure(c,8,20,4,NULL,NULL)==0,"wire policy");
    fail_alloc=1;
    check(telnetty_output_submit_enable(c,logical,sizeof(logical),32,notice,&n)<0 &&
        !c->out_submit,"configure OOM unchanged");
    check(telnetty_output_submit_enable(c,logical,sizeof(logical),32,notice,&n)==0,"borrow ring");
    check(telnetty_output_submit_enable(c,logical,sizeof(logical),32,notice,&n)<0,"configure once");
    size_t base=allocations;
    expected.n=actual.n=0;
    check(telnetty_output_send(c,data,1).status==TELNETTY_OUTPUT_INVALID,"exact API cannot bypass");
    telnetty_submit_result_t r=telnetty_output_submit(c,data,sizeof(data));
    check(r.status==TELNETTY_OUTPUT_OK&&r.input_bytes==sizeof(data)&&r.encoded_bytes==sizeof(data),"accept large vs wire");
    add_frame(&expected,data,sizeof(data),false,0);
    memset(data,'b',sizeof(data));
    size_t before=telnetty_output_submit_pending(c);
    r=telnetty_output_submit(c,data,30);
    check(r.status==TELNETTY_OUTPUT_WOULD_BLOCK && r.needed==38 &&
        telnetty_output_submit_pending(c)==before&&!telnetty_output_pending(c),"atomic rejection");
    check(telnetty_output_submit_arm(c,r.needed)==0 && telnetty_output_submit_arm(c,1)<0,"one waiter");
    check(telnetty_send_command(c,TELNETTY_NOP)==0,"protocol reserve");
    const uint8_t nop[]={255,TELNETTY_NOP}; add(&expected,nop,sizeof(nop));
    telnetty_output_result_t p=telnetty_output_pump(c);
    check(p.status==TELNETTY_OUTPUT_WOULD_BLOCK && p.wire_bytes==23 && n.work==1,"app wire reserve");
    telnetty_output_view_t lease;
    check(telnetty_output_acquire(c,&lease)==1 && lease.length==23 && lease.data[0]=='a',"stable lease");
    add(&actual,lease.data,17);
    check(telnetty_output_consume(c,&lease,17)==0,"held consume");
    check(telnetty_output_pump(c).wire_bytes==19 && n.writable==1,"release after whole record");
    drain(c,&actual,3);
    check(actual.n==expected.n&&!memcmp(actual.data,expected.data,actual.n),"FIFO and owned source");
    check(allocations==base,"fixed logical and wire hot path no alloc");

    /* Model randomized wrapping, partial plain records, protocol reserve,
     * undersized/oversized admission and independent short socket writes. */
    uint32_t seed=9823;
    expected.n=actual.n=0;
    for(size_t i=0;i<18000;++i) {
        uint32_t x=rng(&seed);
        if(x%4u<2u && expected.n<sizeof(expected.data)-100) {
            bool sub=x%5u==0u;
            size_t len=(size_t)(x%sizeof(data));
            for(size_t k=0;k<len;++k) data[k]=(uint8_t)rng(&seed);
            r=sub?telnetty_output_submit_sb(c,201,data,len,TELNETTY_OUTPUT_PROTOCOL):
                telnetty_output_submit(c,data,len);
            if(r.status==TELNETTY_OUTPUT_OK) add_frame(&expected,data,len,sub,201);
            else check(r.status==TELNETTY_OUTPUT_WOULD_BLOCK||r.status==TELNETTY_OUTPUT_TOO_LARGE,"model admission");
        } else if(x%4u==2u) {
            p=telnetty_output_pump(c);
            check(p.status==TELNETTY_OUTPUT_OK||p.status==TELNETTY_OUTPUT_WOULD_BLOCK,"model pump");
        } else (void)take(c,&actual,1u+(x%11u));
        check(telnetty_output_pending(c)<=sizeof(a) &&
            telnetty_output_submit_pending(c)<=sizeof(logical),"hard bounds");
        check(actual.n<=expected.n,"no extra bytes");
    }
    drain(c,&actual,7);
    check(actual.n==expected.n&&!memcmp(actual.data,expected.data,actual.n),"random FIFO exact");
    check(allocations==base,"random fixed path no allocation");
    /* Logical-only backlog must arm the progress timeout before pumping. */
    telnetty_tick(c,100);
    check(telnetty_output_set_stall_timeout(c,10)==0,"stall enable");
    check(telnetty_output_submit(c,data,20).status==TELNETTY_OUTPUT_OK,"logical-only");
    uint64_t deadline=0;
    check(!telnetty_output_pending(c)&&telnetty_output_stall_deadline(c,&deadline)&&deadline==110,"unsent logical work counted");
    telnetty_tick(c,110);
    check(n.failed==1&&telnetty_output_pump(c).status==TELNETTY_OUTPUT_FATAL,"logical stall failure");
    telnetty_destroy(c);
}

#ifdef TELNETTY_HAVE_ZLIB
static size_t inflate_one(const uint8_t* data,size_t n,bytes_t* decoded) {
    z_stream z;
    memset(&z,0,sizeof(z));
    check(inflateInit(&z)==Z_OK,"inflate init");
    z.next_in=(Bytef*)data; z.avail_in=(uInt)n;
    z.next_out=decoded->data; z.avail_out=(uInt)sizeof(decoded->data);
    check(inflate(&z,Z_FINISH)==Z_STREAM_END,"valid completed zlib stream");
    size_t used=n-z.avail_in;
    decoded->n=(size_t)z.total_out;
    inflateEnd(&z);
    return used;
}
static void negotiate(telnetty_context_t* c,unsigned version,bool enable) {
    uint8_t in[]={255,version==2?(enable?253:254):(enable?251:252),
        version==2?86:87};
    check(telnetty_process(c,in,sizeof(in))==(int)sizeof(in)&&!telnetty_output_failed(c),"peer Q transition");
}
static void compressed(unsigned version,size_t wire_cap) {
    notice_t n={0,0,0};
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c&&telnetty_output_enable(c,wire_cap,1)==0&&
        telnetty_output_flow_configure(c,8,wire_cap-8,1,NULL,NULL)==0&&
        telnetty_output_submit_enable(c,NULL,2031,128,notice,&n)==0,"dynamic configure");
    check(telnetty_compression_set_mirror(c,true)<0,"exclusive mirror");
    uint8_t code=version==2?86:87;
    const uint8_t pre[]="pre",gap[]="gap",post[]="post";
    uint8_t noise[700];
    uint32_t seed=5;
    for(size_t i=0;i<sizeof(noise);++i) noise[i]=(uint8_t)rng(&seed);
    noise[2]=255;
    check(telnetty_output_submit(c,pre,sizeof(pre)-1).status==TELNETTY_OUTPUT_OK,"plain prefix");
    check((version==2?telnetty_enable_mccp2(c,6):telnetty_accept_mccp3(c,6))==0,"offer/accept");
    negotiate(c,version,true);
    check(!c->out_hook&&c->out_submit->tail_codec==code,"start queued not active");
    check(telnetty_output_submit(c,noise,sizeof(noise)).status==TELNETTY_OUTPUT_OK,"first compressed data");
    check(telnetty_send_subnegotiation(c,201,noise,7)==0,"SB routed");
    check(telnetty_send_command(c,TELNETTY_NOP)==0,"raw routed");
    negotiate(c,version,false);
    check(c->out_submit->tail_codec==0,"finish queued");
    check(telnetty_send(c,gap,sizeof(gap)-1)==(int)sizeof(gap)-1,"plain gap");
    negotiate(c,version,true);
    check(telnetty_output_submit(c,noise,sizeof(noise)).status==TELNETTY_OUTPUT_OK,"second compressed data");
    check(telnetty_compression_finish_output(c).status==TELNETTY_OUTPUT_INVALID,"atomic finish unavailable");
    check(telnetty_compression_submit_finish(c).status==TELNETTY_OUTPUT_OK &&
        telnetty_compression_submit_finish(c).status==TELNETTY_OUTPUT_OK,"finish idempotent");
    check(telnetty_send(c,post,sizeof(post)-1)==(int)sizeof(post)-1,"plain suffix");
    check(!telnetty_output_pending(c),"no speculative wire production");
    actual.n=0;
    /* Initial wire growth may fail: no input cursor advanced or codec started. */
    fail_resize=1;
    telnetty_output_result_t r=telnetty_output_pump(c);
    check(r.status==TELNETTY_OUTPUT_NO_MEMORY&&!fail_resize&&!telnetty_output_failed(c),"wire allocation retry");
    /* Start allocation failure occurs after earlier plain records have
     * progressed. No marker is published until the compressor exists. */
    fail_compression=1;
    unsigned guard=0;
    do {
        r=telnetty_output_pump(c);
        if(r.status==TELNETTY_OUTPUT_NO_MEMORY) break;
        check(r.status==TELNETTY_OUTPUT_OK||r.status==TELNETTY_OUTPUT_WOULD_BLOCK,"pump before start");
        (void)take(c,&actual,2);
        check(++guard<100,"reached start allocation");
    } while(fail_compression);
    check(r.status==TELNETTY_OUTPUT_NO_MEMORY&&!fail_compression&&!c->out_hook &&
        !telnetty_output_failed(c),"start OOM retry");
    drain(c,&actual,1);
    check(!c->out_hook&&!c->out_submit->active_codec&&n.work==1,"two stream lifecycle");
    /* Decode the streams independently, checking all boundary bytes and
     * raw/protocol ordering. Tiny wire budgets need not be bit-identical
     * to a single huge output buffer, but decode must be exact. */
    const uint8_t offer[]={255,version==2?251:253,code};
    const uint8_t stop[]={255,version==2?252:254,code};
    const uint8_t marker[]={255,250,code,255,240};
    const uint8_t nop[]={255,TELNETTY_NOP};
    size_t at=0;
#define EXPECT_BYTES(v, k) do { size_t z=(k); check(z<=actual.n-at&&!memcmp(actual.data+at,(v),z),"wire boundary"); at+=z; } while(0)
    EXPECT_BYTES(pre,sizeof(pre)-1);
    EXPECT_BYTES(offer,sizeof(offer));
    EXPECT_BYTES(marker,sizeof(marker));
    bytes_t* decoded=(bytes_t*)malloc(sizeof(*decoded));
    check(decoded!=NULL,"decoded scratch");
    at+=inflate_one(actual.data+at,actual.n-at,decoded);
    expected.n=0; add_frame(&expected,noise,sizeof(noise),false,0);
    add_frame(&expected,noise,7,true,201); add(&expected,nop,sizeof(nop)); add(&expected,stop,sizeof(stop));
    check(decoded->n==expected.n&&!memcmp(decoded->data,expected.data,expected.n),"first decoded stream exact");
    EXPECT_BYTES(gap,sizeof(gap)-1);
    EXPECT_BYTES(offer,sizeof(offer)); EXPECT_BYTES(marker,sizeof(marker));
    at+=inflate_one(actual.data+at,actual.n-at,decoded);
    expected.n=0; add_frame(&expected,noise,sizeof(noise),false,0);
    check(decoded->n==expected.n&&!memcmp(decoded->data,expected.data,expected.n),"second decoded stream exact");
    EXPECT_BYTES(post,sizeof(post)-1);
    check(at==actual.n,"no duplicate trailer or raw successor");
#undef EXPECT_BYTES
    free(decoded);
    check(telnetty_compression_cleanup(c)==0,"cleanup idempotent");
    telnetty_destroy(c);
}
/* Decode even before FINISH: a drained batch must be visible now, not
 * hidden in zlib until the next send. Exercise tiny wire credit, protocol
 * barriers, ring wrapping and a single prompt after a burst. */
static size_t batch(unsigned limit,size_t wire_cap,unsigned version) {
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c&&telnetty_output_enable(c,wire_cap,1)==0&&
        telnetty_output_flow_configure(c,8,wire_cap-8,1,NULL,NULL)==0&&
        telnetty_output_submit_enable(c,NULL,1001,64,NULL,NULL)==0,"batch setup");
    check(telnetty_output_submit_batch(c,0)<0&&telnetty_output_submit_batch(c,65)<0&&
        telnetty_output_submit_batch(c,limit)==0,"batch limit");
    check((version==2?telnetty_enable_mccp2(c,6):telnetty_accept_mccp3(c,6))==0,"batch enable");
    negotiate(c,version,true);
    actual.n=expected.n=0;
    drain(c,&actual,1);
    check(actual.n==8,"batch activation");
    const uint8_t text[]="Space eagle soars! ";
    const uint8_t nop[]={255,TELNETTY_NOP};
    for(unsigned i=0;i<10;++i) {
        for(unsigned j=0;j<12;++j) {
            check(telnetty_output_submit(c,text,sizeof(text)-1).status==TELNETTY_OUTPUT_OK,"batch data");
            add_frame(&expected,text,sizeof(text)-1,false,0);
            if(j==5) {
                check(telnetty_send_command(c,TELNETTY_NOP)==0,"batch protocol boundary");
                add(&expected,nop,sizeof(nop));
            }
            if(j==8) {
                check(telnetty_output_submit_sb(c,201,text,3,TELNETTY_OUTPUT_APPLICATION).status==TELNETTY_OUTPUT_OK,"batch SB boundary");
                add_frame(&expected,text,3,true,201);
            }
        }
        check(telnetty_output_submit_batch(c,limit)<0,"busy batch policy unchanged");
        drain(c,&actual,1);
        check(!c->out_submit->batch_count&&!c->out_submit->record_started,"no hidden batch");
    }
    check(telnetty_output_submit(c,text,3).status==TELNETTY_OUTPUT_OK,"single prompt");
    add_frame(&expected,text,3,false,0); drain(c,&actual,1);
    bytes_t* decoded=(bytes_t*)malloc(sizeof(*decoded));
    check(decoded!=NULL,"batch scratch");
    z_stream z; memset(&z,0,sizeof(z));
    check(inflateInit(&z)==Z_OK,"batch inflate");
    z.next_in=actual.data+8; z.avail_in=(uInt)(actual.n-8);
    z.next_out=decoded->data; z.avail_out=(uInt)sizeof(decoded->data);
    int rc=inflate(&z,Z_SYNC_FLUSH);
    check(rc==Z_OK&&!z.avail_in&&z.total_out==expected.n&&
        !memcmp(decoded->data,expected.data,expected.n),"batch visible before finish");
    inflateEnd(&z);
    size_t bytes=actual.n;
    check(telnetty_compression_submit_finish(c).status==TELNETTY_OUTPUT_OK,"batch finish");
    drain(c,&actual,1);
    check(inflate_one(actual.data+8,actual.n-8,decoded)==actual.n-8&&
        decoded->n==expected.n&&!memcmp(decoded->data,expected.data,expected.n),"batch full stream");
    free(decoded); telnetty_destroy(c);
    return bytes;
}
static void finish_pressure(void) {
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,1,1);
    check(c&&telnetty_output_enable(c,16,1)==0&&
        telnetty_output_flow_configure(c,8,8,1,NULL,NULL)==0&&
        telnetty_output_submit_enable(c,NULL,62,19,NULL,NULL)==0,"finish pressure setup");
    check(telnetty_enable_mccp2(c,6)==0,"finish pressure enable");
    negotiate(c,2,true); /* WILL (11 logical bytes) + START (8). */
    for(unsigned i=0;i<4;++i)
        check(telnetty_send_command(c,TELNETTY_NOP)==0,"fill protocol credit");
    size_t before=telnetty_output_submit_pending(c);
    telnetty_submit_result_t r=telnetty_compression_submit_finish(c);
    check(r.status==TELNETTY_OUTPUT_WOULD_BLOCK && r.needed==8 &&
        c->out_submit->tail_codec==86 && telnetty_output_submit_pending(c)==before &&
        !telnetty_output_failed(c),"finish rejection atomic");
    actual.n=0; drain(c,&actual,1);
    check(telnetty_compression_submit_finish(c).status==TELNETTY_OUTPUT_OK,"finish after credit");
    drain(c,&actual,1);
    bytes_t* decoded=(bytes_t*)malloc(sizeof(*decoded));
    check(decoded!=NULL,"decoded scratch");
    const uint8_t expect[]={255,TELNETTY_NOP,255,TELNETTY_NOP,255,TELNETTY_NOP,255,TELNETTY_NOP};
    check(inflate_one(actual.data+8,actual.n-8,decoded)==actual.n-8 &&
        decoded->n==sizeof(expect)&&!memcmp(decoded->data,expect,sizeof(expect)),"finish pressure intact");
    free(decoded); telnetty_destroy(c);
}

/* Exercise actual wrap of a compressed record and OOM after deflate has
 * already produced some bytes, not merely failure before a transition. */
static void wrap_and_partial_oom(void) {
    uint8_t ring[97],data[45];
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,16,1);
    check(c&&telnetty_output_enable(c,31,16)==0&&
        telnetty_output_flow_configure(c,8,20,2,NULL,NULL)==0&&
        telnetty_output_submit_enable(c,ring,sizeof(ring),32,NULL,NULL)==0,"wrap setup");
    check(telnetty_enable_mccp2(c,6)==0,"wrap enable");
    negotiate(c,2,true);
    actual.n=expected.n=0;
    drain(c,&actual,3);
    uint32_t seed=936;
    bool wrapped=false;
    for(unsigned j=0;j<200;++j) {
        for(size_t k=0;k<sizeof(data);++k) data[k]=(uint8_t)rng(&seed);
        size_t len=30u+j%15u;
        size_t start=c->out_submit->head;
        telnetty_submit_result_t r=telnetty_output_submit(c,data,len);
        check(r.status==TELNETTY_OUTPUT_OK,"wrap submit");
        size_t payload_start=(start+TELNETTY__SUBMIT_HEADER)%sizeof(ring);
        if(payload_start+r.encoded_bytes>sizeof(ring)) wrapped=true;
        add_frame(&expected,data,len,false,0);
        drain(c,&actual,2);
    }
    check(wrapped,"compressed payload straddled ring");
    check(telnetty_compression_submit_finish(c).status==TELNETTY_OUTPUT_OK,"wrap finish");
    drain(c,&actual,1);
    bytes_t* decoded=(bytes_t*)malloc(sizeof(*decoded));
    check(decoded!=NULL,"decoded scratch");
    check(inflate_one(actual.data+8,actual.n-8,decoded)==actual.n-8 &&
        decoded->n==expected.n&&!memcmp(decoded->data,expected.data,expected.n),"wrapped compressed record exact");
    telnetty_destroy(c);

    c=telnetty_create_compact(NULL,NULL,16,1);
    check(c&&telnetty_output_enable(c,4096,16)==0&&
        telnetty_output_flow_configure(c,128,3000,100,NULL,NULL)==0&&
        telnetty_output_submit_enable(c,NULL,8192,128,NULL,NULL)==0,"partial OOM setup");
    check(telnetty_enable_mccp2(c,6)==0,"partial OOM enable");
    negotiate(c,2,true);
    actual.n=expected.n=0; drain(c,&actual,5);
    uint8_t noise[3000];
    for(size_t k=0;k<sizeof(noise);++k) noise[k]=(uint8_t)rng(&seed);
    check(telnetty_output_submit(c,noise,sizeof(noise)).status==TELNETTY_OUTPUT_OK,"partial OOM data");
    fail_resize=1;
    telnetty_output_result_t p=telnetty_output_pump(c);
    check(p.status==TELNETTY_OUTPUT_NO_MEMORY&&p.wire_bytes>0&&!fail_resize&&
        telnetty_output_submit_pending(c)>0&&!telnetty_output_failed(c),"partial OOM leaves accepted continuation");
    add_frame(&expected,noise,sizeof(noise),false,0);
    drain(c,&actual,31);
    check(telnetty_compression_submit_finish(c).status==TELNETTY_OUTPUT_OK,"partial OOM finish");
    drain(c,&actual,17);
    check(inflate_one(actual.data+8,actual.n-8,decoded)==actual.n-8 &&
        decoded->n==expected.n&&!memcmp(decoded->data,expected.data,expected.n),"partial OOM no replay or loss");
    free(decoded);
    telnetty_destroy(c);
}
#endif
int main(void) {
    plain();
#ifdef TELNETTY_HAVE_ZLIB
    compressed(2,16); compressed(3,17); compressed(2,67); compressed(3,127);
    finish_pressure(); wrap_and_partial_oom();
    check(batch(8,67,2)<batch(1,67,2),"batch reduces wire bytes");
    (void)batch(8,16,2); (void)batch(2,17,3);
#else
    (void)compression_alloc;
#endif
    puts("submit: fixed/ring FIFO, logical waiter, stalls, MCCP start/finish/restart and one-byte writer OK");
    return 0;
}
