-- Work out what a typed line is asking for, so nobody has to learn commands.
--
-- Three layers, cheapest first:
--   1. A leading "!" always means "send this to the build agent as written".
--   2. Short stock phrases ("undo", "what changed", "stop") are matched here.
--   3. Anything else goes to Jev, which picks one label from a fixed set.
-- With Jev off or unavailable, the line is a task for the build agent.
--
-- Jev only ever recommends. Two things it can never trigger on its own:
-- approving a permission request, and anything it is unsure about.
local config = require("dsco.config")
local jev = require("dsco.jev")

local M = {}

M.actions = {
  "agent_task",
  "research",
  "review_changes",
  "undo_last_turn",
  "cancel_turn",
  "approve_request",
  "reject_request",
  "show_denials",
  "show_status",
  "help",
}

M.label = {
  agent_task = "build agent",
  research = "research (online, read-only)",
  review_changes = "show what changed",
  undo_last_turn = "undo the last turn",
  cancel_turn = "stop the agent",
  approve_request = "approve the request",
  reject_request = "reject the request",
  show_denials = "show blocked calls",
  show_status = "status",
  help = "help",
}

local INSTRUCTION = "An operator typed a line into a coding-agent console in their editor. Choose the one action they want. "
  .. "agent_task: any request to read, explain, change, build or test code in the repository, and any reply to the agent. "
  .. "research: needs the web or information from outside the repository. "
  .. "review_changes: show what the agent changed. "
  .. "undo_last_turn: revert the agent's last changes. "
  .. "cancel_turn: stop the agent that is running now. "
  .. "approve_request or reject_request: answer a pending permission request. "
  .. "show_denials: why a tool call was blocked. "
  .. "show_status: what the agent is doing. "
  .. "help: how to use this console. "
  .. "When unsure choose agent_task."

local PHRASES = {
  undo_last_turn = { "undo", "undo that", "undo it", "undo this", "revert", "revert that", "revert it", "undo the last turn", "undo last turn" },
  cancel_turn = { "stop", "cancel", "abort", "stop it", "stop that", "cancel that", "cancel it" },
  review_changes = { "review", "changes", "what changed", "show changes", "show me the changes", "what did you change", "what did you do" },
  show_denials = { "denials", "blocked", "why blocked", "what was blocked", "what was denied", "why was that blocked" },
  show_status = { "status", "state", "whats happening", "what are you doing" },
  help = { "help", "commands", "what can i do", "what can i type", "what can i say", "how does this work" },
}
-- Only meaningful while a request is waiting. Otherwise "yes" and "no" are
-- answers to the agent and go to it as written.
local ANSWERS = {
  approve_request = { "approve", "approve it", "allow", "allow it", "yes", "y" },
  reject_request = { "reject", "reject it", "deny", "deny it", "no", "n", "dont", "do not" },
}

local function normalize(text)
  local s = text:lower():gsub("[%p]", ""):gsub("%s+", " ")
  return vim.trim(s)
end

local function lookup(table_, phrase)
  for action, phrases in pairs(table_) do
    if vim.tbl_contains(phrases, phrase) then
      return action
    end
  end
end

-- state: { running, pending, changed, denials } (booleans)
function M.match(text, state)
  local phrase = normalize(text)
  if phrase == "" and vim.trim(text) == "?" then
    return "help"
  end
  if state.pending then
    local answer = lookup(ANSWERS, phrase)
    if answer then
      return answer
    end
  end
  return lookup(PHRASES, phrase)
end

-- Is a recommended action one that makes sense right now?
local function applicable(action, state)
  if action == "cancel_turn" then
    return state.running
  elseif action == "approve_request" or action == "reject_request" then
    return state.pending
  elseif action == "undo_last_turn" or action == "review_changes" then
    return state.changed
  elseif action == "show_denials" then
    return state.denials
  end
  return true
end

local function flag(v)
  return v and "yes" or "no"
end

-- Jev's raw recommendation for a typed line. Only the line and three yes/no
-- flags are sent. cb(decision | nil, reason).
function M.ask_jev(text, state, cb)
  local subject = ("operator typed: %s\nconsole state: agent running=%s; permission request pending=%s; last turn changed files=%s"):format(
    text,
    flag(state.running),
    flag(state.pending),
    flag(state.changed)
  )
  jev.choose({ domain = "editor_intent", state = subject, instruction = INSTRUCTION, options = M.actions }, cb)
end

-- cb(action, info, text). info: { source, confidence, ms, note }.
function M.route(text, state, cb)
  text = vim.trim(text)
  if text:sub(1, 1) == "!" then
    return cb("agent_task", { source = "forced" }, vim.trim(text:sub(2)))
  end
  local matched = M.match(text, state)
  if matched then
    return cb(matched, { source = "phrase" }, text)
  end
  local opts = config.options.jev
  if not opts.enabled then
    return cb("agent_task", { source = "default" }, text)
  end
  if #text > opts.max_chars then
    return cb("agent_task", { source = "default", note = "long text goes straight to the build agent" }, text)
  end
  M.ask_jev(text, state, function(decision, reason)
    if not decision then
      return cb("agent_task", { source = "fallback", note = "jev unavailable (" .. tostring(reason) .. ")" }, text)
    end
    local info = { source = "jev", confidence = decision.confidence, ms = decision.ms, recommended = decision.choice }
    local action = decision.choice
    if decision.confidence < opts.min_confidence then
      info.note = ("jev unsure: %s at %.2f"):format(action, decision.confidence)
      action = "agent_task"
    elseif action == "cancel_turn" and state.pending then
      -- With a request waiting, "no, don't" means refuse that one call.
      -- Stopping everything is the stock phrase "stop".
      info.note = "jev: refusing the waiting request"
      action = "reject_request"
    elseif action == "approve_request" then
      -- Approval takes the operator's own unambiguous word, never a guess.
      info.note = 'to approve, type "approve"'
      action = state.pending and "ask_approve" or "agent_task"
    elseif not applicable(action, state) then
      info.note = ("jev suggested %s, which does not apply right now"):format(M.label[action] or action)
      action = "agent_task"
    end
    cb(action, info, text)
  end)
end

-- What the operator can usefully type right now, in plain words.
function M.hint(state)
  if state.pending then
    return 'a request is waiting: type "approve" or "reject"'
  elseif state.running then
    return 'agent is working: type "stop", or the next task to queue it'
  elseif state.changed then
    return 'type "what changed" or "undo", or the next task'
  end
  return "type a task, or a question to look up online"
end

return M
