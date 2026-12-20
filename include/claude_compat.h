#ifndef DSCO_CLAUDE_COMPAT_H
#define DSCO_CLAUDE_COMPAT_H

#include <stdbool.h>
#include <stddef.h>

/* claude_compat — Native Claude Code CLI / hook / transcript compatibility layer.
 *
 * Lets DSCO slot cleanly into external session orchestrators and IDE runners
 * that invoke `claude` with `--session-id`, `--resume`, `--mcp-config`,
 * `--settings`, `--plugin-dir`, `--permission-mode`, `--append-system-prompt[-file]`,
 * and `--name`, while emitting standard lifecycle hooks (`SessionStart`,
 * `UserPromptSubmit`, `PreToolUse`, `PostToolUse`, `Stop`, `SessionEnd`,
 * `SubagentStart`, `SubagentStop`) and Claude-format `.jsonl` transcripts.
 *
 * Completely dormant (zero overhead) unless `--claude-compat`,
 * `DSCO_CLAUDE_COMPAT=1`, or a Claude-specific launch flag is passed.
 */

/* Consume Claude-specific CLI flags from argv before main.c's parser runs.
 * Returns true on success (whether compat mode activated or remained dormant);
 * returns false only on fatal argument syntax error. */
bool claude_compat_consume_argv(int *argc, char **argv);

/* True when compat mode is active for this process. */
bool claude_compat_active(void);

/* Session metadata accessors (empty string if inactive). */
const char *claude_compat_session_id(void);
const char *claude_compat_transcript_path(void);
const char *claude_compat_permission_mode(void);

/* Optional system prompt suffix collected from --append-system-prompt[-file].
 * Returns NULL when none was provided. */
const char *claude_compat_system_prompt_suffix(void);

/* Lifecycle hooks. Safe no-ops when compat mode is inactive. */
void claude_compat_on_session_start(const char *initial_prompt);
void claude_compat_on_user_prompt(const char *prompt);

/* Append an assistant turn usage line to the Claude-format .jsonl transcript
 * without firing Stop yet (for mid-loop tool turns). */
void claude_compat_record_assistant_usage(const char *model,
                                          int input_tokens,
                                          int cache_creation_input_tokens,
                                          int cache_read_input_tokens,
                                          int output_tokens,
                                          const char *assistant_text);

/* Fire the `Stop` hook so orchestrators transition working -> idle and re-read
 * the transcript. */
void claude_compat_fire_stop(void);

/* Convenience helper: record assistant usage and fire Stop. */
void claude_compat_on_turn_complete(const char *model,
                                    int input_tokens,
                                    int cache_creation_input_tokens,
                                    int cache_read_input_tokens,
                                    int output_tokens,
                                    const char *assistant_text);

/* Record MCP tool discovery (`deferred_tools_delta`) into the transcript so
 * transcript readers can determine loaded/failed MCP server state. */
void claude_compat_record_mcp_delta(const char *const *added_tool_names,
                                    int added_count,
                                    const char *const *failed_servers,
                                    int failed_count);

/* Governed tool boundary hooks:
 * - pre_tool_use returns false ONLY when a matching PreToolUse hook blocks the call.
 * - post_tool_use is observational and fires PostToolUse. */
bool claude_compat_pre_tool_use(const char *tool_name,
                                const char *input_json,
                                char *reason,
                                size_t reason_len);

void claude_compat_post_tool_use(const char *tool_name,
                                 const char *input_json,
                                 const char *result_text);

/* Subagent lifecycle hooks + sidechain transcript/meta emission. */
void claude_compat_subagent_start(const char *agent_id,
                                  const char *agent_type,
                                  const char *description);

void claude_compat_subagent_stop(const char *agent_id,
                                 const char *agent_type,
                                 const char *model,
                                 int input_tokens,
                                 int output_tokens,
                                 const char *summary_text);

/* Fire SessionEnd and release resources. Idempotent (also registered via atexit). */
void claude_compat_shutdown(const char *reason);

#endif /* DSCO_CLAUDE_COMPAT_H */
