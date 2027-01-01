# Telnetty

A C99 header-only TELNET library for people who don't want to step on rakes while wrangling state machines and parsers. It handles the framing, the RFC 1143 Q-method, and the usual MUD extensions. Sockets, event loops, and rationalizations for why a frog drops a codpiece when you grease him remain the responsibility of the library consumer. If you wanted a full TCP stack, TLS, or a reason to feel good about still using TELNET, this is not it.

Modules are optional in the ordinary C sense: include the headers you call and define the corresponding `*_IMPLEMENTATION` macro before those includes. The headers compile clean under `-std=c99 -Wall -Wextra -Wpedantic -Werror` (also C11/C17, and from C++11 onward) with no POSIX feature macros required. Every function is `static`, so each translation unit that actually calls Telnetty gets its own private copy and they link without fighting. We have all been burned by the alternative.

## Quickstart

The shortest path that does something useful. One context, echo, NAWS, and a willingness to compress if the peer asks nicely. It doesn't try to be clever. It will also not segfault on the first IAC.

```c
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_OPTIONS_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION

#include "telnetty_core.h"
#include "telnetty_options.h"
#include "telnetty_compression.h"

static void on_event(telnetty_context_t *ctx,
                     telnetty_event_type_t event,
                     const telnetty_event_data_union_t *data,
                     void *user_data) {
    (void)user_data;
    if (event == TELNETTY_EVENT_DATA) {
        /* Borrowed. Copy it if you need it later. */
        telnetty_send(ctx, data->data.data, data->data.length);
    }
}

int main(void) {
    telnetty_context_t *ctx = telnetty_create(on_event, NULL);
    if (!ctx) return 1;

    telnetty_tick(ctx, 0);                    /* start the clock */
    telnetty_set_negotiation_timeout(ctx, 5000);
    telnetty_enable_echo(ctx);
    telnetty_enable_naws(ctx);
    telnetty_compression_auto_negotiate(ctx, 1);

    /* In your read loop: */
    /* uint8_t buf[4096]; ssize_t n = read(fd, buf, sizeof buf); */
    /* if (n > 0) telnetty_process(ctx, buf, (size_t)n); */

    /* Then drain the output buffer to the socket. */
    /* Do not call telnetty_flush until every queued byte has left. */

    telnetty_destroy(ctx);
    return 0;
}
```

That is the entire happy path. Everything else is either more options or the same pattern with different callbacks. We have not invented a new way to feed bytes to a state machine.

## What it supports

### Standard TELNET options

BINARY, ECHO, SUPPRESS-GO-AHEAD, STATUS, TIMING-MARK, TERMINAL-TYPE, NAWS, TERMINAL-SPEED, LINEMODE, REMOTE-FLOW-CONTROL, NEW-ENVIRON, CHARSET, and END-OF-RECORD. The Q-method state machine (RFC 1143) helps avoid a lot of footguns while negotiating them.

### MUD and terminal protocols

| Protocol | What it does | Notes |
| --- | --- | --- |
| MSDP | Structured variable updates | Flat and nested callbacks |
| GMCP | JSON package messages | You parse the JSON; we just deliver the text |
| MTTS | Terminal capability reporting | Explicit server and client roles; three-cycle TTYPE exchange |
| MSSP | Server status values | |
| MXP | Inline tag tokenization | Reports tags; does not render or decide which ones are safe |
| ZMP | NUL-delimited commands and arguments | Subnegotiation payloads |
| MSP | Inline sound and music triggers | Reports them; does not play them |
| ATCP | Package and message subnegotiation | Option 200 |
| MCCP2 / MCCP3 | MUD compression, both directions | Server and client sides; requires zlib |
| MCCP1 | Legacy option negotiation | Negotiation only; no built-in inflate path |
| MCP 2.1 | In-band line messages | `#$#` framing; not a TELNET option |
| MNES | Standard MUD environment variables | Sent through NEW-ENVIRON |

ANSI, 256-color, true-color, and selected OSC helpers live in the color module. StartTLS only signals the protocol transition; TLS itself belongs to your TLS library and your socket code. WebSocket framing is not here and is not coming.

## Server-side capability readiness

For a server that owns the transport and wants to resolve capabilities before
its welcome banner, use the explicit negotiation helpers:

```c
const char* charsets[] = {"UTF-8", "US-ASCII"};
telnetty_context_t* ctx = telnetty_create_compact(event_cb, user_data, 0, 0);
if (!ctx)
    return -1;
if (telnetty_enable_mtts_server(ctx) < 0 ||
    telnetty_enable_charset(ctx, charsets, 2) < 0 ||
    telnetty_enable_naws(ctx) < 0) {
    telnetty_destroy(ctx);
    return -1;
}
/* Transport drains queued negotiation bytes, feeds incoming bytes and
 * owns a bounded readiness deadline. No printable banner yet. */
```

- MTTS: `telnetty_mtts_complete` reports a settled server exchange; distinguish
  an unknown mask from a known zero mask with `telnetty_mtts_flags_known`.
  The separate terminal-name and client-name getters return borrowed strings,
  valid until replaced or destroyed. A three-query legacy TTYPE exchange or
  explicit TTYPE refusal settles without inventing capability bits.
- CHARSET: the active server advertises its entire configured list; the
  passive `telnetty_enable_charset_client` helper responds with a mutual name.
  `telnetty_get_charset` is non-NULL after acceptance and
  `telnetty_charset_refused` distinguishes refusal from pending. A selected
  charset is a negotiated name, not a promise that the codec transcodes bytes.
  Install each role once. Crossed active requests are declined rather than
  silently replacing an outstanding request.
- NAWS: the current dimensions are available after WILL and a valid four-byte
  update; WONT invalidates them. A zero dimension is a valid reported value
  (unspecified), not an 80x24 default.
- The existing `TELNETTY_EVENT_SB` remains a raw, pre-handler event.
  `TELNETTY_EVENT_SE` fires after the handler, so getters can be inspected
  when publishing a capability snapshot or a resize notification. Neither
  callback grants ownership of its payload, which is valid only during the
  callback. A post-handler event means a frame was delimited, not necessarily
  that its semantic contents were valid; check the getters.
- Drain the queued negotiation bytes as usual. The caller, not Telnetty,
  determines the deadline, conservative fallback policy, and when to release
  printable output. A quiet client must not hold the banner forever.

The compact constructor omits the legacy input buffer (input is borrowed
during processing) and defaults both initial queues to 256 bytes. Queues
still grow to the configured compile-time limit. It returns NULL on
allocation failure or an invalid size. The original constructor is unchanged
for applications that inspect the legacy input buffer. Link-time external
synchronization is not provided: use one owner for each context, serialize
calls, and never recursively feed or destroy the context from callbacks.

Plain application data and complete SB frames are appended atomically on
success; if the queue cannot accommodate the whole escaped frame, no bytes
from that frame are committed. The input and output queue must not alias.
Once a custom output filter fails or short-writes, retire the stream rather
than retrying it: a stateful transform cannot in general roll back.
Likewise, retire on a negative process return. The transport is responsible
for partial socket writes and must not discard unwritten bytes. A malformed
or oversized SB is discarded through its closing IAC SE without treating
its tail as printable data.

## Terminal snapshots and stable output draining

`telnetty_terminal.h` exposes a copyable, transport-neutral
`telnetty_terminal_snapshot_t`. Its value types and semantic comparison
helpers do not depend on the Telnet parser, so another transport can fill
the same representation from its own evidence. Enable the adapter with
`TELNETTY_TERMINAL_IMPLEMENTATION` alongside the core, options and MUD
implementation macros.

- Type, charset and size each have unrequested, pending, known, and
  unavailable states. A refusal or a Q-method timeout that returns the
  relevant direction to NO settles that dimension, but does not invent
  evidence. A silent peer after agreeing to an option still needs a
  transport-owned readiness deadline.
- MTTS flags (including explicit zero), color level, feature knowledge,
  negotiated charset, and dimensions are separate fields. Advertised UTF-8
  support does not mean UTF-8 was selected. Terminal names do not imply
  truecolor; no automatic terminal-name heuristics are applied. Width/height
  zero can be a known, unspecified dimension.
- `telnetty_terminal_snapshot(ctx, &snapshot)` copies a value. Install one
  caller-owned `telnetty_terminal_watch_t` with `telnetty_terminal_watch`
  to receive meaningful changes after built-in handlers (before the SE
  event). The initial snapshot is silent; subsequent changes increment its
  generation. Repeated identical NAWS reports do not notify.
- Watch callbacks run synchronously on the serialized owner. Copy the
  snapshot if you need to queue an asynchronous event. Never yield,
  detach, destroy, or recursively mutate from the watcher callback.
  Call `telnetty_terminal_unwatch` or destroy before releasing storage.

The opt-in `telnetty_output_enable(ctx, max_pending, initial_spare)`
interface is designed for a single writer coroutine that can suspend
while waiting for a transport write. It swaps the producer queue with an
empty standby buffer in constant time; the detached byte range is
immutable across subsequent producer calls, even reallocations. The
aggregate queued wire bytes, including unacknowledged detached bytes, are
limited by max_pending (zero means MAX_BUFFER_SIZE).

```c
telnetty_output_view_t view;
int rc = telnetty_output_acquire(ctx, &view);
if (rc == 1) {
    /* Write view.data[0..view.length) through your transport; may suspend
     * on the owner thread. Only the sole writer may perform this step.
     * Then acknowledge exactly the bytes accepted by that transport. */
    /* telnetty_output_consume(ctx, &view, actual_written); */
}
```

Acquire returns 1 (nonempty), 0 (empty), or -1 (misuse/retired stream).
Reacquire after each positive acknowledgement. A short write advances an
offset, never compacts the remaining bytes; invalid/stale acknowledgements
fail unchanged. Generation plus pointer and remaining length validate the
view. The transport owns retries, cancellation, wakeups and teardown.
Do not destroy the context while a transport still holds its view. All
Telnetty calls must run on the same serialized owner; this is not an
atomic or multi-threaded queue.

`telnetty_output_pending` and `telnetty_output_credit` report the total
backlog and remaining wire-byte budget. Plain frames that exceed credit
fail atomically; retry only after draining. Stateful output failure
(`telnetty_output_failed`) requires retiring the stream, including a
failed peer-triggered compression transition. MCCP frame admission in drain
mode rolls back on ordinary backpressure (see below). If parsing
returns negative, retire rather than replaying a partly consumed input.
A control reply that cannot be queued can also require dropping the
connection; enable the flow policy below to reserve room for protocol traffic.
Legacy get_output_buffer/flush are unavailable in opted-in mode, and
external code must not mutate or retain the producer buffer directly.

For bounded scratch memory, `telnetty_create_fixed` borrows two exclusive
output arrays (each out_capacity bytes) and an SB array (sb_capacity).
The aggregate backlog is out_capacity, not twice that. Scratch arrays
must be nonoverlapping and outlive the context. Descriptor, context,
option and compression metadata still allocate, but plain payload enqueue,
parse scratch, acquire and acknowledge do not allocate after creation.
A fixed SB payload exceeding scratch capacity is discarded through SE.
Dynamic queues may each retain their high-water capacity (up to twice
the configured backlog in total, plus existing initialization capacity).

### Backpressure and protocol reserve

After enabling drain mode (or constructing a fixed context), configure an
empty queue once:

```c
/* 64 KiB aggregate capacity, 4 KiB reserved for protocol traffic;
 * stop application admission at 48 KiB, reopen at 16 KiB. */
telnetty_output_flow_configure(ctx, 4096, 49152, 16384,
                               on_flow_event, scheduler_data);
```

Check the return code. The hard application cap is capacity minus reserve;
high and low govern admission hysteresis over the **aggregate** pending
wire bytes, including the detached lease. A single atomic frame may cross
high but never the hard application cap. Once high is reached, application
admission stops until pending falls to or below low. Protocol frames
continue to use all remaining capacity. There is one ordered wire FIFO:
reserve is admission headroom, not priority scheduling or a guarantee
that arbitrarily many control replies will fit. Credit returns only when
the writer acknowledges actual transport progress.

- `telnetty_output_send` returns a typed status: OK, WOULD_BLOCK,
  TOO_LARGE, NO_MEMORY, INVALID, or FATAL. Successful plain frames report
  their exact encoded wire length; WOULD_BLOCK reports the exact needed
  credit, including escaped IAC and SB framing. Oversized plain frames
  must be split or rejected, not parked. OOM is not flow control.
- `telnetty_output_send_sb(..., TELNETTY_OUTPUT_APPLICATION)` charges
  bulk structured messages to the application budget. Legacy
  `telnetty_send` also honors application pressure; legacy generic SB
  is protocol-class by default, as are WILL/WONT/DO/DONT, IAC commands,
  TTYPE and MSSP status responses. The existing GMCP/MSDP data,
  ATCP and ZMP send helpers use application admission; they retain their
  legacy integer return values. Use the typed SB API when the caller
  needs an exact retry threshold.
- `telnetty_output_credit` remains total protocol credit;
  `telnetty_output_application_credit` is zero when paused or fatal.
  All credits are instantaneous, not independent reservations.

**Coroutine integration:** keep one logical application producer (or
serialize multiple producers above this API). When a typed application
send returns WOULD_BLOCK, call `telnetty_output_arm(ctx, result.needed)`
on the serialized owner. A return of 1 means retry immediately; 0 means
the one-shot waiter was armed; -1 means invalid, impossible, fatal or
already armed. Park only after publishing the waiter/continuation to your
scheduler. Do not yield between taking the result and arming, or between
arming and publishing the park unless the scheduler provides a latched
wake. The writer continues independently.

The callback receives a bitmask of HIGH, LOW, WRITABLE and FAILED. HIGH
and LOW are once per transition; WRITABLE is once per arm and requires
both an open gate and enough credit for the requested frame. It may occur
later than LOW, or without either watermark transition. A notification is
not a reservation; retry admission when resumed. The callback may read
queue state and enqueue a runnable continuation, but must not reenter,
yield, mutate the context or destroy it. Cancel an abandoned waiter with
`telnetty_output_cancel_wait`; cancel/join the transport and producer
before destroying the context. No callback runs merely because a
context is destroyed. Callback storage remains caller-owned.

**Transactional filtered output:** unless logical submission is enabled,
MCCP2/3 use transactional frame admission in drain mode (also in the typed
send APIs). The entire TELNET frame, including
escaped IACs and SB framing, is compressed with one sync flush. An accepted
frame consumes its actual compressed wire bytes; a rejected trial does not
advance the live compressor, alter stats, expose speculative bytes, or
invalidate the detached writer lease. The exact compressed size is reported
as `needed` when a trial exceeds current credit, or TOO_LARGE when it exceeds
the class's hard cap. If the gate is already paused or credit is zero,
WOULD_BLOCK can return `needed=1` without attempting a trial; retry after
waking. NO_MEMORY is also retryable. A rejected trial can grow the producer's
allocated capacity, but never its published length. The configurable
`TELNETTY_COMPRESSION_MAX_FRAME` (default MAX_BUFFER_SIZE) bounds logical
input per trial before IAC escaping; split longer application writes.

The default uses zlib's `deflateCopy` (one transient extra compressor).
For high-rate small writes on memory-rich connections, opt in to
`telnetty_compression_set_mirror(ctx, true)` after enabling drain mode.
This retains a synchronized second compressor. Successful trials replay
into a discard sink rather than copying zlib state; a rejected trial drops
the mirror and the next trial clones the committed state. Setting false
releases the mirror. It costs a second deflate state per enabled connection
and extra compression CPU; benchmark both on your workload. The legacy
non-drain integer send path remains unchanged. Arbitrary custom hooks do
not support rollback and still fail terminally once they consume input.

**Transition ordering:** the start marker is plain; the finish trailer is
compressed; subsequent plain bytes must follow the trailer. Call
`telnetty_compression_finish_output(ctx)` to finish outbound MCCP atomically
without touching inbound compression. On WOULD_BLOCK drain protocol credit
and retry (do not enqueue post-compression data until OK); on NO_MEMORY,
retry after allocation pressure clears. `telnetty_compression_cleanup`
returns -1 instead of discarding the live stream on a blocked finish;
retry it before the last flush. Peer-driven start/stop transitions have
to fit the protocol lane: since the parser has consumed input, inability to
queue their marker/trailer remains terminal. Size the reserve for negotiation
bursts and trailers; it is not permission to replay a partially parsed read.
Neither copy mode nor mirror mode makes compressed queues allocation-free.

### Resumable logical output (recommended for coroutine transports)

The alternative to transactional wire admission is to accept an entire
logical TELNET record into an owned, bounded FIFO first, then pump it
through one persistent compressor as wire credit becomes available. It
requires neither a compressor clone nor a mirror. A frame can be larger
than the wire application cap; only the logical cap limits admission.
The logical and wire queues are separately bounded and have independently
reserved protocol headroom. Both retain a single FIFO; already accepted
application records cannot be overtaken by protocol replies.

Opt in once, **before negotiation or any outbound filter**, after drain and
wire flow setup. For example:

```c
/* Set up a 64 KiB wire queue (4 KiB protocol reserve). */
if (telnetty_output_enable(ctx, 65536, 4096) < 0 ||
    telnetty_output_flow_configure(ctx, 4096, 49152, 16384,
                                  on_flow_event, scheduler_data) < 0 ||
    telnetty_output_submit_enable(ctx, NULL, 16384, 2048,
                                  on_submit_event, scheduler_data) < 0) {
    /* Configuration/allocation failure. Retire context. */
}
```

The fourth argument is reserved **logical queue bytes**, not wire bytes.
The ring charges eight bytes of record metadata plus the escaped TELNET
payload (including SB framing). A three-byte Q-method command costs 11
logical bytes. The minimum logical reserve is 19 bytes (one command and
one transition record); choose more for realistic bursts. Both the wire
application capacity and wire protocol reserve must be at least eight
bytes, so zlib always has room to make flush progress after draining.
Pass an exclusive writable array of capacity bytes instead of NULL to
borrow caller storage through destroy. Dynamic mode allocates one ring
at configuration; fixed wire plus borrowed logical storage means no
payload allocation during pumping. Negotiation and zlib initialization
still allocate. The wire arrays may retain capacity up to 2x the aggregate
wire cap, plus initial preexisting capacity; the logical ring adds
exactly its configured capacity and a small descriptor.

**Producer:**

```c
telnetty_submit_result_t r = telnetty_output_submit(ctx, data, length);
if (r.status == TELNETTY_OUTPUT_WOULD_BLOCK) {
    int armed = telnetty_output_submit_arm(ctx, r.needed);
    /* 1 = retry now; 0 = publish/park with latched wake; -1 = error. */
}
```

OK means the caller's bytes have been copied/escaped into the logical
FIFO; the producer may immediately release or reuse its source memory.
WOULD_BLOCK leaves input, codec, and wire queue unchanged, and reports
exact logical credit needed including record metadata. TOO_LARGE requires
splitting or rejection. The pump retains the current record's entire
reservation until its sync flush completes, even when some input has
already been consumed by zlib. The logical callback has its own bits:
SUBMIT_WORK (empty->nonempty: wake the writer), SUBMIT_WRITABLE (one-shot
logical credit waiter), and SUBMIT_FAILED. As with wire flow callbacks,
query/schedule only, no reentrancy, mutation, or yielding. Cancel an
abandoned waiter with `telnetty_output_submit_cancel_wait`.

**Writer:** on SUBMIT_WORK and after each positive wire consume, call
`telnetty_output_pump(ctx)`, then acquire/transport/consume as before.
Pump returns OK when the logical FIFO is empty; WOULD_BLOCK if the next
step needs more wire credit; NO_MEMORY if reserving producer space or
initializing a compressor failed; FATAL if the stream must be retired.
Its wire_bytes field reports actual progress even on WOULD_BLOCK or
NO_MEMORY: never resubmit accepted data or replay a pump. An allocation
failure before a codec step leaves that step unchanged; previously
produced bytes remain queued. Retry after draining or allocation pressure
clears. Acquire and consume themselves still never pump or allocate.
Drive the writer until **both** submit_pending and wire pending are zero.
An accepted logical-only record also starts the stall timer. Pump advances
already accepted records up to the hard class wire cap, irrespective of
the wire admission high/low hysteresis. One serialized owner controls all
calls; the detached lease remains immutable across a pump.

Legacy integer send/option/SB helpers automatically use the logical FIFO
in this mode. The original exact-wire typed APIs
(`telnetty_output_send`, `telnetty_output_send_sb`,
`telnetty_compression_finish_output`) deliberately return INVALID on an
opted-in context, since silently changing wire-admission semantics or
bypassing earlier accepted records would break their contract. Use
`telnetty_output_submit_sb` for typed bulk SB and
`telnetty_compression_submit_finish` for an outbound finish barrier.
Mirrors and arbitrary custom output hooks are not supported in submit mode.

**Ordered transitions:** START and FINISH are logical protocol records.
START allocates the deflater before publishing the plain five-byte marker;
FINISH resumes Z_FINISH as necessary before publishing any subsequent
plain data. Negotiated and live pump state can differ while the queue is
backlogged. A stop/restart can queue before either marker reaches the
writer. `telnetty_compression_submit_finish` is idempotent: OK accepts the
barrier, not a completed stream; later records are plain and cannot
overtake it. `telnetty_compression_cleanup` in this mode also queues a
finish barrier (and removes inbound compression); pump/drain before
closing. Peer-triggered transitions that exhaust logical protocol reserve
still fail terminally, since the input cannot be replayed. The receive
transport must also retire on a negative parser result or output_failed.
For negotiation pacing, use logical protocol credit (11 bytes per raw
three-byte request) rather than wire credit. Protocol boundaries such as
STARTTLS must be drained before switching the underlying transport.

By default the pump flushes each logical record separately. After enabling
the logical queue, optionally call `telnetty_output_submit_batch(ctx, 16)`
with both queues empty. The limit is 1..64 records. Only adjacent application
DATA records already in the queue share a sync flush; raw commands, SB
(including application SB), START/FINISH, and the current queue tail remain
flush boundaries. A decision is latched across partial pump calls. There is
no timer and a single prompt never waits for future input. The wire class of
each record is unchanged; protocol reserve cannot be consumed by app data.
Previously accepted data may be retained in the compressor until the
current group flushes, so drain **both** queues as before.

`benchmarks/bench_compression_batch.c` compares equal bursts at grouping
limits 1 and 16 (median five streams, GCC 14.2, Xeon Platinum 8573C,
zlib 1.3.1 level 6, C99 `-O3 -march=native`, drain per burst).
The corpus repeats 128 frames; these are synthetic costs, not socket latency.

| Payload | Burst | Per-record µs/frame | Grouped µs/frame | Wire/input before → after |
|---|---:|---:|---:|---:|
| 64 B text | 1 | 1.701 | 1.749 | 13.85% → 13.85% |
| 64 B text | 4 | 1.939 | 0.846 | 13.85% → 3.89% |
| 64 B text | 16 | 2.147 | 0.405 | 13.85% → 1.86% |
| 512 B random | 16 | 50.549 | 13.532 | 102.32% → 100.49% |

### Compression benchmark

The reproducible `benchmarks/bench_compression_flow.c` compares legacy,
transactional copy, transactional mirror and resumable logical admission
with 64/512/4096-byte frames and text, random, and IAC-heavy corpora.
Trial order rotates to mitigate host drift.

Example (Xeon Platinum 8573C, GCC 14.2, zlib 1.3.1, C99
`-O3 -march=native`, level 6, median of five streams, drain every frame;
microseconds/frame, lower is better):

| Input | Legacy | Copy | Mirror | Resume |
|---|---:|---:|---:|---:|
| 64 B text | 1.68 | 42.33 | 3.05 | 1.37 |
| 64 B IAC-heavy | 14.78 | 31.80 | 2.47 | 1.28 |
| 512 B text | 2.64 | 33.33 | 5.19 | 2.62 |
| 512 B random | 58.00 | 73.77 | 76.61 | 42.70 |
| 4096 B text | 13.17 | 44.56 | 26.67 | 13.31 |
| 4096 B random | 399.46 | 144.95 | 226.46 | 113.83 |
| 4096 B IAC-heavy | 1403.48 | 583.01 | 1001.94 | 492.58 |

The legacy hook flushes each IAC run; all three new modes flush once per
logical record, explaining their wire-size and time advantages on binary
payloads. For the 64 B IAC-heavy corpus the wire/input ratios were 2.125
(legacy) and 0.156 (copy/mirror/resume). These are synthetic repeated
corpora in a shared cloud environment with a simulated uncongested writer,
not end-to-end socket throughput or representative client traffic. The
resumable path is tested separately with tiny wire caps and one-byte
acknowledgements; congestion throughput is not measured in this table.

### Writer progress deadline

Opt-in drain mode can now enforce a transport-owned write-progress
deadline using `telnetty_output_set_stall_timeout(ctx, ms)`. Zero disables
it. Once there is pending wire or accepted logical output and a clock sample,
the timer runs until both queues drain. Only positive acknowledgements via
`telnetty_output_consume` renew the deadline; enqueues, acquire, repeated
zero-byte writes and stale acknowledgements do not.

Drive `telnetty_tick(ctx, now_ms)` from the same serialized owner with a
monotonic millisecond clock, before processing I/O and at the next
deadline. Zero is a valid first tick; backwards timestamps are ignored.
Use `telnetty_output_stall_deadline(ctx, &deadline_ms)` to schedule a
timer without polling; the timestamp is derived from the latest observed
clock, not an internal timer. An acknowledgement must be processed before
the deadline expires. On expiry the context marks output failed, issues
one FAILED flow notification (if configured) and reports
`TELNETTY_ERR_OUTPUT_STALL`. Do not send or acquire again; the transport
must cancel/join its tasks and close the connection. Telnetty never
closes a socket or destroys a context from its own timer.

### Stream-aware receive admission and negotiation reply credit

The optional receive policy uses the already-existing RFC 1143 Q-method
option states to attribute extra receive credit to an outstanding
request. Set it up **before input and before initiating negotiations**:

```c
telnetty_set_negotiation_timeout(ctx, 5000);
telnetty_set_rate_limit(ctx, 64 * 1024, 100);
if (telnetty_receive_credit_configure(ctx, 16) < 0) {
    /* invalid configuration */
}
telnetty_tick(ctx, now_ms);
```

- Configure once. Limit 0 enables stream-aware admission but no extra
  reply credits; 1..512 bounds simultaneously credited directions. A
  nonzero cap requires a nonzero negotiation timeout. Defaults retain
  the legacy whole-read policy when not configured.
- Each successfully queued initiating command can mint one credit for
  its option and direction (local WILL/WONT expects DO/DONT; remote
  DO/DONT expects WILL/WONT). Repeated offers and queued opposite
  intentions do not mint extra credit. A matching reply consumes the
  associated credit exactly once and is exempt from the base byte/IAC
  buckets. If it triggers a newly queued opposite request, that new
  exchange may acquire credit. At the cap, other requests still go out
  normally but their replies pay normal rates.
- Ordinary data, other option directions, uncredited responses and
  subnegotiations pay normal rates; the policy is not a blanket receive
  budget increase. Two prefix bytes may be held pending classification
  across reads. The existing per-option timeout conservatively covers
  both WANT directions; settlement or timeout releases their credits.
  Disabling negotiation timeouts revokes all remaining special credits.
  The caller must drive the clock. Credits are allocated at enqueue, not
  socket acknowledgement; Telnet has no transaction identifiers.
- `telnetty_receive_reply_credit` returns the outstanding count;
  `telnetty_receive_reply_used` returns the cumulative matched count.
  The Q option struct holds two bits in its existing padding; there is
  no additional per-option allocation or lookup table.
- Stream-aware mode charges decoded TELNET bytes and IAC octets (including
  escaped IAC pairs); it preserves the non-IAC run fast paths. Compressed
  wire and decompression resource budgets belong to the transport.
  A strict limit trip returns -1 and marks input failed; earlier parse
  units may already have been dispatched. **Retire, never replay.**
  Legacy behavior remains a return of 0 on a rejected batch. Do not
  use the legacy drop-and-continue behavior to recover a byte stream.

The base buckets now preserve fractional tokens across frequent
monotonic ticks and safely saturate after a long idle interval. For the
same byte/IAC caps, a reply reservation preserves base credit for other
traffic; when ordinary limits already accommodate the burst, it does not
make the remote peer reply faster.

```sh
cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
   -Iinclude benchmarks/bench_receive_credit.c -o bench_receive_credit
./bench_receive_credit
```

The burst experiment holds time fixed and varies simultaneous requests and
credit caps. The cost experiment measures 3.2 million Q-method
request/reply exchanges per trial, with preallocated option slots,
fixed output scratch, and generous identical base budgets. DATA timing
uses 1 KiB runs with an observable callback checksum. Five trials; no
real sockets or scheduler, and no claim of link throughput.

### Optional negotiation pacing (experimental)

`telnetty_pacing.h` is an independent C99, header-only scheduling policy
with no Telnetty core dependency, no allocations, no floating point or
libm, and no implicit activation. It does not send frames, implement
a transport, or maintain a second request ledger. The caller owns the
ordered intent queue, current unsettled directions, deadlines and
scheduler. The four explicitly selected policies are eager, fixed
window, AIMD, and a Hawkes-inspired assisted AIMD window.

```c
telnetty_pacer_t pacer;
const telnetty_pace_config_t config = {
    TELNETTY_PACE_FIXED, 4, 16, 16, 4, 12
};
if (telnetty_pacer_init(&pacer, &config, now_ms) < 0) {
    /* invalid configuration */
}
/* Each owner-thread wake:
 * 1. Observe completed directions and other control events once, along
 *    with LOCAL pressure (e.g. saturated read quantum, output backlog).
 * 2. Compute actual outstanding count and hard additional slots from
 *    your pending intents, reply credits and output admission.
 * 3. Ask the policy for a budget:
 *
 * telnetty_pacer_observe(&pacer, now_ms, completed, other_control, pressure);
 * telnetty_pace_decision_t d = telnetty_pacer_budget(
 *     &pacer, now_ms, outstanding, hard_slots, urgent);
 *
 * 4. Send up to d.count highest-priority intents; verify every send
 *    succeeded, and update your actual outstanding count.
 * telnetty_pacer_sent(&pacer, now_ms, successful_dispatches);
 *
 * 5. Recompute after sending if pending intents remain; schedule
 *    d.retry_at_ms if d.timed_retry is true. Otherwise wait on a
 *    relevant settlement, deadline or hard-credit change.
 */
```

A hard slot is an initiator the caller is willing and able to queue, not a
raw byte count; a filtered writer can still reject the actual frame.
Do not treat `telnetty_receive_reply_credit` as the total outstanding
count: uncredited WANT states can exist. Urgent can bypass the predictive
soft holdoff near a required capability deadline, never the current
base window, max window, or real available slots. The caller must have
its own readiness fallback for silent peers; this policy cannot make a
blocked transport or remote client progress.

For the Hawkes variant, a completed reply contributes 1/4 weighted
event and other control events contribute one. The excitation decays
with an exponential kernel using Q16 arithmetic, a power-of-two
half-life (1..1024 ms), and precomputed multipliers. It is a
**Hawkes-inspired heuristic**, not a statistically fitted point process
or a forecast of exact future bytes. Above threshold it reduces the
effective window and defers until a periodic recheck or the configured
bounded holdoff permits one send, if the effective window has room.
AIMD responds only to observed local pressure, cuts at most once
per half-life, and increments after a quiet completed window. No model
can spend credit it does not have or predict a peer's response with
certainty.

#### Initial evaluation

```sh
cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
   -Iinclude benchmarks/bench_negotiation_pacing.c -o bench_pacing
./bench_pacing
```

The harness uses the real parser, Q-method, stable output drains and
strict reply-credit admission, with a deterministic **synthetic** virtual
transport. Sixteen option requests, first four prioritized, 31 paired
jitter seeds per workload, per-ms RX/TX service limits, background SB
traffic and configurable delayed follow-up SB frames. The controller
sees local saturation/parsed events, never the simulator's hidden
waiting receive FIFO. No actual client traces or sockets. The first-four
Q-method settlement time is only a readiness proxy (not full
TTYPE/MTTS/CHARSET payload readiness). Rate failures retire the stream;
medians for timings are over completed runs, peak queues over all runs.

Initial results on GCC 14.2, Xeon Platinum 8573C, native -O3:

| Workload | Policy | First 4 (ms) | All 16 (ms) | Peak waiting RX (bytes) |
|---|---|---:|---:|---:|
| Quiet | Eager | 16 | 16 | 15 |
| Quiet | Fixed 4 | 16 | 59 | 6 |
| Quiet | AIMD / Hawkes | 16 | 53 | 6 |
| Clustered | Eager | 27 | 41 | 1290 |
| Clustered | Fixed 4 | 23 | 88 | 204 |
| Clustered | AIMD | 23 | 124 | 201 |
| Clustered | Hawkes | 23 | 160 | 174 |
| Busy attach | Eager | 37 | 59 | 1648 |
| Busy attach | Fixed 4 | 30 | 99 | 415 |
| Busy attach | AIMD | 52 | 197 | 230 |
| Busy attach | Hawkes | 70 | 236 | 230 |
| High RTT | Eager | 94 | 96 | 122 |
| High RTT | Fixed 4 | 94 | 359 | 74 |
| High RTT | AIMD / Hawkes | 94 | 356 | 74 |

The rate-tight workload failed 31/31 times for every policy because
follow-up SB traffic exceeds the ordinary IAC budget on these time
scales. No policy should claim the reply-credit exemptions cover SB.
Sensitivity checks (threshold/half-life/holdoff of 8/8/4, 4/16/12,
2/32/16) showed no convincing general gain over a fixed window.
Per simulated observation+decision median costs on the above host:
eager 5.20 ns, fixed 4.69 ns, AIMD 5.44 ns, Hawkes 9.21 ns; 56-byte
caller-owned state. This is a microbenchmark, not event-loop latency.

Recommendation: **start with fixed-window priority scheduling** for
congested attachment; eager can be beneficial on quiet or high RTT
connections. Keep AIMD and Hawkes explicit experimental choices,
not defaults. Receive-budget-aware admission for predicted follow-up
traffic is a separate hypothesis. Validate all of these against real
client traces before choosing production defaults.

### Flow microbenchmark

```sh
cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
   -Iinclude benchmarks/bench_output_flow.c -o bench_output_flow
./bench_output_flow
```

The synthetic workload sends 64 MiB in 1 KiB application frames, with
the 64/4/48/16 KiB policy above, a NOP every 128 acknowledgements, and
64-, 512- or 4096-byte short writes. Both implementations use the same
flow policy; one retries after every acknowledgement, the other only
on an armed credit notification. Five alternating trials, fixed scratch,
no socket or coroutine scheduler in the timed region. Measure real
end-to-end latency separately.

### Drain microbenchmark

```sh
cc -std=c99 -O3 -march=native -Wall -Wextra -Wpedantic -Werror \
   -Iinclude benchmarks/bench_output_drain.c -o bench_output_drain
./bench_output_drain
```

This compares conventional contiguous-buffer tail compaction after a
partial write against the detached drain API. It uses 64 KiB batches,
256 iterations, five alternating trials, and synthetic acknowledgement
sizes; it includes encoding and checksum reads, but no real socket or
coroutine scheduling. An application which already maintains a safe
offset instead of compaction will not see the same speedup.

## Build and tests

You need a C99 compiler. CMake 3.10 or newer builds the project. zlib enables compression; libuv is only needed for the libuv server example. The optional Suspenders example needs a C11 compiler and the two external headers described below. None of this is exotic. If it fails to build, the problem is probably local.

```sh
cmake -S . -B build -DBUILD_TESTS=ON -DBUILD_EXAMPLES=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Besides the unit tests, the suite compiles every header on its own and together as strict C99 and occasionally as C++ with warnings as errors. When `python3` is available it also runs the example servers over real sockets against a scripted client that negotiates MCCP2 and MCCP3. There is also MANIAC (**M**arkov **A**lgorithm for **N**uking **I**nterpret **A**s **C**ommand), a deterministic Markov fuzz harness built from real wire traces, because hoping the parser survives adversarial input is not a strategy.

| CMake option | Default | Effect |
| --- | --- | --- |
| `BUILD_TESTS` | OFF | Build and register the test programs |
| `BUILD_EXAMPLES` | ON | Build examples that have their dependencies |
| `ENABLE_ZLIB` | ON | Look for zlib and enable compression when found |
| `ENABLE_DEBUG` | OFF | Define `TELNETTY_DEBUG_MEMORY` |
| `BUILD_DOCS` | OFF | Add a Doxygen target |
| `BUILD_SUSPENDERS_EXAMPLE` | OFF | Build the coroutine example (also set both dependency include paths) |

To build without zlib, configure with `-DENABLE_ZLIB=OFF`. The library still builds; the MCCP enable/accept calls return `-1`. You will notice.

### Use it from CMake

The `telnetty::telnetty` target carries the include path and, when zlib was found, the `TELNETTY_HAVE_ZLIB` definition and the zlib link.

```cmake
# Installed copy
find_package(telnetty 1.2 REQUIRED)

# Vendored checkout
add_subdirectory(third_party/telnetty.h)

# Fetched at configure time
include(FetchContent)
FetchContent_Declare(telnetty
    GIT_REPOSITORY https://github.com/StraylightRunMOO/telnetty.h.git
    GIT_TAG v1.2.0)
FetchContent_MakeAvailable(telnetty)

target_link_libraries(my_mud PRIVATE telnetty::telnetty)
```

Examples are only built when Telnetty is the top-level project. Without CMake, add `include/` to your include path and, for compression, define `TELNETTY_HAVE_ZLIB` and link `-lz`. The old ways still work.

### Examples

The examples live in `examples/`. Each is one file you can read top to bottom. They are not production daemons. They are starting points that happen to compile.

| Program | What it shows |
| --- | --- |
| `server_simple [port]` | `poll()` chat server: line input, NAWS/TTYPE, MCCP2/MCCP3, color, partial writes, timeouts |
| `client_simple [host] [port]` | Line-mode client: answers TTYPE/NAWS, accepts MCCP2/MCCP3 |
| `server_libuv [port]` | Echo server on a libuv loop; built only when libuv is installed |
| `server_suspenders` | Optional C11 coroutine echo server: stable leases, bounded credit, readiness, MCCP2 |

`server_suspenders` is an optional POSIX C11 echo server using [Suspenders](https://github.com/StraylightRunMOO/suspenders.h) >= 1.3.0 and [Memento](https://github.com/StraylightRunMOO/memento) 3.x. It demonstrates the transport-independent Telnetty output and readiness APIs over actual TCP sockets.

```sh
cmake -S . -B build-suspenders \
  -DBUILD_SUSPENDERS_EXAMPLE=ON -DBUILD_TESTS=ON \
  -DMEMENTO_INCLUDE_DIR=/path/to/memento/include \
  -DSUSPENDERS_INCLUDE_DIR=/path/to/suspenders/include
cmake --build build-suspenders --target server_suspenders
./build-suspenders/server_suspenders
```

The demo listens on **127.0.0.1:4001** by default. Arguments are positional:

```sh
# port, flush batch, MCCP2 (0/1), SO_SNDBUF (0=OS default), stall ms, record bytes (0=per read)
./build-suspenders/server_suspenders 4001 16 1 0 3000 0
# Real loopback regression tests and optional client-driven benchmark
(cd build-suspenders && ctest -R e2e_suspenders --output-on-failure)
python3 tests/e2e_suspenders.py ./build-suspenders/server_suspenders --bench
# Add --no-zlib if built without zlib. Port 0 selects an ephemeral port.
```

- One worker owns the connection, parser and writer. The reader and writer are separate coroutines, **not** parallel threads. Telnetty callbacks only collect events or copy data into bounded staging; no yielding inside dispatch. The reader submits outside the parser and awaits a coalesced one-shot credit edge when admission fails. The writer pumps logical records, acquires a stable wire lease, writes the oldest prefix, acknowledges exactly the returned byte count, and reacquires. A positive short write is progress, not failure. Failed writes retire the connection.
- The example caps logical and wire pending bytes at 32 KiB / 16 KiB respectively, with 4 KiB / 2 KiB reserved for protocol traffic, plus 8 KiB application staging. These are queue limits, not total per-connection RSS (allocated backing buffers, codec, allocator and coroutine stacks also consume memory). Up to 128 sessions. The reader stops reading when application admission cannot progress.
- MTTS, CHARSET, NAWS and GMCP negotiation starts before the first application banner, with a 500 ms readiness budget for terminal type and charset (window size is not a prerequisite). The colored UTF-8 greeting requires positively negotiated capabilities; unknown or silent peers receive ASCII. The fingerprint observer records per-session evidence but does not choose rendering or grant privileges. Optional outbound MCCP2 uses the ordered compression-finish barrier on clean EOF.
- Disconnect and shutdown cancel/join the writer before destroying a context or closing its hose. The 100 ms read/credit maintenance deadline permits readiness/stall checks and signal-driven shutdown. Each writer has its own progress deadline; no retry of uncertain writes. Both coroutines yield after a bounded number of immediate operations.

With Suspenders >= 1.4.0 (the worker-affinity/write-some feature branch), the example uses `suspenders_hose_write_some_dl`, `suspenders_spawn_local`, and a direct loopback `suspenders_hose_listen` URI. The v1.3.0 fallback remains supported: its stream-write helper can lose a positive prefix in a final error return, so the fallback uses single-operation POSIX `suspenders_hose_writev` with a writer-local deadline. Since v1.3.0's TCP listener helper ignores the URI host, that fallback explicitly creates and adopts a nonblocking loopback listener. Linux builds without liburing use poll. The example still deliberately runs one worker; production multi-worker distribution, lifecycle accounting, and allocator validation are separate work. Only loopback peers are used by the automated tests.

The optional benchmark fixes an application record at 64 bytes and compares flush groups 1 and 16 at bursts of 1 and 16 records, with and without MCCP2. It reports client RTT, echoed MiB/s, wire and application bytes (including warmup), actual write calls, doorbell wait calls (not necessarily scheduler parks), and whole-server-process CPU time. It is a closed-loop, synthetic echo workload, not a WAN or maximum-throughput benchmark. For incompressible or lightly loaded peers the compression result will differ.

## Using it in a C program

Choose the modules you need. Macros before includes. Leave out anything you do not call. Everything needs the core. `TELNETTY_MUD_IMPLEMENTATION` turns on events for MSP and MXP, but only if the macros come before every include. Include the events header without its macro and `telnetty_enable_msp` / `telnetty_enable_mxp` return `-1`. This is not a design we are proud of. It is the design that works.

```c
#define TELNETTY_IMPLEMENTATION
#define TELNETTY_EVENTS_IMPLEMENTATION
#define TELNETTY_BUFFER_IMPLEMENTATION
#define TELNETTY_OPTIONS_IMPLEMENTATION
#define TELNETTY_MUD_IMPLEMENTATION
#define TELNETTY_COMPRESSION_IMPLEMENTATION
#define TELNETTY_COLOR_IMPLEMENTATION
#define TELNETTY_MCP_IMPLEMENTATION

#include "telnetty_core.h"
#include "telnetty_events.h"
#include "telnetty_buffer.h"
#include "telnetty_options.h"
#include "telnetty_mud.h"
#include "telnetty_compression.h"
#include "telnetty_color.h"
#include "telnetty_mcp.h"
```

A file that includes the headers without the macros sees only the types and constants. That is handy for passing `telnetty_context_t*` around without dragging the whole implementation into every translation unit.

Create one context per connection. Feed received bytes to `telnetty_process()`. Write the queued output to the socket. Call `telnetty_tick()` from your event loop with a monotonic clock if you care about timeouts or rate limits.

```c
static void on_telnet_event(telnetty_context_t *ctx,
                            telnetty_event_type_t event,
                            const telnetty_event_data_union_t *data,
                            void *user_data) {
    (void)user_data;

    switch (event) {
    case TELNETTY_EVENT_DATA:
        /* Borrowed pointer. Use it now or copy it. */
        telnetty_send(ctx, data->data.data, data->data.length);
        break;
    case TELNETTY_EVENT_ERROR:
        /* data->error.code is one of the TELNETTY_ERR_* values */
        break;
    default:
        break;
    }
}

telnetty_context_t *ctx = telnetty_create(on_telnet_event, NULL);
if (!ctx) { /* allocation failed */ }

telnetty_tick(ctx, monotonic_ms());
telnetty_set_negotiation_timeout(ctx, 5000);
telnetty_set_rate_limit(ctx, 64 * 1024, 100);   /* bytes/s, IAC frames/s */

telnetty_enable_echo(ctx);
telnetty_enable_naws(ctx);
telnetty_enable_ttype(ctx);
telnetty_compression_auto_negotiate(ctx, 1);
telnetty_color_init(ctx, 1);

/* each read: */
int n = telnetty_process(ctx, bytes, byte_count);
if (n < 0) { /* fatal; check last error and close */ }

/* then write the queued output. */
/* telnetty_get_output_buffer(ctx) gives the buffer. */
/* Call telnetty_flush(ctx) only after every queued byte has been written. */

telnetty_destroy(ctx);
```

`telnetty_send()` doubles any embedded IAC bytes as required. Option and protocol helpers usually start negotiation when enabled. Check their return value; `-1` means setup or send failure. A successful return does not mean negotiation is finished. Wait for the peer or drive `telnetty_tick()` against a timeout. You can drive the clock at whatever speed you like. That means our knuckle-dragging Diku friends can play too.

## Operational rules

**One context, one thread.** Contexts are not thread-safe. Keep each `telnetty_context_t` on one thread and use a separate context for each connection. Do not call `telnetty_process()` and `telnetty_tick()` concurrently on the same context. 

**Drive the clock.** Negotiation timeouts, progress deadlines and receive rate limits only work if your event loop calls `telnetty_tick(ctx, now_ms)` with a monotonic clock. If nothing drives the clock, neither timeout nor rate limit will magically expire. Computers are stubborn that way.

**Treat peer content as input.** Framing is parsed and bounded, but protocol payloads still come from the network. Validate values in your callbacks. MXP reports markup; it does not decide which tags are safe to execute or render. GMCP gives your application JSON text, not a JSON parser.

**Compression.** Once negotiated it is transparent:

- **Server:** `telnetty_compression_auto_negotiate()` (or the individual enable calls) offers both. MCCP2 output is compressed inside `telnetty_send()` and every other helper. MCCP3 input is inflated inside `telnetty_process()`, including bytes that arrive in the same read as the client's start marker.
- **Client:** `telnetty_accept_mccp2()` and `telnetty_accept_mccp3()` accept the server's offers. Inflating and compressing happen in the same places.
- **Closing:** call `telnetty_compression_cleanup()` before your last flush. It ends outbound streams with `Z_FINISH` so the peer sees a clean end of stream. In transactional drain mode, retry after draining if it returns -1 due to insufficient protocol credit; never send a plain suffix until the finish succeeds. In logical mode it accepts an ordered finish barrier; pump and drain both queues before closing.
- **Errors:** a corrupt inbound stream fires `EVENT_ERROR` with `TELNETTY_ERR_COMPRESSION`, and `telnetty_process()` returns `-1`. Garbage is never delivered as text.

Write output only through Telnetty (`telnetty_send` and friends). A byte appended to the output buffer directly, after MCCP2 starts, corrupts the client's stream. Define `TELNETTY_DEBUG_OUT_HOOK` in a debug build to abort at the next write if that happens. It is a blunt instrument. It works.

MCCP1 negotiates the legacy option but does not inflate its stream. We implemented the negotiation because someone asked. We did not implement the inflate because nobody has asked yet.

**TLS has a boundary.** The StartTLS helpers only signal `FOLLOWS`. Your application must switch to a TLS implementation and manage the socket transition. Telnetty does not provide TLS or WebSocket framing.

## Client-family compatibility identity

`telnetty_fingerprint.h` is a standalone C99 value API (no implementation
define, allocation, registry mutation, active probes, or global identity).
It classifies explicit software claims, never guesses negotiated
capabilities or authenticates clients. Use the existing terminal snapshot
for actual color/charset/geometry and negotiated option state for GMCP/MSDP.

Initialize one `telnetty_fingerprint_state_t` per connection using
`telnetty_fingerprint_init(&fp, NULL, 0)`. Custom alias tables are optional
immutable caller-owned data. Use `telnetty_fingerprint_observe_terminal`
in the existing terminal watch callback; the MTTS client field is observed,
not the emulation field. For legacy TTYPE, deliberately pass an explicit
identity string to `telnetty_fingerprint_observe_ttype` (generic terminal
names remain unknown). In the existing SE event callback, after checking
GMCP is negotiated on the expected side, pass the raw length-delimited SB
payload to `telnetty_fingerprint_observe_gmcp`. This does not replace or
register application callbacks. Applications with their own JSON decoder
can instead pass validated fields to `telnetty_fingerprint_observe_hello`.

Each accepted observation returns 1 if classification changed, 0 otherwise;
-1 indicates invalid input without modifying prior evidence. Read
`telnetty_fingerprint_get(&fp)` on the serialized owner, or copy the
pointer-free result by value under the application's synchronization.
Two consistent explicit sources are *corroborated*, not authenticated;
contradictions abstain. The latest valid observation replaces the previous
claim from that source. Reset state per connection; no unique device IDs or
cross-session tracking. The raw GMCP adapter intentionally bounds messages
to 1024 bytes, keys/identity to 127 printable ASCII bytes, nesting to eight,
and rejects unsupported raw non-ASCII JSON rather than truncating. The
separate decoded-identity API avoids imposing this JSON subset on callers.
See `docs/client-compatibility.md` for provenance and replay strategy.

## Where to look next

- `include/telnetty_core.h` — parser, context, negotiation, send and receive
- `include/telnetty_options.h` — standard TELNET options
- `include/telnetty_mud.h` — MUD protocols and their callback APIs
- `include/telnetty_fingerprint.h` — per-connection client-family compatibility identity
- `include/telnetty_compression.h` — zlib-backed compression helpers
- `include/telnetty_events.h` — extended events and priorities
- `include/telnetty_buffer.h` — buffers, chains, pools, and queues
- `include/telnetty_color.h` — terminal colors and OSC helpers
- `include/telnetty_mcp.h` — MCP 2.1 in-band messages
- `CHANGELOG.md` — release history and API changes

The public declarations and comments in each header are the most complete API reference. The examples show how the pieces fit together without requiring a tour through every RFC first. We read the RFCs so you do not have to. You are welcome.

## License

Telnetty is distributed under the [MIT License](LICENSE). Keep the license notice with redistributed copies; the code is more useful when nobody has to guess what they are allowed to do with it. If you improve it, send the patch. If you do not, that is also fine.
