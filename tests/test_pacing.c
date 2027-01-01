#include "telnetty_pacing.h"
#include <stdio.h>
#include <stdlib.h>
static void check(bool ok,const char* msg) {
    if(!ok) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); }
}
static telnetty_pacer_t setup(telnetty_pace_mode_t mode) {
    telnetty_pacer_t p;
    const telnetty_pace_config_t c={mode,4,16,16,4,12};
    check(telnetty_pacer_init(&p,&c,0)==0,"init");
    return p;
}
static void basic(void) {
    telnetty_pacer_t p=setup(TELNETTY_PACE_EAGER);
    check(telnetty_pacer_budget(&p,0,0,16,false).count==16,"eager");
    check(telnetty_pacer_budget(&p,0,9,2,false).count==2,"hard gate");
    check(!telnetty_pacer_budget(&p,0,16,16,true).count,"hard max urgent");
    p=setup(TELNETTY_PACE_FIXED);
    telnetty_pacer_observe(&p,2,10,8,true);
    check(telnetty_pacer_budget(&p,2,0,16,false).count==4,"fixed unaffected");
    check(!telnetty_pacer_budget(&p,2,4,16,true).count,"fixed urgent");
    p=setup(TELNETTY_PACE_AIMD);
    telnetty_pacer_observe(&p,0,4,0,false);
    check(p.window==5,"AI");
    telnetty_pacer_observe(&p,1,0,0,true);
    check(p.window==2,"MD");
    telnetty_pacer_observe(&p,2,2,0,true);
    check(p.window==2,"cooldown");
    telnetty_pacer_observe(&p,17,0,0,true);
    check(p.window==1,"MD floor");
    telnetty_pacer_observe(&p,18,1,0,false);
    check(p.window==2,"recovery");
}
static void hawkes(void) {
    telnetty_pacer_t p=setup(TELNETTY_PACE_HAWKES);
    check(telnetty_pacer_budget(&p,0,0,16,false).count==4,"quiet start");
    telnetty_pacer_observe(&p,0,0,8,false);
    check(p.excitation_q16==8u*65536u,"excitation");
    telnetty_pace_decision_t d=telnetty_pacer_budget(&p,0,0,16,false);
    check(!d.count && d.timed_retry && d.retry_at_ms==4,"high defers");
    check(telnetty_pacer_budget(&p,4,0,0,true).count==0,"urgent hard gate");
    check(telnetty_pacer_budget(&p,4,0,16,true).count==4,"urgent bypass");
    check(telnetty_pacer_budget(&p,12,0,16,false).count==1,"bounded hold");
    telnetty_pacer_sent(&p,12,1);
    check(!telnetty_pacer_budget(&p,12,0,16,false).count,"successful send renew");
    telnetty_pacer_sent(&p,13,0);
    check(p.last_sent_ms==12,"failed send doesn't renew");
    telnetty_pacer_budget(&p,11,0,16,false); check(p.now_ms==12,"backward clamp");
    d=telnetty_pacer_budget(&p,64,0,16,false);
    check(d.count==4 && p.excitation_q16<4u*65536u,"decay reopens");
    p=setup(TELNETTY_PACE_HAWKES);
    telnetty_pacer_observe(&p,0,4,0,false);
    check(p.excitation_q16==65536u && p.window==5,"reply weight");
    telnetty_pacer_budget(&p,16,0,16,false);
    check(p.excitation_q16==32768u,"half-life");
    telnetty_pacer_budget(&p,UINT64_MAX,0,16,false);
    check(!p.excitation_q16,"long-idle saturation");
    telnetty_pacer_observe(&p,UINT64_MAX,UINT16_MAX,UINT16_MAX,false);
    check(p.excitation_q16==UINT32_MAX,"event saturation");
    d=telnetty_pacer_budget(&p,UINT64_MAX,0,1,false);
    check(d.count==1 && !d.timed_retry,"clock end guard");
}
static uint32_t seed=UINT32_C(0x57892303);
static uint32_t rng(void) { seed^=seed<<13; seed^=seed>>17; seed^=seed<<5; return seed; }
static void model(void) {
    for(int mode=0;mode<4;++mode) {
        telnetty_pacer_t p=setup((telnetty_pace_mode_t)mode);
        uint16_t outstanding=0; uint64_t t=0;
        for(unsigned i=0;i<100000u;++i) {
            uint32_t r=rng(); t+=r%5u;
            uint16_t done=(uint16_t)((r>>8)%(outstanding+1u));
            outstanding=(uint16_t)(outstanding-done);
            telnetty_pacer_observe(&p,t,done,(uint16_t)((r>>16)%12u),(r%11u)==0);
            uint16_t hard=(uint16_t)((r>>24)%17u);
            telnetty_pace_decision_t d=telnetty_pacer_budget(&p,t,outstanding,hard,(r%13u)==0);
            check(d.count<=hard && (!d.count || outstanding+d.count<=p.window) &&
                p.window<=16 && p.window>=1,"model hard invariants");
            check(!d.timed_retry || (d.retry_at_ms>t && !d.count),"model timer");
            outstanding=(uint16_t)(outstanding+d.count);
            telnetty_pacer_sent(&p,t,d.count);
        }
    }
}
int main(void) {
    telnetty_pacer_t p;
    telnetty_pace_config_t bad={TELNETTY_PACE_HAWKES,4,16,13,4,12};
    check(telnetty_pacer_init(&p,&bad,0)==-1,"invalid half life");
    basic(); hawkes(); model();
    puts("pacing: four modes, fixed-point decay, holdoff, AIMD, 400000 scheduling operations OK");
    return 0;
}
