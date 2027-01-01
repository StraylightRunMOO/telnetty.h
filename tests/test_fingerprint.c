/* Self-reported compatibility identity and sanitized synthetic replay.
 * No external endpoints or real client captures. */
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_OPTIONS_IMPLEMENTATION
#define TELNETTY_MUD_IMPLEMENTATION
#define TELNETTY_TERMINAL_IMPLEMENTATION
#include "telnetty_fingerprint.h"
#include <stdio.h>
#include <stdlib.h>
static void check(bool pass,const char* msg) {
    if(!pass) { fprintf(stderr,"FAIL: %s\n",msg); exit(1); }
}
static int hello(telnetty_fingerprint_state_t* f,const char* p) {
    return telnetty_fingerprint_observe_gmcp(f,(const uint8_t*)p,strlen(p));
}
static void direct(void) {
    telnetty_fingerprint_state_t a,b;
    check(!telnetty_fingerprint_init(&a,NULL,0)&&!telnetty_fingerprint_init(&b,NULL,0),"init");
    check(telnetty_fingerprint_observe_ttype(&a,"XTERM",5)==0,"generic term unknown");
    check(telnetty_fingerprint_observe_ttype(&a,"MUDLETISH",9)==0,"boundary");
    check(telnetty_fingerprint_observe_ttype(&a,"MUDLET 4.17",11)==1,"identity");
    check(a.current.type==TELNETTY_CLIENT_MUDLET&&!strcmp(a.current.version,"4.17"),"version");
    check(!b.current.type,"independent contexts");
    check(hello(&a,"Core.Hello {\"Version\":\"4.17\",\"clie\\u006et\":\"Mudlet\",\"extra\":[1,-2.3e-4,{\"q\":true},null]}")==1,"GMCP corroboration");
    check(a.current.confidence==TELNETTY_FINGERPRINT_CORROBORATED,"corroborated");
    uint64_t gen=a.generation;
    check(hello(&a,"Core.Hello {\"client\":\"Mudlet\",\"version\":\"4.17\"}")==0&&a.generation==gen,"idempotent");
    check(hello(&a,"Client.GUI {\"client\":\"Beip\"}")==0,"not Core.Hello");
    check(hello(&a,"Core.HelloExtra {\"client\":\"Beip\"}")==0,"exact package");
    const char* bad[]={
        "Core.Hello {}", "Core.Hello {\"client\":\"Mudlet\",\"CLIENT\":\"Beip\"}",
        "Core.Hello {\"client\":\"Mudlet\\u0000\"}", "Core.Hello {\"client\":\"Mudlet\",}",
        "Core.Hello {\"client\":\"Mudlet\"} trailing",
        "Core.Hello {\"client\":\"Mudlet\",\"foo\":01}",
        "Core.Hello {\"client\":\"Mudlet\",\"foo\":[[[[[[[[[[0]]]]]]]]]]}",
        "Core.Hello {\"client\":false}", "Core.Hello {\"client\":\"Mudlet\",\"version\":\"\\uD800\"}"
    };
    for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);++i)
        check(hello(&a,bad[i])<0&&a.generation==gen,"malformed atomic");
    check(hello(&a,"Core.Hello {\"client\":\"Beip\",\"version\":\"123\"}")==1&&
        a.current.confidence==TELNETTY_FINGERPRINT_CONFLICTING&&!a.current.type,"conflict abstains");
    check(telnetty_fingerprint_observe_ttype(&a,NULL,0)==1&&a.current.type==TELNETTY_CLIENT_BEIPMU,"refusal clears");
    check(!strcmp(a.current.name,"BeipMU"),"documented Beip alias");
    check(hello(&b,"Core.Hello {\"client\":\"NewClient\",\"version\":\"1\"}")==1&&b.current.type==TELNETTY_CLIENT_OTHER,"unknown explicit identity");
    check(telnetty_fingerprint_observe_hello(&b,NULL,0,NULL,0)==1&&!b.current.type,"clear");
    const telnetty_fingerprint_alias_t aliases[]={{"Example Client",TELNETTY_CLIENT_ESCAPADE,"Example"}};
    check(!telnetty_fingerprint_init(&b,aliases,1),"custom registry");
    check(telnetty_fingerprint_observe_ttype(&b,"Example Client v3",17)==1&&b.current.type==TELNETTY_CLIENT_ESCAPADE,"custom alias");
    char too_long[128]; memset(too_long,'a',sizeof(too_long)); gen=b.generation;
    check(telnetty_fingerprint_observe_ttype(&b,too_long,sizeof(too_long))<0&&b.generation==gen,"reject truncation");
    check(telnetty_fingerprint_observe_ttype(&b,"a\0b",3)<0,"embedded NUL");
    /* Random bounded input lengths; accepted data always NUL-terminated. */
    uint32_t x=1234567;
    uint8_t payload[1024];
    memcpy(payload,"Core.Hello ",11);
    for(unsigned i=0;i<20000;++i) {
        x^=x<<13; x^=x>>17; x^=x<<5;
        size_t n=11u+(x%1014u);
        for(size_t k=11;k<n;++k) { x^=x<<13;x^=x>>17;x^=x<<5;payload[k]=(uint8_t)x; }
        (void)telnetty_fingerprint_observe_gmcp(&b,payload,n);
        check(memchr(b.current.name,0,sizeof(b.current.name))!=NULL,"bounded result");
    }
}
typedef struct {
    telnetty_fingerprint_state_t fp;
    telnetty_terminal_watch_t watch;
    unsigned gmcp_events;
} owner_t;
static void term(telnetty_context_t* c,const telnetty_terminal_snapshot_t* t,
    uint32_t mask,uint64_t gen,void* u) {
    (void)c;(void)mask;(void)gen;
    owner_t* o=(owner_t*)u;
    check(telnetty_fingerprint_observe_terminal(&o->fp,t)>=0,"terminal observation");
}
static void event(telnetty_context_t* c,telnetty_event_type_t ev,
    const telnetty_event_data_union_t* d,void* u) {
    owner_t* o=(owner_t*)u;
    if(ev==TELNETTY_EVENT_SE&&d->sub.option==TELNETTY_TELOPT_GMCP&&
        telnetty_get_option_state(c,TELNETTY_TELOPT_GMCP,true)==TELNETTY_Q_YES) {
        ++o->gmcp_events;
        check(telnetty_fingerprint_observe_gmcp(&o->fp,d->sub.data,d->sub.length)>=0,"wire hello");
    }
}
static void feed(telnetty_context_t* c,const uint8_t* p,size_t n,size_t chunk) {
    while(n) {
        size_t k=n<chunk?n:chunk;
        check(telnetty_process(c,p,k)==(int)k,"fragmented process");
        p+=k;n-=k;
    }
}
static void sb(telnetty_context_t* c,uint8_t opt,const char* p,bool ttype,size_t chunk) {
    uint8_t buf[256]; size_t n=strlen(p);
    check(n+6u<=sizeof(buf),"fixture capacity");
    size_t at=0;
    buf[at++]=255;buf[at++]=250;buf[at++]=opt;
    if(ttype) buf[at++]=0;
    memcpy(buf+at,p,n);at+=n;buf[at++]=255;buf[at++]=240;
    feed(c,buf,at,chunk);
}
static void replay(size_t chunk,bool gmcp_first) {
    owner_t o; memset(&o,0,sizeof(o));
    check(!telnetty_fingerprint_init(&o.fp,NULL,0),"fixture init");
    telnetty_context_t* c=telnetty_create(event,&o);
    check(c&&telnetty_enable_mtts_server(c)==0&&telnetty_enable_gmcp(c,NULL,NULL)==0&&
        telnetty_terminal_watch(c,&o.watch,term,&o)==0,"fixture owner");
    const uint8_t tt[]={255,251,24},gm[]={255,253,201},stop[]={255,252,24};
    const char* h="Core.Hello {\"client\":\"Mudlet\",\"version\":\"4.17\"}";
    feed(c,gm,sizeof(gm),chunk);
    if(gmcp_first) sb(c,201,h,false,chunk);
    feed(c,tt,sizeof(tt),chunk);
    sb(c,24,"MUDLET 4.17",true,chunk);
    sb(c,24,"XTERM",true,chunk);
    sb(c,24,"MTTS 269",true,chunk);
    if(!gmcp_first) sb(c,201,h,false,chunk);
    check(o.fp.current.type==TELNETTY_CLIENT_MUDLET&&
        o.fp.current.confidence==TELNETTY_FINGERPRINT_CORROBORATED&&o.gmcp_events==1,"replay agrees");
    check(o.watch.snapshot.mtts_known&&o.watch.snapshot.mtts_flags==269,"capabilities unchanged");
    uint64_t g=o.fp.generation;
    sb(c,201,h,false,chunk);
    check(o.fp.generation==g,"replay duplicate");
    feed(c,stop,sizeof(stop),chunk);
    check(o.fp.current.confidence==TELNETTY_FINGERPRINT_SELF_REPORTED,"refused TTYPE cleared");
    check(!telnetty_terminal_unwatch(c,&o.watch),"watch preserved");
    telnetty_destroy(c);
}
int main(void) {
    direct();
    for(size_t chunk=1;chunk<=64;++chunk) { replay(chunk,false);replay(chunk,true); }
    printf("fingerprint: 128 fragmented/reordered sessions, 20000 bounded inputs; state=%zu bytes\n",sizeof(telnetty_fingerprint_state_t));
    return 0;
}
