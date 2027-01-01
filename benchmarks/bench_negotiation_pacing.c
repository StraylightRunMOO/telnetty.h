/* Real Telnetty parser + synthetic, deterministic virtual transport.
 * Each simulated ms, cap transmitted/received bytes. Cloud benchmark
 * cannot supply real client captures: these are explicit hypotheses,
 * not representative Mudlet/TinTin++/ESCapade traces.
 * cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
 *    -Iinclude benchmarks/bench_negotiation_pacing.c -o bench_pacing */
#define _POSIX_C_SOURCE 200809L
#define TELNETTY_IMPLEMENTATION
#include "telnetty_core.h"
#include "telnetty_pacing.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { REQUESTS=16, ESSENTIAL=4, TRIALS=31, HORIZON=1500, NONE=65535 };
enum { EV_REPLY, EV_SB };
typedef struct {
    const char* name;
    unsigned rtt, jitter, rx, tx, follows, payload, bg_count, bg_gap, bg_payload, iac_rate;
} profile_t;
typedef struct { unsigned due, opt, bytes, kind; bool sent; } packet_t;
typedef struct {
    packet_t packets[256]; size_t count;
    uint8_t fifo[32768]; size_t head, tail;
    uint8_t outgoing[3]; unsigned out_len;
    unsigned controls, failures;
} sim_t;
typedef struct {
    unsigned ready, settled, finish, rx_peak, tx_peak, rate_failed;
    unsigned sent, completed;
} result_t;

static void require(bool ok,const char* msg) {
    if(!ok) { fprintf(stderr,"benchmark invariant: %s\n",msg); exit(2); }
}
static void event(telnetty_context_t* c,telnetty_event_type_t ev,
    const telnetty_event_data_union_t* d,void* ud) {
    (void)c;
    sim_t* s=(sim_t*)ud;
    if(ev==TELNETTY_EVENT_SB || ev==TELNETTY_EVENT_IAC) ++s->controls;
    if(ev==TELNETTY_EVENT_ERROR && d->error.code==TELNETTY_ERR_RATE_LIMIT) ++s->failures;
}
static uint32_t mix(uint32_t x) {
    x^=x>>16; x*=UINT32_C(0x7feb352d); x^=x>>15; x*=UINT32_C(0x846ca68b); return x^(x>>16);
}
static void packet(sim_t* s,unsigned due,unsigned opt,unsigned bytes,unsigned kind) {
    require(s->count<sizeof(s->packets)/sizeof(s->packets[0]),"packet capacity");
    packet_t p={due,opt,bytes,kind,false}; s->packets[s->count++]=p;
}
static void append(sim_t* s,uint8_t b) {
    require(s->tail<sizeof(s->fifo),"rx capacity"); s->fifo[s->tail++]=b;
}
static void deliver_due(sim_t* s,unsigned now) {
    for(size_t i=0;i<s->count;++i) {
        packet_t* p=&s->packets[i];
        if(p->sent || p->due>now) continue;
        p->sent=true; append(s,255);
        if(p->kind==EV_REPLY) { append(s,TELNETTY_WILL); append(s,(uint8_t)p->opt); }
        else {
            append(s,TELNETTY_SB); append(s,(uint8_t)p->opt);
            for(unsigned j=0;j<p->bytes;++j) append(s,'x');
            append(s,255); append(s,TELNETTY_SE);
        }
    }
}
static bool all_delivered(const sim_t* s) {
    if(s->head!=s->tail) return false;
    for(size_t i=0;i<s->count;++i) if(!s->packets[i].sent) return false;
    return true;
}
static void send_wire(sim_t* s,telnetty_context_t* c,const profile_t* p,
    unsigned now,unsigned seed) {
    unsigned allowance=p->tx;
    while(allowance) {
        telnetty_output_view_t v;
        int rc=telnetty_output_acquire(c,&v); require(rc>=0,"acquire");
        if(!rc) break;
        size_t n=v.length<allowance?v.length:allowance;
        for(size_t i=0;i<n;++i) {
            s->outgoing[s->out_len++]=v.data[i];
            if(s->out_len==3u) {
                require(s->outgoing[0]==255 && s->outgoing[1]==TELNETTY_DO,"outgoing negotiation");
                unsigned opt=s->outgoing[2];
                unsigned due=now+p->rtt+mix(seed+opt*UINT32_C(997))%(p->jitter+1u);
                packet(s,due,opt,0,EV_REPLY);
                for(unsigned j=0;j<p->follows;++j)
                    packet(s,due+1u+j,opt,p->payload,EV_SB);
                s->out_len=0;
            }
        }
        require(telnetty_output_consume(c,&v,n)==0,"consume");
        allowance-=(unsigned)n;
    }
}
static result_t simulate(const profile_t* p,telnetty_pace_mode_t mode,
    unsigned seed,uint16_t threshold,uint16_t half_life,uint16_t pause) {
    uint8_t a[128],b[128],sb[256];
    sim_t s={0}; result_t r={NONE,NONE,NONE,0,0,0,0,0};
    bool done[REQUESTS]={false};
    telnetty_context_t* c=telnetty_create_fixed(event,&s,a,b,sizeof(a),sb,sizeof(sb));
    require(c!=NULL,"context");
    telnetty_set_negotiation_timeout(c,1000);
    telnetty_set_rate_limit(c,65536,p->iac_rate);
    require(telnetty_receive_credit_configure(c,REQUESTS)==0,"receive credit");
    telnetty_pacer_t pacer;
    const telnetty_pace_config_t config={mode,4,REQUESTS,half_life,threshold,pause};
    require(telnetty_pacer_init(&pacer,&config,0)==0,"pacer init");
    for(unsigned j=0;j<p->bg_count;++j)
        packet(&s,j*p->bg_gap,200u,p->bg_payload,EV_SB);

    for(unsigned now=0;now<=HORIZON;++now) {
        telnetty_tick(c,now);
        deliver_due(&s,now);
        size_t backlog=s.tail-s.head;
        if(backlog>r.rx_peak) r.rx_peak=(unsigned)backlog;
        size_t n=backlog<p->rx?backlog:p->rx;
        s.controls=0;
        bool failed=n && telnetty_process(c,s.fifo+s.head,n)<0;
        if(failed) {
            r.rate_failed=s.failures;
            require(r.rate_failed==1,"unexpected parse error");
        } else s.head+=n;
        unsigned completed=0;
        for(unsigned i=0;i<r.sent;++i) {
            telnetty_option_t* opt=c->options[32u+i];
            if(!done[i] && opt && opt->him==TELNETTY_Q_YES) {
                done[i]=true; ++completed; ++r.completed;
            }
        }
        bool ready=true;
        for(unsigned i=0;i<ESSENTIAL;++i) if(!done[i]) ready=false;
        if(ready && r.ready==NONE) r.ready=now;
        if(r.completed==REQUESTS && r.settled==NONE) r.settled=now;
        if(failed) break;
        if(r.settled!=NONE && all_delivered(&s)) { r.finish=now; break; }
        /* Local measurements only: filled read quantum or output pressure.
         * The simulator's hidden remote backlog is NEVER a policy input. */
        bool pressure=n==p->rx || telnetty_output_pending(c)>=96u;
        telnetty_pacer_observe(&pacer,now,(uint16_t)completed,(uint16_t)s.controls,pressure);
        size_t hard=telnetty_output_credit(c)/3u;
        size_t pending=REQUESTS-r.sent;
        if(hard>pending) hard=pending;
        size_t reply_slots=REQUESTS-telnetty_receive_reply_credit(c);
        if(hard>reply_slots) hard=reply_slots;
        uint16_t outstanding=(uint16_t)(r.sent-r.completed);
        /* Readiness fallback is caller policy. Near 400 ms, bypass only
         * the soft predictive gate; no hard limit or window is bypassed. */
        bool urgent=r.ready==NONE && now>=360u;
        telnetty_pace_decision_t d=telnetty_pacer_budget(&pacer,now,outstanding,(uint16_t)hard,urgent);
        for(unsigned i=0;i<d.count;++i) {
            require(telnetty_send_option(c,TELNETTY_DO,(uint8_t)(32u+r.sent))==0,"send admission");
            ++r.sent;
        }
        telnetty_pacer_sent(&pacer,now,d.count);
        size_t tx=telnetty_output_pending(c);
        if(tx>r.tx_peak) r.tx_peak=(unsigned)tx;
        send_wire(&s,c,p,now,seed);
    }
    telnetty_destroy(c);
    return r;
}
static int cmp(const void* a,const void* b) {
    unsigned x=*(const unsigned*)a,y=*(const unsigned*)b;
    return (x>y)-(x<y);
}
static unsigned median(unsigned* a,unsigned n) {
    if(!n) return NONE;
    qsort(a,n,sizeof(*a),cmp); return a[n/2u];
}
static const char* names[]={"eager","fixed","aimd","hawkes"};
static void summarize(const profile_t* p,telnetty_pace_mode_t m,
    uint16_t threshold,uint16_t half_life,uint16_t pause) {
    unsigned ready[TRIALS],settled[TRIALS],finish[TRIALS],rx[TRIALS],tx[TRIALS];
    unsigned nr=0,ns=0,nf=0,rate=0;
    for(unsigned t=0;t<TRIALS;++t) {
        result_t r=simulate(p,m,1009u+t*313u,threshold,half_life,pause);
        if(r.ready!=NONE) ready[nr++]=r.ready;
        if(r.settled!=NONE) settled[ns++]=r.settled;
        if(r.finish!=NONE) finish[nf++]=r.finish;
        rx[t]=r.rx_peak; tx[t]=r.tx_peak; rate+=r.rate_failed;
    }
    printf("%-13s %-7s ready=%2u/%u:%5u all=%2u/%u:%5u drain=%2u/%u:%5u rxpeak=%5u txpeak=%3u ratefail=%2u/%u\n",
        p->name,names[m],nr,TRIALS,median(ready,nr),ns,TRIALS,median(settled,ns),
        nf,TRIALS,median(finish,nf),median(rx,TRIALS),median(tx,TRIALS),rate,TRIALS);
}
static double sec(void) {
    struct timespec t; require(clock_gettime(CLOCK_MONOTONIC,&t)==0,"clock");
    return (double)t.tv_sec+(double)t.tv_nsec*1e-9;
}
static void policy_cost(telnetty_pace_mode_t mode) {
    telnetty_pacer_t p;
    const telnetty_pace_config_t c={mode,4,REQUESTS,16,4,12};
    require(telnetty_pacer_init(&p,&c,0)==0,"cost init");
    uint16_t pending=0; uint64_t checksum=0; enum { LOOPS=5000000 };
    double start=sec();
    for(uint64_t i=0;i<LOOPS;++i) {
        uint16_t done=pending?1u:0u;
        pending=(uint16_t)(pending-done);
        telnetty_pacer_observe(&p,i,done,(i%13u)==0u?6u:0u,(i%39u)==0u);
        telnetty_pace_decision_t d=telnetty_pacer_budget(&p,i,pending,16,false);
        pending=(uint16_t)(pending+d.count);
        telnetty_pacer_sent(&p,i,d.count);
        checksum+=pending+d.effective_window;
    }
    double elapsed=sec()-start;
    printf("cost %-7s %.2f ns/observe+decision checksum=%llu bytes=%zu\n",names[mode],
        elapsed*1e9/LOOPS,(unsigned long long)checksum,sizeof(p));
}
int main(void) {
    const profile_t profiles[]={
        {"quiet",12,4,64,64,0,0,0,1,0,100},
        {"clustered",18,5,64,16,2,48,8,2,32,100},
        {"busy-attach",18,8,48,9,2,48,20,2,64,100},
        {"rate-tight",20,8,48,9,1,32,12,3,32,40},
        {"high-rtt",80,15,64,16,1,32,0,1,0,100}
    };
    for(size_t i=0;i<sizeof(profiles)/sizeof(profiles[0]);++i)
        for(int m=0;m<4;++m) summarize(&profiles[i],(telnetty_pace_mode_t)m,4,16,12);
    /* Sensitivity, not a tuned winner: shorter-memory/light, default,
     * and longer-memory/strong gate. Same seed set across variants. */
    const uint16_t variants[][3]={{8,8,4},{4,16,12},{2,32,16}};
    for(size_t j=0;j<sizeof(variants)/sizeof(variants[0]);++j) {
        printf("sensitivity threshold=%u half_life=%u pause=%u ms\n",
            (unsigned)variants[j][0],(unsigned)variants[j][1],(unsigned)variants[j][2]);
        for(size_t i=1;i<4;++i)
            summarize(&profiles[i],TELNETTY_PACE_HAWKES,variants[j][0],variants[j][1],variants[j][2]);
    }
    for(unsigned j=0;j<5;++j)
        for(int m=0;m<4;++m) policy_cost((telnetty_pace_mode_t)m);
    return 0;
}
