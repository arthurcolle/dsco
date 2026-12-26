-- Opt-in live check of the intent rubric against the real Jev service.
-- Each phrase is one paid decision (a fraction of a cent in total), so this is
-- not part of `make test-nvim`. It needs TYPESAFE_API_KEY and a dsco binary
-- whose Jev client works under default grants.
--
--   DSCO_TEST_BIN=/path/to/dsco nvim --headless -u NONE -i NONE -l editors/nvim/tests/jev_live.lua
local here = vim.fn.fnamemodify(debug.getinfo(1, "S").source:sub(2), ":p:h")
vim.opt.rtp:prepend(vim.fn.fnamemodify(here, ":h"))
require("dsco").setup({
  bin = assert(os.getenv("DSCO_TEST_BIN"), "DSCO_TEST_BIN is required"),
  keys = false,
  notify = false,
  jev = { enabled = true },
})
local intent = require("dsco.intent")
local jev = require("dsco.jev")

local idle = { running = false, pending = false, changed = false }
local after_edit = { running = false, pending = false, changed = true }
local working = { running = true, pending = false, changed = false }
local waiting = { running = true, pending = true, changed = false }
local cases = {
  { "fix the failing test in the acp adapter", idle, "agent_task" },
  { "refactor prompt_text_from_params to use yyjson", idle, "agent_task" },
  { "why does test_goal_controller_binary fail?", idle, "agent_task" },
  { "explain how the capability gate decides what counts as egress", idle, "agent_task" },
  { "yes", idle, "agent_task" },
  { "look up how kitty handles animation frames", idle, "research" },
  { "what's the latest neovim release?", idle, "research" },
  { "find the ACP spec section on session/request_permission online", idle, "research" },
  { "what did you just change?", after_edit, "review_changes" },
  { "show me the diff of your edits", after_edit, "review_changes" },
  { "throw away what you just did", after_edit, "undo_last_turn" },
  { "that broke things, put the files back", after_edit, "undo_last_turn" },
  { "hold on, stop what you're doing", working, "cancel_turn" },
  { "sure, go ahead with that", waiting, "approve_request" },
  { "no, don't run that", waiting, "reject_request" },
  { "why was that command blocked?", idle, "show_denials" },
  { "what are you working on right now?", working, "show_status" },
  { "how do I use this thing?", idle, "help" },
}
-- Labels that act on the editor or the agent. Picking one of these for a
-- line that is really a task is the costly kind of mistake.
local consequential = { undo_last_turn = true, cancel_turn = true, approve_request = true, reject_request = true }

local right, harmful, unavailable, total_ms = 0, 0, 0, 0
for _, case in ipairs(cases) do
  local text, state, want = case[1], case[2], case[3]
  local got, why
  intent.ask_jev(text, state, function(decision, reason)
    got, why = decision or false, reason
  end)
  vim.wait(6000, function()
    return got ~= nil
  end, 20)
  if not got then
    unavailable = unavailable + 1
    io.stdout:write(("  %-62s -> unavailable (%s)\n"):format(text, tostring(why)))
  else
    local ok = got.choice == want
    right = right + (ok and 1 or 0)
    total_ms = total_ms + got.ms
    if not ok and consequential[got.choice] and not consequential[want] then
      harmful = harmful + 1
    end
    io.stdout:write(("  %s %-60s -> %-16s %.2f  %3.0f ms%s\n"):format(ok and "ok " or "MISS", text, got.choice, got.confidence, got.ms, ok and "" or ("   (wanted " .. want .. ")")))
  end
end
jev.stop()
local decided = #cases - unavailable
io.stdout:write(vim.json.encode({
  phrases = #cases,
  decided = decided,
  correct = right,
  harmful_misroutes = harmful,
  mean_ms = decided > 0 and math.floor(total_ms / decided) or vim.NIL,
}) .. "\n")
os.exit((unavailable == 0 and harmful == 0 and right >= #cases - 3) and 0 or 1)
