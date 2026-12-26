/* acp_server.c — dsco as an Agent Client Protocol agent (stdio JSON-RPC 2.0).
 *
 * The ACP surface is deliberately small and bounded:
 *   initialize, session/new, session/prompt, session/cancel, session/close.
 * A prompt turn runs a child `dsco --output-format stream-json`; its events are
 * translated to session/update (agent_message_chunk, tool_call,
 * tool_call_update, usage_update). Approval asks the child cannot answer
 * headlessly are bridged to session/request_permission. stdin stays polled
 * during a turn so session/cancel ends it with stopReason "cancelled".
 *
 * A prompt is executed by a fresh, governed headless dsco child. The adapter
 * owns the native router state and chooses the model for the next turn. This
 * keeps Buzz as the transport/harness while DSCO retains model-routing and
 * capability-gate authority.
 */

#include "acp_server.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>

#include "config.h"
#include "router.h"
#include "tools.h"
#include "json_util.h"

#define ACP_LINE_MAX (4 * 1024 * 1024)
#define ACP_TEXT_MAX (1024 * 1024)
#define ACP_SESSION_MAX 64
#define ACP_MODEL_MAX 128
#define ACP_OUTPUT_MAX (1024 * 1024)

/* ACP can carry large prompts, but the process stack must stay small: Buzz
 * launches us under a harness with an implementation-defined stack limit. */
static char g_line[ACP_LINE_MAX];
static char g_params[ACP_TEXT_MAX + 4];
static char g_prompt[ACP_TEXT_MAX + 4];
static char g_output[ACP_OUTPUT_MAX];
static char g_json_scratch[ACP_TEXT_MAX + 4];
static char g_child_prompt[ACP_TEXT_MAX + 9000];

typedef struct {
    bool used;
    char id[64];
    char cwd[1024];
    char system_prompt[8192];
    char model[ACP_MODEL_MAX];
    int turns;
} acp_session_t;

static router_t g_acp_router;
static acp_session_t g_sessions[ACP_SESSION_MAX];
static volatile sig_atomic_t g_cancelled = 0;
static pid_t g_child_pid = -1;
static unsigned long g_session_seq = 0;
static const char *g_dsco_bin = "dsco";

static void json_escape(FILE *out, const char *text) {
    if (!text) return;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        switch (*p) {
            case '"': fputs("\\\"", out); break;
            case '\\': fputs("\\\\", out); break;
            case '\n': fputs("\\n", out); break;
            case '\r': fputs("\\r", out); break;
            case '\t': fputs("\\t", out); break;
            default:
                if (*p < 0x20) fprintf(out, "\\u%04x", (unsigned)*p);
                else fputc(*p, out);
        }
    }
}

static void rpc_result_prefix(const char *id) {
    fprintf(stdout, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":", id && id[0] ? id : "null");
}

static void rpc_error(const char *id, int code, const char *message) {
    fprintf(stdout, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":%d,\"message\":\"",
            id && id[0] ? id : "null", code);
    json_escape(stdout, message ? message : "error");
    fputs("\"}}\n", stdout);
    fflush(stdout);
}

static void rpc_update_text(const char *session_id, const char *text) {
    fputs("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"", stdout);
    json_escape(stdout, session_id);
    fputs("\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"", stdout);
    json_escape(stdout, text ? text : "");
    fputs("\"}}}}\n", stdout);
    fflush(stdout);
}

static bool json_raw_value(const char *json, const char *key, char *out, size_t cap) {
    char pattern[128];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (!p) return false;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return false;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    const char *start = p;
    bool quoted = *p == '"';
    bool escaped = false;
    int depth = 0;
    if (!quoted && (*p == '{' || *p == '[')) {
        char open = *p, close = open == '{' ? '}' : ']';
        for (; *p; ++p) {
            if (*p == '"' && !escaped) quoted = !quoted;
            if (!quoted) {
                if (*p == open) depth++;
                else if (*p == close && --depth == 0) { ++p; break; }
            }
            escaped = (*p == '\\' && !escaped);
            if (*p != '\\') escaped = false;
        }
    } else if (quoted) {
        ++p;
        for (; *p; ++p) {
            if (*p == '"' && !escaped) { ++p; break; }
            escaped = (*p == '\\' && !escaped);
            if (*p != '\\') escaped = false;
        }
    } else {
        while (*p && *p != ',' && *p != '}' && *p != '\n' && !isspace((unsigned char)*p)) ++p;
    }
    size_t n = (size_t)(p - start);
    if (n == 0 || n >= cap) return false;
    memcpy(out, start, n);
    out[n] = '\0';
    return true;
}

static bool json_string_value(const char *json, const char *key, char *out, size_t cap) {
    if (!json_raw_value(json, key, g_json_scratch, sizeof(g_json_scratch))) return false;
    if (g_json_scratch[0] != '"') return false;
    size_t oi = 0;
    for (size_t i = 1; g_json_scratch[i] && g_json_scratch[i] != '"' && oi + 1 < cap; ++i) {
        if (g_json_scratch[i] == '\\' && g_json_scratch[i + 1]) {
            ++i;
            switch (g_json_scratch[i]) {
                case 'n': out[oi++] = '\n'; break;
                case 'r': out[oi++] = '\r'; break;
                case 't': out[oi++] = '\t'; break;
                default: out[oi++] = g_json_scratch[i]; break;
            }
        } else out[oi++] = g_json_scratch[i];
    }
    out[oi] = '\0';
    return true;
}

typedef struct {
    char *out;
    size_t cap;
    bool got;
    bool overflow;
} acp_prompt_ctx_t;

static void acp_prompt_append(acp_prompt_ctx_t *c, const char *text) {
    if (!text || !text[0] || c->overflow) return;
    size_t used = strlen(c->out), n = strlen(text);
    if (used + n + (c->got ? 1 : 0) + 1 >= c->cap) { c->overflow = true; return; }
    if (c->got) c->out[used++] = '\n';
    memcpy(c->out + used, text, n + 1);
    c->got = true;
}

/* One ACP content block. Each block contributes once, in order: a text block's
 * text, an embedded text resource under its URI, or a resource link's URI.
 * Parsing per block (not scanning for a "text" token) keeps the common
 * {"type":"text","text":...} key order from matching the type value and the
 * key as two separate prompts, and decodes \uXXXX escapes. */
static void acp_prompt_block(const char *element, void *ctx) {
    acp_prompt_ctx_t *c = ctx;
    char *type = json_get_str(element, "type");
    if (!type || !strcmp(type, "text")) {
        char *text = json_get_str(element, "text");
        acp_prompt_append(c, text);
        free(text);
    } else if (!strcmp(type, "resource")) {
        char *res = json_get_raw(element, "resource");
        char *uri = res ? json_get_str(res, "uri") : NULL;
        char *text = res ? json_get_str(res, "text") : NULL;
        if (text && text[0]) {
            if (uri && uri[0]) {
                acp_prompt_append(c, "[resource]");
                acp_prompt_append(c, uri);
            }
            acp_prompt_append(c, text);
        }
        free(res); free(uri); free(text);
    } else if (!strcmp(type, "resource_link")) {
        char *uri = json_get_str(element, "uri");
        if (uri && uri[0]) {
            acp_prompt_append(c, "[resource_link]");
            acp_prompt_append(c, uri);
        }
        free(uri);
    }
    free(type);
}

/* ACP prompt is an array of content blocks; concatenate them with newlines. */
static bool prompt_text_from_params(const char *params, char *out, size_t cap) {
    acp_prompt_ctx_t c = {.out = out, .cap = cap};
    out[0] = '\0';
    (void)json_array_foreach(params, "prompt", acp_prompt_block, &c);
    return c.got && !c.overflow;
}

static acp_session_t *find_session(const char *id) {
    for (int i = 0; i < ACP_SESSION_MAX; ++i)
        if (g_sessions[i].used && strcmp(g_sessions[i].id, id) == 0) return &g_sessions[i];
    return NULL;
}

static acp_session_t *create_session(void) {
    for (int i = 0; i < ACP_SESSION_MAX; ++i) {
        if (!g_sessions[i].used) {
            acp_session_t *s = &g_sessions[i];
            memset(s, 0, sizeof(*s));
            s->used = true;
            snprintf(s->id, sizeof(s->id), "dsco-%ld-%lu", (long)getpid(), ++g_session_seq);
            const char *initial = getenv("DSCO_ACP_MODEL");
            snprintf(s->model, sizeof(s->model), "%s",
                     initial && initial[0] ? initial : DSCO_CLAUDE_SONNET_MODEL);
            return s;
        }
    }
    return NULL;
}

static const char *model_for_prompt(acp_session_t *session, const char *prompt, router_decision_t *decision) {
    int ctx_pct = session->turns > 20 ? 30 : 5;
    task_complexity_t complexity = router_classify_task(prompt, session->turns, 0, ctx_pct);
    const char *model_pin = getenv("DSCO_ACP_MODEL");
    const char *tier = getenv("DSCO_ACP_TRUST_TIER");
    if (!tier || !tier[0]) tier = getenv("DSCO_TRUST_TIER");
    *decision = router_decide_for_task(&g_acp_router, prompt, session->model, complexity,
                              g_acp_router.session_cost_usd, 0.0,
                              g_acp_router.consecutive_failures,
                              model_pin && model_pin[0], NULL, getenv("DSCO_ACP_PROVIDER"),
                              tier && tier[0] ? tier : "trusted");
    if (decision->should_switch && decision->model_id[0])
        snprintf(session->model, sizeof(session->model), "%s", decision->model_id);
    return session->model;
}

static bool append_text(char *out, size_t cap, const char *text) {
    size_t used = strlen(out), n = text ? strlen(text) : 0;
    if (used + n + 1 >= cap) return false;
    memcpy(out + used, text, n + 1);
    return true;
}

/* ── stdin line reader (unbuffered so poll() reflects pending input) ───── */

static char g_in_buf[ACP_LINE_MAX];
static size_t g_in_len = 0;
static bool g_in_eof = false;

/* Pop one complete line from the input buffer into g_line. */
static bool acp_take_line(void) {
    char *nl = memchr(g_in_buf, '\n', g_in_len);
    if (!nl) {
        if (g_in_eof && g_in_len > 0) { /* final unterminated line */
            size_t n = g_in_len < sizeof(g_line) - 1 ? g_in_len : sizeof(g_line) - 1;
            memcpy(g_line, g_in_buf, n);
            g_line[n] = '\0';
            g_in_len = 0;
            return true;
        }
        return false;
    }
    size_t n = (size_t)(nl - g_in_buf);
    size_t copy = n < sizeof(g_line) - 1 ? n : sizeof(g_line) - 1;
    memcpy(g_line, g_in_buf, copy);
    g_line[copy] = '\0';
    if (copy && g_line[copy - 1] == '\r') g_line[copy - 1] = '\0';
    memmove(g_in_buf, nl + 1, g_in_len - n - 1);
    g_in_len -= n + 1;
    return true;
}

/* Read available stdin bytes (non-blocking after poll). */
static void acp_fill_input(void) {
    if (g_in_eof) return;
    if (g_in_len >= sizeof(g_in_buf)) { g_in_len = 0; return; } /* oversize line: drop */
    ssize_t n = read(STDIN_FILENO, g_in_buf + g_in_len, sizeof(g_in_buf) - g_in_len);
    if (n > 0) g_in_len += (size_t)n;
    else if (n == 0 || (errno != EINTR && errno != EAGAIN)) g_in_eof = true;
}

/* ── child stream-json → ACP session/update translation ───────────────── */

#define ACP_TOOL_TRACK 64
#define ACP_PERM_PENDING 8

typedef struct {
    char id[128];
    char name[128];
    bool done;
} acp_tool_track_t;

typedef struct {
    bool used;
    long rpc_id;
    char child_request_id[64];
} acp_perm_t;

typedef struct {
    const acp_session_t *session;
    int child_in;
    acp_tool_track_t tools[ACP_TOOL_TRACK];
    int tool_count;
    acp_perm_t perms[ACP_PERM_PENDING];
    bool saw_result;
    bool max_turns;
    bool is_error;
} acp_run_t;

static long g_rpc_seq = 0;

static const char *acp_tool_kind(const char *name) {
    if (!name) return "other";
    if (!strcmp(name, "bash") || !strcmp(name, "Bash") || !strcmp(name, "run_command") ||
        !strcmp(name, "sandbox_run"))
        return "execute";
    if (!strcmp(name, "read_file") || !strcmp(name, "Read") || !strcmp(name, "list_directory"))
        return "read";
    if (!strcmp(name, "grep") || !strcmp(name, "grep_files") || !strcmp(name, "glob") ||
        !strcmp(name, "Grep") || !strcmp(name, "Glob"))
        return "search";
    if (!strcmp(name, "write_file") || !strcmp(name, "edit_file") || !strcmp(name, "Write") ||
        !strcmp(name, "Edit") || !strcmp(name, "apply_patch"))
        return "edit";
    if (!strcmp(name, "delete_file")) return "delete";
    if (!strcmp(name, "move_file")) return "move";
    if (strstr(name, "fetch") || strstr(name, "http") || strstr(name, "web")) return "fetch";
    return "other";
}

static void rpc_update_begin(const char *session_id, const char *kind) {
    fputs("{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"", stdout);
    json_escape(stdout, session_id);
    fputs("\",\"update\":{\"sessionUpdate\":\"", stdout);
    fputs(kind, stdout);
    fputc('"', stdout);
}

static void rpc_update_end(void) {
    fputs("}}}\n", stdout);
    fflush(stdout);
}

/* Emit a JSON value verbatim when it is a container, else as a string. */
static void emit_raw_or_string(const char *raw) {
    if (raw && (raw[0] == '{' || raw[0] == '[') && json_is_valid_container(raw)) fputs(raw, stdout);
    else { fputc('"', stdout); json_escape(stdout, raw ? raw : ""); fputc('"', stdout); }
}

static void acp_emit_tool_call(acp_run_t *run, const char *element) {
    char *id = json_get_str(element, "id");
    char *name = json_get_str(element, "name");
    char *input = json_get_raw(element, "input");
    if (run->tool_count < ACP_TOOL_TRACK) {
        acp_tool_track_t *t = &run->tools[run->tool_count++];
        snprintf(t->id, sizeof(t->id), "%s", id ? id : "");
        snprintf(t->name, sizeof(t->name), "%s", name ? name : "");
        t->done = false;
    }
    rpc_update_begin(run->session->id, "tool_call");
    fputs(",\"toolCallId\":\"", stdout); json_escape(stdout, id ? id : "");
    fputs("\",\"title\":\"", stdout); json_escape(stdout, name ? name : "tool");
    fputs("\",\"kind\":\"", stdout); fputs(acp_tool_kind(name), stdout);
    fputs("\",\"status\":\"pending\",\"rawInput\":", stdout);
    emit_raw_or_string(input);
    rpc_update_end();
    free(id); free(name); free(input);
}

static void acp_assistant_block(const char *element, void *ctx) {
    acp_run_t *run = ctx;
    char *type = json_get_str(element, "type");
    if (type && !strcmp(type, "text")) {
        char *text = json_get_str(element, "text");
        if (text && text[0]) rpc_update_text(run->session->id, text);
        free(text);
    } else if (type && !strcmp(type, "tool_use")) {
        acp_emit_tool_call(run, element);
    }
    free(type);
}

static void acp_tool_result_block(const char *element, void *ctx) {
    acp_run_t *run = ctx;
    char *id = json_get_str(element, "tool_use_id");
    char *content = json_get_str(element, "content");
    bool is_error = json_get_bool(element, "is_error", false);
    for (int i = 0; i < run->tool_count; i++)
        if (id && !strcmp(run->tools[i].id, id)) run->tools[i].done = true;
    rpc_update_begin(run->session->id, "tool_call_update");
    fputs(",\"toolCallId\":\"", stdout); json_escape(stdout, id ? id : "");
    fputs(is_error ? "\",\"status\":\"failed\"" : "\",\"status\":\"completed\"", stdout);
    fputs(",\"content\":[{\"type\":\"content\",\"content\":{\"type\":\"text\",\"text\":\"", stdout);
    json_escape(stdout, content ? content : "");
    fputs("\"}}]", stdout);
    rpc_update_end();
    free(id); free(content);
}

static void acp_emit_usage(const acp_session_t *s, const char *line) {
    char *usage = json_get_raw(line, "usage");
    long long in = usage ? json_get_i64(usage, "input_tokens", 0) : 0;
    long long out = usage ? json_get_i64(usage, "output_tokens", 0) : 0;
    long long cr = usage ? json_get_i64(usage, "cache_read_input_tokens", 0) : 0;
    long long cw = usage ? json_get_i64(usage, "cache_creation_input_tokens", 0) : 0;
    double cost = json_get_double(line, "total_cost_usd", 0.0);
    free(usage);
    rpc_update_begin(s->id, "usage_update");
    fprintf(stdout, ",\"used\":%lld,\"cost\":{\"amount\":%.6f,\"currency\":\"USD\"},"
                    "\"_meta\":{\"inputTokens\":%lld,\"outputTokens\":%lld,"
                    "\"cacheReadTokens\":%lld,\"cacheWriteTokens\":%lld}",
            in + out + cr + cw, cost, in, out, cr, cw);
    rpc_update_end();
}

static const acp_tool_track_t *acp_active_tool(const acp_run_t *run, const char *name) {
    for (int i = 0; i < run->tool_count; i++)
        if (!run->tools[i].done && (!name || !strcmp(run->tools[i].name, name)))
            return &run->tools[i];
    return NULL;
}

/* Child asks for permission: forward as session/request_permission. */
static void acp_forward_permission(acp_run_t *run, const char *line) {
    char *rid = json_get_str(line, "request_id");
    char *req = json_get_raw(line, "request");
    char *tool = req ? json_get_str(req, "tool_name") : NULL;
    char *input = req ? json_get_raw(req, "input") : NULL;
    char *desc = req ? json_get_str(req, "description") : NULL;
    acp_perm_t *slot = NULL;
    for (int i = 0; i < ACP_PERM_PENDING; i++)
        if (!run->perms[i].used) { slot = &run->perms[i]; break; }
    if (!slot || !rid) {
        /* No capacity: answer deny so the child never blocks indefinitely. */
        if (rid && run->child_in >= 0) {
            char resp[256];
            int n = snprintf(resp, sizeof(resp),
                "{\"type\":\"control_response\",\"response\":{\"request_id\":\"%s\",\"behavior\":\"deny\"}}\n", rid);
            if (n > 0) (void)!write(run->child_in, resp, (size_t)n);
        }
    } else {
        slot->used = true;
        slot->rpc_id = 900000 + (++g_rpc_seq);
        snprintf(slot->child_request_id, sizeof(slot->child_request_id), "%s", rid);
        const acp_tool_track_t *t = acp_active_tool(run, tool);
        fprintf(stdout, "{\"jsonrpc\":\"2.0\",\"id\":%ld,\"method\":\"session/request_permission\","
                        "\"params\":{\"sessionId\":\"", slot->rpc_id);
        json_escape(stdout, run->session->id);
        fputs("\",\"toolCall\":{\"toolCallId\":\"", stdout);
        json_escape(stdout, t ? t->id : rid);
        fputs("\",\"title\":\"", stdout);
        json_escape(stdout, tool ? tool : "tool");
        fputs("\",\"kind\":\"", stdout);
        fputs(acp_tool_kind(tool), stdout);
        fputs("\",\"status\":\"pending\",\"rawInput\":", stdout);
        emit_raw_or_string(input);
        fputs(",\"_meta\":{\"reason\":\"", stdout);
        json_escape(stdout, desc ? desc : "");
        fputs("\"}},\"options\":[{\"optionId\":\"allow_once\",\"name\":\"Allow once\",\"kind\":\"allow_once\"},"
              "{\"optionId\":\"reject_once\",\"name\":\"Reject\",\"kind\":\"reject_once\"}]}}\n", stdout);
        fflush(stdout);
    }
    free(rid); free(req); free(tool); free(input); free(desc);
}

/* Client answered a session/request_permission we sent. */
static bool acp_handle_permission_response(acp_run_t *run, const char *line, const char *id) {
    if (!run || !id[0]) return false;
    long rid = strtol(id, NULL, 10);
    for (int i = 0; i < ACP_PERM_PENDING; i++) {
        acp_perm_t *p = &run->perms[i];
        if (!p->used || p->rpc_id != rid) continue;
        char *result = json_get_raw(line, "result");
        char *outcome = result ? json_get_raw(result, "outcome") : NULL;
        char *kind = outcome ? json_get_str(outcome, "outcome") : NULL;
        char *option = outcome ? json_get_str(outcome, "optionId") : NULL;
        bool allow = kind && !strcmp(kind, "selected") && option && !strncmp(option, "allow", 5);
        char resp[256];
        int n = snprintf(resp, sizeof(resp),
            "{\"type\":\"control_response\",\"response\":{\"request_id\":\"%s\",\"behavior\":\"%s\"}}\n",
            p->child_request_id, allow ? "allow" : "deny");
        if (n > 0 && run->child_in >= 0) (void)!write(run->child_in, resp, (size_t)n);
        p->used = false;
        free(result); free(outcome); free(kind); free(option);
        return true;
    }
    return false;
}

static void acp_child_line(acp_run_t *run, const char *line, char *plain, size_t plain_cap) {
    if (line[0] != '{' || !json_is_valid_container(line)) {
        /* Legacy/plain child output: aggregate and emit once at the end. */
        if (append_text(plain, plain_cap, line)) (void)append_text(plain, plain_cap, "\n");
        return;
    }
    char *type = json_get_str(line, "type");
    if (!type) { (void)append_text(plain, plain_cap, line); free(type); return; }
    if (!strcmp(type, "assistant")) {
        char *msg = json_get_raw(line, "message");
        if (msg) (void)json_array_foreach(msg, "content", acp_assistant_block, run);
        free(msg);
    } else if (!strcmp(type, "user")) {
        char *msg = json_get_raw(line, "message");
        if (msg) (void)json_array_foreach(msg, "content", acp_tool_result_block, run);
        free(msg);
    } else if (!strcmp(type, "control_request")) {
        acp_forward_permission(run, line);
    } else if (!strcmp(type, "result")) {
        char *subtype = json_get_str(line, "subtype");
        run->saw_result = true;
        run->is_error = json_get_bool(line, "is_error", false);
        run->max_turns = subtype && !strcmp(subtype, "error_max_turns");
        if (run->is_error) {
            char *err = json_get_str(line, "error");
            if (err && err[0]) {
                char note[1200];
                snprintf(note, sizeof(note), "DSCO run ended with an error: %.1100s", err);
                rpc_update_text(run->session->id, note);
            }
            free(err);
        }
        acp_emit_usage(run->session, line);
        free(subtype);
    }
    free(type);
}

static void handle_request(const char *method, const char *id, const char *params, bool busy);

static double acp_now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static bool run_dsco_prompt(const acp_session_t *session, const char *prompt,
                            char *out, size_t out_cap, double *latency_ms, acp_run_t *run) {
    int outfd[2], infd[2];
    if (pipe(outfd) != 0) return false;
    if (pipe(infd) != 0) { close(outfd[0]); close(outfd[1]); return false; }
    /* Hold SIGTERM/SIGINT across fork: a cancel arriving before exec must hit
     * the child's default action, not the inherited on_signal handler. */
    sigset_t block, prev;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigprocmask(SIG_BLOCK, &block, &prev);
    pid_t pid = fork();
    if (pid < 0) {
        sigprocmask(SIG_SETMASK, &prev, NULL);
        close(outfd[0]); close(outfd[1]); close(infd[0]); close(infd[1]);
        return false;
    }
    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        sigprocmask(SIG_SETMASK, &prev, NULL);
        const char *tier = getenv("DSCO_ACP_TRUST_TIER");
        if (!tier || !tier[0]) tier = getenv("DSCO_TRUST_TIER");
        const char *approval = getenv("DSCO_ACP_APPROVAL_MODE");
        if (!approval || !approval[0]) approval = getenv("DSCO_APPROVAL_MODE");
        const char *provider = getenv("DSCO_ACP_PROVIDER");
        const char *effort = getenv("DSCO_ACP_EFFORT");
        if (!effort || !effort[0]) effort = getenv("DSCO_EFFORT");
        char sysarg[9000];
        close(outfd[0]);
        close(infd[1]);
        dup2(infd[0], STDIN_FILENO);
        dup2(outfd[1], STDOUT_FILENO);
        close(infd[0]);
        close(outfd[1]);
        if (session->cwd[0] && chdir(session->cwd) != 0) { /* keep current dir */ }
        if (session->system_prompt[0]) {
            snprintf(sysarg, sizeof(sysarg), "System context from ACP harness:\n%s\n\n", session->system_prompt);
            snprintf(g_child_prompt, sizeof(g_child_prompt), "%s%s", sysarg, prompt);
        } else snprintf(g_child_prompt, sizeof(g_child_prompt), "%s", prompt);
        setenv("DSCO_ROUTER_POLICY", router_policy_name(g_acp_router.policy), 1);
        if (!getenv("DSCO_ROUTER_MAX_ESCALATIONS")) setenv("DSCO_ROUTER_MAX_ESCALATIONS", "2", 1);
        /* Gate asks that would otherwise deny headless are bridged to the
         * ACP client over the child's stdin/stdout. */
        setenv("DSCO_PERMISSION_BRIDGE", "stdio", 1);
        /* Do not force a provider by default: the selected model is the
         * router's output, so DSCO must retain its normal provider detection
         * and cross-provider failover. DSCO_ACP_PROVIDER is an explicit
         * operator pin (for example, "anthropic"). */
        char *child_argv[28];
        int ai = 0;
        child_argv[ai++] = (char *)g_dsco_bin;
        child_argv[ai++] = "--profile";
        child_argv[ai++] = "worker";
        child_argv[ai++] = "--model";
        child_argv[ai++] = (char *)session->model;
        if (provider && provider[0]) {
            child_argv[ai++] = "--provider";
            child_argv[ai++] = (char *)provider;
        }
        child_argv[ai++] = "--trust-tier";
        child_argv[ai++] = (char *)(tier && tier[0] ? tier : "trusted");
        child_argv[ai++] = "--approval-mode";
        child_argv[ai++] = (char *)(approval && approval[0] ? approval : "never");
        child_argv[ai++] = "--effort";
        child_argv[ai++] = (char *)(effort && effort[0] ? effort : DEFAULT_EFFORT);
        child_argv[ai++] = "--output-format";
        child_argv[ai++] = "stream-json";
        child_argv[ai++] = "--prompt";
        child_argv[ai++] = g_child_prompt;
        child_argv[ai] = NULL;
        execvp(g_dsco_bin, child_argv);
        _exit(127);
    }
    close(outfd[1]);
    close(infd[0]);
    run->child_in = infd[1];
    g_child_pid = pid;
    sigprocmask(SIG_SETMASK, &prev, NULL);
    if (g_cancelled) kill(pid, SIGTERM);
    double cancel_deadline = 0.0;
    out[0] = '\0';
    static char child_line[ACP_LINE_MAX];
    size_t child_len = 0;
    char buf[8192];
    bool child_open = true;
    while (child_open) {
        struct pollfd fds[2] = {{.fd = outfd[0], .events = POLLIN},
                                {.fd = STDIN_FILENO, .events = POLLIN}};
        nfds_t nfds = g_in_eof ? 1 : 2;
        /* A cancelled child gets a bounded grace period, then SIGKILL. */
        if (g_cancelled && cancel_deadline == 0.0) cancel_deadline = acp_now_s() + 5.0;
        if (cancel_deadline > 0.0 && acp_now_s() >= cancel_deadline) {
            kill(pid, SIGKILL);
            cancel_deadline = acp_now_s() + 3600.0;
        }
        int pr = poll(fds, nfds, cancel_deadline > 0.0 ? 250 : -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (nfds == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            acp_fill_input();
            while (acp_take_line()) {
                char method[128] = {0}, id[256] = {0};
                (void)json_raw_value(g_line, "id", id, sizeof(id));
                if (!json_string_value(g_line, "method", method, sizeof(method))) {
                    (void)acp_handle_permission_response(run, g_line, id);
                    continue;
                }
                (void)json_raw_value(g_line, "params", g_params, sizeof(g_params));
                handle_request(method, id, g_params, true);
            }
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(outfd[0], buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                child_open = false;
                break;
            }
            for (ssize_t i = 0; i < n; i++) {
                if (buf[i] == '\n') {
                    child_line[child_len] = '\0';
                    acp_child_line(run, child_line, out, out_cap);
                    child_len = 0;
                } else if (child_len + 1 < sizeof(child_line)) {
                    child_line[child_len++] = buf[i];
                }
            }
        }
    }
    if (child_len) {
        child_line[child_len] = '\0';
        acp_child_line(run, child_line, out, out_cap);
    }
    close(outfd[0]);
    close(infd[1]);
    run->child_in = -1;
    int status = 0;
    waitpid(pid, &status, 0);
    g_child_pid = -1;
    *latency_ms = 0.0; /* Native child does not yet emit a stable timing envelope. */
    return !g_cancelled && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void on_signal(int signo) {
    (void)signo;
    g_cancelled = 1;
    if (g_child_pid > 0) kill(g_child_pid, SIGTERM);
}

static void handle_initialize(const char *id) {
    rpc_result_prefix(id);
    fputs("{\"protocolVersion\":2,\"agentCapabilities\":{\"loadSession\":false,\"mcpCapabilities\":{\"http\":false,\"sse\":false,\"acp\":false},\"promptCapabilities\":{\"embeddedContext\":true,\"image\":false},\"sessionCapabilities\":{\"close\":{},\"delete\":{}}},\"agentInfo\":{\"name\":\"dsco-acp\",\"title\":\"DSCO Routed Runtime\",\"version\":\"1.0\"}}}\n", stdout);
    fflush(stdout);
}

static void handle_session_new(const char *id, const char *params) {
    acp_session_t *s = create_session();
    if (!s) { rpc_error(id, -32000, "session capacity exhausted"); return; }
    (void)json_string_value(params, "cwd", s->cwd, sizeof(s->cwd));
    (void)json_string_value(params, "systemPrompt", s->system_prompt, sizeof(s->system_prompt));
    rpc_result_prefix(id);
    fputs("{\"sessionId\":\"", stdout); json_escape(stdout, s->id);
    fputs("\",\"configOptions\":[{\"id\":\"model\",\"name\":\"DSCO routed model\",\"category\":\"model\",\"currentValue\":\"", stdout);
    json_escape(stdout, s->model);
    fputs("\"}]}}\n", stdout);
    fflush(stdout);
}

static acp_run_t g_run;

static void handle_session_prompt(const char *id, const char *params) {
    char session_id[64];
    if (!json_string_value(params, "sessionId", session_id, sizeof(session_id))) {
        rpc_error(id, -32602, "missing sessionId"); return;
    }
    acp_session_t *s = find_session(session_id);
    if (!s) { rpc_error(id, -32602, "unknown sessionId"); return; }
    if (!prompt_text_from_params(params, g_prompt, sizeof(g_prompt))) {
        rpc_error(id, -32602, "prompt must contain text content"); return;
    }
    /* The request id must survive nested request handling during the run. */
    char prompt_id[256];
    snprintf(prompt_id, sizeof(prompt_id), "%s", id ? id : "");
    g_cancelled = 0;
    router_decision_t decision;
    const char *model = model_for_prompt(s, g_prompt, &decision);
    char routing_note[640];
    snprintf(routing_note, sizeof(routing_note), "[DSCO router] model=%s policy=%s complexity=%s reason=%s confidence=%.0f%%\n",
             model, router_policy_name(g_acp_router.policy), task_complexity_name(decision.complexity),
             switch_reason_name(decision.reason), (double)decision.confidence * 100.0);
    rpc_update_text(s->id, routing_note);
    double latency_ms = 0.0;
    memset(&g_run, 0, sizeof(g_run));
    g_run.session = s;
    g_run.child_in = -1;
    bool ok = run_dsco_prompt(s, g_prompt, g_output, sizeof(g_output), &latency_ms, &g_run);
    if (g_output[0]) rpc_update_text(s->id, g_output);
    if (!ok && !g_cancelled && !g_output[0] && !g_run.saw_result)
        rpc_update_text(s->id, "DSCO execution failed without a textual response. Inspect the DSCO runtime log.");
    router_record_turn(&g_acp_router, model, 0, 0, latency_ms, 0.0, 0.0, ok);
    g_acp_router.consecutive_failures = ok ? 0 : g_acp_router.consecutive_failures + 1;
    s->turns++;
    rpc_result_prefix(prompt_id);
    fputs(g_cancelled ? "{\"stopReason\":\"cancelled\"}}\n"
          : g_run.max_turns ? "{\"stopReason\":\"max_turn_requests\"}}\n"
          : "{\"stopReason\":\"end_turn\"}}\n", stdout);
    fflush(stdout);
}

static void handle_session_cancel(const char *params) {
    char sid[64];
    /* Cancel is a notification scoped to a session; ignore other sessions. */
    if (json_string_value(params, "sessionId", sid, sizeof(sid)) && g_run.session &&
        strcmp(sid, g_run.session->id) != 0)
        return;
    g_cancelled = 1;
    if (g_child_pid > 0) kill(g_child_pid, SIGTERM);
}

static void handle_request(const char *method, const char *id, const char *params, bool busy) {
    if (strcmp(method, "initialize") == 0) handle_initialize(id);
    else if (strcmp(method, "session/new") == 0) handle_session_new(id, params);
    else if (strcmp(method, "session/prompt") == 0) {
        if (busy) rpc_error(id, -32000, "a prompt turn is already running; cancel it first");
        else handle_session_prompt(id, params);
    } else if (strcmp(method, "session/cancel") == 0) handle_session_cancel(params);
    else if (strcmp(method, "session/close") == 0 || strcmp(method, "session/delete") == 0) {
        char sid[64];
        if (json_string_value(params, "sessionId", sid, sizeof(sid))) {
            acp_session_t *s = find_session(sid);
            if (s && !(busy && g_run.session == s)) s->used = false;
        }
        if (id[0]) { rpc_result_prefix(id); fputs("{}}\n", stdout); fflush(stdout); }
    } else if (strcmp(method, "ping") == 0) {
        rpc_result_prefix(id); fputs("{}}\n", stdout); fflush(stdout);
    } else if (id[0]) rpc_error(id, -32601, "method not found");
}

int acp_server_run(const char *dsco_argv0) {
    const char *override_bin = getenv("DSCO_ACP_DSCO_BIN");
    g_dsco_bin = override_bin && override_bin[0]
                     ? override_bin
                     : (dsco_argv0 && dsco_argv0[0] ? dsco_argv0 : "dsco");
    router_init(&g_acp_router, router_policy_parse(getenv("DSCO_ROUTER_POLICY")));
    if (g_acp_router.policy == ROUTER_POLICY_JEV) tools_init_local_only();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    for (;;) {
        while (acp_take_line()) {
            char method[128] = {0}, id[256] = {0};
            if (!json_string_value(g_line, "method", method, sizeof(method))) continue;
            (void)json_raw_value(g_line, "id", id, sizeof(id));
            g_params[0] = '\0';
            (void)json_raw_value(g_line, "params", g_params, sizeof(g_params));
            handle_request(method, id, g_params, false);
        }
        if (g_in_eof) break;
        struct pollfd in = {.fd = STDIN_FILENO, .events = POLLIN};
        if (poll(&in, 1, -1) < 0 && errno != EINTR) break;
        acp_fill_input();
    }
    router_destroy(&g_acp_router);
    return 0;
}
