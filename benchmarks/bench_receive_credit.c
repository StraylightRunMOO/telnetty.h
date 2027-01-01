/* Capability burst acceptance and steady-state cost, with equal strict
 * parser accounting and optional matching reply credits.
 * cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
 *    -Iinclude benchmarks/bench_receive_credit.c -o bench_receive_credit */
#define _POSIX_C_SOURCE 200809L
#define TELNETTY_IMPLEMENTATION
#include "telnetty_core.h"
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
static double sec(void) {
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) exit(2);
    return (double)t.tv_sec+(double)t.tv_nsec*1e-9;
}
static void setup(telnetty_context_t* c,int mode,uint32_t bytes,uint32_t iacs) {
    if(!c) exit(2);
    telnetty_set_negotiation_timeout(c,1000);
    if(mode>=0 && telnetty_receive_credit_configure(c,(uint16_t)mode)<0) exit(2);
    telnetty_set_rate_limit(c,bytes,iacs);
    telnetty_tick(c,0);
}
static void burst(unsigned count,uint16_t cap,uint32_t bytes,uint32_t iacs) {
    uint8_t frames[192];
    telnetty_context_t* c=telnetty_create(NULL,NULL);
    setup(c,cap,bytes,iacs);
    for(unsigned i=0;i<count;++i) {
        if(telnetty_send_option(c,TELNETTY_DO,(uint8_t)i)<0) exit(2);
        frames[3u*i]=255; frames[3u*i+1]=TELNETTY_WILL; frames[3u*i+2]=(uint8_t)i;
    }
    int result=telnetty_process(c,frames,3u*count);
    printf("burst %2u cap %2u base %3u IAC accepted %2llu exempt %2llu byte_tokens %lld iac_tokens %lld %s\n",
        count,cap,iacs,(unsigned long long)c->stats.options_negotiated,
        (unsigned long long)telnetty_receive_reply_used(c),(long long)c->bytes_tokens,
        (long long)c->iac_tokens,result<0?"limit":"complete");
    telnetty_destroy(c);
}
enum { OPTIONS=32, ITERS=100000 };
static void cost(int mode) {
    uint8_t a[512],b[512],sb[64],frames[OPTIONS*3];
    telnetty_context_t* c=telnetty_create_fixed(NULL,NULL,a,b,sizeof(a),sb,sizeof(sb));
    setup(c,mode,UINT32_MAX,UINT32_MAX);
    for(unsigned i=0;i<OPTIONS;++i) {
        if(!telnetty_ensure_option(c,(uint8_t)i)) exit(2);
        frames[3u*i]=255; frames[3u*i+2]=(uint8_t)i;
    }
    double start=sec();
    for(unsigned r=0;r<ITERS;++r) {
        uint8_t cmd=r%2u?TELNETTY_DONT:TELNETTY_DO;
        uint8_t rep=r%2u?TELNETTY_WONT:TELNETTY_WILL;
        for(unsigned i=0;i<OPTIONS;++i) {
            if(telnetty_send_option(c,cmd,(uint8_t)i)<0) exit(2);
            frames[3u*i+1]=rep;
        }
        telnetty_output_view_t v;
        if(telnetty_output_acquire(c,&v)!=1 ||
            telnetty_output_consume(c,&v,v.length)<0) exit(2);
        if(telnetty_process(c,frames,sizeof(frames))!=(int)sizeof(frames)) exit(2);
    }
    double elapsed=sec()-start;
    if(c->stats.options_negotiated!=(uint64_t)ITERS*OPTIONS ||
        telnetty_receive_reply_credit(c)) exit(2);
    printf("cost mode %3d %.2f ns/exchange %.2f M/s used=%llu\n",mode,
        elapsed*1e9/((double)ITERS*OPTIONS),(double)ITERS*OPTIONS/elapsed/1e6,
        (unsigned long long)telnetty_receive_reply_used(c));
    telnetty_destroy(c);
}
/* DATA hot path: all modes have equal rate ceilings, no reply exchanges.
 * Observable data checksum prevents optimizing away the parser dispatch. */
static void data_event(telnetty_context_t* c,telnetty_event_type_t ev,
    const telnetty_event_data_union_t* d,void* ud) {
    (void)c;
    if(ev==TELNETTY_EVENT_DATA) {
        size_t* sum=(size_t*)ud;
        *sum+=d->data.length+d->data.data[0]+d->data.data[d->data.length-1u];
    }
}
static void data_cost(int mode) {
    enum { BLOCK=1024, LOOPS=200000 };
    uint8_t data[BLOCK]; memset(data,'a',sizeof(data)); size_t sum=0;
    telnetty_context_t* c=telnetty_create(data_event,&sum);
    setup(c,mode,UINT32_MAX,UINT32_MAX);
    double start=sec();
    for(unsigned i=0;i<LOOPS;++i) if(telnetty_process(c,data,sizeof(data))!=(int)sizeof(data)) exit(2);
    double elapsed=sec()-start;
    if(sum!=(size_t)LOOPS*(BLOCK+194u)) exit(2);
    printf("data mode %3d %.2f GB/s %.2f ns/block checksum=%zu\n",mode,
        (double)BLOCK*LOOPS/elapsed/1e9,elapsed*1e9/LOOPS,sum);
    telnetty_destroy(c);
}
int main(void) {
    const unsigned counts[]={4,8,16,32,64};
    const uint16_t caps[]={0,4,16,64};
    for(size_t i=0;i<sizeof(counts)/sizeof(counts[0]);++i)
        for(size_t j=0;j<sizeof(caps)/sizeof(caps[0]);++j) burst(counts[i],caps[j],12,4);
    burst(32,0,65536,100); burst(32,32,65536,100);
    for(unsigned j=0;j<5;++j) { cost(-1); cost(0); cost(32); }
    for(unsigned j=0;j<5;++j) { data_cost(-1); data_cost(0); data_cost(32); }
    return 0;
}
