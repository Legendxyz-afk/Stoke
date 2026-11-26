/* src/server.c -- HTTP/1.1 + OpenAI-compatible endpoints. M6 rung A3.
 *
 * ▶▶▶ THE ENGINE IS REACHED ONLY THROUGH stoke.h. Not model.h, not sched.h, not
 * tok.h. That constraint is the reason the rung order puts the server before
 * the ABI freeze at A7: the only thing in this milestone that will exercise the
 * ABI hard enough to find out whether it is right is this file, and a server
 * that reached around the header would leave the ABI shipping having been used
 * by nothing. It has already paid for itself once -- `stoke_apply_chat_template`
 * exists because this file needed it and the header could not express a chat
 * request without it.
 *
 * tests/abi_isolation.sh enforces it mechanically, so the rule cannot decay
 * into a comment. http.h / json.h / net.h are NOT the engine -- they are this
 * server's own support code, built at A2 and A3 for exactly this caller.
 *
 * ▶▶ ONE THREAD, ONE LOOP, NOTHING BLOCKING. The loop owns both the sockets and
 * the model, so blocking on either starves the other: a recv() that waits stops
 * token generation for every other client, and so does a send() to one slow
 * reader. Every socket is non-blocking and net_wait() decides who is ready,
 * with a timeout the loop picks -- zero while the engine has work, longer while
 * it is idle so nothing burns a core waiting.
 *
 * ▶ THE MEMORY SHAPE, because it is the part with a sharp edge:
 *   - `prompt_ids` is BORROWED by the engine from submit until finish (stoke.h
 *     says so in capitals). Each connection therefore owns its own ids
 *     allocation for the whole life of its request. Nothing is shared.
 *   - Templating needs a buffer sized to stoke_chat_template_bound(), which is
 *     ~3x the message bytes. The HTTP layer caps a body at 1 MiB, so that is
 *     ~12 MB at worst -- and only ever ONE at a time, because templating is
 *     synchronous inside this single loop and the buffer is shrunk to the real
 *     id count immediately afterwards.
 */
/* ⚠ common.h FIRST, as everywhere in this project: on the Linux leg it defines
 * the feature-test macro that has to precede the first libc header, and it is
 * where va_list reaches buf_fmt below. Including it is NOT a breach of the
 * engine-isolation rule -- it carries fixed-width types and timing, not the
 * engine. tests/abi_isolation.sh states the rule exactly, and also checks that
 * this file never CALLS fatal(), which is the part that would matter. */
#include "common.h"

#include "stoke.h"

#include "http.h"
#include "json.h"
#include "net.h"

#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Well inside net.h's NET_WAIT_MAX, which is itself inside the Windows
 * FD_SETSIZE of 64. A number that cannot overflow select() is worth more than
 * a number that looks big. 24 until 2026-09-18: the listener is not polled
 * while no slot is free, so a 32-client sitting against a 32-slot llama-server
 * would have measured a 24-wide server plus an eight-deep accept queue. 48
 * covers that width with room, and the ceiling is now asserted, not quoted. */
#define MAX_CONNS 48
/* Two listeners at most: 127.0.0.1 and [::1] (open_listeners). */
#define MAX_LISTENERS 2
_Static_assert(MAX_CONNS + MAX_LISTENERS <= NET_WAIT_MAX,
               "conns + the listeners must fit one net_wait");

/* Requests the server stopped watching before the engine reported their
 * finish. Cancelled ones finish at the next step, so the table stays short;
 * see Server.orphans. */
#define MAX_ORPHANS (2 * MAX_CONNS)

#define IN_CAP_INITIAL 4096
#define IN_CAP_MAX     (HTTP_MAX_HEAD_BYTES + HTTP_MAX_BODY_BYTES)

/* A connection that has neither sent nor received anything for this long is
 * closed. Without it, opening MAX_CONNS sockets and saying nothing takes the
 * server off the air permanently -- and costs the client nothing. */
#define IDLE_TIMEOUT_SECS 60

/* What max_tokens means when a request leaves it out: OpenAI's two defaults,
 * one per endpoint (audit 2026-11-12, E-025). A chat runs to the end of the
 * context -- start_generation works that out per request, from the prompt it
 * has just measured -- and a legacy completion stops at 16 tokens. One 128 for
 * both cut every chat answer from a client that omits the field at 128 tokens,
 * with a finish_reason of "length" that reads like the model's own choice. */
#define COMPLETIONS_DEFAULT_MAX_TOKENS 16

/* OpenAI accepts up to four stop strings and so does this. A cap is a
 * refusal rather than an assertion: `stop` is client-supplied, and an
 * unbounded list is an unbounded per-token scan a client can ask for. */
#define STOP_MAX 4

/* An idle stream that says nothing gets closed by intermediaries -- 60 s is a
 * common proxy default, so the comment goes out well inside it. It is a
 * COMMENT (`: ping`) rather than an event precisely so no client can mistake
 * it for content: the SSE spec says a line starting with a colon is ignored. */
#define SSE_PING_MS_DEFAULT 15000

/* How much unread stream one connection may make this process hold before it
 * is disconnected. Sized so a normal reader never approaches it and a reader
 * that has stopped reading cannot buy memory indefinitely. */
#define SSE_MAX_PENDING_DEFAULT (256u * 1024u)

/* ---- a growable byte buffer, for building responses -------------------- */

typedef struct {
    char*  b;
    size_t len, cap;
    int    oom;
} Buf;

typedef enum {
    CONN_FREE = 0,
    CONN_READ,   /* accumulating a request                      */
    CONN_GEN,    /* submitted to the engine, generating         */
    CONN_WRITE,  /* whole response built, draining to the socket */
    CONN_STREAM, /* generating AND draining, one token at a time */
} ConnState;

typedef struct {
    ConnState state;
    NetSock   s;

    char*  in;
    size_t in_len, in_cap;

    /* ▶ ONE BUFFER, APPENDED TO, NOT REPLACED. A non-streamed response is
     * built once and drained once, which a fresh allocation per response
     * served fine. A stream appends after every token while the socket is
     * still draining the last one, so the buffer has to outlive any single
     * write and carry a read cursor into itself. */
    Buf    out;
    size_t out_sent;

    int keep_alive;

    /* the live request */
    uint64_t  req_id;
    uint32_t* prompt_ids; /* BORROWED by the engine while CONN_GEN/STREAM */
    uint32_t  n_prompt;
    uint32_t* gen;
    int32_t   n_gen, gen_cap;
    char      model[128]; /* echoed back; copied because `in` is reused */
    int64_t   created;    /* one timestamp for every chunk of one answer */

    /* ▶ /v1/completions and /v1/chat/completions are the SAME request with two
     * wire shapes: `text` against `message`/`delta`, `cmpl-` against
     * `chatcmpl-`, `text_completion` against `chat.completion`. A client that
     * reads delta.content off a completion chunk gets nothing, so the two are
     * asserted apart in the gate rather than assumed identical. */
    int is_completion;

    /* ---- stop strings (A6), consumer-side by design ----
     *
     * ▶▶ THE TAIL WINDOW IS A HOLD-BACK, NOT MERELY A SEARCH WINDOW, and that
     * is the whole difficulty. A stop string crosses token boundaries: "an I"
     * is the tail of one token and the whole of the next. Searching a window
     * finds it, but by then "an" has already gone out as a delta -- part of the
     * stop string leaked to the client. So emission is held back by
     * (longest stop string - 1) bytes while generating: those bytes cannot yet
     * be known not to begin a match. The bound is exact -- a match ending at
     * the newest byte starts at or after the previous emission limit -- and it
     * is why the window is that length and not a round number.
     *
     * `text` accumulates everything decoded, truncated at a match; the
     * non-streamed response is that buffer, and the streamed one is deltas cut
     * out of it. One accumulator for both, so a stop cannot behave differently
     * depending on how the client asked to be answered. */
    Buf    text;
    size_t text_emitted;
    char*  stops[STOP_MAX];
    size_t stop_len[STOP_MAX];
    int    n_stops;
    size_t hold;
    int    stopped;

    /* ---- streaming ---- */
    int  want_usage;  /* stream_options.include_usage                      */
    int  sent_role;   /* the role goes in the FIRST delta and nowhere else */
    int  stream_done; /* the [DONE] sentinel and the final chunk are in    */
    /* Bytes of a multi-byte character whose remaining bytes are still in a
     * token that has not been generated yet. See json_utf8_complete_prefix:
     * this vocabulary has all 256 single-byte ids, so one character really
     * can arrive as several tokens, and half a codepoint inside a JSON
     * string is a response the client cannot parse. Four bytes is the whole
     * of UTF-8; eight is room to be wrong in safely. */
    char   pend[8];
    size_t pend_len;
    double last_out_ms; /* for the heartbeat: when we last put bytes out */

    double last_active_ms;
} Conn;

typedef struct {
    stoke_engine* e;
    Conn          conns[MAX_CONNS];
    uint64_t      next_req_id;
    uint64_t      seed_salt; /* this start's, for unseeded sampling: start_salt */
    double        step_retry_at_ms; /* after an out-of-memory step: see
                                     * service_generation                 */
    double        oom_noted_ms;     /* when that was last logged          */
    int           completed;
    int           verbose;
    uint32_t      max_ctx;
    uint32_t      eos_id;
    int           ping_ms;
    size_t        max_pending;
    int           send_buffer;
    int           idle_secs;
    /* Bound to 127.0.0.1, so every legitimate client names this machine's
     * loopback in its Host header -- see refused_web_request(). */
    int           loopback_only;
    /* What /v1/models reports. Derived from the GGUF's filename, because that
     * is the only name this server actually has -- it serves one file and
     * never routes on the `model` field a client sends. */
    char          model_id[128];
    /* One reusable frame buffer for the whole server. Streaming builds a
     * complete SSE frame before it can chunk it (a chunk is prefixed by its
     * length), and a fresh allocation per token is a malloc on the hot path
     * for no reason -- the loop is single-threaded, so one is enough. */
    Buf           scratch;
    /* ▶ THE SCHEDULER FREES A REQUEST ONLY WHEN A POLL HAS REPORTED ITS FINISH
     * (or its id is resubmitted, which this server never does). A request
     * whose client went away -- a disconnect, Lorren's STOP, a stream dropped
     * past its pending cap -- is cancelled and its connection forgotten, so
     * nothing would ever poll it again: its id, its token record and its
     * output ring stayed in the engine for good (2026-11-25 audit, G-04). Its
     * id is kept here instead, and polled each turn until the engine reports
     * the finish, which is what releases it. */
    uint64_t      orphans[MAX_ORPHANS];
    int           n_orphans;
} Server;

/* ---- the buffer helpers ------------------------------------------------ */

static void buf_free(Buf* d) {
    free(d->b);
    d->b   = NULL;
    d->len = d->cap = 0;
    d->oom = 0;
}

static int buf_reserve(Buf* d, size_t extra) {
    if (d->oom) return 0;
    if (d->len + extra <= d->cap) return 1;
    size_t want = d->cap ? d->cap * 2 : 1024;
    while (want < d->len + extra) want *= 2;
    char* nb = (char*)realloc(d->b, want);
    if (!nb) {
        d->oom = 1;
        return 0;
    }
    d->b   = nb;
    d->cap = want;
    return 1;
}

static void buf_add(Buf* d, const char* s, size_t n) {
    if (!buf_reserve(d, n)) return;
    memcpy(d->b + d->len, s, n);
    d->len += n;
}

static void buf_str(Buf* d, const char* s) { buf_add(d, s, strlen(s)); }

static void buf_fmt(Buf* d, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char    tmp[512];
    int     n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) {
        buf_add(d, tmp, (size_t)n);
        return;
    }
    /* Longer than the stack window: reserve exactly and format again rather
     * than truncating, because a truncated JSON body is not a smaller answer,
     * it is an unparseable one. */
    if (!buf_reserve(d, (size_t)n + 1)) return;
    va_start(ap, fmt);
    vsnprintf(d->b + d->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    d->len += (size_t)n;
}

/* Appends `len` bytes of `s` as the INSIDE of a JSON string. */
static void buf_json_str(Buf* d, const char* s, size_t len) {
    i64 need = json_escape(s, len, NULL, 0);
    if (need < 0 || !buf_reserve(d, (size_t)need)) return;
    json_escape(s, len, d->b + d->len, (size_t)need);
    d->len += (size_t)need;
}

/* ---- connections -------------------------------------------------------- */

/* Hands a request the server will no longer poll to the orphan table. Called
 * for every id the server stops watching early, whether or not the cancel
 * found it live: one the engine finished in the last step but this server had
 * not yet polled is just as unreclaimed. A full table (MAX_ORPHANS requests
 * abandoned within one step) falls back to the old behaviour for the rest. */
static void orphan_add(Server* sv, uint64_t id) {
    if (sv->n_orphans < MAX_ORPHANS) sv->orphans[sv->n_orphans++] = id;
}

/* Polls every orphan once; drops the ones the engine has now released. Runs
 * after a step, which is when a cancel takes effect. */
static void reap_orphans(Server* sv) {
    uint32_t sink[256];
    for (int i = 0; i < sv->n_orphans;) {
        int32_t f = STOKE_FINISH_NONE;
        int32_t k = stoke_poll(sv->e, sv->orphans[i], sink, (int32_t)(sizeof sink / sizeof sink[0]),
                               &f);
        /* A finish means the poll drained it and the engine let it go; an
         * error means the engine no longer knows the id at all. Either way
         * there is nothing left to release. */
        if (k < 0 || f != STOKE_FINISH_NONE) {
            if (sv->verbose) {
                fprintf(stderr, "stoke serve: id=%llu released after its client "
                                "went away\n",
                        (unsigned long long)sv->orphans[i]);
            }
            sv->orphans[i] = sv->orphans[--sv->n_orphans];
            continue;
        }
        i++;
    }
}

static void conn_release_request(Server* sv, Conn* c) {
    /* Cancel before freeing: the engine BORROWS prompt_ids, so freeing them
     * while a request is still live is a use-after-free inside the scheduler,
     * on a path only a client disconnect reaches. */
    if (c->req_id) {
        stoke_cancel(sv->e, c->req_id);
        orphan_add(sv, c->req_id); /* or it is never released: G-04 */
        c->req_id = 0;
    }
    free(c->prompt_ids);
    c->prompt_ids = NULL;
    free(c->gen);
    c->gen    = NULL;
    c->n_gen  = 0;
    c->gen_cap = 0;
    c->n_prompt = 0;

    for (int i = 0; i < c->n_stops; i++) {
        free(c->stops[i]);
        c->stops[i] = NULL;
    }
    c->n_stops = 0;
    c->hold    = 0;
    c->stopped = 0;
    buf_free(&c->text);
    c->text_emitted = 0;
}

static void conn_close(Server* sv, Conn* c) {
    conn_release_request(sv, c);
    net_close(c->s);
    c->s = NET_INVALID_SOCK;
    free(c->in);
    buf_free(&c->out);
    memset(c, 0, sizeof *c);
    c->s     = NET_INVALID_SOCK;
    c->state = CONN_FREE;
}

/* Retires `n` bytes from the front of the input buffer, keeping whatever a
 * pipelining client already sent for the next request. */
static void conn_consume(Conn* c, size_t n) {
    if (n >= c->in_len) {
        c->in_len = 0;
        return;
    }
    memmove(c->in, c->in + n, c->in_len - n);
    c->in_len -= n;
}

/* ---- responses ---------------------------------------------------------- */

/* Drops whatever is already queued and starts the buffer over. Only a
 * complete-response path may do this: it is how a 500 replaces a half-built
 * body, and it is exactly wrong once a stream's head has gone out. */
static void conn_out_reset(Conn* c) {
    c->out.len  = 0;
    c->out.oom  = 0;
    c->out_sent = 0;
}

static void respond(Conn* c, int status, const char* content_type,
                    const char* body, size_t body_len) {
    conn_out_reset(c);
    Buf* h = &c->out;
    buf_fmt(h, "HTTP/1.1 %d %s\r\n", status, http_status_text(status));
    buf_fmt(h, "Content-Type: %s\r\n", content_type);
    buf_fmt(h, "Content-Length: %zu\r\n", body_len);
    buf_str(h, c->keep_alive ? "Connection: keep-alive\r\n"
                             : "Connection: close\r\n");
    buf_str(h, "\r\n");
    buf_add(h, body, body_len);

    if (h->oom) {
        /* Nothing can be sent, so send nothing and close. The request still
         * counts as answered when service_write drains this empty buffer --
         * see the note there; a client that gets a closed socket has had its
         * answer, badly. */
        conn_out_reset(c);
        c->keep_alive = 0;
    }
    c->state = CONN_WRITE;
}

/* The OpenAI error envelope. openai-python reads `error.message` and
 * `error.type` off a 4xx, so an error that is merely a status code with plain
 * text reaches the caller as an unhelpful exception. */
static void respond_error(Conn* c, int status, const char* type,
                          const char* message) {
    Buf b = {0};
    buf_str(&b, "{\"error\":{\"message\":\"");
    buf_json_str(&b, message, strlen(message));
    buf_str(&b, "\",\"type\":\"");
    buf_json_str(&b, type, strlen(type));
    buf_str(&b, "\",\"param\":null,\"code\":null}}\n");

    /* An error ends the connection. A client that sent something we could not
     * parse has, by definition, left us unsure where its next request begins. */
    c->keep_alive = 0;
    if (b.oom) {
        respond(c, status, "application/json", "{}", 2);
    } else {
        respond(c, status, "application/json", b.b, b.len);
    }
    buf_free(&b);
}

/* ---- server-sent events -------------------------------------------------
 *
 * ▶▶ CHUNKED, NOT Connection: close. A streamed body has no length when its
 * head goes out, and HTTP/1.1 offers exactly two ways to say so: chunked
 * framing, or close-delimited. Close-delimited is three lines shorter and
 * costs the connection -- every request would then pay a fresh TCP handshake,
 * including every request of the M0 benchmark harness, whose whole job is
 * measuring inter-token latency. Framing that distorts the instrument pointed
 * at it is not a saving. It is also what the real OpenAI API sends, and the
 * clients this milestone is graded against are its clients.
 *
 * ⚠ Inbound chunked is still refused with a 501 by src/http.c, and that is not
 * an inconsistency: a client sending it is a request we would have to buffer
 * and re-frame, while a server sending it is a body we already produce a piece
 * at a time.
 */

/* Rewinds the send cursor, moving anything unsent to the front. The common
 * case -- the socket kept up -- is a rewind with no copy at all. */
static void conn_out_compact(Conn* c) {
    if (c->out_sent == 0) return;
    if (c->out_sent >= c->out.len) {
        c->out.len  = 0;
        c->out_sent = 0;
        return;
    }
    memmove(c->out.b, c->out.b + c->out_sent, c->out.len - c->out_sent);
    c->out.len -= c->out_sent;
    c->out_sent = 0;
}

/* Queues one chunked-transfer chunk carrying `n` bytes. */
static void sse_chunk(Conn* c, const char* p, size_t n) {
    if (n == 0) return; /* a zero-length chunk ENDS the body; never by accident */
    conn_out_compact(c);
    buf_fmt(&c->out, "%zx\r\n", n);
    buf_add(&c->out, p, n);
    buf_str(&c->out, "\r\n");
    c->last_out_ms = now_ms();
}

static void sse_begin(Conn* c) {
    conn_out_reset(c);
    Buf* h = &c->out;
    buf_str(h, "HTTP/1.1 200 OK\r\n");
    buf_str(h, "Content-Type: text/event-stream\r\n");
    /* Both matter in front of a proxy: one stops it caching a stream, the
     * other stops it holding events back until it has "enough" of them. */
    buf_str(h, "Cache-Control: no-cache\r\n");
    buf_str(h, "X-Accel-Buffering: no\r\n");
    buf_str(h, "Transfer-Encoding: chunked\r\n");
    buf_str(h, c->keep_alive ? "Connection: keep-alive\r\n"
                             : "Connection: close\r\n");
    buf_str(h, "\r\n");
    c->last_out_ms = now_ms();
}

/* The terminating zero-length chunk. After this the body is over and the
 * connection is reusable. */
static void sse_finish_body(Conn* c) {
    conn_out_compact(c);
    buf_str(&c->out, "0\r\n\r\n");
    c->last_out_ms = now_ms();
}

/* ---- the chat endpoint -------------------------------------------------- */

/* ⚠ DROPPING THE END-OF-SEQUENCE ID IS THIS LAYER'S JOB AND tok.h SAYS SO.
 * stoke_poll reports every id the model generated, end-of-sequence included,
 * and detokenizing is the mechanical inverse of the vocab table -- so the stop
 * token comes back as the literal text "<|im_end|>". Whether a control token is
 * shown to an API client is a policy choice, and the policy for an
 * OpenAI-compatible endpoint is that it is not: `message.content` is the
 * assistant's words. consume_tokens() below is where that drop happens, for
 * both the streamed and the non-streamed path, because both now decode
 * incrementally -- see its note. */

static const char* finish_reason_of(int32_t finish) {
    switch (finish) {
        case STOKE_FINISH_MAX_TOKENS: return "length";
        case STOKE_FINISH_EOS: return "stop";
        /* Cancellation has no OpenAI spelling; "stop" is the honest one, since
         * from the client's side the answer simply ended. */
        default: return "stop";
    }
}

/* ---- the streamed shape of the same answer ------------------------------
 *
 * Every function here returns 1 to continue and 0 when the connection has been
 * closed under it -- the only failure any of them can hit is a buffer that
 * could not grow, and a stream missing a token is not a stream.
 */

/* The envelope every chunk of one response shares.
 *
 * ⚠ `created` is fixed when the request is accepted, not read per chunk. All
 * of OpenAI's chunks carry one timestamp, and a clock read per token would put
 * a field in the stream that changes for reasons the client cannot see. */
static void stream_envelope(Server* sv, Conn* c) {
    Buf* f = &sv->scratch;
    f->len = 0;
    f->oom = 0;
    buf_str(f, "data: ");
    buf_fmt(f, "{\"id\":\"%s-%llu\",\"object\":\"%s\",\"created\":%lld,\"model\":\"",
            c->is_completion ? "cmpl" : "chatcmpl",
            (unsigned long long)c->req_id,
            c->is_completion ? "text_completion" : "chat.completion.chunk",
            (long long)c->created);
    buf_json_str(f, c->model, strlen(c->model));
    buf_str(f, "\",");
}

static int stream_send_frame(Server* sv, Conn* c) {
    buf_str(&sv->scratch, "\n\n");
    if (sv->scratch.oom) {
        conn_close(sv, c);
        return 0;
    }
    sse_chunk(c, sv->scratch.b, sv->scratch.len);
    return 1;
}

/* One content delta.
 *
 * ▶ THE ROLE RIDES ON THE FIRST CONTENT CHUNK rather than in a chunk of its
 * own. openai-python accepts either -- it merges deltas -- but a role-only
 * chunk is one more SSE event, and the M0 harness counts events to derive
 * inter-token latency. A chunk carrying no token would land in that
 * measurement as a token, which is a worse error than a shorter stream. */
static int stream_delta(Server* sv, Conn* c, const char* text, size_t len) {
    stream_envelope(sv, c);
    if (c->is_completion) {
        /* No role and no delta object: a completion chunk's payload is a bare
         * `text` field, and there is no conversation for a role to belong to. */
        buf_str(&sv->scratch, "\"choices\":[{\"index\":0,\"text\":\"");
        buf_json_str(&sv->scratch, text, len);
        buf_str(&sv->scratch, "\",\"logprobs\":null,\"finish_reason\":null}]}");
        return stream_send_frame(sv, c);
    }
    buf_str(&sv->scratch, "\"choices\":[{\"index\":0,\"delta\":{");
    if (!c->sent_role) {
        buf_str(&sv->scratch, "\"role\":\"assistant\",");
        c->sent_role = 1;
    }
#ifdef STOKE_MUT_ROLE_EVERY_CHUNK
    /* ⚠ DELIBERATELY WRONG. A mutant for tests/serve_openai.py: the role must
     * ride on the FIRST delta and no other, and a suite that cannot see this
     * difference is not testing the trap it claims to. Built only by
     *   mingw32-make BUILDDIR=build/win-mut-openai-role \
     *                EXTRA_CFLAGS=-DSTOKE_MUT_ROLE_EVERY_CHUNK=1
     * and it announces itself on startup, because a build that silently
     * dropped its -D is a CLEAN binary and the leg would then report "the
     * suite did not catch it" about a mutant that was never there. */
    c->sent_role = 0;
#endif
    buf_str(&sv->scratch, "\"content\":\"");
    buf_json_str(&sv->scratch, text, len);
    buf_str(&sv->scratch, "\"},\"logprobs\":null,\"finish_reason\":null}]}");
    return stream_send_frame(sv, c);
}

/* Decodes the newly generated ids and emits them, holding back a trailing
 * partial character.
 *
 * ⚠⚠ THE HOLD-BACK IS NOT OPTIONAL. This vocabulary contains all 256
 * single-byte ids, so one character can be generated as several tokens, and a
 * server that emitted each token as it arrived would put half a codepoint
 * inside a JSON string -- an unparseable event, produced only by inputs that
 * make the model answer in a non-ASCII script. See
 * json_utf8_complete_prefix(). A partial character still pending when
 * generation ENDS is dropped; it was never a character. */
/* How much of `text` may be shown to the client right now.
 *
 * While generating, the last `hold` bytes are held back: they cannot yet be
 * known not to BEGIN a stop string, and a delta carrying half of one has
 * already leaked it. `hold` is (longest stop string - 1) and that bound is
 * exact -- a match ending at the newest byte starts at or after the previous
 * limit -- so nothing is held longer than it must be. With no stop strings
 * `hold` is zero and this is the whole buffer. */
static size_t emit_limit(const Conn* c, int final) {
    if (final || c->stopped) return c->text.len;
    return c->text.len > c->hold ? c->text.len - c->hold : 0;
}

/* Returns the offset of the first stop string at or after `from`, or (size_t)-1. */
static size_t find_stop(const Conn* c, size_t from) {
    size_t best = (size_t)-1;
    for (int i = 0; i < c->n_stops; i++) {
        size_t sl = c->stop_len[i];
        if (sl == 0 || c->text.len < sl) continue;
        for (size_t p = from; p + sl <= c->text.len; p++) {
            if (memcmp(c->text.b + p, c->stops[i], sl) == 0) {
                if (p < best) best = p;
                break;
            }
        }
    }
    return best;
}

/* Decodes newly generated ids into c->text, honouring the UTF-8 carry and the
 * stop strings, and (when streaming) emits whatever is now safe to show.
 *
 * ⚠⚠ THE HOLD-BACK IS NOT OPTIONAL AND NEITHER IS THE CARRY. This vocabulary
 * has all 256 single-byte ids, so one character can be generated as several
 * tokens -- half a codepoint inside a JSON string is unparseable. And a stop
 * string crosses token boundaries, so a server that checked each token in
 * isolation would miss "an I" split across " can" and " I" entirely. Both are
 * the same shape of bug: a decision made per token about a property that
 * belongs to the stream.
 *
 * Returns 1 normally, 0 if the connection was closed underneath. */
static int consume_tokens(Server* sv, Conn* c, const uint32_t* ids, int32_t n,
                          int streaming) {
    for (int32_t i = 0; i < n && !c->stopped; i++) {
        if (ids[i] == sv->eos_id) continue;

        /* ▶ A PIECE LONGER THAN THE STACK WINDOW IS DECODED AGAIN INTO THE
         * HEAP, NOT DROPPED. stoke_detokenize returns the count it would have
         * written (audit 2026-11-12, E-018); this used to `continue` past any
         * piece over 512 bytes -- silently losing that token's text -- and
         * before E-018 the call itself ended the process. No vocabulary this
         * engine ships with has such a token; the path exists so that one
         * that does costs an allocation, not an answer. */
        char    piece_stack[512];
        char*   piece = piece_stack;
        int32_t m     = stoke_detokenize(sv->e, ids[i], piece_stack,
                                         (int32_t)sizeof piece_stack);
        if (m <= 0) continue;
        if ((size_t)m > sizeof piece_stack) {
            piece = (char*)malloc((size_t)m);
            if (!piece) {
                conn_close(sv, c);
                return 0;
            }
            (void)stoke_detokenize(sv->e, ids[i], piece, m);
        }

        char   whole_stack[sizeof c->pend + sizeof piece_stack];
        char*  whole = whole_stack;
        size_t len   = c->pend_len + (size_t)m;
        if (len > sizeof whole_stack) {
            whole = (char*)malloc(len);
            if (!whole) {
                if (piece != piece_stack) free(piece);
                conn_close(sv, c);
                return 0;
            }
        }
        memcpy(whole, c->pend, c->pend_len);
        memcpy(whole + c->pend_len, piece, (size_t)m);
        if (piece != piece_stack) free(piece);

        size_t cut  = json_utf8_complete_prefix(whole, len);
        size_t tail = len - cut;
        if (tail > sizeof c->pend) { /* unreachable: a partial tail is < 4 */
            cut  = len;
            tail = 0;
        }
        memcpy(c->pend, whole + cut, tail);
        c->pend_len = tail;
        if (cut == 0) { /* the character has not finished arriving */
            if (whole != whole_stack) free(whole);
            continue;
        }

        /* The search starts `hold` bytes before what just arrived, because a
         * match may begin in text that is already here and end in text that is
         * not -- which is exactly the case a per-token check cannot see. */
        size_t before = c->text.len;
        buf_add(&c->text, whole, cut);
        if (whole != whole_stack) free(whole);
        if (c->text.oom) {
            conn_close(sv, c);
            return 0;
        }
        if (c->n_stops) {
            size_t from = before > c->hold ? before - c->hold : 0;
            size_t at   = find_stop(c, from);
            if (at != (size_t)-1) {
                c->text.len = at; /* not one byte of the match is kept */
                c->stopped  = 1;
                stoke_cancel(sv->e, c->req_id);
            }
        }

        /* ▶ EMITTED INSIDE THE LOOP, ONE DELTA PER TOKEN, and that placement is
         * load-bearing rather than stylistic. A poll can return several tokens
         * at once, and emitting once per BATCH would coalesce them into a
         * single SSE event -- which the M0 harness at gate [3] counts as ONE
         * token while `usage` reports several, turning an exact
         * count_vs_usage_diff of 0 into a silent mismatch and changing what its
         * inter-token latency measures. With no stop strings the hold is zero
         * and this emits exactly what the pre-A6 code did, token for token. */
        if (streaming) {
            size_t limit = emit_limit(c, 0);
            if (limit > c->text_emitted) {
                size_t off = c->text_emitted;
                size_t nb  = limit - off;
                c->text_emitted = limit;
                if (!stream_delta(sv, c, c->text.b + off, nb)) return 0;
            }
        }
    }
    return 1;
}

static int stream_final(Server* sv, Conn* c, int32_t finish) {
    /* ▶ THE HELD-BACK TAIL GOES OUT FIRST. While generating, the last
     * (longest stop string - 1) bytes are withheld in case they begin a match;
     * once generation is over nothing more can arrive to complete one, so they
     * are ordinary text and the client is owed them. Forgetting this would
     * silently truncate the last few characters of every answer that used a
     * stop string -- a defect that looks like the model being terse. */
    size_t limit = emit_limit(c, 1);
    if (limit > c->text_emitted) {
        size_t off = c->text_emitted;
        size_t nb  = limit - off;
        c->text_emitted = limit;
        if (!stream_delta(sv, c, c->text.b + off, nb)) return 0;
    }

    /* The finish chunk: an EMPTY delta carrying the reason. A client that
     * merges deltas gets nothing new, which is the point -- the reason is not
     * content. */
    stream_envelope(sv, c);
    buf_fmt(&sv->scratch,
            "\"choices\":[{\"index\":0,%s,\"logprobs\":null,"
            "\"finish_reason\":\"%s\"}]}",
            c->is_completion ? "\"text\":\"\"" : "\"delta\":{}",
            finish_reason_of(finish));
    if (!stream_send_frame(sv, c)) return 0;

    /* ▶ USAGE IS ITS OWN CHUNK, AFTER THE FINISH CHUNK, WITH EMPTY choices,
     * and only under stream_options.include_usage. Three separate traps in one
     * field: a client reading usage off the finish chunk finds nothing; one
     * that stops reading at finish_reason never sees it; and one that did not
     * ask for it and gets a chunk with no choices can trip over the empty
     * array. Non-streamed responses carry usage unconditionally -- that
     * asymmetry is OpenAI's, not ours. */
    if (c->want_usage) {
        stream_envelope(sv, c);
        buf_fmt(&sv->scratch,
                "\"choices\":[],\"usage\":{\"prompt_tokens\":%u,"
                "\"completion_tokens\":%d,\"total_tokens\":%u}}",
                c->n_prompt, (int)c->n_gen, c->n_prompt + (uint32_t)c->n_gen);
        if (!stream_send_frame(sv, c)) return 0;
    }

    sse_chunk(c, "data: [DONE]\n\n", sizeof "data: [DONE]\n\n" - 1);
    sse_finish_body(c);
    c->stream_done = 1;

    if (sv->verbose) {
        fprintf(stderr,
                "stoke serve: stream id=%llu prompt=%u gen=%d finish=%s\n",
                (unsigned long long)c->req_id, c->n_prompt, (int)c->n_gen,
                finish_reason_of(finish));
    }
    c->req_id = 0; /* the engine is done with it; nothing to cancel */
    conn_release_request(sv, c);
    return 1;
}

static void finish_chat(Server* sv, Conn* c, int32_t finish) {
    /* c->text was accumulated token by token by consume_tokens, for the same
     * reason the streamed path needs it: a stop string has to be able to
     * CANCEL generation when it is hit, which cannot be done by decoding
     * everything at the end. The two paths therefore share one accumulator
     * and a stop cannot behave differently depending on how the client
     * asked to be answered. */
    Buf text = c->text;

    Buf b = {0};
    buf_fmt(&b, "{\"id\":\"%s-%llu\",\"object\":\"%s\",\"created\":%lld,"
                "\"model\":\"",
            c->is_completion ? "cmpl" : "chatcmpl",
            (unsigned long long)c->req_id,
            c->is_completion ? "text_completion" : "chat.completion",
            (long long)c->created);
    buf_json_str(&b, c->model, strlen(c->model));
    if (c->is_completion) {
        buf_str(&b, "\",\"choices\":[{\"index\":0,\"text\":\"");
    } else {
        buf_str(&b, "\",\"choices\":[{\"index\":0,\"message\":{\"role\":"
                    "\"assistant\",\"content\":\"");
    }
    buf_json_str(&b, text.b ? text.b : "", text.len);
    buf_fmt(&b, "%s,\"logprobs\":null,\"finish_reason\":\"%s\"}],",
            c->is_completion ? "\"" : "\"}", finish_reason_of(finish));
    /* usage is ALWAYS present on a non-streamed response -- that is the
     * OpenAI contract, and clients read it unconditionally. */
    buf_fmt(&b, "\"usage\":{\"prompt_tokens\":%u,\"completion_tokens\":%d,"
                "\"total_tokens\":%u}}\n",
            c->n_prompt, (int)c->n_gen, c->n_prompt + (uint32_t)c->n_gen);

    if (sv->verbose) {
        fprintf(stderr, "stoke serve: chat id=%llu prompt=%u gen=%d finish=%s\n",
                (unsigned long long)c->req_id, c->n_prompt, (int)c->n_gen,
                finish_reason_of(finish));
    }

    if (b.oom) {
        respond_error(c, 500, "server_error", "response did not fit in memory");
    } else {
        respond(c, 200, "application/json", b.b, b.len);
    }
    buf_free(&b);

    c->req_id = 0; /* the engine is done with it; nothing to cancel */
    conn_release_request(sv, c);
}

/* One message's two string nodes, validated and not yet decoded. */
typedef struct {
    const JsonNode* role;
    const JsonNode* content;
} MsgNodes;

/* Validates one message of the JSON. Returns 0 and fills `m`, or non-zero with
 * `why` set. Nothing is decoded here: see handle_chat, which decodes every
 * message into one buffer once all of them are known to be well-formed. */
static int read_message(const JsonDoc* d, const char* body, const JsonNode* n,
                        MsgNodes* m, const char** why) {
    if (!n || n->type != JSON_OBJ) {
        *why = "each element of 'messages' must be an object";
        return -1;
    }
    const JsonNode* role    = json_member(d, body, n, "role");
    const JsonNode* content = json_member(d, body, n, "content");
    if (!role || role->type != JSON_STR) {
        *why = "each message needs a string 'role'";
        return -1;
    }
    if (!content || content->type != JSON_STR) {
        /* OpenAI allows a content ARRAY of parts. Refusing it plainly beats
         * silently sending the model an empty prompt. */
        *why = "each message needs a string 'content'";
        return -1;
    }
    m->role    = role;
    m->content = content;
    return 0;
}

/* The sampling tail of a request, in the shape stoke.h wants it. A zeroed one
 * is greedy, exactly as a zeroed stoke_request is -- so a request that mentions
 * none of these needs no branch anywhere below.
 *
 * `have_seed` is separate because 0 is a perfectly good seed: "the client sent
 * zero" and "the client sent nothing" have to be distinguishable, and a
 * sentinel value inside a u64 would take a real seed away from the client to
 * pay for it. */
typedef struct {
    float    temperature;
    uint32_t top_k;
    float    top_p;
    float    repeat_penalty;
    uint64_t seed;
    int      have_seed;
} ReqSampling;

static void start_generation(Server* sv, Conn* c, uint32_t* ids, int32_t n_prompt,
                             uint32_t max_tokens, int want_stream, int want_usage,
                             const ReqSampling* sp);

/* splitmix64's finalizer: every input bit reaches every output bit. */
static uint64_t mix64(uint64_t z) {
    z += 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

/* A number no earlier start of this server had: the monotonic clock, which
 * never repeats on one machine while it is up, the wall clock for the start
 * after a reboot, and two addresses that address-space randomization moves.
 * Not a secret -- an unseeded sample needs to be unpredictable to nobody, only
 * different -- so no OS random source, and no #ifdef in this file. */
static uint64_t start_salt(const void* heap_obj) {
    double   ms = now_ms();
    uint64_t bits;
    memcpy(&bits, &ms, sizeof bits);
    uint64_t z = mix64(bits);
    z          = mix64(z ^ (uint64_t)time(NULL));
    z          = mix64(z ^ (uint64_t)(uintptr_t)heap_obj);
    return mix64(z ^ (uint64_t)(uintptr_t)&ms);
}

/* Reads one numeric member. 1 = present, with *out set; 0 = absent or null;
 * -1 = present but not a number, having already answered 400.
 *
 * ⚠ A STRING IS NOT A NUMBER HERE, deliberately -- json_number refuses
 * `"temperature": "0.7"` and so does this. A client sending that has a bug, and
 * reading it as 0.7 would put their bug in our output instead of their log. */
static int number_member(Conn* c, const JsonDoc* d, const char* body,
                         const JsonNode* root, const char* key, double* out) {
    const JsonNode* n = json_member(d, body, root, key);
    if (!n || n->type == JSON_NULL) return 0;
    if (json_number(body, n, out) != 0) {
        char msg[128];
        snprintf(msg, sizeof msg, "'%s' must be a number", key);
        respond_error(c, 400, "invalid_request_error", msg);
        return -1;
    }
    return 1;
}

/* ⚠ REFUSED RATHER THAN CLAMPED, EVERY TIME. Clamping top_p 1.5 to 1 answers a
 * question the client did not ask and reports success while doing it; the
 * client then tunes a parameter that is not reaching anything. A 400 naming the
 * range is noticed in the first minute. */
static void refuse_range(Conn* c, const char* key, double v, const char* range) {
    /* Sized for the longest `range` below (the seed's, which has to explain
     * 2^53) plus the template and a %g. -Wformat-truncation is an error in this
     * build, so a message that outgrows this buffer fails the compile rather
     * than reaching a client with its reason cut off -- which is the only
     * reason a client reads one of these at all. */
    char msg[384];
    snprintf(msg, sizeof msg,
             "'%s' must be %s -- %g is refused rather than clamped, because a "
             "clamped parameter answers a question that was not asked",
             key, range, v);
    respond_error(c, 400, "invalid_request_error", msg);
}

/* ---- the members nobody parses ------------------------------------------
 *
 * ▶▶ EVERY TOP-LEVEL MEMBER OF A REQUEST IS ONE THIS SERVER KNOWS, OR THE
 * REQUEST IS REFUSED (audit 2026-11-12, E-025). Until then a member nothing
 * read was simply never looked at, so `tools` came back as a 200 from a model
 * that was never offered them, `response_format: json_object` as free text,
 * `logit_bias` as an unbiased draw -- each a different question answered with
 * a success code, which is the one thing this server says it does not do.
 * OpenAI's own API answers an unrecognised argument with a 400, so a client
 * written against it does not send one by accident; a client written for
 * another server (llama.cpp's `min_p`, `n_predict`) learns which of its
 * parameters this one does not have, instead of guessing why an answer is odd.
 *
 * Three kinds of known member:
 *   - READ: parsed by parse_body or by the endpoint, and honoured;
 *   - INERT: cannot change one generated token (`user`, `store`, ...), so it
 *     is accepted and unused;
 *   - NEUTRAL: not implemented, but has a value that asks for nothing (an
 *     empty `tools`, `logprobs: false`), and is accepted at exactly that.
 *     A client library that writes every field out at its default is not
 *     asking for a feature, and refusing it would refuse valid requests. */

enum { EP_CHAT = 1, EP_COMPL = 2, EP_BOTH = 3 };

typedef enum {
    FK_READ,
    FK_INERT,
    FK_NEUTRAL_EMPTY,  /* null, false, 0, "", [] or {}                      */
    FK_NEUTRAL_NULL,   /* null only: {} still switches web search on        */
    FK_NEUTRAL_ONE,    /* null or 1                                         */
    FK_NEUTRAL_CHOICE, /* null, "none" or "auto": with no tools, both mean
                        * "answer in text"                                  */
    FK_NEUTRAL_TEXT,   /* null or {"type":"text"}                           */
    FK_NEUTRAL_MODAL,  /* null or ["text"]                                  */
} FieldKind;

typedef struct {
    const char* name;
    unsigned    endpoints;
    FieldKind   kind;
} FieldRule;

static const FieldRule k_fields[] = {
    /* READ. `max_completion_tokens` is read on both endpoints because
     * parse_body always has; only chat has it in OpenAI's API. */
    {"model", EP_BOTH, FK_READ},
    {"stream", EP_BOTH, FK_READ},
    {"stream_options", EP_BOTH, FK_READ},
    {"max_tokens", EP_BOTH, FK_READ},
    {"max_completion_tokens", EP_BOTH, FK_READ},
    {"temperature", EP_BOTH, FK_READ},
    {"top_p", EP_BOTH, FK_READ},
    {"top_k", EP_BOTH, FK_READ},
    {"repeat_penalty", EP_BOTH, FK_READ},
    {"seed", EP_BOTH, FK_READ},
    {"n", EP_BOTH, FK_READ},
    {"frequency_penalty", EP_BOTH, FK_READ},
    {"presence_penalty", EP_BOTH, FK_READ},
    {"stop", EP_BOTH, FK_READ},
    {"messages", EP_CHAT, FK_READ},
    {"prompt", EP_COMPL, FK_READ},

    /* INERT: bookkeeping, routing and caching hints. `parallel_tool_calls`
     * is here because `tools` can only ever be empty. llama.cpp's
     * `cache_prompt` is a hint its clients send by habit; reuse of a shared
     * prefix is automatic here. */
    {"user", EP_BOTH, FK_INERT},
    {"store", EP_BOTH, FK_INERT},
    {"metadata", EP_BOTH, FK_INERT},
    {"service_tier", EP_BOTH, FK_INERT},
    {"safety_identifier", EP_BOTH, FK_INERT},
    {"prompt_cache_key", EP_BOTH, FK_INERT},
    {"cache_prompt", EP_BOTH, FK_INERT},
    {"prediction", EP_CHAT, FK_INERT},
    {"parallel_tool_calls", EP_CHAT, FK_INERT},

    /* NEUTRAL. */
    {"logit_bias", EP_BOTH, FK_NEUTRAL_EMPTY},
    {"logprobs", EP_BOTH, FK_NEUTRAL_EMPTY}, /* chat: a bool; legacy: an int */
    {"top_logprobs", EP_CHAT, FK_NEUTRAL_EMPTY},
    {"tools", EP_CHAT, FK_NEUTRAL_EMPTY},
    {"functions", EP_CHAT, FK_NEUTRAL_EMPTY},
    {"tool_choice", EP_CHAT, FK_NEUTRAL_CHOICE},
    {"function_call", EP_CHAT, FK_NEUTRAL_CHOICE},
    {"response_format", EP_CHAT, FK_NEUTRAL_TEXT},
    {"modalities", EP_CHAT, FK_NEUTRAL_MODAL},
    {"audio", EP_CHAT, FK_NEUTRAL_NULL},
    {"web_search_options", EP_CHAT, FK_NEUTRAL_NULL},
    {"reasoning_effort", EP_CHAT, FK_NEUTRAL_NULL},
    {"verbosity", EP_CHAT, FK_NEUTRAL_NULL},
    {"echo", EP_COMPL, FK_NEUTRAL_EMPTY},
    {"suffix", EP_COMPL, FK_NEUTRAL_EMPTY},
    {"best_of", EP_COMPL, FK_NEUTRAL_ONE},
};

/* Whether string node `n` decodes to exactly `want`. */
static int str_is(const char* body, const JsonNode* n, const char* want) {
    char   tmp[16];
    size_t wl = strlen(want);
    i64    got = json_string(body, n, tmp, sizeof tmp);
    return got == (i64)wl && wl <= sizeof tmp && memcmp(tmp, want, wl) == 0;
}

static int is_neutral(const JsonDoc* d, const char* body, const JsonNode* n,
                      FieldKind kind) {
    if (n->type == JSON_NULL) return 1;
    double v;
    switch (kind) {
    case FK_NEUTRAL_EMPTY:
        switch (n->type) {
        case JSON_BOOL: return body[n->start] == 'f';
        case JSON_NUM: return json_number(body, n, &v) == 0 && v == 0.0;
        case JSON_STR: return json_string(body, n, NULL, 0) == 0;
        case JSON_ARR:
        case JSON_OBJ: return n->n_children == 0;
        default: return 0;
        }
    case FK_NEUTRAL_ONE:
        return n->type == JSON_NUM && json_number(body, n, &v) == 0 && v == 1.0;
    case FK_NEUTRAL_CHOICE:
        return n->type == JSON_STR &&
               (str_is(body, n, "none") || str_is(body, n, "auto"));
    case FK_NEUTRAL_TEXT: {
        if (n->type != JSON_OBJ || n->n_children != 1) return 0;
        const JsonNode* t = json_member(d, body, n, "type");
        return t && t->type == JSON_STR && str_is(body, t, "text");
    }
    case FK_NEUTRAL_MODAL: {
        if (n->type != JSON_ARR || n->n_children != 1) return 0;
        const JsonNode* t = json_at(d, n, 0);
        return t && t->type == JSON_STR && str_is(body, t, "text");
    }
    default: return 0; /* FK_NEUTRAL_NULL: only the null above */
    }
}

static const char* neutral_spelling(FieldKind kind) {
    switch (kind) {
    case FK_NEUTRAL_EMPTY: return "null, false, 0 or empty";
    case FK_NEUTRAL_ONE: return "null or 1";
    case FK_NEUTRAL_CHOICE: return "null, \"none\" or \"auto\"";
    case FK_NEUTRAL_TEXT: return "null or {\"type\":\"text\"}";
    case FK_NEUTRAL_MODAL: return "null or [\"text\"]";
    default: return "null";
    }
}

/* 0 if every member of `root` is known and acceptable on this endpoint; -1
 * having answered 400 for the first one that is not. */
static int refuse_unimplemented(Conn* c, const JsonDoc* d, const char* body,
                                const JsonNode* root) {
    unsigned ep = c->is_completion ? EP_COMPL : EP_CHAT;
    for (u32 k = root->first_child; k != JSON_NONE; k = d->nodes[k].next_sibling) {
        const JsonNode* n = &d->nodes[k];
        char            key[64];
        i64             kl = json_key(body, n, key, sizeof key - 1);
        if (kl < 0) kl = 0;
        size_t shown = (size_t)kl < sizeof key - 1 ? (size_t)kl : sizeof key - 1;
        if ((size_t)kl > shown) shown = json_utf8_complete_prefix(key, shown);
        key[shown] = '\0';

        const FieldRule* rule = NULL;
        if ((size_t)kl == shown) {
            for (size_t i = 0; i < sizeof k_fields / sizeof k_fields[0]; i++) {
                if ((k_fields[i].endpoints & ep) && strcmp(k_fields[i].name, key) == 0) {
                    rule = &k_fields[i];
                    break;
                }
            }
        }

        char msg[320];
        if (!rule) {
            snprintf(msg, sizeof msg,
                     "unrecognized request argument '%s%s' on %s: this server "
                     "refuses what it does not implement rather than answering "
                     "a different question",
                     key, (size_t)kl > shown ? "..." : "",
                     c->is_completion ? "/v1/completions" : "/v1/chat/completions");
            respond_error(c, 400, "invalid_request_error", msg);
            return -1;
        }
        if (rule->kind == FK_READ || rule->kind == FK_INERT) continue;
        if (!is_neutral(d, body, n, rule->kind)) {
            snprintf(msg, sizeof msg,
                     "'%s' is not implemented by this server, so it is refused "
                     "rather than ignored; only %s is accepted",
                     rule->name, neutral_spelling(rule->kind));
            respond_error(c, 400, "invalid_request_error", msg);
            return -1;
        }
    }
    return 0;
}

/* Parses a request body and the fields BOTH endpoints share. Returns 0 with
 * `*root` set, or -1 having already answered with the right error. */
static int parse_body(Server* sv, Conn* c, const HttpRequest* r, JsonDoc* d,
                      const char** out_body, const JsonNode** out_root,
                      uint32_t* max_tokens, int* want_stream, int* want_usage,
                      ReqSampling* sp) {
    const char* body     = c->in + r->body_off;
    size_t      body_len = r->body_len;
    if (body_len == 0) {
        respond_error(c, 400, "invalid_request_error", "request body is empty");
        return -1;
    }

    JsonError je;
    if (json_parse(body, body_len, d, &je) != 0) {
        char msg[160];
        snprintf(msg, sizeof msg, "body is not valid JSON (%s at byte %u)",
                 je.reason ? je.reason : "?", je.offset);
        respond_error(c, 400, "invalid_request_error", msg);
        return -1;
    }
    const JsonNode* root = json_root(d);
    if (!root || root->type != JSON_OBJ) {
        respond_error(c, 400, "invalid_request_error", "body must be an object");
        return -1;
    }

    const JsonNode* stream = json_member(d, body, root, "stream");
    *want_stream           = 0;
    if (stream && stream->type != JSON_NULL) {
        if (json_bool(body, stream, want_stream) != 0) {
            respond_error(c, 400, "invalid_request_error",
                          "'stream' must be a boolean");
            return -1;
        }
    }

    /* ⚠ stream_options IS READ EVEN WHEN stream IS FALSE, and then ignored.
     * The alternative -- refusing the combination -- is a 400 for a request
     * that is merely redundant, and openai-python sends whatever the caller
     * set. A non-streamed response carries usage unconditionally anyway. */
    *want_usage           = 0;
    const JsonNode* sopts = json_member(d, body, root, "stream_options");
    if (sopts && sopts->type != JSON_NULL) {
        if (sopts->type != JSON_OBJ) {
            respond_error(c, 400, "invalid_request_error",
                          "'stream_options' must be an object");
            return -1;
        }
        const JsonNode* iu = json_member(d, body, sopts, "include_usage");
        if (iu && iu->type != JSON_NULL) {
            if (json_bool(body, iu, want_usage) != 0) {
                respond_error(c, 400, "invalid_request_error",
                              "'stream_options.include_usage' must be a boolean");
                return -1;
            }
        }
    }

    const JsonNode* model = json_member(d, body, root, "model");
    c->model[0]           = '\0';
    if (model && model->type == JSON_STR) {
        i64 mn = json_string(body, model, c->model, sizeof c->model - 1);
        if (mn >= 0) {
            size_t len = (size_t)mn < sizeof c->model ? (size_t)mn
                                                     : sizeof c->model - 1;
            if ((size_t)mn >= sizeof c->model) {
                len = json_utf8_complete_prefix(c->model, len);
            }
            c->model[len] = '\0';
        }
    }
    if (c->model[0] == '\0') snprintf(c->model, sizeof c->model, "stoke");

    /* ▶▶▶ THE SAMPLING SURFACE. Until A6 this was a table of no-op values and a
     * 400 for everything else, because the build decoded greedily and had no
     * sampler: answering top_p 0.9 with the greedy distribution returns
     * plausible text that is not what was asked for, which is the kind of wrong
     * nobody notices for weeks and the kind that makes a benchmark comparing
     * two engines meaningless. The sampler exists now, so the five parameters
     * it implements are PARSED, and only the ones it does not are refused.
     *
     * ▶ A ZEROED ReqSampling IS GREEDY, which is why nothing below has to
     * special-case the M0 harness's `"temperature": 0.0` on every request --
     * and why `stoke_request`'s tail could be added without breaking a caller.
     * Absent means the disabled value, and each disabled value is chosen to
     * make that true rather than to be the parameter's mathematical identity.
     *
     * ▶ RANGES ARE CHECKED HERE AND NOWHERE ELSE. The engine tolerates
     * nonsense (a negative temperature is greedy, an enormous top_k is capped)
     * because it must never abort a caller's process -- but tolerating a value
     * and IMPLEMENTING it are different, and the difference is exactly what a
     * client cannot see from the outside. */
    memset(sp, 0, sizeof *sp);

    double v;
    int    got;

    /* temperature. The upper bound is not fussiness: past ~100 the softmax is
     * uniform over the candidate set, so every larger number means the same
     * thing and a client that sent one has a bug worth naming. */
    got = number_member(c, d, body, root, "temperature", &v);
    if (got < 0) return -1;
    if (got) {
        if (!(v >= 0.0 && v <= 100.0)) {
            refuse_range(c, "temperature", v, "between 0 and 100");
            return -1;
        }
        sp->temperature = (float)v;
    }

    /* top_p. 1 truncates nothing and 0 means unset, which is the same answer
     * for opposite reasons -- see sample.h, where reading 0 literally would
     * hand every caller who set only a temperature silent greedy output. */
    got = number_member(c, d, body, root, "top_p", &v);
    if (got < 0) return -1;
    if (got) {
        if (!(v >= 0.0 && v <= 1.0)) {
            refuse_range(c, "top_p", v, "between 0 and 1");
            return -1;
        }
        sp->top_p = (float)v;
    }

    /* top_k. Any whole number: 0 -- or anything past the vocabulary -- is no
     * truncation by rank. Until audit 2026-11-12 (E-008) the sampler cut every
     * draw to its top 512 candidates whatever was asked, so this refused a
     * larger top_k rather than answer it as 512; the sampler now honours it
     * exactly, and the refusal went with the cap. */
    got = number_member(c, d, body, root, "top_k", &v);
    if (got < 0) return -1;
    if (got) {
        if (!(v >= 0.0 && v <= 4294967295.0) || v != (double)(uint32_t)v) {
            refuse_range(c, "top_k", v, "a whole number, 0 or more");
            return -1;
        }
        sp->top_k = (uint32_t)v;
    }

    /* repeat_penalty: llama.cpp's multiplicative penalty, and the only penalty
     * this engine implements. 1 is the identity; 0 or less is not a weaker
     * penalty but a sign flip on every logit it touches. */
    got = number_member(c, d, body, root, "repeat_penalty", &v);
    if (got < 0) return -1;
    if (got) {
        if (!(v > 0.0 && v <= 100.0)) {
            refuse_range(c, "repeat_penalty", v, "greater than 0 and at most 100");
            return -1;
        }
        sp->repeat_penalty = (float)v;
    }

    /* seed. ⚠ NEGATIVE IS REFUSED, AND THAT IS A DELIBERATE DIVERGENCE FROM
     * llama.cpp, where -1 means "pick one for me". A seed exists so an answer
     * can be reproduced; quietly turning a client's -1 into a number they never
     * see would hand them an irreproducible answer under the name of the one
     * parameter whose entire job is reproducibility. The upper bound is where
     * a JSON number stops being an exact integer: past 2^53 the value the
     * client wrote and the value we seed with are different numbers, and a seed
     * that is off by one is a different stream. */
    got = number_member(c, d, body, root, "seed", &v);
    if (got < 0) return -1;
    if (got) {
        if (!(v >= 0.0 && v <= 9007199254740992.0) || v != (double)(uint64_t)v) {
            refuse_range(c, "seed", v,
                         "a whole number between 0 and 2^53 (a JSON number is "
                         "not an exact integer above that, and a seed off by "
                         "one is a different stream)");
            return -1;
        }
        sp->seed      = (uint64_t)v;
        sp->have_seed = 1;
    }

    /* ---- and what is still refused ------------------------------------- */

    got = number_member(c, d, body, root, "n", &v);
    if (got < 0) return -1;
    if (got && v != 1.0) {
        char msg[192];
        snprintf(msg, sizeof msg,
                 "'n' is implemented only at 1: this server returns one choice "
                 "per request, and %g would report choices it never generated",
                 v);
        respond_error(c, 400, "invalid_request_error", msg);
        return -1;
    }

    /* ⚠⚠ frequency_penalty AND presence_penalty ARE NOT repeat_penalty, and
     * this is the sharpest edge on the surface. OpenAI's two are ADDITIVE -- a
     * term subtracted from a logit, scaled (frequency) or not (presence) by how
     * often the token has appeared -- while the one this engine implements is
     * MULTIPLICATIVE. Accepting either and reaching for repeat_penalty would
     * answer with a distribution nobody asked for, and it would read as the
     * model being odd rather than as a bug. They are refused until they are
     * implemented as what they are. */
    static const char* k_additive[] = {"frequency_penalty", "presence_penalty"};
    for (size_t i = 0; i < sizeof k_additive / sizeof k_additive[0]; i++) {
        got = number_member(c, d, body, root, k_additive[i], &v);
        if (got < 0) return -1;
        if (got && v != 0.0) {
            char msg[256];
            snprintf(msg, sizeof msg,
                     "'%s' is OpenAI's additive penalty and this build "
                     "implements only the multiplicative 'repeat_penalty' -- "
                     "%g is refused rather than answered with a penalty of a "
                     "different kind",
                     k_additive[i], v);
            respond_error(c, 400, "invalid_request_error", msg);
            return -1;
        }
    }

    /* `stop` is a string or an array of up to four. Both spellings are ordinary
     * in the wild -- openai-python passes through whatever the caller wrote --
     * so refusing either would be refusing valid requests. An empty string is
     * dropped rather than stored: it matches at every position, which would end
     * every generation before its first token. */
    const JsonNode* stopn = json_member(d, body, root, "stop");
    if (stopn && stopn->type != JSON_NULL) {
        const JsonNode* items[STOP_MAX];
        uint32_t        n_items = 0;
        if (stopn->type == JSON_STR) {
            items[n_items++] = stopn;
        } else if (stopn->type == JSON_ARR) {
            if (stopn->n_children > STOP_MAX) {
                respond_error(c, 400, "invalid_request_error",
                              "'stop' takes at most 4 strings");
                return -1;
            }
            for (uint32_t i = 0; i < stopn->n_children; i++) {
                const JsonNode* it = json_at(d, stopn, i);
                if (!it || it->type != JSON_STR) {
                    respond_error(c, 400, "invalid_request_error",
                                  "every element of 'stop' must be a string");
                    return -1;
                }
                items[n_items++] = it;
            }
        } else {
            respond_error(c, 400, "invalid_request_error",
                          "'stop' must be a string or an array of strings");
            return -1;
        }

        for (uint32_t i = 0; i < n_items; i++) {
            i64 need = json_string(body, items[i], NULL, 0);
            if (need <= 0) continue; /* empty, or unreadable: nothing to match */
            char* sp = (char*)malloc((size_t)need);
            if (!sp) {
                respond_error(c, 500, "server_error", "out of memory");
                return -1;
            }
            json_string(body, items[i], sp, (size_t)need);
            c->stops[c->n_stops]    = sp;
            c->stop_len[c->n_stops] = (size_t)need;
            c->n_stops++;
            if ((size_t)need > c->hold + 1) c->hold = (size_t)need - 1;
        }
    }

    /* 0 = not given: valid values start at 1, and start_generation resolves
     * the default once it knows how long the prompt is. */
    *max_tokens         = 0;
    const JsonNode* mt  = json_member(d, body, root, "max_tokens");
    const char*     mtn = "max_tokens";
    if (!mt || mt->type == JSON_NULL) {
        const JsonNode* mct = json_member(d, body, root, "max_completion_tokens");
        if (mct && mct->type != JSON_NULL) {
            mt  = mct;
            mtn = "max_completion_tokens";
        }
    }
    if (mt && mt->type != JSON_NULL) {
        double v;
        if (json_number(body, mt, &v) != 0 ||
            v < 1 || v > (double)sv->max_ctx || (double)(uint32_t)v != v) {
            char msg[160];
            snprintf(msg, sizeof msg,
                     "'%s' must be a whole number between 1 and the context length",
                     mtn);
            respond_error(c, 400, "invalid_request_error", msg);
            return -1;
        }
        *max_tokens = (uint32_t)v;
    }

    /* Last, so every request that was already refused for a field above is
     * refused with the same message as before. */
    if (refuse_unimplemented(c, d, body, root) != 0) return -1;

    *out_body = body;
    *out_root = root;
    return 0;
}

static void handle_chat(Server* sv, Conn* c, const HttpRequest* r) {
    JsonDoc         d;
    const char*     body;
    const JsonNode* root;
    uint32_t        max_tokens;
    int             want_stream, want_usage;
    ReqSampling     sp;

    c->is_completion = 0;
    if (parse_body(sv, c, r, &d, &body, &root, &max_tokens, &want_stream,
                   &want_usage, &sp) != 0) {
        return;
    }

    const JsonNode* msgs = json_member(&d, body, root, "messages");
    if (!msgs || msgs->type != JSON_ARR || msgs->n_children == 0) {
        respond_error(c, 400, "invalid_request_error",
                      "'messages' must be a non-empty array");
        return;
    }

    uint32_t            n_msgs = msgs->n_children;
    MsgNodes*           mn     = (MsgNodes*)malloc(n_msgs * sizeof *mn);
    stoke_chat_message* cm =
        (stoke_chat_message*)malloc(n_msgs * sizeof *cm);
    if (!mn || !cm) {
        free(mn);
        free(cm);
        respond_error(c, 500, "server_error", "out of memory");
        return;
    }
    /* json_at walks the array from its head, so taking element i costs i
     * steps; walking the sibling chain once keeps a long chat linear. */
    const JsonNode* it = json_at(&d, msgs, 0);
    for (uint32_t i = 0; i < n_msgs; i++) {
        const char* why = NULL;
        if (read_message(&d, body, it, &mn[i], &why) != 0) {
            respond_error(c, 400, "invalid_request_error", why);
            free(mn);
            free(cm);
            return;
        }
        it = (it && it->next_sibling != JSON_NONE) ? &d.nodes[it->next_sibling]
                                                    : NULL;
    }

    /* ▶▶ EVERY ROLE AND CONTENT IS JSON-DECODED BEFORE IT IS TEMPLATED. Audit
     * 2026-11-12, E-019. This used to hand the template the RAW slice, escapes
     * and all, so a newline reached the model as a backslash and an `n`, a
     * quote as a backslash and a quote, and a client that escapes non-ASCII
     * (Python's json.dumps does by default) sent every such character as six
     * bytes of hex. JSON cannot carry a raw newline, so that was every
     * multi-line message, every code block, and every earlier answer of the
     * model fed back to it in the history. /v1/completions always decoded; the
     * two endpoints now agree about what a string is.
     *
     * One buffer holds every decoded string, and it lives only until the
     * template has copied the ids out. Decoding never grows a string (each
     * escape is longer than what it stands for), so the total is at most the
     * body, which the HTTP layer caps at 1 MiB.
     *
     * No turn marker can be forged by decoding: a client could always send
     * the literal characters of one unescaped, and tok_apply_chatml encodes
     * each message's text separately from the markers it adds. */
    size_t total = 0;
    for (uint32_t i = 0; i < n_msgs; i++) {
        total += (size_t)json_string(body, mn[i].role, NULL, 0);
        total += (size_t)json_string(body, mn[i].content, NULL, 0);
    }
    char* text = (char*)malloc(total ? total : 1);
    if (!text) {
        free(mn);
        free(cm);
        respond_error(c, 500, "server_error", "out of memory");
        return;
    }
    size_t at = 0;
    for (uint32_t i = 0; i < n_msgs; i++) {
        i64 rl = json_string(body, mn[i].role, text + at, total - at);
        cm[i].role     = text + at;
        cm[i].role_len = (size_t)rl;
        at += (size_t)rl;
        i64 cl = json_string(body, mn[i].content, text + at, total - at);
        cm[i].content     = text + at;
        cm[i].content_len = (size_t)cl;
        at += (size_t)cl;
    }
    free(mn);

    int64_t bound = stoke_chat_template_bound(cm, (int32_t)n_msgs);
    if (bound <= 0) {
        respond_error(c, 400, "invalid_request_error",
                      "messages are too large to template");
        free(cm);
        free(text);
        return;
    }

    uint32_t* ids = (uint32_t*)malloc((size_t)bound * sizeof(uint32_t));
    if (!ids) {
        respond_error(c, 500, "server_error", "out of memory");
        free(cm);
        free(text);
        return;
    }
    int32_t n_prompt = stoke_apply_chat_template(sv->e, cm, (int32_t)n_msgs,
                                                 ids, (int32_t)bound);
    free(cm);
    free(text);
    if (n_prompt <= 0) {
        free(ids);
        if (n_prompt == STOKE_ERR_NO_TEMPLATE) {
            respond_error(c, 501, "invalid_request_error",
                          "this model has no chat template; use /v1/completions");
        } else {
            respond_error(c, 400, "invalid_request_error", stoke_last_error());
        }
        return;
    }

    /* Shrunk to the real count the moment it is known. The bound is ~3x the
     * message bytes and is only ever needed for the duration of the call
     * above; holding it for the life of the request would multiply this
     * server's memory by the number of connections. */
    uint32_t* shrunk = (uint32_t*)realloc(ids, (size_t)n_prompt * sizeof(uint32_t));
    if (shrunk) ids = shrunk;

    start_generation(sv, c, ids, n_prompt, max_tokens, want_stream, want_usage,
                     &sp);
}

/* The half of a request that is identical whichever endpoint asked: bounds
 * check, submit, and either wait for the whole answer or start streaming.
 * TAKES OWNERSHIP of `ids` -- on every path here it is either handed to the
 * connection or freed. */
static void start_generation(Server* sv, Conn* c, uint32_t* ids, int32_t n_prompt,
                             uint32_t max_tokens, int want_stream, int want_usage,
                             const ReqSampling* sp) {
    /* max_tokens 0 = the request left it out: OpenAI's default for the
     * endpoint (see COMPLETIONS_DEFAULT_MAX_TOKENS). */
    int defaulted = max_tokens == 0;
    if (defaulted) {
        if (c->is_completion) {
            max_tokens = COMPLETIONS_DEFAULT_MAX_TOKENS;
        } else if ((uint32_t)n_prompt < sv->max_ctx) {
            max_tokens = sv->max_ctx - (uint32_t)n_prompt;
        } else {
            free(ids);
            char msg[192];
            snprintf(msg, sizeof msg,
                     "prompt is %d tokens, which fills the context length of "
                     "%u and leaves no room for an answer",
                     (int)n_prompt, sv->max_ctx);
            respond_error(c, 400, "context_length_exceeded", msg);
            return;
        }
    }

    /* ⚠ THE FIRST SENTENCE OF THIS MESSAGE IS PARSED: Lorren's budget.rs reads
     * the three numbers out of it to re-trim a chat. Add to it at the end. */
    if ((uint32_t)n_prompt + max_tokens > sv->max_ctx) {
        free(ids);
        char note[96] = "";
        if (defaulted) { /* only a completion: a defaulted chat always fits */
            snprintf(note, sizeof note,
                     " (max_tokens was not given, and %u is the default for "
                     "/v1/completions)",
                     (unsigned)COMPLETIONS_DEFAULT_MAX_TOKENS);
        }
        char msg[288];
        snprintf(msg, sizeof msg,
                 "prompt is %d tokens and max_tokens is %u, which exceeds the "
                 "context length of %u%s",
                 (int)n_prompt, max_tokens, sv->max_ctx, note);
        respond_error(c, 400, "context_length_exceeded", msg);
        return;
    }

    c->gen_cap = (int32_t)max_tokens + 4;
    c->gen     = (uint32_t*)malloc((size_t)c->gen_cap * sizeof(uint32_t));
    if (!c->gen) {
        free(ids);
        respond_error(c, 500, "server_error", "out of memory");
        return;
    }

    c->prompt_ids  = ids;
    c->n_prompt    = (uint32_t)n_prompt;
    c->n_gen       = 0;
    c->req_id      = sv->next_req_id++;
    c->created     = (int64_t)time(NULL);
    c->want_usage  = want_usage;
    c->sent_role   = 0;
    c->stream_done = 0;
    c->pend_len    = 0;

    stoke_request req;
    memset(&req, 0, sizeof req);
    req.size       = sizeof req;
    req.id         = c->req_id;
    req.prompt_ids = c->prompt_ids;
    req.n_prompt   = c->n_prompt;
    req.max_tokens = max_tokens;
    req.eos_id     = (int64_t)sv->eos_id;

    req.temperature    = sp->temperature;
    req.top_k          = sp->top_k;
    req.top_p          = sp->top_p;
    req.repeat_penalty = sp->repeat_penalty;
    /* ▶ AN UNSEEDED SAMPLED REQUEST SEEDS FROM ITS REQUEST ID MIXED WITH THIS
     * START'S SALT (audit 2026-11-12, E-028 item 3). The id alone was the
     * choice until then, so that a whole session would replay -- but ids start
     * at 1 with every start, so the FIRST sampled answer to a prompt was the
     * same after every restart, and Lorren, which sends no seed, opened every
     * launch with the same reply to the same question. A fixed seed would be
     * worse still (one sample, forever). An unseeded request now gets what
     * OpenAI and llama.cpp give it: a draw nobody can predict. A client that
     * wants an answer it can reproduce sends `seed`, and gets exactly that
     * stream back -- from this server, a restarted one, or `stoke run`. */
    req.seed = sp->have_seed ? sp->seed : mix64(sv->seed_salt ^ c->req_id);

    /* The mutation leg's hooks. Each one leaves the parse, the validation and
     * the 200 exactly as they are and delivers a greedy default instead --
     * see tests/tooling/run_m6_server_sampling_mutants.sh for which assertion
     * is supposed to notice which of them. */
#ifdef STOKE_MUT_SRV_DROP_TEMPERATURE
    req.temperature = 0.0f;
#endif
#ifdef STOKE_MUT_SRV_DROP_TOPK
    req.top_k = 0u;
#endif
#ifdef STOKE_MUT_SRV_DROP_TOPP
    req.top_p = 0.0f;
#endif
#ifdef STOKE_MUT_SRV_DROP_PENALTY
    req.repeat_penalty = 1.0f;
#endif
#ifdef STOKE_MUT_SRV_DROP_SEED
    req.seed = c->req_id;
#endif

    if (stoke_submit(sv->e, &req) != STOKE_OK) {
        char msg[256];
        snprintf(msg, sizeof msg, "%s", stoke_last_error());
        c->req_id = 0;
        conn_release_request(sv, c);
        respond_error(c, 503, "server_error", msg);
        return;
    }

    if (!want_stream) {
        c->state = CONN_GEN;
        return;
    }

    /* ▶ THE HEAD GOES OUT NOW, BEFORE THE FIRST TOKEN EXISTS. That is the
     * point of streaming: a client blocked on response headers is a client
     * that has not started its clock. Everything after this is appended, so
     * NOTHING on this connection may call respond() again -- a status line in
     * the middle of a chunked body is not an error message, it is corruption.
     * The error paths above all run before this line, deliberately. */
    c->state = CONN_STREAM;
    sse_begin(c);
}

/* ---- /v1/completions ----------------------------------------------------
 *
 * ▶▶ RAW. NO TEMPLATE. That is the entire difference from /v1/chat/completions
 * and it is the point of the endpoint: a prompt is bytes, and wrapping it in
 * turn markers would silently change what the model was asked. It is also the
 * shape the M2 parity path uses, so a prompt that reproduced a parity result
 * there reproduces it here.
 *
 * ⚠ NO BOS EITHER, ON ANY MODEL. `add_special` is 0, so the ids are the
 * prompt's bytes and nothing else: what `stoke run --raw` and the parity path
 * feed the model for the same bytes. That is a deliberate divergence from
 * llama.cpp, whose /v1/completions prepends a BOS on a model that asks for one
 * (Llama 3 does; Qwen3 does not), and the README says so (audit 2026-11-12,
 * E-028 item 1). The chat path differs by model for the same reason: the
 * Llama 3 template opens with <|begin_of_text|> itself, the ChatML one with
 * <|im_start|>. (Writing the marker into a completion's prompt does not add
 * it: stoke_tokenize encodes control tokens' text as ordinary text.)
 */
static void handle_completions(Server* sv, Conn* c, const HttpRequest* r) {
    JsonDoc         d;
    const char*     body;
    const JsonNode* root;
    uint32_t        max_tokens;
    int             want_stream, want_usage;
    ReqSampling     sp;

    c->is_completion = 1;
    if (parse_body(sv, c, r, &d, &body, &root, &max_tokens, &want_stream,
                   &want_usage, &sp) != 0) {
        return;
    }

    const JsonNode* pn = json_member(&d, body, root, "prompt");
    if (!pn || pn->type != JSON_STR) {
        /* OpenAI also allows an array of prompts (and of token ids), which
         * means N completions in one response. Refusing plainly beats
         * answering only the first and looking like it worked. */
        respond_error(c, 400, "invalid_request_error",
                      "'prompt' must be a string (an array of prompts is not "
                      "implemented)");
        return;
    }

    /* Decoded out of the JSON rather than used raw, exactly as a chat message
     * is (see handle_chat): a completion's prompt IS the model's input
     * verbatim, so an escaped newline must be a newline here and not two
     * characters. */
    i64 need = json_string(body, pn, NULL, 0);
    if (need < 0) {
        respond_error(c, 400, "invalid_request_error", "'prompt' is not a string");
        return;
    }
    char* text = (char*)malloc((size_t)need + 1);
    if (!text) {
        respond_error(c, 500, "server_error", "out of memory");
        return;
    }
    json_string(body, pn, text, (size_t)need);
    text[need] = '\0';

    /* tok.h's stated bound: at most 3 ids per byte, and +1 covers an empty
     * prompt asking for a zero-length allocation. */
    int64_t cap = (int64_t)need * 3 + 1;
    if (cap > INT32_MAX) {
        free(text);
        respond_error(c, 400, "invalid_request_error", "'prompt' is too long");
        return;
    }
    uint32_t* ids = (uint32_t*)malloc((size_t)cap * sizeof(uint32_t));
    if (!ids) {
        free(text);
        respond_error(c, 500, "server_error", "out of memory");
        return;
    }
    int32_t n_prompt = stoke_tokenize(sv->e, text, need, /*add_special=*/0, ids,
                                      (int32_t)cap);
    free(text);
    if (n_prompt <= 0) {
        free(ids);
        respond_error(c, 400, "invalid_request_error",
                      n_prompt == 0 ? "'prompt' encoded to zero tokens"
                                    : stoke_last_error());
        return;
    }

    start_generation(sv, c, ids, n_prompt, max_tokens, want_stream, want_usage,
                     &sp);
}

/* ---- /v1/models ---------------------------------------------------------
 *
 * One entry, because this server has one file open. The id is that file's
 * name: it is the only name it actually has, and reporting something invented
 * would send a client looking for a model that does not exist. Nothing routes
 * on it -- the `model` field of a request is echoed back, never matched --
 * which is exactly what llama-server does with the same field. */
static void handle_models(Server* sv, Conn* c) {
    Buf b = {0};
    buf_str(&b, "{\"object\":\"list\",\"data\":[{\"id\":\"");
    buf_json_str(&b, sv->model_id, strlen(sv->model_id));
    buf_fmt(&b, "\",\"object\":\"model\",\"created\":%lld,\"owned_by\":\"stoke\"}]}\n",
            (long long)0);
    if (b.oom) {
        respond_error(c, 500, "server_error", "out of memory");
    } else {
        respond(c, 200, "application/json", b.b, b.len);
    }
    buf_free(&b);
}

/* ---- routing ------------------------------------------------------------ */

static int path_is(const HttpRequest* r, const char* buf, const char* want) {
    size_t n = strlen(want);
    return r->path_len == n && memcmp(buf + r->path_off, want, n) == 0;
}

static int method_is(const HttpRequest* r, const char* buf, const char* want) {
    size_t n = strlen(want);
    return r->method_len == n && memcmp(buf + r->method_off, want, n) == 0;
}

/* ▶▶ A WEB PAGE MAY NOT USE THIS SERVER. Security audit 2026-11-09.
 *
 * Nothing here authenticates: whoever reaches the port runs the model. On
 * loopback that means this machine, but one program on this machine runs
 * other people's code and can dial 127.0.0.1 -- the web browser. A page has
 * two ways in, and each leaves a mark no client of this server leaves:
 *
 *   - AN ORDINARY CROSS-SITE REQUEST. A fetch() with a text/plain body is a
 *     "simple" request: the browser sends it without asking first and only
 *     hides the RESPONSE from the page, so the generation runs either way. The
 *     browser marks every such request with an Origin header, and curl, the
 *     OpenAI SDKs and Lorren's host never send one. Any Origin: 403, wherever
 *     the server is bound.
 *   - DNS REBINDING. The page's own name is re-pointed at 127.0.0.1, which
 *     makes its requests same-origin, and a same-origin GET carries no Origin.
 *     Its Host header still names the page's site. Bound to 127.0.0.1, every
 *     legitimate client dials a loopback name, so any other Host: 403. Bound
 *     elsewhere, the server was opened to the names its clients use for that
 *     address, and the check would refuse exactly them.
 *
 * What still gets through, on purpose: a GET made without CORS (an <img>, a
 * <script>) from a page elsewhere carries no Origin and names 127.0.0.1 in
 * Host. It can reach only /health and /v1/models, both of which only read, and
 * the browser shows the page nothing of the answer.
 *
 * Both lookups take the LAST header of that name, as every other header read
 * here does. A browser sends exactly one Host, which a page cannot set, so a
 * second Host line can only come from a client that could reach the port
 * without one. */
static int refused_web_request(const Server* sv, const HttpRequest* r,
                               const char* buf) {
    if (http_header(r, buf, "origin", NULL)) return 1;
    if (!sv->loopback_only) return 0;
    u32         len  = 0;
    const char* host = http_header(r, buf, "host", &len);
    return host && !http_host_is_loopback(host, len);
}

static int count_host_headers(const HttpRequest* r, const char* buf) {
    int count = 0;
    for (u32 k = 0; k < r->n_headers; k++) {
        const HttpHeader* h = &r->headers[k];
        if (h->name_len != 4) continue;
        const char* p = buf + h->name_off;
        if ((p[0] | 32) == 'h' && (p[1] | 32) == 'o' &&
            (p[2] | 32) == 's' && (p[3] | 32) == 't') {
            count++;
        }
    }
    return count;
}

static void handle_request(Server* sv, Conn* c, const HttpRequest* r) {
    c->keep_alive = r->keep_alive;

    if (r->http_minor >= 1 && count_host_headers(r, c->in) != 1) {
        respond_error(c, 400, "invalid_request_error",
                      "HTTP/1.1 requires exactly one Host header");
        return;
    }

    if (refused_web_request(sv, r, c->in)) {
        respond_error(c, 403, "invalid_request_error",
                      "requests from web pages are refused");
        return;
    }

    if (path_is(r, c->in, "/health")) {
        if (!method_is(r, c->in, "GET")) {
            respond_error(c, 405, "invalid_request_error", "use GET /health");
            return;
        }
        static const char ok[] = "{\"status\":\"ok\"}\n";
        respond(c, 200, "application/json", ok, sizeof ok - 1);
        return;
    }

    if (path_is(r, c->in, "/v1/chat/completions")) {
        if (!method_is(r, c->in, "POST")) {
            respond_error(c, 405, "invalid_request_error",
                          "use POST /v1/chat/completions");
            return;
        }
        handle_chat(sv, c, r);
        return;
    }

    if (path_is(r, c->in, "/v1/completions")) {
        if (!method_is(r, c->in, "POST")) {
            respond_error(c, 405, "invalid_request_error",
                          "use POST /v1/completions");
            return;
        }
        handle_completions(sv, c, r);
        return;
    }

    if (path_is(r, c->in, "/v1/models")) {
        if (!method_is(r, c->in, "GET")) {
            respond_error(c, 405, "invalid_request_error", "use GET /v1/models");
            return;
        }
        handle_models(sv, c);
        return;
    }

    respond_error(c, 404, "invalid_request_error", "unknown endpoint");
}

/* ---- the loop ----------------------------------------------------------- */

static void service_read(Server* sv, Conn* c) {
    if (c->in_cap == 0) {
        c->in = (char*)malloc(IN_CAP_INITIAL);
        if (!c->in) {
            conn_close(sv, c);
            return;
        }
        c->in_cap = IN_CAP_INITIAL;
    }

    if (c->in_len == c->in_cap) {
        if (c->in_cap >= IN_CAP_MAX) {
            /* The parser's own caps should have refused this first; reaching
             * here means the request is legal-so-far and simply enormous. */
            respond_error(c, 413, "invalid_request_error", "request is too large");
            return;
        }
        size_t want = c->in_cap * 2;
        if (want > IN_CAP_MAX) want = IN_CAP_MAX;
        char* nb = (char*)realloc(c->in, want);
        if (!nb) {
            conn_close(sv, c);
            return;
        }
        c->in     = nb;
        c->in_cap = want;
    }

    i64 n = net_recv(c->s, c->in + c->in_len, c->in_cap - c->in_len);
    if (n == NET_WOULD_BLOCK) {
        /* ▶▶ NOTHING NEW ON THE SOCKET IS NOT THE SAME AS NOTHING TO DO, and
         * this is the whole of pipelining. A client that wrote two requests in
         * one call has both sitting in `in`; the first recv() took them
         * together, so no further byte is coming and select() will never call
         * this socket readable again. Returning here answers request one and
         * leaves request two to sit until the idle reaper closes the
         * connection a minute later -- which is what this did until
         * tests/serve_pipeline.c was pointed at it (2026-08-29).
         *
         * With an empty buffer there genuinely is nothing to do. */
        if (c->in_len == 0) return;
    } else if (n <= 0) { /* NET_CLOSED or NET_ERR: the client is gone either way */
        conn_close(sv, c);
        return;
    } else {
        c->in_len += (size_t)n;
        c->last_active_ms = now_ms();
    }

    HttpRequest r;
    HttpError   he;
    HttpParseStatus st = http_parse(c->in, c->in_len, &r, &he);
    if (st == HTTP_PARSE_NEED_MORE) return;
    if (st == HTTP_PARSE_ERROR) {
        respond_error(c, he.status, "invalid_request_error",
                      he.reason ? he.reason : "malformed request");
        return;
    }

    if (sv->verbose) {
        fprintf(stderr, "stoke serve: %.*s %.*s\n", (int)r.method_len,
                c->in + r.method_off, (int)r.path_len, c->in + r.path_off);
    }

    size_t used = (size_t)r.head_len + r.body_len;
    handle_request(sv, c, &r);
    /* Retired AFTER handling, because every field of `r` and every JSON slice
     * points into these bytes. Retiring first would hand the handler a buffer
     * that had already moved under it. */
    conn_consume(c, used);
}

static void service_write(Server* sv, Conn* c) {
    while (c->out_sent < c->out.len) {
        i64 n = net_send(c->s, c->out.b + c->out_sent, c->out.len - c->out_sent);
        if (n == NET_WOULD_BLOCK) break;
        if (n < 0) {
            conn_close(sv, c);
            return;
        }
        c->out_sent += (size_t)n;
    }

    if (c->out_sent < c->out.len) {
        /* ▶▶ THE SLOW-CLIENT POLICY, and it is a policy rather than a bug
         * guard. A reader that stops reading mid-stream cannot be allowed to
         * make this process buy memory on its behalf for as long as it likes,
         * and it must never be allowed to make the SCHEDULER wait -- every
         * other client's tokens come off the same loop. So the backpressure
         * stops at this connection's own buffer: past the cap, the client is
         * disconnected and ITS request is cancelled, which returns the KV
         * blocks it was holding. Nobody else notices. */
        if (c->state == CONN_STREAM &&
            c->out.len - c->out_sent > sv->max_pending) {
            if (sv->verbose) {
                fprintf(stderr,
                        "stoke serve: stream id=%llu dropped -- %zu bytes "
                        "unread past the %zu-byte cap\n",
                        (unsigned long long)c->req_id,
                        c->out.len - c->out_sent, sv->max_pending);
            }
            conn_close(sv, c); /* cancels the request on the way out */
        }
        return;
    }

    /* Fully drained. Rewound rather than freed: a stream's next token reuses
     * the allocation instead of asking the allocator once per token. */
    c->out.len        = 0;
    c->out_sent       = 0;
    c->last_active_ms = now_ms();

    /* A stream that has not sent its sentinel is not a finished request, no
     * matter how empty its buffer is right now. */
    if (c->state == CONN_STREAM && !c->stream_done) return;

    /* ▶▶ COUNTED HERE, AND ONLY HERE, BECAUSE `completed` IS WHAT ENDS THE
     * LOOP. Counting a request when its response was BUILT is a whole answer
     * short: finish_chat() runs in service_generation(), which is the last
     * thing in a loop turn, so the count would reach max_requests with the
     * body still sitting in c->out and the next while-check would exit and
     * close the socket under it. That is not a hypothetical -- it is what this
     * server did the first time it was pointed at curl (2026-08-29): the
     * generation ran, the log said `finish=stop`, and the client got
     * `curl: (52) Empty reply from server`.
     *
     * It also makes the count mean the same thing for every response. An error
     * reply is a served request; when only the two success paths counted, a
     * session of 400s never reached max_requests at all and the server sat
     * there until something killed it -- a gate hang whose cause is invisible.
     *
     * Every response passes through here exactly once, including the
     * zero-length one respond() falls back to when it runs out of memory. */
    sv->completed++;

    if (!c->keep_alive) {
        conn_close(sv, c);
        return;
    }
    c->state = CONN_READ;

    /* A pipelining client may already have sent the next request; without this
     * it would sit in the buffer until the client wrote something more, which
     * for a client waiting on a response is never. */
    if (c->in_len > 0) service_read(sv, c);
}

/* An engine failure, reported to whichever kind of response is in flight.
 *
 * ⚠ A STREAM CANNOT BE TOLD. Its 200 and its headers left before the first
 * token existed, so there is no status code left to change -- writing an error
 * envelope into the middle of a chunked body produces neither an error nor a
 * response, just corruption the client parses as content. Dropping the
 * connection is the only honest signal, and it is the one SSE clients already
 * understand. */
static void generation_failed(Server* sv, Conn* c, const char* why) {
    if (c->state == CONN_STREAM) {
        conn_close(sv, c);
        return;
    }
    c->req_id = 0;
    conn_release_request(sv, c);
    respond_error(c, 500, "server_error", why);
}

static void service_generation(Server* sv) {
    /* An orphan needs a step too: its cancel takes effect at the next step
     * boundary, and with no other traffic there would never be one. */
    int any = sv->n_orphans > 0;
    for (int i = 0; i < MAX_CONNS; i++) {
        ConnState st = sv->conns[i].state;
        if (st == CONN_GEN || (st == CONN_STREAM && !sv->conns[i].stream_done)) {
            any = 1;
        }
    }
    if (!any) return;
    if (now_ms() < sv->step_retry_at_ms) return;

    uint32_t     rows = 0;
    stoke_status st   = stoke_step(sv->e, &rows);
    if (st == STOKE_ERR_OUT_OF_MEMORY) {
        /* ▶ NOTHING RAN AND NOTHING IS LOST (stoke.h, audit 2026-11-12 E-031
         * item 1): every request is where it was, so it is RETRIED, not
         * failed. After a pause: while anything generates the loop waits 0 ms,
         * so retrying at once would spin a core against an allocator that has
         * just said no. Logged at most every five seconds. */
        sv->step_retry_at_ms = now_ms() + 50.0;
        if (now_ms() - sv->oom_noted_ms >= 5000.0) {
            fprintf(stderr, "stoke serve: %s\n", stoke_last_error());
            sv->oom_noted_ms = now_ms();
        }
        return;
    }
    if (st != STOKE_OK) {
        for (int i = 0; i < MAX_CONNS; i++) {
            Conn* c = &sv->conns[i];
            if (c->state != CONN_GEN && c->state != CONN_STREAM) continue;
            if (c->state == CONN_STREAM && c->stream_done) continue;
            generation_failed(sv, c, "the engine failed to step");
        }
        return;
    }

    for (int i = 0; i < MAX_CONNS; i++) {
        Conn* c = &sv->conns[i];
        if (c->state != CONN_GEN && c->state != CONN_STREAM) continue;
        if (c->state == CONN_STREAM && c->stream_done) continue;

        int     streaming = (c->state == CONN_STREAM);
        int32_t finish    = STOKE_FINISH_NONE;

        /* max_tokens bounds generation and gen_cap is max_tokens+4, so this
         * cannot legitimately fill -- but polling with a zero cap is argument
         * misuse, and an engine that over-produced would turn a bug of ours
         * into an error the client sees as ours. Cancel and finish instead. */
        if (c->n_gen >= c->gen_cap) {
            stoke_cancel(sv->e, c->req_id);
            orphan_add(sv, c->req_id); /* the finish below forgets the id */
            if (streaming) {
                stream_final(sv, c, STOKE_FINISH_MAX_TOKENS);
            } else {
                finish_chat(sv, c, STOKE_FINISH_MAX_TOKENS);
            }
            continue;
        }

        int32_t before = c->n_gen;
        int32_t k      = stoke_poll(sv->e, c->req_id, c->gen + c->n_gen,
                                    c->gen_cap - c->n_gen, &finish);
        if (k < 0) {
            generation_failed(sv, c, "the engine failed to poll");
            continue;
        }
        c->n_gen += k;

        /* Decoded in BOTH modes and on every batch, because a stop string must
         * be able to CANCEL generation the moment it appears -- which is
         * impossible for a path that waits until the end to decode. */
        if (k > 0 && !consume_tokens(sv, c, c->gen + before, k, streaming)) {
            continue; /* the connection is gone; consume_tokens closed it */
        }

        if (!streaming) {
            if (finish != STOKE_FINISH_NONE) finish_chat(sv, c, finish);
            continue;
        }
        if (finish != STOKE_FINISH_NONE && !stream_final(sv, c, finish)) {
            continue;
        }

        /* ▶ PUSHED NOW RATHER THAN NEXT TURN. The send is non-blocking, so the
         * cost of trying is a syscall that either moves the token or says
         * WOULD_BLOCK -- and the alternative adds a whole loop turn of latency
         * to every token, which is the exact quantity a streaming client is
         * measuring. */
        if (c->state == CONN_STREAM && c->out_sent < c->out.len) {
            service_write(sv, c);
        }
    }

    reap_orphans(sv);
}

static void reap_idle(Server* sv) {
    double now = now_ms();
    for (int i = 0; i < MAX_CONNS; i++) {
        Conn* c = &sv->conns[i];
        /* ▶▶▶ ONLY CONN_READ IS EVER IDLE, AND THE OTHERS ARE NOT A MATTER OF
         * DEGREE. This reaper exists for one thing: a client that opened a
         * socket and then said nothing, which would otherwise hold a slot
         * forever. That is CONN_READ and nothing else. Every other state is one
         * where WE owe the client bytes, and closing it discards an answer we
         * have already paid for.
         *
         * ⚠⚠ IT USED TO REAP CONN_WRITE, AND THAT DESTROYED FINISHED
         * RESPONSES. `last_active` is stamped when bytes move, so a request
         * whose GENERATION takes longer than the timeout arrives at CONN_WRITE
         * already stale -- and was closed on the very next turn, after the
         * engine had done all the work and the log had recorded
         * `finish=length`. The client saw `curl: (52) Empty reply from server`.
         * Found on the TSan leg, where a forward pass is slow enough to cross
         * sixty seconds; in production it is any long generation, any large
         * prompt, any busy server. A timeout that measures how long OUR work
         * took, and then punishes the client for it, is not a timeout. */
#ifdef STOKE_MUT_REAP_WRITE
        /* ⚠ DELIBERATELY WRONG -- the pre-fix reaper, restored. It also closes
         * CONN_WRITE, which throws away responses the engine has already
         * produced whenever generation outlasts the timeout. Built only by
         *   mingw32-make BUILDDIR=build/win-mut-reaper \
         *                EXTRA_CFLAGS=-DSTOKE_MUT_REAP_WRITE=1
         * to prove tests/serve_golden.sh's --idle-timeout guard can fail. It
         * announces itself, because a build that silently dropped its -D is a
         * CLEAN binary and the leg would then report "the gate did not catch
         * it" about a mutant that was never there. */
        if (c->state == CONN_FREE || c->state == CONN_GEN ||
            c->state == CONN_STREAM) {
            continue;
        }
#else
        if (c->state != CONN_READ) continue;
#endif
        if (now - c->last_active_ms > (double)sv->idle_secs * 1000.0) {
            conn_close(sv, c);
        }
    }
}

/* ▶▶ WITH NO --host THE SERVER LISTENS ON BOTH LOOPBACKS, 127.0.0.1 AND [::1],
 * ON ONE PORT (audit 2026-11-12, E-028 item 6). It used to listen on 127.0.0.1
 * alone, so a client that resolves `localhost` to ::1 first was refused there
 * -- Node before 20 never falls back, and on Windows one that does pays about
 * two seconds of connect retries first -- while the Host check accepted
 * [::1], an address nothing listened on. Holding [::1] ourselves also means
 * no other program can take that port there and answer our clients.
 *
 * A --host someone typed is that one address and nothing more. A machine with
 * no IPv6 loopback serves 127.0.0.1 and says so; [::1] taken by another
 * program on the port asked for is a failure, exactly as a taken 127.0.0.1
 * is, and with port 0 it just means drawing another ephemeral port.
 *
 * Returns how many listeners are in `lis` (1 or 2), or 0 having printed why. */
static int open_listeners(const ServerOpts* so, NetSock lis[MAX_LISTENERS]) {
    for (int attempt = 0; attempt < 16; attempt++) {
        lis[0] = net_listen(so->bind_addr, so->port, MAX_CONNS);
        if (lis[0] == NET_INVALID_SOCK) {
            fprintf(stderr, "stoke serve: %s\n", net_error());
            return 0;
        }
        if (so->bind_addr) return 1;

        u16 port = net_port_of(lis[0]);
        lis[1]   = net_listen("::1", port, MAX_CONNS);
        if (lis[1] != NET_INVALID_SOCK) return 2;
        if (!net_error_in_use()) {
            fprintf(stderr,
                    "stoke serve: note -- no IPv6 loopback here (%s); "
                    "listening on 127.0.0.1 only\n",
                    net_error());
            return 1;
        }
        net_close(lis[0]);
        if (so->port != 0) {
            fprintf(stderr,
                    "stoke serve: port %u is taken on [::1] by another "
                    "program, which would answer every client that resolves "
                    "localhost to ::1 (%s)\n",
                    (unsigned)port, net_error());
            return 0;
        }
    }
    fprintf(stderr, "stoke serve: no ephemeral port was free on both "
                    "127.0.0.1 and [::1] in 16 tries\n");
    return 0;
}

int server_run(const char* gguf_path, const stoke_open_opts* engine_opts,
               const ServerOpts* srv_opts) {
    ServerOpts so;
    memset(&so, 0, sizeof so);
    if (srv_opts) so = *srv_opts;

    Server sv;
    memset(&sv, 0, sizeof sv);
    sv.verbose     = so.verbose;
    sv.next_req_id = 1;
    sv.ping_ms     = so.sse_ping_ms > 0 ? so.sse_ping_ms : SSE_PING_MS_DEFAULT;
    sv.max_pending = so.sse_max_pending > 0 ? so.sse_max_pending
                                            : SSE_MAX_PENDING_DEFAULT;
    sv.send_buffer = so.sse_send_buffer;
    sv.idle_secs   = so.idle_timeout_secs > 0 ? so.idle_timeout_secs
                                             : IDLE_TIMEOUT_SECS;
    /* NULL is both loopbacks (open_listeners). Any other --host, even another
     * spelling of the same address, is typed out by someone choosing what to
     * serve, and turns the Host check off. */
    sv.loopback_only = !so.bind_addr || strcmp(so.bind_addr, "127.0.0.1") == 0 ||
                       strcmp(so.bind_addr, "::1") == 0;
    for (int i = 0; i < MAX_CONNS; i++) sv.conns[i].s = NET_INVALID_SOCK;

    sv.e = stoke_open(gguf_path, engine_opts);
    if (!sv.e) {
        fprintf(stderr, "stoke serve: %s\n", stoke_last_error());
        return 1;
    }
    sv.max_ctx   = stoke_max_ctx(sv.e);
    sv.eos_id    = stoke_eos_id(sv.e);
    sv.seed_salt = start_salt(sv.e);

    /* The model id /v1/models reports: the GGUF's basename with its extension
     * removed. Both separators are checked because a Windows path may carry
     * either, and this is a user-supplied argument rather than something the
     * program built. */
    {
        const char* base = gguf_path;
        for (const char* p = gguf_path; *p; p++) {
            if (*p == '/' || *p == '\\') base = p + 1;
        }
        snprintf(sv.model_id, sizeof sv.model_id, "%s", base);
        size_t n = strlen(sv.model_id);
        if (n > 5 && strcmp(sv.model_id + n - 5, ".gguf") == 0) {
            sv.model_id[n - 5] = '\0';
        }
        if (sv.model_id[0] == '\0') snprintf(sv.model_id, sizeof sv.model_id, "stoke");
    }

    /* Asked ONCE, at startup, exactly as stoke.h says to: it is a fact about
     * the model and cannot change between requests. */
    if (!stoke_has_chat_template(sv.e)) {
        fprintf(stderr, "stoke serve: warning -- this model has no chat "
                        "template; /v1/chat/completions will answer 501\n");
    }

    /* The backlog is sized to the connection table, not to a round number:
     * the loop below accepts ONE connection per turn, and a turn is a whole
     * forward step once anything is generating, so a burst of N clients
     * waits in this queue for up to N steps. At 16 a 32-client burst had 13
     * refused at connect (2026-09-18, the @32 sitting): Windows answers a
     * full backlog with a reset, which the client sees as "actively refused"
     * and no retry. MAX_CONNS deep, every connection the table could hold
     * can wait its turn. */
    NetSock lis[MAX_LISTENERS];
    int     n_lis = open_listeners(&so, lis);
    if (n_lis == 0) {
        stoke_close(sv.e);
        return 1;
    }
    for (int li = 0; li < n_lis; li++) {
        if (net_set_nonblocking(lis[li]) != 0) {
            fprintf(stderr, "stoke serve: %s\n", net_error());
            for (int k = 0; k < n_lis; k++) net_close(lis[k]);
            stoke_close(sv.e);
            return 1;
        }
    }

#ifdef STOKE_MUT_REAP_WRITE
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_REAP_WRITE "
                    "(the reaper closes CONN_WRITE, discarding finished "
                    "responses). NEVER use this binary for anything but "
                    "the mutation leg.\n");
#endif
#ifdef STOKE_MUT_ROLE_EVERY_CHUNK
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_ROLE_EVERY_CHUNK "
                    "(role on every delta). NEVER use this binary for anything "
                    "but the mutation leg.\n");
#endif
    /* ▶ A6's five: each parses a sampling parameter, validates it, reports 200,
     * and then drops it on the floor on the way into the request -- the exact
     * defect the surface exists to prevent, and the one that cannot be seen by
     * reading a response, because what comes back is fluent either way. */
#ifdef STOKE_MUT_SRV_DROP_TEMPERATURE
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_SRV_DROP_TEMPERATURE "
                    "(temperature accepted and not delivered). NEVER use this "
                    "binary for anything but the mutation leg.\n");
#endif
#ifdef STOKE_MUT_SRV_DROP_TOPK
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_SRV_DROP_TOPK "
                    "(top_k accepted and not delivered). NEVER use this binary "
                    "for anything but the mutation leg.\n");
#endif
#ifdef STOKE_MUT_SRV_DROP_TOPP
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_SRV_DROP_TOPP "
                    "(top_p accepted and not delivered). NEVER use this binary "
                    "for anything but the mutation leg.\n");
#endif
#ifdef STOKE_MUT_SRV_DROP_PENALTY
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_SRV_DROP_PENALTY "
                    "(repeat_penalty accepted and not delivered). NEVER use this "
                    "binary for anything but the mutation leg.\n");
#endif
#ifdef STOKE_MUT_SRV_DROP_SEED
    fprintf(stderr, "stoke serve: MUTANT BUILD -- STOKE_MUT_SRV_DROP_SEED "
                    "(a client's seed ignored in favour of the request id). "
                    "NEVER use this binary for anything but the mutation leg.\n");
#endif

    /* Printed BEFORE the loop and flushed, so a script can wait on this line;
     * with port 0 it is the only way to learn where the server actually is. */
    printf("stoke serve: listening on %s:%u  ctx=%u\n",
           so.bind_addr ? so.bind_addr : "127.0.0.1",
           (unsigned)net_port_of(lis[0]), sv.max_ctx);
    /* A line of its own, AFTER the one scripts and Lorren read the port from,
     * so neither has to learn a new format. */
    if (n_lis == 2) {
        printf("stoke serve: also listening on [::1]:%u\n",
               (unsigned)net_port_of(lis[1]));
    }
    fflush(stdout);

    /* ▶ A DEADLINE, NOT A KILL. See ServerOpts.max_seconds: the sanitizer soak
     * needs the process to END ITSELF, because LeakSanitizer reports at exit
     * and a killed server is one whose leaks were never looked at. */
    double stop_at_ms = so.max_seconds > 0
                            ? now_ms() + (double)so.max_seconds * 1000.0
                            : 0.0;

    while ((so.max_requests == 0 || sv.completed < so.max_requests) &&
           (stop_at_ms == 0.0 || now_ms() < stop_at_ms)) {
        NetWait w[MAX_CONNS + MAX_LISTENERS];
        /* ▶▶ WHICH CONNECTION EACH WAIT ENTRY BELONGS TO (-1 = the listener),
         * carried EXPLICITLY rather than re-derived by walking the connections
         * in the same order a second time.
         *
         * ⚠ The re-derivation is what this replaces, and it was wrong in a way
         * that is invisible from the outside: accept() runs BETWEEN the two
         * walks and fills the lowest free slot, so a connection that had no
         * entry when the set was built has a state by the time the set is
         * dispatched. Every later connection then reads its NEIGHBOUR's
         * readiness, and the last one reads w[n] -- past what net_wait() wrote,
         * so uninitialised stack. The visible cost is only a turn of latency,
         * because a wrongly-reported ready socket just answers WOULD_BLOCK and
         * a wrongly-reported idle one is polled again 50 ms later; that is
         * exactly why no black-box test in this gate can see it, and why the
         * fix is to remove the coupling rather than to test for it. */
        int     wconn[MAX_CONNS + MAX_LISTENERS];
        int     n = 0;
        int     generating = 0;

        /* The heartbeat, checked against each stream's own last write, BEFORE
         * the wait set is built so a ping queued here gets a slot in it rather
         * than waiting a turn. It fires only in the gap this server actually
         * has -- prefill of a long prompt, or a scheduler busy with other
         * sequences -- and never during steady generation, where the tokens
         * are the heartbeat. */
        for (int i = 0; i < MAX_CONNS; i++) {
            Conn* c = &sv.conns[i];
            if (c->state != CONN_STREAM || c->stream_done) continue;
            if (now_ms() - c->last_out_ms >= (double)sv.ping_ms) {
                sse_chunk(c, ": ping\n\n", sizeof ": ping\n\n" - 1);
            }
        }

        int free_slots = 0;
        for (int i = 0; i < MAX_CONNS; i++) {
            if (sv.conns[i].state == CONN_FREE) free_slots++;
        }
        /* The listeners come first, so w[0..lis_in_set) are they exactly
         * when there is a slot to accept into. */
        int lis_in_set = free_slots > 0 ? n_lis : 0;
        for (int li = 0; li < lis_in_set; li++) {
            w[n].s          = lis[li];
            w[n].want_read  = 1;
            w[n].want_write = 0;
            wconn[n]        = -1;
            n++;
        }
        for (int i = 0; i < MAX_CONNS; i++) {
            Conn* c = &sv.conns[i];
            if (c->state == CONN_FREE) continue;
            if (c->state == CONN_GEN) {
                generating = 1;
                w[n].s          = c->s;
                w[n].want_read  = 1;
                w[n].want_write = 0;
                w[n].can_read = w[n].can_write = 0;
                wconn[n]        = i;
                n++;
                continue;
            }
            if (c->state == CONN_STREAM) {
                if (!c->stream_done) generating = 1;
                /* ▶ READ-POLLED ONLY WHILE GENERATING: that is when a closed
                 * peer has a request left to cancel. Once the stream is done
                 * there is nothing to cancel, and a client that pipelined its
                 * next request would keep the socket readable -- its bytes are
                 * only peeked -- so select() would return at once on every
                 * turn and the loop would spin until the client read the rest
                 * of this response (2026-11-25 audit, G-08). A done stream with
                 * nothing left to send takes no slot, as before E-024. */
                if (c->stream_done && c->out_sent >= c->out.len) continue;
                w[n].s          = c->s;
                w[n].want_read  = !c->stream_done;
                w[n].want_write = (c->out_sent < c->out.len);
                w[n].can_read = w[n].can_write = 0;
                wconn[n]        = i;
                n++;
                continue;
            }
            w[n].s          = c->s;
            w[n].want_read  = (c->state == CONN_READ);
            w[n].want_write = (c->state == CONN_WRITE ||
                               c->state == CONN_STREAM);
            w[n].can_read = w[n].can_write = 0;
            wconn[n]        = i;
            n++;
        }

        /* ▶ THE TIMEOUT IS THE WHOLE SCHEDULING POLICY. With a request in
         * flight it is 0: check the sockets, then immediately run a forward
         * pass. Idle, it is 50 ms, so a server with no work costs nothing. */
        /* A step waiting out an out-of-memory pause is not one to rush. */
        if (now_ms() < sv.step_retry_at_ms) generating = 0;
        int rc = net_wait(w, n, generating ? 0 : 50);
        if (rc == NET_ERR) {
            fprintf(stderr, "stoke serve: %s\n", net_error());
            break;
        }

        for (int li = 0; li < lis_in_set; li++) {
            if (!w[li].can_read) continue;
            /* Drain all pending accepts up to free_slots so a burst does not
             * wait one forward step per client (CRIT-7). */
            while (free_slots > 0) {
                NetSock cs = net_accept(lis[li]);
                if (cs == NET_INVALID_SOCK) break;
                if (net_set_nonblocking(cs) != 0) {
                    net_close(cs);
                    continue;
                }
                net_set_nodelay(cs);
                if (sv.send_buffer > 0) {
                    net_set_send_buffer(cs, sv.send_buffer);
                }
                for (int i = 0; i < MAX_CONNS; i++) {
                    if (sv.conns[i].state != CONN_FREE) continue;
                    Conn* c = &sv.conns[i];
                    memset(c, 0, sizeof *c);
                    c->s              = cs;
                    c->state          = CONN_READ;
                    c->keep_alive     = 1;
                    c->last_active_ms = now_ms();
                    cs                = NET_INVALID_SOCK;
                    free_slots--;
                    break;
                }
                /* No slot after all (a race with our own count): refuse by
                 * closing rather than leaking the descriptor. */
                net_close(cs);
            }
        }
        /* Driven by the wait set, not by the connection table: an entry knows
         * which connection it was built for, and a connection accepted just
         * above has no entry at all -- it is simply not serviced this turn,
         * which is correct, because nothing sampled its socket. */
        for (int k = 0; k < n; k++) {
            if (wconn[k] < 0) continue; /* the listener, handled above */
            Conn*    c = &sv.conns[wconn[k]];
            NetWait* e = &w[k];
            if (c->state == CONN_FREE) continue;
            if ((c->state == CONN_GEN || c->state == CONN_STREAM) &&
                e->can_read && net_peek_closed(c->s)) {
                conn_close(&sv, c);
                continue;
            }
            if (c->state == CONN_GEN) continue;
            if (c->state == CONN_READ && e->can_read) service_read(&sv, c);
            /* Re-checked, not else-if: service_read may have moved this
             * connection to CONN_WRITE with a complete response already built,
             * or to CONN_STREAM with the head queued, and waiting a whole loop
             * turn to start sending would add a scheduling delay to every
             * request that never blocked. */
            if ((c->state == CONN_WRITE || c->state == CONN_STREAM) &&
                (e->can_write || e->can_read)) {
                service_write(&sv, c);
            }
        }

        service_generation(&sv);
        reap_idle(&sv);
    }

    for (int i = 0; i < MAX_CONNS; i++) {
        if (sv.conns[i].state != CONN_FREE) conn_close(&sv, &sv.conns[i]);
    }
    buf_free(&sv.scratch);
    for (int li = 0; li < n_lis; li++) net_close(lis[li]);
    stoke_close(sv.e);
    if (sv.verbose) {
        fprintf(stderr, "stoke serve: %d requests completed, exiting\n",
                sv.completed);
    }
    return 0;
}
