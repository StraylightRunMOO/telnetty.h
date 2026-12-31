/* In-memory protocol pairs; no sockets or external services. */
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
static size_t attempts, fail_at, live;
static void* fault_malloc(size_t n) {
    if (++attempts == fail_at) return NULL;
    void* p = malloc(n);
    if (p) ++live;
    return p;
}
static void* fault_realloc(void* p, size_t n) {
    if (++attempts == fail_at) return NULL;
    bool was_null = p == NULL;
    void* q = realloc(p, n);
    if (q && was_null) ++live;
    return q;
}
static void fault_free(void* p) {
    if (p) {
        if (!live) abort();
        --live;
        free(p);
    }
}
#define TELNETTY_MALLOC fault_malloc
#define TELNETTY_REALLOC fault_realloc
#define TELNETTY_FREE fault_free
#define TELNETTY_OPTIONS_MALLOC fault_malloc
#define TELNETTY_OPTIONS_REALLOC fault_realloc
#define TELNETTY_OPTIONS_FREE fault_free
#define TELNETTY_MUD_MALLOC fault_malloc
#define TELNETTY_MUD_REALLOC fault_realloc
#define TELNETTY_MUD_FREE fault_free
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_OPTIONS_IMPLEMENTATION
#define TELNETTY_MUD_IMPLEMENTATION
#define TELNETTY_MAX_SB_LENGTH 64u
#include "telnetty_core.h"
#include "telnetty_options.h"
#include "telnetty_mud.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(bool ok, const char* message) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", message); exit(1); }
}
typedef struct {
    size_t data, sb, se, errors;
    bool mtts_published, charset_published, naws_published;
} capture_t;
static void observe(telnetty_context_t* ctx, telnetty_event_type_t event,
                    const telnetty_event_data_union_t* d, void* ud) {
    capture_t* cap = (capture_t*)ud;
    if (!cap) return;
    if (event == TELNETTY_EVENT_DATA) cap->data += d->data.length;
    if (event == TELNETTY_EVENT_SB) ++cap->sb;
    if (event == TELNETTY_EVENT_SE) {
        ++cap->se;
        if (d->sub.option == TELNETTY_TELOPT_TTYPE && telnetty_mtts_flags_known(ctx))
            cap->mtts_published = true;
        if (d->sub.option == TELNETTY_TELOPT_CHARSET && telnetty_get_charset(ctx))
            cap->charset_published = true;
        if (d->sub.option == TELNETTY_TELOPT_NAWS &&
            telnetty_get_window_size(ctx, NULL, NULL) == 0)
            cap->naws_published = true;
    }
    if (event == TELNETTY_EVENT_ERROR) ++cap->errors;
}
static void feed(telnetty_context_t* ctx, const uint8_t* p, size_t n, size_t chunk) {
    while (n) {
        size_t take = n < chunk ? n : chunk;
        check(telnetty_process(ctx, p, take) == (int)take, "feed");
        p += take; n -= take;
    }
}
static bool move(telnetty_context_t* from, telnetty_context_t* to, size_t chunk) {
    telnetty_buffer_t* out = telnetty_get_output_buffer(from);
    if (!out->length) return false;
    feed(to, out->data, out->length, chunk);
    telnetty_buffer_reset(out);
    return true;
}
static void pump(telnetty_context_t* a, telnetty_context_t* b, size_t chunk) {
    for (unsigned i = 0; i < 16; ++i) {
        bool forward = move(a, b, chunk);
        bool back = move(b, a, chunk);
        if (!forward && !back) return;
    }
    check(false, "negotiation failed to quiesce");
}
static void test_pair(size_t chunk, uint64_t flags) {
    capture_t cap = {0};
    telnetty_context_t* a = telnetty_create(observe, &cap);
    telnetty_context_t* b = telnetty_create(NULL, NULL);
    check(a && b, "create");
    const char* server_sets[] = {"UTF-8", "ISO-8859-1"};
    const char* client_sets[] = {"ISO-8859-1"};
    check(telnetty_enable_mtts_server(a) == 0, "server MTTS");
    check(telnetty_enable_mtts_client(b) == 0, "client MTTS");
    check(telnetty_mtts_set_client_profile(b, "TESTCLIENT", "XTERM-256COLOR", flags) == 0,
          "client profile");
    check(telnetty_enable_charset(a, server_sets, 2) == 0, "server charset");
    check(telnetty_enable_charset_client(b, client_sets, 1) == 0, "client charset");
    pump(a, b, chunk);
    check(telnetty_mtts_complete(a) && telnetty_mtts_flags_known(a), "MTTS complete");
    check(telnetty_mtts_get_flags(a) == flags, "MTTS exact mask");
    check(telnetty_mtts_of(a)->queries_sent == 3, "three SENDs");
    const char* name = NULL;
    check(telnetty_mtts_get_client_info(a, &name, NULL) == 0 && name &&
          strcmp(name, "TESTCLIENT") == 0, "client name");
    check(strcmp(telnetty_mtts_get_terminal_type(a), "XTERM-256COLOR") == 0, "terminal type");
    check(telnetty_get_charset(a) && strcmp(telnetty_get_charset(a), "ISO-8859-1") == 0 &&
          telnetty_get_charset(b) && strcmp(telnetty_get_charset(b), "ISO-8859-1") == 0,
          "second offered charset actually selected");
    check(cap.mtts_published && cap.charset_published, "post-handler SE observes settled getters");
    check(cap.errors == 0 && cap.sb == cap.se && cap.data == 0, "protocol payload not DATA");
    telnetty_destroy(a); telnetty_destroy(b);
}
static void test_legacy_and_refusal(void) {
    telnetty_context_t* a = telnetty_create(NULL, NULL);
    telnetty_context_t* b = telnetty_create(NULL, NULL);
    check(a && b, "create legacy pair");
    check(telnetty_enable_mtts_server(a) == 0, "legacy server");
    check(telnetty_set_option_support(b, TELNETTY_TELOPT_TTYPE, 1, 0) == 0, "legacy support");
    pump(a, b, 2);
    const uint8_t name[] = {0, 'V','T','1','0','0'};
    for (unsigned i = 0; i < 3; ++i) {
        check(telnetty_send_subnegotiation(b, TELNETTY_TELOPT_TTYPE, name, sizeof(name)) == 0,
              "legacy reply");
        pump(a, b, 3);
    }
    check(telnetty_mtts_complete(a) && !telnetty_mtts_flags_known(a), "legacy settled, mask unknown");
    check(strcmp(telnetty_mtts_get_terminal_type(a), "VT100") == 0, "legacy name");
    telnetty_destroy(a); telnetty_destroy(b);
    a = telnetty_create(NULL, NULL); b = telnetty_create(NULL, NULL);
    check(a && b, "create refusal pair");
    check(telnetty_enable_mtts_server(a) == 0, "request MTTS");
    const char* sets[] = {"UTF-8"};
    const char* others[] = {"US-ASCII"};
    check(telnetty_enable_charset(a, sets, 1) == 0, "request charset");
    check(telnetty_enable_charset_client(b, others, 1) == 0, "reject offered charset");
    pump(a, b, 1);
    check(telnetty_mtts_complete(a) && !telnetty_mtts_flags_known(a), "explicit TTYPE refusal");
    check(telnetty_charset_refused(a) && !telnetty_get_charset(a), "no mutual charset");
    telnetty_destroy(a); telnetty_destroy(b);
    uint64_t f = 0;
    check(telnetty__mtts_flags((const uint8_t*)"MTTS 18446744073709551615", 25, &f) &&
          f == UINT64_MAX, "uint64 maximum");
    check(!telnetty__mtts_flags((const uint8_t*)"MTTS 18446744073709551616", 25, &f),
          "uint64 overflow rejected");
    check(!telnetty__mtts_flags((const uint8_t*)"MTTS 1x", 7, &f), "invalid decimal");
}
static void test_sb_discard(size_t chunk, bool escaped) {
    capture_t cap = {0};
    telnetty_context_t* c = telnetty_create(observe, &cap);
    check(c != NULL, "create SB fixture");
    uint8_t wire[2 * TELNETTY_MAX_SB_LENGTH + 12];
    size_t n = 0;
    wire[n++] = TELNETTY_IAC; wire[n++] = TELNETTY_SB; wire[n++] = TELNETTY_TELOPT_NAWS;
    for (size_t i = 0; i < TELNETTY_MAX_SB_LENGTH + 1u; ++i) {
        wire[n++] = escaped ? TELNETTY_IAC : 'a';
        if (escaped) wire[n++] = TELNETTY_IAC;
    }
    wire[n++] = 'x';
    wire[n++] = TELNETTY_IAC; wire[n++] = TELNETTY_SE;
    wire[n++] = 'o'; wire[n++] = 'k';
    feed(c, wire, n, chunk);
    check(cap.data == 2 && cap.sb == 0 && cap.se == 0 && cap.errors == 1,
          "oversize frame discarded exactly through SE");
    check(c->state == TELNETTY_STATE_DATA, "recovered framing");
    telnetty_destroy(c);
}
static int short_filter(telnetty_context_t* ctx, const uint8_t* p, size_t len) {
    (void)ctx; (void)p; (void)len;
    return 0;
}
static void test_tx(void) {
    telnetty_context_t* c = telnetty_create(NULL, NULL);
    check(c != NULL, "create TX fixture");
    uint8_t* fill = (uint8_t*)malloc(TELNETTY_MAX_BUFFER_SIZE);
    check(fill != NULL, "fill buffer");
    memset(fill, 'a', TELNETTY_MAX_BUFFER_SIZE);
    check(telnetty_send(c, fill, TELNETTY_MAX_BUFFER_SIZE - 2u) ==
          (int)(TELNETTY_MAX_BUFFER_SIZE - 2u), "fill wire");
    size_t before = c->out_buffer->length;
    uint64_t bytes = c->stats.bytes_sent;
    const uint8_t escaped[] = {'a', TELNETTY_IAC};
    check(telnetty_send(c, escaped, sizeof(escaped)) < 0, "escaped send blocked");
    check(telnetty_send_subnegotiation(c, TELNETTY_TELOPT_NAWS, escaped, sizeof(escaped)) < 0,
          "SB blocked atomically");
    check(telnetty_send_option(c, TELNETTY_DO, TELNETTY_TELOPT_NAWS) < 0 &&
          telnetty_get_option_state(c, TELNETTY_TELOPT_NAWS, false) == TELNETTY_Q_NO, "Q state unchanged");
    check(c->out_buffer->length == before && c->stats.bytes_sent == bytes, "queue unchanged");
    telnetty_buffer_reset(c->out_buffer);
    check(telnetty_send_subnegotiation(c, TELNETTY_TELOPT_NAWS, escaped, sizeof(escaped)) == 0 &&
          c->out_buffer->length == 8, "exact escaping and framing");
    telnetty_set_out_hook(c, short_filter);
    check(telnetty_send(c, fill, 1) < 0 && c->out_failed, "failed filter latched");
    telnetty_set_out_hook(c, NULL);
    check(telnetty_send(c, fill, 1) < 0, "failed stream cannot resume");
    free(fill); telnetty_destroy(c);
}
static void test_naws(void) {
    capture_t cap = {0};
    telnetty_context_t* a = telnetty_create_compact(observe, &cap, 0, 0);
    telnetty_context_t* b = telnetty_create_compact(NULL, NULL, 0, 0);
    check(a && b && !a->in_buffer && a->out_buffer->size == TELNETTY_SMALL_BUFFER_SIZE,
          "compact allocation");
    check(telnetty_enable_naws(a) == 0, "request NAWS");
    check(telnetty_send_window_size(b, 80, 24) == 0, "unsolicited size");
    move(b, a, 1);
    check(telnetty_get_window_size(a, NULL, NULL) < 0 && !cap.naws_published,
          "unsolicited NAWS is not published");
    check(telnetty_set_option_support(b, TELNETTY_TELOPT_NAWS, 1, 0) == 0, "client support");
    pump(a, b, 1);
    check(telnetty_send_window_size(b, 255, 511) == 0, "send escaped size");
    pump(a, b, 1);
    uint16_t w = 0, h = 0;
    check(telnetty_get_window_size(a, &w, &h) == 0 && w == 255 && h == 511 &&
          cap.naws_published, "post-handler NAWS sees new dimensions");
    check(telnetty_send_option(b, TELNETTY_WONT, TELNETTY_TELOPT_NAWS) == 0, "withdraw NAWS");
    pump(a, b, 1);
    check(telnetty_get_window_size(a, NULL, NULL) < 0, "withdrawn size invalidated");
    check(telnetty_enable_mtts_server(a) == 0 && telnetty_enable_ttype(a, 64) < 0,
          "TTYPE cannot overwrite MTTS");
    check(telnetty_enable_ttype(b, 64) == 0 && telnetty_enable_mtts_server(b) < 0 &&
          !telnetty_mtts_flags_known(b), "MTTS cannot reinterpret TTYPE");
    telnetty_destroy(a); telnetty_destroy(b);
}
static void test_allocations(void) {
    const char* sets[] = {"UTF-8", "US-ASCII"};
    size_t n = 0;
    for (size_t i = 0; i <= n + 1; ++i) {
        attempts = 0;
        fail_at = i;
        telnetty_context_t* c = telnetty_create_compact(NULL, NULL, 1, 1);
        if (c) {
            int m = telnetty_enable_mtts_server(c);
            int k = telnetty_enable_charset(c, sets, 2);
            if (i == 0) check(m == 0 && k == 0, "allocation baseline");
            telnetty_destroy(c);
        } else check(i != 0, "allocation baseline constructor");
        check(live == 0, "allocation failure cleanup");
        if (i == 0) n = attempts;
    }
    fail_at = 0;
    check(live == 0, "no pending allocations");
}
int main(void) {
    const size_t chunks[] = {1, 3, 7, 4096};
    for (size_t i = 0; i < sizeof(chunks) / sizeof(chunks[0]); ++i) {
        test_pair(chunks[i], 269);
        test_pair(chunks[i], 0);
        test_sb_discard(chunks[i], false);
        test_sb_discard(chunks[i], true);
    }
    test_legacy_and_refusal(); test_tx(); test_naws(); test_allocations();
    puts("capability readiness: MTTS roles, charset intersection, settled events, SB discard, atomic TX, NAWS, allocation failures OK");
    return 0;
}
