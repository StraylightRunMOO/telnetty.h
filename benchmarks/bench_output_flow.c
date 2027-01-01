/* Simulated short writes, polling on every ack versus one-shot credit.
 * Same FIFO policy in both cases; no sockets, scheduler, or syscalls
 * inside the timed loop except the two monotonic clock reads.
 * cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
 *   -Iinclude benchmarks/bench_output_flow.c -o bench_output_flow */
#define _POSIX_C_SOURCE 200809L
#define TELNETTY_IMPLEMENTATION
#include "telnetty_core.h"
#include <time.h>
#include <stdio.h>
#include <stdlib.h>

enum { CAP=65536, RESERVE=4096, HIGH=49152, LOW=16384, CHUNK=1024, FRAMES=65536 };
typedef struct { bool ready; size_t wakes; } notifier_t;
static void notice(telnetty_context_t* c,unsigned events,void* ud) {
    (void)c;
    notifier_t* n=(notifier_t*)ud;
    if(events&TELNETTY_OUTPUT_WRITABLE) { n->ready=true; ++n->wakes; }
}
static double seconds(void) {
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t)) exit(2);
    return (double)t.tv_sec+(double)t.tv_nsec*1e-9;
}
static void run(size_t quantum,bool event) {
    uint8_t a[CAP],b[CAP],sb[32],data[CHUNK]; memset(data,'x',sizeof(data));
    notifier_t n={true,0};
    telnetty_context_t* c=telnetty_create_fixed(NULL,NULL,a,b,CAP,sb,sizeof(sb));
    if(!c || telnetty_output_flow_configure(c,RESERVE,HIGH,LOW,notice,&n)<0) exit(2);
    size_t sent=0,acks=0,attempts=0,blocked=0,control=0,wire=0,peak=0;
    double start=seconds();
    while(sent<FRAMES || telnetty_output_pending(c)) {
        if(!event || n.ready) {
            while(sent<FRAMES) {
                ++attempts;
                telnetty_output_result_t r=telnetty_output_send(c,data,sizeof(data));
                if(r.status==TELNETTY_OUTPUT_OK) { ++sent; continue; }
                if(r.status!=TELNETTY_OUTPUT_WOULD_BLOCK) exit(2);
                ++blocked;
                if(event) {
                    n.ready=false;
                    if(telnetty_output_arm(c,r.needed)!=0) exit(2);
                }
                break;
            }
        }
        if(acks%128u==0u && sent<FRAMES) {
            if(telnetty_send_command(c,TELNETTY_NOP)<0) exit(2);
            ++control;
        }
        size_t pending=telnetty_output_pending(c);
        if(pending>peak) peak=pending;
        telnetty_output_view_t v;
        if(telnetty_output_acquire(c,&v)!=1) exit(2);
        size_t count=v.length<quantum?v.length:quantum;
        wire+=count; ++acks;
        if(telnetty_output_consume(c,&v,count)<0) exit(2);
    }
    double elapsed=seconds()-start;
    if(wire!=sent*CHUNK+control*2u || peak>CAP) exit(2);
    printf("%zu %-7s %.3f GB/s attempts=%zu blocked=%zu wakes=%zu acks=%zu control=%zu peak=%zu\n",
        quantum,event?"edge":"poll",(double)wire/elapsed/1e9,attempts,blocked,n.wakes,acks,control,peak);
    telnetty_destroy(c);
}
int main(void) {
    const size_t quantum[]={64,512,4096};
    for(size_t i=0;i<sizeof(quantum)/sizeof(quantum[0]);++i)
        for(unsigned j=0;j<5;++j) { run(quantum[i],false); run(quantum[i],true); }
    return 0;
}
