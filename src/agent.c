#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include "swarm_progress.h"
#include "tool_content.h"
#include "task_closeout.h"
#include "goal.h"
#include "goal_native.h"
#include "work_dispatch.h"
#include "env_sense.h"
#include "result_spill.h"
#include "tool_assurance.h"
#include "headless_tool_guard.h"
#include "agent.h"
#include "claude_compat.h"
#include "critical_stamp.h"
#include "tool_telemetry.h"
#include "agent_event.h"
#include "event_stream.h"
#include "http_pool.h"
#include "llm.h"
#include "tools.h"
#include "buffer_cli.h"
#include "native_trace.h"
#include "native_trace_ui.h"
#include "buffer_ui.h"
#include "self_improve.h"
#include "error.h"
#include "config.h"
#include "cost_budget.h"
#include "inference_cost.h"
#include "input_budget.h"
#include "request_context.h"
#include "request_intent.h"
#include "provider_continuity.h"
#include "spend_governor.h"
#include "frontier.h"
#include "executive.h"
#include "strategy.h"
#include "json_util.h"
#include "ipc.h"
#include "kitty_banner.h"
#include "tui.h"
#include "native_voice.h"
#include "voice_session.h"
#include "presentation_json.h"
#include "transcript_view.h"
#include "turn_record.h"
#include "tui_swarm_dock.h"
#include "pixel_tui.h"
#include "native_followup_queue.h"
#include "native_startup_card.h"
#include "native_windows.h"
#include "plan.h"
#include "structured_process.h"
#include "img_util.h"
#include "dsco_dht.h"
#include "improvement_sync.h"
#include "md.h"
#include "baseline.h"
#include "chronicle.h"
#include "rl_hooks.h"
#include "plugin.h"
#include "setup.h"
#include "workspace.h"
#include "mcp.h"
#include "toolmgmt.h"
#include "provider.h"
#include "openrouter_cache.h"
#include "codex_usage.h"
#include "codex_cache.h"
#include "model_official_metadata.h"
#include "provider_pool.h"
#include "openai_oauth.h"
#include "kimi_oauth.h"
#include "local_llm.h"
#include "topology.h"
#include "router.h"
#include "jev_gates.h"
#include "swarm.h"
#include "pets.h"
#include "arena_alloc.h"
#include "vm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#include <limits.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <strings.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <curl/curl.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include "crypto.h"
#include "output_guard.h"
#include "agent_profile.h"
#include "memory_tier.h"
#include "vecstore.h"

#ifdef HAVE_READLINE
#include <readline/readline.h>
#include <readline/history.h>
#endif

volatile int g_interrupted = 0;
/* Only the explicit legacy Realtime subcommand needs a safe-boundary handoff.
 * Native dictation remains live alongside the ordinary agent loop. */
static atomic_int g_voice_realtime_activation = 0; /* 1 speaker, 2 headphones */
extern volatile int g_agent_exit_requested;

static int g_launch_argc = 0;
static char **g_launch_argv = NULL;
static char *g_initial_prompt = NULL;
static bool g_initial_voice = false;

void agent_set_launch_argv(int argc, char **argv) {
    if (g_launch_argv) {
        for (int i = 0; i < g_launch_argc; i++)
            free(g_launch_argv[i]);
        free(g_launch_argv);
        g_launch_argv = NULL;
        g_launch_argc = 0;
    }

    if (argc <= 0 || !argv)
        return;

    g_launch_argv = safe_malloc((size_t)(argc + 1) * sizeof(*g_launch_argv));
    for (int i = 0; i < argc; i++)
        g_launch_argv[i] = safe_strdup(argv[i] ? argv[i] : "");
    g_launch_argv[argc] = NULL;
    g_launch_argc = argc;
}

void agent_set_initial_prompt(const char *prompt) {
    free(g_initial_prompt);
    g_initial_prompt = prompt && prompt[0] ? safe_strdup(prompt) : NULL;
}

void agent_set_initial_voice(bool enabled) {
    g_initial_voice = enabled;
}

/* Escape key state machine — first ESC pauses, second ESC cancels */
typedef enum { ESC_RUNNING = 0, ESC_PAUSED = 1 } escape_state_t;
static volatile sig_atomic_t g_escape_state = ESC_RUNNING;

/* ESC key poller (background thread during streaming) */
static volatile int g_esc_poller_active = 0;
static pthread_t g_esc_poller_tid;

static void agent_request_pause(void) {
    if (g_escape_state == ESC_RUNNING && !g_interrupted) {
        g_escape_state = ESC_PAUSED;
        g_interrupted = 1;
        mcp_cancel();
    }
}

/* Follow-up composer: while a turn is running, keep stdin owned by a real
 * composer and enqueue submitted messages for the next user turns. */
static tui_status_bar_t *g_autonomy_sb = NULL;
#define FOLLOWUP_QUEUE_CAP NATIVE_FOLLOWUP_QUEUE_CAP
_Static_assert(MAX_INPUT_LINE == NATIVE_FOLLOWUP_TEXT_CAP,
               "follow-up and composer text bounds must match");
typedef native_followup_queue_t followup_queue_t;

typedef struct {
    tui_status_bar_t *sb;
    followup_queue_t *queue;
    atomic_bool stop;
    atomic_bool running;
    pthread_t thread;
} followup_reader_t;

/* Serialize action-drain/pop and UI publication across composer/model threads.
 * The queue itself owns its data mutex; no UI callback runs under that mutex.
 * Keep these owned copies off the composer's small thread stack. */
static pthread_mutex_t g_followup_ui_mutex = PTHREAD_MUTEX_INITIALIZER;
static native_followup_snapshot_t g_followup_view;
static native_followup_action_t g_followup_action;

/* Caller holds g_followup_ui_mutex. */
static void followup_queue_publish(followup_queue_t *q) {
    if (native_followup_queue_snapshot(q, &g_followup_view) != NATIVE_FOLLOWUP_OK)
        return;
    pixel_tui_set_followup_queue(&g_followup_view);
    pixel_tui_session_set_queue_depth(stderr, (int)g_followup_view.count,
                                     FOLLOWUP_QUEUE_CAP);
    if (g_autonomy_sb)
        tui_status_bar_set_autonomy_queue_depth(g_autonomy_sb, (int)g_followup_view.count);
}

/* Caller holds g_followup_ui_mutex. A stale action never targets another entry. */
static void followup_queue_apply_actions(followup_queue_t *q) {
    while (pixel_tui_poll_followup_action(&g_followup_action)) {
        native_followup_result_t result;
        if (g_followup_action.kind == NATIVE_FOLLOWUP_ACTION_REPLACE &&
            !memchr(g_followup_action.text, '\0', sizeof(g_followup_action.text))) {
            result = NATIVE_FOLLOWUP_TOO_LONG;
        } else {
            if (g_followup_action.kind == NATIVE_FOLLOWUP_ACTION_REPLACE)
                dsco_strip_terminal_controls_inplace(g_followup_action.text);
            result = native_followup_queue_apply(q, &g_followup_action);
        }
        if (g_autonomy_sb) {
            const char *notice = result == NATIVE_FOLLOWUP_OK
                ? (g_followup_action.kind == NATIVE_FOLLOWUP_ACTION_REMOVE
                    ? "queued follow-up removed" : "queued follow-up updated")
                : result == NATIVE_FOLLOWUP_NOT_FOUND
                    ? "follow-up already applied or removed"
                : result == NATIVE_FOLLOWUP_CONFLICT
                    ? "follow-up changed; reopen its editor"
                    : "follow-up edit rejected; original retained";
            tui_panel_notify(g_autonomy_sb,
                             result == NATIVE_FOLLOWUP_OK ? TUI_PANEL_NOTE_OK : TUI_PANEL_NOTE_WARN,
                             notice);
        }
    }
}

static void followup_queue_drain_actions(followup_queue_t *q) {
    pthread_mutex_lock(&g_followup_ui_mutex);
    followup_queue_apply_actions(q);
    followup_queue_publish(q);
    pthread_mutex_unlock(&g_followup_ui_mutex);
}

static void followup_queue_init(followup_queue_t *q) {
    if (!native_followup_queue_init(q)) {
        critical_stamp_print(stderr, "follow-up queue mutex initialization failed",
                             "interactive input cannot start safely", "restart the session");
        abort();
    }
    followup_queue_drain_actions(q);
}

static void followup_queue_destroy(followup_queue_t *q) {
    native_followup_queue_destroy(q);
}

static bool followup_queue_push(followup_queue_t *q, const char *msg) {
    pthread_mutex_lock(&g_followup_ui_mutex);
    followup_queue_apply_actions(q);
    bool ok = native_followup_queue_push(q, msg, NULL) == NATIVE_FOLLOWUP_OK;
    followup_queue_publish(q);
    pthread_mutex_unlock(&g_followup_ui_mutex);
    return ok;
}

static bool followup_queue_pop(followup_queue_t *q, char *out, size_t out_sz) {
    pthread_mutex_lock(&g_followup_ui_mutex);
    /* Apply pending edits/deletes before committing an entry to the model. */
    followup_queue_apply_actions(q);
    bool ok = native_followup_queue_pop(q, out, out_sz, NULL) == NATIVE_FOLLOWUP_OK;
    followup_queue_publish(q);
    pthread_mutex_unlock(&g_followup_ui_mutex);
    return ok;
}

static void print_assistant_text_block(const char *text);

static void voice_notify(tui_status_bar_t *sb, tui_panel_note_level_t level,
                         const char *text) {
    if (sb)
        tui_panel_notify(sb, level, text ? text : "voice status unavailable");
}

static bool voice_normalize_control(const char *text, char *normalized, size_t cap) {
    if (!text || !normalized || cap < 2)
        return false;
    size_t n = strlen(text);
    if (n >= cap)
        return false;
    memcpy(normalized, text, n + 1);
    char *start = normalized;
    while (*start && isspace((unsigned char)*start))
        start++;
    n = strlen(start);
    while (n > 0 && (isspace((unsigned char)start[n - 1]) || start[n - 1] == '.' ||
                     start[n - 1] == '!' || start[n - 1] == '?'))
        start[--n] = '\0';
    if (start != normalized)
        memmove(normalized, start, n + 1);
    return normalized[0] != '\0';
}

static bool voice_exact_stop_phrase(const char *text) {
    char normalized[96];
    if (!voice_normalize_control(text, normalized, sizeof(normalized)))
        return false;
    return !strcasecmp(normalized, "stop voice") || !strcasecmp(normalized, "voice off") ||
           !strcasecmp(normalized, "return to typing");
}

static void voice_refresh_ui(tui_status_bar_t *sb, bool announce) {
    native_voice_state_t state;
    native_voice_snapshot(&state);
    pixel_tui_session_set_voice(stderr,
                                state.active && state.phase[0] ? state.phase : NULL);
    if (!announce)
        return;
    char notice[320];
    if (state.active) {
        snprintf(notice, sizeof(notice), "voice %s%s%s", state.phase[0] ? state.phase : "on",
                 state.detail[0] ? " · " : "", state.detail);
        voice_notify(sb, TUI_PANEL_NOTE_ACTIVITY, notice);
    } else {
        snprintf(notice, sizeof(notice), "%s",
                 state.detail[0] ? state.detail : "voice off · continue typing");
        voice_notify(sb, TUI_PANEL_NOTE_INFO, notice);
    }
}

static bool voice_start_native(tui_status_bar_t *sb) {
    if (native_voice_active()) {
        voice_refresh_ui(sb, true);
        return true;
    }
    if (!native_voice_start()) {
        native_voice_state_t state;
        native_voice_snapshot(&state);
        voice_notify(sb, TUI_PANEL_NOTE_ERROR,
                     state.detail[0] ? state.detail :
                         "voice unavailable · check microphone permission");
        pixel_tui_session_set_voice(stderr, NULL);
        return false;
    }
    voice_refresh_ui(sb, true);
    baseline_log("command", "/voice", "native on", NULL);
    return true;
}

static void voice_stop_native(tui_status_bar_t *sb, const char *reason) {
    native_voice_interrupt();
    native_voice_stop();
    pixel_tui_session_set_voice(stderr, NULL);
    voice_notify(sb, TUI_PANEL_NOTE_INFO,
                 reason && reason[0] ? reason : "voice off · continue typing");
    baseline_log("command", "/voice", "native off", NULL);
}

/* Native voice controls are terminal-local state transitions. They must never
 * be appended to conversation history or interpreted as model instructions. */
static bool voice_handle_native_command(const char *line, tui_status_bar_t *sb,
                                        bool verbose) {
    if (!line || strncmp(line, "/voice", 6) != 0 ||
        (line[6] && !isspace((unsigned char)line[6])))
        return false;
    const char *arg = line + 6;
    while (*arg && isspace((unsigned char)*arg))
        arg++;
    if (!*arg || !strcasecmp(arg, "toggle")) {
        if (native_voice_active())
            voice_stop_native(sb, "voice off · continue typing");
        else
            (void)voice_start_native(sb);
        return true;
    }
    if (!strcasecmp(arg, "on") || !strcasecmp(arg, "start")) {
        (void)voice_start_native(sb);
        return true;
    }
    if (!strcasecmp(arg, "off") || !strcasecmp(arg, "stop")) {
        voice_stop_native(sb, "voice off · continue typing");
        return true;
    }
    if (!strcasecmp(arg, "status")) {
        voice_refresh_ui(sb, true);
        if (verbose) {
            native_voice_state_t state;
            native_voice_snapshot(&state);
            char status[400];
            snprintf(status, sizeof(status), "Native voice: %s · %s", state.phase, state.detail);
            print_assistant_text_block(status);
        }
        return true;
    }
    if (!strcasecmp(arg, "help") || !strcasecmp(arg, "--help")) {
        const char *help =
            "/voice toggles native hands-free input for this agent; /voice on|off|status; "
            "speak ordinary directions to the current agent and its workers; say "
            "'pause work', then 'resume', 'cancel turn', 'change direction', or a new direction; "
            "say 'stop voice' or 'return to typing' to stop; "
            "/voice realtime [headphones] opens the separate Realtime assistant; "
            "/voice dictate keeps the legacy one-shot recorder";
        if (verbose)
            print_assistant_text_block(help);
        else
            voice_notify(sb, TUI_PANEL_NOTE_INFO,
                         "voice: direct this agent naturally · Ctrl+O toggle · say pause work");
        return true;
    }
    return false;
}

/* Only terminal input handlers populate this queue; native_window tools cannot
 * manufacture receipts. Terminal automation can generate the same input, so
 * these actions convey steering, never approval or expanded authority. */
static bool native_window_next_intent(char *out, size_t cap) {
    if(native_trace_ui_pop_intent(out,cap)) {
        dsco_strip_terminal_controls_inplace(out);
        baseline_log("user","native_ui_diagnostic",out,
            "{\"source\":\"terminal_trace_control\"}");
        return true;
    }
    native_window_action_t action;
    if (!native_windows_pop_action(&action)) return false;
    native_windows_format_action(&action, out, cap);
    dsco_strip_terminal_controls_inplace(out);
    char metadata[256];
    snprintf(metadata, sizeof(metadata),
             "{\"event_id\":%llu,\"window_id\":%llu,\"action\":\"%s\",\"source\":\"terminal_window_control\"}",
             (unsigned long long)action.event_id, (unsigned long long)action.window_id,
             native_window_action_name(action.kind));
    baseline_log("user", "native_window_action", out, metadata);
    return out[0] != '\0';
}

/* Timestamp when current agent turn started (for pause display) */
static double g_turn_start_time = 0.0;

static md_renderer_t s_md;

/* Set by on_stream_text the first time visible answer text streams in this
 * turn. Lets the agent loop detect a turn that produced a text block but
 * never streamed it live (e.g. reasoning-only turns promoted to text in the
 * provider) so it can render the answer instead of dropping it. */
static bool s_turn_streamed_text = false;
static bool s_turn_provider_activity = false;
static bool s_turn_deferred_text = false;
/* Tool-required turns hold provider prose until the shared harness observes a
 * concrete tool attempt. Provider adapters still stream into Chronicle; only
 * ungrounded user-visible text is withheld. */
static bool s_tool_assurance_hold_text = false;
static bool s_turn_assurance_held_text = false;

#define THINKING_LIVE_PREVIEW_DEFAULT 1200
#define THINKING_LIVE_PREVIEW_MAX 16000
#define THINKING_LIVE_PREVIEW_UNLIMITED (-1) /* full trace, no cap (default) */
static int s_thinking_live_preview_limit = -2; /* -2 = uncomputed sentinel */
static int s_thinking_live_preview_emitted = 0;
static bool s_thinking_live_preview_open = false;
static bool s_thinking_live_preview_capped = false;
/* Provider reasoning deltas are arbitrary byte chunks. Keep whitespace
 * state across callbacks so a newline at the end of one delta and a space at
 * the start of the next become one visual separator, not two terminal rows. */
static bool s_thinking_live_preview_space_pending = false;
static bool s_thinking_plain_output_started = false;
static bool s_thinking_plain_space_pending = false;

/* Stream heartbeat global — shared with llm.c write callback */
extern tui_stream_heartbeat_t *g_stream_heartbeat;

/* ── §9: Auto-embed pipeline ─────────────────────────────────────────── */

#define EMBED_BATCH_CAP 8

static memory_store_t g_agent_memory = {0};
static bool g_agent_memory_inited = false;

static struct {
    char text[EMBED_BATCH_CAP][512];
    char key[EMBED_BATCH_CAP][128];
    int count;
} g_embed_batch = {0};

/* ── Phase 6: Turn transition tracking (Claude Code methodology) ────── */

typedef enum {
    TURN_CONTINUE_TOOL_RESULTS,        /* normal: tools ran, send results */
    TURN_CONTINUE_COMPACT_RETRY,       /* compaction freed space, retry */
    TURN_CONTINUE_MAX_OUTPUT_ESCALATE, /* escalate max_tokens to 64k */
    TURN_CONTINUE_MAX_OUTPUT_RECOVER,  /* inject recovery msg, retry */
    TURN_CONTINUE_PAUSE_RESUME,        /* user resumed from pause menu */
    TURN_STOP_DONE,                    /* model end_turn, no tools */
    TURN_STOP_BUDGET,                  /* cost/context budget exhausted */
    TURN_STOP_INTERRUPTED,             /* Ctrl-C / ESC */
    TURN_STOP_MAX_TURNS,               /* turn limit reached */
    TURN_STOP_ERROR,                   /* unrecoverable stream error */
    TURN_STOP_EXIT_REQUESTED,          /* agent called self_exit */
} turn_transition_t;

static const char *turn_transition_name(turn_transition_t t) {
    switch (t) {
        case TURN_CONTINUE_TOOL_RESULTS:
            return "tool_results";
        case TURN_CONTINUE_COMPACT_RETRY:
            return "compact_retry";
        case TURN_CONTINUE_MAX_OUTPUT_ESCALATE:
            return "max_output_escalate";
        case TURN_CONTINUE_MAX_OUTPUT_RECOVER:
            return "max_output_recover";
        case TURN_CONTINUE_PAUSE_RESUME:
            return "pause_resume";
        case TURN_STOP_DONE:
            return "done";
        case TURN_STOP_BUDGET:
            return "budget";
        case TURN_STOP_INTERRUPTED:
            return "interrupted";
        case TURN_STOP_MAX_TURNS:
            return "max_turns";
        case TURN_STOP_ERROR:
            return "error";
        case TURN_STOP_EXIT_REQUESTED:
            return "exit_requested";
    }
    return "unknown";
}

/* ── Concurrent tool execution (Phase 2: Claude Code methodology) ──── */

#define CONCURRENT_TOOL_MAX 256 /* max parallel read-only tools per turn */

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t ready;
    int completed;
} concurrent_tool_completion_t;

typedef struct {
    /* Input (set before thread launch) */
    const char *tool_name;
    const char *tool_id;
    const char *tool_input;
    const char *tier;
    int block_index; /* index into sr.parsed.blocks[] */
    int batch_index; /* index in the batch spinner */

    /* Output (set by thread) */
    char *result; /* malloc'd MAX_TOOL_RESULT buffer */
    tool_content_t *content;
    bool ok;
    double elapsed_ms;
    bool was_timeout;
    tool_timeout_origin_t timeout_origin;
    bool done; /* protected by completion->mutex */
    concurrent_tool_completion_t *completion;

    /* Thread handle */
    pthread_t thread;
    bool thread_started;
} concurrent_tool_slot_t;

static double now_ms(void);

static bool concurrent_tool_done(concurrent_tool_slot_t *slot) {
    pthread_mutex_lock(&slot->completion->mutex);
    bool done = slot->done;
    pthread_mutex_unlock(&slot->completion->mutex);
    return done;
}

static void concurrent_tool_wait(concurrent_tool_completion_t *completion, int collected) {
    pthread_mutex_lock(&completion->mutex);
    /* Completion may precede this wait; use the count to avoid a lost wakeup. */
    while (completion->completed <= collected)
        swarm_progress_wait(&completion->ready, &completion->mutex);
    pthread_mutex_unlock(&completion->mutex);
}

/* Session-local permission overrides granted from the TUI prompt. "Allow"
 * escalates one call; "Always" adds the tool to this allowlist for the
 * current process. The actual trust policy remains in tools.c. */
#define TOOL_PERMISSION_ALWAYS_MAX 128
static char s_tool_permission_always[TOOL_PERMISSION_ALWAYS_MAX][128];
static int s_tool_permission_always_count = 0;

static bool permission_env_truthy(const char *v) {
    return v && v[0] && (strcmp(v, "0") != 0) && strcasecmp(v, "false") != 0 &&
           strcasecmp(v, "no") != 0 && strcasecmp(v, "off") != 0;
}

static bool tool_permission_prompt_available(void) {
    if (permission_env_truthy(getenv("DSCO_DISABLE_PERMISSION_PROMPTS")))
        return false;
    return isatty(STDIN_FILENO) &&
           (isatty(STDERR_FILENO) || pixel_tui_session_active());
}

static bool tool_permission_always_allowed(const char *tool_name) {
    if (!tool_name || !tool_name[0])
        return false;
    for (int i = 0; i < s_tool_permission_always_count; i++) {
        if (strcmp(s_tool_permission_always[i], tool_name) == 0)
            return true;
    }
    return false;
}

static void tool_permission_always_add(const char *tool_name) {
    if (!tool_name || !tool_name[0] ||
        s_tool_permission_always_count >= TOOL_PERMISSION_ALWAYS_MAX ||
        tool_permission_always_allowed(tool_name)) {
        return;
    }
    snprintf(s_tool_permission_always[s_tool_permission_always_count],
             sizeof(s_tool_permission_always[s_tool_permission_always_count]), "%s", tool_name);
    s_tool_permission_always_count++;
}

static void tool_failure_hash_update(uint32_t *h, const char *s) {
    if (!h)
        return;
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++)
            *h = (*h ^ (uint8_t)*p) * 16777619u;
    }
    *h = (*h ^ 0xffu) * 16777619u;
}

static uint32_t tool_validation_failure_hash(const char *tool_name, const char *tool_input,
                                             const char *error) {
    uint32_t h = 2166136261u;
    tool_failure_hash_update(&h, tool_name);
    tool_failure_hash_update(&h, tool_input);
    tool_failure_hash_update(&h, error);
    return h;
}

static bool note_tool_validation_failure(tool_metrics_t *tool_metrics, const char *tool_name,
                                         const char *tool_input, const char *error,
                                         uint32_t *last_hash, int *streak) {
    uint32_t h = tool_validation_failure_hash(tool_name, tool_input, error);
    if (last_hash && streak) {
        if (h == *last_hash)
            (*streak)++;
        else {
            *last_hash = h;
            *streak = 1;
        }
    }

    pthread_mutex_lock(&g_locks.metrics_lock);
    tool_metrics_record(tool_metrics, tool_name, false, 0.0);
    pthread_mutex_unlock(&g_locks.metrics_lock);
    SI_RECORD_TOOL(tool_name, false, 0.0, 0);

    return streak && *streak >= 2;
}

static bool maybe_escalate_tool_permission(const char *tool_name, const char *base_tier,
                                           const char *reason, const char **exec_tier,
                                           char *deny_reason, size_t deny_reason_len) {
    if (exec_tier)
        *exec_tier = base_tier;

    if (tool_permission_always_allowed(tool_name)) {
        if (exec_tier)
            *exec_tier = "trusted";
        baseline_log("security", "tool_escalated_always", tool_name, NULL);
        return true;
    }

    if (!tool_permission_prompt_available()) {
        if (deny_reason && deny_reason_len > 0) {
            snprintf(deny_reason, deny_reason_len, "%s%s",
                     reason ? reason : "tool blocked by trust policy",
                     " (no interactive permission prompt available)");
        }
        return false;
    }

    char desc[256];
    snprintf(desc, sizeof(desc), "Blocked by %s trust tier. Escalate this call to trusted?",
             base_tier ? base_tier : "current");
    tui_perm_result_t choice =
        tui_permission_prompt(tool_name, desc, reason ? reason : "tool blocked by trust policy");

    if (choice == TUI_PERM_ALLOW || choice == TUI_PERM_ALWAYS) {
        if (choice == TUI_PERM_ALWAYS)
            tool_permission_always_add(tool_name);
        if (exec_tier)
            *exec_tier = "trusted";
        baseline_log("security",
                     choice == TUI_PERM_ALWAYS ? "tool_escalated_always" : "tool_escalated_once",
                     tool_name, NULL);
        return true;
    }

    if (deny_reason && deny_reason_len > 0) {
        snprintf(deny_reason, deny_reason_len, "%s%s",
                 reason ? reason : "tool blocked by trust policy",
                 choice == TUI_PERM_CANCEL ? " (permission prompt cancelled)"
                                           : " (permission denied by user)");
    }
    return false;
}

static void *concurrent_tool_thread(void *arg) {
    concurrent_tool_slot_t *slot = (concurrent_tool_slot_t *)arg;
    double t0 = now_ms();

    tool_watchdog_t wd;
    int timeout = tool_timeout_for_input(slot->tool_name, slot->tool_input);
    g_tool_timed_out = 0;
    watchdog_start(&wd, pthread_self(), slot->tool_name, timeout);

    slot->ok = tools_execute_for_tier(slot->tool_name, slot->tool_input, slot->tier, slot->result,
                                      MAX_TOOL_RESULT);
    slot->content = tool_content_take();
    dsco_strip_terminal_controls_inplace(slot->result);

    slot->elapsed_ms = (now_ms() - t0) * 1000.0;
    slot->timeout_origin = tool_telemetry_origin();
    slot->was_timeout = wd.timed_out || slot->timeout_origin != TOOL_TIMEOUT_NONE;
    watchdog_stop(&wd);

    if (slot->was_timeout) {
        slot->ok = false;
        size_t cur = strlen(slot->result);
        snprintf(slot->result + cur, MAX_TOOL_RESULT - cur, "\n[timeout: %s exceeded %ds]",
                 slot->tool_name, timeout);
    }

    /* Oversized results spill to the context fabric: preview stays inline,
     * full bytes get a durable ck: key the model can range-fetch later. */
    result_spill(slot->result, MAX_TOOL_RESULT, slot->tool_name, 0);
    size_t rlen = strlen(slot->result);
    if (rlen >= MAX_TOOL_RESULT - 256) {
        size_t cur = strlen(slot->result);
        snprintf(slot->result + cur, MAX_TOOL_RESULT - cur,
                 "\n[WARNING: output truncated at %zu bytes]", rlen);
    }

    pthread_mutex_lock(&slot->completion->mutex);
    slot->done = true;
    slot->completion->completed++;
    pthread_cond_signal(&slot->completion->ready);
    pthread_mutex_unlock(&slot->completion->mutex);
    return NULL;
}

/* Extract first + last sentence from text */
static void extract_bookend_summary(const char *text, char *out, size_t outlen) {
    if (!text || !out || outlen < 4) {
        if (out)
            out[0] = '\0';
        return;
    }

    /* First sentence: up to first period/newline or 200 chars */
    const char *end1 = text;
    int len1 = 0;
    while (*end1 && *end1 != '\n' && len1 < 200) {
        if (*end1 == '.' && (end1[1] == ' ' || end1[1] == '\n' || end1[1] == '\0')) {
            len1 = (int)(end1 - text) + 1;
            break;
        }
        end1++;
        len1++;
    }
    if (len1 == 0 || len1 >= 200)
        len1 = (end1 - text) < 200 ? (int)(end1 - text) : 200;

    /* Last sentence: scan backwards from end */
    size_t tlen = strlen(text);
    const char *last_start = text + tlen;
    if (tlen > (size_t)len1 + 10) {
        const char *p = text + tlen - 2;
        while (p > text + len1) {
            if (*p == '.' && (p[1] == ' ' || p[1] == '\n')) {
                last_start = p + 2;
                break;
            }
            p--;
        }
    }

    int n = snprintf(out, outlen, "%.*s", len1, text);
    if (last_start > text + len1 && (size_t)n < outlen - 10) {
        size_t remaining = tlen - (size_t)(last_start - text);
        if (remaining > 200)
            remaining = 200;
        snprintf(out + n, outlen - (size_t)n, " ... %.*s", (int)remaining, last_start);
    }
}

/* Flush accumulated embed batch: one Jina API call, store all in working memory */
static void flush_embed_batch(void) {
    if (g_embed_batch.count == 0 || !g_agent_memory_inited)
        return;

    for (int i = 0; i < g_embed_batch.count; i++) {
        int id = memory_store(&g_agent_memory, MEM_WORKING, g_embed_batch.key[i],
                              g_embed_batch.text[i], 0.5);
        if (id >= 0) {
            /* Embed and attach — tools_embed_text handles the API call */
            int dim = 0;
            float *vec = tools_embed_text(g_embed_batch.text[i], &dim);
            if (vec && dim > 0) {
                memory_entry_set_embedding(&g_agent_memory, g_embed_batch.key[i], vec, dim);
                free(vec);
            }
        }
    }
    g_embed_batch.count = 0;
}

static void agent_memory_ensure_init(void) {
    if (g_agent_memory_inited)
        return;
    memory_store_init(&g_agent_memory);
    g_agent_memory_inited = true;
}

/* ── MCP integration ───────────────────────────────────────────────────── */

static mcp_registry_t g_mcp = {0};

/* MCP tool execution callback for external tool system */
static char *mcp_tool_execute_cb(const char *name, const char *input_json, void *ctx) {
    mcp_registry_t *reg = (mcp_registry_t *)ctx;
    return mcp_call_tool(reg, name, input_json);
}

static void mcp_register_discovered_tools(mcp_registry_t *reg) {
    int mcp_count;
    const mcp_tool_t *mcp_tools = mcp_get_tools(reg, &mcp_count);
    for (int i = 0; i < mcp_count; i++) {
        tools_register_external_with_output(mcp_tools[i].name, mcp_tools[i].description,
                                            mcp_tools[i].input_schema,
                                            mcp_tools[i].output_schema, mcp_tool_execute_cb, reg);
        if (mcp_tools[i].server_idx >= 0 && mcp_tools[i].server_idx < reg->server_count) {
            const mcp_server_t *server = &reg->servers[mcp_tools[i].server_idx];
            /* Keep the configured service identity in discovery metadata. MCP
             * tools use short stable names such as mcp__email__inbox, while
             * operators naturally ask for the configured service name such as
             * "Cloudmail MCP". Without this bridge, the resolver cannot pick
             * an otherwise connected endpoint. */
            tools_register_external_metadata(
                mcp_tools[i].name, server->name,
                server->description[0] ? server->description : server->name, "mcp", "MCP",
                server->description, "external_mcp", 0, "live");
        }
    }
    /* The bg loader (see mcp_bg_init_thread) sets g_mcp_bg_active so the
     * notification routes through tui_panel_notify instead of fprintf,
     * which would otherwise smear over the input panel rows. */
}

/* ── Background MCP loader ─────────────────────────────────────────────────
 * Connecting to MCP servers can take seconds (especially HTTP cold-starts
 * like Modal). Running mcp_init synchronously before the input panel renders
 * makes the REPL feel frozen on startup. Instead we paint the panel first,
 * then load MCP in a worker thread; tools register progressively. */

static pthread_t g_mcp_bg_thread;
static volatile int g_mcp_bg_started = 0; /* thread spawned */
static volatile int g_mcp_bg_active = 0;  /* thread still running */

static void *mcp_bg_init_thread(void *arg) {
    tui_status_bar_t *sb = (tui_status_bar_t *)arg;
    /* Honor an explicit debug request even though we normally run silent — the
     * whole point of DSCO_MCP_DEBUG is to surface why a server won't connect. */
    mcp_set_silent(getenv("DSCO_MCP_DEBUG") == NULL);
    int n = mcp_init(&g_mcp);
    if (n > 0)
        mcp_register_discovered_tools(&g_mcp);
    mcp_set_silent(false);

    /* Tool Management stays demand-paged: discover_tools queries the remote
     * service-wide index and registers only relevant schemas.  Never download
     * thousands of full contracts on the startup path.  Operators can still
     * request an eager snapshot explicitly with `dsco tools register`. */

    if (sb) {
        char note[160];
        if (g_mcp.server_count == 0 && g_mcp.configured_count == 0) {
            /* No servers configured — nothing to announce. */
        } else if (g_mcp.tool_count > 0) {
            snprintf(note, sizeof(note), "mcp: %d tools from %d server%s ready%s%s",
                     g_mcp.tool_count, g_mcp.server_count, g_mcp.server_count == 1 ? "" : "s",
                     g_mcp.failed_count > 0 ? " · " : "",
                     g_mcp.failed_count > 0 ? "some failed" : "");
            tui_panel_notify(sb, TUI_PANEL_NOTE_OK, note);
        } else if (g_mcp.failed_count > 0) {
            snprintf(note, sizeof(note), "mcp: all %d server%s failed to connect",
                     g_mcp.failed_count, g_mcp.failed_count == 1 ? "" : "s");
            tui_panel_notify(sb, TUI_PANEL_NOTE_WARN, note);
        }
    }

    __atomic_store_n(&g_mcp_bg_active, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* Drain freshly-finished background-agent pets into mini-notifications in the
 * input panel's middle rows. Called each time we read user input, so completions
 * that land between turns surface without the user polling. Each pet notifies
 * exactly once (pet_roster_next_unnotified marks it). */
static void drain_pet_notifications(tui_status_bar_t *sb) {
    if (!sb)
        return;
    pet_roster_t *r = pet_roster_global();
    pet_status_t st;
    char label[64];
    pet_bones_t bones;
    int id;
    while ((id = pet_roster_next_unnotified(r, &st, label, sizeof(label), &bones)) >= 0) {
        pet_bones_t fb = bones;
        fb.eye = (st == PET_ST_ERROR) ? 2 : 3; /* dizzy × / wide ◉ */
        char face[32];
        pet_render_face(&fb, face, sizeof(face));
        char note[160];
        snprintf(note, sizeof(note), "%s  agent #%d %s — %.40s", face, id,
                 st == PET_ST_DONE ? "done" : "failed", label);
        tui_panel_notify(sb, st == PET_ST_DONE ? TUI_PANEL_NOTE_OK : TUI_PANEL_NOTE_WARN, note);
    }
}

static bool mcp_bg_init_start(tui_status_bar_t *sb) {
    if (g_mcp_bg_started)
        return true;
    mcp_cancel_reset();
    __atomic_store_n(&g_mcp_bg_active, 1, __ATOMIC_RELEASE);
    if (pthread_create(&g_mcp_bg_thread, NULL, mcp_bg_init_thread, sb) != 0) {
        /* Thread exhaustion must not turn remote discovery into an input
         * stall. Leave local input usable and allow /mcp reload to retry. */
        __atomic_store_n(&g_mcp_bg_active, 0, __ATOMIC_RELEASE);
        tui_warning("MCP loader could not start; use /mcp reload to retry");
        return false;
    }
    g_mcp_bg_started = 1;
    return true;
}

static void mcp_bg_init_join(void) {
    if (!g_mcp_bg_started)
        return;
    pthread_join(g_mcp_bg_thread, NULL);
    g_mcp_bg_started = 0;
}

/* ── Rate limiter (token bucket) ───────────────────────────────────────── */

typedef struct {
    double tokens;      /* current token count */
    double max_tokens;  /* bucket capacity */
    double refill_rate; /* tokens per second */
    double last_refill; /* timestamp */
} rate_limiter_t;

static double now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static void rate_limiter_init(rate_limiter_t *rl, double max_tokens, double refill_rate) {
    rl->tokens = max_tokens;
    rl->max_tokens = max_tokens;
    rl->refill_rate = refill_rate;
    rl->last_refill = now_ms();
}

static bool rate_limiter_acquire(rate_limiter_t *rl) {
    if (g_interrupted)
        return false;
    double now = now_ms();
    double elapsed = now - rl->last_refill;
    rl->tokens += elapsed * rl->refill_rate;
    if (rl->tokens > rl->max_tokens)
        rl->tokens = rl->max_tokens;
    rl->last_refill = now;

    if (rl->tokens >= 1.0) {
        rl->tokens -= 1.0;
        return true;
    }
    /* Wait for token to become available */
    double wait = (1.0 - rl->tokens) / rl->refill_rate;
    if (wait > 0 && wait < 30.0) {
        fprintf(stderr, "  %srate limit: waiting %.1fs%s\n", TUI_DIM, wait, TUI_RESET);
        if (usleep((useconds_t)(wait * 1e6)) != 0 && errno == EINTR && g_interrupted) {
            return false;
        }
        if (g_interrupted)
            return false;
        rl->tokens = 0;
        rl->last_refill = now_ms();
    }
    return true;
}

/* ── Cost budget ───────────────────────────────────────────────────────── */

double g_cost_budget = 0.0;         /* default off (non-static: llm.c budget pressure) */
static double g_daily_budget = 0.0; /* default off */

/* Cost limits are opt-in. Explicit session, daily and child budgets apply;
   otherwise keep observing spend without ending the task. */
static void init_cost_budgets(void) {
    bool explicit_session = false, explicit_daily = false;

    const char *sb = getenv("DSCO_BUDGET");
    if (sb && sb[0]) {
        g_cost_budget = atof(sb);
        explicit_session = true;
    }

    const char *db = getenv("DSCO_DAILY_BUDGET");
    if (db && db[0]) {
        g_daily_budget = atof(db);
        explicit_daily = true;
    }

    const char *child_budget = getenv("DSCO_CHILD_BUDGET");
    if (child_budget && child_budget[0]) {
        double cb = atof(child_budget);
        if (cb > 0 && (g_cost_budget <= 0 || cb < g_cost_budget))
            g_cost_budget = cb;
        explicit_session = true;
    }

    if (!explicit_session || !explicit_daily) {
        double ds = 0.0, dd = 0.0;
        spend_governor_default_budgets(explicit_session && explicit_daily, &ds, &dd);
        if (!explicit_session && ds > 0)
            g_cost_budget = ds;
        if (!explicit_daily && dd > 0)
            g_daily_budget = dd;
    }
}

static double session_cost(const session_state_t *session) {
    return cost_budget_session_spent_usd(session);
}

static int usage_cache_denominator(const usage_t *u) {
    if (!u)
        return 0;
    long long total = (u->input_tokens > 0 ? (long long)u->input_tokens : 0) +
                      (u->cache_read_input_tokens > 0 ? (long long)u->cache_read_input_tokens : 0) +
                      (u->cache_creation_input_tokens > 0 ? (long long)u->cache_creation_input_tokens : 0);
    return total > INT_MAX ? INT_MAX : (int)total;
}

static double usage_cache_hit_ratio(const usage_t *u) {
    int denom = usage_cache_denominator(u);
    if (denom <= 0 || !u)
        return 0.0;
    return (double)u->cache_read_input_tokens / (double)denom;
}

static int session_cache_denominator(const session_state_t *session) {
    if (!session)
        return 0;
    return session->total_input_tokens + session->total_cache_read_tokens +
           session->total_cache_write_tokens;
}

static double session_cache_hit_ratio(const session_state_t *session) {
    int denom = session_cache_denominator(session);
    if (denom <= 0 || !session)
        return 0.0;
    return (double)session->total_cache_read_tokens / (double)denom;
}

typedef enum {
    CACHE_EXPECT_NONE = 0,
    CACHE_EXPECT_EXPLICIT_BREAKPOINTS,
    CACHE_EXPECT_AUTOMATIC_PROVIDER,
} cache_expectation_t;

static cache_expectation_t model_cache_expectation(const char *model) {
    if (provider_model_supports_cache_control(model))
        return CACHE_EXPECT_EXPLICIT_BREAKPOINTS;
    if (provider_model_supports_automatic_prompt_cache(model))
        return CACHE_EXPECT_AUTOMATIC_PROVIDER;
    return CACHE_EXPECT_NONE;
}

static bool usage_has_cache_telemetry(const usage_t *u) {
    return u && (u->cache_read_input_tokens > 0 || u->cache_creation_input_tokens > 0);
}

static bool session_has_cache_telemetry(const session_state_t *session) {
    return session &&
           (session->total_cache_read_tokens > 0 || session->total_cache_write_tokens > 0);
}

static const char *cache_expectation_label(cache_expectation_t expectation) {
    switch (expectation) {
        case CACHE_EXPECT_EXPLICIT_BREAKPOINTS:
            return "explicit-breakpoint";
        case CACHE_EXPECT_AUTOMATIC_PROVIDER:
            return "automatic-provider";
        case CACHE_EXPECT_NONE:
        default:
            return "none";
    }
}

static bool agent_text_quality_critical(const char *text) {
    if (!text || !text[0])
        return false;
    static const char *needles[] = {
        "constitution",      "constitutional", "doctrine",
        "governance",        "governor",       "policy",
        "system prompt",     "self-modification",
        "self modification", "recursive repair",
        "rsi",               "consent",        "verification swarm",
        "verifier",          "rubric",         "calibration",
        "blast radius",
    };
    for (size_t i = 0; i < sizeof(needles) / sizeof(needles[0]); i++) {
        if (strcasestr(text, needles[i]))
            return true;
    }
    return false;
}

static const char *cache_status_label(const char *model, const usage_t *u,
                                      const session_state_t *session) {
    cache_expectation_t expectation = model_cache_expectation(model);
    if (usage_has_cache_telemetry(u))
        return "observed";
    /* A3 fix: distinguish "session was warm but this turn reported usage with
     * zero cache tokens" (a real mid-session cache loss on explicit-breakpoint
     * providers) from "this turn simply carried no usage telemetry yet". The
     * old logic collapsed both into "warm-session", hiding prefix
     * invalidation from exactly the turns where it happened. */
    bool turn_reported_usage = u && u->input_tokens > 0;
    if (session_has_cache_telemetry(session)) {
        if (turn_reported_usage &&
            expectation == CACHE_EXPECT_EXPLICIT_BREAKPOINTS)
            return "cache-lost";
        return "warm-session";
    }
    if (turn_reported_usage &&
        expectation == CACHE_EXPECT_EXPLICIT_BREAKPOINTS)
        return "cold";
    if (expectation == CACHE_EXPECT_AUTOMATIC_PROVIDER)
        return "telemetry-pending";
    if (expectation == CACHE_EXPECT_EXPLICIT_BREAKPOINTS)
        return "cold";
    return "n/a";
}

static bool check_cost_budget(session_state_t *session) {
    double cost = session_cost(session);

    /* Daily budget (cross-session, from baseline DB) */
    if (g_daily_budget > 0) {
        double daily = baseline_daily_cost() + cost;
        if (daily >= g_daily_budget) {
            fprintf(stderr, "  %s%sdaily budget exceeded: $%.2f / $%.2f%s\n", TUI_BOLD, TUI_RED,
                    daily, g_daily_budget, TUI_RESET);
            fprintf(stderr,
                    "  %sraise it: /budget %.0f  (lifts the daily cap too) · "
                    "/budget daily <amount> · /budget off%s\n",
                    TUI_DIM, daily + 10, TUI_RESET);
            return false;
        }
        if (daily >= g_daily_budget * 0.8) {
            fprintf(stderr, "  %sdaily spend: $%.2f / $%.2f (%.0f%%)%s\n", TUI_YELLOW, daily,
                    g_daily_budget, 100.0 * daily / g_daily_budget, TUI_RESET);
        }
    }

    /* Session budget */
    if (g_cost_budget <= 0)
        return true;
    if (cost >= g_cost_budget) {
        fprintf(stderr, "  %s%ssession budget exceeded: $%.4f / $%.4f%s\n", TUI_BOLD, TUI_RED, cost,
                g_cost_budget, TUI_RESET);
        fprintf(stderr, "  %soverride: /budget <amount> or export DSCO_BUDGET=<amount>%s\n",
                TUI_DIM, TUI_RESET);
        return false;
    }
    if (cost >= g_cost_budget * 0.9) {
        fprintf(stderr, "  %scost warning: $%.4f / $%.4f (%.0f%%)%s\n", TUI_YELLOW, cost,
                g_cost_budget, 100.0 * cost / g_cost_budget, TUI_RESET);
    }
    return true;
}

static void update_budget_hud(tui_status_bar_t *sb, const session_state_t *session,
                              double session_started_at) {
    if (!sb || !session || g_cost_budget <= 0.0) {
        tui_status_bar_set_budget(sb, 0.0, 0.0, 0.0, -1.0);
        return;
    }

    double cost = session_cost(session);
    double elapsed_seconds = now_ms() - session_started_at;
    double burn_rate = 0.0;
    if (elapsed_seconds > 1.0 && cost > 0.0)
        burn_rate = cost / (elapsed_seconds / 3600.0);

    double percent = (cost / g_cost_budget) * 100.0;
    double runway = -1.0;
    if (cost >= g_cost_budget) {
        runway = 0.0;
    } else if (burn_rate > 0.0) {
        runway = ((g_cost_budget - cost) / burn_rate) * 3600.0;
    }

    tui_status_bar_set_budget(sb, g_cost_budget, burn_rate, percent, runway);
}

/* ── Executive decision hooks ──────────────────────────────────────────────
 * executive_decision is a model-invocable tool ("end conversation now,
 * gap budget at $48"). The pure decision engine lives in executive.c; these
 * file-scope hooks give it bounded access to the live session. */

static session_state_t *g_exec_session = NULL;
static frontier_ledger_t *g_exec_frontier = NULL;
static char g_exec_downshift_reason[256] = "";
static char g_exec_escalation[512] = "";

static void exec_hook_request_exit(const char *reason) {
    g_agent_exit_requested = 1;
    fprintf(stderr, "  %s◆ executive: ending conversation — %s%s\n", TUI_YELLOW,
            reason ? reason : "", TUI_RESET);
}
static double exec_hook_get_budget(void) {
    extern double g_cost_budget;
    return g_cost_budget;
}
static void exec_hook_set_budget(double usd) {
    extern double g_cost_budget;
    g_cost_budget = usd;
}
static double exec_hook_get_spent(void) {
    return g_exec_session ? session_cost(g_exec_session) : 0.0;
}
static void exec_hook_force_red(bool on) {
    (void)on; /* state lives in executive.c (executive_spending_paused) */
}
static void exec_hook_downshift(const char *reason) {
    snprintf(g_exec_downshift_reason, sizeof(g_exec_downshift_reason), "%s",
             reason ? reason : "");
    fprintf(stderr, "  %s◆ executive: model downshift advised — %s%s\n", TUI_DIM,
            g_exec_downshift_reason, TUI_RESET);
}
static void exec_hook_escalate(const char *question) {
    snprintf(g_exec_escalation, sizeof(g_exec_escalation), "%s",
             question ? question : "");
    fprintf(stderr, "\n  %s%s◆ DECISION NEEDED ◆%s\n  %s%s%s\n\n", TUI_BOLD, TUI_YELLOW,
            TUI_RESET, TUI_BOLD, g_exec_escalation, TUI_RESET);
}
static bool exec_hook_frontier(double *score, bool *on_frontier, char *summary,
                               size_t summary_len) {
    if (!g_exec_frontier || g_exec_frontier->win_fill < 4)
        return false; /* not enough evidence to gate on */
    frontier_verdict_t v = frontier_verdict(g_exec_frontier);
    if (score)
        *score = v.score;
    if (on_frontier)
        *on_frontier = v.on_frontier;
    if (summary && summary_len)
        snprintf(summary, summary_len, "%s", v.summary);
    return true;
}
static void exec_hook_audit(const char *category, const char *title,
                            const char *detail) {
    baseline_log(category, title, detail, NULL);
}

/* External-tool adapter: returns malloc'd JSON result. */
static char *exec_tool_adapter(const char *name, const char *input_json, void *ctx) {
    (void)name;
    (void)ctx;
    char result[2048];
    executive_decide(input_json, result, sizeof(result));
    return safe_strdup(result);
}

static void executive_wire_session(session_state_t *session,
                                   frontier_ledger_t *frontier) {
    g_exec_session = session;
    g_exec_frontier = frontier;
    executive_hooks_t hooks = {0};
    hooks.request_exit = exec_hook_request_exit;
    hooks.get_session_budget = exec_hook_get_budget;
    hooks.set_session_budget = exec_hook_set_budget;
    hooks.get_session_spent = exec_hook_get_spent;
    hooks.force_phase_red = exec_hook_force_red;
    hooks.request_model_downshift = exec_hook_downshift;
    hooks.escalate = exec_hook_escalate;
    hooks.frontier_snapshot = exec_hook_frontier;
    hooks.audit = exec_hook_audit;
    executive_set_hooks(&hooks);
    tools_register_external(
        "executive_decision",
        "Make a bounded executive decision about this session: end_conversation, "
        "pause_spending, resume_spending, downshift_model, raise_budget, "
        "lower_budget, escalate_to_user. Requires a substantive reason citing "
        "evidence (e.g. \"gap budget at $48\", \"frontier score 0.31, cache waste "
        "dominant\"). Budget raises are bounded (<=2x, hard ceiling) and rejected "
        "while off the efficiency frontier.",
        "{\"type\":\"object\",\"properties\":{"
        "\"decision\":{\"type\":\"string\",\"enum\":[\"end_conversation\","
        "\"pause_spending\",\"resume_spending\",\"downshift_model\","
        "\"raise_budget\",\"lower_budget\",\"escalate_to_user\"]},"
        "\"reason\":{\"type\":\"string\",\"description\":\"Evidence driving the "
        "decision\"},"
        "\"amount_usd\":{\"type\":\"number\",\"description\":\"New budget for "
        "raise_budget/lower_budget\"}},"
        "\"required\":[\"decision\",\"reason\"]}",
        exec_tool_adapter, NULL);
}

/* ── Provider management ───────────────────────────────────────────────── */

static provider_t *g_provider = NULL;
static const char *g_provider_override_name = NULL;

/* Shared with headless requests; all archival crosses the tool gate. */
static char *interactive_bounded_request(conversation_t *conv, session_state_t *session,
                                         const char *key) {
    return request_context_build(g_provider, conv, session, key, dsco_max_tokens());
}

/* Match request admission's input room, not the model's maximum possible
 * output reserve. Refresh capacity without using lifetime billing counters. */
static int interactive_context_limit(session_state_t *session) {
    effective_context_window(session);
    int reserve = session->max_output_override > 0 ? session->max_output_override : dsco_max_tokens();
    return input_budget_effective_limit(session->context_window, reserve);
}

static bool env_truthy(const char *value) {
    return value &&
           (value[0] == '1' || strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0);
}

static int thinking_live_preview_limit(void) {
    if (s_thinking_live_preview_limit != -2)
        return s_thinking_live_preview_limit;

    const char *env = getenv("DSCO_THINKING_STREAM_PREVIEW");
    if (!env || !env[0]) {
        /* Default: full reasoning trace, uncapped. */
        s_thinking_live_preview_limit = THINKING_LIVE_PREVIEW_UNLIMITED;
        return s_thinking_live_preview_limit;
    }
    if (strcmp(env, "0") == 0 || strcasecmp(env, "false") == 0 ||
        strcasecmp(env, "no") == 0 || strcasecmp(env, "off") == 0) {
        s_thinking_live_preview_limit = 0;
        return s_thinking_live_preview_limit;
    }
    if (strcasecmp(env, "full") == 0 || strcasecmp(env, "all") == 0 ||
        strcasecmp(env, "-1") == 0 || strcasecmp(env, "unlimited") == 0) {
        s_thinking_live_preview_limit = THINKING_LIVE_PREVIEW_UNLIMITED;
        return s_thinking_live_preview_limit;
    }

    char *end = NULL;
    long n = strtol(env, &end, 10);
    if (end && *end == '\0' && n >= 0) {
        if (n > THINKING_LIVE_PREVIEW_MAX)
            n = THINKING_LIVE_PREVIEW_MAX;
        s_thinking_live_preview_limit = (int)n;
    } else {
        s_thinking_live_preview_limit = THINKING_LIVE_PREVIEW_UNLIMITED;
    }
    return s_thinking_live_preview_limit;
}

static void thinking_live_preview_reset(void) {
    s_thinking_live_preview_emitted = 0;
    s_thinking_live_preview_open = false;
    s_thinking_live_preview_capped = false;
    s_thinking_live_preview_space_pending = false;
    s_thinking_plain_output_started = false;
    s_thinking_plain_space_pending = false;
}

static void thinking_live_preview_feed(const char *text) {
    int limit = thinking_live_preview_limit();
    bool unlimited = (limit < 0); /* THINKING_LIVE_PREVIEW_UNLIMITED */
    if (limit == 0 || !text || !text[0])
        return;
    if (!unlimited && s_thinking_live_preview_emitted >= limit)
        return;

    if (!s_thinking_live_preview_open) {
        fprintf(stderr, "  %s[thinking stream]%s ", TUI_DIM, TUI_RESET);
        s_thinking_live_preview_open = true;
    }

    /* The provider stream is not a terminal transcript. Reasoning often
     * arrives with model-native line breaks or soft-wraps between tokens;
     * render it as flowed prose so every source newline cannot create a new
     * terminal row. Strip controls before classification so an escape
     * sequence cannot contribute visible bytes or affect whitespace state. */
    char input[384];
    const char *cursor = text;
    size_t remaining = strlen(text);
    while (remaining > 0 && (unlimited || s_thinking_live_preview_emitted < limit)) {
        size_t in_len = remaining;
        if (in_len >= sizeof(input))
            in_len = sizeof(input) - 1;
        memcpy(input, cursor, in_len);
        input[in_len] = '\0';
        dsco_strip_terminal_controls_inplace(input);

        char flowed[384];
        size_t flowed_len = 0;
        for (size_t i = 0;
             input[i] &&
             (unlimited || s_thinking_live_preview_emitted + (int)flowed_len < limit);
             i++) {
            unsigned char c = (unsigned char)input[i];
            if (isspace(c)) {
                if (s_thinking_live_preview_emitted + (int)flowed_len > 0)
                    s_thinking_live_preview_space_pending = true;
                continue;
            }

            if (s_thinking_live_preview_space_pending) {
                if (!unlimited && s_thinking_live_preview_emitted + (int)flowed_len >= limit)
                    break;
                flowed[flowed_len++] = ' ';
                s_thinking_live_preview_space_pending = false;
            }
            if (!unlimited && s_thinking_live_preview_emitted + (int)flowed_len >= limit)
                break;
            flowed[flowed_len++] = (char)c;

            if (flowed_len == sizeof(flowed) - 1)
                break;
        }

        if (flowed_len > 0) {
            fputs(TUI_DIM TUI_ITALIC, stderr);
            fwrite(flowed, 1, flowed_len, stderr);
            fputs(TUI_RESET, stderr);
            s_thinking_live_preview_emitted += (int)flowed_len;
        }

        /* `input` is a bounded copy of the source. Advance by its original
         * byte count; terminal-control stripping only changes the copy. */
        cursor += in_len;
        remaining -= in_len;
    }

    if (!unlimited && s_thinking_live_preview_emitted >= limit &&
        !s_thinking_live_preview_capped) {
        fprintf(stderr, "%s ... [thinking preview capped at %d chars]%s", TUI_DIM, limit,
                TUI_RESET);
        s_thinking_live_preview_capped = true;
    }
    fflush(stderr);
}

static void thinking_live_preview_close(void) {
    if (s_thinking_live_preview_open) {
        fprintf(stderr, "\n");
        fflush(stderr);
    }
    s_thinking_live_preview_open = false;
}

/* Uncapped fallback for `collapsible_thinking=off`. Keep the same flowed
 * whitespace contract as the capped preview, but process arbitrarily long
 * provider deltas in bounded chunks so presentation never truncates content. */
static void thinking_plain_feed(const char *text) {
    if (!text || !text[0])
        return;

    char input[384];
    const char *cursor = text;
    size_t remaining = strlen(text);
    while (remaining > 0) {
        size_t in_len = remaining;
        if (in_len >= sizeof(input))
            in_len = sizeof(input) - 1;
        memcpy(input, cursor, in_len);
        input[in_len] = '\0';
        dsco_strip_terminal_controls_inplace(input);

        char flowed[384];
        size_t flowed_len = 0;
        for (size_t i = 0; input[i]; i++) {
            unsigned char c = (unsigned char)input[i];
            if (isspace(c)) {
                if (s_thinking_plain_output_started || flowed_len > 0)
                    s_thinking_plain_space_pending = true;
                continue;
            }

            if (s_thinking_plain_space_pending || !s_thinking_plain_output_started) {
                if (flowed_len == sizeof(flowed) - 1) {
                    fwrite(flowed, 1, flowed_len, stderr);
                    flowed_len = 0;
                }
                flowed[flowed_len++] = ' ';
                s_thinking_plain_space_pending = false;
            }
            if (flowed_len == sizeof(flowed) - 1) {
                fwrite(flowed, 1, flowed_len, stderr);
                flowed_len = 0;
            }
            flowed[flowed_len++] = (char)c;
            s_thinking_plain_output_started = true;
        }
        if (flowed_len > 0)
            fwrite(flowed, 1, flowed_len, stderr);

        cursor += in_len;
        remaining -= in_len;
    }
}

typedef struct {
    char providers[8][64];
    int count;
} provider_failover_state_t;

static void provider_failover_reset(provider_failover_state_t *st) {
    if (st)
        memset(st, 0, sizeof(*st));
}

static bool provider_failover_has(const provider_failover_state_t *st, const char *provider) {
    if (!st || !provider || !provider[0])
        return false;
    for (int i = 0; i < st->count; i++) {
        if (strcmp(st->providers[i], provider) == 0)
            return true;
    }
    return false;
}

static void provider_failover_mark(provider_failover_state_t *st, const char *provider) {
    if (!st || !provider || !provider[0] || provider_failover_has(st, provider))
        return;
    if (st->count >= (int)(sizeof(st->providers) / sizeof(st->providers[0])))
        return;
    snprintf(st->providers[st->count++], sizeof(st->providers[0]), "%s", provider);
}

static bool provider_failover_available(const char *provider, const char *api_key) {
    if (!provider || !provider[0])
        return false;
    if (!provider_has_usable_key(provider, api_key))
        return false;
    if (provider_pool_subscription_exhausted_until(provider) > time(NULL))
        return false;
    provider_slot_t *slot = provider_pool_slot(provider);
    if (slot && slot->state == POOL_SLOT_TRIPPED && slot->tripped_until &&
        time(NULL) < slot->tripped_until)
        return false;
    return true;
}

#define DSCO_UNKNOWN_SUBSCRIPTION_RESET_SECS 300
#define DSCO_BILLING_CYCLE_RESET_RETRY_SECS 3600

static time_t subscription_exhausted_until_for_retry(const char *provider,
                                                     const stream_result_t *sr) {
    time_t now = time(NULL);
    if (sr && sr->credit_reset_at > now)
        return sr->credit_reset_at;
    time_t existing = provider_pool_subscription_exhausted_until(provider);
    if (existing > now)
        return existing;
    /* Kimi Code quota errors carry no reset timestamp, but the official
     * client's usages endpoint does. Ask it which window is exhausted and
     * when it reopens. */
    if (provider && strcmp(provider, "kimi-code") == 0) {
        time_t reset = kimi_code_quota_reset_at();
        /* Sanity-cap at 35 days so shape drift can't park the lane forever. */
        if (reset > now && reset <= now + 35 * 24 * 3600)
            return reset;
    }
    /* Kimi Code distinguishes a rolling 5-hour window ("usage limit for this
     * period") from weekly/monthly allocation ("... for this billing cycle")
     * without a reset timestamp. A cycle-level exhaustion won't clear for
     * days, so probe hourly instead of every few minutes. */
    for (int i = 0; sr && i < sr->parsed.count; i++) {
        const char *txt = sr->parsed.blocks[i].text;
        if (txt && strcasestr(txt, "billing cycle"))
            return now + DSCO_BILLING_CYCLE_RESET_RETRY_SECS;
    }
    return now + DSCO_UNKNOWN_SUBSCRIPTION_RESET_SECS;
}

static bool stream_result_is_credit_exhausted(const stream_result_t *sr) {
    return provider_stream_result_is_credit_exhausted(
        g_provider ? g_provider->name : NULL, sr);
}

static bool stream_result_replay_unsafe(const stream_result_t *sr) {
    if (s_turn_provider_activity) return true;
    const char *reason = sr->parsed.stop_reason;
    if (reason && (!strcmp(reason, "incomplete_stream") || !strcmp(reason, "interrupted") ||
                   !strcmp(reason, "invalid_tool_call") || !strcmp(reason, "invalid_tool_arguments")))
        return true;
    for (int i = 0; i < sr->parsed.count; i++) {
        const char *type = sr->parsed.blocks[i].type;
        if (type && (!strcmp(type, "tool_use") || !strcmp(type, "server_tool_use")))
            return true;
    }
    return false;
}

typedef enum {
    FALLBACK_DECISION_AUTO = 0,
    FALLBACK_DECISION_PAYG,
    FALLBACK_DECISION_CHAIN,
    FALLBACK_DECISION_MODEL,
    FALLBACK_DECISION_STOP,
} fallback_decision_t;

static void format_reset_time(time_t reset_at, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    if (reset_at <= 0) {
        snprintf(out, out_len, "unknown reset time");
        return;
    }
    struct tm tmv;
    localtime_r(&reset_at, &tmv);
    strftime(out, out_len, "%Y-%m-%d %H:%M %Z", &tmv);
}

static bool fallback_prompt_enabled(void) {
    const char *prompt = getenv("DSCO_FALLBACK_PROMPT");
    if (prompt && prompt[0] &&
        (prompt[0] == '0' || strcasecmp(prompt, "false") == 0 || strcasecmp(prompt, "no") == 0))
        return false;
    if (env_truthy(getenv("DSCO_AUTO_FALLBACK")))
        return false;
    return isatty(STDIN_FILENO) &&
           (isatty(STDERR_FILENO) || pixel_tui_session_active());
}

static fallback_decision_t prompt_subscription_fallback_choice(const session_state_t *session,
                                                               const char *provider_name,
                                                               const char *api_key, time_t reset_at,
                                                               char *chosen_model,
                                                               size_t chosen_model_len) {
    if (chosen_model && chosen_model_len > 0)
        chosen_model[0] = '\0';
    if (!fallback_prompt_enabled())
        return FALLBACK_DECISION_AUTO;

    char reset_buf[64];
    format_reset_time(reset_at, reset_buf, sizeof(reset_buf));
    char title[128];
    snprintf(title, sizeof(title), "%s allocation exhausted",
             provider_name && provider_name[0] ? provider_name : "provider");
    char subtitle[128];
    snprintf(subtitle, sizeof(subtitle), "reopens: %s", reset_buf);

    enum {
        FB_MENU_PAYG = 1,
        FB_MENU_CHAIN = 2,
        FB_MENU_STOP = 3,
        FB_MENU_MODEL_BASE = 100,
    };
    tui_menu_t menu;
    tui_menu_init(&menu, title, subtitle);
    menu.accent = TUI_YELLOW;
    menu.max_visible = 12;

    tui_menu_item_t *actions = tui_menu_add_group(&menu, "Fallback choices");
    if (provider_name && strcmp(provider_name, "sakana") == 0 && provider_sakana_has_payg_key()) {
        tui_menu_item_t *payg = tui_menu_add_child(actions, "Use Fugu PAYG key", FB_MENU_PAYG);
        tui_menu_set_badge(payg, TUI_MENU_BADGE_WARN, "metered");
        tui_menu_set_hint(payg, "Retry the same model with FUGU_PAYG_API_KEY.");
    }

    if (session) {
        for (int fi = 0; fi < session->fallback_count && fi < 4; fi++) {
            const char *model = session->fallback_models[fi];
            if (!model || !model[0] || strcmp(model, session->model) == 0)
                continue;
            const char *fb_provider = provider_route_for_model(model, api_key, NULL);
            if (!fb_provider || !fb_provider[0])
                continue;
            provider_slot_t *slot = provider_pool_slot(fb_provider);
            time_t exhausted = provider_pool_subscription_exhausted_until(fb_provider);
            char label[128];
            snprintf(label, sizeof(label), "Switch to %s", model);
            tui_menu_item_t *it = tui_menu_add_child(actions, label, FB_MENU_MODEL_BASE + fi);
            char detail[128];
            snprintf(detail, sizeof(detail), "via %s", fb_provider);
            tui_menu_set_detail(it, detail);
            if (slot && slot->is_subscription) {
                tui_menu_set_badge(it, exhausted ? TUI_MENU_BADGE_DISABLED : TUI_MENU_BADGE_OK,
                                   "subscription");
            } else {
                tui_menu_set_badge(it, TUI_MENU_BADGE_WARN, "metered");
            }
            if (exhausted) {
                char when[64];
                format_reset_time(exhausted, when, sizeof(when));
                char hint[192];
                snprintf(hint, sizeof(hint), "Unavailable until %s.", when);
                tui_menu_set_hint(it, hint);
                tui_menu_set_disabled(it, true);
            }
        }
    }

    tui_menu_item_t *chain = tui_menu_add_child(actions, "Run fallback chain", FB_MENU_CHAIN);
    tui_menu_set_hint(chain, "Try the configured models in order, skipping exhausted providers.");
    tui_menu_item_t *stop = tui_menu_add_child(actions, "Stop and wait for reset", FB_MENU_STOP);
    tui_menu_set_badge(stop, TUI_MENU_BADGE_DISABLED, "wait");

    int id = tui_menu_run(&menu, NULL);
    fallback_decision_t decision = FALLBACK_DECISION_STOP;
    if (id == FB_MENU_PAYG) {
        decision = FALLBACK_DECISION_PAYG;
    } else if (id == FB_MENU_CHAIN) {
        decision = FALLBACK_DECISION_CHAIN;
    } else if (id >= FB_MENU_MODEL_BASE && session) {
        int fi = id - FB_MENU_MODEL_BASE;
        if (fi >= 0 && fi < session->fallback_count && chosen_model && chosen_model_len > 0) {
            snprintf(chosen_model, chosen_model_len, "%s", session->fallback_models[fi]);
            decision = FALLBACK_DECISION_MODEL;
        }
    }
    tui_menu_free(&menu);
    return decision;
}

static bool ensure_provider_with_override(session_state_t *session, const char *api_key,
                                          const char *provider_override) {
    const char *pname = provider_route_for_model(session->model, api_key, provider_override);
    if (!pname || !pname[0])
        return false;
    if (g_provider && strcmp(g_provider->name, pname) == 0) {
        tools_set_runtime_provider(g_provider->name);
        return provider_pool_healthy(pname);
    }
    /* Acquire from the durable pool: the previous provider stays warm (its
     * transport is kept alive) instead of being torn down, and switching back
     * is instant. The pool owns every instance — never provider_free() here. */
    provider_t *pooled = provider_pool_acquire(pname);
    if (pooled) {
        g_provider = pooled;
        tools_set_runtime_provider(g_provider->name);
        return true;
    }
    /* If the pool can't serve this name (only when full — unreachable in
     * practice), keep the current provider rather than risk an unpooled
     * instance escaping the pool's ownership. */
    return false;
}

static bool ensure_provider(session_state_t *session, const char *api_key) {
    return ensure_provider_with_override(session, api_key, g_provider_override_name);
}

static void refresh_default_fallbacks_for_model(session_state_t *session) {
    if (!session)
        return;
    memset(session->fallback_models, 0, sizeof(session->fallback_models));
    session->fallback_count = 0;
    if (env_truthy(getenv("DSCO_DISABLE_DEFAULT_FALLBACKS")))
        return;
    if (provider_continuity_enabled()) {
        session->fallback_count = provider_continuity_models(
            provider_route_for_model(session->model, NULL, g_provider_override_name),
            session->fallback_models, 4);
        return;
    }
    session->fallback_count = provider_build_default_fallback_models(
        session->model, session->fallback_models,
        (int)(sizeof(session->fallback_models) / sizeof(session->fallback_models[0])));
}

static void apply_interactive_model_switch(session_state_t *session, const char *api_key,
                                           bool fallback_user_configured) {
    if (!session)
        return;
    const char *auto_provider = provider_route_for_model(session->model, api_key, NULL);
    if (g_provider_override_name && auto_provider && auto_provider[0] &&
        strcmp(g_provider_override_name, auto_provider) != 0) {
        g_provider_override_name = NULL;
    }
    if (!fallback_user_configured)
        refresh_default_fallbacks_for_model(session);
    ensure_provider(session, api_key);
    tui_set_title_fmt("dsco · %s", session->model);
}

/* Resolve the API key for the current provider, falling back to the session
 * key (typically the Anthropic key) if the provider has no key of its own. */
static const char *resolve_provider_key(const char *session_key) {
    if (!g_provider)
        return session_key;
    const char *k = provider_resolve_request_api_key(g_provider->name, session_key);
    return (k && k[0]) ? k : session_key;
}

/* ── Image drag-and-drop support ─────────────────────────────────────── */

/* Max image size before downscaling (5MB raw, ~20MP) */
/* ── Image limits (from Anthropic Vision docs, 2026) ─────────────────────
 * Direct API:       100 images/request (200k-ctx models), 600 for others
 *                   10 MB per image (base64), 8000x8000 px max
 *                   >20 images → stricter per-image dimension limit applies
 * Bedrock/Vertex:   20 images/request, 5 MB per image
 * claude.ai:        20 images/message, 10 MB per image
 * dsco cap (safety margin): 100 images/request, 5 MB raw, 2000px max dim
 * (2000px keeps us safely under the >20-image stricter dimension limit)   */
#define IMG_MAX_FILE_SIZE                                                                          \
    (5 * 1024 * 1024)          /* 5 MB — matches Bedrock/Vertex; safe for direct API (10 MB) */
#define IMG_MAX_DIMENSION 2000 /* safe for all platforms incl. >20-image requests */
#define IMG_MAX_B64_SIZE (10 * 1024 * 1024) /* 10 MB base64 — direct API limit */
#define IMG_MAX_PER_MSG 8                   /* conservative default; API supports 100 */

static const char *img_media_type_for_ext(const char *ext) {
    if (strcasecmp(ext, ".png") == 0)
        return "image/png";
    if (strcasecmp(ext, ".jpg") == 0)
        return "image/jpeg";
    if (strcasecmp(ext, ".jpeg") == 0)
        return "image/jpeg";
    if (strcasecmp(ext, ".gif") == 0)
        return "image/gif";
    if (strcasecmp(ext, ".webp") == 0)
        return "image/webp";
    if (strcasecmp(ext, ".bmp") == 0)
        return "image/bmp";
    if (strcasecmp(ext, ".tif") == 0)
        return "image/tiff";
    if (strcasecmp(ext, ".tiff") == 0)
        return "image/tiff";
    if (strcasecmp(ext, ".heic") == 0)
        return "image/heic";
    if (strcasecmp(ext, ".heif") == 0)
        return "image/heif";
    if (strcasecmp(ext, ".avif") == 0)
        return "image/avif";
    return NULL;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void url_decode_inplace(char *s) {
    char *r = s;
    char *w = s;
    while (*r) {
        if (r[0] == '%' && r[1] && r[2]) {
            int hi = hex_val(r[1]);
            int lo = hex_val(r[2]);
            if (hi >= 0 && lo >= 0) {
                *w++ = (char)((hi << 4) | lo);
                r += 3;
                continue;
            }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

static bool shell_quote_single(const char *src, char *dst, size_t dst_sz) {
    if (!src || !dst || dst_sz < 3)
        return false;
    size_t d = 0;
    dst[d++] = '\'';
    for (const char *p = src; *p; p++) {
        if (*p == '\'') {
            if (d + 4 >= dst_sz)
                return false;
            dst[d++] = '\'';
            dst[d++] = '\\';
            dst[d++] = '\'';
            dst[d++] = '\'';
        } else {
            if (d + 1 >= dst_sz)
                return false;
            dst[d++] = *p;
        }
    }
    if (d + 2 > dst_sz)
        return false;
    dst[d++] = '\'';
    dst[d] = '\0';
    return true;
}

static const char *extract_image_path(const char *token, char *out_path, size_t out_sz) {
    if (!token || !*token)
        return NULL;

    size_t tlen = strlen(token);
    const char *start = token;
    if ((token[0] == '\'' || token[0] == '"') && tlen > 2 && token[tlen - 1] == token[0]) {
        start = token + 1;
        tlen -= 2;
    }
    if (tlen > 2 && token[0] == '<' && token[tlen - 1] == '>') {
        start = token + 1;
        tlen -= 2;
    }

    if (tlen >= out_sz)
        tlen = out_sz - 1;
    memcpy(out_path, start, tlen);
    out_path[tlen] = '\0';
    while (tlen > 0 && (out_path[tlen - 1] == ' ' || out_path[tlen - 1] == '\t'))
        out_path[--tlen] = '\0';

    {
        char *r = out_path, *w = out_path;
        while (*r) {
            if (*r == '\\' && *(r + 1) == ' ') {
                *w++ = ' ';
                r += 2;
            } else {
                *w++ = *r++;
            }
        }
        *w = '\0';
        tlen = (size_t)(w - out_path);
    }

    if (strncasecmp(out_path, "file://", 7) == 0) {
        char *uri = out_path + 7;
        if (strncasecmp(uri, "localhost/", 10) == 0)
            uri += 9;
        if (*uri) {
            memmove(out_path, uri, strlen(uri) + 1);
            url_decode_inplace(out_path);
            tlen = strlen(out_path);
        }
    }

    if (out_path[0] == '~' && (out_path[1] == '/' || out_path[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home) {
            char tmp[4096];
            snprintf(tmp, sizeof(tmp), "%s%s", home, out_path + 1);
            snprintf(out_path, out_sz, "%s", tmp);
        }
    }

    const char *dot = strrchr(out_path, '.');
    if (!dot)
        return NULL;
    return img_media_type_for_ext(dot);
}

static char *load_and_encode_image(const char *path, const char *media_type, tui_spinner_t *spinner,
                                   const char **effective_media_type_out) {
    struct stat st;
    if (effective_media_type_out)
        *effective_media_type_out = media_type;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return NULL;
    if (st.st_size > IMG_MAX_FILE_SIZE)
        return NULL;

    const char *read_path = path;
    char downscaled[512] = "";

    if (st.st_size > 1024 * 1024 && strcmp(media_type, "image/gif") != 0) {
        if (spinner) {
            spinner->label = "downsizing image...";
            tui_spinner_tick(spinner);
        }
        snprintf(downscaled, sizeof(downscaled), "/tmp/dsco_drag_%d.jpg", getpid());

        /* Portable in-process path: decode → resize → JPEG via stb. */
        bool ok = dsco_image_downscale_jpeg(path, IMG_MAX_DIMENSION, downscaled);
#ifdef __APPLE__
        if (!ok) {
            /* stb can't decode HEIC/WEBP/AVIF/TIFF — fall back to macOS sips. */
            char q_path[8192];
            char q_out[1024];
            if (shell_quote_single(path, q_path, sizeof(q_path)) &&
                shell_quote_single(downscaled, q_out, sizeof(q_out))) {
                char cmd[12288];
                snprintf(cmd, sizeof(cmd),
                         "sips --resampleHeightWidthMax %d %s --setProperty format jpeg --out %s "
                         "2>/dev/null",
                         IMG_MAX_DIMENSION, q_path, q_out);
                ok = (system(cmd) == 0);
            }
        }
#endif
        if (ok && stat(downscaled, &st) == 0) {
            read_path = downscaled;
            media_type = "image/jpeg";
            /* The bytes we return are now JPEG; propagate the corrected media
             * type so the caller does not mislabel downscaled images. */
            if (effective_media_type_out)
                *effective_media_type_out = "image/jpeg";
        } else {
            downscaled[0] = '\0';
        }
    }

    if (spinner) {
        spinner->label = "encoding image...";
        tui_spinner_tick(spinner);
    }

    FILE *f = fopen(read_path, "rb");
    if (!f) {
        if (downscaled[0])
            unlink(downscaled);
        return NULL;
    }

    size_t file_sz = (size_t)st.st_size;
    uint8_t *raw = safe_malloc(file_sz);
    size_t nread = fread(raw, 1, file_sz, f);
    fclose(f);

    if (downscaled[0])
        unlink(downscaled);

    size_t b64_sz = ((nread + 2) / 3) * 4 + 1;
    if (b64_sz > (size_t)IMG_MAX_B64_SIZE) {
        free(raw);
        return NULL;
    }
    char *b64 = safe_malloc(b64_sz);
    size_t olen = base64_encode(raw, nread, b64, b64_sz);
    b64[olen] = '\0';
    free(raw);

    return b64;
}

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool overflow;
} remote_image_buf_t;

static size_t remote_image_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
    remote_image_buf_t *buf = (remote_image_buf_t *)userdata;
    size_t total = size * nmemb;
    if (!buf || total == 0)
        return 0;

    if (buf->len + total > IMG_MAX_FILE_SIZE) {
        buf->overflow = true;
        return 0;
    }

    size_t need = buf->len + total + 1;
    if (need > buf->cap) {
        size_t newcap = buf->cap ? buf->cap * 2 : 8192;
        while (newcap < need)
            newcap *= 2;
        buf->data = safe_realloc(buf->data, newcap);
        buf->cap = newcap;
    }

    memcpy(buf->data + buf->len, ptr, total);
    buf->len += total;
    buf->data[buf->len] = '\0';
    return total;
}

static const char *img_media_type_for_magic(const uint8_t *data, size_t len) {
    if (!data || len < 3)
        return NULL;

    if (len >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G' &&
        data[4] == 0x0d && data[5] == 0x0a && data[6] == 0x1a && data[7] == 0x0a) {
        return "image/png";
    }
    if (len >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff) {
        return "image/jpeg";
    }
    if (len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }

    return NULL;
}

static const char *img_media_type_for_url(const char *url, char *ext_buf, size_t ext_buf_sz) {
    if (!url || !url[0] || !ext_buf || ext_buf_sz < 8)
        return NULL;

    const char *end = strpbrk(url, "?#");
    size_t path_len = end ? (size_t)(end - url) : strlen(url);
    const char *dot = NULL;
    for (size_t i = 0; i < path_len; i++) {
        if (url[i] == '.')
            dot = url + i;
    }
    if (!dot)
        return NULL;

    size_t ext_len = path_len - (size_t)(dot - url);
    if (ext_len == 0 || ext_len >= ext_buf_sz)
        return NULL;
    memcpy(ext_buf, dot, ext_len);
    ext_buf[ext_len] = '\0';
    return img_media_type_for_ext(ext_buf);
}

static char *download_and_encode_image_url(const char *url, const char **media_type_out,
                                           tui_spinner_t *spinner, char *err, size_t err_sz) {
    if (media_type_out)
        *media_type_out = NULL;
    if (err && err_sz > 0)
        err[0] = '\0';
    if (!url || !url[0])
        return NULL;

    CURL *curl = curl_easy_init();
    dsco_http_pool_apply(curl);
    if (!curl) {
        if (err && err_sz > 0)
            snprintf(err, err_sz, "failed to initialize curl");
        return NULL;
    }

    remote_image_buf_t buf;
    memset(&buf, 0, sizeof(buf));

    if (spinner) {
        spinner->label = "downloading image URL...";
        tui_spinner_tick(spinner);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_image_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "dsco/" DSCO_VERSION);

    CURLcode res = curl_easy_perform(curl);
    long http_status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        if (err && err_sz > 0) {
            if (buf.overflow)
                snprintf(err, err_sz, "remote image exceeds %d MB",
                         IMG_MAX_FILE_SIZE / (1024 * 1024));
            else
                snprintf(err, err_sz, "image download failed");
        }
        free(buf.data);
        return NULL;
    }

    if (http_status < 200 || http_status >= 300) {
        if (err && err_sz > 0)
            snprintf(err, err_sz, "image URL returned HTTP %ld", http_status);
        free(buf.data);
        return NULL;
    }

    const char *media_type = img_media_type_for_magic(buf.data, buf.len);
    if (!media_type) {
        if (err && err_sz > 0) {
            snprintf(err, err_sz, "image URL did not return a valid PNG, JPEG, or WebP file");
        }
        free(buf.data);
        return NULL;
    }

    if (spinner) {
        spinner->label = "encoding image...";
        tui_spinner_tick(spinner);
    }

    size_t b64_sz = ((buf.len + 2) / 3) * 4 + 1;
    if (b64_sz > (size_t)IMG_MAX_B64_SIZE) {
        if (err && err_sz > 0)
            snprintf(err, err_sz, "encoded image exceeds size limit");
        free(buf.data);
        return NULL;
    }

    char *b64 = safe_malloc(b64_sz);
    size_t olen = base64_encode(buf.data, buf.len, b64, b64_sz);
    b64[olen] = '\0';
    free(buf.data);

    if (media_type_out)
        *media_type_out = media_type;
    return b64;
}

static void format_mode_string(mode_t mode, char out[11]) {
    out[0] = S_ISDIR(mode)    ? 'd'
             : S_ISLNK(mode)  ? 'l'
             : S_ISCHR(mode)  ? 'c'
             : S_ISBLK(mode)  ? 'b'
             : S_ISFIFO(mode) ? 'p'
             : S_ISSOCK(mode) ? 's'
                              : '-';
    out[1] = (mode & S_IRUSR) ? 'r' : '-';
    out[2] = (mode & S_IWUSR) ? 'w' : '-';
    out[3] = (mode & S_IXUSR) ? 'x' : '-';
    out[4] = (mode & S_IRGRP) ? 'r' : '-';
    out[5] = (mode & S_IWGRP) ? 'w' : '-';
    out[6] = (mode & S_IXGRP) ? 'x' : '-';
    out[7] = (mode & S_IROTH) ? 'r' : '-';
    out[8] = (mode & S_IWOTH) ? 'w' : '-';
    out[9] = (mode & S_IXOTH) ? 'x' : '-';
    out[10] = '\0';
}

static int dirlist_filter(const struct dirent *ent) {
    if (!ent)
        return 0;
    return strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0;
}

static bool expand_home_path(const char *input, char *out, size_t out_sz) {
    if (!input || !out || out_sz == 0)
        return false;
    if (input[0] == '~' && (input[1] == '/' || input[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            int n = snprintf(out, out_sz, "%s%s", home, input + 1);
            return n >= 0 && (size_t)n < out_sz;
        }
    }
    int n = snprintf(out, out_sz, "%s", input);
    return n >= 0 && (size_t)n < out_sz;
}

static bool append_directory_listing(jbuf_t *out, const char *dir_path) {
    if (!out || !dir_path || !dir_path[0])
        return false;

    struct dirent **ents = NULL;
    int n = scandir(dir_path, &ents, dirlist_filter, alphasort);
    if (n < 0)
        return false;

    jbuf_appendf(out, "[directory: %s]\n", dir_path);
    if (n == 0) {
        jbuf_append(out, "(empty)\n");
        free(ents);
        return true;
    }

    const int max_entries = 200;
    int emitted = 0;
    for (int i = 0; i < n; i++) {
        if (emitted >= max_entries) {
            jbuf_appendf(out, "[truncated after %d entries]\n", emitted);
            break;
        }

        struct dirent *ent = ents[i];
        size_t need = strlen(dir_path) + strlen(ent->d_name) + 2;
        char *full_path = safe_malloc(need);
        snprintf(full_path, need, "%s/%s", dir_path, ent->d_name);

        struct stat st;
        if (lstat(full_path, &st) != 0) {
            free(full_path);
            continue;
        }

        char mode_buf[11];
        format_mode_string(st.st_mode, mode_buf);

        char time_buf[32] = "";
        struct tm tm_buf;
        if (localtime_r(&st.st_mtime, &tm_buf)) {
            strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M", &tm_buf);
        }

        jbuf_appendf(out, "%s %3lu %8lld %s %s", mode_buf, (unsigned long)st.st_nlink,
                     (long long)st.st_size, time_buf[0] ? time_buf : "----", ent->d_name);

        if (S_ISLNK(st.st_mode)) {
            char link_target[1024];
            ssize_t link_len = readlink(full_path, link_target, sizeof(link_target) - 1);
            if (link_len >= 0) {
                link_target[link_len] = '\0';
                dsco_strip_terminal_controls_inplace(link_target);
                jbuf_appendf(out, " -> %s", link_target);
            }
        }

        jbuf_append(out, "\n");
        emitted++;
        free(full_path);

        if (out->len > (size_t)(MAX_INPUT_LINE - 4096)) {
            jbuf_appendf(out, "[truncated after %d entries]\n", emitted);
            break;
        }
    }

    for (int i = 0; i < n; i++) {
        free(ents[i]);
    }
    free(ents);
    return true;
}

static int process_dragged_images(char *input_buf, conversation_t *conv) {
    bool has_img_ext = false;
    const char *exts[] = {".png",  ".jpg",  ".jpeg", ".gif",  ".webp", ".bmp",  ".tif", ".tiff",
                          ".heic", ".heif", ".avif", ".PNG",  ".JPG",  ".JPEG", ".GIF", ".WEBP",
                          ".BMP",  ".TIF",  ".TIFF", ".HEIC", ".HEIF", ".AVIF"};
    for (int i = 0; i < 22; i++) {
        if (strstr(input_buf, exts[i])) {
            has_img_ext = true;
            break;
        }
    }
    if (!has_img_ext && !strstr(input_buf, "file://"))
        return 0;

    char clean_path[4096];
    int img_count = 0;

    char *images_b64[IMG_MAX_PER_MSG] = {0};
    const char *images_mt[IMG_MAX_PER_MSG] = {0};
    char remaining_text[MAX_INPUT_LINE];
    remaining_text[0] = '\0';
    int rem_pos = 0;

    char *buf = safe_strdup(input_buf);
    char *p = buf;

    while (*p && img_count < IMG_MAX_PER_MSG) {
        char *ext_pos = NULL;
        const char *matched_ext = NULL;
        for (int i = 0; i < 22; i++) {
            char *found = strstr(p, exts[i]);
            if (found && (!ext_pos || found < ext_pos)) {
                ext_pos = found;
                matched_ext = exts[i];
            }
        }

        if (!ext_pos) {
            size_t left = strlen(p);
            if (left > 0 && rem_pos + (int)left < MAX_INPUT_LINE - 1) {
                memcpy(remaining_text + rem_pos, p, left);
                rem_pos += (int)left;
            }
            break;
        }

        char *path_end = ext_pos + strlen(matched_ext);

        char *path_start = ext_pos;
        bool in_quotes = false;
        while (path_start > p) {
            char prev = *(path_start - 1);
            if (prev == '\'' || prev == '"') {
                if (path_start - 1 == p || *(path_start - 2) == ' ') {
                    path_start--;
                    in_quotes = true;
                    if (*path_end == prev)
                        path_end++;
                    break;
                }
            }
            if (prev == ' ' && !in_quotes) {
                if (path_start >= p + 2 && *(path_start - 2) == '\\') {
                    path_start -= 2;
                    continue;
                }
                break;
            }
            path_start--;
        }

        size_t prefix_len = (size_t)(path_start - p);
        if (prefix_len > 0 && rem_pos + (int)prefix_len < MAX_INPUT_LINE - 1) {
            memcpy(remaining_text + rem_pos, p, prefix_len);
            rem_pos += (int)prefix_len;
        }

        size_t plen = (size_t)(path_end - path_start);
        char token[4096];
        if (plen < sizeof(token)) {
            memcpy(token, path_start, plen);
            token[plen] = '\0';

            const char *mt = extract_image_path(token, clean_path, sizeof(clean_path));
            /* Race: a macOS screenshot (Cmd+Shift+4 -> drag, or an app that
             * writes to /var/folders/.../TemporaryItems/ before handing back
             * a path) can be pasted into the composer before screencaptureui
             * finishes flushing the file, or briefly before cleanupd removes
             * a stale temp copy. A single access() check turned that race
             * into a silent, permanent failure — the dead path was left in
             * the message and the model tried (and failed) to read it. Retry
             * with short backoff before giving up. */
            bool img_path_ready = false;
            if (mt) {
                for (int attempt = 0; attempt < 8; attempt++) {
                    if (access(clean_path, R_OK) == 0) {
                        img_path_ready = true;
                        break;
                    }
                    struct timespec wait_ts = {0, 40L * 1000000L}; /* 40ms */
                    nanosleep(&wait_ts, NULL);
                }
            }
            if (mt && img_path_ready) {
                tui_spinner_t spin;
                tui_spinner_init(&spin, SPINNER_DOTS, "dragging image...", TUI_CYAN);
                tui_spinner_tick(&spin);

                const char *eff_mt = mt;
                char *b64 = load_and_encode_image(clean_path, mt, &spin, &eff_mt);
                if (b64) {
                    images_b64[img_count] = b64;
                    images_mt[img_count] = eff_mt;
                    img_count++;

                    const char *fname = strrchr(clean_path, '/');
                    fname = fname ? fname + 1 : clean_path;
                    char done_msg[256];
                    snprintf(done_msg, sizeof(done_msg), "image loaded: %s", fname);
                    tui_spinner_done(&spin, done_msg);
                } else {
                    tui_spinner_done(&spin, "failed to load image");
                    if (rem_pos + (int)plen < MAX_INPUT_LINE - 1) {
                        memcpy(remaining_text + rem_pos, path_start, plen);
                        rem_pos += (int)plen;
                    }
                }
            } else {
                if (rem_pos + (int)plen < MAX_INPUT_LINE - 1) {
                    memcpy(remaining_text + rem_pos, path_start, plen);
                    rem_pos += (int)plen;
                }
            }
        }

        p = path_end;
    }

    remaining_text[rem_pos] = '\0';
    free(buf);

    if (img_count == 0)
        return 0;

    char *text = remaining_text;
    while (*text == ' ')
        text++;
    size_t tlen = strlen(text);
    while (tlen > 0 && text[tlen - 1] == ' ')
        text[--tlen] = '\0';

    if (img_count == 1) {
        conv_add_user_image_base64(conv, images_mt[0], images_b64[0],
                                   tlen > 0 ? text : "Describe this image.");
    } else {
        if (tlen > 0) {
            conv_add_user_text(conv, text);
        }
        for (int i = 0; i < img_count; i++) {
            char prompt[128];
            snprintf(prompt, sizeof(prompt), "Image %d of %d", i + 1, img_count);
            conv_add_user_image_base64(conv, images_mt[i], images_b64[i],
                                       i == 0 && tlen == 0 ? "Describe these images." : prompt);
        }
    }

    for (int i = 0; i < img_count; i++)
        free(images_b64[i]);

    if (tlen > 0) {
        snprintf(input_buf, MAX_INPUT_LINE, "%s", text);
    } else {
        snprintf(input_buf, MAX_INPUT_LINE, "[%d image(s)]", img_count);
    }

    return img_count;
}

static void terminal_input_echo_suspend(void);
static void terminal_input_echo_restore(void);
static void terminal_force_restore(void);

static void sigint_handler(int sig) {
    (void)sig;
    int composer_interrupt = tui_composer_signal_interrupt();
    if (composer_interrupt) {
        if (composer_interrupt > 1) {
            terminal_force_restore();
            (void)write(STDERR_FILENO, "\n", 1);
            _exit(130);
        }
        return;
    }
    /* First Ctrl+C: pause current streaming turn (ESC_PAUSED state).
       Second Ctrl+C: hard exit (already interrupted/stuck). */
    if (g_interrupted) {
        terminal_force_restore();
        (void)write(STDERR_FILENO, "\n", 1);
        _exit(130);
    }
    agent_request_pause();
}

static void sigtstp_handler(int sig) {
    (void)sig;
    /* Reset terminal state before suspend so the parent shell isn't corrupted */
    terminal_force_restore();
    /* Re-raise default SIGTSTP to actually suspend */
    signal(SIGTSTP, SIG_DFL);
    raise(SIGTSTP);
}

/* ── Terminal cleanup atexit handler ───────────────────────────────────── */
static void terminal_reset_atexit(void) {
    /* Safety net: always restore terminal to sane state on exit. Catches every
       exit() path — readline EOF, /quit, composer death mid-raw-mode — by
       forcing the captured cooked termios back (TCSAFLUSH drains any stray
       escape reply) plus the mode resets. */
    terminal_force_restore();
}

/* ── SIGWINCH handler (terminal resize) ────────────────────────────────── */
static tui_status_bar_t *g_winch_sb = NULL; /* set in agent_run */
/* Shared by stream FSM, tool dispatch, and the turn loop so autonomy remains a
 * persistent visible state rather than a sporadic transcript message. */
static int g_autonomy_step = 0;
static const char *g_autonomy_detail = NULL;
static volatile sig_atomic_t g_winch_pending = 0;

static void autonomy_visible(const char *phase, int queue_depth) {
    if (g_autonomy_sb)
        tui_status_bar_set_autonomy(g_autonomy_sb, true, phase, g_autonomy_detail,
                                    g_autonomy_step, queue_depth);
}

static void autonomy_hidden(void) {
    if (g_autonomy_sb)
        tui_status_bar_set_autonomy(g_autonomy_sb, false, "idle", NULL, 0, 0);
}

static void sigwinch_handler(int sig) {
    (void)sig;
    /* Only set flag — actual resize handling happens in main loop
       (fprintf/mutex are not async-signal-safe) */
    g_winch_pending = 1;
    tui_composer_signal_resize();
}

/* Called from main loop to handle deferred SIGWINCH resize */
static void handle_pending_winch(void) {
    if (!g_winch_pending)
        return;
    g_winch_pending = 0;
    /* A resize can accompany a font-size / display-DPI change, which alters the
     * device pixels-per-cell the banner canvas is sized against. Drop the
     * cached cell metrics so the next banner render re-queries the terminal. */
    kitty_banner_invalidate_geometry();
    /* The Kitty framebuffer is independent of the legacy status pane. Refresh
     * it even before the first composer paint (or when that pane is disabled),
     * otherwise an early OS-window resize leaves a stale image floating in a
     * larger black terminal. */
    if (pixel_tui_session_active()) {
        tui_term_lock();
        pixel_tui_session_refresh(stderr);
        tui_term_unlock();
    }
    /* Ephemeral panel: nothing pinned. The next composer_read repaints
     * the panel at the new dimensions. Just clear the bottom row band
     * to prevent stale chrome from a smaller previous size. */
    if (!g_winch_sb || !g_winch_sb->visible)
        return;

    int rows = tui_term_height();
    int panel = g_winch_sb->panel_rows > 0 ? g_winch_sb->panel_rows : TUI_COMPOSER_PANEL_ROWS;
    tui_term_lock();
    for (int i = 0; i < panel; i++) {
        fprintf(stderr, "\033[%d;1H\033[2K", rows - i);
    }
    fflush(stderr);
    tui_term_unlock();
}

/* ── Auto-save ─────────────────────────────────────────────────────────── */

static void autosave_checkpoint(conversation_t *conv, session_state_t *session, bool allow_empty) {
    if (!allow_empty && conv->count == 0)
        return;
    char dir_path[512], save_path[560], temporary[600];
    const char *home = getenv("HOME");
    if (!home)
        return;
    if (snprintf(dir_path, sizeof(dir_path), "%s/.dsco/sessions", home) >= (int)sizeof(dir_path))
        return;
    if (mkdir(dir_path, 0700) != 0 && errno != EEXIST) {
        tui_warning("session checkpoint unavailable; could not create sessions directory");
        return;
    }
    snprintf(save_path, sizeof(save_path), "%s/_autosave.json", dir_path);
    snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", save_path);
    int fd = mkstemp(temporary);
    if (fd < 0) {
        tui_warning("session checkpoint unavailable; previous checkpoint retained");
        return;
    }
    bool saved = conv_save_ex(conv, session, temporary) && fsync(fd) == 0;
    if (close(fd) != 0) saved = false;
    if (saved) saved = rename(temporary, save_path) == 0;
    if (!saved) {
        unlink(temporary); /* only the just-created private temporary file */
        tui_warning("session checkpoint failed; previous checkpoint retained");
    }
}

static void autosave(conversation_t *conv, session_state_t *session) {
    autosave_checkpoint(conv, session, false);
}

/* B1: per-turn transcript checkpointing. One JSONL line per completed turn,
 * fsync'd, appended to ~/.dsco/sessions/transcript-<pid>.jsonl. A symlink
 * ~/.dsco/sessions/transcript-last.jsonl always points at the live session so
 * `resume --last` (B2) can find it without scanning. Successful appends are
 * synced; a failed append can leave a partial final line and disables logging. */
static void transcript_checkpoint(const session_state_t *session, int turn,
                                  const usage_t *u, double turn_cost,
                                  const char *stop_reason) {
    static int s_fd = -1;
    static bool s_tried = false;
    if (s_fd < 0 && !s_tried) {
        s_tried = true;
        const char *home = getenv("HOME");
        if (!home)
            return;
        char dir[512], path[600], link_path[600];
        snprintf(dir, sizeof(dir), "%s/.dsco/sessions", home);
        mkdir(dir, 0755);
        snprintf(path, sizeof(path), "%s/transcript-%d.jsonl", dir, (int)getpid());
        s_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (s_fd >= 0) {
            snprintf(link_path, sizeof(link_path), "%s/transcript-last.jsonl", dir);
            unlink(link_path);
            symlink(path, link_path);
        }
    }
    if (s_fd < 0)
        return;
    const turn_record_t record = {
        .timestamp = (int)time(NULL), .turn = turn,
        .model = session && session->model[0] ? session->model : "",
        .usage = u, .cost = turn_cost, .stop_reason = stop_reason,
    };
    if (!turn_record_append(s_fd, &record)) {
        int error = errno;
        close(s_fd);
        s_fd = -1; /* A partial record must not be followed by another append. */
        char warning[256];
        snprintf(warning, sizeof(warning),
                 "transcript checkpoint failed: %s; transcript disabled for this process",
                 strerror(error));
        tui_warning(warning);
    }
}

static bool startup_command_write(const char *cmd) {
    const char *home = getenv("HOME");
    if (!home || !cmd || !cmd[0])
        return false;

    char dir_path[512], startup_path[560];
    snprintf(dir_path, sizeof(dir_path), "%s/.dsco/sessions", home);
    mkdir(dir_path, 0755);
    snprintf(startup_path, sizeof(startup_path), "%s/_startup_cmd", dir_path);

    /* 0600: the startup-command file is consumed by the next REPL turn and has
     * no reason to be group/world readable. */
    int sfd = open(startup_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *sf = sfd >= 0 ? fdopen(sfd, "w") : NULL;
    if (!sf) {
        if (sfd >= 0)
            close(sfd);
        return false;
    }
    fputs(cmd, sf);
    fclose(sf);
    return true;
}

static bool startup_command_consume(char *out, size_t out_len) {
    if (!out || out_len == 0)
        return false;
    out[0] = '\0';

    const char *home = getenv("HOME");
    if (!home)
        return false;

    char startup_path[560];
    snprintf(startup_path, sizeof(startup_path), "%s/.dsco/sessions/_startup_cmd", home);
    FILE *sf = fopen(startup_path, "r");
    if (!sf)
        return false;

    bool ok = false;
    if (fgets(out, (int)out_len, sf)) {
        size_t sl = strlen(out);
        while (sl > 0 && (out[sl - 1] == '\n' || out[sl - 1] == '\r'))
            out[--sl] = '\0';
        ok = out[0] != '\0';
    }
    fclose(sf);
    remove(startup_path);
    return ok;
}

static bool current_executable_path(char *out, size_t out_len) {
    if (!out || out_len == 0)
        return false;
    out[0] = '\0';
#if defined(__APPLE__)
    uint32_t sz = (uint32_t)out_len;
    return _NSGetExecutablePath(out, &sz) == 0 && out[0] != '\0';
#else
    ssize_t n = readlink("/proc/self/exe", out, out_len - 1);
    if (n <= 0)
        return false;
    out[n] = '\0';
    return true;
#endif
}

static bool resolve_restart_binary(char *target, size_t target_len, bool *hotswap) {
    if (!target || target_len == 0)
        return false;
    target[0] = '\0';
    if (hotswap)
        *hotswap = false;

    const char *env_bin = getenv("DSCO_HOTSWAP_BIN");
    if (env_bin && env_bin[0] && access(env_bin, X_OK) == 0) {
        snprintf(target, target_len, "%s", env_bin);
        if (hotswap)
            *hotswap = true;
        return true;
    }

    char self[PATH_MAX] = {0};
    if (current_executable_path(self, sizeof(self))) {
        const char *sl = strrchr(self, '/');
        if (sl) {
            char staged[PATH_MAX];
            size_t dlen = (size_t)(sl - self);
            snprintf(staged, sizeof(staged), "%.*s/dsco-new", (int)dlen, self);
            if (access(staged, X_OK) == 0) {
                snprintf(target, target_len, "%s", staged);
                if (hotswap)
                    *hotswap = true;
                return true;
            }
        }
        snprintf(target, target_len, "%s", self);
        return true;
    }

    if (g_launch_argc > 0 && g_launch_argv && g_launch_argv[0] && g_launch_argv[0][0]) {
        snprintf(target, target_len, "%s", g_launch_argv[0]);
        return true;
    }

    snprintf(target, target_len, "dsco");
    return true;
}

static void materialize_hotswap_target(char *target, size_t target_len) {
    (void)target_len;
    if (!target || !target[0] || target_len == 0)
        return;

    char self[PATH_MAX] = {0};
    if (!current_executable_path(self, sizeof(self)))
        return;
    if (strcmp(target, self) == 0)
        return;
    /* Run staged binaries directly. Replacing the current executable from a
     * live session can invalidate sibling sessions' tamper checks. */
}

static bool fast_exec_restart(conversation_t *conv, session_state_t *session,
                              tui_status_bar_t *status_bar, char *target, size_t target_len,
                              bool hotswap) {
    if (!target || !target[0])
        return false;

    bool resume_saved = conv && conv->count > 0;
    if (resume_saved) {
        autosave(conv, session);
        startup_command_write("/load _autosave");
    }

#ifdef HAVE_READLINE
    {
        const char *home = getenv("HOME");
        if (home) {
            char hist_path[560];
            snprintf(hist_path, sizeof(hist_path), "%s/.dsco/history", home);
            write_history(hist_path);
        }
    }
#endif

    mcp_cancel();
    mcp_bg_init_join();
    mcp_shutdown(&g_mcp);

    /* An exec must inherit the real terminal, never the native compositor's
     * capture pipe. The replacement process will create its own Kitty session. */
    if (pixel_tui_session_active())
        pixel_tui_session_end(stderr);
    terminal_input_echo_restore();
    fprintf(stderr, "\033[?2004l");
    fflush(stderr);
    g_winch_sb = NULL;
    if (status_bar)
        tui_status_bar_disable(status_bar);
    tui_reset_title();

    if (hotswap)
        materialize_hotswap_target(target, target_len);

    int argc = g_launch_argc > 0 ? g_launch_argc : 1;
    char **exec_argv = safe_malloc((size_t)(argc + 1) * sizeof(*exec_argv));
    exec_argv[0] = target;
    for (int i = 1; i < argc; i++)
        exec_argv[i] = g_launch_argv[i];
    exec_argv[argc] = NULL;

    char old_hotswap[PATH_MAX] = {0};
    const char *old_env = getenv("DSCO_HOTSWAP_BIN");
    if (old_env && old_env[0])
        snprintf(old_hotswap, sizeof(old_hotswap), "%s", old_env);
    unsetenv("DSCO_HOTSWAP_BIN");

    execvp(target, exec_argv);

    int err = errno;
    if (old_hotswap[0])
        setenv("DSCO_HOTSWAP_BIN", old_hotswap, 1);
    free(exec_argv);
    errno = err;
    return false;
}

/* Global for signal-handler auto-save */
static conversation_t *g_autosave_conv = NULL;
static session_state_t *g_autosave_session = NULL;

static void exit_autosave_handler(void) {
    if (g_autosave_conv)
        autosave(g_autosave_conv, g_autosave_session);
}

static void sigterm_autosave(int sig) {
    terminal_force_restore();
    if (g_autosave_conv)
        autosave(g_autosave_conv, g_autosave_session);
    /* Kill MCP children before exiting so they don't orphan. */
    mcp_shutdown(&g_mcp);
    terminal_force_restore();
    (void)write(STDERR_FILENO, "\n", 1);
    (void)sig;
    _exit(0);
}

/* ── Saved-session navigator ───────────────────────────────────────────── */

#define DSCO_SESSION_LIST_MAX 256

typedef struct {
    char name[64];
    char path[1024];
    char model[128];
    char title[192];
    time_t mtime;
    long long size;
    int messages;
    int tool_uses;
    int est_tokens;
    bool active;
} saved_session_entry_t;

typedef struct {
    char name[64];
    char expansion[MAX_INPUT_LINE];
} command_alias_t;

static saved_session_entry_t *session_entries_alloc(void) {
    saved_session_entry_t *entries = safe_malloc((size_t)DSCO_SESSION_LIST_MAX * sizeof(*entries));
    memset(entries, 0, (size_t)DSCO_SESSION_LIST_MAX * sizeof(*entries));
    return entries;
}

static const char *session_current_name(const session_state_t *session) {
    return (session && session->slot_name[0]) ? session->slot_name : "default";
}

static void sessions_dir(char *out, size_t out_len) {
    const char *home = getenv("HOME");
    if (!home || !home[0])
        home = "/tmp";
    snprintf(out, out_len, "%s/.dsco/sessions", home);
}

static void sessions_ensure_dir(void) {
    const char *home = getenv("HOME");
    if (!home || !home[0])
        home = "/tmp";
    char base[512], dir[512];
    const mode_t dir_mode = 493; /* 0755 */
    snprintf(base, sizeof(base), "%s/.dsco", home);
    mkdir(base, dir_mode);
    sessions_dir(dir, sizeof(dir));
    mkdir(dir, dir_mode);
}

static void session_file_path(const char *name, char *out, size_t out_len) {
    char dir[512];
    sessions_ensure_dir();
    sessions_dir(dir, sizeof(dir));
    snprintf(out, out_len, "%s/%s.json", dir, name && name[0] ? name : "default");
}

static void session_sanitize_name(const char *input, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    out[0] = '\0';
    if (!input)
        input = "";

    size_t n = 0;
    bool last_dash = false;
    while (*input && n + 1 < out_len) {
        unsigned char ch = (unsigned char)*input++;
        if (isalnum(ch) || ch == '_' || ch == '-' || ch == '.') {
            out[n++] = (char)ch;
            last_dash = false;
        } else if (isspace(ch) || ch == '/') {
            if (!last_dash && n > 0 && n + 1 < out_len) {
                out[n++] = '-';
                last_dash = true;
            }
        }
    }
    while (n > 0 && (out[n - 1] == '-' || out[n - 1] == '.'))
        n--;
    out[n] = '\0';
    if (!out[0])
        snprintf(out, out_len, "session");
    if (out[0] == '.')
        out[0] = 's';
}

static void session_title_from_text(const char *text, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    out[0] = '\0';
    if (!text || !text[0])
        return;

    size_t n = 0;
    bool pending_space = false;
    for (const char *p = text; *p && n + 1 < out_len; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\033')
            break;
        if (isspace(ch)) {
            pending_space = n > 0;
            continue;
        }
        if (pending_space && n + 1 < out_len) {
            out[n++] = ' ';
            pending_space = false;
        }
        if (ch >= 0x20 && ch != 0x7f)
            out[n++] = (char)ch;
        if (n >= out_len - 1)
            break;
    }
    while (n > 0 && isspace((unsigned char)out[n - 1]))
        n--;
    out[n] = '\0';
}

static void session_format_age(time_t mtime, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    time_t now = time(NULL);
    long diff = (long)difftime(now, mtime);
    if (diff < 0)
        diff = 0;
    if (diff < 60)
        snprintf(out, out_len, "%lds", diff);
    else if (diff < 3600)
        snprintf(out, out_len, "%ldm", diff / 60);
    else if (diff < 86400)
        snprintf(out, out_len, "%ldh", diff / 3600);
    else if (diff < 86400L * 30)
        snprintf(out, out_len, "%ldd", diff / 86400);
    else
        snprintf(out, out_len, "%ldmo", diff / (86400L * 30));
}

static void session_entry_load_metadata(saved_session_entry_t *entry, const char *fallback_model) {
    if (!entry)
        return;
    entry->title[0] = '\0';
    entry->model[0] = '\0';

    conversation_t tmp_conv;
    session_state_t tmp_session;
    conv_init(&tmp_conv);
    session_state_init(&tmp_session, fallback_model && fallback_model[0] ? fallback_model : "opus");

    if (conv_load_ex(&tmp_conv, &tmp_session, entry->path)) {
        entry->messages = tmp_conv.count;
        snprintf(entry->model, sizeof(entry->model), "%s", tmp_session.model);
        for (int i = 0; i < tmp_conv.count; i++) {
            for (int j = 0; j < tmp_conv.msgs[i].content_count; j++) {
                msg_content_t *mc = &tmp_conv.msgs[i].content[j];
                if (mc->tool_name)
                    entry->tool_uses++;
                if (mc->text)
                    entry->est_tokens += tui_estimate_tokens(mc->text);
                if (!entry->title[0] && tmp_conv.msgs[i].role == ROLE_USER && mc->text) {
                    session_title_from_text(mc->text, entry->title, sizeof(entry->title));
                }
            }
        }
    }
    if (!entry->model[0])
        snprintf(entry->model, sizeof(entry->model), "%s",
                 fallback_model && fallback_model[0] ? fallback_model : "?");
    if (!entry->title[0])
        snprintf(entry->title, sizeof(entry->title), "(empty)");
    conv_free(&tmp_conv);
}

static int session_entry_cmp(const void *a, const void *b) {
    const saved_session_entry_t *ea = (const saved_session_entry_t *)a;
    const saved_session_entry_t *eb = (const saved_session_entry_t *)b;
    if (ea->mtime > eb->mtime)
        return -1;
    if (ea->mtime < eb->mtime)
        return 1;
    return strcmp(ea->name, eb->name);
}

static int session_load_entries(saved_session_entry_t *entries, int max_entries,
                                const session_state_t *session) {
    if (!entries || max_entries <= 0)
        return 0;
    char dir_path[512];
    sessions_dir(dir_path, sizeof(dir_path));
    DIR *d = opendir(dir_path);
    if (!d)
        return 0;

    const char *active = session_current_name(session);
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max_entries) {
        size_t nlen = strlen(ent->d_name);
        if (nlen <= 5 || strcmp(ent->d_name + nlen - 5, ".json") != 0)
            continue;

        saved_session_entry_t *e = &entries[count];
        memset(e, 0, sizeof(*e));
        snprintf(e->name, sizeof(e->name), "%.*s", (int)(nlen - 5), ent->d_name);
        snprintf(e->path, sizeof(e->path), "%s/%s", dir_path, ent->d_name);

        struct stat st;
        if (stat(e->path, &st) == 0) {
            e->mtime = st.st_mtime;
            e->size = (long long)st.st_size;
        }
        e->active = strcmp(e->name, active) == 0;
        session_entry_load_metadata(e, session ? session->model : NULL);
        count++;
    }
    closedir(d);
    qsort(entries, (size_t)count, sizeof(entries[0]), session_entry_cmp);
    return count;
}

static void session_print_entries(const saved_session_entry_t *entries, int count) {
    if (!entries || count <= 0) {
        tui_info("no saved sessions");
        return;
    }

    int term_w = tui_term_width();
    int title_w = term_w - 73;
    if (title_w < 24)
        title_w = 24;
    if (title_w > 72)
        title_w = 72;

    fprintf(stderr, "\n");
    tui_header("Saved Sessions", TUI_BCYAN);
    fprintf(stderr, "  %s%3s  %-1s %-22s %-6s %5s %5s %-15s %.*s%s\n", TUI_DIM, "#", "", "name",
            "age", "msgs", "tools", "model", title_w, "title", TUI_RESET);
    for (int i = 0; i < count; i++) {
        char age[16];
        session_format_age(entries[i].mtime, age, sizeof(age));
        const model_info_t *mi = model_lookup(entries[i].model);
        const char *model = mi ? mi->alias : entries[i].model;
        fprintf(stderr, "  %s%3d%s  %s %-22.22s %-6s %5d %5d %-15.15s %.*s%s\n", TUI_DIM, i + 1,
                TUI_RESET, entries[i].active ? "*" : " ", entries[i].name, age, entries[i].messages,
                entries[i].tool_uses, model, title_w, entries[i].title, TUI_RESET);
    }
    fprintf(stderr, "  %s/resume <#|name|text> to switch, /new <name> to start fresh%s\n\n",
            TUI_DIM, TUI_RESET);
}

static int session_find_entry(const saved_session_entry_t *entries, int count, const char *query,
                              bool *ambiguous) {
    if (ambiguous)
        *ambiguous = false;
    if (!entries || count <= 0 || !query || !query[0])
        return -1;

    char *end = NULL;
    long index = strtol(query, &end, 10);
    if (end && *end == '\0' && index >= 1 && index <= count)
        return (int)index - 1;

    for (int i = 0; i < count; i++) {
        if (strcmp(entries[i].name, query) == 0)
            return i;
    }

    int match = -1;
    for (int i = 0; i < count; i++) {
        if (strstr(entries[i].name, query) || strstr(entries[i].title, query)) {
            if (match >= 0) {
                if (ambiguous)
                    *ambiguous = true;
                return -1;
            }
            match = i;
        }
    }
    return match;
}

static void session_reset_usage_for_new(session_state_t *session) {
    if (!session)
        return;
    session->total_input_tokens = 0;
    session->total_output_tokens = 0;
    session->total_cache_read_tokens = 0;
    session->total_cache_write_tokens = 0;
    session->total_reported_cost_usd = 0;
    session->total_provider_reported_cost_usd = 0;
    session->total_estimated_inference_cost_usd = 0;
    session->provider_cost_samples = 0;
    session->estimated_cost_samples = 0;
    session->unpriced_response_count = 0;
    session->subscription_response_count = 0;
    session->total_reasoning_tokens = 0;
    session->turn_count = 0;
    session->user_turn_count = 0;
    session->total_ttft_ms = 0.0;
    session->total_stream_ms = 0.0;
    session->telemetry_samples = 0;
    session->telemetry_input_tokens = 0;
    session->telemetry_output_tokens = 0;
    session->max_output_override = 0;
    session->max_output_recovery_count = 0;
    session->tool_choice[0] = '\0';
    session->prefill[0] = '\0';
    session->stop_seq[0] = '\0';
    session->pin_text[0] = '\0';
    session->memory_context[0] = '\0';
    goal_clear(session);
}

static bool session_switch_to_file(conversation_t *conv, session_state_t *session,
                                   tui_status_bar_t *status_bar, const char *name, const char *path,
                                   bool save_current_first) {
    if (!conv || !session || !name || !path)
        return false;

    if (save_current_first) {
        char cur_path[1024];
        session_file_path(session_current_name(session), cur_path, sizeof(cur_path));
        conv_save_ex(conv, session, cur_path);
    }

    if (!conv_load_ex(conv, session, path))
        return false;
    snprintf(session->slot_name, sizeof(session->slot_name), "%s", name);
    session->model_locked = true;
    tools_set_runtime_model(session->model);
    if (status_bar)
        tui_status_bar_set_model(status_bar, session->model, session->slot_name);
    return true;
}

/* ── Cost and subscription-usage tracking ─────────────────────────────── */

static void format_grouped_count(long long value, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    if (value < 0) {
        snprintf(out, out_len, "unavailable");
        return;
    }
    char raw[64];
    snprintf(raw, sizeof(raw), "%lld", value);
    size_t len = strlen(raw);
    size_t first = len % 3;
    if (first == 0)
        first = 3;
    size_t pos = 0;
    for (size_t i = 0; i < len && pos + 1 < out_len; i++) {
        if (i > 0 && i >= first && (i - first) % 3 == 0 && pos + 1 < out_len)
            out[pos++] = ',';
        if (pos + 1 < out_len)
            out[pos++] = raw[i];
    }
    out[pos] = '\0';
}

static void format_usage_window(long long minutes, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    if (minutes <= 0)
        snprintf(out, out_len, "rolling window");
    else if (minutes % (7 * 24 * 60) == 0)
        snprintf(out, out_len, "%lld-week", minutes / (7 * 24 * 60));
    else if (minutes % (24 * 60) == 0)
        snprintf(out, out_len, "%lld-day", minutes / (24 * 60));
    else if (minutes % 60 == 0)
        snprintf(out, out_len, "%lld-hour", minutes / 60);
    else
        snprintf(out, out_len, "%lld-minute", minutes);
}

static void print_cost(session_state_t *session, const char *api_key) {
    (void)api_key;
    fprintf(stderr, "\n");
    tui_header("Session Inference Accounting", TUI_BCYAN);
    fprintf(stderr, "  Model: %s · %d response attempts\n", session->model, session->turn_count);
    fprintf(stderr, "  Tokens: input=%d output=%d cache-read=%d cache-write=%d reasoning=%d\n",
            session->total_input_tokens, session->total_output_tokens,
            session->total_cache_read_tokens, session->total_cache_write_tokens,
            session->total_reasoning_tokens);
    if (session->provider_cost_samples)
        fprintf(stderr, "  Provider reported: $%.8f (%d responses)\n",
                session->total_provider_reported_cost_usd, session->provider_cost_samples);
    else
        fprintf(stderr, "  Provider reported: unknown\n");
    if (session->estimated_cost_samples)
        fprintf(stderr, "  Estimated inference: $%.8f (%d responses)\n",
                session->total_estimated_inference_cost_usd, session->estimated_cost_samples);
    else
        fprintf(stderr, "  Estimated inference: unknown\n");
    fprintf(stderr, "  Budget accounted: $%.8f · %d unpriced responses\n",
            session->total_reported_cost_usd, session->unpriced_response_count);
    fprintf(stderr, "  Invoiced cost: unknown\n");
    if (session->subscription_response_count)
        fprintf(stderr, "  Subscription: %d responses; plan fee remains unallocated\n",
                session->subscription_response_count);
    fprintf(stderr, "\n");
}

static void print_codex_account_usage(const session_state_t *session, const char *api_key) {
    codex_usage_snapshot_t usage;
    char error[256];
    bool fetched = codex_usage_fetch(&usage, error, sizeof(error));
    const char *request_key = resolve_provider_key(api_key);
    bool included = provider_usage_is_included(g_provider ? g_provider->name : NULL, request_key);

    fprintf(stderr, "\n");
    tui_header("ChatGPT Codex Subscription Usage", TUI_BCYAN);
    if (fetched && usage.have_rate_limits) {
        fprintf(stderr, "  %sPlan:%s        %s%s%s\n", TUI_DIM, TUI_RESET, TUI_BOLD,
                usage.plan_type[0] ? usage.plan_type : "ChatGPT", TUI_RESET);
        if (usage.primary_used_percent >= 0) {
            char window[48];
            char reset[96];
            format_usage_window(usage.primary_window_minutes, window, sizeof(window));
            format_reset_time(usage.primary_resets_at, reset, sizeof(reset));
            int remaining = usage.primary_used_percent <= 100
                                ? 100 - usage.primary_used_percent
                                : 0;
            fprintf(stderr,
                    "  %sCodex limit:%s %s%d%% used%s · %d%% remaining · %s window\n"
                    "  %sResets:%s      %s\n",
                    TUI_DIM, TUI_RESET,
                    usage.primary_used_percent >= 80 ? TUI_BYELLOW : TUI_BGREEN,
                    usage.primary_used_percent, TUI_RESET, remaining, window, TUI_DIM, TUI_RESET,
                    reset);
        }
        if (usage.have_secondary && usage.secondary_used_percent >= 0) {
            char window[48];
            char reset[96];
            format_usage_window(usage.secondary_window_minutes, window, sizeof(window));
            format_reset_time(usage.secondary_resets_at, reset, sizeof(reset));
            fprintf(stderr, "  %sSecondary:%s   %d%% used · %s window · resets %s\n", TUI_DIM,
                    TUI_RESET, usage.secondary_used_percent, window, reset);
        }
        if (usage.reset_credits_available >= 0)
            fprintf(stderr, "  %sReset credits:%s %d available\n", TUI_DIM, TUI_RESET,
                    usage.reset_credits_available);
    }
    if (fetched && usage.have_account_usage) {
        char daily[64], lifetime[64], peak[64];
        format_grouped_count(usage.latest_daily_tokens, daily, sizeof(daily));
        format_grouped_count(usage.lifetime_tokens, lifetime, sizeof(lifetime));
        format_grouped_count(usage.peak_daily_tokens, peak, sizeof(peak));
        fprintf(stderr, "  %sAccount tokens (%s):%s %s\n", TUI_DIM,
                usage.latest_usage_date[0] ? usage.latest_usage_date : "latest day", TUI_RESET,
                daily);
        fprintf(stderr, "  %sLifetime tokens:%s     %s\n", TUI_DIM, TUI_RESET, lifetime);
        if (usage.peak_daily_tokens >= 0)
            fprintf(stderr, "  %sPeak daily tokens:%s   %s\n", TUI_DIM, TUI_RESET, peak);
        if (usage.current_streak_days >= 0)
            fprintf(stderr, "  %sCurrent streak:%s      %lld days\n", TUI_DIM, TUI_RESET,
                    usage.current_streak_days);
    }
    if (!fetched)
        fprintf(stderr, "  %sAccount telemetry unavailable:%s %s\n", TUI_YELLOW, TUI_RESET,
                error[0] ? error : "unknown error");

    char session_in[64], session_out[64], cache_read[64], cache_write[64];
    format_grouped_count(session ? session->total_input_tokens : 0, session_in, sizeof(session_in));
    format_grouped_count(session ? session->total_output_tokens : 0, session_out,
                         sizeof(session_out));
    format_grouped_count(session ? session->total_cache_read_tokens : 0, cache_read,
                         sizeof(cache_read));
    format_grouped_count(session ? session->total_cache_write_tokens : 0, cache_write,
                         sizeof(cache_write));
    fprintf(stderr, "  %s%s──────────────────────%s\n", TUI_BOLD, TUI_CYAN, TUI_RESET);
    fprintf(stderr, "  %sThis dsco session:%s in %s · out %s · cache-read %s · cache-write %s\n",
            TUI_DIM, TUI_RESET, session_in, session_out, cache_read, cache_write);
    fprintf(stderr, "  %sBudget accounted:%s %s$%.4f%s%s\n\n", TUI_DIM, TUI_RESET, TUI_BGREEN,
            session ? session_cost(session) : 0.0, TUI_RESET,
            included ? " · included with ChatGPT" : " · current route is not Codex subscription");

    if (fetched) {
        jbuf_t metadata;
        jbuf_init(&metadata, 256);
        jbuf_append(&metadata, "{\"source\":\"codex-app-server\",\"plan_type\":");
        jbuf_append_json_str(&metadata, usage.plan_type);
        jbuf_appendf(&metadata,
                     ",\"used_percent\":%d,\"window_minutes\":%lld,"
                     "\"resets_at\":%lld,\"daily_tokens\":%lld,\"lifetime_tokens\":%lld}",
                     usage.primary_used_percent, usage.primary_window_minutes,
                     (long long)usage.primary_resets_at, usage.latest_daily_tokens,
                     usage.lifetime_tokens);
        baseline_log("account", "codex_subscription_usage", usage.latest_usage_date,
                     metadata.data);
        jbuf_free(&metadata);
    }
}

/* ── Structured output presets ─────────────────────────────────────────── */

static const char *structured_output_preset_schema(const char *name) {
    if (!name)
        return NULL;
    if (strcmp(name, "deep-research") == 0 || strcmp(name, "deep_research") == 0) {
        return "{\"type\":\"object\",\"properties\":{"
               "\"question\":{\"type\":\"string\"},"
               "\"scope\":{\"type\":\"object\"},"
               "\"search_angles\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},"
               "\"sources\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
               "\"url\":{\"type\":\"string\"},\"title\":{\"type\":\"string\"},\"publisher\":{"
               "\"type\":\"string\"},\"date\":{\"type\":\"string\"}}}},"
               "\"claims\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
               "\"id\":{\"type\":\"string\"},\"claim\":{\"type\":\"string\"},\"evidence_tier\":{"
               "\"type\":\"string\"},\"confidence\":{\"type\":\"number\"},\"citations\":{\"type\":"
               "\"array\",\"items\":{\"type\":\"string\"}}},\"required\":[\"id\",\"claim\","
               "\"citations\"]}},"
               "\"adversarial_checks\":{\"type\":\"array\"},"
               "\"synthesis\":{\"type\":\"string\"},"
               "\"open_questions\":{\"type\":\"array\"}},"
               "\"required\":[\"question\",\"sources\",\"claims\",\"synthesis\"]}";
    }
    if (strcmp(name, "workflow-phase") == 0 || strcmp(name, "workflow_phase") == 0) {
        return "{\"type\":\"object\",\"properties\":{"
               "\"workflow\":{\"type\":\"string\"},\"phase\":{\"type\":\"string\"},"
               "\"status\":{\"type\":\"string\"},\"artifacts\":{\"type\":\"array\"},"
               "\"facts\":{\"type\":\"array\"},\"risks\":{\"type\":\"array\"},"
               "\"next_actions\":{\"type\":\"array\"}},"
               "\"required\":[\"workflow\",\"phase\",\"status\",\"artifacts\",\"next_actions\"]}";
    }
    if (strcmp(name, "claims") == 0 || strcmp(name, "evidence-claims") == 0) {
        return "{\"type\":\"object\",\"properties\":{"
               "\"claims\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"
               "\"claim\":{\"type\":\"string\"},\"evidence_tier\":{\"type\":\"string\"},"
               "\"confidence\":{\"type\":\"number\"},\"sources\":{\"type\":\"array\",\"items\":{"
               "\"type\":\"string\"}}},\"required\":[\"claim\",\"sources\"]}}},"
               "\"required\":[\"claims\"]}";
    }
    return NULL;
}

static void structured_output_apply_schema(session_state_t *session, const char *name,
                                           const char *schema) {
    if (!session || !schema || !json_is_valid_container(schema))
        return;
    session->structured_output = true;
    session->structured_output_strict = true;
    snprintf(session->structured_output_name, sizeof(session->structured_output_name), "%s",
             (name && name[0]) ? name : "dsco_structured_output");
    snprintf(session->structured_output_schema, sizeof(session->structured_output_schema), "%s",
             schema);
    session->structured_output_error[0] = '\0';
}

/* ── Context display ───────────────────────────────────────────────────── */

static void print_context(session_state_t *session, int last_input_tokens) {
    int ctx = session->context_window;
    if (ctx <= 0)
        ctx = CONTEXT_WINDOW_TOKENS;
    double pct = 100.0 * last_input_tokens / ctx;
    int bar_width = 40;
    int filled = (int)(bar_width * pct / 100.0);
    if (filled > bar_width)
        filled = bar_width;

    fprintf(stderr, "\n  %sContext estimate:%s %d / %d tokens (%.1f%%)\n  [", TUI_DIM, TUI_RESET,
            last_input_tokens, ctx, pct);
    const char *color = pct < 50 ? TUI_GREEN : pct < 80 ? TUI_YELLOW : TUI_RED;
    for (int i = 0; i < bar_width; i++) {
        if (i < filled)
            fprintf(stderr, "%s\xe2\x96\x88%s", color, TUI_RESET);
        else
            fprintf(stderr, "%s\xe2\x96\x91%s", TUI_DIM, TUI_RESET);
    }
    fprintf(stderr, "]\n\n");
}

static const char *goal_status_label(dsco_goal_status_t status) {
    switch (status) {
        case DSCO_GOAL_ACTIVE:
            return "active";
        case DSCO_GOAL_PAUSED:
            return "paused";
        case DSCO_GOAL_BLOCKED:
            return "blocked";
        case DSCO_GOAL_COMPLETE:
            return "complete";
        case DSCO_GOAL_BUDGET_LIMITED:
            return "limited by budget";
        case DSCO_GOAL_NONE:
            return "none";
    }
    return "none";
}

static void goal_format_elapsed(time_t started_at, char *out, size_t out_len) {
    if (!out || out_len == 0)
        return;
    out[0] = '\0';
    if (started_at <= 0) {
        snprintf(out, out_len, "0s");
        return;
    }
    long seconds = (long)difftime(time(NULL), started_at);
    if (seconds < 0)
        seconds = 0;
    long hours = seconds / 3600;
    long minutes = (seconds % 3600) / 60;
    long secs = seconds % 60;
    if (hours > 0)
        snprintf(out, out_len, "%ldh %ldm", hours, minutes);
    else if (minutes > 0)
        snprintf(out, out_len, "%ldm %lds", minutes, secs);
    else
        snprintf(out, out_len, "%lds", secs);
}

static void goal_print_summary(const session_state_t *session) {
    fprintf(stderr, "\n");
    tui_header("Goal", TUI_BCYAN);
    if (!session || !session->goal_objective[0] || session->goal_status == DSCO_GOAL_NONE) {
        fprintf(stderr, "  %s(no active goal)%s\n", TUI_DIM, TUI_RESET);
        fprintf(stderr,
                "  %susage:%s /goal <objective>  |  /goal budget <tokens>  |  "
                "/goal queue|pause|resume|blocked|complete|clear\n\n",
                TUI_DIM, TUI_RESET);
        return;
    }

    char elapsed[32];
    goal_format_elapsed(session->goal_started_at, elapsed, sizeof(elapsed));
    long long used = goal_tokens_used(session);
    fprintf(stderr, "  %sStatus:%s       %s\n", TUI_DIM, TUI_RESET,
            goal_status_label(session->goal_status));
    fprintf(stderr, "  %sObjective:%s    %s\n", TUI_DIM, TUI_RESET, session->goal_objective);
    fprintf(stderr, "  %sTime used:%s    %s\n", TUI_DIM, TUI_RESET, elapsed);
    if (session->goal_token_budget > 0)
        fprintf(stderr, "  %sTokens used:%s  %lld / %d\n", TUI_DIM, TUI_RESET, used,
                session->goal_token_budget);
    else
        fprintf(stderr, "  %sTokens used:%s  %lld\n", TUI_DIM, TUI_RESET, used);
    if (session->goal_queue.initialized)
        fprintf(stderr,
                "  %sController:%s   plan=%d work=%d current=%d revision=%d%s%s\n",
                TUI_DIM, TUI_RESET, session->goal_queue.plan_count,
                session->goal_queue.work_count, session->goal_queue.current_id,
                session->goal_queue.revision,
                goal_queue_terminal_ready(&session->goal_queue) ? " · root verified" : "",
                goal_queue_root_blocked(&session->goal_queue) ? " · root blocked" : "");

    /* The same native snapshot drives the terminal status and the opt-in
     * session details; show an actual leased task, never a guessed next ID. */
    char goal_snapshot[768];
    if (goal_native_format(session, goal_snapshot, sizeof(goal_snapshot))) {
        const char *current = strstr(goal_snapshot, "Current task: ");
        if (current) {
            current += strlen("Current task: ");
            const char *end = strchr(current, '\n');
            fprintf(stderr, "  %sCurrent task:%s %.*s\n", TUI_DIM, TUI_RESET,
                    (int)(end ? end - current : strlen(current)), current);
        }
    }
    if (session->goal_status == DSCO_GOAL_ACTIVE)
        fprintf(stderr, "  %sCommands:%s /goal queue, /goal criteria, /goal budget, /goal turns, /goal pause, /goal clear\n\n",
                TUI_DIM, TUI_RESET);
    else if (session->goal_status == DSCO_GOAL_COMPLETE ||
             session->goal_status == DSCO_GOAL_BUDGET_LIMITED)
        fprintf(stderr, "  %sCommands:%s /goal edit, /goal clear\n\n", TUI_DIM, TUI_RESET);
    else
        fprintf(stderr, "  %sCommands:%s /goal edit, /goal resume, /goal clear\n\n", TUI_DIM,
                TUI_RESET);
}

static void print_topology_summary(const topology_t *topo) {
    if (!topo)
        return;
    char ascii[4096];
    const char *strategy = "parallel";
    if (topo->strategy == EXEC_LINEAR)
        strategy = "linear";
    else if (topo->strategy == EXEC_PARALLEL_STAGES)
        strategy = "parallel_stages";
    else if (topo->strategy == EXEC_FULL_PARALLEL)
        strategy = "full_parallel";
    else if (topo->strategy == EXEC_ITERATIVE)
        strategy = "iterative";
    else if (topo->strategy == EXEC_TOURNAMENT)
        strategy = "tournament";
    else if (topo->strategy == EXEC_CONSENSUS)
        strategy = "consensus";
    topology_render_ascii(topo, ascii, sizeof(ascii));
    fprintf(stderr, "\n");
    tui_header("Topology", TUI_BYELLOW);
    fprintf(stderr, "  %sName:%s        %s\n", TUI_DIM, TUI_RESET, topo->name);
    fprintf(stderr, "  %sCategory:%s    %s\n", TUI_DIM, TUI_RESET,
            topo_category_label(topo->category));
    fprintf(stderr, "  %sStrategy:%s    %s\n", TUI_DIM, TUI_RESET, strategy);
    fprintf(stderr, "  %sAgents:%s      %d\n", TUI_DIM, TUI_RESET, topo->total_agents);
    fprintf(stderr, "  %sLatency:%s     %.1fx\n", TUI_DIM, TUI_RESET, topo->est_latency_mult);
    fprintf(stderr, "  %sRunnable:%s    %s\n", TUI_DIM, TUI_RESET,
            topology_is_runnable(topo) ? "yes" : "no");
    fprintf(stderr, "\n%s\n\n", ascii);
}

static void print_topology_registry_brief(void) {
    int count = 0;
    const topology_t *tops = topology_registry(&count);
    fprintf(stderr, "\n");
    tui_header("Topologies", TUI_BYELLOW);
    for (int i = 0; i < count; i++) {
        fprintf(stderr, "  %sT%02d%s %-18s %s%-11s%s agents=%-2d lat=%.1fx\n", TUI_CYAN, tops[i].id,
                TUI_RESET, tops[i].name, TUI_DIM, topo_category_label(tops[i].category), TUI_RESET,
                tops[i].total_agents, tops[i].est_latency_mult);
    }
    fprintf(stderr, "\n");
}

static void print_swarm_summary(int focus_group, bool verbose) {
    SWARM_PROGRESS_GUARD;
    swarm_t *sw = tools_swarm_instance();
    if (!sw)
        return;

    swarm_poll(sw, 0);

    int total = sw->child_count;
    if (total == 0) {
        fprintf(stderr, "\n");
        tui_header("Swarm", TUI_BYELLOW);
        fprintf(stderr, "  %sno active or completed swarm agents in this session%s\n\n", TUI_DIM,
                TUI_RESET);
        return;
    }

    int running = swarm_active_count(sw);
    int done = 0;
    int errored = 0;
    int killed = 0;
    double total_cost = 0.0;
    for (int i = 0; i < sw->child_count; i++) {
        swarm_child_t *c = &sw->children[i];
        if (c->status == SWARM_DONE)
            done++;
        else if (c->status == SWARM_ERROR)
            errored++;
        else if (c->status == SWARM_KILLED)
            killed++;
        total_cost += c->est_cost_usd;
    }

    fprintf(stderr, "\n");
    tui_header("Swarm", TUI_BYELLOW);
    fprintf(stderr, "  %sAgents:%s      %d\n", TUI_DIM, TUI_RESET, total);
    fprintf(stderr, "  %sGroups:%s      %d\n", TUI_DIM, TUI_RESET, sw->group_count);
    fprintf(stderr, "  %sActive:%s      %d\n", TUI_DIM, TUI_RESET, running);
    fprintf(stderr, "  %sEst cost:%s    $%.4f\n", TUI_DIM, TUI_RESET, total_cost);
    tui_agent_rollup(total, done, running, errored + killed);

    if (sw->group_count > 0) {
        fprintf(stderr, "\n  %sGroups:%s\n", TUI_DIM, TUI_RESET);
        for (int i = 0; i < sw->group_count; i++) {
            swarm_group_t *g = &sw->groups[i];
            if (focus_group >= 0 && g->id != focus_group)
                continue;
            fprintf(stderr, "    %s#%d%s %-18s %s%d/%d done%s %serr=%d%s %s$%.4f%s\n", TUI_CYAN,
                    g->id, TUI_RESET, g->name, TUI_DIM, swarm_group_done_count(sw, i),
                    g->child_count, TUI_RESET,
                    swarm_group_error_count(sw, i) > 0 ? TUI_RED : TUI_DIM,
                    swarm_group_error_count(sw, i), TUI_RESET, TUI_BCYAN,
                    swarm_group_est_cost_usd(sw, i), TUI_RESET);
        }
    }

    if (verbose) {
        fprintf(stderr, "\n  %sAgents:%s\n", TUI_DIM, TUI_RESET);
        for (int i = 0; i < sw->child_count; i++) {
            swarm_child_t *c = &sw->children[i];
            if (focus_group >= 0 && c->group_id != focus_group)
                continue;
            fprintf(stderr, "    %s#%d%s %-10s %s[%s]%s %s%.48s%s %s%.1fs%s %s$%.4f%s\n", TUI_CYAN,
                    c->id, TUI_RESET, swarm_status_str(c->status), TUI_DIM,
                    c->model[0] ? c->model : "default", TUI_RESET, TUI_DIM, c->task, TUI_RESET,
                    TUI_DIM, swarm_child_elapsed_sec(c), TUI_RESET, TUI_BCYAN, c->est_cost_usd,
                    TUI_RESET);
        }
    }

    {
        tui_agent_node_t nodes[1 + SWARM_MAX_GROUPS + SWARM_MAX_CHILDREN];
        char labels[1 + SWARM_MAX_GROUPS + SWARM_MAX_CHILDREN][96];
        int node_count = 0;
        int group_node_ids[SWARM_MAX_GROUPS];
        memset(group_node_ids, -1, sizeof(group_node_ids));

        nodes[node_count].id = 1;
        nodes[node_count].parent_id = -1;
        labels[node_count][0] = '\0';
        snprintf(labels[node_count], sizeof(labels[node_count]), "root session");
        nodes[node_count].task = labels[node_count];
        nodes[node_count].status =
            running > 0 ? "running" : (errored + killed > 0 ? "error" : "done");
        node_count++;

        for (int i = 0; i < sw->group_count && node_count < (int)(sizeof(nodes) / sizeof(nodes[0]));
             i++) {
            swarm_group_t *g = &sw->groups[i];
            if (focus_group >= 0 && g->id != focus_group)
                continue;
            group_node_ids[i] = 100 + g->id;
            nodes[node_count].id = group_node_ids[i];
            nodes[node_count].parent_id = 1;
            snprintf(labels[node_count], sizeof(labels[node_count]), "group #%d %s", g->id,
                     g->name);
            nodes[node_count].task = labels[node_count];
            nodes[node_count].status = swarm_group_complete(sw, i) ? "done" : "running";
            node_count++;
        }

        for (int i = 0; i < sw->child_count && node_count < (int)(sizeof(nodes) / sizeof(nodes[0]));
             i++) {
            swarm_child_t *c = &sw->children[i];
            if (focus_group >= 0 && c->group_id != focus_group)
                continue;
            nodes[node_count].id = 1000 + c->id;
            nodes[node_count].parent_id = (c->group_id >= 0 && c->group_id < SWARM_MAX_GROUPS &&
                                           group_node_ids[c->group_id] > 0)
                                              ? group_node_ids[c->group_id]
                                              : 1;
            snprintf(labels[node_count], sizeof(labels[node_count]), "#%d %.64s", c->id, c->task);
            nodes[node_count].task = labels[node_count];
            nodes[node_count].status = swarm_status_str(c->status);
            node_count++;
        }

        tui_agent_topology(nodes, node_count);
    }

    {
        tui_swarm_entry_t entries[SWARM_MAX_CHILDREN];
        char previews[SWARM_MAX_CHILDREN][96];
        int entry_count = 0;
        for (int i = 0; i < sw->child_count && entry_count < SWARM_MAX_CHILDREN; i++) {
            swarm_child_t *c = &sw->children[i];
            if (focus_group >= 0 && c->group_id != focus_group)
                continue;
            entries[entry_count].id = c->id;
            entries[entry_count].task = c->task;
            entries[entry_count].status = swarm_status_str(c->status);
            entries[entry_count].progress =
                (c->status == SWARM_DONE || c->status == SWARM_ERROR || c->status == SWARM_KILLED)
                    ? 1.0
                    : 0.5;
            previews[entry_count][0] = '\0';
            if (c->output && c->output_len > 0) {
                const char *tail = c->output;
                size_t tail_len = c->output_len;
                if (tail_len > 88) {
                    tail += tail_len - 88;
                }
                snprintf(previews[entry_count], sizeof(previews[entry_count]), "%.88s", tail);
            }
            entries[entry_count].last_output = previews[entry_count];
            entry_count++;
        }
        if (entry_count > 0) {
            tui_swarm_panel(entries, entry_count, 72);
        }
    }

    {
        tui_swarm_cost_entry_t entries[SWARM_MAX_CHILDREN];
        char names[SWARM_MAX_CHILDREN][32];
        int entry_count = 0;
        double shown_total = 0.0;
        for (int i = 0; i < sw->child_count && entry_count < SWARM_MAX_CHILDREN; i++) {
            swarm_child_t *c = &sw->children[i];
            if (focus_group >= 0 && c->group_id != focus_group)
                continue;
            snprintf(names[entry_count], sizeof(names[entry_count]), "#%d %.24s", c->id, c->task);
            entries[entry_count].name = names[entry_count];
            entries[entry_count].cost = c->est_cost_usd;
            entries[entry_count].in_tok = c->est_input_tokens;
            entries[entry_count].out_tok = c->est_output_tokens;
            shown_total += c->est_cost_usd;
            entry_count++;
        }
        tui_swarm_cost(entries, entry_count, shown_total);
    }

    fprintf(stderr, "\n");
}

/* User-visible ordinals are independent of provider attempts and tool rounds. */
static void begin_interactive_user_turn(session_state_t *session) {
    if (session->user_turn_count < INT_MAX) session->user_turn_count++;
    pixel_tui_session_set_turn(stderr, session->user_turn_count);
}

static bool run_topology_prompt(session_state_t *session, const char *api_key, conversation_t *conv,
                                const char *prompt, int *last_input_tokens) {
    topology_plan_t plan;
    const char *preferred = session->active_topology[0] ? session->active_topology : NULL;
    if (!topology_plan_build(preferred, session->topology_auto, prompt, &plan))
        return false;

    char *out = safe_malloc(MAX_RESPONSE_SIZE);
    topology_run_stats_t stats;
    bool ok =
        topology_plan_run(&plan, api_key, session->model, prompt, out, MAX_RESPONSE_SIZE, &stats);

    conv_add_user_text(conv, prompt);
    md_reset(&s_md);
    md_feed_str(&s_md, out);
    md_flush(&s_md);
    fprintf(stderr, "\n");
    conv_add_assistant_text(conv, out);
    session->turn_count++;
    if (last_input_tokens)
        *last_input_tokens = (int)strlen(prompt) / 4;

    fprintf(stderr, "  %stopology:%s %s", TUI_DIM, TUI_RESET, plan.topology.name);
    if (plan.is_dynamic) {
        fprintf(stderr, " %s(dynamic)%s", TUI_DIM, TUI_RESET);
    } else if (session->topology_auto && !session->active_topology[0]) {
        fprintf(stderr, " %s(auto-static)%s", TUI_DIM, TUI_RESET);
    }
    fprintf(stderr, "  %sagents:%s %d  %siterations:%s %d  %sest:$%.4f%s\n", TUI_DIM, TUI_RESET,
            stats.agents_spawned, TUI_DIM, TUI_RESET, stats.iterations, TUI_BCYAN,
            stats.est_cost_usd, TUI_RESET);
    if (plan.rationale[0]) {
        fprintf(stderr, "  %splan:%s %s\n", TUI_DIM, TUI_RESET, plan.rationale);
    }

    baseline_log(ok ? "swarm" : "swarm_error", ok ? "topology_prompt" : "topology_prompt_failed",
                 plan.topology.name, NULL);
    free(out);
    return true;
}

/* ── Slash-command table ───────────────────────────────────────────────────
 * Single source of truth for slash commands. Drives both readline tab
 * completion (below, under HAVE_READLINE) and the composer's live dropdown
 * (registered with the TUI via tui_composer_set_slash_commands), so it is
 * compiled unconditionally. Layout matches tui_cmd_entry_t {name, desc}. */
typedef pixel_tui_command_t slash_command_t;

static const slash_command_t s_slash_commands[] = {
    {"/clear", "reset conversation"},
    {"/slot", "list workspace slots"},
    {"/slot new", "/slot new <name> [model]  — create slot with optional model"},
    {"/slot <name>", "switch to named slot (saves current first)"},
    {"/slot del", "/slot del <name>  — delete a slot"},
    {"/save", "save session"},
    {"/load", "load session"},
    {"/sessions", "list saved sessions with model/title metadata"},
    {"/resume", "resume by index, name, or title search"},
    {"/new", "start a fresh named session"},
    {"/rename", "rename the current session"},
    {"/setup", "detect and store API keys"},
    {"/setup --force", "store keys and overwrite existing values"},
    {"/setup report", "show environment setup status"},
    {"/tools", "list available tools"},
    {"/zoom", "native display zoom: /zoom 1.25, 150%, +, -, or auto"},
    {"/buffer", "manage persistent buffers: edit NAME in native mode; new, open, view, read, append"},
    {"/scene", "close the retained native scene"},
    {"/windows", "native windows: session details, show, open JSON, list, tile, cascade, events"},
    {"/buffers", "list named buffers; /buffer edit NAME edits here in native mode"},
    {"/ui", "trace native component changes and frame timing: /ui trace 10s, status, stop"},
    {"/plugins", "list loaded plugins"},
    {"/plugins validate", "validate plugin manifest + lockfile"},
    {"/help", "show slash command help"},
    {"/model", "show or change active model"},
    {"/models", "list locally-served models (ollama/lmstudio/mlx)"},
    {"/login", "sign in with ChatGPT subscription (/login [chatgpt|claude|status])"},
    {"/logout", "clear the ChatGPT subscription token cache"},
    {"/route", "show/update model routing policy"},
    {"/cost", "show reported cost, estimates, and accounting coverage"},
    {"/usage", "show ChatGPT Codex account limits and token usage"},
    {"/context", "show context usage"},
    {"/effort", "set reasoning effort"},
    {"/goal", "show or set active session goal"},
    {"/goal queue", "show the planning/work queues and task tree as JSON"},
    {"/goal criteria", "show or set root acceptance criteria"},
    {"/goal budget", "show or set the goal token ceiling"},
    {"/goal turns", "show or set the autonomous request ceiling"},
    {"/goal pause", "pause active session goal"},
    {"/goal resume", "resume paused/blocked session goal"},
    {"/goal clear", "clear session goal"},
    {"/compact", "trim conversation history"},
    {"/evict", "archive old tool exchanges with retrieval keys"},
    {"/undo", "remove last exchange from conversation"},
    {"/retry", "re-run last user message (optionally with new model)"},
    {"/diff", "show git diff (--staged for index)"},
    {"/note", "add an annotation to the conversation context"},
    {"/dialog", "open an interactive question dialog; answers feed the next turn"},
    {"/add-dir", "inject a directory listing into context"},
    {"/version", "show version/build information"},
    {"/force", "control next tool choice"},
    {"/prefill", "set prefill text for the next response"},
    {"/json", "enable structured JSON object output"},
    {"/structured", "show/configure structured output schema"},
    {"/plan", "build and draw a native hierarchical execution plan"},
    {"/cheap", "switch to cheap mode (5 core tools, no catalog)"},
    {"/full", "switch to full mode (all tools + catalog)"},
    {"/budget", "set session cost budget"},
    {"/input-budget", "show/set estimated input-token ceiling per provider request"},
    {"/pareto", "cost-efficiency frontier: productive vs wasted spend"},
    {"/exec", "run prompt via external CLI (claude, codex, list)"},
    {"/claude", "shorthand for /exec claude <prompt>"},
    {"/codex", "shorthand for /exec codex <prompt>"},
    {"/trust", "set trust tier"},
    {"/web", "toggle web search"},
    {"/code", "toggle code execution"},
    {"/image", "attach image — type @ in composer or paste from clipboard (Alt+I)"},
    {"/mcp", "show MCP servers and tools"},
    {"/mcp add <name>", "connect one configured MCP server"},
    {"/mcp reload", "reload MCP servers/tools"},
    {"/provider", "show or pin the active provider (/provider <name>|auto)"},
    {"/providers", "show the durable provider pool + health (alias /pool)"},
    {"/status", "session details window in native mode; full text status otherwise"},
    {"/dht", "distributed peer discovery (Kademlia) over the mesh"},
    {"/dht start", "/dht start [swarm-key]  — join the private DHT overlay"},
    {"/dht find", "force a peer search/announce now"},
    {"/dht boot", "/dht boot <host:port>  — add a bootstrap node"},
    {"/dht stop", "leave the DHT overlay"},
    {"/temp", "set request temperature"},
    {"/thinking", "set thinking budget"},
    {"/fallback", "set model fallback chain"},
    {"/metrics", "show per-tool metrics"},
    {"/telemetry", "show streaming telemetry"},
    {"/cache", "show/clear tool cache"},
    {"/trace", "show recent trace spans"},
    {"/topology", "show/select/run topologies"},
    {"/topology list", "show topology registry"},
    {"/topology show", "inspect a topology"},
    {"/topology use", "set active topology"},
    {"/topology run", "run one-off topology"},
    {"/topology auto", "enable topology auto-selection"},
    {"/topology off", "disable topology auto-selection"},
    {"/swarm", "open movable TUI swarm cards (Ctrl+G)"},
    {"/swarm hide", "hide the TUI swarm cards"},
    {"/swarm status", "show swarm status"},
    {"/swarm show", "show a specific swarm group"},
    {"/swarm wait", "wait for swarm group completion"},
    {"/swarm kill", "kill a swarm agent"},
    {"/swarm kill-group", "kill a whole swarm group"},
    {"/features", "toggle UI features"},
    {"/perf", "show latency and throughput"},
    {"/minimap", "show conversation minimap"},
    {"/workspace", "show workspace summary"},
    {"/workspace bootstrap", "create workspace files"},
    {"/workspace reload", "reload workspace prompt cache"},
    {"/workspace prompt", "show active workspace prompt"},
    {"/voice", "toggle native hands-free input for this same agent (Ctrl+O)"},
    {"/voice realtime", "open the separate Realtime assistant (optionally headphones)"},
    {"/voice dictate", "record one voice prompt using the configured recorder"},
    {"/learn", "inspect a run's trajectory learning readiness (/learn inspect [run-id])"},
    {"/learn inspect", "read-only trajectory, environment, and verifier readiness report"},
    {"/skills", "list active skills"},
    {"/skills show", "show a skill body"},
    {"/skills use", "set active skill"},
    {"/skills clear", "clear active skill"},
    {"/identity", "show workspace identity doc"},
    {"/user", "show workspace user doc"},
    {"/soul", "show workspace soul doc"},
    {"/memory", "show workspace memory doc"},
    {"/dashboard", "show rich session dashboard"},
    {"/top", "show tool leaderboard"},
    {"/flame", "show tool flame timeline"},
    {"/branch", "save conversation as a named branch checkpoint"},
    {"/pin", "set persistent context injected at every turn"},
    {"/unpin", "clear pinned context"},
    {"/git", "run a git command and display output"},
    {"/ask", "one-shot query to a specific model without switching"},
    {"/alias", "define or list command shortcuts"},
    {"/agents", "list agent profiles"},
    {"/agents use", "activate an agent profile"},
    {"/agents off", "deactivate active agent profile"},
    {"/agents show", "show agent profile details"},
    {"/agents new", "create a new agent profile"},
    {"/agents edit", "edit an existing agent profile"},
    {"/agents delete", "delete an agent profile"},
    {"/agents groups", "list available tool groups"},
    {"/restart", "hotswap to new binary and restart session (preserves history)"},
    {"quit", "exit dsco"},
    {"exit", "exit dsco"},
    {"/exit", "exit dsco"},
    {"/quit", "exit dsco"},
    {NULL, NULL}};

/* Number of real entries in s_slash_commands (excludes the NULL terminator). */
static int slash_commands_count(void) {
    int n = 0;
    while (s_slash_commands[n].command)
        n++;
    return n;
}

/* ── Readline tab completion ───────────────────────────────────────────── */

#ifdef HAVE_READLINE
static const char *command_description(const char *command) {
    for (size_t i = 0; s_slash_commands[i].command; i++) {
        if (strcmp(s_slash_commands[i].command, command) == 0) {
            return s_slash_commands[i].description;
        }
    }
    return "";
}

/* Helper: build a completed "/<cmd> <arg>" string */
static char *make_arg_completion(const char *prefix, const char *arg) {
    size_t n = strlen(prefix) + 1 + strlen(arg) + 1;
    char *r = malloc(n);
    if (!r)
        return NULL;
    snprintf(r, n, "%s %s", prefix, arg);
    return r;
}

/* ── /dialog: chat-flow front-end for the AskUserQuestion engine ──────────
 * Composes the same dialog used by the AskUserQuestion tool. Accepts either a
 * raw JSON spec (starts with '{') or a terse shorthand:
 *     Question text? | opt1 | opt2 [ ;; Next question? | a | b ]
 * Questions are split on ";;", options on "|". */

static void dlg_trim(char *s) {
    if (!s)
        return;
    char *p = s;
    while (*p == ' ' || *p == '\t')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\n' || s[n - 1] == '\r'))
        s[--n] = '\0';
}

static char *dialog_shorthand_to_json(const char *sh) {
    jbuf_t b;
    jbuf_init(&b, 512);
    jbuf_append(&b, "{\"questions\":[");
    char *work = safe_strdup(sh ? sh : "");
    int qn = 0;
    char *seg = work;
    while (seg && *seg) {
        char *next = strstr(seg, ";;");
        if (next)
            *next = '\0';
        char *q = seg;
        dlg_trim(q);
        if (*q) {
            char *bar = strchr(q, '|');
            char qtext[1024];
            if (bar) {
                size_t L = (size_t)(bar - q);
                if (L >= sizeof qtext)
                    L = sizeof qtext - 1;
                memcpy(qtext, q, L);
                qtext[L] = '\0';
            } else {
                snprintf(qtext, sizeof qtext, "%s", q);
            }
            dlg_trim(qtext);
            if (qn)
                jbuf_append(&b, ",");
            char idbuf[16];
            snprintf(idbuf, sizeof idbuf, "q%d", qn + 1);
            char hdr[32];
            snprintf(hdr, sizeof hdr, "%.14s", qtext[0] ? qtext : idbuf);
            jbuf_append(&b, "{\"id\":");
            jbuf_append_json_str(&b, idbuf);
            jbuf_append(&b, ",\"header\":");
            jbuf_append_json_str(&b, hdr);
            jbuf_append(&b, ",\"question\":");
            jbuf_append_json_str(&b, qtext);
            jbuf_append(&b, ",\"options\":[");
            int on = 0;
            char *optseg = bar ? bar + 1 : NULL;
            while (optseg && *optseg) {
                char *ob = strchr(optseg, '|');
                if (ob)
                    *ob = '\0';
                char opt[256];
                snprintf(opt, sizeof opt, "%s", optseg);
                dlg_trim(opt);
                if (opt[0]) {
                    if (on)
                        jbuf_append(&b, ",");
                    jbuf_append(&b, "{\"label\":");
                    jbuf_append_json_str(&b, opt);
                    jbuf_append(&b, "}");
                    on++;
                }
                optseg = ob ? ob + 1 : NULL;
            }
            jbuf_append(&b, "]}");
            qn++;
        }
        seg = next ? next + 2 : NULL;
    }
    jbuf_append(&b, "]}");
    free(work);
    char *r = safe_strdup(b.data ? b.data : "{}");
    jbuf_free(&b);
    return r;
}

static void dialog_answers_fmt_cb(const char *el, void *ctx) {
    jbuf_t *b = (jbuf_t *)ctx;
    char *hdr = json_get_str(el, "header");
    char *q = json_get_str(el, "question");
    char *val = json_get_str(el, "value");
    bool answered = json_get_bool(el, "answered", false);
    if (answered && val && val[0])
        jbuf_appendf(b, "\n- %s: %s", (hdr && hdr[0]) ? hdr : (q ? q : "?"), val);
    free(hdr);
    free(q);
    free(val);
}

/* Render the dialog result JSON into a human-readable turn message. Returns
 * false if the user cancelled (nothing to inject). */
static bool dialog_answers_to_text(const char *res, char *out, size_t out_len) {
    char *status = json_get_str(res, "status");
    bool cancelled = status && strcmp(status, "cancel") == 0;
    bool is_chat = status && strcmp(status, "chat") == 0;
    if (cancelled) {
        free(status);
        return false;
    }

    jbuf_t b;
    jbuf_init(&b, 256);
    if (is_chat) {
        char *chat = json_get_str(res, "chat");
        jbuf_appendf(&b, "Let's talk through this%s%s", (chat && chat[0]) ? ": " : ".",
                     (chat && chat[0]) ? chat : "");
        free(chat);
    } else {
        jbuf_append(&b, "Here are my answers:");
        json_array_foreach(res, "answers", dialog_answers_fmt_cb, &b);
    }
    snprintf(out, out_len, "%s", b.data ? b.data : "");
    jbuf_free(&b);
    free(status);
    return true;
}

static char *command_generator(const char *text, int state) {
    /* mode: 0=slash commands, 1=/model, 2=/effort, 3=/trust,
             4=/exec, 5=/temp, 6=/thinking, 7=/route */
    static int idx, len, model_idx, arg_idx, mode;

    static const char *effort_args[] = {"auto", "none",  "minimal", "low", "medium",
                                        "high", "xhigh", "max",     NULL};
    static const char *trust_args[] = {"trusted", "standard", "untrusted", NULL};
    static const char *exec_args[] = {"claude", "codex", "list", NULL};
    static const char *route_args[] = {"status",    "policy", "budget", "history",
                                       "recommend", "lock",   "unlock", NULL};

    if (!state) {
        idx = 0;
        model_idx = 0;
        arg_idx = 0;
        len = (int)strlen(text);
        if (strncmp(text, "/model ", 7) == 0)
            mode = 1;
        else if (strncmp(text, "/effort ", 8) == 0)
            mode = 2;
        else if (strncmp(text, "/trust ", 7) == 0)
            mode = 3;
        else if (strncmp(text, "/exec ", 6) == 0)
            mode = 4;
        else if (strncmp(text, "/temp ", 6) == 0)
            mode = 5;
        else if (strncmp(text, "/thinking ", 10) == 0)
            mode = 6;
        else if (strncmp(text, "/route ", 7) == 0)
            mode = 7;
        else if (strncmp(text, "/agents use ", 12) == 0)
            mode = 8;
        else if (strncmp(text, "/agents show ", 13) == 0)
            mode = 8;
        else if (strncmp(text, "/agents edit ", 13) == 0)
            mode = 8;
        else if (strncmp(text, "/agents delete ", 15) == 0)
            mode = 8;
        else
            mode = 0;
    }

    /* Argument-completion modes */
    const char **arg_table = NULL;
    const char *arg_prefix = NULL;
    int prefix_len = 0;
    if (mode == 2) {
        arg_table = effort_args;
        arg_prefix = "/effort";
        prefix_len = 8;
    }
    if (mode == 3) {
        arg_table = trust_args;
        arg_prefix = "/trust";
        prefix_len = 7;
    }
    if (mode == 4) {
        arg_table = exec_args;
        arg_prefix = "/exec";
        prefix_len = 6;
    }
    if (mode == 7) {
        arg_table = route_args;
        arg_prefix = "/route";
        prefix_len = 7;
    }

    if (arg_table) {
        const char *partial = text + prefix_len;
        while (*partial == ' ')
            partial++;
        int p_len = (int)strlen(partial);
        while (arg_table[arg_idx]) {
            const char *a = arg_table[arg_idx++];
            if (strncmp(a, partial, (size_t)p_len) == 0)
                return make_arg_completion(arg_prefix, a);
        }
        return NULL;
    }

    if (mode == 1) {
        const char *partial = text + 7;
        while (*partial == ' ')
            partial++;
        int p_len = (int)strlen(partial);
        while (MODEL_REGISTRY[model_idx].alias) {
            const char *alias = MODEL_REGISTRY[model_idx].alias;
            model_idx++;
            if (strncmp(alias, partial, (size_t)p_len) == 0)
                return make_arg_completion("/model", alias);
        }
        return NULL;
    }

    /* modes 5, 6: no fixed arg list — fall through to no completion */
    if (mode == 5 || mode == 6)
        return NULL;

    /* mode 8: complete with agent profile names */
    if (mode == 8) {
        /* Find the last space to get the partial profile name */
        const char *last_sp = strrchr(text, ' ');
        const char *partial = last_sp ? last_sp + 1 : text;
        int p_len = (int)strlen(partial);
        int n = agent_profiles_count();
        while (arg_idx < n) {
            const agent_profile_t *p = agent_profile_get(arg_idx++);
            if (!p)
                continue;
            if (strncmp(p->name, partial, (size_t)p_len) == 0) {
                /* Build "/<cmd> <profile>" */
                const char *prefix = text;
                size_t cmd_len = (size_t)(last_sp ? last_sp - text + 1 : 0);
                size_t total = cmd_len + strlen(p->name) + 1;
                char *r = malloc(total);
                if (!r)
                    return NULL;
                memcpy(r, prefix, cmd_len);
                snprintf(r + cmd_len, sizeof(r) - cmd_len, "%s", p->name);
                return r;
            }
        }
        return NULL;
    }

    while (s_slash_commands[idx].command) {
        const char *cmd = s_slash_commands[idx++].command;
        if (strncmp(cmd, text, (size_t)len) == 0)
            return strdup(cmd);
    }
    return NULL;
}

static void command_completion_display(char **matches, int num_matches, int max_length) {
    (void)max_length;
    if (!matches || num_matches <= 0)
        return;

    int max_cmd = 0;
    for (int i = 0; i < num_matches; i++) {
        int cmd_len = (int)strlen(matches[i]);
        if (cmd_len > max_cmd)
            max_cmd = cmd_len;
    }

    fprintf(rl_outstream, "\n");
    for (int i = 0; i < num_matches; i++) {
        const char *cmd = matches[i];
        const char *desc = command_description(cmd);
        if (!desc[0] && strncmp(cmd, "/model ", 7) == 0) {
            desc = "set model alias";
        }
        fprintf(rl_outstream, "  %-*s", max_cmd, cmd);
        if (desc && desc[0])
            fprintf(rl_outstream, "  %s", desc);
        fprintf(rl_outstream, "\n");
    }
    rl_forced_update_display();
}

static int slash_completion_key(int count, int key) {
    (void)count;
    (void)key;

    rl_insert_text("/");
    if (rl_point == 1)
        rl_complete(0, '\t');
    return 0;
}

static char **command_completion(const char *text, int start, int end) {
    (void)start;
    (void)end;
    rl_attempted_completion_over = 1;
    return rl_completion_matches(text, command_generator);
}

static int dsco_clear_screen(int count, int key) {
    (void)count;
    (void)key;
    fprintf(rl_outstream, "\033[2J\033[H");
    rl_forced_update_display();
    return 0;
}
#endif

/* ── Parallel tool execution ───────────────────────────────────────────── */

/* ── Streaming callbacks ───────────────────────────────────────────────── */

/* Boolean flags removed — FSM state callbacks now drive all transitions.
 * Query s_streaming_fsm.current == TUI_STREAM_ST_TEXT etc. instead. */
/* ── 40 Features: static state ──────────────────────────────────────────── */
static tui_features_t g_features;
static tui_cadence_t s_cadence;

static void cadence_flush_to_md(const char *buf, int len, void *ctx) {
    (void)len;
    md_feed_str((md_renderer_t *)ctx, buf);
}

static tui_word_counter_t s_word_counter;
static tui_thinking_state_t s_thinking;
static tui_flame_t s_flame;
static tui_dag_t s_dag;
static tui_branch_t s_branch;
static tui_citation_t s_citations;
static tui_throughput_t s_throughput;
static tui_ghost_t s_ghost;
static tui_latency_breakdown_t s_last_latency;
static tui_stream_heartbeat_t s_heartbeat;
static void terminal_input_echo_suspend(void);
static void terminal_input_echo_restore(void);
static struct termios s_saved_termios;
static bool s_saved_termios_valid = false;
static bool s_input_echo_suspended = false;

/* Pristine (cooked) tty state captured ONCE before any subsystem switches to
 * raw mode. The composer (tui_composer_read) and the ESC poller each flip the
 * terminal to raw with their own local termios copy; if the process dies while
 * one of them holds raw mode, the per-subsystem restore never runs and the tty
 * is handed back to the shell still in raw mode (no echo / broken line
 * discipline) — the "have to close the tab" failure. This global is the
 * authoritative fallback every exit path restores from. */
static struct termios g_term_orig;
static volatile sig_atomic_t g_term_orig_valid = 0;

static void terminal_capture_original(void) {
    if (g_term_orig_valid || !isatty(STDIN_FILENO))
        return;
    if (tcgetattr(STDIN_FILENO, &g_term_orig) == 0)
        g_term_orig_valid = 1;
}

/* Hard terminal restore for signal and atexit paths. Applies the captured
 * cooked state first, then emits the mode resets the TUI may have left
 * on (scroll region, bracketed paste, mouse + focus reporting, cursor, SGR) and
 * forces canonical/echo as the final tty write. TCSAFLUSH discards pending
 * input — notably a late DSR (ESC[6n) reply that would otherwise leak to the
 * shell as a bogus command like the stray "^[[56;1R". Safe to call from a
 * signal handler or atexit. */
static void terminal_force_restore(void) {
    if (g_term_orig_valid)
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_term_orig);
    tui_terminal_restore_sane();
}

static void terminal_input_echo_suspend(void) {
    if (s_input_echo_suspended || !isatty(STDIN_FILENO))
        return;

    struct termios tio;
    if (tcgetattr(STDIN_FILENO, &tio) != 0)
        return;
    terminal_capture_original(); /* the current state is still cooked here */
    s_saved_termios = tio;
    s_saved_termios_valid = true;
    /* Disable echo and canonical mode so the ESC poller can read individual
       keystrokes (e.g. ESC = 0x1b) without waiting for Enter. */
    tio.c_lflag &= (tcflag_t) ~(ECHO | ECHONL | ICANON);
    tio.c_cc[VMIN] = 0; /* non-blocking reads */
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &tio) == 0) {
        s_input_echo_suspended = true;
    }
}

static void terminal_input_echo_restore(void) {
    if (!s_input_echo_suspended || !isatty(STDIN_FILENO))
        return;
    if (s_saved_termios_valid) {
        tcsetattr(STDIN_FILENO, TCSANOW, &s_saved_termios);
    }
    s_input_echo_suspended = false;
}

/* ── ESC key poller thread ─────────────────────────────────────────────── */
/* Runs during LLM streaming (stdin is in raw non-blocking mode).
   Detects a standalone ESC (0x1b) and triggers the pause state machine.
   Escape sequences (arrow keys etc.) are distinguished by a follow-up byte
   arriving within 20 ms; if one does, the sequence is drained and ignored. */

static void *esc_poll_thread_fn(void *arg) {
    (void)arg;
    while (g_esc_poller_active) {
        fd_set rfd;
        struct timeval tv = {0, 30000}; /* 30 ms poll */
        FD_ZERO(&rfd);
        FD_SET(STDIN_FILENO, &rfd);
        if (select(STDIN_FILENO + 1, &rfd, NULL, NULL, &tv) <= 0)
            continue;

        char c = 0;
        if (read(STDIN_FILENO, &c, 1) != 1 || c != '\033')
            continue;

        /* Wait 20 ms for potential escape-sequence follow-up */
        struct timeval tv2 = {0, 20000};
        fd_set rfd2;
        FD_ZERO(&rfd2);
        FD_SET(STDIN_FILENO, &rfd2);
        if (select(STDIN_FILENO + 1, &rfd2, NULL, NULL, &tv2) > 0) {
            char buf[8];
            (void)read(STDIN_FILENO, buf, sizeof(buf)); /* drain and ignore */
            continue;
        }

        /* Standalone ESC */
        if (g_escape_state == ESC_RUNNING && !g_interrupted) {
            agent_request_pause();
        } else if (g_escape_state == ESC_PAUSED) {
            /* Second ESC → hard exit */
            terminal_force_restore();
            (void)write(STDERR_FILENO, "\n", 1);
            _exit(130);
        }
    }
    return NULL;
}

static void esc_poller_start(void) {
    if (g_esc_poller_active)
        return;
    g_esc_poller_active = 1;
    pthread_create(&g_esc_poller_tid, NULL, esc_poll_thread_fn, NULL);
}

static void esc_poller_stop(void) {
    if (!g_esc_poller_active)
        return;
    g_esc_poller_active = 0;
    pthread_join(g_esc_poller_tid, NULL);
}

static bool followup_escape_hook(void *ctx) {
    followup_reader_t *r = (followup_reader_t *)ctx;
    if (r)
        r->stop = true;
    agent_request_pause();
    return true;
}

static void *followup_reader_thread_fn(void *arg) {
    followup_reader_t *r = (followup_reader_t *)arg;
    char buf[MAX_INPUT_LINE];
    r->running = true;
    tui_composer_set_escape_hook(followup_escape_hook, r);
    while (!r->stop) {
        char *line = tui_composer_read(r->sb, NULL, buf, sizeof(buf));
        /* Action-only yields return a non-NULL empty buffer and retain draft. */
        followup_queue_drain_actions(r->queue);
        if (r->stop)
            break;
        if (!line)
            break;
        dsco_strip_terminal_controls_inplace(buf);
        char voice_control[96];
        if (voice_normalize_control(buf, voice_control, sizeof(voice_control)) &&
            (!strcasecmp(voice_control, "pause work") ||
             !strcasecmp(voice_control, "pause agent") ||
             !strcasecmp(voice_control, "pause coordinator"))) {
            native_voice_interrupt();
            agent_request_pause();
            tui_panel_notify(r->sb, TUI_PANEL_NOTE_ACTIVITY,
                             "coordinator pause requested · dispatched workers keep their own lifecycle");
            r->stop = true;
            break;
        }
        if (voice_exact_stop_phrase(buf) && native_voice_active()) {
            voice_stop_native(r->sb, "voice off · spoken control received");
            continue;
        }
        if (voice_handle_native_command(buf, r->sb, false))
            continue;
        if (!strcmp(buf, "/voice realtime") ||
            !strcmp(buf, "/voice realtime headphones")) {
            atomic_store(&g_voice_realtime_activation,
                         strstr(buf, "headphones") ? 2 : 1);
            tui_panel_notify(r->sb, TUI_PANEL_NOTE_ACTIVITY,
                             "Realtime voice opens at the next response/tool boundary");
            continue;
        }
        if (!strncmp(buf, "/voice", 6)) {
            tui_panel_notify(r->sb, TUI_PANEL_NOTE_WARN,
                             "voice command unavailable while working · use on, off, status, help, or realtime");
            continue;
        }
        if (buf[0]) {
            if (followup_queue_push(r->queue, buf))
                tui_panel_notify(r->sb, TUI_PANEL_NOTE_OK, "queued follow-up");
            else
                tui_panel_notify(r->sb, TUI_PANEL_NOTE_WARN, "follow-up queue full");
        }
    }
    tui_composer_set_escape_hook(NULL, NULL);
    r->running = false;
    return NULL;
}

static bool followup_reader_start(followup_reader_t *r, tui_status_bar_t *sb,
                                  followup_queue_t *queue) {
    if (!r)
        return false;
    memset(r, 0, sizeof(*r));
    atomic_init(&r->stop, false);
    atomic_init(&r->running, false);
    /* Live queued input is the default: submitting a turn must never take the
     * keyboard away while the agent reasons, calls tools, or responds. Keep an
     * explicit opt-out for constrained/legacy PTYs. */
    const char *followup = getenv("DSCO_TUI_FOLLOWUP");
    if (followup && (followup[0] == '0' || strcasecmp(followup, "false") == 0 ||
                     strcasecmp(followup, "no") == 0 || strcasecmp(followup, "off") == 0))
        return false;
    const char *composer = getenv("DSCO_TUI_COMPOSER");
    if (composer && (composer[0] == '0' || strcasecmp(composer, "false") == 0 ||
                     strcasecmp(composer, "no") == 0 || strcasecmp(composer, "off") == 0))
        return false;
    if (!sb || !sb->visible || !isatty(STDIN_FILENO))
        return false;
    r->sb = sb;
    r->queue = queue;
    tui_composer_set_action_wakeup(false);
    if (pthread_create(&r->thread, NULL, followup_reader_thread_fn, r) != 0) {
        tui_composer_set_action_wakeup(true);
        memset(r, 0, sizeof(*r));
        return false;
    }
    for (int i = 0; i < 100 && !tui_composer_is_reading(); i++) {
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 2 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    return true;
}

static void followup_reader_stop(followup_reader_t *r, bool preserve_composer) {
    if (!r || !r->sb)
        return;
    r->stop = true;
    tui_composer_preserve_on_interrupt(preserve_composer);
    tui_composer_signal_interrupt();
    pthread_join(r->thread, NULL);
    tui_composer_preserve_on_interrupt(false);
    tui_composer_set_action_wakeup(true);
    memset(r, 0, sizeof(*r));
}

/* A dialog must be the only stdin reader. The ESC watcher consumes ordinary
 * bytes too, so replacing the composer with that watcher steals answers and
 * cancellation keys. Join both readers before handing over the terminal. */
static void interactive_input_begin(followup_reader_t *reader, bool *active) {
    if (*active) {
        followup_reader_stop(reader, true);
        *active = false;
    }
    esc_poller_stop();
    terminal_input_echo_restore();
}

static void interactive_input_end(followup_reader_t *reader, bool *active,
                                  tui_status_bar_t *sb, followup_queue_t *queue) {
    if (g_interrupted)
        return;
    *active = followup_reader_start(reader, sb, queue);
    if (!*active) {
        terminal_input_echo_suspend();
        esc_poller_start();
    }
}

/* ── Pause menu ────────────────────────────────────────────────────────── */
/* Called when the turns loop exits due to ESC_PAUSED. */

typedef enum {
    PAUSE_CANCEL = 0,
    PAUSE_RESUME = 1,
    PAUSE_PROMPT = 2,
} pause_decision_t;

/* A finalized utterance received while the coordinator is paused becomes the
 * next ordinary user turn.  This is intentionally process-local and consumed
 * immediately after show_pause_menu(); it is not a second voice conversation
 * or a control-plane bypass. */
static char g_pause_voice_prompt[MAX_INPUT_LINE];

static void pause_menu_render(int cur_turn, int max_turns, double elapsed_sec) {
    if (max_turns >= 999999) {
        fprintf(stderr, "\n  %s⏸  paused%s  (turn %d/∞ · %.0fs elapsed)\n", TUI_YELLOW,
                TUI_RESET, cur_turn, elapsed_sec);
    } else {
        int max_t = max_turns > 0 ? max_turns : 1;
        fprintf(stderr, "\n  %s⏸  paused%s  (turn %d/%d · %.0fs elapsed)\n", TUI_YELLOW,
                TUI_RESET, cur_turn, max_t, elapsed_sec);
    }
    fprintf(stderr,
            "  %s[R]%s Resume  %s[C]%s Cancel  %s[P]%s Prompt  "
            "%s(Esc again = cancel)%s  ▸ ",
            TUI_BOLD, TUI_RESET, TUI_BOLD, TUI_RESET, TUI_BOLD, TUI_RESET, TUI_DIM,
            TUI_RESET);
    fflush(stderr);
}

static pause_decision_t show_pause_menu(int cur_turn, int max_turns, double elapsed_sec) {
    struct termios tio_saved, tio_raw;
    bool tio_ok = (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &tio_saved) == 0);
    if (tio_ok) {
        tio_raw = tio_saved;
        tio_raw.c_lflag &= (tcflag_t) ~(ECHO | ECHONL | ICANON);
        tio_raw.c_cc[VMIN] = 1;
        tio_raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &tio_raw);
    }

    /* Route pause menu through output queue to prevent races */
    if (g_outq)
        tui_outq_flush_sync(g_outq); /* drain pending output first */
    g_pause_voice_prompt[0] = '\0';
    pause_menu_render(cur_turn, max_turns, elapsed_sec);

    pause_decision_t decision = PAUSE_CANCEL;
    for (;;) {
        char spoken[MAX_INPUT_LINE];
        if (native_voice_poll(spoken, sizeof(spoken))) {
            dsco_strip_terminal_controls_inplace(spoken);
            char control[96];
            bool is_control = voice_normalize_control(spoken, control, sizeof(control));
            if (is_control && voice_exact_stop_phrase(control)) {
                voice_stop_native(g_autonomy_sb, "voice off · coordinator remains paused");
                fprintf(stderr, "\n  %svoice off · coordinator remains paused%s", TUI_DIM,
                        TUI_RESET);
                pause_menu_render(cur_turn, max_turns, elapsed_sec);
                continue;
            }
            if (is_control && (!strcasecmp(control, "resume") ||
                               !strcasecmp(control, "resume work"))) {
                decision = PAUSE_RESUME;
                break;
            }
            if (is_control && (!strcasecmp(control, "cancel turn") ||
                               !strcasecmp(control, "cancel work"))) {
                decision = PAUSE_CANCEL;
                break;
            }
            if (is_control && (!strcasecmp(control, "change direction") ||
                               !strcasecmp(control, "new direction"))) {
                decision = PAUSE_PROMPT;
                break;
            }
            if (spoken[0]) {
                snprintf(g_pause_voice_prompt, sizeof(g_pause_voice_prompt), "%s", spoken);
                decision = PAUSE_PROMPT;
                break;
            }
        }

        fd_set rfd;
        FD_ZERO(&rfd);
        FD_SET(STDIN_FILENO, &rfd);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
        int ready = select(STDIN_FILENO + 1, &rfd, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (ready == 0)
            continue;
        char key = 0;
        if (read(STDIN_FILENO, &key, 1) != 1)
            break;
        if (key == 'r' || key == 'R') {
            decision = PAUSE_RESUME;
            break;
        }
        if (key == 'p' || key == 'P') {
            decision = PAUSE_PROMPT;
            break;
        }
        if (key == 'c' || key == 'C' || key == '\033' || key == 'q' || key == 'Q' ||
            key == '\003' /* Ctrl+C */) {
            decision = PAUSE_CANCEL;
            break;
        }
        fprintf(stderr,
                "\r  %s[R]%s Resume  %s[C]%s Cancel  %s[P]%s Prompt  "
                "%s(Esc again = cancel)%s  ▸ ",
                TUI_BOLD, TUI_RESET, TUI_BOLD, TUI_RESET, TUI_BOLD, TUI_RESET, TUI_DIM,
                TUI_RESET);
        fflush(stderr);
    }

    if (tio_ok)
        tcsetattr(STDIN_FILENO, TCSANOW, &tio_saved);
    fprintf(stderr, "\n");
    return decision;
}

/* Forward declaration for FSM access */
static tui_fsm_t s_streaming_fsm;

/* Forward declaration: defined further down, but fsm_text_enter (above
 * the definition) calls it to print the `▌ assistant` chat header. */
static void print_role_header(const char *role, bool ok, const char *trail);

/* ── FSM state callbacks ─────────────────────────────────────────────── */
/* These fire automatically on state enter/exit via tui_fsm_send().
 * They replace the manual boolean-flag rendering scattered through the
 * old streaming callbacks.  Each callback acquires tui_term_lock when
 * it writes to stderr so it serializes with the render thread. */

static void fsm_thinking_enter(void *ctx) {
    (void)ctx;
    tui_thinking_init(&s_thinking);
    autonomy_visible("reasoning", -1);
    thinking_live_preview_reset();
    if (g_features.collapsible_thinking)
        tui_prepare_external_output();
    tui_term_lock();
    pixel_tui_session_set_state(stderr, PIXEL_TUI_REASONING);
    pixel_tui_session_begin_message(stderr, "THINKING", NULL);
    if (pixel_tui_session_active()) {
        tui_term_unlock();
        return;
    }
    tui_transcript_stream_set_live(true);
    if (!g_features.collapsible_thinking) {
        tui_transcript_ensure_region();
        fprintf(stderr, "  \033[2m\033[3m[thinking]\n");
        fflush(stderr);
    }
    tui_term_unlock();
}

static void fsm_thinking_exit(void *ctx) {
    (void)ctx;
    tui_term_lock();
    pixel_tui_session_end_message(stderr);
    if (pixel_tui_session_active()) {
        tui_term_unlock();
        return;
    }
    if (g_features.collapsible_thinking) {
        thinking_live_preview_close();
        tui_thinking_end(&s_thinking);
    } else {
        fprintf(stderr, "\033[0m\n");
        fflush(stderr);
    }
    tui_term_unlock();
}

static void fsm_text_enter(void *ctx) {
    (void)ctx;
    tui_word_counter_init(&s_word_counter);
    autonomy_visible("responding", -1);
    /* The live follow-up composer leaves the cursor inside its bottom pane.
     * Move direct text responses back into the transcript before emitting the
     * role header; otherwise the pane's next repaint erases the answer. */
    tui_term_lock();
    pixel_tui_session_set_state(stderr, PIXEL_TUI_RESPONDING);
    if (pixel_tui_session_active()) {
        print_role_header("assistant", true, NULL);
        tui_term_unlock();
        return;
    }
    tui_prepare_external_output_locked();
    tui_transcript_stream_set_live(true);
    print_role_header("assistant", true, NULL);
    fputs("  ", stderr);
    fflush(stderr);
    tui_term_unlock();
}

static void fsm_text_exit(void *ctx) {
    (void)ctx;
    tui_term_lock();
    if (pixel_tui_session_active()) {
        pixel_tui_session_end_message(stderr);
    } else {
        md_flush(&s_md);
        fprintf(stderr, "\n");
    }
    fflush(stderr);
    tui_term_unlock();
    tui_transcript_stream_set_live(false);
    tui_word_counter_end(&s_word_counter);
}

static void fsm_tool_pending_enter(void *ctx) {
    (void)ctx;
    tui_transcript_stream_set_live(false);
    autonomy_visible("tools", -1);
    tui_term_lock();
    pixel_tui_session_set_state(stderr, PIXEL_TUI_EXECUTING);
    tui_term_unlock();
    tui_transition_divider();
}

static char g_chronicle_active_trace_id[37] = "";
static char g_chronicle_active_llm_span_id[37] = "";

static void journal_turn_start(int turn, const char *model, int conv_count) {
    jbuf_t b;
    jbuf_init(&b, 256);
    jbuf_appendf(&b, "{\"turn\":%d,\"conv_count\":%d,\"model\":", turn, conv_count);
    jbuf_append_json_str(&b, model ? model : "");
    jbuf_append(&b, "}");
    agent_event_emit_simple("turn.started", "ok", b.data, AGENT_EVENT_CALLBACK);
    jbuf_free(&b);
}

static void journal_turn_checkpoint(int turn, const char *model, const usage_t *u, double cost, const char *stop_reason) {
    jbuf_t b;
    jbuf_init(&b, 384);
    jbuf_appendf(&b, "{\"turn\":%d,\"cost_usd\":%.8f,\"input_tokens\":%d,\"output_tokens\":%d,\"cache_read\":%d,\"cache_write\":%d,\"model\":",
                 turn, cost, u ? u->input_tokens : 0, u ? u->output_tokens : 0,
                 u ? u->cache_read_input_tokens : 0, u ? u->cache_creation_input_tokens : 0);
    jbuf_append_json_str(&b, model ? model : "");
    if (stop_reason) { jbuf_append(&b, ",\"stop_reason\":"); jbuf_append_json_str(&b, stop_reason); }
    jbuf_append(&b, "}");
    agent_event_emit_simple("turn.checkpoint", "ok", b.data, AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
    jbuf_free(&b);
}

static void journal_tool_call_record(const char *tool, const char *tool_id, const char *input_json) {
    jbuf_t b;
    jbuf_init(&b, 512);
    jbuf_append(&b, "{\"tool\":"); jbuf_append_json_str(&b, tool ? tool : "");
    jbuf_append(&b, ",\"tool_id\":"); jbuf_append_json_str(&b, tool_id ? tool_id : "");
    jbuf_appendf(&b, ",\"args_bytes\":%d", input_json ? (int)strlen(input_json) : 0);
    if (input_json && json_is_valid_container(input_json)) { jbuf_append(&b, ",\"args\":"); jbuf_append(&b, input_json); }
    jbuf_append(&b, "}");
    agent_event_emit_simple("tool.call", "ok", b.data, AGENT_EVENT_CALLBACK);
    jbuf_free(&b);
}

static void journal_tool_result_record(const char *tool, const char *tool_id, bool ok, bool cached, double elapsed_ms, const char *result) {
    jbuf_t b;
    jbuf_init(&b, 768);
    int n = result ? (int)strlen(result) : 0;
    int preview = n > 512 ? 512 : n;
    jbuf_append(&b, "{\"tool\":"); jbuf_append_json_str(&b, tool ? tool : "");
    jbuf_append(&b, ",\"tool_id\":"); jbuf_append_json_str(&b, tool_id ? tool_id : "");
    jbuf_appendf(&b, ",\"ok\":%s,\"cached\":%s,\"latency_ms\":%.3f,\"result_bytes\":%d,\"result_preview\":",
                 ok ? "true" : "false", cached ? "true" : "false", elapsed_ms, n);
    if (result) {
        char tmp[513]; memcpy(tmp, result, (size_t)preview); tmp[preview] = '\0';
        jbuf_append_json_str(&b, tmp);
    } else jbuf_append_json_str(&b, "");
    jbuf_append(&b, "}");
    agent_event_emit_simple("tool.result", ok ? "ok" : "error", b.data, AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
    jbuf_free(&b);
}

static void on_stream_text(const char *text, void *ctx) {
    (void)ctx;
    if (text && text[0]) s_turn_provider_activity = true;
    chronicle_llm_delta(g_chronicle_active_trace_id, g_chronicle_active_llm_span_id, "text", text);

    if (s_tool_assurance_hold_text) {
        tui_stream_heartbeat_poke(&s_heartbeat, "verifying tool use...");
        s_turn_streamed_text = true;
        s_turn_assurance_held_text = true;
        return;
    }

    /* Structured swarm workers are a machine-to-machine transport. Keep their
     * token stream off the Markdown/TUI path: rendering every delta is wasted
     * CPU and can transform JSON at arbitrary chunk boundaries. Chronicle
     * remains upstream of this fast path so security evidence is preserved;
     * the validated object is emitted atomically once complete. */
    if (env_truthy(getenv("DSCO_WORKER")) &&
        env_truthy(getenv("DSCO_STRUCTURED_OUTPUT"))) {
        s_turn_streamed_text = true;
        return;
    }
    tui_stream_heartbeat_poke(&s_heartbeat, NULL);

    /* The follow-up composer owns the live input deck.  Its repaint cadence
     * must never compete with Markdown's cursor-relative partial-line echo;
     * collect the response and commit it as one transcript block at STREAM_END.
     * Native mode has a retained compositor and remains safe to stream. */
    if (!pixel_tui_session_active() && tui_composer_is_reading()) {
        s_turn_deferred_text = true;
        return;
    }

    /* FSM drives all transitions — thinking_exit and text_enter fire
     * automatically if we were in thinking or idle. */
    int cur = s_streaming_fsm.current;
    if (cur == TUI_STREAM_ST_THINKING)
        tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_THINKING_END);
    if (s_streaming_fsm.current != TUI_STREAM_ST_TEXT)
        tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_TEXT_START);

    s_turn_streamed_text = true;

    /* F2: Typing cadence — buffer and flush at steady rate */
    tui_term_lock();
    tui_transcript_ensure_region();
    if (pixel_tui_session_active()) {
        pixel_tui_session_append_text(stderr, text);
    } else if (g_features.typing_cadence) {
        tui_cadence_feed(&s_cadence, text);
    } else {
        md_feed_str(&s_md, text);
    }
    fflush(stderr);
    tui_term_unlock();

    /* F5: Live word count */
    tui_word_counter_feed(&s_word_counter, text);
    if (!pixel_tui_session_active())
        tui_word_counter_render(&s_word_counter);
    /* F39: Throughput tracking */
    tui_throughput_tick(&s_throughput, tui_estimate_tokens(text));
}

static void on_stream_thinking(const char *text, void *ctx) {
    if (text && text[0]) s_turn_provider_activity = true;
    (void)ctx;
    chronicle_llm_delta(g_chronicle_active_trace_id, g_chronicle_active_llm_span_id, "thinking",
                        text);

    /* Reasoning belongs in the trace, not in a typed worker's protocol pipe. */
    if (env_truthy(getenv("DSCO_WORKER")) &&
        env_truthy(getenv("DSCO_STRUCTURED_OUTPUT")))
        return;
    tui_stream_heartbeat_poke(&s_heartbeat, "thinking...");

    /* FSM: thinking_enter fires on first chunk (prints header, inits state) */
    if (s_streaming_fsm.current != TUI_STREAM_ST_THINKING)
        tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_THINKING_START);

    /* F4: Collapsible thinking — count silently instead of printing */
    tui_term_lock();
    tui_transcript_ensure_region();
    if (pixel_tui_session_active()) {
        pixel_tui_session_note_thinking(stderr, text);
    } else if (g_features.collapsible_thinking) {
        tui_thinking_feed(&s_thinking, text);
        thinking_live_preview_feed(text);
    } else {
        thinking_plain_feed(text);
        fflush(stderr);
    }
    tui_term_unlock();
}

static char *chronicle_collect_visible_text(parsed_response_t *parsed) {
    if (!parsed || !parsed->blocks)
        return safe_strdup("");
    jbuf_t b;
    jbuf_init(&b, 1024);
    for (int i = 0; i < parsed->count; i++) {
        content_block_t *blk = &parsed->blocks[i];
        if (blk->type && strcmp(blk->type, "text") == 0 && blk->text)
            jbuf_append(&b, blk->text);
    }
    return b.data ? b.data : safe_strdup("");
}

static bool agent_chronicle_record_attempt(const char *trace_id, const char *span_id,
                                           const char *provider, const char *model,
                                           const stream_result_t *response,
                                           const inference_cost_t *cost,
                                           bool allow_partial_text) {
    bool partial = !response->ok && allow_partial_text && response->visible_text_streamed &&
        response->http_status == 200 &&
        response->diagnostic_reason != STREAM_DIAG_PROVIDER_ERROR;
    char *visible = (response->ok || partial)
        ? chronicle_collect_visible_text((parsed_response_t *)&response->parsed)
        : safe_strdup("");
    int tools = 0;
    if (response->ok && response->parsed.blocks) for (int i = 0; i < response->parsed.count; i++)
        if (response->parsed.blocks[i].type &&
            strcmp(response->parsed.blocks[i].type, "tool_use") == 0) tools++;
    const char *kind = visible[0] ? (tools ? "mixed" : "text") : tools ? "tool_only" : "empty";
    const char *status = response->ok ? (response->parsed.stop_reason &&
        strcmp(response->parsed.stop_reason, "max_tokens") == 0 ? "truncated" : "completed")
        : response->diagnostic_reason == STREAM_DIAG_INTERRUPTED ? "interrupted"
        : visible[0] ? "partial_failed" : "failed";
    bool ok = chronicle_llm_response_ex(trace_id, span_id, provider, model, visible, NULL,
        response->usage.input_tokens, response->usage.output_tokens,
        response->usage.cache_read_input_tokens, response->usage.cache_creation_input_tokens,
        response->reasoning_tokens, cost ? cost->budget_usd : 0,
        response->telemetry.total_ms, response->parsed.stop_reason,
        response->generation_id, cost && cost->budget_known, status, kind);
    if (chronicle_ready() && !ok)
        fprintf(stderr, "warning: Chronicle interactive response recording failed\n");
    free(visible);
    return ok;
}

static void agent_chronicle_accounting_failure(const char *trace_id, const char *span_id,
                                               const char *provider, const char *model,
                                               const stream_result_t *provider_response,
                                               const inference_cost_t *cost) {
    /* Preserve the provider outcome before runtime accounting stops the turn. */
    agent_chronicle_record_attempt(trace_id, span_id, provider, model,
                                   provider_response, cost, true);
    if (span_id && span_id[0] &&
        !chronicle_span_end(span_id, "error", "{\"accounting_failed\":true}"))
        fprintf(stderr, "warning: Chronicle accounting-failure span closure failed\n");
}

static void agent_chronicle_retry_begin(const char *trace_id, const char *parent_span,
                                        const char *source, const char *provider,
                                        const char *model, const char *request,
                                        char span_id[37]) {
    span_id[0] = '\0';
    if (!chronicle_ready()) return;
    jbuf_t label; jbuf_init(&label, 96);
    jbuf_append(&label, "{\"source\":"); jbuf_append_json_str(&label, source);
    jbuf_append(&label, "}");
    bool started = chronicle_span_begin(trace_id, parent_span, "llm", "retry_attempt",
                                         label.data, span_id);
    jbuf_free(&label);
    if (!started || !chronicle_llm_request(trace_id, span_id, provider, model, request,
                                            request ? (int)(strlen(request) / 4) : 0))
        fprintf(stderr, "warning: Chronicle retry request recording failed\n");
}

static void on_stream_tool_start(const char *name, const char *id, void *ctx) {
    s_turn_provider_activity = true;
    (void)ctx;
    tui_stream_heartbeat_poke(&s_heartbeat, NULL);

    /* FSM: TOOL_START from any state — thinking_exit / text_exit / divider
     * all fire automatically via the state callbacks. */
    tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_TOOL_START);

    /* F7: Citation footnotes — assign footnote number */
    if (g_features.citation_footnotes) {
        int fn = tui_citation_add(&s_citations, name, id, NULL, 0);
        if (g_outq) {
            tui_outq_writef(g_outq, "  %s[%d]%s ", TUI_DIM, fn, TUI_RESET);
        } else {
            fprintf(stderr, "  %s[%d]%s ", TUI_DIM, fn, TUI_RESET);
        }
    }
    chronicle_event("llm.tool_use.started", g_chronicle_active_trace_id,
                    g_chronicle_active_llm_span_id, NULL, "model", "provider", NULL,
                    "model_output");
    baseline_log("tool", name, "tool_use started", NULL);
}

static void on_stream_tool_arg_delta(const char *name, const char *id,
                                     const char *delta, void *ctx) {
    (void)ctx;
    if (delta && delta[0]) s_turn_provider_activity = true;
    if (delta && event_stream_active()) {
        jbuf_t event;
        jbuf_init(&event, 256);
        jbuf_append(&event, "{\"tool_name\":");
        if (name) jbuf_append_json_str(&event, name); else jbuf_append(&event, "null");
        jbuf_append(&event, ",\"tool_id\":");
        if (id) jbuf_append_json_str(&event, id); else jbuf_append(&event, "null");
        /* The normalized callback carries no numeric index. Preserve that
         * absence; the raw provider event retains its native index if any. */
        jbuf_append(&event, ",\"tool_index\":null,\"partial_json\":");
        jbuf_append_json_str(&event, delta);
        jbuf_append(&event, ",\"trace_id\":");
        jbuf_append_json_str(&event, g_chronicle_active_trace_id);
        jbuf_append(&event, ",\"span_id\":");
        jbuf_append_json_str(&event, g_chronicle_active_llm_span_id);
        jbuf_append(&event, "}");
        bool recorded = event_stream_emit("provider", "llm.tool_arguments.delta", event.data);
        jbuf_free(&event);
        if (!recorded) { g_interrupted = 1; return; }
    }
    tui_stream_heartbeat_poke(&s_heartbeat, NULL);
    if (!delta || !delta[0] || !env_truthy(getenv("DSCO_STREAM_TOOL_ARG_DELTAS")))
        return;
    if (g_outq)
        tui_outq_writef(g_outq, "%s ⋯ %s%s", TUI_DIM, delta, TUI_RESET);
    else
        fprintf(stderr, "%s ⋯ %s%s", TUI_DIM, delta, TUI_RESET);
}

/* Extract tool args into a single-line preview string */
static void extract_tool_preview(const char *name, const char *input_json, char *out,
                                 size_t out_sz) {
    (void)name;
    out[0] = '\0';
    if (!input_json || strcmp(input_json, "{}") == 0)
        return;

    /* Try to extract key values from JSON for common tools */
    char *cmd = json_get_str(input_json, "command");
    char *code = json_get_str(input_json, "code");
    char *query = json_get_str(input_json, "query");
    char *path = json_get_str(input_json, "file_path");
    char *url = json_get_str(input_json, "url");
    char *pattern = json_get_str(input_json, "pattern");
    char *expr = json_get_str(input_json, "expression");

    int max = (int)out_sz - 1;
    if (max > 200)
        max = 200;

    if (cmd) {
        snprintf(out, out_sz, "$ %.*s", max - 2, cmd);
    } else if (code) {
        const char *nl = strchr(code, '\n');
        int len = nl ? (int)(nl - code) : (int)strlen(code);
        if (len > max)
            len = max;
        snprintf(out, out_sz, "%.*s%s", len, code, nl ? " ..." : "");
    } else if (path && pattern) {
        snprintf(out, out_sz, "%s ~ /%s/", path, pattern);
    } else if (path) {
        snprintf(out, out_sz, "%s", path);
    } else if (query) {
        snprintf(out, out_sz, "%.*s", max, query);
    } else if (url) {
        snprintf(out, out_sz, "%.*s", max, url);
    } else if (pattern) {
        snprintf(out, out_sz, "/%.*s/", max - 2, pattern);
    } else if (expr) {
        snprintf(out, out_sz, "%.*s", max, expr);
    } else {
        const char *start = input_json;
        if (*start == '{')
            start++;
        int len = (int)strlen(start);
        if (len > 0 && start[len - 1] == '}')
            len--;
        if (len > max)
            len = max;
        if (len > 0)
            snprintf(out, out_sz, "%.*s", len, start);
    }

    free(cmd);
    free(code);
    free(query);
    free(path);
    free(url);
    free(pattern);
    free(expr);

    /* Replace newlines with spaces for single-line display */
    for (char *c = out; *c; c++) {
        if (*c == '\n' || *c == '\r')
            *c = ' ';
    }
}

/* Print a role header (`▌ role`) in the chat-log style.
 *   role  — one of "user" / "assistant" / "tool_call" / "tool_response"
 *   ok    — only meaningful for tool_response; selects green vs red bar
 *   trail — extra text appended on the header line after the role (may be NULL) */
static void print_role_header(const char *role, bool ok, const char *trail) {
    if (pixel_tui_session_active()) {
        const char *native_role = role;
        if (strcmp(role, "tool_call") == 0) native_role = "TOOL CALL";
        else if (strcmp(role, "tool_response") == 0)
            native_role = ok ? "TOOL OK" : "TOOL ERROR";
        pixel_tui_session_begin_message(stderr, native_role, trail);
        return;
    }
    bool rgb = tui_detect_color_level() >= TUI_COLOR_256;
    /* Bar color per role: cyan user, mauve assistant, orange tool_call,
     * green/red tool_response based on `ok`. */
    int br = 255, bg = 255, bb = 255;
    const char *fb = TUI_BWHITE;
    if (strcmp(role, "user") == 0) {
        br = 100;
        bg = 200;
        bb = 255;
        fb = TUI_BCYAN;
    } else if (strcmp(role, "assistant") == 0) {
        br = 200;
        bg = 170;
        bb = 255;
        fb = TUI_BMAGENTA;
    } else if (strcmp(role, "tool_call") == 0) {
        br = 255;
        bg = 150;
        bb = 60;
        fb = TUI_BYELLOW;
    } else if (strcmp(role, "tool_response") == 0) {
        if (ok) {
            br = 80;
            bg = 220;
            bb = 120;
            fb = TUI_GREEN;
        } else {
            br = 255;
            bg = 80;
            bb = 80;
            fb = TUI_RED;
        }
    }

    int row = tui_composer_transcript_row();
    if (rgb) {
        if (row > 0)
            fprintf(stderr,
                    "\033[1;%dr\033[%d;1H\033[2K  \033[38;2;%d;%d;%dm▌\033[0m \033[1m%s\033[0m",
                    row, row, br, bg, bb, role);
        else
            fprintf(stderr, "\n  \033[38;2;%d;%d;%dm▌\033[0m \033[1m%s\033[0m", br, bg, bb, role);
    } else {
        if (row > 0)
            fprintf(stderr, "\033[1;%dr\033[%d;1H\033[2K  %s▌%s %s%s%s", row, row, fb, TUI_RESET,
                    TUI_BOLD, role, TUI_RESET);
        else
            fprintf(stderr, "\n  %s▌%s %s%s%s", fb, TUI_RESET, TUI_BOLD, role, TUI_RESET);
    }
    if (trail && trail[0])
        fprintf(stderr, "%s %s%s", TUI_DIM, trail, TUI_RESET);
    fprintf(stderr, "\n");
    fflush(stderr);
}

static void print_user_text_block(const char *text) {
    if (!text || !text[0])
        return;

    tui_term_lock();
    if (pixel_tui_session_active()) {
        pixel_tui_session_add_message(stderr, "USER", text);
        tui_term_unlock();
        return;
    }

    /* Commit submitted input as a real transcript message above the live
     * composer. Park on the last transcript row (not a leading newline): a
     * newline at the pane boundary used to land the USER block inside the
     * input footprint, which the next composer remount then erased. */
    fflush(stderr);
    tui_prepare_external_output_locked();
    print_role_header("user", true, NULL);
    fputs("  ", stderr);
    for (const char *p = text; *p; p++) {
        fputc(*p, stderr);
        if (*p == '\n' && p[1] != '\0')
            fputs("  ", stderr);
    }
    fputc('\n', stderr);
    fflush(stderr);
    tui_term_unlock();
}

static void print_assistant_text_block(const char *text) {
    if (!text || !text[0])
        return;

    tui_term_lock();
    if (!pixel_tui_session_active())
        tui_prepare_external_output_locked();
    print_role_header("assistant", true, NULL);
    if (pixel_tui_session_active()) {
        pixel_tui_session_append_text(stderr, text);
        pixel_tui_session_end_message(stderr);
        tui_term_unlock();
        return;
    }
    fputs("  ", stderr);

    /* This is an atomic completed-message render, not a live partial echo.
     * Disabling the TTY echo pass prevents md_flush() from returning to column
     * zero and dropping the assistant content indent. */
    md_reset(&s_md);
    bool was_tty = s_md.out_is_tty;
    s_md.out_is_tty = false;
    md_feed_str(&s_md, text);
    md_flush(&s_md);
    s_md.out_is_tty = was_tty;
    fprintf(stderr, "\n");
    fflush(stderr);
    tui_term_unlock();
}

static void native_tool_operation_complete(const char *name,
                                           const char *input_json,
                                           bool ok, double elapsed_ms,
                                           const char *result) {
    if (!pixel_tui_session_active()) return;
    uint64_t operation_id =
        pixel_tui_session_tool_begin(stderr, name, input_json);
    pixel_tui_session_tool_end(stderr, operation_id, name, ok,
                               elapsed_ms, result);
}

static void print_cached_tool_result(const char *name, const char *input_json,
                                     bool ok, const char *result, const char *trail) {
    native_tool_operation_complete(name, input_json, ok, 0.0, result);
    if (pixel_tui_session_active())
        return;
    print_role_header("tool_response", ok, trail);
    if (result && result[0]) {
        char *display = presentation_json(result, false);
        const char *shown = display ? display : result;
        const char *nl = strchr(shown, '\n');
        int len = nl ? (int)(nl - shown) : (int)strlen(shown);
        if (len > 80) len = 80;
        if (len > 0)
            fprintf(stderr, "  %s%.*s%s\n", TUI_DIM, len, shown, TUI_RESET);
        free(display);
    }
}

/* Print `▌ tool_call  name(args)` block. */
static void print_tool_start_line(const char *name, const char *input_json) {
    char preview[200];
    extract_tool_preview(name, input_json, preview, sizeof(preview));

    /* The native compositor receives the governed call at the execution gate,
     * where it can retain one row from start through result. Avoid a second
     * model-output row here. ANSI still prints the established call block. */
    if (pixel_tui_session_active())
        return;
    char trail[256];
    if (preview[0])
        snprintf(trail, sizeof(trail), "%s(%s)", name, preview);
    else
        snprintf(trail, sizeof(trail), "%s", name);
    print_role_header("tool_call", true, trail);
}

static void print_tool_result_ex(const char *name, bool ok, const char *result, double elapsed_ms) {
    if (pixel_tui_session_active()) {
        /* tools_execute_for_tier() completed the native operation row with the
         * bounded result preview. Do not duplicate the full result as another
         * transcript message; durable logs and model context keep full text. */
        baseline_log(ok ? "tool_result" : "tool_error", name, result, NULL);
        return;
    }
    char elapsed_str[32] = "";
    if (elapsed_ms > 0) {
        if (elapsed_ms < 1000.0)
            snprintf(elapsed_str, sizeof(elapsed_str), "%.0fms", elapsed_ms);
        else
            snprintf(elapsed_str, sizeof(elapsed_str), "%.1fs", elapsed_ms / 1000.0);
    }

    char size_str[32] = "";
    size_t total = result ? strlen(result) : 0;
    if (total > 1024)
        snprintf(size_str, sizeof(size_str), "%.1fKB", total / 1024.0);

    char trail[256];
    int tpos = snprintf(trail, sizeof(trail), "%s", name);
    if (elapsed_str[0] && tpos < (int)sizeof(trail))
        tpos += snprintf(trail + tpos, sizeof(trail) - tpos, " · %s", elapsed_str);
    if (size_str[0] && tpos < (int)sizeof(trail))
        tpos += snprintf(trail + tpos, sizeof(trail) - tpos, " · %s", size_str);
    print_role_header("tool_response", ok, trail);

    /* Display-art tools (plot) render in full color; otherwise a dim preview
     * of the first ~10 lines / 800 bytes. */
    if (ok && tui_print_tool_art(name, result)) {
        /* full colored art already printed */
    } else if (result && result[0]) {
        char *display = presentation_json(result, false);
        const char *p = display ? display : result;
        bool is_diff = tui_is_diff(p);
        int lines = 0;
        size_t emitted = 0;
        while (*p && lines < 10 && emitted < 800) {
            const char *nl = strchr(p, '\n');
            int len = nl ? (int)(nl - p) : (int)strlen(p);
            if (len > 200)
                len = 200;
            const char *color = is_diff && *p == '+' ? TUI_GREEN :
                                is_diff && *p == '-' ? TUI_RED :
                                is_diff && *p == '@' ? TUI_CYAN : TUI_DIM;
            fprintf(stderr, "  %s%.*s%s\n", color, len, p, TUI_RESET);
            emitted += (size_t)len + 1;
            lines++;
            if (!nl)
                break;
            p = nl + 1;
        }
        if (*p)
            fprintf(stderr, "  %s… (%zu bytes total)%s\n", TUI_DIM, total, TUI_RESET);
        free(display);
    }
    baseline_log(ok ? "tool_result" : "tool_error", name, result, NULL);
}

/* Legacy wrapper for any callers that don't have elapsed info */
static void print_tool_result(const char *name, bool ok, const char *result) {
    print_tool_result_ex(name, ok, result, 0.0);
}

/* Execute a high-confidence read-only capability before handing the result to
 * any reasoning adapter. This is deliberately narrow: tool_assurance.c owns
 * intent classification and only emits preflights with complete arguments.
 * The call still traverses tools_execute_for_tier(), so DSCO's capability,
 * governance, budget, audit, and kill-switch policy remain authoritative. */
static bool agent_tool_assurance_preflight(tool_assurance_t *assurance, conversation_t *conv,
                                           const session_state_t *session,
                                           tool_metrics_t *tool_metrics, const char *trace_id,
                                           const char *parent_span, bool *succeeded) {
    if (succeeded)
        *succeeded = false;
    if (!assurance || !assurance->direct_preflight || !assurance->preferred_tool[0] ||
        !assurance->argument_name[0] || !assurance->argument_value[0] || !conv || !session)
        return false;

    int tool_index = tools_lookup_index(assurance->preferred_tool);
    if (tool_index < 0 || !tools_profile_allows_index(tool_index))
        return false;

    jbuf_t input;
    jbuf_init(&input, 256);
    jbuf_append(&input, "{");
    jbuf_append_json_str(&input, assurance->argument_name);
    jbuf_append(&input, ":");
    jbuf_append_json_str(&input, assurance->argument_value);
    jbuf_append(&input, "}");

    /* retries is per user turn: using it as the call ID duplicated IDs on
     * consecutive weather requests and poisoned the entire tool history. */
    static atomic_ullong assurance_call_serial;
    unsigned long long serial = atomic_fetch_add(&assurance_call_serial, 1) + 1;
    char tool_id[96];
    snprintf(tool_id, sizeof(tool_id), "dsco_assurance_%ld_%lld_%llu",
             (long)getpid(), (long long)time(NULL), serial);
    conv_add_assistant_tool_use(conv, tool_id, assurance->preferred_tool, input.data);
    print_tool_start_line(assurance->preferred_tool, input.data);
    journal_tool_call_record(assurance->preferred_tool, tool_id, input.data);

    char tool_span[37] = "";
    char chron_tool_span[37] = "";
    trace_span_begin(trace_id, assurance->preferred_tool, parent_span, tool_span);
    chronicle_tool_call_start(trace_id, parent_span, assurance->preferred_tool, tool_id,
                              input.data, chron_tool_span);

    char *result = safe_malloc(MAX_TOOL_RESULT);
    result[0] = '\0';
    char validation_error[256];
    double started = now_ms();
    bool ok = tools_validate_input(assurance->preferred_tool, input.data, validation_error,
                                   sizeof(validation_error));
    if (!ok) {
        snprintf(result, MAX_TOOL_RESULT, "%s", validation_error);
    } else {
        tools_set_trace_context(trace_id, parent_span, chron_tool_span,
                                assurance->preferred_tool);
        ok = tools_execute_for_tier(assurance->preferred_tool, input.data,
                                    session_trust_tier_to_string(session->trust_tier), result,
                                    MAX_TOOL_RESULT);
        tools_clear_trace_context();
    }
    double elapsed = (now_ms() - started) * 1000.0;
    dsco_strip_terminal_controls_inplace(result);
    conv_add_tool_result_named(conv, tool_id, assurance->preferred_tool, result, !ok);
    tool_assurance_note_preflight(assurance, ok);
    print_tool_result_ex(assurance->preferred_tool, ok, result, elapsed);
    pthread_mutex_lock(&g_locks.metrics_lock);
    tool_metrics_record(tool_metrics, assurance->preferred_tool, ok, elapsed);
    pthread_mutex_unlock(&g_locks.metrics_lock);
    trace_span_end(tool_span, ok ? "ok" : "error", NULL);
    chronicle_tool_call_end(trace_id, chron_tool_span, assurance->preferred_tool, result, ok,
                            false, elapsed);
    journal_tool_result_record(assurance->preferred_tool, tool_id, ok, false, elapsed, result);
    baseline_log("tool_assurance", ok ? "preflight_ok" : "preflight_error",
                 assurance->preferred_tool, NULL);
    if (succeeded)
        *succeeded = ok;
    free(result);
    jbuf_free(&input);
    return true;
}


static bool input_is_local_usage_question(const char *input) {
    if (!input || !input[0] || input[0] == '/')
        return false;

    char buf[512];
    size_t n = strlen(input);
    if (n >= sizeof(buf))
        n = sizeof(buf) - 1;
    for (size_t i = 0; i < n; i++)
        buf[i] = (char)tolower((unsigned char)input[i]);
    buf[n] = '\0';

    bool asks_usage = strstr(buf, "cost") || strstr(buf, "spend") || strstr(buf, "price") ||
                      strstr(buf, "usage") || strstr(buf, "token");
    if (!asks_usage)
        return false;

    return strstr(buf, "generation") || strstr(buf, "response") || strstr(buf, "last turn") ||
           strstr(buf, "last message") || strstr(buf, "just now") || strstr(buf, "that one") ||
           strstr(buf, "that cost") || strstr(buf, "session cost");
}

static void print_local_usage_answer(const session_state_t *session, const usage_t *last_usage,
                                     bool have_last_usage, double last_cost_usd,
                                     bool last_cost_known, bool last_cost_included,
                                     const char *last_cost_basis,
                                     const char *last_model,
                                     const char *last_provider) {
    print_role_header("assistant", true, NULL);
    if (!have_last_usage) {
        fprintf(stderr, "  No generation has completed in this session yet.\n");
        return;
    }

    fprintf(stderr, "  Last generation: ");
    if (last_cost_known)
        fprintf(stderr, "$%.4f (%s)", last_cost_usd, last_cost_basis);
    else
        fprintf(stderr, "cost unknown locally");
    if (last_cost_included) fprintf(stderr, " (subscription; inference value retained)");
    fprintf(stderr, "  model=%s  provider=%s  in=%d out=%d",
            last_model && last_model[0] ? last_model : "?",
            last_provider && last_provider[0] ? last_provider : "?",
            last_usage ? last_usage->input_tokens : 0, last_usage ? last_usage->output_tokens : 0);
    if (last_usage && last_usage->cache_read_input_tokens > 0)
        fprintf(stderr, " cache-read=%d", last_usage->cache_read_input_tokens);
    if (last_usage && last_usage->cache_creation_input_tokens > 0)
        fprintf(stderr, " cache-write=%d", last_usage->cache_creation_input_tokens);
    if (usage_cache_denominator(last_usage) > 0) {
        fprintf(stderr, " cache-hit=%.1f%%", usage_cache_hit_ratio(last_usage) * 100.0);
        fprintf(stderr, " cache-status=%s", cache_status_label(last_model, last_usage, session));
    }
    fprintf(stderr, "\n");

    if (!last_cost_known)
        fprintf(stderr, "  Note: provider did not report cost and local PAYG pricing is unset.\n");
    if (session) {
        fprintf(stderr, "  Session accounted value: $%.4f across %d attempts; %d unpriced.\n",
                session_cost(session), session->turn_count, session->unpriced_response_count);
        fprintf(stderr, "  Provider-reported: ");
        if (session->provider_cost_samples)
            fprintf(stderr, "$%.4f", session->total_provider_reported_cost_usd);
        else fprintf(stderr, "unknown");
        fprintf(stderr, "; reference estimates: ");
        if (session->estimated_cost_samples)
            fprintf(stderr, "$%.4f", session->total_estimated_inference_cost_usd);
        else fprintf(stderr, "unknown");
        fprintf(stderr, " (not added together).\n");
    }
}

/* Per-turn usage/telemetry footers are diagnostic output, not conversation.
 * 2026-09-12 (Arthur): off by default; opt in with DSCO_SHOW_TURN_STATS=1.
 * /status, /telemetry, /perf and the status bar still report all of it on
 * demand, and the accounting itself is unchanged — only the printing stops. */
static bool show_turn_stats(void) {
    if (pixel_tui_session_active())
        return false;
    const char *env = getenv("DSCO_SHOW_TURN_STATS");
    return env && *env && strcmp(env, "0") != 0;
}

static void print_usage_ex(usage_t *u, const char *model, session_state_t *session,
                           double turn_cost, bool cost_known, bool subscription_included,
                           const char *cost_basis) {
    bool truecolor = tui_supports_truecolor();
    const tui_glyphs_t *gl = tui_glyph();

    if (truecolor) {
        tui_rgb_t dim_c = tui_hsv_to_rgb(220.0f, 0.10f, 0.45f);
        tui_rgb_t in_c = tui_hsv_to_rgb(210.0f, 0.30f, 0.60f);
        tui_rgb_t out_c = tui_hsv_to_rgb(160.0f, 0.30f, 0.60f);

        fprintf(stderr, "  \033[38;2;%d;%d;%dm[", dim_c.r, dim_c.g, dim_c.b);
        fprintf(stderr, "\033[38;2;%d;%d;%dmin:%d", in_c.r, in_c.g, in_c.b, u->input_tokens);
        fprintf(stderr, " \033[38;2;%d;%d;%dmout:%d", out_c.r, out_c.g, out_c.b, u->output_tokens);

        if (u->cache_read_input_tokens > 0) {
            tui_rgb_t cr = tui_hsv_to_rgb(120.0f, 0.25f, 0.55f);
            fprintf(stderr, " \033[38;2;%d;%d;%dm%scache-read:%d", cr.r, cr.g, cr.b,
                    gl->icon_lightning, u->cache_read_input_tokens);
        }
        if (u->cache_creation_input_tokens > 0) {
            tui_rgb_t cw = tui_hsv_to_rgb(40.0f, 0.30f, 0.60f);
            fprintf(stderr, " \033[38;2;%d;%d;%dmcache-write:%d", cw.r, cw.g, cw.b,
                    u->cache_creation_input_tokens);
        }
        if (usage_cache_denominator(u) > 0) {
            tui_rgb_t hit_c = tui_hsv_to_rgb(180.0f, 0.22f, 0.62f);
            fprintf(stderr, " \033[38;2;%d;%d;%dmhit:%.0f%%", hit_c.r, hit_c.g, hit_c.b,
                    usage_cache_hit_ratio(u) * 100.0);
            fprintf(stderr, " \033[38;2;%d;%d;%dmcache:%s", hit_c.r, hit_c.g, hit_c.b,
                    cache_status_label(model, u, session));
        }

        if (subscription_included) {
            fprintf(stderr, " \033[38;2;90;180;130msubscription");
        }
        if (cost_known) {
            /* Cost color: green cheap → yellow → red expensive */
            float cost_hue = turn_cost < 0.01 ? 120.0f
                             : turn_cost < 0.10
                                 ? 120.0f - (float)((turn_cost - 0.01) / 0.09) * 60.0f
                             : turn_cost < 1.00 ? 60.0f - (float)((turn_cost - 0.10) / 0.90) * 60.0f
                                                : 0.0f;
            tui_rgb_t cost_c = tui_hsv_to_rgb(cost_hue, 0.45f, 0.75f);
            fprintf(stderr, " \033[38;2;%d;%d;%dm%s$%.4f %s", cost_c.r, cost_c.g, cost_c.b,
                    gl->icon_money, turn_cost, cost_basis);
            if (session) {
                double total = session_cost(session);
                tui_rgb_t tot_c = tui_hsv_to_rgb(220.0f, 0.10f, 0.50f);
                fprintf(stderr, " \033[38;2;%d;%d;%dm(accounted: $%.4f)", tot_c.r, tot_c.g, tot_c.b,
                        total);
            }
        } else fprintf(stderr, " cost:unknown (receipt retained)");
        if (session && session->unpriced_response_count > 0)
            fprintf(stderr, " unpriced:%d", session->unpriced_response_count);
        fprintf(stderr, "\033[38;2;%d;%d;%dm]\033[0m\n", dim_c.r, dim_c.g, dim_c.b);
    } else {
        fprintf(stderr, "%s  [in:%d out:%d", TUI_DIM, u->input_tokens, u->output_tokens);
        if (u->cache_read_input_tokens > 0)
            fprintf(stderr, " cache-read:%d", u->cache_read_input_tokens);
        if (u->cache_creation_input_tokens > 0)
            fprintf(stderr, " cache-write:%d", u->cache_creation_input_tokens);
        if (usage_cache_denominator(u) > 0) {
            fprintf(stderr, " hit:%.0f%%", usage_cache_hit_ratio(u) * 100.0);
            fprintf(stderr, " cache:%s", cache_status_label(model, u, session));
        }
        if (subscription_included) {
            fprintf(stderr, " subscription");
        }
        if (cost_known) {
            fprintf(stderr, " $%.4f %s", turn_cost, cost_basis);
            if (session) {
                double total = session_cost(session);
                fprintf(stderr, " (accounted: $%.4f)", total);
            }
        } else fprintf(stderr, " cost:unknown (receipt retained)");
        if (session && session->unpriced_response_count > 0)
            fprintf(stderr, " unpriced:%d", session->unpriced_response_count);
        fprintf(stderr, "]%s\n", TUI_RESET);
    }
}

/* ── Read input line (readline or fgets) ───────────────────────────────── */

static void park_transcript_cursor_after_pane(void) {
    /* Persistent pane: tui_composer_read leaves the command deck mounted and
     * parks the cursor in the transcript scroll region above it. The labeled
     * USER message is committed by print_user_text_block. */
    tui_prepare_external_output();
}

static bool interactive_composer_enabled(void) {
    /* The cursor-addressed composer is the default interactive experience
     * (matches the persistent-pane path). It can be opted OUT for terminals
     * where repainting the box on every keypress churns earlier scrollback by
     * setting DSCO_TUI_COMPOSER=0. Unset/empty ⇒ enabled. */
    const char *v = getenv("DSCO_TUI_COMPOSER");
    if (!v || !v[0])
        return true;
    return !(v[0] == '0' || strcasecmp(v, "false") == 0 || strcasecmp(v, "no") == 0 ||
             strcasecmp(v, "off") == 0);
}

#ifdef HAVE_READLINE
static int dsco_transcript_key(int count, int key) {
    (void)count; (void)key;
    transcript_view_show(g_autosave_conv);
    rl_on_new_line(); rl_redisplay();
    return 0;
}
#endif

static char *read_input_line_prompt(char *buf, size_t buf_sz, const char *prompt) {
    const char *p = prompt ? prompt : "\033[1m\033[95m\xe2\x9d\xaf\033[0m ";

    /* Surface any background agents that finished since the last prompt. */
    drain_pet_notifications(g_winch_sb);

    /* The cursor-addressed composer is on by default; opt out with
     * DSCO_TUI_COMPOSER=0 if its per-keystroke repaint churns scrollback. */
    if (interactive_composer_enabled() && g_winch_sb && g_winch_sb->visible) {
        /* Feed the composer's live slash-command dropdown once. s_slash_commands
         * shares tui_cmd_entry_t's {name, desc} layout, so it registers directly. */
        static bool slash_registered = false;
        if (!slash_registered) {
            tui_composer_set_slash_commands((const tui_cmd_entry_t *)s_slash_commands,
                                            slash_commands_count());
            slash_registered = true;
        }
        tui_composer_set_transcript_hook(transcript_view_show, g_autosave_conv);
        char *r = tui_composer_read(g_winch_sb, p, buf, buf_sz);
        tui_composer_set_transcript_hook(NULL, NULL);
        if (!r)
            return NULL;
#ifdef HAVE_READLINE
        if (buf[0]) {
            HIST_ENTRY *prev = history_get(where_history());
            if (!prev || strcmp(prev->line, buf) != 0)
                add_history(buf);
        }
#endif
        /* The command deck stays mounted across submit. The labeled USER
         * message is committed below into the transcript scroll region. */
        park_transcript_cursor_after_pane();
        return buf;
    }

#ifdef HAVE_READLINE
    char *line = readline(p);
    if (!line)
        return NULL;
    if (line[0]) {
        HIST_ENTRY *prev = history_get(where_history());
        if (!prev || strcmp(prev->line, line) != 0)
            add_history(line);
    }
    snprintf(buf, buf_sz, "%s", line);
    free(line);
    return buf;
#else
    fprintf(stderr, "%s", p);
    fflush(stderr);
    if (!fgets(buf, (int)buf_sz, stdin)) {
        if (ferror(stdin) && errno == EINTR) {
            clearerr(stdin);
            return buf; /* will be empty, caller handles */
        }
        return NULL;
    }
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] != '\n') {
        int ch;
        while ((ch = fgetc(stdin)) != EOF && ch != '\n')
            ;
    }
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        buf[--len] = '\0';
    return buf;
#endif
}

/* ── Main agent loop ───────────────────────────────────────────────────── */

/* stderr is the TUI surface; the native compositor owns its own transcript
 * and suppresses captured stderr. Put the same complete stamp in both. */
static void agent_critical_stamp(const char *reason, const char *impact,
                                 const char *next_step) {
    critical_stamp_print(stderr, reason, impact, next_step);
    if (pixel_tui_session_active()) {
        char stamp[1024];
        critical_stamp_format(stamp, sizeof(stamp), reason, impact, next_step);
        pixel_tui_session_add_message(stderr, "ERROR", stamp);
    }
}

bool agent_run(const char *api_key, const char *model, const char *topology_name,
               bool topology_auto, const char *provider_override) {
    bool user_exit_requested = false;
    atomic_store(&g_voice_realtime_activation, 0);
    g_provider_override_name = provider_override;
    /* Capture the pristine cooked tty state BEFORE any raw-mode switch, so every
       restore path (atexit, signals, composer death) can hand the terminal back
       to the shell in line-discipline mode. */
    terminal_capture_original();
    /* Register terminal reset FIRST — ensures scroll region, bracketed paste,
       and SGR attrs are cleaned up on ANY exit path through exit(). */
    atexit(terminal_reset_atexit);

    struct sigaction sa_int;
    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_handler = sigint_handler;
    sigemptyset(&sa_int.sa_mask);
    sigaction(SIGINT, &sa_int, NULL);

    struct sigaction sa_tstp;
    memset(&sa_tstp, 0, sizeof(sa_tstp));
    sa_tstp.sa_handler = sigtstp_handler;
    sigemptyset(&sa_tstp.sa_mask);
    sigaction(SIGTSTP, &sa_tstp, NULL);

    /* Auto-save on SIGTERM/SIGHUP */
    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = sigterm_autosave;
    sigemptyset(&sa_term.sa_mask);
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGHUP, &sa_term, NULL);

    tools_init();
    plan_engine_init();
    tools_hint_init();
    tools_cooc_load();
    dsco_locks_init(&g_locks);
    /* Initialize the model router: scoring weights + mutex. Policy defaults
     * to fixed (no auto-switching); DSCO_ROUTER_POLICY or /router selects
     * cost/latency/quality/balanced/adaptive. Without this call the router
     * ran zero-initialized — unset weights and an uninitialized mutex — so
     * adaptive routing could never engage. */
    router_init(&g_router, router_policy_parse(getenv("DSCO_ROUTER_POLICY")));
    /* Load agent profiles and re-apply active filter if set */
    agent_profiles_init();
    if (agent_profile_active_name()) {
        tools_set_profile_filter(agent_profile_tool_allowed);
    }
    md_init(&s_md, stderr);

    /* Initialize 40 UI features */
    tui_features_init(&g_features);
    g_tui_features = &g_features;
    tui_cadence_init(&s_cadence, cadence_flush_to_md, &s_md);
    tui_word_counter_init(&s_word_counter);
    tui_thinking_init(&s_thinking);
    tui_flame_init(&s_flame);
    tui_dag_init(&s_dag);
    tui_branch_init(&s_branch);
    tui_citation_init(&s_citations);
    tui_throughput_init(&s_throughput);
    tui_ghost_init(&s_ghost);
    memset(&s_last_latency, 0, sizeof(s_last_latency));
    /* F29: Adaptive theme detection */
    tui_apply_theme(tui_detect_theme());

    /* MCP servers connect in the background after the input panel is up
     * (see mcp_bg_init_start below). Connecting synchronously here would
     * block the prompt for seconds — especially for HTTP servers like Modal
     * that cold-start on first request. Discovered tools register
     * progressively; the LLM picks up whatever is registered at request-
     * build time. */

    /* Rate limiter: 5 requests/second burst, 1/second sustained */
    rate_limiter_t rate_limiter;
    rate_limiter_init(&rate_limiter, 5.0, 1.0);

    /* Per-tool metrics */
    tool_metrics_t tool_metrics;
    tool_metrics_init(&tool_metrics);

    /* Tool result cache */
    tool_cache_t tool_cache;
    tool_cache_init(&tool_cache);

    /* Multi-tier compaction config + post-compact file restoration */
    compact_config_t compact_cfg;
    compact_config_init(&compact_cfg);
    post_compact_restore_t file_restore;
    post_compact_restore_init(&file_restore);

    /* ── Output serialization & animation clock ─────────────────────── */
    /* All TUI writes route through g_outq; a single render thread
     * drains on 16ms ticks, preventing race conditions between
     * heartbeat, md_feed, ESC poller, and the main agent loop. */
    static tui_output_queue_t s_outq;
    tui_outq_init(&s_outq, stderr);
    g_outq = &s_outq;

    static tui_anim_clock_t s_anim_clock;
    tui_anim_clock_init(&s_anim_clock, 16);
    g_anim_clock = &s_anim_clock;

    /* Streaming FSM replaces ad-hoc boolean flags.
     * Uses the file-scope s_streaming_fsm so callbacks can access it. */
    tui_streaming_fsm_create(&s_streaming_fsm, NULL);

    /* Patch in rendering callbacks — defined in agent.c where they have
     * access to s_thinking, s_md, s_word_counter, g_features etc. */
    s_streaming_fsm.states[TUI_STREAM_ST_THINKING].on_enter = fsm_thinking_enter;
    s_streaming_fsm.states[TUI_STREAM_ST_THINKING].on_exit = fsm_thinking_exit;
    s_streaming_fsm.states[TUI_STREAM_ST_TEXT].on_enter = fsm_text_enter;
    s_streaming_fsm.states[TUI_STREAM_ST_TEXT].on_exit = fsm_text_exit;
    s_streaming_fsm.states[TUI_STREAM_ST_TOOL_PENDING].on_enter = fsm_tool_pending_enter;

    /* Set terminal title */
    tui_set_title_fmt("dsco · %s", model);

#ifdef HAVE_READLINE
    rl_attempted_completion_function = command_completion;
    /* command_completion_display is void(char**,int,int). Cast to the hook
     * field's own type via typeof — portable across readline builds that name
     * it rl_compdisp_func_t* vs libedit VFunction* vs a bare pointer. */
    rl_completion_display_matches_hook =
        (typeof(rl_completion_display_matches_hook))command_completion_display;
    rl_bind_key('/', slash_completion_key);
    rl_bind_key(0x14, dsco_transcript_key);
    rl_bind_key('\f', dsco_clear_screen); /* Ctrl+L clears screen */
    rl_basic_word_break_characters = " \t\n";
    /* Load persisted history */
    {
        const char *home = getenv("HOME");
        if (home) {
            char hist_path[560];
            snprintf(hist_path, sizeof(hist_path), "%s/.dsco/history", home);
            read_history(hist_path);
        }
    }
    stifle_history(1000);
#endif

    conversation_t conv;
    conv_init(&conv);
    g_autosave_conv = &conv;
    atexit(exit_autosave_handler);

    /* Session state */
    session_state_t session;
    session_state_init_for_provider(&session, model, provider_override);
    /* Main's explicit model choice remains a lock in Jev interactive mode.
     * /route unlock may deliberately clear it later in this session. */
    if (g_router.policy == ROUTER_POLICY_JEV) {
        const char *explicit_model = getenv("DSCO_MODEL");
        if (explicit_model && explicit_model[0]) session.model_locked = true;
        for (int ai = 1; ai < g_launch_argc; ai++)
            if (!strcmp(g_launch_argv[ai], "-m") || !strcmp(g_launch_argv[ai], "--model"))
                session.model_locked = true;
    }

    goal_bootstrap_from_env(&session);
    setenv("DSCO_TRUST_TIER", session_trust_tier_to_string(session.trust_tier), 1);
    if (topology_name && topology_name[0]) {
        const topology_t *cli_topology = topology_find(topology_name);
        if (cli_topology) {
            snprintf(session.active_topology, sizeof(session.active_topology), "%s",
                     cli_topology->name);
        } else {
            fprintf(stderr, "  %swarning:%s unknown topology '%s'\n", TUI_BYELLOW, TUI_RESET,
                    topology_name);
        }
    }
    session.topology_auto = topology_auto;
    g_autosave_session = &session;

    /* Warm the durable provider pool: keeps the core subscriptions (Anthropic,
     * OpenAI/ChatGPT, Sakana/Fugu) "up" with persistent transport + resolved
     * credentials so provider switches don't rebuild connections. */
    provider_pool_init(api_key);

    /* Initialize provider based on model */
    ensure_provider(&session, api_key);
    tools_set_runtime_api_key(api_key);
    tools_set_runtime_model(session.model);
    tools_set_context_window(session.context_window);

    char input_buf[MAX_INPUT_LINE];
    char last_user_input[MAX_INPUT_LINE] = {0}; /* for /retry */
    int last_input_tokens = 0;
    usage_t last_turn_usage = {0};
    double last_turn_cost_usd = 0.0;
    bool last_turn_cost_known = false;
    bool last_turn_cost_included = false;
    const char *last_turn_cost_basis = "unknown";
    char last_turn_model[128] = "";
    char last_turn_provider[64] = "";
    bool have_last_turn_usage = false;
    int consecutive_tool_failures = 0; /* for router failure escalation */
    bool fallback_user_configured = false;
    if (provider_continuity_enabled()) refresh_default_fallbacks_for_model(&session);

    /* Pareto-frontier efficiency ledger: decomposes each turn's spend into
     * productive cost + waste channels (cache misses, retries, duplicates,
     * unproductive reasoning, context drag). /pareto renders it; the verdict
     * fires a one-line warning when marginal cost rises while tool success
     * falls — i.e. when more spend stops buying more progress. */
    frontier_ledger_t frontier;
    frontier_init(&frontier);
    /* Register executive_decision with live hooks into this session. */
    executive_wire_session(&session, &frontier);
    strategy_hooks_t strategy_hooks = { .frontier_snapshot = exec_hook_frontier, .audit = exec_hook_audit };
    strategy_set_hooks(&strategy_hooks);
    strategy_reset();
    strategy_register_tool();
    /* Duplicate tool-call detector: FNV signature of tool+input per call. */
#define FRONTIER_SIG_MAX 512
    unsigned long long frontier_sigs[FRONTIER_SIG_MAX];
    int frontier_sig_count = 0;
    int prev_metric_calls = 0, prev_metric_failures = 0;

    /* Command aliases: /alias <name> <expansion> */
#define MAX_ALIASES 32
    command_alias_t *aliases = safe_malloc(MAX_ALIASES * sizeof(*aliases));
    memset(aliases, 0, MAX_ALIASES * sizeof(*aliases));
    int alias_count = 0;

    int tool_count;
    tools_get_all(&tool_count);
    int external_tool_count = tools_external_count();
    tool_count += external_tool_count; /* include MCP tools */
    int core_count = tools_get_core_count() + external_tool_count;
    int display_core = g_cheap_mode ? TOOL_REG_ALWAYS : core_count;

    /* Auto-resume if supervisor set DSCO_RESUME_AFTER_CRASH=1
     * (fires on crash, OOM kill, or pre-emption restart). */
    {
        const char *resume = getenv("DSCO_RESUME_AFTER_CRASH");
        const char *home = getenv("HOME");
        char autosave_path[560];
        autosave_path[0] = '\0';
        if (home)
            snprintf(autosave_path, sizeof(autosave_path), "%s/.dsco/sessions/_autosave.json",
                     home);
        if (resume && resume[0] == '1' && autosave_path[0] && access(autosave_path, R_OK) == 0) {
            fprintf(stderr, "  %s[supervisor] session crashed, resuming...%s\n", TUI_DIM,
                    TUI_RESET);
            /* Write a startup command file the REPL will consume on first turn */
            {
                char startup_f[512];
                const char *h2 = getenv("HOME");
                if (h2) {
                    snprintf(startup_f, sizeof(startup_f), "%s/.dsco/sessions/_startup_cmd", h2);
                    int sfd = open(startup_f, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                    FILE *sf = sfd >= 0 ? fdopen(sfd, "w") : NULL;
                    if (sf) {
                        fputs("/load _autosave", sf);
                        fclose(sf);
                    } else if (sfd >= 0)
                        close(sfd);
                }
            }
            unsetenv("DSCO_RESUME_AFTER_CRASH");
        } else if (autosave_path[0] && access(autosave_path, R_OK) == 0) {
            fprintf(stderr, "  %sautosave found. /load _autosave to resume%s\n", TUI_DIM,
                    TUI_RESET);
        }
    }

    /* Initialize cost budgets from env vars */
    init_cost_budgets();
    double session_budget_started_at = now_ms();

    /* Kitty gets a full alternate-screen pixel workspace. Other terminals
     * retain the established animated cell banner and transcript path. */
    bool pixel_session = pixel_tui_session_begin(stderr, session.model);
    if (!pixel_session) {
        tui_welcome(session.model, display_core, tool_count, DSCO_VERSION);
    } else {
        char native_ready[320];
        snprintf(native_ready, sizeof(native_ready),
                 "NATIVE KITTY WORKSPACE ONLINE / %s / %d TOOLS / TYPE A MESSAGE OR /HELP",
                 session.model, tool_count);
        pixel_tui_session_add_message(stderr, "SYSTEM", native_ready);
    }

    if (g_cheap_mode) {
        fprintf(stderr,
                "  %s⚡ cheap mode%s — %d/%d tools active, discover_tools + load_tools to page in "
                "more\n",
                TUI_BYELLOW, TUI_RESET, TOOL_REG_ALWAYS, tool_count);
    }

    /* Only the cell fallback writes box characters; native mode composes a
     * structured pixel card in the transcript instead of recapturing ASCII. */
    if (!pixel_session) {
        /* Active feature count */
        int active_features = 0;
        const bool *flags = (const bool *)&g_features;
        for (int fi = 0; fi < TUI_FEATURE_COUNT; fi++)
            if (flags[fi])
                active_features++;

        /* Current git branch (F19) */
        char branch[128] = "";
        if (g_features.branch_indicator) {
            FILE *gf = popen("git rev-parse --abbrev-ref HEAD 2>/dev/null", "r");
            if (gf) {
                if (fgets(branch, sizeof(branch), gf)) {
                    size_t bl = strlen(branch);
                    if (bl > 0 && branch[bl - 1] == '\n')
                        branch[bl - 1] = '\0';
                }
                pclose(gf);
            }
        }

        const tui_glyphs_t *gl = tui_glyph();
        const char *ACCENT = "\033[38;5;140m"; /* soft violet — matches the banner gradient */
        const char *KEY = "\033[38;5;244m";    /* muted key labels */
        const char *bfull = (gl->block_full && gl->block_full[0]) ? gl->block_full : "#";
        const char *blight = (gl->block_light && gl->block_light[0]) ? gl->block_light : "-";
        const char *vbar = "\342\224\202"; /* │ */
        int rule_w = tui_term_width() - 4;
        if (rule_w > 62)
            rule_w = 62;
        if (rule_w < 26)
            rule_w = 26;

        /* Top rule: ╭─ session ─────… */
        fprintf(stderr, "\n  %s\342\225\255\342\224\200%s %ssession%s %s", ACCENT, TUI_RESET,
                TUI_BOLD, TUI_RESET, ACCENT);
        for (int i = 0; i < rule_w - 11; i++)
            fputs("\342\224\200", stderr);
        fprintf(stderr, "%s\n", TUI_RESET);

        /* Feature meter row */
        int meter = 14;
        int fill = TUI_FEATURE_COUNT
                       ? (active_features * meter + TUI_FEATURE_COUNT / 2) / TUI_FEATURE_COUNT
                       : 0;
        if (fill > meter)
            fill = meter;
        fprintf(stderr, "  %s%s%s  %sfeatures%s  %s", ACCENT, vbar, TUI_RESET, KEY, TUI_RESET,
                TUI_BGREEN);
        for (int i = 0; i < fill; i++)
            fputs(bfull, stderr);
        fprintf(stderr, "%s", TUI_DIM);
        for (int i = fill; i < meter; i++)
            fputs(blight, stderr);
        fprintf(stderr, "%s  %s%d%s%s/%d%s\n", TUI_RESET, TUI_BOLD, active_features, TUI_RESET,
                TUI_DIM, TUI_FEATURE_COUNT, TUI_RESET);

        /* Trust + branch row */
        const char *trust = session_trust_tier_to_string(session.trust_tier);
        const char *tcolor = TUI_BGREEN;
        if (trust && (strstr(trust, "untrust") || strstr(trust, "ungovern") ||
                      strstr(trust, "disabled")))
            tcolor = TUI_BYELLOW;
        fprintf(stderr, "  %s%s%s  %strust%s     %s%s%s", ACCENT, vbar, TUI_RESET, KEY, TUI_RESET,
                tcolor, trust ? trust : "unknown", TUI_RESET);
        if (branch[0])
            fprintf(stderr, "   %s%s%s %s%s%s", KEY, gl->icon_git ? gl->icon_git : "\342\216\207",
                    TUI_RESET, TUI_BMAGENTA, branch, TUI_RESET);
        fprintf(stderr, "\n");

        /* Topology row (only when configured) */
        if (session.active_topology[0])
            fprintf(stderr, "  %s%s%s  %stopology%s  %s%s%s\n", ACCENT, vbar, TUI_RESET, KEY,
                    TUI_RESET, TUI_BCYAN, session.active_topology, TUI_RESET);
        else if (session.topology_auto)
            fprintf(stderr, "  %s%s%s  %stopology%s  %sauto%s\n", ACCENT, vbar, TUI_RESET, KEY,
                    TUI_RESET, TUI_DIM, TUI_RESET);

        /* Budget row — today's spend and any caps, colored by headroom */
        double daily = baseline_daily_cost();
        const char *mcol = (g_cost_budget > 0 && daily >= g_cost_budget * 0.8) ? TUI_BYELLOW
                                                                               : TUI_BGREEN;
        fprintf(stderr, "  %s%s%s  %sbudget%s    %s$%.2f%s %stoday%s", ACCENT, vbar, TUI_RESET, KEY,
                TUI_RESET, mcol, daily, TUI_RESET, TUI_DIM, TUI_RESET);
        if (g_cost_budget > 0)
            fprintf(stderr, "  %s\302\267%s  $%.2f %ssession%s", TUI_DIM, TUI_RESET, g_cost_budget,
                    TUI_DIM, TUI_RESET);
        if (g_daily_budget > 0)
            fprintf(stderr, "  %s\302\267%s  $%.2f %sdaily%s", TUI_DIM, TUI_RESET, g_daily_budget,
                    TUI_DIM, TUI_RESET);
        fprintf(stderr, "\n");

        /* Bottom rule */
        fprintf(stderr, "  %s\342\225\260", ACCENT);
        for (int i = 0; i < rule_w - 1; i++)
            fputs("\342\224\200", stderr);
        fprintf(stderr, "%s\n", TUI_RESET);
    } else {
        int active_features = 0;
        const bool *flags = (const bool *)&g_features;
        for (int fi = 0; fi < TUI_FEATURE_COUNT; fi++)
            if (flags[fi]) active_features++;
        char branch[128] = "", card[512];
        if (g_features.branch_indicator) {
            FILE *gf = popen("git rev-parse --abbrev-ref HEAD 2>/dev/null", "r");
            if (gf) {
                if (fgets(branch, sizeof(branch), gf))
                    branch[strcspn(branch, "\n")] = '\0';
                pclose(gf);
            }
        }
        if (native_startup_card_format(card, sizeof(card), active_features,
                                       TUI_FEATURE_COUNT,
                                       session_trust_tier_to_string(session.trust_tier),
                                       branch, baseline_daily_cost(),
                                       g_cost_budget, g_daily_budget))
            pixel_tui_session_add_message(stderr, "SESSION", card);
    }

    /* Initialize status bar */
    tui_status_bar_t status_bar;
    tui_status_bar_init(&status_bar, session.model);
    update_budget_hud(&status_bar, &session, session_budget_started_at);
    /* Always show clock in the persistent pane (it's the right-cluster anchor). */
    tui_status_bar_set_clock(&status_bar, true);

    /* Enable persistent bottom pane in interactive TTY sessions only.
     * Set DSCO_NO_PANE=1 to disable for plain logging. */
    bool enable_pane = isatty(STDIN_FILENO) && (isatty(STDERR_FILENO) || pixel_session);
    const char *no_pane = getenv("DSCO_NO_PANE");
    if (no_pane && (no_pane[0] == '1' || no_pane[0] == 't' || no_pane[0] == 'T'))
        enable_pane = false;
    if (enable_pane) {
        tui_status_bar_enable(&status_bar);
        /* Permanent bottom panel: the composer renders just-in-time on first
         * input, then stays mounted across agent/tool execution with the
         * transcript scroll region clamped above it. Welcome banner and
         * startup notes still print normally before first render. */
    }
    followup_queue_t followup_queue;
    followup_queue_init(&followup_queue);
    tui_composer_clear_retained_draft();
    tui_composer_set_action_wakeup(true);
    if (g_initial_voice) {
        g_initial_voice = false;
        if (voice_start_native(&status_bar))
            baseline_log("command", "--hands-free", "native voice started", NULL);
    }

    /* SIGWINCH handler for terminal resize. Deliberately NOT SA_RESTART: on
     * macOS/BSD, SA_RESTART causes an interrupted select(2) to be silently
     * re-armed with a fresh timeout instead of returning EINTR. A live OS
     * window resize (dragging, or the green-button zoom animation) delivers
     * a burst of SIGWINCH signals every animation frame; with SA_RESTART set,
     * each one re-armed the composer's 200ms select() before it could expire,
     * starving the resize-detection check at the top of the read loop
     * (tui.c tui_composer_read) for as long as the resize kept animating —
     * during which the newly exposed window area stayed on Kitty's raw,
     * uncomposited backing store (visible as bleed-through / a flat fill)
     * instead of the compositor's opaque frame. Without SA_RESTART, select()
     * returns EINTR on every SIGWINCH, so the loop re-checks geometry and
     * calls pixel_tui_session_refresh() immediately on each resize step. */
    g_winch_sb = &status_bar;
    g_autonomy_sb = &status_bar;
    struct sigaction sa_winch;
    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = sigwinch_handler;
    sigemptyset(&sa_winch.sa_mask);
    sa_winch.sa_flags = 0;
    sigaction(SIGWINCH, &sa_winch, NULL);

    /* Budget summary is now shown inline in the session card above. */

    fprintf(stderr,
            "  %stype a message%s  %s\302\267%s  %s/help%s%s for commands%s  %s\302\267%s  "
            "%squit%s%s to exit%s\n",
            TUI_RESET, TUI_RESET, TUI_DIM, TUI_RESET, TUI_BCYAN, TUI_RESET, TUI_DIM, TUI_RESET,
            TUI_DIM, TUI_RESET, TUI_BCYAN, TUI_RESET, TUI_DIM, TUI_RESET);

    /* Kick off MCP server discovery in the background. The input panel is now
     * up; mcp_init's HTTP roundtrips run on a worker so the user can start
     * typing immediately. A panel notification fires when discovery
     * completes. DSCO_MCP_SYNC is supported only for piped/scripted input;
     * an inherited setting must never block an interactive terminal. */
    {
        const char *sync_env = getenv("DSCO_MCP_SYNC");
        bool sync_mcp =
            !isatty(STDIN_FILENO) && sync_env &&
            (sync_env[0] == '1' || sync_env[0] == 't' || sync_env[0] == 'T');
        if (sync_mcp) {
            mcp_cancel_reset();
            int n = mcp_init(&g_mcp);
            if (n > 0)
                mcp_register_discovered_tools(&g_mcp);
            if (g_mcp.tool_count > 0) {
                fprintf(stderr, "  %smcp: %d tools registered%s\n", TUI_DIM, g_mcp.tool_count,
                        TUI_RESET);
            }
        } else {
            mcp_bg_init_start(enable_pane ? &status_bar : NULL);
        }
    }

    bool startup_consumed = false;
    bool banner_settled = false;
    bool goal_autorun_pending =
        goal_is_active(&session) && !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
    while (1) {
        bool retrying_user_turn = false;
        bool synthetic_goal_turn = false;
        handle_pending_winch();
        g_interrupted = 0;
        g_escape_state = ESC_RUNNING;
        output_guard_reset();
        terminal_input_echo_restore();
        tui_term_lock();
        pixel_tui_session_set_state(stderr, PIXEL_TUI_IDLE);
        pixel_tui_session_set_turn(stderr, session.user_turn_count);
        tui_term_unlock();

        /* Build dynamic prompt: [turn N] model · $cost · context% ▸ */
        char dyn_prompt[256];
        {
            double cost = session_cost(&session);
            const char *prompt_key = resolve_provider_key(api_key);
            bool prompt_cost_included = provider_usage_is_included(
                g_provider ? g_provider->name : NULL, prompt_key);
            char cost_label[32];
            if (session.unpriced_response_count > 0)
                snprintf(cost_label, sizeof(cost_label), "$%.2f+? value", cost);
            else if (prompt_cost_included && cost == 0.0 && session.turn_count == 0)
                snprintf(cost_label, sizeof(cost_label), "included");
            else
                snprintf(cost_label, sizeof(cost_label), "$%.2f value", cost);
            /* Estimate the current replay, including calibrated prompt/schema
             * overhead. Last-request usage is historical after /compact;
             * preserve it for accounting instead of reusing it as occupancy. */
            int ctx_used = conv_token_estimate(&conv, &session);
            int ctx_max =
                session.context_window > 0 ? session.context_window : CONTEXT_WINDOW_TOKENS;
            double ctx_pct = ctx_max > 0 ? 100.0 * ctx_used / ctx_max : 0;
            if (ctx_pct > 100.0)
                ctx_pct = 100.0;
            if (pixel_session) {
                char details[2048];
                snprintf(details, sizeof(details),
                    "Session: %.128s\nProvider: %.80s\nEffort: %.32s\nTrust tier: %.32s\n"
                    "Skill: %.128s\nTopology: %.128s%s\nMessages: %d\nContext capacity: %d tokens\n"
                    "MCP: %d servers / %d tools\nAvailable tools: %d\nWeb search: %s\nCode execution: %s",
                    chronicle_session_id() ? chronicle_session_id() : "unknown",
                    g_provider ? g_provider->name : "none", dsco_effort_display(session.effort),
                    session_trust_tier_to_string(session.trust_tier),
                    session.active_skill[0] ? session.active_skill : "none",
                    session.active_topology[0] ? session.active_topology : "none",
                    session.topology_auto ? " (auto)" : "", conv.count, ctx_max,
                    g_mcp.server_count, g_mcp.tool_count, tool_count,
                    session.web_search ? "on" : "off", session.code_execution ? "on" : "off");
                /* Existing details are opt-in; enrich their read-only snapshot
                 * without opening a panel or changing controller ownership. */
                char goal_details[768];
                if (goal_native_format(&session, goal_details, sizeof(goal_details))) {
                    size_t used = strlen(details);
                    snprintf(details + used, sizeof(details) - used, "\n\n%s", goal_details);
                }
                pixel_tui_session_set_details(stderr, details);
                pixel_tui_session_set_runtime_metrics(stderr, cost, ctx_pct);
                pixel_tui_session_set_cost_details(stderr,
                    session.total_provider_reported_cost_usd, session.provider_cost_samples,
                    session.total_estimated_inference_cost_usd, session.estimated_cost_samples,
                    session.unpriced_response_count);
            }
            const char *ctx_color =
                ctx_pct < 60 ? TUI_GREEN : (ctx_pct < 85 ? TUI_YELLOW : TUI_RED);

            /* Shorten model name for prompt */
            const model_info_t *mi = model_lookup(session.model);
            const char *short_model = mi ? mi->alias : session.model;

            if (session.user_turn_count > 0) {
                snprintf(dyn_prompt, sizeof(dyn_prompt),
                         "\001" TUI_DIM "\002"
                         "["
                         "\001" TUI_RESET "\002"
                         "\001" TUI_BCYAN "\002"
                         "t%d"
                         "\001" TUI_RESET "\002"
                         "\001" TUI_DIM "\002"
                         "] "
                         "\001" TUI_RESET "\002"
                         "\001" TUI_BWHITE "\002"
                         "%s"
                         "\001" TUI_RESET "\002"
                         "\001" TUI_DIM "\002"
                         " · "
                         "\001" TUI_RESET "\002"
                         "\001" TUI_GREEN "\002"
                         "%s"
                         "\001" TUI_RESET "\002"
                         "\001" TUI_DIM "\002"
                         " · "
                         "\001" TUI_RESET "\002"
                         "\001%s\002"
                         "%.0f%%"
                         "\001" TUI_RESET "\002"
                         "\001" TUI_DIM "\002"
                         " ▸"
                         "\001" TUI_RESET "\002"
                         " ",
                         session.user_turn_count, short_model, cost_label, ctx_color, ctx_pct);
            } else {
                snprintf(dyn_prompt, sizeof(dyn_prompt),
                         "\001" TUI_BOLD "\002"
                         "\001" TUI_BMAGENTA "\002"
                         "❯"
                         "\001" TUI_RESET "\002"
                         " ");
            }
        }

        /* ── Synchronize terminal state before input ──────────────────
         * After streaming, cursor position may be undefined.
         * Reset scroll region, flush stderr, then re-establish the
         * bottom panel and place cursor on the input row.  This prevents
         * the input prompt from appearing in the middle of output. */
        fflush(stderr);
        bool have_startup_cmd = false;
        if (!startup_consumed) {
            startup_consumed = true;
            if (g_initial_prompt && g_initial_prompt[0]) {
                snprintf(input_buf, sizeof(input_buf), "%s", g_initial_prompt);
                free(g_initial_prompt);
                g_initial_prompt = NULL;
                have_startup_cmd = true;
            } else {
                have_startup_cmd = startup_command_consume(input_buf, sizeof(input_buf));
            }
        }
        if (!have_startup_cmd) {
            int voice = atomic_exchange(&g_voice_realtime_activation, 0);
            if (voice) {
                snprintf(input_buf, sizeof(input_buf), "%s",
                         voice == 2 ? "/voice realtime headphones" : "/voice realtime");
                have_startup_cmd = true;
            }
        }
        if (!have_startup_cmd && native_window_next_intent(input_buf, sizeof(input_buf)))
            have_startup_cmd = true; /* terminal workflow action, never a slash command */
        if (!have_startup_cmd && followup_queue_pop(&followup_queue, input_buf, sizeof(input_buf))) {
            fprintf(stderr, "  %squeued:%s %s\n", TUI_DIM, TUI_RESET, input_buf);
        } else if (!have_startup_cmd) {
            if (goal_autorun_pending && goal_is_active(&session)) {
                goal_autorun_pending = false;
                synthetic_goal_turn = true;
                goal_make_autorun_prompt(&session, input_buf, sizeof(input_buf));
                fprintf(stderr, "  %sgoal: autorun active objective — /goal pause to stop%s\n",
                        TUI_DIM, TUI_RESET);
            } else {
                if (!read_input_line_prompt(input_buf, sizeof(input_buf), dyn_prompt)) {
                    user_exit_requested = true;
                    break;
                }
            }
        }

        /* Idle composer action-only yields must be applied before empty input
         * is skipped; pop also drains before the next model-boundary commit. */
        followup_queue_drain_actions(&followup_queue);
        size_t len = strlen(input_buf);
        if (len == 0)
            continue;

        /* Strip bracketed paste markers if present */
        {
            char *ps = strstr(input_buf, "\033[200~");
            if (ps)
                memmove(ps, ps + 6, strlen(ps + 6) + 1);
            char *pe = strstr(input_buf, "\033[201~");
            if (pe)
                *pe = '\0';
        }
        dsco_strip_terminal_controls_inplace(input_buf);
        len = strlen(input_buf);
        if (len == 0)
            continue;
        if (voice_exact_stop_phrase(input_buf) && native_voice_active()) {
            voice_stop_native(&status_bar, "voice off · spoken control received");
            continue;
        }
        if (!banner_settled) {
            /* First real chat input: freeze the welcome banner on its clean
             * root frame. Keep the placement in the transcript so Kitty
             * scrolls it out of the viewport naturally as the chat grows. */
            kitty_banner_settle(stderr);
            banner_settled = true;
        }
        /* Commands do not advance a conversation turn. Normal chat is
         * committed after dispatch has selected its semantic ordinal. */
        if (input_buf[0] == '/') print_user_text_block(input_buf);

        /* Detect multi-line paste (newlines in input) */
        {
            int newlines = 0;
            for (const char *p = input_buf; *p; p++)
                if (*p == '\n')
                    newlines++;
            if (newlines > 0) {
                fprintf(stderr, "  %s[%d lines pasted]%s\n", TUI_DIM, newlines + 1, TUI_RESET);
            }
        }

        if (strcmp(input_buf, "/restart") == 0 || strncmp(input_buf, "/restart ", 9) == 0) {
            char restart_bin[PATH_MAX] = {0};
            bool hotswap = false;
            resolve_restart_binary(restart_bin, sizeof(restart_bin), &hotswap);

            if (hotswap) {
                fprintf(stderr, "  %shotswap:%s staged binary found: %s%s\n", TUI_BCYAN, TUI_RESET,
                        restart_bin, TUI_RESET);
                tui_success("hotswap restart — execing new binary now");
            } else {
                tui_success("restart — execing same binary now");
            }

            setenv("DSCO_SUPERVISE_RESTART", "permanent", 1);
            baseline_log("command", "/restart", hotswap ? restart_bin : "(same)", NULL);

            if (!fast_exec_restart(&conv, &session, &status_bar, restart_bin, sizeof(restart_bin),
                                   hotswap)) {
                char msg[256];
                snprintf(msg, sizeof(msg),
                         "fast restart failed (%s); falling back to supervisor relaunch",
                         strerror(errno));
                tui_warning(msg);
                break;
            }
        }

        if (strcmp(input_buf, "quit") == 0 || strcmp(input_buf, "exit") == 0 ||
            strcmp(input_buf, "/exit") == 0 || strcmp(input_buf, "/quit") == 0) {
            /* The caller returns DSCO_EXIT_USER_REQUESTED so the supervisor stops. */
            setenv("DSCO_SUPERVISE_RESTART", "transient", 1);
            user_exit_requested = true;
            break;
        }

        /* ── Alias expansion ───────────────────────────────────────────── */
        {
            for (int ai = 0; ai < alias_count; ai++) {
                size_t nlen = strlen(aliases[ai].name);
                if (strncmp(input_buf, aliases[ai].name, nlen) == 0 &&
                    (input_buf[nlen] == '\0' || input_buf[nlen] == ' ')) {
                    char tail[MAX_INPUT_LINE] = {0};
                    if (input_buf[nlen] == ' ')
                        snprintf(tail, sizeof(tail), " %s", input_buf + nlen + 1);
                    snprintf(input_buf, sizeof(input_buf), "%s%s", aliases[ai].expansion, tail);
                    break;
                }
            }
        }

        /* ── Slash commands ────────────────────────────────────────────── */
        /* A longer command word is not an argument to a shorter one. Resolve
         * exact names first (e.g. /model and /models), including the /pool alias. */
        if (input_buf[0] == '/') {
            size_t word = strcspn(input_buf, " \t");
            bool exact = word == 5 && !strncmp(input_buf, "/pool", 5);
            bool collision = false;
            for (int i = 0; !exact && s_slash_commands[i].command; i++) {
                const char *name = s_slash_commands[i].command;
                size_t n = strcspn(name, " ");
                if (word >= n && !strncmp(input_buf, name, n)) {
                    if (word == n) exact = true;
                    else collision = true;
                }
            }
            if (!exact && collision) {
                tui_error("unknown command; use /help for command names");
                continue;
            }
        }

        if (strncmp(input_buf, "/zoom", 5) == 0 &&
            (input_buf[5] == '\0' || isspace((unsigned char)input_buf[5]))) {
            const char *tail = input_buf + 5;
            while (isspace((unsigned char)*tail)) tail++;
            char result[256];
            (void)pixel_tui_session_zoom(stderr, tail, result, sizeof(result));
            print_assistant_text_block(result);
            continue;
        }

        if (strncmp(input_buf, "/ui", 3) == 0 &&
            (input_buf[3] == '\0' || isspace((unsigned char)input_buf[3]))) {
            const char *tail = input_buf + 3;
            while (isspace((unsigned char)*tail)) tail++;
            char result[8192];
            bool trace = strncmp(tail, "trace", 5) == 0 &&
                         (!tail[5] || isspace((unsigned char)tail[5]));
            if (trace) {
                (void)native_trace_command(tail + 5,
                    session_trust_tier_to_string(session.trust_tier), result, sizeof(result));
                print_assistant_text_block(result);
            } else print_assistant_text_block("Use /ui trace 10s, /ui trace status, or /ui trace stop.");
            continue;
        }

        if (strcmp(input_buf, "/windows session") == 0 ||
            (strcmp(input_buf, "/status") == 0 && pixel_tui_session_active())) {
            bool ok = pixel_tui_session_show_details(stderr);
            if (!ok) print_assistant_text_block(pixel_tui_session_active()
                ? "Cannot open Session Details: close one of the 12 native panels and retry."
                : "Session Details requires dsco --native. Use /status for text status.");
            baseline_log("command", "/windows session", ok ? "ok" : "failed", NULL);
            continue;
        }

        if (strncmp(input_buf, "/windows", 8) == 0 &&
            (input_buf[8] == '\0' || isspace((unsigned char)input_buf[8]))) {
            const char *tail = input_buf + 8;
            while (isspace((unsigned char)*tail)) tail++;
            jbuf_t request;
            jbuf_init(&request, 256);
            bool valid = true;
            if (*tail == '{') {
                jbuf_append(&request, tail);
            } else {
                char action[32] = "show";
                if (*tail) {
                    size_t n = strcspn(tail, " \t\r\n");
                    if (!n || n >= sizeof(action)) valid = false;
                    else { memcpy(action, tail, n); action[n] = '\0'; tail += n; }
                    while (isspace((unsigned char)*tail)) tail++;
                }
                jbuf_append(&request, "{\"action\":");
                jbuf_append_json_str(&request, action);
                if (*tail == '{') {
                    const char *body = tail + 1;
                    while (isspace((unsigned char)*body)) body++;
                    if (*body != '}') jbuf_append(&request, ",");
                    /* The native tool validates the complete object and
                     * rejects duplicate/action-conflicting JSON keys. */
                    jbuf_append(&request, body);
                } else if (*tail) {
                    char *end;
                    errno = 0;
                    unsigned long long id = strtoull(tail, &end, 10);
                    while (isspace((unsigned char)*end)) end++;
                    if (*tail < '0' || *tail > '9' || errno || !id || *end) valid = false;
                    else jbuf_appendf(&request, ",\"id\":%llu}", id);
                } else jbuf_append(&request, "}");
            }
            char result[16384];
            bool ok = valid && tools_execute_for_tier("native_window", request.data,
                session_trust_tier_to_string(session.trust_tier), result, sizeof(result));
            if (!valid) snprintf(result, sizeof(result),
                "Usage: /windows [show|list|tile|cascade|events] or /windows open {\"title\":\"Notes\",\"text\":\"...\"}; /windows close ID.");
            char preview[4096];
            native_windows_format_result(result, ok, preview, sizeof(preview));
            dsco_strip_terminal_controls_inplace(preview);
            print_assistant_text_block(preview);
            baseline_log("command", "/windows", ok ? "ok" : "failed", NULL);
            jbuf_free(&request);
            continue;
        }

        if (strncmp(input_buf, "/scene", 6) == 0 &&
            (input_buf[6] == '\0' || isspace((unsigned char)input_buf[6]))) {
            const char *arg = input_buf + 6;
            while (isspace((unsigned char)*arg)) arg++;
            if (strcmp(arg, "close")) {
                print_assistant_text_block("/scene close dismisses the retained native scene.");
            } else {
                char result[2048];
                bool ok = tools_execute_for_tier("ui_render", "{\"action\":\"close\"}",
                    session_trust_tier_to_string(session.trust_tier), result, sizeof(result));
                if (ok) print_assistant_text_block("Native scene dismissed.");
                else { dsco_strip_terminal_controls_inplace(result); print_assistant_text_block(result); }
            }
            continue;
        }

        if ((strncmp(input_buf, "/buffer", 7) == 0 &&
             (input_buf[7] == '\0' || isspace((unsigned char)input_buf[7]))) ||
            strcmp(input_buf, "/buffers") == 0) {
            const char *tail = !strcmp(input_buf, "/buffers") ? "list" : input_buf + 7;
            char *buffer_result = calloc(1024u * 1024u, 1);
            if (!buffer_result) {
                tui_error("buffer: could not allocate command result");
                continue;
            }
            bool buffer_ok = buffer_command_execute(tail,
                session_trust_tier_to_string(session.trust_tier), buffer_result, 1024u * 1024u);
            char buffer_display[16384];
            buffer_ui_format_result(buffer_result, buffer_ok, buffer_display, sizeof(buffer_display));
            dsco_strip_terminal_controls_inplace(buffer_display);
            print_assistant_text_block(buffer_display);
            baseline_log("command", "/buffer", buffer_ok ? "ok" : "failed", NULL);
            free(buffer_result);
            continue;
        }

        if (strncmp(input_buf, "/learn", 6) == 0 && (input_buf[6] == '\0' || input_buf[6] == ' ')) {
            const char *arg = input_buf + 6;
            while (*arg == ' ') arg++;
            if (strncmp(arg, "inspect", 7) == 0 && (arg[7] == '\0' || arg[7] == ' ')) {
                arg += 7;
                while (*arg == ' ') arg++;
                char report[2048];
                if (rl_hooks_inspect_run(*arg ? arg : NULL, report, sizeof(report))) {
                    fprintf(stderr, "  %s\n", report);
                    baseline_log("learn", "/learn inspect", *arg ? arg : "current", NULL);
                } else {
                    fprintf(stderr, "  %sunable to inspect run; use /learn inspect <run-id> or run after Chronicle starts%s\n", TUI_YELLOW, TUI_RESET);
                }
            } else {
                fprintf(stderr, "  %susage:%s /learn inspect [run-id]\n", TUI_DIM, TUI_RESET);
            }
            continue;
        }

        if (strcmp(input_buf, "/clear") == 0) {
            conv_free(&conv);
            conv_init(&conv);
            session.total_input_tokens = 0;
            session.total_output_tokens = 0;
            session.total_cache_read_tokens = 0;
            session.total_cache_write_tokens = 0;
            session.total_reported_cost_usd = 0;
            session.total_provider_reported_cost_usd = 0;
            session.total_estimated_inference_cost_usd = 0;
            session.provider_cost_samples = 0;
            session.estimated_cost_samples = 0;
            session.unpriced_response_count = 0;
            session.subscription_response_count = 0;
            session.total_reasoning_tokens = 0;
            session.total_ttft_ms = 0.0;
            session.total_stream_ms = 0.0;
            session.telemetry_samples = 0;
            session.telemetry_input_tokens = 0;
            session.telemetry_output_tokens = 0;
            session.turn_count = 0;
            session.user_turn_count = 0;
            last_user_input[0] = '\0';
            autosave_checkpoint(&conv, &session, true);
            tui_success("conversation cleared");
            baseline_log("command", "/clear", NULL, NULL);
            continue;
        }
        if (strncmp(input_buf, "/models", 7) == 0) {
            local_server_t servers[8];
            int sn = local_llm_probe_servers(servers, 8);
            bool any_up = false;
            for (int i = 0; i < sn; i++)
                if (servers[i].up)
                    any_up = true;
            if (!any_up) {
                fprintf(stderr,
                        "  %sno local LLM servers reachable%s\n"
                        "  %sstart one: %sollama serve%s %s/ LM Studio :1234 / mlx :8181%s\n",
                        TUI_DIM, TUI_RESET, TUI_DIM, TUI_RESET, TUI_DIM, TUI_DIM, TUI_RESET);
            } else {
                local_model_t models[64];
                int mn = local_llm_list_models(models, 64);
                for (int i = 0; i < sn; i++) {
                    if (!servers[i].up)
                        continue;
                    fprintf(stderr, "  %s%s%s %s(%s, %d models)%s\n", TUI_BOLD, servers[i].server,
                            TUI_RESET, TUI_DIM, servers[i].base_url, servers[i].model_count,
                            TUI_RESET);
                    for (int j = 0; j < mn; j++) {
                        if (strcmp(models[j].server, servers[i].server) != 0)
                            continue;
                        fprintf(stderr, "    %s/model %s%s\n", TUI_DIM, models[j].qualified,
                                TUI_RESET);
                    }
                }
            }
            baseline_log("command", "/models", NULL, NULL);
            continue;
        }
        if (strncmp(input_buf, "/login", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0' || strcmp(arg, "chatgpt") == 0 || strcmp(arg, "openai") == 0) {
                int rc = openai_oauth_login();
                if (rc == 0) {
                    tui_success("ChatGPT account linked — openai/* models now use your "
                                "subscription");
                }
            } else if (strcmp(arg, "status") == 0) {
                fprintf(stderr, "  %schatgpt:%s %s\n", TUI_DIM, TUI_RESET,
                        openai_oauth_source_name());
                fprintf(stderr, "  %sclaude: %s %s\n", TUI_DIM, TUI_RESET,
                        provider_claude_code_oauth_source());
            } else if (strcmp(arg, "claude") == 0) {
                fprintf(stderr,
                        "  %sClaude OAuth uses Claude Code credentials. Run %sclaude /login%s "
                        "%sin Claude Code, or set CLAUDE_CODE_OAUTH_TOKEN.%s\n",
                        TUI_DIM, TUI_RESET, TUI_DIM, TUI_DIM, TUI_RESET);
            } else {
                fprintf(stderr, "  %susage: /login [chatgpt|claude|status]%s\n", TUI_DIM,
                        TUI_RESET);
            }
            baseline_log("command", "/login", arg, NULL);
            continue;
        }
        if (strncmp(input_buf, "/logout", 7) == 0) {
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0' || strcmp(arg, "chatgpt") == 0 || strcmp(arg, "openai") == 0) {
                if (openai_oauth_logout() == 0)
                    tui_success("signed out of ChatGPT (dsco token cache cleared)");
                else
                    fprintf(stderr, "  %sno dsco ChatGPT token cache to clear%s\n", TUI_DIM,
                            TUI_RESET);
            } else {
                fprintf(stderr, "  %susage: /logout [chatgpt]%s\n", TUI_DIM, TUI_RESET);
            }
            baseline_log("command", "/logout", arg, NULL);
            continue;
        }
        if (strncmp(input_buf, "/model", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                /* Show current model */
                fprintf(stderr, "  %smodel:%s %s\n", TUI_DIM, TUI_RESET, session.model);
                fprintf(stderr, "  %savailable:%s", TUI_DIM, TUI_RESET);
                for (int i = 0; MODEL_REGISTRY[i].alias; i++)
                    fprintf(stderr, " %s", MODEL_REGISTRY[i].alias);
                fprintf(stderr, "\n");
            } else if (local_llm_is_local_ref(arg)) {
                /* Local model: "<server>:<model>". Resolve context window from
                 * the local server rather than the static registry. */
                char server[16] = {0};
                const char *colon = strchr(arg, ':');
                const char *model_name = colon ? colon + 1 : arg;
                size_t slen = colon ? (size_t)(colon - arg) : 0;
                if (slen >= sizeof(server))
                    slen = sizeof(server) - 1;
                memcpy(server, arg, slen);
                if (strcmp(server, "local") == 0)
                    snprintf(server, sizeof(server), "ollama");
                snprintf(session.model, sizeof(session.model), "%s", arg);
                int ctx = local_llm_context_window(server, model_name);
                session.context_window = ctx > 0 ? ctx : 32768;
                tools_set_context_window(session.context_window);
                session.model_locked = true;
                tools_set_runtime_model(session.model);
                apply_interactive_model_switch(&session, api_key, fallback_user_configured);
                tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                char msg[256];
                snprintf(msg, sizeof(msg), "model switched to %s (local %s, ctx: %dk)", arg, server,
                         session.context_window / 1000);
                tui_success(msg);
            } else {
                /* Explicit selection refreshes catalog metadata before computing ctx. */
                if (codex_cache_lookup(arg) || strncmp(arg, "gpt-", 4) == 0)
                    (void)codex_cache_load_sync();
                const char *resolved = model_resolve_alias(arg);
                snprintf(session.model, sizeof(session.model), "%s", resolved);
                session.context_window = model_context_window(resolved);
                tools_set_context_window(session.context_window);
                session.model_locked = true; /* user explicitly chose; block auto-switching */
                tools_set_runtime_model(session.model);
                apply_interactive_model_switch(&session, api_key, fallback_user_configured);
                tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                const model_info_t *mi = model_lookup(resolved);
                char msg[256];
                model_official_metadata_t published;
                bool have_published = model_official_metadata_refresh(resolved, &published);
                if (session.context_window > 0)
                    snprintf(msg, sizeof(msg), "model switched to %s (active ctx: %dk)", resolved,
                             session.context_window / 1000);
                else
                    snprintf(msg, sizeof(msg), "model switched to %s (active ctx: unknown)", resolved);
                tui_success(msg);
                if (have_published) {
                    char input_limit[32], output_limit[32];
                    if (published.max_input_tokens > 0)
                        snprintf(input_limit, sizeof(input_limit), "%d", published.max_input_tokens);
                    else snprintf(input_limit, sizeof(input_limit), "not published");
                    if (published.max_output_tokens > 0)
                        snprintf(output_limit, sizeof(output_limit), "%d", published.max_output_tokens);
                    else snprintf(output_limit, sizeof(output_limit), "not published");
                    fprintf(stderr, "  %spublished context: %d tokens; max input: %s; max output: %s (official docs, fetched %ld; %s). Active transport cap unchanged.%s\n",
                            TUI_DIM, published.context_tokens, input_limit,
                            output_limit, (long)published.observed_at,
                            published.source, TUI_RESET);
                }
                else if (strncmp(resolved, "gpt-", 4) == 0 || strncmp(resolved, "claude-", 7) == 0)
                    fprintf(stderr, "  %spublished context: unknown (official documentation unavailable or model ID not listed); active cap unchanged%s\n", TUI_DIM, TUI_RESET);
                /* Update thinking gate */
                if (mi && !mi->supports_thinking) {
                    fprintf(stderr, "  %snote: adaptive thinking not available for this model%s\n",
                            TUI_DIM, TUI_RESET);
                }
            }
            baseline_log("command", "/model", session.model, NULL);
            continue;
        }
        if (strncmp(input_buf, "/route", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0' || strcmp(arg, "status") == 0) {
                char buf[4096];
                router_to_json(&g_router, buf, sizeof(buf));
                fprintf(stderr, "  %srouter status:%s\n  policy: %s\n  session_cost: $%.4f\n%s\n",
                        TUI_DIM, TUI_RESET, router_policy_name(g_router.policy),
                        g_router.session_cost_usd, buf);
            } else if (strncmp(arg, "policy ", 7) == 0) {
                const char *pol = arg + 7;
                g_router.policy = router_policy_parse(pol);
                char msg[128];
                snprintf(msg, sizeof(msg), "routing policy → %s",
                         router_policy_name(g_router.policy));
                tui_success(msg);
            } else if (strncmp(arg, "budget ", 7) == 0) {
                double b = atof(arg + 7);
                g_router.cost_budget_usd = b;
                char msg[128];
                snprintf(msg, sizeof(msg), "cost budget → $%.4f", b);
                tui_success(msg);
            } else if (strcmp(arg, "history") == 0) {
                char buf[8192];
                router_history_to_json(&g_router, buf, sizeof(buf));
                fprintf(stderr, "%s\n", buf);
            } else if (strcmp(arg, "recommend") == 0) {
                int ctx_pct = last_input_tokens * 100 /
                              (session.context_window > 0 ? session.context_window : 200000);
                task_complexity_t c = router_classify_task(NULL, session.turn_count, 0, ctx_pct);
                router_decision_t rd =
                    router_decide(&g_router, session.model, c, session_cost(&session), 0.0,
                                  consecutive_tool_failures);
                fprintf(stderr,
                        "  %srouter recommend:%s %s  (complexity=%s reason=%s confidence=%.0f%%)\n"
                        "  %s%s%s\n",
                        TUI_DIM, TUI_RESET, rd.model_id, task_complexity_name(rd.complexity),
                        switch_reason_name(rd.reason), (double)rd.confidence * 100.0, TUI_DIM,
                        rd.rationale, TUI_RESET);
            } else if (strcmp(arg, "unlock") == 0) {
                session.model_locked = false;
                tui_success("model unlocked — router may now auto-switch");
            } else if (strcmp(arg, "lock") == 0) {
                session.model_locked = true;
                tui_success("model locked — router will not auto-switch");
            } else {
                fprintf(stderr, "  usage: /route [status|policy <name>|budget "
                                "<usd>|history|recommend|lock|unlock]\n");
                fprintf(stderr, "  policies: fixed cost latency quality balanced adaptive jev\n");
            }
            baseline_log("command", "/route", arg, NULL);
            continue;
        }
        if (strncmp(input_buf, "/effort", 7) == 0) {
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                fprintf(stderr, "  %seffort:%s %s  (options: %s)\n", TUI_DIM, TUI_RESET,
                        dsco_effort_display(session.effort), dsco_effort_options());
            } else if (dsco_effort_store(session.effort, sizeof(session.effort), arg)) {
                char msg[64];
                snprintf(msg, sizeof(msg), "effort set to %s", dsco_effort_display(session.effort));
                tui_success(msg);
            } else {
                char msg[160];
                snprintf(msg, sizeof(msg), "effort must be: %s", dsco_effort_options());
                tui_error(msg);
            }
            baseline_log("command", "/effort", dsco_effort_display(session.effort), NULL);
            continue;
        }
        if (strcmp(input_buf, "/cheap") == 0) {
            g_cheap_mode = 1;
            session.tool_budget_ratio = 0.0f;
            fprintf(stderr,
                    "  %s⚡ cheap mode%s — 5 core tools, no catalog, no workspace prompt\n"
                    "  %sdiscover_tools + load_tools to page in what you need%s\n",
                    TUI_BYELLOW, TUI_RESET, TUI_DIM, TUI_RESET);
            baseline_log("command", "/cheap", "on", NULL);
            continue;
        }
        if (strcmp(input_buf, "/full") == 0) {
            g_cheap_mode = 0;
            session.tool_budget_ratio = 1.0f;
            fprintf(stderr, "  %s✦ full mode%s — all tools + catalog + workspace prompt restored\n",
                    TUI_BGREEN, TUI_RESET);
            baseline_log("command", "/full", "on", NULL);
            continue;
        }
        if (strcmp(input_buf, "/cost") == 0) {
            print_cost(&session, api_key);
            baseline_log("command", "/cost", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/usage") == 0) {
            print_codex_account_usage(&session, api_key);
            baseline_log("command", "/usage", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/context") == 0) {
            print_context(&session, conv_token_estimate(&conv, &session));
            /* F15: Context pressure gauge */
            tui_context_gauge(conv_token_estimate(&conv, &session),
                              session.context_window, 0);
            baseline_log("command", "/context", NULL, NULL);
            continue;
        }
        if (strncmp(input_buf, "/goal", 5) == 0 && (input_buf[5] == '\0' || input_buf[5] == ' ')) {
            const char *arg = input_buf + 5;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0' || strcmp(arg, "status") == 0) {
                goal_print_summary(&session);
            } else if (strcmp(arg, "queue") == 0) {
                char queue_json[32768];
                if (goal_queue_status_json(&session.goal_queue, queue_json,
                                           sizeof(queue_json)))
                    fprintf(stderr, "%s\n", queue_json);
                else
                    tui_error("goal queue is unavailable");
            } else if (strcmp(arg, "clear") == 0) {
                goal_clear(&session);
                goal_autorun_pending = false;
                autosave(&conv, &session);
                tui_success("goal cleared");
            } else if (strcmp(arg, "pause") == 0) {
                if (!session.goal_objective[0]) {
                    tui_warning("no goal to pause");
                } else {
                    goal_pause(&session, "operator pause");
                    goal_autorun_pending = false;
                    autosave(&conv, &session);
                    tui_success("goal paused");
                }
            } else if (strcmp(arg, "resume") == 0) {
                if (!session.goal_objective[0]) {
                    tui_warning("no goal to resume");
                } else {
                    char response[8192];
                    bool changed = false;
                    if (goal_command(&session, "resume", response, sizeof(response), &changed)) {
                        goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                        autosave(&conv, &session);
                        tui_success("goal resumed");
                    } else {
                        tui_error(response);
                    }
                }
            } else if (strcmp(arg, "blocked") == 0) {
                if (!session.goal_objective[0]) {
                    tui_warning("no goal to mark blocked");
                } else {
                    char response[8192];
                    bool changed = false;
                    if (goal_command(&session, "blocked", response, sizeof(response), &changed)) {
                        goal_autorun_pending = false;
                        autosave(&conv, &session);
                        tui_success("goal marked blocked");
                    } else {
                        tui_error(response);
                    }
                }
            } else if (strcmp(arg, "complete") == 0 || strcmp(arg, "done") == 0) {
                if (!session.goal_objective[0]) {
                    tui_warning("no goal to mark complete");
                } else {
                    char response[8192];
                    bool changed = false;
                    if (goal_command(&session, "complete", response, sizeof(response), &changed)) {
                        goal_autorun_pending = false;
                        autosave(&conv, &session);
                        tui_success("goal complete");
                    } else {
                        tui_error(response);
                    }
                }
            } else if (strncmp(arg, "budget", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
                const char *budget_arg = arg + 6;
                while (*budget_arg == ' ')
                    budget_arg++;
                if (!budget_arg[0]) {
                    if (session.goal_token_budget > 0)
                        fprintf(stderr, "  %sgoal token budget:%s %d\n", TUI_DIM, TUI_RESET,
                                session.goal_token_budget);
                    else
                        fprintf(stderr, "  %sgoal token budget:%s none\n", TUI_DIM, TUI_RESET);
                } else if (strcmp(budget_arg, "off") == 0 || strcmp(budget_arg, "none") == 0) {
                    session.goal_token_budget = 0;
                    session.goal_updated_at = time(NULL);
                    autosave(&conv, &session);
                    tui_success("goal token budget cleared");
                } else {
                    int budget = goal_parse_token_budget(budget_arg);
                    if (budget <= 0) {
                        tui_error("usage: /goal budget <tokens|80k|1.5m|off>");
                    } else {
                        session.goal_token_budget = budget;
                        session.goal_updated_at = time(NULL);
                        autosave(&conv, &session);
                        char msg[128];
                        snprintf(msg, sizeof(msg), "goal token budget set to %d", budget);
                        tui_success(msg);
                    }
                }
            } else if ((strncmp(arg, "criteria", 8) == 0 &&
                        (arg[8] == '\0' || arg[8] == ' ')) ||
                       (strncmp(arg, "turns", 5) == 0 &&
                        (arg[5] == '\0' || arg[5] == ' ')) ||
                       strcmp(arg, "help") == 0) {
                char response[16384];
                bool changed = false;
                if (goal_command(&session, arg, response, sizeof(response), &changed)) {
                    if (changed) {
                        goal_autorun_pending = goal_is_active(&session) &&
                            !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                        autosave(&conv, &session);
                    }
                    if (strcmp(arg, "help") == 0)
                        fprintf(stderr, "  %s\n", response);
                    else
                        goal_print_summary(&session);
                } else {
                    tui_error(response);
                }
            } else if (strncmp(arg, "edit", 4) == 0 && (arg[4] == '\0' || arg[4] == ' ')) {
                const char *objective = arg + 4;
                while (*objective == ' ')
                    objective++;
                if (!objective[0]) {
                    fprintf(stderr, "  %susage:%s /goal edit <objective>%s\n", TUI_DIM, TUI_RESET,
                            TUI_RESET);
                } else {
                    goal_start(&session, objective, false);
                    goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                    autosave(&conv, &session);
                    tui_success("goal updated");
                }
            } else if (strncmp(arg, "set ", 4) == 0) {
                const char *objective = arg + 4;
                while (*objective == ' ')
                    objective++;
                if (!objective[0])
                    tui_error("usage: /goal set <objective>");
                else {
                    goal_start(&session, objective, true);
                    goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                    autosave(&conv, &session);
                    tui_success("goal set");
                }
            } else {
                goal_start(&session, arg, true);
                goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                autosave(&conv, &session);
                tui_success("goal set");
            }
            baseline_log("command", "/goal", arg, NULL);
            continue;
        }
        if (strcmp(input_buf, "/compact") == 0 || strcmp(input_buf, "/evict") == 0) {
            bool evict = strcmp(input_buf, "/evict") == 0;
            tools_set_active_conversation(&conv);
            tools_set_active_session(&session);
            char result[2048] = "";
            const char *tier = session_trust_tier_to_string(session.trust_tier);
            /* Local commands remain usable after request admission rejects.
             * Explicit compaction does not depend on the model-window trigger. */
            bool ok = tools_execute_for_tier(evict ? "context_evict" : "context_compact",
                evict ? "{\"keep_recent\":2,\"max_turns\":64}" :
                        "{\"aggressive\":true,\"keep_recent\":2}",
                tier, result, sizeof(result));
            if (json_get_bool(result, "changed", false))
                last_input_tokens = conv_token_estimate(&conv, &session);
            if (ok && json_get_bool(result, "changed", false)) tui_success(result);
            else if (ok) tui_warning(result);
            else tui_error(result);
            autosave(&conv, &session);
            baseline_log("command", evict ? "/evict" : "/compact", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/undo") == 0) {
            if (!conv_pop_last_turn(&conv)) {
                tui_warning("nothing to undo");
            } else {
                if (session.user_turn_count > 0)
                    session.user_turn_count--;
                autosave_checkpoint(&conv, &session, true);
                char msg[64];
                snprintf(msg, sizeof(msg), "last turn removed (%d messages remain)", conv.count);
                tui_success(msg);
                last_user_input[0] = '\0';
            }
            continue;
        }
        if (strncmp(input_buf, "/retry", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (!last_user_input[0]) {
                tui_warning("no previous message to retry");
                continue;
            }
            /* Optionally switch model first */
            if (*arg) {
                const char *resolved = model_resolve_alias(arg);
                snprintf(session.model, sizeof(session.model), "%s", resolved);
                session.context_window = model_context_window(resolved);
                ensure_provider(&session, api_key);
                char msmsg[128];
                snprintf(msmsg, sizeof(msmsg), "model → %s", resolved);
                tui_success(msmsg);
            }
            (void)conv_pop_last_turn(&conv);
            retrying_user_turn = true;
            snprintf(input_buf, sizeof(input_buf), "%s", last_user_input);
            /* Fall through by NOT continuing — let input_buf reach the LLM dispatch */
            goto send_to_llm;
        }
        if (strncmp(input_buf, "/diff", 5) == 0) {
            const char *arg = input_buf + 5;
            while (*arg == ' ')
                arg++;
            bool staged = (strcmp(arg, "--staged") == 0 || strcmp(arg, "--cached") == 0);
            const char *cmd = staged ? "git diff --staged 2>&1" : "git diff 2>&1";
            FILE *fp = popen(cmd, "r");
            if (!fp) {
                tui_error("git diff failed");
            } else {
                char line[512];
                int lines = 0;
                fprintf(stderr, "\n");
                while (fgets(line, sizeof(line), fp)) {
                    fprintf(stderr, "%s", line);
                    lines++;
                }
                pclose(fp);
                if (lines == 0)
                    fprintf(stderr, "  %s(no changes)%s\n", TUI_DIM, TUI_RESET);
                fprintf(stderr, "\n");
            }
            continue;
        }
        if (strncmp(input_buf, "/note", 5) == 0) {
            const char *arg = input_buf + 5;
            while (*arg == ' ')
                arg++;
            if (!*arg) {
                fprintf(stderr, "  %susage: /note <text>%s\n", TUI_DIM, TUI_RESET);
            } else {
                char note_buf[MAX_INPUT_LINE];
                snprintf(note_buf, sizeof(note_buf), "[note] %s", arg);
                conv_add_user_text(&conv, note_buf);
                tui_success("note added to context");
            }
            continue;
        }
        if (strncmp(input_buf, "/dialog", 7) == 0 &&
            (input_buf[7] == '\0' || input_buf[7] == ' ')) {
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            if (!*arg) {
                fprintf(stderr,
                        "  %susage: /dialog <json-spec>  OR  "
                        "/dialog Question? | opt1 | opt2 [ ;; Q2? | a | b ]%s\n",
                        TUI_DIM, TUI_RESET);
                continue;
            }
            char *spec = (arg[0] == '{') ? safe_strdup(arg) : dialog_shorthand_to_json(arg);
            char *dres = malloc(MAX_INPUT_LINE);
            bool ok = dres && dsco_run_ask_dialog(spec, dres, MAX_INPUT_LINE);
            free(spec);
            if (!ok) {
                tui_error("dialog unavailable (needs an interactive terminal)");
                free(dres);
                continue;
            }
            /* Render answers and fall through so they become this turn's input;
             * cancel just returns to the prompt. */
            char summary[MAX_INPUT_LINE];
            bool proceed = dialog_answers_to_text(dres, summary, sizeof summary);
            free(dres);
            if (!proceed) {
                fprintf(stderr, "  %sdialog cancelled%s\n", TUI_DIM, TUI_RESET);
                continue;
            }
            snprintf(input_buf, MAX_INPUT_LINE, "%s", summary);
            /* no continue — input_buf is now the user message for the turn */
        }
        if (strncmp(input_buf, "/add-dir", 8) == 0) {
            const char *arg = input_buf + 8;
            while (*arg == ' ')
                arg++;
            if (!*arg)
                arg = ".";
            char dir_path[4096];
            if (!expand_home_path(arg, dir_path, sizeof(dir_path))) {
                tui_error("directory path too long");
            } else {
                jbuf_t ctx;
                jbuf_init(&ctx, 4096);
                if (!append_directory_listing(&ctx, dir_path)) {
                    int err = errno;
                    char msg[256];
                    snprintf(msg, sizeof(msg), "directory listing failed: %s", strerror(err));
                    tui_error(msg);
                } else {
                    conv_add_user_text(&conv, ctx.data ? ctx.data : "");
                    char msg[128];
                    snprintf(msg, sizeof(msg), "directory '%s' added to context", dir_path);
                    tui_success(msg);
                }
                jbuf_free(&ctx);
            }
            continue;
        }
        if (strncmp(input_buf, "/branch", 7) == 0) {
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            const char *bname = (*arg) ? arg : "default";
            char safe[64] = {0};
            int si = 0;
            for (const char *c = bname; *c && si < 63; c++) {
                safe[si++] = (isalnum((unsigned char)*c) || *c == '-' || *c == '_') ? *c : '_';
            }
            char bpath[600], slot[80];
            snprintf(slot, sizeof(slot), "_branch_%s", safe);
            session_file_path(slot, bpath, sizeof(bpath));
            if (conv_save(&conv, bpath)) {
                char msg[256];
                snprintf(msg, sizeof(msg), "branch '%s' saved (%d messages)", safe, conv.count);
                tui_success(msg);
            } else {
                tui_error("branch save failed");
            }
            continue;
        }
        if (strncmp(input_buf, "/pin", 4) == 0 && (input_buf[4] == '\0' || input_buf[4] == ' ')) {
            const char *arg = input_buf + 4;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                if (session.pin_text[0]) {
                    fprintf(stderr, "  %spinned:%s %s\n", TUI_DIM, TUI_RESET, session.pin_text);
                    fprintf(stderr, "  %suse /unpin to clear%s\n", TUI_DIM, TUI_RESET);
                } else {
                    fprintf(stderr, "  %s(no pin set)%s\n", TUI_DIM, TUI_RESET);
                }
            } else {
                snprintf(session.pin_text, sizeof(session.pin_text), "%s", arg);
                tui_success("pinned context set (injected at conversation start)");
            }
            continue;
        }
        if (strcmp(input_buf, "/unpin") == 0) {
            session.pin_text[0] = '\0';
            tui_success("pinned context cleared");
            continue;
        }
        if (strncmp(input_buf, "/git", 4) == 0 && (input_buf[4] == '\0' || input_buf[4] == ' ')) {
            const char *arg = input_buf + 4;
            while (*arg == ' ')
                arg++;
            if (!*arg) {
                fprintf(stderr, "  %susage: /git <git-args>%s\n", TUI_DIM, TUI_RESET);
            } else if (strpbrk(arg, ";|&$`\\\"'(){}!<>#\n")) {
                /* /git runs through popen()'s shell; arg is the raw REPL line
                 * with no other validation, so shell metacharacters here are
                 * a direct command-injection path — including one an agent
                 * loop could be steered into "typing" via a prompt injection
                 * from untrusted tool output, not just a human at the
                 * keyboard. Reject rather than attempt to escape: git
                 * subcommands/paths/refs never legitimately need these. */
                tui_error("unsafe characters in /git argument");
            } else {
                char gitcmd[1024];
                snprintf(gitcmd, sizeof(gitcmd), "git %s 2>&1", arg);
                FILE *gitfp = popen(gitcmd, "r");
                if (!gitfp) {
                    tui_error("popen failed");
                } else {
                    char gline[512];
                    fprintf(stderr, "\n");
                    bool gany = false;
                    while (fgets(gline, sizeof(gline), gitfp)) {
                        fprintf(stderr, "%s", gline);
                        gany = true;
                    }
                    pclose(gitfp);
                    if (!gany)
                        fprintf(stderr, "  %s(no output)%s\n", TUI_DIM, TUI_RESET);
                    fprintf(stderr, "\n");
                }
            }
            continue;
        }
        if (strncmp(input_buf, "/ask", 4) == 0 && (!input_buf[4] || input_buf[4] == ' ')) {
            const char *arg = input_buf + 4;
            while (*arg == ' ')
                arg++;
            const char *aq = strchr(arg, ' ');
            if (!aq || !aq[1]) {
                fprintf(stderr, "  %susage: /ask <model> <question>%s\n", TUI_DIM, TUI_RESET);
            } else {
                char ask_model[128];
                size_t amlen = (size_t)(aq - arg);
                if (amlen >= sizeof(ask_model))
                    amlen = sizeof(ask_model) - 1;
                memcpy(ask_model, arg, amlen);
                ask_model[amlen] = '\0';
                const char *question = aq + 1;
                while (*question == ' ')
                    question++;
                const char *resolved = model_resolve_alias(ask_model);
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                const char *exe =
                    (sw && sw->dsco_path && sw->dsco_path[0]) ? sw->dsco_path : "dsco";
                char qexe[4096];
                char qmodel[256];
                char qquestion[(MAX_INPUT_LINE * 2) + 8];
                if (!shell_quote_single(exe, qexe, sizeof(qexe)) ||
                    !shell_quote_single(resolved, qmodel, sizeof(qmodel)) ||
                    !shell_quote_single(question, qquestion, sizeof(qquestion))) {
                    tui_error("ask command too long");
                } else {
                    jbuf_t acmd;
                    jbuf_init(&acmd, strlen(qexe) + strlen(qmodel) + strlen(qquestion) + 32);
                    jbuf_append(&acmd, qexe);
                    jbuf_append(&acmd, " -m ");
                    jbuf_append(&acmd, qmodel);
                    jbuf_append(&acmd, " ");
                    jbuf_append(&acmd, qquestion);
                    jbuf_append(&acmd, " 2>&1");
                    FILE *afp = popen(acmd.data, "r");
                    jbuf_free(&acmd);
                    if (!afp) {
                        tui_error("popen failed");
                    } else {
                        fprintf(stderr, "\n  %s[%s]%s ", TUI_BCYAN, resolved, TUI_RESET);
                        char aline[512];
                        bool aany = false;
                        while (fgets(aline, sizeof(aline), afp)) {
                            fprintf(stderr, "%s", aline);
                            aany = true;
                        }
                        pclose(afp);
                        if (!aany)
                            fprintf(stderr, "(no response)\n");
                        fprintf(stderr, "\n");
                    }
                }
            }
            continue;
        }
        if (strncmp(input_buf, "/alias", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                if (alias_count == 0) {
                    fprintf(stderr, "  %s(no aliases defined)%s\n", TUI_DIM, TUI_RESET);
                } else {
                    for (int ai = 0; ai < alias_count; ai++) {
                        fprintf(stderr, "  %s%-20s%s -> %s\n", TUI_BCYAN, aliases[ai].name,
                                TUI_RESET, aliases[ai].expansion);
                    }
                }
            } else {
                const char *asp = strchr(arg, ' ');
                if (!asp) {
                    bool afound = false;
                    for (int ai = 0; ai < alias_count; ai++) {
                        if (strcmp(aliases[ai].name, arg) == 0) {
                            memmove(&aliases[ai], &aliases[ai + 1],
                                    (size_t)(alias_count - ai - 1) * sizeof(aliases[0]));
                            alias_count--;
                            tui_success("alias removed");
                            afound = true;
                            break;
                        }
                    }
                    if (!afound)
                        tui_warning("alias not found");
                } else {
                    char aname[64];
                    size_t alen = (size_t)(asp - arg);
                    if (alen >= sizeof(aname))
                        alen = sizeof(aname) - 1;
                    memcpy(aname, arg, alen);
                    aname[alen] = '\0';
                    const char *expansion = asp + 1;
                    while (*expansion == ' ')
                        expansion++;
                    bool aupdated = false;
                    for (int ai = 0; ai < alias_count; ai++) {
                        if (strcmp(aliases[ai].name, aname) == 0) {
                            snprintf(aliases[ai].expansion, sizeof(aliases[0].expansion), "%s",
                                     expansion);
                            tui_success("alias updated");
                            aupdated = true;
                            break;
                        }
                    }
                    if (!aupdated) {
                        if (alias_count >= MAX_ALIASES) {
                            tui_error("alias table full");
                        } else {
                            snprintf(aliases[alias_count].name, sizeof(aliases[0].name), "%s",
                                     aname);
                            snprintf(aliases[alias_count].expansion, sizeof(aliases[0].expansion),
                                     "%s", expansion);
                            alias_count++;
                            char amsg[128];
                            snprintf(amsg, sizeof(amsg), "alias '%s' -> '%s'", aname, expansion);
                            tui_success(amsg);
                        }
                    }
                }
            }
            continue;
        }
        if (strcmp(input_buf, "/version") == 0) {
            fprintf(stderr, "  dsco v%s (built %s, %s)\n", DSCO_VERSION, BUILD_DATE, GIT_HASH);
            continue;
        }
        /* /dht — distributed peer discovery over a private Kademlia overlay */
        if (strncmp(input_buf, "/dht", 4) == 0 && (input_buf[4] == '\0' || input_buf[4] == ' ')) {
            const char *arg = input_buf + 4;
            while (*arg == ' ')
                arg++;
            dsco_dht_t *d = dsco_dht_global();
            if (strncmp(arg, "start", 5) == 0) {
                const char *key = arg + 5;
                while (*key == ' ')
                    key++;
                if (!*key)
                    key = getenv("DSCO_DHT_SWARM");
                if (!key || !*key)
                    key = "dsco-mesh";
                uint16_t mp = 7337;
                const char *mpe = getenv("DSCO_MESH_PORT");
                if (mpe && atoi(mpe) > 0)
                    mp = (uint16_t)atoi(mpe);
                uint16_t dp = 7600;
                const char *dpe = getenv("DSCO_DHT_PORT");
                if (dpe && atoi(dpe) > 0)
                    dp = (uint16_t)atoi(dpe);
                dsco_dht_config_t dc = {.udp_port = dp, .mesh_port = mp, .swarm_key = key};
                d = dsco_dht_start(&dc);
                if (d) {
                    improvement_sync_announce_all(improvement_sync_global());
                    tui_success("dht: joined overlay, announcing mesh port");
                } else
                    tui_error("dht: failed to start (need libsodium + free UDP port)");
            } else if (strcmp(arg, "find") == 0) {
                if (d) {
                    dsco_dht_find_peers(d);
                    tui_success("dht: searching for peers");
                } else
                    tui_warning("dht: not running — /dht start first");
            } else if (strncmp(arg, "boot", 4) == 0) {
                const char *hp = arg + 4;
                while (*hp == ' ')
                    hp++;
                char host[256];
                const char *colon = strrchr(hp, ':');
                if (!d)
                    tui_warning("dht: not running — /dht start first");
                else if (!colon || colon == hp)
                    tui_error("usage: /dht boot <host:port>");
                else {
                    size_t hl = (size_t)(colon - hp);
                    if (hl >= sizeof(host))
                        hl = sizeof(host) - 1;
                    memcpy(host, hp, hl);
                    host[hl] = '\0';
                    if (dsco_dht_bootstrap(d, host, (uint16_t)atoi(colon + 1)))
                        tui_success("dht: bootstrap node added");
                    else
                        tui_error("dht: could not resolve/ping bootstrap node");
                }
            } else if (strcmp(arg, "stop") == 0) {
                if (d) {
                    dsco_dht_stop(d);
                    tui_success("dht: left overlay");
                } else
                    tui_warning("dht: not running");
            } else {
                /* status (default) */
                if (!d) {
                    fprintf(stderr, "  %sdht:%s not running\n", TUI_DIM, TUI_RESET);
                    fprintf(stderr,
                            "  %s/dht start [swarm-key]%s to join a private overlay "
                            "(or set DSCO_DHT_SWARM)\n",
                            TUI_DIM, TUI_RESET);
                } else {
                    dsco_dht_stats_t s;
                    dsco_dht_get_stats(d, &s);
                    fprintf(stderr,
                            "  %sdht:%s running · nodes: %d good / %d dubious / %d cached"
                            " · incoming %d\n",
                            TUI_DIM, TUI_RESET, s.good, s.dubious, s.cached, s.incoming);
                    fprintf(stderr,
                            "  %s     peers discovered: %d · searches: %d · content keys: %d"
                            " · provider lookups: %d%s\n",
                            TUI_DIM, s.peers_found, s.searches, s.keys_provided,
                            s.provider_lookups, TUI_RESET);
                }
            }
            continue;
        }
        /* /force — tool_choice control */
        if (strncmp(input_buf, "/force", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                if (session.tool_choice[0]) {
                    fprintf(stderr, "  %stool_choice:%s %s\n", TUI_DIM, TUI_RESET,
                            session.tool_choice);
                } else {
                    fprintf(stderr, "  %stool_choice:%s auto (default)\n", TUI_DIM, TUI_RESET);
                }
                fprintf(
                    stderr,
                    "  %susage: /force <tool_name> | /force any | /force none | /force auto%s\n",
                    TUI_DIM, TUI_RESET);
            } else if (strcmp(arg, "auto") == 0) {
                session.tool_choice[0] = '\0';
                tui_success("tool_choice reset to auto");
            } else if (strcmp(arg, "any") == 0 || strcmp(arg, "none") == 0) {
                snprintf(session.tool_choice, sizeof(session.tool_choice), "%s", arg);
                char msg[64];
                snprintf(msg, sizeof(msg), "tool_choice set to %s", arg);
                tui_success(msg);
            } else {
                snprintf(session.tool_choice, sizeof(session.tool_choice), "tool:%s", arg);
                char msg[160];
                snprintf(msg, sizeof(msg), "next call will force tool: %s (resets to auto after)",
                         arg);
                tui_success(msg);
            }
            baseline_log("command", "/force", session.tool_choice, NULL);
            continue;
        }
        /* /prefill — seed assistant response */
        if (strncmp(input_buf, "/prefill", 8) == 0) {
            const char *arg = input_buf + 8;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                if (session.prefill[0]) {
                    fprintf(stderr, "  %sprefill:%s %s\n", TUI_DIM, TUI_RESET, session.prefill);
                } else {
                    fprintf(stderr, "  %sno prefill set%s\n", TUI_DIM, TUI_RESET);
                }
                fprintf(stderr, "  %susage: /prefill { (for JSON) or /prefill <text>%s\n", TUI_DIM,
                        TUI_RESET);
            } else if (strcmp(arg, "clear") == 0) {
                session.prefill[0] = '\0';
                tui_success("prefill cleared");
            } else {
                snprintf(session.prefill, sizeof(session.prefill), "%s", arg);
                char msg[128];
                snprintf(msg, sizeof(msg), "next response will start with: %s", session.prefill);
                tui_success(msg);
            }
            continue;
        }
        /* /plan — synthesize through the real plan/step/atom engine and draw
         * the hierarchy natively when the Kitty backend is active. */
        if (strncmp(input_buf, "/plan", 5) == 0 &&
            (input_buf[5] == '\0' || input_buf[5] == ' ')) {
            const char *goal = input_buf + 5;
            while (*goal == ' ')
                goal++;
            if (!*goal) {
                fprintf(stderr, "  %susage:%s /plan <goal or task>\n", TUI_DIM, TUI_RESET);
                continue;
            }
            char process_json[65536];
            structured_process_synthesize_json(goal, process_json, sizeof(process_json));
            int ui_plan_id = structured_process_create_plan_from_json(process_json);
            if (ui_plan_id < 0) {
                tui_error("could not build plan");
                continue;
            }
            tui_prepare_external_output();
            int plan_rows = pixel_tui_render_plan(stderr, ui_plan_id);
            if (plan_rows == 0) {
                char tree[32768];
                plan_tree_render(ui_plan_id, tree, sizeof(tree));
                fprintf(stderr, "%s", tree);
            } else {
                fprintf(stderr, "  %spixel plan#%d rendered%s · %d terminal rows\n",
                        TUI_BCYAN, ui_plan_id, TUI_RESET, plan_rows);
            }
            continue;
        }
        /* /json / /structured — first-class structured output contracts */
        if (strcmp(input_buf, "/json") == 0 || strcmp(input_buf, "/json on") == 0) {
            session.structured_output = true;
            session.structured_output_strict = true;
            if (!session.structured_output_name[0])
                snprintf(session.structured_output_name, sizeof(session.structured_output_name),
                         "%s", "dsco_structured_output");
            session.structured_output_error[0] = '\0';
            tui_success("structured JSON output enabled");
            continue;
        }
        if (strcmp(input_buf, "/json off") == 0 || strcmp(input_buf, "/structured off") == 0 ||
            strcmp(input_buf, "/structured clear") == 0) {
            session.structured_output = false;
            session.structured_output_strict = false;
            session.structured_output_name[0] = '\0';
            session.structured_output_schema[0] = '\0';
            session.structured_output_error[0] = '\0';
            tui_success("structured output disabled");
            continue;
        }
        if (strncmp(input_buf, "/structured", 11) == 0 &&
            (input_buf[11] == '\0' || input_buf[11] == ' ')) {
            const char *arg = input_buf + 11;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0' || strcmp(arg, "status") == 0) {
                fprintf(stderr, "  %sstructured:%s %s strict=%s name=%s\n", TUI_DIM, TUI_RESET,
                        session.structured_output ? "on" : "off",
                        session.structured_output_strict ? "true" : "false",
                        session.structured_output_name[0] ? session.structured_output_name : "-");
                if (session.structured_output_schema[0])
                    fprintf(stderr, "  %sschema:%s %.600s%s\n", TUI_DIM, TUI_RESET,
                            session.structured_output_schema,
                            strlen(session.structured_output_schema) > 600 ? "…" : "");
                if (session.structured_output_error[0])
                    fprintf(stderr, "  %slast validation:%s %s\n", TUI_DIM, TUI_RESET,
                            session.structured_output_error);
                fprintf(stderr,
                        "  %susage:%s /structured preset <deep-research|workflow-phase|claims> | "
                        "/structured schema <name> <json-schema> | /structured repair <0-5> | "
                        "/structured off\n",
                        TUI_DIM, TUI_RESET);
            } else if (strcmp(arg, "json") == 0 || strcmp(arg, "on") == 0) {
                session.structured_output = true;
                session.structured_output_strict = true;
                if (!session.structured_output_name[0])
                    snprintf(session.structured_output_name, sizeof(session.structured_output_name),
                             "%s", "dsco_structured_output");
                session.structured_output_schema[0] = '\0';
                tui_success("structured JSON object mode enabled");
            } else if (strncmp(arg, "preset ", 7) == 0) {
                const char *preset = arg + 7;
                while (*preset == ' ')
                    preset++;
                const char *schema = structured_output_preset_schema(preset);
                if (!schema) {
                    tui_error("unknown preset; use deep-research, workflow-phase, or claims");
                } else {
                    structured_output_apply_schema(&session, preset, schema);
                    char msg[128];
                    snprintf(msg, sizeof(msg), "structured preset enabled: %s", preset);
                    tui_success(msg);
                }
            } else if (strncmp(arg, "repair ", 7) == 0) {
                int n = atoi(arg + 7);
                if (n < 0 || n > 5) {
                    tui_error("repair budget must be 0..5");
                } else {
                    session.structured_output_max_repairs = n;
                    char msg[96];
                    snprintf(msg, sizeof(msg), "structured repair budget set to %d", n);
                    tui_success(msg);
                }
            } else if (strncmp(arg, "schema ", 7) == 0) {
                const char *rest = arg + 7;
                while (*rest == ' ')
                    rest++;
                const char *sp = strchr(rest, ' ');
                if (!sp || !sp[1]) {
                    tui_error("usage: /structured schema <name> <json-schema>");
                } else {
                    char name[64];
                    size_t nl = (size_t)(sp - rest);
                    if (nl >= sizeof(name))
                        nl = sizeof(name) - 1;
                    memcpy(name, rest, nl);
                    name[nl] = '\0';
                    const char *schema = sp + 1;
                    while (*schema == ' ')
                        schema++;
                    if (!json_is_valid_container(schema)) {
                        tui_error("schema must be a valid JSON object or array");
                    } else if (strlen(schema) >= sizeof(session.structured_output_schema)) {
                        tui_error("schema too large for session contract");
                    } else {
                        session.structured_output = true;
                        session.structured_output_strict = true;
                        snprintf(session.structured_output_name,
                                 sizeof(session.structured_output_name), "%s", name);
                        snprintf(session.structured_output_schema,
                                 sizeof(session.structured_output_schema), "%s", schema);
                        session.structured_output_error[0] = '\0';
                        tui_success("structured schema mode enabled");
                    }
                }
            } else if (strncmp(arg, "strict ", 7) == 0) {
                const char *v = arg + 7;
                session.structured_output_strict =
                    (strcmp(v, "on") == 0 || strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
                tui_success(session.structured_output_strict ? "strict structured output on"
                                                             : "strict structured output off");
            } else {
                tui_error("usage: /structured [status|json|off|preset <name>|repair <0-5>|strict "
                          "on|strict off|schema <name> <json-schema>]");
            }
            baseline_log("command", "/structured", arg, NULL);
            continue;
        }
        /* /web — toggle server-side web search */
        if (strcmp(input_buf, "/web") == 0 || strcmp(input_buf, "/web on") == 0 ||
            strcmp(input_buf, "/web off") == 0) {
            if (strcmp(input_buf, "/web on") == 0)
                session.web_search = true;
            else if (strcmp(input_buf, "/web off") == 0)
                session.web_search = false;
            else
                session.web_search = !session.web_search;
            char msg[64];
            snprintf(msg, sizeof(msg), "web search %s",
                     session.web_search ? "enabled" : "disabled");
            tui_success(msg);
            baseline_log("command", "/web", session.web_search ? "on" : "off", NULL);
            continue;
        }
        /* /code — toggle server-side code execution */
        if (strcmp(input_buf, "/code") == 0 || strcmp(input_buf, "/code on") == 0 ||
            strcmp(input_buf, "/code off") == 0) {
            if (strcmp(input_buf, "/code on") == 0)
                session.code_execution = true;
            else if (strcmp(input_buf, "/code off") == 0)
                session.code_execution = false;
            else
                session.code_execution = !session.code_execution;
            char msg[64];
            snprintf(msg, sizeof(msg), "code execution %s",
                     session.code_execution ? "enabled" : "disabled");
            tui_success(msg);
            baseline_log("command", "/code", session.code_execution ? "on" : "off", NULL);
            continue;
        }
        /* ── /image — image attachment help ──────────────────────────────── */
        if (strcmp(input_buf, "/image") == 0) {
            tui_info("Image attachment — two ways:\n"
                     "  \033[1m@\033[0m in the composer  → live image browser (↑/↓ navigate, "
                     "Tab/Enter insert)\n"
                     "  \033[1mAlt+I\033[0m              → paste image from system clipboard\n"
                     "  drag & drop path   → type or paste any image path directly\n"
                     "Supported: png jpg jpeg gif webp bmp tif heic heif avif");
            baseline_log("command", "/image", NULL, NULL);
            continue;
        }
        /* ── /sessions, /resume, /new, /rename — session workspace ─────── */
        if (strncmp(input_buf, "/sessions", 9) == 0 &&
            (input_buf[9] == '\0' || input_buf[9] == ' ')) {
            saved_session_entry_t *entries = session_entries_alloc();
            int count = session_load_entries(entries, DSCO_SESSION_LIST_MAX, &session);
            session_print_entries(entries, count);
            free(entries);
            baseline_log("command", "/sessions", NULL, NULL);
            continue;
        }
        if (strncmp(input_buf, "/resume", 7) == 0 &&
            (input_buf[7] == '\0' || input_buf[7] == ' ')) {
            const char *query = input_buf + 7;
            while (*query == ' ')
                query++;

            saved_session_entry_t *entries = session_entries_alloc();
            int count = session_load_entries(entries, DSCO_SESSION_LIST_MAX, &session);
            if (!query[0]) {
                session_print_entries(entries, count);
                free(entries);
                continue;
            }

            bool ambiguous = false;
            int idx = session_find_entry(entries, count, query, &ambiguous);
            if (idx < 0) {
                tui_error(ambiguous ? "session query is ambiguous; use the numeric index"
                                    : "session not found");
                if (count > 0)
                    session_print_entries(entries, count);
                free(entries);
                continue;
            }

            if (session_switch_to_file(&conv, &session, &status_bar, entries[idx].name,
                                       entries[idx].path, true)) {
                char msg[512];
                snprintf(msg, sizeof(msg), "resumed '%s' (%s, %d messages)", entries[idx].name,
                         session.model[0] ? session.model : "?", conv.count);
                tui_success(msg);
                goal_autorun_pending =
                    goal_is_active(&session) && !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                baseline_log("command", "/resume", entries[idx].name, NULL);
            } else {
                tui_error("failed to resume session");
                baseline_log("error", "/resume", "load failed", NULL);
            }
            free(entries);
            continue;
        }
        if (strncmp(input_buf, "/new", 4) == 0 && (input_buf[4] == '\0' || input_buf[4] == ' ')) {
            const char *rest = input_buf + 4;
            while (*rest == ' ')
                rest++;

            char raw_name[128] = "";
            char model_arg[128] = "";
            if (rest[0]) {
                const char *sp = strchr(rest, ' ');
                if (sp) {
                    snprintf(raw_name, sizeof(raw_name), "%.*s", (int)(sp - rest), rest);
                    while (*sp == ' ')
                        sp++;
                    snprintf(model_arg, sizeof(model_arg), "%s", sp);
                } else {
                    snprintf(raw_name, sizeof(raw_name), "%s", rest);
                }
            } else {
                time_t now = time(NULL);
                struct tm tmbuf;
                struct tm *tm = localtime_r(&now, &tmbuf);
                if (tm)
                    strftime(raw_name, sizeof(raw_name), "session-%Y%m%d-%H%M%S", tm);
                else
                    snprintf(raw_name, sizeof(raw_name), "session");
            }

            char new_name[64];
            session_sanitize_name(raw_name, new_name, sizeof(new_name));

            char cur_path[1024];
            session_file_path(session_current_name(&session), cur_path, sizeof(cur_path));
            conv_save_ex(&conv, &session, cur_path);

            conv_free(&conv);
            conv_init(&conv);
            session_reset_usage_for_new(&session);
            last_user_input[0] = '\0';
            snprintf(session.slot_name, sizeof(session.slot_name), "%s", new_name);
            if (model_arg[0]) {
                const char *resolved = model_resolve_alias(model_arg);
                snprintf(session.model, sizeof(session.model), "%s",
                         resolved ? resolved : model_arg);
                session.context_window = model_context_window(session.model);
                session.model_locked = true;
            }
            tools_set_runtime_model(session.model);
            tui_status_bar_set_model(&status_bar, session.model, session.slot_name);

            char new_path[1024];
            session_file_path(new_name, new_path, sizeof(new_path));
            conv_save_ex(&conv, &session, new_path);

            char msg[256];
            snprintf(msg, sizeof(msg), "new session '%s' (%s)", new_name,
                     session.model[0] ? session.model : "?");
            tui_success(msg);
            baseline_log("command", "/new", new_name, NULL);
            continue;
        }
        if (strncmp(input_buf, "/rename", 7) == 0 &&
            (input_buf[7] == '\0' || input_buf[7] == ' ')) {
            const char *name_arg = input_buf + 7;
            while (*name_arg == ' ')
                name_arg++;
            if (!name_arg[0]) {
                tui_error("usage: /rename <new-name>");
                continue;
            }

            char old_name[64];
            snprintf(old_name, sizeof(old_name), "%s", session_current_name(&session));
            char old_path[1024], new_path[1024], new_name[64];
            session_sanitize_name(name_arg, new_name, sizeof(new_name));
            session_file_path(old_name, old_path, sizeof(old_path));
            session_file_path(new_name, new_path, sizeof(new_path));

            snprintf(session.slot_name, sizeof(session.slot_name), "%s", new_name);
            if (conv_save_ex(&conv, &session, new_path)) {
                if (strcmp(old_path, new_path) != 0)
                    unlink(old_path);
                tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                char msg[256];
                snprintf(msg, sizeof(msg), "renamed session '%s' to '%s'", old_name, new_name);
                tui_success(msg);
                baseline_log("command", "/rename", new_name, NULL);
            } else {
                snprintf(session.slot_name, sizeof(session.slot_name), "%s",
                         strcmp(old_name, "default") == 0 ? "" : old_name);
                tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                tui_error("failed to rename session");
            }
            continue;
        }
        /* ── /slot — workspace multiplexer ──────────────────────────────── */
        if (strncmp(input_buf, "/slot", 5) == 0 && (input_buf[5] == '\0' || input_buf[5] == ' ')) {
            const char *slot_args = input_buf + 5;
            while (*slot_args == ' ')
                slot_args++;

            const char *home = getenv("HOME");
            if (!home)
                home = "/tmp";
            char slot_dir[512];
            snprintf(slot_dir, sizeof(slot_dir), "%s/.dsco/sessions", home);
            mkdir(slot_dir, 0755);

            /* /slot  or  /slot list — list all slots */
            if (slot_args[0] == '\0' || strncmp(slot_args, "list", 4) == 0) {
                saved_session_entry_t *entries = session_entries_alloc();
                int count = session_load_entries(entries, DSCO_SESSION_LIST_MAX, &session);
                session_print_entries(entries, count);
                free(entries);
                continue;
            }

            /* /slot del <name> */
            if (strncmp(slot_args, "del ", 4) == 0 || strncmp(slot_args, "delete ", 7) == 0) {
                const char *target = slot_args + (slot_args[1] == 'e' && slot_args[2] == 'l'
                                                      ? (slot_args[3] == ' ' ? 4 : 7)
                                                      : 4);
                while (*target == ' ')
                    target++;
                if (!target[0]) {
                    tui_error("usage: /slot del <name>");
                    continue;
                }
                char del_path[768];
                snprintf(del_path, sizeof(del_path), "%s/%s.json", slot_dir, target);
                if (unlink(del_path) == 0) {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "slot '%s' deleted", target);
                    tui_success(msg);
                } else {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "slot '%s' not found", target);
                    tui_error(msg);
                }
                continue;
            }

            /* /slot new <name> [model] */
            if (strncmp(slot_args, "new ", 4) == 0) {
                const char *rest = slot_args + 4;
                while (*rest == ' ')
                    rest++;
                char new_name[64] = "";
                char new_model[128] = "";
                const char *sp = strchr(rest, ' ');
                if (sp) {
                    snprintf(new_name, sizeof(new_name), "%.*s", (int)(sp - rest), rest);
                    const char *marg = sp + 1;
                    while (*marg == ' ')
                        marg++;
                    snprintf(new_model, sizeof(new_model), "%s", marg);
                } else {
                    snprintf(new_name, sizeof(new_name), "%s", rest);
                }
                if (!new_name[0]) {
                    tui_error("usage: /slot new <name> [model]");
                    continue;
                }
                char safe_new_name[64];
                session_sanitize_name(new_name, safe_new_name, sizeof(safe_new_name));

                /* Save current slot before switching */
                const char *cur_slot = session.slot_name[0] ? session.slot_name : "default";
                char cur_path[768];
                snprintf(cur_path, sizeof(cur_path), "%s/%s.json", slot_dir, cur_slot);
                conv_save_ex(&conv, &session, cur_path);

                /* Switch to new slot */
                conv_free(&conv);
                conv_init(&conv);
                session_reset_usage_for_new(&session);
                last_user_input[0] = '\0';
                snprintf(session.slot_name, sizeof(session.slot_name), "%s", safe_new_name);
                if (new_model[0]) {
                    const char *resolved = model_resolve_alias(new_model);
                    snprintf(session.model, sizeof(session.model), "%s",
                             resolved ? resolved : new_model);
                    session.context_window = model_context_window(session.model);
                    session.model_locked = true;
                    tools_set_runtime_model(session.model);
                    tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                } else {
                    tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                }
                /* Save the new (empty) slot immediately so it appears in /slot list */
                char new_path[768];
                snprintf(new_path, sizeof(new_path), "%s/%s.json", slot_dir, safe_new_name);
                conv_save_ex(&conv, &session, new_path);

                char msg[256];
                snprintf(msg, sizeof(msg), "new slot '%s'%s%s", safe_new_name,
                         new_model[0] ? " → " : "", new_model[0] ? session.model : "");
                tui_success(msg);
                baseline_log("command", "/slot new", safe_new_name, NULL);
                continue;
            }

            /* /slot <name> — switch to existing slot */
            {
                char target_name[64];
                snprintf(target_name, sizeof(target_name), "%s", slot_args);

                /* Save current slot */
                const char *cur_slot = session.slot_name[0] ? session.slot_name : "default";
                char cur_path[768];
                snprintf(cur_path, sizeof(cur_path), "%s/%s.json", slot_dir, cur_slot);
                conv_save_ex(&conv, &session, cur_path);

                /* Load target */
                char load_path[768];
                snprintf(load_path, sizeof(load_path), "%s/%s.json", slot_dir, target_name);
                if (conv_load_ex(&conv, &session, load_path)) {
                    snprintf(session.slot_name, sizeof(session.slot_name), "%s", target_name);
                    goal_autorun_pending =
                        goal_is_active(&session) && !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                    session.model_locked = true;
                    tools_set_runtime_model(session.model);
                    tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                    char msg[256];
                    snprintf(msg, sizeof(msg), "slot '%s' (%s, %d messages)", target_name,
                             session.model[0] ? session.model : "?", conv.count);
                    tui_success(msg);
                    baseline_log("command", "/slot", target_name, NULL);
                } else {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "slot '%s' not found — use /slot new %s [model]",
                             target_name, target_name);
                    tui_error(msg);
                }
                continue;
            }
        }
        if (strncmp(input_buf, "/save", 5) == 0) {
            const char *name = input_buf + 5;
            while (*name == ' ')
                name++;
            if (*name == '\0')
                name = "default";

            char dir_path[512];
            const char *home = getenv("HOME");
            if (!home)
                home = "/tmp";
            snprintf(dir_path, sizeof(dir_path), "%s/.dsco/sessions", home);
            mkdir(dir_path, 0755);

            char save_path[1024];
            snprintf(save_path, sizeof(save_path), "%s/%s.json", dir_path, name);

            if (conv_save_ex(&conv, &session, save_path)) {
                char msg[1100];
                snprintf(msg, sizeof(msg), "session saved to %s (%d messages)", save_path,
                         conv.count);
                tui_success(msg);
                baseline_log("command", "/save", save_path, NULL);
            } else {
                tui_error("failed to save session");
                baseline_log("error", "/save", "save failed", NULL);
            }
            continue;
        }
        if (strncmp(input_buf, "/load", 5) == 0) {
            const char *name = input_buf + 5;
            while (*name == ' ')
                name++;
            if (*name == '\0')
                name = "default";

            char load_path[1024];
            const char *home = getenv("HOME");
            if (!home)
                home = "/tmp";
            snprintf(load_path, sizeof(load_path), "%s/.dsco/sessions/%s.json", home, name);

            if (conv_load_ex(&conv, &session, load_path)) {
                snprintf(session.slot_name, sizeof(session.slot_name), "%s", name);
                goal_autorun_pending =
                    goal_is_active(&session) && !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
                session.model_locked = true;
                tools_set_runtime_model(session.model);
                tui_status_bar_set_model(&status_bar, session.model, session.slot_name);
                char msg[1100];
                snprintf(msg, sizeof(msg), "session loaded from %s (%d messages)", load_path,
                         conv.count);
                tui_success(msg);
                /* F18: Session diff summary */
                {
                    int tc = 0, est = 0;
                    for (int i = 0; i < conv.count; i++) {
                        for (int j = 0; j < conv.msgs[i].content_count; j++) {
                            if (conv.msgs[i].content[j].tool_name)
                                tc++;
                            if (conv.msgs[i].content[j].text)
                                est += tui_estimate_tokens(conv.msgs[i].content[j].text);
                        }
                    }
                    tui_session_diff(conv.count, tc, est, session.model);
                }
                baseline_log("command", "/load", load_path, NULL);
            } else {
                char msg[1100];
                snprintf(msg, sizeof(msg), "failed to load session '%s'", name);
                tui_error(msg);
                baseline_log("error", "/load", "load failed", NULL);
            }
            continue;
        }
        if (strcmp(input_buf, "/workspace") == 0 ||
            strcmp(input_buf, "/workspace bootstrap") == 0 ||
            strcmp(input_buf, "/workspace reload") == 0 ||
            strcmp(input_buf, "/workspace prompt") == 0) {
            if (strcmp(input_buf, "/workspace bootstrap") == 0) {
                char summary[768];
                int rc = dsco_workspace_bootstrap(summary, sizeof(summary));
                if (rc < 0)
                    tui_error(summary);
                else
                    tui_success(summary);
            } else if (strcmp(input_buf, "/workspace reload") == 0) {
                dsco_workspace_prompt_invalidate();
                tui_success("workspace prompt cache reloaded");
            } else if (strcmp(input_buf, "/workspace prompt") == 0) {
                const char *prompt = dsco_workspace_prompt();
                if (prompt && *prompt)
                    fprintf(stderr, "\n%s\n\n", prompt);
                else
                    tui_info("workspace prompt is empty");
            } else {
                dsco_workspace_status_t ws;
                char summary[768];
                dsco_workspace_status(&ws, summary, sizeof(summary));
                fprintf(stderr, "\n");
                tui_header("Workspace", TUI_BCYAN);
                fprintf(stderr, "  %sRoot:%s        %s\n", TUI_DIM, TUI_RESET,
                        dsco_workspace_root());
                fprintf(stderr, "  %sIdentity:%s    %s\n", TUI_DIM, TUI_RESET,
                        ws.has_identity ? "present" : "missing");
                fprintf(stderr, "  %sUser:%s        %s\n", TUI_DIM, TUI_RESET,
                        ws.has_user ? "present" : "missing");
                fprintf(stderr, "  %sSoul:%s        %s\n", TUI_DIM, TUI_RESET,
                        ws.has_soul ? "present" : "missing");
                fprintf(stderr, "  %sMemory:%s      %s\n", TUI_DIM, TUI_RESET,
                        ws.has_memory ? "present" : "missing");
                fprintf(stderr, "  %sSkills:%s      %d installed\n", TUI_DIM, TUI_RESET,
                        ws.installed_skills);
                fprintf(stderr, "  %sDoctrines:%s   %d active\n", TUI_DIM, TUI_RESET,
                        ws.active_doctrines);
                fprintf(stderr, "  %sAGENTS.md:%s   %d active\n", TUI_DIM, TUI_RESET,
                        ws.agents_files);
                fprintf(stderr, "  %sActive skill:%s %s\n", TUI_DIM, TUI_RESET,
                        session.active_skill[0] ? session.active_skill : "(none)");
                fprintf(stderr, "  %sLegacy prompt:%s %s\n\n", TUI_DIM, TUI_RESET,
                        ws.has_legacy_prompt ? "present" : "missing");
            }
            baseline_log("command", "/workspace", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/skills") == 0 || strncmp(input_buf, "/skills ", 8) == 0) {
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                char out[8192];
                int rc = dsco_workspace_list_skills(out, sizeof(out));
                if (rc < 0)
                    tui_error(out);
                else
                    fprintf(stderr, "\n%s\n\n", out);
            } else if (strncmp(arg, "show ", 5) == 0) {
                const char *name = arg + 5;
                while (*name == ' ')
                    name++;
                char out[16384];
                if (dsco_workspace_show_skill(name, out, sizeof(out)) < 0)
                    tui_error(out);
                else
                    fprintf(stderr, "\n%s\n\n", out);
            } else if (strncmp(arg, "use ", 4) == 0) {
                const char *name = arg + 4;
                while (*name == ' ')
                    name++;
                const char *skill = dsco_workspace_skill_prompt(name);
                if (!g_provider || !g_provider->name || !g_provider->name[0]) {
                    tui_error("select a provider before selecting a skill");
                } else if (!skill || !*skill) {
                    tui_error("skill is missing, empty, or exceeds the 32 KiB limit");
                } else {
                    char digest[65]; sha256_hex((const uint8_t *)skill, strlen(skill), digest);
                    snprintf(session.active_skill, sizeof(session.active_skill), "%s", name);
                    snprintf(session.active_skill_sha256, sizeof(session.active_skill_sha256), "%s", digest);
                    snprintf(session.active_skill_provider, sizeof(session.active_skill_provider), "%s", g_provider->name);
                    char msg[320];
                    snprintf(msg, sizeof(msg), "active skill %s · sha256=%s · provider=%s · sticky session", name, digest, g_provider->name);
                    tui_success(msg);
                    baseline_log("skill_selection", name, digest, "{\"scope\":\"sticky_session\"}");
                }
            } else if (strcmp(arg, "clear") == 0 || strcmp(arg, "off") == 0) {
                session.active_skill[0] = '\0';
                session.active_skill_sha256[0] = '\0';
                session.active_skill_provider[0] = '\0';
                tui_success("active skill cleared");
            } else {
                tui_error(
                    "usage: /skills | /skills show <name> | /skills use <name> | /skills clear");
            }
            baseline_log("command", "/skills", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/voice") == 0 || strncmp(input_buf, "/voice ", 7) == 0) {
            const char *varg = (input_buf[6] == ' ') ? input_buf + 7 : "";
            while (*varg == ' ') varg++;
            if (voice_handle_native_command(input_buf, &status_bar, true))
                continue;
            if (!strcmp(varg, "realtime") || !strcmp(varg, "realtime headphones")) {
                bool headphones = strstr(varg, "headphones") != NULL;
                if (native_voice_active())
                    voice_stop_native(&status_bar,
                                      "native voice paused for the separate Realtime session");
                (void)voice_session_run(&conv, &session, &status_bar,
                                       headphones);
                autosave(&conv, &session);
                continue;
            }
            if (strncmp(varg, "dictate", 7) || (varg[7] && varg[7] != ' ')) {
                tui_error("usage: /voice [on|off|status|help|realtime [headphones]|dictate]");
                continue;
            }
            varg += 7;
            while (*varg == ' ') varg++;
            /* Run voice recorder — blocks until speech captured and transcribed.
             * Script writes transcript to stdout; we read it into input_buf
             * and fall through to send_to_llm so it's submitted as a user turn. */
            char vcmd[512];
            const char *vscript = getenv("DSCO_VOICE_SCRIPT");
            char vpath[256];
            if (vscript && vscript[0] == '/') {
                /* DSCO_VOICE_SCRIPT is set to full path */
                snprintf(vpath, sizeof(vpath), "%s", vscript);
            } else {
                const char *home = getenv("HOME");
                snprintf(vpath, sizeof(vpath), "%s/.dsco/voice/voice_input.py", home ? home : "");
            }
            /* Optional extra flags from /voice <flags> */
            /* If DSCO_VOICE_SCRIPT is a .sh file, exec directly; otherwise run with python3 */
            {
                size_t vplen = strlen(vpath);
                bool is_sh = vplen > 3 && strcmp(vpath + vplen - 3, ".sh") == 0;
                if (is_sh)
                    snprintf(vcmd, sizeof(vcmd), "'%s' %s 2>/dev/tty", vpath, varg);
                else
                    snprintf(vcmd, sizeof(vcmd), "python3 '%s' %s 2>/dev/tty", vpath, varg);
            }
            FILE *vp = popen(vcmd, "r");
            if (!vp) {
                tui_error("voice: failed to launch recorder");
                continue;
            }
            char vtranscript[MAX_INPUT_LINE] = {0};
            if (!fgets(vtranscript, sizeof(vtranscript), vp)) {
                pclose(vp);
                tui_error("voice: no transcript received");
                continue;
            }
            pclose(vp);
            /* Trim trailing newline */
            size_t vl = strlen(vtranscript);
            while (vl > 0 && (vtranscript[vl - 1] == '\n' || vtranscript[vl - 1] == '\r'))
                vtranscript[--vl] = '\0';
            if (vl == 0) {
                tui_error("voice: empty transcript");
                continue;
            }
            snprintf(input_buf, MAX_INPUT_LINE, "%s", vtranscript);
            baseline_log("command", "/voice", input_buf, NULL);
            goto send_to_llm;
        }
        if (strcmp(input_buf, "/topology") == 0 || strncmp(input_buf, "/topology ", 10) == 0) {
            const char *arg = input_buf + 9;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                fprintf(stderr, "\n");
                tui_header("Topology", TUI_BYELLOW);
                fprintf(stderr, "  %sActive:%s      %s\n", TUI_DIM, TUI_RESET,
                        session.active_topology[0] ? session.active_topology : "(none)");
                fprintf(stderr, "  %sAuto:%s        %s\n", TUI_DIM, TUI_RESET,
                        session.topology_auto ? "on" : "off");
                fprintf(stderr,
                        "  %sUsage:%s       /topology list | show <name> | use <name> | run <name> "
                        "<task> | auto | off\n\n",
                        TUI_DIM, TUI_RESET);
            } else if (strcmp(arg, "list") == 0) {
                print_topology_registry_brief();
            } else if (strncmp(arg, "show ", 5) == 0) {
                const char *name = arg + 5;
                while (*name == ' ')
                    name++;
                const topology_t *topo = topology_find(name);
                if (!topo)
                    tui_error("topology not found");
                else
                    print_topology_summary(topo);
            } else if (strncmp(arg, "use ", 4) == 0) {
                const char *name = arg + 4;
                while (*name == ' ')
                    name++;
                const topology_t *topo = topology_find(name);
                if (!topo) {
                    tui_error("topology not found");
                } else {
                    snprintf(session.active_topology, sizeof(session.active_topology), "%s",
                             topo->name);
                    session.topology_auto = false;
                    char msg[192];
                    snprintf(msg, sizeof(msg), "active topology set to %s", topo->name);
                    tui_success(msg);
                }
            } else if (strncmp(arg, "run ", 4) == 0) {
                char *copy = safe_strdup(arg + 4);
                char *name = copy;
                while (*name == ' ')
                    name++;
                char *task = name;
                while (*task && *task != ' ')
                    task++;
                if (*task) {
                    *task++ = '\0';
                    while (*task == ' ')
                        task++;
                }
                const topology_t *topo = topology_find(name);
                if (!topo || !task || !*task) {
                    tui_error("usage: /topology run <name> <task>");
                } else {
                    char saved_topology[sizeof(session.active_topology)];
                    bool saved_auto = session.topology_auto;
                    snprintf(saved_topology, sizeof(saved_topology), "%s", session.active_topology);
                    snprintf(session.active_topology, sizeof(session.active_topology), "%s",
                             topo->name);
                    session.topology_auto = false;
                    begin_interactive_user_turn(&session);
                    (void)run_topology_prompt(&session, api_key, &conv, task, &last_input_tokens);
                    snprintf(session.active_topology, sizeof(session.active_topology), "%s",
                             saved_topology);
                    session.topology_auto = saved_auto;
                }
                free(copy);
            } else if (strcmp(arg, "auto") == 0 || strcmp(arg, "auto on") == 0) {
                session.topology_auto = true;
                session.active_topology[0] = '\0';
                tui_success("topology auto-selection enabled");
            } else if (strcmp(arg, "off") == 0 || strcmp(arg, "clear") == 0 ||
                       strcmp(arg, "auto off") == 0) {
                session.topology_auto = false;
                session.active_topology[0] = '\0';
                tui_success("topology selection disabled");
            } else {
                tui_error("usage: /topology list | show <name> | use <name> | run <name> <task> | "
                          "auto | off");
            }
            baseline_log("command", "/topology",
                         session.active_topology[0] ? session.active_topology : NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/swarm") == 0 || strncmp(input_buf, "/swarm ", 7) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if ((*arg == '\0' || strcmp(arg, "ui") == 0) && !pixel_tui_session_active()) {
                tui_swarm_dock_show(true);
                if (!tui_swarm_dock_focused()) tui_swarm_dock_toggle_focus();
            } else if (strcmp(arg, "hide") == 0) {
                tui_swarm_dock_show(false);
            } else if (*arg == '\0' || strcmp(arg, "status") == 0 || strcmp(arg, "list") == 0) {
                print_swarm_summary(-1, true);
            } else if (strncmp(arg, "show ", 5) == 0) {
                int gid = atoi(arg + 5);
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                if (gid < 0 || gid >= sw->group_count)
                    tui_error("invalid group id");
                else
                    print_swarm_summary(gid, true);
            } else if (strncmp(arg, "wait ", 5) == 0) {
                int gid = -1;
                int timeout = 300;
                if (sscanf(arg + 5, "%d %d", &gid, &timeout) < 1) {
                    tui_error("usage: /swarm wait <group_id> [timeout_s]");
                } else {
                    SWARM_PROGRESS_GUARD;
                    swarm_t *sw = tools_swarm_instance();
                    if (gid < 0 || gid >= sw->group_count || !sw->groups[gid].active) {
                        tui_error("invalid group id");
                    } else {
                        char in[192];
                        char out[MAX_RESPONSE_SIZE];
                        snprintf(in, sizeof(in),
                                 "{\"action\":\"collect\",\"group_id\":%d,\"group_generation\":\"%s\",\"timeout\":%d}",
                                 gid, sw->groups[gid].generation, timeout);
                        if (!tools_execute("swarm", in, out, sizeof(out))) {
                            tui_error(out);
                        } else {
                            print_swarm_summary(gid, true);
                        }
                    }
                }
            } else if (strncmp(arg, "kill-group ", 11) == 0) {
                int gid = atoi(arg + 11);
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                if (gid < 0 || gid >= sw->group_count) {
                    tui_error("invalid group id");
                } else {
                    swarm_group_kill(sw, gid);
                    swarm_poll(sw, 0);
                    tui_success("swarm group terminated");
                    print_swarm_summary(gid, true);
                }
            } else if (strncmp(arg, "kill ", 5) == 0) {
                int aid = atoi(arg + 5);
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                if (!swarm_kill(sw, aid))
                    tui_error("agent not running");
                else {
                    tui_success("swarm agent terminated");
                    print_swarm_summary(-1, true);
                }
            } else {
                tui_error("usage: /swarm | hide | status | show <group_id> | wait <group_id> [timeout_s] "
                          "| kill <agent_id> | kill-group <group_id>");
            }
            baseline_log("command", "/swarm", arg && *arg ? arg : NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/identity") == 0 || strcmp(input_buf, "/user") == 0 ||
            strcmp(input_buf, "/soul") == 0 || strcmp(input_buf, "/memory") == 0) {
            const char *doc = input_buf + 1;
            char out[16384];
            if (dsco_workspace_read_doc(doc, out, sizeof(out)) < 0)
                tui_error(out);
            else
                fprintf(stderr, "\n%s\n\n", out);
            baseline_log("command", doc, NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/setup") == 0 || strcmp(input_buf, "/setup --force") == 0) {
            bool force = (strcmp(input_buf, "/setup --force") == 0);
            char summary[768];
            int discovered = dsco_setup_autopopulate(force, true, summary, sizeof(summary));
            if (discovered < 0) {
                tui_error(summary);
                baseline_log("setup", "setup_failed", summary, NULL);
            } else {
                tui_success(summary);
                baseline_log("setup", force ? "setup_force" : "setup", summary, NULL);
            }
            continue;
        }
        if (strcmp(input_buf, "/setup report") == 0) {
            char report[32768];
            if (dsco_setup_report(report, sizeof(report)) < 0) {
                tui_error("setup report failed");
                baseline_log("setup", "setup_report_failed", NULL, NULL);
            } else {
                fprintf(stderr, "\n%s\n", report);
                baseline_log("setup", "setup_report", dsco_setup_env_path(), NULL);
            }
            continue;
        }
        /* ── /agents ──────────────────────────────────────────────── */
        if (strcmp(input_buf, "/agents") == 0 || strncmp(input_buf, "/agents ", 8) == 0) {
            agent_profiles_init();
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            bool agents_resume_pixel =
                (strncmp(arg, "new ", 4) == 0 || strncmp(arg, "edit ", 5) == 0) &&
                pixel_tui_session_active() &&
                !pixel_tui_session_terminal_suspended();
            if (agents_resume_pixel)
                pixel_tui_session_suspend_terminal(stderr);

            if (*arg == '\0' || strcmp(arg, "list") == 0) {
                /* List all profiles */
                int n = agent_profiles_count();
                const char *active = agent_profile_active_name();
                fprintf(stderr, "\n");
                tui_header("Agent Profiles", TUI_BCYAN);
                bool use_rgb = tui_detect_color_level() >= TUI_COLOR_256;
                if (n == 0) {
                    fprintf(stderr, "  %sno profiles defined%s  %s/agents new <name>%s\n", TUI_DIM,
                            TUI_RESET, TUI_DIM, TUI_RESET);
                } else {
                    for (int i = 0; i < n; i++) {
                        const agent_profile_t *p = agent_profile_get(i);
                        bool is_active = (active && strcmp(active, p->name) == 0);
                        /* ⏺ name  description  groups:N tools:N  [active] */
                        if (use_rgb) {
                            fprintf(stderr,
                                    "  \033[38;2;255;95;0m" TUI_RECORD "\033[0m"
                                    " \033[1m%-18s\033[0m  \033[2m%s\033[0m",
                                    p->name, p->description[0] ? p->description : "no description");
                        } else {
                            fprintf(
                                stderr, "  " TUI_ORANGE TUI_RECORD TUI_RESET " %s%-18s%s  %s%s%s",
                                TUI_BOLD, p->name, TUI_RESET, TUI_DIM,
                                p->description[0] ? p->description : "no description", TUI_RESET);
                        }
                        /* group/tool counts */
                        if (p->group_count > 0 || p->tool_count > 0) {
                            fprintf(stderr, "  %s", TUI_DIM);
                            if (p->group_count > 0)
                                fprintf(stderr, "%d groups", p->group_count);
                            if (p->group_count > 0 && p->tool_count > 0)
                                fprintf(stderr, " + ");
                            if (p->tool_count > 0)
                                fprintf(stderr, "%d tools", p->tool_count);
                            fprintf(stderr, "%s", TUI_RESET);
                        }
                        /* active badge */
                        if (is_active)
                            fprintf(stderr, "  %s● active%s", TUI_BGREEN, TUI_RESET);
                        fprintf(stderr, "\n");
                    }
                }
                fprintf(stderr,
                        "\n  %suse <name> · off · show <name> · new <name> · edit <name> · delete "
                        "<name> · groups%s\n\n",
                        TUI_DIM, TUI_RESET);

            } else if (strncmp(arg, "use ", 4) == 0) {
                const char *name = arg + 4;
                while (*name == ' ')
                    name++;
                if (!*name) {
                    tui_error("usage: /agents use <name>");
                    goto agents_done;
                }
                if (!agent_profile_find(name)) {
                    char err[128];
                    snprintf(err, sizeof(err), "profile not found: %s", name);
                    tui_error(err);
                    goto agents_done;
                }
                agent_profile_set_active(name);
                tools_set_profile_filter(agent_profile_tool_allowed);
                char ok[128];
                snprintf(ok, sizeof(ok), "agent profile active: %s", name);
                tui_success(ok);

            } else if (strcmp(arg, "off") == 0) {
                agent_profile_set_active(NULL);
                tools_clear_profile_filter();
                tui_success("agent profile deactivated — all tools available");

            } else if (strncmp(arg, "show ", 5) == 0) {
                const char *name = arg + 5;
                while (*name == ' ')
                    name++;
                const agent_profile_t *p = agent_profile_find(name);
                if (!p) {
                    char err[128];
                    snprintf(err, sizeof(err), "profile not found: %s", name);
                    tui_error(err);
                    goto agents_done;
                }
                fprintf(stderr, "\n");
                tui_header(p->name, TUI_BCYAN);
                fprintf(stderr, "  %sdescription  %s%s\n", TUI_DIM, TUI_RESET, p->description);
                if (p->model_hint[0])
                    fprintf(stderr, "  %smodel        %s%s\n", TUI_DIM, TUI_RESET, p->model_hint);
                if (p->budget_usd > 0)
                    fprintf(stderr, "  %sbudget       %s$%.4f\n", TUI_DIM, TUI_RESET,
                            p->budget_usd);
                if (p->prompt_prefix[0])
                    fprintf(stderr, "  %sprompt       %s%s\n", TUI_DIM, TUI_RESET,
                            p->prompt_prefix);
                if (p->group_count > 0) {
                    fprintf(stderr, "  %sgroups       %s", TUI_DIM, TUI_RESET);
                    for (int i = 0; i < p->group_count; i++)
                        fprintf(stderr, "%s%s", i > 0 ? "  " : "", p->groups[i]);
                    fprintf(stderr, "\n");
                }
                if (p->tool_count > 0) {
                    fprintf(stderr, "  %stools (%d)%s\n", TUI_DIM, p->tool_count, TUI_RESET);
                    for (int i = 0; i < p->tool_count; i++)
                        fprintf(stderr, "    %s%s%s\n", TUI_DIM, p->tools[i], TUI_RESET);
                }
                if (p->group_count == 0 && p->tool_count == 0)
                    fprintf(stderr, "  %sfilter        none  (all tools available)%s\n", TUI_DIM,
                            TUI_RESET);
                fprintf(stderr, "\n");

            } else if (strncmp(arg, "new ", 4) == 0) {
                const char *name = arg + 4;
                while (*name == ' ')
                    name++;
                if (!*name) {
                    tui_error("usage: /agents new <name>");
                    goto agents_done;
                }
                if (agent_profile_find(name)) {
                    char err[128];
                    snprintf(err, sizeof(err), "profile already exists: %s (use /agents edit)",
                             name);
                    tui_error(err);
                    goto agents_done;
                }
                agent_profile_t p;
                memset(&p, 0, sizeof(p));
                snprintf(p.name, sizeof(p.name), "%s", name);

                /* Interactive prompts */
                fprintf(stderr, "  %sdescription%s  ", TUI_DIM, TUI_RESET);
                fflush(stderr);
                char line[256];
                if (fgets(line, sizeof(line), stdin)) {
                    line[strcspn(line, "\n")] = '\0';
                    snprintf(p.description, sizeof(p.description), "%s", line);
                }

                fprintf(stderr, "  %stool groups%s  %s(comma-sep, enter for all)%s\n", TUI_DIM,
                        TUI_RESET, TUI_DIM, TUI_RESET);
                fprintf(stderr,
                        "  %sfile_io  git  network  shell  code  crypto  swarm  ast  pipeline  "
                        "math  search  general  market  prediction  memory%s\n",
                        TUI_DIM, TUI_RESET);
                fprintf(stderr, "  > ");
                fflush(stderr);
                if (fgets(line, sizeof(line), stdin)) {
                    line[strcspn(line, "\n")] = '\0';
                    char *tok = strtok(line, ", ");
                    while (tok && p.group_count < AP_MAX_GROUPS) {
                        while (*tok == ' ')
                            tok++;
                        if (*tok)
                            snprintf(p.groups[p.group_count++], 32, "%s", tok);
                        tok = strtok(NULL, ", ");
                    }
                }

                fprintf(stderr, "  %smodel hint%s   ", TUI_DIM, TUI_RESET);
                fflush(stderr);
                if (fgets(line, sizeof(line), stdin)) {
                    line[strcspn(line, "\n")] = '\0';
                    snprintf(p.model_hint, sizeof(p.model_hint), "%s", line);
                }

                if (agent_profile_save(&p)) {
                    char ok[128];
                    snprintf(ok, sizeof(ok), "profile created: %s", name);
                    tui_success(ok);
                    fprintf(stderr, "  %s/agents use %s%s\n\n", TUI_DIM, name, TUI_RESET);
                } else {
                    tui_error("failed to save profile");
                }

            } else if (strncmp(arg, "edit ", 5) == 0) {
                const char *name = arg + 5;
                while (*name == ' ')
                    name++;
                agent_profile_t *existing = agent_profile_find(name);
                if (!existing) {
                    char err[128];
                    snprintf(err, sizeof(err), "profile not found: %s", name);
                    tui_error(err);
                    goto agents_done;
                }
                agent_profile_t p = *existing;

                fprintf(stderr, "  %sediting profile: %s%s\n", TUI_DIM, name, TUI_RESET);
                fprintf(stderr, "  %sdescription [%s]:%s ", TUI_DIM, p.description, TUI_RESET);
                fflush(stderr);
                char line[512];
                if (fgets(line, sizeof(line), stdin)) {
                    line[strcspn(line, "\n")] = '\0';
                    if (line[0])
                        snprintf(p.description, sizeof(p.description), "%s", line);
                }

                fprintf(stderr, "  %stool groups (comma-sep, enter to keep current):%s\n", TUI_DIM,
                        TUI_RESET);
                if (p.group_count > 0) {
                    fprintf(stderr, "  %scurrent: ", TUI_DIM);
                    for (int i = 0; i < p.group_count; i++)
                        fprintf(stderr, "%s%s", i > 0 ? "," : "", p.groups[i]);
                    fprintf(stderr, "%s\n", TUI_RESET);
                }
                fprintf(stderr,
                        "  %savailable: "
                        "file_io,git,network,shell,code,crypto,swarm,ast,pipeline,math,search,"
                        "general,market,prediction,memory%s\n",
                        TUI_DIM, TUI_RESET);
                fprintf(stderr, "  > ");
                fflush(stderr);
                if (fgets(line, sizeof(line), stdin)) {
                    line[strcspn(line, "\n")] = '\0';
                    if (line[0]) {
                        p.group_count = 0;
                        char *tok = strtok(line, ", ");
                        while (tok && p.group_count < AP_MAX_GROUPS) {
                            while (*tok == ' ')
                                tok++;
                            if (*tok)
                                snprintf(p.groups[p.group_count++], 32, "%s", tok);
                            tok = strtok(NULL, ", ");
                        }
                    }
                }

                fprintf(stderr, "  %smodel hint [%s]:%s ", TUI_DIM, p.model_hint, TUI_RESET);
                fflush(stderr);
                if (fgets(line, sizeof(line), stdin)) {
                    line[strcspn(line, "\n")] = '\0';
                    if (line[0])
                        snprintf(p.model_hint, sizeof(p.model_hint), "%s", line);
                }

                if (agent_profile_save(&p)) {
                    /* Re-apply filter if this is the active profile */
                    const char *an = agent_profile_active_name();
                    if (an && strcmp(an, name) == 0)
                        tools_set_profile_filter(agent_profile_tool_allowed);
                    char ok[128];
                    snprintf(ok, sizeof(ok), "profile updated: %s", name);
                    tui_success(ok);
                } else {
                    tui_error("failed to save profile");
                }

            } else if (strncmp(arg, "delete ", 7) == 0) {
                const char *name = arg + 7;
                while (*name == ' ')
                    name++;
                if (!agent_profile_find(name)) {
                    char err[128];
                    snprintf(err, sizeof(err), "profile not found: %s", name);
                    tui_error(err);
                    goto agents_done;
                }
                bool was_active = false;
                const char *an = agent_profile_active_name();
                if (an && strcmp(an, name) == 0)
                    was_active = true;
                if (agent_profile_delete(name)) {
                    if (was_active)
                        tools_clear_profile_filter();
                    char ok[128];
                    snprintf(ok, sizeof(ok), "profile deleted: %s", name);
                    tui_success(ok);
                } else {
                    tui_error("failed to delete profile");
                }

            } else if (strcmp(arg, "groups") == 0) {
                fprintf(stderr, "\n");
                tui_header("Tool Groups", TUI_BCYAN);
                static const char *groups[] = {"file_io",  "git",        "network", "shell",
                                               "code",     "crypto",     "swarm",   "ast",
                                               "pipeline", "math",       "search",  "general",
                                               "market",   "prediction", "memory",  NULL};
                static const char *descs[] = {"file read/write/edit, directory ops",
                                              "git status/log/diff/commit/branch",
                                              "HTTP, DNS, ping, port scan, websocket",
                                              "bash execution, compile, run",
                                              "code analysis, snippets, eval",
                                              "hashing, encoding, HMAC",
                                              "agent spawning, swarm management",
                                              "AST analysis, self-inspection",
                                              "pipeline construction and execution",
                                              "math, statistics, calculations",
                                              "web search, document search",
                                              "general purpose utilities",
                                              "trading, market data, orders",
                                              "prediction markets (Kalshi, Polymarket)",
                                              "memory tiers, semantic search",
                                              NULL};
                bool use_rgb2 = tui_detect_color_level() >= TUI_COLOR_256;
                for (int i = 0; groups[i]; i++) {
                    if (use_rgb2)
                        fprintf(stderr,
                                "  \033[38;2;255;95;0m" TUI_RECORD "\033[0m"
                                " \033[1m%-14s\033[0m  \033[2m%s\033[0m\n",
                                groups[i], descs[i]);
                    else
                        fprintf(stderr, "  " TUI_ORANGE TUI_RECORD TUI_RESET " %s%-14s%s  %s%s%s\n",
                                TUI_BOLD, groups[i], TUI_RESET, TUI_DIM, descs[i], TUI_RESET);
                }
                fprintf(stderr, "\n");
            } else {
                tui_error("usage: /agents [list | use <name> | off | show <name> | new <name> | "
                          "edit <name> | delete <name> | groups]");
            }
        agents_done:
            if (agents_resume_pixel)
                pixel_tui_session_resume_terminal(stderr);
            baseline_log("command", "/agents", arg && *arg ? arg : NULL, NULL);
            continue;
        }

        if (strcmp(input_buf, "/tools") == 0) {
            int count;
            const tool_def_t *tools = tools_get_all(&count);
            fprintf(stderr, "\n");
            tui_header("Tools", TUI_BCYAN);

            const char *last_prefix = "";
            for (int i = 0; i < count; i++) {
                const char *name = tools[i].name;
                const char *category = "misc";
                if (strstr(name, "file") || strstr(name, "read") || strstr(name, "write") ||
                    strstr(name, "edit") || strstr(name, "append") || strstr(name, "mkdir") ||
                    strstr(name, "tree") || strstr(name, "wc") || strstr(name, "head") ||
                    strstr(name, "tail") || strstr(name, "symlink") || strstr(name, "page") ||
                    strcmp(name, "list_directory") == 0 || strcmp(name, "find_files") == 0 ||
                    strcmp(name, "grep_files") == 0 || strcmp(name, "chmod") == 0 ||
                    strcmp(name, "move_file") == 0 || strcmp(name, "copy_file") == 0 ||
                    strcmp(name, "delete_file") == 0 || strcmp(name, "file_info") == 0)
                    category = "file";
                else if (strstr(name, "git"))
                    category = "git";
                else if (strstr(name, "agent") || strstr(name, "swarm") || strstr(name, "spawn"))
                    category = "swarm";
                else if (strstr(name, "self_") || strstr(name, "inspect") ||
                         strstr(name, "call_graph") || strstr(name, "dependency"))
                    category = "ast";
                else if (strstr(name, "http") || strstr(name, "curl") || strstr(name, "dns") ||
                         strstr(name, "ping") || strstr(name, "port") || strstr(name, "net") ||
                         strstr(name, "cert") || strstr(name, "whois") ||
                         strstr(name, "download") || strstr(name, "upload") ||
                         strstr(name, "websocket") || strstr(name, "traceroute") ||
                         strcmp(name, "market_quote") == 0)
                    category = "network";
                else if (strstr(name, "docker"))
                    category = "docker";
                else if (strstr(name, "ssh") || strstr(name, "scp"))
                    category = "remote";
                else if (strstr(name, "compile") || strstr(name, "run_") ||
                         strcmp(name, "bash") == 0)
                    category = "exec";

                if (strcmp(category, last_prefix) != 0) {
                    last_prefix = category;
                    const char *cat_color = TUI_DIM;
                    if (strcmp(category, "swarm") == 0)
                        cat_color = TUI_BYELLOW;
                    else if (strcmp(category, "ast") == 0)
                        cat_color = TUI_BMAGENTA;
                    fprintf(stderr, "  %s%s%s\n", cat_color, category, TUI_RESET);
                }
                /* Show call count from metrics if any */
                const tool_metric_t *tm = tool_metrics_get(&tool_metrics, tools[i].name);
                if (tm && tm->calls > 0) {
                    fprintf(stderr, "    %s%-22s%s %s%3dx%s %s%s%s\n", TUI_CYAN, tools[i].name,
                            TUI_RESET, TUI_BWHITE, tm->calls, TUI_RESET, TUI_DIM,
                            tools[i].description, TUI_RESET);
                } else {
                    fprintf(stderr, "    %s%-22s%s     %s%s%s\n", TUI_CYAN, tools[i].name,
                            TUI_RESET, TUI_DIM, tools[i].description, TUI_RESET);
                }
            }
            /* List MCP/external tools grouped by server */
            external_tool_snapshot_t ext = tools_external_snapshot();
            if (ext.count > 0) {
                fprintf(stderr, "  %smcp%s\n", TUI_BYELLOW, TUI_RESET);
                for (int i = 0; i < ext.count; i++) {
                    const tool_metric_t *tm = tool_metrics_get(&tool_metrics, ext.items[i].name);
                    if (tm && tm->calls > 0) {
                        fprintf(stderr, "    %s%-22s%s %s%3dx%s %s%s%s\n", TUI_CYAN,
                                ext.items[i].name, TUI_RESET, TUI_BWHITE, tm->calls, TUI_RESET,
                                TUI_DIM, ext.items[i].description, TUI_RESET);
                    } else {
                        fprintf(stderr, "    %s%-22s%s     %s%s%s\n", TUI_CYAN,
                                ext.items[i].name, TUI_RESET, TUI_DIM, ext.items[i].description,
                                TUI_RESET);
                    }
                }
            }
            fprintf(stderr, "\n  %s%d builtin + %d MCP + web_search + code_execution%s\n\n",
                    TUI_DIM, count, ext.count, TUI_RESET);
            tools_external_snapshot_free(&ext);
            baseline_log("command", "/tools", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/help") == 0) {
            if (pixel_tui_session_active()) {
                pixel_tui_session_show_commands(stderr, s_slash_commands,
                                                slash_commands_count());
                baseline_log("command", "/help", NULL, NULL);
                continue;
            }
            fprintf(stderr, "\n");
            tui_header("Commands", TUI_BCYAN);
            fprintf(stderr, "  %s/clear%s       reset conversation\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/model [name]%s switch model (glm52/kimi/opus/sonnet/haiku)\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/effort [lvl]%s set effort (%s)\n", TUI_CYAN, TUI_RESET,
                    dsco_effort_options());
            fprintf(stderr, "  %s/cost%s        show reported cost + inference estimates\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/usage%s       show ChatGPT Codex account usage + limits\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/context%s     show token usage\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/goal [cmd]%s   set goal; inspect queue/criteria/budget/turns; pause/resume/clear\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/compact%s     trim conversation history\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/undo%s        remove last exchange\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/retry [model]%s re-run last message\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/diff [--staged]%s show git diff\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/note <text>%s add annotation to context\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/add-dir [path]%s inject directory listing into context\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/save [name]%s save session\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/load [name]%s load session\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/sessions%s   list saved sessions with preview metadata\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/buffers%s    list persistent named buffers\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/buffer [cmd]%s new/open/view/read/append buffers; JSON for all options\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/resume <q>%s  resume by index, name, or title search\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/new [name]%s  start a fresh named session\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/rename <n>%s  rename the current session\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/workspace%s  show claw workspace status\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/workspace bootstrap%s create missing workspace files\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/workspace reload%s reload composed workspace prompt\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/skills%s     list installed skills\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/skills use [name]%s activate one skill for future turns\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/skills show [name]%s print a skill body\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/identity%s   show workspace identity file\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/user%s       show workspace user file\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/soul%s       show workspace soul file\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/memory%s     show workspace memory file\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/setup%s      save API keys to %s\n", TUI_CYAN, TUI_RESET,
                    dsco_setup_env_path());
            fprintf(stderr, "  %s/force [tool]%s force next tool call\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/web%s        toggle web search\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/code%s       toggle code execution\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/budget [$]%s  set cost budget\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/exec <backend> <prompt>%s  run via external CLI\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/claude <prompt>%s  shorthand: /exec claude\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/codex <prompt>%s   shorthand: /exec codex\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/thinking [auto|>=1024]%s set thinking budget (in tokens)\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/trust [tier]%s set trust tier (trusted/standard/untrusted)\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/agents%s     define named tool-filtered agent profiles\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/topology%s   list/show/use/run topologies\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/swarm%s      inspect/wait/kill swarm agents and groups\n",
                    TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/status%s     full session status\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/tools%s      list all tools\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/plugins%s    list loaded plugins\n", TUI_CYAN, TUI_RESET);
            fprintf(
                stderr,
                "  %s/plugins validate [manifest] [lock]%s validate plugin manifest + lockfile\n",
                TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/mcp%s        show MCP servers + tools\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/provider%s   show/detect API provider\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/version%s    show version + build info\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/features%s   toggle UI features (F1-F40)\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/perf%s       latency waterfall + throughput\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/minimap%s    conversation minimap\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/dashboard%s  rich session overview panel\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/top%s        tool leaderboard by calls\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %s/flame%s      flame timeline for tool executions\n", TUI_CYAN,
                    TUI_RESET);
            fprintf(stderr, "  %s/help%s       show this help\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "  %squit%s        exit dsco\n", TUI_CYAN, TUI_RESET);
            fprintf(stderr, "\n");
            tui_header("Images", TUI_BMAGENTA);
            fprintf(stderr, "  %sDrag & drop image files into the prompt:%s\n", TUI_DIM, TUI_RESET);
            fprintf(stderr, "  %s\"describe /path/to/screenshot.png\"%s\n", TUI_DIM, TUI_RESET);
            fprintf(
                stderr,
                "  %sSupported: .png .jpg .jpeg .gif .webp .bmp .tif .tiff .heic .heif .avif%s\n\n",
                TUI_DIM, TUI_RESET);
            tui_header("Swarm", TUI_BYELLOW);
            fprintf(stderr, "  %sSpawn sub-agents for parallel work:%s\n", TUI_DIM, TUI_RESET);
            fprintf(stderr, "  %s\"spawn 3 agents to build a REST API, frontend, and tests\"%s\n\n",
                    TUI_DIM, TUI_RESET);
            tui_header("AST Introspection", TUI_BMAGENTA);
            fprintf(stderr, "  %sAnalyze C codebases at the AST level:%s\n", TUI_DIM, TUI_RESET);
            fprintf(
                stderr,
                "  %s\"inspect your own source code and find the most complex functions\"%s\n\n",
                TUI_DIM, TUI_RESET);
            tui_header("Crypto", TUI_BRED);
            fprintf(stderr, "  %sSHA-256, MD5, HMAC, UUID, HKDF, JWT — all pure C:%s\n", TUI_DIM,
                    TUI_RESET);
            fprintf(stderr, "  %s\"hash this file with SHA-256\" or \"generate 5 UUIDs\"%s\n\n",
                    TUI_DIM, TUI_RESET);
            tui_header("Pipeline", TUI_BGREEN);
            fprintf(stderr, "  %sCoroutine-powered streaming data transforms:%s\n", TUI_DIM,
                    TUI_RESET);
            fprintf(stderr, "  %s\"pipe this log through filter:error|sort|uniq|head:20\"%s\n\n",
                    TUI_DIM, TUI_RESET);
            tui_header("Eval", TUI_BCYAN);
            fprintf(stderr, "  %sMath engine with 50+ functions:%s\n", TUI_DIM, TUI_RESET);
            fprintf(stderr, "  %s\"eval sqrt(2)^3 + sin(pi/4)\" or \"big_factorial 100\"%s\n\n",
                    TUI_DIM, TUI_RESET);
            baseline_log("command", "/help", NULL, NULL);
            continue;
        }
        if (strncmp(input_buf, "/plugins validate", 17) == 0) {
            const char *arg = input_buf + 17;
            while (*arg == ' ')
                arg++;

            char *copy = safe_strdup(arg);
            char *manifest_path = NULL;
            char *lock_path = NULL;
            if (*copy) {
                manifest_path = strtok(copy, " \t");
                lock_path = strtok(NULL, " \t");
            }

            char out[2048];
            bool ok = plugin_validate_manifest_and_lock(manifest_path, lock_path, out, sizeof(out));
            if (ok)
                tui_success(out);
            else
                tui_error(out);
            baseline_log("command", "/plugins validate", out, NULL);
            free(copy);
            continue;
        }
        if (strcmp(input_buf, "/plugins") == 0) {
            char buf[4096];
            plugin_list(&g_plugins, buf, sizeof(buf));
            fprintf(stderr, "\n%s\n", buf);
            baseline_log("command", "/plugins", NULL, NULL);
            continue;
        }
        if (!strcmp(input_buf, "/mcp add") || !strncmp(input_buf, "/mcp add ", 9)) {
            const char *name = input_buf + 8;
            while (*name == ' ') ++name;
            if (!*name) { tui_info("usage: /mcp add <name>"); continue; }
            if (__atomic_load_n(&g_mcp_bg_active, __ATOMIC_ACQUIRE)) {
                tui_info("MCP loading in background; retry once loaded"); continue;
            }
            mcp_bg_init_join();
            int added = mcp_add_server(&g_mcp, name);
            if (added > 0) mcp_register_discovered_tools(&g_mcp);
            tui_info(added > 0 ? "MCP server connected" : added == 0 ? "MCP server already connected" : "MCP server not available");
            continue;
        }
        if (strcmp(input_buf, "/mcp") == 0 || strcmp(input_buf, "/mcp reload") == 0) {
            /* Do not join an active loader or inspect its mutable registry.
             * The release/acquire pair publishes the completed catalog. */
            if (__atomic_load_n(&g_mcp_bg_active, __ATOMIC_ACQUIRE)) {
                tui_info("MCP loading in background; you can keep typing");
                continue;
            }
            if (strcmp(input_buf, "/mcp reload") == 0) {
                /* Reap only a completed worker, then reload asynchronously. */
                mcp_bg_init_join();
                mcp_shutdown(&g_mcp);
                tools_reset_external();
                if (mcp_bg_init_start(enable_pane ? &status_bar : NULL))
                    tui_info("MCP reloading in background; you can keep typing");
            } else {
                fprintf(stderr, "\n");
                tui_header("MCP Servers", TUI_BCYAN);
                if (g_mcp.server_count == 0) {
                    fprintf(stderr, "  %sno MCP servers configured%s\n", TUI_DIM, TUI_RESET);
                    fprintf(stderr,
                            "  %sDSCO scans ~/.dsco, ./.dsco, ./.mcp.json, Claude config, and "
                            "Codex config%s\n\n",
                            TUI_DIM, TUI_RESET);
                } else {
                    for (int i = 0; i < g_mcp.server_count; i++) {
                        const char *endpoint = g_mcp.servers[i].transport == MCP_TRANSPORT_HTTP
                                                   ? g_mcp.servers[i].url
                                                   : g_mcp.servers[i].command;
                        fprintf(
                            stderr, "  %s%s%s  %s%s%s  %s%s%s  %s%s%s  %s%s%s\n", TUI_CYAN,
                            g_mcp.servers[i].name, TUI_RESET, TUI_DIM, endpoint, TUI_RESET, TUI_DIM,
                            g_mcp.servers[i].transport == MCP_TRANSPORT_HTTP ? "http" : "stdio",
                            TUI_RESET, TUI_DIM, g_mcp.servers[i].source, TUI_RESET,
                            g_mcp.servers[i].initialized ? TUI_GREEN : TUI_RED,
                            g_mcp.servers[i].initialized ? "connected" : "disconnected", TUI_RESET);
                    }
                    fprintf(stderr,
                            "\n  %s%d MCP tools registered · %d connected · %d failed%s\n\n",
                            TUI_DIM, g_mcp.tool_count, g_mcp.server_count, g_mcp.failed_count,
                            TUI_RESET);
                    /* List MCP tools */
                    for (int i = 0; i < g_mcp.tool_count; i++) {
                        fprintf(stderr, "    %s%-30s%s %s%s%s\n", TUI_CYAN, g_mcp.tools[i].name,
                                TUI_RESET, TUI_DIM, g_mcp.tools[i].description, TUI_RESET);
                    }
                    fprintf(stderr, "\n");
                }
            }
            baseline_log("command", "/mcp", NULL, NULL);
            continue;
        }
        if (strcmp(input_buf, "/providers") == 0 || strcmp(input_buf, "/pool") == 0) {
            char table[2560];
            provider_pool_render(table, sizeof(table));
            fprintf(stderr, "\n  %sprovider pool%s  %s(active: %s)%s\n", TUI_BCYAN, TUI_RESET,
                    TUI_DIM, g_provider ? g_provider->name : "none", TUI_RESET);
            fprintf(stderr, "%s\n", table);
            continue;
        }
        if (strncmp(input_buf, "/provider", 9) == 0 &&
            (input_buf[9] == '\0' || input_buf[9] == ' ')) {
            const char *arg = input_buf + 9;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                fprintf(stderr, "  %sprovider:%s %s %s\n", TUI_DIM, TUI_RESET,
                        g_provider ? g_provider->name : "none",
                        g_provider_override_name ? "(pinned)" : "(auto)");
                fprintf(stderr, "  %smodel:%s %s\n", TUI_DIM, TUI_RESET, session.model);
                fprintf(stderr,
                        "  %savailable:%s anthropic, openai, openrouter, sakana, xai, moonshot, "
                        "google, deepseek, groq, mistral, cohere, perplexity\n",
                        TUI_DIM, TUI_RESET);
                fprintf(stderr,
                        "  %susage:%s /provider <name> to pin · /provider auto to unpin\n\n",
                        TUI_DIM, TUI_RESET);
                continue;
            }
            if (strcmp(arg, "auto") == 0 || strcmp(arg, "none") == 0 || strcmp(arg, "unpin") == 0) {
                g_provider_override_name = NULL;
                ensure_provider(&session, api_key);
                char msg[128];
                snprintf(msg, sizeof(msg), "provider unpinned — auto-routing from model (%s)",
                         g_provider ? g_provider->name : "none");
                tui_success(msg);
                continue;
            }
            /* Pin to an explicit provider. Persist the name in a stable buffer
             * since g_provider_override_name is honored by ensure_provider on
             * every turn. Also switch the model to this provider's default so we
             * don't POST a mismatched model id to the endpoint. */
            static char pinned_provider[64];
            snprintf(pinned_provider, sizeof(pinned_provider), "%s", arg);
            g_provider_override_name = pinned_provider;
            const char *pdefault = provider_primary_model_for(pinned_provider, false);
            if (pdefault && pdefault[0] &&
                strcmp(provider_route_for_model(session.model, api_key, NULL), pinned_provider) !=
                    0) {
                snprintf(session.model, sizeof(session.model), "%s", pdefault);
                session.context_window = model_context_window(session.model);
                session.model_locked = true;
                tools_set_runtime_model(session.model);
                tools_set_context_window(session.context_window);
                if (!fallback_user_configured)
                    refresh_default_fallbacks_for_model(&session);
                tui_set_title_fmt("dsco · %s", session.model);
            }
            ensure_provider(&session, api_key);
            const char *pk = resolve_provider_key(api_key);
            if (!pk || !pk[0]) {
                char w[160];
                snprintf(w, sizeof(w),
                         "pinned '%s' but no credential found — set its API key (env or -k)",
                         pinned_provider);
                tui_warning(w);
            } else {
                char msg[160];
                snprintf(msg, sizeof(msg), "provider pinned → %s (model %s)",
                         g_provider ? g_provider->name : pinned_provider, session.model);
                tui_success(msg);
            }
            continue;
        }
        if (strcmp(input_buf, "/pareto") == 0) {
            char report[1024];
            fputs(frontier_report(&frontier, report, sizeof(report)), stderr);
            baseline_log("command", "/pareto", NULL, NULL);
            continue;
        }
        if (strncmp(input_buf, "/input-budget", 13) == 0 &&
            (input_buf[13] == '\0' || input_buf[13] == ' ')) {
            const char *arg = input_buf + 13;
            while (*arg == ' ') arg++;
            if (strcmp(arg, "auto") == 0) {
                if (unsetenv("DSCO_MAX_INPUT_TOKENS") != 0) {
                    tui_error("could not update input budget");
                    continue;
                }
            } else if (*arg) {
                char *end = NULL;
                long value = strtol(arg, &end, 10);
                while (end && *end == ' ') end++;
                if (!end || *end || value < 512 || value > 2000000) {
                    tui_error("usage: /input-budget auto|<512..2000000>; zero does not disable the guard");
                    continue;
                }
                char setting[32];
                snprintf(setting, sizeof(setting), "%ld", value);
                if (setenv("DSCO_MAX_INPUT_TOKENS", setting, 1) != 0) {
                    tui_error("could not update input budget");
                    continue;
                }
            }
            fprintf(stderr, "  input budget: %d estimated tokens/request (%s); model context %d; serialized output reserve may lower it\n",
                     input_budget_effective_limit(session.context_window, dsco_max_tokens()),
                     input_budget_configured_limit() == 0 ? "auto: model capacity" : "explicit limit",
                     session.context_window);
            continue;
        }
        if (strncmp(input_buf, "/budget", 7) == 0) {
            const char *arg = input_buf + 7;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                double cost = session_cost(&session);
                double daily = baseline_daily_cost() + cost;
                /* Governor phase snapshot */
                {
                    spend_signals_t sig = {0};
                    sig.session_spent_usd = cost;
                    sig.session_budget_usd = g_cost_budget;
                    sig.daily_spent_usd = daily;
                    sig.daily_budget_usd = g_daily_budget;
                    sig.avg_turn_cost_usd =
                        (session.turn_count > 0) ? cost / session.turn_count : 0.0;
                    sig.cache_hit_ratio = session_cache_hit_ratio(&session);
                    sig.cache_telemetry_seen = session_has_cache_telemetry(&session);
                    sig.context_used_tokens =
                        conv_token_estimate(&conv, &session);
                    sig.context_window_tokens = interactive_context_limit(&session);
                    sig.turns = session.turn_count;
                    spend_plan_t plan = spend_governor_plan(&sig);
                    /* Mirror the per-turn learned adjustment so /status shows
                     * the plan the next turn will actually run under. */
                    const char *lt = getenv("DSCO_LEARNED_TUNING");
                    if ((!lt || strcmp(lt, "0") != 0) && g_self_improve.initialized) {
                        const si_strategy_weights_t *w = self_improve_weights(&g_self_improve);
                        spend_learned_t lw = {w->cache_aggressiveness,
                                              w->model_cost_sensitivity,
                                              w->context_compaction_thresh};
                        spend_plan_apply_learned(&plan, &lw, &sig);
                    }
                    fprintf(stderr, "  %sphase:%s   %s — %s\n", TUI_DIM, TUI_RESET,
                            spend_phase_label(plan.phase), plan.reason);
                    if (plan.runway_turns >= 0)
                        fprintf(stderr, "  %srunway:%s  ~%.0f turns at current burn\n",
                                TUI_DIM, TUI_RESET, plan.runway_turns);
                    fprintf(stderr, "  %scache:%s   %.0f%% hit ratio\n", TUI_DIM,
                            TUI_RESET, sig.cache_hit_ratio * 100.0);
                }
                fprintf(stderr, "  %ssession:%s $%.4f", TUI_DIM, TUI_RESET, cost);
                if (g_cost_budget > 0)
                    fprintf(stderr, " / $%.2f (%.0f%%)", g_cost_budget,
                            100.0 * cost / g_cost_budget);
                else
                    fprintf(stderr, " (no session limit)");
                fprintf(stderr, "\n");
                fprintf(stderr, "  %sdaily:%s   $%.2f", TUI_DIM, TUI_RESET, daily);
                if (g_daily_budget > 0)
                    fprintf(stderr, " / $%.2f (%.0f%%)", g_daily_budget,
                            100.0 * daily / g_daily_budget);
                else
                    fprintf(stderr, " (no daily limit)");
                fprintf(stderr, "\n");
                fprintf(stderr,
                        "  %susage: /budget <dollars> | /budget daily <dollars> | /budget off%s\n",
                        TUI_DIM, TUI_RESET);
            } else if (strcmp(arg, "off") == 0 || strcmp(arg, "none") == 0) {
                g_cost_budget = 0;
                g_daily_budget = 0;
                update_budget_hud(&status_bar, &session, session_budget_started_at);
                tui_success("all cost budgets disabled");
            } else if (strncmp(arg, "daily ", 6) == 0) {
                double db = atof(arg + 6);
                if (db > 0) {
                    g_daily_budget = db;
                    update_budget_hud(&status_bar, &session, session_budget_started_at);
                    char msg[128];
                    snprintf(msg, sizeof(msg), "daily budget set to $%.2f", db);
                    tui_success(msg);
                } else if (strcmp(arg + 6, "off") == 0) {
                    g_daily_budget = 0;
                    tui_success("daily budget disabled");
                } else {
                    tui_error("daily budget must be a positive number");
                }
            } else {
                double budget = atof(arg);
                if (budget > 0) {
                    g_cost_budget = budget;
                    update_budget_hud(&status_bar, &session, session_budget_started_at);
                    char msg[160];
                    /* The daily cap is a separate, cross-session gate. A bare
                     * `/budget <n>` that leaves the daily cap below the new
                     * session budget would still block mid-session — which is
                     * exactly the surprise users hit. Lift the daily cap so the
                     * session budget is actually spendable today. Use
                     * already-spent + budget so `n` means "n more dollars". */
                    if (g_daily_budget > 0) {
                        double needed = baseline_daily_cost() + budget;
                        if (g_daily_budget < needed) {
                            g_daily_budget = needed;
                            snprintf(msg, sizeof(msg),
                                     "session budget $%.2f · daily cap raised to $%.2f", budget,
                                     g_daily_budget);
                        } else {
                            snprintf(msg, sizeof(msg), "session budget set to $%.2f", budget);
                        }
                    } else {
                        snprintf(msg, sizeof(msg), "session budget set to $%.2f", budget);
                    }
                    tui_success(msg);
                } else {
                    tui_error("budget must be a positive number");
                }
            }
            baseline_log("command", "/budget", NULL, NULL);
            continue;
        }
        /* /exec <backend> <prompt>, /claude <prompt>, /codex <prompt> */
        if (strncmp(input_buf, "/exec", 5) == 0 || strncmp(input_buf, "/claude", 7) == 0 ||
            strncmp(input_buf, "/codex", 6) == 0) {

            const char *backend_name = NULL;
            const char *prompt = NULL;

            if (strncmp(input_buf, "/claude", 7) == 0) {
                backend_name = "claude";
                prompt = input_buf + 7;
            } else if (strncmp(input_buf, "/codex", 6) == 0) {
                backend_name = "codex";
                prompt = input_buf + 6;
            } else {
                /* /exec <backend> [prompt] */
                const char *rest = input_buf + 5;
                while (*rest == ' ')
                    rest++;
                if (!rest[0] || strcmp(rest, "list") == 0) {
                    /* /exec or /exec list — show available backends */
                    fprintf(stderr, "\n  %sExternal CLIs%s\n", TUI_BOLD, TUI_RESET);
                    const char *backends[] = {"claude", "codex", NULL};
                    const char *bins[] = {"claude", "codex", NULL};
                    const char *descs[] = {"Claude Code (Anthropic)", "Codex CLI (OpenAI)", NULL};
                    for (int bi = 0; backends[bi]; bi++) {
                        char check[256];
                        snprintf(check, sizeof(check), "command -v %s >/dev/null 2>&1", bins[bi]);
                        bool avail = (system(check) == 0);
                        fprintf(stderr, "  %-12s %-28s %s%s%s\n", backends[bi], descs[bi],
                                avail ? TUI_GREEN : "\033[31m", avail ? "ready" : "not found",
                                TUI_RESET);
                    }
                    fprintf(stderr, "\n  %sNative API Providers%s (use with -e from CLI)\n",
                            TUI_BOLD, TUI_RESET);
                    struct {
                        const char *name;
                        const char *desc;
                        const char *env;
                    } nprovs[] = {{"anthropic", "Anthropic Claude", "ANTHROPIC_API_KEY"},
                                  {"openai", "OpenAI", "OPENAI_API_KEY"},
                                  {"openrouter", "OpenRouter", "OPENROUTER_API_KEY"},
                                  {"abliteration-ai", "Abliteration.ai", "ABLITERATION_API_KEY"},
                                  {"groq", "Groq", "GROQ_API_KEY"},
                                  {"deepseek", "DeepSeek", "DEEPSEEK_API_KEY"},
                                  {"xai", "xAI Grok", "XAI_API_KEY"},
                                  {"mistral", "Mistral AI", "MISTRAL_API_KEY"},
                                  {"together", "Together AI", "TOGETHER_API_KEY"},
                                  {"perplexity", "Perplexity", "PERPLEXITY_API_KEY"},
                                  {"cerebras", "Cerebras", "CEREBRAS_API_KEY"},
                                  {"cohere", "Cohere", "COHERE_API_KEY"},
                                  {"sakana", "Sakana Fugu", "FUGU_API_KEY"},
                                  {NULL, NULL, NULL}};
                    for (int ni = 0; nprovs[ni].name; ni++) {
                        const char *k = getenv(nprovs[ni].env);
                        bool has = k && k[0];
                        fprintf(stderr, "  %-12s %-28s %s%s%s\n", nprovs[ni].name, nprovs[ni].desc,
                                has ? TUI_GREEN : TUI_DIM, has ? "key set" : "no key", TUI_RESET);
                    }
                    fprintf(stderr, "\n  %susage: /exec <backend> <prompt>%s\n", TUI_DIM,
                            TUI_RESET);
                    fprintf(stderr, "  %s       /claude <prompt>   /codex <prompt>%s\n\n", TUI_DIM,
                            TUI_RESET);
                    continue;
                }
                /* parse backend name */
                const char *space = strchr(rest, ' ');
                if (space) {
                    char bname[32];
                    size_t blen = (size_t)(space - rest);
                    if (blen >= sizeof(bname))
                        blen = sizeof(bname) - 1;
                    memcpy(bname, rest, blen);
                    bname[blen] = '\0';
                    backend_name = (strcmp(bname, "claude") == 0)  ? "claude"
                                   : (strcmp(bname, "codex") == 0) ? "codex"
                                                                   : NULL;
                    if (!backend_name) {
                        char msg[128];
                        snprintf(msg, sizeof(msg), "unknown executor '%s' (use: claude, codex)",
                                 bname);
                        tui_error(msg);
                        continue;
                    }
                    prompt = space;
                } else {
                    /* /exec <backend> with no prompt — show usage */
                    backend_name = rest;
                    fprintf(stderr, "  %susage: /exec %s <prompt>%s\n", TUI_DIM, rest, TUI_RESET);
                    continue;
                }
            }

            while (prompt && *prompt == ' ')
                prompt++;
            if (!prompt || !prompt[0]) {
                fprintf(stderr, "  %susage: /%s <prompt>%s\n", TUI_DIM, backend_name, TUI_RESET);
                continue;
            }

            bool is_claude = (strcmp(backend_name, "claude") == 0);

            /* Show what we're doing */
            fprintf(stderr, "\n  %s%s %s %s%s\n", TUI_DIM, tui_glyph()->arrow_right, backend_name,
                    is_claude ? "claude -p" : "codex exec", TUI_RESET);

            struct timeval t0, t1;
            gettimeofday(&t0, NULL);

            pid_t pid = fork();
            if (pid == 0) {
                /* Child — inherit terminal directly */
                if (is_claude) {
                    execlp("claude", "claude", "-p", prompt, (char *)NULL);
                } else {
                    execlp("codex", "codex", "exec", prompt, (char *)NULL);
                }
                _exit(127);
            } else if (pid > 0) {
                int status = 0;
                waitpid(pid, &status, 0);
                gettimeofday(&t1, NULL);
                double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) / 1e6;

                if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "%s exited with status %d (%.1fs)", backend_name,
                             WEXITSTATUS(status), elapsed);
                    tui_warning(msg);
                } else {
                    fprintf(stderr, "\n  %s%s done (%.1fs)%s\n", TUI_DIM, backend_name, elapsed,
                            TUI_RESET);
                }
            } else {
                tui_error("fork failed");
            }
            baseline_log("command", "/exec", backend_name, prompt);
            continue;
        }
        if (strncmp(input_buf, "/trust", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                fprintf(stderr, "  %strust tier:%s %s\n", TUI_DIM, TUI_RESET,
                        session_trust_tier_to_string(session.trust_tier));
                fprintf(stderr, "  %susage: /trust trusted|standard|untrusted%s\n", TUI_DIM,
                        TUI_RESET);
            } else {
                bool ok = false;
                dsco_trust_tier_t tier = session_trust_tier_from_string(arg, &ok);
                if (!ok) {
                    tui_error("invalid trust tier (use trusted, standard, or untrusted)");
                } else {
                    session.trust_tier = tier;
                    setenv("DSCO_TRUST_TIER", session_trust_tier_to_string(session.trust_tier), 1);
                    char msg[128];
                    snprintf(msg, sizeof(msg), "trust tier set to %s",
                             session_trust_tier_to_string(session.trust_tier));
                    tui_success(msg);
                    baseline_log("security", "trust_tier_set",
                                 session_trust_tier_to_string(session.trust_tier), NULL);
                }
            }
            continue;
        }
        if (strcmp(input_buf, "/status") == 0) {
            double cost = session_cost(&session);
            double avg_ttft = session.telemetry_samples > 0
                                  ? session.total_ttft_ms / session.telemetry_samples
                                  : 0;
            double avg_stream = session.telemetry_samples > 0
                                    ? session.total_stream_ms / session.telemetry_samples
                                    : 0;
            fprintf(stderr, "\n");
            tui_header("Session Status", TUI_BCYAN);
            fprintf(stderr, "  %sModel:%s       %s\n", TUI_DIM, TUI_RESET, session.model);
            fprintf(stderr, "  %sProvider:%s    %s\n", TUI_DIM, TUI_RESET,
                    g_provider ? g_provider->name : "none");
            fprintf(stderr, "  %sEffort:%s      %s\n", TUI_DIM, TUI_RESET,
                    dsco_effort_display(session.effort));
            fprintf(stderr, "  %sTrust tier:%s  %s\n", TUI_DIM, TUI_RESET,
                    session_trust_tier_to_string(session.trust_tier));
            fprintf(stderr, "  %sActive skill:%s %s\n", TUI_DIM, TUI_RESET,
                    session.active_skill[0] ? session.active_skill : "(none)");
            fprintf(stderr, "  %sTopology:%s    %s%s%s\n", TUI_DIM, TUI_RESET,
                    session.active_topology[0] ? session.active_topology : "(none)",
                    session.topology_auto ? " " : "", session.topology_auto ? "(auto)" : "");
            {
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                swarm_poll(sw, 0);
                fprintf(stderr, "  %sSwarm:%s       %d agents / %d groups / %d active\n", TUI_DIM,
                        TUI_RESET, sw->child_count, sw->group_count, swarm_active_count(sw));
            }
            if (session.temperature >= 0)
                fprintf(stderr, "  %sTemperature:%s %.2f\n", TUI_DIM, TUI_RESET,
                        session.temperature);
            if (session.thinking_budget > 0)
                fprintf(stderr, "  %sThinking:%s   %d tokens\n", TUI_DIM, TUI_RESET,
                        session.thinking_budget);
            fprintf(stderr, "  %sTurns:%s       %d\n", TUI_DIM, TUI_RESET, session.user_turn_count);
            fprintf(stderr, "  %sAttempts:%s    %d\n", TUI_DIM, TUI_RESET, session.turn_count);
            fprintf(stderr, "  %sCost:%s        $%.4f", TUI_DIM, TUI_RESET, cost);
            if (g_cost_budget > 0)
                fprintf(stderr, " / $%.2f (%.0f%%)", g_cost_budget, 100.0 * cost / g_cost_budget);
            fprintf(stderr, "\n");
            fprintf(stderr, "  %sMessages:%s    %d\n", TUI_DIM, TUI_RESET, conv.count);
            fprintf(stderr, "  %sContext:%s     %d / %d tokens\n", TUI_DIM, TUI_RESET,
                    last_input_tokens, session.context_window);
            if (session.telemetry_samples > 0) {
                fprintf(stderr, "  %sAvg TTFT:%s    %.0fms\n", TUI_DIM, TUI_RESET, avg_ttft);
                fprintf(stderr, "  %sAvg stream:%s  %.0fms\n", TUI_DIM, TUI_RESET, avg_stream);
            }
            if (session.fallback_count > 0) {
                fprintf(stderr, "  %sFallback:%s    ", TUI_DIM, TUI_RESET);
                for (int fi = 0; fi < session.fallback_count; fi++)
                    fprintf(stderr, "%s%s", fi ? " -> " : "", session.fallback_models[fi]);
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "  %sWeb search:%s  %s\n", TUI_DIM, TUI_RESET,
                    session.web_search ? "on" : "off");
            fprintf(stderr, "  %sCode exec:%s   %s\n", TUI_DIM, TUI_RESET,
                    session.code_execution ? "on" : "off");
            fprintf(stderr, "  %sMCP servers:%s %d (%d tools)\n", TUI_DIM, TUI_RESET,
                    g_mcp.server_count, g_mcp.tool_count);
            fprintf(stderr, "  %sCache:%s       %d hits / %d misses\n", TUI_DIM, TUI_RESET,
                    tool_cache.hits, tool_cache.misses);
            fprintf(stderr, "  %sTotal tools:%s %d\n\n", TUI_DIM, TUI_RESET, tool_count);
            if (session.active_topology[0]) {
                const topology_t *topo = topology_find(session.active_topology);
                if (topo) {
                    char ascii[4096];
                    topology_render_ascii(topo, ascii, sizeof(ascii));
                    fprintf(stderr, "%s\n\n", ascii);
                }
            }
            { /* Snapshot/roll-up under the same lease as polling. */
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                int swarm_done = 0, swarm_running = 0, swarm_errored = 0;
                for (int i = 0; i < sw->child_count; i++) {
                    if (sw->children[i].status == SWARM_DONE)
                        swarm_done++;
                    else if (sw->children[i].status == SWARM_RUNNING ||
                             sw->children[i].status == SWARM_STREAMING)
                        swarm_running++;
                    else if (sw->children[i].status == SWARM_ERROR ||
                             sw->children[i].status == SWARM_KILLED)
                        swarm_errored++;
                }
                if (sw->child_count > 0) {
                    tui_agent_rollup(sw->child_count, swarm_done, swarm_running, swarm_errored);
                    fprintf(stderr, "\n");
                }
            }
            continue;
        }
        /* /temp — temperature control */
        if (strncmp(input_buf, "/temp", 5) == 0) {
            const char *arg = input_buf + 5;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                fprintf(stderr, "  %stemperature:%s %s\n", TUI_DIM, TUI_RESET,
                        session.temperature >= 0 ? "custom" : "default");
                if (session.temperature >= 0)
                    fprintf(stderr, "  %svalue:%s %.2f\n", TUI_DIM, TUI_RESET, session.temperature);
                fprintf(stderr, "  %susage: /temp 0.0-2.0 | /temp off%s\n", TUI_DIM, TUI_RESET);
            } else if (strcmp(arg, "off") == 0 || strcmp(arg, "default") == 0) {
                session.temperature = -1.0;
                tui_success("temperature reset to default");
            } else {
                double t = atof(arg);
                if (t >= 0.0 && t <= 2.0) {
                    session.temperature = t;
                    char msg[64];
                    snprintf(msg, sizeof(msg), "temperature set to %.2f", t);
                    tui_success(msg);
                } else {
                    tui_error("temperature must be 0.0-2.0");
                }
            }
            continue;
        }
        /* /thinking — thinking budget control */
        if (strncmp(input_buf, "/thinking", 9) == 0) {
            const char *arg = input_buf + 9;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0' || strcmp(arg, "auto") == 0 || strcmp(arg, "adaptive") == 0) {
                session.thinking_budget = 0;
                tui_success("thinking set to adaptive (auto)");
            } else {
                int budget = atoi(arg);
                if (budget >= 1024) {
                    session.thinking_budget = budget;
                    char msg[64];
                    snprintf(msg, sizeof(msg), "thinking budget: %d tokens", budget);
                    tui_success(msg);
                } else {
                    tui_error("thinking budget must be >= 1024 tokens, or 'auto'");
                }
            }
            continue;
        }
        /* /fallback — model fallback chain */
        if (strncmp(input_buf, "/fallback", 9) == 0) {
            const char *arg = input_buf + 9;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                if (session.fallback_count == 0) {
                    fprintf(stderr, "  %sfallback:%s none (single model)\n", TUI_DIM, TUI_RESET);
                } else {
                    fprintf(stderr, "  %sfallback chain:%s ", TUI_DIM, TUI_RESET);
                    for (int fi = 0; fi < session.fallback_count; fi++)
                        fprintf(stderr, "%s%s", fi ? " -> " : "", session.fallback_models[fi]);
                    fprintf(stderr, "\n");
                }
                fprintf(stderr, "  %susage: /fallback glm52,kimi,opus | /fallback off%s\n", TUI_DIM,
                        TUI_RESET);
            } else if (strcmp(arg, "off") == 0 || strcmp(arg, "none") == 0) {
                session.fallback_count = 0;
                fallback_user_configured = true;
                tui_success("fallback chain disabled");
            } else {
                session.fallback_count = 0;
                fallback_user_configured = true;
                char *copy = safe_strdup(arg);
                char *tok = strtok(copy, ",");
                while (tok && session.fallback_count < 4) {
                    while (*tok == ' ')
                        tok++;
                    const char *resolved = model_resolve_alias(tok);
                    snprintf(session.fallback_models[session.fallback_count],
                             sizeof(session.fallback_models[0]), "%s", resolved);
                    session.fallback_count++;
                    tok = strtok(NULL, ",");
                }
                free(copy);
                char msg[256];
                snprintf(msg, sizeof(msg), "fallback chain: %d models", session.fallback_count);
                tui_success(msg);
            }
            continue;
        }
        /* /metrics — per-tool performance metrics */
        if (strcmp(input_buf, "/metrics") == 0) {
            fprintf(stderr, "\n");
            tui_header("Tool Metrics", TUI_BCYAN);
            if (tool_metrics.count == 0) {
                fprintf(stderr, "  %sno tool calls recorded yet%s\n\n", TUI_DIM, TUI_RESET);
            } else {
                fprintf(stderr, "  %s%-22s %6s %5s %5s %4s %8s %8s%s\n", TUI_DIM, "TOOL", "CALLS",
                        "OK", "FAIL", "TMO", "AVG(ms)", "MAX(ms)", TUI_RESET);
                for (int i = 0; i < tool_metrics.count; i++) {
                    tool_metric_t *e = &tool_metrics.entries[i];
                    double avg = e->calls > 0 ? e->total_latency_ms / e->calls : 0;
                    fprintf(stderr, "  %-22s %6d %s%5d%s %s%5d%s %s%4d%s %8.0f %8.0f\n", e->name,
                            e->calls, TUI_GREEN, e->successes, TUI_RESET,
                            e->failures > 0 ? TUI_RED : TUI_DIM, e->failures, TUI_RESET,
                            e->timeouts > 0 ? TUI_YELLOW : TUI_DIM, e->timeouts, TUI_RESET, avg,
                            e->max_latency_ms);
                }
                fprintf(stderr, "\n  %sCache: %d hits / %d misses (%.0f%% hit rate)%s\n\n", TUI_DIM,
                        tool_cache.hits, tool_cache.misses,
                        (tool_cache.hits + tool_cache.misses) > 0
                            ? 100.0 * tool_cache.hits / (tool_cache.hits + tool_cache.misses)
                            : 0.0,
                        TUI_RESET);
            }
            continue;
        }
        /* /telemetry — streaming performance */
        if (strcmp(input_buf, "/telemetry") == 0) {
            fprintf(stderr, "\n");
            tui_header("Streaming Telemetry", TUI_BCYAN);
            if (session.telemetry_samples == 0) {
                fprintf(stderr, "  %sno streaming data yet%s\n\n", TUI_DIM, TUI_RESET);
            } else {
                fprintf(stderr, "  %sSamples:%s    %d\n", TUI_DIM, TUI_RESET,
                        session.telemetry_samples);
                fprintf(stderr, "  %sAvg TTFT:%s   %.0f ms\n", TUI_DIM, TUI_RESET,
                        session.total_ttft_ms / session.telemetry_samples);
                fprintf(stderr, "  %sAvg total:%s  %.0f ms\n", TUI_DIM, TUI_RESET,
                        session.total_stream_ms / session.telemetry_samples);
                fprintf(stderr, "\n");
            }
            continue;
        }
        /* /cache — tool cache management */
        if (strncmp(input_buf, "/cache", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                fprintf(stderr, "  %scache:%s %d entries, %d hits, %d misses\n", TUI_DIM, TUI_RESET,
                        tool_cache.count, tool_cache.hits, tool_cache.misses);
            } else if (strcmp(arg, "clear") == 0) {
                tool_cache_free(&tool_cache);
                tool_cache_init(&tool_cache);
                tui_success("tool cache cleared");
            }
            continue;
        }

        /* /trace — view trace spans */
        if (strncmp(input_buf, "/trace", 6) == 0) {
            const char *arg = input_buf + 6;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                trace_query_recent(10);
            } else {
                /* Treat arg as a trace_id to show waterfall */
                trace_print_waterfall(arg);
            }
            continue;
        }

        /* /features — toggle UI features */
        if (strncmp(input_buf, "/features", 9) == 0) {
            const char *arg = input_buf + 9;
            while (*arg == ' ')
                arg++;
            if (*arg == '\0') {
                tui_features_list(&g_features);
            } else {
                tui_features_toggle(&g_features, arg);
            }
            continue;
        }

        /* /perf — latency waterfall */
        if (strcmp(input_buf, "/perf") == 0) {
            fprintf(stderr, "\n");
            tui_header("Performance", TUI_BCYAN);
            tui_latency_breakdown_t lb = {
                .dns_ms = s_last_latency.dns_ms,
                .connect_ms = s_last_latency.connect_ms,
                .tls_ms = s_last_latency.tls_ms,
                .ttfb_ms = s_last_latency.ttfb_ms,
                .total_ms = s_last_latency.total_ms,
            };
            tui_latency_waterfall(&lb);
            tui_throughput_render(&s_throughput);
            fprintf(stderr, "\n");
            continue;
        }

        /* /minimap — conversation minimap (F16) */
        if (strcmp(input_buf, "/minimap") == 0) {
            tui_minimap_entry_t entries[256];
            int mc = 0;
            for (int i = 0; i < conv.count && mc < 256; i++) {
                entries[mc].type = conv.msgs[i].role == ROLE_USER ? 'u' : 'a';
                /* Estimate tokens from content */
                int est = 0;
                for (int j = 0; j < conv.msgs[i].content_count; j++) {
                    if (conv.msgs[i].content[j].text)
                        est += tui_estimate_tokens(conv.msgs[i].content[j].text);
                    if (conv.msgs[i].content[j].tool_name) {
                        entries[mc].type = 't';
                        est += 50; /* tool overhead estimate */
                    }
                }
                entries[mc].tokens = est > 0 ? est : 10;
                mc++;
            }
            tui_minimap_render(entries, mc, 0);
            continue;
        }

        /* /dashboard — rich session overview */
        if (strcmp(input_buf, "/dashboard") == 0) {
            fprintf(stderr, "\n");
            tui_header("Dashboard", TUI_BCYAN);
            double cost = session_cost(&session);
            const model_info_t *mi = model_lookup(session.model);
            int ctx_used = conv_token_estimate(&conv, &session);
            int ctx_max =
                session.context_window > 0 ? session.context_window : CONTEXT_WINDOW_TOKENS;
            double avg_ttft = session.telemetry_samples > 0
                                  ? session.total_ttft_ms / session.telemetry_samples
                                  : 0;
            /* Input is measured from request start until first visible token;
             * output is measured after first token.  Session token totals are
             * intentionally excluded: they include non-streaming/tool turns. */
            double ingress_tps = session.total_ttft_ms > 0.0
                                     ? session.telemetry_input_tokens /
                                           (session.total_ttft_ms / 1000.0)
                                     : 0.0;
            double decode_ms = session.total_stream_ms - session.total_ttft_ms;
            double egress_tps = decode_ms > 0.0
                                    ? session.telemetry_output_tokens / (decode_ms / 1000.0)
                                    : 0.0;

            /* Count total tools from metrics */
            int dash_total_tools = 0;
            for (int ti = 0; ti < tool_metrics.count; ti++)
                dash_total_tools += tool_metrics.entries[ti].calls;

            /* Session stats — the agentic loop has no fixed turn cap, so the
             * dashboard shows turns as unbounded (∞) rather than a fraction. */
            int max_t = 999999;
            fprintf(stderr, "  %s┌─ Session ───────────────────────────────────┐%s\n", TUI_DIM,
                    TUI_RESET);
            if (max_t >= 999999) {
                fprintf(
                    stderr,
                    "  %s│%s  Turns: %s%-4d%s %s(∞)%s  Tools: %s%-4d%s  Msgs: %s%-4d%s  %s│%s\n",
                    TUI_DIM, TUI_RESET, TUI_BWHITE, session.user_turn_count, TUI_RESET, TUI_DIM,
                    TUI_RESET, TUI_BWHITE, dash_total_tools, TUI_RESET, TUI_BWHITE, conv.count,
                    TUI_RESET, TUI_DIM, TUI_RESET);
            } else {
                fprintf(stderr,
                        "  %s│%s  Turns: %s%d/%d%s  Tools: %s%-4d%s  Msgs: %s%-4d%s  %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BWHITE, session.user_turn_count, max_t, TUI_RESET,
                        TUI_BWHITE, dash_total_tools, TUI_RESET, TUI_BWHITE, conv.count, TUI_RESET,
                        TUI_DIM, TUI_RESET);
            }
            fprintf(stderr, "  %s│%s  Model: %s%-20s%s  Trust: %s%-8s%s %s│%s\n", TUI_DIM,
                    TUI_RESET, TUI_BCYAN, mi ? mi->alias : session.model, TUI_RESET, TUI_BYELLOW,
                    session_trust_tier_to_string(session.trust_tier), TUI_RESET, TUI_DIM,
                    TUI_RESET);
            fprintf(stderr, "  %s│%s  Topology: %s%-17s%s  Auto: %s%-3s%s %s│%s\n", TUI_DIM,
                    TUI_RESET, TUI_BWHITE,
                    session.active_topology[0] ? session.active_topology : "(none)", TUI_RESET,
                    TUI_BWHITE, session.topology_auto ? "on" : "off", TUI_RESET, TUI_DIM,
                    TUI_RESET);
            fprintf(stderr, "  %s└─────────────────────────────────────────────┘%s\n", TUI_DIM,
                    TUI_RESET);

            {
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                swarm_poll(sw, 0);
                if (sw->child_count > 0) {
                    double swarm_cost = 0.0;
                    for (int i = 0; i < sw->child_count; i++)
                        swarm_cost += sw->children[i].est_cost_usd;
                    fprintf(stderr, "\n  %s┌─ Swarm ────────────────────────────────────┐%s\n",
                            TUI_DIM, TUI_RESET);
                    fprintf(stderr,
                            "  %s│%s  Agents: %s%-4d%s  Groups: %s%-4d%s  Active: %s%-4d%s %s│%s\n",
                            TUI_DIM, TUI_RESET, TUI_BWHITE, sw->child_count, TUI_RESET, TUI_BWHITE,
                            sw->group_count, TUI_RESET, TUI_BCYAN, swarm_active_count(sw),
                            TUI_RESET, TUI_DIM, TUI_RESET);
                    fprintf(
                        stderr, "  %s│%s  Est:    %s$%.4f%s                                %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BCYAN, swarm_cost, TUI_RESET, TUI_DIM, TUI_RESET);
                    fprintf(stderr, "  %s└─────────────────────────────────────────────┘%s\n",
                            TUI_DIM, TUI_RESET);
                }
            }

            /* Cost breakdown */
            fprintf(stderr, "\n  %s┌─ Cost ─────────────────────────────────────┐%s\n", TUI_DIM,
                    TUI_RESET);
            if (mi) {
                double in_cost = session.total_input_tokens * mi->input_price / 1e6;
                double out_cost = session.total_output_tokens * mi->output_price / 1e6;
                double cache_r = session.total_cache_read_tokens * mi->cache_read_price / 1e6;
                double cache_w = session.total_cache_write_tokens * mi->cache_write_price / 1e6;
                fprintf(stderr, "  %s│%s  Input:  %s$%.4f%s (%dk tok)                %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_GREEN, in_cost, TUI_RESET,
                        session.total_input_tokens / 1000, TUI_DIM, TUI_RESET);
                fprintf(stderr, "  %s│%s  Output: %s$%.4f%s (%dk tok)                %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_GREEN, out_cost, TUI_RESET,
                        session.total_output_tokens / 1000, TUI_DIM, TUI_RESET);
                fprintf(stderr, "  %s│%s  Cache:  %s$%.4f%s read + %s$%.4f%s write    %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BCYAN, cache_r, TUI_RESET, TUI_BCYAN, cache_w,
                        TUI_RESET, TUI_DIM, TUI_RESET);
                fprintf(stderr, "  %s│%s  Total:  %s%s$%.4f%s                         %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BOLD, TUI_BGREEN, cost, TUI_RESET, TUI_DIM,
                        TUI_RESET);
            }
            if (g_cost_budget > 0) {
                fprintf(stderr, "  %s│%s  Budget: $%.2f (%.0f%% used)               %s│%s\n",
                        TUI_DIM, TUI_RESET, g_cost_budget, 100.0 * cost / g_cost_budget, TUI_DIM,
                        TUI_RESET);
            }
            fprintf(stderr, "  %s└─────────────────────────────────────────────┘%s\n", TUI_DIM,
                    TUI_RESET);

            /* Context gauge */
            fprintf(stderr, "\n  %sContext:%s ", TUI_DIM, TUI_RESET);
            tui_context_gauge(ctx_used, ctx_max, 40);

            /* Streaming performance */
            if (session.telemetry_samples > 0) {
                fprintf(stderr, "  %s┌─ Streaming ─────────────────────────────────┐%s\n", TUI_DIM,
                        TUI_RESET);
                fprintf(stderr, "  %s│%s  Avg TTFT:     %s%6.0fms%s                     %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BCYAN, avg_ttft, TUI_RESET, TUI_DIM, TUI_RESET);
                fprintf(stderr, "  %s│%s  In→first:  %s%7.1f tok/s%s                   %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BCYAN, ingress_tps, TUI_RESET, TUI_DIM, TUI_RESET);
                fprintf(stderr, "  %s│%s  Out decode: %s%7.1f tok/s%s                  %s│%s\n",
                        TUI_DIM, TUI_RESET, TUI_BCYAN, egress_tps, TUI_RESET, TUI_DIM, TUI_RESET);
                fprintf(stderr, "  %s└─────────────────────────────────────────────┘%s\n", TUI_DIM,
                        TUI_RESET);
            }

            /* Top tools */
            if (tool_metrics.count > 0) {
                fprintf(stderr, "\n  %sTop Tools:%s\n", TUI_DIM, TUI_RESET);
                /* Find top 5 by call count */
                int indices[5] = {-1, -1, -1, -1, -1};
                for (int t = 0; t < 5 && t < tool_metrics.count; t++) {
                    int best = -1;
                    for (int i = 0; i < tool_metrics.count; i++) {
                        bool skip = false;
                        for (int j = 0; j < t; j++)
                            if (indices[j] == i)
                                skip = true;
                        if (skip)
                            continue;
                        if (best < 0 ||
                            tool_metrics.entries[i].calls > tool_metrics.entries[best].calls)
                            best = i;
                    }
                    if (best >= 0)
                        indices[t] = best;
                }
                for (int t = 0; t < 5; t++) {
                    if (indices[t] < 0)
                        break;
                    tool_metric_t *e = &tool_metrics.entries[indices[t]];
                    double avg = e->calls > 0 ? e->total_latency_ms / e->calls : 0;
                    fprintf(stderr, "    %s%d.%s %s%-20s%s %s%d calls%s  avg %s%.0fms%s\n", TUI_DIM,
                            t + 1, TUI_RESET, TUI_CYAN, e->name, TUI_RESET, TUI_BWHITE, e->calls,
                            TUI_RESET, TUI_DIM, avg, TUI_RESET);
                }
            }

            /* Cache hit rate */
            int cache_total = tool_cache.hits + tool_cache.misses;
            if (cache_total > 0) {
                fprintf(stderr, "\n  %sCache:%s %d/%d hits (%.0f%%)\n", TUI_DIM, TUI_RESET,
                        tool_cache.hits, cache_total, 100.0 * tool_cache.hits / cache_total);
            }

            /* Git branch */
            {
                FILE *gf = popen("git rev-parse --abbrev-ref HEAD 2>/dev/null", "r");
                if (gf) {
                    char branch[128] = "";
                    if (fgets(branch, sizeof(branch), gf)) {
                        size_t bl = strlen(branch);
                        if (bl > 0 && branch[bl - 1] == '\n')
                            branch[bl - 1] = '\0';
                        if (branch[0])
                            fprintf(stderr, "  %sGit:%s %s%s%s\n", TUI_DIM, TUI_RESET, TUI_BMAGENTA,
                                    branch, TUI_RESET);
                    }
                    pclose(gf);
                }
            }

            /* Fallback chain */
            if (session.fallback_count > 0) {
                fprintf(stderr, "  %sFallback:%s ", TUI_DIM, TUI_RESET);
                for (int fi = 0; fi < session.fallback_count; fi++)
                    fprintf(stderr, "%s%s%s%s", fi ? " → " : "", TUI_BYELLOW,
                            session.fallback_models[fi], TUI_RESET);
                fprintf(stderr, "\n");
            }

            /* Active features count */
            {
                int active = 0;
                const bool *flags = (const bool *)&g_features;
                for (int fi = 0; fi < TUI_FEATURE_COUNT; fi++)
                    if (flags[fi])
                        active++;
                fprintf(stderr, "  %sFeatures:%s %d/%d active\n", TUI_DIM, TUI_RESET, active,
                        TUI_FEATURE_COUNT);
            }

            fprintf(stderr, "\n");
            continue;
        }

        /* /top — tool leaderboard */
        if (strcmp(input_buf, "/top") == 0) {
            fprintf(stderr, "\n");
            tui_header("Tool Leaderboard", TUI_BCYAN);
            if (tool_metrics.count == 0) {
                fprintf(stderr, "  %sno tool calls recorded yet%s\n\n", TUI_DIM, TUI_RESET);
            } else {
                /* Sort indices by call count descending */
                int idx[256];
                int n = tool_metrics.count > 256 ? 256 : tool_metrics.count;
                for (int i = 0; i < n; i++)
                    idx[i] = i;
                for (int i = 0; i < n - 1; i++) {
                    for (int j = i + 1; j < n; j++) {
                        if (tool_metrics.entries[idx[j]].calls >
                            tool_metrics.entries[idx[i]].calls) {
                            int tmp = idx[i];
                            idx[i] = idx[j];
                            idx[j] = tmp;
                        }
                    }
                }
                fprintf(stderr, "  %s%-4s %-22s %6s %7s %8s %8s%s\n", TUI_DIM, "RANK", "TOOL",
                        "CALLS", "OK%", "AVG(ms)", "COST", TUI_RESET);

                const model_info_t *mi_top = model_lookup(session.model);
                for (int i = 0; i < n; i++) {
                    tool_metric_t *e = &tool_metrics.entries[idx[i]];
                    double avg = e->calls > 0 ? e->total_latency_ms / e->calls : 0;
                    double ok_pct = e->calls > 0 ? 100.0 * e->successes / e->calls : 0;
                    /* Estimate tool cost: rough token estimate per call */
                    double est_cost = 0;
                    if (mi_top)
                        est_cost = e->calls * 500.0 * (mi_top->input_price + mi_top->output_price) /
                                   2.0 / 1e6;

                    const char *speed_color =
                        avg < 500 ? TUI_GREEN : (avg < 2000 ? TUI_YELLOW : TUI_RED);
                    const char *ok_color =
                        ok_pct >= 95 ? TUI_GREEN : (ok_pct >= 80 ? TUI_YELLOW : TUI_RED);

                    fprintf(stderr, "  %s%2d.%s  %s%-22s%s %6d %s%6.0f%%%s %s%7.0f%s %s$%.3f%s\n",
                            TUI_DIM, i + 1, TUI_RESET, TUI_CYAN, e->name, TUI_RESET, e->calls,
                            ok_color, ok_pct, TUI_RESET, speed_color, avg, TUI_RESET, TUI_DIM,
                            est_cost, TUI_RESET);
                }
                fprintf(stderr, "\n");
            }
            continue;
        }

        /* /flame — flame timeline for last turn */
        if (strcmp(input_buf, "/flame") == 0) {
            fprintf(stderr, "\n");
            tui_header("Flame Timeline", TUI_BCYAN);
            if (s_flame.count == 0) {
                fprintf(stderr, "  %sno tool executions recorded this session%s\n\n", TUI_DIM,
                        TUI_RESET);
            } else {
                tui_flame_render(&s_flame);
                fprintf(stderr, "\n");
            }
            continue;
        }

    send_to_llm:
        if (input_is_local_usage_question(input_buf)) {
            print_user_text_block(input_buf);
            print_local_usage_answer(&session, &last_turn_usage, have_last_turn_usage,
                                     last_turn_cost_usd, last_turn_cost_known,
                                     last_turn_cost_included, last_turn_cost_basis,
                                     last_turn_model, last_turn_provider);
            baseline_log("command", "local_usage_question", input_buf, NULL);
            continue;
        }

        if (!retrying_user_turn && !synthetic_goal_turn)
            begin_interactive_user_turn(&session);
        print_user_text_block(input_buf);

        if ((session.active_topology[0] || session.topology_auto) &&
            run_topology_prompt(&session, api_key, &conv, input_buf, &last_input_tokens)) {
            continue;
        }

        baseline_log("user", "prompt", input_buf, NULL);

        /* F19: Branch detection */
        tui_branch_detect(&s_branch, input_buf);
        tui_branch_push(&s_branch, input_buf);

        /* F21: Ghost suggestion history */
        tui_ghost_push(&s_ghost, input_buf);

        /* F22: Prompt token counter */
        if (g_features.prompt_tokens) {
            int est = tui_estimate_tokens(input_buf);
            int remaining =
                interactive_context_limit(&session) - conv_token_estimate(&conv, &session);
            tui_prompt_token_display(est, remaining);
        }

        /* Prompt injection detection */
        injection_level_t inj = detect_prompt_injection(input_buf);
        if (inj == INJECTION_HIGH) {
            tui_warning("potential prompt injection detected (high confidence) — input sanitized");
            baseline_log("security", "injection_high", input_buf, NULL);
        } else if (inj == INJECTION_MED) {
            fprintf(stderr, "  %ssecurity: potential injection pattern detected%s\n", TUI_DIM,
                    TUI_RESET);
        }

        /* Check for image URLs (http/https links to images) */
        bool has_url_image = false;
        {
            char *url_start = strstr(input_buf, "http");
            if (url_start) {
                /* Extract the URL (ends at space or end of string) */
                char *url_end = url_start;
                while (*url_end && *url_end != ' ' && *url_end != '\t')
                    url_end++;
                size_t url_len = (size_t)(url_end - url_start);
                char url_buf[4096];
                if (url_len < sizeof(url_buf)) {
                    memcpy(url_buf, url_start, url_len);
                    url_buf[url_len] = '\0';
                    char ext_buf[32];
                    if (img_media_type_for_url(url_buf, ext_buf, sizeof(ext_buf))) {
                        /* Extract surrounding text */
                        char text_before[MAX_INPUT_LINE] = "";
                        char text_after[MAX_INPUT_LINE] = "";
                        if (url_start > input_buf) {
                            size_t pre = (size_t)(url_start - input_buf);
                            if (pre < sizeof(text_before)) {
                                memcpy(text_before, input_buf, pre);
                                text_before[pre] = '\0';
                            }
                        }
                        if (*url_end) {
                            snprintf(text_after, sizeof(text_after), "%s", url_end + 1);
                        }
                        /* Combine text */
                        char combined[MAX_INPUT_LINE];
                        snprintf(combined, sizeof(combined), "%s%s", text_before, text_after);
                        /* Trim */
                        char *txt = combined;
                        while (*txt == ' ')
                            txt++;
                        size_t tl = strlen(txt);
                        while (tl > 0 && txt[tl - 1] == ' ')
                            txt[--tl] = '\0';

                        tui_spinner_t spin;
                        tui_spinner_init(&spin, SPINNER_DOTS, "loading image from URL...",
                                         TUI_CYAN);
                        tui_spinner_tick(&spin);

                        const char *url_media_type = NULL;
                        char dl_err[160];
                        char *b64 = download_and_encode_image_url(url_buf, &url_media_type, &spin,
                                                                  dl_err, sizeof(dl_err));
                        if (b64) {
                            has_url_image = true;
                            conv_add_user_image_base64(&conv, url_media_type, b64,
                                                       tl > 0 ? txt : "Describe this image.");
                            free(b64);
                            tui_spinner_done(&spin, "image loaded from URL");
                        } else {
                            tui_spinner_done(&spin,
                                             dl_err[0] ? dl_err : "failed to load image URL");
                        }
                    }
                }
            }
        }

        /* Inject pinned context as first user message if set */
        if (session.pin_text[0] && conv.count == 0) {
            char pinbuf[1200];
            snprintf(pinbuf, sizeof(pinbuf), "[pinned] %s", session.pin_text);
            conv_add_user_text(&conv, pinbuf);
            conv_add_assistant_text(&conv, "Understood, I'll keep that context in mind.");
        }

        /* Check for dragged image file paths in the input */
        if (!has_url_image) {
            int n_images = process_dragged_images(input_buf, &conv);
            if (n_images == 0) {
                snprintf(last_user_input, sizeof(last_user_input), "%s", input_buf);
                conv_add_user_text(&conv, input_buf);
            }
        } else {
            snprintf(last_user_input, sizeof(last_user_input), "%s", input_buf);
        }

        /* Explicit Jev policy selects before this user turn's first inference.
         * No tool-result or conversation-history text is transmitted. */
        if (g_router.policy == ROUTER_POLICY_JEV) {
            task_complexity_t jc = router_classify_task(input_buf, session.turn_count, 0, 0);
            router_decision_t jd = router_decide_for_task(&g_router, input_buf, session.model,
                jc, session_cost(&session), 0, 0, session.model_locked, api_key,
                g_provider_override_name, session_trust_tier_to_string(session.trust_tier));
            chronicle_event("router.jev", NULL, NULL, NULL, "runtime", "candidate-choice.v1",
                            g_router.jev_receipt[0] ? g_router.jev_receipt : "{}", "product_telemetry");
            if (jd.should_switch && !session.model_locked) {
                const char *jp = NULL;
                if (provider_model_is_routable(jd.model_id, api_key, g_provider_override_name, &jp)) {
                    snprintf(session.model, sizeof(session.model), "%s", jd.model_id);
                    session.context_window = model_context_window(session.model);
                    tools_set_runtime_model(session.model);
                    ensure_provider(&session, api_key);
                    fprintf(stderr, "  [router/jev] %s: %s\n", session.model, jd.rationale);
                }
            }
        }

        /* Fail-closed request routing: only fully self-contained prompts avoid
         * tool schema/prompt tax. Live, local, and action prompts stay agentic. */
        bool direct_answer_candidate =
            !env_truthy(getenv("DSCO_DISABLE_DIRECT_ANSWER_GATE")) &&
            request_intent_prefers_direct(input_buf);
        if ((session.goal_status == DSCO_GOAL_NONE ||
             session.goal_status == DSCO_GOAL_COMPLETE) &&
            !direct_answer_candidate && goal_should_auto_start(input_buf)) {
            if (goal_start(&session, input_buf, true)) {
                goal_autorun_pending = false;
                fprintf(stderr,
                        "  %sgoal: automatic two-queue planning active — /goal pause to stop%s\n",
                        TUI_DIM, TUI_RESET);
                baseline_log("agent", "goal_auto_start", session.goal_objective, NULL);
            }
        }
        /* Explicit tool choice, an active goal, or assurance-required evidence
         * owns routing and vetoes the direct lane. */
        session.direct_answer_mode = false;
        bool tool_runtime_explicitly_disabled =
            strcmp(session.tool_choice, "none") == 0 ||
            env_truthy(getenv("DSCO_OR_DISABLE_TOOLS"));
        tool_assurance_t tool_assurance;
        headless_tool_guard_t progress_guard;
        headless_tool_guard_begin(&progress_guard, input_buf, false, false);
        tool_assurance_begin_with_limit(
            &tool_assurance, input_buf, tool_runtime_explicitly_disabled,
            (unsigned)dsco_env_size("DSCO_TOOL_ASSURANCE_RETRIES", 1, 0, UINT_MAX));
        if (direct_answer_candidate && session.tool_choice[0] == '\0' &&
            !goal_is_active(&session) && !tool_assurance.required)
            session.direct_answer_mode = true;
        bool tool_assurance_choice_owned = false;
        tools_set_self_exit_allowed(goal_is_active(&session) ||
                                    env_truthy(getenv("DSCO_ALLOW_SELF_EXIT")));

        /* Extract tool hints from user input */
        if (!session.direct_answer_mode)
            tools_hint_add_user(input_buf);

        int turns = 0;
        int total_input = 0, total_output = 0, total_cache_read = 0, total_cache_write = 0;
        int prompt_attempts_start = session.turn_count;
        int prompt_unpriced_start = session.unpriced_response_count;
        int prompt_reported_samples_start = session.provider_cost_samples;
        double prompt_accounted_start = session_cost(&session);
        double prompt_reported_start = session.total_provider_reported_cost_usd;
        int total_tools_used = 0;
        int pause_turn_streak = 0;
        int cache_zero_telemetry_streak = 0;
        int cache_low_hit_streak = 0;
        bool cache_notice_emitted = false;
        bool cache_churn_tripwire = false;

        /* Loop breaker: detect repeated identical cached tool failures */
        uint32_t last_fail_hash = 0;
        int consecutive_cached_fails = 0;
        uint32_t last_validation_fail_hash = 0;
        int consecutive_validation_fails = 0;
        task_closeout_t closeout;
        task_closeout_begin(&closeout);
        bool closeout_normal_terminal = false;
        tools_context_turn_begin();
        tools_loop_control_reset();
        tools_set_active_conversation(&conv);
        tools_set_active_session(&session);
        tools_playbook_advance_turn();
        arena_scratch_reset(); /* §2: reset per-turn scratch arena */

        /* Per-prompt trace ID */
        char trace_id[37];
        trace_new_id(trace_id, sizeof(trace_id));
        char prompt_span[37] = "";
        trace_span_begin(trace_id, "user_turn", NULL, prompt_span);
        char chron_prompt_span[37] = "";
        chronicle_span_begin(trace_id, NULL, "turn", "user_turn", NULL, chron_prompt_span);
        chronicle_user_message(trace_id, chron_prompt_span, input_buf);

        /* A small, high-confidence set of safe read-only intents can be
         * satisfied by DSCO before any model/provider/agent adapter runs. The
         * resulting protocol-valid tool turn is portable across every request
         * serializer. Broader intents use required tool choice below. */
        bool assurance_preflight_ok = false;
        if (agent_tool_assurance_preflight(&tool_assurance, &conv, &session, &tool_metrics,
                                           trace_id, chron_prompt_span,
                                           &assurance_preflight_ok)) {
            total_tools_used++;
        }
        if (tool_assurance_needs_required_choice(&tool_assurance) &&
            session.tool_choice[0] == '\0') {
            snprintf(session.tool_choice, sizeof(session.tool_choice), "%s", "any");
            tool_assurance_choice_owned = true;
        }
        if (tool_assurance.required) {
            baseline_log("tool_assurance", assurance_preflight_ok ? "grounded" : "armed",
                         tool_assurance.reason, NULL);
        }

        /* Per-turn arena allocator */
        arena_t turn_arena;
        arena_init(&turn_arena);
        followup_reader_t followup_reader;
        bool followup_active = followup_reader_start(&followup_reader, &status_bar, &followup_queue);
        if (!followup_active) {
            terminal_input_echo_suspend();
            esc_poller_start();
        }
        g_turn_start_time = now_ms();
        g_autonomy_detail = input_buf;
        g_autonomy_step = 0;
        autonomy_visible("planning", 0);
        {
            jbuf_t av;
            jbuf_init(&av, 256);
            jbuf_append(&av, "{\"phase\":\"planning\",\"mode\":\"autonomous\",\"objective\":");
            jbuf_append_json_str(&av, input_buf);
            jbuf_append(&av, "}");
            agent_event_emit_simple("autonomy.state", "active", av.data,
                                    AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
            jbuf_free(&av);
        }
        bool prompt_done = false;
        bool prompt_critical_stop = false;
        bool budget_checkpoint_paused = false;
        char *pending_voice_answer = NULL;
        /* The checkpoint cadence surfaces progress. A request ceiling is used
         * only when the operator explicitly configures one. */
        int base_turn_limit = tools_loop_control_effective_max_turns(dsco_max_agent_turns());
        int structured_repair_attempts = 0;
        int hard_ceiling = dsco_hard_turn_ceiling();
        int next_checkpoint = base_turn_limit;

    resume_turn_loop:
        while ((hard_ceiling <= 0 || turns < hard_ceiling) && !g_interrupted) {
            if (goal_is_active(&session) && !goal_prepare_turn(&session)) {
                prompt_done = true;
                budget_checkpoint_paused = true;
                break;
            }
            /* Environment sensing: before dispatch, let read-only probes of
             * the working environment plant proposals (merge conflicts, broken
             * build, uncommitted drift) as ordinary work-lane tasks. Sensors
             * observe and propose; they never execute — planted units run
             * through the same dispatcher and governance gate as everything
             * else. Off unless DSCO_ENV_SENSE is truthy. */
            if (goal_is_active(&session) && session.goal_queue.enabled &&
                env_sense_enabled()) {
                static env_sense_state_t s_env_sense;
                static bool s_env_sense_init_done = false;
                if (!s_env_sense_init_done) {
                    env_sense_init(&s_env_sense);
                    s_env_sense_init_done = true;
                }
                int planted = env_sense_pass(&s_env_sense, &session.goal_queue, NULL,
                                             60000 /* at most once a minute */);
                if (planted > 0)
                    fprintf(stderr,
                            "  %s👁 environment: planted %d sensed task(s) — /goal queue to inspect%s\n",
                            TUI_DIM, planted, TUI_RESET);
            }
            /* Mechanical dispatch: drain every tool-kind work unit at the head
             * of the goal queue before spending a model turn. Decompose already
             * specified tool+input+acceptance for these; re-narrating them
             * through inference added cost and latency but no judgment. Runs
             * through tools_execute_for_tier, so governance still applies. */
            if (goal_is_active(&session) && session.goal_queue.enabled) {
                /* Fan-out, not serial drain: every queued unit whose
                 * dependency edges are clear runs in this wave — tool units
                 * in-process, prompt units with their own routing as parallel
                 * swarm workers (per-unit provider/model/persona). Head-of-
                 * line blocking on the single leased task was why fan-out
                 * never actually fanned out. */
                int fan_workers = 32;
                const char *fan_env = getenv("DSCO_FANOUT_WORKERS");
                if (fan_env && atoi(fan_env) > 0)
                    fan_workers = atoi(fan_env);
                work_fanout_stats_t wd = work_dispatch_fanout(
                    &session.goal_queue,
                    session_trust_tier_to_string(session.trust_tier),
                    fan_workers, /*worker_timeout_ms=*/120000);
                if (wd.tool_executed > 0 || wd.workers_spawned > 0) {
                    fprintf(stderr,
                            "  %s⚙ fan-out: %d tool unit(s), %d worker(s) — %d done, "
                            "%d retry, %d failed%s%s\n",
                            TUI_DIM, wd.tool_executed, wd.workers_spawned, wd.completed,
                            wd.requeued, wd.failed,
                            wd.deferred_deps ? " · deps pending" : "", TUI_RESET);
                    autosave(&conv, &session);
                    /* Queue state changed; re-evaluate limits and lease before
                     * building a prompt for whatever needs the model. */
                    if (!goal_prepare_turn(&session)) {
                        prompt_done = true;
                        budget_checkpoint_paused = true;
                        break;
                    }
                }
            }
            int goal_queue_revision_at_request = session.goal_queue.revision;
            int goal_revision_at_request = session.goal_revision;
            turns++;
            g_autonomy_step = turns;
            autonomy_visible("requesting", -1);
            journal_turn_start(turns, session.model, conv.count);
            if (turns == 1 || getenv("DSCO_AUTONOMY_VERBOSE")) {
                fprintf(stderr,
                        "  %s↻ autonomy active · step %d · model %s · Esc pause · type to steer%s\n",
                        TUI_DIM, turns, session.model, TUI_RESET);
            }
            md_reset(&s_md);

            /* Agentic checkpoint: at each cadence boundary the loop is still
             * running because the model keeps issuing tool calls AND we are
             * under budget (cost is hard-checked below). Surface a visible
             * "still working" line — not a stop — so the user sees convergence
             * and can interrupt if it's spinning. */
            if (turns >= next_checkpoint) {
                double ck_cost = session_cost(&session);
                int ck_eff = interactive_context_limit(&session);
                int ck_used = conv_token_estimate(&conv, &session);
                int ck_ctx = ck_eff > 0 ? (int)(100.0 * ck_used / ck_eff) : 0;
                if (g_cost_budget > 0)
                    fprintf(stderr,
                            "  %s↻ turn %d — continuing toward goal "
                            "(cost $%.2f/$%.2f · ctx %d%%) · Esc to pause%s\n",
                            TUI_DIM, turns, ck_cost, g_cost_budget, ck_ctx, TUI_RESET);
                else
                    fprintf(stderr,
                            "  %s↻ turn %d — continuing toward goal "
                            "(cost $%.2f · ctx %d%%) · Esc to pause%s\n",
                            TUI_DIM, turns, ck_cost, ck_ctx, TUI_RESET);
                baseline_log("agent", "turn_checkpoint", NULL, NULL);
                next_checkpoint += base_turn_limit;
            }

            /* Self-improvement: close out the turn that just finished (recording
             * its cost/token/context deltas) and reset per-turn counters for the
             * new one. The just-completed turn's tool calls were recorded inline. */
            {
                static double si_prev_cost = 0.0;
                static int si_prev_in = 0, si_prev_out = 0, si_prev_cache_read = 0;
                static int si_prev_cache_write = 0;
                if (turns > 1) {
                    double c = session_cost(&session);
                    int in = session.total_input_tokens;
                    int out = session.total_output_tokens;
                    int cache_read = session.total_cache_read_tokens;
                    int cache_write = session.total_cache_write_tokens;
                    int eff = interactive_context_limit(&session);
                    int ctx_pct = eff > 0 ? (int)(100.0 * conv_token_estimate(&conv, &session) / eff) : 0;
                    double budget_pct = g_cost_budget > 0 ? 100.0 * c / g_cost_budget : 0.0;
                    SI_RECORD_TURN_USAGE(turns - 1, c - si_prev_cost, in - si_prev_in,
                                         out - si_prev_out, cache_read - si_prev_cache_read,
                                         cache_write - si_prev_cache_write, ctx_pct, budget_pct);
                    si_prev_cost = c;
                    si_prev_in = in;
                    si_prev_out = out;
                    si_prev_cache_read = cache_read;
                    si_prev_cache_write = cache_write;
                }
                SI_TURN_RESET();
            }

            /* Decay tool hints each turn */
            tools_hint_decay();

            /* Co-occurrence temporal decay: every 10 turns, multiply all
             * counters by 0.95 to forget stale tool co-occurrence patterns.
             * Prevents ancient patterns from dominating predictions. */
            if (turns % 10 == 0 && turns > 0)
                tools_cooc_decay(0.95f);

            /* Spend governor: graduated cost/context control plane.
             * Replaces the old binary budget cliff with phased parameter
             * decay — effort ceiling, output caps, tool paging pressure,
             * conversation hygiene, and cache-TTL economics all derive from
             * one pure decision (spend_governor.c). */
            {
                double cost = session_cost(&session);
                double elapsed_sec = (now_ms() - session_budget_started_at) / 1000.0;

                spend_signals_t sig = {0};
                sig.session_spent_usd = cost;
                sig.session_budget_usd = g_cost_budget;
                sig.daily_spent_usd = baseline_daily_cost() + cost;
                sig.daily_budget_usd = g_daily_budget;
                sig.last_turn_cost_usd = last_turn_cost_usd;
                sig.avg_turn_cost_usd = (turns > 0) ? cost / (double)turns : 0.0;
                sig.cache_hit_ratio = session_cache_hit_ratio(&session);
                sig.cache_telemetry_seen = session_has_cache_telemetry(&session);
                sig.avg_turn_interval_sec = (turns > 0) ? elapsed_sec / (double)turns : 0.0;
                sig.context_used_tokens =
                    conv_token_estimate(&conv, &session);
                sig.context_window_tokens = interactive_context_limit(&session);
                sig.turns = turns;
                sig.quality_critical_work =
                    agent_text_quality_critical(input_buf) ||
                    agent_text_quality_critical(session.goal_objective);

                spend_plan_t plan = spend_governor_plan(&sig);

                /* Learned tuning: usage-stats strategy weights tighten the
                 * plan (earlier trim / downshift / 1h-cache) once the session
                 * has evidence. Tighten-only; DSCO_LEARNED_TUNING=0 disables. */
                {
                    const char *lt = getenv("DSCO_LEARNED_TUNING");
                    if ((!lt || strcmp(lt, "0") != 0) && g_self_improve.initialized) {
                        const si_strategy_weights_t *w = self_improve_weights(&g_self_improve);
                        spend_learned_t lw = {w->cache_aggressiveness,
                                              w->model_cost_sensitivity,
                                              w->context_compaction_thresh};
                        spend_plan_apply_learned(&plan, &lw, &sig);
                    }
                }

                /* Executive pause: force RED-tier parameters regardless of
                 * the signal-driven phase (executive_decision tool). */
                if (executive_spending_paused() && plan.phase < SPEND_RED) {
                    plan.phase = SPEND_RED;
                    plan.tool_budget_ratio = 0.25f;
                    snprintf(plan.effort_ceiling, sizeof(plan.effort_ceiling), "%s",
                             EFFORT_LOW);
                    plan.max_output_tokens = dsco_max_tokens() / 4;
                    plan.trim_old_results = true;
                    plan.trim_keep_recent = 4;
                    plan.trim_max_chars = 256;
                    plan.strip_binaries = true;
                    snprintf(plan.reason, sizeof(plan.reason),
                             "executive pause_spending in force");
                }

                /* Tool paging pressure */
                session.tool_budget_ratio = plan.tool_budget_ratio;

                /* Effort ceiling — downshift only; never raise a user choice */
                if (plan.effort_ceiling[0] &&
                    spend_effort_is_downshift(session.effort, plan.effort_ceiling)) {
                    dsco_effort_store(session.effort, sizeof(session.effort),
                                      plan.effort_ceiling);
                }

                /* Per-turn output cap (0 = model default). Respect an existing
                 * escalation override only if it is smaller. */
                if (plan.max_output_tokens > 0 &&
                    (session.max_output_override <= 0 ||
                     plan.max_output_tokens < session.max_output_override)) {
                    session.max_output_override = plan.max_output_tokens;
                }

                /* Conversation hygiene: cheap, lossy-last trims of stale tool
                 * results and binary blobs. Recent turns stay verbatim. */
                bool explicit_prompt_cache =
                    model_cache_expectation(session.model) == CACHE_EXPECT_EXPLICIT_BREAKPOINTS;
                bool cache_line_unsent = session.total_cache_read_tokens == 0 &&
                                         session.total_cache_write_tokens == 0;
                if (plan.trim_old_results && conv.count > plan.trim_keep_recent &&
                    (!explicit_prompt_cache || cache_line_unsent)) {
                    request_context_archive(&conv, &session, plan.trim_keep_recent);
                }

                /* Cache TTL economics: cadence slower than the 5m TTL with a
                 * poor hit ratio → flip to the 1h cache (2x write, pays back
                 * on the first hit). One-way per session; user env wins. */
                if (plan.recommend_1h_cache && !getenv("DSCO_CACHE_TTL")) {
                    setenv("DSCO_CACHE_TTL", "1h", 0);
                    tui_info("spend: slow turn cadence + low cache hits — "
                             "switching prompt cache to 1h TTL");
                }

                /* Phase transitions are worth one status line, not spam. */
                static spend_phase_t s_last_phase = SPEND_GREEN;
                if (plan.phase != s_last_phase) {
                    if (plan.phase > s_last_phase)
                        fprintf(stderr, "  %sspend[%s]: %s%s\n", TUI_YELLOW,
                                spend_phase_label(plan.phase), plan.reason, TUI_RESET);
                    baseline_log("spend", spend_phase_label(plan.phase), plan.reason,
                                 NULL);
                    s_last_phase = plan.phase;
                }

                if (plan.require_user_checkpoint &&
                    !env_truthy(getenv("DSCO_ALLOW_CRITICAL_BUDGET_CONTINUE"))) {
                    fprintf(stderr,
                            "  %sspend[%s]: pausing quality-critical work before "
                            "high-budget-pressure execution; raise /budget or set "
                            "DSCO_ALLOW_CRITICAL_BUDGET_CONTINUE=1 to continue%s\n",
                            TUI_BYELLOW, spend_phase_label(plan.phase), TUI_RESET);
                    baseline_log("spend", "quality_critical_checkpoint", plan.reason, NULL);
                    budget_checkpoint_paused = true;
                    break;
                }
            }

            /* API quorum gate: cheap model pre-filters tool groups (opt-in).
             * Fires every 3 turns to amortize gate cost. Injects HINT_PLAN
             * hints that bias the register-file tool selection. */
            if (turns % 3 == 1) {
                const char *last_user_msg = NULL;
                for (int ci = conv.count - 1; ci >= 0; ci--) {
                    if (conv.msgs[ci].role == ROLE_USER) {
                        for (int cj = 0; cj < conv.msgs[ci].content_count; cj++) {
                            if (conv.msgs[ci].content[cj].text) {
                                last_user_msg = conv.msgs[ci].content[cj].text;
                                goto found_user_msg;
                            }
                        }
                    }
                }
            found_user_msg:
                if (last_user_msg)
                    tool_quorum_gate_api(last_user_msg, api_key);
            }


            /* Phase 3: Memory → context injection (Claude Code methodology).
               Every 3 turns, search semantic memory for relevant entries and
               inject top-5 into the system prompt for the next API call. */
            /* A2 (byte-stability): memory_context is STICKY. Previously it was
             * zeroed every turn and only repopulated on turns %3==1, which
             * toggled the system block present/absent and invalidated the
             * provider prefix cache every single turn. Now the previous
             * context persists verbatim; we only overwrite it when a recall
             * turn produces *different* content (stable-sorted by key). */
            if (g_agent_memory_inited && turns % 3 == 1) {
                const char *last_user_text = NULL;
                for (int ci = conv.count - 1; ci >= 0; ci--) {
                    if (conv.msgs[ci].role == ROLE_USER) {
                        for (int cj = 0; cj < conv.msgs[ci].content_count; cj++) {
                            if (conv.msgs[ci].content[cj].text &&
                                conv.msgs[ci].content[cj].type == NULL) {
                                last_user_text = conv.msgs[ci].content[cj].text;
                                goto found_user_for_memory;
                            }
                        }
                    }
                }
            found_user_for_memory:
                if (last_user_text) {
                    const memory_entry_t *hits[5];
                    int nhits = memory_search_semantic(&g_agent_memory, last_user_text, hits, 5);
                    if (nhits > 0) {
                        /* Stable order: sort hits by key so identical result
                         * sets serialize to identical bytes regardless of
                         * search-rank jitter. */
                        for (int si = 1; si < nhits; si++) {
                            const memory_entry_t *k = hits[si];
                            int sj = si - 1;
                            while (sj >= 0 && strcmp(hits[sj]->key, k->key) > 0) {
                                hits[sj + 1] = hits[sj];
                                sj--;
                            }
                            hits[sj + 1] = k;
                        }
                        char fresh[sizeof(session.memory_context)];
                        /* Header omits the count: a 4->5 hit drift shouldn't
                         * churn bytes when overlapping entries are stable. */
                        int pos = snprintf(fresh, sizeof(fresh),
                                           "[Recalled from memory]\n");
                        for (int mi2 = 0;
                             mi2 < nhits && pos < (int)sizeof(fresh) - 200;
                             mi2++) {
                            pos += snprintf(fresh + pos, sizeof(fresh) - (size_t)pos,
                                            "- %s: %.*s\n", hits[mi2]->key, 300, hits[mi2]->value);
                        }
                        if (strcmp(fresh, session.memory_context) != 0)
                            memcpy(session.memory_context, fresh, (size_t)pos + 1);
                        /* else: byte-identical — keep old buffer untouched */
                    }
                    /* nhits == 0: keep previous context (sticky) rather than
                     * blanking the system block and churning the prefix. */
                }
            }

            /* Cost budget check */
            if (!check_cost_budget(&session)) {
                tui_error("cost budget exceeded — /budget <n> raises both caps, or /budget off");
                break;
            }

            /* Rate limit */
            if (!rate_limiter_acquire(&rate_limiter) || g_interrupted) {
                break;
            }

            /* Build request via provider. Do not bypass an open circuit just
             * because the previously selected provider pointer is still warm. */
            if (!ensure_provider(&session, api_key)) {
                tui_error("provider unavailable (circuit breaker open or credential missing)");
                baseline_log("error", "provider_unavailable", NULL, NULL);
                break;
            }
            const char *cur_key = resolve_provider_key(api_key);
            provider_debug_log_request(g_provider ? g_provider->name : "anthropic", session.model,
                                       cur_key);
            char *req = interactive_bounded_request(&conv, &session, cur_key);
            if (!req) {
                tui_error(dsco_err_msg()[0] ? dsco_err_msg() : "failed to build request");
                baseline_log("error", "request_budget_or_build_failed", NULL, NULL);
                autosave(&conv, &session);
                break;
            }

            /* Stream via provider with fallback chain */
            char llm_span[37] = "";
            char chron_llm_span[37] = "";
            /* Reactive-compaction retry state (SOTA, cf. Claude Code
             * reactive_compact_retry): on a context-overflow rejection we
             * compact and re-stream this same request instead of ending the
             * turn. Declared before the retry label so it survives the goto. */
            int reactive_attempts = 0;
            stream_result_t sr;
            bool chron_response_recorded = false;
            provider_failover_state_t failed_providers;
            provider_failover_reset(&failed_providers);
            fallback_decision_t fallback_decision = FALLBACK_DECISION_AUTO;
            char chosen_fallback_model[128] = "";
            int dynamic_fallback_count = 0;
        reactive_retry:
            chron_response_recorded = false;
            trace_span_begin(trace_id, "llm_stream", prompt_span, llm_span);
            chronicle_span_begin(trace_id, chron_prompt_span, "llm", "llm_stream", NULL,
                                 chron_llm_span);
            snprintf(g_chronicle_active_trace_id, sizeof(g_chronicle_active_trace_id), "%s",
                     trace_id);
            snprintf(g_chronicle_active_llm_span_id, sizeof(g_chronicle_active_llm_span_id), "%s",
                     chron_llm_span);
            chronicle_context_materialized(trace_id, chron_llm_span, req,
                                           conv_token_estimate(&conv, &session));
            chronicle_llm_request(trace_id, chron_llm_span,
                                  g_provider ? g_provider->name : "anthropic", session.model, req,
                                  conv_token_estimate(&conv, &session));

            /* Start heartbeat — auto-detects silent stream and shows spinner */
            tui_stream_heartbeat_start(&s_heartbeat);
            g_stream_heartbeat = &s_heartbeat;

            /* FSM: mark stream start */
            tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_STREAM_START);
            /* Native mode treats dispatch/TTFT as reasoning even when the
             * provider never emits a dedicated thinking delta. The first
             * text/tool event closes this phase through the normal FSM. */
            if (pixel_tui_session_active() &&
                s_streaming_fsm.current != TUI_STREAM_ST_THINKING)
                tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_THINKING_START);
            s_turn_streamed_text = false;
            s_turn_provider_activity = false;
            s_turn_deferred_text = false;
            s_turn_assurance_held_text = false;
            s_tool_assurance_hold_text =
                tool_assurance_should_hold_output(&tool_assurance);

            /* Update terminal title with turn info */
            tui_set_title_fmt("dsco · %s · turn %d", session.model, turns);

            inference_cost_t cost_observation = {0};
            bool accounting_failed = false;
            struct timeval pool_t0, pool_t1;
            gettimeofday(&pool_t0, NULL);
            sr = g_provider ? g_provider->stream(g_provider, cur_key, req, on_stream_text,
                                                 on_stream_tool_start, on_stream_tool_arg_delta,
                                                 on_stream_thinking, NULL)
                            : llm_stream(api_key, req, on_stream_text, on_stream_tool_start,
                                         on_stream_tool_arg_delta, on_stream_thinking, NULL);
            if (!inference_cost_record(&session, g_provider ? g_provider->name : "anthropic",
                                       cur_key, &sr, &cost_observation)) {
                agent_chronicle_accounting_failure(trace_id, chron_llm_span,
                    g_provider ? g_provider->name : "anthropic", session.model,
                    &sr, &cost_observation);
                chron_response_recorded = true;
                sr.ok = false;
                sr.context_overflow = false;
                accounting_failed = true;
                goto stream_accounting_done;
            }
            gettimeofday(&pool_t1, NULL);
            if (g_provider)
                provider_pool_report(g_provider->name, sr.ok,
                                     (pool_t1.tv_sec - pool_t0.tv_sec) * 1000.0 +
                                         (pool_t1.tv_usec - pool_t0.tv_usec) / 1000.0);
            /* Replaying after output/tool activity may duplicate provider-side
             * effects. Keep the failed attempt and return to the composer. */
            if (!sr.ok && stream_result_replay_unsafe(&sr))
                goto stream_accounting_done;
            bool primary_credit_exhausted =
                !sr.ok && g_provider && stream_result_is_credit_exhausted(&sr);
            const char *sakana_payg_key_for_turn =
                (g_provider && strcmp(g_provider->name, "sakana") == 0)
                    ? provider_sakana_payg_request_key()
                    : NULL;
            bool current_request_is_sakana_payg = sakana_payg_key_for_turn &&
                                                  sakana_payg_key_for_turn[0] && cur_key &&
                                                  strcmp(cur_key, sakana_payg_key_for_turn) == 0;
            bool primary_subscription_exhausted = false;
            if (primary_credit_exhausted && g_provider) {
                provider_slot_t *slot = provider_pool_slot(g_provider->name);
                primary_subscription_exhausted = !current_request_is_sakana_payg &&
                                                 ((slot && slot->is_subscription) ||
                                                  (strcmp(g_provider->name, "sakana") == 0 &&
                                                   provider_sakana_current_key_is_subscription()));
                if (primary_subscription_exhausted) {
                    if (strcmp(g_provider->name, "sakana") == 0 && !g_interrupted) {
                        const char *sub_key = provider_sakana_subscription_request_key();
                        if (sub_key && sub_key[0] && cur_key && strcmp(sub_key, cur_key) == 0) {
                            if (g_outq)
                                tui_outq_writef(
                                    g_outq,
                                    "  %sfallback: verifying Fugu subscription before marking "
                                    "allocation exhausted%s\n",
                                    TUI_YELLOW, TUI_RESET);
                            else
                                fprintf(stderr,
                                        "  %sfallback: verifying Fugu subscription before "
                                        "marking allocation exhausted%s\n",
                                        TUI_YELLOW, TUI_RESET);
                            tui_stream_heartbeat_poke(&s_heartbeat, "fugu subscription retry...");
                            if (!chron_response_recorded)
                                agent_chronicle_record_attempt(trace_id, chron_llm_span,
                                    g_provider->name, session.model, &sr, &cost_observation, false);
                            chron_response_recorded = true;
                            chronicle_span_end(chron_llm_span, "error", NULL);
                            json_free_response(&sr.parsed);
                            provider_reset_connection(g_provider);
                            provider_debug_log_request(g_provider->name, session.model, sub_key);
                            agent_chronicle_retry_begin(trace_id, chron_prompt_span, "sakana_retry",
                                g_provider->name, session.model, req, chron_llm_span);
                            snprintf(g_chronicle_active_llm_span_id, sizeof(g_chronicle_active_llm_span_id),
                                     "%s", chron_llm_span);
                            chron_response_recorded = false;
                            gettimeofday(&pool_t0, NULL);
                            sr = g_provider->stream(g_provider, sub_key, req, on_stream_text,
                                                    on_stream_tool_start, on_stream_tool_arg_delta,
                                                    on_stream_thinking, NULL);
                            if (!inference_cost_record(&session, g_provider ? g_provider->name : "anthropic",
                                                       sub_key, &sr, &cost_observation)) {
                                agent_chronicle_accounting_failure(trace_id, chron_llm_span,
                                    g_provider ? g_provider->name : "anthropic", session.model,
                                    &sr, &cost_observation);
                                chron_response_recorded = true;
                                sr.ok = false;
                                sr.context_overflow = false;
                                accounting_failed = true;
                                goto stream_accounting_done;
                            }
                            gettimeofday(&pool_t1, NULL);
                            provider_pool_report(g_provider->name, sr.ok,
                                                 (pool_t1.tv_sec - pool_t0.tv_sec) * 1000.0 +
                                                     (pool_t1.tv_usec - pool_t0.tv_usec) / 1000.0);
                            primary_credit_exhausted = stream_result_is_credit_exhausted(&sr);
                            if (sr.ok) {
                                primary_subscription_exhausted = false;
                            }
                        }
                    }
                }
                if (!sr.ok && primary_subscription_exhausted && primary_credit_exhausted) {
                    time_t exhausted_until = 0;
                    if (sr.credit_reset_at > time(NULL) || strcmp(g_provider->name, "sakana") != 0)
                        exhausted_until =
                            subscription_exhausted_until_for_retry(g_provider->name, &sr);
                    if (exhausted_until > 0)
                        provider_pool_mark_subscription_exhausted(g_provider->name,
                                                                  exhausted_until);
                    if (sr.credit_reset_at > 0) {
                        char when[64];
                        format_reset_time(sr.credit_reset_at, when, sizeof(when));
                        if (g_outq)
                            tui_outq_writef(g_outq, "  %ssubscription allocation reopens: %s%s\n",
                                            TUI_DIM, when, TUI_RESET);
                        else
                            fprintf(stderr, "  %ssubscription allocation reopens: %s%s\n", TUI_DIM,
                                    when, TUI_RESET);
                    } else if (strcmp(g_provider->name, "sakana") == 0) {
                        if (g_outq)
                            tui_outq_writef(
                                g_outq,
                                "  %sSakana did not report a reset time; not caching it as "
                                "exhausted%s\n",
                                TUI_DIM, TUI_RESET);
                        else
                            fprintf(stderr,
                                    "  %sSakana did not report a reset time; not caching it as "
                                    "exhausted%s\n",
                                    TUI_DIM, TUI_RESET);
                    }
                    fallback_decision = prompt_subscription_fallback_choice(
                        &session, g_provider->name, api_key, sr.credit_reset_at,
                        chosen_fallback_model, sizeof(chosen_fallback_model));
                }
            }
            if (!sr.ok && g_provider && strcmp(g_provider->name, "sakana") == 0 &&
                stream_result_is_credit_exhausted(&sr) && current_request_is_sakana_payg &&
                !g_interrupted) {
                const char *sub_key = provider_sakana_subscription_request_key();
                if (sub_key && sub_key[0] && (!cur_key || strcmp(sub_key, cur_key) != 0)) {
                    if (g_outq)
                        tui_outq_writef(g_outq,
                                        "  %sfallback: Fugu PAYG credits failed; retrying "
                                        "Sakana subscription%s\n",
                                        TUI_YELLOW, TUI_RESET);
                    else
                        fprintf(stderr,
                                "  %sfallback: Fugu PAYG credits failed; retrying Sakana "
                                "subscription%s\n",
                                TUI_YELLOW, TUI_RESET);
                    tui_stream_heartbeat_poke(&s_heartbeat, "fugu subscription fallback...");
                    if (!chron_response_recorded)
                        agent_chronicle_record_attempt(trace_id, chron_llm_span,
                            g_provider->name, session.model, &sr, &cost_observation, false);
                    chron_response_recorded = true;
                    chronicle_span_end(chron_llm_span, "error", NULL);
                    json_free_response(&sr.parsed);
                    provider_reset_connection(g_provider);
                    provider_debug_log_request(g_provider->name, session.model, sub_key);
                    agent_chronicle_retry_begin(trace_id, chron_prompt_span, "sakana_retry",
                        g_provider->name, session.model, req, chron_llm_span);
                    snprintf(g_chronicle_active_llm_span_id, sizeof(g_chronicle_active_llm_span_id),
                             "%s", chron_llm_span);
                    chron_response_recorded = false;
                    gettimeofday(&pool_t0, NULL);
                    sr = g_provider->stream(g_provider, sub_key, req, on_stream_text,
                                            on_stream_tool_start, on_stream_tool_arg_delta,
                                            on_stream_thinking, NULL);
                    if (!inference_cost_record(&session, g_provider ? g_provider->name : "anthropic",
                                               sub_key, &sr, &cost_observation)) {
                        agent_chronicle_accounting_failure(trace_id, chron_llm_span,
                            g_provider ? g_provider->name : "anthropic", session.model,
                            &sr, &cost_observation);
                        chron_response_recorded = true;
                        sr.ok = false;
                        sr.context_overflow = false;
                        accounting_failed = true;
                        goto stream_accounting_done;
                    }
                    gettimeofday(&pool_t1, NULL);
                    provider_pool_report(g_provider->name, sr.ok,
                                         (pool_t1.tv_sec - pool_t0.tv_sec) * 1000.0 +
                                             (pool_t1.tv_usec - pool_t0.tv_usec) / 1000.0);
                    if (sr.ok) {
                        current_request_is_sakana_payg = false;
                    }
                }
            }
            if (!sr.ok && g_provider && strcmp(g_provider->name, "sakana") == 0 &&
                stream_result_is_credit_exhausted(&sr) && !current_request_is_sakana_payg &&
                provider_sakana_current_key_is_subscription() && provider_sakana_has_payg_key() &&
                !g_interrupted &&
                (fallback_decision == FALLBACK_DECISION_AUTO ||
                 fallback_decision == FALLBACK_DECISION_PAYG)) {
                const char *payg_key = provider_sakana_payg_request_key();
                if (payg_key && payg_key[0] && (!cur_key || strcmp(payg_key, cur_key) != 0)) {
                    if (g_outq)
                        tui_outq_writef(g_outq,
                                        "  %sfallback: Sakana subscription exhausted; retrying "
                                        "Fugu via PAYG%s\n",
                                        TUI_YELLOW, TUI_RESET);
                    else
                        fprintf(stderr,
                                "  %sfallback: Sakana subscription exhausted; retrying Fugu via "
                                "PAYG%s\n",
                                TUI_YELLOW, TUI_RESET);
                    tui_stream_heartbeat_poke(&s_heartbeat, "fugu payg fallback...");
                    if (!chron_response_recorded)
                        agent_chronicle_record_attempt(trace_id, chron_llm_span,
                            g_provider->name, session.model, &sr, &cost_observation, false);
                    chron_response_recorded = true;
                    chronicle_span_end(chron_llm_span, "error", NULL);
                    json_free_response(&sr.parsed);
                    provider_debug_log_request(g_provider->name, session.model, payg_key);
                    agent_chronicle_retry_begin(trace_id, chron_prompt_span, "sakana_retry",
                        g_provider->name, session.model, req, chron_llm_span);
                    snprintf(g_chronicle_active_llm_span_id, sizeof(g_chronicle_active_llm_span_id),
                             "%s", chron_llm_span);
                    chron_response_recorded = false;

                    provider_slot_t *payg_slot = provider_pool_slot("sakana");
                    bool saved_is_subscription = payg_slot ? payg_slot->is_subscription : false;
                    if (payg_slot)
                        payg_slot->is_subscription = false;
                    gettimeofday(&pool_t0, NULL);
                    sr = g_provider->stream(g_provider, payg_key, req, on_stream_text,
                                            on_stream_tool_start, on_stream_tool_arg_delta,
                                            on_stream_thinking, NULL);
                    if (!inference_cost_record(&session, g_provider ? g_provider->name : "anthropic",
                                               payg_key, &sr, &cost_observation)) {
                        agent_chronicle_accounting_failure(trace_id, chron_llm_span,
                            g_provider ? g_provider->name : "anthropic", session.model,
                            &sr, &cost_observation);
                        chron_response_recorded = true;
                        sr.ok = false;
                        sr.context_overflow = false;
                        accounting_failed = true;
                        goto stream_accounting_done;
                    }
                    gettimeofday(&pool_t1, NULL);
                    provider_pool_report(g_provider->name, sr.ok,
                                         (pool_t1.tv_sec - pool_t0.tv_sec) * 1000.0 +
                                             (pool_t1.tv_usec - pool_t0.tv_usec) / 1000.0);
                    if (sr.ok) {
                        if (payg_slot)
                            payg_slot->is_subscription = saved_is_subscription;
                    } else if (payg_slot) {
                        payg_slot->is_subscription = saved_is_subscription;
                    }
                }
            }
            if (!sr.ok)
                provider_failover_mark(&failed_providers, g_provider ? g_provider->name : NULL);
            /* Surface the primary provider's actual error before any fallback
             * masks it. The error text is stored in sr.parsed by the stream
             * functions so it survives until here. Without this, the user
             * only sees "fallback: trying X" and never learns why the
             * primary failed. */
            if (!sr.ok && sr.parsed.count > 0 && sr.parsed.blocks &&
                sr.parsed.blocks[0].text) {
                const char *pname = g_provider ? g_provider->name : "unknown";
                if (g_outq)
                    tui_outq_writef(g_outq,
                                    "  \033[31m✗ %s/%s failed (HTTP %d): %s\033[0m\n",
                                    pname, session.model, sr.http_status,
                                    sr.parsed.blocks[0].text);
                else
                    fprintf(stderr,
                            "  \033[31m✗ %s/%s failed (HTTP %d): %s\033[0m\n",
                            pname, session.model, sr.http_status,
                            sr.parsed.blocks[0].text);
            }

            /* Dynamic catalog failover: when the primary failed with a gating
             * or credit/quota rejection and the operator has NOT configured a
             * static fallback chain, synthesize one from the live OpenRouter
             * catalog (tool-capable, context-parity, price-ascending). This is
             * the self-healing path for "the model got gated / went away":
             * dsco routes around the dead provider automatically. Gated only
             * matters when an OpenRouter key exists (the synthesized chain
             * routes OpenRouter-prefixed models). Disable with DSCO_DYNAMIC_FAILOVER=0. */
            if (!sr.ok && !provider_continuity_enabled() && session.fallback_count == 0 &&
                (!g_provider_override_name ||
                 strcmp(g_provider_override_name, "openrouter") == 0) &&
                fallback_decision != FALLBACK_DECISION_STOP && !g_interrupted &&
                !provider_is_local_endpoint(
                    g_provider ? g_provider->name
                               : provider_route_for_model(session.model, api_key, NULL)) &&
                dsco_env_bool("DSCO_DYNAMIC_FAILOVER", true) &&
                provider_has_usable_key("openrouter", api_key)) {
                const char *reason = sr.parsed.stop_reason;
                bool gating_or_credit =
                    (sr.http_status == 403 || sr.http_status == 401 || sr.http_status == 404 ||
                     stream_result_is_credit_exhausted(&sr) || provider_msg_is_gated(reason));
                if (gating_or_credit) {
                    int n = dsco_route_failover_dynamic(session.model, session.fallback_models, 4);
                    if (n > 0) {
                        session.fallback_count = n;
                        dynamic_fallback_count = n;
                        if (g_outq)
                            tui_outq_writef(
                                g_outq,
                                "  %sdynamic failover: %s unavailable; routing around it "
                                "(%d catalog candidates)%s\n",
                                TUI_YELLOW, session.model, n, TUI_RESET);
                        else
                            fprintf(stderr,
                                    "  %sdynamic failover: %s unavailable; routing around it "
                                    "(%d catalog candidates)%s\n",
                                    TUI_YELLOW, session.model, n, TUI_RESET);
                    }
                }
            }

            /* Fallback: if failed and fallback chain configured, try next model */
            if (!sr.ok && session.fallback_count > 0 &&
                fallback_decision != FALLBACK_DECISION_STOP) {
                char original_model[128];
                char original_provider[64];
                int original_window = session.context_window;
                snprintf(original_model, sizeof(original_model), "%s", session.model);
                snprintf(original_provider, sizeof(original_provider), "%s",
                         g_provider ? g_provider->name : "");

                char fallback_order[4][128];
                int fallback_order_count = 0;
                if (chosen_fallback_model[0]) {
                    snprintf(fallback_order[fallback_order_count++], sizeof(fallback_order[0]),
                             "%s", chosen_fallback_model);
                }
                for (int fi = 0; fi < session.fallback_count && fallback_order_count < 4; fi++) {
                    bool duplicate = false;
                    for (int oi = 0; oi < fallback_order_count; oi++) {
                        if (strcmp(fallback_order[oi], session.fallback_models[fi]) == 0) {
                            duplicate = true;
                            break;
                        }
                    }
                    if (duplicate)
                        continue;
                    snprintf(fallback_order[fallback_order_count++], sizeof(fallback_order[0]),
                             "%s", session.fallback_models[fi]);
                }

                for (int fi = 0; fi < fallback_order_count && !sr.ok && !g_interrupted; fi++) {
                    const char *fb_model = fallback_order[fi];
                    if (strcmp(fb_model, session.model) == 0)
                        continue;
                    const char *fb_provider = provider_continuity_provider(fb_model);
                    if (!fb_provider) fb_provider = provider_route_for_model(fb_model, api_key, NULL);
                    if (!fb_provider || !fb_provider[0])
                        continue;
                    /* A native provider pin constrains recovery to that provider.
                     * OpenRouter is a deliberate exception: it is itself a gateway
                     * for multiple upstream providers. */
                    if (g_provider_override_name && !provider_continuity_enabled() &&
                        strcmp(g_provider_override_name, "openrouter") != 0 &&
                        strcmp(g_provider_override_name, fb_provider) != 0)
                        continue;
                    /* OpenRouter is a gateway: multiple fallback model candidates can share
                     * the same provider while targeting different upstream labs. Do not
                     * provider-level-skip the rest of a dynamic OpenRouter chain just
                     * because one upstream model failed; keep walking the model list. */
                    bool fb_is_openrouter = (strcmp(fb_provider, "openrouter") == 0);
                    if (!fb_is_openrouter && provider_failover_has(&failed_providers, fb_provider))
                        continue;
                    if (!provider_failover_available(fb_provider, api_key))
                        continue;

                    if (g_outq)
                        tui_outq_writef(g_outq, "  %s↳ retrying · %s via %s%s\n", TUI_DIM,
                                        fb_model, fb_provider, TUI_RESET);
                    else
                        fprintf(stderr, "  %s↳ retrying · %s via %s%s\n", TUI_DIM, fb_model,
                                fb_provider, TUI_RESET);
                    tui_stream_heartbeat_poke(&s_heartbeat, "fallback...");
                    if (!chron_response_recorded) {
                        agent_chronicle_record_attempt(trace_id, chron_llm_span,
                            g_provider ? g_provider->name : original_provider,
                            session.model, &sr, &cost_observation,
                            s_turn_streamed_text || s_turn_deferred_text || s_turn_assurance_held_text);
                        chronicle_span_end(chron_llm_span, "error", NULL);
                        chron_response_recorded = true;
                    }
                    json_free_response(&sr.parsed);

                    /* Rebuild request with fallback model */
                    char saved_model[128];
                    snprintf(saved_model, sizeof(saved_model), "%s", session.model);
                    int saved_window = session.context_window;
                    snprintf(session.model, sizeof(session.model), "%s", fb_model);
                    session.context_window = model_context_window(fb_model);
                    if (!ensure_provider_with_override(&session, api_key, fb_provider) ||
                        !g_provider || strcmp(g_provider->name, fb_provider) != 0) {
                        provider_failover_mark(&failed_providers, fb_provider);
                        snprintf(session.model, sizeof(session.model), "%s", saved_model);
                        session.context_window = saved_window;
                        continue;
                    }
                    const char *fb_key = resolve_provider_key(api_key);
                    if (provider_continuity_enabled() &&
                        !provider_usage_is_included(fb_provider, fb_key)) {
                        snprintf(session.model, sizeof(session.model), "%s", saved_model);
                        session.context_window = saved_window;
                        continue;
                    }
                    provider_debug_log_request(g_provider ? g_provider->name : fb_provider,
                                               session.model, fb_key);

                    free(req);
                    req = interactive_bounded_request(&conv, &session, fb_key);
                    if (!req) {
                        provider_failover_mark(&failed_providers, fb_provider);
                        snprintf(session.model, sizeof(session.model), "%s", saved_model);
                        session.context_window = saved_window;
                        continue;
                    }

                    agent_chronicle_retry_begin(trace_id, chron_prompt_span, "model_failover",
                        g_provider ? g_provider->name : fb_provider, session.model, req,
                        chron_llm_span);
                    snprintf(g_chronicle_active_llm_span_id, sizeof(g_chronicle_active_llm_span_id),
                             "%s", chron_llm_span);
                    chron_response_recorded = false;

                    struct timeval fb_t0, fb_t1;
                    gettimeofday(&fb_t0, NULL);
                    sr = g_provider
                             ? g_provider->stream(g_provider, fb_key, req, on_stream_text,
                                                  on_stream_tool_start, on_stream_tool_arg_delta,
                                                  on_stream_thinking, NULL)
                             : llm_stream(fb_key, req, on_stream_text, on_stream_tool_start,
                                          on_stream_tool_arg_delta, on_stream_thinking, NULL);
                    if (!inference_cost_record(&session, g_provider ? g_provider->name : "anthropic",
                                               fb_key, &sr, &cost_observation)) {
                        agent_chronicle_accounting_failure(trace_id, chron_llm_span,
                            g_provider ? g_provider->name : "anthropic", session.model,
                            &sr, &cost_observation);
                        chron_response_recorded = true;
                        sr.ok = false;
                        sr.context_overflow = false;
                        accounting_failed = true;
                        goto stream_accounting_done;
                    }
                    gettimeofday(&fb_t1, NULL);
                    if (g_provider)
                        provider_pool_report(g_provider->name, sr.ok,
                                             (fb_t1.tv_sec - fb_t0.tv_sec) * 1000.0 +
                                                 (fb_t1.tv_usec - fb_t0.tv_usec) / 1000.0);

                    agent_chronicle_record_attempt(trace_id, chron_llm_span,
                        g_provider ? g_provider->name : fb_provider, session.model,
                        &sr, &cost_observation,
                        s_turn_streamed_text || s_turn_deferred_text || s_turn_assurance_held_text);
                    chronicle_span_end(chron_llm_span, sr.ok ? "ok" : "error", NULL);
                    chron_response_recorded = true;

                    if (!sr.ok && stream_result_replay_unsafe(&sr))
                        break;
                    if (sr.ok) {
                        tools_set_runtime_model(session.model);
                        tools_set_context_window(session.context_window);
                        if (g_provider_override_name && g_provider &&
                            strcmp(g_provider_override_name, g_provider->name) != 0)
                            g_provider_override_name = NULL;
                        /* Do not print a success status here: the provider may have returned
                         * while the typing-cadence/Markdown pipeline still owns a partial line.
                         * Moving the cursor before md_flush() corrupts the assistant block and
                         * can leave only its streamed prefix visible.  The completed answer is
                         * the success signal; routing status belongs before the retry. */
                    } else {
                        provider_failover_mark(&failed_providers,
                                               g_provider ? g_provider->name : fb_provider);
                        /* Restore original model for next fallback attempt */
                        snprintf(session.model, sizeof(session.model), "%s", saved_model);
                        session.context_window = saved_window;
                    }
                }
                if (!sr.ok) {
                    snprintf(session.model, sizeof(session.model), "%s", original_model);
                    session.context_window = original_window;
                    if (original_provider[0])
                        ensure_provider_with_override(&session, api_key, original_provider);
                }
            }
            if (dynamic_fallback_count > 0) {
                /* Dynamic catalog fallbacks are per-turn recovery, not an
                 * operator-configured /fallback policy. Clear them after the
                 * turn so interactive state remains honest. */
                for (int di = 0; di < dynamic_fallback_count && di < 4; di++)
                    session.fallback_models[di][0] = '\0';
                session.fallback_count = 0;
            }
        stream_accounting_done:
            stream_diagnostics_record(sr.diagnostic_reason, sr.ok, sr.http_status,
                                      sr.telemetry.total_ms, trace_id, chron_llm_span);
            free(req);
            req = NULL; /* avoid double-free on the reactive-compaction retry path below */

            /* Stop heartbeat — stream is done */
            g_stream_heartbeat = NULL;
            tui_stream_heartbeat_stop(&s_heartbeat);
            s_tool_assurance_hold_text = false;

            /* Reset forced tool_choice after first turn (single-shot) */
            if (turns == 1 && session.tool_choice[0]) {
                session.tool_choice[0] = '\0';
            }

            if (!sr.ok) {
                /* SOTA reactive compaction (cf. Claude Code reactive_compact_retry):
                 * if the provider rejected the prompt as too long, aggressively but
                 * structure-preservingly compact the conversation (hard-trim OLD
                 * tool results + strip images, keeping the recent turns intact) and
                 * re-stream the SAME request — up to 2 escalating attempts — instead
                 * of ending the turn. Old results are re-derivable; the model keeps
                 * its recent working context. */
                bool overflow =
                    sr.context_overflow || provider_msg_is_context_overflow(dsco_err_msg());
                if (!accounting_failed && overflow && reactive_attempts < 2 && !g_interrupted) {
                    reactive_attempts++;
                    if (!chron_response_recorded)
                        agent_chronicle_record_attempt(trace_id, chron_llm_span,
                            g_provider ? g_provider->name : "anthropic", session.model,
                            &sr, &cost_observation, false);
                    chron_response_recorded = true;
                    json_free_response(&sr.parsed);
                    trace_span_end(llm_span, "reactive_compact", NULL);
                    chronicle_span_end(chron_llm_span, "reactive_compact", NULL);
                    g_chronicle_active_llm_span_id[0] = '\0';
                    g_stream_heartbeat = NULL;
                    tui_stream_heartbeat_stop(&s_heartbeat);
                    dsco_err_clear();
                    /* Escalate aggressiveness across the two attempts. */
                    int keep = reactive_attempts == 1 ? 4 : 2;
                    request_context_archive(&conv, &session, keep);
                    free(req);
                    req = interactive_bounded_request(&conv, &session, cur_key);
                    if (req) {
                        fprintf(stderr,
                                "  %s\xe2\x86\xaf prompt too long \xe2\x80\x94 reactive compaction "
                                "(attempt %d/2, keep %d), retrying%s\n",
                                TUI_DIM, reactive_attempts, keep, TUI_RESET);
                        baseline_log("agent", "reactive_compact_retry", NULL, NULL);
                        goto reactive_retry;
                    }
                    /* request rebuild failed — fall through to the error path */
                }
                char err[256];
                const char *failure_reason = g_interrupted ? "interrupted" :
                    sr.parsed.stop_reason ? sr.parsed.stop_reason : "provider error";
                snprintf(err, sizeof(err), "stream failed: %.96s (HTTP %d); prompt retained",
                         failure_reason, sr.http_status);
                char *partial_text = chronicle_collect_visible_text(&sr.parsed);
                bool has_partial_text = partial_text[0] &&
                    (s_turn_streamed_text || s_turn_deferred_text || s_turn_assurance_held_text);
                /* Retain only visible text from failed attempts. Incomplete
                 * tool blocks never enter conversation replay or dispatch. */
                jbuf_t failed_turn;
                jbuf_init(&failed_turn, 512);
                if (has_partial_text) {
                    jbuf_append(&failed_turn, partial_text);
                    jbuf_append(&failed_turn, "\n\n");
                }
                jbuf_appendf(&failed_turn, "[Turn incomplete: %.96s. Unfinished local tool calls were not dispatched; remote effects may need verification.]",
                             failure_reason);
                conv_add_assistant_text(&conv, failed_turn.data);
                jbuf_free(&failed_turn);
                if (!chron_response_recorded)
                    agent_chronicle_record_attempt(trace_id, chron_llm_span,
                        g_provider ? g_provider->name : "anthropic", session.model,
                        &sr, &cost_observation, has_partial_text);
                trace_span_end(llm_span, "error", NULL);
                if (!chron_response_recorded)
                    chronicle_span_end(chron_llm_span, "error", NULL);
                g_chronicle_active_llm_span_id[0] = '\0';
                /* A failed stream must close the semantic stream just like a
                 * successful one. Otherwise the native compositor remains in
                 * an empty THINKING message, keeps stderr capture muted, and
                 * swallows the actual provider error. */
                int stream_state = s_streaming_fsm.current;
                if (g_features.typing_cadence) {
                    tui_term_lock();
                    tui_cadence_drain(&s_cadence);
                    tui_term_unlock();
                }
                if (stream_state != TUI_STREAM_ST_IDLE &&
                    stream_state != TUI_STREAM_ST_DONE)
                    tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_STREAM_END);
                tui_transcript_stream_set_live(false);
                if (has_partial_text && (s_turn_deferred_text || s_turn_assurance_held_text))
                    print_assistant_text_block(partial_text);
                s_turn_assurance_held_text = false;
                free(partial_text);
                pixel_tui_session_set_state(stderr, PIXEL_TUI_IDLE);
                /* Show structured error if available */
                if (dsco_err_code() != DSCO_ERR_OK) {
                    if (g_outq)
                        tui_outq_writef(g_outq, "  \033[2m[%s] %s\033[0m\n",
                                        dsco_err_code_str(dsco_err_code()), dsco_err_msg());
                    else
                        fprintf(stderr, "  \033[2m[%s] %s\033[0m\n",
                                dsco_err_code_str(dsco_err_code()), dsco_err_msg());
                    dsco_err_clear();
                }
                if (pixel_tui_session_active())
                    pixel_tui_session_add_message(stderr, "ERROR", err);
                else
                    tui_error(err);
                baseline_log("error", "stream_failed", err, NULL);
                if (!g_interrupted) {
                    agent_critical_stamp(err,
                        "This turn is incomplete; the prompt was retained. Remote effects are unverified.",
                        "Inspect any pending effects, then retry the prompt or select another provider.");
                    prompt_critical_stop = true;
                }
                json_free_response(&sr.parsed);
                break;
            }
            trace_span_end(llm_span, "ok", NULL);
            int tool_count_this_turn = 0;
            for (int ti = 0; ti < sr.parsed.count; ti++) {
                content_block_t *tb = &sr.parsed.blocks[ti];
                if (tb->type && strcmp(tb->type, "tool_use") == 0)
                    tool_count_this_turn++;
            }
            char *chron_output_text = chronicle_collect_visible_text(&sr.parsed);
            tool_assurance_decision_t assurance_decision = tool_assurance_observe(
                &tool_assurance, tool_count_this_turn, chron_output_text);
            free(pending_voice_answer);
            pending_voice_answer = NULL;
            if (assurance_decision == TOOL_ASSURANCE_ACCEPT && tool_count_this_turn == 0 &&
                chron_output_text[0])
                pending_voice_answer = safe_strdup(chron_output_text);
            if (!chron_response_recorded)
                agent_chronicle_record_attempt(trace_id, chron_llm_span,
                    g_provider ? g_provider->name : "anthropic", session.model,
                    &sr, &cost_observation, false);
            if (!chron_response_recorded)
                chronicle_span_end(chron_llm_span, "ok", NULL);
            g_chronicle_active_llm_span_id[0] = '\0';
            /* Drain any bytes still held by the typing-cadence buffer
               before STREAM_END fires md_flush — otherwise the tail of
               the response would be discarded. */
            if (g_features.typing_cadence) {
                tui_term_lock();
                tui_transcript_ensure_region();
                tui_cadence_drain(&s_cadence);
                tui_term_unlock();
            }

            /* FSM-driven cleanup — STREAM_END triggers text_exit
               (md_flush + newline) or thinking_exit as needed, then
               transitions to 'done'. */
            {
                int st = s_streaming_fsm.current;
                if (st != TUI_STREAM_ST_IDLE && st != TUI_STREAM_ST_DONE)
                    tui_fsm_send(&s_streaming_fsm, TUI_FSM_EVT_STREAM_END);
            }
            tui_transcript_stream_set_live(false);

            if (s_turn_deferred_text && chron_output_text[0] &&
                !s_turn_assurance_held_text) {
                print_assistant_text_block(chron_output_text);
                s_turn_streamed_text = true;
            } else if (s_turn_assurance_held_text && chron_output_text[0] &&
                       assurance_decision == TOOL_ASSURANCE_ACCEPT &&
                       !(session.structured_output && env_truthy(getenv("DSCO_WORKER")))) {
                print_assistant_text_block(chron_output_text);
                s_turn_streamed_text = true;
            }
            s_turn_assurance_held_text = false;
            free(chron_output_text);

            /* Print OpenRouter/provider metadata AFTER md_flush has completed
             * (STREAM_END above already called md_flush via fsm_text_exit).
             * Printing inside openai_stream() caused partial-echo duplication:
             * the footer text extended the terminal line but md_flush computed
             * erase width from stale partial_echo_pos → re-rendered last line.
             * Native mode already presents usage in its status surface and
             * retains the receipt below; stderr capture would turn this footer
             * into another assistant message. */
            if (!pixel_tui_session_active()) {
                fprintf(stderr, "  \033[2m");
                if (sr.actual_model)
                    fprintf(stderr, "model=%s ", sr.actual_model);
                if (cost_observation.provider_reported_known)
                    fprintf(stderr, "reported=$%.6f ", cost_observation.provider_reported_usd);
                if (cost_observation.budget_known)
                    fprintf(stderr, "value=$%.6f basis=%s ", cost_observation.budget_usd,
                            cost_observation.budget_basis);
                else
                    fprintf(stderr, "cost:unknown (receipt retained) ");
                if (sr.usage.cache_read_input_tokens > 0)
                    fprintf(stderr, "cached=%d ", sr.usage.cache_read_input_tokens);
                if (usage_cache_denominator(&sr.usage) > 0)
                    fprintf(stderr, "hit=%.0f%% ", usage_cache_hit_ratio(&sr.usage) * 100.0);
                if (sr.reasoning_tokens > 0)
                    fprintf(stderr, "reasoning=%d ", sr.reasoning_tokens);
                if (sr.generation_id)
                    fprintf(stderr, "gen=%s", sr.generation_id);
                fprintf(stderr, "\033[0m\n");
            }
            free(sr.actual_model);
            sr.actual_model = NULL;
            free(sr.generation_id);
            sr.generation_id = NULL;

            total_input += sr.usage.input_tokens;
            total_output += sr.usage.output_tokens;
            total_cache_read += sr.usage.cache_read_input_tokens;
            total_cache_write += sr.usage.cache_creation_input_tokens;
            last_input_tokens = usage_cache_denominator(&sr.usage);

            /* Feed token usage to tools layer for inline budget calculation */
            tools_set_context_usage(last_input_tokens, sr.usage.output_tokens);

            if (goal_is_active(&session) && !goal_check_limits(&session) &&
                session.goal_status == DSCO_GOAL_BUDGET_LIMITED) {
                tui_warning("goal token budget reached; goal is now budget-limited");
            }
            /* The shared recorder retained provider cost, the pricing estimate,
             * billing lane and raw usage for every attempt above. */
            const char *accounting_key = resolve_provider_key(api_key);
            bool turn_cost_included = cost_observation.subscription_included;
            double accounted_turn_cost = cost_observation.budget_usd;
            /* B1: durable per-turn checkpoint — JSONL line (fsync'd) plus a
             * full conversation autosave so a crash at any point loses at
             * most the in-flight turn. */
            transcript_checkpoint(&session, turns, &sr.usage, accounted_turn_cost,
                                  sr.parsed.stop_reason);
            journal_turn_checkpoint(turns, session.model, &sr.usage, accounted_turn_cost,
                                    sr.parsed.stop_reason);
            if (claude_compat_active()) {
                const char *cc_txt = NULL;
                for (int bi = 0; bi < sr.parsed.count; bi++) {
                    if (sr.parsed.blocks[bi].type &&
                        strcmp(sr.parsed.blocks[bi].type, "text") == 0 &&
                        sr.parsed.blocks[bi].text && sr.parsed.blocks[bi].text[0]) {
                        cc_txt = sr.parsed.blocks[bi].text;
                        break;
                    }
                }
                claude_compat_on_session_start(NULL);
                claude_compat_record_assistant_usage(
                    session.model,
                    sr.usage.input_tokens,
                    sr.usage.cache_creation_input_tokens,
                    sr.usage.cache_read_input_tokens,
                    sr.usage.output_tokens,
                    cc_txt);
            }
            autosave(&conv, &session);
            last_turn_usage = sr.usage;
            last_turn_cost_usd = accounted_turn_cost;
            last_turn_cost_known = cost_observation.budget_known;
            last_turn_cost_basis = cost_observation.budget_basis;
            last_turn_cost_included = turn_cost_included;
            snprintf(last_turn_model, sizeof(last_turn_model), "%s", session.model);
            snprintf(last_turn_provider, sizeof(last_turn_provider), "%s",
                     g_provider ? g_provider->name : "?");
            have_last_turn_usage = true;

            /* ── Frontier ledger: decompose this turn's spend ───────────── */
            {
                /* Tool call/failure deltas from the cumulative metrics. */
                int m_calls = 0, m_failures = 0;
                pthread_mutex_lock(&g_locks.metrics_lock);
                for (int mi2 = 0; mi2 < tool_metrics.count; mi2++) {
                    m_calls += tool_metrics.entries[mi2].calls;
                    m_failures += tool_metrics.entries[mi2].failures;
                }
                pthread_mutex_unlock(&g_locks.metrics_lock);
                int turn_calls = m_calls - prev_metric_calls;
                int turn_failures = m_failures - prev_metric_failures;
                prev_metric_calls = m_calls;
                prev_metric_failures = m_failures;
                if (turn_calls < 0)
                    turn_calls = 0;
                if (turn_failures < 0)
                    turn_failures = 0;

                /* Duplicate detection: signature = FNV1a(tool_name+input). */
                int dup_calls = 0, dup_result_tokens = 0;
                bool produced_text = false;
                for (int bi2 = 0; bi2 < sr.parsed.count; bi2++) {
                    content_block_t *b2 = &sr.parsed.blocks[bi2];
                    if (b2->type && strcmp(b2->type, "text") == 0 && b2->text &&
                        strlen(b2->text) > 32)
                        produced_text = true;
                    if (!b2->type || strcmp(b2->type, "tool_use") != 0 || !b2->tool_name)
                        continue;
                    unsigned long long h = 1469598103934665603ULL;
                    for (const unsigned char *pc = (const unsigned char *)b2->tool_name;
                         *pc; pc++) {
                        h ^= *pc;
                        h *= 1099511628211ULL;
                    }
                    if (b2->tool_input)
                        for (const unsigned char *pc =
                                 (const unsigned char *)b2->tool_input;
                             *pc; pc++) {
                            h ^= *pc;
                            h *= 1099511628211ULL;
                        }
                    bool seen = false;
                    for (int si2 = 0; si2 < frontier_sig_count; si2++)
                        if (frontier_sigs[si2] == h) {
                            seen = true;
                            break;
                        }
                    if (seen) {
                        dup_calls++;
                        dup_result_tokens += 400; /* est. resent result size */
                    } else if (frontier_sig_count < FRONTIER_SIG_MAX) {
                        frontier_sigs[frontier_sig_count++] = h;
                    }
                }

                const model_info_t *fmi = model_lookup(session.model);
                frontier_prices_t fp = {0};
                if (fmi) {
                    fp.in_usd = fmi->input_price;
                    fp.out_usd = fmi->output_price;
                    fp.cache_read_usd = fmi->cache_read_price;
                    fp.cache_write_usd = fmi->cache_write_price;
                }
                frontier_turn_t ft = {0};
                ft.input_tokens = sr.usage.input_tokens;
                ft.output_tokens = sr.usage.output_tokens;
                ft.cache_read_tokens = sr.usage.cache_read_input_tokens;
                ft.cache_write_tokens = sr.usage.cache_creation_input_tokens;
                ft.reasoning_tokens = sr.reasoning_tokens;
                ft.tool_calls = turn_calls;
                ft.tool_failures = turn_failures;
                ft.duplicate_tool_calls = dup_calls;
                ft.duplicate_result_tokens = dup_result_tokens;
                ft.produced_text = produced_text;
                ft.reported_cost_usd = accounted_turn_cost;
                frontier_record(&frontier, &ft, &fp);

                /* Verdict check: warn once per departure from the frontier. */
                static bool s_was_on_frontier = true;
                if (frontier.win_fill >= 6) {
                    frontier_verdict_t fv = frontier_verdict(&frontier);
                    if (!fv.on_frontier && s_was_on_frontier) {
                        fprintf(stderr, "  %s◇ %s%s\n", TUI_YELLOW, fv.summary,
                                TUI_RESET);
                        baseline_log("frontier", "departed", fv.summary, NULL);
                    } else if (fv.on_frontier && !s_was_on_frontier) {
                        baseline_log("frontier", "recovered", fv.summary, NULL);
                    }
                    s_was_on_frontier = fv.on_frontier;
                }
            }

            cache_expectation_t cache_expectation = model_cache_expectation(session.model);
            int cache_denominator = usage_cache_denominator(&sr.usage);
            double cache_hit_ratio = usage_cache_hit_ratio(&sr.usage);
            bool cache_telemetry_seen = usage_has_cache_telemetry(&sr.usage);
            if (cache_telemetry_seen)
                cache_zero_telemetry_streak = 0;
            else if (cache_expectation != CACHE_EXPECT_NONE && cache_denominator > 0)
                cache_zero_telemetry_streak++;

            if (cache_expectation != CACHE_EXPECT_NONE && cache_denominator > 0 && turns >= 3) {
                bool should_warn = false;
                const char *event_kind = NULL;
                const char *human_status = NULL;

                if (cache_telemetry_seen &&
                    cache_expectation == CACHE_EXPECT_EXPLICIT_BREAKPOINTS) {
                    if (cache_hit_ratio < 0.50)
                        cache_low_hit_streak++;
                    else
                        cache_low_hit_streak = 0;

                    if (cache_low_hit_streak >= 3) {
                        bool write_dominated =
                            sr.usage.cache_creation_input_tokens > sr.usage.cache_read_input_tokens &&
                            sr.usage.cache_creation_input_tokens >= sr.usage.input_tokens;
                        should_warn = true;
                        event_kind = write_dominated ? "cache_prefix_churn" : "low_hit_ratio";
                        human_status = write_dominated ? "cache prefix churn suspected"
                                                       : "cache hit ratio low";
                    }
                } else if (!cache_telemetry_seen && sr.usage.input_tokens > 0 &&
                           session_has_cache_telemetry(&session) &&
                           cache_expectation == CACHE_EXPECT_EXPLICIT_BREAKPOINTS) {
                    /* A3: session had cache telemetry earlier but this turn
                     * reported real usage with zero cache tokens — the prefix
                     * was invalidated mid-session. */
                    should_warn = true;
                    event_kind = "cache_lost";
                    human_status = "mid-session cache loss (prefix invalidated)";
                } else if (!cache_telemetry_seen && !cache_notice_emitted &&
                           cache_zero_telemetry_streak >= 3 && turns >= 5) {
                    cache_low_hit_streak = 0;
                    should_warn = true;
                    cache_notice_emitted = true;
                    event_kind = "telemetry_absent";
                    human_status = cache_expectation == CACHE_EXPECT_AUTOMATIC_PROVIDER
                                       ? "provider cache telemetry not observed yet"
                                       : "cache telemetry not observed yet";
                }

                if (should_warn) {
                    char warn[384];
                    snprintf(warn, sizeof(warn),
                             "turn=%d expectation=%s hit=%.1f%% input=%d cache_read=%d "
                             "cache_write=%d low_hit_streak=%d zero_telemetry_streak=%d",
                             turns, cache_expectation_label(cache_expectation),
                             cache_hit_ratio * 100.0, sr.usage.input_tokens,
                             sr.usage.cache_read_input_tokens, sr.usage.cache_creation_input_tokens,
                             cache_low_hit_streak, cache_zero_telemetry_streak);
                    fprintf(stderr,
                            "  %s⚠ %s after turn %d: %.1f%% "
                            "(read %d / %d input-side tokens; mode=%s)%s\n",
                            TUI_BYELLOW, human_status, turns, cache_hit_ratio * 100.0,
                            sr.usage.cache_read_input_tokens, cache_denominator,
                            cache_expectation_label(cache_expectation), TUI_RESET);
                    baseline_log("cache", event_kind, warn, NULL);
                    /* Autonomy loop (E1): on a low hit ratio with explicit
                     * breakpoints, self-arm the prefix-hash churn detector so
                     * the next request pinpoints the divergence byte without
                     * requiring a user-driven re-run. */
                    if (event_kind &&
                        (strcmp(event_kind, "low_hit_ratio") == 0 ||
                         strcmp(event_kind, "cache_lost") == 0 ||
                         strcmp(event_kind, "cache_prefix_churn") == 0) &&
                        !getenv("DSCO_CACHE_PREFIX_HASH")) {
                        setenv("DSCO_CACHE_PREFIX_HASH", "1", 0);
                        fprintf(stderr,
                                "  %sⓘ prefix-hash churn detector self-armed; next request "
                                "will report the first divergent byte%s\n",
                                TUI_DIM, TUI_RESET);
                    }
                    if (event_kind && strcmp(event_kind, "cache_prefix_churn") == 0 &&
                        env_truthy(getenv("DSCO_CACHE_CHURN_STOP")) &&
                        (sr.usage.cache_creation_input_tokens >= 8192 ||
                         session.total_cache_write_tokens >= 50000)) {
                        cache_churn_tripwire = true;
                        fprintf(stderr,
                            "  %s⚠ stopping autonomous follow-up after this turn: "
                                "prompt cache writes dominate reads "
                                "(DSCO_CACHE_CHURN_STOP=1).%s\n",
                                TUI_BYELLOW, TUI_RESET);
                        baseline_log("cache", "cache_prefix_churn_stop", warn, NULL);
                    }
                    jbuf_t cp;
                    jbuf_init(&cp, 384);
                    jbuf_append(&cp, "{\"turn\":");
                    jbuf_append_int(&cp, turns);
                    jbuf_append(&cp, ",\"cache_expectation\":");
                    jbuf_append_json_str(&cp, cache_expectation_label(cache_expectation));
                    jbuf_append(&cp, ",\"cache_event\":");
                    jbuf_append_json_str(&cp, event_kind);
                    jbuf_append(&cp, ",\"cache_hit_ratio\":");
                    jbuf_appendf(&cp, "%.6f", cache_hit_ratio);
                    jbuf_append(&cp, ",\"input_tokens\":");
                    jbuf_append_int(&cp, sr.usage.input_tokens);
                    jbuf_append(&cp, ",\"cache_read_tokens\":");
                    jbuf_append_int(&cp, sr.usage.cache_read_input_tokens);
                    jbuf_append(&cp, ",\"cache_write_tokens\":");
                    jbuf_append_int(&cp, sr.usage.cache_creation_input_tokens);
                    jbuf_append(&cp, ",\"session_cache_read_tokens\":");
                    jbuf_append_int(&cp, session.total_cache_read_tokens);
                    jbuf_append(&cp, ",\"session_cache_write_tokens\":");
                    jbuf_append_int(&cp, session.total_cache_write_tokens);
                    jbuf_append(&cp, ",\"tripwire\":");
                    jbuf_append(&cp, cache_churn_tripwire ? "true" : "false");
                    jbuf_append(&cp, ",\"zero_telemetry_streak\":");
                    jbuf_append_int(&cp, cache_zero_telemetry_streak);
                    jbuf_append(&cp, "}");
                    chronicle_event("llm.cache.warn", trace_id, chron_prompt_span, NULL, "agent",
                                    "dsco", cp.data, "product_telemetry");
                    jbuf_free(&cp);
                }
            }

            /* Calibrate non-conv overhead from this response's input usage.
             * The API counted (system_prompt + tool_schemas + cache_prefix + conv).
             * We know rough(conv) — the delta is everything outside conv.
             * conv_token_estimate adds this back so threshold checks see the
             * true context size, but pre/post compaction deltas still
             * reflect real shrinkage of `conv`. */
            session.last_input_tokens = usage_cache_denominator(&sr.usage);
            {
                int conv_rough = conv_rough_estimate(&conv);
                int overhead = session.last_input_tokens - conv_rough;
                if (overhead < session.non_conv_overhead_tokens)
                    overhead = session.non_conv_overhead_tokens;
                session.non_conv_overhead_tokens = overhead;
            }

            /* Surface answer text that arrived but was never streamed live.
             * Happens when the provider promoted a reasoning-only turn to a
             * text block (empty delta.content + non-empty delta.reasoning):
             * on_stream_text never fired, so the FSM went thinking→done and
             * printed nothing. Render the block here so the turn isn't silent. */
            if (tool_count_this_turn == 0 && !s_turn_streamed_text &&
                !(session.structured_output && env_truthy(getenv("DSCO_WORKER")))) {
                for (int ti = 0; ti < sr.parsed.count; ti++) {
                    content_block_t *tb = &sr.parsed.blocks[ti];
                    if (tb->type && strcmp(tb->type, "text") == 0 && tb->text && tb->text[0]) {
                        print_assistant_text_block(tb->text);
                        break;
                    }
                }
            }

            bool structured_output_invalid = false;
            char structured_repair_prompt[1600] = "";
            if (session.structured_output && tool_count_this_turn == 0) {
                char *structured_text = chronicle_collect_visible_text(&sr.parsed);
                if (!json_is_valid_container(structured_text)) {
                    structured_output_invalid = true;
                    snprintf(session.structured_output_error,
                             sizeof(session.structured_output_error),
                             "final answer was not a single valid JSON object/array");
                    fprintf(stderr, "  %sstructured validation failed:%s %s\n", TUI_YELLOW,
                            TUI_RESET, session.structured_output_error);
                } else if (session.structured_output_schema[0]) {
                    json_validation_t v =
                        json_validate_schema(structured_text, session.structured_output_schema);
                    if (!v.valid) {
                        structured_output_invalid = true;
                        snprintf(session.structured_output_error,
                                 sizeof(session.structured_output_error), "%s", v.error);
                        fprintf(stderr, "  %sstructured schema failed:%s %s\n", TUI_YELLOW,
                                TUI_RESET, v.error);
                    } else {
                        session.structured_output_error[0] = '\0';
                    }
                } else {
                    session.structured_output_error[0] = '\0';
                }
                if (structured_output_invalid &&
                    structured_repair_attempts < session.structured_output_max_repairs) {
                    snprintf(
                        structured_repair_prompt, sizeof(structured_repair_prompt),
                        "[Structured output repair %d/%d]\nYour previous final answer failed the "
                        "active structured output contract: %s\nEmit ONLY one corrected JSON "
                        "object. Do not include markdown, prose, apologies, or code fences.%s%s",
                        structured_repair_attempts + 1, session.structured_output_max_repairs,
                        session.structured_output_error,
                        session.structured_output_schema[0] ? "\nSchema: " : "",
                        session.structured_output_schema[0] ? session.structured_output_schema
                                                            : "");
                }
                if (!structured_output_invalid && structured_text && structured_text[0] &&
                    env_truthy(getenv("DSCO_WORKER"))) {
                    /* One atomic, validated machine record replaces thousands
                     * of renderer writes and gives the parent exact JSON. */
                    tui_term_lock();
                    fwrite(structured_text, 1, strlen(structured_text), stderr);
                    fputc('\n', stderr);
                    fflush(stderr);
                    tui_term_unlock();
                }
                free(structured_text);
            }

            /* Only print usage/telemetry for non-tool turns (tool turns fold it inline) */
            if (tool_count_this_turn == 0 && !tui_composer_is_reading() && show_turn_stats())
                print_usage_ex(&sr.usage, session.model, &session, accounted_turn_cost,
                               last_turn_cost_known, turn_cost_included, last_turn_cost_basis);

            /* Update status bar with full cost (including cache pricing).
             * Don't render here — the panel is ephemeral and not on screen
             * between turns; painting the powerline at row N would overwrite
             * the last line of the response. The next composer_read repaints
             * the panel with the updated values. */
            {
                double cost = session_cost(&session);
                tui_status_bar_update(&status_bar, session.total_input_tokens,
                                      session.total_output_tokens, cost, session.user_turn_count,
                                      total_tools_used);
                update_budget_hud(&status_bar, &session, session_budget_started_at);
            }

            /* Streaming telemetry — suppress for tool turns */
            if (sr.telemetry.ttft_ms > 0) {
                session.total_ttft_ms += sr.telemetry.ttft_ms;
                session.total_stream_ms += sr.telemetry.total_ms;
                session.telemetry_samples++;
                session.telemetry_input_tokens += sr.usage.input_tokens;
                session.telemetry_output_tokens += sr.usage.output_tokens;
                if (tool_count_this_turn == 0 && !tui_composer_is_reading() && show_turn_stats())
                    fprintf(stderr, "%s  [ttft:%.0fms total:%.0fms %.0f tok/s]%s\n", TUI_DIM,
                            sr.telemetry.ttft_ms, sr.telemetry.total_ms,
                            sr.telemetry.tokens_per_sec, TUI_RESET);
                /* Paging telemetry: log tier sizes and retrieval stats */
                if (g_page_telemetry.retrieval_ms > 0 && !tui_composer_is_reading() &&
                    show_turn_stats()) {
                    fprintf(stderr,
                            "%s  [paging: P%d W%d D%d hints:%d cooc:%d emb:%d %.1fms -%dtok]%s\n",
                            TUI_DIM, g_page_telemetry.pinned_count, g_page_telemetry.working_count,
                            g_page_telemetry.discovery_count, g_page_telemetry.hint_count,
                            g_page_telemetry.cooc_predictions, g_page_telemetry.centroid_matches,
                            g_page_telemetry.retrieval_ms, g_page_telemetry.schema_tokens_saved,
                            TUI_RESET);
                }
                /* F40: Save latency breakdown for /perf */
                s_last_latency.dns_ms = sr.telemetry.latency.dns_ms;
                s_last_latency.connect_ms = sr.telemetry.latency.connect_ms;
                s_last_latency.tls_ms = sr.telemetry.latency.tls_ms;
                s_last_latency.ttfb_ms = sr.telemetry.latency.ttfb_ms;
                s_last_latency.total_ms = sr.telemetry.latency.total_ms;
            }
            /* F39: Throughput data kept for /perf; rendered inline in section divider */
            /* F7: Citations already shown inline as [N] markers during streaming */
            tui_citation_init(&s_citations); /* reset for next turn */
            /* Reset per-turn flame + DAG (data kept for /perf) */
            tui_flame_init(&s_flame);
            tui_dag_init(&s_dag);

            /* ── Router: record turn + decide successor model ─────────────── */
            {
                router_record_turn(&g_router, session.model, sr.usage.input_tokens,
                                   sr.usage.output_tokens, sr.telemetry.total_ms,
                                   accounted_turn_cost,
                                   sr.telemetry.tokens_per_sec, sr.ok);

                if (tool_count_this_turn == 0 && g_router.policy != ROUTER_POLICY_JEV) {
                    /* Only suggest after non-tool turns to avoid noise */
                    int ctx_window_now =
                        session.context_window > 0 ? session.context_window : CONTEXT_WINDOW_TOKENS;
                    int ctx_pct = sr.usage.input_tokens * 100 /
                                  (ctx_window_now > 0 ? ctx_window_now : 200000);
                    task_complexity_t complexity =
                        router_classify_task(NULL, session.turn_count, 0, ctx_pct);
                    router_decision_t rd =
                        router_decide(&g_router, session.model, complexity, session_cost(&session),
                                      sr.telemetry.total_ms, consecutive_tool_failures);
                    if (rd.should_switch && rd.model_id[0] &&
                        strcmp(rd.model_id, session.model) != 0 && !session.model_locked) {
                        const char *cur_pname =
                            g_provider ? g_provider->name
                                       : provider_route_for_model(session.model, api_key,
                                                                  g_provider_override_name);
                        const char *rd_pname = NULL;
                        bool rd_routable = provider_model_is_routable(
                            rd.model_id, api_key, g_provider_override_name, &rd_pname);
                        bool cross_provider =
                            rd_pname && cur_pname && strcmp(cur_pname, rd_pname) != 0;
                        bool cross_disabled =
                            env_truthy(getenv("DSCO_DISABLE_CROSS_PROVIDER_ROUTING"));

                        if (g_provider_override_name &&
                            strcmp(g_provider_override_name, "openrouter") != 0 &&
                            strcmp(provider_detect(rd.model_id, NULL), g_provider_override_name) !=
                                0)
                            goto skip_router_switch;
                        if (cross_provider && cross_disabled)
                            goto skip_router_switch;
                        if (rd_routable) {
                            char prev_model[128];
                            snprintf(prev_model, sizeof(prev_model), "%s", session.model);
                            snprintf(session.model, sizeof(session.model), "%s", rd.model_id);
                            session.context_window = model_context_window(rd.model_id);
                            tools_set_runtime_model(session.model);
                            ensure_provider(&session, api_key);
                            fprintf(
                                stderr,
                                "  \033[2m[router] %s → %s  reason=%s  confidence=%.0f%%\033[0m\n",
                                prev_model, session.model, switch_reason_name(rd.reason),
                                (double)rd.confidence * 100.0);
                        }
                    skip_router_switch:;
                    }
                }
            }

            /* Context maintenance runs before every request, using durable
             * archives rather than destructive post-response snipping. */

            if (assurance_decision != TOOL_ASSURANCE_RETRY &&
                assurance_decision != TOOL_ASSURANCE_BLOCK) {
                conv_add_assistant_raw(&conv, &sr.parsed);
            } else if (assurance_decision == TOOL_ASSURANCE_RETRY) {
                conv_add_assistant_text(
                    &conv, "[DSCO withheld an ungrounded response with no usable tool call.]");
            }

            /* Execute tools — parallel when multiple independent calls.
               Continue the loop only when we created follow-up user input
               (local tool results, tool-generated media, etc.). */
            bool needs_followup_turn = false;
            bool local_loop_stopped = false;

            if (assurance_decision == TOOL_ASSURANCE_RETRY) {
                char retry_prompt[768];
                tool_assurance_retry_prompt(&tool_assurance, retry_prompt,
                                            sizeof(retry_prompt));
                conv_add_user_text(&conv, retry_prompt);
                needs_followup_turn = true;
                snprintf(session.tool_choice, sizeof(session.tool_choice), "%s", "any");
                tool_assurance_choice_owned = true;
                fprintf(stderr, "  %scapability assurance: forcing tool execution (%u/%u)%s\n",
                        TUI_DIM, tool_assurance.retries, tool_assurance.max_retries, TUI_RESET);
                baseline_log("tool_assurance", "retry", tool_assurance.reason, NULL);
            } else if (assurance_decision == TOOL_ASSURANCE_BLOCK) {
                local_loop_stopped = true;
                if (tool_assurance_choice_owned)
                    session.tool_choice[0] = '\0';
                tui_error("provider ignored DSCO's required tool contract; ungrounded response withheld");
                baseline_log("tool_assurance", "provider_contract_violation",
                             tool_assurance.reason, NULL);
            } else if (tool_assurance_choice_owned &&
                       (assurance_decision == TOOL_ASSURANCE_TOOL_CALL ||
                        assurance_decision == TOOL_ASSURANCE_ACCEPT)) {
                session.tool_choice[0] = '\0';
            }

            /* tool_count_this_turn already computed above */
            total_tools_used += tool_count_this_turn;

            if (tool_count_this_turn == 1) {
                /* Single tool — execute inline with metrics + caching + watchdog */
                needs_followup_turn = true;
                for (int i = 0; i < sr.parsed.count; i++) {
                    content_block_t *blk = &sr.parsed.blocks[i];
                    if (blk->type && strcmp(blk->type, "tool_use") == 0) {
                        /* Show merged ⚡ name + args on one line */
                        print_tool_start_line(blk->tool_name, blk->tool_input);

                        char trust_reason[256];
                        const char *tier = session_trust_tier_to_string(session.trust_tier);
                        const char *exec_tier = tier;
                        if (!tools_is_allowed_for_tier(blk->tool_name, tier, trust_reason,
                                                       sizeof(trust_reason))) {
                            char deny_reason[256];
                            if (!maybe_escalate_tool_permission(blk->tool_name, tier, trust_reason,
                                                                &exec_tier, deny_reason,
                                                                sizeof(deny_reason))) {
                                native_tool_operation_complete(blk->tool_name, blk->tool_input,
                                                               false, 0.0, deny_reason);
                                print_tool_result(blk->tool_name, false, deny_reason);
                                baseline_log("security", "tool_blocked", deny_reason, NULL);
                                conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                           deny_reason, true);
                                journal_tool_call_record(blk->tool_name, blk->tool_id, blk->tool_input);
                                journal_tool_result_record(blk->tool_name, blk->tool_id, false, false,
                                                           0.0, deny_reason);
                                break;
                            }
                        }

                        /* Validate input schema */
                        char val_err[256];
                        if (!tools_validate_input(blk->tool_name, blk->tool_input, val_err,
                                                  sizeof(val_err))) {
                            fprintf(stderr, "  \033[31m\xe2\x9c\x98 %s\033[0m\n", val_err);
                            bool repeated_validation = note_tool_validation_failure(
                                &tool_metrics, blk->tool_name, blk->tool_input, val_err,
                                &last_validation_fail_hash, &consecutive_validation_fails);
                            consecutive_tool_failures++;
                            char validation_result[512];
                            snprintf(validation_result, sizeof(validation_result), "%s%s", val_err,
                                     repeated_validation
                                         ? "\n\n[STOP: identical local input validation failure "
                                           "repeated. Do not retry this tool call; choose a "
                                           "different approach or ask the user for help.]"
                                         : "");
                            native_tool_operation_complete(blk->tool_name, blk->tool_input,
                                                           false, 0.0, validation_result);
                            conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                       validation_result, true);
                            journal_tool_call_record(blk->tool_name, blk->tool_id, blk->tool_input);
                            journal_tool_result_record(blk->tool_name, blk->tool_id, false, false,
                                                       0.0, validation_result);
                            if (repeated_validation) {
                                fprintf(stderr,
                                        "  %s⚠ breaking loop: repeated invalid %s tool input%s\n",
                                        TUI_BYELLOW, blk->tool_name ? blk->tool_name : "unknown",
                                        TUI_RESET);
                                baseline_log("agent", "validation_loop_stop", validation_result,
                                             NULL);
                                local_loop_stopped = true;
                                needs_followup_turn = false;
                            }
                            break;
                        }
                        consecutive_validation_fails = 0;
                        last_validation_fail_hash = 0;

                        char *tool_result = safe_malloc(MAX_TOOL_RESULT);
                        tool_result[0] = '\0';
                        bool ok = false;
                        bool interactive_tool = dsco_tool_is_interactive(blk->tool_name);

                        pthread_mutex_lock(&g_locks.cache_lock);
                        tool_cache_prepare_call(&tool_cache, blk->tool_name, blk->tool_input);
                        pthread_mutex_unlock(&g_locks.cache_lock);

                        if (interactive_tool) {
                            interactive_input_begin(&followup_reader, &followup_active);
                            /* Interactive tools own the terminal/user turn. Never run them under
                             * spinner, watchdog, cache, or parallel orchestration: the UI must be
                             * live and repeat calls must re-ask rather than replay stale answers.
                             */
                            char tool_span[37] = "";
                            char chron_tool_span[37] = "";
                            trace_span_begin(trace_id, blk->tool_name, prompt_span, tool_span);
                            chronicle_tool_call_start(trace_id, chron_prompt_span, blk->tool_name,
                                                      blk->tool_id, blk->tool_input,
                                                      chron_tool_span);
                            journal_tool_call_record(blk->tool_name, blk->tool_id, blk->tool_input);
                            double t0 = now_ms();
                            tools_set_trace_context(trace_id, chron_prompt_span, chron_tool_span,
                                                    blk->tool_name);
                            pixel_tui_session_suspend_terminal(stderr);
                            ok = tools_execute_for_tier(blk->tool_name, blk->tool_input, exec_tier,
                                                        tool_result, MAX_TOOL_RESULT);
                            pixel_tui_session_resume_terminal(stderr);
                            interactive_input_end(&followup_reader, &followup_active,
                                                  &status_bar, &followup_queue);
                            tools_clear_trace_context();
                            double elapsed = (now_ms() - t0) * 1000.0;
                            result_spill(tool_result, MAX_TOOL_RESULT, blk->tool_name, 0);
                            size_t result_len = strlen(tool_result);
                            if (result_len >= MAX_TOOL_RESULT - 256) {
                                size_t cur = strlen(tool_result);
                                snprintf(tool_result + cur, MAX_TOOL_RESULT - cur,
                                         "\n[WARNING: output truncated at %zu bytes]", result_len);
                            }
                            print_tool_result_ex(blk->tool_name, ok, tool_result, elapsed);
                            pthread_mutex_lock(&g_locks.metrics_lock);
                            tool_metrics_record(&tool_metrics, blk->tool_name, ok, elapsed);
                            pthread_mutex_unlock(&g_locks.metrics_lock);
                            SI_RECORD_TOOL(blk->tool_name, ok, elapsed,
                                           (int)(strlen(tool_result) / 4));
                            trace_span_end(tool_span, ok ? "ok" : "error", NULL);
                            chronicle_tool_call_end(trace_id, chron_tool_span, blk->tool_name,
                                                    tool_result, ok, false, elapsed);
                            journal_tool_result_record(blk->tool_name, blk->tool_id, ok, false,
                                                       elapsed, tool_result);
                            conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                       tool_result, !ok);
                            free(tool_result);
                            continue;
                        }

                        /* Check cache (under lock) */
                        pthread_mutex_lock(&g_locks.cache_lock);
                        bool cache_hit =
                            tool_cache_get(&tool_cache, blk->tool_name, blk->tool_input,
                                           tool_result, MAX_TOOL_RESULT, &ok);
                        pthread_mutex_unlock(&g_locks.cache_lock);
                        dsco_strip_terminal_controls_inplace(tool_result);

                        if (cache_hit) {
                            /* Loop breaker: detect repeated identical cached failures */
                            if (!ok) {
                                uint32_t h = 2166136261u;
                                for (const char *p = blk->tool_name; *p; p++)
                                    h = (h ^ (uint8_t)*p) * 16777619u;
                                if (blk->tool_input) {
                                    for (const char *p = blk->tool_input; *p; p++)
                                        h = (h ^ (uint8_t)*p) * 16777619u;
                                }
                                if (h == last_fail_hash) {
                                    consecutive_cached_fails++;
                                } else {
                                    last_fail_hash = h;
                                    consecutive_cached_fails = 1;
                                }
                                if (consecutive_cached_fails >= 2) {
                                    /* Append stop nudge to break the loop */
                                    size_t tl = strlen(tool_result);
                                    snprintf(
                                        tool_result + tl, MAX_TOOL_RESULT - tl,
                                        "\n\n[STOP: You have called %s with identical arguments %d "
                                        "times "
                                        "and gotten the same error. Do NOT retry. Try a different "
                                        "tool or approach, or ask the user for help.]",
                                        blk->tool_name, consecutive_cached_fails);
                                    fprintf(
                                        stderr,
                                        "  %s⚠ loop detected: %s called %dx with same error%s\n",
                                        TUI_BYELLOW, blk->tool_name, consecutive_cached_fails,
                                        TUI_RESET);
                                }
                            } else {
                                consecutive_cached_fails = 0;
                            }

                            /* ▌ tool_response  name · cached  [in:.. out:.. $..] */
                            char trail[256];
                            int tpos =
                                snprintf(trail, sizeof(trail), "%s · cached", blk->tool_name);
                            if (turn_cost_included && tpos < (int)sizeof(trail)) {
                                snprintf(trail + tpos, sizeof(trail) - tpos,
                                         "  [in:%d out:%d included]", sr.usage.input_tokens,
                                         sr.usage.output_tokens);
                            } else {
                                const model_info_t *mi = model_lookup(session.model);
                                if (mi && tpos < (int)sizeof(trail)) {
                                    double tc = sr.usage.input_tokens * mi->input_price / 1e6 +
                                                sr.usage.output_tokens * mi->output_price / 1e6 +
                                                sr.usage.cache_read_input_tokens *
                                                    mi->cache_read_price / 1e6 +
                                                sr.usage.cache_creation_input_tokens *
                                                    mi->cache_write_price / 1e6;
                                    snprintf(trail + tpos, sizeof(trail) - tpos,
                                             "  [in:%d out:%d $%.4f]", sr.usage.input_tokens,
                                             sr.usage.output_tokens, tc);
                                }
                            }
                            print_cached_tool_result(blk->tool_name, blk->tool_input,
                                                     ok, tool_result, trail);
                        } else {
                            /* Trace span for tool execution */
                            char tool_span[37] = "";
                            char chron_tool_span[37] = "";
                            trace_span_begin(trace_id, blk->tool_name, prompt_span, tool_span);
                            chronicle_tool_call_start(trace_id, chron_prompt_span, blk->tool_name,
                                                      blk->tool_id, blk->tool_input,
                                                      chron_tool_span);
                            journal_tool_call_record(blk->tool_name, blk->tool_id, blk->tool_input);

                            /* Start async spinner + watchdog */
                            tui_async_spinner_t spinner;
                            tui_tool_type_t tt = tui_classify_tool(blk->tool_name);
                            tui_async_spinner_start(&spinner, blk->tool_name, tt);

                            tool_watchdog_t wd;
                            int timeout = tool_timeout_for_input(blk->tool_name, blk->tool_input);
                            g_tool_timed_out = 0;
                            watchdog_start(&wd, pthread_self(), blk->tool_name, timeout);

                            double t0 = now_ms();
                            tools_set_trace_context(trace_id, chron_prompt_span, chron_tool_span,
                                                    blk->tool_name);
                            ok = tools_execute_for_tier(blk->tool_name, blk->tool_input, exec_tier,
                                                        tool_result, MAX_TOOL_RESULT);
                            tools_clear_trace_context();
                            dsco_strip_terminal_controls_inplace(tool_result);

                            result_spill(tool_result, MAX_TOOL_RESULT, blk->tool_name, 0);
                            size_t result_len = strlen(tool_result);
                            if (result_len >= MAX_TOOL_RESULT - 256) {
                                size_t cur = strlen(tool_result);
                                snprintf(tool_result + cur, MAX_TOOL_RESULT - cur,
                                         "\n[WARNING: output truncated at %zu bytes — full output "
                                         "exceeds %d byte limit]",
                                         result_len, MAX_TOOL_RESULT);
                            }

                            double elapsed = (now_ms() - t0) * 1000.0;

                            bool was_timeout = wd.timed_out || tool_telemetry_origin() != TOOL_TIMEOUT_NONE;
                            watchdog_stop(&wd);

                            /* Build inline usage+cost suffix */
                            char spin_suffix[128] = "";
                            if (turn_cost_included) {
                                snprintf(spin_suffix, sizeof(spin_suffix),
                                         "[in:%d out:%d $%.4f subscription]", sr.usage.input_tokens,
                                         sr.usage.output_tokens, accounted_turn_cost);
                            } else {
                                const model_info_t *mi = model_lookup(session.model);
                                if (mi) {
                                    double tc2 = sr.usage.input_tokens * mi->input_price / 1e6 +
                                                 sr.usage.output_tokens * mi->output_price / 1e6 +
                                                 sr.usage.cache_read_input_tokens *
                                                     mi->cache_read_price / 1e6 +
                                                 sr.usage.cache_creation_input_tokens *
                                                     mi->cache_write_price / 1e6;
                                    snprintf(spin_suffix, sizeof(spin_suffix),
                                             "[in:%d out:%d $%.4f]", sr.usage.input_tokens,
                                             sr.usage.output_tokens, tc2);
                                } else {
                                    snprintf(spin_suffix, sizeof(spin_suffix), "[in:%d out:%d]",
                                             sr.usage.input_tokens, sr.usage.output_tokens);
                                }
                            }

                            /* Stop spinner — shows completion line with inline metadata */
                            tui_async_spinner_stop(&spinner, ok && !was_timeout, tool_result,
                                                   elapsed, spin_suffix);

                            /* A call timeout must preserve process-wide user interruption. */
                            if (was_timeout) {
                                ok = false;
                                size_t cur = strlen(tool_result);
                                snprintf(tool_result + cur, MAX_TOOL_RESULT - cur,
                                         "\n[timeout: %s exceeded %ds]", blk->tool_name, timeout);
                            }

                            /* F8: Add to flame timeline */
                            tui_flame_add(&s_flame, blk->tool_name, t0 * 1000.0,
                                          (t0 + elapsed / 1000.0) * 1000.0, ok && !was_timeout, tt);
                            /* F10: Track tool dependency (sequential implies dependency) */
                            {
                                int node = tui_dag_add_node(&s_dag, blk->tool_name);
                                if (s_dag.node_count > 1 && node > 0)
                                    tui_dag_add_edge(&s_dag, node - 1, node);
                            }

                            /* Record metrics (under lock) */
                            pthread_mutex_lock(&g_locks.metrics_lock);
                            tool_metrics_record(&tool_metrics, blk->tool_name, ok, elapsed);
                            if (was_timeout) {
                                const tool_metric_t *m =
                                    tool_metrics_get(&tool_metrics, blk->tool_name);
                                if (m)
                                    ((tool_metric_t *)m)->timeouts++;
                            }
                            pthread_mutex_unlock(&g_locks.metrics_lock);
                            SI_RECORD_TOOL(blk->tool_name, ok && !was_timeout, elapsed,
                                           (int)(strlen(tool_result) / 4));

                            /* Cache result (under lock) — don't cache timeouts */
                            if (!was_timeout) {
                                pthread_mutex_lock(&g_locks.cache_lock);
                                tool_cache_put(&tool_cache, blk->tool_name, blk->tool_input,
                                               tool_result, ok, 60.0);
                                pthread_mutex_unlock(&g_locks.cache_lock);
                            }

                            /* Reset loop breaker on fresh (non-cached) execution */
                            if (ok)
                                consecutive_cached_fails = 0;

                            trace_span_end(tool_span,
                                           was_timeout ? "timeout" : (ok ? "ok" : "error"), NULL);
                            chronicle_tool_call_end(trace_id, chron_tool_span, blk->tool_name,
                                                    tool_result, ok && !was_timeout, was_timeout,
                                                    elapsed);
                        }
                        /* Track file reads for post-compact restoration */
                        if (ok && blk->tool_name &&
                            (strcmp(blk->tool_name, "read_file") == 0 ||
                             strcmp(blk->tool_name, "view_file") == 0)) {
                            /* Extract path from tool_input JSON */
                            const char *path_key = strstr(blk->tool_input, "\"path\"");
                            if (path_key) {
                                const char *q1 = strchr(path_key + 6, '"');
                                if (q1) {
                                    const char *q2 = strchr(q1 + 1, '"');
                                    if (q2 && (q2 - q1 - 1) < 500) {
                                        char fpath[512];
                                        int plen = (int)(q2 - q1 - 1);
                                        memcpy(fpath, q1 + 1, plen);
                                        fpath[plen] = '\0';
                                        post_compact_restore_track(&file_restore, fpath,
                                                                   tool_result);
                                    }
                                }
                            }
                        }

                        /* Spinner printed result for non-cached; cache-hit printed inline above */
                        headless_tool_guard_note_execution(&progress_guard, blk->tool_name,
                            blk->tool_input, tool_result, ok, false);
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name, tool_result,
                                                   !ok);

                        /* §9: Auto-embed pipeline — capture tool results into working memory */
                        if (ok && tool_result && strlen(tool_result) > 200 &&
                            g_embed_batch.count < EMBED_BATCH_CAP) {
                            agent_memory_ensure_init();
                            extract_bookend_summary(tool_result,
                                                    g_embed_batch.text[g_embed_batch.count],
                                                    sizeof(g_embed_batch.text[0]));
                            snprintf(g_embed_batch.key[g_embed_batch.count],
                                     sizeof(g_embed_batch.key[0]), "tool_%s_t%d",
                                     blk->tool_name ? blk->tool_name : "?", session.turn_count);
                            g_embed_batch.count++;
                            if (g_embed_batch.count >= EMBED_BATCH_CAP)
                                flush_embed_batch();
                        }

                        free(tool_result);
                    }
                }
            } else if (tool_count_this_turn > 1) {
                /* Pure concurrent-safe read batches run in parallel. Mixed
                 * batches preserve model order so readers cannot race writes. */
                needs_followup_turn = true;

                /* Collect tool names for batch spinner */
                const char *batch_names[TUI_BATCH_MAX];
                int batch_indices[TUI_BATCH_MAX];
                int batch_n = 0;
                for (int i = 0; i < sr.parsed.count && batch_n < TUI_BATCH_MAX; i++) {
                    content_block_t *blk = &sr.parsed.blocks[i];
                    if (blk->type && strcmp(blk->type, "tool_use") == 0) {
                        batch_names[batch_n] = blk->tool_name;
                        batch_indices[batch_n] = i;
                        batch_n++;
                    }
                }

                const char *tier = session_trust_tier_to_string(session.trust_tier);
                const char *batch_tiers[TUI_BATCH_MAX];
                bool batch_policy_blocked[TUI_BATCH_MAX];
                char batch_policy_reason[TUI_BATCH_MAX][256];
                for (int bi = 0; bi < batch_n; bi++) {
                    content_block_t *blk = &sr.parsed.blocks[batch_indices[bi]];
                    batch_tiers[bi] = tier;
                    batch_policy_blocked[bi] = false;
                    batch_policy_reason[bi][0] = '\0';

                    char trust_reason[256];
                    if (!tools_is_allowed_for_tier(blk->tool_name, tier, trust_reason,
                                                   sizeof(trust_reason))) {
                        const char *exec_tier = tier;
                        if (maybe_escalate_tool_permission(blk->tool_name, tier, trust_reason,
                                                           &exec_tier, batch_policy_reason[bi],
                                                           sizeof(batch_policy_reason[bi]))) {
                            batch_tiers[bi] = exec_tier;
                        } else {
                            batch_policy_blocked[bi] = true;
                        }
                    }
                }

                bool batch_has_interactive = false;
                /* Per-call concurrency partition. The old policy serialized the
                 * ENTIRE batch when any single call was unsafe — one write in a
                 * 20-call batch collapsed 20 parallel lanes into a single-file
                 * line. Frontier models emit large mixed batches deliberately;
                 * the correct semantics are prefix-parallel: every safe reader
                 * BEFORE the first mutating call runs concurrently (nothing it
                 * reads can be dirtied), and execution from the first mutation
                 * onward stays serial in model order (a read after a write must
                 * observe that write). */
                bool call_safe[TUI_BATCH_MAX];
                int first_unsafe = batch_n; /* index of first mutating call */
                for (int bi = 0; bi < batch_n; bi++) {
                    content_block_t *blk = &sr.parsed.blocks[batch_indices[bi]];
                    bool safe = tools_call_is_concurrent_safe(blk->tool_name, blk->tool_input);
                    bool interactive = dsco_tool_is_interactive(blk->tool_name);
                    call_safe[bi] = safe && !interactive;
                    if (!call_safe[bi] && first_unsafe == batch_n)
                        first_unsafe = bi;
                    if (interactive)
                        batch_has_interactive = true;
                }

                tui_batch_spinner_t batch_spinner;
                memset(&batch_spinner, 0, sizeof(batch_spinner));
                if (!batch_has_interactive)
                    tui_batch_spinner_start(&batch_spinner, batch_names, batch_n);

                /* ── Partition: concurrent (read-only) vs serial (write) ── */
                concurrent_tool_slot_t *conc_slots =
                    safe_malloc((batch_n > 0 ? batch_n : 1) * sizeof(concurrent_tool_slot_t));
                concurrent_tool_completion_t conc_completion = {
                    .mutex = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};
                int conc_count = 0;
                int serial_indices_arr[TUI_BATCH_MAX];
                int serial_count = 0;

                /* Pre-process: policy decision, validation, cache check, then route */
                for (int bi = 0; bi < batch_n; bi++) {
                    content_block_t *blk = &sr.parsed.blocks[batch_indices[bi]];

                    /* Populate args preview */
                    {
                        char bp[128];
                        extract_tool_preview(blk->tool_name, blk->tool_input, bp, sizeof(bp));
                        if (!batch_has_interactive) {
                            pthread_mutex_lock(&batch_spinner.mutex);
                            if (bi < batch_spinner.count)
                                snprintf(batch_spinner.entries[bi].args_preview,
                                         sizeof(batch_spinner.entries[bi].args_preview), "%s", bp);
                            pthread_mutex_unlock(&batch_spinner.mutex);
                        }
                    }

                    if (batch_policy_blocked[bi]) {
                        tui_batch_spinner_complete(&batch_spinner, bi, false,
                                                   batch_policy_reason[bi], 0.0);
                        native_tool_operation_complete(blk->tool_name, blk->tool_input,
                                                       false, 0.0,
                                                       batch_policy_reason[bi]);
                        baseline_log("security", "tool_blocked", batch_policy_reason[bi], NULL);
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                   batch_policy_reason[bi], true);
                        continue;
                    }

                    /* Validation */
                    char val_err[256];
                    if (!tools_validate_input(blk->tool_name, blk->tool_input, val_err,
                                              sizeof(val_err))) {
                        bool repeated_validation = note_tool_validation_failure(
                            &tool_metrics, blk->tool_name, blk->tool_input, val_err,
                            &last_validation_fail_hash, &consecutive_validation_fails);
                        consecutive_tool_failures++;
                        char validation_result[512];
                        snprintf(validation_result, sizeof(validation_result), "%s%s", val_err,
                                 repeated_validation
                                     ? "\n\n[STOP: identical local input validation failure "
                                       "repeated. Do not retry this tool call; choose a different "
                                       "approach or ask the user for help.]"
                                     : "");
                        tui_batch_spinner_complete(&batch_spinner, bi, false, val_err, 0.0);
                        native_tool_operation_complete(blk->tool_name, blk->tool_input,
                                                       false, 0.0, validation_result);
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                   validation_result, true);
                        if (repeated_validation) {
                            fprintf(stderr,
                                    "  %s⚠ breaking loop: repeated invalid %s tool input%s\n",
                                    TUI_BYELLOW, blk->tool_name ? blk->tool_name : "unknown",
                                    TUI_RESET);
                            baseline_log("agent", "validation_loop_stop", validation_result, NULL);
                            local_loop_stopped = true;
                            needs_followup_turn = false;
                            conc_count = 0;
                            serial_count = 0;
                            break;
                        }
                        continue;
                    }
                    consecutive_validation_fails = 0;
                    last_validation_fail_hash = 0;

                    if (local_loop_stopped)
                        continue;

                    bool interactive_tool = dsco_tool_is_interactive(blk->tool_name);
                    if (interactive_tool) {
                        serial_indices_arr[serial_count++] = bi;
                        continue;
                    }

                    /* Cache check */
                    char *cached_result = safe_malloc(MAX_TOOL_RESULT);
                    cached_result[0] = '\0';
                    bool cached_ok = false;
                    pthread_mutex_lock(&g_locks.cache_lock);
                    /* Cache reuse is sound only in the pre-mutation prefix: a
                     * read scheduled after a write in this batch must not serve
                     * a pre-write cached value. */
                    bool cache_hit = (bi < first_unsafe) &&
                        tool_cache_get(&tool_cache, blk->tool_name, blk->tool_input,
                                       cached_result, MAX_TOOL_RESULT, &cached_ok);
                    pthread_mutex_unlock(&g_locks.cache_lock);

                    if (cache_hit) {
                        dsco_strip_terminal_controls_inplace(cached_result);
                        if (!cached_ok) {
                            uint32_t h = 2166136261u;
                            for (const char *p = blk->tool_name; *p; p++)
                                h = (h ^ (uint8_t)*p) * 16777619u;
                            if (blk->tool_input)
                                for (const char *p = blk->tool_input; *p; p++)
                                    h = (h ^ (uint8_t)*p) * 16777619u;
                            if (h == last_fail_hash)
                                consecutive_cached_fails++;
                            else {
                                last_fail_hash = h;
                                consecutive_cached_fails = 1;
                            }
                            if (consecutive_cached_fails >= 2) {
                                size_t tl = strlen(cached_result);
                                snprintf(cached_result + tl, MAX_TOOL_RESULT - tl,
                                         "\n\n[STOP: identical call failed %d times. "
                                         "Try a different approach.]",
                                         consecutive_cached_fails);
                            }
                        } else {
                            consecutive_cached_fails = 0;
                        }
                        tui_batch_spinner_complete(&batch_spinner, bi, cached_ok, "cached", 0.0);
                        native_tool_operation_complete(blk->tool_name, blk->tool_input,
                                                       cached_ok, 0.0, cached_result);
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                   cached_result, !cached_ok);
                        free(cached_result);
                        continue;
                    }
                    free(cached_result);

                    /* Prefix-parallel: safe readers before the first mutation
                     * fan out on threads; everything from the first mutation on
                     * runs serial in model order. */
                    if (bi < first_unsafe && conc_count < CONCURRENT_TOOL_MAX) {
                        concurrent_tool_slot_t *s = &conc_slots[conc_count];
                        memset(s, 0, sizeof(*s));
                        s->tool_name = blk->tool_name;
                        s->tool_id = blk->tool_id;
                        s->tool_input = blk->tool_input;
                        s->tier = batch_tiers[bi];
                        s->block_index = batch_indices[bi];
                        s->batch_index = bi;
                        s->completion = &conc_completion;
                        s->result = safe_malloc(MAX_TOOL_RESULT);
                        s->result[0] = '\0';
                        conc_count++;
                    } else {
                        serial_indices_arr[serial_count++] = bi;
                    }
                }

                /* ── Launch all concurrent read-only tools ── */
                double conc_t0 = now_ms();
                for (int ci = 0; ci < conc_count; ci++) {
                    conc_slots[ci].thread_started =
                        pthread_create(&conc_slots[ci].thread, NULL, concurrent_tool_thread,
                                       &conc_slots[ci]) == 0;
                    if (!conc_slots[ci].thread_started)
                        concurrent_tool_thread(&conc_slots[ci]);
                }

                /* Mixed batches execute here in original model order. Only an
                 * all-reader batch can have concurrently running workers. */
                for (int si = 0; si < serial_count; si++) {
                    int bi = serial_indices_arr[si];
                    content_block_t *blk = &sr.parsed.blocks[batch_indices[bi]];
                    if (g_interrupted) {
                        native_tool_operation_complete(
                            blk->tool_name, blk->tool_input, false, 0.0,
                            "tool execution interrupted by user");
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name,
                                                   "tool execution interrupted by user", true);
                        tui_batch_spinner_complete(&batch_spinner, bi, false, "interrupted", 0.0);
                        continue;
                    }

                    char *tool_result = safe_malloc(MAX_TOOL_RESULT);
                    tool_result[0] = '\0';
                    bool ok = false;

                    pthread_mutex_lock(&g_locks.cache_lock);
                    tool_cache_prepare_call(&tool_cache, blk->tool_name, blk->tool_input);
                    pthread_mutex_unlock(&g_locks.cache_lock);

                    if (dsco_tool_is_interactive(blk->tool_name)) {
                        interactive_input_begin(&followup_reader, &followup_active);
                        char tool_span[37] = "";
                        char chron_tool_span[37] = "";
                        trace_span_begin(trace_id, blk->tool_name, prompt_span, tool_span);
                        chronicle_tool_call_start(trace_id, chron_prompt_span, blk->tool_name,
                                                  blk->tool_id, blk->tool_input, chron_tool_span);
                        journal_tool_call_record(blk->tool_name, blk->tool_id, blk->tool_input);
                        double t0 = now_ms();
                        tools_set_trace_context(trace_id, chron_prompt_span, chron_tool_span,
                                                blk->tool_name);
                        pixel_tui_session_suspend_terminal(stderr);
                        ok = tools_execute_for_tier(blk->tool_name, blk->tool_input,
                                                    batch_tiers[bi], tool_result, MAX_TOOL_RESULT);
                        pixel_tui_session_resume_terminal(stderr);
                        interactive_input_end(&followup_reader, &followup_active,
                                              &status_bar, &followup_queue);
                        tools_clear_trace_context();
                        double elapsed = (now_ms() - t0) * 1000.0;
                        result_spill(tool_result, MAX_TOOL_RESULT, blk->tool_name, 0);
                        size_t result_len2 = strlen(tool_result);
                        if (result_len2 >= MAX_TOOL_RESULT - 256) {
                            size_t cur = strlen(tool_result);
                            snprintf(tool_result + cur, MAX_TOOL_RESULT - cur,
                                     "\n[WARNING: output truncated at %zu bytes]", result_len2);
                        }
                        print_tool_result_ex(blk->tool_name, ok, tool_result, elapsed);
                        pthread_mutex_lock(&g_locks.metrics_lock);
                        tool_metrics_record(&tool_metrics, blk->tool_name, ok, elapsed);
                        pthread_mutex_unlock(&g_locks.metrics_lock);
                        SI_RECORD_TOOL(blk->tool_name, ok, elapsed, (int)(strlen(tool_result) / 4));
                        trace_span_end(tool_span, ok ? "ok" : "error", NULL);
                        chronicle_tool_call_end(trace_id, chron_tool_span, blk->tool_name,
                                                tool_result, ok, false, elapsed);
                        headless_tool_guard_note_execution(&progress_guard, blk->tool_name,
                            blk->tool_input, tool_result, ok, false);
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name, tool_result,
                                                   !ok);
                        free(tool_result);
                        continue;
                    }

                    char tool_span[37] = "";
                    char chron_tool_span[37] = "";
                    trace_span_begin(trace_id, blk->tool_name, prompt_span, tool_span);
                    chronicle_tool_call_start(trace_id, chron_prompt_span, blk->tool_name,
                                              blk->tool_id, blk->tool_input, chron_tool_span);
                    journal_tool_call_record(blk->tool_name, blk->tool_id, blk->tool_input);

                    tool_watchdog_t wd;
                    int timeout = tool_timeout_for_input(blk->tool_name, blk->tool_input);
                    g_tool_timed_out = 0;
                    watchdog_start(&wd, pthread_self(), blk->tool_name, timeout);

                    double t0 = now_ms();
                    tools_set_trace_context(trace_id, chron_prompt_span, chron_tool_span,
                                            blk->tool_name);
                    ok = tools_execute_for_tier(blk->tool_name, blk->tool_input, batch_tiers[bi],
                                                tool_result, MAX_TOOL_RESULT);
                    tools_clear_trace_context();
                    dsco_strip_terminal_controls_inplace(tool_result);
                    double elapsed = (now_ms() - t0) * 1000.0;

                    result_spill(tool_result, MAX_TOOL_RESULT, blk->tool_name, 0);
                    size_t result_len2 = strlen(tool_result);
                    if (result_len2 >= MAX_TOOL_RESULT - 256) {
                        size_t cur = strlen(tool_result);
                        snprintf(tool_result + cur, MAX_TOOL_RESULT - cur,
                                 "\n[WARNING: output truncated at %zu bytes]", result_len2);
                    }

                    bool was_timeout = wd.timed_out || tool_telemetry_origin() != TOOL_TIMEOUT_NONE;
                    watchdog_stop(&wd);

                    if (was_timeout) {
                        ok = false;
                        size_t cur = strlen(tool_result);
                        snprintf(tool_result + cur, MAX_TOOL_RESULT - cur,
                                 "\n[timeout: %s exceeded %ds]", blk->tool_name, timeout);
                    }

                    tui_batch_spinner_complete(&batch_spinner, bi, ok && !was_timeout, tool_result,
                                               elapsed);

                    pthread_mutex_lock(&g_locks.metrics_lock);
                    tool_metrics_record(&tool_metrics, blk->tool_name, ok, elapsed);
                    if (was_timeout) {
                        const tool_metric_t *m = tool_metrics_get(&tool_metrics, blk->tool_name);
                        if (m)
                            ((tool_metric_t *)m)->timeouts++;
                    }
                    pthread_mutex_unlock(&g_locks.metrics_lock);
                    SI_RECORD_TOOL(blk->tool_name, ok && !was_timeout, elapsed,
                                   (int)(strlen(tool_result) / 4));

                    if (!was_timeout) {
                        pthread_mutex_lock(&g_locks.cache_lock);
                        tool_cache_put(&tool_cache, blk->tool_name, blk->tool_input, tool_result,
                                       ok, 60.0);
                        pthread_mutex_unlock(&g_locks.cache_lock);
                    }
                    trace_span_end(tool_span, was_timeout ? "timeout" : (ok ? "ok" : "error"),
                                   NULL);
                    chronicle_tool_call_end(trace_id, chron_tool_span, blk->tool_name, tool_result,
                                            ok && !was_timeout, was_timeout, elapsed);

                    /* Track file reads */
                    if (ok && blk->tool_name &&
                        (strcmp(blk->tool_name, "read_file") == 0 ||
                         strcmp(blk->tool_name, "view_file") == 0)) {
                        const char *path_key = strstr(blk->tool_input, "\"path\"");
                        if (path_key) {
                            const char *q1 = strchr(path_key + 6, '"');
                            if (q1) {
                                const char *q2 = strchr(q1 + 1, '"');
                                if (q2 && (q2 - q1 - 1) < 500) {
                                    char fpath[512];
                                    int plen = (int)(q2 - q1 - 1);
                                    memcpy(fpath, q1 + 1, plen);
                                    fpath[plen] = '\0';
                                    post_compact_restore_track(&file_restore, fpath, tool_result);
                                }
                            }
                        }
                    }

                    headless_tool_guard_note_execution(&progress_guard, blk->tool_name,
                        blk->tool_input, tool_result, ok, false);
                    conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name, tool_result,
                                               !ok);
                    free(tool_result);
                }

                /* ── Join concurrent tools as each completes ── */
                bool conc_collected[CONCURRENT_TOOL_MAX] = {0};
                int conc_done = 0;
                while (conc_done < conc_count) {
                    bool progressed = false;
                    for (int ci = 0; ci < conc_count; ci++) {
                        concurrent_tool_slot_t *s = &conc_slots[ci];
                        if (conc_collected[ci] || !concurrent_tool_done(s))
                            continue;

                        if (s->thread_started)
                            pthread_join(s->thread, NULL);
                        if (!tool_content_merge(s->content)) {
                            s->ok = false;
                            snprintf(s->result, MAX_TOOL_RESULT,
                                     "error: image delivery exceeded batch capacity; request fewer images");
                        }
                        s->content = NULL;
                        conc_collected[ci] = true;
                        conc_done++;
                        progressed = true;

                        content_block_t *blk = &sr.parsed.blocks[s->block_index];
                        char chron_tool_span[37] = "";
                        chronicle_tool_call_start(trace_id, chron_prompt_span, s->tool_name,
                                                  blk->tool_id, s->tool_input, chron_tool_span);
                        journal_tool_call_record(s->tool_name, blk->tool_id, s->tool_input);

                        tui_batch_spinner_complete(&batch_spinner, s->batch_index,
                                                   s->ok && !s->was_timeout, s->result,
                                                   s->elapsed_ms);

                        pthread_mutex_lock(&g_locks.metrics_lock);
                        tool_metrics_record(&tool_metrics, s->tool_name, s->ok, s->elapsed_ms);
                        if (s->was_timeout) {
                            const tool_metric_t *m = tool_metrics_get(&tool_metrics, s->tool_name);
                            if (m)
                                ((tool_metric_t *)m)->timeouts++;
                        }
                        pthread_mutex_unlock(&g_locks.metrics_lock);
                        SI_RECORD_TOOL(s->tool_name, s->ok && !s->was_timeout, s->elapsed_ms,
                                       (int)(strlen(s->result) / 4));

                        if (!s->was_timeout) {
                            pthread_mutex_lock(&g_locks.cache_lock);
                            tool_cache_put(&tool_cache, s->tool_name, s->tool_input, s->result,
                                           s->ok, 60.0);
                            pthread_mutex_unlock(&g_locks.cache_lock);
                        }

                        /* Track file reads */
                        if (s->ok && s->tool_name &&
                            (strcmp(s->tool_name, "read_file") == 0 ||
                             strcmp(s->tool_name, "view_file") == 0)) {
                            const char *path_key = strstr(s->tool_input, "\"path\"");
                            if (path_key) {
                                const char *q1 = strchr(path_key + 6, '"');
                                if (q1) {
                                    const char *q2 = strchr(q1 + 1, '"');
                                    if (q2 && (q2 - q1 - 1) < 500) {
                                        char fpath[512];
                                        int plen = (int)(q2 - q1 - 1);
                                        memcpy(fpath, q1 + 1, plen);
                                        fpath[plen] = '\0';
                                        post_compact_restore_track(&file_restore, fpath, s->result);
                                    }
                                }
                            }
                        }

                        tool_telemetry_reset();
                        tool_telemetry_timeout(s->timeout_origin);
                        chronicle_tool_call_end(trace_id, chron_tool_span, s->tool_name, s->result,
                                                s->ok && !s->was_timeout, s->was_timeout,
                                                s->elapsed_ms);
                        headless_tool_guard_note_execution(&progress_guard, blk->tool_name,
                            blk->tool_input, s->result, s->ok && !s->was_timeout, false);
                        conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name, s->result,
                                                   !s->ok);

                        tui_flame_add(&s_flame, s->tool_name, conc_t0 * 1000.0,
                                      (conc_t0 + s->elapsed_ms / 1000.0) * 1000.0,
                                      s->ok && !s->was_timeout, tui_classify_tool(s->tool_name));

                        free(s->result);
                    }
                    if (!progressed) {
                        concurrent_tool_wait(&conc_completion, conc_done);
                    }
                }

                if (conc_count > 0 && !pixel_tui_session_active()) {
                    fprintf(stderr, "  %s\xe2\x9a\xa1 %d tools ran concurrently (read-only)%s\n",
                            TUI_DIM, conc_count, TUI_RESET);
                }

                free(conc_slots);
                pthread_cond_destroy(&conc_completion.ready);
                pthread_mutex_destroy(&conc_completion.mutex);

                if (!batch_has_interactive)
                    tui_batch_spinner_stop(&batch_spinner);

                /* Update co-occurrence matrix */
                {
                    const char *cooc_names[TUI_BATCH_MAX];
                    for (int ci = 0; ci < batch_n; ci++)
                        cooc_names[ci] = batch_names[ci];
                    if (batch_n >= 2)
                        tools_cooc_update(cooc_names, batch_n);
                    tools_cooc_inject_hints(cooc_names, batch_n);
                }

                /* Batch aggregate summary */
                if (!batch_has_interactive && batch_n >= 2) {
                    const model_info_t *mi = model_lookup(session.model);
                    char batch_cost_suffix[128] = "";
                    if (turn_cost_included) {
                        snprintf(batch_cost_suffix, sizeof(batch_cost_suffix),
                                 "[in:%d out:%d $%.4f subscription]", sr.usage.input_tokens,
                                 sr.usage.output_tokens, accounted_turn_cost);
                    } else if (mi) {
                        double tc2 =
                            sr.usage.input_tokens * mi->input_price / 1e6 +
                            sr.usage.output_tokens * mi->output_price / 1e6 +
                            sr.usage.cache_read_input_tokens * mi->cache_read_price / 1e6 +
                            sr.usage.cache_creation_input_tokens * mi->cache_write_price / 1e6;
                        snprintf(batch_cost_suffix, sizeof(batch_cost_suffix),
                                 "[in:%d out:%d $%.4f]", sr.usage.input_tokens,
                                 sr.usage.output_tokens, tc2);
                    }
                    tui_batch_summary(&batch_spinner, batch_cost_suffix);
                }
            }

            /* Hard loop break: if 3+ consecutive identical cached failures,
               force end of turn to prevent burning budget on repeated errors */
            if (consecutive_cached_fails >= 3 && needs_followup_turn) {
                fprintf(stderr, "  %s⚠ breaking loop: %d consecutive identical cached failures%s\n",
                        TUI_BYELLOW, consecutive_cached_fails, TUI_RESET);
                needs_followup_turn = false;
            }
            const char *progress_stop = headless_tool_guard_stop_reason(&progress_guard);
            if (progress_stop) {
                needs_followup_turn = false;
                local_loop_stopped = true;
                if (goal_is_active(&session)) goal_pause(&session, progress_stop);
                baseline_log("agent", "no_progress_stop", progress_stop, NULL);
                critical_stamp_print(stderr, progress_stop,
                    "The current turn stopped without verified completion.",
                    "Inspect the last tool results and resume with a corrected action.");
            }

            /* NOTE: we deliberately do NOT compact the most-recent tool turn
             * here. Doing so rewrites the tool_result the model is about to
             * read for the first time down to a tiny preview, so the model
             * never sees tool output larger than the cap and spins re-reading
             * it (a 4.8 KB file read truncated to ~728 chars → endless retry
             * loop). Anthropic accepts a tool_use/tool_result continuation
             * with extended thinking enabled and no replayed thinking block,
             * so the flatten-to-text workaround is unnecessary. Genuine
             * context pressure is handled by conv_auto_compact (which trims
             * OLD results) and by ctx_persist_and_truncate (which caps huge
             * outputs at creation time and stashes the full text in the VFS). */

            /* F10: Render tool dependency graph (compact, 1 line) */
            tui_dag_render(&s_dag);

            /* F30: Enhanced section divider with success/fail/cache/context */
            if (!pixel_tui_session_active() &&
                (tool_count_this_turn > 0 || !tui_composer_is_reading())) {
                double turn_cost = session_cost(&session);
                double tps = sr.telemetry.tokens_per_sec;
                int ctx_used = conv_token_estimate(&conv, &session);
                int ctx_max =
                    session.context_window > 0 ? session.context_window : CONTEXT_WINDOW_TOKENS;
                double ctx_pct = ctx_max > 0 ? 100.0 * ctx_used / ctx_max : 0;
                if (ctx_pct > 100.0)
                    ctx_pct = 100.0;

                /* Count successes/failures for this turn from flame data */
                int turn_ok = 0, turn_fail = 0, turn_cache = 0;
                for (int fi = 0; fi < s_flame.count; fi++) {
                    if (s_flame.entries[fi].ok)
                        turn_ok++;
                    else
                        turn_fail++;
                }
                /* If no flame data and no local stop, assume all tools succeeded. Validation
                 * failures never enter the flame timeline, so repeated malformed tool calls must
                 * not render as successful work. */
                if (s_flame.count == 0 && tool_count_this_turn > 0 && !local_loop_stopped)
                    turn_ok = tool_count_this_turn;
                if (local_loop_stopped)
                    turn_fail = tool_count_this_turn > 0 ? tool_count_this_turn : 1;
                turn_cache = tool_cache.hits; /* session-level cache hits */

                /* Get git branch for divider */
                char div_branch[128] = "";
                if (g_features.branch_indicator) {
                    FILE *gbf = popen("git rev-parse --abbrev-ref HEAD 2>/dev/null", "r");
                    if (gbf) {
                        if (fgets(div_branch, sizeof(div_branch), gbf)) {
                            size_t bl = strlen(div_branch);
                            if (bl > 0 && div_branch[bl - 1] == '\n')
                                div_branch[bl - 1] = '\0';
                        }
                        pclose(gbf);
                    }
                }

                tui_section_divider_ex(session.user_turn_count, turn_ok, turn_fail, turn_cache,
                                       turn_cost, session.model, tps, ctx_pct, div_branch);
            }

            /* Consume structured image results, including collected parallel tools. */
            tool_content_t *images = tool_content_take();
            for (tool_content_t *im = images; im; im = im->next) {
                if (!local_loop_stopped) {
                    conv_add_user_image_base64(&conv, im->mime_type, im->data,
                                               "Tool observation.");
                    needs_followup_turn = true;
                }
            }
            tool_content_free(images);

            /* Check for tool-generated documents */
            char doc_tmp[256];
            snprintf(doc_tmp, sizeof(doc_tmp), "/tmp/dsco_doc_%d.b64", getpid());
            FILE *doc_f = fopen(doc_tmp, "r");
            if (doc_f) {
                char media_type[64] = "";
                if (fgets(media_type, sizeof(media_type), doc_f)) {
                    size_t mt_len = strlen(media_type);
                    if (mt_len > 0 && media_type[mt_len - 1] == '\n')
                        media_type[mt_len - 1] = '\0';

                    fseek(doc_f, 0, SEEK_END);
                    long b64_size = ftell(doc_f) - (long)(strlen(media_type) + 1);
                    fseek(doc_f, (long)(strlen(media_type) + 1), SEEK_SET);

                    if (!local_loop_stopped && b64_size > 0 && b64_size < 50 * 1024 * 1024) {
                        char *b64_data = safe_malloc((size_t)b64_size + 1);
                        size_t nr = fread(b64_data, 1, (size_t)b64_size, doc_f);
                        b64_data[nr] = '\0';

                        conv_add_user_document(&conv, media_type, b64_data, NULL,
                                               "Analyze this document.");
                        needs_followup_turn = true;
                        free(b64_data);
                    }
                }
                fclose(doc_f);
                unlink(doc_tmp);
            }

            /* Phase 4: Output token auto-escalation (Claude Code methodology).
               If model hit max_tokens, escalate to 64k and retry. Up to 3 recovery
               attempts with continuation messages after escalation. */
            if (!local_loop_stopped && sr.ok && sr.parsed.stop_reason &&
                strcmp(sr.parsed.stop_reason, "max_tokens") == 0 && !needs_followup_turn) {
                if (session.max_output_override == 0) {
                    /* First hit: escalate to 64k */
                    session.max_output_override = 64000;
                    session.max_output_recovery_count = 0;
                    fprintf(stderr, "  %s\xe2\x86\x91 max_tokens hit — escalating to 64k%s\n",
                            TUI_DIM, TUI_RESET);
                    /* Keep the truncated output, add continuation request */
                    conv_add_user_text(
                        &conv,
                        "[Your previous response was truncated at the output limit. "
                        "The limit has been raised. Please continue from where you left off.]");
                    needs_followup_turn = true;
                } else if (session.max_output_recovery_count < 3) {
                    session.max_output_recovery_count++;
                    fprintf(stderr, "  %s\xe2\x86\x91 output truncated again (recovery %d/3)%s\n",
                            TUI_DIM, session.max_output_recovery_count, TUI_RESET);
                    conv_add_user_text(
                        &conv,
                        "[Output was truncated again. Please continue from where you stopped.]");
                    needs_followup_turn = true;
                }
                /* After 3 recoveries: accept truncation and move on */
            }

            bool pause_turn =
                (sr.parsed.stop_reason && strcmp(sr.parsed.stop_reason, "pause_turn") == 0);
            if (pause_turn && !needs_followup_turn) {
                pause_turn_streak++;
            } else {
                pause_turn_streak = 0;
            }

            bool done = local_loop_stopped || (!needs_followup_turn && !pause_turn);
            if (done && structured_repair_prompt[0] && !g_agent_exit_requested &&
                !local_loop_stopped) {
                structured_repair_attempts++;
                conv_add_user_text(&conv, structured_repair_prompt);
                needs_followup_turn = true;
                done = false;
                pause_turn_streak = 0;
                fprintf(stderr, "  %sstructured: repair turn %d/%d%s\n", TUI_DIM,
                        structured_repair_attempts, session.structured_output_max_repairs,
                        TUI_RESET);
                baseline_log("agent", "structured_output_repair", session.structured_output_error,
                             NULL);
            } else if (done && !structured_output_invalid) {
                structured_repair_attempts = 0;
            }
            if (done && goal_is_active(&session) && !g_agent_exit_requested &&
                !local_loop_stopped) {
                bool controller_progress =
                    session.goal_queue.revision != goal_queue_revision_at_request ||
                    session.goal_revision != goal_revision_at_request;
                if (goal_continue(&session, controller_progress)) {
                    char goal_continue_prompt[GOAL_PROMPT_SIZE];
                    goal_make_autorun_prompt(&session, goal_continue_prompt,
                                             sizeof(goal_continue_prompt));
                    if (goal_continue_prompt[0]) {
                        conv_add_user_text(&conv, goal_continue_prompt);
                        needs_followup_turn = true;
                        done = false;
                        pause_turn_streak = 0;
                        fprintf(stderr,
                                "  %sgoal: controller selected the next queued task%s\n",
                                TUI_DIM, TUI_RESET);
                        baseline_log("agent", "goal_queue_continue", session.goal_objective,
                                     NULL);
                    }
                } else {
                    tui_warning(session.goal_reason[0] ? session.goal_reason
                                                       : "goal controller paused");
                }
            }
            if (pause_turn_streak >= 3) {
                tui_warning("provider returned pause_turn repeatedly; ending turn");
                done = true;
            }
            if (cache_churn_tripwire && !done && !g_agent_exit_requested) {
                needs_followup_turn = false;
                pause_turn_streak = 0;
                done = true;
            }
            /* Agent invoked self_exit tool — finish this turn then terminate */
            if (g_agent_exit_requested) {
                if (goal_is_active(&session))
                    baseline_log("agent", "self_exit_without_goal_completion",
                                 session.goal_objective, NULL);
                done = true;
            }

            /* Diminishing-returns stop (autonomous long-run safety): if the loop
             * wants to keep going but the model's output has flatlined for two
             * consecutive turns after warm-up, it is almost certainly stalled
             * rather than progressing. Stop burning budget. Conservative: only
             * engages in unattended (non-TTY) runs and only when there are no
             * tool results pending (a tool turn is genuine progress). Override
             * with DSCO_STALL_STOP=0. */
            {
                static int stall_streak = 0;
                static bool stall_cfg_read = false;
                static bool stall_enabled = true;
                if (!stall_cfg_read) {
                    const char *e = getenv("DSCO_STALL_STOP");
                    stall_enabled = !(e && e[0] == '0');
                    stall_cfg_read = true;
                }
                const int STALL_TOK_THR = 500; /* tokens/turn below = no progress */
                bool unattended = !(isatty(STDIN_FILENO) &&
                                    (isatty(STDERR_FILENO) ||
                                     pixel_tui_session_active()));
                if (stall_enabled && unattended && !done && !needs_followup_turn &&
                    !g_agent_exit_requested && !g_interrupted && turns >= 3) {
                    if (sr.usage.output_tokens > 0 && sr.usage.output_tokens < STALL_TOK_THR)
                        stall_streak++;
                    else
                        stall_streak = 0;
                    if (stall_streak >= 2) {
                        fprintf(stderr,
                                "  %s⚠ stopping: output flatlined %d turns "
                                "(<%d tok/turn) — diminishing returns%s\n",
                                TUI_BYELLOW, stall_streak, STALL_TOK_THR, TUI_RESET);
                        baseline_log("agent", "diminishing_returns_stop", NULL, NULL);
                        done = true;
                        stall_streak = 0;
                    }
                } else if (needs_followup_turn || done) {
                    stall_streak = 0; /* genuine work or natural end resets the counter */
                }
            }

            if (!g_agent_exit_requested && !g_interrupted && !local_loop_stopped) {
                loop_control_decision_t loop_decision;
                tools_loop_control_decide(turns, done, needs_followup_turn, &loop_decision);
                if (loop_decision.force_continue && loop_decision.prompt[0]) {
                    conv_add_user_text(&conv, loop_decision.prompt);
                    done = false;
                    pause_turn_streak = 0;
                    fprintf(stderr, "  %sloop construct: %s%s\n", TUI_DIM,
                            loop_decision.reason[0] ? loop_decision.reason : "continuing",
                            TUI_RESET);
                    baseline_log("agent", "loop_construct_continue", loop_decision.reason, NULL);
                }
                if (loop_decision.force_done) {
                    done = true;
                    baseline_log("agent", "loop_construct_done", loop_decision.reason, NULL);
                }
            }

            /* Phase 6: Classify turn transition for telemetry */
            turn_transition_t transition;
            if (g_agent_exit_requested)
                transition = TURN_STOP_EXIT_REQUESTED;
            else if (g_interrupted)
                transition = TURN_STOP_INTERRUPTED;
            else if (done)
                transition = TURN_STOP_DONE;
            else if (session.max_output_override > 0 && sr.parsed.stop_reason &&
                     strcmp(sr.parsed.stop_reason, "max_tokens") == 0)
                transition = (session.max_output_recovery_count == 0)
                                 ? TURN_CONTINUE_MAX_OUTPUT_ESCALATE
                                 : TURN_CONTINUE_MAX_OUTPUT_RECOVER;
            else
                transition = TURN_CONTINUE_TOOL_RESULTS;

            baseline_log("agent", "turn_transition", turn_transition_name(transition), NULL);

            /* F34: Notification bell when multi-turn response completes */
            if (done && turns > 1) {
                tui_notify("dsco", "response complete");
            }

            jbuf_t usage_metadata;
            jbuf_init(&usage_metadata, 192);
            jbuf_append(&usage_metadata, "{\"provider\":");
            jbuf_append_json_str(&usage_metadata,
                                 g_provider && g_provider->name ? g_provider->name : "unknown");
            jbuf_append(&usage_metadata, ",\"model\":");
            jbuf_append_json_str(&usage_metadata, session.model);
            jbuf_append(&usage_metadata, ",\"auth_mode\":");
            jbuf_append_json_str(
                &usage_metadata,
                provider_auth_mode(g_provider ? g_provider->name : NULL, accounting_key));
            jbuf_append(&usage_metadata, ",\"billing\":");
            jbuf_append_json_str(&usage_metadata,
                                 turn_cost_included ? "subscription-included"
                                                    : "provider-accounted");
            jbuf_append(&usage_metadata, ",\"cost_basis\":");
            jbuf_append_json_str(&usage_metadata, cost_observation.budget_basis);
            jbuf_append(&usage_metadata, "}");
            baseline_log_usage_with_cost(
                "turn", done ? "turn_done" : "turn_continue",
                sr.parsed.stop_reason ? sr.parsed.stop_reason : "", usage_metadata.data,
                sr.usage.input_tokens, sr.usage.output_tokens,
                sr.usage.cache_read_input_tokens, sr.usage.cache_creation_input_tokens,
                accounted_turn_cost);
            jbuf_free(&usage_metadata);

            /* Apply operator follow-ups at the next model boundary, not after
             * the entire autonomous response returns to the outer prompt loop.
             * This preserves completed tool results while making steering take
             * effect before another provider call. */
            {
                char queued_followup[MAX_INPUT_LINE];
                int queued_count = 0;
                while (queued_count < FOLLOWUP_QUEUE_CAP &&
                       native_window_next_intent(queued_followup, sizeof(queued_followup))) {
                    begin_interactive_user_turn(&session);
                    conv_add_user_text(&conv, queued_followup);
                    done = false;
                    needs_followup_turn = true;
                    queued_count++;
                }
                while (queued_count < FOLLOWUP_QUEUE_CAP &&
                       followup_queue_pop(&followup_queue, queued_followup,
                                          sizeof(queued_followup))) {
                    begin_interactive_user_turn(&session);
                    conv_add_user_text(&conv, queued_followup);
                    done = false;
                    needs_followup_turn = true;
                    queued_count++;
                }
                if (queued_count > 0) {
                    baseline_log("agent", "followup_injected", queued_followup, NULL);
                    fprintf(stderr, "  %s↪ applied %d queued follow-up%s\n", TUI_DIM,
                            queued_count, queued_count == 1 ? "" : "s");
                }
            }

            /* IPC receive acknowledges messages in the durable mailbox. Apply
             * every received message here, even during an unfinished response,
             * so acknowledgment never silently discards pending steering. */
            ipc_heartbeat();
            int ipc_flags = ipc_poll();
            if (ipc_flags & 1) {
                ipc_message_t msgs[8];
                int msg_count = ipc_recv(msgs, 8);
                if (msg_count > 0) {
                    jbuf_t mb;
                    jbuf_init(&mb, 2048);
                    jbuf_append(&mb, "[IPC] Incoming messages from other agents:\n");
                    for (int mi = 0; mi < msg_count; mi++) {
                        char hdr[256];
                        snprintf(hdr, sizeof(hdr), "  From %s (topic: %s): ", msgs[mi].from_agent,
                                 msgs[mi].topic);
                        jbuf_append(&mb, hdr);
                        jbuf_append(&mb, msgs[mi].body ? msgs[mi].body : "");
                        jbuf_append(&mb, "\n");
                        free(msgs[mi].body);
                    }
                    if (mb.data) {
                        conv_add_user_text(&conv, mb.data);
                        done = false;
                        needs_followup_turn = true;
                        baseline_log("agent", "ipc_messages_applied", NULL, NULL);
                        fprintf(stderr, "  %s↪ applied %d IPC message%s at model boundary\n",
                                TUI_DIM, msg_count, msg_count == 1 ? "" : "s");
                    }
                    jbuf_free(&mb);
                }
            }

            /* §9: End-of-turn memory maintenance */
            if (g_agent_memory_inited) {
                flush_embed_batch();          /* flush any pending embeddings */
                memory_tick(&g_agent_memory); /* decay + consolidate */
            }

            /* A response boundary is not a verification verdict. Do not release
             * leases on tool continuations, pauses, repair or safety stops. */
            bool voice_handoff = atomic_load(&g_voice_realtime_activation) != 0;
            closeout_normal_terminal = !voice_handoff && done && sr.ok && tool_count_this_turn == 0 &&
                !pause_turn && !local_loop_stopped && !structured_output_invalid &&
                !cache_churn_tripwire && !g_interrupted && !g_agent_exit_requested &&
                !goal_is_active(&session);
            json_free_response(&sr.parsed);
            arena_reset(&turn_arena);
            if (done && claude_compat_active())
                claude_compat_fire_stop();
            if (voice_handoff) {
                if (done) prompt_done = true;
                baseline_log("agent", "voice_handoff", "completed response/tool boundary", NULL);
                break;
            }
            if (done) {
                prompt_done = true;
                break;
            }
        }

        /* §9: Persist semantic memories at end of agent response */
        if (g_agent_memory_inited) {
            memory_persist_semantic(&g_agent_memory);
        }

        /* End prompt-level trace span */
        bool ceiling_stop = hard_ceiling > 0 && !prompt_done && !g_interrupted &&
                            !budget_checkpoint_paused && turns >= hard_ceiling;
        trace_span_end(prompt_span, prompt_critical_stop || ceiling_stop ? "error" :
                       g_interrupted ? "interrupted" : "ok", NULL);
        chronicle_span_end(chron_prompt_span, prompt_critical_stop || ceiling_stop ? "error" :
                           g_interrupted ? "interrupted" : "ok", NULL);
        if (followup_active)
            followup_reader_stop(&followup_reader, true);
        else
            esc_poller_stop();
        arena_free(&turn_arena);
        terminal_input_echo_restore();

        if (g_interrupted && g_escape_state == ESC_PAUSED) {
            double elapsed = now_ms() - g_turn_start_time;
            autonomy_visible("paused", -1);
            {
                jbuf_t av;
                jbuf_init(&av, 128);
                jbuf_appendf(&av, "{\"phase\":\"paused\",\"step\":%d}", turns);
                agent_event_emit_simple("autonomy.state", "paused", av.data,
                                        AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
                jbuf_free(&av);
            }
            /* Pass the ∞ sentinel: the agentic loop has no fixed turn cap, so
             * the menu renders "turn N/∞" rather than a misleading fraction. */
            pause_decision_t pause_decision = show_pause_menu(turns, 999999, elapsed);
            if (pause_decision == PAUSE_RESUME) {
                g_interrupted = 0;
                g_escape_state = ESC_RUNNING;
                mcp_cancel_reset();
                /* Re-enter raw mode and restart the turns loop from where we paused */
                terminal_input_echo_suspend();
                /* Resumed work keeps the same live composer/voice steering
                 * path, rather than falling back to an ESC-only stdin owner. */
                followup_active = followup_reader_start(&followup_reader, &status_bar,
                                                        &followup_queue);
                if (!followup_active) esc_poller_start();
                goto resume_turn_loop;
            }
            if (pause_decision == PAUSE_PROMPT) {
                g_interrupted = 0;
                g_escape_state = ESC_RUNNING;
                mcp_cancel_reset();
                followup_active = false;
                /* A pause-time direction supersedes any incomplete answer from
                 * the interrupted turn.  Queue it through the same bounded
                 * same-conversation path used by typed live steering. */
                free(pending_voice_answer);
                pending_voice_answer = NULL;
                if (g_pause_voice_prompt[0]) {
                    if (!followup_queue_push(&followup_queue, g_pause_voice_prompt))
                        tui_warning("voice direction not queued: follow-up queue full");
                    g_pause_voice_prompt[0] = '\0';
                }
                prompt_done = true;
            } else {
                /* User chose to cancel — fall through to normal post-loop handling */
                g_escape_state = ESC_RUNNING;
            }
        }

        /* Speak only the terminal public answer after every queued typed or
         * spoken follow-up has drained. Intermediate tool narration, private
         * reasoning, and the stale response immediately before new steering
         * never enter native TTS. */
        if (prompt_done && !g_interrupted && !prompt_critical_stop &&
            native_voice_active() && pending_voice_answer && pending_voice_answer[0])
            native_voice_speak(pending_voice_answer);
        free(pending_voice_answer);
        pending_voice_answer = NULL;

        {
            int active_workers = 0;
            {
                SWARM_PROGRESS_GUARD;
                swarm_t *sw = tools_swarm_instance();
                if (sw) active_workers = swarm_active_count(sw);
            }
            char closeout_report[1024];
            bool closed = task_closeout_finish(&closeout,
                session_trust_tier_to_string(session.trust_tier),
                closeout_normal_terminal && prompt_done && !g_interrupted &&
                    !budget_checkpoint_paused, active_workers,
                closeout_report, sizeof(closeout_report));
            if (!closed) baseline_log("agent", "task_closeout_error", NULL, NULL);
        }

        {
            bool ceiling_error = ceiling_stop;
            bool autonomy_error = g_interrupted || ceiling_error || prompt_critical_stop;
            const char *terminal_phase = budget_checkpoint_paused ? "paused" :
                                         (autonomy_error ? "error" : "idle");
            const char *terminal_status = budget_checkpoint_paused ? "paused" :
                                          (autonomy_error ? "error" : "idle");
            if (budget_checkpoint_paused)
                autonomy_visible("paused", -1);
            else
                autonomy_hidden();
            jbuf_t av;
            jbuf_init(&av, 192);
            jbuf_appendf(&av,
                         "{\"phase\":\"%s\",\"steps\":%d,\"interrupted\":%s,"
                         "\"budget_checkpoint\":%s,\"hard_ceiling\":%s}",
                         terminal_phase, turns, g_interrupted ? "true" : "false",
                         budget_checkpoint_paused ? "true" : "false",
                         ceiling_error ? "true" : "false");
            agent_event_emit_simple("autonomy.state", terminal_status, av.data,
                                    AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
            jbuf_free(&av);
        }

        if (g_interrupted) {
            fprintf(stderr, "\n");
            tui_warning("interrupted (press Ctrl+C again to force quit)");
        }
        /* Only the runaway backstop produces a "stopped short" warning now —
         * the loop otherwise ends because the model finished (prompt_done),
         * the user interrupted, or cost/context tripped (each with its own
         * message). Hitting the hard ceiling means a likely no-progress spin. */
        if (hard_ceiling > 0 && !prompt_done && !g_interrupted &&
            !budget_checkpoint_paused && turns >= hard_ceiling) {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "hard turn ceiling reached (%d) — %s; raise via DSCO_HARD_TURN_CEILING",
                     hard_ceiling,
                     goal_is_active(&session)
                         ? "active goal remains pending and will autorun next prompt"
                         : "stopping to prevent a runaway loop");
            tui_warning(msg);
            agent_critical_stamp(msg,
                "Work remains unverified; no further model turns will run for this prompt.",
                "Inspect progress and pending effects before increasing the ceiling or resuming.");
            if (goal_is_active(&session))
                goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
        }
        if (turns > 1) {
            double multi_turn_cost = session_cost(&session) - prompt_accounted_start;
            int cache_side = total_input + total_cache_read + total_cache_write;
            double hit_ratio = cache_side > 0 ? (double)total_cache_read / (double)cache_side : 0.0;
            const char *cache_summary_status =
                total_cache_read > 0 || total_cache_write > 0
                    ? "observed"
                    : (model_cache_expectation(session.model) == CACHE_EXPECT_AUTOMATIC_PROVIDER
                           ? "telemetry-pending"
                           : (model_cache_expectation(session.model) ==
                                      CACHE_EXPECT_EXPLICIT_BREAKPOINTS
                                  ? "cold"
                                  : "n/a"));
            fprintf(stderr,
                    "%s  [%d model rounds | in:%d out:%d cache-read:%d cache-write:%d hit:%.0f%% "
                    "cache:%s | prompt accounted value $%.4f | prompt unpriced:%d]%s\n",
                    TUI_DIM, turns, total_input, total_output, total_cache_read,
                    total_cache_write, hit_ratio * 100.0, cache_summary_status,
                    multi_turn_cost, session.unpriced_response_count - prompt_unpriced_start, TUI_RESET);
        }
        int prompt_attempts = session.turn_count - prompt_attempts_start;
        if (prompt_attempts > 1 || session.unpriced_response_count > prompt_unpriced_start) {
            char reported_label[48];
            if (session.provider_cost_samples > prompt_reported_samples_start)
                snprintf(reported_label, sizeof(reported_label), "$%.6f",
                         session.total_provider_reported_cost_usd - prompt_reported_start);
            else snprintf(reported_label, sizeof(reported_label), "unknown");
            fprintf(stderr,
                    "  Prompt accounting: %d attempts (including retries), known value=$%.6f, "
                    "provider-reported=%s, unpriced=%d. /cost shows independent session bases.\n",
                    prompt_attempts, session_cost(&session) - prompt_accounted_start,
                    reported_label,
                    session.unpriced_response_count - prompt_unpriced_start);
        }
        if (goal_is_active(&session) && prompt_done && !g_agent_exit_requested && !g_interrupted) {
            goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
            fprintf(stderr, "  %sgoal still active: queued next autonomous step%s\n", TUI_DIM,
                    TUI_RESET);
        }
        /* Use stderr for the blank line separator — stdout writes can
           desync with the scroll region and push the cursor into the
           bottom panel, causing input to appear in the middle. */
        fprintf(stderr, "\n");
        fflush(stderr);

        /* Agent self-exit stops only the current autonomous goal loop by default.
         * It must not kill the interactive REPL after ordinary conversation. */
        if (g_agent_exit_requested) {
            bool resume_active_goal = goal_is_active(&session);
            if (env_truthy(getenv("DSCO_SELF_EXIT_QUITS"))) {
                user_exit_requested = true;
                break;
            }
            g_agent_exit_requested = 0;
            tools_set_self_exit_allowed(false);
            if (resume_active_goal)
                goal_autorun_pending = !env_truthy(getenv("DSCO_GOAL_NO_AUTORUN"));
        }
        session.direct_answer_mode = false;

        /* The per-response checkpoint precedes assistant insertion. Persist
         * final answers and failed-attempt markers before accepting new input,
         * not only every fifth response or at a clean /quit. */
        if (conv.count > 0) {
            autosave(&conv, &session);
        }
    }

    /* Disable bracketed paste mode */
    terminal_input_echo_restore();
    fprintf(stderr, "\033[?2004l");
    fflush(stderr);

    g_autonomy_sb = NULL;
    g_autonomy_detail = NULL;
    g_winch_sb = NULL;
    native_voice_interrupt();
    native_voice_stop();
    pixel_tui_session_set_voice(stderr, NULL);
    tui_status_bar_disable(&status_bar);
    if (pixel_session)
        pixel_tui_session_end(stderr);

    g_autosave_conv = NULL;
    g_autosave_session = NULL;
    autosave(&conv, &session);
    followup_queue_destroy(&followup_queue);
    tui_composer_clear_retained_draft();
    conv_free(&conv);
#ifdef HAVE_READLINE
    {
        const char *home = getenv("HOME");
        if (home) {
            char hist_path[560];
            snprintf(hist_path, sizeof(hist_path), "%s/.dsco/history", home);
            write_history(hist_path);
        }
    }
#endif
    /* Cancellation first: joining an MCP discovery thread that is sitting in
     * a 30-second RPC timeout made an immediate /quit look like a startup hang. */
    mcp_cancel();
    mcp_bg_init_join();
    mcp_shutdown(&g_mcp);
    /* g_provider points into the pool; the pool owns and frees every instance. */
    g_provider = NULL;
    provider_pool_shutdown();
    free(aliases);
    tools_cooc_persist();
    tools_cooc_free();
    tools_registry_map_free();
    tool_cache_free(&tool_cache);
    dsco_locks_destroy(&g_locks);
    post_compact_restore_free(&file_restore);

    /* Tear down output serialization & animation clock */
    tui_reset_title();
    if (g_anim_clock) {
        tui_anim_clock_destroy(g_anim_clock);
        g_anim_clock = NULL;
    }
    /* Flush final output then destroy queue */
    if (g_outq) {
        tui_outq_writef(g_outq, "%s  goodbye%s\n", TUI_DIM, TUI_RESET);
        tui_outq_flush_sync(g_outq);
        tui_outq_destroy(g_outq);
        g_outq = NULL;
    } else {
        fprintf(stderr, "%s  goodbye%s\n", TUI_DIM, TUI_RESET);
    }
    return user_exit_requested;
}
