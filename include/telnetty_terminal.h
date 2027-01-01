/* Transport-neutral terminal capability snapshots. Value types and pure
 * helpers use only C99. Define TELNETTY_TERMINAL_IMPLEMENTATION with
 * CORE, OPTIONS and MUD implementations for the optional Telnet adapter. */
#ifndef TELNETTY_TERMINAL_H
#define TELNETTY_TERMINAL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum {
    TELNETTY_TERM_UNREQUESTED = 0, TELNETTY_TERM_PENDING,
    TELNETTY_TERM_KNOWN, TELNETTY_TERM_UNAVAILABLE
} telnetty_terminal_status_t;
typedef enum {
    TELNETTY_TERM_COLOR_UNKNOWN = 0, TELNETTY_TERM_COLOR_MONO,
    TELNETTY_TERM_COLOR_ANSI16, TELNETTY_TERM_COLOR_INDEXED256, TELNETTY_TERM_COLOR_RGB24
} telnetty_terminal_color_t;
/* A bit in known_features says the corresponding set OR clear bit in
 * features has evidence. UTF8 denotes advertised support, not encoding. */
enum {
    TELNETTY_TERM_UTF8 = 1u << 0, TELNETTY_TERM_MOUSE = 1u << 1,
    TELNETTY_TERM_SCREEN_READER = 1u << 2, TELNETTY_TERM_PALETTE = 1u << 3,
    TELNETTY_TERM_VT100 = 1u << 4
};
enum {
    TELNETTY_TERM_CHANGED_TYPE = 1u << 0, TELNETTY_TERM_CHANGED_CHARSET = 1u << 1,
    TELNETTY_TERM_CHANGED_SIZE = 1u << 2, TELNETTY_TERM_CHANGED_COLOR = 1u << 3,
    TELNETTY_TERM_CHANGED_FEATURES = 1u << 4, TELNETTY_TERM_CHANGED_MTTS = 1u << 5
};
/* Self-contained value. Zero-init = entirely unknown. Names are NUL-
 * terminated, not escape sequences; legacy TTYPE can be truncated.
 * No pointers or allocation; copy by assignment, not wire serialization.
 * Populate only known evidence when adapting from other transports. */
typedef struct {
    telnetty_terminal_status_t type_status, charset_status, size_status;
    telnetty_terminal_color_t color;
    uint64_t known_features, features, mtts_flags;
    bool mtts_known, type_truncated;
    uint16_t columns, rows;
    char client[128], terminal[128], charset[511];
} telnetty_terminal_snapshot_t;
/* Semantic delta of complete snapshots (not struct padding). Thread-safe
 * for immutable inputs. Unknown feature values ignored. NULL returns 0. */
static inline uint32_t telnetty_terminal_changed(const telnetty_terminal_snapshot_t* a,
                                                const telnetty_terminal_snapshot_t* b) {
    if (!a || !b) return 0;
    uint32_t mask = 0;
    if (a->type_status != b->type_status || a->type_truncated != b->type_truncated ||
        strncmp(a->client,b->client,sizeof(a->client)) ||
        strncmp(a->terminal,b->terminal,sizeof(a->terminal))) mask |= TELNETTY_TERM_CHANGED_TYPE;
    if (a->charset_status != b->charset_status ||
        strncmp(a->charset,b->charset,sizeof(a->charset))) mask |= TELNETTY_TERM_CHANGED_CHARSET;
    if (a->size_status != b->size_status || a->columns != b->columns || a->rows != b->rows)
        mask |= TELNETTY_TERM_CHANGED_SIZE;
    if (a->color != b->color) mask |= TELNETTY_TERM_CHANGED_COLOR;
    if (a->known_features != b->known_features ||
        (a->features & a->known_features) != (b->features & b->known_features))
        mask |= TELNETTY_TERM_CHANGED_FEATURES;
    if (a->mtts_known != b->mtts_known ||
        (a->mtts_known && b->mtts_known && a->mtts_flags != b->mtts_flags))
        mask |= TELNETTY_TERM_CHANGED_MTTS;
    return mask;
}
static inline bool telnetty_terminal_status_settled(telnetty_terminal_status_t status) {
    return status == TELNETTY_TERM_KNOWN || status == TELNETTY_TERM_UNAVAILABLE;
}
/* Select required readiness dimensions using CHANGED_TYPE/CHARSET/SIZE.
 * Refusal settles; unrequested/pending does not. No clocks/fallback policy. */
static inline bool telnetty_terminal_ready(const telnetty_terminal_snapshot_t* s, uint32_t required) {
    const uint32_t allowed = TELNETTY_TERM_CHANGED_TYPE | TELNETTY_TERM_CHANGED_CHARSET | TELNETTY_TERM_CHANGED_SIZE;
    return s && !(required & ~allowed) &&
        (!(required & TELNETTY_TERM_CHANGED_TYPE) || telnetty_terminal_status_settled(s->type_status)) &&
        (!(required & TELNETTY_TERM_CHANGED_CHARSET) || telnetty_terminal_status_settled(s->charset_status)) &&
        (!(required & TELNETTY_TERM_CHANGED_SIZE) || telnetty_terminal_status_settled(s->size_status));
}
#ifdef TELNETTY_TERMINAL_IMPLEMENTATION
#if !defined(TELNETTY_IMPLEMENTATION) || !defined(TELNETTY_OPTIONS_IMPLEMENTATION) || !defined(TELNETTY_MUD_IMPLEMENTATION)
#error "TELNETTY_TERMINAL_IMPLEMENTATION requires core, options and MUD implementations"
#endif
#include "telnetty_core.h"
#include "telnetty_options.h"
#include "telnetty_mud.h"
static inline bool telnetty__terminal_copy(char* dst, size_t cap, const char* src) {
    if (!src) return false;
    size_t n = strlen(src), take = n < cap ? n : cap-1u;
    memcpy(dst,src,take); dst[take]='\0'; return take != n;
}
static inline telnetty_terminal_status_t telnetty__terminal_q(uint8_t state) {
    return state == TELNETTY_Q_NO ? TELNETTY_TERM_UNAVAILABLE : TELNETTY_TERM_PENDING;
}
/* Coherent remote capabilities from serialized Telnet context. 0 success,
 * -1 invalid argument, output unchanged. No allocation, strings copied.
 * Color never inferred from TTYPE name. */
static TELNETTY_UNUSED int telnetty_terminal_snapshot(telnetty_context_t* ctx,
    telnetty_terminal_snapshot_t* s) {
    if (!ctx || !s) return -1;
    memset(s,0,sizeof(*s));
    telnetty_option_t* tt = ctx->options[TELNETTY_TELOPT_TTYPE];
    telnetty_mtts_data_t* mt = telnetty_mtts_of(ctx);
    if (mt && mt->server && tt) {
        s->type_status = telnetty__terminal_q(tt->him);
        if (tt->him == TELNETTY_Q_YES) {
            if (mt->negotiation_complete) s->type_status = TELNETTY_TERM_KNOWN;
            s->type_truncated = telnetty__terminal_copy(s->client,sizeof(s->client),mt->client_name);
            s->type_truncated |= telnetty__terminal_copy(s->terminal,sizeof(s->terminal),mt->terminal_type);
            if (mt->flags_known) {
                uint64_t flags = mt->flags;
                s->mtts_known = true; s->mtts_flags = flags;
                s->color = (flags & TELNETTY_MTTS_FLAG_TRUECOLOR) ? TELNETTY_TERM_COLOR_RGB24 :
                    (flags & TELNETTY_MTTS_FLAG_256COLORS) ? TELNETTY_TERM_COLOR_INDEXED256 :
                    (flags & TELNETTY_MTTS_FLAG_ANSI) ? TELNETTY_TERM_COLOR_ANSI16 : TELNETTY_TERM_COLOR_MONO;
                s->known_features = TELNETTY_TERM_UTF8 | TELNETTY_TERM_MOUSE |
                    TELNETTY_TERM_SCREEN_READER | TELNETTY_TERM_PALETTE | TELNETTY_TERM_VT100;
                if (flags & TELNETTY_MTTS_FLAG_UTF8) s->features |= TELNETTY_TERM_UTF8;
                if (flags & TELNETTY_MTTS_FLAG_MOUSETRACKING) s->features |= TELNETTY_TERM_MOUSE;
                if (flags & TELNETTY_MTTS_FLAG_SCREENREADER) s->features |= TELNETTY_TERM_SCREEN_READER;
                if (flags & TELNETTY_MTTS_FLAG_COLORPALETTE) s->features |= TELNETTY_TERM_PALETTE;
                if (flags & TELNETTY_MTTS_FLAG_VT100) s->features |= TELNETTY_TERM_VT100;
            }
        }
    } else if (tt && tt->sb_handler == telnetty_ttype_sb_handler && tt->user_data) {
        s->type_status = telnetty__terminal_q(tt->him);
        if (tt->him == TELNETTY_Q_YES) {
            const char* name = telnetty_get_terminal_type(ctx);
            if (name && *name) {
                s->type_status = TELNETTY_TERM_KNOWN;
                s->type_truncated = telnetty__terminal_copy(s->terminal,sizeof(s->terminal),name);
            }
        }
    }
    telnetty_option_t* cs = ctx->options[TELNETTY_TELOPT_CHARSET];
    telnetty_charset_data_t* cd = telnetty__charset_of(ctx);
    if (cs && cd) {
        uint8_t q = cd->passive ? cs->him : cs->us;
        const char* selected = telnetty_get_charset(ctx);
        if (selected) {
            s->charset_status = TELNETTY_TERM_KNOWN;
            (void)telnetty__terminal_copy(s->charset,sizeof(s->charset),selected);
        } else s->charset_status = cd->refused && q != TELNETTY_Q_WANTYES ?
            TELNETTY_TERM_UNAVAILABLE : telnetty__terminal_q(q);
    }
    telnetty_option_t* ws = ctx->options[TELNETTY_TELOPT_NAWS];
    if (ws && ws->sb_handler == telnetty_naws_sb_handler && ws->user_data) {
        s->size_status = telnetty__terminal_q(ws->him);
        if (telnetty_get_window_size(ctx,&s->columns,&s->rows) == 0)
            s->size_status = TELNETTY_TERM_KNOWN;
    }
    return 0;
}
/* Caller-owned watcher, no allocation. Callback after typed handler and
 * before SE; only semantic changes. Borrow snapshot until next change.
 * Callback must not suspend, mutate, reenter, detach or destroy; copy/
 * schedule application work outside the parser. One serialized owner. */
typedef void (*telnetty_terminal_change_fn)(telnetty_context_t*,
    const telnetty_terminal_snapshot_t*, uint32_t, uint64_t, void*);
typedef struct {
    telnetty_terminal_snapshot_t snapshot;
    uint64_t generation;
    telnetty_terminal_change_fn callback;
    void* user_data;
} telnetty_terminal_watch_t;
static TELNETTY_UNUSED void telnetty__terminal_observe(telnetty_context_t* ctx,
    uint8_t option, void* user_data) {
    if (option != TELNETTY_TELOPT_TTYPE && option != TELNETTY_TELOPT_CHARSET &&
        option != TELNETTY_TELOPT_NAWS) return;
    telnetty_terminal_watch_t* w = (telnetty_terminal_watch_t*)user_data;
    telnetty_terminal_snapshot_t next;
    if (telnetty_terminal_snapshot(ctx,&next) != 0) return;
    uint32_t mask = telnetty_terminal_changed(&w->snapshot,&next);
    if (!mask) return;
    w->snapshot = next; ++w->generation;
    if (w->callback) w->callback(ctx,&w->snapshot,mask,w->generation,w->user_data);
}
/* Attach unique caller-owned watcher. Silent initial read. Return 0 or -1.
 * Keep storage live until detach/destroy; never share between contexts. */
static TELNETTY_UNUSED int telnetty_terminal_watch(telnetty_context_t* ctx,
    telnetty_terminal_watch_t* w, telnetty_terminal_change_fn cb, void* user_data) {
    if (!ctx || !w || ctx->terminal_observer) return -1;
    if (telnetty_terminal_snapshot(ctx,&w->snapshot) != 0) return -1;
    w->generation=0; w->callback=cb; w->user_data=user_data;
    ctx->terminal_observer_data=w; ctx->terminal_observer=telnetty__terminal_observe;
    return 0;
}
/* Detach exact watcher; no callback. Destruction does not free watcher. */
static TELNETTY_UNUSED int telnetty_terminal_unwatch(telnetty_context_t* ctx,
    telnetty_terminal_watch_t* w) {
    if (!ctx || !w || ctx->terminal_observer != telnetty__terminal_observe ||
        ctx->terminal_observer_data != w) return -1;
    ctx->terminal_observer=NULL; ctx->terminal_observer_data=NULL; return 0;
}
#endif
#ifdef __cplusplus
}
#endif
#endif
