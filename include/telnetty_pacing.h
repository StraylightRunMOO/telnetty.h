/* Optional negotiation pacing policies. C99, independent of the parser,
 * allocation-free, caller-owned storage. No clock, scheduler or libm.
 * SPDX-License-Identifier: MIT */
#ifndef TELNETTY_PACING_H
#define TELNETTY_PACING_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TELNETTY_PACE_EAGER = 0,
    TELNETTY_PACE_FIXED,
    TELNETTY_PACE_AIMD,
    TELNETTY_PACE_HAWKES
} telnetty_pace_mode_t;

typedef struct {
    telnetty_pace_mode_t mode;
    uint16_t initial_window, max_window; /* Outstanding requests, not bytes. */
    uint16_t half_life_ms; /* Power of two 1..1024; also AIMD cut cooldown. */
    uint16_t threshold;   /* Weighted active events; nonzero. */
    uint16_t max_pause_ms; /* Maximum Hawkes-only admission holdoff. */
} telnetty_pace_config_t;

typedef struct {
    telnetty_pace_config_t config;
    uint64_t now_ms, last_sent_ms, last_cut_ms;
    uint32_t excitation_q16;
    uint16_t window, completions;
    uint8_t half_shift;
    bool cut_seen;
} telnetty_pacer_t;

typedef struct {
    uint16_t count;            /* Upper bound on additional initiations. */
    uint16_t effective_window; /* Includes current predictive reduction. */
    bool timed_retry;         /* Prediction can change without I/O. */
    uint64_t retry_at_ms;       /* Absolute owner-clock timestamp. */
} telnetty_pace_decision_t;

/* Configuration is copied. 0 success, -1 invalid (destination unchanged).
 * now_ms is a monotonic owner clock; zero is valid. All policies respect
 * the configured hard max_window and the caller's hard available slots.
 * All operations are same-owner, nonblocking, nonallocating and do not
 * mutate Telnetty state or retain any caller pointers. */
static inline int telnetty_pacer_init(telnetty_pacer_t* p,
    const telnetty_pace_config_t* c, uint64_t now_ms) {
    if (!p || !c || c->mode < TELNETTY_PACE_EAGER || c->mode > TELNETTY_PACE_HAWKES ||
        !c->initial_window || c->initial_window > c->max_window ||
        !c->half_life_ms || c->half_life_ms > 1024u ||
        (c->half_life_ms & (c->half_life_ms - 1u)) ||
        !c->threshold || !c->max_pause_ms) return -1;
    telnetty_pacer_t v;
    v.config = *c; v.now_ms = now_ms; v.last_sent_ms = now_ms; v.last_cut_ms = now_ms;
    v.excitation_q16 = 0; v.completions = 0; v.cut_seen = false; v.half_shift = 0;
    v.window = c->mode == TELNETTY_PACE_EAGER ? c->max_window : c->initial_window;
    for (uint16_t n = c->half_life_ms; n > 1u; n >>= 1u) ++v.half_shift;
    *p = v;
    return 0;
}

/* Fixed-point exponential decay: whole half-lives are shifts, remaining
 * powers of two multiply precomputed round(2^(-1/2^k)*65536).
 * Truncate arithmetic; decaying repeatedly can lose small fractions,
 * never invents excitation. No floating point or dynamic tables. */
static inline uint32_t telnetty__pace_decay(uint32_t x, uint64_t dt, uint8_t shift) {
    static const uint32_t factors[10] = {
        46341u,55109u,60097u,62757u,64132u,64830u,65182u,65359u,65447u,65492u
    };
    uint64_t whole = dt >> shift;
    if (whole >= 32u) return 0;
    x >>= (unsigned)whole;
    for (uint8_t k = 1; k <= shift && x; ++k) {
        if (dt & (UINT64_C(1) << (shift-k)))
            x = (uint32_t)(((uint64_t)x * factors[k-1u]) >> 16u);
    }
    return x;
}
static inline void telnetty__pace_clock(telnetty_pacer_t* p, uint64_t now_ms) {
    if (now_ms <= p->now_ms) return;
    if (p->config.mode == TELNETTY_PACE_HAWKES && p->excitation_q16)
        p->excitation_q16 = telnetty__pace_decay(p->excitation_q16,now_ms-p->now_ms,p->half_shift);
    p->now_ms = now_ms;
}

/* Feed completed requests and other observed control events, not input
 * bytes or guessed remote backlog. A completed exchange contributes 1/4
 * event to excitation, other control contributes one. Local measured
 * pressure reduces AIMD once per half-life; quiet completed windows
 * increment it. Count completions only once, including refusals/timeouts
 * if the caller defines those as completion (timeouts should signal
 * pressure). Backward timestamps are clamped. */
static inline void telnetty_pacer_observe(telnetty_pacer_t* p, uint64_t now_ms,
    uint16_t completed, uint16_t other_control, bool pressure) {
    if (!p) return;
    telnetty__pace_clock(p,now_ms);
    if (p->config.mode == TELNETTY_PACE_HAWKES) {
        uint64_t x = (uint64_t)p->excitation_q16 +
            ((uint64_t)completed << 14u) + ((uint64_t)other_control << 16u);
        p->excitation_q16 = x > UINT32_MAX ? UINT32_MAX : (uint32_t)x;
    }
    if (p->config.mode != TELNETTY_PACE_AIMD && p->config.mode != TELNETTY_PACE_HAWKES) return;
    if (pressure) {
        p->completions = 0;
        if (!p->cut_seen || p->now_ms - p->last_cut_ms >= p->config.half_life_ms) {
            p->window = p->window > 1u ? (uint16_t)(p->window / 2u) : 1u;
            p->cut_seen = true; p->last_cut_ms = p->now_ms;
        }
    } else {
        uint32_t total = (uint32_t)p->completions + completed;
        if (total >= p->window) {
            if (p->window < p->config.max_window) ++p->window;
            p->completions = 0;
        } else p->completions = (uint16_t)total;
    }
}

static inline uint64_t telnetty__pace_add(uint64_t t, uint64_t d) {
    return t > UINT64_MAX-d ? UINT64_MAX : t+d;
}

/* Decide admission. outstanding = caller's actual unsettled directions;
 * available = caller's minimum of pending intents and HARD protocol/
 * receive-credit slots (not a byte capacity). urgent bypasses soft
 * Hawkes gating, never the base window or available. When the base
 * window is full, wait for settlement/timeout; when available is zero,
 * wait for a hard-credit change. A timed_retry is only a prediction
 * recheck; an I/O event can trigger an earlier decision. Count isn't
 * reserved; caller must still check send results and update outstanding.
 * Backward time clamps. NULL returns zero. */
static inline telnetty_pace_decision_t telnetty_pacer_budget(telnetty_pacer_t* p,
    uint64_t now_ms, uint16_t outstanding, uint16_t available, bool urgent) {
    telnetty_pace_decision_t d = {0,0,false,0};
    if (!p) return d;
    telnetty__pace_clock(p,now_ms);
    uint16_t w = p->window;
    d.effective_window = w;
    if (!available || outstanding >= w) return d;
    if (p->config.mode == TELNETTY_PACE_HAWKES && !urgent) {
        uint32_t threshold = (uint32_t)p->config.threshold << 16u;
        uint32_t level = p->excitation_q16 / threshold;
        if (level) {
            uint32_t reduced = (uint32_t)w / (1u+level);
            w = reduced > 1u ? (uint16_t)reduced : 1u;
            d.effective_window = w;
            uint64_t elapsed = p->now_ms - p->last_sent_ms;
            uint64_t delay = p->config.half_life_ms / 4u;
            if (!delay) delay = 1;
            if (elapsed < p->config.max_pause_ms) {
                uint64_t left = p->config.max_pause_ms - elapsed;
                if (delay > left) delay = left;
            } else if (outstanding < w) {
                /* Guaranteed one initiation after bounded predictive
                 * holdoff, provided hard credit and window permit it. */
                d.count = 1;
                return d;
            }
            if (p->now_ms != UINT64_MAX) {
                d.timed_retry = true;
                d.retry_at_ms = telnetty__pace_add(p->now_ms,delay);
            } else if (outstanding < w) d.count = 1;
            return d;
        }
    }
    if (outstanding < w) {
        uint16_t room = (uint16_t)(w-outstanding);
        d.count = room < available ? room : available;
    }
    return d;
}
/* Record actual successful dispatch, not a probe or failed enqueue.
 * Count >0 resets the predictive holdoff clock; zero is a no-op.
 * Caller remains responsible for the negotiation ledger and priorities. */
static inline void telnetty_pacer_sent(telnetty_pacer_t* p, uint64_t now_ms, uint16_t count) {
    if (!p || !count) return;
    telnetty__pace_clock(p,now_ms);
    p->last_sent_ms = p->now_ms;
}
#ifdef __cplusplus
}
#endif
#endif
