/*
 * Loopback Telnet echo server: Telnetty + Suspenders >= v1.3.0 + Memento.
 * One worker, two same-worker coroutines per connection. Callbacks never
 * yield or mutate Telnetty; doorbells are delivered after each API returns.
 * Only the writer holds a wire lease, only the reader feeds the parser,
 * and the reader joins the writer before closing the hose or freeing state.
 *
 * POSIX example. Usage: server_suspenders [port [batch [mccp [sndbuf [stall_ms [record_bytes]]]]]]
 * Port 0 asks the OS for an ephemeral loopback port. MCCP2 outbound only.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/uio.h>

#define MEMENTO_IMPLEMENTATION
#include "memento.h"
#define SUSPENDERS_IMPLEMENTATION
#include "suspenders.h"
#if SUSPENDERS_VERSION_NUMBER < 10300
#error "This example requires Suspenders >= 1.3.0"
#endif

#define TELNETTY_IMPLEMENTATION
#define TELNETTY_EVENTS_IMPLEMENTATION
#define TELNETTY_BUFFER_IMPLEMENTATION
#define TELNETTY_OPTIONS_IMPLEMENTATION
#define TELNETTY_MUD_IMPLEMENTATION
#define TELNETTY_TERMINAL_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#include "telnetty_fingerprint.h"
#include "telnetty_compression.h"

enum {
    IO_SIZE=4096, STAGE_SIZE=8192, WIRE_CAP=16384, LOGICAL_CAP=32768,
    WIRE_RESERVE=2048, LOGICAL_RESERVE=4096, MAX_CLIENTS=128,
    READY_MS=500, TICK_MS=100, FAIR_OPS=16
};
static volatile sig_atomic_t running=1;
static unsigned live_clients;
static bool listener_failed;
static unsigned batch_limit=16, stall_ms=3000;
static unsigned sendbuf=0, record_bytes=0;
static bool use_mccp=false;

typedef struct {
    suspenders_hose_t hose;
    memento_thread_heap_t* heap;
    telnetty_context_t* ctx;
    suspenders_cr_t* writer;
    suspenders_chan_t *work,*credit; /* buffered, coalescing doorbells */
    telnetty_terminal_watch_t terminal;
    telnetty_fingerprint_state_t fingerprint;
    unsigned events;
    bool abort, input_done, writer_done, stage_overflow;
    uint8_t stage[STAGE_SIZE];
    size_t stage_len;
    size_t peak_wire,peak_logical;
    uint64_t accepted_ns, ready_ns, input_bytes, wire_bytes, writes, short_writes,
             reads, records, credit_waits, writer_parks, stall_failures;
} connection_t;

static void stop_server(int sig) { (void)sig; running=0; }
static uint64_t now_ms(void) { return suspenders_now_ns()/UINT64_C(1000000); }
static uint64_t after_ms(unsigned ms) {
    return suspenders_now_ns()+(uint64_t)ms*UINT64_C(1000000);
}
static void tick(connection_t* c) { telnetty_tick(c->ctx,now_ms()); }

/* Only caller-owned flags in synchronous callbacks. No scheduler call,
 * no context mutation or retained parser pointers. */
static void on_submit(telnetty_context_t* ctx,unsigned events,void* arg) {
    (void)ctx;
    ((connection_t*)arg)->events|=events;
}
static void on_terminal(telnetty_context_t* ctx,const telnetty_terminal_snapshot_t* t,
    uint32_t mask,uint64_t generation,void* arg) {
    (void)ctx;(void)mask;(void)generation;
    connection_t* c=(connection_t*)arg;
    (void)telnetty_fingerprint_observe_terminal(&c->fingerprint,t);
}
static void on_telnet_event(telnetty_context_t* ctx,telnetty_event_type_t event,
    const telnetty_event_data_union_t* data,void* arg) {
    connection_t* c=(connection_t*)arg;
    if(event==TELNETTY_EVENT_DATA&&data) {
        /* No inbound compressor: DATA cannot expand beyond raw input.
         * Stage parser runs into one record, preserving application byte order.
         * The reader will park/retry admission OUTSIDE parser dispatch. */
        size_t n=data->data.length;
        if(n>sizeof(c->stage)-c->stage_len) { c->stage_overflow=true; return; }
        if(n) memcpy(c->stage+c->stage_len,data->data.data,n);
        c->stage_len+=n;
    } else if(event==TELNETTY_EVENT_SE&&data&&data->sub.option==TELNETTY_TELOPT_GMCP&&
        telnetty_get_option_state(ctx,TELNETTY_TELOPT_GMCP,true)==TELNETTY_Q_YES) {
        (void)telnetty_fingerprint_observe_gmcp(&c->fingerprint,data->sub.data,data->sub.length);
    } else if(event==TELNETTY_EVENT_ERROR&&data&&data->error.code==TELNETTY_ERR_OUTPUT_STALL) {
        ++c->stall_failures;
    }
}
/* A full single-slot channel is already signaled. No data lives in it. */
static void bell(suspenders_chan_t* ch) {
    unsigned char token=1;
    (void)suspenders_chan_try_send(ch,&token);
}
/* Always called after mutation/callback dispatch completes. May wake a
 * coroutine; both are same-QoS on a single worker. */
static void publish(connection_t* c) {
    size_t w=telnetty_output_pending(c->ctx), l=telnetty_output_submit_pending(c->ctx);
    if(w>c->peak_wire) c->peak_wire=w;
    if(l>c->peak_logical) c->peak_logical=l;
    unsigned events=c->events; c->events=0;
    if(events&(TELNETTY_SUBMIT_WORK|TELNETTY_SUBMIT_FAILED)) bell(c->work);
    if(events&(TELNETTY_SUBMIT_WRITABLE|TELNETTY_SUBMIT_FAILED)) bell(c->credit);
}
static bool failed(const connection_t* c) {
    return c->abort||telnetty_output_failed(c->ctx)||telnetty_receive_failed(c->ctx);
}

/* Suspenders >= 1.4 has a progress-returning scoped write. The v1.3
 * fallback uses POSIX writev (the old write-all helper can return -1
 * after a positive prefix). Never retry a failed/uncertain write. */
static ssize_t write_some(connection_t* c,const telnetty_output_view_t* view,size_t n) {
    uint64_t deadline;
    if(!telnetty_output_stall_deadline(c->ctx,&deadline)) return -1;
#if SUSPENDERS_VERSION_NUMBER >= 10400
    return suspenders_hose_write_some_dl(&c->hose,view->data,n,deadline*UINT64_C(1000000));
#else
    if(suspenders_deadline(deadline*UINT64_C(1000000))!=SUSPENDERS_OK) return -1;
    /* POSIX iovec uses void*, but writev never mutates the borrowed view. */
    struct iovec iov={(void*)view->data,n};
    ssize_t sent=suspenders_hose_writev(&c->hose,&iov,1);
    (void)suspenders_deadline(0);
    return sent;
#endif
}

/* v1.4 makes the lifetime affinity explicit, not dependent on the number
 * of runtime workers. The v1.3 demo always initializes a single worker. */
static suspenders_cr_t* spawn_owned(void (*fn)(void*),void* arg) {
#if SUSPENDERS_VERSION_NUMBER >= 10400
    return suspenders_spawn_local(fn,arg,SUSPENDERS_QOS_NORMAL);
#else
    return suspenders_spawn(fn,arg,SUSPENDERS_QOS_NORMAL);
#endif
}

static void writer_main(void* arg) {
    connection_t* c=(connection_t*)arg;
    unsigned quantum=0;
    for(;;) {
        tick(c); publish(c);
        if(failed(c)||!running) break;
        telnetty_output_result_t p=telnetty_output_pump(c->ctx);
        publish(c);
        if(p.status!=TELNETTY_OUTPUT_OK&&p.status!=TELNETTY_OUTPUT_WOULD_BLOCK) {
            c->abort=true; break; /* demo terminates on OOM rather than retry */
        }
        telnetty_output_view_t view;
        int rc=telnetty_output_acquire(c->ctx,&view);
        if(rc<0) { c->abort=true; break; }
        if(rc==0) {
            if(telnetty_output_submit_pending(c->ctx)) { c->abort=true; break; }
            bell(c->credit); /* both queues empty; useful for graceful EOF */
            if(c->input_done) break;
            unsigned char token;
            ++c->writer_parks;
            int status=suspenders_chan_recv(c->work,&token);
            if(status!=SUSPENDERS_OK) { c->abort=true; break; }
            continue;
        }
        size_t n=view.length<IO_SIZE?view.length:IO_SIZE;
        ssize_t sent=write_some(c,&view,n);
        if(sent<=0||(size_t)sent>n) {
            tick(c); publish(c);
            c->abort=true; break;
        }
        ++c->writes; if((size_t)sent<n) ++c->short_writes;
        c->wire_bytes+=(uint64_t)sent;
        /* The same-worker reader may have queued more while writev parked.
         * Reacquire the oldest view after every positive consume. */
        tick(c);
        if(telnetty_output_consume(c->ctx,&view,(size_t)sent)<0) { c->abort=true; break; }
        publish(c);
        if(++quantum==FAIR_OPS) { quantum=0; suspenders_yield(); }
    }
    if(!c->input_done||telnetty_output_pending(c->ctx)||telnetty_output_submit_pending(c->ctx))
        c->abort=true;
    c->writer_done=true;
    bell(c->credit); /* last access to connection state */
}

/* Wait for a one-shot credit edge (or shutdown maintenance tick). No retry
 * before returning from parser; only a rejected frame is ever resubmitted.
 * The buffered doorbell also handles a wake arriving before recv. */
static bool submit(connection_t* c,const uint8_t* bytes,size_t length) {
    for(;;) {
        if(!running||failed(c)||c->writer_done) return false;
        tick(c);
        telnetty_submit_result_t r=telnetty_output_submit(c->ctx,bytes,length);
        publish(c);
        if(r.status==TELNETTY_OUTPUT_OK) return true;
        if(r.status!=TELNETTY_OUTPUT_WOULD_BLOCK) return false;
        int armed=telnetty_output_submit_arm(c->ctx,r.needed);
        if(armed<0) return false;
        if(armed==1) continue;
        ++c->credit_waits;
        unsigned char token;
        int status=suspenders_chan_recv_dl(c->credit,&token,after_ms(TICK_MS));
        telnetty_output_submit_cancel_wait(c->ctx);
        if(status!=SUSPENDERS_OK&&status!=SUSPENDERS_TIMEDOUT) return false;
    }
}
static bool read_once(connection_t* c,uint64_t deadline,bool* eof) {
    uint8_t input[IO_SIZE];
    size_t room=sizeof(c->stage)-c->stage_len;
    size_t n=room<sizeof(input)?room:sizeof(input);
    if(!n) return true;
    ssize_t got=suspenders_hose_read_dl(&c->hose,input,n,deadline);
    int err=suspenders_errno;
    tick(c); publish(c);
    if(!running||failed(c)) return false;
    if(got<0) return err==SUSPENDERS_TIMEDOUT;
    if(!got) { *eof=true; return true; }
    ++c->reads;
    if(telnetty_process(c->ctx,input,(size_t)got)!=(int)got||c->stage_overflow) return false;
    publish(c);
    return !failed(c);
}
static bool flush_stage(connection_t* c) {
    if(!c->stage_len) return true;
    size_t at=0;
    while(at<c->stage_len) {
        size_t n=c->stage_len-at;
        if(record_bytes&&n>record_bytes) n=record_bytes;
        if(!submit(c,c->stage+at,n)) return false;
        at+=n; c->input_bytes+=(uint64_t)n; ++c->records;
    }
    c->stage_len=0;
    return true;
}
static bool ready(connection_t* c) {
    const uint32_t required=TELNETTY_TERM_CHANGED_TYPE|TELNETTY_TERM_CHANGED_CHARSET;
    return telnetty_terminal_ready(&c->terminal.snapshot,required);
}
static bool banner(connection_t* c) {
    const telnetty_terminal_snapshot_t* t=&c->terminal.snapshot;
    /* Emission policy uses negotiated capabilities, not software identity. */
    const char* greeting="Telnetty ready\r\n";
    if(t->color==TELNETTY_TERM_COLOR_RGB24&&t->charset_status==TELNETTY_TERM_KNOWN&&
        !strcmp(t->charset,"UTF-8"))
        greeting="\x1b[38;2;76;201;240mTelnetty ready\x1b[0m \xe2\x98\x85\r\n";
    if(!submit(c,(const uint8_t*)greeting,strlen(greeting))) return false;
    c->ready_ns=suspenders_now_ns();
    return true;
}
/* Clean half-close: let all accepted data drain, queue a finish barrier,
 * then join writer. On errors or signal, cancel and join before destroy. */
static bool finish(connection_t* c) {
    while(telnetty_output_pending(c->ctx)||telnetty_output_submit_pending(c->ctx)) {
        if(!running||failed(c)||c->writer_done) return false;
        unsigned char token;
        int rc=suspenders_chan_recv_dl(c->credit,&token,after_ms(TICK_MS));
        if(rc!=SUSPENDERS_OK&&rc!=SUSPENDERS_TIMEDOUT) return false;
    }
    if(telnetty_compression_submit_finish(c->ctx).status!=TELNETTY_OUTPUT_OK) return false;
    c->input_done=true;
    publish(c); bell(c->work);
    return true;
}

static bool configure(connection_t* c) {
    c->ctx=telnetty_create_compact(on_telnet_event,c,IO_SIZE,512);
    if(!c->ctx||!c->work||!c->credit) return false;
    telnetty_context_t* ctx=c->ctx;
    tick(c);
    telnetty_set_negotiation_timeout(ctx,READY_MS);
    if(telnetty_output_enable(ctx,WIRE_CAP,IO_SIZE)<0||
        telnetty_output_flow_configure(ctx,WIRE_RESERVE,12000,4096,NULL,NULL)<0||
        telnetty_output_submit_enable(ctx,NULL,LOGICAL_CAP,LOGICAL_RESERVE,on_submit,c)<0||
        telnetty_output_submit_batch(ctx,batch_limit)<0||
        telnetty_output_set_stall_timeout(ctx,stall_ms)<0||
        telnetty_receive_credit_configure(ctx,16)<0||
        telnetty_fingerprint_init(&c->fingerprint,NULL,0)<0) return false;
    const char* sets[]={"UTF-8","US-ASCII"};
    if(telnetty_enable_mtts_server(ctx)<0||telnetty_enable_naws(ctx)<0||
        telnetty_enable_charset(ctx,sets,2)<0||telnetty_enable_gmcp(ctx,NULL,NULL)<0||
        (use_mccp&&telnetty_enable_mccp2(ctx,6)<0)||
        telnetty_terminal_watch(ctx,&c->terminal,on_terminal,c)<0) return false;
    publish(c);
    return true;
}
static void serve_client(void* arg) {
    connection_t* c=(connection_t*)arg;
    bool eof=false, clean=false;
    c->work=suspenders_chan_create(sizeof(unsigned char),1);
    c->credit=suspenders_chan_create(sizeof(unsigned char),1);
    if(!configure(c)) goto done;
    c->writer=spawn_owned(writer_main,c);
    if(!c->writer) goto done;
    uint64_t limit=c->accepted_ns+(uint64_t)READY_MS*UINT64_C(1000000);
    /* A silent/legacy peer gets a deterministic fallback. Early input is
     * bounded by STAGE_SIZE; at its cap, fallback rather than overrun. */
    while(!eof&&!ready(c)&&suspenders_now_ns()<limit&&c->stage_len<sizeof(c->stage)) {
        uint64_t dl=after_ms(TICK_MS);
        if(dl>limit) dl=limit;
        if(!read_once(c,dl,&eof)) goto join;
    }
    if(!banner(c)||!flush_stage(c)) goto join;
    unsigned quantum=0;
    while(!eof&&running&&!failed(c)) {
        if(!read_once(c,after_ms(TICK_MS),&eof)||!flush_stage(c)) goto join;
        if(++quantum==FAIR_OPS) { quantum=0; suspenders_yield(); }
    }
    if(eof&&!failed(c)&&running) clean=finish(c);
join:
    if(!clean) {
        c->abort=true;
        if(!c->writer_done) (void)suspenders_cancel(c->writer);
        bell(c->work);
    }
    while(!c->writer_done) {
        unsigned char token;
        /* Writer always signals on exit. No close while a waiter exists. */
        (void)suspenders_chan_recv(c->credit,&token);
    }
    clean=clean&&!c->abort;
done:
    printf("session clean=%u ready_us=%llu input=%llu wire=%llu reads=%llu records=%llu writes=%llu short=%llu "
           "credit_waits=%llu writer_parks=%llu peak_wire=%zu peak_logical=%zu stalls=%llu\n",
        clean?1u:0u,(unsigned long long)(c->ready_ns?(c->ready_ns-c->accepted_ns)/1000u:0u),
        (unsigned long long)c->input_bytes,(unsigned long long)c->wire_bytes,
        (unsigned long long)c->reads,(unsigned long long)c->records,(unsigned long long)c->writes,
        (unsigned long long)c->short_writes,(unsigned long long)c->credit_waits,
        (unsigned long long)c->writer_parks,c->peak_wire,c->peak_logical,
        (unsigned long long)c->stall_failures);
    fflush(stdout);
    if(c->ctx) telnetty_destroy(c->ctx);
    if(c->work) suspenders_chan_destroy(c->work);
    if(c->credit) suspenders_chan_destroy(c->credit);
    suspenders_hose_close(&c->hose);
    memento_thread_heap_t* heap=c->heap;
    memento_thread_heap_free(heap,c,sizeof(*c));
    --live_clients;
}

static void accept_clients(void* arg) {
    suspenders_hose_t* listener=(suspenders_hose_t*)arg;
    while(running) {
        suspenders_hose_t hose;
        suspenders_hose_init(&hose,NULL);
        if(!suspenders_hose_accept_dl(listener,&hose,after_ms(TICK_MS))) {
            if(suspenders_errno==SUSPENDERS_TIMEDOUT) continue;
            if(running) { listener_failed=true; fputs("listener accept failed\n",stderr); }
            break;
        }
        if(!running||live_clients>=MAX_CLIENTS) { suspenders_hose_close(&hose); continue; }
        int one=1;
        (void)suspenders_hose_set_option(&hose,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one));
        if(sendbuf) {
            int sb=(int)sendbuf;
            if(suspenders_hose_set_option(&hose,SOL_SOCKET,SO_SNDBUF,&sb,sizeof(sb))!=SUSPENDERS_OK) {
                suspenders_hose_close(&hose); continue;
            }
        }
        memento_thread_heap_t* heap=memento_thread_heap_get();
        connection_t* c=(connection_t*)memento_thread_heap_alloc(heap,sizeof(*c));
        if(!c) { suspenders_hose_close(&hose); continue; }
        memset(c,0,sizeof(*c)); c->hose=hose; c->heap=heap; c->accepted_ns=suspenders_now_ns();
        ++live_clients;
        if(!spawn_owned(serve_client,c)) {
            suspenders_hose_close(&c->hose); memento_thread_heap_free(heap,c,sizeof(*c)); --live_clients;
        }
    }
    /* On listener error stop existing readers too, allowing normal cleanup. */
    running=0;
}

/* v1.4 respects the explicit bind address. v1.3.0 ignores the URI host;
 * adopt a nonblocking loopback listener instead on that release. */
static bool listen_loopback(suspenders_hose_t* listener,unsigned port) {
#if SUSPENDERS_VERSION_NUMBER >= 10400
    char uri[48];
    int n=snprintf(uri,sizeof(uri),"tcp://127.0.0.1:%u",port);
    return n>0&&(size_t)n<sizeof(uri)&&suspenders_hose_listen(listener,uri);
#else
    const suspenders_transport_ops_t* ops=suspenders_transport_find("tcp://");
    if(!ops) return false;
    int fd=socket(AF_INET,SOCK_STREAM,0);
    if(fd<0) return false;
    struct sockaddr_in addr;
    memset(&addr,0,sizeof(addr)); addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK); addr.sin_port=htons((uint16_t)port);
    int flags=fcntl(fd,F_GETFL,0);
    int one=1; (void)setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    if(flags<0||fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0||
       bind(fd,(const struct sockaddr*)&addr,sizeof(addr))<0||listen(fd,128)<0) {
        close(fd); return false;
    }
    suspenders_hose_init(listener,NULL);
    listener->fd=fd; listener->roles=SUSPENDERS_HOSE_ROLE_LISTENER;
    listener->protocol=SUSPENDERS_HOSE_PROTO_TCP; listener->transport=ops;
    return true;
#endif
}
static bool parse_unsigned(const char* arg,unsigned max,unsigned* out) {
    char* end=NULL; errno=0;
    if(!arg||!*arg||*arg<'0'||*arg>'9') return false;
    unsigned long n=strtoul(arg,&end,10);
    if(errno||*end||n>max) return false;
    *out=(unsigned)n; return true;
}
int main(int argc,char** argv) {
    unsigned port=4001,mccp=0;
    if(argc>7||(argc>1&&!parse_unsigned(argv[1],65535,&port))||
        (argc>2&&(!parse_unsigned(argv[2],64,&batch_limit)||!batch_limit))||
        (argc>3&&!parse_unsigned(argv[3],1,&mccp))||
        (argc>4&&!parse_unsigned(argv[4],INT_MAX,&sendbuf))||
        (argc>5&&(!parse_unsigned(argv[5],60000,&stall_ms)||!stall_ms))||
        (argc>6&&!parse_unsigned(argv[6],STAGE_SIZE,&record_bytes))) {
        fprintf(stderr,"usage: %s [port [batch [mccp [sndbuf [stall_ms [record_bytes]]]]]]\n",argv[0]); return 2;
    }
    use_mccp=mccp!=0;
#ifndef TELNETTY_HAVE_ZLIB
    if(use_mccp) { fputs("MCCP requires zlib\n",stderr); return 2; }
#endif
    signal(SIGINT,stop_server); signal(SIGTERM,stop_server); signal(SIGPIPE,SIG_IGN);
    if(suspenders_init(1,256)!=SUSPENDERS_OK) {
        fputs("could not initialize Suspenders\n",stderr); return 1;
    }
    suspenders_hose_t listener;
    suspenders_hose_init(&listener,NULL);
    struct sockaddr_in addr; socklen_t len=sizeof(addr);
    if(!listen_loopback(&listener,port)||
        suspenders_hose_sockname(&listener,(struct sockaddr*)&addr,&len)!=SUSPENDERS_OK||
        !suspenders_go(accept_clients,&listener)) {
        fputs("could not start loopback listener\n",stderr);
        suspenders_hose_close(&listener); suspenders_shutdown(); return 1;
    }
    printf("listening 127.0.0.1:%u batch=%u mccp=%u\n",(unsigned)ntohs(addr.sin_port),batch_limit,mccp);
    fflush(stdout);
    suspenders_run();
    suspenders_hose_close(&listener);
    suspenders_shutdown();
    return live_clients||listener_failed?1:0;
}
