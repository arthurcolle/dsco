-- Merged plugin configuration. Kept in its own module so the others can read
-- it without requiring init.lua (which requires them).
local M = {}

M.defaults = {
  -- Agents speak the Agent Client Protocol over stdio. `postures` marks an
  -- agent whose tool gate honours DSCO_ALLOW_* (only dsco). `stateless` marks
  -- an agent that runs each prompt in a fresh process, so the client carries a
  -- short recap of earlier turns. `system_prompt` sends the editor brief in
  -- session/new, a dsco extension other agents would ignore.
  agents = {
    dsco = { cmd = { "dsco", "acp", "serve" }, postures = true, stateless = true, system_prompt = true },
    opencode = { cmd = { "opencode", "acp" } },
    omp = { cmd = { "omp", "acp" } },
  },
  agent = "dsco",
  -- Path or name of the dsco binary that runs agents. Resolved through PATH,
  -- never the working directory, so a rebuild of ./dsco in the tree an agent
  -- is editing cannot replace the binary driving that agent.
  bin = nil,
  -- Starting posture for the main session and for `:Dsco research`.
  -- "guarded" is dsco's own defaults: full access, with the flow guard
  -- blocking network egress only after a real secret read plus untrusted
  -- content. "build" is the same session with the network switched off.
  posture = "guarded",
  research_posture = "research",
  -- Extra postures: name = { env = { DSCO_ALLOW_NET = "0" }, brief = "..." }.
  postures = {},
  -- Model for dsco sessions: "default" follows the model dsco is configured
  -- to use (`dsco --route-explain`), a name pins that model, and false leaves
  -- the choice to the ACP adapter's router. provider and effort are optional
  -- pins; nil leaves dsco's own resolution.
  model = "default",
  provider = nil,
  effort = nil,
  -- Extra environment for the agent process. false removes a variable.
  env = {},
  -- A headless dsco run ends when a tool call is denied. When the denial comes
  -- from the session's own posture, re-prompt up to this many times to carry
  -- on without the denied call. Other denials always stop. 0 disables.
  continue_after_denial = 2,
  -- Earlier turns recapped for stateless agents, and the cap on each reply.
  recap_turns = 3,
  recap_chars = 1200,
  -- Context attached to every prompt.
  context = { file = true, max_selection_lines = 400, max_diagnostics = 40, max_quickfix = 60 },
  -- Per-turn review: snapshot before a turn, diff after it.
  review = {
    enabled = true,
    auto_quickfix = false,
    -- Skip the snapshot when modified tracked files exceed this many bytes.
    max_snapshot_bytes = 64 * 1024 * 1024,
    git_timeout_ms = 60000,
  },
  -- Reload buffers the agent changed on disk (sets 'autoread').
  autoread = true,
  transcript = { filetype = "markdown", position = "right", size = 0.42 },
  -- The prompt composer opened by :Dsco ask with no text.
  compose = { height = 8, start_insert = true },
  -- Jev in the background: when on, a typed line that is not a stock phrase
  -- is sent to TypeSafe's Jev (through dsco's jev_decide tool) to decide
  -- whether it is a task, a web question, or an editor action. Only the line
  -- you typed and three yes/no flags are sent. Off, every line is a task.
  jev = {
    enabled = false,
    -- Below this confidence the line is treated as a task for the agent.
    min_confidence = 0.75,
    -- Longer lines are tasks; they are never sent to Jev.
    max_chars = 800,
    timeout_ms = 2500,
    -- Override the helper command (tests).
    cmd = nil,
  },
  -- How an approval request is put to you. "inline" shows it in the
  -- transcript and waits for :Dsco approve / :Dsco reject without blocking
  -- the editor. "select" also opens a vim.ui.select menu.
  approval_ui = "inline",
  handshake_timeout_ms = 20000,
  -- Key prefix for the default mappings; false disables them.
  keys = "<leader>j",
  notify = true,
}

M.options = vim.deepcopy(M.defaults)

function M.setup(opts)
  M.options = vim.tbl_deep_extend("force", vim.deepcopy(M.defaults), opts or {})
  return M.options
end

return M
