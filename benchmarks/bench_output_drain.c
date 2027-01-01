/* Compare contiguous legacy queue compaction with leased batch drains.
 * No sockets or system calls in the timed region. C99 + POSIX monotonic clock.
 * cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
 *    -Iinclude benchmarks/bench_output_drain.c -o bench_output_drain */
#define _POSIX_C_SOURCE 200809L
#define TELNETTY_IMPLEMENTATION
#include "telnetty_core.h"
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#define BATCH 65536u
#define REPS 256u
static double clock_seconds(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)) exit(2);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static void run(const uint8_t* data,size_t quantum,bool leased) {
    telnetty_context_t* ctx=telnetty_create_compact(NULL,NULL,BATCH,256);
    if(!ctx || (leased && telnetty_output_enable(ctx,BATCH,BATCH)<0)) exit(2);
    size_t checksum=0,acks=0;
    double begin=clock_seconds();
    for(unsigned j=0;j<REPS;++j) {
        if(telnetty_send(ctx,data,BATCH)!=(int)BATCH) exit(2);
        if(leased) {
            telnetty_output_view_t v;
            int rc;
            while((rc=telnetty_output_acquire(ctx,&v))==1) {
                size_t n=v.length<quantum?v.length:quantum;
                checksum+=v.data[0]+v.data[n-1]; ++acks;
                if(telnetty_output_consume(ctx,&v,n)<0) exit(2);
            }
            if(rc<0) exit(2);
        } else {
            telnetty_buffer_t* b=telnetty_get_output_buffer(ctx);
            while(b->length) {
                size_t n=b->length<quantum?b->length:quantum;
                checksum+=b->data[0]+b->data[n-1]; ++acks;
                b->length-=n;
                if(b->length) memmove(b->data,b->data+n,b->length);
            }
        }
    }
    double elapsed=clock_seconds()-begin;
    printf("%zu %s %.3f GB/s %.1f ns/ack checksum=%zu\n",quantum,
        leased?"leased":"compact",(double)BATCH*REPS/elapsed/1e9,
        elapsed*1e9/(double)acks,checksum);
    telnetty_destroy(ctx);
}
int main(void) {
    uint8_t data[BATCH];
    for(size_t i=0;i<BATCH;++i) data[i]=(uint8_t)('a'+i%26u);
    const size_t q[]={64,512,4096,65536};
    for(size_t i=0;i<sizeof(q)/sizeof(q[0]);++i)
        for(unsigned r=0;r<5;++r) { run(data,q[i],false);run(data,q[i],true); }
    return 0;
}
