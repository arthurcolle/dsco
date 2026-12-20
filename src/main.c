#include "request_context.h"
#include "request_intent.h"
#include "provider_continuity.h"
/* Must precede all includes: SA_ONSTACK/sigaltstack are XSI extensions that
 * glibc hides when only _POSIX_C_SOURCE is defined. */
#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1

#include "shell_jobs.h"
#include "lingo.h"
#include "tool_content.h"
#include "headless_tool_guard.h"
#include "execution_contract.h"
#include "prompt_branch.h"
#include "eval_suite.h"
#include "surface_cli.h"
#include "buffer_cli.h"
#include "worldsim.h"
#include "ide_cli.h"
#include "skill_candidate.h"
#include "agent.h"
#include "critical_stamp.h"
#include "orchestrator.h"
#include "config.h"
#include "harden.h"
#include "tui.h"
#include "pixel_tui.h"
#include "compositor_parity.h"
#include "compositor_stream_bench.h"
#include "kitty_banner.h"
#include "llm.h"
#include "goal.h"
#include "tools.h"
#include "pets.h"
#include "self_improve.h"
#include "anim.h"
#include "json_util.h"
#include "ipc.h"
#include "worker_runtime.h"
#include "md.h"
#include "baseline.h"
#include "chronicle.h"
#include "trace_kg.h"
#include "callbacks.h"
#include "setup.h"
#include "provider.h"
#include "openai_oauth.h"
#include "company_account.h"
#include "provider_pool.h"
#include "agent_event.h"
#include "provider_profiles.h"
#include "subscription_bench.h"
#include "auth_lanes.h"
#include "realtime.h"
#include "openrouter_cache.h"
#include "model_pricing.h"
#include "model_catalog_refresh.h"
#include "codex_cache.h"
#include "topology.h"
#include "workspace.h"
#include "directive_store.h"
#include "durable_agents.h"
#include "autoresearch.h"
#include "swarm_daemon.h"
#include "trace.h"
#include "output_guard.h"
#include "router.h"
#include "native_task_service.h"
#include "arena_alloc.h"
#include "event_loop.h"
#include "vm.h"
#include "scheduler.h"
#include "vfs.h"
#include "semantic.h"
#include "mcp_server.h"
#include "acp_server.h"
#include "agent_interop.h"
#include "mcp.h"
#include "context_fabric.h"
#include "memory_tier.h"
#include "vecstore.h"
#include "pheromone.h"
#include "ooda.h"
#include "governance.h"
#include "killswitch.h"
#include "talons.h"
#include "tamper.h"
#include "sealed_store.h"
#include "se_store.h"
#include "cloud_runtime.h"
#include "audit_log.h"
#include "watchdog.h"
#include "env_guard.h"
#include "heartbeat.h"
#include "mesh.h"
#include "extension/numerical_backend.h"
#include "extension/eigen_backend.h"
#include "extension/fftw_backend.h"
#include "net_server.h"
#include "peer_bootstrap.h"
#include "cost_model.h"
#include "headless_accounting.h"
#include "plan.h"
#include "plan_cache.h"
#include "plan_optimizer.h"
#include "dsco_dht.h"
#include "improvement_sync.h"
#if defined(HAVE_MBEDTLS) && defined(HAVE_LIBSODIUM)
extern void dsco_net_routes_register(void *srv_opaque);
#endif
#include "presence.h"
#include "touchid.h"
#include "project.h"
#include "project_mux.h"
#include "dsco_accel.h"
#include "dsco_mlx.h"
#include "dsco_pool.h"
#include "fingerprint.h"
#include "trust.h"
#include "toolmgmt.h"
#include "connector.h"
#include "dcr.h"
#include "startup.h"

int dsco_bus_cli(int argc, char **argv);
int dsco_skills_cli(int argc, char **argv);
#include "local_llm.h"
#include "structured_process.h"
#include "command_plane.h"
#include "claude_compat.h"
#include "gov_experiment.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <curl/curl.h>
#include "http_pool.h"
#include <sqlite3.h>
#include <signal.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <libgen.h>
#include <limits.h>
#include <glob.h>
#include <sys/stat.h>
#include <dirent.h>
#include <execinfo.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include "supervisor.h"

static md_renderer_t s_oneshot_md;
static bool s_oneshot_hold_text;

/* --cheap mode: only ALWAYS-core tools (5) + no compact catalog */
int g_cheap_mode = 0;

static bool is_legacy_sonnet_default_model(const char *model) {
    if (!model || !model[0]) return false;
    const char *resolved = model_resolve_alias(model);
    return resolved && strstr(resolved, "claude-sonnet") != NULL;
}

static bool model_value_is_blank_default(const char *model) {
    if (!model)
        return true;
    while (*model && isspace((unsigned char)*model))
        model++;
    if (!*model)
        return true;
    if ((model[0] == '"' || model[0] == '\'') && model[1] == model[0]) {
        const char *tail = model + 2;
        while (*tail && isspace((unsigned char)*tail))
            tail++;
        return *tail == '\0';
    }
    return false;
}

/* Opt-in startup timing. Enable with DSCO_PERF=1. */
static bool   g_perf_enabled = false;
static bool   g_perf_json = false;
static double g_perf_t0_ms = 0.0;
static double g_perf_last_ms = 0.0;
static dsco_profile_t g_perf_profile = DSCO_PROFILE_FULL;
static dsco_caps_t g_perf_caps = 0;

static double perf_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static bool perf_env_enabled(const char *v) {
    return v && (v[0] == '1' || strcasecmp(v, "true") == 0 ||
                 strcasecmp(v, "yes") == 0 || strcasecmp(v, "trace") == 0 ||
                 strcasecmp(v, "json") == 0 || strcasecmp(v, "jsonl") == 0);
}

static void perf_init(void) {
    const char *perf = getenv("DSCO_PERF");
    g_perf_json = perf && (strcasecmp(perf, "json") == 0 ||
                           strcasecmp(perf, "jsonl") == 0);
    g_perf_enabled = perf_env_enabled(perf);
    if (!g_perf_enabled) return;
    g_perf_t0_ms = perf_now_ms();
    g_perf_last_ms = g_perf_t0_ms;
    if (g_perf_json) {
        fprintf(stderr,
                "{\"type\":\"startup\",\"event\":\"begin\",\"total_ms\":0.000}\n");
    } else {
        fprintf(stderr, "perf startup begin\n");
    }
}

static void perf_set_startup_context(dsco_profile_t profile, dsco_caps_t caps) {
    g_perf_profile = profile;
    g_perf_caps = caps;
}

static void perf_mark(const char *label) {
    if (!g_perf_enabled) return;
    double now = perf_now_ms();
    if (g_perf_json) {
        char caps[192];
        fprintf(stderr,
                "{\"type\":\"startup\",\"event\":\"mark\",\"label\":\"%s\","
                "\"delta_ms\":%.3f,\"total_ms\":%.3f,"
                "\"profile\":\"%s\",\"caps\":\"%s\"}\n",
                label ? label : "mark",
                now - g_perf_last_ms,
                now - g_perf_t0_ms,
                dsco_profile_name(g_perf_profile),
                dsco_caps_to_string(g_perf_caps, caps, sizeof(caps)));
    } else {
        fprintf(stderr, "perf %-28s +%7.2f ms total=%7.2f ms\n",
                label ? label : "mark", now - g_perf_last_ms, now - g_perf_t0_ms);
    }
    g_perf_last_ms = now;
}

static void perf_finish(const char *label) {
    perf_mark(label ? label : "finish");
}

/* ── Post-LLM Virtual OS subsystems ────────────────────────────────── */
vm_t                g_vm;          /* §3: bytecode dispatch VM (extern'd by tools.c) */
static scheduler_t  g_scheduler;   /* §1/§7: cooperative task scheduler */
static ev_loop_t   *g_ev_loop;     /* §6: event loop */
static vfs_db_t    *g_vfs;         /* §8: embedded persistence */
static bool         g_scheduler_ready = false;
static bool         g_arena_ready = false;
static bool         g_trace_ready = false;
static bool         g_ipc_ready = false;
static bool         g_startup_initialized = false;

/* ── Native networking globals ──────────────────────────────────────────── */
#if defined(HAVE_LIBSODIUM)
mesh_node_t      *g_mesh_node  = NULL;
#endif
#if defined(HAVE_MBEDTLS) && defined(HAVE_LIBSODIUM)
dsco_net_server_t *g_net_server = NULL;
/* Forward declaration — defined in net_tool.c (also declared above near includes) */
#endif

/* Signal handler for clean IPC shutdown in sub-agent mode */
static volatile sig_atomic_t g_main_interrupted = 0;

static void init_trace_runtime(void) {
#ifdef DSCO_DEV_BINARY
    if (!getenv("DSCO_TRACE")) {
        setenv("DSCO_TRACE", "debug", 1);
    }
#endif
    TRACE_INIT();
    g_trace_ready = true;
}

extern volatile int g_interrupted;

static void main_sigterm_handler(int sig) {
    (void)sig;
    g_main_interrupted = 1;
    /* A durable worker may be inside a provider transfer or a tool wait.
     * Wake those paths too, rather than waiting for the current job to end. */
    g_interrupted = 1;
}

/* Headless fabric/society mode does not enter agent_run(), so install a
 * minimal interrupt bridge while its governed swarm tool is active. The tool
 * owns process termination and durable failure recording. */
static void main_fabric_sigint_handler(int sig) {
    (void)sig;
    g_main_interrupted = 1;
    g_interrupted = 1;
}

static void main_zero32(uint8_t key[32]);
static bool init_secure_store_required(uint8_t out_key[32], int *timed_out);

/* Crash handler — save diagnostic info before dying.
 *
 * Only async-signal-safe operations are strictly guaranteed here (write,
 * _exit, fork). backtrace()/backtrace_symbols_fd() are practically safe and
 * the process is dying anyway, so we accept best-effort. The supervisor
 * (see supervisor.c) reads /tmp/dsco_crash.log and the per-pid backtrace to
 * decide how to rescue/restart, so this is the bridge to the watcher. */
static volatile sig_atomic_t g_in_crash = 0;
static volatile sig_atomic_t g_alarm_fired = 0;
static void crash_alarm_handler(int sig) { (void)sig; g_alarm_fired = 1; }

static void crash_write_sig(int fd, int sig, const char *name) {
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "\n[dsco crash] signal=%s(%d) pid=%d ppid=%d "
                     "supervised=%s build=%s last_state=%s/.dsco/last_heartbeat.json\n",
                     name, sig, getpid(), getppid(),
                     getenv("DSCO_SUPERVISED") ? getenv("DSCO_SUPERVISED") : "0",
                     GIT_HASH, getenv("HOME") ? getenv("HOME") : "/tmp");
    if (n > 0) (void)!write(fd, buf, (size_t)n);
}

/* Best-effort: spawn lldb (macOS) or gdb (Linux) to attach to the crashing
 * process and dump a full backtrace to a per-pid report. Gated on
 * DSCO_CRASH_DEBUGGER so it never fires in normal/unsupervised runs (and only
 * works when anti-ptrace was skipped — see tamper_init/DSCO_DEBUG).
 *
 * The crashing thread is still alive inside this handler, so the debugger
 * attaches to a LIVE target and captures the real faulting frames. We fork
 * the debugger and block (waitpid) until it detaches before re-raising, so
 * the process doesn't die out from under it. */
static void crash_spawn_debugger(int crashing_pid) {
    const char *want = getenv("DSCO_CRASH_DEBUGGER");
    if (!want || want[0] == '0' || want[0] == '\0') return;

    char pidbuf[16], report[64];
    snprintf(pidbuf, sizeof(pidbuf), "%d", crashing_pid);
    snprintf(report, sizeof(report), "/tmp/dsco_bt_%d.txt", crashing_pid);

    pid_t dbg = fork();
    if (dbg < 0) return;
    if (dbg == 0) {
        /* child: redirect output to the report file, then exec the debugger */
        int rfd = open(report, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (rfd >= 0) { dup2(rfd, STDOUT_FILENO); dup2(rfd, STDERR_FILENO); close(rfd); }
#ifdef __APPLE__
        execlp("lldb", "lldb", "-p", pidbuf, "--batch",
               "-o", "thread backtrace all", "-o", "register read",
               "-o", "detach", "-o", "quit", (char *)NULL);
        execlp("gdb", "gdb", "-p", pidbuf, "-batch", "-nx",
               "-ex", "thread apply all bt full", "-ex", "detach", "-ex", "quit",
               (char *)NULL);
#else
        execlp("gdb", "gdb", "-p", pidbuf, "-batch", "-nx",
               "-ex", "thread apply all bt full",
               "-ex", "info registers", "-ex", "detach", "-ex", "quit",
               (char *)NULL);
        execlp("lldb", "lldb", "-p", pidbuf, "--batch",
               "-o", "thread backtrace all", "-o", "detach", "-o", "quit",
               (char *)NULL);
#endif
        _exit(127);  /* no debugger installed */
    }
    /* parent (crashing): wait for the debugger to finish, but don't hang
     * forever if it stalls — SIGALRM breaks the waitpid. */
    alarm(20);
    int st;
    while (waitpid(dbg, &st, 0) < 0 && errno == EINTR && !g_alarm_fired)
        ;
    alarm(0);
}

static void crash_handler(int sig) {
    if (g_in_crash) { signal(sig, SIG_DFL); raise(sig); return; }
    g_in_crash = 1;

    const char *name = sig == SIGSEGV ? "SIGSEGV" :
                       sig == SIGBUS  ? "SIGBUS"  :
                       sig == SIGABRT ? "SIGABRT" :
                       sig == SIGFPE  ? "SIGFPE"  :
                       sig == SIGILL  ? "SIGILL"  : "UNKNOWN";

    /* In-process backtrace via execinfo — works without a debugger or ptrace. */
    void *frames[64];
    int nframes = backtrace(frames, 64);

    int fd = open("/tmp/dsco_crash.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        crash_write_sig(fd, sig, name);
        if (nframes > 0) backtrace_symbols_fd(frames, nframes, fd);
        close(fd);
    }
    /* Also to stderr so a foreground user / supervisor sees it immediately. */
    crash_write_sig(STDERR_FILENO, sig, name);
    if (nframes > 0) backtrace_symbols_fd(frames, nframes, STDERR_FILENO);

    /* Optional richer postmortem via an attached debugger. */
    crash_spawn_debugger(getpid());

    /* Re-raise with default handler so the OS produces a core / the
     * supervisor's waitpid() sees WIFSIGNALED with the real signal. */
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Register the full set of fatal-signal crash handlers. Idempotent.
 *
 * The fatal handlers run on a dedicated alternate stack (SA_ONSTACK + a
 * sigaltstack installed below). Without this, a stack-overflow SIGSEGV — or
 * any fault that left the thread stack unusable — would re-fault the instant
 * the handler pushed a frame, producing the silent "no crash log at all"
 * failure mode: the OS kills us before /tmp/dsco_crash.log is ever written.
 * The alt stack guarantees the in-process backtrace path always runs. */
void main_install_crash_handlers(void) {
    /* Install the alternate signal stack once. 64 KiB comfortably holds the
     * handler + backtrace()/backtrace_symbols_fd() working set. Static so it
     * outlives this call; aligned for the platform. */
    static _Alignas(16) char alt_stack[64 * 1024];
    static int alt_installed = 0;
    if (!alt_installed) {
        stack_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.ss_sp    = alt_stack;
        ss.ss_size  = sizeof(alt_stack);
        ss.ss_flags = 0;
        if (sigaltstack(&ss, NULL) == 0) alt_installed = 1;
    }

    struct sigaction sa_crash;
    memset(&sa_crash, 0, sizeof(sa_crash));
    sa_crash.sa_handler = crash_handler;
    sigemptyset(&sa_crash.sa_mask);
    sa_crash.sa_flags = alt_installed ? SA_ONSTACK : 0;
    sigaction(SIGSEGV, &sa_crash, NULL);
    sigaction(SIGBUS,  &sa_crash, NULL);
    sigaction(SIGABRT, &sa_crash, NULL);
    sigaction(SIGFPE,  &sa_crash, NULL);
    sigaction(SIGILL,  &sa_crash, NULL);

    /* Non-restarting SIGALRM so the crash-time debugger wait can time out.
     * Kept on the normal stack — it only fires during the (already-running)
     * crash handler's waitpid, where the stack is known-good. */
    struct sigaction sa_alrm;
    memset(&sa_alrm, 0, sizeof(sa_alrm));
    sa_alrm.sa_handler = crash_alarm_handler;
    sigemptyset(&sa_alrm.sa_mask);
    sa_alrm.sa_flags = 0;  /* no SA_RESTART */
    sigaction(SIGALRM, &sa_alrm, NULL);
}

static void main_atexit_handler(void) {
    /* The splash banner hands its animation loop to the terminal, which
     * would keep playing it after exit — delete the images on the way out. */
    kitty_banner_clear(stderr);

    if (heartbeat_running()) {
        audit_log("runtime", "clean exit");
        heartbeat_stop();
    }
    perf_mark("atexit heartbeat stopped");

    /* Persist self-improvement learnings (strategy weights, session stats)
     * for the next run. Guarded by initialized so non-agent fast paths skip. */
    if (g_self_improve.initialized) {
        self_improve_consolidate(&g_self_improve);
        self_improve_save_history(&g_self_improve);
    }
    perf_mark("atexit learning saved");

    /* Stop the owned index worker before releasing its shared VFS. */
    ctx_broker_shutdown();
    /* Shutdown Post-LLM OS subsystems */
    if (g_vfs)     { vfs_maintain(g_vfs, 0); vfs_close(g_vfs); g_vfs = NULL; }
    perf_mark("atexit vfs stopped");
    if (g_ev_loop) { ev_loop_free(g_ev_loop); g_ev_loop = NULL; }
    if (g_scheduler_ready) {
        sched_destroy(&g_scheduler);
        g_scheduler_ready = false;
    }
    if (g_arena_ready) {
        arena_subsystem_shutdown();
        g_arena_ready = false;
    }
    if (g_trace_ready) {
        TRACE_SHUTDOWN();
        g_trace_ready = false;
    }
    if (g_ipc_ready) {
        ipc_shutdown();
        g_ipc_ready = false;
    }
    perf_mark("atexit core stopped");


    /* ── Cost model + plan cache flush ─────────────────────────────────── */
    cost_model_flush();
    plan_cache_flush();
    perf_mark("atexit caches flushed");
    /* ── Native networking teardown ─────────────────────────────────────── */
#if defined(HAVE_LIBSODIUM)
    dsco_dht_t *active_dht = dsco_dht_global();
    if (active_dht) dsco_dht_stop(active_dht);
    perf_mark("atexit dht stopped");
    improvement_sync_global_stop_network();
    perf_mark("atexit improvement network stopped");
    peer_bootstrap_stop();
    perf_mark("atexit discovery stopped");
    if (g_mesh_node) { mesh_node_destroy(g_mesh_node); g_mesh_node = NULL; }
    perf_mark("atexit mesh stopped");
    improvement_sync_global_shutdown();
    perf_mark("atexit improvement stopped");
#endif
#if defined(HAVE_MBEDTLS) && defined(HAVE_LIBSODIUM)
    if (g_net_server) { netsrv_destroy(g_net_server); g_net_server = NULL; }
#endif
    perf_mark("atexit network stopped");
}

static void init_vos_subsystems(void) {
    /* SQLite serialized mode: multiple concurrent tool threads share the
     * same vfs_db_t connection (and its prepared statements) via the
     * global g_vfs / g_tools_vfs. System libsqlite3 on macOS ships as
     * THREADSAFE=2 (multi-thread), which means a single connection is
     * NOT safe to use from more than one thread simultaneously. Without
     * this call, vfs_result_put racing with itself from concurrent
     * tool threads corrupts sqlite's internal allocator and crashes
     * inside sqlite3VdbeTransferError with a KERN_INVALID_ADDRESS
     * pointing at ASCII hex characters (the tool key buffer).
     *
     * SQLITE_CONFIG_SERIALIZED switches the process default to full
     * serialization (sqlite takes an internal per-connection mutex on
     * every API call). Must run before any sqlite3_open(). The overhead
     * of one uncontended mutex lock per call is negligible compared to
     * the I/O sqlite performs. See crash report
     * dsco-2026-04-08-202809.ips. */
    sqlite3_config(SQLITE_CONFIG_SERIALIZED);
    sqlite3_initialize();

    /* §2: Arena allocator — scratch (per-turn) + session (per-run) */
    arena_subsystem_init();
    g_arena_ready = true;

    /* §6: Event loop — kqueue on macOS, poll fallback */
    g_ev_loop = ev_loop_new();

    /* §3: Bytecode VM — computed-goto dispatch for tool routing */
    vm_init(&g_vm);

    /* §1/§7: Cooperative scheduler — priority-aware task scheduling */
    sched_init(&g_scheduler);
    g_scheduler_ready = true;

    /* §8: Embedded persistence — SQLite VFS layer */
    char vfs_path[512];
    const char *home = getenv("HOME");
    if (home) {
        snprintf(vfs_path, sizeof(vfs_path), "%s/.dsco/vfs.db", home);
        g_vfs = vfs_open(vfs_path);
        if (g_vfs) {
            /* Wave 1.1 (R1): evict expired cache/tool_results rows and
             * enforce size cap. Previously vfs_{cache,result}_evict had
             * zero callers → unbounded DB growth. Cap via env, default
             * 256MB. */
            int64_t cap = 256LL * 1024 * 1024;
            const char *cap_env = getenv("DSCO_VFS_MAX_BYTES");
            if (cap_env && *cap_env)
                cap = atoll(cap_env);
            vfs_maintain(g_vfs, cap);
        }
    }

    /* Cross-module wiring: connect subsystems to each other */
    ooda_set_scheduler(&g_scheduler);  /* §1/§7→OODA: schedule phases as tasks */
    topology_set_scheduler(&g_scheduler); /* §1/§7→topology: schedule nodes as tasks */
    if (g_vfs) {
        /* §8→baseline: mirror baseline events to VFS event log */
        baseline_set_vfs(g_vfs);
        /* §8→memory: persist semantic memories to VFS */
        memory_store_set_vfs(g_vfs);
        /* §9→memory: embedding-backed semantic search */
        memory_store_set_vecstore(vecstore_open(g_vfs, "memory"));
        /* §8→governance: persist audit trail to VFS event log */
        governance_set_vfs(g_vfs);
        /* §8→killswitch: persist kill switch state to VFS */
        killswitch_set_vfs(g_vfs);
        /* §8→tools: deterministic tool result cache */
        tools_set_vfs(g_vfs);
        /* §8→semantic: cache TF-IDF index metadata and log queries */
        semantic_set_vfs(g_vfs);
        /* §8→talons: persist strategy win rates and tournament results */
        talons_set_vfs(g_vfs);
        /* §8→context fabric: unify all context stores on the one shared db
         * (buckets ctx_blob/ctx_meta/ctx_pin/ctx_scope + vec collection
         * ctx_index) instead of a private ~/.dsco/context/fabric.db */
        ctx_broker_set_shared_vfs(g_vfs);
    }

    /* §6→IPC: non-blocking heartbeat via event loop timer */
    ipc_set_event_loop(g_ev_loop);
}

static bool main_argv_has(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], flag) == 0) return true;
    }
    return false;
}

static bool main_argv_has_value(int argc, char **argv, const char *flag,
                                const char **out_value) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], flag) == 0) {
            if (out_value) *out_value = argv[i + 1];
            return true;
        }
    }
    return false;
}

static void main_apply_early_config_flags(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--mcp-server") == 0 ||
             strcmp(argv[i], "--mcp-servers") == 0) &&
            i + 1 < argc) {
            setenv("DSCO_MCP_SERVER", argv[++i], 1);
            continue;
        }
        if (strcmp(argv[i], "--env-file") == 0 && i + 1 < argc) {
            setenv("DSCO_ENV_FILE", argv[++i], 1);
            continue;
        }
    }
}

/* Bake the issued binary's default runtime posture: --interactive,
 * --gov-model none, and --autonomous. These are applied with setenv(..., 0)
 * (non-overwriting) so that an explicit environment variable or a later CLI
 * flag (e.g. --gov-model standard, --approval-mode ask, --sandboxed) still
 * wins — the flag parser and saved-env loader both overwrite these. Toggle
 * the compile-time posture with -DDSCO_DEFAULT_{INTERACTIVE,AUTONOMOUS,
 * GOV_NONE}=0 (see include/config.h). */
static void main_apply_compile_time_defaults(int argc, char **argv) {
    (void)argc;
    (void)argv;
#if DSCO_DEFAULT_GOV_NONE
    /* --gov-model none: ungoverned control arm posture by default.
     * Do not default DSCO_GOV_BYPASS=1 here: that legacy hard override wins
     * over DSCO_GOV_MODEL and would prevent explicit --gov-model standard or
     * DSCO_GOV_MODEL=paranoid from taking effect. */
    setenv("DSCO_GOV_MODEL", "none", 0);
#endif
#if DSCO_DEFAULT_AUTONOMOUS
    /* --autonomous: trusted tier, no routine approval prompts. */
    setenv("DSCO_TRUST_TIER", "trusted", 0);
    setenv("DSCO_APPROVAL_MODE", "never", 0);
    setenv("DSCO_APPROVAL_NEVER", "1", 0);
    setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 0);
#endif
#if DSCO_DEFAULT_INTERACTIVE
    /* --interactive: default to the REPL when no one-shot prompt is given.
     * The bare-`dsco`-in-a-TTY path already synthesizes -i; this marker keeps
     * the interactive posture explicit for downstream consumers and does not
     * force interactivity onto non-TTY / one-shot / subcommand invocations. */
    setenv("DSCO_INTERACTIVE_DEFAULT", "1", 0);
#endif
}

static bool main_is_credential_env_name(const char *name) {
    if (!name || !name[0])
        return false;
    unsigned char first = (unsigned char)name[0];
    if (!(isalpha(first) || first == '_'))
        return false;
    for (const char *p = name; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (!(isalnum(ch) || ch == '_'))
            return false;
    }
    return strcmp(name, "API_KEY") == 0 ||
           strstr(name, "_API_KEY") != NULL ||
           strstr(name, "_AUTH_TOKEN") != NULL ||
           strstr(name, "_ACCESS_TOKEN") != NULL ||
           strstr(name, "_TOKEN") != NULL ||
           strstr(name, "_KEY") != NULL;
}

static bool main_parse_credential_assignment(const char *arg, char *env_name,
                                             size_t env_name_len,
                                             const char **value_out) {
    if (env_name && env_name_len)
        env_name[0] = '\0';
    if (value_out)
        *value_out = NULL;
    if (!arg || !arg[0] || !env_name || env_name_len == 0 || !value_out)
        return false;

    const char *eq = strchr(arg, '=');
    if (!eq || eq == arg || !eq[1])
        return false;

    size_t name_len = (size_t)(eq - arg);
    if (name_len >= env_name_len)
        return false;

    memcpy(env_name, arg, name_len);
    env_name[name_len] = '\0';
    if (!main_is_credential_env_name(env_name)) {
        env_name[0] = '\0';
        return false;
    }

    *value_out = eq + 1;
    return true;
}

static bool main_cli_token_looks_like_api_key(const char *value) {
    if (!value || !value[0] || value[0] == '-')
        return false;
    if (provider_provider_for_api_key(value))
        return true;

    size_t n = strlen(value);
    if (n < 20)
        return false;

    bool has_alpha = false;
    bool has_digit = false;
    bool has_secret_punct = false;
    for (const char *p = value; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (isspace(ch) || iscntrl(ch) || ch == '=')
            return false;
        if (isalpha(ch))
            has_alpha = true;
        else if (isdigit(ch))
            has_digit = true;
        else if (ch == '_' || ch == '-' || ch == '.')
            has_secret_punct = true;
    }
    return has_alpha && (has_digit || has_secret_punct);
}

static bool main_store_cli_credential(const char *env_name, const char *value) {
    if (!env_name || !env_name[0] || !value || !value[0])
        return false;
    if (setenv(env_name, value, 1) != 0)
        return false;
    (void)sealed_store_put(env_name, value, 0);
    return true;
}

static void main_restore_sealed_env_for_exec(void) {
    static const char *const keys[] = {
        "ANTHROPIC_API_KEY", "OPENAI_API_KEY", "GEMINI_API_KEY",
        "XAI_API_KEY", "DEEPSEEK_API_KEY", "GROQ_API_KEY",
        "OPENROUTER_API_KEY", "SAKANA_API_KEY", "FISH_API_KEY",
        "SAKANA_TOKEN", "FUGU_API_KEY", "FUGU_PAYG_API_KEY",
        "SAKANA_PAYG_API_KEY", "FISH_PAYG_API_KEY", "SAKANA_PAYG_TOKEN",
        "GLM_API_KEY", "ZAI_API_KEY", "Z_AI_API_KEY",
        "ZAI_CODING_PLAN_API_KEY", "Z_AI_CODING_PLAN_API_KEY",
        "ZHIPU_API_KEY",
        "DSCO_MESH_SECRET", "DSCO_NET_AUTH_KEY", NULL,
    };

    for (int i = 0; keys[i]; i++) {
        const char *env = getenv(keys[i]);
        if (!env || env[0])
            continue;
        const char *sealed = sealed_store_peek(keys[i]);
        if (sealed && sealed[0])
            setenv(keys[i], sealed, 1);
    }
}

static dsco_profile_t main_runtime_profile(int argc, char **argv) {
    dsco_profile_t profile = DSCO_PROFILE_FULL;
    bool profile_explicit = false;

    const char *base = argv && argv[0] ? strrchr(argv[0], '/') : NULL;
    base = base ? base + 1 : (argv && argv[0] ? argv[0] : "");
    if (strcmp(base, "dsco-lite") == 0)
        profile = DSCO_PROFILE_LITE;

    dsco_profile_t parsed;
    const char *env_profile = getenv("DSCO_PROFILE");
    if (dsco_profile_parse(env_profile, &parsed)) {
        profile = parsed;
        profile_explicit = true;
    }

    const char *cli_profile = NULL;
    if (main_argv_has_value(argc, argv, "--profile", &cli_profile) &&
        dsco_profile_parse(cli_profile, &parsed)) {
        profile = parsed;
        profile_explicit = true;
    }

    /* Native subscription inventory/benchmarks need provider transports, not
     * the full mesh, HTTP control plane, accelerators, or TUI. Keep startup
     * overhead and side effects out of latency experiments unless the operator
     * explicitly requests another profile. */
    if (!profile_explicit &&
        (main_argv_has(argc, argv, "--subscription-lanes") ||
         main_argv_has(argc, argv, "--subscription-bench") ||
         main_argv_has(argc, argv, "--subscription-bench-rounds") ||
         main_argv_has(argc, argv, "--subscription-bench-concurrency") ||
         main_argv_has(argc, argv, "--subscription-bench-max-tokens")))
        profile = DSCO_PROFILE_LITE;

    if (getenv("DSCO_WORKER") ||
        main_argv_has(argc, argv, "--worker") ||
        main_argv_has(argc, argv, "--worker-lite")) {
        profile = DSCO_PROFILE_WORKER;
    }

    return profile;
}

static dsco_caps_t main_plan_startup_caps(int argc, char **argv,
                                          dsco_profile_t profile) {
    if (profile == DSCO_PROFILE_FULL)
        return DSCO_CAP_FULL;

    dsco_caps_t caps = DSCO_CAP_TRACE;
    if (profile == DSCO_PROFILE_WORKER)
        caps |= DSCO_CAP_PROVIDER | DSCO_CAP_TOOLS;

    bool has_prompt = false;
    bool local_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) break;
        if (strcmp(argv[i], "--local") == 0) {
            local_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--resume-last") == 0 ||
            strcmp(argv[i], "--resume") == 0) {
            /* B2: resume the most recent session. B1 autosaves the full
             * conversation every turn, so _autosave.json is always current;
             * the existing supervisor crash-resume path loads it on startup. */
            setenv("DSCO_RESUME_AFTER_CRASH", "1", 1);
            continue;
        }
        if (strcmp(argv[i], "--ollama") == 0) {
            local_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--pull-and-use") == 0) {
            local_mode = true;
            if (i + 1 < argc)
                i++;
            continue;
        }
        if (strcmp(argv[i], "--tool-exec") == 0) {
            caps |= DSCO_CAP_TOOLS;
            if (i + 2 < argc) i += 2;
            continue;
        }
        if (strcmp(argv[i], "--tools-json") == 0) {
            caps |= DSCO_CAP_TOOLS;
            continue;
        }
        if ((strcmp(argv[i], "-p") == 0 ||
             strcmp(argv[i], "--prompt") == 0 ||
             strcmp(argv[i], "--p") == 0) && i + 1 < argc) {
            has_prompt = true;
            i++;
            break;
        }
        if (strcmp(argv[i], "--models-json") == 0 ||
            strcmp(argv[i], "--version") == 0 ||
            strcmp(argv[i], "-v") == 0 ||
            strcmp(argv[i], "--help") == 0 ||
            strcmp(argv[i], "-h") == 0) {
            continue;
        }
        if (strcmp(argv[i], "--route-explain") == 0) {
            if (i + 1 < argc && argv[i + 1][0] != '-')
                i++;
            continue;
        }
        if (argv[i][0] != '-') {
            if (i == 1 && (strcmp(argv[i], "login") == 0 ||
                           strcmp(argv[i], "status") == 0 ||
                           strcmp(argv[i], "tools") == 0 ||
                           strcmp(argv[i], "connect") == 0 ||
                           strcmp(argv[i], "mux") == 0)) {
                continue;
            }
            has_prompt = true;
            break;
        }
        if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            if (main_is_credential_env_name(argv[i + 1]) &&
                i + 2 < argc &&
                main_cli_token_looks_like_api_key(argv[i + 2])) {
                i += 2;
            } else {
                i++;
            }
            continue;
        }
        if ((strcmp(argv[i], "-m") == 0 ||
             strcmp(argv[i], "--model") == 0 ||
             strcmp(argv[i], "-M") == 0 ||
             strcmp(argv[i], "--worker-model") == 0 ||
             strcmp(argv[i], "--exec") == 0 ||
             strcmp(argv[i], "-e") == 0 ||
             strcmp(argv[i], "--provider") == 0 ||
             strcmp(argv[i], "--profile") == 0 ||
             strcmp(argv[i], "--gov-model") == 0 ||
             strcmp(argv[i], "--mcp-server") == 0 ||
             strcmp(argv[i], "--mcp-servers") == 0 ||
             strcmp(argv[i], "--env-file") == 0 ||
             strcmp(argv[i], "--approval-mode") == 0 ||
             strcmp(argv[i], "--trust-tier") == 0 ||
             strcmp(argv[i], "--effort") == 0 ||
             strcmp(argv[i], "--subscription-bench-rounds") == 0 ||
             strcmp(argv[i], "--subscription-bench-concurrency") == 0 ||
             strcmp(argv[i], "--subscription-bench-max-tokens") == 0 ||
             strcmp(argv[i], "--timeline-port") == 0 ||
             strcmp(argv[i], "--timeline-instance") == 0 ||
             strcmp(argv[i], "--topology") == 0) && i + 1 < argc) {
            i++;
        }
    }

    if (has_prompt ||
        main_argv_has(argc, argv, "-i") ||
        main_argv_has(argc, argv, "--interactive") ||
        main_argv_has(argc, argv, "--tui") ||
        main_argv_has(argc, argv, "--native") ||
        main_argv_has(argc, argv, "--hands-free") ||
        main_argv_has(argc, argv, "-e") ||
        main_argv_has(argc, argv, "--exec") ||
        main_argv_has(argc, argv, "--provider") ||
        main_argv_has(argc, argv, "--subscription-lanes") ||
        main_argv_has(argc, argv, "--subscription-bench") ||
        local_mode) {
        caps |= DSCO_CAP_PROVIDER | DSCO_CAP_TOOLS;
    }

    if (main_argv_has(argc, argv, "-i") ||
        main_argv_has(argc, argv, "--interactive") ||
        main_argv_has(argc, argv, "--tui") ||
        main_argv_has(argc, argv, "--native") ||
        main_argv_has(argc, argv, "--hands-free") ||
        (local_mode && !has_prompt) ||
        main_argv_has(argc, argv, "--ui") ||
        main_argv_has(argc, argv, "-ui")) {
        caps |= DSCO_CAP_TUI;
    }

    if (main_argv_has(argc, argv, "--orchestrate") ||
        main_argv_has(argc, argv, "-O") ||
        main_argv_has(argc, argv, "--luna-astra") ||
        main_argv_has(argc, argv, "--mux") ||
        main_argv_has(argc, argv, "mux") ||
        main_argv_has(argc, argv, "--topology") ||
        main_argv_has(argc, argv, "--topology-auto") ||
        main_argv_has(argc, argv, "--timeline-server")) {
        caps |= DSCO_CAP_PROVIDER | DSCO_CAP_TOOLS | DSCO_CAP_VOS |
                DSCO_CAP_IPC | DSCO_CAP_MEMORY;
    }

    return caps;
}

void dsco_startup_init(dsco_profile_t profile, dsco_caps_t caps) {
    if (g_startup_initialized) return;
    heartbeat_set_phase("startup_init");
    if (profile == DSCO_PROFILE_FULL)
        caps = DSCO_CAP_FULL;
    if (profile == DSCO_PROFILE_WORKER)
        caps &= ~(DSCO_CAP_SECURITY | DSCO_CAP_TRUST);
    perf_set_startup_context(profile, caps);

    /* Register extension backends early so skills/tools can resolve capabilities. */
    numerical_backend_register(&numerical_backend_gsl);
    eigen_backend_init();
    fftw_backend_init();

    bool is_worker = profile == DSCO_PROFILE_WORKER;

    /* Clean first paint: wipe whatever the previous program left on the
     * terminal so the startup banner doesn't bleed through a stale screen. */
    if (!is_worker) tui_screen_reset_full();

    if (caps & DSCO_CAP_SECURITY) {
        if (!is_worker) heartbeat_set_phase("startup_security");
        tamper_init();          /* must be first: deny ptrace, hash code, watch binary */
        perf_mark("tamper");
        {   /* audit log opens here so every subsequent init step is captured */
            char alog_path[4096];
            const char *h = getenv("HOME");
            if (!h) h = "/tmp";
            snprintf(alog_path, sizeof(alog_path), "%s/.dsco/audit.log", h);
            audit_log_global_init(alog_path);
        }
        perf_mark("audit");
        if (!is_worker) {
            heartbeat_set_phase("startup_secure_store");
            uint8_t se_key[32] = {0};
            int timed_out = 0;
            bool show_secure_wait = isatty(STDERR_FILENO);
            if (show_secure_wait) {
                fprintf(stderr, "dsco: initializing secure store...\n");
                fflush(stderr);
            }
            if (!init_secure_store_required(se_key, &timed_out)) {
                audit_log("se_store", timed_out
                          ? "secure store init timed out"
                          : "secure store init failed");
                fprintf(stderr,
                        "error: secure store initialization %s; refusing to start\n"
                        "  unlock the login keychain/Secure Enclave and retry\n"
                        "  set DSCO_SECURE_STORE_AUTH_UI=1 if macOS should show an auth prompt\n"
                        "  set DSCO_SECURE_STORE_NO_PROMPT=1 for noninteractive/CI read-only probing\n"
                        "  set DSCO_SECURE_STORE_TIMEOUT_MS=<ms> to allow more time\n",
                        timed_out ? "timed out" : "failed");
                main_zero32(se_key);
                exit(getenv("DSCO_SUPERVISED") ? DSCO_EXIT_CONFIG : 1);
            }
            sealed_store_set_master_key(se_key);
            main_zero32(se_key);
            perf_mark("secure_store");
        }
        tamper_register_wiper((tamper_wiper_fn)se_store_wipe, NULL);
        if (!is_worker) heartbeat_set_phase("startup_sealed_store");
        if (!is_worker) sealed_store_init();
        perf_mark("sealed_store");
        env_guard_init();
        audit_log("startup", is_worker ? "dsco worker init" : "dsco init");
        if (!is_worker) {
            heartbeat_set_phase("startup_heartbeat");
            heartbeat_start();
        }

        /* ── Priority 1/3/4: plan optimizer, cost model, plan cache ── */
        if (!is_worker) {
            heartbeat_set_phase("startup_cost_state");
            cost_model_init();
            plan_cache_init();
        }

#if defined(HAVE_LIBSODIUM)
        /* Systems-agent (DSCO_NET_FORCE) brings the mesh up even in worker mode
           so fleet workers are addressable peers. */
        bool net_force = getenv("DSCO_NET_FORCE") != NULL;
        if (!is_worker || net_force) {
            heartbeat_set_phase("startup_mesh");
            /* ── Mesh P2P layer ─────────────────────────────────────── */
            uint16_t mesh_port = 7337;
            const char *mp_env = getenv("DSCO_MESH_PORT");
            if (mp_env && atoi(mp_env) > 0) mesh_port = (uint16_t)atoi(mp_env);

            g_mesh_node = mesh_node_create(mesh_port);
            if (g_mesh_node) {
                /* Callbacks wired in net_tool.c via dsco_net_node() */
                if (mesh_node_start(g_mesh_node)) {
                    audit_log("net", "mesh started");
                    if (!improvement_sync_global_init(g_mesh_node))
                        audit_log("net", "improvement sync initialization failed");
                    /* Bootstrap: discover peers via mDNS + ~/.dsco/peers.txt */
                    peer_bootstrap_init(g_mesh_node, mesh_port);

                    /* ── DHT peer discovery (opt-in via DSCO_DHT_SWARM) ──────
                     * Joins a private Kademlia overlay; discovered peers are
                     * written to ~/.dsco/peers.txt and dialed over the mesh. */
                    const char *swarm = getenv("DSCO_DHT_SWARM");
                    if (swarm && *swarm) {
                        uint16_t dht_port = 7600;
                        const char *dp = getenv("DSCO_DHT_PORT");
                        if (dp && atoi(dp) > 0) dht_port = (uint16_t)atoi(dp);
                        dsco_dht_config_t dc = {
                            .udp_port  = dht_port,
                            .mesh_port = mesh_port,
                            .swarm_key = swarm,
                        };
                        if (dsco_dht_start(&dc))
                            audit_log("net", "dht started");
                        improvement_sync_announce_all(improvement_sync_global());
                    }
                } else {
                    audit_log("net", "mesh start failed");
                    mesh_node_destroy(g_mesh_node);
                    g_mesh_node = NULL;
                }
            }
        }
#endif /* HAVE_LIBSODIUM */

#if defined(HAVE_MBEDTLS) && defined(HAVE_LIBSODIUM)
        if (!is_worker || getenv("DSCO_NET_FORCE") != NULL) {
            heartbeat_set_phase("startup_http");
            /* ── HTTP/TLS API server ─────────────────────────────────── */
            uint16_t http_port = NETSRV_DEFAULT_PORT;
            const char *hp_env = getenv("DSCO_HTTP_PORT");
            if (hp_env && atoi(hp_env) > 0) http_port = (uint16_t)atoi(hp_env);

            /* Auto-generate TLS cert if not present */
            char cert_path[512], key_path[512];
            const char *home = getenv("HOME");
            snprintf(cert_path, sizeof(cert_path), "%s/.dsco/server.crt", home ? home : "/tmp");
            snprintf(key_path,  sizeof(key_path),  "%s/.dsco/server.key", home ? home : "/tmp");

            if (access(cert_path, F_OK) != 0)
                netsrv_gen_tls_cert(cert_path, key_path, "dsco-node");

            g_net_server = netsrv_create(http_port, true, cert_path, key_path);
            if (g_net_server) {
                /* Routes registered by dsco_net_routes_register() in tools.c */
                dsco_net_routes_register(g_net_server);
                if (netsrv_start(g_net_server)) {
                    audit_log("net", "http server started");
                } else {
                    audit_log("net", "http server start failed");
                    netsrv_destroy(g_net_server);
                    g_net_server = NULL;
                }
            }
        }
#endif /* HAVE_MBEDTLS && HAVE_LIBSODIUM */
        perf_mark("env_heartbeat");
    }

    if (caps & DSCO_CAP_ACCEL) {
        if (!is_worker) heartbeat_set_phase("startup_accel");
        dsco_mlx_init();
        dsco_accel_init();
        dsco_pool_global_init(0);
        perf_mark("accel_pool");
    }

    if ((caps & DSCO_CAP_TRUST) || (caps & DSCO_CAP_ACCEL)) {
        dsco_fingerprint_refresh();
        if ((caps & DSCO_CAP_TRUST) && !is_worker) {
            dsco_trust_config_t tcfg;
            dsco_trust_default_config(&tcfg);
            if (!tcfg.opt_out && dsco_trust_init(&tcfg) == 0) {
                dsco_trust_emit_attest();
            }
        }
        perf_mark("fingerprint_trust");
    }

    if ((caps & DSCO_CAP_ACCEL) && getenv("DSCO_ACCEL_BANNER")) {
        const dsco_accel_info_t *ai = dsco_accel_info();
        const dsco_fingerprint_t *fp = dsco_fingerprint_get();
        char fpline[256];
        if (fp) dsco_fingerprint_summary(fp, fpline, sizeof(fpline));
        if (ai) fprintf(stderr, "%s%s%s\n  host: %s\n  trust: %s\n",
                        ai->banner,
                        dsco_mlx_library_path() ? " | mlx=" : "",
                        dsco_mlx_library_path() ? dsco_mlx_library_path() : "",
                        fpline,
                        dsco_trust_is_active() ? dsco_trust_endpoint() : "off");
    }

    if ((caps & DSCO_CAP_TUI) && isatty(STDIN_FILENO)) {
        extern void tui_lock_engage(void);
        const char *idle_s_str = getenv("DSCO_IDLE_LOCK_S");
        int idle_s = idle_s_str ? atoi(idle_s_str) : 0;
        if (idle_s > 0) {
            presence_init(idle_s, (presence_lock_fn)tui_lock_engage, NULL);
            presence_start();
        }
        perf_mark("presence");
    }

    (void)atexit(main_atexit_handler);

    if (caps & DSCO_CAP_TRACE) {
        init_trace_runtime();
        perf_mark("trace");
    }

    if (caps & DSCO_CAP_VOS) {
        init_vos_subsystems();
        perf_mark("vos");
    } else if (caps & DSCO_CAP_TOOLS) {
        vm_init(&g_vm);
        perf_mark("vm");
    }

    g_startup_initialized = true;
    if (!is_worker) heartbeat_set_phase("startup_ready");
    perf_mark("startup ready");
}

/* ── Executor registry ─────────────────────────────────────────────── */

/* External CLI executors (claude, codex) */
typedef struct {
    const char *name;          /* "claude", "codex" */
    const char *bin;           /* binary name for PATH lookup */
    const char *oneshot_cmd;   /* subcommand for oneshot, NULL if none */
    const char *model_flag;    /* flag name for model, NULL = no model support */
    const char *print_flag;    /* flag to enable print/oneshot mode, NULL if none */
    const char *desc;          /* human label */
} exec_reg_t;

static const exec_reg_t EXEC_REGISTRY[] = {
    { "claude", "claude", NULL,   "--model", "-p",   "Claude Code (Anthropic)" },
    { "codex",  "codex",  "exec", "-m",      NULL,   "Codex CLI (OpenAI)"      },
    /* Keep SuperGrok on the official subscription proxy.  The Grok CLI owns
     * browser/device OAuth and refresh-token storage; dsco only selects an
     * isolated GROK_HOME and must not turn an inherited XAI_API_KEY into a
     * metered substitute for the user's subscription. */
    { "grok",   "grok",   NULL,    "--model", "--single", "Grok Build (SuperGrok OAuth)" },
    /* Kimi Code owns subscription OAuth and quota accounting.  Invoke the
     * official CLI rather than exporting its credential into another client. */
    { "kimi",   "kimi",   NULL,    "--model", "--prompt", "Kimi Code (subscription)" },
    { NULL, NULL, NULL, NULL, NULL, NULL }
};

static const char *CORE_EXECUTORS[] = {
    "sakana", "moonshot", "zai", "abliteration-ai", NULL
};

static bool main_core_executor_key_present(const char *api_key) {
    for (int i = 0; CORE_EXECUTORS[i]; i++) {
        if (provider_has_usable_key(CORE_EXECUTORS[i], api_key))
            return true;
    }
    return false;
}

/* Native API providers (these use dsco's built-in streaming) */

/* Capability flags */
#define CAP_TOOLS       (1 << 0)   /* function/tool calling */
#define CAP_MULTITURN   (1 << 1)   /* multi-turn conversation */
#define CAP_STREAMING   (1 << 2)   /* SSE streaming */
#define CAP_VISION      (1 << 3)   /* image input */
#define CAP_THINKING    (1 << 4)   /* extended thinking / reasoning */
#define CAP_JSON        (1 << 5)   /* structured JSON output */
#define CAP_CACHE       (1 << 6)   /* prompt caching */

#define DSCO_LOCAL_PROVIDER "lmstudio"
#define DSCO_LOCAL_MODEL    "lmstudio:liquid/lfm2.5-1.2b"
#define DSCO_OLLAMA_PROVIDER "ollama"
#define DSCO_OLLAMA_MODEL    "ollama:llama3.2"

typedef struct {
    const char *name;
    const char *desc;
    const char *env_key;
    const char *example_model;
    int         caps;              /* CAP_* bitmask */
    int         tier;              /* 1-4 capability tier */
} native_provider_t;

static const native_provider_t NATIVE_PROVIDERS[] = {
    { "anthropic",  "Anthropic Claude API",      "ANTHROPIC_API_KEY",   DSCO_CLAUDE_OPUS_MODEL,
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON|CAP_CACHE, 4 },
    { "openai",     "OpenAI API",                "OPENAI_API_KEY",      "gpt-5.6-luna",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 3 },
    { "openrouter", "OpenRouter (multi-model)",   "OPENROUTER_API_KEY", "moonshotai/kimi-k2.7-code",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 4 },
    { "dsco-router", "Distributed Systems Router", "DSCO_ROUTER_API_KEY", "openai/gpt-5.6-terra",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON, 3 },
    { "abliteration-ai", "Abliteration.ai",       "ABLITERATION_API_KEY", "abliterated-model-large-v2",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON|CAP_CACHE, 4 },
    { "google",     "Google Gemini API",         "GOOGLE_API_KEY",      "gemini-3.5-flash",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 3 },
    { "groq",       "Groq (fast inference)",     "GROQ_API_KEY",        "qwen/qwen3.8-27b",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "deepseek",   "DeepSeek API",              "DEEPSEEK_API_KEY",    "deepseek-chat",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_THINKING|CAP_JSON, 3 },
    { "mistral",    "Mistral AI API",            "MISTRAL_API_KEY",     "mistral-medium-2604",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 3 },
    { "xai",        "xAI Grok API",              "XAI_API_KEY",         "grok-4.6",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON, 3 },
    { "together",   "Together AI",               "TOGETHER_API_KEY",    "meta-llama/Llama-4-Maverick-17B-128E-Instruct-FP8",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING, 2 },
    { "perplexity", "Perplexity AI",             "PERPLEXITY_API_KEY",  "sonar-pro",
      CAP_MULTITURN|CAP_STREAMING, 2 },
    { "cerebras",   "Cerebras (fast inference)",  "CEREBRAS_API_KEY",   "gemma-4-31b",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING, 2 },
    { "cohere",     "Cohere API",                "COHERE_API_KEY",      "command-a-03-2025",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 3 },
    { "moonshot",   "Moonshot Kimi API",         "KIMI_API_KEY",        "kimi-k2.7-code-highspeed",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON, 4 },
    { "kimi-code",  "Kimi membership (native)",  "KIMI_CODE_OAUTH_TOKEN", KIMI_CODE_DEFAULT_MODEL,
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON|CAP_CACHE, 4 },
    { "alibaba",    "Alibaba DashScope",         "DASHSCOPE_API_KEY",   "qwen3-coder-plus",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 3 },
    { "alibaba-coding-plan", "Alibaba Coding Plan", "ALIBABA_CODING_PLAN_API_KEY", "qwen3-coder-plus",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 3 },
    { "arcee",      "Arcee AI",                  "ARCEEAI_API_KEY",     "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "azure-foundry", "Azure AI Foundry",       "AZURE_FOUNDRY_API_KEY", "gpt-4.1",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 3 },
    { "gmi",        "GMI Cloud",                 "GMI_API_KEY",         "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "huggingface","Hugging Face Router",       "HF_TOKEN",            "meta-llama/Llama-3.3-70B-Instruct",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "kilocode",   "KiloCode Gateway",          "KILOCODE_API_KEY",    "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "nous",       "Nous Research",             "NOUS_API_KEY",        "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "novita",     "Novita AI",                 "NOVITA_API_KEY",      "meta-llama/llama-3.1-8b-instruct",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 2 },
    { "nvidia",     "NVIDIA NIM",                "NVIDIA_API_KEY",      "meta/llama-3.1-70b-instruct",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "opencode-zen", "OpenCode Zen",            "OPENCODE_ZEN_API_KEY", "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "opencode-go", "OpenCode Go",              "OPENCODE_GO_API_KEY", "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "qwen-oauth", "Qwen Portal",               "QWEN_API_KEY",        "qwen3-coder-plus",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 3 },
    { "stepfun",    "StepFun Coding Plan",       "STEPFUN_API_KEY",     "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "xiaomi",     "Xiaomi MiMo",               "XIAOMI_API_KEY",      "auto",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 2 },
    { "zai",        "Z.AI GLM",                  "GLM_API_KEY",         "glm-5.2",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_JSON, 3 },
    { "sakana",     "Sakana Fugu API",           "FUGU_API_KEY",        "fugu-ultra",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_VISION|CAP_THINKING|CAP_JSON, 4 },
    { "ollama-cloud", "Ollama Cloud",            "OLLAMA_API_KEY",      "gpt-oss:120b",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 3 },
    { "ollama",     "Ollama local",              "OLLAMA_API_KEY",      "ollama:llama3.2",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "lmstudio",   "LM Studio local",           "LMSTUDIO_API_KEY",    "lmstudio:local-model",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { "mlx",        "MLX local",                 "MLX_API_KEY",         "mlx:local-model",
      CAP_TOOLS|CAP_MULTITURN|CAP_STREAMING|CAP_JSON, 2 },
    { NULL, NULL, NULL, NULL, 0, 0 }
};

static const exec_reg_t *exec_find(const char *name) {
    if (!name || !name[0])
        return NULL;
    /* Account profiles are part of the executor selector, not the model or
     * provider name.  Preserve the selected principal for exec_prepare_env(),
     * then resolve the ordinary executor contract. */
    const char *profile = NULL;
    if (strncmp(name, "grok@", 5) == 0) {
        profile = name + 5;
        if (!dsco_auth_profile_name_valid(profile))
            return NULL;
        setenv("DSCO_GROK_PROFILE", profile, 1);
        name = "grok";
    } else if (strncmp(name, "kimi@", 5) == 0) {
        profile = name + 5;
        if (!dsco_auth_profile_name_valid(profile))
            return NULL;
        setenv("DSCO_KIMI_PROFILE", profile, 1);
        name = "kimi";
    }
    /* Historical/provider alias: openai-codex names dsco's ChatGPT/Codex
     * subscription provider, but executor surfaces must use the Codex CLI.
     * Accept it here so swarm/coordinator code that says executor=openai-codex
     * does not strand a worker before it can use tools. */
    if (strcmp(name, "openai-codex") == 0 || strcmp(name, "chatgpt-codex") == 0)
        name = "codex";
    if (strcmp(name, "kimi-cli") == 0)
        name = "kimi";
    for (int i = 0; EXEC_REGISTRY[i].name; i++) {
        if (strcmp(EXEC_REGISTRY[i].name, name) == 0)
            return &EXEC_REGISTRY[i];
    }
    return NULL;
}

static const native_provider_t *native_find(const char *name) {
    name = provider_profile_canonical_name(name);
    if (!name || !name[0])
        return NULL;
    for (int i = 0; NATIVE_PROVIDERS[i].name; i++) {
        if (strcmp(NATIVE_PROVIDERS[i].name, name) == 0)
            return &NATIVE_PROVIDERS[i];
    }
    return NULL;
}

/* Saved backend selections always mean an in-process provider. */
static const char *main_saved_native_provider(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "codex") == 0) return "openai-codex";
    if (strcmp(name, "claude") == 0) return "anthropic";
    if (strcmp(name, "kimi") == 0 || strcmp(name, "kimi-cli") == 0) return "kimi-code";
    if (strcmp(name, "grok") == 0) return "xai";
    return name;
}

static const char *native_default_model_for_setting(const native_provider_t *np,
                                                    const char *setting) {
    static char local_model[160];
    if (!np)
        return NULL;
    if (strcmp(np->name, "sakana") == 0) {
        if (setting && strstr(setting, "fugu-ultra-20260615"))
            return "fugu-ultra-20260615";
        if (setting && strstr(setting, "fugu-ultra-v1.1"))
            return "fugu-ultra-v1.1";
        if (setting && strstr(setting, "fugu-ultra"))
            return "fugu-ultra";
        if (setting && strstr(setting, "fugu"))
            return "fugu";
        return np->example_model;
    }
    if (strcmp(np->name, "ollama") == 0 || strcmp(np->name, "lmstudio") == 0 ||
        strcmp(np->name, "mlx") == 0) {
        local_model_t models[32];
        int n = local_llm_list_models(models, (int)(sizeof(models) / sizeof(models[0])));
        for (int i = 0; i < n; i++) {
            if (strcmp(models[i].server, np->name) == 0) {
                snprintf(local_model, sizeof(local_model), "%s", models[i].qualified);
                return local_model;
            }
        }
    }
    return np->example_model;
}

static bool exec_bin_available(const char *bin) {
    if (!bin || !bin[0]) return false;
    if (strcmp(bin, "kimi") == 0) {
        const char *home = getenv("HOME");
        char bundled[1024];
        if (home && home[0]) {
            snprintf(bundled, sizeof(bundled), "%s/.kimi-code/bin/kimi", home);
            if (access(bundled, X_OK) == 0) return true;
        }
    }
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", bin);
    return system(cmd) == 0;
}

static void main_prompt_append_arg(char **prompt, const char *arg) {
    if (!prompt || !arg)
        return;
    size_t old_len = *prompt ? strlen(*prompt) : 0;
    size_t add_len = strlen(arg);
    size_t sep_len = old_len ? 1 : 0;
    char *out = *prompt ? safe_realloc(*prompt, old_len + sep_len + add_len + 1)
                        : safe_malloc(add_len + 1);
    size_t pos = old_len;
    if (sep_len)
        out[pos++] = ' ';
    memcpy(out + pos, arg, add_len + 1);
    *prompt = out;
}

static int main_ollama_pull_model(const char *model) {
    if (!model || !model[0] || model[0] == '-') {
        fprintf(stderr, "error: --pull-and-use requires an Ollama model name\n");
        return 2;
    }

    fprintf(stderr, "  \033[2mollama pull %s\033[0m\n", model);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "error: failed to start ollama pull: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        execlp("ollama", "ollama", "pull", model, (char *)NULL);
        fprintf(stderr, "error: failed to exec ollama: %s\n", strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }

    int status = 0;
    for (;;) {
        if (waitpid(pid, &status, 0) >= 0)
            break;
        if (errno == EINTR)
            continue;
        fprintf(stderr, "error: failed waiting for ollama pull: %s\n", strerror(errno));
        return 1;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "error: ollama pull terminated by signal %d\n", WTERMSIG(status));
        return 128 + WTERMSIG(status);
    }
    return 1;
}

static bool main_claude_exec_ready(void) {
    const exec_reg_t *e = exec_find("claude");
    if (!e || !exec_bin_available(e->bin)) return false;

    /* Claude Code owns its subscription login state. Newer Claude Code
     * versions can be logged in without exposing an OAuth token that dsco's
     * native Anthropic provider can read, so executor readiness must follow
     * the CLI's local account store instead of requiring native-provider auth. */
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/.claude.json", home);
        if (access(path, R_OK) == 0) return true;
        snprintf(path, sizeof(path), "%s/.claude/.credentials.json", home);
        if (access(path, R_OK) == 0) return true;
    }

    const char *key = provider_resolve_request_api_key("anthropic", NULL);
    return key && key[0];
}

static const char *main_claude_exec_auth_source(void) {
    const char *src = provider_claude_code_oauth_source();
    if (src && strcmp(src, "missing") != 0 && strcmp(src, "disabled") != 0)
        return src;

    const char *home = getenv("HOME");
    if (home && home[0]) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/.claude.json", home);
        if (access(path, R_OK) == 0) return "claude-code-local-store";
        snprintf(path, sizeof(path), "%s/.claude/.credentials.json", home);
        if (access(path, R_OK) == 0) return "claude-code-credentials-file";
    }
    return src ? src : "missing";
}

static bool main_codex_exec_ready(void) {
    const exec_reg_t *e = exec_find("codex");
    if (!e || !exec_bin_available(e->bin)) return false;

    const char *home = getenv("HOME");
    if (home && home[0]) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/.codex/auth.json", home);
        if (access(path, R_OK) == 0) return true;
    }
    return false;
}

static bool prompt_looks_code_task(const char *prompt) {
    if (!prompt || !prompt[0]) return false;

    char lower[1024];
    size_t n = strlen(prompt);
    if (n >= sizeof(lower)) n = sizeof(lower) - 1;
    for (size_t i = 0; i < n; i++)
        lower[i] = (char)tolower((unsigned char)prompt[i]);
    lower[n] = '\0';

    const char *keywords[] = {
        "code", "bug", "debug", "refactor", "compile",
        "test", "function", "repo", "patch", "implement",
        "file", "fix", "c++", "python", "javascript", NULL
    };
    for (int i = 0; keywords[i]; i++) {
        if (strstr(lower, keywords[i])) return true;
    }
    return false;
}

static bool prompt_looks_provider_fabric_task(const char *prompt) {
    if (!prompt || !prompt[0]) return false;
    const char *auto_fabric = getenv("DSCO_AUTO_PROVIDER_FABRIC");
    if (auto_fabric && (strcmp(auto_fabric, "0") == 0 ||
                        strcasecmp(auto_fabric, "false") == 0 ||
                        strcasecmp(auto_fabric, "no") == 0 ||
                        strcasecmp(auto_fabric, "off") == 0))
        return false;
    const char *disable_auto = getenv("DSCO_DISABLE_PROVIDER_FABRIC_AUTO");
    if (disable_auto && disable_auto[0] && strcmp(disable_auto, "0") != 0 &&
        strcasecmp(disable_auto, "false") != 0 && strcasecmp(disable_auto, "no") != 0 &&
        strcasecmp(disable_auto, "off") != 0)
        return false;

    char lower[4096];
    size_t n = strlen(prompt);
    if (n >= sizeof(lower)) n = sizeof(lower) - 1;
    for (size_t i = 0; i < n; i++)
        lower[i] = (char)tolower((unsigned char)prompt[i]);
    lower[n] = '\0';

    const char *keywords[] = {
        "cross provider", "cross-provider", "multi provider", "multi-provider",
        "provider fabric", "fabric race", "parallel provider", "parallel model",
        "speculative", "speculate", "hedge", "hedged", "race provider",
        "fastest provider", "fastest model", "swarm", "fanout", "fan out",
        "fallback latency", "no fallback", "falling back", "route around",
        "p95", "p99", NULL
    };
    for (int i = 0; keywords[i]; i++) {
        if (strstr(lower, keywords[i])) return true;
    }
    return false;
}

static bool model_supports_executor(const char *model, const char *executor_name) {
    if (!model || !model[0] || !executor_name || !executor_name[0]) return true;
    const char *resolved = model_resolve_alias(model);
    const char *family = provider_model_family(resolved);
    if (strcmp(executor_name, "claude") == 0)
        return strcmp(family, "anthropic") == 0;
    if (strcmp(executor_name, "codex") == 0)
        return strcmp(family, "openai") == 0;
    if (strcmp(executor_name, "grok") == 0)
        return strcmp(family, "xai") == 0;
    if (strcmp(executor_name, "kimi") == 0)
        return strcmp(family, "kimi-code") == 0 || strcmp(family, "moonshot") == 0;
    return false;
}

static void print_executor_model_mismatch(const exec_reg_t *e, const char *model) {
    const char *resolved = model_resolve_alias(model);
    const char *family = provider_model_family(resolved);
    const char *provider = provider_detect(resolved, NULL);
    fprintf(stderr, "error: executor '%s' cannot run model '%s' (family: %s)\n",
            e && e->name ? e->name : "unknown",
            resolved && resolved[0] ? resolved : "(none)",
            family && family[0] ? family : "unknown");
    fprintf(stderr, "  use --provider %s or --exec auto for this model\n",
            provider && provider[0] ? provider : "openrouter");
}

static const exec_reg_t *select_auto_executor(const char *model,
                                              const char *prompt,
                                              bool user_set_model) {
    const exec_reg_t *claude = exec_find("claude");
    const exec_reg_t *codex = exec_find("codex");
    bool claude_ready = main_claude_exec_ready();
    bool codex_ready = main_codex_exec_ready();

    if (user_set_model) {
        if (claude_ready && model_supports_executor(model, "claude")) return claude;
        if (codex_ready && model_supports_executor(model, "codex")) return codex;
        return NULL;
    }

    if (prompt_looks_code_task(prompt) && codex_ready) return codex;
    if (claude_ready) return claude;
    if (codex_ready) return codex;
    return NULL;
}

static const char *default_model_for_executor(const exec_reg_t *e) {
    if (!e) return NULL;
    if (strcmp(e->name, "claude") == 0) return DSCO_CLAUDE_SONNET_MODEL;
    if (strcmp(e->name, "codex") == 0) return codex_cache_default_model();
    if (strcmp(e->name, "grok") == 0) return "grok-4.6";
    if (strcmp(e->name, "kimi") == 0) return KIMI_CODE_DEFAULT_MODEL;
    return NULL;
}

static const char *normalize_model_for_executor(const exec_reg_t *e, const char *model) {
    static char normalized[128];
    const char *resolved = model_resolve_alias(model);
    if (!e || !resolved || !resolved[0]) return resolved;

    if (strcmp(e->name, "claude") == 0 &&
        strncmp(resolved, "anthropic/", 10) == 0) {
        const char *src = resolved + 10;
        size_t n = strlen(src);
        if (n >= sizeof(normalized)) n = sizeof(normalized) - 1;
        for (size_t i = 0; i < n; i++) {
            normalized[i] = (src[i] == '.') ? '-' : src[i];
        }
        normalized[n] = '\0';
        return normalized;
    }

    if (strcmp(e->name, "codex") == 0 &&
        strncmp(resolved, "openai/", 7) == 0) {
        snprintf(normalized, sizeof(normalized), "%s", resolved + 7);
        return normalized;
    }

    if (strcmp(e->name, "grok") == 0) {
        if (strncmp(resolved, "xai-oauth/", 10) == 0)
            resolved += 10;
        else if (strncmp(resolved, "x-ai/", 5) == 0)
            resolved += 5;
        else if (strncmp(resolved, "xai/", 4) == 0)
            resolved += 4;
        snprintf(normalized, sizeof(normalized), "%s", resolved);
        return normalized;
    }

    if (strcmp(e->name, "kimi") == 0) {
        if (strncmp(resolved, "kimi-code/", 10) == 0)
            snprintf(normalized, sizeof(normalized), "%s", resolved);
        else if (strstr(resolved, "k3"))
            snprintf(normalized, sizeof(normalized), "%s", KIMI_CODE_DEFAULT_MODEL);
        else
            snprintf(normalized, sizeof(normalized), "kimi-code/kimi-for-coding");
        return normalized;
    }

    return resolved;
}

static void exec_list(void) {
    fprintf(stderr, "\n  \033[1mExternal CLIs\033[0m\n");
    fprintf(stderr, "  %-12s %-28s %s\n", "NAME", "DESCRIPTION", "STATUS");
    fprintf(stderr, "  %-12s %-28s %s\n", "────", "───────────", "──────");
    for (int i = 0; EXEC_REGISTRY[i].name; i++) {
        const exec_reg_t *e = &EXEC_REGISTRY[i];
        bool avail = exec_bin_available(e->bin);
        fprintf(stderr, "  %-12s %-28s %s%s%s\n",
                e->name, e->desc,
                avail ? "\033[32m" : "\033[31m",
                avail ? "ready" : "not found",
                "\033[0m");
    }
    fprintf(stderr,
            "  \033[2mNamed principals: grok@PROFILE, kimi@PROFILE; inspect with `dsco auth lanes`.\033[0m\n");
    bool no_prompt = getenv("DSCO_SECURE_STORE_NO_PROMPT") ||
                     getenv("DSCO_CREDENTIAL_DISCOVERY_NO_PROMPT") ||
                     (!isatty(STDIN_FILENO) && !isatty(STDERR_FILENO));

    fprintf(stderr, "\n  \033[1mCore executors (coding plans)\033[0m\n");
    fprintf(stderr, "  %-12s %-26s %-10s %s\n", "NAME", "DESCRIPTION", "STATUS", "MODEL");
    fprintf(stderr, "  %-12s %-26s %-10s %s\n", "────", "───────────", "──────", "─────");
    for (int i = 0; CORE_EXECUTORS[i]; i++) {
        const native_provider_t *np = native_find(CORE_EXECUTORS[i]);
        if (!np)
            continue;
        bool has_key = no_prompt ? provider_resolve_api_key(np->name) != NULL
                                 : provider_has_usable_key(np->name, NULL);
        fprintf(stderr, "  %-12s %-26s %s%-10s%s %s\n",
                np->name, np->desc,
                has_key ? "\033[32m" : "\033[2m",
                has_key ? "ready" : "no key",
                "\033[0m",
                np->example_model);
    }

    fprintf(stderr, "\n  \033[1mNative API Providers\033[0m\n");
    fprintf(stderr, "  %-12s %-24s %-10s %-18s %s\n",
            "NAME", "DESCRIPTION", "STATUS", "CAPABILITIES", "DEFAULT MODEL");
    fprintf(stderr, "  %-12s %-24s %-10s %-18s %s\n",
            "────", "───────────", "──────", "────────────", "─────────────");
    for (int i = 0; NATIVE_PROVIDERS[i].name; i++) {
        const native_provider_t *np = &NATIVE_PROVIDERS[i];
        bool has_key = no_prompt ? provider_resolve_api_key(np->name) != NULL
                                 : provider_has_usable_key(np->name, NULL);

        /* Build capability string */
        char caps[64] = "";
        int clen = 0;
        if (np->caps & CAP_TOOLS)    clen += snprintf(caps+clen, sizeof(caps)-clen, "T");
        if (np->caps & CAP_MULTITURN)clen += snprintf(caps+clen, sizeof(caps)-clen, "M");
        if (np->caps & CAP_STREAMING)clen += snprintf(caps+clen, sizeof(caps)-clen, "S");
        if (np->caps & CAP_VISION)   clen += snprintf(caps+clen, sizeof(caps)-clen, "V");
        if (np->caps & CAP_THINKING) clen += snprintf(caps+clen, sizeof(caps)-clen, "R");
        if (np->caps & CAP_JSON)     clen += snprintf(caps+clen, sizeof(caps)-clen, "J");
        if (np->caps & CAP_CACHE)    clen += snprintf(caps+clen, sizeof(caps)-clen, "C");
        (void)clen;

        fprintf(stderr, "  %-12s %-24s %s%-10s%s %-18s %s\n",
                np->name, np->desc,
                has_key ? "\033[32m" : "\033[2m",
                has_key ? "ready" : "no key",
                "\033[0m",
                caps,
                np->example_model);
    }
    fprintf(stderr, "\n  %sCapabilities: T=tools M=multi-turn S=streaming V=vision R=reasoning J=json C=cache%s\n",
            "\033[2m", "\033[0m");
    fprintf(stderr, "  %sSpecial: auto, smart, list, bench, bench-tools, smoke, smoke-full%s\n\n",
            "\033[2m", "\033[0m");
}

static void exec_prepare_env(const exec_reg_t *e, const char *fallback_api_key) {
    if (!e) return;

    if (strcmp(e->name, "grok") == 0) {
        dsco_auth_apply_grok_profile(getenv("DSCO_GROK_PROFILE"));
        return;
    }

    if (strcmp(e->name, "kimi") == 0) {
        dsco_auth_apply_kimi_profile(getenv("DSCO_KIMI_PROFILE"));
        return;
    }

    if (strcmp(e->name, "claude") != 0) return;

    const char *resolved = provider_resolve_request_api_key("anthropic", fallback_api_key);
    if (!resolved || !resolved[0] ||
        !llm_anthropic_uses_claude_code_auth(resolved)) {
        return;
    }

    unsetenv("ANTHROPIC_API_KEY");
    unsetenv("ANTHROPIC_AUTH_TOKEN");
    unsetenv("ANTHROPIC_BASE_URL");
    unsetenv("ANTHROPIC_MODEL");
    setenv("DSCO_CLAUDE_CODE_OAUTH_TOKEN", resolved, 1);
    setenv("CLAUDE_CODE_OAUTH_TOKEN", resolved, 1);
}

typedef enum {
    SMOKE_EXECUTOR = 0,
    SMOKE_NATIVE,
    SMOKE_OPENROUTER
} smoke_kind_t;

typedef struct {
    const char *label;
    smoke_kind_t kind;
    const char *route;
    const char *model;
    bool full_only;
} smoke_case_t;

typedef struct {
    bool skipped;
    bool ok;
    bool timed_out;
    int exit_code;
    double elapsed_sec;
    char detail[224];
} smoke_result_t;

static double main_now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static bool main_env_truthy(const char *value) {
    return value && (value[0] == '1' || strcasecmp(value, "true") == 0 ||
                     strcasecmp(value, "yes") == 0);
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t done_cv;
    bool done;
    bool ok;
    uint8_t key[32];
} secure_store_init_state_t;

static void main_zero32(uint8_t key[32]) {
    volatile uint8_t *z = key;
    for (int i = 0; i < 32; i++) z[i] = 0;
}

static int secure_store_timeout_ms(void) {
    const char *env = getenv("DSCO_SECURE_STORE_TIMEOUT_MS");
    if (!env || !env[0]) return 20000;
    char *end = NULL;
    long ms = strtol(env, &end, 10);
    if (!end || *end != '\0' || ms < 1000 || ms > 120000) return 20000;
    return (int)ms;
}

static void secure_store_deadline(struct timespec *ts, int timeout_ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static void *secure_store_init_worker(void *arg) {
    secure_store_init_state_t *st = arg;
    uint8_t key[32] = {0};
    bool ok = se_store_init(key);

    pthread_mutex_lock(&st->lock);
    st->ok = ok;
    if (ok) memcpy(st->key, key, sizeof(st->key));
    st->done = true;
    pthread_cond_signal(&st->done_cv);
    pthread_mutex_unlock(&st->lock);

    main_zero32(key);
    return NULL;
}

static bool init_secure_store_required(uint8_t out_key[32], int *timed_out) {
    if (timed_out) *timed_out = 0;
    if (!out_key) return false;
    memset(out_key, 0, 32);

    secure_store_init_state_t *st = calloc(1, sizeof(*st));
    if (!st) return false;
    pthread_mutex_init(&st->lock, NULL);
    pthread_cond_init(&st->done_cv, NULL);

    pthread_t tid;
    if (pthread_create(&tid, NULL, secure_store_init_worker, st) != 0) {
        pthread_cond_destroy(&st->done_cv);
        pthread_mutex_destroy(&st->lock);
        free(st);
        return false;
    }

    struct timespec deadline;
    secure_store_deadline(&deadline, secure_store_timeout_ms());

    pthread_mutex_lock(&st->lock);
    while (!st->done) {
        int rc = pthread_cond_timedwait(&st->done_cv, &st->lock, &deadline);
        if (rc == ETIMEDOUT && !st->done) {
            if (timed_out) *timed_out = 1;
            pthread_mutex_unlock(&st->lock);
            pthread_detach(tid);
            /* Intentionally leak st on timeout: the blocked Security.framework
             * call may still complete while the process is exiting. */
            return false;
        }
    }

    bool ok = st->ok;
    if (ok) memcpy(out_key, st->key, 32);
    main_zero32(st->key);
    pthread_mutex_unlock(&st->lock);

    pthread_join(tid, NULL);
    pthread_cond_destroy(&st->done_cv);
    pthread_mutex_destroy(&st->lock);
    free(st);
    return ok;
}

static void smoke_sanitize_text(const char *src, char *dst, size_t dst_len) {
    if (!dst || dst_len == 0) return;
    dst[0] = '\0';
    if (!src || !src[0]) return;

    size_t pos = 0;
    bool last_space = false;
    for (size_t i = 0; src[i] && pos + 1 < dst_len; ) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == 0x1b) {
            i++;
            if (src[i] == '[') {
                i++;
                while (src[i] && !isalpha((unsigned char)src[i])) i++;
                if (src[i]) i++;
            }
            continue;
        }
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (!last_space && pos + 1 < dst_len) {
                dst[pos++] = ' ';
                last_space = true;
            }
            i++;
            continue;
        }
        if (isspace(ch)) {
            if (!last_space && pos + 1 < dst_len) {
                dst[pos++] = ' ';
                last_space = true;
            }
            i++;
            continue;
        }
        dst[pos++] = (char)ch;
        last_space = false;
        i++;
    }
    dst[pos] = '\0';
}

static void smoke_extract_detail(const char *raw, char *detail, size_t detail_len) {
    if (!detail || detail_len == 0) return;
    detail[0] = '\0';
    if (!raw || !raw[0]) {
        snprintf(detail, detail_len, "no output");
        return;
    }

    const char *error_line = strstr(raw, "error: stream failed");
    if (!error_line) error_line = strstr(raw, "HTTP 401");
    if (!error_line) error_line = strstr(raw, "HTTP 402");
    if (!error_line) error_line = strstr(raw, "HTTP 403");
    if (!error_line) error_line = strstr(raw, "HTTP 429");
    if (!error_line) error_line = strstr(raw, "invalid");
    if (!error_line) error_line = strstr(raw, "Authentication Fails");
    if (!error_line) error_line = strstr(raw, "dsco:");
    if (error_line && strstr(error_line, "trace log")) error_line = NULL;
    if (!error_line) error_line = strstr(raw, "error:");
    if (error_line) {
        const char *line_end = strchr(error_line, '\n');
        char line[256];
        size_t n = line_end ? (size_t)(line_end - error_line) : strlen(error_line);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, error_line, n);
        line[n] = '\0';
        smoke_sanitize_text(line, detail, detail_len);
        return;
    }

    const char *auth = strstr(raw, "[auth]");
    if (auth) {
        const char *line_end = strchr(auth, '\n');
        char line[256];
        size_t n = line_end ? (size_t)(line_end - auth) : strlen(auth);
        if (n >= sizeof(line)) n = sizeof(line) - 1;
        memcpy(line, auth, n);
        line[n] = '\0';
        smoke_sanitize_text(line, detail, detail_len);
        return;
    }

    smoke_sanitize_text(raw, detail, detail_len);
    if (detail[0] == '\0')
        snprintf(detail, detail_len, "output empty");
}

#define DSCO_UNKNOWN_SUBSCRIPTION_RESET_SECS 300

static time_t main_subscription_exhausted_until_for_retry(const char *provider,
                                                          const stream_result_t *sr) {
    time_t now = time(NULL);
    if (sr && sr->credit_reset_at > now)
        return sr->credit_reset_at;
    time_t existing = provider_pool_subscription_exhausted_until(provider);
    if (existing > now)
        return existing;
    return now + DSCO_UNKNOWN_SUBSCRIPTION_RESET_SECS;
}

static void smoke_extract_success_detail(const smoke_case_t *sc,
                                         const char *raw,
                                         char *detail,
                                         size_t detail_len) {
    if (!detail || detail_len == 0) return;
    detail[0] = '\0';

    if (raw && raw[0]) {
        const char *auth = strstr(raw, "[auth]");
        if (auth) {
            const char *line_end = strchr(auth, '\n');
            char line[256];
            size_t n = line_end ? (size_t)(line_end - auth) : strlen(auth);
            if (n >= sizeof(line)) n = sizeof(line) - 1;
            memcpy(line, auth, n);
            line[n] = '\0';
            smoke_sanitize_text(line, detail, detail_len);
            if (detail[0]) return;
        }
    }

    if (sc && sc->kind == SMOKE_EXECUTOR) {
        snprintf(detail, detail_len, "completed");
        return;
    }

    if (raw && strstr(raw, "DSCOSMOKEOK")) {
        snprintf(detail, detail_len, "completed");
        return;
    }

    smoke_extract_detail(raw, detail, detail_len);
}

static bool smoke_case_ready(const smoke_case_t *sc, char *reason, size_t reason_len) {
    if (!reason || reason_len == 0) return false;
    reason[0] = '\0';
    if (!sc) {
        snprintf(reason, reason_len, "missing case");
        return false;
    }

    switch (sc->kind) {
        case SMOKE_EXECUTOR:
            if (strcmp(sc->route, "claude") == 0) {
                if (main_claude_exec_ready()) return true;
                snprintf(reason, reason_len, "Claude Code not ready");
                return false;
            }
            if (strcmp(sc->route, "codex") == 0) {
                if (main_codex_exec_ready()) return true;
                snprintf(reason, reason_len, "Codex not ready");
                return false;
            }
            if (strcmp(sc->route, "grok") == 0) {
                const exec_reg_t *e = exec_find("grok");
                if (e && exec_bin_available(e->bin) &&
                    dsco_auth_grok_profile_ready(getenv("DSCO_GROK_PROFILE")))
                    return true;
                snprintf(reason, reason_len, "Grok OAuth profile not ready");
                return false;
            }
            if (strcmp(sc->route, "kimi-cli") == 0) {
                const exec_reg_t *e = exec_find("kimi");
                if (e && exec_bin_available(e->bin) &&
                    dsco_auth_kimi_profile_ready(getenv("DSCO_KIMI_PROFILE")))
                    return true;
                snprintf(reason, reason_len, "Kimi OAuth profile not ready");
                return false;
            }
            snprintf(reason, reason_len, "unknown executor");
            return false;
        case SMOKE_NATIVE:
            if (provider_has_usable_key(sc->route, NULL)) return true;
            snprintf(reason, reason_len, "no credential");
            return false;
        case SMOKE_OPENROUTER:
            if (provider_has_usable_key("openrouter", NULL)) return true;
            snprintf(reason, reason_len, "no OPENROUTER_API_KEY");
            return false;
    }

    snprintf(reason, reason_len, "unhandled");
    return false;
}

static smoke_result_t smoke_run_case(const char *self_path, const smoke_case_t *sc,
                                     int timeout_sec) {
    static const char *smoke_prompt = "Reply with exactly DSCOSMOKEOK";
    smoke_result_t result;
    memset(&result, 0, sizeof(result));
    result.exit_code = -1;

    char reason[96];
    if (!smoke_case_ready(sc, reason, sizeof(reason))) {
        result.skipped = true;
        snprintf(result.detail, sizeof(result.detail), "%s", reason);
        return result;
    }

    const char *argv_exec[12];
    int argc_exec = 0;
    argv_exec[argc_exec++] = self_path;
    argv_exec[argc_exec++] = "--cheap";
    if (sc->kind == SMOKE_EXECUTOR || sc->kind == SMOKE_NATIVE) {
        argv_exec[argc_exec++] = "-e";
        argv_exec[argc_exec++] = sc->route;
    }
    argv_exec[argc_exec++] = "-m";
    argv_exec[argc_exec++] = sc->model;
    argv_exec[argc_exec++] = smoke_prompt;
    argv_exec[argc_exec] = NULL;

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        snprintf(result.detail, sizeof(result.detail), "pipe failed");
        return result;
    }

    double started = main_now_sec();
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        snprintf(result.detail, sizeof(result.detail), "fork failed");
        return result;
    }

    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        setenv("NO_COLOR", "1", 1);
        setenv("TERM", "dumb", 1);
        setenv("DSCO_MAX_AGENT_TURNS", "1", 1);
        setenv("DSCO_DISABLE_DEFAULT_FALLBACKS", "1", 1);
        setenv("DSCO_OR_MAX_TOOLS", "0", 1);
        setenv("DSCO_OR_DISABLE_TOOLS", "1", 1);
        setenv("DSCO_DEBUG_AUTH", "1", 1);
        setenv("DSCO_TRACE", "0", 1);
        unsetenv("DSCO_TRACE_STDERR");
        /* sealed_store_init() clears provider secrets from the parent
         * environment after interning them.  A fork preserves the sealed
         * memory, but exec does not; restore the live launch credentials so
         * this nested dsco does not silently fall back to a stale saved key. */
        main_restore_sealed_env_for_exec();
        execvp(self_path, (char *const *)argv_exec);
        perror(self_path);
        _exit(127);
    }

    close(pipefd[1]);
    int flags = fcntl(pipefd[0], F_GETFL, 0);
    if (flags >= 0) fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK);

    char raw[4096];
    size_t used = 0;
    bool child_done = false;
    bool pipe_eof = false;
    int status = 0;
    while (1) {
        if (!child_done) {
            pid_t waited = waitpid(pid, &status, WNOHANG);
            if (waited == pid) child_done = true;
        }

        struct pollfd pfd;
        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = pipefd[0];
        pfd.events = POLLIN | POLLHUP;
        (void)poll(&pfd, 1, 150);

        while (used + 1 < sizeof(raw)) {
            ssize_t nread = read(pipefd[0], raw + used, sizeof(raw) - used - 1);
            if (nread > 0) {
                used += (size_t)nread;
                raw[used] = '\0';
                continue;
            }
            if (nread == 0) pipe_eof = true;
            break;
        }

        if (child_done && pipe_eof) break;
        if ((main_now_sec() - started) > timeout_sec) {
            result.timed_out = true;
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
    }

    close(pipefd[0]);
    raw[used] = '\0';
    result.elapsed_sec = main_now_sec() - started;
    if (result.timed_out) {
        snprintf(result.detail, sizeof(result.detail), "timed out");
        return result;
    }

    if (WIFEXITED(status))
        result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        result.exit_code = 128 + WTERMSIG(status);

    result.ok = (result.exit_code == 0 && strstr(raw, "DSCOSMOKEOK") != NULL);
    if (result.ok)
        smoke_extract_success_detail(sc, raw, result.detail, sizeof(result.detail));
    else
        smoke_extract_detail(raw, result.detail, sizeof(result.detail));
    return result;
}

static int run_provider_smoke(const char *self_path, bool full) {
    static const smoke_case_t smoke_cases[] = {
        { "Claude Code",      SMOKE_EXECUTOR,   "claude",     DSCO_OR_CLAUDE_SONNET_MODEL,   false },
        { "Codex",            SMOKE_EXECUTOR,   "codex",      "openai/gpt-5.6-sol",          false },
        { "SuperGrok",        SMOKE_EXECUTOR,   "grok",       "grok-4.6",                    false },
        { "Kimi CLI",         SMOKE_EXECUTOR,   "kimi-cli",   KIMI_CODE_DEFAULT_MODEL,        false },
        { "Anthropic",        SMOKE_NATIVE,     "anthropic",  DSCO_CLAUDE_SONNET_MODEL,      false },
        { "OpenAI",           SMOKE_NATIVE,     "openai",     "gpt-5.6-luna",                true  },
        { "OpenRouter",       SMOKE_NATIVE,     "openrouter", "x-ai/grok-4.6",              false },
        { "Google",           SMOKE_NATIVE,     "google",     "gemini-3.5-flash",            true  },
        { "Groq",             SMOKE_NATIVE,     "groq",       "qwen/qwen3.8-27b",            false },
        { "DeepSeek",         SMOKE_NATIVE,     "deepseek",   "deepseek-chat",               true  },
        { "xAI",              SMOKE_NATIVE,     "xai",        "grok-4.6",                    false },
        { "Together",         SMOKE_NATIVE,     "together",   "meta-llama/Llama-4-Maverick-17B-128E-Instruct-FP8", true },
        { "Cerebras",         SMOKE_NATIVE,     "cerebras",   "gemma-4-31b",                 false },
        { "Moonshot HS",      SMOKE_NATIVE,     "moonshot",   "kimi-k2.7-code-highspeed",     false },
        { "Moonshot",         SMOKE_NATIVE,     "moonshot",   "kimi-k2.7-code",              false },
        { "Mistral",          SMOKE_NATIVE,     "mistral",    "mistral-medium-2604",         true  },
        { "Cohere",           SMOKE_NATIVE,     "cohere",     "command-a-03-2025",           true  },
        { "Perplexity",       SMOKE_NATIVE,     "perplexity", "sonar-pro",                   true  },
        { "OR Anthropic",     SMOKE_OPENROUTER, NULL,         DSCO_OR_CLAUDE_SONNET_MODEL,   true  },
        { "OR Anthropic Opus",SMOKE_OPENROUTER, NULL,         DSCO_OR_CLAUDE_OPUS_MODEL,     true  },
        { "OR OpenAI",        SMOKE_OPENROUTER, NULL,         "openai/gpt-5.6-sol",          true  },
        { "OR OpenAI o4",     SMOKE_OPENROUTER, NULL,         "openai/o4-mini",              true  },
        { "OR OpenAI OSS",    SMOKE_OPENROUTER, NULL,         "openai/gpt-oss-120b",         true  },
        { "OR xAI",           SMOKE_OPENROUTER, NULL,         "x-ai/grok-4.6",              true  },
        { "OR Google",        SMOKE_OPENROUTER, NULL,         "google/gemini-3.5-flash",     true  },
        { "OR Google Flash",  SMOKE_OPENROUTER, NULL,         "google/gemini-3.1-flash-lite-preview", true },
        { "OR Google 3 Pro",  SMOKE_OPENROUTER, NULL,         "google/gemini-3.1-pro-preview", true },
        { "OR DeepSeek",      SMOKE_OPENROUTER, NULL,         "deepseek/deepseek-chat",      true  },
        { "OR Moonshot",      SMOKE_OPENROUTER, NULL,         "moonshotai/kimi-k2.7-code",   true  },
        { "OR Moonshot HS",   SMOKE_OPENROUTER, NULL,         "moonshotai/kimi-k2.7-code-highspeed", true },
        { "OR Moonshot Think",SMOKE_OPENROUTER, NULL,         "moonshotai/kimi-k2-thinking", true  },
        { "OR Qwen",          SMOKE_OPENROUTER, NULL,         "qwen/qwen3.5-plus-02-15",     true  },
        { "OR Qwen Coder",    SMOKE_OPENROUTER, NULL,         "qwen/qwen3-coder-next",       true  },
        { "OR Mistral",       SMOKE_OPENROUTER, NULL,         "mistralai/mistral-large-2512", true },
        { "OR Codestral",     SMOKE_OPENROUTER, NULL,         "mistralai/codestral-2508",    true  },
        { "OR Cohere",        SMOKE_OPENROUTER, NULL,         "cohere/command-a",            true  },
        { "OR GLM",           SMOKE_OPENROUTER, NULL,         "z-ai/glm-5.2",                true  },
        { "OR Llama",         SMOKE_OPENROUTER, NULL,         "meta-llama/llama-4-maverick", true  },
        { "OR MiniMax",       SMOKE_OPENROUTER, NULL,         "minimax/minimax-m2.5",        true  },
        { "OR Nova",          SMOKE_OPENROUTER, NULL,         "amazon/nova-premier-v1",      true  },
        { "OR Writer",        SMOKE_OPENROUTER, NULL,         "writer/palmyra-x5",           true  },
        { "OR NVIDIA",        SMOKE_OPENROUTER, NULL,         "nvidia/nemotron-3-super-120b-a12b:free", true },
        { "OR Hermes",        SMOKE_OPENROUTER, NULL,         "nousresearch/hermes-4-405b",  true  },
        { "OR StepFun",       SMOKE_OPENROUTER, NULL,         "stepfun/step-3.5-flash",      true  },
        { "OR Mercury",       SMOKE_OPENROUTER, NULL,         "inception/mercury-2",         true  },
        { "OR ERNIE",         SMOKE_OPENROUTER, NULL,         "baidu/ernie-4.5-21b-a3b",     true  },
        { "OR Arcee",         SMOKE_OPENROUTER, NULL,         "arcee-ai/trinity-large-preview:free", true },
        { "OR Xiaomi",        SMOKE_OPENROUTER, NULL,         "xiaomi/mimo-v2-flash",        true  },
        { "OR Aion",          SMOKE_OPENROUTER, NULL,         "aion-labs/aion-2.0",          true  },
        { "OR KwaiPilot",     SMOKE_OPENROUTER, NULL,         "kwaipilot/kat-coder-pro-v2",  true  },
        { "OR Seed",          SMOKE_OPENROUTER, NULL,         "bytedance-seed/seed-2.0-lite", true },
        { NULL, 0, NULL, NULL, false }
    };

    int passed = 0, failed = 0, skipped = 0;
    fprintf(stderr, "\n  \033[1mProvider Smoke%s\033[0m\n",
            full ? " (full)" : "");
    fprintf(stderr, "  %-14s %-10s %-32s %-7s %-6s %s\n",
            "TARGET", "PATH", "MODEL", "STATUS", "TIME", "DETAIL");
    fprintf(stderr, "  %-14s %-10s %-32s %-7s %-6s %s\n",
            "──────", "────", "─────", "──────", "────", "──────");

    for (int i = 0; smoke_cases[i].label; i++) {
        const smoke_case_t *sc = &smoke_cases[i];
        if (sc->full_only && !full) continue;

        smoke_result_t sr = smoke_run_case(self_path, sc, 45);
        const char *path_name = sc->kind == SMOKE_EXECUTOR ? sc->route :
                                sc->kind == SMOKE_NATIVE ? "native" : "openrouter";
        if (sr.skipped) {
            skipped++;
            fprintf(stderr, "  %-14s %-10s %-32.32s %s%-7s%s %-6s %s\n",
                    sc->label, path_name, sc->model,
                    "\033[2m", "skip", "\033[0m", "-",
                    sr.detail);
            continue;
        }

        if (sr.ok) passed++;
        else failed++;

        fprintf(stderr, "  %-14s %-10s %-32.32s %s%-7s%s %5.1fs %s\n",
                sc->label, path_name, sc->model,
                sr.ok ? "\033[32m" : "\033[31m",
                sr.ok ? "ok" : "FAIL",
                "\033[0m",
                sr.elapsed_sec,
                sr.detail);
    }

    fprintf(stderr, "\n  summary: passed=%d failed=%d skipped=%d\n\n",
            passed, failed, skipped);
    return failed == 0 ? 0 : 1;
}

/* Build argv and exec. Never returns on success. */
static void exec_dispatch(const exec_reg_t *e, const char *prompt,
                          const char *model_override, char **extra, int nextra,
                          const char *fallback_api_key) {
    const char *av[64];
    int ac = 0;

    av[ac++] = e->bin;
    if (prompt && e->oneshot_cmd)
        av[ac++] = e->oneshot_cmd;
    else if (!prompt && e->oneshot_cmd)
        { /* interactive codex — no subcmd */ }

    /* Kimi's --prompt takes its text immediately after the flag, so it is
     * appended below after all model/output options. Claude's -p has no such
     * ordering constraint. */
    if (prompt && e->print_flag && strcmp(e->name, "kimi") != 0 &&
        strcmp(e->name, "grok") != 0)
        av[ac++] = e->print_flag;

    /* Kimi's subscription CLI supports structured one-shot output, unlike
     * Claude/Codex's executor contracts. Keep the normal user-facing path
     * plain text while preserving machine-readable output for callers that
     * explicitly pass their own flags after `--`. */
    if (prompt && strcmp(e->name, "kimi") == 0)
        av[ac++] = "--output-format", av[ac++] = "text";

    if (model_override && e->model_flag) {
        av[ac++] = e->model_flag;
        av[ac++] = model_override;
    }

    /* passthrough flags (from -- separator) */
    for (int i = 0; i < nextra && ac < 60; i++)
        av[ac++] = extra[i];

    if (prompt) {
        if (strcmp(e->name, "kimi") == 0) av[ac++] = e->print_flag;
        if (strcmp(e->name, "grok") == 0) av[ac++] = e->print_flag;
        av[ac++] = prompt;
    }

    av[ac] = NULL;
    exec_prepare_env(e, fallback_api_key);
    if (strcmp(e->name, "kimi") == 0) {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char bundled_dir[1024], merged_path[4096];
            snprintf(bundled_dir, sizeof(bundled_dir), "%s/.kimi-code/bin", home);
            if (access(bundled_dir, X_OK) == 0) {
                const char *path = getenv("PATH");
                snprintf(merged_path, sizeof(merged_path), "%s:%s", bundled_dir,
                         path ? path : "");
                setenv("PATH", merged_path, 1);
            }
        }
    }
    execvp(e->bin, (char *const *)av);
    /* only reached on failure */
    perror(e->bin);
}

/* Global provider override — set by -e <native_provider> */
static const char *g_provider_override = NULL;

/* A hosting-provider lane is distinct from a native provider.  The syntax
 * `openrouter:<slug>` keeps OpenRouter as the authenticated transport while
 * pinning the actual inference host through OpenRouter's provider object.
 * Accept endpoint variants such as google-vertex/us-east5, but never a CSV:
 * one CLI lane is one auditable upstream authority. */
static const char *main_openrouter_lane_slug(const char *value) {
    if (!value)
        return NULL;
    const char *slug = NULL;
    if (strncmp(value, "openrouter:", 11) == 0)
        slug = value + 11;
    else if (strncmp(value, "or:", 3) == 0)
        slug = value + 3;
    if (!slug || !slug[0])
        return NULL;
    for (const unsigned char *p = (const unsigned char *)slug; *p; p++) {
        if (!(isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '/'))
            return NULL;
    }
    return slug;
}

static bool main_apply_openrouter_lane(const char *value) {
    const char *slug = main_openrouter_lane_slug(value);
    if (!slug)
        return false;
    setenv("DSCO_OR_PROVIDER_ONLY", slug, 1);
    setenv("DSCO_OR_PROVIDER_ORDER", slug, 1);
    setenv("DSCO_OR_ALLOW_FALLBACKS", "0", 1);
    return true;
}

/* ── Account info helpers ──────────────────────────────────────────── */

/* Extract a JSON string value from raw JSON text without a full parser.
 * Finds "key":"value" and copies value into buf.  Returns true on success. */
static bool acct_json_str(const char *json, const char *key,
                           char *buf, size_t buf_len) {
    if (!json || !key || !buf || buf_len == 0) return false;
    char search[128];
    snprintf(search, sizeof(search), "\"%s\"", key);
    const char *p = strstr(json, search);
    if (!p) return false;
    p += strlen(search);
    while (*p == ' ' || *p == ':') p++;
    if (*p == '"') p++;
    size_t n = 0;
    while (*p && *p != '"' && *p != ',' && *p != '}' && *p != '\n' && n < buf_len - 1)
        buf[n++] = *p++;
    buf[n] = '\0';
    return n > 0;
}

static void show_claude_account_info(void) {
    char sub[128] = "", tier[128] = "";
    if (provider_claude_code_get_account_info(sub, sizeof(sub), tier, sizeof(tier))) {
        if (sub[0])  fprintf(stderr, "  \033[2mplan: %s\033[0m\n", sub);
        if (tier[0]) fprintf(stderr, "  \033[2mtier: %s\033[0m\n", tier);
    }
}

static void show_codex_account_info(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char auth_path[512];
    snprintf(auth_path, sizeof(auth_path), "%s/.codex/auth.json", home);
    FILE *f = fopen(auth_path, "r");
    if (!f) return;
    char *buf = malloc(32768);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, 32767, f);
    fclose(f);
    if (!n) { free(buf); return; }
    buf[n] = '\0';

    char mode[64] = "";
    acct_json_str(buf, "auth_mode", mode, sizeof(mode));
    if (mode[0]) {
        /* humanise: "chatgpt" → "ChatGPT subscription", "api_key" → "API key" */
        const char *label = strcmp(mode, "chatgpt") == 0 ? "ChatGPT subscription"
                          : strcmp(mode, "api_key") == 0 ? "API key"
                          : mode;
        fprintf(stderr, "  \033[2mplan: %s\033[0m\n", label);
    }

    char refresh[64] = "";
    acct_json_str(buf, "last_refresh", refresh, sizeof(refresh));
    if (refresh[0]) {
        /* trim to date portion: 2026-05-13T23:34:54.073420Z → 2026-05-13 */
        char *t = strchr(refresh, 'T');
        if (t) *t = '\0';
        fprintf(stderr, "  \033[2mlast refresh: %s\033[0m\n", refresh);
    }

    free(buf);
}

static int run_status_flow(void) {
    const char *active_provider = main_saved_native_provider(getenv("DSCO_EXEC"));
    const char *active_model = getenv("DSCO_MODEL");
    fprintf(stderr, "\n  \033[1mdsco status\033[0m\n\n");
    fprintf(stderr, "  active native provider: %s (%s)\n\n",
            active_provider && active_provider[0] ? active_provider : DEFAULT_PROVIDER,
            active_model && active_model[0] ? active_model : DEFAULT_MODEL);
    bool anthropic_ready = provider_has_usable_key("anthropic", NULL);
    bool chatgpt_ready = provider_has_usable_key("openai-codex", NULL);
    fprintf(stderr, "  Anthropic Claude: %s\n",
            anthropic_ready ? "credentials available" : "not authenticated");
    if (anthropic_ready) show_claude_account_info();
    fprintf(stderr, "  OpenAI ChatGPT: %s (source: %s)\n",
            chatgpt_ready ? "credentials available" : "not authenticated",
            openai_oauth_source_name());
    if (chatgpt_ready && strcmp(openai_oauth_source_name(), "codex") == 0)
        show_codex_account_info();
    fprintf(stderr, "\n  env file: %s\n\n", dsco_setup_env_path());
    return 0;
}

/* ── Login flow ────────────────────────────────────────────────────── */

static void login_read_key_noecho(char *buf, size_t buf_len) {
    struct termios old, raw;
    bool term_ok = tcgetattr(STDIN_FILENO, &old) == 0;
    if (term_ok) {
        raw = old;
        raw.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    if (fgets(buf, (int)buf_len, stdin)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = '\0';
    } else {
        buf[0] = '\0';
    }
    if (term_ok) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old);
        fprintf(stderr, "\n");
    }
}

static char *login_trim(char *s) {
    if (!s) return s;
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = '\0';
    return s;
}

static int run_login_flow(void) {
    bool claude_auth = provider_has_usable_key("anthropic", NULL);
    bool codex_auth = provider_has_usable_key("openai-codex", NULL);
    fprintf(stderr, "\n  \033[1mdsco login\033[0m — connect a native provider\n\n");
    fprintf(stderr, "  [1] Anthropic Claude  %s\n", claude_auth ? "● credentials available" : "○ sign in required");
    fprintf(stderr, "  [2] OpenAI ChatGPT    %s\n", codex_auth ? "● credentials available" : "○ sign in required");
    fprintf(stderr, "  [q] Quit\n\n> ");
    fflush(stderr);
    char line[128];
    if (!fgets(line, sizeof(line), stdin)) return 0;
    if (line[0] == 'q' || line[0] == 'Q' || line[0] == '\n' || line[0] == '\r') return 0;
    bool anthropic = line[0] == '1';
    if (!anthropic && line[0] != '2') {
        fprintf(stderr, "\n  Unknown choice.\n");
        return 1;
    }
    const char *pname = anthropic ? "anthropic" : "openai-codex";
    const char *penvkey = anthropic ? "ANTHROPIC_API_KEY" : "OPENAI_API_KEY";
    bool ready = anthropic ? claude_auth : codex_auth;
    if (!ready) {
        if (anthropic)
            fprintf(stderr, "\n  [a] Import existing Claude subscription credentials into DSCO\n");
        else
            fprintf(stderr, "\n  [a] Sign in with ChatGPT in your browser\n");
        fprintf(stderr, "  [k] Enter %s\n  [c] Cancel\n\n> ", penvkey);
        fflush(stderr);
        if (!fgets(line, sizeof(line), stdin)) return 0;
        if (line[0] == 'c' || line[0] == 'C') return 0;
        if (line[0] == 'a' || line[0] == 'A') {
            ready = anthropic ? provider_claude_code_import_credentials()
                              : openai_oauth_login() == 0;
            if (!ready) {
                fprintf(stderr, anthropic
                        ? "\n  No usable Claude subscription credential could be imported.\n"
                          "  DSCO can also connect directly with ANTHROPIC_API_KEY.\n"
                        : "\n  ChatGPT sign-in did not complete. Run dsco login to retry.\n");
                return 1;
            }
        } else if (line[0] == 'k' || line[0] == 'K') {
            fprintf(stderr, "\n  Enter %s: ", penvkey);
            fflush(stderr);
            char key_buf[4096] = {0};
            login_read_key_noecho(key_buf, sizeof(key_buf));
            char *trimmed = login_trim(key_buf);
            if (!trimmed[0]) return 1;
            setenv(penvkey, trimmed, 1);
            dsco_setup_set_key(penvkey, trimmed);
            memset(key_buf, 0, sizeof(key_buf));
            /* API credentials select the API product, not ChatGPT OAuth. */
            if (!anthropic) pname = "openai";
        } else {
            fprintf(stderr, "\n  Unknown choice.\n");
            return 1;
        }
    }
    const char *pmodel = strcmp(pname, "openai-codex") == 0
                            ? DEFAULT_MODEL : provider_primary_model_for(pname, true);
    if (!pmodel || !pmodel[0]) pmodel = anthropic ? DSCO_CLAUDE_SONNET_MODEL : DEFAULT_MODEL;
    setenv("DSCO_EXEC", pname, 1);
    setenv("DSCO_MODEL", pmodel, 1);
    dsco_setup_set_key("DSCO_EXEC", pname);
    dsco_setup_set_key("DSCO_MODEL", pmodel);
    fprintf(stderr, "\n  \033[32m✓\033[0m Active native provider: %s (%s)\n"
                    "  Saved to %s\n\n  Run dsco -i to start chatting.\n\n",
            pname, pmodel, dsco_setup_env_path());
    return 0;
}

static void command_cli_print_record(const command_record_t *rec) {
    if (!rec) return;
    printf("id=%s\n", rec->id);
    printf("kind=%s\n", rec->kind);
    printf("status=%s\n", command_plane_status_name(rec->status));
    printf("attempt_count=%d\n", rec->attempt_count);
    printf("created_at=%lld\n", (long long)rec->created_at_unix);
    printf("updated_at=%lld\n", (long long)rec->updated_at_unix);
    if (rec->idempotency_key[0]) printf("idempotency_key=%s\n", rec->idempotency_key);
    if (rec->request_hash[0]) printf("request_hash=%s\n", rec->request_hash);
    if (rec->result_json[0]) printf("result_json=%s\n", rec->result_json);
    if (rec->error[0]) printf("error=%s\n", rec->error);
}

static void command_cli_usage(FILE *out, const char *prog) {
    fprintf(out,
            "Usage:\n"
            "  %s command begin <kind> [idempotency_key] [request_hash]\n"
            "  %s command get <command_id>\n"
            "  %s command get-key <idempotency_key>\n"
            "  %s command complete <command_id> [result_json]\n"
            "  %s command fail <command_id> [error]\n",
            prog, prog, prog, prog, prog);
}

static int command_cli(int argc, char **argv) {
    if (argc < 3 || strcmp(argv[2], "-h") == 0 || strcmp(argv[2], "--help") == 0) {
        command_cli_usage(argc < 3 ? stderr : stdout, argv[0]);
        return argc < 3 ? 1 : 0;
    }

    command_plane_t cp;
    if (command_plane_open(&cp, NULL) != COMMAND_PLANE_OK) {
        fprintf(stderr, "error: failed to open command plane\n");
        return 1;
    }

    int rc = 0;
    const char *sub = argv[2];
    if (strcmp(sub, "begin") == 0) {
        if (argc < 4) {
            command_cli_usage(stderr, argv[0]);
            rc = 1;
            goto out;
        }
        command_record_t rec;
        command_plane_begin_t brc = command_plane_begin(&cp, &rec, argv[3], argc >= 5 ? argv[4] : NULL, argc >= 6 ? argv[5] : NULL);
        if (brc == COMMAND_PLANE_BEGIN_ERROR) {
            fprintf(stderr, "error: command begin failed\n");
            rc = 1;
            goto out;
        }
        if (brc == COMMAND_PLANE_BEGIN_CONFLICT) {
            fprintf(stderr, "error: idempotency conflict\n");
            command_cli_print_record(&rec);
            rc = 2;
            goto out;
        }
        printf("begin=%s\n", brc == COMMAND_PLANE_BEGIN_REPLAY ? "replay" : "new");
        command_cli_print_record(&rec);
    } else if (strcmp(sub, "get") == 0 || strcmp(sub, "get-key") == 0) {
        if (argc < 4) {
            command_cli_usage(stderr, argv[0]);
            rc = 1;
            goto out;
        }
        command_record_t rec;
        int grc = strcmp(sub, "get") == 0 ? command_plane_get_by_id(&cp, argv[3], &rec)
                                          : command_plane_get_by_idempotency_key(&cp, argv[3], &rec);
        if (grc == COMMAND_PLANE_NOT_FOUND) {
            fprintf(stderr, "error: command not found\n");
            rc = 1;
            goto out;
        }
        if (grc != COMMAND_PLANE_OK) {
            fprintf(stderr, "error: command lookup failed\n");
            rc = 1;
            goto out;
        }
        command_cli_print_record(&rec);
    } else if (strcmp(sub, "complete") == 0 || strcmp(sub, "fail") == 0) {
        if (argc < 4) {
            command_cli_usage(stderr, argv[0]);
            rc = 1;
            goto out;
        }
        int urc = strcmp(sub, "complete") == 0 ? command_plane_complete(&cp, argv[3], argc >= 5 ? argv[4] : "{}")
                                                : command_plane_fail(&cp, argv[3], argc >= 5 ? argv[4] : "failed");
        if (urc == COMMAND_PLANE_NOT_FOUND) {
            fprintf(stderr, "error: command not found\n");
            rc = 1;
            goto out;
        }
        if (urc != COMMAND_PLANE_OK) {
            fprintf(stderr, "error: command update failed\n");
            rc = 1;
            goto out;
        }
        command_record_t rec;
        if (command_plane_get_by_id(&cp, argv[3], &rec) == COMMAND_PLANE_OK)
            command_cli_print_record(&rec);
        else
            printf("ok\n");
    } else {
        command_cli_usage(stderr, argv[0]);
        rc = 1;
    }

out:
    command_plane_close(&cp);
    return rc;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "dsco v%s — local-first agentic C runtime (streaming + prompt caching)\n"
        "\n"
        "Usage: %s [options] [prompt]\n"
        "       %s login          Choose Claude Code or ChatGPT Codex backend\n"
        "       %s status         Show auth state and account info for all backends\n"
        "       %s auth lanes     Inventory product/account/transport/billing lanes as JSON\n"
        "       %s auth login grok[@PROFILE]|kimi[@PROFILE]  Isolated device OAuth\n"
        "       %s config [show|init|validate|ingest|explain|metadata]  DSCO Config Registry\n"
        "       %s command <begin|get|get-key|complete|fail> ...  Durable command plane\n"
        "       %s agents <create|list|status|tui|watch|send|inbox|sent|bus|db> ...  Durable agent mailboxes\n"
        "       %s swarmd <start|status|collect|abort> ...         Detached durable swarm supervisor\n"
        "       %s bus <pub|recv|tail> ...  Durable topic bus\n"
        "       dsco trace-kg export <chronicle.sqlite> [session-id]  Evidence graph JSONL\n"
        "       %s autoresearch <start|status|stop> ...  Bounded background experiment loops\n"
        "       %s acp serve                         Agent Client Protocol stdio adapter\n"
        "       %s interop <status|manifest|run|mcp-config|acp-command>  Agent-system bridge\n"
        "\n"
        "Options:\n"
        "  -m, --model MODEL      Model name (default: %s)\n"
        "  -p, --prompt PROMPT    One-shot prompt; use for text that starts with '-'\n"
        "  --effort LEVEL         Reasoning effort: auto|none|minimal|low|medium|high|xhigh|max (default: " DEFAULT_EFFORT ")\n"
        "  -k KEY      API key, or ENV=KEY / ENV KEY (default: provider env for selected model)\n"
        "  --profile full|lite|worker  Runtime startup profile (default: full)\n"
        "  --env-file PATH       Load this DSCO env file before provider/MCP setup\n"
        "  --mcp-server NAME     Load only this MCP server (comma list ok; env: DSCO_MCP_SERVER)\n"
        "  --login                Interactive backend login (Claude Code / Codex)\n"
        "  --setup                Save detected API keys/tokens into dsco env file\n"
        "  --setup-force          Overwrite existing saved values from current env\n"
        "  --setup-report         Show masked setup/config status\n"
        "  --workspace-bootstrap  Create claw workspace files under ~/.dsco/workspace\n"
        "  --workspace-status     Show claw workspace status\n"
        "  --timeline-server        Run local timeline web server\n"
        "  --timeline-port PORT     Timeline webserver port (default: 8421)\n"
        "  --timeline-instance ID   Filter timeline to one instance ID\n"
        "  -O, --orchestrate      Orchestrator mode: Luna routes to specialist workers\n"
        "  -M, --worker-model M   Worker model for orchestrate mode (default: gpt-6-astra)\n"
        "  --luna-astra           Pin Luna (xhigh) as root and Astra as native sub-agents\n"
        "  --provider-fabric      Run prompt through native cross-provider worker fabric (default mode: race)\n"
        "  account signup|login   Enroll through auth.distributed.systems (separate from model login)\n"
        "  account status|logout Inspect or revoke the first-party account credential\n"
        "  --subscription-lanes   List configured tier-1 native subscription transports as JSON\n"
        "  --subscription-bench   Benchmark subscription TTFT/latency/throughput in-process as JSON\n"
        "  --subscription-bench-rounds N       Repeated benchmark waves (default: 1, max: 20)\n"
        "  --subscription-bench-concurrency N  Concurrent requests per lane/wave (default: 1, max: 16)\n"
        "  --subscription-bench-max-tokens N   Requested output cap where supported (default: 64)\n"
        "  --fabric-mode MODE     provider_fabric mode: race|spawn|collect|society\n"
        "  --machine-society      Cross-provider, multi-round public-board deliberation\n"
        "  --fabric-max-agents N  Cap provider_fabric worker processes\n"
        "  --fabric-replicas N    Replicas per non-Fugu provider lane\n"
        "  --fugu-replicas N      Replicas for Sakana Fugu lane\n"
        "  --fabric-timeout N     Seconds to wait in provider_fabric race/collect mode\n"
        "  --society-rounds N     Deliberation rounds for --machine-society (default: 2, max: 4)\n"
        "  --society-time-budget N  Hard whole-society deadline in seconds\n"
        "  --society-budget-usd N   Hard metered-dollar admission budget (subscriptions shown separately)\n"
        "  --society-member-turns N Hard tool-turn ceiling per member (default: 4)\n"
        "  --society-chair-turns N  Hard governed-tool chair turn ceiling (default: 2)\n"
        "  --society-min-rounds N   Minimum rounds before adaptive VOI stopping (default: 1)\n"
        "  --society-quorum N       Valid independent briefs needed per round (default: 2)\n"
        "  --society-chair-reserve N  Seconds reserved for final chair synthesis\n"
        "  --society-quorum-grace N Seconds to wait for late briefs after quorum (default: 2)\n"
        "  --society-reserve-multiplier N  High-side metered-cost guard (default: 1.5)\n"
        "  --society-fixed-rounds   Disable adaptive value-of-information stopping\n"
        "  --fabric-fugu-model M  Sakana model for provider_fabric (default: fugu-ultra)\n"
        "  --fabric-include-metered  Include metered overflow lanes in provider_fabric\n"
        "  --topology NAME        Run/select an agent topology\n"
        "  --topology-auto        Auto-pick a topology for the task\n"
        "  --topology-list        List available topologies\n"
        "  --ui [PORT]            Launch web UI (default port: 3141)\n"
        "  -i, --interactive      Start an interactive REPL (no prompt required) [baked-in default in a TTY]\n"
        "  --worldsim            Enter a standalone fictional 2026 terminal (no real shell, tools, or network)\n"
        "  --native               Request the native pixel workstation on a Kitty-compatible terminal\n"
        "  --tui                  Force the established terminal TUI\n"
        "  --hands-free           Start local native voice in the same interactive agent (Ctrl+O toggles)\n"
        "  --compositor-parity [DIR]  Emit deterministic ANSI/native parity artifacts and density metrics\n"
        "  --compositor-stream-bench [CHUNKS]  Run a deterministic live native streaming benchmark\n"
        "  --autonomous           No routine approval prompts; trusted tier; critical gates still fail closed [baked-in default]\n"
        "  --sandboxed            Untrusted tier: route exec tools through sandbox_run, block writes/network/control-plane\n"
        "  --systems-agent        UNGOVERNED control arm (gov model=none) + native networking hooks: mesh P2P/DHT/TLS up, fleet fanout enabled\n"
        "  --dev                   Development posture: audit governance (record would-blocks; enforce immune vetoes only)\n"
        "  runtime status|gov|power|bench  Native runtime control-plane introspection and microbenchmarks\n"
        "  prompt-branch                 Versioned prompt content; one JSON request on stdin (offline)\n"
        "  eval run SUITE --out DIR      Grade a JSON eval suite offline; writes DIR/results.json\n"
        "  surface ACTION [JSON]          Control an owned Kitty workspace (surface --help)\n"
        "  buffer ACTION [JSON]           Keep named buffers and open terminal views (buffer --help)\n"
        "  ide [PROJECT]                  Open integrated terminal coding workspace (ide --help)\n"
        "  --gov-model MODEL      Governance model: none|minimal|audit|standard|paranoid (see `governance experiment`)\n"
        "  --approval-mode MODE   ask|strict|never (never skips routine prompts)\n"
        "  --trust-tier TIER      standard|trusted|untrusted tool permission tier\n"
        "  --local                Use LM Studio locally (default model: liquid/lfm2.5-1.2b)\n"
        "  --ollama               Use local Ollama (default model: llama3.2)\n"
        "  --pull-and-use MODEL   Pull an Ollama model, then use it locally\n"
        "  -e, --exec BACKEND    Execute via CLI/provider (claude, codex, kimi, auto, smart, list, bench, bench-tools, smoke, smoke-full, <provider>)\n"
        "  --provider NAME       Force a native provider (default: " DEFAULT_PROVIDER "; also anthropic, openai, openrouter, ...)\n"
        "                        Use openrouter:<host-slug> for a provider-pinned OpenRouter lane with fallbacks disabled\n"
        "  --route-explain [MODEL]  Explain provider/model routing without streaming\n"
        "  --jev-route TASK       Jev native model recommendation (no completion); sends TASK only\n"
        "  --structured-schema-json  Print strict structured-process response schema\n"
        "  --structured-plan-json PROMPT  Synthesize a bounded process JSON locally\n"
        "  --structured-plan-tree PROMPT  Synthesize and render plan/step/atom tree\n"
        "  --structured-plan-run PROMPT   Synthesize, execute, and render the plan with real results\n"
        "  --                    Pass remaining args to executor (after -e)\n"
        "  -C, --cheap            Cheap mode: 5 core tools + discover/load (env: DSCO_CHEAP=1)\n"
        "  --version              Print version and build info\n"
        "  -h          Show this help\n"
        "\n"
        "Prompt mode:      %s 'write a hello world in C and compile it'\n"
        "Interactive:      %s -i     (or just %s when run in a terminal)\n"
        "\n"
        "Environment:\n"
        "  ANTHROPIC_API_KEY   Anthropic API key (Claude Code OAuth is auto-detected when available)\n"
        "  OPENROUTER_API_KEY  OpenRouter API key for namespaced org/model IDs\n"
        "  FUGU_API_KEY        Sakana/Fugu API key (SAKANA_API_KEY also accepted)\n"
        "  ABLITERATION_API_KEY Abliteration.ai key (ABLIT_KEY also accepted)\n"
        "  DSCO_ABLITERATION_PARAMS  JSON object of provider Chat request controls\n"
        "  DSCO_ABLITERATION_API     chat (default), responses, or anthropic\n"
        "  DSCO_ABLITERATION_CACHE_RETENTION  in_memory or 24h (default)\n"
        "  DSCO_MODEL          Default model override\n"
        "  DSCO_SWARM_MODEL    Native swarm child model override (default: gpt-6-astra)\n"
        "  DSCO_PROFILE        Runtime startup profile when full/lite/worker\n"
        "  DSCO_ENV_FILE       Override setup env file path\n"
        "  DSCO_BASELINE_DB    Override sqlite baseline path\n"
        "  DSCO_EXEC           Default native provider (runtime default: " DEFAULT_PROVIDER ")\n"
        "  DSCO_EFFORT         Reasoning effort override (default: " DEFAULT_EFFORT "; auto restores provider default)\n"
        "  DSCO_PIXEL_TUI      auto (default): native on interactive Kitty graphics hosts; 1 requests native; 0 forces ANSI TUI\n"
        "  DSCO_PIXEL_TUI_ZOOM Display zoom: auto or any positive multiplier (e.g. 0.05); live /zoom +/-\n"
        "  DSCO_PIXEL_TUI_PERF Native frame/queue percentile telemetry (1 or an absolute JSONL path)\n"
        "  DSCO_COMPOSITOR_BENCH_INTERVAL_US  Token interval for --compositor-stream-bench (default: 2000)\n"
        "  DSCO_OPENAI_PARAMS  JSON object of compatible Chat Completions request parameters\n"
        "  DSCO_PARALLEL_TOOL_CALLS  Hosted OpenAI-compatible parallel tool calls (default on; 0 disables)\n"
        "  DSCO_BUDGET         Session cost budget in dollars (0=unlimited)\n"
        "  DSCO_GOAL           Start this objective immediately in two-queue autonomous mode\n"
        "  DSCO_AUTO_GOAL      1 forces or 0 disables automatic goals for action prompts\n"
        "  DSCO_GOAL_TOKEN_BUDGET  Token ceiling for the active goal (supports k/m suffixes)\n"
        "  DSCO_GOAL_MAX_TURNS Request ceiling per autonomous segment (default: 32)\n"
        "  DSCO_GOAL_NO_AUTORUN  Keep a loaded goal active without starting its next step\n"
        "  DSCO_DAILY_BUDGET   Daily cost budget in dollars (0=unlimited)\n",
        DSCO_VERSION, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog,
        DEFAULT_MODEL, prog, prog, prog);
}

static void print_topology_list(void) {
    int count = 0;
    const topology_t *tops = topology_registry(&count);
    printf("Available topologies (%d):\n", count);
    for (int i = 0; i < count; i++) {
        printf("  T%02d %-18s %-12s agents=%d latency=%.1fx\n",
               tops[i].id, tops[i].name, topo_category_label(tops[i].category),
               tops[i].total_agents, tops[i].est_latency_mult);
    }
}

static void print_topology_show(const char *name) {
    topology_registry_init();
    if (!name || !name[0]) {
        /* Show all topologies with tree diagrams */
        int count = 0;
        const topology_t *tops = topology_registry(&count);
        for (int i = 0; i < count; i++) {
            char buf[4096];
            topology_render_ascii(&tops[i], buf, sizeof(buf));
            printf("%s\n", buf);
        }
        return;
    }
    const topology_t *t = topology_find(name);
    if (!t) {
        fprintf(stderr, "error: topology '%s' not found\n", name);
        return;
    }
    char buf[4096];
    topology_render_ascii(t, buf, sizeof(buf));
    printf("%s\n%s\n", t->description, buf);
}

static int run_oneshot_topology(const char *api_key, const char *model,
                                const char *topology_name, bool topology_auto,
                                const char *prompt) {
    topology_plan_t plan;
    if (!topology_plan_build(topology_name, topology_auto, prompt, &plan)) {
        fprintf(stderr, "error: topology not found\n");
        return 1;
    }

    char *result = safe_malloc(MAX_RESPONSE_SIZE);
    topology_run_stats_t stats;
    bool ok = topology_plan_run(&plan, api_key, model, prompt, result, MAX_RESPONSE_SIZE, &stats);
    md_reset(&s_oneshot_md);
    md_feed_str(&s_oneshot_md, result);
    md_flush(&s_oneshot_md);
    printf("\n");
    fprintf(stderr, "  %stopology:%s %s  %sagents:%s %d  %siterations:%s %d  %sest:$%.4f%s\n",
            TUI_DIM, TUI_RESET, plan.topology.name,
            TUI_DIM, TUI_RESET, stats.agents_spawned,
            TUI_DIM, TUI_RESET, stats.iterations,
            TUI_BCYAN, stats.est_cost_usd, TUI_RESET);
    if (plan.rationale[0]) {
        fprintf(stderr, "  %splan:%s %s\n", TUI_DIM, TUI_RESET, plan.rationale);
    }
    baseline_log("swarm", ok ? "topology_run" : "topology_run_failed", plan.topology.name, NULL);
    free(result);
    return ok ? 0 : 1;
}

/* One-shot mode: simple print callbacks */
static void main_chronicle_attempt_begin(const char *source, const char *provider,
                                         const char *model, const char *request,
                                         char trace_id[37], char span_id[37]) {
    trace_id[0] = span_id[0] = '\0';
    if (!chronicle_ready()) return;
    chronicle_new_id(trace_id, 37);
    jbuf_t label; jbuf_init(&label, 96);
    jbuf_append(&label, "{\"source\":"); jbuf_append_json_str(&label, source);
    jbuf_append(&label, "}");
    bool started = chronicle_span_begin(trace_id, NULL, "llm", "provider_attempt",
                                         label.data, span_id);
    jbuf_free(&label);
    if (!started || !chronicle_llm_request(trace_id, span_id, provider, model,
                                           request, (int)(request ? strlen(request) / 4 : 0)))
        fprintf(stderr, "warning: Chronicle request recording failed\n");
}

static void main_chronicle_attempt_end(const char *span_id, bool ok) {
    if (span_id && span_id[0] && !chronicle_span_end(span_id, ok ? "ok" : "error", NULL))
        fprintf(stderr, "warning: Chronicle attempt closing failed\n");
}

static void oneshot_text_cb(const char *text, void *ctx) {
    (void)ctx;
    TRACE_DEBUG("text_cb len=%zu first16=%.16s", strlen(text), text);
    if (s_oneshot_hold_text) return;
    /* Exact-output probes must retain XML tags and Markdown verbatim. */
    if (main_env_truthy(getenv("DSCO_ONESHOT_RAW_OUTPUT"))) {
        fputs(text, stdout);
        fflush(stdout);
        return;
    }
    md_feed_str(&s_oneshot_md, text);
    fflush(stdout);
}

static void oneshot_tool_cb(const char *name, const char *id, void *ctx) {
    (void)id; (void)ctx;
    const char *tool_name = (name && name[0]) ? name : "tool";
    /* Powerline-style tool announce for oneshot mode */
    {
        tui_tool_type_t tt = tui_classify_tool(tool_name);
        tui_rgb_t rgb = tui_tool_rgb(tt);
        const tui_glyphs_t *gl = tui_glyph();
        const char *icon = (gl && gl->icon_lightning && gl->icon_lightning[0])
                               ? gl->icon_lightning
                               : ">";
        const char *pl_right = (gl && gl->pl_right) ? gl->pl_right : "";
        bool use_pl = isatty(STDERR_FILENO) && tui_detect_color_level() >= TUI_COLOR_256;
        if (use_pl && pl_right[0]) {
            int r = (int)(rgb.r * 0.55), g2 = (int)(rgb.g * 0.55), b = (int)(rgb.b * 0.55);
            fprintf(stderr, "\033[48;2;%d;%d;%dm\033[38;2;220;220;220m %s %s \033[0m"
                            "\033[38;2;%d;%d;%dm%s\033[0m\n",
                    r, g2, b, icon, tool_name, r, g2, b, pl_right);
        } else {
            fprintf(stderr, "\033[2m\033[36m► %s\033[0m\n", tool_name);
        }
    }
    fflush(stderr);
    baseline_log("tool", tool_name, "tool_use started", NULL);
}

static void oneshot_tool_arg_delta_cb(const char *name, const char *id,
                                      const char *delta, void *ctx) {
    (void)name; (void)id; (void)ctx;
    if (!delta || !delta[0])
        return;
    if (!isatty(STDERR_FILENO) &&
        !main_env_truthy(getenv("DSCO_STREAM_TOOL_ARG_DELTAS")))
        return;
    fprintf(stderr, "\033[2m ⋯ %s\033[0m", delta);
    fflush(stderr);
}

static void oneshot_thinking_cb(const char *text, void *ctx) {
    static bool space_pending = false;
    static bool visible_started = false;
    (void)ctx;
    if (!text || !text[0])
        return;
    if (!isatty(STDERR_FILENO) &&
        !main_env_truthy(getenv("DSCO_STREAM_THINKING")))
        return;

    /* Reasoning deltas are provider-native prose, not terminal records.
     * Some Responses/OpenAI-compatible lanes emit soft-wraps or a newline per
     * short token fragment. Never forward those hard breaks to the terminal:
     * retain a single separator between visible fragments while leaving the
     * accumulated reasoning untouched for replay/telemetry. */
    fprintf(stderr, "\033[2m");
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (isspace(*p)) {
            if (visible_started)
                space_pending = true;
            continue;
        }
        if (space_pending) {
            fputc(' ', stderr);
            space_pending = false;
        }
        fputc((int)*p, stderr);
        visible_started = true;
    }
    fprintf(stderr, "\033[0m");
    fflush(stderr);
}

static void json_print_escaped(FILE *out, const char *s) {
    if (!out) out = stdout;
    if (!s) return;
    const char *run = s;
    const char *p = s;
    for (; *p; p++) {
        if ((unsigned char)*p >= 0x20 && *p != '"' && *p != '\\')
            continue;
        /* Write ordinary text in spans instead of taking the stdio lock for
         * every byte in a tool result or catalog description. */
        if (p > run) fwrite(run, 1, (size_t)(p - run), out);
        if (*p == '"')       fputs("\\\"", out);
        else if (*p == '\\') fputs("\\\\", out);
        else if (*p == '\n') fputs("\\n", out);
        else if (*p == '\r') fputs("\\r", out);
        else if (*p == '\t') fputs("\\t", out);
        else                fprintf(out, "\\u%04x", (unsigned char)*p);
        run = p + 1;
    }
    if (p > run) fwrite(run, 1, (size_t)(p - run), out);
}

static void codex_model_json_cb(const codex_model_view_t *m, void *ud);

static void print_models_json(void) {
    printf("[");
    int emitted = 0;
    for (int j = 0; MODEL_REGISTRY[j].alias; j++) {
        const model_info_t *m = &MODEL_REGISTRY[j];
        if (emitted++ > 0) printf(",");
        printf("{\"alias\":\"%s\",\"model_id\":\"%s\","
               "\"context_window\":%d,\"max_output\":%d,"
               "\"input_price\":%.2f,\"output_price\":%.2f,"
               "\"cache_read_price\":%.2f,\"cache_write_price\":%.2f,"
               "\"supports_thinking\":%d}",
               m->alias, m->model_id, m->context_window, m->max_output,
               m->input_price, m->output_price,
               m->cache_read_price, m->cache_write_price,
               m->supports_thinking);
    }
    if (codex_cache_count() <= 0)
        (void)codex_cache_load_sync();
    codex_cache_foreach(codex_model_json_cb, &emitted);
    printf("]\n");
}

/* ── OpenRouter catalog listing (indexed via openrouter_cache) ─────────── */

static void or_model_json_cb(const or_model_view_t *m, void *ud) {
    int *n = ud;
    if ((*n)++ > 0) printf(",");
    printf("{\"id\":\"%s\",\"name\":\"", m->id);
    json_print_escaped(stdout, m->name ? m->name : "");
    printf("\",\"org\":\"%s\","
           "\"context_window\":%d,\"max_output\":%d,"
           "\"input_price\":%.4f,\"output_price\":%.4f,"
           "\"cache_read_price\":%.4f,\"cache_write_price\":%.4f,"
           "\"supports_thinking\":%d,\"multimodal\":%d,\"created\":%ld}",
           m->org ? m->org : "", m->context_window, m->max_output,
           m->input_price, m->output_price,
           m->cache_read_price, m->cache_write_price,
           m->supports_thinking, m->multimodal, m->created);
}

static void or_model_text_cb(const or_model_view_t *m, void *ud) {
    (void)ud;
    printf("%-44s %9d  $%7.3f/$%-7.3f  %s%s  %s\n",
           m->id, m->context_window, m->input_price, m->output_price,
           m->supports_thinking ? "R" : "-",
           m->multimodal ? "M" : "-",
           m->name ? m->name : "");
}

static void codex_model_json_cb(const codex_model_view_t *m, void *ud) {
    int *n = ud;
    if (n && (*n)++ > 0)
        printf(",");
    printf("{\"alias\":\"");
    json_print_escaped(stdout, m->slug ? m->slug : "");
    printf("\",\"model_id\":\"");
    json_print_escaped(stdout, m->slug ? m->slug : "");
    printf("\",\"provider\":\"openai-codex\","
           "\"display_name\":\"");
    json_print_escaped(stdout, m->display_name ? m->display_name : "");
    printf("\",\"context_window\":%d,\"max_output\":%d,"
           "\"input_price\":%.2f,\"output_price\":%.2f,"
           "\"cache_read_price\":%.2f,\"cache_write_price\":%.2f,"
           "\"supports_thinking\":%d,"
           "\"default_reasoning_level\":\"",
           m->context_window, 32768, 0.0, 0.0, 0.0, 0.0,
           m->supports_thinking);
    json_print_escaped(stdout, m->default_reasoning_level ? m->default_reasoning_level : "");
    printf("\",\"supported_in_api\":%d,\"visibility\":\"",
           m->supported_in_api);
    json_print_escaped(stdout, m->visibility ? m->visibility : "");
    printf("\"}");
}

static void codex_model_text_cb(const codex_model_view_t *m, void *ud) {
    (void)ud;
    printf("%-28s %9d  %s  %-6s  %s\n",
           m->slug ? m->slug : "",
           m->context_window,
           m->supported_in_api ? "api" : "cli",
           m->default_reasoning_level ? m->default_reasoning_level : "-",
           m->display_name ? m->display_name : "");
}

static int print_codex_models(bool json) {
    int n = codex_cache_load_sync();
    if (n <= 0) {
        if (json) printf("[]\n");
        else fprintf(stderr, "codex: catalog unavailable (codex CLI missing and no disk cache)\n");
        return n > 0 ? 0 : 1;
    }
    if (json) {
        int count = 0;
        printf("[");
        codex_cache_foreach(codex_model_json_cb, &count);
        printf("]\n");
    } else {
        fprintf(stderr, "# %d Codex models indexed (api=usable via ChatGPT backend)\n", n);
        codex_cache_foreach(codex_model_text_cb, NULL);
    }
    return 0;
}

/* ── Routing intelligence demo (task-based + dynamic failover) ─────────── */

static int print_route(const char *arg) {
    /* Ensure the catalog is loaded so catalog-driven routes resolve. */
    int n = openrouter_cache_load_sync();
    if (n <= 0)
        fprintf(stderr, "route: catalog unavailable (offline, no disk cache) — "
                        "meta-model routes still work\n");

    struct { const char *name; dsco_task_type_t t; const char *why; } tasks[] = {
        {"general",  DSCO_TASK_GENERAL,  "openrouter/auto meta-router"},
        {"code",     DSCO_TASK_CODE,     "pareto-code quality-ranked router"},
        {"complex",  DSCO_TASK_COMPLEX,  "fusion multi-model deliberation"},
        {"subagent", DSCO_TASK_SUBAGENT, "free agentic model for swarm workers"},
        {"free",     DSCO_TASK_FREE,     "free tier"},
        {"cheap",    DSCO_TASK_CHEAP,    "cheapest tool-capable in catalog"},
        {"long-ctx", DSCO_TASK_LONG_CTX, "largest-context tool-capable"},
        {"premium",  DSCO_TASK_PREMIUM,  "highest-quality tool-capable"},
    };
    int ntasks = (int)(sizeof(tasks) / sizeof(tasks[0]));

    if (arg && arg[0]) {
        for (int i = 0; i < ntasks; i++) {
            if (strcmp(arg, tasks[i].name) == 0) {
                const char *m = dsco_route_by_task(tasks[i].t);
                printf("%s\n", m ? m : "(no route)");
                return 0;
            }
        }
        /* Treat arg as a failed-model slug and show the dynamic failover chain. */
        char chain[8][128];
        int c = dsco_route_failover_dynamic(arg, chain, 8);
        if (c <= 0) {
            fprintf(stderr, "route: no failover candidates for '%s'\n", arg);
            return 1;
        }
        fprintf(stderr, "# dynamic failover chain for '%s' (price-ascending):\n", arg);
        for (int i = 0; i < c; i++)
            printf("%s\n", chain[i]);
        return 0;
    }

    fprintf(stderr, "# task-based routing (override with DSCO_ROUTE_* / DSCO_SWARM_*):\n");
    for (int i = 0; i < ntasks; i++) {
        const char *m = dsco_route_by_task(tasks[i].t);
        printf("%-9s -> %-44s  (%s)\n", tasks[i].name, m ? m : "(none)", tasks[i].why);
    }
    return 0;
}

static int print_or_models(bool json) {
    int n = openrouter_cache_load_sync();
    if (n <= 0) {
        if (json) printf("[]\n");
        else fprintf(stderr, "openrouter: catalog unavailable (offline and no disk cache)\n");
        return n > 0 ? 0 : 1;
    }
    if (json) {
        int count = 0;
        printf("[");
        openrouter_cache_foreach(or_model_json_cb, &count);
        printf("]\n");
    } else {
        fprintf(stderr, "# %d OpenRouter models indexed (R=reasoning, M=multimodal)\n", n);
        openrouter_cache_foreach(or_model_text_cb, NULL);
    }
    return 0;
}

static void print_tools_json_fast(dsco_profile_t profile, int argc, char **argv) {
    if (profile == DSCO_PROFILE_LITE)
        tools_init_profile(TOOLS_CORE);
    else
        tools_init_local_only();
    perf_mark("tools registry ready");

    /* Keep the default introspection path fast, but honor an explicit MCP
     * selector.  Previously `--mcp-server NAME --tools-json` returned only
     * built-ins because this fast path exited before agent.c initialized MCP.
     * Explicit selection is an operator request for live discovery, so load
     * the saved environment and merge that server's tools into the JSON. */
    mcp_registry_t *mcp_reg = NULL;
    /* An inherited session selector must not turn local introspection into a
     * network operation. Only a selector written on this command line means
     * "include live MCP tools"; persistent/headless attachment has its own
     * explicit DSCO_MCP_HEADLESS gate. */
    const char *mcp_selector = NULL;
    (void)main_argv_has_value(argc, argv, "--mcp-server", &mcp_selector);
    if (!mcp_selector)
        (void)main_argv_has_value(argc, argv, "--mcp-servers", &mcp_selector);
    if (mcp_selector && mcp_selector[0]) {
        dsco_setup_load_saved_env();
        mcp_reg = calloc(1, sizeof(*mcp_reg));
        if (mcp_reg) {
            mcp_cancel_reset();
            mcp_set_silent(getenv("DSCO_MCP_DEBUG") == NULL);
            (void)mcp_init(mcp_reg);
            mcp_set_silent(false);
        }
    }

    int count = 0;
    const tool_def_t *tools = tools_get_all(&count);
    perf_mark("tools enumerate");
    printf("[");
    int emitted = 0;
    for (int j = 0; j < count; j++) {
        const tool_def_t *t = &tools[j];
        if (!t->name) continue;
        if (!tools_profile_allows_index(j)) continue;
        if (emitted++ > 0) printf(",");
        printf("{\"name\":\"%s\",\"description\":\"", t->name);
        json_print_escaped(stdout, t->description ? t->description : "");
        printf("\",\"input_schema\":%s}",
               (t->input_schema_json && t->input_schema_json[0])
                   ? t->input_schema_json
                   : "{\"type\":\"object\",\"properties\":{}}");
    }

    if (mcp_reg) {
        int mcp_count = 0;
        const mcp_tool_t *mcp_tools = mcp_get_tools(mcp_reg, &mcp_count);
        for (int j = 0; j < mcp_count; j++) {
            const mcp_tool_t *t = &mcp_tools[j];
            if (!t->name[0]) continue;
            if (emitted++ > 0) printf(",");
            printf("{\"name\":\"");
            json_print_escaped(stdout, t->name);
            printf("\",\"description\":\"");
            json_print_escaped(stdout, t->description);
            printf("\",\"input_schema\":%s}",
                   t->input_schema[0]
                       ? t->input_schema
                       : "{\"type\":\"object\",\"properties\":{}}");
        }
        mcp_shutdown(mcp_reg);
        free(mcp_reg);
    }
    perf_mark("tools serialize");
    printf("]\n");
}

static bool main_result_is_structured_json(const char *s) {
    if (!s)
        return false;
    const char *p = s;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (*p != '{' && *p != '[')
        return false;

    char stack[128];
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (; *p; p++) {
        char c = *p;
        if (in_string) {
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"') {
            in_string = true;
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth >= (int)(sizeof(stack) / sizeof(stack[0])))
                return false;
            stack[depth++] = (c == '{') ? '}' : ']';
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth <= 0 || c != stack[depth - 1])
                return false;
            depth--;
            if (depth == 0) {
                p++;
                while (*p && isspace((unsigned char)*p))
                    p++;
                return *p == '\0';
            }
        }
    }
    return false;
}

static void main_print_tool_exec_json(bool ok, const char *result) {
    printf("{\"ok\":%s,\"result\":", ok ? "true" : "false");
    if (main_result_is_structured_json(result)) {
        fputs(result, stdout);
    } else {
        putchar('"');
        json_print_escaped(stdout, result ? result : "");
        putchar('"');
    }
    tool_content_t *images = tool_content_take();
    if (images) {
        fputs(",\"content\":[", stdout);
        for (tool_content_t *im = images; im; im = im->next) {
            if (im != images) putchar(',');
            fputs("{\"type\":\"image\",\"mimeType\":\"", stdout);
            json_print_escaped(stdout, im->mime_type);
            fputs("\",\"data\":\"", stdout);
            json_print_escaped(stdout, im->data);
            fputs("\"}", stdout);
        }
        putchar(']');
    }
    tool_content_free(images);
    printf("}\n");
}

static char *oneshot_mcp_execute_cb(const char *name, const char *input_json, void *ctx);

static int run_selected_mcp_tool_exec(const char *name, const char *input_json,
                                      bool raw, bool *handled) {
    if (handled) *handled = false;
    const char *selector = getenv("DSCO_MCP_SERVER");
    if (!selector || !selector[0])
        selector = getenv("DSCO_MCP_SERVERS");
    /* Built-in direct tools must stay local even when this process inherited
     * an MCP selector from its parent session. */
    if (!name || strncmp(name, "mcp__", 5) != 0 || !selector || !selector[0])
        return 0;

    if (handled) *handled = true;
    dsco_setup_load_saved_env();
    mcp_registry_t *reg = calloc(1, sizeof(*reg));
    if (!reg) {
        if (!raw) main_print_tool_exec_json(false, "could not allocate MCP registry");
        return 1;
    }

    /* External dispatch requires the full runtime profile; tools_init still
     * honors an explicitly restricted profile rather than widening it. */
    tools_init();
    mcp_cancel_reset();
    mcp_set_silent(getenv("DSCO_MCP_DEBUG") == NULL);
    (void)mcp_init(reg);
    mcp_set_silent(false);
    /* Selected-server CLI calls use the same public gate as model calls. A
     * direct transport call here previously skipped capability/trust policy. */
    int count = 0;
    const mcp_tool_t *selected = mcp_get_tools(reg, &count);
    for (int i = 0; i < count; i++) {
        if (!selected[i].name[0]) continue;
        tools_register_external_with_output(selected[i].name, selected[i].description,
                                            selected[i].input_schema, selected[i].output_schema,
                                            oneshot_mcp_execute_cb, reg);
    }
    size_t result_capacity = 256 * 1024;
    char *result = safe_malloc(result_capacity);
    result[0] = '\0';
    bool ok = tools_execute(name, input_json ? input_json : "{}", result, result_capacity);
    if (raw) {
        const char *text = result ? result : "MCP tool unavailable";
        (void)write(STDOUT_FILENO, text, strlen(text));
        size_t len = strlen(text);
        if (len == 0 || text[len - 1] != '\n')
            (void)write(STDOUT_FILENO, "\n", 1);
    } else {
        main_print_tool_exec_json(ok, result ? result : "MCP tool unavailable");
    }
    free(result);
    tools_reset_external();
    mcp_shutdown(reg);
    free(reg);
    return ok ? 0 : 1;
}

static int oneshot_mcp_attach(void);

static int run_tool_exec_fast(dsco_profile_t profile,
                              const char *name,
                              const char *input_json) {
    /* cwd is process metadata, not registry state. Keep it sub-millisecond in
     * every profile, including the default full profile used by shell wrappers. */
    if (name && strcmp(name, "cwd") == 0 && (!input_json || !strstr(input_json, "path"))) {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) {
            main_print_tool_exec_json(false, strerror(errno));
            return 1;
        }
        main_print_tool_exec_json(true, cwd);
        return 0;
    }

    bool mcp_handled = false;
    int mcp_rc = run_selected_mcp_tool_exec(name, input_json, false, &mcp_handled);
    if (mcp_handled)
        return mcp_rc;

    if (profile == DSCO_PROFILE_LITE)
        tools_init_profile(TOOLS_CORE);
    else
        tools_init_local_only();
    /* A direct built-in call does not need MCP discovery. External MCP tools
     * are handled above; discovery/registry builtins can opt in explicitly via
     * DSCO_MCP_HEADLESS without penalizing every local tool invocation. */
    if (main_env_truthy(getenv("DSCO_MCP_HEADLESS")) &&
        name && (strcmp(name, "discover_tools") == 0 || strcmp(name, "load_tools") == 0 ||
                 strcmp(name, "evict_tools") == 0))
        (void)oneshot_mcp_attach();
    char result[256 * 1024] = {0};
    bool ok = tools_execute(name, input_json, result, sizeof(result));
    main_print_tool_exec_json(ok, result);
    return ok ? 0 : 1;
}

static void main_join_prompt_args(int argc, char **argv, int start, char *buf, size_t len) {
    if (!buf || len == 0)
        return;
    buf[0] = '\0';
    size_t used = 0;
    for (int i = start; i < argc; i++) {
        const char *arg = argv[i] ? argv[i] : "";
        if (i > start && used + 1 < len)
            buf[used++] = ' ';
        while (*arg && used + 1 < len)
            buf[used++] = *arg++;
    }
    buf[used] = '\0';
}

static int run_structured_process_cli(const char *mode, const char *prompt) {
    if (strcmp(mode, "schema") == 0) {
        char buf[32768];
        structured_process_schema_response_format_json(buf, sizeof(buf));
        printf("%s\n", buf);
        return 0;
    }

    char process_json[65536];
    structured_process_synthesize_json(prompt ? prompt : "", process_json, sizeof(process_json));
    if (strcmp(mode, "json") == 0) {
        printf("%s\n", process_json);
        return 0;
    }

    plan_engine_init();
    int plan_id = structured_process_create_plan_from_json(process_json);
    if (plan_id < 0) {
        fprintf(stderr, "error: failed to import structured process\n");
        return 1;
    }

    bool run = (strcmp(mode, "run") == 0);
    if (run) {
        /* Tool-call atoms (e.g. cwd) need a live tool registry. Use the
         * local-only fast init so we don't pay for plugins/MCP/daemon setup. */
        tools_init_local_only();
        int executed = plan_run_all(plan_id, 0);
        char summary[512];
        plan_summary(plan_id, summary, sizeof(summary));
        fprintf(stderr, "executed %d atom(s)\n%s\n", executed, summary);
    }

    char tree[32768];
    plan_tree_render(plan_id, tree, sizeof(tree));
    if (pixel_tui_render_plan(stdout, plan_id) == 0)
        printf("%s", tree);
    return run && plan_get(plan_id) && plan_get(plan_id)->status == PLAN_FAILED ? 1 : 0;
}

static bool main_route_explain_requested(int argc, char **argv,
                                         const char **out_model) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--route-explain") != 0)
            continue;
        if (i + 1 < argc && argv[i + 1][0] != '-') {
            if (out_model) *out_model = argv[i + 1];
            return true;
        }
        const char *model_arg = NULL;
        if (main_argv_has_value(argc, argv, "--model", &model_arg) ||
            main_argv_has_value(argc, argv, "-m", &model_arg)) {
            if (out_model) *out_model = model_arg;
            return true;
        }
        if (out_model) *out_model = DEFAULT_MODEL;
        return true;
    }
    return false;
}

static const char *main_route_explain_cli_key(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "-k") != 0)
            continue;
        const char *key_arg = argv[i + 1];
        const char *key_value = NULL;
        char key_env_name[128];
        if (main_parse_credential_assignment(key_arg, key_env_name,
                                             sizeof(key_env_name),
                                             &key_value)) {
            return key_value;
        }
        if (main_is_credential_env_name(key_arg) &&
            i + 2 < argc &&
            main_cli_token_looks_like_api_key(argv[i + 2])) {
            return argv[i + 2];
        }
        if (main_is_credential_env_name(key_arg))
            return getenv(key_arg);
        return key_arg;
    }
    return NULL;
}

static const char *main_route_explain_override(int argc, char **argv) {
    const char *provider = NULL;
    if (main_argv_has_value(argc, argv, "--provider", &provider)) {
        if (main_apply_openrouter_lane(provider))
            return "openrouter";
        return provider;
    }

    const char *exec_backend = NULL;
    if (!main_argv_has_value(argc, argv, "--exec", &exec_backend) &&
        !main_argv_has_value(argc, argv, "-e", &exec_backend)) {
        /* An explicit subscription model must not be shadowed by a persisted
         * DSCO_EXEC provider default such as openai-codex. */
        const char *requested_model = NULL;
        bool has_model = main_argv_has_value(argc, argv, "--model", &requested_model) ||
                         main_argv_has_value(argc, argv, "-m", &requested_model);
        if (!has_model)
            has_model = main_route_explain_requested(argc, argv, &requested_model);
        const char *resolved_model = has_model ? model_resolve_alias(requested_model) : NULL;
        if (resolved_model && strncmp(resolved_model, "kimi-code/", 10) == 0)
            return NULL;
        const char *env_exec = main_saved_native_provider(getenv("DSCO_EXEC"));
        const native_provider_t *env_np =
            (env_exec && env_exec[0]) ? native_find(env_exec) : NULL;
        if (env_np)
            return env_np->name;
        const provider_profile_t *env_profile =
            (env_exec && env_exec[0]) ? provider_profile_find(env_exec) : NULL;
        if (env_profile && provider_profile_transport_supported(env_profile) &&
            strcmp(env_exec, env_profile->name) == 0)
            return env_profile->name;
        return NULL;
    }
    if (native_find(exec_backend) || provider_has_custom_api_base(exec_backend))
        return exec_backend;
    return NULL;
}

static bool main_route_api_url_is_loopback(const char *url) {
    return url && (strstr(url, "localhost") ||
                   strstr(url, "127.0.0.1") ||
                   strstr(url, "[::1]"));
}

static int run_route_explain_fast(int argc, char **argv) {
    const char *model = NULL;
    if (!main_route_explain_requested(argc, argv, &model))
        return -1;
    dsco_setup_load_saved_env();
    if (!model || !model[0])
        model = DEFAULT_MODEL;

    const char *api_key = main_route_explain_cli_key(argc, argv);
    const char *override = main_route_explain_override(argc, argv);
    const char *alias_resolved = model_resolve_alias(model);
    const char *route_model = alias_resolved && alias_resolved[0] ? alias_resolved : model;
    const char *family = provider_model_family(route_model);
    const char *detected = provider_detect(route_model, api_key);
    const char *routed = provider_route_for_model(route_model, api_key, override);
    const char *executor_route = NULL;
    const char *request_key = provider_resolve_request_api_key(routed, api_key);
    const char *auth_mode = provider_auth_mode(routed, request_key);
    bool key_usable = provider_has_usable_key(routed, api_key);
    bool custom_base = provider_has_custom_api_base(routed);
    provider_t *provider = provider_create(routed);
    const char *api_url = provider && provider->api_url ? provider->api_url : NULL;
    bool local_endpoint = main_route_api_url_is_loopback(api_url);
    bool executor_primary = executor_route != NULL;

    const char *configured_effort = getenv("DSCO_EFFORT");
    const char *route_effort = DEFAULT_EFFORT;
    if (configured_effort)
        route_effort = dsco_effort_is_valid(configured_effort)
                           ? dsco_effort_display(configured_effort)
                           : EFFORT_AUTO;

    printf("default_provider: %s\n", DEFAULT_PROVIDER);
    printf("default_model: %s\n", DEFAULT_MODEL);
    printf("reasoning_effort: %s\n", route_effort);
    printf("strict_model_id: %s\n", main_env_truthy(getenv("DSCO_STRICT_MODEL_ID")) ? "yes" : "no");
    printf("model: %s\n", model);
    printf("alias_resolved_model: %s\n", alias_resolved ? alias_resolved : model);
    printf("model_family: %s\n", family ? family : "(unknown)");
    printf("detected_provider: %s\n", detected ? detected : "(unknown)");
    printf("route_provider: %s\n", executor_primary
           ? (strcmp(executor_route, "kimi") == 0 ? "kimi-code" : "claude-code")
           : (routed ? routed : "(unknown)"));
    printf("route_executor: %s\n", executor_route ? executor_route : "(none)");
    if (executor_route) {
        printf("executor_auth_source: %s\n",
               strcmp(executor_route, "kimi") == 0 ? "kimi-code-oauth"
                                                  : main_claude_exec_auth_source());
        printf("native_fallback_provider: %s\n", routed ? routed : "(unknown)");
    }
    printf("provider_override: %s\n", override ? override : "(none)");
    const char *requested_provider = NULL;
    const char *openrouter_lane =
        main_argv_has_value(argc, argv, "--provider", &requested_provider)
            ? main_openrouter_lane_slug(requested_provider)
            : NULL;
    printf("openrouter_lane: %s\n", openrouter_lane ? openrouter_lane : "(none)");
    printf("openrouter_fallbacks: %s\n", openrouter_lane ? "disabled" : "default");
    printf("fallback_active: %s\n",
           (!override && !executor_primary && detected && routed &&
            strcmp(detected, routed) != 0) ? "yes" : "no");
    printf("endpoint_class: %s\n", executor_primary ? "executor" :
           (local_endpoint ? "local" : "remote"));
    printf("auth_mode: %s\n", executor_primary
           ? (strcmp(executor_route, "kimi") == 0 ? "kimi-code-subscription"
                                                   : "claude-code-subscription")
           : (local_endpoint ? "local" : (auth_mode ? auth_mode : "none")));
    printf("credential_present: %s\n",
           executor_primary ? "yes" : ((!local_endpoint && request_key && request_key[0]) ? "yes" : "no"));
    printf("credential_usable: %s\n", executor_primary ? "yes" : (key_usable ? "yes" : "no"));
    printf("custom_api_base: %s\n", custom_base ? "yes" : "no");
    printf("api_url: %s\n", executor_primary ? "(executor)" :
           (api_url ? api_url : "(unresolved)"));
    provider_free(provider);
    return 0;
}

static void main_tools_init_for_runtime(dsco_profile_t profile) {
    if (profile == DSCO_PROFILE_LITE)
        tools_init_profile(TOOLS_CORE);
    else if (profile == DSCO_PROFILE_WORKER)
        tools_init();
    else
        tools_init();

    /* Self-improvement meta-loop: observe tool/turn performance and carry
     * learnings across sessions. init() must precede any record call; the
     * record hooks in agent.c early-return until this runs. */
    self_improve_init(&g_self_improve);
    self_improve_load_history(&g_self_improve);
}

/* Return -1 when not handled, otherwise the process exit code. */
/* ── Live multi-project pet dashboard ──────────────────────────────────────
 * Polls the shared IPC agent registry (which every dsco process/project writes
 * to) and renders one companion pet per agent across all projects, refreshing
 * ~2×/s in an alternate screen. This is the "manage hundreds of projects /
 * thousands of agents" view: the roster caps to the terminal height and reports
 * the overflow, sorted working-first. Read-only — never registers itself. */
static volatile sig_atomic_t g_pets_watch_stop = 0;
static void pets_watch_sigint(int sig) { (void)sig; g_pets_watch_stop = 1; }

static uint32_t pets_id_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; s && *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h & 0x7fffffffu;
}

static const char *pets_resolve_ipc_db(int argc, char **argv) {
    if (argc >= 4 && argv[3][0]) return argv[3];          /* explicit path */
    const char *env = getenv("DSCO_IPC_DB");
    if (env && env[0]) return env;
    /* else the most-recently-touched session DB across both default locations */
    static char newest[1024];
    newest[0] = '\0';
    char home_pat[1024];
    const char *home = getenv("HOME");
    snprintf(home_pat, sizeof(home_pat), "%s/.dsco/ipc/dsco_ipc_*.db",
             home ? home : "/tmp");
    const char *patterns[] = { home_pat, "/tmp/dsco_ipc_*.db" };
    time_t best = 0;
    for (int p = 0; p < 2; p++) {
        glob_t g;
        if (glob(patterns[p], 0, NULL, &g) != 0) continue;
        for (size_t i = 0; i < g.gl_pathc; i++) {
            struct stat st;
            if (stat(g.gl_pathv[i], &st) == 0 && st.st_mtime >= best) {
                best = st.st_mtime;
                snprintf(newest, sizeof(newest), "%s", g.gl_pathv[i]);
            }
        }
        globfree(&g);
    }
    return newest[0] ? newest : NULL;
}

static pet_status_t pets_map_ipc(ipc_agent_status_t s) {
    switch (s) {
        case IPC_AGENT_STARTING: return PET_ST_PENDING;
        case IPC_AGENT_DURABLE:  return PET_ST_IDLE;
        case IPC_AGENT_WORKING:  return PET_ST_WORKING;
        case IPC_AGENT_DONE:     return PET_ST_DONE;
        case IPC_AGENT_ERROR:    return PET_ST_ERROR;
        case IPC_AGENT_DEAD:     return PET_ST_ERROR;
        case IPC_AGENT_IDLE:     return PET_ST_IDLE;
        default:                 return PET_ST_IDLE;
    }
}

static int run_pets_watch(int argc, char **argv) {
    const char *db = pets_resolve_ipc_db(argc, argv);
    ipc_init(db, NULL);   /* open the shared DB; never ipc_register → invisible */

    struct termios orig, raw;
    bool tty = isatty(STDIN_FILENO);
    if (tty && tcgetattr(STDIN_FILENO, &orig) == 0) {
        raw = orig;
        raw.c_lflag &= ~((tcflag_t)(ICANON | ECHO));  /* keep ISIG so Ctrl-C works */
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = pets_watch_sigint;
    sigaction(SIGINT, &sa, &old);
    fputs("\033[?1049h\033[?25l", stdout);   /* enter alt screen, hide cursor */

    pet_roster_t roster;
    pet_roster_init(&roster);

    while (!g_pets_watch_stop) {
        static ipc_agent_info_t agents[1024];
        int n = ipc_list_agents(agents, 1024);
        for (int i = 0; i < n; i++) {
            int key = (int)pets_id_hash(agents[i].id);
            const char *lbl = agents[i].current_task[0] ? agents[i].current_task
                            : (agents[i].role[0] ? agents[i].role : agents[i].id);
            pet_status_t st = pets_map_ipc(agents[i].status);
            pet_roster_upsert(&roster, key, agents[i].depth, lbl, agents[i].id, st);
            pet_roster_set_status(&roster, key, st, 0);
        }

        int h = tui_term_height();
        if (h < 8) h = 24;
        fputs("\033[2J\033[H", stdout);
        printf("  \033[1m\033[96mdsco · live agent pets\033[0m   \033[2m%s\033[0m\n\n",
               db ? db : "(no ipc db — set DSCO_IPC_DB or pass a path)");
        pet_roster_render(stdout, &roster, tui_term_width(), h - 6);
        printf("\n  \033[2mrefresh 0.5s · q / Ctrl-C to quit · %d agents in registry\033[0m\n", n);
        fflush(stdout);

        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 500) > 0 && (pfd.revents & POLLIN)) {
            char c;
            if (read(STDIN_FILENO, &c, 1) == 1 && (c == 'q' || c == 27)) break;
        }
    }

    fputs("\033[?25h\033[?1049l", stdout);   /* show cursor, leave alt screen */
    fflush(stdout);
    if (tty) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    sigaction(SIGINT, &old, NULL);
    pet_roster_free(&roster);
    return 0;
}

static int maybe_run_introspect_fast_path(int argc, char **argv, int i);
static int runtime_cli(int argc, char **argv);
static bool main_is_dispatch_subcommand(const char *arg);

static bool main_apply_runtime_mode_flags(int argc, char **argv) {
    bool saw_mode = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--luna-astra") == 0) {
            /* Explicit model pairing: Luna is the root router/synthesizer and
             * Astra is the native child lane. A command-line --effort remains
             * the final override regardless of where it appears. */
            if (!main_argv_has_value(argc, argv, "--effort", NULL))
                setenv("DSCO_EFFORT", DEFAULT_EFFORT, 1);
            saw_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--autonomous") == 0 ||
            strcmp(argv[i], "--auto-approve") == 0 ||
            strcmp(argv[i], "--no-approval-prompts") == 0) {
            setenv("DSCO_TRUST_TIER", "trusted", 1);
            setenv("DSCO_APPROVAL_MODE", "never", 1);
            setenv("DSCO_APPROVAL_NEVER", "1", 1);
            setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
            saw_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--dev") == 0) {
            /* Local development is auditable, not permissionless: retain the
             * capability and immune floors while removing budget/approval
             * friction from normal headless edit/build/test loops. */
            setenv("DSCO_GOV_MODEL", "audit", 1);
            setenv("DSCO_GOV_BYPASS", "0", 1);
            setenv("DSCO_TRUST_TIER", "trusted", 1);
            setenv("DSCO_APPROVAL_MODE", "never", 1);
            setenv("DSCO_APPROVAL_NEVER", "1", 1);
            setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
            saw_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--sandboxed") == 0) {
            setenv("DSCO_TRUST_TIER", "untrusted", 1);
            setenv("DSCO_APPROVAL_MODE", "never", 1);
            setenv("DSCO_APPROVAL_NEVER", "1", 1);
            setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
            saw_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--sandbox-mode") == 0) {
            const char *mode = NULL;
            if (i + 1 < argc && argv[i + 1][0] != '-' &&
                !main_is_dispatch_subcommand(argv[i + 1]))
                mode = argv[++i];
            if (mode && mode[0])
                setenv("DSCO_SANDBOX_MODE", mode, 1);
            if (mode &&
                (strcasecmp(mode, "danger-full-access") == 0 ||
                 strcasecmp(mode, "danger") == 0 ||
                 strcasecmp(mode, "none") == 0 ||
                 strcasecmp(mode, "off") == 0 ||
                 strcasecmp(mode, "disabled") == 0)) {
                setenv("DSCO_TRUST_TIER", "trusted", 1);
                setenv("DSCO_APPROVAL_MODE", "never", 1);
                setenv("DSCO_APPROVAL_NEVER", "1", 1);
                setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
            } else {
                setenv("DSCO_TRUST_TIER", "untrusted", 1);
                setenv("DSCO_APPROVAL_MODE", "never", 1);
                setenv("DSCO_APPROVAL_NEVER", "1", 1);
                setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
            }
            saw_mode = true;
            continue;
        }
        /* --systems-agent: the UNGOVERNED control arm for governance-overhead
           A/B experiments. Unbounded permissions — the entire governance gate
           (hardcoded/budget/killswitch/OODA/authorize/audit/shadow) is bypassed.
           No safety envelope. Use only to measure governance cost empirically. */
        if (strcmp(argv[i], "--systems-agent") == 0) {
            setenv("DSCO_GOV_MODEL", "none", 1);
            setenv("DSCO_GOV_BYPASS", "1", 1);
            setenv("DSCO_TRUST_TIER", "trusted", 1);
            setenv("DSCO_APPROVAL_MODE", "never", 1);
            setenv("DSCO_APPROVAL_NEVER", "1", 1);
            setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
            /* ── Native networking hooks: a systems agent is a networking-first
               remote operator. Force the full P2P/DHT/TLS substrate up (unless
               explicitly overridden) so mesh, remote tool invocation, and fleet
               fanout are live without extra flags. */
            setenv("DSCO_SYSTEMS_AGENT", "1", 1);
            if (!getenv("DSCO_DHT_SWARM"))
                setenv("DSCO_DHT_SWARM", "dsco-systems", 1); /* opt-in DHT overlay on */
            setenv("DSCO_NET_FORCE", "1", 1);                /* bring net up even for workers */
            /* Unbounded fanout for fleet orchestration (thousands of hosts). */
            if (!getenv("DSCO_FLEET_CONCURRENCY"))
                setenv("DSCO_FLEET_CONCURRENCY", "64", 1);
            fprintf(stderr,
                    "\x1b[1;31m[systems-agent] GOVERNANCE DISABLED — unbounded "
                    "permissions; ungoverned control arm.\x1b[0m\n");
            fprintf(stderr,
                    "\x1b[36m[systems-agent] native networking hooks active: "
                    "mesh P2P + DHT overlay + TLS server + fleet fanout.\x1b[0m\n");
            saw_mode = true;
            continue;
        }
        /* --gov-model MODEL: select a governance model for the experiment
           platform. none=--systems-agent posture; minimal=immune only;
           audit=measure-but-don't-block; standard=full gate; paranoid=full+
           shadow-every-tool. Measurable via `governance experiment`. */
        if (strcmp(argv[i], "--gov-model") == 0 && i + 1 < argc) {
            const char *mv = argv[i + 1];
            setenv("DSCO_GOV_MODEL", mv, 1);
            if (strcasecmp(mv, "none") == 0 || strcasecmp(mv, "off") == 0 ||
                strcasecmp(mv, "bypass") == 0) {
                setenv("DSCO_GOV_BYPASS", "1", 1);
                setenv("DSCO_TRUST_TIER", "trusted", 1);
                setenv("DSCO_APPROVAL_MODE", "never", 1);
                fprintf(stderr,
                        "\x1b[1;31m[gov-model] GOVERNANCE DISABLED (model=none).\x1b[0m\n");
            } else {
                fprintf(stderr, "\x1b[36m[gov-model] governance model = %s\x1b[0m\n", mv);
            }
            i++;
            saw_mode = true;
            continue;
        }
        if (strcmp(argv[i], "--trust-tier") == 0 && i + 1 < argc) {
            bool ok = false;
            (void)session_trust_tier_from_string(argv[i + 1], &ok);
            if (ok) {
                setenv("DSCO_TRUST_TIER", argv[i + 1], 1);
                saw_mode = true;
            }
            i++;
            continue;
        }
        if (strcmp(argv[i], "--approval-mode") == 0 && i + 1 < argc) {
            const char *mode = argv[++i];
            if (strcasecmp(mode, "never") == 0 ||
                strcasecmp(mode, "auto") == 0 ||
                strcasecmp(mode, "autonomous") == 0) {
                setenv("DSCO_APPROVAL_MODE", "never", 1);
                setenv("DSCO_APPROVAL_NEVER", "1", 1);
                setenv("DSCO_NO_APPROVAL_PROMPTS", "1", 1);
                saw_mode = true;
            } else if (strcasecmp(mode, "strict") == 0 ||
                       strcasecmp(mode, "require") == 0) {
                setenv("DSCO_APPROVAL_MODE", "strict", 1);
                setenv("DSCO_APPROVAL_NEVER", "0", 1);
                saw_mode = true;
            } else if (strcasecmp(mode, "ask") == 0 ||
                       strcasecmp(mode, "prompt") == 0 ||
                       strcasecmp(mode, "default") == 0) {
                setenv("DSCO_APPROVAL_MODE", "ask", 1);
                setenv("DSCO_APPROVAL_NEVER", "0", 1);
                setenv("DSCO_NO_APPROVAL_PROMPTS", "0", 1);
                saw_mode = true;
            }
            continue;
        }
        if (strcmp(argv[i], "--effort") == 0 && i + 1 < argc) {
            if (dsco_effort_is_valid(argv[i + 1])) {
                setenv("DSCO_EFFORT", argv[i + 1], 1);
                saw_mode = true;
            }
            i++;
            continue;
        }
    }
    return saw_mode;
}

static bool main_is_dispatch_subcommand(const char *arg) {
    return arg &&
           (strcmp(arg, "tools") == 0 ||
            strcmp(arg, "account") == 0 ||
            strcmp(arg, "lingo") == 0 ||
            strcmp(arg, "runs") == 0 ||
            strcmp(arg, "surface") == 0 ||
            strcmp(arg, "buffer") == 0 ||
            strcmp(arg, "ide") == 0 ||
            strcmp(arg, "trace-kg") == 0 ||
            strcmp(arg, "callbacks") == 0 ||
            strcmp(arg, "command") == 0 ||
            strcmp(arg, "agents") == 0 ||
            strcmp(arg, "standing") == 0 ||
            strcmp(arg, "bus") == 0 ||
            strcmp(arg, "skills") == 0 ||
            strcmp(arg, "learn") == 0 ||
            strcmp(arg, "autoresearch") == 0 ||
            strcmp(arg, "swarmd") == 0 ||
            strcmp(arg, "runtime") == 0 ||
            strcmp(arg, "mcp") == 0 ||
            strcmp(arg, "acp") == 0 ||
            strcmp(arg, "interop") == 0 ||
            strcmp(arg, "pets") == 0 ||
            strcmp(arg, "config") == 0 ||
            strcmp(arg, "connect") == 0 ||
            strcmp(arg, "auth") == 0 ||
            strcmp(arg, "voice") == 0 ||
            strcmp(arg, "--voice") == 0 ||
            strcmp(arg, "login") == 0 ||
            strcmp(arg, "status") == 0);
}

static int main_leading_global_flag_values(int argc, char **argv, int i) {
    const char *arg = argv[i];
    if (!arg)
        return -1;
    if (strcmp(arg, "-k") == 0) {
        if (i + 1 >= argc)
            return -1;
        if (main_is_credential_env_name(argv[i + 1]) &&
            i + 2 < argc &&
            main_cli_token_looks_like_api_key(argv[i + 2])) {
            return 2;
        }
        return 1;
    }
    if (strcmp(arg, "--sandbox-mode") == 0) {
        if (i + 1 < argc && argv[i + 1][0] != '-' &&
            !main_is_dispatch_subcommand(argv[i + 1]))
            return 1;
        return 0;
    }
    if (strcmp(arg, "-m") == 0 ||
        strcmp(arg, "--model") == 0 ||
        strcmp(arg, "-M") == 0 ||
        strcmp(arg, "--worker-model") == 0 ||
        strcmp(arg, "-e") == 0 ||
        strcmp(arg, "--exec") == 0 ||
        strcmp(arg, "--provider") == 0 ||
        strcmp(arg, "--profile") == 0 ||
        strcmp(arg, "--gov-model") == 0 ||
        strcmp(arg, "--mcp-server") == 0 ||
        strcmp(arg, "--mcp-servers") == 0 ||
        strcmp(arg, "--env-file") == 0 ||
        strcmp(arg, "--approval-mode") == 0 ||
        strcmp(arg, "--trust-tier") == 0 ||
        strcmp(arg, "--effort") == 0 ||
        strcmp(arg, "--timeline-port") == 0 ||
        strcmp(arg, "--timeline-instance") == 0 ||
        strcmp(arg, "--topology") == 0 ||
        strcmp(arg, "--fabric-mode") == 0 ||
        strcmp(arg, "--fabric-max-agents") == 0 ||
        strcmp(arg, "--fabric-replicas") == 0 ||
        strcmp(arg, "--fugu-replicas") == 0 ||
        strcmp(arg, "--fabric-timeout") == 0 ||
        strcmp(arg, "--fabric-fugu-model") == 0 ||
        strcmp(arg, "--society-rounds") == 0 ||
        strcmp(arg, "--society-time-budget") == 0 ||
        strcmp(arg, "--society-budget-usd") == 0 ||
        strcmp(arg, "--society-member-turns") == 0 ||
        strcmp(arg, "--society-chair-turns") == 0 ||
        strcmp(arg, "--society-min-rounds") == 0 ||
        strcmp(arg, "--society-quorum") == 0 ||
        strcmp(arg, "--society-chair-reserve") == 0 ||
        strcmp(arg, "--society-quorum-grace") == 0 ||
        strcmp(arg, "--society-reserve-multiplier") == 0 ||
        strcmp(arg, "--subscription-bench-rounds") == 0 ||
        strcmp(arg, "--subscription-bench-concurrency") == 0 ||
        strcmp(arg, "--subscription-bench-max-tokens") == 0 ||
        strcmp(arg, "--pull-and-use") == 0) {
        return (i + 1 < argc) ? 1 : -1;
    }
    if (strcmp(arg, "--luna-astra") == 0 ||
        strcmp(arg, "--autonomous") == 0 ||
        strcmp(arg, "--auto-approve") == 0 ||
        strcmp(arg, "--no-approval-prompts") == 0 ||
        strcmp(arg, "--sandboxed") == 0 ||
        strcmp(arg, "--dev") == 0 ||
        strcmp(arg, "--systems-agent") == 0 ||
        strcmp(arg, "--resume") == 0 ||
        strcmp(arg, "--resume-last") == 0 ||
        strcmp(arg, "--cloud-runtime") == 0 ||
        strcmp(arg, "--byok-cloud") == 0 ||
        strcmp(arg, "--subscription-lanes") == 0 ||
        strcmp(arg, "--subscription-bench") == 0 ||
        strcmp(arg, "--provider-fabric") == 0 ||
        strcmp(arg, "--machine-society") == 0 ||
        strcmp(arg, "--provider-society") == 0 ||
        strcmp(arg, "--society-fixed-rounds") == 0 ||
        strcmp(arg, "--fabric-include-metered") == 0 ||
        strcmp(arg, "--tui") == 0 ||
        strcmp(arg, "--native") == 0 ||
        strcmp(arg, "--hands-free") == 0 ||
        strcmp(arg, "--cheap") == 0 ||
        strcmp(arg, "-C") == 0) {
        return 0;
    }
    return -1;
}

static int main_find_global_subcommand(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0)
            return -1;
        if (main_is_dispatch_subcommand(argv[i]))
            return i;
        if (argv[i][0] != '-')
            return -1;
        int values = main_leading_global_flag_values(argc, argv, i);
        if (values < 0)
            return -1;
        i += values;
    }
    return -1;
}

static int main_dispatch_subcommand_normalized(int argc, char **argv,
                                               int sub_i, bool *handled) {
    *handled = false;
    if (sub_i < 1 || sub_i >= argc)
        return -1;

    int nargc = argc - sub_i + 1;
    char **nargv = (char **)calloc((size_t)nargc + 1, sizeof(char *));
    if (!nargv)
        return -1;
    nargv[0] = argv[0];
    for (int i = sub_i; i < argc; i++)
        nargv[i - sub_i + 1] = argv[i];
    nargv[nargc] = NULL;

    const char *sub = nargv[1];
    int rc = -1;
    *handled = true;
    if (strcmp(sub, "tools") == 0) {
        dsco_setup_load_saved_env(); /* resolve TOOLS_API_TOKEN et al. from ~/.dsco/env */
        rc = toolmgmt_cli(nargc, nargv);
    }
    else if (strcmp(sub, "lingo") == 0)
        rc = lingo_cli(nargc, nargv);
    else if (strcmp(sub, "surface") == 0)
        rc = surface_cli(nargc, nargv);
    else if (strcmp(sub, "buffer") == 0)
        rc = buffer_cli(nargc, nargv);
    else if (strcmp(sub, "ide") == 0)
        rc = ide_cli(nargc, nargv);
    else if (strcmp(sub, "runs") == 0)
        rc = chronicle_runs_cli(nargc, nargv);
    else if (strcmp(sub, "trace-kg") == 0)
        rc = trace_kg_cli(nargc, nargv);
    else if (strcmp(sub, "callbacks") == 0)
        rc = callbacks_cli(nargc, nargv);
    else if (strcmp(sub, "command") == 0)
        rc = command_cli(nargc, nargv);
    else if (strcmp(sub, "agents") == 0)
        rc = durable_agents_cli(nargc, nargv);
    else if (strcmp(sub, "standing") == 0) {
        /* dsco standing [deploy [--model M] [--budget-usd N] | status] */
        const char *s2 = argc > 2 ? argv[2] : "status";
        if (strcmp(s2, "status") == 0) {
            char out[8192];
            dsco_directive_standing_status(out, sizeof(out));
            printf("%s\n", out);
            rc = 0;
        } else if (strcmp(s2, "deploy") == 0) {
            const char *model = NULL;
            double budget = 0.0;
            for (int i = 2; i + 1 < argc; i++) {
                if (strcmp(argv[i], "--model") == 0)
                    model = argv[i + 1];
                else if (strcmp(argv[i], "--budget-usd") == 0)
                    budget = atof(argv[i + 1]);
            }
            char self[PATH_MAX];
            self[0] = '\0';
#ifdef __APPLE__
            uint32_t sz = (uint32_t)sizeof(self);
            if (_NSGetExecutablePath(self, &sz) != 0)
                snprintf(self, sizeof(self), "/proc/self/exe");
#else
            snprintf(self, sizeof(self), "/proc/self/exe");
#endif
            char out[8192];
            rc = dsco_directive_standing_deploy(self, model, budget, out, sizeof(out)) ? 0 : 1;
            printf("%s\n", out);
        } else {
            fprintf(stderr, "usage: %s standing [deploy [--model M] [--budget-usd N] | status]\n",
                    argv[0]);
            rc = 2;
        }
    }
    else if (strcmp(sub, "bus") == 0)
        rc = dsco_bus_cli(nargc, nargv);
    else if (strcmp(sub, "skills") == 0)
        rc = dsco_skills_cli(nargc, nargv);
    else if (strcmp(sub, "learn") == 0)
        rc = skill_candidate_cli(nargc - 2, nargv + 2);
    else if (strcmp(sub, "autoresearch") == 0)
        rc = autoresearch_cli(nargc, nargv);
    else if (strcmp(sub, "swarmd") == 0)
        rc = swarm_daemon_cli(nargc, nargv);
    else if (strcmp(sub, "runtime") == 0)
        rc = runtime_cli(nargc, nargv);
    else if (strcmp(sub, "mcp") == 0 && nargc >= 3 && strcmp(nargv[2], "serve") == 0) {
        dsco_setup_load_saved_env(); /* credentials only; tool schemas remain demand-paged */
        const char *ts = NULL, *tier = NULL;
        for (int i = 3; i < nargc - 1; i++) {
            if (strcmp(nargv[i], "--toolsets") == 0) ts = nargv[++i];
            else if (strcmp(nargv[i], "--tier") == 0) tier = nargv[++i];
        }
        rc = mcp_server_run(ts, tier);
    } else if (strcmp(sub, "acp") == 0 && nargc >= 3 && strcmp(nargv[2], "serve") == 0) {
        rc = acp_server_run(argv[0]);
    } else if (strcmp(sub, "interop") == 0) {
        rc = agent_interop_cli(nargc, nargv, argv[0]);
    } else if (strcmp(sub, "pets") == 0) {
        const char *action = nargc >= 3 ? nargv[2] : "gallery";
        if (strcmp(action, "watch") == 0) {
            rc = run_pets_watch(nargc, nargv);
        } else if (strcmp(action, "roll") == 0) {
            const char *seed = nargc >= 4 ? nargv[3] : "anon";
            pet_t p;
            memset(&p, 0, sizeof(p));
            pet_roll(seed, &p.bones);
            snprintf(p.name, sizeof(p.name), "%s", seed);
            p.status = PET_ST_IDLE;
            pet_card_print(stdout, &p, 0);
            rc = 0;
        } else if (strcmp(action, "roster") == 0) {
            pet_roster_render(stdout, pet_roster_global(), tui_term_width(), 0);
            rc = 0;
        } else {
            pet_gallery_print(stdout, 0);
            rc = 0;
        }
    } else if (strcmp(sub, "config") == 0) {
        rc = dcr_cli(nargc, nargv);
    } else if (strcmp(sub, "connect") == 0) {
        rc = connector_cli(nargc, nargv);
    } else if (strcmp(sub, "auth") == 0) {
        dsco_setup_load_saved_env();
        rc = dsco_auth_lanes_cli(nargc, nargv);
    } else if (strcmp(sub, "voice") == 0 || strcmp(sub, "--voice") == 0) {
        rc = realtime_voice_cli(nargc, nargv);
    } else if (strcmp(sub, "account") == 0) {
        rc = company_account_cli(nargc, nargv);
    } else if (strcmp(sub, "login") == 0) {
        dsco_setup_load_saved_env();
        rc = run_login_flow();
    } else if (strcmp(sub, "status") == 0) {
        dsco_setup_load_saved_env();
        rc = run_status_flow();
    } else {
        *handled = false;
    }

    free(nargv);
    return rc;
}

static int maybe_run_early_fast_path(int argc, char **argv,
                                     dsco_profile_t profile) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--models-json") == 0) {
            perf_mark("fast models-json");
            print_models_json();
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--compositor-parity") == 0) {
            const char *directory = i + 1 < argc && argv[i + 1][0] != '-'
                                        ? argv[i + 1]
                                        : "/tmp/dsco-compositor-parity";
            int rc = compositor_parity_write(directory, stdout);
            perf_finish(rc == 0 ? "fast exit" : "fast error");
            return rc;
        }
        if (strcmp(argv[i], "--compositor-stream-bench") == 0) {
            compositor_stream_bench_config_t config;
            compositor_stream_bench_config_default(&config);
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                char *end = NULL;
                long chunks = strtol(argv[i + 1], &end, 10);
                if (end == argv[i + 1] || *end != '\0' || chunks < 1) {
                    fprintf(stderr,
                            "error: --compositor-stream-bench CHUNKS must be a positive integer\n");
                    return 1;
                }
                config.chunks = chunks > INT_MAX ? INT_MAX : (int)chunks;
            }
            int rc = compositor_stream_bench_run(stdout, &config);
            perf_finish(rc == 0 ? "fast exit" : "fast error");
            return rc;
        }
        if (strcmp(argv[i], "--tools-json") == 0) {
            perf_mark("fast tools-json begin");
            print_tools_json_fast(profile, argc, argv);
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--structured-schema-json") == 0) {
            int rc = run_structured_process_cli("schema", NULL);
            perf_finish("fast exit");
            return rc;
        }
        if (strcmp(argv[i], "--structured-plan-json") == 0 ||
            strcmp(argv[i], "--structured-plan-tree") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires <prompt>\n", argv[i]);
                perf_finish("fast error");
                return 1;
            }
            char prompt[8192];
            main_join_prompt_args(argc, argv, i + 1, prompt, sizeof(prompt));
            int rc = run_structured_process_cli(
                strcmp(argv[i], "--structured-plan-json") == 0 ? "json" : "tree",
                prompt);
            perf_finish("fast exit");
            return rc;
        }
        if (strcmp(argv[i], "--workspace-status") == 0) {
            dsco_workspace_status_t st;
            char workspace_summary[768];
            if (dsco_workspace_status(&st, workspace_summary, sizeof(workspace_summary)) < 0) {
                fprintf(stderr, "workspace status failed\n");
                perf_finish("fast error");
                return 1;
            }
            printf("%s\n", workspace_summary);
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--setup-report") == 0) {
            dsco_setup_load_saved_env();
            char report[32768];
            if (dsco_setup_report(report, sizeof(report)) < 0) {
                fprintf(stderr, "setup report failed\n");
                perf_finish("fast error");
                return 1;
            }
            printf("%s", report);
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--topology-list") == 0) {
            print_topology_list();
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--topology-show") == 0) {
            const char *name = NULL;
            if (i + 1 < argc && argv[i + 1][0] != '-')
                name = argv[i + 1];
            print_topology_show(name);
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--execution-contract-version") == 0) {
            puts("{\"execution_contract_version\":1}");
            perf_finish("fast exit");
            return 0;
        }
        if ((i == 1 && strcmp(argv[i], "status") == 0) || strcmp(argv[i], "--status") == 0) {
            dsco_setup_load_saved_env();
            int rc = run_status_flow();
            perf_finish("fast exit");
            return rc;
        }
        if ((strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--exec") == 0) &&
            i + 1 < argc && strcmp(argv[i + 1], "list") == 0) {
            dsco_setup_load_saved_env();
            exec_list();
            perf_finish("fast exit");
            return 0;
        }
        int introspect_rc = maybe_run_introspect_fast_path(argc, argv, i);
        if (introspect_rc != -1)
            return introspect_rc;
        if (strcmp(argv[i], "--tool-exec") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "error: --tool-exec requires <name> <json>\n");
                perf_finish("fast error");
                return 1;
            }
            perf_mark("fast tool-exec begin");
            int rc = run_tool_exec_fast(profile, argv[i + 1], argv[i + 2]);
            perf_finish("fast exit");
            return rc;
        }
    }
    return -1;
}

static int maybe_run_introspect_fast_path(int argc, char **argv, int i) {
    if (strcmp(argv[i], "--codebase-stats") == 0) {
        extern int introspect_print_codebase_stats(FILE *);
        introspect_print_codebase_stats(stdout);
        perf_finish("fast exit");
        return 0;
    }
    if (strcmp(argv[i], "--route-explain") == 0) {
        perf_mark("fast route-explain begin");
        int rc = run_route_explain_fast(argc, argv);
        perf_finish("fast exit");
        return rc;
    }
    if (strcmp(argv[i], "--selves") == 0) {
        extern int introspect_run_selves(FILE *, int, const char *);
        int nselves = 4;
        const char *prompt = NULL;
        if (i + 1 < argc) {
            char *end = NULL;
            long v = strtol(argv[i + 1], &end, 10);
            if (end && *end == 0 && v > 0 && i + 2 < argc) {
                nselves = (int)v;
                prompt = argv[i + 2];
            } else {
                prompt = argv[i + 1];
            }
        }
        if (!prompt) {
            fprintf(stderr, "usage: dsco --selves [N] <prompt>\n");
            perf_finish("fast error");
            return 1;
        }
        int rc = introspect_run_selves(stdout, nselves, prompt);
        perf_finish("fast exit");
        return rc;
    }
    return -1;
}


/* ── Runtime Control Plane: native operator surface ───────────────────────
   `dsco runtime ...` makes the runtime more inspectable and benchmarkable
   without involving an LLM call. It is intentionally pre-agent: status, power,
   governance-model telemetry, fleet shape, and hot-path microbenchmarks are
   available as direct process commands for scripts, dashboards, and demos. */

typedef struct {
    int fleet_hosts;
    int readable_hosts;
    int malformed_hosts;
} runtime_fleet_stats_t;

static runtime_fleet_stats_t runtime_scan_fleet(void) {
    runtime_fleet_stats_t st = {0};
    const char *home = getenv("HOME");
    if (!home || !home[0])
        return st;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/bridge/fleet", home);
    DIR *d = opendir(dir);
    if (!d)
        return st;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.')
            continue;
        const char *dot = strrchr(ent->d_name, '.');
        if (!dot || strcmp(dot, ".host") != 0)
            continue;
        st.fleet_hosts++;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) {
            st.malformed_hosts++;
            continue;
        }
        char line[512];
        bool ok = false;
        while (!ok && fgets(line, sizeof(line), f) != NULL) {
            if (strstr(line, "HOST=") || strstr(line, "ADDR=") || strstr(line, "host="))
                ok = true;
        }
        fclose(f);
        if (ok)
            st.readable_hosts++;
        else
            st.malformed_hosts++;
    }
    closedir(d);
    return st;
}

static void runtime_print_json_string(FILE *out, const char *s) {
    fputc('"', out);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '\\': fputs("\\\\", out); break;
                case '"':  fputs("\\\"", out); break;
                case '\n': fputs("\\n", out); break;
                case '\r': fputs("\\r", out); break;
                case '\t': fputs("\\t", out); break;
                default:
                    if (*p < 0x20)
                        fprintf(out, "\\u%04x", *p);
                    else
                        fputc(*p, out);
            }
        }
    }
    fputc('"', out);
}

static int runtime_cli_status_json(void) {
    int builtins = tools_builtin_count();
    int core = tools_get_core_count();
    int loaded = tools_loaded_builtin_count();
    int external = tools_external_count();
    dsco_workspace_status_t ws = {0};
    dsco_workspace_status(&ws, NULL, 0);
    unsigned long gate_calls = 0, bypassed = 0;
    double gate_ms = 0;
    tools_governance_experiment_stats(&gate_calls, &bypassed, &gate_ms);
    runtime_fleet_stats_t fleet = runtime_scan_fleet();

    printf("{\n");
    printf("  \"runtime\": \"dsco\",\n");
    printf("  \"version\": "); runtime_print_json_string(stdout, DSCO_VERSION); printf(",\n");
    printf("  \"branch\": "); runtime_print_json_string(stdout, getenv("DSCO_GIT_BRANCH")); printf(",\n");
    printf("  \"governance_model\": "); runtime_print_json_string(stdout, gov_model_name(gov_experiment_model())); printf(",\n");
    printf("  \"systems_agent\": %s,\n", gov_experiment_model() == GOV_MODEL_NONE ? "true" : "false");
    printf("  \"tool_inventory_scope\": \"current_process_registered_tools\",\n");
    printf("  \"tool_inventory_note\": \"Does not enumerate unattached integrations, remote catalogs, or another running session.\",\n");
    printf("  \"tools\": {\"builtin\": %d, \"core\": %d, \"loaded_builtin\": %d, \"external\": %d, \"exposed_total\": %d},\n",
           builtins, core, loaded, external, core + loaded + external);
    printf("  \"workspace\": {\"root\": "); runtime_print_json_string(stdout, dsco_workspace_root());
    printf(", \"skills\": %d, \"doctrines\": %d, \"agents_md\": %d, \"identity\": %s, \"user\": %s, \"soul\": %s, \"memory\": %s},\n",
           ws.installed_skills, ws.active_doctrines, ws.agents_files,
           ws.has_identity ? "true" : "false", ws.has_user ? "true" : "false",
           ws.has_soul ? "true" : "false", ws.has_memory ? "true" : "false");
    printf("  \"governance_telemetry\": {\"gate_calls\": %lu, \"bypassed\": %lu, \"gate_ms_total\": %.4f, \"gate_ms_avg\": %.6f},\n",
           gate_calls, bypassed, gate_ms, gate_calls ? gate_ms / (double)gate_calls : 0.0);
    printf("  \"fleet\": {\"configured_hosts\": %d, \"readable_hosts\": %d, \"malformed_hosts\": %d},\n",
           fleet.fleet_hosts, fleet.readable_hosts, fleet.malformed_hosts);
    printf("  \"env\": {\"DSCO_GOV_MODEL\": "); runtime_print_json_string(stdout, getenv("DSCO_GOV_MODEL"));
    printf(", \"DSCO_APPROVAL_MODE\": "); runtime_print_json_string(stdout, getenv("DSCO_APPROVAL_MODE"));
    printf(", \"DSCO_TRUST_TIER\": "); runtime_print_json_string(stdout, getenv("DSCO_TRUST_TIER"));
    printf("}\n}\n");
    return 0;
}

static int runtime_cli_gov_json(void) {
    char buf[16384];
    gov_experiment_report_json(buf, sizeof(buf));
    puts(buf);
    return 0;
}

static int runtime_cli_power(void) {
    int builtins = tools_builtin_count();
    int external = tools_external_count();
    int core = tools_get_core_count();
    runtime_fleet_stats_t fleet = runtime_scan_fleet();
    gov_model_t gm = gov_experiment_model();

    int score = 0;
    score += builtins >= 150 ? 20 : builtins / 8;
    score += external > 0 ? 15 : 0;
    score += core >= 5 ? 10 : core;
    score += gm == GOV_MODEL_NONE ? 18 : (gm == GOV_MODEL_AUDIT_ONLY ? 14 : 10);
    score += fleet.readable_hosts > 0 ? 15 : 0;
    score += getenv("DSCO_SYSTEMS_AGENT_NATIVE_NET") ? 10 : 0;
    if (score > 100) score = 100;

    printf("DSCO runtime power index: %d/100\n", score);
    printf("  tools: builtin=%d core=%d external=%d loaded=%d\n",
           builtins, core, external, tools_loaded_builtin_count());
    printf("  governance: model=%s (%s)\n", gov_model_name(gm),
           gm == GOV_MODEL_NONE ? "ungoverned control arm" :
           gm == GOV_MODEL_AUDIT_ONLY ? "shadow/audit model" : "enforcing model");
    printf("  fleet: hosts=%d readable=%d malformed=%d\n",
           fleet.fleet_hosts, fleet.readable_hosts, fleet.malformed_hosts);
    printf("  native net: %s\n", getenv("DSCO_SYSTEMS_AGENT_NATIVE_NET") ? "enabled" : "default/off");
    printf("\nNext power moves:\n");
    printf("  1. dsco runtime bench 10000     # measure local hot-path dispatch overhead\n");
    printf("  2. dsco --systems-agent runtime status --json  # inspect ungoverned control arm\n");
    printf("  3. dsco fleet                   # inspect configured remote execution surface\n");
    return 0;
}

static int runtime_cli_bench(int argc, char **argv) {
    int n = 10000;
    if (argc >= 4) {
        int v = atoi(argv[3]);
        if (v > 0 && v <= 1000000) n = v;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int sum = 0;
    for (int i = 0; i < n; i++) {
        sum += tools_builtin_count();
        sum += tools_get_core_count();
        (void)gov_experiment_model();
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("{\"iterations\":%d,\"elapsed_ms\":%.4f,\"ns_per_iter\":%.2f,\"checksum\":%d}\n",
           n, ms, (ms * 1000000.0) / (double)n, sum);
    return 0;
}

static void runtime_cli_usage(FILE *out, const char *argv0) {
    fprintf(out,
            "Usage: %s runtime <status|gov|power|bench> [args]\n"
            "\n"
            "Native runtime control-plane commands (no LLM call):\n"
            "  runtime status [--json]   Emit live runtime/tool/governance/fleet status JSON\n"
            "  runtime gov [--reset]     Emit governance-model experiment telemetry JSON\n"
            "  runtime power             Human-readable runtime power index + next moves\n"
            "  runtime bench [N]         Microbenchmark local dispatch/accounting surfaces\n",
            argv0);
}

static int runtime_cli(int argc, char **argv) {
    const char *sub = argc >= 3 ? argv[2] : "status";
    if (strcmp(sub, "-h") == 0 || strcmp(sub, "--help") == 0 || strcmp(sub, "help") == 0) {
        runtime_cli_usage(stdout, argv[0]);
        return 0;
    }
    if (strcmp(sub, "status") == 0 || strcmp(sub, "json") == 0)
        return runtime_cli_status_json();
    if (strcmp(sub, "gov") == 0 || strcmp(sub, "governance") == 0) {
        if (argc >= 4 && strcmp(argv[3], "--reset") == 0)
            gov_experiment_reset();
        return runtime_cli_gov_json();
    }
    if (strcmp(sub, "power") == 0)
        return runtime_cli_power();
    if (strcmp(sub, "bench") == 0 || strcmp(sub, "benchmark") == 0)
        return runtime_cli_bench(argc, argv);
    runtime_cli_usage(stderr, argv[0]);
    return 2;
}

static int maybe_run_pre_chronicle_fast_path(int argc, char **argv,
                                             dsco_profile_t profile) {
    /* Local metadata/direct-tool paths are profile-independent. They must run
     * before Chronicle and full runtime startup even when full is the default. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--models-json") == 0) {
            perf_mark("fast models-json");
            print_models_json();
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--tools-json") == 0) {
            perf_mark("fast tools-json begin");
            print_tools_json_fast(profile, argc, argv);
            perf_finish("fast exit");
            return 0;
        }
        if (strcmp(argv[i], "--structured-schema-json") == 0) {
            int rc = run_structured_process_cli("schema", NULL);
            perf_finish("fast exit");
            return rc;
        }
        if (strcmp(argv[i], "--structured-plan-json") == 0 ||
            strcmp(argv[i], "--structured-plan-tree") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires <prompt>\n", argv[i]);
                perf_finish("fast error");
                return 1;
            }
            char prompt[8192];
            main_join_prompt_args(argc, argv, i + 1, prompt, sizeof(prompt));
            int rc = run_structured_process_cli(
                strcmp(argv[i], "--structured-plan-json") == 0 ? "json" : "tree",
                prompt);
            perf_finish("fast exit");
            return rc;
        }
        int introspect_rc = maybe_run_introspect_fast_path(argc, argv, i);
        if (introspect_rc != -1)
            return introspect_rc;
        if (strcmp(argv[i], "--tool-exec") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "error: --tool-exec requires <name> <json>\n");
                perf_finish("fast error");
                return 1;
            }
            const char *name = argv[i + 1];
            const char *input_json = argv[i + 2];
            /* Only process metadata is universally safe before full startup.
             * Other direct tools retain the normal capability initialization. */
            if (!name || strcmp(name, "cwd") != 0 ||
                (input_json && strstr(input_json, "path")))
                return -1;
            perf_mark("fast tool-exec begin");
            int rc = run_tool_exec_fast(profile, name, input_json);
            perf_finish("fast exit");
            return rc;
        }
    }
    return -1;
}

/* ── Headless one-shot MCP attach ──────────────────────────────────────────
 * mcp_init() historically ran only on the interactive/REPL path (agent.c), so
 * `dsco -p ...`, swarm workers, executors and CI runs saw zero MCP tools even
 * with servers configured and reachable. Attaching unconditionally is wrong:
 * a large registry can publish thousands of tools, and injecting those into
 * every headless turn costs context, latency and money.
 *
 * So this is opt-in and bounded:
 *   DSCO_MCP_HEADLESS=1        attach configured MCP servers in one-shot mode
 *   DSCO_MCP_SERVER(S)=a,b     restrict to named servers (already honored by
 *                              mcp_init's own filter) and implies attach
 *   DSCO_MCP_HEADLESS_MAX=N    cap registered tools (default 128, 0 = no cap)
 * Returns the number of MCP tools registered. */
static mcp_registry_t g_oneshot_mcp = {0};

static char *oneshot_mcp_execute_cb(const char *name, const char *input_json, void *ctx) {
    (void)name;
    return mcp_call_tool((mcp_registry_t *)ctx, name, input_json);
}

static int oneshot_mcp_attach(void) {
    /* A tool-free turn must not spend its deadline starting integrations,
     * even when the parent environment selects an MCP server. */
    const char *tool_choice = getenv("DSCO_TOOL_CHOICE");
    if (tool_choice && strcmp(tool_choice, "none") == 0)
        return 0;
    const char *sel = getenv("DSCO_MCP_SERVER");
    if (!sel || !sel[0])
        sel = getenv("DSCO_MCP_SERVERS");
    const char *on = getenv("DSCO_MCP_HEADLESS");
    bool want = (on && (on[0] == '1' || on[0] == 't' || on[0] == 'T' || on[0] == 'y' ||
                        on[0] == 'Y')) ||
                (sel && sel[0]);
    if (!want)
        return 0;

    int cap = 128;
    const char *capenv = getenv("DSCO_MCP_HEADLESS_MAX");
    if (capenv && capenv[0])
        cap = atoi(capenv);

    dsco_setup_load_saved_env(); /* resolve $TOOLS_API_TOKEN et al. for headers */
    mcp_cancel_reset();
    mcp_set_silent(getenv("DSCO_MCP_DEBUG") == NULL);
    (void)mcp_init(&g_oneshot_mcp);
    mcp_set_silent(false);

    int count = 0;
    const mcp_tool_t *tools = mcp_get_tools(&g_oneshot_mcp, &count);
    int registered = 0;
    for (int i = 0; i < count; i++) {
        if (cap > 0 && registered >= cap)
            break;
        if (!tools[i].name[0])
            continue;
        tools_register_external_with_output(tools[i].name, tools[i].description,
                                            tools[i].input_schema, tools[i].output_schema,
                                            oneshot_mcp_execute_cb, &g_oneshot_mcp);
        registered++;
    }
    if (registered > 0 && getenv("DSCO_MCP_DEBUG"))
        fprintf(stderr, "  mcp: headless attach: %d/%d tools registered from %d server(s)\n",
                registered, count, g_oneshot_mcp.server_count);
    return registered;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--shell-job-supervisor") == 0)
        return shell_jobs_supervise(argv[2]);
    if (!claude_compat_consume_argv(&argc, argv))
        return 2;
    /* An opt-in fictional terminal, before credentials, Chronicle, supervision,
     * native windows, and model/tool initialization. It has no host shell. */
    if (argc > 1 && strcmp(argv[1], "--worldsim") == 0) {
        if (argc == 3 && strcmp(argv[2], "--help") == 0) {
            puts("dsco --worldsim: standalone fictional 2026 shell and world simulator; no providers, real commands, or host files. Type 'exit' to leave.");
            return 0;
        }
        if (argc != 2) {
            fprintf(stderr, "--worldsim is standalone; no model, provider, prompt, or other flags.\n");
            return 2;
        }
        return worldsim_run();
    }
    /* An explicit local-only surface: return before provider, agent, network
     * server and conversation initialization. It cannot spend model tokens. */
    if (argc>1 && !strcmp(argv[1],"--native-workbench")) {
        if (argc==3 && (!strcmp(argv[2],"--help") || !strcmp(argv[1],"--help"))) {
            puts("dsco --native-workbench: local typed windows; Ctrl-R runs compiled pure executors. JSON command line and private same-user Unix socket. No model/provider options. /quit exits.");return 0;
        }
        if(argc!=2){fprintf(stderr,"--native-workbench is a standalone local mode; no provider/model flags.\n");return 2;}
        return native_workbench_run();
    }

    if (argc == 2 && strcmp(argv[1], "--internal-model-refresh") == 0)
        return model_catalog_refresh_worker();
    dsco_harden_init();
    /* Offline content store: do not attach providers, load credentials, or
     * spawn background model refresh for prompt revision operations. */
    if (argc >= 2 && strcmp(argv[1], "eval") == 0)
        return eval_suite_cli(argc, argv);
    if (argc == 2 && strcmp(argv[1], "prompt-branch") == 0)
        return prompt_branch_cli();
    main_apply_compile_time_defaults(argc, argv);
    main_apply_early_config_flags(argc, argv);
    model_catalog_refresh_start(argv[0]);
    char cloud_runtime_err[256] = {0};
    if (!dsco_cloud_runtime_init(argc, argv, cloud_runtime_err, sizeof(cloud_runtime_err))) {
        fprintf(stderr, "dsco: cloud runtime refused to start: %s\n", cloud_runtime_err);
        return DSCO_EXIT_CONFIG;
    }

    /* Detect interactive mode immediately for fast-path optimizations */
    bool is_interactive_session =
        main_argv_has(argc, argv, "-i") ||
        main_argv_has(argc, argv, "--interactive") ||
        main_argv_has(argc, argv, "--tui") ||
        main_argv_has(argc, argv, "--native") ||
        main_argv_has(argc, argv, "--hands-free") ||
        main_argv_has(argc, argv, "--ui") ||
        main_argv_has(argc, argv, "-ui");

    if (is_interactive_session) {
        setenv("DSCO_INTERACTIVE", "1", 1);
    }

    perf_init();
    dsco_profile_t runtime_profile = main_runtime_profile(argc, argv);
    dsco_caps_t startup_caps = main_plan_startup_caps(argc, argv, runtime_profile);
    perf_set_startup_context(runtime_profile, startup_caps);

    /* Absolute trivial info flags should exit before chronicle startup,
     * subcommand normalization, or any other process-wide initialization.
     * This preserves the low-latency contract for wrappers, scripts, and
     * shell completions that call `dsco --version` / `dsco --help`. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("dsco v%s (built %s, %s)\n", DSCO_VERSION, BUILD_DATE, GIT_HASH);
            perf_finish("version exit");
            return 0;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            /* A help flag belonging to a subcommand must reach that command;
             * only treat help as global when no leading global-flag sequence
             * selects a dispatch subcommand. */
            if (main_find_global_subcommand(argc, argv) < 0) {
                usage(argv[0]);
                perf_finish("help exit");
                return 0;
            }
        }
    }

    bool cli_runtime_mode = main_apply_runtime_mode_flags(argc, argv);

    int pre_chronicle_fast_rc = maybe_run_pre_chronicle_fast_path(argc, argv,
                                                                  runtime_profile);
    if (pre_chronicle_fast_rc >= 0) return pre_chronicle_fast_rc;

    heartbeat_set_context(argc, argv);
    heartbeat_set_phase("main_entry");

    /* Chronicle is the DSCO flight recorder. Normal/default paths start it
     * before info flags, general fast paths, setup, timeline server, or provider
     * resolution. Explicit lite/worker local-only fast paths above return before
     * this to preserve sub-millisecond internal tool loops. Later
     * chronicle_start() calls are idempotent runtime-configuration updates. */
    if (chronicle_start(&(chronicle_start_opts_t){.provider = "startup",
                                                  .model = "",
                                                  .mode = "startup",
                                                  .instance_id = NULL})) {
        atexit(chronicle_stop);
    }

    /* Fault-injection hook for exercising the crash handler + supervisor end
     * to end. Completely inert unless DSCO_TEST_CRASH is set. Installs the
     * crash handlers itself so the in-process backtrace path is exercised.
     * Optional "@N" suffix crashes only on the Nth supervised generation so
     * the supervisor's restart/backoff/recovery can be observed live. */
    {
        const char *tc = getenv("DSCO_TEST_CRASH");
        bool is_supervise_launcher = argc >= 2 &&
            (strcmp(argv[1], "supervise") == 0 || strcmp(argv[1], "--supervise") == 0);
        if (tc && tc[0] && !is_supervise_launcher) {
            const char *at = strchr(tc, '@');
            bool fire = true;
            if (at) {
                const char *gen = getenv("DSCO_SUPERVISED");
                fire = gen && atoi(gen) == atoi(at + 1);
            }
            if (fire) {
                heartbeat_set_phase("fault_injection");
                main_install_crash_handlers();
                fprintf(stderr, "[dsco] DSCO_TEST_CRASH=%s — injecting fault "
                        "(gen %s)\n", tc, getenv("DSCO_SUPERVISED") ? getenv("DSCO_SUPERVISED") : "0");
                if (strncmp(tc, "abort", 5) == 0) abort();
                if (strncmp(tc, "exit", 4) == 0)  return 42;
                if (strncmp(tc, "kill", 4) == 0)  raise(SIGKILL);  /* mimic OOM/jetsam */
                volatile int *p = NULL;  /* default: SIGSEGV */
                *p = 1;
            }
        }
    }
    int sub_i = main_find_global_subcommand(argc, argv);
    if (sub_i >= 1) {
        bool handled = false;
        int rc = main_dispatch_subcommand_normalized(argc, argv, sub_i, &handled);
        if (handled)
            return rc;
    }

    /* `dsco supervise [args...]` (or `dsco --supervise [args...]`) runs the
     * real dsco as a managed child: a higher-order watcher that catches every
     * crash/kill (incl. OOM SIGKILL), captures a backtrace via the debugger,
     * and restarts/rescues the session in realtime. The child gets
     * DSCO_NO_SUPERVISE=1 so it never recurses. */
    if (!getenv("DSCO_NO_SUPERVISE") &&
        argc >= 2 && (strcmp(argv[1], "supervise") == 0 ||
                      strcmp(argv[1], "--supervise") == 0)) {
        /* Hand the supervisor a clean argv whose [0] is the dsco binary and
         * whose tail is the post-"supervise" args (overwrite argv[1], which
         * held "supervise", with the binary path). child_argv stays NULL-
         * terminated because argv[argc] == NULL. */
        argv[1] = argv[0];
        return supervisor_run(argc - 1, argv + 1);
    }

    if (argc == 1) {
        bool auto_ok = !main_env_truthy(getenv("DSCO_NO_AUTO_INTERACTIVE"));
        if (!auto_ok || !isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) {
            usage(argv[0]);
            fprintf(stderr, "\nerror: prompt required (try -i for interactive mode)\n");
            perf_finish("prompt required");
            return getenv("DSCO_SUPERVISED") ? DSCO_EXIT_CONFIG : 1;
        }
    }

    bool pre_no_prompt_probe = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--workspace-status") == 0 ||
            strcmp(argv[i], "--setup-report") == 0 ||
            strcmp(argv[i], "--status") == 0 ||
            strcmp(argv[i], "--topology-list") == 0 ||
            strcmp(argv[i], "--topology-show") == 0 ||
            (i == 1 && strcmp(argv[i], "status") == 0)) {
            pre_no_prompt_probe = true;
            break;
        }
        if ((strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--exec") == 0) && i + 1 < argc) {
            const char *backend = argv[i + 1];
            if (strcmp(backend, "list") == 0 || strcmp(backend, "bench") == 0 ||
                strcmp(backend, "bench-tools") == 0 || strcmp(backend, "smoke") == 0 ||
                strcmp(backend, "smoke-full") == 0) {
                pre_no_prompt_probe = true;
                break;
            }
        }
    }
    if (pre_no_prompt_probe) {
        setenv("DSCO_SETUP_NO_AUTO_BOOTSTRAP", "1", 0);
        setenv("DSCO_CREDENTIAL_DISCOVERY_NO_PROMPT", "1", 0);
        setenv("DSCO_SECURE_STORE_NO_PROMPT", "1", 0);
    }

    int fast_rc = maybe_run_early_fast_path(argc, argv, runtime_profile);
    if (fast_rc >= 0) return fast_rc;

    /* Auto-supervise interactive sessions so terminal kills, OOM SIGKILL, and
     * crashes never lose the session.  Bare `dsco` or `dsco -i` in a TTY
     * re-execs as `dsco supervise <self> [args]` unless already supervised
     * (DSCO_NO_SUPERVISE=1) or opted out (DSCO_NO_AUTO_SUPERVISE=1).
     *
     * Kill vectors handled:
     *   Terminal close (SIGHUP):  supervisor catches, forwards to child,
     *     child autosaves+exits, supervisor relaunches (permanent restart).
     *   OOM SIGKILL (jetsam):     supervisor pre-empts with SIGTERM+restart.
     *   Crash (SIGSEGV/SIGBUS):   supervisor captures backtrace, restarts
     *     with DSCO_RESUME_AFTER_CRASH=1 so session continues.
     * Opt out with DSCO_NO_AUTO_SUPERVISE=1 or DSCO_SUPERVISE_RESTART=transient. */
    if (!getenv("DSCO_NO_SUPERVISE") && !getenv("DSCO_NO_AUTO_SUPERVISE")) {
        bool _bare_auto_interactive = (argc == 1) &&
                                      !main_env_truthy(getenv("DSCO_NO_AUTO_INTERACTIVE"));
        bool _is_interactive = _bare_auto_interactive;
        bool _local_flag = false;
        bool _local_has_prompt = false;
        for (int _k = 1; _k < argc && !_is_interactive; _k++) {
            if (strcmp(argv[_k], "-i") == 0 || strcmp(argv[_k], "--interactive") == 0 ||
                strcmp(argv[_k], "--tui") == 0 || strcmp(argv[_k], "--native") == 0 ||
                strcmp(argv[_k], "--hands-free") == 0 ||
                strcmp(argv[_k], "--luna-astra") == 0)
                _is_interactive = true;
            else if (strcmp(argv[_k], "--local") == 0)
                _local_flag = true;
            else if (strcmp(argv[_k], "--ollama") == 0)
                _local_flag = true;
            else if (strcmp(argv[_k], "--pull-and-use") == 0) {
                _local_flag = true;
                if (_k + 1 < argc)
                    _k++;
            }
            else if (strcmp(argv[_k], "-k") == 0 && _k + 1 < argc) {
                if (main_is_credential_env_name(argv[_k + 1]) &&
                    _k + 2 < argc &&
                    main_cli_token_looks_like_api_key(argv[_k + 2])) {
                    _k += 2;
                } else {
                    _k++;
                }
            }
            else if ((strcmp(argv[_k], "-m") == 0 ||
                      strcmp(argv[_k], "--model") == 0 ||
                      strcmp(argv[_k], "--profile") == 0 ||
                      strcmp(argv[_k], "--gov-model") == 0 ||
                      strcmp(argv[_k], "--mcp-server") == 0 ||
                      strcmp(argv[_k], "--mcp-servers") == 0 ||
                      strcmp(argv[_k], "--env-file") == 0 ||
                      strcmp(argv[_k], "--provider") == 0 ||
                      strcmp(argv[_k], "--exec") == 0 || strcmp(argv[_k], "-e") == 0) &&
                     _k + 1 < argc)
                _k++;
            else if ((strcmp(argv[_k], "-p") == 0 ||
                      strcmp(argv[_k], "--prompt") == 0 ||
                      strcmp(argv[_k], "--p") == 0) &&
                     _k + 1 < argc) {
                if (_local_flag)
                    _local_has_prompt = true;
                _k++;
            }
            else if (_local_flag && argv[_k][0] != '-')
                _local_has_prompt = true;
        }
        if (_local_flag && !_local_has_prompt)
            _is_interactive = true;
        if (_is_interactive && isatty(STDIN_FILENO) && isatty(STDERR_FILENO)) {
            int _sup_argc = argc + (_bare_auto_interactive ? 2 : 1);
            char **_sup_argv = (char **)malloc((size_t)(_sup_argc + 1) * sizeof(char *));
            if (_sup_argv) {
                int _dst = 0;
                _sup_argv[_dst++] = argv[0];
                _sup_argv[_dst++] = (char *)"supervise";
                if (_bare_auto_interactive)
                    _sup_argv[_dst++] = (char *)"-i";
                for (int _k = 1; _k < argc; _k++)
                    _sup_argv[_dst++] = argv[_k];
                _sup_argv[_dst] = NULL;
                /* permanent: supervisor keeps the session alive through clean exits
                 * (terminal close -> child autosaves+exits -> supervisor relaunches).
                 * Explicit /quit returns DSCO_EXIT_USER_REQUESTED so the supervisor stops. */
                setenv("DSCO_SUPERVISE_RESTART", "permanent", 0);
                main_restore_sealed_env_for_exec();
                execvp(_sup_argv[0], _sup_argv);
                free(_sup_argv);
                /* exec failed — fall through to run unsupervised */
                fprintf(stderr,
                        "[dsco] auto-supervise exec failed (%s) — running unsupervised\n",
                        strerror(errno));
            }
        }
    }

    dsco_startup_init(runtime_profile, startup_caps);

    /* Catch fatal signals on the primary path too (previously only sub-agents
     * installed these). On a real crash we dump a backtrace + crash log that
     * the supervisor reads to rescue the session. */
    main_install_crash_handlers();

    /* Bare `dsco` in a TTY drops into the interactive REPL.
     * Non-TTY (pipe/redirect) keeps the old behavior of printing usage + error,
     * so scripts that accidentally forget the prompt fail loudly instead of
     * hanging on stdin. Override with DSCO_NO_AUTO_INTERACTIVE=1. */
    if (argc == 1) {
        const char *no_auto = getenv("DSCO_NO_AUTO_INTERACTIVE");
        bool auto_ok = !(no_auto && (no_auto[0] == '1' || no_auto[0] == 't' || no_auto[0] == 'T'));
        if (auto_ok && isatty(STDIN_FILENO) && isatty(STDERR_FILENO)) {
            /* Synthesize argv as if user had passed -i so the rest of the
             * option parser / allows_no_prompt logic just works. */
            static char *synth_argv[2];
            static char iflag[] = "-i";
            synth_argv[0] = argv[0];
            synth_argv[1] = iflag;
            argv = synth_argv;
            argc = 2;
        } else {
            usage(argv[0]);
            fprintf(stderr, "\nerror: prompt required (try -i for interactive mode)\n");
            return getenv("DSCO_SUPERVISED") ? DSCO_EXIT_CONFIG : 1;
        }
    }

    const char *cli_profile = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            cli_profile = argv[i + 1];
            break;
        }
    }
    dsco_profile_t ignored_runtime_profile;
    if (cli_profile && cli_profile[0] &&
        !dsco_profile_parse(cli_profile, &ignored_runtime_profile)) {
        setenv("DSCO_PROFILE", cli_profile, 1);
    }

    bool arg_requests_setup = false;
    bool arg_skip_bootstrap = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0 ||
            strcmp(argv[i], "--luna-astra") == 0 ||
            strcmp(argv[i], "--workspace-status") == 0 ||
            strcmp(argv[i], "--setup-report") == 0 ||
            strcmp(argv[i], "--status") == 0 ||
            strcmp(argv[i], "--route-explain") == 0 ||
            strcmp(argv[i], "--subscription-lanes") == 0 ||
            strcmp(argv[i], "--subscription-bench") == 0 ||
            strcmp(argv[i], "--subscription-bench-rounds") == 0 ||
            strcmp(argv[i], "--subscription-bench-concurrency") == 0 ||
            strcmp(argv[i], "--subscription-bench-max-tokens") == 0 ||
            strcmp(argv[i], "--topology-list") == 0 ||
            strcmp(argv[i], "--topology-show") == 0 ||
            strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--exec") == 0) {
            arg_skip_bootstrap = true;
        }
        if (strcmp(argv[i], "--setup") == 0 ||
            strcmp(argv[i], "--setup-force") == 0 ||
            strcmp(argv[i], "--setup-report") == 0) {
            arg_requests_setup = true;
            break;
        }
    }

    /* Detect `login` / `status` subcommands early (before bootstrap) */
    bool arg_login  = false;
    bool arg_status = false;
    bool arg_metrics = false;
    if (arg_skip_bootstrap) {
        setenv("DSCO_SETUP_NO_AUTO_BOOTSTRAP", "1", 0);
        setenv("DSCO_CREDENTIAL_DISCOVERY_NO_PROMPT", "1", 0);
        setenv("DSCO_SECURE_STORE_NO_PROMPT", "1", 0);
    }
    if (argc >= 2 && strcmp(argv[1], "login") == 0)  arg_login  = true;
    if (argc >= 2 && strcmp(argv[1], "status") == 0) arg_status = true;
    if (argc >= 2 && strcmp(argv[1], "metrics") == 0) arg_metrics = true;
    for (int i = 1; i < argc && !arg_login && !arg_status; i++) {
        if (strcmp(argv[i], "--login") == 0)  { arg_login  = true; break; }
        if (strcmp(argv[i], "--status") == 0) { arg_status = true; break; }
    }

    const char *pre_setup_model = getenv("DSCO_MODEL");
    bool model_preexisted_setup = pre_setup_model && pre_setup_model[0];

    int loaded_env_count = dsco_setup_load_saved_env();
    if (cli_runtime_mode)
        main_apply_runtime_mode_flags(argc, argv);
    char bootstrap_msg[512];
    if (!arg_requests_setup && !arg_skip_bootstrap && !arg_login && !arg_status) {
        int bootstrap_state = dsco_setup_bootstrap_from_env(bootstrap_msg, sizeof(bootstrap_msg));
        if (bootstrap_state > 0) {
            fprintf(stderr, "%s\n", bootstrap_msg);
            loaded_env_count += dsco_setup_load_saved_env();
        }
    }

    if (arg_login)  return run_login_flow();
    if (arg_status) return run_status_flow();

    if (arg_metrics) {
        metrics_format_t fmt = METRICS_FORMAT_JSON;
        const char *out_path = NULL;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--format") == 0 && i + 1 < argc) {
                i++;
                if (strcmp(argv[i], "csv") == 0) fmt = METRICS_FORMAT_CSV;
                else if (strcmp(argv[i], "heatgraph") == 0) fmt = METRICS_FORMAT_HEATGRAPH;
                else fmt = METRICS_FORMAT_JSON;
            } else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
                out_path = argv[++i];
            }
        }
        return supervisor_metrics_dump(fmt, out_path);
    }

    const char *api_key = NULL;
    const char *env_model = getenv("DSCO_MODEL");
    if (model_value_is_blank_default(env_model)) {
        if (env_model)
            unsetenv("DSCO_MODEL");
        env_model = NULL;
    }
    bool model_from_env = env_model && env_model[0];
    if (model_from_env && !model_preexisted_setup &&
        is_legacy_sonnet_default_model(env_model)) {
        unsetenv("DSCO_MODEL");
        env_model = NULL;
        model_from_env = false;
    }
    const char *model = model_from_env ? env_model : DEFAULT_MODEL;
    char *oneshot_prompt = NULL;
    bool timeline_server_mode = false;
    bool setup_mode = false;
    bool setup_force = false;
    bool setup_report_mode = false;
    bool workspace_bootstrap_mode = false;
    bool workspace_status_mode = false;
    int timeline_port = 8421;
    const char *timeline_instance_filter = NULL;
    const char *topology_name = NULL;
    bool topology_auto = false;
    bool topology_list_mode = false;
    const char *topology_show_name = NULL;
    bool topology_show_mode = false;
    const char *exec_backend = NULL;  /* "claude", "codex", "auto", "list" */
    bool exec_backend_is_provider_pin = false;
    char **exec_extra = NULL;         /* passthrough args after -- */
    int exec_nextra = 0;
    bool user_set_model = false;
    bool jev_route_only = false;
    char jev_selected_model[128] = {0};
    bool local_mode = false;
    const char *local_provider = DSCO_LOCAL_PROVIDER;
    const char *ollama_pull_model = NULL;
    char ollama_model_buf[192] = "";
    bool ui_mode = false;
    int ui_port = 3141;
    bool orchestrate_mode = false;
    bool provider_fabric_mode = false;
    bool subscription_lanes_mode = false;
    bool subscription_bench_mode = false;
    int subscription_bench_rounds = 1;
    int subscription_bench_concurrency = 1;
    int subscription_bench_max_tokens = 64;
    const char *provider_fabric_run_mode = NULL;
    int provider_fabric_max_agents = -1;
    int provider_fabric_replicas = -1;
    int provider_fabric_fugu_replicas = -1;
    int provider_fabric_timeout = -1;
    int provider_society_rounds = -1;
    int provider_society_time_budget = -1;
    double provider_society_budget_usd = -1.0;
    int provider_society_member_turns = -1;
    int provider_society_chair_turns = -1;
    int provider_society_min_rounds = -1;
    int provider_society_quorum = -1;
    double provider_society_chair_reserve = -1;
    double provider_society_quorum_grace = -1;
    double provider_society_reserve_multiplier = -1;
    bool provider_society_fixed_rounds = false;
    const char *provider_fabric_fugu_model = NULL;
    bool provider_fabric_include_metered = false;
    bool interactive_mode = false;
    bool mux_mode = false;
    const char *mux_initial_root = NULL;
    const char *worker_model = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("dsco v%s (built %s, %s)\n", DSCO_VERSION, BUILD_DATE, GIT_HASH);
            free(oneshot_prompt);
            return 0;
        }
        if (strcmp(argv[i], "--models-json") == 0) {
            print_models_json();
            free(oneshot_prompt);
            return 0;
        }
        if (strcmp(argv[i], "--codex-models") == 0) {
            int rc = print_codex_models(false);
            free(oneshot_prompt);
            return rc;
        }
        if (strcmp(argv[i], "--codex-models-json") == 0) {
            int rc = print_codex_models(true);
            free(oneshot_prompt);
            return rc;
        }
        if (strcmp(argv[i], "--or-models") == 0) {
            int rc = print_or_models(false);
            free(oneshot_prompt);
            return rc;
        }
        if (strcmp(argv[i], "--or-models-json") == 0) {
            int rc = print_or_models(true);
            free(oneshot_prompt);
            return rc;
        }
        if (strcmp(argv[i], "--route") == 0) {
            const char *arg = (i + 1 < argc) ? argv[i + 1] : NULL;
            int rc = print_route(arg);
            free(oneshot_prompt);
            return rc;
        }
        if (strcmp(argv[i], "--tools-json") == 0) {
            main_tools_init_for_runtime(runtime_profile);
            int count = 0;
            const tool_def_t *tools = tools_get_all(&count);
            printf("[");
            for (int j = 0; j < count; j++) {
                const tool_def_t *t = &tools[j];
                if (!t->name) continue;
                if (j > 0) printf(",");
                /* description needs JSON string escaping */
                printf("{\"name\":\"%s\",\"description\":\"", t->name);
                const char *d = t->description ? t->description : "";
                for (; *d; d++) {
                    if (*d == '"')       printf("\\\"");
                    else if (*d == '\\') printf("\\\\");
                    else if (*d == '\n') printf("\\n");
                    else if (*d == '\r') printf("\\r");
                    else if (*d == '\t') printf("\\t");
                    else                 putchar(*d);
                }
                printf("\",\"input_schema\":%s}",
                       (t->input_schema_json && t->input_schema_json[0])
                           ? t->input_schema_json
                           : "{\"type\":\"object\",\"properties\":{}}");
            }
            printf("]\n");
            free(oneshot_prompt);
            return 0;
        }
        if (strcmp(argv[i], "--anim") == 0) {
            /* --anim <kind|json> [json] — run a direct-to-terminal cell
             * animation (life|rule|attractor|rain). Animation needs real time
             * and a TTY, so it lives here on the direct path, not as a tool.
             *   ./dsco --anim life
             *   ./dsco --anim '{"kind":"life","pattern":"gun"}'
             *   ./dsco --anim rule '{"rule":30}' */
            char jbuf[2048];
            const char *a1 = (i + 1 < argc) ? argv[++i] : "life";
            const char *spec = jbuf;
            if (a1[0] == '{') {
                spec = a1;
            } else if (i + 1 < argc && argv[i + 1][0] == '{') {
                const char *extra = argv[++i];
                snprintf(jbuf, sizeof jbuf, "{\"kind\":\"%s\",%s", a1, extra + 1);
            } else {
                snprintf(jbuf, sizeof jbuf, "{\"kind\":\"%s\"}", a1);
            }
            int frames = anim_dispatch(spec);
            free(oneshot_prompt);
            return frames >= 0 ? 0 : 1;
        }
        if (strcmp(argv[i], "--jev-route") == 0) {
            if (i + 1 >= argc) { fprintf(stderr,"--jev-route requires TASK\n"); return 2; }
            jev_route_only = true;
            main_prompt_append_arg(&oneshot_prompt, argv[++i]);
            continue;
        }
        if (strcmp(argv[i], "--tool-exec-raw") == 0 && i + 2 < argc) {
            /* --tool-exec-raw <name> <json> — execute a single tool and write its
             * result straight to the terminal (real newlines + ANSI), unescaped.
             * For visual tools (plot, pets, …) whose output is art, not data,
             * `--tool-exec`'s JSON escaping renders newlines as literal "\n". */
            const char *tname = argv[++i];
            const char *tjson = argv[++i];
            bool mcp_handled = false;
            int mcp_rc = run_selected_mcp_tool_exec(tname, tjson, true, &mcp_handled);
            if (mcp_handled) {
                free(oneshot_prompt);
                return mcp_rc;
            }
            main_tools_init_for_runtime(runtime_profile);
            /* Raw dump is for humans (plot/avatar art) — never apply the agent
             * loop's context-economy truncation, or the render gets cut off. */
            tools_set_inline_truncation(false);
            char result[256 * 1024] = {0};
            bool ok = tools_execute(tname, tjson, result, sizeof(result));
            tool_content_t *images = tool_content_take();
            if (images) {
                (void)tool_content_merge(images);
                main_print_tool_exec_json(ok, result);
            } else {
                (void)write(STDOUT_FILENO, result, strlen(result));
                size_t rlen = strlen(result);
                if (rlen == 0 || result[rlen - 1] != '\n')
                    (void)write(STDOUT_FILENO, "\n", 1);
            }
            free(oneshot_prompt);
            return ok ? 0 : 1;
        }
        if (strcmp(argv[i], "--tool-exec") == 0 && i + 2 < argc) {
            /* --tool-exec <name> <json>  — execute a single tool and print result */
            const char *tname  = argv[++i];
            const char *tjson  = argv[++i];
            bool mcp_handled = false;
            int mcp_rc = run_selected_mcp_tool_exec(tname, tjson, false, &mcp_handled);
            if (mcp_handled) {
                free(oneshot_prompt);
                return mcp_rc;
            }
            main_tools_init_for_runtime(runtime_profile);
            /* Honor the same opt-in headless MCP attach used by the one-shot
             * agent path, so builtins such as discover_tools/load_tools can see
             * attached MCP tools here too. Inert unless the env gate is set. */
            (void)oneshot_mcp_attach();
            char result[256 * 1024] = {0};
            bool ok = tools_execute(tname, tjson, result, sizeof(result));
            main_print_tool_exec_json(ok, result);
            free(oneshot_prompt);
            return ok ? 0 : 1;
        }
        if (strcmp(argv[i], "--") == 0) {
            /* Everything after -- is passthrough to the executor */
            exec_extra = argv + i + 1;
            exec_nextra = argc - i - 1;
            break;
        }
        if ((strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--model") == 0) && i + 1 < argc) {
            model = argv[++i];
            user_set_model = true;
        } else if (strcmp(argv[i], "-p") == 0 ||
                   strcmp(argv[i], "--prompt") == 0 ||
                   strcmp(argv[i], "--p") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires PROMPT\n", argv[i]);
                free(oneshot_prompt);
                return 1;
            }
            main_prompt_append_arg(&oneshot_prompt, argv[++i]);
        } else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            const char *key_arg = argv[++i];
            const char *key_value = NULL;
            char key_env_name[128];
            if (main_parse_credential_assignment(key_arg, key_env_name,
                                                 sizeof(key_env_name),
                                                 &key_value)) {
                if (!main_store_cli_credential(key_env_name, key_value)) {
                    fprintf(stderr, "error: failed to store credential for %s\n", key_env_name);
                    free(oneshot_prompt);
                    return 1;
                }
                api_key = key_value;
            } else if (main_is_credential_env_name(key_arg) &&
                       i + 1 < argc &&
                       main_cli_token_looks_like_api_key(argv[i + 1])) {
                key_value = argv[++i];
                if (!main_store_cli_credential(key_arg, key_value)) {
                    fprintf(stderr, "error: failed to store credential for %s\n", key_arg);
                    free(oneshot_prompt);
                    return 1;
                }
                api_key = key_value;
            } else {
                api_key = key_arg;
            }
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            i++;
        } else if ((strcmp(argv[i], "--mcp-server") == 0 ||
                    strcmp(argv[i], "--mcp-servers") == 0) &&
                   i + 1 < argc) {
            setenv("DSCO_MCP_SERVER", argv[++i], 1);
        } else if (strcmp(argv[i], "--env-file") == 0 && i + 1 < argc) {
            setenv("DSCO_ENV_FILE", argv[++i], 1);
        } else if (strcmp(argv[i], "--effort") == 0 && i + 1 < argc) {
            const char *effort = argv[++i];
            if (!dsco_effort_is_valid(effort)) {
                fprintf(stderr, "error: invalid --effort \"%.*s\"; must be one of: %s\n",
                        32, effort, dsco_effort_options());
                free(oneshot_prompt);
                return 1;
            }
            setenv("DSCO_EFFORT", effort, 1);
        } else if (strcmp(argv[i], "--setup") == 0) {
            setup_mode = true;
        } else if (strcmp(argv[i], "--setup-force") == 0) {
            setup_mode = true;
            setup_force = true;
        } else if (strcmp(argv[i], "--setup-report") == 0) {
            setup_mode = true;
            setup_report_mode = true;
        } else if (strcmp(argv[i], "--workspace-bootstrap") == 0) {
            workspace_bootstrap_mode = true;
        } else if (strcmp(argv[i], "--workspace-status") == 0) {
            workspace_status_mode = true;
        } else if (strcmp(argv[i], "--timeline-server") == 0) {
            timeline_server_mode = true;
        } else if (strcmp(argv[i], "--timeline-port") == 0 && i + 1 < argc) {
            timeline_port = atoi(argv[++i]);
            if (timeline_port <= 0 || timeline_port > 65535) {
                fprintf(stderr, "error: invalid timeline port\n");
                free(oneshot_prompt);
                return 1;
            }
        } else if (strcmp(argv[i], "--timeline-instance") == 0 && i + 1 < argc) {
            timeline_instance_filter = argv[++i];
        } else if (strcmp(argv[i], "--topology") == 0 && i + 1 < argc) {
            topology_name = argv[++i];
        } else if (strcmp(argv[i], "--topology-auto") == 0) {
            topology_auto = true;
        } else if (strcmp(argv[i], "--topology-list") == 0) {
            topology_list_mode = true;
        } else if (strcmp(argv[i], "--topology-show") == 0) {
            topology_show_mode = true;
            if (i + 1 < argc && argv[i+1][0] != '-')
                topology_show_name = argv[++i];
        } else if (strcmp(argv[i], "--ui") == 0 || strcmp(argv[i], "-ui") == 0) {
            ui_mode = true;
            /* Optional port: --ui 8080 | -ui 8080 */
            if (i + 1 < argc && argv[i+1][0] != '-') {
                int p = atoi(argv[i+1]);
                if (p > 0 && p <= 65535) { ui_port = p; i++; }
            }
        } else if (strcmp(argv[i], "--local") == 0) {
            local_mode = true;
        } else if (strcmp(argv[i], "--ollama") == 0) {
            local_mode = true;
            local_provider = DSCO_OLLAMA_PROVIDER;
            if (!user_set_model && !ollama_pull_model)
                model = DSCO_OLLAMA_MODEL;
        } else if (strcmp(argv[i], "--pull-and-use") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '-') {
                fprintf(stderr, "error: --pull-and-use requires an Ollama model name\n");
                free(oneshot_prompt);
                return 1;
            }
            ollama_pull_model = argv[++i];
            local_mode = true;
            local_provider = DSCO_OLLAMA_PROVIDER;
            int n = snprintf(ollama_model_buf, sizeof(ollama_model_buf), "%s:%s",
                             DSCO_OLLAMA_PROVIDER, ollama_pull_model);
            if (n < 0 || (size_t)n >= sizeof(ollama_model_buf)) {
                fprintf(stderr, "error: Ollama model name is too long\n");
                free(oneshot_prompt);
                return 1;
            }
            model = ollama_model_buf;
            user_set_model = true;
        } else if (strcmp(argv[i], "--cheap") == 0 || strcmp(argv[i], "-C") == 0) {
            g_cheap_mode = 1;
        } else if (strcmp(argv[i], "--autonomous") == 0 ||
                   strcmp(argv[i], "--auto-approve") == 0 ||
                   strcmp(argv[i], "--no-approval-prompts") == 0 ||
                   strcmp(argv[i], "--sandboxed") == 0 ||
                   strcmp(argv[i], "--dev") == 0 ||
                   strcmp(argv[i], "--sandbox-mode") == 0 ||
                   strcmp(argv[i], "--systems-agent") == 0 ||
                   strcmp(argv[i], "--cloud-runtime") == 0 ||
                   strcmp(argv[i], "--byok-cloud") == 0 ||
                   strcmp(argv[i], "--resume") == 0 ||
                   strcmp(argv[i], "--resume-last") == 0) {
            /* Applied by main_apply_runtime_mode_flags() before startup and
             * again after saved env is loaded. Keep parser branch so mode flags
             * do not become prompt text. */
        } else if (strcmp(argv[i], "--approval-mode") == 0 && i + 1 < argc) {
            i++;
        } else if (strcmp(argv[i], "--trust-tier") == 0 && i + 1 < argc) {
            i++;
        } else if (strcmp(argv[i], "--gov-model") == 0 && i + 1 < argc) {
            i++;
        } else if (strcmp(argv[i], "--luna-astra") == 0) {
            orchestrate_mode = true;
            if (!user_set_model) {
                model = DEFAULT_MODEL;
                user_set_model = true;
            }
            if (!worker_model)
                worker_model = DEFAULT_SUBAGENT_MODEL;
        } else if (strcmp(argv[i], "--orchestrate") == 0 || strcmp(argv[i], "-O") == 0) {
            orchestrate_mode = true;
        } else if (strcmp(argv[i], "--subscription-lanes") == 0) {
            subscription_lanes_mode = true;
        } else if (strcmp(argv[i], "--subscription-bench") == 0) {
            subscription_bench_mode = true;
        } else if (strcmp(argv[i], "--subscription-bench-rounds") == 0) {
            char *end = NULL;
            long value = i + 1 < argc ? strtol(argv[++i], &end, 10) : 0;
            if (!end || *end || value < 1 || value > 20) {
                fprintf(stderr, "error: --subscription-bench-rounds requires 1..20\n");
                free(oneshot_prompt);
                return 1;
            }
            subscription_bench_mode = true;
            subscription_bench_rounds = (int)value;
        } else if (strcmp(argv[i], "--subscription-bench-concurrency") == 0) {
            char *end = NULL;
            long value = i + 1 < argc ? strtol(argv[++i], &end, 10) : 0;
            if (!end || *end || value < 1 || value > 16) {
                fprintf(stderr, "error: --subscription-bench-concurrency requires 1..16\n");
                free(oneshot_prompt);
                return 1;
            }
            subscription_bench_mode = true;
            subscription_bench_concurrency = (int)value;
        } else if (strcmp(argv[i], "--subscription-bench-max-tokens") == 0) {
            char *end = NULL;
            long value = i + 1 < argc ? strtol(argv[++i], &end, 10) : 0;
            if (!end || *end || value < 16 || value > 4096) {
                fprintf(stderr, "error: --subscription-bench-max-tokens requires 16..4096\n");
                free(oneshot_prompt);
                return 1;
            }
            subscription_bench_mode = true;
            subscription_bench_max_tokens = (int)value;
        } else if (strcmp(argv[i], "--provider-fabric") == 0 ||
                   strcmp(argv[i], "--fabric") == 0) {
            provider_fabric_mode = true;
            if (!provider_fabric_run_mode)
                provider_fabric_run_mode = "race";
        } else if (strcmp(argv[i], "--machine-society") == 0 ||
                   strcmp(argv[i], "--provider-society") == 0) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
        } else if (strcmp(argv[i], "--provider-fabric-race") == 0 ||
                   strcmp(argv[i], "--fabric-race") == 0) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "race";
        } else if (strcmp(argv[i], "--provider-fabric-spawn") == 0 ||
                   strcmp(argv[i], "--fabric-spawn") == 0) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "spawn";
        } else if (strcmp(argv[i], "--provider-fabric-collect") == 0 ||
                   strcmp(argv[i], "--fabric-collect") == 0) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "collect";
        } else if (strcmp(argv[i], "--fabric-mode") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = argv[++i];
        } else if (strcmp(argv[i], "--fabric-max-agents") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_max_agents = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--fabric-replicas") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_replicas = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--fugu-replicas") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_fugu_replicas = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--fabric-timeout") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_timeout = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-rounds") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_rounds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-time-budget") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_time_budget = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-budget-usd") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_budget_usd = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--society-member-turns") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_member_turns = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-chair-turns") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_chair_turns = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-min-rounds") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_min_rounds = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-quorum") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_quorum = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--society-chair-reserve") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_chair_reserve = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--society-quorum-grace") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_quorum_grace = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--society-reserve-multiplier") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_reserve_multiplier = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--society-fixed-rounds") == 0) {
            provider_fabric_mode = true;
            provider_fabric_run_mode = "society";
            provider_society_fixed_rounds = true;
        } else if (strcmp(argv[i], "--fabric-fugu-model") == 0 && i + 1 < argc) {
            provider_fabric_mode = true;
            provider_fabric_fugu_model = argv[++i];
        } else if (strcmp(argv[i], "--fabric-include-metered") == 0 ||
                   strcmp(argv[i], "--include-metered") == 0) {
            provider_fabric_mode = true;
            provider_fabric_include_metered = true;
        } else if (strcmp(argv[i], "--mux") == 0 || strcmp(argv[i], "mux") == 0) {
            mux_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                mux_initial_root = argv[++i];
            }
        } else if (strcmp(argv[i], "--worker") == 0 ||
                   strcmp(argv[i], "--worker-lite") == 0) {
            /* Spawned by the mux. The project id arg (next token) is informational
             * — env DSCO_PROJECT_ID is already set, and cwd was set by the parent. */
            interactive_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') i++;
        } else if (strcmp(argv[i], "--interactive") == 0 || strcmp(argv[i], "-i") == 0) {
            interactive_mode = true;
        } else if (strcmp(argv[i], "--hands-free") == 0) {
            interactive_mode = true;
            agent_set_initial_voice(true);
        } else if (strcmp(argv[i], "--tui") == 0) {
            /* Explicit CLI choice overrides saved environment preference. */
            setenv("DSCO_PIXEL_TUI", "0", 1);
            interactive_mode = true;
        } else if (strcmp(argv[i], "--native") == 0) {
            /* Explicit CLI choice overrides saved environment preference. */
            setenv("DSCO_PIXEL_TUI", "1", 1);
            interactive_mode = true;
        } else if ((strcmp(argv[i], "-M") == 0 || strcmp(argv[i], "--worker-model") == 0) && i + 1 < argc) {
            worker_model = argv[++i];
        } else if ((strcmp(argv[i], "--exec") == 0 || strcmp(argv[i], "-e") == 0) && i + 1 < argc) {
            exec_backend = argv[++i];
            exec_backend_is_provider_pin = false;
        } else if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) {
            exec_backend = argv[++i];
            exec_backend_is_provider_pin = true;
        } else {
            if (argv[i][0] == '-') {
                fprintf(stderr, "error: unknown option: %s\n", argv[i]);
                fprintf(stderr, "hint: use --prompt %s for prompt text that starts with '-'\n",
                        argv[i]);
                free(oneshot_prompt);
                return 1;
            }
            main_prompt_append_arg(&oneshot_prompt, argv[i]);
        }
    }

    if (local_mode) {
        g_provider_override = local_provider;
        if (!user_set_model) {
            if (strcmp(local_provider, DSCO_OLLAMA_PROVIDER) == 0) {
                model = DSCO_OLLAMA_MODEL;
            } else {
                model = DSCO_LOCAL_MODEL;
            }
        }
        if (ollama_pull_model) {
            int pull_rc = main_ollama_pull_model(ollama_pull_model);
            if (pull_rc != 0) {
                free(oneshot_prompt);
                return pull_rc;
            }
        }
        if (!oneshot_prompt)
            interactive_mode = true;
    }

    if (!local_mode && api_key && api_key[0]) {
        const char *key_provider = provider_publish_api_key_env(api_key);
        if (key_provider && !user_set_model && !model_from_env) {
            const char *km =
                provider_primary_model_for(key_provider, prompt_looks_code_task(oneshot_prompt));
            if (km && km[0]) {
                model = km;
            }
        }
    }

    if (!local_mode && !user_set_model && !model_from_env &&
        main_core_executor_key_present(api_key)) {
        model = provider_select_default_primary_model(prompt_looks_code_task(oneshot_prompt));
    }

    /* The baked no-argument runtime defaults to the native OpenAI Codex lane. Keep
     * explicit model/provider/key/DSCO_EXEC choices layerable, but do not let
     * ambient credential discovery silently replace the issued default. */
    if (!local_mode && !exec_backend && !api_key && !user_set_model && !model_from_env) {
        model = DEFAULT_MODEL;
        g_provider_override = DEFAULT_PROVIDER;
    }

    if (!subscription_lanes_mode && !subscription_bench_mode && !provider_fabric_mode &&
        oneshot_prompt && !user_set_model && !exec_backend &&
        !interactive_mode && !local_mode && !orchestrate_mode && !topology_name &&
        !topology_auto && !topology_list_mode && !topology_show_mode && !setup_mode &&
        !setup_report_mode && !workspace_bootstrap_mode && !workspace_status_mode &&
        !timeline_server_mode && !ui_mode && !mux_mode &&
        prompt_looks_provider_fabric_task(oneshot_prompt)) {
        provider_fabric_mode = true;
        provider_fabric_run_mode = "race";
    }

    if (api_key && api_key[0] && !oneshot_prompt && !interactive_mode &&
        !exec_backend && !provider_fabric_mode && !setup_mode && !setup_report_mode &&
        !workspace_bootstrap_mode && !workspace_status_mode &&
        !timeline_server_mode && !topology_list_mode && !topology_show_mode &&
        !ui_mode && isatty(STDIN_FILENO) && isatty(STDERR_FILENO)) {
        interactive_mode = true;
    }
    if (cli_runtime_mode && !oneshot_prompt && !interactive_mode &&
        !exec_backend && !provider_fabric_mode && !setup_mode && !setup_report_mode &&
        !workspace_bootstrap_mode && !workspace_status_mode &&
        !timeline_server_mode && !topology_list_mode && !topology_show_mode &&
        !ui_mode && isatty(STDIN_FILENO) && isatty(STDERR_FILENO)) {
        interactive_mode = true;
    }

    /* Compile-time --interactive default (DSCO_INTERACTIVE_DEFAULT=1, set by
     * main_apply_compile_time_defaults). In a TTY with no one-shot prompt and
     * no competing mode selected, drop into the REPL. Non-TTY, one-shot, and
     * subcommand paths are unaffected. */
    if (getenv("DSCO_INTERACTIVE_DEFAULT") && !oneshot_prompt && !interactive_mode &&
        !exec_backend && !provider_fabric_mode && !local_mode && !orchestrate_mode &&
        !topology_name && !topology_auto && !topology_list_mode && !topology_show_mode &&
        !setup_mode && !setup_report_mode && !workspace_bootstrap_mode &&
        !workspace_status_mode && !timeline_server_mode && !mux_mode && !ui_mode &&
        isatty(STDIN_FILENO) && isatty(STDERR_FILENO)) {
        interactive_mode = true;
    }

    if (!exec_backend && !local_mode) {
        const char *env_exec = main_saved_native_provider(getenv("DSCO_EXEC"));
        const native_provider_t *env_np =
            (env_exec && env_exec[0]) ? native_find(env_exec) : NULL;
        const provider_profile_t *env_profile =
            (env_exec && env_exec[0]) ? provider_profile_find(env_exec) : NULL;
        bool env_profile_pin =
            env_profile && provider_profile_transport_supported(env_profile) &&
            strcmp(env_exec, env_profile->name) == 0;
        const char *env_provider =
            env_np ? env_np->name : (env_profile_pin ? env_profile->name : NULL);
        if (env_provider) {
            const char *model_provider =
                user_set_model ? provider_detect(model, api_key) : NULL;
            bool codex_openai_model =
                model_provider && strcmp(env_provider, "openai-codex") == 0 &&
                strcmp(model_provider, "openai") == 0;
            bool explicit_other_provider =
                model_provider && strcmp(model_provider, env_provider) != 0 &&
                !codex_openai_model;
            if (!explicit_other_provider) {
                g_provider_override = env_provider;
                const char *env_model_default = env_np
                    ? native_default_model_for_setting(env_np, env_exec)
                    : env_profile->default_model;
                if (!user_set_model && !model_from_env && env_model_default) {
                    model = env_model_default;
                }
            }
        }
    }

    /* External harnesses are reachable only through an explicit --exec.
     * Missing native credentials never silently launch another CLI. */

    /* DSCO_CHEAP env var: "1" or "true" enables cheap mode */
    if (!g_cheap_mode) {
        const char *env_cheap = getenv("DSCO_CHEAP");
        if (env_cheap && (env_cheap[0] == '1' || env_cheap[0] == 't' || env_cheap[0] == 'T'))
            g_cheap_mode = 1;
    }

    /* Output guard redirects stdout/stderr through helper threads. That is fine
     * for native execution, but it breaks external CLI exec because execvp()
     * replaces those helper threads. Only explicit --exec uses that path. */
    if (!interactive_mode && !(exec_backend && exec_backend[0])) {
        (void)output_guard_init();
    }
    TRACE_INFO("main start");

    bool allows_no_prompt =
        interactive_mode ||
        setup_mode || setup_report_mode ||
        workspace_bootstrap_mode || workspace_status_mode ||
        timeline_server_mode || topology_list_mode || topology_show_mode ||
        ui_mode || subscription_lanes_mode || subscription_bench_mode ||
        (exec_backend && exec_backend[0]);
    if (!oneshot_prompt && !allows_no_prompt) {
        usage(argv[0]);
        fprintf(stderr, "\nerror: prompt required\n");
        return 1;
    }

    {
        char workspace_summary[768];
        int ws_created = dsco_workspace_bootstrap(workspace_summary, sizeof(workspace_summary));
        if (ws_created < 0) {
            fprintf(stderr, "warning: %s\n", workspace_summary);
        } else if (workspace_bootstrap_mode) {
            printf("%s\n", workspace_summary);
            free(oneshot_prompt);
            return 0;
        } else if (ws_created > 0) {
            fprintf(stderr, "%s\n", workspace_summary);
        }
    }

    if (workspace_status_mode) {
        dsco_workspace_status_t st;
        char workspace_summary[768];
        if (dsco_workspace_status(&st, workspace_summary, sizeof(workspace_summary)) < 0) {
            fprintf(stderr, "workspace status failed\n");
            free(oneshot_prompt);
            return 1;
        }
        printf("%s\n", workspace_summary);
        free(oneshot_prompt);
        return 0;
    }

    if (topology_list_mode) {
        print_topology_list();
        free(oneshot_prompt);
        return 0;
    }

    if (topology_show_mode) {
        print_topology_show(topology_show_name);
        free(oneshot_prompt);
        return 0;
    }

    if (setup_mode) {
        if (setup_report_mode) {
            char report[32768];
            if (dsco_setup_report(report, sizeof(report)) < 0) {
                fprintf(stderr, "setup report failed\n");
                free(oneshot_prompt);
                return 1;
            }
            printf("%s", report);
            free(oneshot_prompt);
            return 0;
        }

        char summary[768];
        int discovered = dsco_setup_autopopulate(setup_force, true, summary, sizeof(summary));
        if (discovered < 0) {
            fprintf(stderr, "%s\n", summary);
            free(oneshot_prompt);
            return 1;
        }
        printf("%s\n", summary);
        printf("profile=%s env_file=%s\n",
               dsco_setup_profile_name(), dsco_setup_env_path());
        if (loaded_env_count > 0) {
            printf("startup loaded %d key(s) from %s\n",
                   loaded_env_count, dsco_setup_env_path());
        }
        free(oneshot_prompt);
        return 0;
    }

    if (ui_mode) {
        /* Launch the FastAPI web UI server */
        char server_path[PATH_MAX];
        /* Try: <binary_dir>/../web/server.py, then ./web/server.py */
        char exe_path[PATH_MAX];
        bool found_server = false;
#ifdef __APPLE__
        uint32_t exe_size = sizeof(exe_path);
        if (_NSGetExecutablePath(exe_path, &exe_size) == 0) {
#elif defined(__linux__)
        if (readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1) > 0) {
#else
        if (0) {
#endif
            char *resolved = realpath(exe_path, NULL);
            if (resolved) {
                char *dir = dirname(resolved);
                snprintf(server_path, sizeof(server_path), "%s/../web/server.py", dir);
                char *sp = realpath(server_path, NULL);
                if (sp) { strncpy(server_path, sp, sizeof(server_path) - 1); free(sp); found_server = true; }
                free(resolved);
            }
        }
        if (!found_server) {
            snprintf(server_path, sizeof(server_path), "%s/web/server.py", getenv("PWD") ? getenv("PWD") : ".");
        }

        char port_str[16], cwd_str[PATH_MAX];
        snprintf(port_str, sizeof(port_str), "%d", ui_port);
        if (!getcwd(cwd_str, sizeof(cwd_str))) strncpy(cwd_str, ".", sizeof(cwd_str));

        fprintf(stderr,
            "\033[36m"
            "  dsco --ui launching web server...\n"
            "  server: %s\n"
            "  port:   %s\n"
            "  dir:    %s\n"
            "\033[0m\n", server_path, port_str, cwd_str);

        free(oneshot_prompt);

        /* Prefer the project-local venv (has fastapi, anthropic, etc.); fall
         * back to system python3 if the venv doesn't exist. */
        char venv_python[PATH_MAX];
        snprintf(venv_python, sizeof(venv_python), "%s/.web-venv/bin/python",
                 cwd_str);
        if (access(venv_python, X_OK) == 0) {
            execlp(venv_python, venv_python, server_path,
                   "--port", port_str,
                   "--dir", cwd_str,
                   "--model", model,
                   "--open",
                   (char *)NULL);
        } else {
            execlp("python3", "python3", server_path,
                   "--port", port_str,
                   "--dir", cwd_str,
                   "--model", model,
                   "--open",
                   (char *)NULL);
        }
        /* Only reached on exec failure */
        perror("failed to launch web UI (is python3 + fastapi installed?)");
        fprintf(stderr, "  install deps: uv pip install --python .web-venv/bin/python -r web/requirements.txt\n");
        return 1;
    }

    if (timeline_server_mode) {
        if (!baseline_start(model, "timeline-server")) {
            fprintf(stderr, "error: failed to start baseline sqlite storage\n");
            return 1;
        }
        chronicle_start(&(chronicle_start_opts_t){.provider = "local",
                                                  .model = model,
                                                  .mode = "activity-server",
                                                  .instance_id = baseline_instance_id()});
        baseline_log("setup", "env_loaded", dsco_setup_env_path(), NULL);
        if (loaded_env_count > 0) {
            char msg[128];
            snprintf(msg, sizeof(msg), "loaded %d key(s) from setup env", loaded_env_count);
            baseline_log("setup", "keys_loaded", msg, NULL);
        }
        int rc = baseline_serve_http(timeline_port, timeline_instance_filter);
        chronicle_stop();
        baseline_stop();
        return rc == 0 ? 0 : 1;
    }

    dsco_http_global_init();

    /* Model catalogs were loaded and their refresh requested before dispatch. */

    if (subscription_lanes_mode) {
        int rc = dsco_subscription_lanes_print_json(stdout, api_key);
        free(oneshot_prompt);
        return rc;
    }

    if (subscription_bench_mode) {
        dsco_subscription_bench_options_t options = {
            .prompt = oneshot_prompt,
            .fallback_api_key = api_key,
            .rounds = subscription_bench_rounds,
            .concurrency_per_lane = subscription_bench_concurrency,
            .max_tokens = subscription_bench_max_tokens,
        };
        int rc = dsco_subscription_bench_run(stdout, &options);
        free(oneshot_prompt);
        return rc;
    }

    if (provider_fabric_mode) {
        const char *fabric_mode = provider_fabric_run_mode ? provider_fabric_run_mode : "race";
        main_tools_init_for_runtime(runtime_profile);
        tools_set_runtime_api_key(api_key);
        tools_set_runtime_model(model);

        struct sigaction fabric_sigint, old_sigint;
        memset(&fabric_sigint, 0, sizeof(fabric_sigint));
        fabric_sigint.sa_handler = main_fabric_sigint_handler;
        sigemptyset(&fabric_sigint.sa_mask);
        sigaction(SIGINT, &fabric_sigint, &old_sigint);

        jbuf_t spec;
        jbuf_init(&spec, strlen(oneshot_prompt ? oneshot_prompt : "") + 512);
        jbuf_append(&spec, "{\"action\":\"provider_fabric\",\"task\":");
        jbuf_append_json_str(&spec, oneshot_prompt);
        jbuf_append(&spec, ",\"mode\":");
        jbuf_append_json_str(&spec, fabric_mode);
        if (provider_fabric_max_agents > 0)
            jbuf_appendf(&spec, ",\"max_agents\":%d", provider_fabric_max_agents);
        if (provider_fabric_replicas > 0)
            jbuf_appendf(&spec, ",\"replicas\":%d", provider_fabric_replicas);
        if (provider_fabric_fugu_replicas > 0)
            jbuf_appendf(&spec, ",\"fugu_replicas\":%d", provider_fabric_fugu_replicas);
        if (provider_fabric_timeout > 0)
            jbuf_appendf(&spec, ",\"timeout\":%d", provider_fabric_timeout);
        if (provider_society_rounds > 0)
            jbuf_appendf(&spec, ",\"rounds\":%d", provider_society_rounds);
        if (provider_society_time_budget > 0)
            jbuf_appendf(&spec, ",\"time_budget_sec\":%d", provider_society_time_budget);
        if (provider_society_budget_usd >= 0)
            jbuf_appendf(&spec, ",\"budget_usd\":%.9f", provider_society_budget_usd);
        if (provider_society_member_turns > 0)
            jbuf_appendf(&spec, ",\"max_member_turns\":%d", provider_society_member_turns);
        if (provider_society_chair_turns > 0)
            jbuf_appendf(&spec, ",\"max_chair_turns\":%d", provider_society_chair_turns);
        if (provider_society_min_rounds > 0)
            jbuf_appendf(&spec, ",\"min_rounds\":%d", provider_society_min_rounds);
        if (provider_society_quorum > 0)
            jbuf_appendf(&spec, ",\"min_quorum\":%d", provider_society_quorum);
        if (provider_society_chair_reserve >= 0)
            jbuf_appendf(&spec, ",\"chair_reserve_sec\":%.3f",
                         provider_society_chair_reserve);
        if (provider_society_quorum_grace >= 0)
            jbuf_appendf(&spec, ",\"quorum_grace_sec\":%.3f",
                         provider_society_quorum_grace);
        if (provider_society_reserve_multiplier >= 0)
            jbuf_appendf(&spec, ",\"reserve_multiplier\":%.3f",
                         provider_society_reserve_multiplier);
        if (provider_society_fixed_rounds)
            jbuf_append(&spec, ",\"adaptive\":false");
        if (provider_fabric_fugu_model && provider_fabric_fugu_model[0]) {
            jbuf_append(&spec, ",\"fugu_model\":");
            jbuf_append_json_str(&spec, provider_fabric_fugu_model);
        }
        if (provider_fabric_include_metered)
            jbuf_append(&spec, ",\"include_metered\":true");
        jbuf_append(&spec, "}");

        char result[256 * 1024] = {0};
        bool ok = tools_execute("swarm", spec.data, result, sizeof(result));
        sigaction(SIGINT, &old_sigint, NULL);
        main_print_tool_exec_json(ok, result);
        jbuf_free(&spec);
        free(oneshot_prompt);
        return ok ? 0 : 1;
    }

    /* User-facing first-party enrollment is independent of provider credentials.
     * Worker/headless infrastructure and offline tool/control commands remain usable. */
    if (runtime_profile != DSCO_PROFILE_WORKER &&
        !(exec_backend && strcmp(exec_backend, "list") == 0)) {
        int account_rc = company_account_require();
        if (account_rc) { free(oneshot_prompt); return account_rc; }
    }

    /* --exec: dispatch to external CLI or force native provider */
    if (exec_backend && exec_backend[0]) {
        if (strcmp(exec_backend, "list") == 0) {
            exec_list();
            free(oneshot_prompt);
            return 0;
        }

        /* "smart" — use router to pick best provider+model for the task */
        if (strcmp(exec_backend, "smart") == 0) {
            if (!oneshot_prompt) {
                fprintf(stderr, "error: smart mode requires a prompt\n");
                return 1;
            }
            task_complexity_t tc = router_classify_task(oneshot_prompt, 0, 0, 0);
            bool prefer_code = prompt_looks_code_task(oneshot_prompt);
            const exec_reg_t *smart_exec =
                select_auto_executor(model, oneshot_prompt, user_set_model || model_from_env);

            if (smart_exec) {
                const char *smart_model = (user_set_model || model_from_env)
                    ? normalize_model_for_executor(smart_exec, model)
                    : default_model_for_executor(smart_exec);
                fprintf(stderr, "  \033[2m[smart] task=%s → %s executor (%s)\033[0m\n",
                        task_complexity_name(tc), smart_exec->name,
                        smart_model && smart_model[0] ? smart_model : "default");
                exec_dispatch(smart_exec, oneshot_prompt, smart_model,
                              exec_extra, exec_nextra, api_key);
                free(oneshot_prompt);
                return 1;
            }

            if (!user_set_model) {
                model = provider_select_default_primary_model(prefer_code);
            }
            fprintf(stderr, "  \033[2m[smart] task=%s → native %s (%s)\033[0m\n",
                    task_complexity_name(tc),
                    provider_route_for_model(model, api_key, g_provider_override),
                    model);
            goto native_path;
        }

        /* "bench-tools" — test tool calling across providers */
        if (strcmp(exec_backend, "bench-tools") == 0) {
            main_tools_init_for_runtime(runtime_profile);
            fprintf(stderr, "\n  \033[1mTool Calling Benchmark\033[0m\n");
            fprintf(stderr, "  Tests: tool invocation, multi-turn, arg parsing\n\n");
            fprintf(stderr, "  %-12s %-24s %7s  %-7s %-7s %-7s %s\n",
                    "PROVIDER", "MODEL", "TIME", "INVOKE", "ARGS", "MULTI", "NOTES");
            fprintf(stderr, "  %-12s %-24s %7s  %-7s %-7s %-7s %s\n",
                    "────────", "─────", "────", "──────", "────", "─────", "─────");

            for (int i = 0; NATIVE_PROVIDERS[i].name; i++) {
                const native_provider_t *tp = &NATIVE_PROVIDERS[i];
                const char *tkey = provider_resolve_request_api_key(tp->name, NULL);
                if (!tkey || !tkey[0]) {
                    fprintf(stderr, "  %-12s %-24s %7s  %-7s %-7s %-7s %s\n",
                            tp->name, tp->example_model, "-", "-", "-", "-", "no key");
                    continue;
                }
                if (!(tp->caps & CAP_TOOLS)) {
                    fprintf(stderr, "  %-12s %-24s %7s  %-7s %-7s %-7s %s\n",
                            tp->name, tp->example_model, "-", "-", "-", "-", "no tool support");
                    continue;
                }

                session_state_t tsess;
                session_state_init(&tsess, tp->example_model);
                provider_t *tprov = provider_create(tp->name);
                provider_prepare(tprov);
                conversation_t tconv;
                conv_init(&tconv);

                /* Test 1: Does the model invoke a tool? */
                conv_add_user_text(&tconv, "Read the file README.md and tell me the first line.");

                struct timeval tt0, tt1;
                gettimeofday(&tt0, NULL);

                char *treq = tprov->build_request(tprov, &tconv, &tsess, 1024, tkey);
                stream_result_t tsr = {0};
                if (treq) {
                    tsr = provider_stream_reuse(tprov, tkey, treq,
                                                NULL, NULL, NULL, NULL, NULL);
                    free(treq);
                }

                gettimeofday(&tt1, NULL);
                double telapsed = (tt1.tv_sec - tt0.tv_sec) + (tt1.tv_usec - tt0.tv_usec) / 1e6;

                bool tool_invoked = false;
                bool args_valid = false;
                char tool_name[64] = "";
                if (tsr.ok) {
                    for (int bi = 0; bi < tsr.parsed.count; bi++) {
                        content_block_t *blk = &tsr.parsed.blocks[bi];
                        if (blk->type && strcmp(blk->type, "tool_use") == 0) {
                            tool_invoked = true;
                            if (blk->tool_name)
                                snprintf(tool_name, sizeof(tool_name), "%s", blk->tool_name);
                            /* Check if args is valid JSON with expected field */
                            if (blk->tool_input && blk->tool_input[0] == '{')
                                args_valid = true;
                            break;
                        }
                    }
                }

                /* Test 2: Multi-turn — add tool result and see if model continues */
                bool multi_turn_ok = false;
                if (tool_invoked && tsr.ok) {
                    conv_add_assistant_raw(&tconv, &tsr.parsed);
                    /* Find the tool_use id and add a result */
                    for (int bi = 0; bi < tsr.parsed.count; bi++) {
                        content_block_t *blk = &tsr.parsed.blocks[bi];
                        if (blk->type && strcmp(blk->type, "tool_use") == 0 && blk->tool_id) {
                            conv_add_tool_result_named(&tconv, blk->tool_id, blk->tool_name,
                                                       "# dsco-cli\nThin agentic CLI", false);
                            break;
                        }
                    }
                    json_free_response(&tsr.parsed);

                    /* Second turn */
                    char *treq2 = tprov->build_request(tprov, &tconv, &tsess, 1024, tkey);
                    stream_result_t tsr2 = {0};
                    if (treq2) {
                        tsr2 = provider_stream_reuse(tprov, tkey, treq2,
                                                     NULL, NULL, NULL, NULL, NULL);
                        free(treq2);
                    }
                    multi_turn_ok = tsr2.ok;
                    /* Check if response has text */
                    if (tsr2.ok) {
                        for (int bi = 0; bi < tsr2.parsed.count; bi++) {
                            if (tsr2.parsed.blocks[bi].text && tsr2.parsed.blocks[bi].text[0]) {
                                multi_turn_ok = true;
                                break;
                            }
                        }
                    }
                    json_free_response(&tsr2.parsed);
                } else {
                    json_free_response(&tsr.parsed);
                }

                gettimeofday(&tt1, NULL);
                telapsed = (tt1.tv_sec - tt0.tv_sec) + (tt1.tv_usec - tt0.tv_usec) / 1e6;

                char notes[128] = "";
                if (!tsr.ok)
                    snprintf(notes, sizeof(notes), "HTTP error");
                else if (tool_name[0])
                    snprintf(notes, sizeof(notes), "called %s", tool_name);

                fprintf(stderr, "  %-12s %-24s %6.1fs  %s%-7s%s %s%-7s%s %s%-7s%s %s\n",
                        tp->name, tp->example_model, telapsed,
                        tool_invoked ? "\033[32m" : "\033[31m",
                        tool_invoked ? "pass" : "FAIL", "\033[0m",
                        args_valid ? "\033[32m" : "\033[31m",
                        args_valid ? "pass" : "FAIL", "\033[0m",
                        multi_turn_ok ? "\033[32m" : "\033[31m",
                        multi_turn_ok ? "pass" : "FAIL", "\033[0m",
                        notes);

                conv_free(&tconv);
                provider_free(tprov);
            }
            fprintf(stderr, "\n");
            free(oneshot_prompt);
            return 0;
        }

        /* "bench" — benchmark all available providers */
        if (strcmp(exec_backend, "bench") == 0) {
            const char *bench_prompt = oneshot_prompt
                ? oneshot_prompt
                : "What is the factorial of 7? Reply with just the number.";
            fprintf(stderr, "\n  \033[1mProvider Benchmark\033[0m\n");
            fprintf(stderr, "  prompt: \"%s\"\n\n", bench_prompt);
            fprintf(stderr, "  %-12s %-28s %7s  %5s  %s\n",
                    "PROVIDER", "MODEL", "TIME", "OK", "RESPONSE");
            fprintf(stderr, "  %-12s %-28s %7s  %5s  %s\n",
                    "────────", "─────", "────", "──", "────────");

            for (int i = 0; NATIVE_PROVIDERS[i].name; i++) {
                const native_provider_t *np2 = &NATIVE_PROVIDERS[i];
                const char *bkey = provider_resolve_request_api_key(np2->name, NULL);
                if (!bkey || !bkey[0]) {
                    fprintf(stderr, "  %-12s %-28s %7s  %5s  %s\n",
                            np2->name, np2->example_model, "-", "-", "no key");
                    continue;
                }

                /* Build a minimal oneshot request and stream it */
                session_state_t bsess;
                session_state_init(&bsess, np2->example_model);
                provider_t *bprov = provider_create(np2->name);
                provider_prepare(bprov);
                conversation_t bconv;
                conv_init(&bconv);
                conv_add_user_text(&bconv, bench_prompt);

                char *breq = bprov->build_request(bprov, &bconv, &bsess, 256, bkey);
                struct timeval bt0, bt1;
                gettimeofday(&bt0, NULL);

                /* Capture text into buffer */
                char bench_text[512] = "";
                int bench_text_len = 0;

                (void)bench_text_len;
                stream_result_t bsr = {0};

                if (breq) {
                    bsr = provider_stream_reuse(bprov, bkey, breq,
                                                NULL, NULL, NULL, NULL, NULL);
                    free(breq);
                }

                gettimeofday(&bt1, NULL);
                double belapsed = (bt1.tv_sec - bt0.tv_sec) + (bt1.tv_usec - bt0.tv_usec) / 1e6;

                /* Extract text from response */
                if (bsr.ok) {
                    for (int bi = 0; bi < bsr.parsed.count; bi++) {
                        if (bsr.parsed.blocks[bi].text) {
                            snprintf(bench_text, sizeof(bench_text), "%s",
                                     bsr.parsed.blocks[bi].text);
                            break;
                        }
                    }
                }

                /* Truncate response for display */
                for (int j = 0; bench_text[j]; j++) {
                    if (bench_text[j] == '\n') bench_text[j] = ' ';
                }
                if (strlen(bench_text) > 50) {
                    bench_text[47] = '.';
                    bench_text[48] = '.';
                    bench_text[49] = '.';
                    bench_text[50] = '\0';
                }

                fprintf(stderr, "  %-12s %-28s %6.1fs  %s%-5s%s  %s\n",
                        np2->name, np2->example_model,
                        belapsed,
                        bsr.ok ? "\033[32m" : "\033[31m",
                        bsr.ok ? "ok" : "FAIL",
                        "\033[0m",
                        bsr.ok ? bench_text : "request failed");

                json_free_response(&bsr.parsed);
                conv_free(&bconv);
                provider_free(bprov);
            }

            /* done */

            fprintf(stderr, "\n");
            free(oneshot_prompt);
            return 0;
        }

        if (strcmp(exec_backend, "smoke") == 0 ||
            strcmp(exec_backend, "smoke-full") == 0) {
            bool full = strcmp(exec_backend, "smoke-full") == 0 ||
                        main_env_truthy(getenv("DSCO_SMOKE_FULL"));
            free(oneshot_prompt);
            return run_provider_smoke(argv[0], full);
        }

        if (exec_backend_is_provider_pin) {
            const char *openrouter_lane = main_openrouter_lane_slug(exec_backend);
            const char *canonical = openrouter_lane
                                        ? "openrouter"
                                        : provider_profile_canonical_name(exec_backend);
            const provider_profile_t *profile = provider_profile_find(canonical);
            const native_provider_t *np = native_find(canonical);
            bool custom_base = provider_has_custom_api_base(canonical);

            if (openrouter_lane) {
                main_apply_openrouter_lane(exec_backend);
                fprintf(stderr,
                        "  \033[2mopenrouter → host %s (fallbacks disabled)\033[0m\n",
                        openrouter_lane);
            }

            if (!np && !profile && !custom_base) {
                fprintf(stderr, "error: unknown provider '%s'\n", exec_backend);
                fprintf(stderr, "  native providers: ");
                for (int i = 0; NATIVE_PROVIDERS[i].name; i++)
                    fprintf(stderr, "%s%s", i ? ", " : "", NATIVE_PROVIDERS[i].name);
                fprintf(stderr, "\n  provider profiles: ");
                for (size_t i = 0; i < provider_profile_count(); i++) {
                    const provider_profile_t *p = provider_profile_at(i);
                    if (p && p->name)
                        fprintf(stderr, "%s%s", i ? ", " : "", p->name);
                }
                fprintf(stderr, "\n");
                free(oneshot_prompt);
                return 1;
            }

            g_provider_override = canonical;
            if (!user_set_model) {
                const char *pin_model = NULL;
                if (strcmp(canonical, "openai-codex") == 0) {
                    pin_model = DEFAULT_MODEL;
                } else {
                    pin_model =
                        provider_primary_model_for(canonical, prompt_looks_code_task(oneshot_prompt));
                }
                if ((!pin_model || !pin_model[0]) && np)
                    pin_model = native_default_model_for_setting(np, canonical);
                if ((!pin_model || !pin_model[0]) && profile && profile->default_model)
                    pin_model = profile->default_model;
                if (pin_model && pin_model[0]) {
                    model = pin_model;
                    fprintf(stderr, "  %s%s → %s%s\n", "\033[2m", canonical, model, "\033[0m");
                }
            }
            goto native_path;
        }

        /* Kimi membership is a core provider. Preserve the historical
         * `--exec kimi` spelling, but route it through dsco's in-process
         * transport rather than launching the Kimi Code executable. */
        if (strcmp(exec_backend, "kimi") == 0 || strcmp(exec_backend, "kimi-code") == 0) {
            g_provider_override = "kimi-code";
            if (!user_set_model && !model_from_env)
                model = KIMI_CODE_DEFAULT_MODEL;
            fprintf(stderr, "  \033[2mkimi-code → native %s\033[0m\n", model);
            goto native_path;
        }

        /* Sakana sells subscription and PAYG capacity behind the same API.
         * Keep both credentials loaded but make the billing lane explicit at
         * dispatch so one cannot silently consume the other. */
        if (strcmp(exec_backend, "sakana@subscription") == 0 ||
            strcmp(exec_backend, "sakana@sub") == 0 ||
            strcmp(exec_backend, "sakana@payg") == 0) {
            bool payg = strcmp(exec_backend, "sakana@payg") == 0;
            setenv("DSCO_SAKANA_KEY_CLASS", payg ? "payg" : "subscription", 1);
            g_provider_override = "sakana";
            if (!user_set_model && !model_from_env)
                model = "fugu-ultra";
            fprintf(stderr, "  \033[2msakana %s → native %s\033[0m\n",
                    payg ? "PAYG" : "subscription", model);
            goto native_path;
        }

        /* Check if it's a native provider name */
        const native_provider_t *np = native_find(exec_backend);
        /* `kimi` is both a historical Moonshot alias and the official Kimi
         * Code CLI name.  Under -e it unambiguously means the subscription
         * executor; `--provider moonshot` remains the metered API path. */
        if (np && !exec_find(exec_backend)) {
            /* Force this provider — let native_path resolve the best credential
               so Claude Code OAuth discovery still works for Anthropic. */
            g_provider_override = np->name;
            /* The configured Groq account currently exposes an 8K TPM lane.
             * DSCO's full cached system+tool prefix plus a 16K output ceiling
             * is rejected before inference. Use the compact prompt contract
             * and a 4K ceiling for explicit Groq runs; operators with a larger
             * tier can opt back into the full request shape. */
            if (strcmp(np->name, "groq") == 0 &&
                !(getenv("DSCO_GROQ_FULL_REQUEST") &&
                  strcmp(getenv("DSCO_GROQ_FULL_REQUEST"), "1") == 0)) {
                g_cheap_mode = 1;
                if (!getenv("DSCO_MAX_TOKENS"))
                    setenv("DSCO_MAX_TOKENS", "4096", 1);
            }
            /* If user didn't pick a model, suggest one for this provider */
            const char *native_model_default = native_default_model_for_setting(np, exec_backend);
            if (!user_set_model && !model_from_env && native_model_default) {
                model = native_model_default;
                fprintf(stderr, "  %s%s → %s%s\n", "\033[2m", np->name, model, "\033[0m");
            }
            if (!user_set_model && strcmp(np->name, "ollama") == 0 &&
                native_model_default && strcmp(native_model_default, np->example_model) == 0) {
                fprintf(stderr,
                        "  \033[2mhint: no running Ollama model discovered; use -m ollama:<model> "
                        "or run `ollama pull llama3.2 && ollama serve`.\033[0m\n");
            }
            /* Fall through to normal dsco oneshot/interactive path */
            goto native_path;
        }

        if (provider_has_custom_api_base(exec_backend) &&
            provider_has_usable_key(exec_backend, NULL)) {
            g_provider_override = exec_backend;
            if (!user_set_model) {
                fprintf(stderr, "error: generic provider '%s' requires -m MODEL\n",
                        exec_backend);
                free(oneshot_prompt);
                return 1;
            }
            fprintf(stderr, "  \033[2m%s via custom API base\033[0m\n",
                    exec_backend);
            goto native_path;
        }

        /* "auto" — pick first available external CLI */
        const exec_reg_t *ereg = NULL;
        if (strcmp(exec_backend, "auto") == 0) {
            ereg = select_auto_executor(model, oneshot_prompt, user_set_model || model_from_env);
            if (ereg) {
                const char *picked_model = (user_set_model || model_from_env)
                    ? normalize_model_for_executor(ereg, model)
                    : default_model_for_executor(ereg);
                fprintf(stderr, "  auto-selected: %s\n", ereg->name);
                exec_dispatch(ereg, oneshot_prompt, picked_model,
                              exec_extra, exec_nextra, api_key);
                free(oneshot_prompt);
                return 1;
            }

            if (!user_set_model) {
                model = provider_select_default_primary_model(
                    prompt_looks_code_task(oneshot_prompt));
            }
            fprintf(stderr, "  auto-selected: native %s (%s)\n",
                    provider_route_for_model(model, api_key, g_provider_override),
                    model);
            goto native_path;
        } else {
            ereg = exec_find(exec_backend);
            if (!ereg) {
                fprintf(stderr, "error: unknown executor '%s'\n", exec_backend);
                fprintf(stderr, "  external CLIs: ");
                for (int i = 0; EXEC_REGISTRY[i].name; i++)
                    fprintf(stderr, "%s%s", i ? ", " : "", EXEC_REGISTRY[i].name);
                fprintf(stderr, "\n  native providers: ");
                for (int i = 0; NATIVE_PROVIDERS[i].name; i++)
                    fprintf(stderr, "%s%s", i ? ", " : "", NATIVE_PROVIDERS[i].name);
                fprintf(stderr, "\n  special: auto, smart, list, bench, bench-tools, smoke, smoke-full\n");
                free(oneshot_prompt);
                return 1;
            }
        }

        /* exec replaces the process — never returns on success */
        if ((user_set_model || model_from_env) &&
            !model_supports_executor(model, ereg->name)) {
            print_executor_model_mismatch(ereg, model);
            free(oneshot_prompt);
            return 1;
        }
        exec_dispatch(ereg, oneshot_prompt,
                      (user_set_model || model_from_env) ? normalize_model_for_executor(ereg, model)
                                                          : default_model_for_executor(ereg),
                      exec_extra, exec_nextra, api_key);
        /* only reached on exec failure */
        free(oneshot_prompt);
        return 1;
    }

native_path:
    ;

    /* An explicit API key selects its provider. Publish it under the
     * provider's canonical env var so credential lookups and routing
     * recognize it, and — unless the user forced a model — switch to that
     * provider's default model (e.g. -k fish_... -> sakana + Fugu). */
    if (!local_mode && api_key && api_key[0]) {
        const char *key_provider = provider_publish_api_key_env(api_key);
        if (key_provider && !user_set_model && !model_from_env) {
            const char *km =
                provider_primary_model_for(key_provider, prompt_looks_code_task(oneshot_prompt));
            if (km && km[0]) {
                model = km;
            }
        }
    }

    /* Native Jev selection is opt-in, before request construction. Explicit
     * model/env pins remain locks; provider pins are shortlist constraints. */
    if (oneshot_prompt && (jev_route_only ||
        ((!interactive_mode && !orchestrate_mode) &&
         router_policy_parse(getenv("DSCO_ROUTER_POLICY")) == ROUTER_POLICY_JEV))) {
        main_tools_init_for_runtime(runtime_profile);
        router_t jr;
        router_init(&jr, ROUTER_POLICY_JEV);
        router_decision_t jd = router_decide_for_task(&jr, oneshot_prompt,
            model_resolve_alias(model), router_classify_task(oneshot_prompt,0,0,0),
            0, 0, 0, user_set_model || model_from_env, api_key, g_provider_override,
            getenv("DSCO_TRUST_TIER") ? getenv("DSCO_TRUST_TIER") : "standard");
        chronicle_event("router.jev", NULL, "typesafe", jd.model_id,
                        "runtime", "candidate-choice.v1",
                        jr.jev_receipt[0] ? jr.jev_receipt : "{}", "product_telemetry");
        if (jev_route_only) {
            jbuf_t out; jbuf_init(&out,2048);
            jbuf_append(&out,"{\"selected_model\":"); jbuf_append_json_str(&out,jd.model_id);
            jbuf_append(&out,",\"rationale\":"); jbuf_append_json_str(&out,jd.rationale);
            jbuf_append(&out,",\"jev\":"); jbuf_append(&out,jr.jev_receipt[0]?jr.jev_receipt:"null");
            jbuf_append(&out,",\"completion_dispatched\":false}"); puts(out.data); jbuf_free(&out);
            router_destroy(&jr); free(oneshot_prompt); return 0;
        }
        if (jd.should_switch) {
            snprintf(jev_selected_model,sizeof(jev_selected_model),"%s",jd.model_id);
            model=jev_selected_model;
        }
        fprintf(stderr,"[router/jev] %s\n",jd.rationale);
        router_destroy(&jr);
    }

    /* Resolve API key for the active provider. Route on the resolved alias so
     * short forms such as glm52/kimi/or-glm52 select the intended provider. */
    const char *route_model = model_resolve_alias(model);
    if (!route_model || !route_model[0])
        route_model = model;
    const char *active_provider = provider_route_for_model(route_model, api_key, g_provider_override);
    const char *resolved_api_key =
        provider_resolve_request_api_key(active_provider, api_key);

    /* Crash-safe recovery: if the auto-selected provider has no usable
     * credential AND the user did not explicitly pin a provider/model, re-select
     * a model whose provider we can actually authenticate. Without this, a
     * missing key for the default model hard-exits — and under the supervisor
     * that becomes a restart crash-loop. An explicitly pinned provider
     * (--provider / -e / -m / -k) still errors loudly below. */
    bool provider_was_pinned = (g_provider_override != NULL) || user_set_model || model_from_env;
    if ((!resolved_api_key || resolved_api_key[0] == '\0') && !provider_was_pinned) {
        const char *recovered =
            provider_select_default_primary_model(prompt_looks_code_task(oneshot_prompt));
        if (recovered && recovered[0] && strcmp(recovered, model) != 0) {
            const char *rp = provider_route_for_model(model_resolve_alias(recovered), api_key, NULL);
            const char *rk = provider_resolve_request_api_key(rp, api_key);
            if (rk && rk[0]) {
                fprintf(stderr,
                        "  \033[2mno credential for '%s'; falling back to %s (%s)\033[0m\n",
                        active_provider, rp, recovered);
                model = recovered;
                active_provider = rp;
                resolved_api_key = rk;
            }
        }
    }

    if (!resolved_api_key || resolved_api_key[0] == '\0') {
        fprintf(stderr, "error: credentials not set for provider '%s'\n", active_provider);
        if (strcmp(active_provider, "anthropic") == 0) {
            fprintf(stderr, "  use -k KEY, export ANTHROPIC_API_KEY, or sign in with Claude Code\n");
        } else {
            fprintf(stderr, "  use -k KEY or export the provider-specific env var\n");
        }
        free(oneshot_prompt);
        return DSCO_EXIT_CONFIG;
    }
    api_key = resolved_api_key;
    tools_set_runtime_provider(active_provider);
    provider_debug_log_request(active_provider, model, api_key);

    /* `--interactive` and orchestrator profiles with a first prompt are
     * interactive sessions seeded with a first turn, not headless one-shots.
     * Keeping either prompt on the one-shot branch bypasses orchestration and
     * makes the CLI appear to have ignored its selected runtime mode. */
    if ((interactive_mode || orchestrate_mode) && oneshot_prompt) {
        agent_set_initial_prompt(oneshot_prompt);
        free(oneshot_prompt);
        oneshot_prompt = NULL;
    }

    if (!baseline_start(model, oneshot_prompt ? "oneshot" : "interactive")) {
        fprintf(stderr, "warning: baseline disabled (sqlite unavailable)\n");
    }
    chronicle_start(&(chronicle_start_opts_t){.provider = active_provider,
                                              .model = model,
                                              .mode = oneshot_prompt ? "oneshot" : "interactive",
                                              .instance_id = baseline_instance_id()});

    agent_set_launch_argv(argc, argv);

    bool user_exit_requested = false;

    if (oneshot_prompt) {
        bool oneshot_direct_candidate =
            !main_env_truthy(getenv("DSCO_DISABLE_DIRECT_ANSWER_GATE")) &&
            request_intent_prefers_direct(oneshot_prompt);
        ipc_task_t durable_boot_task = {0};
        const char *pre_durable_agent_id = getenv("DSCO_DURABLE_AGENT_ID");
        if (pre_durable_agent_id && pre_durable_agent_id[0] && getenv("DSCO_IPC_DB")) {
            if (!ipc_init(NULL, pre_durable_agent_id) || !ipc_agent_activate()) {
                fprintf(stderr, "error: durable agent '%s' is missing or already active\n",
                        pre_durable_agent_id);
                return 1;
            }
        }
        /* Claim the exact boot task before any model work. Publication carries
         * this attempt fence; a restarted worker cannot complete a newer one. */
        const char *pre_boot_id = getenv("DSCO_DURABLE_BOOT_TASK_ID");
        if (pre_durable_agent_id && pre_durable_agent_id[0] && pre_boot_id) {
            if (!ipc_task_claim_id(atoi(pre_boot_id), &durable_boot_task) ||
                !ipc_task_start(durable_boot_task.id, durable_boot_task.generation)) {
                fprintf(stderr, "error: durable boot task is no longer claimable\n");
                ipc_shutdown();
                return 1;
            }
        }
        if (durable_boot_task.id > 0) {
            const char *parent = getenv("DSCO_PARENT_INSTANCE_ID");
            if (parent && parent[0]) {
                char notice[256];
                snprintf(notice, sizeof(notice),
                         "Task %d generation %lld started; awaiting worker outcome.",
                         durable_boot_task.id, durable_boot_task.generation);
                if (!ipc_send(parent, "task.progress", notice))
                    fprintf(stderr, "warning: parent start notification failed for task %d\n",
                            durable_boot_task.id);
            }
        }
        if (topology_name || topology_auto) {
            main_tools_init_for_runtime(runtime_profile);
            tools_register_vm_dispatch(&g_vm);
            tools_set_runtime_api_key(api_key);
            tools_set_runtime_model(model);
            md_init(&s_oneshot_md, stdout);
            (void)oneshot_mcp_attach();
            int rc = run_oneshot_topology(api_key, model, topology_name, topology_auto, oneshot_prompt);
            free(oneshot_prompt);
            return rc;
        }

        conversation_t conv;
        conv_init(&conv);
        conv_add_user_text(&conv, oneshot_prompt);
        baseline_log("user", "oneshot_prompt", oneshot_prompt, NULL);
        session_state_t oneshot_session;
        session_state_init_for_provider(&oneshot_session, model, g_provider_override);
        goal_bootstrap_from_env(&oneshot_session);
        if (!goal_is_active(&oneshot_session) && !oneshot_direct_candidate &&
            goal_should_auto_start(oneshot_prompt))
            goal_start(&oneshot_session, oneshot_prompt, true);
        tools_set_active_conversation(&conv);
        tools_set_active_session(&oneshot_session);
        const char *oneshot_route_model = model_resolve_alias(oneshot_session.model);
        const char *oneshot_provider_name =
            provider_route_for_model(oneshot_route_model, api_key, g_provider_override);
        provider_t *oneshot_provider = provider_create(oneshot_provider_name);
        provider_prepare(oneshot_provider);
        /* Resolve the correct API key for this provider (e.g. OPENROUTER_API_KEY) */
        const char *oneshot_key =
            provider_resolve_request_api_key(oneshot_provider_name, api_key);
        if (!oneshot_key || !oneshot_key[0]) oneshot_key = api_key;

        int turns = 0;
        bool oneshot_had_error = false;
        bool oneshot_completed = false;
        char continuity_models[4][128] = {{0}};
        int continuity_count = provider_continuity_models(active_provider, continuity_models, 4);
        int continuity_next = 0;
        bool oneshot_failed_over = false;   /* one-shot credit-failover guard */
        bool oneshot_local_fallback_attempted = false;
        headless_tool_guard_t oneshot_guard;
        execution_contract_t oneshot_contract = {0};
        headless_tool_guard_begin(&oneshot_guard, oneshot_prompt,
            main_env_truthy(getenv("DSCO_OR_DISABLE_TOOLS")),
            main_env_truthy(getenv("DSCO_REQUIRE_TOOL_USE")) ||
                (getenv("DSCO_VERIFY_COMMAND") && getenv("DSCO_VERIFY_COMMAND")[0]));
        if (oneshot_direct_candidate && oneshot_session.tool_choice[0] == '\0' &&
            !goal_is_active(&oneshot_session) && !oneshot_guard.assurance.required &&
            !oneshot_guard.forced && !claude_compat_active())
            oneshot_session.direct_answer_mode = true;

        /* Direct answers keep the small built-in registry for defensive
         * handling of malformed tool output, but skip full discovery,
         * self-improvement history, and MCP attachment before first byte. */
        if (oneshot_session.direct_answer_mode)
            tools_init_profile(TOOLS_CORE);
        else
            main_tools_init_for_runtime(runtime_profile);
        tools_register_vm_dispatch(&g_vm);
        tools_set_runtime_api_key(api_key);
        tools_set_runtime_model(model);
        md_init(&s_oneshot_md, stdout);
        if (!oneshot_session.direct_answer_mode)
            (void)oneshot_mcp_attach();
        claude_compat_on_session_start(oneshot_prompt);
        tools_loop_control_reset();
        /* Headless goals continue until verified completion, an explicit
         * operator limit, interruption, or a real execution failure. */
        int oneshot_hard_ceiling = worker_runtime_turn_ceiling(dsco_hard_turn_ceiling());
        double oneshot_budget = 0.0;
        {
            const char *b = getenv("DSCO_BUDGET");
            if (b && b[0]) oneshot_budget = atof(b);
        }
        while ((oneshot_hard_ceiling <= 0 || turns < oneshot_hard_ceiling) &&
               !g_main_interrupted) {
            if (goal_is_active(&oneshot_session) && !goal_prepare_turn(&oneshot_session)) {
                fprintf(stderr, "error: goal controller stopped: %s\n",
                        oneshot_session.goal_reason[0] ? oneshot_session.goal_reason
                                                       : "limit reached");
                oneshot_had_error = true;
                break;
            }
            int goal_queue_revision_at_request = oneshot_session.goal_queue.revision;
            int goal_revision_at_request = oneshot_session.goal_revision;
            if (oneshot_budget > 0 &&
                oneshot_session.total_reported_cost_usd >= oneshot_budget) {
                fprintf(stderr, "error: cost budget exceeded: $%.4f / $%.4f "
                        "(raise via DSCO_BUDGET)\n",
                        oneshot_session.total_reported_cost_usd, oneshot_budget);
                oneshot_had_error = true;
                break;
            }
            turns++;
            if (oneshot_budget > 0)
                fprintf(stderr,
                        "  \033[2m↻ autonomy active · step %d · provider %s · model %s · budget $%.4f/$%.4f\033[0m\n",
                        turns, oneshot_provider_name ? oneshot_provider_name : "unknown",
                        oneshot_session.model, oneshot_session.total_reported_cost_usd,
                        oneshot_budget);
            else
                fprintf(stderr,
                        "  \033[2m↻ autonomy active · step %d · provider %s · model %s · spent $%.4f · no cost cap\033[0m\n",
                        turns, oneshot_provider_name ? oneshot_provider_name : "unknown",
                        oneshot_session.model, oneshot_session.total_reported_cost_usd);
            {
                jbuf_t av;
                jbuf_init(&av, 256);
                jbuf_appendf(&av, "{\"phase\":\"requesting\",\"step\":%d,\"provider\":", turns);
                jbuf_append_json_str(&av, oneshot_provider_name ? oneshot_provider_name : "unknown");
                jbuf_append(&av, ",\"model\":");
                jbuf_append_json_str(&av, oneshot_session.model);
                jbuf_append(&av, "}");
                agent_event_emit_simple("autonomy.state", "active", av.data,
                                        AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
                jbuf_free(&av);
            }
            md_reset(&s_oneshot_md);
            headless_tool_guard_prepare(&oneshot_guard, oneshot_session.tool_choice,
                                        sizeof(oneshot_session.tool_choice));
            s_oneshot_hold_text = headless_tool_guard_hold(&oneshot_guard);

            worker_runtime_messages(&conv);
            char *req = request_context_build(oneshot_provider, &conv, &oneshot_session,
                                              oneshot_key, dsco_max_tokens());
            if (!req) {
                fprintf(stderr, "error: failed to build request\n");
                baseline_log("error", "request_build_failed", NULL, NULL);
                oneshot_had_error = true;
                break;
            }

            bool oneshot_accounting_ok = true;
            char chron_trace[37], chron_llm_span[37];
            main_chronicle_attempt_begin("headless", oneshot_provider_name,
                                         oneshot_session.model, req, chron_trace, chron_llm_span);
            stream_result_t sr = oneshot_provider
                ? provider_stream_reuse(oneshot_provider, oneshot_key, req,
                                        oneshot_text_cb, oneshot_tool_cb,
                                        oneshot_tool_arg_delta_cb, oneshot_thinking_cb, NULL)
                : llm_stream(oneshot_key, req,
                             oneshot_text_cb,
                             oneshot_tool_cb,
                             oneshot_tool_arg_delta_cb,
                             oneshot_thinking_cb, NULL);
            headless_chronicle_status_t chron_status;
            bool chron_accounted = headless_account_response_at(&oneshot_session, oneshot_provider_name,
                                                                  oneshot_key, &sr, chron_trace, chron_llm_span,
                                                                  &chron_status);
            main_chronicle_attempt_end(chron_llm_span, sr.ok && chron_accounted &&
                                       chron_status != HEADLESS_CHRONICLE_FAILED);
            if (!chron_accounted) {
                sr.ok = false;
                oneshot_accounting_ok = false;
                goto oneshot_accounting_done;
            }
            if (!sr.ok && oneshot_provider && active_provider &&
                strcmp(active_provider, "sakana") == 0 &&
                !main_env_truthy(getenv("DSCO_STRICT_MODEL_ID")) &&
                (sr.http_status == 402 || sr.http_status == 429 ||
                 provider_msg_is_credit_too_low(sr.parsed.stop_reason))) {
                const char *payg_key = provider_sakana_payg_request_key();
                const char *sub_key = provider_sakana_subscription_request_key();
                bool current_request_is_payg =
                    payg_key && payg_key[0] && oneshot_key && strcmp(oneshot_key, payg_key) == 0;
                if (current_request_is_payg && sub_key && sub_key[0] &&
                    (!oneshot_key || strcmp(sub_key, oneshot_key) != 0)) {
                    fprintf(stderr,
                            "  \033[33mfallback: Fugu PAYG credits failed; retrying "
                            "Sakana subscription\033[0m\n");
                    json_free_response(&sr.parsed);
                    provider_reset_connection(oneshot_provider);
                    main_chronicle_attempt_begin("headless_retry", oneshot_provider_name,
                                                 oneshot_session.model, req, chron_trace, chron_llm_span);
                    sr = provider_stream_reuse(oneshot_provider, sub_key, req,
                                               oneshot_text_cb, oneshot_tool_cb,
                                               oneshot_tool_arg_delta_cb, oneshot_thinking_cb, NULL);
                    chron_accounted = headless_account_response_at(&oneshot_session, oneshot_provider_name,
                                                                    sub_key, &sr, chron_trace, chron_llm_span,
                                                                    &chron_status);
                    main_chronicle_attempt_end(chron_llm_span, sr.ok && chron_accounted &&
                                               chron_status != HEADLESS_CHRONICLE_FAILED);
                    if (!chron_accounted) {
                        sr.ok = false;
                        oneshot_accounting_ok = false;
                        goto oneshot_accounting_done;
                    }
                    current_request_is_payg = false;
                    if (sr.ok) {
                        fprintf(stderr,
                                "  \033[32mfallback succeeded with Sakana subscription\033[0m\n");
                        oneshot_key = sub_key;
                        api_key = sub_key;
                        tools_set_runtime_api_key(sub_key);
                    }
                } else if (!current_request_is_payg && sub_key && sub_key[0] &&
                           oneshot_key && strcmp(sub_key, oneshot_key) == 0) {
                    fprintf(stderr,
                            "  \033[33mfallback: verifying Fugu subscription before marking "
                            "allocation exhausted\033[0m\n");
                    json_free_response(&sr.parsed);
                    provider_reset_connection(oneshot_provider);
                    main_chronicle_attempt_begin("headless_retry", oneshot_provider_name,
                                                 oneshot_session.model, req, chron_trace, chron_llm_span);
                    sr = provider_stream_reuse(oneshot_provider, sub_key, req,
                                               oneshot_text_cb, oneshot_tool_cb,
                                               oneshot_tool_arg_delta_cb, oneshot_thinking_cb, NULL);
                    chron_accounted = headless_account_response_at(&oneshot_session, oneshot_provider_name,
                                                                    sub_key, &sr, chron_trace, chron_llm_span,
                                                                    &chron_status);
                    main_chronicle_attempt_end(chron_llm_span, sr.ok && chron_accounted &&
                                               chron_status != HEADLESS_CHRONICLE_FAILED);
                    if (!chron_accounted) {
                        sr.ok = false;
                        oneshot_accounting_ok = false;
                        goto oneshot_accounting_done;
                    }
                    if (sr.ok) {
                        fprintf(stderr,
                                "  \033[32mfallback recovered on Fugu subscription; allocation "
                                "not marked exhausted\033[0m\n");
                    }
                }
                if (!sr.ok && !current_request_is_payg &&
                    (sr.http_status == 402 || sr.http_status == 429 ||
                     provider_msg_is_credit_too_low(sr.parsed.stop_reason))) {
                    if (sr.credit_reset_at > time(NULL)) {
                        provider_pool_mark_subscription_exhausted(
                            "sakana", main_subscription_exhausted_until_for_retry("sakana", &sr));
                    } else {
                        fprintf(stderr,
                                "  \033[2mSakana did not report a reset time; not caching it "
                                "as exhausted\033[0m\n");
                    }
                    if (payg_key && payg_key[0] && provider_sakana_has_payg_key() &&
                        provider_sakana_current_key_is_subscription()) {
                        fprintf(stderr,
                                "  \033[33mfallback: Sakana subscription failed; retrying "
                                "Fugu via PAYG\033[0m\n");
                        json_free_response(&sr.parsed);
                        provider_reset_connection(oneshot_provider);
                        main_chronicle_attempt_begin("headless_retry", oneshot_provider_name,
                                                     oneshot_session.model, req, chron_trace, chron_llm_span);
                        sr = provider_stream_reuse(oneshot_provider, payg_key, req,
                                                   oneshot_text_cb, oneshot_tool_cb,
                                                   oneshot_tool_arg_delta_cb, oneshot_thinking_cb, NULL);
                        chron_accounted = headless_account_response_at(&oneshot_session, oneshot_provider_name,
                                                                        payg_key, &sr, chron_trace, chron_llm_span,
                                                                        &chron_status);
                        main_chronicle_attempt_end(chron_llm_span, sr.ok && chron_accounted &&
                                                   chron_status != HEADLESS_CHRONICLE_FAILED);
                        if (!chron_accounted) {
                            sr.ok = false;
                            oneshot_accounting_ok = false;
                            goto oneshot_accounting_done;
                        }
                        if (sr.ok) {
                            fprintf(stderr,
                                    "  \033[32mfallback succeeded with Fugu PAYG\033[0m\n");
                            oneshot_key = payg_key;
                            api_key = payg_key;
                            tools_set_runtime_api_key(payg_key);
                        }
                    }
                }
            }
        oneshot_accounting_done:
            free(req);

            if (!sr.ok) {
                /* A configured local lane is the deterministic final safety
                 * net for headless/one-shot runs. Unlike subscription
                 * failover, it also covers transport and provider outages. */
                const char *local_fb_model = getenv("DSCO_LOCAL_FALLBACK_MODEL");
                if (oneshot_accounting_ok && !g_provider_override && !oneshot_local_fallback_attempted && local_fb_model &&
                    local_fb_model[0]) {
                    const char *local_fb_resolved = model_resolve_alias(local_fb_model);
                    const char *local_fb_provider =
                        provider_route_for_model(local_fb_resolved, NULL, NULL);
                    if (local_fb_provider && provider_is_local_endpoint(local_fb_provider) &&
                        (strcmp(local_fb_provider, active_provider) != 0 ||
                         strcmp(local_fb_resolved, model_resolve_alias(model)) != 0)) {
                        provider_t *local_provider = provider_create(local_fb_provider);
                        if (local_provider && provider_prepare(local_provider)) {
                            fprintf(stderr,
                                    "  \033[33mfallback: %s/%s unavailable; routing to %s\033[0m\n",
                                    active_provider, model, local_fb_model);
                            provider_free(oneshot_provider);
                            oneshot_provider = local_provider;
                            oneshot_provider_name = local_fb_provider;
                            oneshot_key = NULL;
                            model = local_fb_model;
                            active_provider = local_fb_provider;
                            api_key = NULL;
                            headless_session_retarget(&oneshot_session, local_fb_model);
                            tools_set_runtime_api_key("");
                            tools_set_runtime_model(local_fb_model);
                            tools_set_runtime_provider(local_fb_provider);
                            oneshot_local_fallback_attempted = true;
                            json_free_response(&sr.parsed);
                            turns--; /* the failed provider did not consume an agent turn */
                            continue;
                        }
                        provider_free(local_provider);
                    }
                    oneshot_local_fallback_attempted = true;
                }
                /* Explicit subscription-only continuity, one pass through each
                 * alternate. Failed streams have not dispatched tools here. */
                if (provider_continuity_enabled() && oneshot_accounting_ok &&
                    !g_interrupted && (sr.retryable || sr.http_status == 0 ||
                    sr.http_status == 401 || sr.http_status == 402 ||
                    sr.http_status == 403 || sr.http_status == 429 || sr.http_status >= 500)) {
                    bool switched = false;
                    while (continuity_next < continuity_count) {
                        const char *fb = continuity_models[continuity_next++];
                        const char *fp = provider_continuity_provider(fb);
                        const char *fk = fp ? provider_resolve_request_api_key(fp, NULL) : NULL;
                        if (!fk || !provider_usage_is_included(fp, fk)) continue;
                        provider_t *next = fk && *fk ? provider_create(fp) : NULL;
                        if (!next || !provider_prepare(next)) { provider_free(next); continue; }
                        provider_free(oneshot_provider);
                        oneshot_provider = next;
                        oneshot_provider_name = fp;
                        oneshot_key = fk;
                        active_provider = fp;
                        model = fb;
                        headless_session_retarget(&oneshot_session, fb);
                        tools_set_runtime_provider(fp);
                        tools_set_runtime_model(fb);
                        tools_set_runtime_api_key(fk);
                        fprintf(stderr, "  continuity: retrying via %s (%s)\n", fp, fb);
                        switched = true;
                        break;
                    }
                    if (switched) {
                        json_free_response(&sr.parsed);
                        turns--;
                        continue;
                    }
                }
                /* Just-Work failover: if the primary credential died on a
                 * billing / credit / auth error (e.g. Anthropic "credit balance
                 * is too low"), route around it to a working provider instead
                 * of hard-stopping the one-shot. Mirrors the startup recovery
                 * path that uses provider_select_default_primary_model(). */
                if (oneshot_accounting_ok && !provider_continuity_enabled() &&
                    !g_provider_override && !oneshot_failed_over &&
                    (sr.http_status == 401 || sr.http_status == 402 ||
                     sr.http_status == 403 ||
                     provider_stream_result_is_credit_exhausted(active_provider, &sr))) {
                    const char *fb_model = provider_select_default_primary_model(
                        prompt_looks_code_task(oneshot_prompt));
                    const char *fb_alias = fb_model ? model_resolve_alias(fb_model) : NULL;
                    const char *fb_provider =
                        fb_alias ? provider_route_for_model(fb_alias, api_key, NULL) : NULL;
                    if (fb_model && fb_model[0] && fb_provider && fb_provider[0] &&
                        strcmp(fb_provider, active_provider) != 0 &&
                        provider_has_usable_key(fb_provider, api_key)) {
                        const char *fb_key =
                            provider_resolve_request_api_key(fb_provider, api_key);
                        provider_t *fb_prov =
                            (fb_key && fb_key[0]) ? provider_create(fb_provider) : NULL;
                        if (fb_prov) {
                            provider_prepare(fb_prov);
                            fprintf(stderr,
                                "  \033[2mfallback: %s credential exhausted; "
                                "routing via %s (%s)\033[0m\n",
                                active_provider, fb_provider, fb_model);
                            oneshot_provider = fb_prov;
                            oneshot_provider_name = fb_provider;
                            oneshot_key = fb_key;
                            model = fb_model;
                            active_provider = fb_provider;
                            api_key = fb_key;
                            headless_session_retarget(&oneshot_session, fb_model);
                            tools_set_runtime_api_key(fb_key);
                            tools_set_runtime_model(fb_model);
                            tools_set_runtime_provider(fb_provider);
                            oneshot_failed_over = true;
                            json_free_response(&sr.parsed);
                            turns--; /* don't consume a turn for the failed attempt */
                            continue;
                        }
                    }
                }
                /* Surface the actual provider error, not just the HTTP code. */
                if (sr.parsed.count > 0 && sr.parsed.blocks && sr.parsed.blocks[0].text) {
                    fprintf(stderr, "error: stream failed (HTTP %d): %s\n", sr.http_status,
                            sr.parsed.blocks[0].text);
                    baseline_log("error", "stream_failed", sr.parsed.blocks[0].text, NULL);
                } else {
                    fprintf(stderr, "error: stream failed (HTTP %d)\n", sr.http_status);
                    char err[64];
                    snprintf(err, sizeof(err), "HTTP %d", sr.http_status);
                    baseline_log("error", "stream_failed", err, NULL);
                }
                json_free_response(&sr.parsed);
                if (turns == 1) conv_pop_last(&conv);
                oneshot_had_error = true;
                break;
            }

            char guard_repair[768];
            tool_assurance_decision_t guard_decision = headless_tool_guard_observe(
                &oneshot_guard, &sr.parsed, guard_repair, sizeof(guard_repair));
            bool held_output = s_oneshot_hold_text;
            s_oneshot_hold_text = false;
        if (claude_compat_active())
            claude_compat_fire_stop();
            if (guard_decision != TOOL_ASSURANCE_ACCEPT) {
                md_reset(&s_oneshot_md);
                baseline_log("agent", guard_decision == TOOL_ASSURANCE_RETRY
                    ? "headless_tool_repair" : "headless_tool_blocked", guard_repair, NULL);
                json_free_response(&sr.parsed);
                if (guard_decision == TOOL_ASSURANCE_BLOCK) {
                    fprintf(stderr, "error: %s\n", guard_repair);
                    oneshot_had_error = true;
                    break;
                }
                conv_add_assistant_text(&conv,
                    "[Unexecuted tool output withheld; no result was claimed.]");
                conv_add_user_text(&conv, guard_repair);
                fprintf(stderr, "  tool protocol: requesting bounded repair\n");
                continue;
            }
            conv_add_assistant_raw(&conv, &sr.parsed);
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
                claude_compat_record_assistant_usage(
                    oneshot_session.model,
                    sr.usage.input_tokens,
                    sr.usage.cache_creation_input_tokens,
                    sr.usage.cache_read_input_tokens,
                    sr.usage.output_tokens,
                    cc_txt);
            }

            bool has_tool_use = false;
            for (int i = 0; i < sr.parsed.count; i++) {
                content_block_t *blk = &sr.parsed.blocks[i];
                if (blk->type && strcmp(blk->type, "tool_use") == 0) {
                    has_tool_use = true;
                    char *tr = safe_malloc(MAX_TOOL_RESULT);
                    tr[0] = '\0';
                    const char *tier = session_trust_tier_to_string(oneshot_session.trust_tier);
                    struct timeval tv0, tv1;
                    gettimeofday(&tv0, NULL);
                    char chron_tool_span[37] = "";
                    if (chronicle_ready() && !chronicle_tool_call_start(chron_trace, chron_llm_span,
                            blk->tool_name, blk->tool_id, blk->tool_input, chron_tool_span))
                        fprintf(stderr, "warning: Chronicle tool start recording failed\n");
                    bool tier_allowed = tools_is_allowed_for_tier(blk->tool_name, tier, tr, MAX_TOOL_RESULT);
                    bool ok = tier_allowed;
                    if (ok) {
                        ok = tools_execute_for_tier(blk->tool_name, blk->tool_input, tier,
                                                    tr, MAX_TOOL_RESULT);
                    } else {
                        baseline_log("security", "tool_blocked", tr, NULL);
                    }
                    char *tool_error = ok ? NULL : json_get_str(tr, "error");
                    headless_tool_guard_note_execution(&oneshot_guard,
                        blk->tool_name, blk->tool_input, tr, ok,
                        !tier_allowed || (tool_error && strcmp(tool_error, "governance_block") == 0));
                    free(tool_error);
                    gettimeofday(&tv1, NULL);
                    double tool_latency_ms = (tv1.tv_sec - tv0.tv_sec) * 1000.0 +
                                             (tv1.tv_usec - tv0.tv_usec) / 1000.0;
                    if (chron_tool_span[0] && !chronicle_tool_call_end(chron_trace, chron_tool_span,
                            blk->tool_name, tr, ok, false, tool_latency_ms))
                        fprintf(stderr, "warning: Chronicle tool completion recording failed\n");
                    /* Headless path: record tool outcome so the continual-learning
                     * trace fires in autonomous runs (not just interactive). */
                    SI_RECORD_TOOL(blk->tool_name, ok, tool_latency_ms,
                                   (int)(strlen(tr) / 4));
                    conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name, tr, !ok);
                    baseline_log(ok ? "tool_result" : "tool_error",
                                 blk->tool_name ? blk->tool_name : "tool",
                                 tr, NULL);
                    if (oneshot_guard.denied)
                        fprintf(stderr, "error: tool execution denied: %s\n", tr);
                    free(tr);
                    if (oneshot_guard.denied || headless_tool_guard_stop_reason(&oneshot_guard)) break;
                }
            }
            if (oneshot_guard.denied || headless_tool_guard_stop_reason(&oneshot_guard)) {
                const char *stop_reason = headless_tool_guard_stop_reason(&oneshot_guard);
                if (stop_reason) {
                    fprintf(stderr, "error: %s\n", stop_reason);
                    baseline_log("agent", "headless_no_progress", stop_reason, NULL);
                }
                oneshot_had_error = true;
                json_free_response(&sr.parsed);
                break;
            }
            if (!has_tool_use) {
                char verification_error[512];
                execution_contract_decision_t verification = execution_contract_check(
                    &oneshot_contract, getenv("DSCO_VERIFY_COMMAND"),
                    session_trust_tier_to_string(oneshot_session.trust_tier), &conv,
                    verification_error, sizeof(verification_error));
                if (verification != EXECUTION_CONTRACT_PASS) {
                    fprintf(stderr, "%s: %s\n",
                            verification == EXECUTION_CONTRACT_BLOCK ? "error" : "verification",
                            verification_error);
                    json_free_response(&sr.parsed);
                    if (verification == EXECUTION_CONTRACT_BLOCK) {
                        oneshot_had_error = true;
                        break;
                    }
                    continue;
                }
            }
            /* A tool-call preamble is not a verified completion. Only release
             * final prose after successful gated dispatch and acceptance checks. */
            if (held_output && !has_tool_use)
                headless_tool_guard_emit(&sr.parsed, oneshot_text_cb, NULL);
            md_flush(&s_oneshot_md);
            printf("\n");

            tool_content_t *images = tool_content_take();
            for (tool_content_t *im = images; im; im = im->next)
                conv_add_user_image_base64(&conv, im->mime_type, im->data, "Tool observation.");
            tool_content_free(images);

            bool done = !has_tool_use ||
                        (sr.parsed.stop_reason &&
                         strcmp(sr.parsed.stop_reason, "end_turn") == 0);

            loop_control_decision_t loop_decision;
            tools_loop_control_decide(turns, done, has_tool_use,
                                      &loop_decision);
            if (loop_decision.force_continue && loop_decision.prompt[0]) {
                conv_add_user_text(&conv, loop_decision.prompt);
                done = false;
                fprintf(stderr, "  \033[2mloop construct: %s\033[0m\n",
                        loop_decision.reason[0] ? loop_decision.reason
                                                 : "continuing");
                baseline_log("agent", "loop_construct_continue",
                             loop_decision.reason, NULL);
            }
            if (loop_decision.force_done) {
                done = true;
                baseline_log("agent", "loop_construct_done",
                             loop_decision.reason, NULL);
            }

            if (oneshot_session.goal_status == DSCO_GOAL_COMPLETE) {
                /* A goal_queue root transition completes atomically. Preserve
                 * the normal tool-result follow-up so one-shot still emits the
                 * model's final user-facing answer. */
                done = has_tool_use ? false : true;
            } else if (oneshot_session.goal_status == DSCO_GOAL_BLOCKED ||
                       oneshot_session.goal_status == DSCO_GOAL_PAUSED ||
                       oneshot_session.goal_status == DSCO_GOAL_BUDGET_LIMITED) {
                fprintf(stderr, "error: goal ended %s: %s\n",
                        session_goal_status_to_string(oneshot_session.goal_status),
                        oneshot_session.goal_reason[0] ? oneshot_session.goal_reason
                                                       : "no reason recorded");
                oneshot_had_error = true;
                done = true;
            } else if (done && goal_is_active(&oneshot_session)) {
                bool controller_progress =
                    oneshot_session.goal_queue.revision != goal_queue_revision_at_request ||
                    oneshot_session.goal_revision != goal_revision_at_request;
                if (goal_continue(&oneshot_session, controller_progress)) {
                    char next_goal_task[GOAL_PROMPT_SIZE];
                    goal_make_autorun_prompt(&oneshot_session, next_goal_task,
                                             sizeof(next_goal_task));
                    if (next_goal_task[0]) {
                        conv_add_user_text(&conv, next_goal_task);
                        done = false;
                    }
                } else {
                    fprintf(stderr, "error: goal controller paused: %s\n",
                            oneshot_session.goal_reason[0] ? oneshot_session.goal_reason
                                                           : "no verified progress");
                    oneshot_had_error = true;
                    done = true;
                }
            }

            baseline_log("turn",
                         done ? "turn_done" : "turn_continue",
                         sr.parsed.stop_reason ? sr.parsed.stop_reason : "",
                         NULL);
            json_free_response(&sr.parsed);
            if (done) { oneshot_completed = true; break; }
        }
        s_oneshot_hold_text = false;
        if (claude_compat_active())
            claude_compat_fire_stop();
        if (!oneshot_completed && !oneshot_had_error) {
            fprintf(stderr, "error: headless run incomplete (interrupted or hard turn ceiling reached)\n");
            oneshot_had_error = true;
        }
        {
            jbuf_t av;
            jbuf_init(&av, 160);
            jbuf_appendf(&av, "{\"phase\":\"%s\",\"steps\":%d,\"error\":%s}",
                         oneshot_had_error ? "error" : "idle", turns,
                         oneshot_had_error ? "true" : "false");
            agent_event_emit_simple("autonomy.state",
                                    oneshot_had_error ? "error" : "idle", av.data,
                                    AGENT_EVENT_DURABLE | AGENT_EVENT_CALLBACK);
            jbuf_free(&av);
        }

        /* Sub-agent mode: persist the boot task, then check for more work. */
        if (getenv("DSCO_SUBAGENT") && getenv("DSCO_IPC_DB")) {
            const char *durable_agent_id = getenv("DSCO_DURABLE_AGENT_ID");
            ipc_init(NULL, durable_agent_id && durable_agent_id[0] ? durable_agent_id : NULL);
            struct sigaction sa_term;
            sa_term.sa_handler = main_sigterm_handler;
            sa_term.sa_flags = 0;
            sigemptyset(&sa_term.sa_mask);
            sigaction(SIGTERM, &sa_term, NULL);

            /* Crash handlers — log diagnostics before dying */
            main_install_crash_handlers();

            const char *depth_s = getenv("DSCO_SWARM_DEPTH");
            if (!durable_agent_id || !durable_agent_id[0]) {
                ipc_register(getenv("DSCO_PARENT_INSTANCE_ID"),
                             depth_s ? atoi(depth_s) : 0, "worker", "*");
            }
            ipc_set_status(IPC_AGENT_IDLE, "initial task complete");
            if (durable_boot_task.id > 0) {
                int boot_task_id = durable_boot_task.id;
                const char *boot_result = "";
                if (conv.count > 0) {
                    message_t *last = &conv.msgs[conv.count - 1];
                    if (last->role == ROLE_ASSISTANT && last->content_count > 0 &&
                        last->content[0].text)
                        boot_result = last->content[0].text;
                }
                bool recorded = oneshot_had_error
                    ? ipc_task_fail(boot_task_id, durable_boot_task.generation, "execution failed")
                    : ipc_task_complete(boot_task_id, durable_boot_task.generation, boot_result);
                if (!recorded)
                    fprintf(stderr, "warning: boot result rejected for stale task attempt %d/%lld\n",
                            boot_task_id, durable_boot_task.generation);
                else {
                    const char *parent = getenv("DSCO_PARENT_INSTANCE_ID");
                    if (parent && parent[0]) {
                        char notice[1024];
                        snprintf(notice, sizeof(notice),
                                 "Task %d generation %lld %s. Result: %.800s. Review the durable task record and act on the outcome.",
                                 boot_task_id, durable_boot_task.generation,
                                 oneshot_had_error ? "failed" : "completed",
                                 oneshot_had_error ? "execution failed" : boot_result);
                        if (!ipc_send(parent, "task.outcome", notice))
                            fprintf(stderr, "warning: parent outcome notification failed for task %d\n", boot_task_id);
                    }
                }
            }

            /* Check for queued tasks. Named durable identities wait cheaply on
             * SQLite and suspend after an idle lease; no provider calls occur
             * while idle. Ephemeral swarm workers retain drain-and-exit behavior. */
            int durable_poll_ms = 1000;
            int durable_idle_exit_ms = 30000;
            if (durable_agent_id && durable_agent_id[0]) {
                const char *v = getenv("DSCO_DURABLE_POLL_MS");
                if (v && atoi(v) >= 100) durable_poll_ms = atoi(v);
                v = getenv("DSCO_DURABLE_IDLE_EXIT_MS");
                if (v && atoi(v) >= 1000) durable_idle_exit_ms = atoi(v);
            }
            double durable_idle_started = perf_now_ms();
            while (!g_main_interrupted) {
                ipc_task_t task;
                bool claimed = durable_agent_id && durable_agent_id[0]
                                   ? ipc_task_claim_targeted(&task)
                                   : ipc_task_claim(&task);
                if (!claimed) {
                    if (!durable_agent_id || !durable_agent_id[0] ||
                        perf_now_ms() - durable_idle_started >= durable_idle_exit_ms)
                        break;
                    ipc_heartbeat();
                    struct timespec wait = {.tv_sec = durable_poll_ms / 1000,
                                            .tv_nsec = (durable_poll_ms % 1000) * 1000000L};
                    nanosleep(&wait, NULL);
                    continue;
                }
                durable_idle_started = perf_now_ms();
                if (!ipc_task_start(task.id, task.generation))
                    continue; /* recovered/reassigned before execution began */
                ipc_set_status(IPC_AGENT_WORKING, task.description);

                /* Run the claimed task as a new conversation turn */
                conv_add_user_text(&conv, task.description);

                int t2 = 0;
                bool task_ok = true;
                bool task_completed = false;
                tools_loop_control_reset();
                /* Apply only operator-configured cost and request limits. */
                int task_hard_ceiling = worker_runtime_turn_ceiling(dsco_hard_turn_ceiling());
                double task_budget = 0.0;
                {
                    const char *b = getenv("DSCO_BUDGET");
                    if (b && b[0]) task_budget = atof(b);
                }
                while ((task_hard_ceiling <= 0 || t2 < task_hard_ceiling) &&
                       !g_main_interrupted) {
                    if (task_budget > 0 &&
                        oneshot_session.total_reported_cost_usd >= task_budget) {
                        fprintf(stderr, "error: cost budget exceeded: $%.4f / "
                                "$%.4f (raise via DSCO_BUDGET)\n",
                                oneshot_session.total_reported_cost_usd, task_budget);
                        task_ok = false;
                        break;
                    }
                    t2++;
                    md_reset(&s_oneshot_md);
                    char *req2 = oneshot_provider
                        ? oneshot_provider->build_request(oneshot_provider, &conv, &oneshot_session,
                                                         dsco_max_tokens(), oneshot_key)
                        : llm_build_request_ex_for_credential(&conv, &oneshot_session,
                                                              dsco_max_tokens(), oneshot_key);
                    if (!req2) { task_ok = false; break; }

                    char chron_trace2[37], chron_span2[37];
                    main_chronicle_attempt_begin("durable_headless", oneshot_provider_name,
                                                 oneshot_session.model, req2, chron_trace2, chron_span2);
                    stream_result_t sr2 = oneshot_provider
                        ? provider_stream_reuse(oneshot_provider, oneshot_key, req2,
                                                oneshot_text_cb, oneshot_tool_cb,
                                                oneshot_tool_arg_delta_cb, oneshot_thinking_cb, NULL)
                        : llm_stream(oneshot_key, req2,
                                     oneshot_text_cb,
                                     oneshot_tool_cb,
                                     oneshot_tool_arg_delta_cb,
                                     oneshot_thinking_cb, NULL);
                    headless_chronicle_status_t chron_status2;
                    bool accounted2 = headless_account_response_at(&oneshot_session,
                        oneshot_provider_name, oneshot_key, &sr2, chron_trace2, chron_span2,
                        &chron_status2);
                    main_chronicle_attempt_end(chron_span2, sr2.ok && accounted2 &&
                                               chron_status2 != HEADLESS_CHRONICLE_FAILED);
                    if (!accounted2)
                        sr2.ok = false;
                    free(req2);
                    if (!sr2.ok) {
                        json_free_response(&sr2.parsed);
                        task_ok = false;
                        break;
                    }

                    md_flush(&s_oneshot_md);
                    printf("\n");
                    conv_add_assistant_raw(&conv, &sr2.parsed);

                    bool has_tu = false;
                    for (int i = 0; i < sr2.parsed.count; i++) {
                        content_block_t *blk = &sr2.parsed.blocks[i];
                        if (blk->type && strcmp(blk->type, "tool_use") == 0) {
                            has_tu = true;
                            char *tr = safe_malloc(MAX_TOOL_RESULT);
                            tr[0] = '\0';
                            const char *tier = session_trust_tier_to_string(oneshot_session.trust_tier);
                            struct timeval tv0, tv1;
                            gettimeofday(&tv0, NULL);
                            char chron_tool2[37] = "";
                            if (chronicle_ready() && !chronicle_tool_call_start(chron_trace2, chron_span2,
                                    blk->tool_name, blk->tool_id, blk->tool_input, chron_tool2))
                                fprintf(stderr, "warning: Chronicle tool start recording failed\n");
                            bool ok = tools_is_allowed_for_tier(blk->tool_name, tier, tr, MAX_TOOL_RESULT);
                            if (ok) {
                                ok = tools_execute_for_tier(blk->tool_name, blk->tool_input, tier,
                                                            tr, MAX_TOOL_RESULT);
                            } else {
                                baseline_log("security", "tool_blocked", tr, NULL);
                            }
                            gettimeofday(&tv1, NULL);
                            double tool_ms = (tv1.tv_sec - tv0.tv_sec) * 1000.0 +
                                             (tv1.tv_usec - tv0.tv_usec) / 1000.0;
                            if (chron_tool2[0] && !chronicle_tool_call_end(chron_trace2, chron_tool2,
                                    blk->tool_name, tr, ok, false, tool_ms))
                                fprintf(stderr, "warning: Chronicle tool completion recording failed\n");
                            SI_RECORD_TOOL(blk->tool_name, ok, tool_ms,
                                           (int)(strlen(tr) / 4));
                            conv_add_tool_result_named(&conv, blk->tool_id, blk->tool_name, tr, !ok);
                            free(tr);
                        }
                    }

                    tool_content_t *images = tool_content_take();
                    for (tool_content_t *im = images; im; im = im->next)
                        conv_add_user_image_base64(&conv, im->mime_type, im->data, "Tool observation.");
                    tool_content_free(images);

                    bool d2 = !has_tu || (sr2.parsed.stop_reason &&
                              strcmp(sr2.parsed.stop_reason, "end_turn") == 0);
                    loop_control_decision_t loop_decision2;
                    tools_loop_control_decide(t2, d2, has_tu, &loop_decision2);
                    if (loop_decision2.force_continue && loop_decision2.prompt[0]) {
                        conv_add_user_text(&conv, loop_decision2.prompt);
                        d2 = false;
                        baseline_log("agent", "loop_construct_continue",
                                     loop_decision2.reason, NULL);
                    }
                    if (loop_decision2.force_done) {
                        d2 = true;
                        baseline_log("agent", "loop_construct_done",
                                     loop_decision2.reason, NULL);
                    }
                    json_free_response(&sr2.parsed);
                    ipc_heartbeat();
                    if (d2) { task_completed = true; break; }
                }

                if (!task_completed) task_ok = false;

                /* Report task result — last assistant text */
                const char *task_result = "";
                if (conv.count > 0) {
                    message_t *last = &conv.msgs[conv.count - 1];
                    if (last->role == ROLE_ASSISTANT && last->content_count > 0 &&
                        last->content[0].text) {
                        task_result = last->content[0].text;
                    }
                }
                bool recorded = task_ok
                    ? ipc_task_complete(task.id, task.generation, task_result)
                    : ipc_task_fail(task.id, task.generation, "execution failed");
                if (!recorded)
                    fprintf(stderr, "warning: result rejected for stale task attempt %d/%lld\n",
                            task.id, task.generation);

                ipc_set_status(IPC_AGENT_IDLE, "");
            }
            if (durable_agent_id && durable_agent_id[0])
                ipc_set_status(IPC_AGENT_DURABLE, "suspended");
            ipc_shutdown();
        }

        provider_free(oneshot_provider);
        conv_free(&conv);
        free(oneshot_prompt);
        if (oneshot_had_error) {
            critical_stamp_print(stderr,
                "Headless run failed or stopped incomplete; see the specific error above.",
                "Completion is not verified. Tool or remote effects may require reconciliation.",
                "Inspect the last error and any pending effects before resuming or retrying.");
            return 1;
        }
    } else if (mux_mode) {
        const char *root = mux_initial_root;
        char cwd_buf[PATH_MAX];
        if (!root) {
            if (getcwd(cwd_buf, sizeof(cwd_buf))) root = cwd_buf;
        }
        dsco_mux_run(api_key, root);
    } else if (orchestrate_mode) {
        user_exit_requested = agent_run_orchestrated(api_key, model, worker_model, g_provider_override);
    } else {
        user_exit_requested = agent_run(api_key, model, topology_name, topology_auto, g_provider_override);
    }

    perf_mark("request complete");
    model_pricing_shutdown();
    perf_mark("pricing stopped");
    dsco_http_pool_cleanup();
    perf_mark("http pool stopped");
    dsco_http_global_cleanup();
    perf_mark("http global stopped");
    chronicle_stop();
    perf_mark("chronicle stopped");
    baseline_stop();
    perf_mark("baseline stopped");
    if (user_exit_requested && getenv("DSCO_SUPERVISED"))
        return DSCO_EXIT_USER_REQUESTED;
    if (user_exit_requested) {
        tui_terminal_restore_sane();
        dsco_maybe_exec_shell_to_keep_terminal();
    }
    return 0;
}
