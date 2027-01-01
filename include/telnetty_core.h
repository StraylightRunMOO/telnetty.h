/**
 * @file telnetty_core.h
 * @brief Core TELNET protocol implementation
 * 
 * This header provides the foundation for TELNET protocol handling,
 * including IAC sequence parsing, state management, and core event handling.
 * 
 * Features:
 * - RFC 854/855 compliant TELNET protocol
 * - Event-driven architecture
 * - State machine implementation
 * - Zero-copy buffer operations
 * - Performance optimized parsing
 * 
 * @author Damus <damus@straylightrun.org>
 * @version 1.2.1
 * 
 */

#ifndef TELNETTY_CORE_H
#define TELNETTY_CORE_H

#include <stdint.h>
#include <limits.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <assert.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mark functions as potentially unused (header-only library) */
#ifndef TELNETTY_UNUSED
#ifdef __GNUC__
#define TELNETTY_UNUSED __attribute__((unused))
#else
#define TELNETTY_UNUSED
#endif
#endif


/* ============================================================================
 * Configuration and Compilation Options
 * ============================================================================ */

#ifndef TELNETTY_MAX_BUFFER_SIZE
#define TELNETTY_MAX_BUFFER_SIZE (64 * 1024)  /* 64KB max buffer size */
#endif

#ifndef TELNETTY_INITIAL_BUFFER_SIZE
#define TELNETTY_INITIAL_BUFFER_SIZE 4096     /* Initial buffer allocation */
#endif

#ifndef TELNETTY_SMALL_BUFFER_SIZE
#define TELNETTY_SMALL_BUFFER_SIZE 256        /* Small buffer optimization */
#endif

#ifndef TELNETTY_MAX_OPTION_LENGTH
#define TELNETTY_MAX_OPTION_LENGTH 256        /* Legacy alias; see MAX_SB_LENGTH */
#endif

/* Maximum subnegotiation payload the parser will accept. MSSP / GMCP / MCCP
 * exchanges routinely exceed the historical 256-byte cap, so we raise it to
 * 64 KiB and surface an EVENT_ERROR on overflow rather than silently drop. */
#ifndef TELNETTY_MAX_SB_LENGTH
#define TELNETTY_MAX_SB_LENGTH (64 * 1024)
#endif

#ifndef TELNETTY_MAX_IAC_SEQUENCES
#define TELNETTY_MAX_IAC_SEQUENCES 100        /* Maximum pending IAC sequences */
#endif

/* ============================================================================
 * Library Version
 * ============================================================================ */

#define TELNETTY_VERSION_MAJOR  1
#define TELNETTY_VERSION_MINOR  2
#define TELNETTY_VERSION_PATCH  1
#define TELNETTY_VERSION_STRING "1.2.1"
#define TELNETTY_VERSION_HEX \
    ((TELNETTY_VERSION_MAJOR << 16) | (TELNETTY_VERSION_MINOR << 8) | TELNETTY_VERSION_PATCH)

/* Error codes surfaced via EVENT_ERROR / telnetty_last_error. Zero is OK so
 * a fresh context reports no error. Additive — new codes may be appended in
 * later minors but existing values never change. */
typedef enum {
    TELNETTY_OK = 0,
    TELNETTY_ERR_ALLOC,
    TELNETTY_ERR_SB_OVERFLOW,
    TELNETTY_ERR_PROTOCOL,
    TELNETTY_ERR_TIMEOUT,
    TELNETTY_ERR_RATE_LIMIT,
    TELNETTY_ERR_INVAL,
    TELNETTY_ERR_NOT_IMPLEMENTED,
    TELNETTY_ERR_CHARSET_UNSUPPORTED,
    TELNETTY_ERR_COMPRESSION,
    TELNETTY_ERR_OUTPUT_STALL
} telnetty_error_t;

/* Log severity levels for telnetty_set_log_callback. TRACE is per-byte noisy;
 * DEBUG is per-frame; INFO is per-session milestone; WARN is a recoverable
 * anomaly; ERROR mirrors an EVENT_ERROR fire. Numerical order matters: the
 * callback fires only for messages at or above the threshold set at register
 * time. */
typedef enum {
    TELNETTY_LOG_TRACE = 0,
    TELNETTY_LOG_DEBUG = 1,
    TELNETTY_LOG_INFO  = 2,
    TELNETTY_LOG_WARN  = 3,
    TELNETTY_LOG_ERROR = 4
} telnetty_log_level_t;

struct telnetty_context;
typedef void (*telnetty_log_callback_t)(
    struct telnetty_context* ctx,
    telnetty_log_level_t level,
    const char* category,
    const char* message,
    void* user_data
);

/* Branch hints for the hot IAC scanner. Fall back to no-ops elsewhere. */
#ifndef TELNETTY_LIKELY
#if defined(__GNUC__) || defined(__clang__)
#define TELNETTY_LIKELY(x)   __builtin_expect(!!(x), 1)
#define TELNETTY_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define TELNETTY_LIKELY(x)   (x)
#define TELNETTY_UNLIKELY(x) (x)
#endif
#endif

#ifndef TELNETTY_RESTRICT
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#define TELNETTY_RESTRICT restrict
#elif defined(__GNUC__) || defined(__clang__)
#define TELNETTY_RESTRICT __restrict__
#else
#define TELNETTY_RESTRICT
#endif
#endif

/* Enable performance optimizations by default */
#ifndef TELNETTY_DISABLE_FAST_PATH
#define TELNETTY_ENABLE_FAST_PATH 1
#endif

/* Enable memory debugging if requested */
#ifdef TELNETTY_DEBUG_MEMORY
#include <stdio.h>
#define TELNETTY_DEBUG(fmt, ...) fprintf(stderr, "[TELNET] " fmt "\n", __VA_ARGS__)
#else
#define TELNETTY_DEBUG(fmt, ...) do {} while(0)
#endif

/* ============================================================================
 * TELNET Protocol Constants (RFC 854/855)
 * ============================================================================ */

/* TELNET Commands */
#define TELNETTY_IAC     255    /* Interpret As Command */
#define TELNETTY_DONT    254    /* Request to disable option */
#define TELNETTY_DO      253    /* Request to enable option */
#define TELNETTY_WONT    252    /* Refuse to enable option */
#define TELNETTY_WILL    251    /* Agree to enable option */
#define TELNETTY_SB      250    /* Subnegotiation begin */
#define TELNETTY_GA      249    /* Go ahead */
#define TELNETTY_EL      248    /* Erase line */
#define TELNETTY_EC      247    /* Erase character */
#define TELNETTY_AYT     246    /* Are you there? */
#define TELNETTY_AO      245    /* Abort output */
#define TELNETTY_IP      244    /* Interrupt process */
#define TELNETTY_BREAK   243    /* Break */
#define TELNETTY_DM      242    /* Data mark */
#define TELNETTY_NOP     241    /* No operation */
#define TELNETTY_SE      240    /* Subnegotiation end */
#define TELNETTY_EOR     239    /* End of record */
#define TELNETTY_ABORT   238    /* Abort process */
#define TELNETTY_SUSP    237    /* Suspend process */
#define TELNETTY_EOF     236    /* End of file */

/* Standard TELNET Options */
#define TELNETTY_TELOPT_BINARY           0   /* Binary transmission */
#define TELNETTY_TELOPT_ECHO             1   /* Echo */
#define TELNETTY_TELOPT_RCP              2   /* Reconnection */
#define TELNETTY_TELOPT_SGA              3   /* Suppress Go Ahead */
#define TELNETTY_TELOPT_NAMS             4   /* Approximate message size */
#define TELNETTY_TELOPT_STATUS           5   /* Status */
#define TELNETTY_TELOPT_TM               6   /* Timing mark */
#define TELNETTY_TELOPT_RCTE             7   /* Remote controlled trans and echo */
#define TELNETTY_TELOPT_NAOL             8   /* Output line width */
#define TELNETTY_TELOPT_NAOP             9   /* Output page size */
#define TELNETTY_TELOPT_NAOCRD          10   /* Output carriage return disposition */
#define TELNETTY_TELOPT_NAOHTS          11   /* Output horizontal tabstops */
#define TELNETTY_TELOPT_NAOHTD          12   /* Output horizontal tab disposition */
#define TELNETTY_TELOPT_NAOFFD          13   /* Output formfeed disposition */
#define TELNETTY_TELOPT_NAOVTS          14   /* Output vertical tabstops */
#define TELNETTY_TELOPT_NAOVTD          15   /* Output vertical tab disposition */
#define TELNETTY_TELOPT_NAOLFD          16   /* Output linefeed disposition */
#define TELNETTY_TELOPT_XASCII          17   /* Extended ASCII */
#define TELNETTY_TELOPT_LOGOUT          18   /* Logout */
#define TELNETTY_TELOPT_BM              19   /* Byte macro */
#define TELNETTY_TELOPT_DET             20   /* Data entry terminal */
#define TELNETTY_TELOPT_SUPDUP          21   /* SUPDUP */
#define TELNETTY_TELOPT_SUPDUPOUTPUT    22   /* SUPDUP output */
#define TELNETTY_TELOPT_SNDLOC          23   /* Send location */
#define TELNETTY_TELOPT_TTYPE           24   /* Terminal type */
#define TELNETTY_TELOPT_EOR             25   /* End of record */
#define TELNETTY_TELOPT_TUID            26   /* TACACS user identification */
#define TELNETTY_TELOPT_OUTMRK          27   /* Output marking */
#define TELNETTY_TELOPT_TTYLOC          28   /* Terminal location number */
#define TELNETTY_TELOPT_3270REGIME      29   /* 3270 regime */
#define TELNETTY_TELOPT_X3PAD           30   /* X.3 PAD */
#define TELNETTY_TELOPT_NAWS            31   /* Negotiate about window size */
#define TELNETTY_TELOPT_TERM_SPEED      32   /* Terminal speed */
#define TELNETTY_TELOPT_REMOTE_FLOW     33   /* Remote flow control */
#define TELNETTY_TELOPT_LINEMODE        34   /* Linemode */
#define TELNETTY_TELOPT_XDISPLOC        35   /* X display location */
#define TELNETTY_TELOPT_OLD_ENVIRON     36   /* Old environment variables */
#define TELNETTY_TELOPT_AUTH            37   /* Authentication */
#define TELNETTY_TELOPT_ENCRYPT         38   /* Encryption */
#define TELNETTY_TELOPT_NEW_ENVIRON     39   /* New environment variables */
#define TELNETTY_TELOPT_TN3270E         40   /* TN3270E */
#define TELNETTY_TELOPT_CHARSET         42   /* Charset (RFC 2066) */
#define TELNETTY_TELOPT_EOL             45   /* End of line */
#define TELNETTY_TELOPT_STARTTLS        46   /* StartTLS (draft-altman) */

/* RFC 1143 Q-method negotiation states (libtelnet-compatible). */
#define TELNETTY_Q_NO         0   /* Option disabled */
#define TELNETTY_Q_YES        1   /* Option enabled */
#define TELNETTY_Q_WANTNO     2   /* Want to disable */
#define TELNETTY_Q_WANTYES    3   /* Want to enable */
#define TELNETTY_Q_WANTNO_OP  4   /* Want disable, then opposite */
#define TELNETTY_Q_WANTYES_OP 5   /* Want enable, then opposite */
/* Back-compat alias (typo in early drafts) */
#define TELNETTY_Q_OPOSITE    TELNETTY_Q_WANTNO_OP

/* ============================================================================
 * Forward Declarations
 * ============================================================================ */

typedef struct telnetty_context telnetty_context_t;
typedef struct telnetty_buffer telnetty_buffer_t;
typedef struct telnetty_option telnetty_option_t;

/* ============================================================================
 * Protocol State Machine
 * ============================================================================ */

/* TELNET protocol parser states */
typedef enum {
    TELNETTY_STATE_DATA = 0,              /**< Normal data mode */
    TELNETTY_STATE_IAC,                   /**< IAC received */
    TELNETTY_STATE_NEGOTIATION,           /**< Option negotiation */
    TELNETTY_STATE_SUBNEG,                /**< Subnegotiation */
    TELNETTY_STATE_SUBNEG_IAC,            /**< IAC during subnegotiation */
    TELNETTY_STATE_SUBNEG_DISCARD,        /**< Discard rejected SB through IAC SE */
    TELNETTY_STATE_SUBNEG_DISCARD_IAC     /**< IAC in discarded SB */
} telnetty_state_t;

/* ============================================================================
 * Statistics
 * ============================================================================ */

/* TELNET connection statistics */
typedef struct {
    uint64_t bytes_sent;                /**< Total bytes sent */
    uint64_t bytes_received;            /**< Total bytes received */
    uint64_t commands_sent;             /**< IAC commands sent */
    uint64_t commands_received;         /**< IAC commands received */
    uint64_t options_negotiated;        /**< Options negotiated */
    uint64_t subnegotiations;           /**< Subnegotiations processed */
    uint64_t errors;                    /**< Protocol errors */
} telnetty_stats_t;

/* ============================================================================
 * Event System
 * ============================================================================ */

/* Event types for the event-driven architecture */
typedef enum {
    TELNETTY_EVENT_DATA = 0,              /**< Raw data received */
    TELNETTY_EVENT_IAC,                   /**< IAC command received */
    TELNETTY_EVENT_WILL,                  /**< WILL option negotiation */
    TELNETTY_EVENT_WONT,                  /**< WONT option negotiation */
    TELNETTY_EVENT_DO,                    /**< DO option negotiation */
    TELNETTY_EVENT_DONT,                  /**< DONT option negotiation */
    TELNETTY_EVENT_SB,                    /**< Complete SB payload, before option handler */
    TELNETTY_EVENT_SE,                    /**< Same payload after option handler */
    TELNETTY_EVENT_ERROR,                 /**< Protocol error */
    TELNETTY_EVENT_TIMEOUT,               /**< Timeout event */
    TELNETTY_EVENT_CUSTOM_START = 100     /**< Custom events start here */
} telnetty_event_type_t;

/* Data structures for events */
typedef struct {
    const uint8_t* data;                /**< Data buffer */
    size_t length;                      /**< Data length */
} telnetty_event_data_t;

typedef struct {
    uint8_t command;                    /**< IAC command */
} telnetty_event_iac_t;

typedef struct {
    uint8_t option;                     /**< Option code */
} telnetty_event_option_t;

typedef struct {
    uint8_t option;                     /**< Option code */
    const uint8_t* data;                /**< Subnegotiation data */
    size_t length;                      /**< Data length */
} telnetty_event_subnegotiation_t;

typedef struct {
    int code;                           /**< Error code */
    const char* message;                /**< Error message */
} telnetty_event_error_t;

/* Extended event data placeholder (for use by telnetty_events.h) */
typedef struct {
    char data[32];                      /**< Reserved for extended event data */
} telnetty_event_extended_t;

/* Event union */
typedef union {
    telnetty_event_data_t data;
    telnetty_event_iac_t iac;
    telnetty_event_option_t option;
    telnetty_event_subnegotiation_t sub;
    telnetty_event_error_t error;
    telnetty_event_extended_t ext;        /**< Extended event data */
} telnetty_event_data_union_t;

/* Event callback function type */
typedef void (*telnetty_event_callback_t)(
    telnetty_context_t* ctx,
    telnetty_event_type_t event,
    const telnetty_event_data_union_t* data,
    void* user_data
);

/* ============================================================================
 * Buffer Management
 * ============================================================================ */

/* Buffer structure for efficient memory management */
struct telnetty_buffer {
    uint8_t* data;                      /**< Buffer data */
    size_t size;                        /**< Total buffer size */
    size_t length;                      /**< Current data length */
    size_t offset;                      /**< Read offset */
    struct telnetty_buffer* next;         /**< Next buffer in chain */
    int flags;                          /**< Buffer flags */
    size_t limit;                       /**< Logical append limit if LIMITED */
};

/* Buffer flags */
#define TELNETTY_BUFFER_FLAG_STATIC   0x01    /**< Static buffer, don't free */
#define TELNETTY_BUFFER_FLAG_DYNAMIC  0x02    /**< Dynamic buffer, free on release */
#define TELNETTY_BUFFER_FLAG_CHAINED  0x04    /**< Part of a buffer chain */
#define TELNETTY_BUFFER_FLAG_COMPRESS 0x08    /**< Contains compressed data */
#define TELNETTY_BUFFER_FLAG_LIMITED  0x10    /**< Explicit logical limit, including zero */

typedef struct { const uint8_t* data; size_t length; uint64_t generation; } telnetty_output_view_t;

/* Admission class is independent of wire order: both share the same FIFO. */
typedef enum {
    TELNETTY_OUTPUT_APPLICATION = 0,
    TELNETTY_OUTPUT_PROTOCOL = 1
} telnetty_output_class_t;
typedef enum {
    TELNETTY_OUTPUT_OK = 0,
    TELNETTY_OUTPUT_WOULD_BLOCK,
    TELNETTY_OUTPUT_TOO_LARGE,
    TELNETTY_OUTPUT_NO_MEMORY,
    TELNETTY_OUTPUT_INVALID,
    TELNETTY_OUTPUT_FATAL
} telnetty_output_status_t;
typedef struct {
    telnetty_output_status_t status;
    size_t wire_bytes; /* Actual added wire bytes on success, including filter output. */
    size_t needed;     /* On WOULD_BLOCK: minimum credit to arm (plain: exact). */
} telnetty_output_result_t;
enum {
    TELNETTY_OUTPUT_HIGH = 1u,
    TELNETTY_OUTPUT_LOW = 2u,
    TELNETTY_OUTPUT_WRITABLE = 4u,
    TELNETTY_OUTPUT_FAILED = 8u
};
/* Internal transactional filter framing. Raw commands are already encoded. */
typedef enum {
    TELNETTY__FRAME_RAW, TELNETTY__FRAME_DATA, TELNETTY__FRAME_SB
} telnetty__frame_kind_t;
typedef telnetty_output_result_t (*telnetty__frame_hook_t)(
    telnetty_context_t*, const uint8_t*, size_t, telnetty__frame_kind_t,
    uint8_t, size_t, size_t, size_t*);
typedef void (*telnetty_output_flow_callback_t)(
    telnetty_context_t* ctx, unsigned events, void* user_data);

/* Logical queue admission is a distinct contract from wire admission.
 * Cost includes the encoded payload and an eight-byte private record header. */
typedef struct {
    telnetty_output_status_t status;
    size_t input_bytes;   /* caller bytes accepted, before escaping */
    size_t encoded_bytes; /* TELNET bytes accepted, before compression */
    size_t needed;        /* on WOULD_BLOCK, logical queue credit */
} telnetty_submit_result_t;
enum {
    TELNETTY_SUBMIT_WORK = 1u,       /* empty -> nonempty, wake writer */
    TELNETTY_SUBMIT_WRITABLE = 2u,   /* one-shot logical credit edge */
    TELNETTY_SUBMIT_FAILED = 4u
};
enum {
    TELNETTY__SUBMIT_HEADER = 8u,
    TELNETTY__SUBMIT_BYTES = 0u,
    TELNETTY__SUBMIT_START = 1u,
    TELNETTY__SUBMIT_FINISH = 2u,
    TELNETTY__SUBMIT_BATCHABLE = 1u
};
/* Internal codec step; source/destination borrowed for this call only.
 * No callbacks, no queue mutation. START/FINISH have no source bytes. */
typedef telnetty_output_status_t (*telnetty__submit_step_t)(
    telnetty_context_t*, uint8_t, uint8_t, const uint8_t*, size_t, bool, bool,
    uint8_t*, size_t, size_t*, size_t*, bool*);
typedef struct {
    uint8_t* data;
    size_t capacity, app_limit, head, used, cursor, wait_bytes;
    bool owned, failed_notified, record_started, skip_flush;
    unsigned batch_limit, batch_count;
    uint8_t tail_codec, active_codec;
    telnetty__submit_step_t step;
    telnetty_output_flow_callback_t callback;
    void* callback_data;
} telnetty__submit_queue_t;



/* ============================================================================
 * Option Management
 * ============================================================================ */

/* Option handler function type (WILL/WONT/DO/DONT after Q-method settles) */
typedef void (*telnetty_option_handler_t)(
    telnetty_context_t* ctx,
    uint8_t option,
    uint8_t command,
    void* user_data
);

/* Subnegotiation handler (option already stripped from payload) */
typedef void (*telnetty_sb_handler_t)(
    telnetty_context_t* ctx,
    uint8_t option,
    const uint8_t* data,
    size_t length,
    void* user_data
);

/* Option structure for managing TELNET options */
struct telnetty_option {
    uint8_t option;                     /**< Option code */
    uint8_t us;                         /**< Our state (RFC 1143 Q-method) */
    uint8_t him;                        /**< Peer state (RFC 1143 Q-method) */
    uint8_t support_us;                 /**< 1 = we may enable locally (accept DO) */
    uint8_t support_him;                /**< 1 = we may allow remote (accept WILL) */
    uint8_t sb_term;                    /**< Subnegotiation terminator */
    uint8_t reply_credit;               /**< One reserved reply per direction */
    telnetty_buffer_t* sb_data;         /**< Subnegotiation buffer */
    telnetty_option_handler_t handler;  /**< Option command handler */
    telnetty_sb_handler_t sb_handler;   /**< Subnegotiation handler */
    void* user_data;                    /**< User data for handlers */
    void (*user_data_free)(void*);      /**< Optional freer for user_data */
    struct telnetty_option* next;       /**< Next option in list */
    uint64_t deadline_ms;               /**< Wall-clock deadline for in-flight
                                         *   negotiation (0 = no deadline).
                                         *   Fires EVENT_ERROR/TELNETTY_ERR_TIMEOUT
                                         *   when telnetty_tick sees now_ms >= deadline. */
};

/* ============================================================================
 * Main Context Structure
 * ============================================================================ */

/* Main TELNET context structure */
struct telnetty_context {
    /* Core state */
    telnetty_state_t state;               /**< Current TELNET state */
    telnetty_event_callback_t event_cb;   /**< Event callback */
    void* user_data;                    /**< User data for callbacks */
    
    /* Buffer management */
    telnetty_buffer_t* in_buffer;         /**< Input buffer */
    telnetty_buffer_t* out_buffer;        /**< Output buffer */
    telnetty_buffer_t* sb_buffer;         /**< Subnegotiation buffer */
    
    /* Option management */
    telnetty_option_t* options[256];      /**< Option handlers by code */
    
    /* State tracking */
    uint8_t current_option;             /**< Current option being negotiated / SB option */
    uint8_t iac_state;                  /**< IAC parsing state (WILL/DO/…) */
    uint8_t sb_got_option;              /**< 1 once SB option byte consumed */
    size_t sb_length;                   /**< Subnegotiation payload length */
    
    /* Performance counters */
    telnetty_stats_t stats;               /**< Connection statistics */
    
    /* Configuration */
    struct {
        int flags;                      /**< Context flags */
        size_t max_buffer_size;         /**< Maximum buffer size */
        size_t initial_buffer_size;     /**< Initial buffer size */
        int timeout_ms;                 /**< Timeout in milliseconds */
    } config;

    /* Optional outbound filter (MCCP). NULL writes straight to out_buffer.
     * The hook must append to out_buffer itself and must not call back
     * into telnetty_send. Return bytes accepted, or -1. */
    int (*out_hook)(struct telnetty_context* ctx, const uint8_t* data, size_t len);
    telnetty__frame_hook_t out_frame_hook; /* optional atomic frame admission */
    bool out_frame_mirror; /* opt-in persistent trial state (MCCP) */

    /* Optional inbound filter (e.g. MCCP-inflate on the client side). When
     * set, telnetty_process_inbound() will route the raw peer bytes here
     * and the hook is responsible for calling telnetty_process() on the
     * inflated result. NULL means no inbound filter. */
    int (*in_hook)(struct telnetty_context* ctx, const uint8_t* data, size_t len);
    void* in_hook_user_data;

    /* Last error surfaced through EVENT_ERROR; read via telnetty_last_error(). */
    telnetty_error_t last_error;

    /* Priority-ordered linked list of extended-event handlers (registered
     * through telnetty_events.h). Opaque here — treated as an untyped
     * pointer so telnetty_core can walk / free without depending on the
     * events header. Cast at use sites. */
    void* event_handlers;

    /* Attached color state (opaque here — filled in when
     * telnetty_color_init / _attach installs a telnetty_color_state_t). */
    void* color_state;
    void (*color_state_free)(void*);

    /* Structured logging sink. NULL by default; when set, telnetty_log() and
     * the internal TELNETTY_LOG(...) macro route messages here instead of
     * fprintf(stderr,...). Only messages at or above log_threshold fire. */
    telnetty_log_callback_t log_cb;
    void* log_user_data;
    telnetty_log_level_t log_threshold;

    /* Negotiation timeout (item 30). Zero disables. Whenever send_option
     * pushes an option into a WANT* state, we stamp opt->deadline_ms with
     * now_ms + this. telnetty_tick(ctx, now_ms) is the caller's clock. */
    uint32_t negotiation_timeout_ms;
    uint64_t now_ms;                    /**< Last monotonic tick timestamp */
    bool clock_started;

    /* Rate limits (item 31). Token-bucket state per byte-stream and per-IAC
     * frame. Rates in units-per-second; zero disables that bucket. Requires
     * telnetty_tick() to advance now_ms — an unticked context skips
     * enforcement so callers who never opt in pay nothing. */
    uint32_t rate_bytes_per_sec;
    uint32_t rate_iac_per_sec;
    int64_t  bytes_tokens;              /**< Signed so an over-limit burst
                                         *   goes negative and we know to trip. */
    int64_t  iac_tokens;
    uint64_t rate_refill_ms;            /**< Last bucket refill timestamp. */
    uint16_t bytes_fraction, iac_fraction; /**< Thousandths of a token */
    bool rx_strict, rx_failed, rx_started;
    uint16_t rx_reply_limit, rx_reply_pending;
    uint64_t rx_reply_used;

    /* Nesting depth of in_hook calls. While > 0, telnetty_process() parses
     * directly instead of re-entering the hook, so a hook can feed its
     * decoded output back through telnetty_process(). */
    int in_hook_depth;

    /* out_buffer length as of the last sanctioned write. Only consulted
     * when TELNETTY_DEBUG_OUT_HOOK is defined (see telnetty_out_write). */
    size_t out_checked_len;
    bool out_failed;                    /**< Output filter or progress deadline failed; retire stream */
    telnetty_buffer_t* out_drain;        /**< Detached/standby buffer, NULL in legacy mode */
    size_t out_pending_limit;            /**< Aggregate wire backlog bound */
    telnetty__submit_queue_t* out_submit; /**< Optional bounded logical FIFO */
    uint64_t out_generation;
    size_t out_app_limit;    /**< Nonzero enables reserve and hysteresis */
    size_t out_high, out_low, out_wait_wire;
    bool out_paused, out_failure_notified;
    uint32_t out_stall_ms;
    bool out_stall_active;
    uint64_t out_progress_ms;
    telnetty_output_flow_callback_t out_flow_cb;
    void* out_flow_data;
    void (*terminal_observer)(struct telnetty_context*, uint8_t, void*);
    void* terminal_observer_data;
};

/* Context flags */
#define TELNETTY_FLAG_QUIET           0x01    /**< Suppress error callbacks */
#define TELNETTY_FLAG_NVT             0x02    /**< Network Virtual Terminal mode */
#define TELNETTY_FLAG_PROXY           0x04    /**< Acting as proxy */
#define TELNETTY_FLAG_SERVER          0x08    /**< Server mode */
#define TELNETTY_FLAG_CLIENT          0x10    /**< Client mode */
#define TELNETTY_FLAG_DEBUG           0x20    /**< Debug mode */

/* ============================================================================
 * Core API Functions
 * ============================================================================ */

#ifdef TELNETTY_IMPLEMENTATION
/**
 * Create a new TELNET context
 * 
 * @param event_cb Event callback function
 * @param user_data User data passed to callbacks
 * @return New TELNET context or NULL on failure
 */
static TELNETTY_UNUSED telnetty_context_t* telnetty_create(
    telnetty_event_callback_t event_cb,
    void* user_data
);

/* Compact context for consumers feeding borrowed input directly. No unused
 * legacy in_buffer; 0 selects TELNETTY_SMALL_BUFFER_SIZE for each queue.
 * Sizes are initial capacities, grow on demand up to MAX_BUFFER_SIZE.
 * Returns NULL on invalid size/allocation failure. All data remains owned
 * by the context; one owner thread, callbacks do not re-enter the parser. */
static TELNETTY_UNUSED telnetty_context_t* telnetty_create_compact(
    telnetty_event_callback_t event_cb, void* user_data,
    size_t initial_output, size_t initial_sb
);


/**
 * Destroy a TELNET context and free all resources
 * 
 * @param ctx TELNET context to destroy
 */
static TELNETTY_UNUSED void telnetty_destroy(telnetty_context_t* ctx);

/**
 * Process incoming TELNET data
 * 
 * @param ctx TELNET context
 * @param data Input data buffer
 * @param length Length of input data
 * @return Number of bytes processed or -1 on error
 */
static TELNETTY_UNUSED int telnetty_process(
    telnetty_context_t* ctx,
    const uint8_t* data,
    size_t length
);

/**
 * Send data through the TELNET connection
 * 
 * @param ctx TELNET context
 * @param data Data to send
 * @param length Length of data
 * @return Number of bytes queued or -1 on error
 */
static TELNETTY_UNUSED int telnetty_send(
    telnetty_context_t* ctx,
    const uint8_t* data,
    size_t length
);

/**
 * Send a TELNET command
 * 
 * @param ctx TELNET context
 * @param command Command to send
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_send_command(
    telnetty_context_t* ctx,
    uint8_t command
);

/**
 * Send option negotiation using RFC 1143 Q-method.
 *
 * Only emits IAC bytes when the desired state actually changes — repeated
 * WILL/DO of an already-enabled option is a no-op (prevents client spam).
 *
 * @param ctx TELNET context
 * @param command Command (WILL/WONT/DO/DONT)
 * @param option Option code
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_send_option(
    telnetty_context_t* ctx,
    uint8_t command,
    uint8_t option
);

/**
 * Declare whether we support enabling an option on our side (us) and/or
 * the peer (him). Must be set before negotiation; unanswered DO/WILL for
 * unsupported options are refused with WONT/DONT.
 *
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_set_option_support(
    telnetty_context_t* ctx,
    uint8_t option,
    int support_us,
    int support_him
);

/**
 * Ensure an option slot exists (creates with Q_NO/Q_NO if missing).
 */
static TELNETTY_UNUSED telnetty_option_t* telnetty_ensure_option(
    telnetty_context_t* ctx,
    uint8_t option
);

/**
 * Send subnegotiation data
 * 
 * @param ctx TELNET context
 * @param option Option code
 * @param data Subnegotiation data
 * @param length Data length
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_send_subnegotiation(
    telnetty_context_t* ctx,
    uint8_t option,
    const uint8_t* data,
    size_t length
);

/**
 * Register an option command handler (WILL/DO/...). Creates the option
 * slot if needed. Does not by itself mark the option supported — call
 * telnetty_set_option_support() as well.
 *
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_register_option(
    telnetty_context_t* ctx,
    uint8_t option,
    telnetty_option_handler_t handler,
    void* user_data
);

/**
 * Register a subnegotiation handler for an option (payload excludes the
 * option byte).
 */
static TELNETTY_UNUSED int telnetty_register_sb_handler(
    telnetty_context_t* ctx,
    uint8_t option,
    telnetty_sb_handler_t handler,
    void* user_data
);

/**
 * Get output buffer for sending
 * 
 * @param ctx TELNET context
 * @return Output buffer or NULL on error
 */
static TELNETTY_UNUSED telnetty_buffer_t* telnetty_get_output_buffer(telnetty_context_t* ctx);

/**
 * Flush output buffer
 * 
 * @param ctx TELNET context
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_flush(telnetty_context_t* ctx);

/* Opt into stable two-buffer draining. max_pending bounds total queued
 * wire bytes, including in-flight bytes; zero uses MAX_BUFFER_SIZE.
 * initial_spare=0 uses modest default capacity. Existing queued bytes
 * preserved; 0 success, -1 failure unchanged. One owner, one writer. */
static TELNETTY_UNUSED int telnetty_output_enable(telnetty_context_t* ctx,
    size_t max_pending, size_t initial_spare);
/* Borrow three exclusive, nonoverlapping, writable scratch arrays through
 * destroy. Each output array has out_capacity bytes, aggregate budget
 * out_capacity. SB scratch has sb_capacity bytes. No payload allocation,
 * growth or free; context/descriptors and options still allocate. NULL
 * on invalid sizes or OOM. Drain mode active, no legacy input allocation. */
static TELNETTY_UNUSED telnetty_context_t* telnetty_create_fixed(
    telnetty_event_callback_t event_cb, void* user_data,
    uint8_t* out_a, uint8_t* out_b, size_t out_capacity, uint8_t* sb, size_t sb_capacity);
/* Queued wire bytes (including in-flight) and remaining credit on the
 * owner thread. Invalid context returns zero. */
static TELNETTY_UNUSED size_t telnetty_output_pending(const telnetty_context_t* ctx);
static TELNETTY_UNUSED size_t telnetty_output_credit(const telnetty_context_t* ctx);
/* Configure once, on an empty drain-mode queue. Require reserve < capacity
 * and low < high <= capacity - reserve. Callback/user_data are borrowed
 * until destroy; may be NULL (polling). Owner thread only. Callback is
 * synchronous, may query queue state, must not mutate, yield, or destroy.
 * 0 success, -1 invalid, unchanged. No allocation. */
static TELNETTY_UNUSED int telnetty_output_flow_configure(telnetty_context_t* ctx,
    size_t reserve, size_t high, size_t low, telnetty_output_flow_callback_t cb, void* user_data);
/* Writable application credit (zero when hysteresis-paused or fatal).
 * Existing output_credit continues to mean total protocol credit. */
static TELNETTY_UNUSED size_t telnetty_output_application_credit(const telnetty_context_t* ctx);
/* One owner-thread, one-shot application waiter. min_wire > 0.
 * 1 = already ready (do not park); 0 = armed; -1 = invalid, fatal,
 * impossible or another waiter armed. Cancel on task cancellation.
 * WRITABLE is an edge, not a reservation: retry admission after waking.
 * FAILED also clears the waiter. Scheduler owns coroutine lifetime. */
static TELNETTY_UNUSED int telnetty_output_arm(telnetty_context_t* ctx, size_t min_wire);
static TELNETTY_UNUSED void telnetty_output_cancel_wait(telnetty_context_t* ctx);
/* Typed send: all-or-nothing for plain frames; nonaliasing caller input
 * borrowed only during call. Plain fixed queues do not allocate. MCCP
 * supports transactional frames; arbitrary custom hook failures are fatal.
 * On WOULD_BLOCK no bytes/state changed; needed is for application arm.
 * Use application-class SB for bulk structured messages. INVALID in
 * logical submit mode (use telnetty_output_submit instead). */
static TELNETTY_UNUSED telnetty_output_result_t telnetty_output_send(telnetty_context_t* ctx,
    const uint8_t* data, size_t length);
static TELNETTY_UNUSED telnetty_output_result_t telnetty_output_send_sb(telnetty_context_t* ctx,
    uint8_t option, const uint8_t* data, size_t length, telnetty_output_class_t cls);

/* Enable the logical FIFO once, after drain + wire flow configuration,
 * with both queues empty and no installed output filter. capacity includes
 * record metadata; reserve >= 19 bytes, application capacity > 8 bytes.
 * Wire application and protocol reserve must each be >= 8 bytes.
 * storage is exclusive caller-owned scratch through destroy (NULL = allocate).
 * All callbacks run synchronously on the serialized owner; query/schedule
 * only, no reentry, yields, mutation or destruction. 0 success/-1 unchanged.
 * After opt-in, integer send helpers use logical admission. The exact-wire
 * typed send APIs return INVALID, rather than bypassing the FIFO. */
static TELNETTY_UNUSED int telnetty_output_submit_enable(telnetty_context_t* ctx,
    uint8_t* storage, size_t capacity, size_t reserve,
    telnetty_output_flow_callback_t cb, void* user_data);
/* Opt-in coalescing of already queued adjacent application DATA records.
 * max_records 1 = per-record flush (default), 2..64 = group limit.
 * Owner only, both queues must be empty; no allocation or timer.
 * Protocol and SB records remain barriers; never wait for future input.
 * 0 success, -1 invalid/busy, unchanged. */
static TELNETTY_UNUSED int telnetty_output_submit_batch(telnetty_context_t* ctx,
    unsigned max_records);
/* Logical retained bytes (including headers and the current partial
 * record) and application/protocol admission credit. No allocations. */
static TELNETTY_UNUSED size_t telnetty_output_submit_pending(const telnetty_context_t* ctx);
static TELNETTY_UNUSED size_t telnetty_output_submit_credit(const telnetty_context_t* ctx,
    telnetty_output_class_t cls);
/* Atomic logical admission: copies/escapes the complete frame into the
 * owned FIFO. OK accepts caller bytes even if no wire credit; WOULD_BLOCK
 * changes neither queue nor codec and reports exact logical credit needed.
 * Nonaliasing input borrowed for call only. Empty DATA is a no-op. */
static TELNETTY_UNUSED telnetty_submit_result_t telnetty_output_submit(telnetty_context_t* ctx,
    const uint8_t* data, size_t length);
static TELNETTY_UNUSED telnetty_submit_result_t telnetty_output_submit_sb(telnetty_context_t* ctx,
    uint8_t option, const uint8_t* data, size_t length, telnetty_output_class_t cls);
/* One-shot application waiter; use submit result.needed (not wire credit).
 * 1 ready, 0 armed, -1 invalid/failed. Cancel on task cancellation. */
static TELNETTY_UNUSED int telnetty_output_submit_arm(telnetty_context_t* ctx, size_t needed);
static TELNETTY_UNUSED void telnetty_output_submit_cancel_wait(telnetty_context_t* ctx);
/* Owner-side pump: advance the FIFO until empty or blocked by wire credit.
 * OK means logical FIFO empty, not that socket writes completed.
 * WOULD_BLOCK (needed = next step's wire credit), NO_MEMORY (retry), FATAL.
 * wire_bytes counts progress in this call even on non-OK. May grow the
 * producer buffer before advancing codec; fixed wire buffers do not grow.
 * Writer calls pump before acquire and after positive consume; consume
 * itself stays allocation-free. No implicit pump in submit or acquire. */
static TELNETTY_UNUSED telnetty_output_result_t telnetty_output_pump(telnetty_context_t* ctx);

/* Optional progress deadline, in drain mode. Zero disables; setting a
 * nonzero timeout starts a fresh interval for any current backlog. Clock
 * is caller-owned via tick. Only positive acknowledged writes renew it.
 * On expiry mark output failed, wake flow waiter, emit OUTPUT_STALL.
 * No allocation, owner thread only, 0 success / -1 invalid or failed. */
static TELNETTY_UNUSED int telnetty_output_set_stall_timeout(telnetty_context_t* ctx, uint32_t ms);
/* True and absolute monotonic deadline when armed; otherwise false.
 * Caller owns timer, scheduler cancellation and context lifetime. */
static TELNETTY_UNUSED bool telnetty_output_stall_deadline(const telnetty_context_t* ctx,
    uint64_t* deadline_ms);
/* True means retire the stream: a fatal filter/transition error or
 * expired output deadline cannot be resumed. */
static inline bool telnetty_output_failed(const telnetty_context_t* ctx) {
    return !ctx || ctx->out_failed;
}
/* Acquire oldest batch: 1 view, 0 empty, -1 misuse/failed filter.
 * Pointer stable across producer calls and owner-thread coroutine
 * suspension, until fully consumed or destroy. No allocation or copy.
 * One non-reentrant writer; never destroy while parked. */
static TELNETTY_UNUSED int telnetty_output_acquire(telnetty_context_t* ctx,
    telnetty_output_view_t* view);
/* Acknowledge actual wire bytes written with exact current view. Stale
 * or oversized acknowledgement fails unchanged. Reacquire after each
 * positive consume (zero is no-op). No allocations or memmove. */
static TELNETTY_UNUSED int telnetty_output_consume(telnetty_context_t* ctx,
    const telnetty_output_view_t* view, size_t written);

/** Install or clear the outbound byte filter. NULL restores raw writes.
 * Not supported in logical submit mode: changing the filter outside its
 * ordered codec barriers marks output failed. */
static TELNETTY_UNUSED void telnetty_set_out_hook(
    telnetty_context_t* ctx,
    int (*hook)(telnetty_context_t* ctx, const uint8_t* data, size_t len)
);

/** Install or clear the inbound byte filter. While set, telnetty_process()
 *  hands the peer's raw bytes to `hook` first (e.g. an inflate step for
 *  MCCP). The hook calls telnetty_process() on the decoded output; that
 *  nested call parses directly. A hook installed by a handler mid-buffer
 *  receives the rest of that same buffer. NULL restores the pass-through. */
static TELNETTY_UNUSED void telnetty_set_input_hook(
    telnetty_context_t* ctx,
    int (*hook)(telnetty_context_t* ctx, const uint8_t* data, size_t len),
    void* user_data
);

/** Same as telnetty_process(), which now honors the inbound hook itself.
 *  Kept for source compatibility. */
static TELNETTY_UNUSED int telnetty_process_inbound(
    telnetty_context_t* ctx,
    const uint8_t* data,
    size_t length
);

/** Install a generic RFC 1143 responder: allow[] options get support_us +
 *  support_him = 1, deny[] options get both = 0, everything else stays at
 *  its current setting. Pass NULL / 0 to skip an axis. Removes the
 *  30-line boilerplate switch from every example server/client. */
static TELNETTY_UNUSED int telnetty_default_option_policy(
    telnetty_context_t* ctx,
    const uint8_t* allow, size_t n_allow,
    const uint8_t* deny,  size_t n_deny
);

/**
 * Get context statistics
 * 
 * @param ctx TELNET context
 * @param stats Output statistics structure
 * @return 0 on success or -1 on error
 */
static TELNETTY_UNUSED int telnetty_get_stats(
    telnetty_context_t* ctx,
    telnetty_stats_t* stats
);
#endif /* TELNETTY_IMPLEMENTATION */

/* ============================================================================
 * Inline Helper Functions
 * ============================================================================ */

/**
 * Check if we're in an option negotiation state
 */
static inline TELNETTY_UNUSED bool telnetty_is_negotiating(telnetty_context_t* ctx, uint8_t option) {
    telnetty_option_t* opt = ctx->options[option];
    return opt && ((opt->us >= TELNETTY_Q_WANTNO && opt->us <= TELNETTY_Q_WANTYES_OP) ||
                   (opt->him >= TELNETTY_Q_WANTNO && opt->him <= TELNETTY_Q_WANTYES_OP));
}

/**
 * Check if an option is enabled
 */
static inline TELNETTY_UNUSED bool telnetty_is_option_enabled(telnetty_context_t* ctx, uint8_t option) {
    telnetty_option_t* opt = ctx->options[option];
    return opt && (opt->us == TELNETTY_Q_YES || opt->him == TELNETTY_Q_YES);
}

/**
 * Get the current state of an option
 */
static inline TELNETTY_UNUSED uint8_t telnetty_get_option_state(telnetty_context_t* ctx, uint8_t option, bool local) {
    telnetty_option_t* opt = ctx->options[option];
    if (!opt) return TELNETTY_Q_NO;
    return local ? opt->us : opt->him;
}

/* Hooks populated by later headers when their IMPLEMENTATION macro is
 * defined in the same translation unit. They are static (one copy per TU,
 * zero-initialized) so several TUs can each compile the implementation
 * without duplicate-symbol link errors. */

/* Extended-event dispatcher, installed by telnetty_events.h. */
static TELNETTY_UNUSED void (*telnetty__extended_dispatch_hook)(
    telnetty_context_t*, telnetty_event_type_t, const telnetty_event_data_union_t*);

/* Frees ctx->event_handlers on destroy, installed by telnetty_events.h. */
static TELNETTY_UNUSED void (*telnetty__event_handlers_free_hook)(void*);

/* MCP 2.1 line observer, installed by telnetty_mcp.h so decoded data
 * bytes can be assembled into #$# lines. */
static TELNETTY_UNUSED void (*telnetty__mcp_data_hook)(
    telnetty_context_t*, const uint8_t*, size_t);

/**
 * Fire an event to the callback. Also runs any registered extended handlers
 * when the telnetty_events.h implementation is compiled in.
 */
static inline void telnetty_fire_event(
    telnetty_context_t* ctx,
    telnetty_event_type_t event,
    const telnetty_event_data_union_t* data
) {
    if (ctx->event_cb) {
        ctx->event_cb(ctx, event, data, ctx->user_data);
    }
    if (telnetty__extended_dispatch_hook && ctx->event_handlers) {
        telnetty__extended_dispatch_hook(ctx, event, data);
    }
}

/* Optional post-state-change observer. No callback for ordinary DATA. */
static inline void telnetty__option_observe(telnetty_context_t* ctx, uint8_t option) {
    if (ctx->terminal_observer) ctx->terminal_observer(ctx, option, ctx->terminal_observer_data);
}

/** Return the last error surfaced through EVENT_ERROR. Zero if none. */
static inline TELNETTY_UNUSED telnetty_error_t telnetty_last_error(const telnetty_context_t* ctx) {
    return ctx ? ctx->last_error : TELNETTY_ERR_INVAL;
}

/**
 * Install a structured log sink. `cb` receives (level, category, message).
 * `level` sets the *minimum* severity that fires the callback; a NULL `cb`
 * clears the sink (messages fall silent — no stderr fallback). Category is
 * a short static tag such as "core", "options", "mccp".
 */
static inline TELNETTY_UNUSED void telnetty_set_log_callback(
    telnetty_context_t* ctx,
    telnetty_log_level_t level,
    telnetty_log_callback_t cb,
    void* user_data
) {
    if (!ctx) return;
    ctx->log_cb = cb;
    ctx->log_user_data = user_data;
    ctx->log_threshold = level;
}

#ifdef TELNETTY_IMPLEMENTATION
/** Emit a formatted log line. Silently discards when no sink is set or the
 *  level falls below the threshold — the format string is only rendered when
 *  the sink will actually receive it. */
static TELNETTY_UNUSED void telnetty_log(
    telnetty_context_t* ctx,
    telnetty_log_level_t level,
    const char* category,
    const char* fmt,
    ...
);
#endif /* TELNETTY_IMPLEMENTATION */

/**
 * Set the negotiation timeout in milliseconds. Zero (the default) disables
 * timeouts entirely and revokes outstanding special reply credits.
 * Existing armed deadlines survive nonzero-to-nonzero changes;
 * unstamped pending options receive a deadline on the next tick.
 */
static inline TELNETTY_UNUSED void telnetty_set_negotiation_timeout(
    telnetty_context_t* ctx,
    uint32_t ms
) {
    if (!ctx) return;
    ctx->negotiation_timeout_ms = ms;
    if (!ms) {
        for (unsigned i=0;i<256u;++i) {
            telnetty_option_t* opt = ctx->options[i];
            if (opt) { opt->deadline_ms = 0; opt->reply_credit = 0; }
        }
        ctx->rx_reply_pending = 0;
    }
}

#ifdef TELNETTY_IMPLEMENTATION
/**
 * Advance the context's monotonic clock. Callers drive this from their
 * event loop (libuv timer, poll deadline, whatever). Options whose
 * deadline_ms is non-zero and has expired fire EVENT_ERROR with
 * TELNETTY_ERR_TIMEOUT and are cleared back to Q_NO on the timed-out side
 * so the caller can retry cleanly. Also refills rate-limit buckets.
 */
static TELNETTY_UNUSED void telnetty_tick(
    telnetty_context_t* ctx,
    uint64_t now_ms
);
#endif /* TELNETTY_IMPLEMENTATION */

/**
 * Configure inbound rate limits. `bytes_per_sec` caps total bytes fed
 * through the TELNET parser; `iac_per_sec` caps IAC octets (including
 * escaped pairs), not logical frames. Zero disables that bucket.
 * Enforcement requires the caller to drive telnetty_tick(); an unticked
 * context skips enforcement. Legacy trips return 0 and drop the read;
 * opt-in strict admission returns -1, retires input and may already
 * have dispatched earlier parse units. Both report ERR_RATE_LIMIT.
 */
static inline TELNETTY_UNUSED void telnetty_set_rate_limit(
    telnetty_context_t* ctx,
    uint32_t bytes_per_sec,
    uint32_t iac_per_sec
) {
    if (!ctx) return;
    ctx->rate_bytes_per_sec = bytes_per_sec;
    ctx->rate_iac_per_sec   = iac_per_sec;
    /* Initial bucket = one second's worth so the first burst isn't a trip. */
    ctx->bytes_tokens = (int64_t)bytes_per_sec;
    ctx->iac_tokens   = (int64_t)iac_per_sec;
    ctx->rate_refill_ms = ctx->now_ms;
    ctx->bytes_fraction = ctx->iac_fraction = 0;
}

/* Opt into stream-aware receive admission, once in DATA before input.
 * max_replies 0 = strict accounting without reply credits (baseline).
 * 1..512 = at most that many outstanding credited WANT directions;
 * requires a nonzero negotiation timeout. Future successful requests
 * only; replies must match the outstanding option and direction.
 * Rate limit violation is terminal (-1), not a replayable dropped read.
 * Charge decoded TELNET bytes, not compressed wire bytes; the transport
 * owns a separate wire/decompression budget. Owner thread, no allocation.
 * Return 0 on success, -1 invalid unchanged. */
static inline TELNETTY_UNUSED int telnetty_receive_credit_configure(
    telnetty_context_t* ctx, uint16_t max_replies) {
    if (!ctx || ctx->rx_strict || ctx->state != TELNETTY_STATE_DATA ||
        ctx->rx_started || max_replies > 512u ||
        (max_replies && !ctx->negotiation_timeout_ms)) return -1;
    ctx->rx_strict = true;
    ctx->rx_reply_limit = max_replies;
    return 0;
}
/* Outstanding credited directions and cumulative matched credit use. */
static inline TELNETTY_UNUSED uint16_t telnetty_receive_reply_credit(const telnetty_context_t* ctx) {
    return ctx ? ctx->rx_reply_pending : 0;
}
static inline TELNETTY_UNUSED uint64_t telnetty_receive_reply_used(const telnetty_context_t* ctx) {
    return ctx ? ctx->rx_reply_used : 0;
}
static inline TELNETTY_UNUSED bool telnetty_receive_failed(const telnetty_context_t* ctx) {
    return !ctx || ctx->rx_failed;
}

/** Internal helper: record and dispatch an EVENT_ERROR. `msg` may be NULL. */
static inline void telnetty_report_error(
    telnetty_context_t* ctx,
    telnetty_error_t code,
    const char* msg
) {
    if (!ctx) return;
    ctx->last_error = code;
    ctx->stats.errors++;
    if (ctx->log_cb && ctx->log_threshold <= TELNETTY_LOG_ERROR) {
        ctx->log_cb(ctx, TELNETTY_LOG_ERROR, "error", msg ? msg : "",
                    ctx->log_user_data);
    }
    if (ctx->config.flags & TELNETTY_FLAG_QUIET) return;
    telnetty_event_error_t e = { (int)code, msg };
    telnetty_event_data_union_t u = { .error = e };
    telnetty_fire_event(ctx, TELNETTY_EVENT_ERROR, &u);
}

/* ============================================================================
 * Implementation
 * ============================================================================ */

/* Include the implementation if requested */
#ifdef TELNETTY_IMPLEMENTATION

#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <errno.h>

static TELNETTY_UNUSED void telnetty_log(
    telnetty_context_t* ctx,
    telnetty_log_level_t level,
    const char* category,
    const char* fmt,
    ...
) {
    if (!ctx || !ctx->log_cb || level < ctx->log_threshold || !fmt) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    ctx->log_cb(ctx, level, category ? category : "", buf, ctx->log_user_data);
}

static inline void telnetty__rate_refill(telnetty_context_t* ctx);
static TELNETTY_UNUSED void telnetty__flow_refresh(telnetty_context_t* ctx);
static TELNETTY_UNUSED void telnetty__submit_refresh(telnetty_context_t* ctx, unsigned events);
static TELNETTY_UNUSED telnetty_submit_result_t telnetty__submit_frame(
    telnetty_context_t*, const uint8_t*, size_t, telnetty__frame_kind_t, uint8_t,
    telnetty_output_class_t);


static inline bool telnetty__q_pending(uint8_t q) {
    return q >= TELNETTY_Q_WANTNO && q <= TELNETTY_Q_WANTYES_OP;
}
static inline bool telnetty__option_pending(const telnetty_option_t* opt) {
    return telnetty__q_pending(opt->us) || telnetty__q_pending(opt->him);
}
static inline uint64_t telnetty__deadline(uint64_t now, uint32_t ms) {
    return now > UINT64_MAX - ms ? UINT64_MAX : now + ms;
}
enum { TELNETTY__REPLY_US = 1u, TELNETTY__REPLY_HIM = 2u };
static inline void telnetty__reply_mint(telnetty_context_t* ctx,
    telnetty_option_t* opt, uint8_t direction) {
    if (ctx->rx_reply_pending < ctx->rx_reply_limit && ctx->negotiation_timeout_ms &&
        !(opt->reply_credit & direction)) {
        opt->reply_credit |= direction;
        ++ctx->rx_reply_pending;
    }
}
static inline void telnetty__reply_release(telnetty_context_t* ctx,
    telnetty_option_t* opt, uint8_t mask) {
    if ((opt->reply_credit & mask) & TELNETTY__REPLY_US) --ctx->rx_reply_pending;
    if ((opt->reply_credit & mask) & TELNETTY__REPLY_HIM) --ctx->rx_reply_pending;
    opt->reply_credit &= (uint8_t)~mask;
}

/* Start, stop or renew the progress clock at complete queue mutations.
 * Enqueue does not renew an already-running timer. */
static inline void telnetty__output_progress(telnetty_context_t* ctx, bool wrote) {
    if (!ctx->out_stall_ms || !ctx->clock_started || ctx->out_failed) return;
    if (!telnetty_output_pending(ctx) && !telnetty_output_submit_pending(ctx)) {
        ctx->out_stall_active = false;
    } else if (!ctx->out_stall_active || wrote) {
        ctx->out_stall_active = true;
        ctx->out_progress_ms = ctx->now_ms;
    }
}
static TELNETTY_UNUSED bool telnetty_output_stall_deadline(const telnetty_context_t* ctx,
    uint64_t* deadline_ms) {
    if (!ctx || !deadline_ms || !ctx->out_stall_active || ctx->out_failed) return false;
    *deadline_ms = telnetty__deadline(ctx->out_progress_ms,ctx->out_stall_ms);
    return true;
}
static TELNETTY_UNUSED int telnetty_output_set_stall_timeout(telnetty_context_t* ctx, uint32_t ms) {
    if (!ctx || !ctx->out_drain || ctx->out_failed) return -1;
    ctx->out_stall_ms = ms;
    ctx->out_stall_active = false;
    telnetty__output_progress(ctx,false);
    return 0;
}

static TELNETTY_UNUSED void telnetty_tick(telnetty_context_t* ctx, uint64_t now_ms) {
    if (!ctx || (ctx->clock_started && now_ms < ctx->now_ms)) return;
    if (!ctx->clock_started) {
        ctx->clock_started = true;
        ctx->rate_refill_ms = now_ms;
    }
    ctx->now_ms = now_ms;
    telnetty__rate_refill(ctx);
    if (ctx->out_stall_ms && !ctx->out_failed) {
        telnetty__output_progress(ctx,false);
        /* Saturate at UINT64_MAX, matching the deadline query. */
        if (ctx->out_stall_active && now_ms >= telnetty__deadline(ctx->out_progress_ms,ctx->out_stall_ms)) {
            ctx->out_failed = true;
            ctx->out_stall_active = false;
            telnetty__flow_refresh(ctx);
            telnetty_report_error(ctx,TELNETTY_ERR_OUTPUT_STALL,"output made no write progress");
        }
    }
    for (int i = 0; i < 256; i++) {
        telnetty_option_t* opt = ctx->options[i];
        if (!opt) continue;
        if (!opt->deadline_ms) {
            /* Initiated before the first clock tick. */
            if (ctx->negotiation_timeout_ms && telnetty__option_pending(opt))
                opt->deadline_ms = telnetty__deadline(now_ms,ctx->negotiation_timeout_ms);
            continue;
        }
        if (now_ms < opt->deadline_ms) continue;
        if (telnetty__q_pending(opt->us)) opt->us = TELNETTY_Q_NO;
        if (telnetty__q_pending(opt->him)) opt->him = TELNETTY_Q_NO;
        telnetty__reply_release(ctx,opt,TELNETTY__REPLY_US | TELNETTY__REPLY_HIM);
        opt->deadline_ms = 0;
        telnetty__option_observe(ctx, (uint8_t)i);
        telnetty_report_error(ctx, TELNETTY_ERR_TIMEOUT,
                              "option negotiation timed out");
    }
}

/* Memory allocation wrappers */
#ifndef TELNETTY_MALLOC
#define TELNETTY_MALLOC(size) malloc(size)
#endif

#ifndef TELNETTY_FREE
#define TELNETTY_FREE(ptr) free(ptr)
#endif

#ifndef TELNETTY_REALLOC
#define TELNETTY_REALLOC(ptr, size) realloc(ptr, size)
#endif

/* Forward declarations for internal functions */
static TELNETTY_UNUSED telnetty_buffer_t* telnetty_buffer_create(size_t initial_size);
static TELNETTY_UNUSED void telnetty_buffer_destroy(telnetty_buffer_t* buffer);
static TELNETTY_UNUSED int telnetty_buffer_append(telnetty_buffer_t* buffer, const uint8_t* data, size_t length);
static TELNETTY_UNUSED int telnetty_buffer_reserve(telnetty_buffer_t* buffer, size_t size);
static TELNETTY_UNUSED void telnetty_buffer_reset(telnetty_buffer_t* buffer);
static TELNETTY_UNUSED telnetty_option_t* telnetty_option_create(uint8_t option);
static TELNETTY_UNUSED void telnetty_option_destroy(telnetty_option_t* opt);

/* ============================================================================
 * Buffer Management Implementation
 * ============================================================================ */

static TELNETTY_UNUSED telnetty_buffer_t* telnetty_buffer_create(size_t initial_size) {
    telnetty_buffer_t* buffer = (telnetty_buffer_t*)TELNETTY_MALLOC(sizeof(telnetty_buffer_t));
    if (!buffer) return NULL;
    
    if (initial_size == 0) {
        initial_size = TELNETTY_INITIAL_BUFFER_SIZE;
    }
    
    buffer->data = (uint8_t*)TELNETTY_MALLOC(initial_size);
    if (!buffer->data) {
        TELNETTY_FREE(buffer);
        return NULL;
    }
    
    buffer->size = initial_size;
    buffer->length = 0;
    buffer->offset = 0;
    buffer->next = NULL;
    buffer->flags = TELNETTY_BUFFER_FLAG_DYNAMIC;
    buffer->limit = 0;
    
    return buffer;
}

static TELNETTY_UNUSED void telnetty_buffer_destroy(telnetty_buffer_t* buffer) {
    if (!buffer) return;
    
    if (buffer->flags & TELNETTY_BUFFER_FLAG_DYNAMIC && buffer->data) {
        TELNETTY_FREE(buffer->data);
    }
    
    if (buffer->flags & TELNETTY_BUFFER_FLAG_CHAINED && buffer->next) {
        telnetty_buffer_destroy(buffer->next);
    }
    
    TELNETTY_FREE(buffer);
}

static inline size_t telnetty__buffer_limit(const telnetty_buffer_t* b) {
    return (b->flags & TELNETTY_BUFFER_FLAG_LIMITED) ? b->limit : TELNETTY_MAX_BUFFER_SIZE;
}
static TELNETTY_UNUSED int telnetty_buffer_append(telnetty_buffer_t* buffer, const uint8_t* data, size_t length) {
    if (!buffer || !data || length == 0) return 0;

    /* Keep both the size arithmetic and legacy int return value bounded. */
    size_t limit = telnetty__buffer_limit(buffer);
    if (length > limit ||
        buffer->length > limit - length ||
        length > (size_t)INT_MAX) return -1;
    size_t required = buffer->length + length;

    if (required > buffer->size) {
        if (!(buffer->flags & TELNETTY_BUFFER_FLAG_DYNAMIC)) return -1;
        size_t new_size = buffer->size ? buffer->size : TELNETTY_INITIAL_BUFFER_SIZE;
        if (new_size > limit) new_size = limit;
        while (new_size < required) {
            if (new_size > limit / 2u) { new_size = limit; break; }
            new_size *= 2u;
        }
        if (new_size < required) return -1;
        uint8_t* new_data = (uint8_t*)TELNETTY_REALLOC(buffer->data, new_size);
        if (!new_data) return -1;
        buffer->data = new_data;
        buffer->size = new_size;
    }

    /* Append the data */
    memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    
    return (int)length;
}

static TELNETTY_UNUSED int telnetty_buffer_reserve(telnetty_buffer_t* buffer, size_t size) {
    if (!buffer) return -1;
    
    if (size <= buffer->size) return 0;
    if (!(buffer->flags & TELNETTY_BUFFER_FLAG_DYNAMIC) ||
        ((buffer->flags & TELNETTY_BUFFER_FLAG_LIMITED) && size > buffer->limit)) return -1;
    
    uint8_t* new_data = (uint8_t*)TELNETTY_REALLOC(buffer->data, size);
    if (!new_data) return -1;
    
    buffer->data = new_data;
    buffer->size = size;
    
    return 0;
}

static TELNETTY_UNUSED void telnetty_buffer_reset(telnetty_buffer_t* buffer) {
    if (!buffer) return;
    buffer->length = 0;
    buffer->offset = 0;
}

/* ============================================================================
 * Option Management Implementation
 * ============================================================================ */

static TELNETTY_UNUSED telnetty_option_t* telnetty_option_create(uint8_t option) {
    telnetty_option_t* opt = (telnetty_option_t*)TELNETTY_MALLOC(sizeof(telnetty_option_t));
    if (!opt) return NULL;
    
    memset(opt, 0, sizeof(*opt));
    opt->option = option;
    opt->us = TELNETTY_Q_NO;
    opt->him = TELNETTY_Q_NO;
    /* support_us/him default 0 — refuse until set or initiated by us */
    
    return opt;
}

/* Ensure option slot exists on the context. */
static TELNETTY_UNUSED telnetty_option_t* telnetty_ensure_option(
    telnetty_context_t* ctx,
    uint8_t option
) {
    if (!ctx) return NULL;
    if (!ctx->options[option]) {
        ctx->options[option] = telnetty_option_create(option);
    }
    return ctx->options[option];
}

/* Record out_buffer's length as the last sanctioned state. Consumers may
 * drain the buffer (shrinking it) at any time; growth between two
 * sanctioned writes means something appended around the out_hook. */
static inline void telnetty__out_sync(telnetty_context_t* ctx) {
    ctx->out_checked_len = ctx->out_buffer ? ctx->out_buffer->length : 0;
    if (ctx->out_stall_ms) telnetty__output_progress(ctx,false);
}

static inline void telnetty__out_verify(const telnetty_context_t* ctx) {
#ifdef TELNETTY_DEBUG_OUT_HOOK
    /* Not assert(): release builds define NDEBUG and would drop the check. */
    if ((ctx->out_hook || ctx->out_submit) && ctx->out_buffer &&
        ctx->out_buffer->length > ctx->out_checked_len) {
        fprintf(stderr, "telnetty: %zu byte(s) reached out_buffer around the "
                "out_hook (stream corruption)\n",
                ctx->out_buffer->length - ctx->out_checked_len);
        abort();
    }
#endif
    (void)ctx;
}

/* All outbound bytes go through here so MCCP can wrap the stream. The only
 * other legitimate out_buffer writers are the out_hook itself and the
 * uncompressed MCCP2 start marker written just before the hook goes in.
 * Define TELNETTY_DEBUG_OUT_HOOK to assert that nothing else did. */
static TELNETTY_UNUSED int telnetty_out_write(telnetty_context_t* ctx, const uint8_t* data, size_t len) {
    if (!ctx || (!data && len) || len > (size_t)INT_MAX || ctx->out_failed) return -1;
    if (!len) return 0;
    telnetty__out_verify(ctx);
    int rc;
    if (ctx->out_submit) {
        telnetty_submit_result_t r = telnetty__submit_frame(ctx,data,len,
            TELNETTY__FRAME_RAW,0,TELNETTY_OUTPUT_PROTOCOL);
        rc = r.status == TELNETTY_OUTPUT_OK ? (int)len : -1;
    } else if (ctx->out_frame_hook && ctx->out_drain) {
        size_t encoded = 0;
        telnetty_output_result_t r = ctx->out_frame_hook(ctx, data, len,
            TELNETTY__FRAME_RAW, 0, telnetty_output_credit(ctx),
            ctx->out_pending_limit, &encoded);
        if (r.status == TELNETTY_OUTPUT_FATAL) ctx->out_failed = true;
        rc = r.status == TELNETTY_OUTPUT_OK ? (int)encoded : -1;
    } else if (ctx->out_hook) {
        rc = ctx->out_hook(ctx, data, len);
        if (rc != (int)len) {
            ctx->out_failed = true;
            rc = -1;
        }
    } else
        rc = telnetty_buffer_append(ctx->out_buffer, data, len) < 0 ? -1 : (int)len;
    telnetty__out_sync(ctx);
    return rc;
}

static TELNETTY_UNUSED void telnetty_set_out_hook(
    telnetty_context_t* ctx,
    int (*hook)(telnetty_context_t* ctx, const uint8_t* data, size_t len)
) {
    if (!ctx) return;
    if (ctx->out_submit) {
        if (hook != ctx->out_hook) {
            ctx->out_failed = true;
            telnetty__flow_refresh(ctx);
        }
        return;
    }
    ctx->out_hook = hook;
    ctx->out_frame_hook = NULL;
    telnetty__out_sync(ctx);
}

static TELNETTY_UNUSED void telnetty_set_input_hook(
    telnetty_context_t* ctx,
    int (*hook)(telnetty_context_t* ctx, const uint8_t* data, size_t len),
    void* user_data
) {
    if (!ctx) return;
    ctx->in_hook = hook;
    ctx->in_hook_user_data = user_data;
}

/* Forward decl for use in process_inbound. */
static TELNETTY_UNUSED int telnetty_process(telnetty_context_t* ctx,
                            const uint8_t* TELNETTY_RESTRICT data,
                            size_t length);

static TELNETTY_UNUSED int telnetty_process_inbound(
    telnetty_context_t* ctx,
    const uint8_t* data,
    size_t length
) {
    if (!ctx) return -1;
    return telnetty_process(ctx, data, length);
}

static TELNETTY_UNUSED int telnetty_default_option_policy(
    telnetty_context_t* ctx,
    const uint8_t* allow, size_t n_allow,
    const uint8_t* deny,  size_t n_deny
) {
    if (!ctx) return -1;
    if (allow) {
        for (size_t i = 0; i < n_allow; i++)
            telnetty_set_option_support(ctx, allow[i], 1, 1);
    }
    if (deny) {
        for (size_t i = 0; i < n_deny; i++)
            telnetty_set_option_support(ctx, deny[i], 0, 0);
    }
    return 0;
}

/* Raw 3-byte IAC command (bypasses Q-method — for internal use only). */
static TELNETTY_UNUSED int telnetty_send_negotiate_raw(
    telnetty_context_t* ctx,
    uint8_t command,
    uint8_t option
) {
    uint8_t sequence[3] = { TELNETTY_IAC, command, option };
    int rc = telnetty_out_write(ctx, sequence, 3);
    if (ctx && ctx->out_app_limit) telnetty__flow_refresh(ctx);
    if (rc != 3) return -1;
    ctx->stats.bytes_sent += 3;
    ctx->stats.commands_sent++;
    return 0;
}

static TELNETTY_UNUSED int telnetty_set_option_support(
    telnetty_context_t* ctx,
    uint8_t option,
    int support_us,
    int support_him
) {
    telnetty_option_t* opt = telnetty_ensure_option(ctx, option);
    if (!opt) return -1;
    opt->support_us = support_us ? 1 : 0;
    opt->support_him = support_him ? 1 : 0;
    return 0;
}

static TELNETTY_UNUSED void telnetty_option_destroy(telnetty_option_t* opt) {
    if (!opt) return;
    
    if (opt->sb_data) {
        telnetty_buffer_destroy(opt->sb_data);
    }
    if (opt->user_data && opt->user_data_free) {
        opt->user_data_free(opt->user_data);
        opt->user_data = NULL;
    }
    
    TELNETTY_FREE(opt);
}

/** Attach owned user_data with a freer invoked from option/context destroy. */
static TELNETTY_UNUSED void telnetty_option_set_user_data(
    telnetty_context_t* ctx,
    uint8_t option,
    void* user_data,
    void (*freer)(void*)
) {
    telnetty_option_t* opt = telnetty_ensure_option(ctx, option);
    if (!opt) return;
    if (opt->user_data && opt->user_data_free)
        opt->user_data_free(opt->user_data);
    opt->user_data = user_data;
    opt->user_data_free = freer;
    telnetty__option_observe(ctx, option);
}

/* ============================================================================
 * Core API Implementation
 * ============================================================================ */

static TELNETTY_UNUSED telnetty_context_t* telnetty__create(
    telnetty_event_callback_t event_cb, void* user_data,
    size_t initial_output, size_t initial_sb, bool legacy_input
) {
    if (!initial_output || !initial_sb ||
        initial_output > TELNETTY_MAX_BUFFER_SIZE || initial_sb > TELNETTY_MAX_BUFFER_SIZE)
        return NULL;
    telnetty_context_t* ctx = (telnetty_context_t*)TELNETTY_MALLOC(sizeof(telnetty_context_t));
    if (!ctx) return NULL;
    
    /* Initialize basic fields */
    memset(ctx, 0, sizeof(telnetty_context_t));
    
    ctx->event_cb = event_cb;
    ctx->user_data = user_data;
    ctx->state = TELNETTY_STATE_DATA;
    
    /* Initialize buffers */
    if (legacy_input) ctx->in_buffer = telnetty_buffer_create(TELNETTY_INITIAL_BUFFER_SIZE);
    ctx->out_buffer = telnetty_buffer_create(initial_output);
    ctx->sb_buffer = telnetty_buffer_create(initial_sb);

    if ((legacy_input && !ctx->in_buffer) || !ctx->out_buffer || !ctx->sb_buffer) {
        telnetty_destroy(ctx);
        return NULL;
    }
    
    /* Initialize configuration */
    ctx->config.max_buffer_size = TELNETTY_MAX_BUFFER_SIZE;
    ctx->config.initial_buffer_size = initial_output;
    ctx->config.timeout_ms = 0; /* No timeout by default */
    
    TELNETTY_DEBUG("Created new TELNET context: %p", (void*)ctx);
    
    return ctx;
}

static TELNETTY_UNUSED telnetty_context_t* telnetty_create(
    telnetty_event_callback_t event_cb, void* user_data) {
    return telnetty__create(event_cb, user_data, TELNETTY_INITIAL_BUFFER_SIZE,
                            TELNETTY_SMALL_BUFFER_SIZE, true);
}

static TELNETTY_UNUSED telnetty_context_t* telnetty_create_compact(
    telnetty_event_callback_t event_cb, void* user_data, size_t initial_output, size_t initial_sb) {
    return telnetty__create(event_cb, user_data,
                            initial_output ? initial_output : TELNETTY_SMALL_BUFFER_SIZE,
                            initial_sb ? initial_sb : TELNETTY_SMALL_BUFFER_SIZE, false);
}

/* Deliver a run of in-band bytes. The MCP hook, if installed, sees the
 * bytes before the DATA event and must copy anything it wants to keep:
 * `p` is only valid for the duration of the call. */
static TELNETTY_UNUSED void telnetty__emit_data(telnetty_context_t* ctx, const uint8_t* p, size_t n) {
    if (!ctx || !p || n == 0) return;
    if (telnetty__mcp_data_hook)
        telnetty__mcp_data_hook(ctx, p, n);
    telnetty_event_data_t event_data = { p, n };
    telnetty_event_data_union_t event = { .data = event_data };
    telnetty_fire_event(ctx, TELNETTY_EVENT_DATA, &event);
}

static TELNETTY_UNUSED void telnetty_destroy(telnetty_context_t* ctx) {
    if (!ctx) return;

    TELNETTY_DEBUG("Destroying TELNET context: %p", (void*)ctx);

    /* Free buffers */
    if (ctx->out_submit) {
        if (ctx->out_submit->owned) TELNETTY_FREE(ctx->out_submit->data);
        TELNETTY_FREE(ctx->out_submit);
    }
    if (ctx->in_buffer) telnetty_buffer_destroy(ctx->in_buffer);
    if (ctx->out_buffer) telnetty_buffer_destroy(ctx->out_buffer);
    if (ctx->out_drain) telnetty_buffer_destroy(ctx->out_drain);
    if (ctx->sb_buffer) telnetty_buffer_destroy(ctx->sb_buffer);

    /* Free option handlers */
    for (int i = 0; i < 256; i++) {
        if (ctx->options[i]) {
            telnetty_option_destroy(ctx->options[i]);
        }
    }

    /* Free the extended-event handler chain if the events implementation
     * is present in this TU. */
    if (ctx->event_handlers && telnetty__event_handlers_free_hook) {
        telnetty__event_handlers_free_hook(ctx->event_handlers);
        ctx->event_handlers = NULL;
    }

    /* Release attached color state. */
    if (ctx->color_state && ctx->color_state_free) {
        ctx->color_state_free(ctx->color_state);
        ctx->color_state = NULL;
    }

    TELNETTY_FREE(ctx);
}

/* Forward declaration for helper function */
/* Fixed caller-owned SB scratch defines a lower payload limit. */
static inline size_t telnetty__sb_cap(const telnetty_context_t* ctx) {
    size_t cap = TELNETTY_MAX_SB_LENGTH;
    if (cap > TELNETTY_MAX_BUFFER_SIZE) cap = TELNETTY_MAX_BUFFER_SIZE;
    if (ctx->sb_buffer && (ctx->sb_buffer->flags & TELNETTY_BUFFER_FLAG_STATIC) &&
        ctx->sb_buffer->size < cap) cap = ctx->sb_buffer->size;
    return cap;
}
static TELNETTY_UNUSED int telnetty_process_byte(telnetty_context_t* ctx, uint8_t byte);
static TELNETTY_UNUSED void telnetty__discard_sb(telnetty_context_t* ctx,
                                                telnetty_error_t err, const char* msg);

/* Retain fractional tokens across frequent ticks. elapsed >= 1 s
 * saturates directly; the bounded multiply below cannot overflow. */
static inline void telnetty__refill_bucket(uint32_t rate, uint64_t elapsed,
    int64_t* tokens, uint16_t* fraction) {
    if (!rate) return;
    if (elapsed >= 1000u || *tokens >= (int64_t)rate) {
        *tokens = (int64_t)rate;
        *fraction = 0;
        return;
    }
    uint64_t scaled = elapsed * (uint64_t)rate + *fraction;
    *tokens += (int64_t)(scaled / 1000u);
    if (*tokens >= (int64_t)rate) {
        *tokens = (int64_t)rate;
        *fraction = 0;
    } else *fraction = (uint16_t)(scaled % 1000u);
}
static inline void telnetty__rate_refill(telnetty_context_t* ctx) {
    if (!ctx->clock_started || ctx->now_ms <= ctx->rate_refill_ms) return;
    uint64_t elapsed = ctx->now_ms - ctx->rate_refill_ms;
    telnetty__refill_bucket(ctx->rate_bytes_per_sec,elapsed,&ctx->bytes_tokens,&ctx->bytes_fraction);
    telnetty__refill_bucket(ctx->rate_iac_per_sec,elapsed,&ctx->iac_tokens,&ctx->iac_fraction);
    ctx->rate_refill_ms = ctx->now_ms;
}

/* Strict mode charges both dimensions before dispatching a parse unit.
 * A negative result is terminal for the receive stream. */
static inline bool telnetty__rx_charge(telnetty_context_t* ctx, size_t bytes, unsigned iacs) {
    if (!ctx->clock_started) return true;
    if ((ctx->rate_bytes_per_sec && (int64_t)bytes > ctx->bytes_tokens) ||
        (ctx->rate_iac_per_sec && (int64_t)iacs > ctx->iac_tokens)) {
        ctx->rx_failed = true;
        telnetty_report_error(ctx,TELNETTY_ERR_RATE_LIMIT,"inbound stream rate exceeded");
        return false;
    }
    if (ctx->rate_bytes_per_sec) ctx->bytes_tokens -= (int64_t)bytes;
    if (ctx->rate_iac_per_sec) ctx->iac_tokens -= (int64_t)iacs;
    return true;
}
/* DATA's IAC and the negotiation command prefix are deferred (at most
 * two bytes). On the option byte, match the ledger before dispatch.
 * Everything else pays ordinary rate credit; an SB is never exempt. */
static inline bool telnetty__rx_charge_byte(telnetty_context_t* ctx, uint8_t byte) {
    if (ctx->state == TELNETTY_STATE_DATA && byte == TELNETTY_IAC) return true;
    if (ctx->state == TELNETTY_STATE_IAC) {
        if (byte == TELNETTY_WILL || byte == TELNETTY_WONT ||
            byte == TELNETTY_DO || byte == TELNETTY_DONT) return true;
        return telnetty__rx_charge(ctx,2u,1u+(byte == TELNETTY_IAC ? 1u : 0u));
    }
    if (ctx->state == TELNETTY_STATE_NEGOTIATION) {
        bool us = ctx->iac_state == TELNETTY_DO || ctx->iac_state == TELNETTY_DONT;
        uint8_t direction = us ? TELNETTY__REPLY_US : TELNETTY__REPLY_HIM;
        telnetty_option_t* opt = ctx->options[byte];
        if (ctx->rx_reply_pending && opt && (opt->reply_credit & direction) &&
            telnetty__q_pending(us ? opt->us : opt->him)) {
            telnetty__reply_release(ctx,opt,direction);
            ++ctx->rx_reply_used;
            return true;
        }
        return telnetty__rx_charge(ctx,3u,1u+(byte == TELNETTY_IAC ? 1u : 0u));
    }
    return telnetty__rx_charge(ctx,1u,byte == TELNETTY_IAC ? 1u : 0u);
}

/* Hand wire bytes to the inbound hook. Wire bytes are counted here; the
 * nested parse of decoded bytes does not count them again. */
static TELNETTY_UNUSED int telnetty__run_in_hook(
    telnetty_context_t* ctx,
    const uint8_t* data,
    size_t length
) {
    ctx->in_hook_depth++;
    int rc = ctx->in_hook(ctx, data, length);
    ctx->in_hook_depth--;
    if (rc < 0) return rc;
    if (ctx->in_hook_depth == 0)
        ctx->stats.bytes_received += length;
    return (int)length;
}

static TELNETTY_UNUSED int telnetty__parse(
    telnetty_context_t* ctx,
    const uint8_t* TELNETTY_RESTRICT data,
    size_t length
);

static TELNETTY_UNUSED int telnetty_process(
    telnetty_context_t* ctx,
    const uint8_t* TELNETTY_RESTRICT data,
    size_t length
) {
    if (!ctx || !data || !length) return 0; /* legacy null/empty no-op */
    if (ctx->rx_failed || length > (size_t)INT_MAX) return -1;
    ctx->rx_started = true;
    if (ctx->in_hook && ctx->in_hook_depth == 0)
        return telnetty__run_in_hook(ctx, data, length);
    return telnetty__parse(ctx, data, length);
}

static TELNETTY_UNUSED int telnetty__parse(
    telnetty_context_t* ctx,
    const uint8_t* TELNETTY_RESTRICT data,
    size_t length
) {
    /* Rate limit: byte bucket. Enforcement only kicks in once the caller
     * has driven telnetty_tick(); an unticked context skips it. */
    bool strict = ctx->rx_strict;
    if (strict) telnetty__rate_refill(ctx);
    if (!strict && ctx->clock_started && ctx->rate_bytes_per_sec) {
        telnetty__rate_refill(ctx);
        if (ctx->bytes_tokens < (int64_t)length) {
            telnetty_report_error(ctx, TELNETTY_ERR_RATE_LIMIT,
                                  "inbound byte rate exceeded");
            /* Consume whatever tokens remain and drop the frame. */
            if (ctx->bytes_tokens > 0) ctx->bytes_tokens = 0;
            return 0;
        }
        ctx->bytes_tokens -= (int64_t)length;
    }

    /* Rate limit: IAC bucket — count IACs in this batch up front. */
    if (!strict && ctx->clock_started && ctx->rate_iac_per_sec) {
        telnetty__rate_refill(ctx);
        int64_t iac_count = 0;
        for (size_t k = 0; k < length; k++) if (data[k] == TELNETTY_IAC) iac_count++;
        if (iac_count > ctx->iac_tokens) {
            telnetty_report_error(ctx, TELNETTY_ERR_RATE_LIMIT,
                                  "inbound IAC rate exceeded");
            if (ctx->iac_tokens > 0) ctx->iac_tokens = 0;
            return 0;
        }
        ctx->iac_tokens -= iac_count;
    }

    int processed = 0;
    size_t i = 0;

    TELNETTY_DEBUG("Processing %zu bytes of data", length);

    /* The hook that produced these bytes, if any (NULL at depth 0). */
    int (*entry_hook)(struct telnetty_context*, const uint8_t*, size_t) = ctx->in_hook;

    while (i < length) {
        /* A handler for the previous bytes installed a new inbound hook
         * (MCCP3 start marker, say). Everything after that point is already
         * encoded, so the rest of this buffer belongs to the hook. Bytes a
         * hook decoded keep parsing here while that same hook stays put. */
        if (TELNETTY_UNLIKELY(ctx->in_hook != entry_hook) && ctx->in_hook) {
            if (ctx->in_hook_depth == 0)
                ctx->stats.bytes_received += (uint64_t)processed;
            int rc = telnetty__run_in_hook(ctx, data + i, length - i);
            if (rc < 0) return rc;
            return processed + rc;
        }

        /* DATA fast path: coalesce a run of plain bytes into one event. */
        if (ctx->state == TELNETTY_STATE_DATA && TELNETTY_LIKELY(data[i] != TELNETTY_IAC)) {
            const uint8_t* p = data + i;
            size_t rem = length - i;
            const uint8_t* iac = (const uint8_t*)memchr(p, TELNETTY_IAC, rem);
            size_t run = iac ? (size_t)(iac - p) : rem;
            if (strict && !telnetty__rx_charge(ctx,run,0)) return -1;
            telnetty__emit_data(ctx, p, run);
            processed += (int)run;
            i += run;
            continue;
        }

        if (ctx->state == TELNETTY_STATE_SUBNEG_DISCARD && data[i] != TELNETTY_IAC) {
            const uint8_t* iac = (const uint8_t*)memchr(data + i, TELNETTY_IAC, length - i);
            size_t run = iac ? (size_t)(iac - (data + i)) : length - i;
            if (strict && !telnetty__rx_charge(ctx,run,0)) return -1;
            i += run;
            processed += (int)run;
            continue;
        }

        /* SB payload fast path: once the option byte is consumed, drain a
         * run of non-IAC bytes with a single buffer_append. This dodges the
         * per-byte callback + capacity-check cost that dominated MSSP /
         * GMCP frames on Cortex-A57. */
        if (ctx->state == TELNETTY_STATE_SUBNEG && ctx->sb_got_option
            && TELNETTY_LIKELY(data[i] != TELNETTY_IAC)) {
            const uint8_t* p = data + i;
            size_t rem = length - i;
            const uint8_t* iac = (const uint8_t*)memchr(p, TELNETTY_IAC, rem);
            size_t run = iac ? (size_t)(iac - p) : rem;
            if (strict && !telnetty__rx_charge(ctx,run,0)) return -1;

            size_t cap = telnetty__sb_cap(ctx);
            size_t cap_left = ctx->sb_length < cap ? cap - ctx->sb_length : 0;
            size_t take = (run < cap_left) ? run : cap_left;

            if (take > 0) {
                if (telnetty_buffer_append(ctx->sb_buffer, p, take) < 0) {
                    telnetty__discard_sb(ctx, TELNETTY_ERR_ALLOC, "SB buffer append failed");
                    return -1;
                }
                ctx->sb_length += take;
            }

            if (take < run) {
                telnetty__discard_sb(ctx, TELNETTY_ERR_SB_OVERFLOW,
                                     "SB payload exceeds configured cap");
            }

            processed += (int)run;
            i += run;
            continue;
        }

        if (strict && !telnetty__rx_charge_byte(ctx,data[i])) return -1;
        int result = telnetty_process_byte(ctx, data[i]);
        if (result < 0) return result;
        processed++;
        i++;
    }

    if (ctx->in_hook_depth == 0)
        ctx->stats.bytes_received += (uint64_t)processed;
    return processed;
}

/* Reject a complete frame, never expose its tail as application data. */
static TELNETTY_UNUSED void telnetty__discard_sb(telnetty_context_t* ctx,
                                                telnetty_error_t err, const char* msg) {
    telnetty_buffer_reset(ctx->sb_buffer);
    ctx->sb_length = 0;
    ctx->current_option = 0;
    ctx->sb_got_option = 0;
    ctx->state = TELNETTY_STATE_SUBNEG_DISCARD;
    telnetty_report_error(ctx, err, msg);
}

/* Helper function to process a single byte */
static TELNETTY_UNUSED int telnetty_process_byte(telnetty_context_t* ctx, uint8_t byte) {
    /* Fast path for normal data when not in IAC sequence */
    if (ctx->state == TELNETTY_STATE_DATA && byte != TELNETTY_IAC) {
        telnetty__emit_data(ctx, &byte, 1);
        return 1;
    }
    
    /* Handle IAC sequences */
    if (TELNETTY_UNLIKELY(byte == TELNETTY_IAC)) {
        if (ctx->state == TELNETTY_STATE_DATA) {
            ctx->state = TELNETTY_STATE_IAC;
            return 1;
        } else if (ctx->state == TELNETTY_STATE_IAC) {
            /* Escaped IAC (255) - treat as data */
            ctx->state = TELNETTY_STATE_DATA;
            uint8_t data_byte = TELNETTY_IAC;
            telnetty__emit_data(ctx, &data_byte, 1);
            return 1;
        }
    }
    
    /* Handle IAC commands */
    if (ctx->state == TELNETTY_STATE_IAC) {
        switch (byte) {
            case TELNETTY_WILL:
            case TELNETTY_WONT:
            case TELNETTY_DO:
            case TELNETTY_DONT:
                ctx->state = TELNETTY_STATE_NEGOTIATION;
                ctx->current_option = 0;
                ctx->iac_state = byte;
                break;
                
            case TELNETTY_SB:
                ctx->state = TELNETTY_STATE_SUBNEG;
                ctx->sb_length = 0;
                ctx->current_option = 0;
                ctx->sb_got_option = 0;
                if (ctx->sb_buffer)
                    telnetty_buffer_reset(ctx->sb_buffer);
                break;
                
            case TELNETTY_IAC: /* Double IAC - escaped */
                ctx->state = TELNETTY_STATE_DATA;
                {
                    uint8_t data_byte = TELNETTY_IAC;
                    telnetty__emit_data(ctx, &data_byte, 1);
                }
                break;
                
            default:
                /* Single-byte command */
                ctx->state = TELNETTY_STATE_DATA;
                {
                    telnetty_event_iac_t event_data = { byte };
                    telnetty_event_data_union_t event = { .iac = event_data };
                    telnetty_fire_event(ctx, TELNETTY_EVENT_IAC, &event);
                }
                break;
        }
        return 1;
    }
    
    /* Handle option negotiation — full RFC 1143 Q-method (libtelnet-compatible).
     * Replies only on state transitions; events fire only when state changes
     * to a confirmed YES/NO relevant to the peer request. */
    if (ctx->state == TELNETTY_STATE_NEGOTIATION) {
        uint8_t option = byte;
        uint8_t command = ctx->iac_state;
        ctx->state = TELNETTY_STATE_DATA;

        telnetty_option_t* opt = telnetty_ensure_option(ctx, option);
        if (!opt) return -1;

        int fire = 0;           /* fire user event? */
        telnetty_event_type_t ev = TELNETTY_EVENT_WILL;
        uint8_t hcmd = command; /* command passed to option handler */

        switch (command) {
        case TELNETTY_WILL: /* peer wants him enabled */
            switch (opt->him) {
            case TELNETTY_Q_NO:
                if (opt->support_him) {
                    if (telnetty_send_negotiate_raw(ctx, TELNETTY_DO, option) < 0) return -1;
                    opt->him = TELNETTY_Q_YES;
                    fire = 1; ev = TELNETTY_EVENT_WILL;
                } else {
                    if (telnetty_send_negotiate_raw(ctx, TELNETTY_DONT, option) < 0) return -1;
                }
                break;
            case TELNETTY_Q_YES:
                /* already on — ignore (no re-DO) */
                break;
            case TELNETTY_Q_WANTNO:
                opt->him = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_WONT; hcmd = TELNETTY_WONT;
                break;
            case TELNETTY_Q_WANTNO_OP:
                opt->him = TELNETTY_Q_YES;
                fire = 1; ev = TELNETTY_EVENT_WILL;
                break;
            case TELNETTY_Q_WANTYES:
                opt->him = TELNETTY_Q_YES;
                fire = 1; ev = TELNETTY_EVENT_WILL;
                break;
            case TELNETTY_Q_WANTYES_OP:
                if (telnetty_send_negotiate_raw(ctx, TELNETTY_DONT, option) < 0) return -1;
                opt->him = TELNETTY_Q_WANTNO;
                telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_HIM);
                fire = 1; ev = TELNETTY_EVENT_WILL;
                break;
            }
            break;

        case TELNETTY_WONT:
            switch (opt->him) {
            case TELNETTY_Q_YES:
                if (telnetty_send_negotiate_raw(ctx, TELNETTY_DONT, option) < 0) return -1;
                opt->him = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_WONT;
                break;
            case TELNETTY_Q_NO:
                break;
            case TELNETTY_Q_WANTNO:
                opt->him = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_WONT;
                break;
            case TELNETTY_Q_WANTNO_OP:
                /* Peer confirmed OFF while we're mid-flight requesting the
                 * OPPOSITE (on-then-off toggle). Re-request DO — but do not
                 * fire an EVENT_DO / call the option handler with hcmd=DO,
                 * because the option is *not* yet enabled. The eventual real
                 * WILL from the peer will drive the settled event. */
                if (telnetty_send_negotiate_raw(ctx, TELNETTY_DO, option) < 0) return -1;
                opt->him = TELNETTY_Q_WANTYES;
                telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_HIM);
                break;
            case TELNETTY_Q_WANTYES:
            case TELNETTY_Q_WANTYES_OP:
                opt->him = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_WONT;
                break;
            }
            break;

        case TELNETTY_DO: /* peer wants us enabled */
            switch (opt->us) {
            case TELNETTY_Q_NO:
                if (opt->support_us) {
                    if (telnetty_send_negotiate_raw(ctx, TELNETTY_WILL, option) < 0) return -1;
                    opt->us = TELNETTY_Q_YES;
                    fire = 1; ev = TELNETTY_EVENT_DO;
                } else {
                    if (telnetty_send_negotiate_raw(ctx, TELNETTY_WONT, option) < 0) return -1;
                }
                break;
            case TELNETTY_Q_YES:
                break;
            case TELNETTY_Q_WANTNO:
                opt->us = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_DONT; hcmd = TELNETTY_DONT;
                break;
            case TELNETTY_Q_WANTNO_OP:
                opt->us = TELNETTY_Q_YES;
                fire = 1; ev = TELNETTY_EVENT_DO;
                break;
            case TELNETTY_Q_WANTYES:
                opt->us = TELNETTY_Q_YES;
                fire = 1; ev = TELNETTY_EVENT_DO;
                break;
            case TELNETTY_Q_WANTYES_OP:
                if (telnetty_send_negotiate_raw(ctx, TELNETTY_WONT, option) < 0) return -1;
                opt->us = TELNETTY_Q_WANTNO;
                telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_US);
                fire = 1; ev = TELNETTY_EVENT_DO;
                break;
            }
            break;

        case TELNETTY_DONT:
            switch (opt->us) {
            case TELNETTY_Q_YES:
                if (telnetty_send_negotiate_raw(ctx, TELNETTY_WONT, option) < 0) return -1;
                opt->us = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_DONT;
                break;
            case TELNETTY_Q_NO:
                break;
            case TELNETTY_Q_WANTNO:
                opt->us = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_DONT; hcmd = TELNETTY_DONT;
                break;
            case TELNETTY_Q_WANTNO_OP:
                /* Symmetric to the peer-side WANTNO_OP branch above: we
                 * requested OFF then flipped to want ON. Re-issue WILL but
                 * don't fire the user-facing settled event yet. */
                if (telnetty_send_negotiate_raw(ctx, TELNETTY_WILL, option) < 0) return -1;
                opt->us = TELNETTY_Q_WANTYES;
                telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_US);
                break;
            case TELNETTY_Q_WANTYES:
            case TELNETTY_Q_WANTYES_OP:
                opt->us = TELNETTY_Q_NO;
                fire = 1; ev = TELNETTY_EVENT_DONT;
                break;
            }
            break;
        }

        if (fire) {
            telnetty_event_option_t event_data = { option };
            telnetty_event_data_union_t event = { .option = event_data };
            telnetty_fire_event(ctx, ev, &event);
            if (opt->handler)
                opt->handler(ctx, option, hcmd, opt->user_data);
            ctx->stats.options_negotiated++;
        }

        /* Clear the pending deadline whenever both sides have settled to
         * a terminal state (NO or YES). WANT* stays uncleared and can time
         * out on the next tick. */
        {
            uint8_t us = opt->us, him = opt->him;
            int us_pending  = (us  == TELNETTY_Q_WANTYES || us  == TELNETTY_Q_WANTNO ||
                               us  == TELNETTY_Q_WANTYES_OP || us  == TELNETTY_Q_WANTNO_OP);
            int him_pending = (him == TELNETTY_Q_WANTYES || him == TELNETTY_Q_WANTNO ||
                               him == TELNETTY_Q_WANTYES_OP || him == TELNETTY_Q_WANTNO_OP);
            if (!us_pending && !him_pending) opt->deadline_ms = 0;
        }
        telnetty__option_observe(ctx, option);
        return 1;
    }
    
    /* Handle subnegotiation. First data byte is the option code (RFC 855). */
    if (ctx->state == TELNETTY_STATE_SUBNEG) {
        if (byte == TELNETTY_IAC) {
            ctx->state = TELNETTY_STATE_SUBNEG_IAC;
        } else if (!ctx->sb_got_option) {
            /* First SB byte = option; store separately, not in payload. */
            ctx->current_option = byte;
            ctx->sb_got_option = 1;
        } else if (ctx->sb_length >= telnetty__sb_cap(ctx)) {
            telnetty__discard_sb(ctx, TELNETTY_ERR_SB_OVERFLOW, "SB payload exceeds cap");
        } else if (telnetty_buffer_append(ctx->sb_buffer, &byte, 1) != 1) {
            telnetty__discard_sb(ctx, TELNETTY_ERR_ALLOC, "SB buffer append failed");
            return -1;
        } else {
            ctx->sb_length++;
        }
        return 1;
    }

    if (ctx->state == TELNETTY_STATE_SUBNEG_DISCARD) {
        if (byte == TELNETTY_IAC) ctx->state = TELNETTY_STATE_SUBNEG_DISCARD_IAC;
        return 1;
    }
    if (ctx->state == TELNETTY_STATE_SUBNEG_DISCARD_IAC) {
        ctx->state = byte == TELNETTY_SE ? TELNETTY_STATE_DATA : TELNETTY_STATE_SUBNEG_DISCARD;
        return 1;
    }
    if (ctx->state == TELNETTY_STATE_SUBNEG_IAC) {
        if (byte == TELNETTY_SE && !ctx->sb_got_option) {
            ctx->state = TELNETTY_STATE_DATA;
            telnetty_report_error(ctx, TELNETTY_ERR_PROTOCOL, "SB missing option");
            return 1;
        }
        if (byte == TELNETTY_SE) {
            /* End of subnegotiation */
            uint8_t option = ctx->current_option;
            ctx->state = TELNETTY_STATE_DATA;

            /* Fire subnegotiation event (payload excludes option byte).
             * Guard against NULL buffer data when the payload was empty. */
            const uint8_t* sb_data = ctx->sb_buffer && ctx->sb_buffer->data
                ? ctx->sb_buffer->data
                : (const uint8_t*)"";
            telnetty_event_subnegotiation_t event_data = {
                option, sb_data, ctx->sb_length
            };
            telnetty_event_data_union_t event = { .sub = event_data };
            telnetty_fire_event(ctx, TELNETTY_EVENT_SB, &event);

            telnetty_option_t* opt = ctx->options[option];
            if (opt && opt->sb_handler) {
                opt->sb_handler(ctx, option, sb_data, ctx->sb_length,
                                opt->user_data);
            }

            /* Post-handler observation; getters now reflect the option handler.
             * Like SB, payload is borrowed until callback returns. */
            telnetty__option_observe(ctx, option);
            telnetty_fire_event(ctx, TELNETTY_EVENT_SE, &event);

            /* Reset subnegotiation buffer */
            telnetty_buffer_reset(ctx->sb_buffer);
            ctx->sb_length = 0;
            ctx->current_option = 0;
            ctx->sb_got_option = 0;
            ctx->stats.subnegotiations++;
        } else if (byte == TELNETTY_IAC) {
            /* Escaped IAC inside SB — append one 0xFF byte. */
            if (!ctx->sb_got_option) {
                telnetty__discard_sb(ctx, TELNETTY_ERR_PROTOCOL, "SB missing option");
            } else if (ctx->sb_length >= telnetty__sb_cap(ctx)) {
                telnetty__discard_sb(ctx, TELNETTY_ERR_SB_OVERFLOW, "SB payload exceeds cap");
            } else if (telnetty_buffer_append(ctx->sb_buffer, &byte, 1) != 1) {
                telnetty__discard_sb(ctx, TELNETTY_ERR_ALLOC, "SB buffer append failed");
                return -1;
            } else {
                ctx->sb_length++;
                ctx->state = TELNETTY_STATE_SUBNEG;
            }
        } else {
            telnetty__discard_sb(ctx, TELNETTY_ERR_PROTOCOL,
                                 "IAC followed by non-SE / non-IAC inside SB");
        }
        return 1;
    }
    
    /* Should not reach here */
    return -1;
}

/* Plain output is transactional: account for every escaped IAC and all
 * framing bytes before changing the queue. Caller data must not alias it. */
static TELNETTY_UNUSED int telnetty__plain_frame(telnetty_context_t* ctx,
    const uint8_t* data, size_t length, bool sb, uint8_t option) {
    telnetty_buffer_t* b = ctx->out_buffer;
    size_t overhead = sb ? 5u : 0u;
    if (!b || ctx->out_failed || length > (size_t)INT_MAX) return -1;
    size_t limit = telnetty__buffer_limit(b);
    if (length > limit || overhead > limit - length ||
        b->length > limit - length - overhead) return -1;
    size_t wire = length + overhead;
    if (wire > (size_t)INT_MAX) return -1;
    size_t budget = limit - b->length;
    /* Keep the common plain text path as one memchr and one append. */
    const uint8_t* iac = length ? (const uint8_t*)memchr(data, TELNETTY_IAC, length) : NULL;
    if (!sb && !iac) {
        if (telnetty_out_write(ctx, data, length) != (int)length) return -1;
        ctx->stats.bytes_sent += length;
        return (int)length;
    }
    /* If the existing allocation and queue budget cover the worst case,
     * encode once without a counting pass. Otherwise measure the exact
     * reservation before writing a single byte. */
    const uint8_t* first_iac = iac;
    bool worst_fits = iac && b->length <= b->size &&
        wire <= b->size - b->length && length <= b->size - b->length - wire &&
        length <= budget - wire && length <= (size_t)INT_MAX - wire;
    if (!worst_fits) {
        while (iac) {
            if (wire >= budget || wire == (size_t)INT_MAX) return -1;
            ++wire;
            size_t at = (size_t)(iac - data) + 1;
            iac = at < length ? (const uint8_t*)memchr(data + at, TELNETTY_IAC, length - at) : NULL;
        }
        size_t need = b->length + wire;
        if (need > b->size) {
            size_t cap = b->size ? b->size : TELNETTY_INITIAL_BUFFER_SIZE;
            if (cap > limit) cap = limit;
            while (cap < need) {
                if (cap > limit / 2u) {
                    cap = limit;
                    break;
                }
                cap *= 2u;
            }
            if (cap < need || telnetty_buffer_reserve(b, cap) < 0) return -1;
        }
    }
    uint8_t* dst = b->data + b->length;
    if (sb) {
        *dst++ = TELNETTY_IAC;
        *dst++ = TELNETTY_SB;
        *dst++ = option;
    }
    size_t at = 0;
    while (at < length) {
        const uint8_t* next = at == 0 ? first_iac :
            (const uint8_t*)memchr(data + at, TELNETTY_IAC, length - at);
        size_t run = next ? (size_t)(next - (data + at)) : length - at;
        if (run) {
            memcpy(dst, data + at, run);
            dst += run;
            at += run;
        }
        if (next) {
            *dst++ = TELNETTY_IAC;
            *dst++ = TELNETTY_IAC;
            ++at;
        }
    }
    if (sb) {
        *dst++ = TELNETTY_IAC;
        *dst++ = TELNETTY_SE;
    }
    wire = (size_t)(dst - (b->data + b->length));
    b->length += wire;
    telnetty__out_sync(ctx);
    ctx->stats.bytes_sent += wire;
    return (int)wire;
}

static TELNETTY_UNUSED int telnetty__send_encoded(
    telnetty_context_t* ctx,
    const uint8_t* TELNETTY_RESTRICT data,
    size_t length
) {
    if (!ctx || (!data && length) || length > (size_t)INT_MAX / 2u || ctx->out_failed) return -1;
    if (!length) return 0;
    if (!ctx->out_hook) return telnetty__plain_frame(ctx, data, length, false, 0);

    /* Filtered output: a failed filter cannot be retried in the same stream. */
    const uint8_t* ptr = data;
    size_t remaining = length;
    int sent = 0;
    
    while (remaining > 0) {
        const uint8_t* iac = (const uint8_t*)memchr(ptr, TELNETTY_IAC, remaining);
        
        if (iac) {
            /* Send data before IAC */
            size_t before_iac = iac - ptr;
            if (before_iac > 0) {
                if (telnetty_out_write(ctx, ptr, before_iac) < 0) {
                    return -1;
                }
                sent += before_iac;
            }
            
            /* Send escaped IAC */
            uint8_t escaped_iac[2] = { TELNETTY_IAC, TELNETTY_IAC };
            if (telnetty_out_write(ctx, escaped_iac, 2) < 0) {
                return -1;
            }
            sent += 2;
            
            ptr = iac + 1;
            remaining -= (before_iac + 1);
        } else {
            /* Send remaining data */
            if (telnetty_out_write(ctx, ptr, remaining) < 0) {
                return -1;
            }
            sent += remaining;
            break;
        }
    }
    
    ctx->stats.bytes_sent += sent;
    
    return sent;
}

static TELNETTY_UNUSED int telnetty_send_command(telnetty_context_t* ctx, uint8_t command) {
    if (!ctx) return -1;
    
    uint8_t sequence[2] = { TELNETTY_IAC, command };
    
    int rc = telnetty_out_write(ctx, sequence, 2);
    if (ctx->out_app_limit) telnetty__flow_refresh(ctx);
    if (rc < 0) return -1;
    
    ctx->stats.bytes_sent += 2;
    
    return 0;
}

/* RFC 1143 initiator — only emit IAC when state changes. */
static TELNETTY_UNUSED int telnetty_send_option(
    telnetty_context_t* ctx,
    uint8_t command,
    uint8_t option
) {
    if (!ctx) return -1;

    /* PROXY mode: pass-through */
    if (ctx->config.flags & TELNETTY_FLAG_PROXY) {
        if (telnetty_send_negotiate_raw(ctx, command, option) < 0) return -1;
        return 0;
    }

    telnetty_option_t* opt = telnetty_ensure_option(ctx, option);
    if (!opt) return -1;

    switch (command) {
    case TELNETTY_WILL:
        /* Initiating WILL implies we support local enable. */
        opt->support_us = 1;
        switch (opt->us) {
        case TELNETTY_Q_NO:
            if (telnetty_send_negotiate_raw(ctx, TELNETTY_WILL, option) < 0) return -1;
            opt->us = TELNETTY_Q_WANTYES;
            telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_US);
            break;
        case TELNETTY_Q_YES:
            /* already enabled */
            break;
        case TELNETTY_Q_WANTNO:
            opt->us = TELNETTY_Q_WANTNO_OP;
            break;
        case TELNETTY_Q_WANTYES:
            break;
        case TELNETTY_Q_WANTYES_OP:
            opt->us = TELNETTY_Q_WANTYES;
            break;
        case TELNETTY_Q_WANTNO_OP:
            break;
        }
        break;

    case TELNETTY_WONT:
        switch (opt->us) {
        case TELNETTY_Q_YES:
            if (telnetty_send_negotiate_raw(ctx, TELNETTY_WONT, option) < 0) return -1;
            opt->us = TELNETTY_Q_WANTNO;
            telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_US);
            break;
        case TELNETTY_Q_NO:
            break;
        case TELNETTY_Q_WANTYES:
            opt->us = TELNETTY_Q_WANTYES_OP;
            break;
        case TELNETTY_Q_WANTNO:
            break;
        case TELNETTY_Q_WANTNO_OP:
            opt->us = TELNETTY_Q_WANTNO;
            break;
        case TELNETTY_Q_WANTYES_OP:
            break;
        }
        break;

    case TELNETTY_DO:
        opt->support_him = 1;
        switch (opt->him) {
        case TELNETTY_Q_NO:
            if (telnetty_send_negotiate_raw(ctx, TELNETTY_DO, option) < 0) return -1;
            opt->him = TELNETTY_Q_WANTYES;
            telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_HIM);
            break;
        case TELNETTY_Q_YES:
            break;
        case TELNETTY_Q_WANTNO:
            opt->him = TELNETTY_Q_WANTNO_OP;
            break;
        case TELNETTY_Q_WANTYES:
            break;
        case TELNETTY_Q_WANTYES_OP:
            opt->him = TELNETTY_Q_WANTYES;
            break;
        case TELNETTY_Q_WANTNO_OP:
            break;
        }
        break;

    case TELNETTY_DONT:
        switch (opt->him) {
        case TELNETTY_Q_YES:
            if (telnetty_send_negotiate_raw(ctx, TELNETTY_DONT, option) < 0) return -1;
            opt->him = TELNETTY_Q_WANTNO;
            telnetty__reply_mint(ctx,opt,TELNETTY__REPLY_HIM);
            break;
        case TELNETTY_Q_NO:
            break;
        case TELNETTY_Q_WANTYES:
            opt->him = TELNETTY_Q_WANTYES_OP;
            break;
        case TELNETTY_Q_WANTNO:
            break;
        case TELNETTY_Q_WANTNO_OP:
            opt->him = TELNETTY_Q_WANTNO;
            break;
        case TELNETTY_Q_WANTYES_OP:
            break;
        }
        break;

    default:
        if (telnetty_send_negotiate_raw(ctx, command, option) < 0) return -1;
        break;
    }

    /* Stamp a deadline whenever either side is now mid-negotiation (WANT*)
     * and no deadline is set. Idempotent: an already-pending option keeps
     * its earlier deadline until it settles. Before the first tick the
     * clock is unknown, so telnetty_tick stamps those on its first call. */
    if (ctx->negotiation_timeout_ms && !opt->deadline_ms && ctx->clock_started) {
        uint8_t us = opt->us, him = opt->him;
        int us_pending  = (us  == TELNETTY_Q_WANTYES || us  == TELNETTY_Q_WANTNO ||
                           us  == TELNETTY_Q_WANTYES_OP || us  == TELNETTY_Q_WANTNO_OP);
        int him_pending = (him == TELNETTY_Q_WANTYES || him == TELNETTY_Q_WANTNO ||
                           him == TELNETTY_Q_WANTYES_OP || him == TELNETTY_Q_WANTNO_OP);
        if (us_pending || him_pending) {
            opt->deadline_ms = telnetty__deadline(ctx->now_ms,ctx->negotiation_timeout_ms);
        }
    }

    telnetty__option_observe(ctx, option);
    return 0;
}

static TELNETTY_UNUSED int telnetty__sb_encoded(
    telnetty_context_t* ctx,
    uint8_t option,
    const uint8_t* data,
    size_t length
) {
    if (!ctx || (!data && length) || length > TELNETTY_MAX_SB_LENGTH || ctx->out_failed) return -1;
    if (!ctx->out_hook)
        return telnetty__plain_frame(ctx, data, length, true, option) < 0 ? -1 : 0;

    /* Start subnegotiation */
    uint8_t start[3] = { TELNETTY_IAC, TELNETTY_SB, option };
    if (telnetty_out_write(ctx, start, 3) < 0) {
        return -1;
    }
    
    /* Send data with IAC escaping */
    if (telnetty__send_encoded(ctx, data, length) < 0) {
        return -1;
    }
    
    /* End subnegotiation */
    uint8_t end[2] = { TELNETTY_IAC, TELNETTY_SE };
    if (telnetty_out_write(ctx, end, 2) < 0) {
        return -1;
    }
    
    ctx->stats.bytes_sent += 5; /* IAC+SB+opt + IAC+SE */
    
    return 0;
}

/* Exact plain-wire size; only on admission failure (not the hot path). */
static inline size_t telnetty__wire_needed(const uint8_t* data, size_t length, bool sb) {
    size_t n = length + (sb ? 5u : 0u);
    while (length) {
        const uint8_t* iac = (const uint8_t*)memchr(data, TELNETTY_IAC, length);
        if (!iac) break;
        size_t step = (size_t)(iac - data) + 1u;
        ++n; data += step; length -= step;
    }
    return n;
}

/* The legacy result counts escaped bytes before filtering, not wire bytes.
 * Keep it alongside the typed result rather than changing its contract. */
static TELNETTY_UNUSED telnetty_output_result_t telnetty__send_admitted(
    telnetty_context_t* ctx, const uint8_t* data, size_t length, bool sb,
    uint8_t option, telnetty_output_class_t cls, int* legacy) {
    telnetty_output_result_t r = { TELNETTY_OUTPUT_INVALID, 0, 0 };
    *legacy = -1;
    if (!ctx || !ctx->out_buffer || (!data && length) ||
        length > (size_t)INT_MAX / 2u - 5u ||
        (sb && length > TELNETTY_MAX_SB_LENGTH) ||
        (cls != TELNETTY_OUTPUT_APPLICATION && cls != TELNETTY_OUTPUT_PROTOCOL)) return r;
    if (ctx->out_failed) { r.status = TELNETTY_OUTPUT_FATAL; return r; }
    if (ctx->out_submit) return r;
    if (!sb && !length) { r.status = TELNETTY_OUTPUT_OK; *legacy = 0; return r; }

    telnetty_buffer_t* b = ctx->out_buffer;
    bool app = ctx->out_app_limit && cls == TELNETTY_OUTPUT_APPLICATION;
    size_t cap = app ? ctx->out_app_limit :
        (ctx->out_drain ? ctx->out_pending_limit : telnetty__buffer_limit(b));
    size_t pending = telnetty_output_pending(ctx);
    size_t credit = pending < cap ? cap - pending : 0;
    size_t before = b->length, saved = b->limit;
    bool blocked = (app && ctx->out_paused) || !credit;

    if (ctx->out_frame_hook && !blocked) {
        telnetty__out_verify(ctx);
        size_t encoded = 0;
        r = ctx->out_frame_hook(ctx, data, length,
            sb ? TELNETTY__FRAME_SB : TELNETTY__FRAME_DATA,
            option, credit, cap, &encoded);
        if (r.status == TELNETTY_OUTPUT_OK) {
            ctx->stats.bytes_sent += encoded;
            *legacy = sb ? 0 : (int)encoded;
        } else if (r.status == TELNETTY_OUTPUT_FATAL) {
            ctx->out_failed = true;
        }
        telnetty__out_sync(ctx);
        if (ctx->out_app_limit) telnetty__flow_refresh(ctx);
        return r;
    }

    /* A filtered frame cannot predict its wire size. Scope the actual
     * append budget so even a failed filter cannot consume the reserve. */
    if (!blocked) {
        if (app) b->limit = before + credit;
        int rc = sb ? telnetty__sb_encoded(ctx, option, data, length) :
            telnetty__send_encoded(ctx, data, length);
        if (app) b->limit = saved;
        if (rc >= 0) {
            r.status = TELNETTY_OUTPUT_OK;
            r.wire_bytes = b->length - before;
            *legacy = rc;
        } else if (ctx->out_failed) {
            r.status = TELNETTY_OUTPUT_FATAL;
        } else if (!ctx->out_hook) {
            size_t need = length > cap ? length : telnetty__wire_needed(data,length,sb);
            if (need > cap) r.status = TELNETTY_OUTPUT_TOO_LARGE;
            else if (need > credit) { r.status = TELNETTY_OUTPUT_WOULD_BLOCK; r.needed = need; }
            else r.status = TELNETTY_OUTPUT_NO_MEMORY;
        } else {
            /* No retry following any attempted stateful filter write. */
            ctx->out_failed = true;
            r.status = TELNETTY_OUTPUT_FATAL;
        }
    } else {
        size_t need = ctx->out_hook ? 1u :
            (length > cap ? length : telnetty__wire_needed(data,length,sb));
        if (need > cap) r.status = TELNETTY_OUTPUT_TOO_LARGE;
        else { r.status = TELNETTY_OUTPUT_WOULD_BLOCK; r.needed = need; }
    }
    if (ctx->out_app_limit) telnetty__flow_refresh(ctx);
    return r;
}

static TELNETTY_UNUSED telnetty_output_result_t telnetty_output_send(
    telnetty_context_t* ctx, const uint8_t* data, size_t length) {
    int rc;
    return telnetty__send_admitted(ctx,data,length,false,0,TELNETTY_OUTPUT_APPLICATION,&rc);
}
static TELNETTY_UNUSED telnetty_output_result_t telnetty_output_send_sb(
    telnetty_context_t* ctx, uint8_t option, const uint8_t* data, size_t length,
    telnetty_output_class_t cls) {
    int rc;
    return telnetty__send_admitted(ctx,data,length,true,option,cls,&rc);
}
static TELNETTY_UNUSED int telnetty_send(telnetty_context_t* ctx,
    const uint8_t* TELNETTY_RESTRICT data, size_t length) {
    if (ctx && ctx->out_submit) {
        telnetty_submit_result_t r = telnetty_output_submit(ctx,data,length);
        return r.status == TELNETTY_OUTPUT_OK ? (int)r.encoded_bytes : -1;
    }
    if (!ctx || (!ctx->out_app_limit && !(ctx->out_drain && ctx->out_frame_hook))) return telnetty__send_encoded(ctx,data,length);
    int rc;
    (void)telnetty__send_admitted(ctx,data,length,false,0,TELNETTY_OUTPUT_APPLICATION,&rc);
    return rc;
}
/* Legacy subnegotiations are protocol traffic. Bulk application SB must
 * use the class-aware API to honor the reserve. */
static TELNETTY_UNUSED int telnetty_send_subnegotiation(telnetty_context_t* ctx,
    uint8_t option, const uint8_t* data, size_t length) {
    if (ctx && ctx->out_submit)
        return telnetty_output_submit_sb(ctx,option,data,length,TELNETTY_OUTPUT_PROTOCOL).status ==
            TELNETTY_OUTPUT_OK ? 0 : -1;
    if (!ctx || (!ctx->out_app_limit && !(ctx->out_drain && ctx->out_frame_hook))) return telnetty__sb_encoded(ctx,option,data,length);
    int rc;
    (void)telnetty__send_admitted(ctx,data,length,true,option,TELNETTY_OUTPUT_PROTOCOL,&rc);
    return rc;
}

/* Legacy bulk helpers retain their int result while sharing the app lane. */
static TELNETTY_UNUSED int telnetty__send_application_sb(telnetty_context_t* ctx,
    uint8_t option, const uint8_t* data, size_t length) {
    if (ctx && ctx->out_submit)
        return telnetty_output_submit_sb(ctx,option,data,length,TELNETTY_OUTPUT_APPLICATION).status ==
            TELNETTY_OUTPUT_OK ? 0 : -1;
    if (!ctx || (!ctx->out_app_limit && !(ctx->out_drain && ctx->out_frame_hook))) return telnetty__sb_encoded(ctx,option,data,length);
    return telnetty_output_send_sb(ctx,option,data,length,TELNETTY_OUTPUT_APPLICATION).status ==
        TELNETTY_OUTPUT_OK ? 0 : -1;
}

static TELNETTY_UNUSED int telnetty_register_option(
    telnetty_context_t* ctx,
    uint8_t option,
    telnetty_option_handler_t handler,
    void* user_data
) {
    if (!ctx) return -1;

    telnetty_option_t* opt = telnetty_ensure_option(ctx, option);
    if (!opt) return -1;

    opt->handler = handler;
    /* Never clobber an owned user_data (installed via
     * telnetty_option_set_user_data with a freer) — that would silently leak
     * the previous payload and drop its destructor. Callers that want to
     * replace ownership must go through telnetty_option_set_user_data. */
    if (user_data && !opt->user_data)
        opt->user_data = user_data;
    return 0;
}

static TELNETTY_UNUSED int telnetty_register_sb_handler(
    telnetty_context_t* ctx,
    uint8_t option,
    telnetty_sb_handler_t handler,
    void* user_data
) {
    if (!ctx) return -1;

    telnetty_option_t* opt = telnetty_ensure_option(ctx, option);
    if (!opt) return -1;

    opt->sb_handler = handler;
    if (user_data && !opt->user_data)
        opt->user_data = user_data;
    return 0;
}

static inline void telnetty__output_budget(telnetty_context_t* ctx) {
    size_t detached = ctx->out_drain->length - ctx->out_drain->offset;
    ctx->out_buffer->flags |= TELNETTY_BUFFER_FLAG_LIMITED;
    ctx->out_buffer->limit = ctx->out_pending_limit - detached;
}
static TELNETTY_UNUSED int telnetty_output_enable(telnetty_context_t* ctx,
    size_t max_pending, size_t initial_spare) {
    if (!ctx || !ctx->out_buffer || ctx->out_drain || ctx->out_failed ||
        ctx->out_buffer->offset) return -1;
    if (!max_pending) max_pending = TELNETTY_MAX_BUFFER_SIZE;
    if (!max_pending || max_pending > TELNETTY_MAX_BUFFER_SIZE ||
        ctx->out_buffer->length > max_pending || initial_spare > max_pending) return -1;
    if (!initial_spare) initial_spare = max_pending < TELNETTY_SMALL_BUFFER_SIZE ?
        max_pending : TELNETTY_SMALL_BUFFER_SIZE;
    telnetty_buffer_t* spare = telnetty_buffer_create(initial_spare);
    if (!spare) return -1;
    ctx->out_drain = spare;
    ctx->out_pending_limit = max_pending;
    telnetty__output_budget(ctx);
    return 0;
}
static TELNETTY_UNUSED telnetty_buffer_t* telnetty__borrow_buffer(uint8_t* data, size_t n) {
    telnetty_buffer_t* b = (telnetty_buffer_t*)TELNETTY_MALLOC(sizeof(*b));
    if (!b) return NULL;
    memset(b, 0, sizeof(*b));
    b->data = data; b->size = n; b->flags = TELNETTY_BUFFER_FLAG_STATIC;
    return b;
}
static TELNETTY_UNUSED telnetty_context_t* telnetty_create_fixed(
    telnetty_event_callback_t event_cb, void* user_data,
    uint8_t* out_a, uint8_t* out_b, size_t out_capacity, uint8_t* sb, size_t sb_capacity) {
    if (!out_a || !out_b || !sb || !out_capacity || !sb_capacity ||
        out_capacity > TELNETTY_MAX_BUFFER_SIZE || sb_capacity > TELNETTY_MAX_BUFFER_SIZE ||
        out_a == out_b || out_a == sb || out_b == sb) return NULL;
    telnetty_context_t* ctx = (telnetty_context_t*)TELNETTY_MALLOC(sizeof(*ctx));
    if (!ctx) return NULL;
    memset(ctx, 0, sizeof(*ctx));
    ctx->state = TELNETTY_STATE_DATA; ctx->event_cb = event_cb; ctx->user_data = user_data;
    ctx->out_buffer = telnetty__borrow_buffer(out_a, out_capacity);
    ctx->out_drain = telnetty__borrow_buffer(out_b, out_capacity);
    ctx->sb_buffer = telnetty__borrow_buffer(sb, sb_capacity);
    if (!ctx->out_buffer || !ctx->out_drain || !ctx->sb_buffer) {
        telnetty_destroy(ctx); return NULL;
    }
    ctx->config.max_buffer_size = out_capacity;
    ctx->config.initial_buffer_size = out_capacity;
    ctx->out_pending_limit = out_capacity;
    telnetty__output_budget(ctx);
    return ctx;
}
static TELNETTY_UNUSED size_t telnetty_output_pending(const telnetty_context_t* ctx) {
    if (!ctx || !ctx->out_buffer) return 0;
    return ctx->out_buffer->length + (ctx->out_drain ?
        ctx->out_drain->length - ctx->out_drain->offset : 0);
}
static TELNETTY_UNUSED size_t telnetty_output_credit(const telnetty_context_t* ctx) {
    if (!ctx || !ctx->out_buffer || ctx->out_failed) return 0;
    size_t limit = ctx->out_drain ? ctx->out_pending_limit : TELNETTY_MAX_BUFFER_SIZE;
    size_t pending = telnetty_output_pending(ctx);
    return pending < limit ? limit - pending : 0;
}
static TELNETTY_UNUSED size_t telnetty_output_application_credit(const telnetty_context_t* ctx) {
    if (!ctx || ctx->out_failed || ctx->out_paused) return 0;
    if (!ctx->out_app_limit) return telnetty_output_credit(ctx);
    size_t n = telnetty_output_pending(ctx);
    return n < ctx->out_app_limit ? ctx->out_app_limit - n : 0;
}
static TELNETTY_UNUSED void telnetty__flow_refresh(telnetty_context_t* ctx) {
    if (!ctx) return;
    if (!ctx->out_app_limit) { telnetty__submit_refresh(ctx,0); return; }
    unsigned events = 0;
    if (ctx->out_failed) {
        if (!ctx->out_failure_notified) {
            ctx->out_failure_notified = true;
            ctx->out_wait_wire = 0;
            events = TELNETTY_OUTPUT_FAILED;
        }
    } else {
        size_t pending = telnetty_output_pending(ctx);
        if (!ctx->out_paused && pending >= ctx->out_high) {
            ctx->out_paused = true;
            events |= TELNETTY_OUTPUT_HIGH;
        } else if (ctx->out_paused && pending <= ctx->out_low) {
            ctx->out_paused = false;
            events |= TELNETTY_OUTPUT_LOW;
        }
        if (ctx->out_wait_wire && !ctx->out_paused &&
            pending <= ctx->out_app_limit - ctx->out_wait_wire) {
            ctx->out_wait_wire = 0;
            events |= TELNETTY_OUTPUT_WRITABLE;
        }
    }
    telnetty__submit_refresh(ctx,0);
    if (events && ctx->out_flow_cb) ctx->out_flow_cb(ctx,events,ctx->out_flow_data);
}
static TELNETTY_UNUSED int telnetty_output_flow_configure(telnetty_context_t* ctx,
    size_t reserve, size_t high, size_t low, telnetty_output_flow_callback_t cb, void* user_data) {
    if (!ctx || !ctx->out_drain || ctx->out_app_limit || ctx->out_failed ||
        telnetty_output_pending(ctx) || reserve >= ctx->out_pending_limit ||
        high > ctx->out_pending_limit - reserve || low >= high) return -1;
    ctx->out_app_limit = ctx->out_pending_limit - reserve;
    ctx->out_high = high; ctx->out_low = low;
    ctx->out_flow_cb = cb; ctx->out_flow_data = user_data;
    return 0;
}
static TELNETTY_UNUSED int telnetty_output_arm(telnetty_context_t* ctx, size_t min_wire) {
    if (!ctx || !ctx->out_app_limit || !ctx->out_flow_cb || ctx->out_failed ||
        !min_wire || min_wire > ctx->out_app_limit || ctx->out_wait_wire) return -1;
    if (telnetty_output_application_credit(ctx) >= min_wire) return 1;
    ctx->out_wait_wire = min_wire;
    return 0;
}
static TELNETTY_UNUSED void telnetty_output_cancel_wait(telnetty_context_t* ctx) {
    if (ctx) ctx->out_wait_wire = 0;
}
static TELNETTY_UNUSED int telnetty_output_acquire(telnetty_context_t* ctx,
    telnetty_output_view_t* view) {
    if (!view) return -1;
    memset(view, 0, sizeof(*view));
    if (!ctx || !ctx->out_drain || ctx->out_failed) return -1;
    telnetty_buffer_t* d = ctx->out_drain;
    if (d->offset == d->length) {
        if (!ctx->out_buffer->length) return 0;
        telnetty_buffer_reset(d);
        ctx->out_drain = ctx->out_buffer;
        ctx->out_buffer = d; d = ctx->out_drain;
        if (++ctx->out_generation == 0) ++ctx->out_generation;
        telnetty__output_budget(ctx);
        telnetty__out_sync(ctx);
    }
    view->data = d->data + d->offset;
    view->length = d->length - d->offset;
    view->generation = ctx->out_generation;
    return 1;
}
static TELNETTY_UNUSED int telnetty_output_consume(telnetty_context_t* ctx,
    const telnetty_output_view_t* view, size_t written) {
    if (!ctx || !ctx->out_drain || !view) return -1;
    telnetty_buffer_t* d = ctx->out_drain;
    size_t remaining = d->length - d->offset;
    if (!remaining || view->generation != ctx->out_generation ||
        view->data != d->data + d->offset || view->length != remaining ||
        written > remaining) return -1;
    d->offset += written;
    if (d->offset == d->length) telnetty_buffer_reset(d);
    telnetty__output_budget(ctx);
    if (written && ctx->out_stall_ms) telnetty__output_progress(ctx,true);
    if (written && ctx->out_app_limit) telnetty__flow_refresh(ctx);
    return 0;
}

/* Logical records: a ring of [u32 encoded length, class, action, codec, flags]
 * followed by escaped TELNET bytes. No struct alignment/padding assumptions.
 * Keep a whole record charged until its flush/barrier completes. */
static inline size_t telnetty__submit_index(const telnetty__submit_queue_t* q, size_t off) {
    size_t tail = q->capacity - q->head;
    return off >= tail ? off - tail : q->head + off;
}
static inline void telnetty__submit_put(telnetty__submit_queue_t* q, size_t* at,
    const uint8_t* data, size_t n) {
    if (!n) return;
    size_t first = q->capacity - *at;
    if (first > n) first = n;
    memcpy(q->data + *at,data,first);
    if (n > first) memcpy(q->data,data + first,n - first);
    *at += first;
    if (*at == q->capacity) *at = n - first;
}
static inline void telnetty__submit_get(const telnetty__submit_queue_t* q,
    size_t at, uint8_t* data, size_t n) {
    size_t first = q->capacity - at;
    if (first > n) first = n;
    memcpy(data,q->data + at,first);
    if (n > first) memcpy(data + first,q->data,n - first);
}
static inline void telnetty__submit_header(telnetty__submit_queue_t* q,
    size_t* at, size_t n, uint8_t cls, uint8_t action, uint8_t codec, uint8_t flags) {
    uint32_t size = (uint32_t)n;
    uint8_t h[TELNETTY__SUBMIT_HEADER] = {
        (uint8_t)(size >> 24), (uint8_t)(size >> 16), (uint8_t)(size >> 8), (uint8_t)size,
        cls, action, codec, flags
    };
    telnetty__submit_put(q,at,h,sizeof(h));
}
static TELNETTY_UNUSED size_t telnetty_output_submit_pending(const telnetty_context_t* ctx) {
    return ctx && ctx->out_submit ? ctx->out_submit->used : 0;
}
static TELNETTY_UNUSED size_t telnetty_output_submit_credit(const telnetty_context_t* ctx,
    telnetty_output_class_t cls) {
    if (!ctx || !ctx->out_submit || ctx->out_failed ||
        (cls != TELNETTY_OUTPUT_APPLICATION && cls != TELNETTY_OUTPUT_PROTOCOL)) return 0;
    const telnetty__submit_queue_t* q = ctx->out_submit;
    size_t cap = cls == TELNETTY_OUTPUT_APPLICATION ? q->app_limit : q->capacity;
    return q->used < cap ? cap - q->used : 0;
}
static TELNETTY_UNUSED void telnetty__submit_refresh(telnetty_context_t* ctx, unsigned events) {
    telnetty__submit_queue_t* q = ctx->out_submit;
    if (!q) return;
    if (ctx->out_failed) {
        events = 0;
        q->wait_bytes = 0;
        if (!q->failed_notified) {
            q->failed_notified = true;
            events = TELNETTY_SUBMIT_FAILED;
        }
    } else if (q->wait_bytes &&
        telnetty_output_submit_credit(ctx,TELNETTY_OUTPUT_APPLICATION) >= q->wait_bytes) {
        q->wait_bytes = 0;
        events |= TELNETTY_SUBMIT_WRITABLE;
    }
    if (q->callback && events) q->callback(ctx,events,q->callback_data);
}
static TELNETTY_UNUSED int telnetty_output_submit_enable(telnetty_context_t* ctx,
    uint8_t* storage, size_t capacity, size_t reserve,
    telnetty_output_flow_callback_t cb, void* user_data) {
    if (!ctx || !ctx->out_drain || ctx->out_submit || ctx->out_hook ||
        ctx->out_frame_mirror || ctx->out_failed || telnetty_output_pending(ctx) ||
        ctx->out_app_limit < 8u || ctx->out_pending_limit - ctx->out_app_limit < 8u ||
        capacity > TELNETTY_MAX_BUFFER_SIZE || capacity > (size_t)INT_MAX ||
        capacity > UINT32_MAX || reserve < 2u * TELNETTY__SUBMIT_HEADER + 3u ||
        reserve >= capacity || capacity - reserve <= TELNETTY__SUBMIT_HEADER)
        return -1;
    telnetty__submit_queue_t* q = (telnetty__submit_queue_t*)TELNETTY_MALLOC(sizeof(*q));
    if (!q) return -1;
    memset(q,0,sizeof(*q));
    q->data = storage ? storage : (uint8_t*)TELNETTY_MALLOC(capacity);
    if (!q->data) { TELNETTY_FREE(q); return -1; }
    q->owned = !storage;
    q->capacity = capacity;
    q->app_limit = capacity - reserve;
    q->batch_limit = 1;
    q->callback = cb;
    q->callback_data = user_data;
    ctx->out_submit = q;
    return 0;
}
static TELNETTY_UNUSED int telnetty_output_submit_batch(telnetty_context_t* ctx,
    unsigned max_records) {
    if (!ctx || !ctx->out_submit || ctx->out_failed || max_records < 1u ||
        max_records > 64u || ctx->out_submit->used || telnetty_output_pending(ctx))
        return -1;
    ctx->out_submit->batch_limit = max_records;
    return 0;
}
static TELNETTY_UNUSED int telnetty_output_submit_arm(telnetty_context_t* ctx, size_t needed) {
    if (!ctx || !ctx->out_submit || ctx->out_failed || !needed ||
        !ctx->out_submit->callback || ctx->out_submit->wait_bytes ||
        needed > ctx->out_submit->app_limit) return -1;
    if (telnetty_output_submit_credit(ctx,TELNETTY_OUTPUT_APPLICATION) >= needed) return 1;
    ctx->out_submit->wait_bytes = needed;
    return 0;
}
static TELNETTY_UNUSED void telnetty_output_submit_cancel_wait(telnetty_context_t* ctx) {
    if (ctx && ctx->out_submit) ctx->out_submit->wait_bytes = 0;
}
static inline void telnetty__submit_commit(telnetty_context_t* ctx, size_t cost) {
    telnetty__submit_queue_t* q = ctx->out_submit;
    bool empty = !q->used;
    q->used += cost;
    telnetty__out_sync(ctx);
    telnetty__submit_refresh(ctx,empty ? (unsigned)TELNETTY_SUBMIT_WORK : 0u);
}
static TELNETTY_UNUSED telnetty_submit_result_t telnetty__submit_frame(
    telnetty_context_t* ctx, const uint8_t* data, size_t len,
    telnetty__frame_kind_t kind, uint8_t option, telnetty_output_class_t cls) {
    telnetty_submit_result_t r = {TELNETTY_OUTPUT_INVALID,0,0,0};
    if (!ctx || !ctx->out_submit || (!data && len) ||
        (cls != TELNETTY_OUTPUT_APPLICATION && cls != TELNETTY_OUTPUT_PROTOCOL) ||
        (kind == TELNETTY__FRAME_SB && len > TELNETTY_MAX_SB_LENGTH) ||
        len > (size_t)INT_MAX / 2u - 5u) return r;
    if (ctx->out_failed) { r.status = TELNETTY_OUTPUT_FATAL; return r; }
    bool sb = kind == TELNETTY__FRAME_SB;
    if (!sb && !len) { r.status = TELNETTY_OUTPUT_OK; return r; }
    telnetty__submit_queue_t* q = ctx->out_submit;
    size_t cap = cls == TELNETTY_OUTPUT_APPLICATION ? q->app_limit : q->capacity;
    if (len > cap - TELNETTY__SUBMIT_HEADER) { r.status = TELNETTY_OUTPUT_TOO_LARGE; return r; }
    size_t encoded = kind == TELNETTY__FRAME_RAW ? len : telnetty__wire_needed(data,len,sb);
    if (encoded > cap - TELNETTY__SUBMIT_HEADER) { r.status = TELNETTY_OUTPUT_TOO_LARGE; return r; }
    size_t cost = encoded + TELNETTY__SUBMIT_HEADER;
    if (cost > telnetty_output_submit_credit(ctx,cls)) {
        r.status = TELNETTY_OUTPUT_WOULD_BLOCK; r.needed = cost; return r;
    }
    telnetty__out_verify(ctx);
    size_t at = telnetty__submit_index(q,q->used);
    telnetty__submit_header(q,&at,encoded,(uint8_t)cls,TELNETTY__SUBMIT_BYTES,0,
        kind == TELNETTY__FRAME_DATA && cls == TELNETTY_OUTPUT_APPLICATION ? TELNETTY__SUBMIT_BATCHABLE : 0);
    if (sb) {
        const uint8_t h[] = {TELNETTY_IAC,TELNETTY_SB,option};
        telnetty__submit_put(q,&at,h,sizeof(h));
    }
    if (kind == TELNETTY__FRAME_RAW) telnetty__submit_put(q,&at,data,len);
    else {
        size_t left = len;
        while (left) {
            const uint8_t* iac = (const uint8_t*)memchr(data,TELNETTY_IAC,left);
            size_t run = iac ? (size_t)(iac-data) : left;
            telnetty__submit_put(q,&at,data,run);
            data += run; left -= run;
            if (iac) {
                const uint8_t pair[] = {TELNETTY_IAC,TELNETTY_IAC};
                telnetty__submit_put(q,&at,pair,sizeof(pair));
                ++data; --left;
            }
        }
    }
    if (sb) {
        const uint8_t tail[] = {TELNETTY_IAC,TELNETTY_SE};
        telnetty__submit_put(q,&at,tail,sizeof(tail));
    }
    if (kind != TELNETTY__FRAME_RAW) ctx->stats.bytes_sent += encoded;
    r.status = TELNETTY_OUTPUT_OK; r.input_bytes = len; r.encoded_bytes = encoded;
    telnetty__submit_commit(ctx,cost);
    return r;
}
static TELNETTY_UNUSED telnetty_submit_result_t telnetty_output_submit(telnetty_context_t* ctx,
    const uint8_t* data, size_t length) {
    return telnetty__submit_frame(ctx,data,length,TELNETTY__FRAME_DATA,0,TELNETTY_OUTPUT_APPLICATION);
}
static TELNETTY_UNUSED telnetty_submit_result_t telnetty_output_submit_sb(telnetty_context_t* ctx,
    uint8_t option, const uint8_t* data, size_t length, telnetty_output_class_t cls) {
    return telnetty__submit_frame(ctx,data,length,TELNETTY__FRAME_SB,option,cls);
}
/* The negotiated tail codec can differ from the live pump codec. Even if
 * START, DATA, FINISH, DATA, START arrive before any pump, order is explicit. */
static TELNETTY_UNUSED telnetty_submit_result_t telnetty__submit_transition(
    telnetty_context_t* ctx, uint8_t action, uint8_t codec, telnetty__submit_step_t step) {
    telnetty_submit_result_t r = {TELNETTY_OUTPUT_INVALID,0,0,0};
    if (!ctx || !ctx->out_submit || !codec || !step ||
        (action != TELNETTY__SUBMIT_START && action != TELNETTY__SUBMIT_FINISH)) return r;
    if (ctx->out_failed) { r.status = TELNETTY_OUTPUT_FATAL; return r; }
    telnetty__submit_queue_t* q = ctx->out_submit;
    if ((action == TELNETTY__SUBMIT_START && q->tail_codec == codec) ||
        (action == TELNETTY__SUBMIT_FINISH && q->tail_codec != codec)) {
        r.status = TELNETTY_OUTPUT_OK;
        return r;
    }
    if ((action == TELNETTY__SUBMIT_START && q->tail_codec) ||
        (q->step && q->step != step)) return r;
    if (telnetty_output_submit_credit(ctx,TELNETTY_OUTPUT_PROTOCOL) < TELNETTY__SUBMIT_HEADER) {
        r.status = TELNETTY_OUTPUT_WOULD_BLOCK; r.needed = TELNETTY__SUBMIT_HEADER; return r;
    }
    telnetty__out_verify(ctx);
    size_t at = telnetty__submit_index(q,q->used);
    telnetty__submit_header(q,&at,0,TELNETTY_OUTPUT_PROTOCOL,action,codec,0);
    q->step = step;
    q->tail_codec = action == TELNETTY__SUBMIT_START ? codec : 0;
    if (action == TELNETTY__SUBMIT_START) ctx->stats.bytes_sent += 5u;
    r.status = TELNETTY_OUTPUT_OK;
    telnetty__submit_commit(ctx,TELNETTY__SUBMIT_HEADER);
    return r;
}
/* Reserve destination space before mutating codec state. A modest initial
 * target and geometric growth keep uncongested tiny writes inexpensive. */
static inline size_t telnetty__submit_wire_room(telnetty_buffer_t* b,
    size_t credit, size_t minimum, size_t hint) {
    size_t room = b->size - b->length;
    if (room >= minimum) return room < credit ? room : credit;
    size_t request = hint < minimum ? minimum : hint;
    if (request > credit) request = credit;
    size_t limit = b->length + credit, need = b->length + request;
    size_t capacity = b->size ? b->size : minimum;
    while (capacity < need) {
        if (capacity > limit / 2u) { capacity = limit; break; }
        capacity *= 2u;
    }
    if (telnetty_buffer_reserve(b,capacity) < 0) return 0;
    room = b->size - b->length;
    return room < credit ? room : credit;
}
static TELNETTY_UNUSED telnetty_output_result_t telnetty_output_pump(telnetty_context_t* ctx) {
    telnetty_output_result_t r = {TELNETTY_OUTPUT_INVALID,0,0};
    if (!ctx || !ctx->out_submit) return r;
    if (ctx->out_failed) { r.status = TELNETTY_OUTPUT_FATAL; return r; }
    telnetty__out_verify(ctx);
    telnetty__submit_queue_t* q = ctx->out_submit;
    telnetty_buffer_t* b = ctx->out_buffer;
    size_t before = b->length;
    r.status = TELNETTY_OUTPUT_OK;
    while (q->used) {
        uint8_t h[TELNETTY__SUBMIT_HEADER];
        telnetty__submit_get(q,q->head,h,sizeof(h));
        size_t len = (size_t)(((uint32_t)h[0]<<24) | ((uint32_t)h[1]<<16) |
                     ((uint32_t)h[2]<<8) | (uint32_t)h[3]);
        uint8_t cls = h[4], action = h[5], codec = h[6];
        size_t cap = cls == TELNETTY_OUTPUT_APPLICATION ? ctx->out_app_limit : ctx->out_pending_limit;
        size_t pending = telnetty_output_pending(ctx);
        size_t credit = pending < cap ? cap - pending : 0;
        bool plain = action == TELNETTY__SUBMIT_BYTES && !q->active_codec;
        size_t minimum = plain ? 1u : (action == TELNETTY__SUBMIT_START ? 5u : 8u);
        if (credit < minimum) { r.status = TELNETTY_OUTPUT_WOULD_BLOCK; r.needed = minimum; break; }
        size_t pos = telnetty__submit_index(q,TELNETTY__SUBMIT_HEADER + q->cursor);
        size_t left = len - q->cursor;
        size_t run = q->capacity - pos;
        if (run > left) run = left;
        /* Decide once, even if a later pump resumes a partially emitted
         * flush. The next record must already exist; therefore skipping
         * a flush cannot leave an empty logical queue with hidden work. */
        if (!q->record_started) {
            q->record_started = true;
            q->skip_flush = false;
            size_t cost = len + TELNETTY__SUBMIT_HEADER;
            if (!plain && h[7] == TELNETTY__SUBMIT_BATCHABLE &&
                q->batch_count + 1u < q->batch_limit && q->used > cost) {
                uint8_t next[TELNETTY__SUBMIT_HEADER];
                telnetty__submit_get(q,telnetty__submit_index(q,cost),next,sizeof(next));
                q->skip_flush = next[7] == TELNETTY__SUBMIT_BATCHABLE;
            }
        }
        size_t done_in = 0, done_out = 0;
        bool done = false;
        if (plain) {
            size_t n = run < credit ? run : credit;
            if (n && telnetty_buffer_append(b,q->data + pos,n) < 0) {
                r.status = TELNETTY_OUTPUT_NO_MEMORY; break;
            }
            done_in = n;
            done = n == left;
        } else {
            /* Each deflate step has enough room to complete a flush marker
             * or make forward progress; accepted input remains in the ring. */
            size_t hint = left < 4064u ? left + 32u : 4096u;
            size_t room = telnetty__submit_wire_room(b,credit,minimum,hint);
            if (!room) { r.status = TELNETTY_OUTPUT_NO_MEMORY; break; }
            if (!q->step || (action == TELNETTY__SUBMIT_START && q->active_codec) ||
                (action == TELNETTY__SUBMIT_FINISH && q->active_codec != codec)) {
                r.status = TELNETTY_OUTPUT_FATAL; break;
            }
            r.status = q->step(ctx,action,
                action == TELNETTY__SUBMIT_BYTES ? q->active_codec : codec,
                run ? q->data + pos : NULL,run,run == left,!q->skip_flush,
                b->data + b->length,room,&done_in,&done_out,&done);
            if (r.status != TELNETTY_OUTPUT_OK) break;
            if (done_in > run || done_out > room || (done && done_in != left) ||
                (!done && !done_in && !done_out)) {
                r.status = TELNETTY_OUTPUT_FATAL; break;
            }
            b->length += done_out;
        }
        q->cursor += done_in;
        if (done) {
            if (action == TELNETTY__SUBMIT_START) q->active_codec = codec;
            if (action == TELNETTY__SUBMIT_FINISH) q->active_codec = 0;
            size_t cost = len + TELNETTY__SUBMIT_HEADER;
            q->head = telnetty__submit_index(q,cost);
            q->used -= cost;
            q->cursor = 0;
            q->batch_count = q->skip_flush ? q->batch_count + 1u : 0u;
            q->record_started = false;
            q->skip_flush = false;
        }
    }
    r.wire_bytes = b->length - before;
    if (r.status == TELNETTY_OUTPUT_FATAL) ctx->out_failed = true;
    telnetty__out_sync(ctx);
    telnetty__flow_refresh(ctx);
    if (r.status == TELNETTY_OUTPUT_FATAL)
        telnetty_report_error(ctx,TELNETTY_ERR_COMPRESSION,"logical output pump failed");
    return r;
}

static TELNETTY_UNUSED telnetty_buffer_t* telnetty_get_output_buffer(telnetty_context_t* ctx) {
    if (!ctx || ctx->out_drain) return NULL;
    return ctx->out_buffer;
}

static TELNETTY_UNUSED int telnetty_flush(telnetty_context_t* ctx) {
    if (!ctx || ctx->out_drain) return -1;
    
    /* Reset output buffer for next batch */
    telnetty_buffer_reset(ctx->out_buffer);
    
    return 0;
}

static TELNETTY_UNUSED int telnetty_get_stats(telnetty_context_t* ctx, telnetty_stats_t* stats) {
    if (!ctx || !stats) return -1;
    
    memcpy(stats, &ctx->stats, sizeof(telnetty_stats_t));
    
    return 0;
}

#endif /* TELNETTY_IMPLEMENTATION */

#ifdef __cplusplus
}
#endif

#endif /* TELNETTY_CORE_H */
