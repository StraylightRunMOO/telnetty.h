/* Isolate MCCP flush grouping with identical submitted bursts in both modes.
 * cc -std=c99 -O3 -march=native -DTELNETTY_HAVE_ZLIB -Wall -Wextra \
 *    -Wpedantic -Werror -Iinclude benchmarks/bench_compression_batch.c -lz -o bench_mccp
 * Report median of five independent streams after 128 warmup frames.
 * Repeated 128-frame corpus; no socket, scheduler or client inflation timed. */
#define _POSIX_C_SOURCE 200809L
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#include "telnetty_compression.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifndef TELNETTY_HAVE_ZLIB
int main(void) { puts("requires zlib"); return 0; }
#else
enum { FRAMES=128, MAX_PAYLOAD=4096, TRIALS=5 };
static uint8_t corpus[FRAMES][MAX_PAYLOAD];
static void require(bool ok) { if(!ok) { fputs("benchmark invariant failed\n",stderr); exit(1); } }
static uint32_t rng(uint32_t* x) { *x^=*x<<13; *x^=*x>>17; *x^=*x<<5; return *x; }
static double seconds(void) {
    struct timespec t; require(clock_gettime(CLOCK_MONOTONIC,&t)==0);
    return (double)t.tv_sec+(double)t.tv_nsec*1e-9;
}
static size_t drain(telnetty_context_t* c,unsigned mode) {
    if(mode==3) require(telnetty_output_pump(c).status==TELNETTY_OUTPUT_OK);
    size_t n=telnetty_output_pending(c);
    if(mode) {
        telnetty_output_view_t v;
        int rc=telnetty_output_acquire(c,&v); require(rc>=0);
        if(rc) require(v.length==n && telnetty_output_consume(c,&v,n)==0);
    } else require(telnetty_flush(c)==0);
    return n;
}
static void fill(size_t size,unsigned pattern) {
    uint32_t seed=1234567;
    const char line[]="The space eagle soars, wings spread over the city. ";
    for(size_t i=0;i<FRAMES;++i) for(size_t j=0;j<size;++j) {
        uint32_t x=rng(&seed);
        corpus[i][j]=pattern==0?(uint8_t)line[(j+i)% (sizeof(line)-1)]:
            pattern==1?(uint8_t)x:(j%8==0?255:(uint8_t)(x&127u));
    }
}
static double run(size_t len,unsigned group,unsigned burst,size_t count,size_t* wire) {
    telnetty_context_t* c=telnetty_create_compact(NULL,NULL,16384,1);
    require(c!=NULL);
    require(telnetty_output_enable(c,65536,16384)==0);
    require(telnetty_output_flow_configure(c,4096,60000,8192,NULL,NULL)==0);
    require(telnetty_output_submit_enable(c,NULL,65536,4096,NULL,NULL)==0);
    require(telnetty_output_submit_batch(c,group)==0);
    require(telnetty_enable_mccp2(c,6)==0);
    const uint8_t accept[]={255,253,86};
    require(telnetty_process(c,accept,sizeof(accept))==(int)sizeof(accept));
    (void)drain(c,3);
    for(size_t i=0;i<FRAMES;++i) {
        require(telnetty_send(c,corpus[i],len)>=0);
        if((i+1)%burst==0) (void)drain(c,3);
    }
    *wire=0;
    double start=seconds();
    for(size_t i=0;i<count;++i) {
        require(telnetty_send(c,corpus[i%FRAMES],len)>=0);
        if((i+1)%burst==0) *wire+=drain(c,3);
    }
    double elapsed=seconds()-start;
    require(telnetty_compression_cleanup(c)==0);
    (void)drain(c,3);
    telnetty_destroy(c);
    return elapsed*1e9/(double)count;
}
static int cmp(const void* a,const void* b) {
    double x=*(const double*)a,y=*(const double*)b;
    return x<y?-1:(x>y?1:0);
}
int main(void) {
    const size_t sizes[]={64,512};
    const unsigned bursts[]={1,4,16};
    const char* patterns[]={"text","random","IAC-heavy"};
    printf("zlib %s; median of %d runs; level 6\n",zlibVersion(),TRIALS);
    puts("payload pattern burst group ns/frame wire/input");
    for(size_t k=0;k<sizeof(sizes)/sizeof(sizes[0]);++k) {
        size_t n=sizes[k],count=4096;
        for(unsigned p=0;p<3;++p) {
            fill(n,p);
            for(unsigned b=0;b<3;++b) {
                unsigned burst=bursts[b];
                double times[2][TRIALS]; size_t wire[2]={0,0};
                for(unsigned t=0;t<TRIALS;++t) for(unsigned j=0;j<2;++j) {
                    unsigned m=(j+t)%2;
                    times[m][t]=run(n,m?16:1,burst,count,&wire[m]);
                }
                for(unsigned m=0;m<2;++m) {
                    qsort(times[m],TRIALS,sizeof(times[m][0]),cmp);
                    printf("%zu %s %u %u %.0f %.4f\n",n,patterns[p],burst,m?16:1,
                        times[m][TRIALS/2],(double)wire[m]/((double)n*(double)count));
                    fflush(stdout);
                }
            }
        }
    }
    return 0;
}
#endif
