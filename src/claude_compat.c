#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "claude_compat.h"

#include "json_util.h"
#include "../vendor/yyjson.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CC_MAX_HOOKS 128
#define CC_MAX_ALLOW 64
#define CC_HOOK_MAX_STDOUT 16384
#define CC_DEFAULT_HOOK_TIMEOUT_MS 10000

typedef struct {
    char event[48];
    char matcher[256];
    char *command;
    int timeout_ms;
} cc_hook_t;

static struct {
    bool active;
    bool started;
    bool ended;
    bool is_resume;
    char session_id[128];
    char title[256];
    char permission_mode[64];
    char transcript_path[PATH_MAX];
    char transcripts_dir[PATH_MAX];
    char mcp_temp_path[PATH_MAX];
    char *system_suffix;
    size_t system_suffix_len;
    cc_hook_t hooks[CC_MAX_HOOKS];
    int hook_count;
    char allow_rules[CC_MAX_ALLOW][128];
    int allow_count;
    pthread_mutex_t mu;
} g_cc = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

/* ── Helpers ───────────────────────────────────────────────────────────── */

static void mkdir_p(const char *dir) {
    if (!dir || !dir[0])
        return;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0700);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0700);
}

static char *read_file_all(const char *path, size_t max_bytes, size_t *out_len) {
    if (out_len)
        *out_len = 0;
    if (!path || !path[0])
        return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || (size_t)sz > max_bytes) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    if (out_len)
        *out_len = n;
    return buf;
}

static void append_system_suffix(const char *text) {
    if (!text || !text[0])
        return;
    size_t add_len = strlen(text);
    size_t sep_len = g_cc.system_suffix_len > 0 ? 2 : 0;
    char *next = realloc(g_cc.system_suffix, g_cc.system_suffix_len + sep_len + add_len + 1);
    if (!next)
        return;
    if (sep_len)
        memcpy(next + g_cc.system_suffix_len, "\n\n", 2);
    memcpy(next + g_cc.system_suffix_len + sep_len, text, add_len);
    g_cc.system_suffix_len += sep_len + add_len;
    next[g_cc.system_suffix_len] = '\0';
    g_cc.system_suffix = next;
}

static void sanitize_id(const char *in, char *out, size_t out_len) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < out_len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.')
            out[j++] = (char)c;
        else
            out[j++] = '_';
    }
    if (j == 0 && out_len > 1)
        out[j++] = 's';
    out[j] = '\0';
}

static void ensure_base_dirs(void) {
    if (g_cc.transcripts_dir[0])
        return;
    const char *base = getenv("DSCO_CLAUDE_COMPAT_DIR");
    char root[PATH_MAX];
    if (base && base[0]) {
        snprintf(root, sizeof(root), "%s", base);
    } else {
        const char *home = getenv("HOME");
        snprintf(root, sizeof(root), "%s/.dsco/claude-compat", (home && home[0]) ? home : "/tmp");
    }
    snprintf(g_cc.transcripts_dir, sizeof(g_cc.transcripts_dir), "%s/transcripts", root);
    mkdir_p(g_cc.transcripts_dir);
}

static void append_jsonl_line(const char *path, const char *json_line) {
    if (!path || !path[0] || !json_line)
        return;
    pthread_mutex_lock(&g_cc.mu);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd >= 0) {
        size_t len = strlen(json_line);
        ssize_t w = write(fd, json_line, len);
        (void)w;
        if (len == 0 || json_line[len - 1] != '\n') {
            ssize_t w2 = write(fd, "\n", 1);
            (void)w2;
        }
        close(fd);
    }
    pthread_mutex_unlock(&g_cc.mu);
}

static void write_ai_title_line(const char *title) {
    if (!title || !title[0] || !g_cc.transcript_path[0])
        return;
    jbuf_t b;
    jbuf_init(&b, 256);
    jbuf_append(&b, "{\"type\":\"ai-title\",\"aiTitle\":");
    jbuf_append_json_str(&b, title);
    jbuf_append(&b, "}");
    append_jsonl_line(g_cc.transcript_path, b.data);
    jbuf_free(&b);
}

/* ── Hook config parsing (--settings and --plugin-dir) ─────────────────── */

static void add_hook_entry(const char *event, const char *matcher,
                           const char *command, int timeout_sec) {
    if (!event || !event[0] || !command || !command[0])
        return;
    if (g_cc.hook_count >= CC_MAX_HOOKS)
        return;
    cc_hook_t *h = &g_cc.hooks[g_cc.hook_count++];
    memset(h, 0, sizeof(*h));
    snprintf(h->event, sizeof(h->event), "%s", event);
    if (matcher && matcher[0])
        snprintf(h->matcher, sizeof(h->matcher), "%s", matcher);
    h->command = strdup(command);
    if (!h->command) {
        g_cc.hook_count--;
        return;
    }
    h->timeout_ms = (timeout_sec > 0 && timeout_sec <= 60)
                        ? timeout_sec * 1000
                        : CC_DEFAULT_HOOK_TIMEOUT_MS;
}

static void parse_hooks_object(yyjson_val *hooks_obj) {
    if (!hooks_obj || !yyjson_is_obj(hooks_obj))
        return;
    yyjson_obj_iter it = yyjson_obj_iter_with(hooks_obj);
    yyjson_val *key = NULL;
    while ((key = yyjson_obj_iter_next(&it)) != NULL) {
        const char *event_name = yyjson_get_str(key);
        yyjson_val *groups = yyjson_obj_iter_get_val(key);
        if (!event_name || !groups || !yyjson_is_arr(groups))
            continue;
        size_t gi, gmax;
        yyjson_val *group;
        yyjson_arr_foreach(groups, gi, gmax, group) {
            if (!yyjson_is_obj(group))
                continue;
            const char *matcher = yyjson_get_str(yyjson_obj_get(group, "matcher"));
            yyjson_val *handlers = yyjson_obj_get(group, "hooks");
            if (!handlers || !yyjson_is_arr(handlers))
                continue;
            size_t hi, hmax;
            yyjson_val *handler;
            yyjson_arr_foreach(handlers, hi, hmax, handler) {
                if (!yyjson_is_obj(handler))
                    continue;
                const char *type = yyjson_get_str(yyjson_obj_get(handler, "type"));
                const char *cmd = yyjson_get_str(yyjson_obj_get(handler, "command"));
                yyjson_val *to = yyjson_obj_get(handler, "timeout");
                int timeout_sec = (to && yyjson_is_num(to)) ? (int)yyjson_get_num(to) : 10;
                if ((!type || strcmp(type, "command") == 0) && cmd && cmd[0])
                    add_hook_entry(event_name, matcher, cmd, timeout_sec);
            }
        }
    }
}

static void load_settings_json_or_file(const char *arg) {
    if (!arg || !arg[0])
        return;
    char *owned = NULL;
    const char *raw = arg;
    size_t raw_len = strlen(arg);
    const char *p = arg;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (*p != '{') {
        owned = read_file_all(arg, 2 * 1024 * 1024, &raw_len);
        if (!owned)
            return;
        raw = owned;
    }
    yyjson_doc *doc = yyjson_read(raw, raw_len, 0);
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (root && yyjson_is_obj(root)) {
            parse_hooks_object(yyjson_obj_get(root, "hooks"));
            yyjson_val *perms = yyjson_obj_get(root, "permissions");
            yyjson_val *allow = perms ? yyjson_obj_get(perms, "allow") : NULL;
            if (allow && yyjson_is_arr(allow)) {
                size_t i, max;
                yyjson_val *v;
                yyjson_arr_foreach(allow, i, max, v) {
                    const char *s = yyjson_get_str(v);
                    if (s && s[0] && g_cc.allow_count < CC_MAX_ALLOW)
                        snprintf(g_cc.allow_rules[g_cc.allow_count++],
                                 sizeof(g_cc.allow_rules[0]), "%s", s);
                }
            }
        }
        yyjson_doc_free(doc);
    }
    free(owned);
}

static void load_plugin_dir(const char *dir) {
    if (!dir || !dir[0])
        return;
    const char *rels[] = {"hooks/hooks.json", ".claude-plugin/hooks.json"};
    for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
        char p[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dir, rels[i]);
        size_t len = 0;
        char *raw = read_file_all(p, 1024 * 1024, &len);
        if (!raw)
            continue;
        yyjson_doc *doc = yyjson_read(raw, len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            if (root && yyjson_is_obj(root)) {
                yyjson_val *hooks = yyjson_obj_get(root, "hooks");
                parse_hooks_object(hooks ? hooks : root);
            }
            yyjson_doc_free(doc);
        }
        free(raw);
    }
}

static void load_mcp_config_arg(const char *arg) {
    if (!arg || !arg[0])
        return;
    const char *p = arg;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (*p != '{') {
        setenv("DSCO_MCP_CONFIG_FILE", arg, 1);
        return;
    }
    ensure_base_dirs();
    char sid_safe[96];
    sanitize_id(g_cc.session_id[0] ? g_cc.session_id : "inline", sid_safe, sizeof(sid_safe));
    snprintf(g_cc.mcp_temp_path, sizeof(g_cc.mcp_temp_path), "%s/mcp-%s-%d.json",
             g_cc.transcripts_dir, sid_safe, (int)getpid());
    int fd = open(g_cc.mcp_temp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        size_t len = strlen(arg);
        ssize_t w = write(fd, arg, len);
        (void)w;
        close(fd);
        setenv("DSCO_MCP_CONFIG_FILE", g_cc.mcp_temp_path, 1);
    }
}

/* ── Hook Execution Engine ─────────────────────────────────────────────── */

static bool matcher_matches(const char *matcher, const char *tool_name) {
    if (!matcher || !matcher[0] || strcmp(matcher, "*") == 0)
        return true;
    if (!tool_name || !tool_name[0])
        return false;
    regex_t re;
    if (regcomp(&re, matcher, REG_EXTENDED | REG_NOSUB) == 0) {
        bool ok = (regexec(&re, tool_name, 0, NULL, 0) == 0);
        regfree(&re);
        return ok;
    }
    return strstr(tool_name, matcher) != NULL;
}

static int run_hook_command(const char *cmd, const char *stdin_json, int timeout_ms,
                            char *out_buf, size_t out_len) {
    if (out_buf && out_len > 0)
        out_buf[0] = '\0';
    if (!cmd || !cmd[0])
        return 0;

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0)
        return -1;
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        char *sh_argv[] = {"sh", "-c", (char *)cmd, NULL};
        execv("/bin/sh", sh_argv);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);

    if (stdin_json && stdin_json[0]) {
        size_t left = strlen(stdin_json);
        const char *cur = stdin_json;
        while (left > 0) {
            ssize_t w = write(in_pipe[1], cur, left);
            if (w <= 0) {
                if (w < 0 && errno == EINTR)
                    continue;
                break;
            }
            cur += (size_t)w;
            left -= (size_t)w;
        }
    }
    close(in_pipe[1]);

    int flags = fcntl(out_pipe[0], F_GETFL, 0);
    if (flags >= 0)
        fcntl(out_pipe[0], F_SETFL, flags | O_NONBLOCK);

    size_t captured = 0;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    bool timed_out = false;

    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - t0.tv_sec) * 1000L +
                          (now.tv_nsec - t0.tv_nsec) / 1000000L;
        int remain = timeout_ms - (int)elapsed_ms;
        if (remain <= 0) {
            timed_out = true;
            kill(pid, SIGTERM);
            break;
        }
        struct pollfd pfd = {.fd = out_pipe[0], .events = POLLIN};
        int pr = poll(&pfd, 1, remain > 250 ? 250 : remain);
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            char tmp[1024];
            ssize_t r = read(out_pipe[0], tmp, sizeof(tmp));
            if (r > 0) {
                if (out_buf && out_len > 1 && captured + 1 < out_len) {
                    size_t copy = (size_t)r;
                    if (captured + copy >= out_len)
                        copy = out_len - 1 - captured;
                    memcpy(out_buf + captured, tmp, copy);
                    captured += copy;
                    out_buf[captured] = '\0';
                }
            } else if (r == 0) {
                break;
            }
        } else if (pr == 0) {
            int st = 0;
            if (waitpid(pid, &st, WNOHANG) == pid) {
                close(out_pipe[0]);
                return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
            }
        }
    }

    close(out_pipe[0]);
    int status = 0;
    if (timed_out) {
        usleep(50000);
        if (waitpid(pid, &status, WNOHANG) == 0) {
            kill(pid, SIGKILL);
            (void)waitpid(pid, &status, 0);
        }
        return 124;
    }
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void fire_observational_event(const char *event, const char *payload_json,
                                     const char *tool_name) {
    if (!g_cc.active || !event)
        return;
    for (int i = 0; i < g_cc.hook_count; i++) {
        if (strcmp(g_cc.hooks[i].event, event) != 0)
            continue;
        if (tool_name && !matcher_matches(g_cc.hooks[i].matcher, tool_name))
            continue;
        char discard[512];
        (void)run_hook_command(g_cc.hooks[i].command, payload_json,
                               g_cc.hooks[i].timeout_ms, discard, sizeof(discard));
    }
}

static void append_base_hook_fields(jbuf_t *b) {
    jbuf_append(b, "{\"session_id\":");
    jbuf_append_json_str(b, g_cc.session_id);
    if (g_cc.transcript_path[0]) {
        jbuf_append(b, ",\"transcript_path\":");
        jbuf_append_json_str(b, g_cc.transcript_path);
    }
}

static void atexit_shutdown(void) {
    claude_compat_shutdown("completed");
}

static bool is_claude_model_alias(const char *m) {
    if (!m || !m[0])
        return false;
    return strcasecmp(m, "fable") == 0 || strcasecmp(m, "opus") == 0 ||
           strcasecmp(m, "sonnet") == 0 || strcasecmp(m, "haiku") == 0 ||
           strncasecmp(m, "claude-", 7) == 0;
}

/* ── Public API ────────────────────────────────────────────────────────── */

bool claude_compat_consume_argv(int *argc, char **argv) {
    if (!argc || !argv || *argc <= 1)
        return true;

    bool trigger = false;
    const char *env_cc = getenv("DSCO_CLAUDE_COMPAT");
    if (env_cc && env_cc[0] && strcmp(env_cc, "0") != 0)
        trigger = true;

    bool has_explicit_provider = false;
    for (int i = 1; i < *argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--claude-compat") == 0 ||
            strcmp(a, "--session-id") == 0 ||
            strcmp(a, "--plugin-dir") == 0 ||
            strcmp(a, "--mcp-config") == 0 ||
            strcmp(a, "--settings") == 0 ||
            strcmp(a, "--permission-mode") == 0 ||
            strcmp(a, "--append-system-prompt") == 0 ||
            strcmp(a, "--append-system-prompt-file") == 0) {
            trigger = true;
        }
        if (strcmp(a, "--provider") == 0 && i + 1 < *argc)
            has_explicit_provider = true;
    }

    if (!trigger)
        return true;

    g_cc.active = true;
    ensure_base_dirs();

    const char *mcp_arg = NULL;
    const char *settings_args[16];
    int settings_count = 0;
    const char *plugin_dirs[32];
    int plugin_count = 0;

    int out_i = 1;
    for (int i = 1; i < *argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--claude-compat") == 0) {
            continue;
        }
        if (strcmp(a, "--session-id") == 0 && i + 1 < *argc) {
            snprintf(g_cc.session_id, sizeof(g_cc.session_id), "%s", argv[++i]);
            continue;
        }
        if (strcmp(a, "--resume") == 0 && i + 1 < *argc && argv[i + 1][0] != '-') {
            snprintf(g_cc.session_id, sizeof(g_cc.session_id), "%s", argv[++i]);
            g_cc.is_resume = true;
            continue;
        }
        if (strcmp(a, "--name") == 0 && i + 1 < *argc) {
            snprintf(g_cc.title, sizeof(g_cc.title), "%s", argv[++i]);
            continue;
        }
        if (strcmp(a, "--permission-mode") == 0 && i + 1 < *argc) {
            snprintf(g_cc.permission_mode, sizeof(g_cc.permission_mode), "%s", argv[++i]);
            continue;
        }
        if (strcmp(a, "--mcp-config") == 0 && i + 1 < *argc) {
            mcp_arg = argv[++i];
            continue;
        }
        if (strcmp(a, "--settings") == 0 && i + 1 < *argc) {
            if (settings_count < 16)
                settings_args[settings_count++] = argv[++i];
            else
                i++;
            continue;
        }
        if (strcmp(a, "--plugin-dir") == 0 && i + 1 < *argc) {
            if (plugin_count < 32)
                plugin_dirs[plugin_count++] = argv[++i];
            else
                i++;
            continue;
        }
        if (strcmp(a, "--append-system-prompt") == 0 && i + 1 < *argc) {
            append_system_suffix(argv[++i]);
            continue;
        }
        if (strcmp(a, "--append-system-prompt-file") == 0 && i + 1 < *argc) {
            char *txt = read_file_all(argv[++i], 2 * 1024 * 1024, NULL);
            if (txt) {
                append_system_suffix(txt);
                free(txt);
            }
            continue;
        }
        /* When an explicit non-Claude --provider is set, drop any default
         * Claude model alias (`--model sonnet` / `opus` / `fable` / `haiku`)
         * so it does not override the chosen provider's model. */
        if (strcmp(a, "--model") == 0 && i + 1 < *argc &&
            has_explicit_provider && is_claude_model_alias(argv[i + 1])) {
            i++;
            continue;
        }
        argv[out_i++] = argv[i];
    }
    *argc = out_i;
    argv[out_i] = NULL;

    if (!g_cc.session_id[0]) {
        const char *env_sid = getenv("CLAUDE_SESSION_ID");
        if (!env_sid || !env_sid[0])
            env_sid = getenv("DSCO_SESSION_ID");
        if (env_sid && env_sid[0])
            snprintf(g_cc.session_id, sizeof(g_cc.session_id), "%s", env_sid);
        else
            snprintf(g_cc.session_id, sizeof(g_cc.session_id), "dsco-%ld-%d",
                     (long)time(NULL), (int)getpid());
    }

    char sid_safe[96];
    sanitize_id(g_cc.session_id, sid_safe, sizeof(sid_safe));
    snprintf(g_cc.transcript_path, sizeof(g_cc.transcript_path), "%s/%s.jsonl",
             g_cc.transcripts_dir, sid_safe);

    /* Touch transcript file so readers can stat it immediately after SessionStart */
    int fd = open(g_cc.transcript_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd >= 0)
        close(fd);
    if (g_cc.title[0])
        write_ai_title_line(g_cc.title);

    if (mcp_arg)
        load_mcp_config_arg(mcp_arg);
    for (int i = 0; i < settings_count; i++)
        load_settings_json_or_file(settings_args[i]);
    for (int i = 0; i < plugin_count; i++)
        load_plugin_dir(plugin_dirs[i]);

    /* Map --permission-mode onto DSCO governance defaults */
    if (g_cc.permission_mode[0]) {
        if (strcasecmp(g_cc.permission_mode, "bypassPermissions") == 0 ||
            strcasecmp(g_cc.permission_mode, "dontAsk") == 0) {
            setenv("DSCO_APPROVAL_MODE", "never", 0);
            setenv("DSCO_TRUST_TIER", "trusted", 0);
        } else if (strcasecmp(g_cc.permission_mode, "plan") == 0) {
            setenv("DSCO_SANDBOXED", "1", 0);
        } else {
            setenv("DSCO_APPROVAL_MODE", "auto", 0);
        }
    }

    atexit(atexit_shutdown);
    return true;
}

bool claude_compat_active(void) {
    return g_cc.active;
}

const char *claude_compat_session_id(void) {
    return g_cc.active ? g_cc.session_id : "";
}

const char *claude_compat_transcript_path(void) {
    return g_cc.active ? g_cc.transcript_path : "";
}

const char *claude_compat_permission_mode(void) {
    return g_cc.active ? g_cc.permission_mode : "";
}

const char *claude_compat_system_prompt_suffix(void) {
    return (g_cc.active && g_cc.system_suffix && g_cc.system_suffix[0])
               ? g_cc.system_suffix
               : NULL;
}

void claude_compat_on_session_start(const char *initial_prompt) {
    if (!g_cc.active || g_cc.started)
        return;
    g_cc.started = true;
    jbuf_t b;
    jbuf_init(&b, 512);
    append_base_hook_fields(&b);
    jbuf_append(&b, ",\"source\":");
    jbuf_append_json_str(&b, g_cc.is_resume ? "resume" : "startup");
    jbuf_append(&b, "}");
    fire_observational_event("SessionStart", b.data, NULL);
    jbuf_free(&b);

    if (initial_prompt && initial_prompt[0])
        claude_compat_on_user_prompt(initial_prompt);
}

void claude_compat_on_user_prompt(const char *prompt) {
    if (!g_cc.active)
        return;
    jbuf_t b;
    jbuf_init(&b, 512);
    append_base_hook_fields(&b);
    if (prompt && prompt[0]) {
        jbuf_append(&b, ",\"prompt\":");
        jbuf_append_json_str(&b, prompt);
    }
    jbuf_append(&b, "}");
    fire_observational_event("UserPromptSubmit", b.data, NULL);
    jbuf_free(&b);
}

void claude_compat_record_assistant_usage(const char *model,
                                          int input_tokens,
                                          int cache_creation_input_tokens,
                                          int cache_read_input_tokens,
                                          int output_tokens,
                                          const char *assistant_text) {
    if (!g_cc.active)
        return;

    jbuf_t line;
    jbuf_init(&line, 1024);
    jbuf_append(&line, "{\"type\":\"assistant\",\"isSidechain\":false,\"message\":{\"model\":");
    jbuf_append_json_str(&line, (model && model[0]) ? model : "dsco");
    jbuf_appendf(&line,
                 ",\"usage\":{\"input_tokens\":%d,\"cache_creation_input_tokens\":%d,"
                 "\"cache_read_input_tokens\":%d,\"output_tokens\":%d}",
                 input_tokens > 0 ? input_tokens : 0,
                 cache_creation_input_tokens > 0 ? cache_creation_input_tokens : 0,
                 cache_read_input_tokens > 0 ? cache_read_input_tokens : 0,
                 output_tokens > 0 ? output_tokens : 0);
    if (assistant_text && assistant_text[0]) {
        jbuf_append(&line, ",\"content\":[{\"type\":\"text\",\"text\":");
        jbuf_append_json_str(&line, assistant_text);
        jbuf_append(&line, "}]");
    }
    jbuf_append(&line, "}}");
    append_jsonl_line(g_cc.transcript_path, line.data);
    jbuf_free(&line);
}

void claude_compat_fire_stop(void) {
    if (!g_cc.active)
        return;
    jbuf_t b;
    jbuf_init(&b, 512);
    append_base_hook_fields(&b);
    jbuf_append(&b, ",\"stop_hook_active\":true}");
    fire_observational_event("Stop", b.data, NULL);
    jbuf_free(&b);
}

void claude_compat_on_turn_complete(const char *model,
                                    int input_tokens,
                                    int cache_creation_input_tokens,
                                    int cache_read_input_tokens,
                                    int output_tokens,
                                    const char *assistant_text) {
    claude_compat_record_assistant_usage(model, input_tokens,
                                         cache_creation_input_tokens,
                                         cache_read_input_tokens,
                                         output_tokens, assistant_text);
    claude_compat_fire_stop();
}

void claude_compat_record_mcp_delta(const char *const *added_tool_names,
                                    int added_count,
                                    const char *const *failed_servers,
                                    int failed_count) {
    if (!g_cc.active || (added_count <= 0 && failed_count <= 0))
        return;
    jbuf_t line;
    jbuf_init(&line, 1024);
    jbuf_append(&line, "{\"type\":\"attachment\",\"attachment\":{\"type\":\"deferred_tools_delta\",\"addedNames\":[");
    for (int i = 0; i < added_count; i++) {
        if (i > 0)
            jbuf_append_char(&line, ',');
        jbuf_append_json_str(&line, added_tool_names[i] ? added_tool_names[i] : "");
    }
    jbuf_append(&line, "],\"failedMcpServers\":[");
    for (int i = 0; i < failed_count; i++) {
        if (i > 0)
            jbuf_append_char(&line, ',');
        jbuf_append(&line, "{\"name\":");
        jbuf_append_json_str(&line, failed_servers[i] ? failed_servers[i] : "");
        jbuf_append(&line, "}");
    }
    jbuf_append(&line, "]}}");
    append_jsonl_line(g_cc.transcript_path, line.data);
    jbuf_free(&line);
}

bool claude_compat_pre_tool_use(const char *tool_name,
                                const char *input_json,
                                char *reason,
                                size_t reason_len) {
    if (!g_cc.active)
        return true;

    jbuf_t payload;
    jbuf_init(&payload, 1024);
    append_base_hook_fields(&payload);
    jbuf_append(&payload, ",\"tool_name\":");
    jbuf_append_json_str(&payload, tool_name ? tool_name : "");
    if (input_json && input_json[0]) {
        yyjson_doc *chk = yyjson_read(input_json, strlen(input_json), 0);
        if (chk) {
            jbuf_append(&payload, ",\"tool_input\":");
            jbuf_append(&payload, input_json);
            yyjson_doc_free(chk);
        } else {
            jbuf_append(&payload, ",\"tool_input\":");
            jbuf_append_json_str(&payload, input_json);
        }
    }
    jbuf_append(&payload, "}");

    bool allowed = true;
    for (int i = 0; i < g_cc.hook_count; i++) {
        if (strcmp(g_cc.hooks[i].event, "PreToolUse") != 0)
            continue;
        if (!matcher_matches(g_cc.hooks[i].matcher, tool_name))
            continue;
        char out[CC_HOOK_MAX_STDOUT];
        int rc = run_hook_command(g_cc.hooks[i].command, payload.data,
                                  g_cc.hooks[i].timeout_ms, out, sizeof(out));
        if (rc == 2) {
            allowed = false;
            if (reason && reason_len > 0)
                snprintf(reason, reason_len, "%s",
                         out[0] ? out : "Blocked by PreToolUse hook (exit 2)");
            break;
        }
        if (out[0]) {
            yyjson_doc *doc = yyjson_read(out, strlen(out), 0);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                const char *dec = root ? yyjson_get_str(yyjson_obj_get(root, "decision")) : NULL;
                yyjson_val *hso = root ? yyjson_obj_get(root, "hookSpecificOutput") : NULL;
                const char *pdec = hso ? yyjson_get_str(yyjson_obj_get(hso, "permissionDecision")) : NULL;
                if ((dec && strcasecmp(dec, "block") == 0) ||
                    (pdec && strcasecmp(pdec, "deny") == 0)) {
                    allowed = false;
                    const char *why = yyjson_get_str(yyjson_obj_get(root, "reason"));
                    if (!why && hso)
                        why = yyjson_get_str(yyjson_obj_get(hso, "permissionDecisionReason"));
                    if (reason && reason_len > 0)
                        snprintf(reason, reason_len, "%s",
                                 (why && why[0]) ? why : "Denied by PreToolUse hook");
                    yyjson_doc_free(doc);
                    break;
                }
                yyjson_doc_free(doc);
            }
        }
    }

    jbuf_free(&payload);
    return allowed;
}

void claude_compat_post_tool_use(const char *tool_name,
                                 const char *input_json,
                                 const char *result_text) {
    if (!g_cc.active)
        return;
    jbuf_t payload;
    jbuf_init(&payload, 1024);
    append_base_hook_fields(&payload);
    jbuf_append(&payload, ",\"tool_name\":");
    jbuf_append_json_str(&payload, tool_name ? tool_name : "");
    if (input_json && input_json[0]) {
        yyjson_doc *chk = yyjson_read(input_json, strlen(input_json), 0);
        if (chk) {
            jbuf_append(&payload, ",\"tool_input\":");
            jbuf_append(&payload, input_json);
            yyjson_doc_free(chk);
        }
    }
    if (result_text && result_text[0]) {
        size_t n = strlen(result_text);
        if (n > 2048) {
            char clipped[2052];
            memcpy(clipped, result_text, 2048);
            clipped[2048] = '\0';
            jbuf_append(&payload, ",\"tool_response\":");
            jbuf_append_json_str(&payload, clipped);
        } else {
            jbuf_append(&payload, ",\"tool_response\":");
            jbuf_append_json_str(&payload, result_text);
        }
    }
    jbuf_append(&payload, "}");
    fire_observational_event("PostToolUse", payload.data, tool_name);
    jbuf_free(&payload);
}

static void build_subagent_paths(const char *agent_id, char *jsonl_path, size_t jlen,
                                 char *meta_path, size_t mlen) {
    ensure_base_dirs();
    char safe[96];
    sanitize_id(agent_id, safe, sizeof(safe));
    snprintf(jsonl_path, jlen, "%s/agent-%s.jsonl", g_cc.transcripts_dir, safe);
    snprintf(meta_path, mlen, "%s/agent-%s.meta.json", g_cc.transcripts_dir, safe);
}

void claude_compat_subagent_start(const char *agent_id,
                                  const char *agent_type,
                                  const char *description) {
    if (!g_cc.active || !agent_id || !agent_id[0])
        return;
    char jpath[PATH_MAX], mpath[PATH_MAX];
    build_subagent_paths(agent_id, jpath, sizeof(jpath), mpath, sizeof(mpath));

    if (description && description[0]) {
        jbuf_t meta;
        jbuf_init(&meta, 256);
        jbuf_append(&meta, "{\"description\":");
        jbuf_append_json_str(&meta, description);
        jbuf_append(&meta, "}\n");
        int fd = open(mpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            ssize_t w = write(fd, meta.data, meta.len);
            (void)w;
            close(fd);
        }
        jbuf_free(&meta);
    }

    jbuf_t b;
    jbuf_init(&b, 512);
    append_base_hook_fields(&b);
    jbuf_append(&b, ",\"agent_id\":");
    jbuf_append_json_str(&b, agent_id);
    jbuf_append(&b, ",\"agent_type\":");
    jbuf_append_json_str(&b, (agent_type && agent_type[0]) ? agent_type : "dsco-lane");
    jbuf_append(&b, ",\"agent_transcript_path\":");
    jbuf_append_json_str(&b, jpath);
    jbuf_append(&b, "}");
    fire_observational_event("SubagentStart", b.data, NULL);
    jbuf_free(&b);
}

void claude_compat_subagent_stop(const char *agent_id,
                                 const char *agent_type,
                                 const char *model,
                                 int input_tokens,
                                 int output_tokens,
                                 const char *summary_text) {
    if (!g_cc.active || !agent_id || !agent_id[0])
        return;
    char jpath[PATH_MAX], mpath[PATH_MAX];
    build_subagent_paths(agent_id, jpath, sizeof(jpath), mpath, sizeof(mpath));

    jbuf_t line;
    jbuf_init(&line, 512);
    jbuf_append(&line, "{\"type\":\"assistant\",\"isSidechain\":true,\"message\":{\"model\":");
    jbuf_append_json_str(&line, (model && model[0]) ? model : "dsco-lane");
    jbuf_appendf(&line,
                 ",\"usage\":{\"input_tokens\":%d,\"cache_creation_input_tokens\":0,"
                 "\"cache_read_input_tokens\":0,\"output_tokens\":%d}",
                 input_tokens > 0 ? input_tokens : 0,
                 output_tokens > 0 ? output_tokens : 0);
    if (summary_text && summary_text[0]) {
        jbuf_append(&line, ",\"content\":[{\"type\":\"text\",\"text\":");
        jbuf_append_json_str(&line, summary_text);
        jbuf_append(&line, "}]");
    }
    jbuf_append(&line, "}}");
    append_jsonl_line(jpath, line.data);
    jbuf_free(&line);

    jbuf_t b;
    jbuf_init(&b, 512);
    append_base_hook_fields(&b);
    jbuf_append(&b, ",\"agent_id\":");
    jbuf_append_json_str(&b, agent_id);
    jbuf_append(&b, ",\"agent_type\":");
    jbuf_append_json_str(&b, (agent_type && agent_type[0]) ? agent_type : "dsco-lane");
    jbuf_append(&b, ",\"agent_transcript_path\":");
    jbuf_append_json_str(&b, jpath);
    jbuf_append(&b, "}");
    fire_observational_event("SubagentStop", b.data, NULL);
    jbuf_free(&b);
}

void claude_compat_shutdown(const char *reason) {
    if (!g_cc.active || g_cc.ended)
        return;
    g_cc.ended = true;
    jbuf_t b;
    jbuf_init(&b, 512);
    append_base_hook_fields(&b);
    jbuf_append(&b, ",\"reason\":");
    jbuf_append_json_str(&b, (reason && reason[0]) ? reason : "completed");
    jbuf_append(&b, "}");
    fire_observational_event("SessionEnd", b.data, NULL);
    jbuf_free(&b);

    if (g_cc.mcp_temp_path[0]) {
        unlink(g_cc.mcp_temp_path);
        g_cc.mcp_temp_path[0] = '\0';
    }
    for (int i = 0; i < g_cc.hook_count; i++) {
        free(g_cc.hooks[i].command);
        g_cc.hooks[i].command = NULL;
    }
    g_cc.hook_count = 0;
    free(g_cc.system_suffix);
    g_cc.system_suffix = NULL;
    g_cc.system_suffix_len = 0;
}
