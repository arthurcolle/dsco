-- One agent session: an ACP process, its transcript, its queue of prompts.
local config = require("dsco.config")
local gate = require("dsco.gate")
local posture = require("dsco.posture")
local review = require("dsco.review")
local rpc = require("dsco.rpc")
local transcript = require("dsco.transcript")

local M = {}

local Session = {}
Session.__index = Session

M.sessions = {}

local function notify(msg, level)
  if config.options.notify then
    vim.notify("dsco: " .. msg, level or vim.log.levels.INFO)
  end
end

local function now_ms()
  return vim.uv.hrtime() / 1e6
end

function M.get(name)
  return M.sessions[name]
end

-- The model dsco itself would use by default, asked of the binary once. The
-- ACP adapter otherwise starts from its own built-in model, so an editor
-- session would quietly run something other than what the operator set up.
local default_models = {}

local function default_model(exe, cb)
  if default_models[exe] ~= nil then
    return cb(default_models[exe] or nil)
  end
  local ok = pcall(vim.system, { exe, "--route-explain" }, { text = true, timeout = 10000 }, function(r)
    local model = r.code == 0 and (r.stdout or ""):match("default_model:%s*(%S+)") or nil
    vim.schedule(function()
      default_models[exe] = model or false
      cb(model)
    end)
  end)
  if not ok then
    cb(nil)
  end
end

function M.ensure(name, opts)
  local s = M.sessions[name]
  if s then
    return s
  end
  opts = opts or {}
  s = setmetatable({
    name = name,
    agent_name = opts.agent or config.options.agent,
    posture = opts.posture or config.options.posture,
    cwd = opts.cwd or vim.fn.getcwd(),
    state = "dead",
    queue = {},
    tools = {},
    denials = {},
    perms = {},
    history = {},
    turns = 0,
  }, Session)
  M.sessions[name] = s
  return s
end

function Session:agent()
  return config.options.agents[self.agent_name]
end

function Session:uses_postures()
  local agent = self:agent()
  return agent and agent.postures == true
end

-- The exact environment the agent process starts with.
function Session:environment()
  local env = vim.fn.environ()
  local opts = config.options
  if self:uses_postures() then
    posture.apply(env, self.posture)
    if self.model_pin then
      env.DSCO_ACP_MODEL = self.model_pin
    end
    if opts.provider then
      env.DSCO_ACP_PROVIDER = opts.provider
    end
    if opts.effort then
      env.DSCO_ACP_EFFORT = opts.effort
    end
  end
  for key, value in pairs(opts.env or {}) do
    if value == false then
      env[key] = nil
    else
      env[key] = tostring(value)
    end
  end
  return env
end

function Session:command()
  local agent = self:agent()
  if not agent then
    return nil, "unknown agent: " .. tostring(self.agent_name)
  end
  local cmd = vim.deepcopy(agent.cmd)
  if self.agent_name == "dsco" and config.options.bin then
    cmd[1] = config.options.bin
  end
  local exe = vim.fn.exepath(cmd[1])
  if exe == "" then
    return nil, "agent binary not found on PATH: " .. cmd[1]
  end
  cmd[1] = exe
  return cmd
end

local function editor_brief(self)
  local p = self:uses_postures() and posture.get(self.posture) or nil
  local lines = {
    "You are being driven from the operator's Neovim. The working tree is shared with the operator "
      .. "and may hold their uncommitted work: change only what the task needs, and never revert, "
      .. "reset or check out files you did not edit in this turn.",
    "After each turn the operator reviews a diff of exactly what you changed, so finish with a short "
      .. "summary of what you did and what you verified.",
  }
  if p and p.brief and p.brief ~= "" then
    lines[#lines + 1] = p.brief
  end
  return table.concat(lines, "\n")
end

function Session:_fail(message)
  self.state = "dead"
  transcript.lines(self, { "", "✗ " .. message }, "DscoToolFailed")
  notify(message, vim.log.levels.ERROR)
  local queued = self.queue
  self.queue = {}
  if #queued > 0 then
    transcript.lines(self, ("  dropped %d queued prompt(s)"):format(#queued), "DscoMeta")
  end
end

function Session:start()
  if self.rpc and self.rpc.alive then
    return true
  end
  local cmd, err = self:command()
  if not cmd then
    self:_fail(err)
    return false
  end
  self.state = "starting"
  self.session_id = nil
  local want = config.options.model
  if self:uses_postures() and want == "default" then
    default_model(cmd[1], function(model)
      if self.state ~= "starting" or self.rpc then
        return
      end
      self.model_pin = model
      if not model then
        transcript.lines(self, "  could not read dsco's default model; the ACP router will choose", "DscoMeta")
      end
      self:_spawn(cmd)
    end)
  else
    self.model_pin = type(want) == "string" and want or nil
    self:_spawn(cmd)
  end
  return true
end

function Session:_spawn(cmd)
  local env = self:environment()
  local client, spawn_err
  client, spawn_err = rpc.start({
    cmd = cmd,
    env = env,
    cwd = self.cwd,
    on_notify = function(method, params)
      if method == "session/update" and params.update then
        self:_update(params.update)
      end
    end,
    on_request = function(method, params, respond)
      if method == "session/request_permission" then
        self:_permission(params, respond)
      else
        respond(nil, { code = -32601, message = "method not found: " .. method })
      end
    end,
    on_exit = function(code, signal)
      self:_exited(client, code, signal)
    end,
    on_error = function(message)
      pcall(transcript.lines, self, "  ✗ client error while handling an agent message: " .. message, "DscoToolFailed")
    end,
  })
  if not client then
    self:_fail("could not start " .. cmd[1] .. ": " .. tostring(spawn_err))
    return false
  end
  self.rpc = client
  self.binary = cmd[1]

  vim.defer_fn(function()
    if self.rpc == client and self.state == "starting" then
      client:stop()
      self:_fail(("agent did not finish the ACP handshake within %d ms"):format(config.options.handshake_timeout_ms))
    end
  end, config.options.handshake_timeout_ms)

  client:request("initialize", {
    protocolVersion = 1,
    clientCapabilities = { fs = { readTextFile = false, writeTextFile = false }, terminal = false },
    clientInfo = { name = "dsco.nvim", version = "0.1.0" },
  }, function(init_err, init)
    if self.rpc ~= client then
      return
    end
    if init_err then
      return self:_fail("initialize failed: " .. tostring(init_err.message))
    end
    self.agent_info = init and init.agentInfo or nil
    local params = { cwd = self.cwd, mcpServers = {} }
    local agent = self:agent()
    if agent.system_prompt then
      params.systemPrompt = editor_brief(self)
    end
    client:request("session/new", params, function(new_err, created)
      if self.rpc ~= client then
        return
      end
      if new_err or not (created and created.sessionId) then
        return self:_fail("session/new failed: " .. tostring(new_err and new_err.message or "no sessionId"))
      end
      self.session_id = created.sessionId
      self.state = "idle"
      self:_pump()
    end)
  end)
  return true
end

function Session:_exited(client, code, signal)
  -- A process that was stopped on purpose, or replaced, is not this session's
  -- concern any more.
  if self.rpc ~= client then
    return
  end
  local was = self.state
  self.state = "dead"
  self.rpc = nil
  if self.turn or was == "starting" then
    local tail = client and client:stderr_tail(6) or {}
    local lines = { ("✗ agent process exited (code %s, signal %s)"):format(tostring(code), tostring(signal)) }
    for _, line in ipairs(tail) do
      lines[#lines + 1] = "    " .. line
    end
    transcript.lines(self, lines, "DscoToolFailed")
  end
  vim.cmd.redrawstatus({ bang = true })
end

function Session:stop()
  for _, p in ipairs(self.perms) do
    p.respond({ outcome = { outcome = "cancelled" } })
  end
  self.perms = {}
  if self.rpc then
    self.rpc:stop()
    self.rpc = nil
  end
  self.state = "dead"
end

-- Queue a prompt. `context` is the editor-context block, or nil.
function Session:prompt(text, context)
  self.queue[#self.queue + 1] = { text = text, context = context }
  if self.state == "running" then
    transcript.lines(self, ("  queued (%d waiting): %s"):format(#self.queue, text:gsub("%s+", " "):sub(1, 80)), "DscoMeta")
  end
  self:_pump()
end

function Session:_pump()
  if self.state == "dead" then
    if #self.queue > 0 then
      self:start()
    end
    return
  end
  if self.state ~= "idle" or #self.queue == 0 then
    return
  end
  self:_begin(table.remove(self.queue, 1))
end

local function recap(self)
  local agent = self:agent()
  local keep = config.options.recap_turns
  if not (agent and agent.stateless) or keep <= 0 or #self.history == 0 then
    return nil
  end
  local cap = config.options.recap_chars
  local out = { "<earlier-turns note=\"recap supplied by the editor; you have no other memory of them\">" }
  for i = math.max(1, #self.history - keep + 1), #self.history do
    local h = self.history[i]
    local reply = h.reply
    if #reply > cap then
      reply = reply:sub(1, cap) .. " …[truncated]"
    end
    out[#out + 1] = ("turn %d operator: %s"):format(h.n, h.prompt)
    out[#out + 1] = ("turn %d agent: %s"):format(h.n, reply)
  end
  out[#out + 1] = "</earlier-turns>"
  return table.concat(out, "\n")
end

function Session:_begin(item)
  self.state = "running"
  self.turns = self.turns + 1
  local turn = {
    n = self.turns,
    prompt = item.text,
    started = now_ms(),
    reply = {},
    tools = 0,
    denials = 0,
    tool_index = {},
    continues = item.continues or 0,
  }
  self.turn = turn
  self.usage = nil
  local tag = self:uses_postures() and (" [" .. self.posture .. "]") or ""
  local header = { ("## ▶ turn %d%s  %s"):format(turn.n, tag, os.date("%H:%M:%S")) }
  for _, line in ipairs(vim.split(item.text, "\n", { plain = true })) do
    header[#header + 1] = "> " .. line
  end
  if self.fresh == false then
    table.insert(header, 1, "")
  end
  local row = transcript.lines(self, header)
  vim.api.nvim_buf_set_extmark(transcript.buf(self), transcript.ns, row + (header[1] == "" and 1 or 0), 0, { line_hl_group = "DscoTurn" })
  vim.cmd.redrawstatus({ bang = true })

  local parts = {}
  local earlier = recap(self)
  if earlier then
    parts[#parts + 1] = earlier
  end
  if item.context then
    parts[#parts + 1] = item.context
  end
  parts[#parts + 1] = item.text
  local full = table.concat(parts, "\n\n")
  local client = self.rpc

  review.snapshot(self.cwd, function(snap, why)
    if self.turn ~= turn or self.rpc ~= client then
      return
    end
    turn.snapshot = snap
    turn.snapshot_note = why
    if turn.cancelled then
      -- Cancelled while the snapshot was being taken: nothing was sent.
      return self:_finish(turn, nil, { stopReason = "cancelled" })
    end
    turn.sent = true
    -- One text block, serialized by hand with "text" ahead of "type": dsco
    -- adapters older than the per-block prompt parser read a block whose
    -- "type" comes first as two copies of the prompt.
    local params = ('{"sessionId":%s,"prompt":[{"text":%s,"type":"text"}]}'):format(
      vim.json.encode(self.session_id),
      vim.json.encode(full)
    )
    client:request_raw("session/prompt", params, function(err, result)
      self:_finish(turn, err, result)
    end)
  end)
end

local function content_text(content)
  if type(content) ~= "table" then
    return ""
  end
  if content.type == "text" and type(content.text) == "string" then
    return content.text
  end
  -- A tool-call content list: { { type = "content", content = {...} }, ... }
  local out = {}
  for _, item in ipairs(content) do
    if type(item) == "table" then
      if item.type == "content" then
        out[#out + 1] = content_text(item.content)
      elseif item.type == "diff" and item.path then
        out[#out + 1] = "diff: " .. item.path
      elseif item.type == "text" and item.text then
        out[#out + 1] = item.text
      end
    end
  end
  return table.concat(out, "\n")
end

function Session:_update(u)
  local turn = self.turn
  local kind = u.sessionUpdate
  if kind == "agent_message_chunk" then
    local text = content_text(u.content)
    -- dsco's adapter announces its routing decision as a message chunk.
    local model = text:match("^%[DSCO router%] model=(%S+)")
    if model then
      self.model = model
      self.routing = vim.trim(text)
      local policy = text:match("policy=(%S+)")
      transcript.lines(self, ("  model %s%s"):format(model, policy and policy ~= "fixed" and (" (router: " .. policy .. ")") or ""), "DscoMeta")
      return
    end
    if turn then
      turn.reply[#turn.reply + 1] = text
      turn.last_denial = nil
    end
    transcript.stream(self, text, "message")
  elseif kind == "agent_thought_chunk" then
    transcript.stream(self, content_text(u.content), "thought")
  elseif kind == "tool_call" or kind == "tool_call_update" then
    self:_tool(u, kind == "tool_call")
  elseif kind == "usage_update" then
    self.usage = { used = u.used, cost = u.cost and u.cost.amount or nil, currency = u.cost and u.cost.currency or nil }
  elseif kind == "plan" and type(u.entries) == "table" then
    local lines = { "  plan:" }
    for _, entry in ipairs(u.entries) do
      local box = entry.status == "completed" and "[x]" or entry.status == "in_progress" and "[~]" or "[ ]"
      lines[#lines + 1] = ("    %s %s"):format(box, tostring(entry.content or ""))
    end
    transcript.lines(self, lines, "DscoMeta")
  end
  vim.cmd.redrawstatus({ bang = true })
end

-- The most recent tool call with this id. Ids are only unique within a turn:
-- a stateless agent starts each turn in a fresh process and may reuse them.
function Session:find_tool(id)
  for i = #self.tools, 1, -1 do
    if self.tools[i].id == id then
      return self.tools[i]
    end
  end
end

function Session:_tool(u, is_new)
  local turn = self.turn
  local id = u.toolCallId or ("anon-" .. tostring(now_ms()))
  local index = turn and turn.tool_index or {}
  local tool = index[id]
  if not tool then
    tool = { id = id, status = "pending", started = now_ms(), turn = turn and turn.n or 0 }
    self.tools[#self.tools + 1] = tool
    index[id] = tool
    if turn then
      turn.tools = turn.tools + 1
    end
  end
  if turn then
    turn.last_denial = nil
  end
  if u.title then
    tool.title = u.title
  end
  if u.kind then
    tool.kind = u.kind
  end
  if u.rawInput ~= nil then
    tool.raw_input = u.rawInput
  end
  if u.status then
    tool.status = u.status
  end
  if u.content then
    local text = content_text(u.content)
    if text ~= "" then
      tool.output = text
    end
  end
  local finished = tool.status == "completed" or tool.status == "failed"
  if finished and not tool.elapsed_ms then
    tool.elapsed_ms = now_ms() - tool.started
  end
  local denial = nil
  if tool.status == "failed" and not tool.denial then
    denial = gate.parse(tool.output, self:uses_postures() and self.posture or nil)
    tool.denial = denial
  end
  transcript.tool(self, tool)
  if denial then
    if self.turn then
      self.turn.denials = self.turn.denials + 1
    end
    local lines = { "    ⛔ " .. denial.reason }
    if denial.hint ~= "" then
      lines[#lines + 1] = "       " .. denial.hint
    end
    transcript.lines(self, lines, "DscoDenied")
    denial.turn = tool.turn
    denial.lnum = transcript.last_line(self) - #lines + 1
    denial.input = transcript.summarize_input(tool.raw_input)
    self.denials[#self.denials + 1] = denial
    if self.turn then
      self.turn.last_denial = denial
    end
  end
  if finished and not is_new and config.options.autoread then
    vim.cmd("silent! checktime")
  end
end

function Session:_permission(params, respond)
  local call = params.toolCall or {}
  local reason = call._meta and call._meta.reason or ""
  local perm = {
    title = call.title or "tool",
    reason = reason,
    input = transcript.summarize_input(call.rawInput),
    options = params.options or {},
    respond = respond,
  }
  self.perms[#self.perms + 1] = perm
  transcript.lines(self, {
    ("  ⚠ approval needed: %s  %s"):format(perm.title, perm.input),
    reason ~= "" and ("     " .. reason) or "     (no reason given)",
    '     type "approve" or "reject" (or press ga / gr in this window)',
  }, "DscoDenied")
  notify(("approval needed for %s (%s)"):format(perm.title, self.name), vim.log.levels.WARN)
  vim.cmd.redrawstatus({ bang = true })

  if config.options.approval_ui ~= "select" then
    return
  end
  -- The default menu blocks the editor and is aborted by any error raised
  -- while it is open. Either way the request stays pending for
  -- :Dsco approve / :Dsco reject.
  pcall(vim.ui.select, perm.options, {
    prompt = ("dsco: %s  %s — %s"):format(perm.title, perm.input, reason),
    format_item = function(opt)
      return opt.name or opt.optionId
    end,
  }, function(choice)
    if choice then
      self:_resolve(perm, choice.optionId)
    end
  end)
end

function Session:_resolve(perm, option_id)
  for i, p in ipairs(self.perms) do
    if p == perm then
      table.remove(self.perms, i)
      perm.respond({ outcome = { outcome = "selected", optionId = option_id } })
      transcript.lines(self, ("     → %s"):format(option_id), "DscoMeta")
      vim.cmd.redrawstatus({ bang = true })
      return true
    end
  end
  return false
end

-- Answer the oldest pending approval. `allow` picks the first allow_* or
-- reject_* option the agent offered.
function Session:answer(allow)
  local perm = self.perms[1]
  if not perm then
    return false
  end
  local want = allow and "allow" or "reject"
  for _, opt in ipairs(perm.options) do
    local kind = tostring(opt.kind or opt.optionId or "")
    if kind:sub(1, #want) == want then
      return self:_resolve(perm, opt.optionId)
    end
  end
  return false
end

function Session:cancel()
  local dropped = #self.queue
  self.queue = {}
  for _, p in ipairs(self.perms) do
    p.respond({ outcome = { outcome = "cancelled" } })
  end
  self.perms = {}
  if self.state == "running" and self.rpc and self.turn then
    if self.turn.sent then
      self.rpc:notify("session/cancel", { sessionId = self.session_id })
    else
      self.turn.cancelled = true
    end
    transcript.lines(self, dropped > 0 and ("  cancelling (dropped %d queued)"):format(dropped) or "  cancelling", "DscoMeta")
    return true
  end
  return dropped > 0
end

local function summary(self, turn, stop)
  local bits = { stop, ("%.0fs"):format((now_ms() - turn.started) / 1000) }
  bits[#bits + 1] = ("%d tool call%s"):format(turn.tools, turn.tools == 1 and "" or "s")
  if turn.denials > 0 then
    bits[#bits + 1] = ("%d denied"):format(turn.denials)
  end
  if self.usage and self.usage.used then
    bits[#bits + 1] = ("%d tok"):format(self.usage.used)
    if self.usage.cost and self.usage.cost > 0 then
      bits[#bits + 1] = ("%.4f %s"):format(self.usage.cost, self.usage.currency or "USD")
    end
  end
  return "— " .. table.concat(bits, " · ")
end

function Session:_finish(turn, err, result)
  if self.turn ~= turn then
    return
  end
  local stop = err and ("error: " .. tostring(err.message)) or (result and result.stopReason) or "ended"
  turn.stop = stop
  local reply = table.concat(turn.reply)
  self.history[#self.history + 1] = { n = turn.n, prompt = turn.prompt, reply = reply ~= "" and reply or "(no reply)" }
  transcript.lines(self, { "", summary(self, turn, stop) }, err and "DscoToolFailed" or "DscoMeta")

  -- A headless dsco run ends as soon as a tool call is denied. Say so, and
  -- when the denial is one this session's own posture asked for, carry on
  -- without the denied call instead of leaving the task half done.
  local denial = stop == "end_turn" and turn.last_denial or nil
  if denial then
    turn.stopped_on = denial
    local limit = config.options.continue_after_denial or 0
    if denial.kind == "posture" and turn.continues < limit then
      transcript.lines(self, ("  turn stopped by the denial; continuing without that call (%d of %d)"):format(turn.continues + 1, limit), "DscoMeta")
      table.insert(self.queue, 1, {
        continues = turn.continues + 1,
        text = ("Continue the task from turn %d. That turn was stopped because the call `%s %s` is not permitted "
          .. "in this session: %s. Do not make that call again and do not look for another route to the "
          .. "same capability. Carry on with everything that does not need it, then say plainly what you "
          .. "could not do."):format(turn.n, denial.tool or "tool", denial.input or "", denial.reason),
      })
    elseif denial.kind == "posture" then
      transcript.lines(self, "  turn stopped by the denial; not continuing again (continue_after_denial reached)", "DscoDenied")
    else
      transcript.lines(self, "  turn stopped by the denial; dsco ends a headless run when a tool call is refused", "DscoDenied")
    end
  end

  local function done()
    self.turn = nil
    self.last_turn = turn
    if self.rpc and self.rpc.alive then
      self.state = "idle"
    end
    if not transcript.visible(self) then
      notify(("turn %d %s (%s)"):format(turn.n, stop, self.name))
    end
    vim.cmd.redrawstatus({ bang = true })
    self:_pump()
  end

  if not turn.snapshot then
    if turn.snapshot_note and turn.snapshot_note ~= "review disabled" then
      transcript.lines(self, "  no turn diff: " .. turn.snapshot_note, "DscoMeta")
    end
    return done()
  end
  review.changes(turn.snapshot, function(changes)
    turn.changes = changes
    if config.options.autoread then
      vim.cmd("silent! checktime")
    end
    local n = review.count(changes)
    if n > 0 then
      transcript.lines(self, ('  changed %d file%s: say "what changed" or "undo"'):format(n, n == 1 and "" or "s"), "DscoMeta")
      local clash = review.conflicts(turn)
      if #clash > 0 then
        local msg = "agent changed files you have unsaved edits in: " .. table.concat(clash, ", ")
        transcript.lines(self, "  ⚠ " .. msg, "DscoDenied")
        notify(msg, vim.log.levels.WARN)
      end
      if config.options.review.auto_quickfix then
        review.quickfix(turn, false)
      end
    end
    -- The end-of-turn snapshot lets undo tell the turn's edits from later ones.
    review.snapshot(self.cwd, function(end_snap)
      turn.end_tree = end_snap and end_snap.tree or nil
      done()
    end)
  end)
end

M.Session = Session
return M
