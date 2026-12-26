-- dsco.nvim: drive dsco agents from Neovim over the Agent Client Protocol.
local compose = require("dsco.compose")
local config = require("dsco.config")
local context = require("dsco.context")
local intent = require("dsco.intent")
local jev = require("dsco.jev")
local posture = require("dsco.posture")
local review = require("dsco.review")
local sessions = require("dsco.session")
local transcript = require("dsco.transcript")

local M = {}

local MAIN, RESEARCH = "main", "research"
local confirmed_unguarded = false

local function info(msg, level)
  vim.notify("dsco: " .. msg, level or vim.log.levels.INFO)
end

local function main()
  return sessions.ensure(MAIN)
end

local function research()
  return sessions.ensure(RESEARCH, { posture = config.options.research_posture })
end

-- Commands run from inside a transcript act on that transcript's session.
local function current()
  local buf = vim.api.nvim_get_current_buf()
  for _, s in pairs(sessions.sessions) do
    if s.bufnr == buf then
      return s
    end
  end
  return main()
end

-- ── prompting ────────────────────────────────────────────────────────────

local function send(session, text, ctx_block)
  text = vim.trim(text or "")
  if text == "" then
    return
  end
  local unsaved = context.unsaved()
  if #unsaved > 0 then
    info("agent reads the disk; unsaved: " .. table.concat(unsaved, ", "), vim.log.levels.WARN)
  end
  transcript.open(session, false)
  session:prompt(text, ctx_block)
end

-- opts: range = { first, last }, diagnostics, quickfix, session
function M.ask(text, opts)
  opts = opts or {}
  local session = opts.session or current()
  -- The context is what the editor looked like when you asked, not when the
  -- composer is sent: by then the cursor is in the composer.
  local block = context.build({
    buf = vim.api.nvim_get_current_buf(),
    range = opts.range,
    diagnostics = opts.diagnostics,
    quickfix = opts.quickfix,
  })
  if text and vim.trim(text) ~= "" then
    return send(session, text, block)
  end
  compose.open(session, function(written)
    if opts.session then
      send(session, written, block)
    else
      M.say(written, { session = session, block = block })
    end
  end)
end

-- The session that needs the operator: one with a request waiting, else the
-- one in front of them.
local function attention()
  for _, s in pairs(sessions.sessions) do
    if #s.perms > 0 then
      return s
    end
  end
  return current()
end

local function state_of(s)
  local last = s.last_turn
  return {
    running = s.state == "running" or s.state == "starting",
    pending = #s.perms > 0,
    changed = last ~= nil and last.changes ~= nil and review.count(last.changes) > 0,
    denials = #s.denials > 0,
  }
end

local function trail(session, text, action, info)
  local what = intent.label[action] or action
  local line
  if info.source == "jev" and not info.note then
    line = ("  jev → %s (%.2f, %.0f ms)"):format(what, info.confidence, info.ms or 0)
  elseif info.source == "phrase" then
    line = ('  "%s" → %s'):format(text, what)
  elseif info.note then
    line = ("  %s → %s"):format(info.note, what)
  end
  if line then
    transcript.lines(session, line, "DscoMeta")
  end
end

-- The plain-words front door: work out what a typed line asks for, do it.
-- opts: session, block (editor context captured when the operator asked)
function M.say(text, opts)
  opts = opts or {}
  text = vim.trim(text or "")
  if text == "" then
    return
  end
  local session = opts.session or current()
  local focus = attention()
  intent.route(text, state_of(focus), function(action, why, cleaned)
    if action == "agent_task" then
      trail(session, cleaned, action, why)
      send(session, cleaned, opts.block)
    elseif action == "research" then
      -- A session that is online can look things up itself, and the answer
      -- stays in the conversation. An offline one hands the question to the
      -- separate read-only research session.
      local online = true
      if session:uses_postures() then
        local env = {}
        posture.apply(env, session.posture)
        online = posture.legs(env).untrusted
      end
      local target = online and session or research()
      trail(target, cleaned, action, why)
      send(target, cleaned, opts.block)
    elseif action == "ask_approve" then
      info("a request is waiting: type \"approve\" to allow it or \"reject\" to refuse", vim.log.levels.WARN)
    else
      trail(focus, cleaned, action, why)
      local run = {
        review_changes = M.review,
        undo_last_turn = M.undo,
        cancel_turn = M.cancel,
        approve_request = M.approve,
        reject_request = M.reject,
        show_denials = M.denials,
        show_status = M.status,
        help = M.help,
      }
      run[action]()
    end
  end)
end

-- What to type next, for the composer's title bar.
function M.compose_bar(name)
  local s = sessions.get(name)
  if not s then
    return ""
  end
  local label = s:uses_postures() and s.posture or s.agent_name
  local bar = (" dsco %s [%s]   <CR> sends · q closes   │   %s "):format(name, label, intent.hint(state_of(attention())))
  return (bar:gsub("%%", "%%%%"))
end

function M.fix(text, opts)
  opts = opts or {}
  local has_qf = #vim.fn.getqflist() > 0
  local has_diag = #vim.diagnostic.get(0) > 0
  if not has_qf and not has_diag then
    if text and vim.trim(text) ~= "" then
      return M.ask("fix " .. text, { range = opts.range })
    end
    return info("nothing to fix: quickfix list and diagnostics are empty", vim.log.levels.WARN)
  end
  local lead = "Fix the problems listed in the editor context. Rebuild or rerun the relevant check to confirm."
  if text and vim.trim(text) ~= "" then
    lead = lead .. "\n" .. text
  end
  M.ask(lead, { range = opts.range, diagnostics = has_diag, quickfix = has_qf })
end

function M.research(text, opts)
  opts = opts or {}
  M.ask(text, { range = opts.range, session = research() })
end

-- ── session control ──────────────────────────────────────────────────────

function M.toggle(name)
  transcript.toggle(name and sessions.ensure(name) or current())
end

function M.cancel()
  local s = current()
  if not s:cancel() then
    info("no turn is running in " .. s.name)
  end
end

function M.stop()
  for _, s in pairs(sessions.sessions) do
    s:stop()
  end
  jev.stop()
  info("agent processes stopped")
end

function M.set_posture(name)
  local s = current()
  if not name or name == "" then
    local lines = {}
    for _, n in ipairs(posture.names()) do
      lines[#lines + 1] = (n == s.posture and "* " or "  ") .. posture.describe(n)
    end
    return info(("postures for %s:\n%s"):format(s.name, table.concat(lines, "\n")))
  end
  local p = posture.get(name)
  if not p then
    return info("unknown posture: " .. name, vim.log.levels.ERROR)
  end
  if not s:uses_postures() then
    return info(("agent %s enforces its own permissions; postures apply to dsco only"):format(s.agent_name), vim.log.levels.WARN)
  end
  if s.state == "running" then
    return info("a turn is running; cancel it before changing posture", vim.log.levels.WARN)
  end
  if p.confirm and not confirmed_unguarded then
    local typed, answer = pcall(vim.fn.input, ("%s\nType the posture name to confirm: "):format(posture.describe(name)))
    if not typed or answer ~= name then
      return info("posture unchanged", vim.log.levels.WARN)
    end
    confirmed_unguarded = true
  end
  s:stop()
  s.posture = name
  transcript.lines(s, { "", "  posture → " .. posture.describe(name) }, "DscoMeta")
  info("posture " .. posture.describe(name))
  vim.cmd.redrawstatus({ bang = true })
end

function M.set_agent(name)
  local s = current()
  if not name or name == "" then
    local names = vim.tbl_keys(config.options.agents)
    table.sort(names)
    return info(("agent for %s: %s (available: %s)"):format(s.name, s.agent_name, table.concat(names, ", ")))
  end
  if not config.options.agents[name] then
    return info("unknown agent: " .. name, vim.log.levels.ERROR)
  end
  if s.state == "running" then
    return info("a turn is running; cancel it before changing agent", vim.log.levels.WARN)
  end
  s:stop()
  s.agent_name = name
  s.history = {}
  transcript.lines(s, { "", "  agent → " .. name }, "DscoMeta")
end

function M.approve()
  if not attention():answer(true) then
    info("no approval is pending")
  end
end

function M.reject()
  if not attention():answer(false) then
    info("no approval is pending")
  end
end

-- ── review ───────────────────────────────────────────────────────────────

function M.review()
  local s = current()
  local n = review.quickfix(s.last_turn, true)
  if n == 0 then
    info("the last turn changed no files" .. (s.last_turn and "" or " (no finished turn yet)"))
  end
end

function M.diff(path)
  local ok, err = review.diff_view(current().last_turn, path ~= "" and path or nil)
  if not ok then
    info(err, vim.log.levels.WARN)
  end
end

function M.undo()
  local s = current()
  local turn = s.last_turn
  if not (turn and turn.changes and #turn.changes.files > 0) then
    return info("nothing to undo")
  end
  if s.state == "running" then
    return info("a turn is running; cancel it before undoing the previous one", vim.log.levels.WARN)
  end
  local n = #turn.changes.files
  local asked, choice = pcall(
    vim.fn.confirm,
    ("Restore %d tracked file%s to their state before turn %d?\nFiles edited since the turn ended are skipped."):format(n, n == 1 and "" or "s", turn.n),
    "&Restore\n&Cancel",
    2
  )
  if not asked or choice ~= 1 then
    return
  end
  review.undo(turn, function(res, err)
    if not res then
      return info(err, vim.log.levels.WARN)
    end
    local lines = { ("  undo turn %d: restored %d, skipped %d"):format(turn.n, #res.restored, #res.skipped) }
    for _, path in ipairs(res.skipped) do
      lines[#lines + 1] = "    skipped (changed since): " .. path
    end
    for _, path in ipairs(res.created) do
      lines[#lines + 1] = "    left in place (created by the turn): " .. path
    end
    transcript.lines(s, lines, "DscoMeta")
    info(lines[1]:gsub("^%s+", ""))
    turn.changes.files = {}
  end)
end

function M.denials()
  local s = current()
  local items = {}
  for _, d in ipairs(s.denials) do
    items[#items + 1] = {
      bufnr = s.bufnr,
      lnum = d.lnum,
      text = ("turn %d %s [%s] %s — %s"):format(d.turn, d.tool or "tool", d.kind, d.input or "", d.hint ~= "" and d.hint or d.reason),
    }
  end
  if #items == 0 then
    return info("no denials in " .. s.name)
  end
  vim.fn.setqflist({}, " ", { title = "dsco denials (" .. s.name .. ")", items = items })
  vim.cmd("botright copen")
end

-- ── status ───────────────────────────────────────────────────────────────

local function status_text(s)
  local bits = { "dsco" }
  if s:uses_postures() then
    bits[#bits + 1] = "[" .. s.posture .. "]"
  else
    bits[#bits + 1] = "[" .. s.agent_name .. "]"
  end
  if s.state == "running" and s.turn then
    bits[#bits + 1] = ("● turn %d, %d tools"):format(s.turn.n, s.turn.tools)
  elseif s.state == "starting" then
    bits[#bits + 1] = "… starting"
  elseif s.state == "idle" then
    bits[#bits + 1] = "○ idle"
  else
    bits[#bits + 1] = "· stopped"
  end
  if #s.queue > 0 then
    bits[#bits + 1] = ("+%d queued"):format(#s.queue)
  end
  if #s.perms > 0 then
    bits[#bits + 1] = "⚠ approval pending"
  end
  if #s.denials > 0 then
    bits[#bits + 1] = ("⛔%d"):format(#s.denials)
  end
  return table.concat(bits, " ")
end

-- For 'statusline' or lualine: empty until a session exists.
function M.statusline()
  local s = sessions.get(MAIN)
  return s and status_text(s) or ""
end

function M.winbar(name)
  local s = sessions.get(name)
  if not s then
    return ""
  end
  return " " .. status_text(s):gsub("%%", "%%%%") .. " "
end

function M.status()
  local lines = {}
  for _, name in ipairs({ MAIN, RESEARCH }) do
    local s = sessions.get(name)
    if s then
      lines[#lines + 1] = ("%s: %s"):format(name, status_text(s))
      lines[#lines + 1] = ("  agent %s  binary %s  cwd %s"):format(s.agent_name, s.binary or "(not started)", s.cwd)
      if s:uses_postures() then
        lines[#lines + 1] = "  " .. posture.describe(s.posture)
      end
      if s.model then
        lines[#lines + 1] = "  routed model " .. s.model
      end
    end
  end
  if #lines == 0 then
    lines[1] = "no sessions yet; press the prompt key and type what you want"
  end
  if config.options.jev.enabled then
    local st = jev.stats
    lines[#lines + 1] = ("jev: on, %d decided, %d failed%s%s"):format(
      st.decided,
      st.failed,
      st.last_ms and (", last %.0f ms"):format(st.last_ms) or "",
      st.last_error and (", last error: " .. st.last_error) or ""
    )
  else
    lines[#lines + 1] = "jev: off (stock phrases still work)"
  end
  info(table.concat(lines, "\n"))
  return lines
end

-- ── commands ─────────────────────────────────────────────────────────────

-- `words` is how many words may follow the subcommand. A longer line is a
-- prompt that merely starts with that word (":Dsco review the gate code").
local subcommands = {
  ask = { fn = function(a)
    M.ask(a.text, { range = a.range })
  end },
  fix = { fn = function(a)
    M.fix(a.text, { range = a.range })
  end },
  research = { fn = function(a)
    M.research(a.text, { range = a.range })
  end },
  toggle = { words = 1, fn = function(a)
    M.toggle(a.text ~= "" and a.text or nil)
  end },
  posture = { words = 1, fn = function(a)
    M.set_posture(a.text)
  end },
  agent = { words = 1, fn = function(a)
    M.set_agent(a.text)
  end },
  diff = { words = 1, fn = function(a)
    M.diff(a.text)
  end },
  cancel = { words = 0, fn = function()
    M.cancel()
  end },
  stop = { words = 0, fn = function()
    M.stop()
  end },
  approve = { words = 0, fn = function()
    M.approve()
  end },
  reject = { words = 0, fn = function()
    M.reject()
  end },
  review = { words = 0, fn = function()
    M.review()
  end },
  undo = { words = 0, fn = function()
    M.undo()
  end },
  denials = { words = 0, fn = function()
    M.denials()
  end },
  status = { words = 0, fn = function()
    M.status()
  end },
  help = { words = 0, fn = function()
    M.help()
  end },
}

local HELP = [[
Press the prompt key (<leader>jj) and type what you want, in plain words:

  fix the failing test in the acp adapter     a task for the agent
  look up how kitty handles animation frames  a web question (separate, read-only session)
  what changed                                list what the last turn edited
  undo                                        put those files back
  stop                                        cancel the running turn
  approve / reject                            answer a waiting permission request
  status / help

Start a line with ! to send it to the agent exactly as written.
<CR> in normal mode sends, q closes and keeps the draft.

The same things as commands, if you want them:
:Dsco ask [text]        prompt the agent (no text: open the composer)
:Dsco research [text]   prompt the research session
:Dsco fix [note]        send diagnostics and the quickfix list to be fixed
:Dsco toggle [name]     show or hide a transcript (main, research)
:Dsco review | diff [file] | undo | denials
:Dsco cancel | approve | reject | status | stop
:Dsco posture [name]    build, research, guarded, unguarded
:Dsco agent [name]      switch ACP agent
In a transcript: <CR> tool call detail, ga/gr approve/reject, <C-c> cancel, q close.]]

function M.help()
  info("\n" .. HELP)
end

function M.command(cmd)
  local args = cmd.args or ""
  local first, rest = args:match("^(%S+)%s*(.*)$")
  local range = cmd.range and cmd.range > 0 and { cmd.line1, cmd.line2 } or nil
  local sub = first and subcommands[first]
  rest = vim.trim(rest or "")
  local words = rest == "" and 0 or #vim.split(rest, "%s+")
  if sub and (not sub.words or words <= sub.words) then
    return sub.fn({ text = rest, range = range })
  end
  M.say(args, { block = context.build({ buf = vim.api.nvim_get_current_buf(), range = range }) })
end

function M.complete(arglead, cmdline)
  local words = vim.split(cmdline, "%s+")
  if #words <= 2 then
    local names = vim.tbl_keys(subcommands)
    table.sort(names)
    return vim.tbl_filter(function(n)
      return n:sub(1, #arglead) == arglead
    end, names)
  end
  local pool = {}
  if words[2] == "posture" then
    pool = posture.names()
  elseif words[2] == "agent" then
    pool = vim.tbl_keys(config.options.agents)
  elseif words[2] == "toggle" then
    pool = { MAIN, RESEARCH }
  end
  return vim.tbl_filter(function(n)
    return n:sub(1, #arglead) == arglead
  end, pool)
end

local function keymaps(prefix)
  local function map(mode, suffix, rhs, desc)
    vim.keymap.set(mode, prefix .. suffix, rhs, { silent = true, desc = "dsco: " .. desc })
  end
  map("n", "j", "<cmd>Dsco ask<cr>", "prompt")
  map("x", "j", ":Dsco ask<cr>", "prompt with selection")
  map("n", "f", "<cmd>Dsco fix<cr>", "fix diagnostics and quickfix")
  map("n", "s", "<cmd>Dsco research<cr>", "research (online, read-only)")
  map("x", "s", ":Dsco research<cr>", "research with selection")
  map("n", "t", "<cmd>Dsco toggle<cr>", "toggle transcript")
  map("n", "c", "<cmd>Dsco cancel<cr>", "cancel turn")
  map("n", "r", "<cmd>Dsco review<cr>", "review last turn's changes")
  map("n", "d", "<cmd>Dsco diff<cr>", "diff file against turn start")
  map("n", "u", "<cmd>Dsco undo<cr>", "undo last turn")
  map("n", "x", "<cmd>Dsco denials<cr>", "gate denials")
  map("n", "a", "<cmd>Dsco approve<cr>", "approve pending request")
  map("n", "n", "<cmd>Dsco reject<cr>", "reject pending request")
  map("n", "p", "<cmd>Dsco posture<cr>", "show postures")
  map("n", "i", "<cmd>Dsco status<cr>", "status")
end

function M.setup(opts)
  local options = config.setup(opts)
  transcript.define_highlights()
  if options.autoread then
    vim.o.autoread = true
  end
  if options.keys then
    keymaps(options.keys)
  end
  local group = vim.api.nvim_create_augroup("dsco", { clear = true })
  vim.api.nvim_create_autocmd("ColorScheme", { group = group, callback = transcript.define_highlights })
  vim.api.nvim_create_autocmd("VimLeavePre", {
    group = group,
    callback = function()
      for _, s in pairs(sessions.sessions) do
        s:stop()
      end
      jev.stop()
    end,
  })
  M.did_setup = true
end

return M
