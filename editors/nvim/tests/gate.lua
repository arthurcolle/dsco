-- One real turn through the plugin against a real dsco child, whose model is
-- the loopback fixture started by tests/test_nvim_plugin.py. Prints what each
-- tool call came back as, so the caller can assert on the live gate.
--
--   DSCO_TEST_BIN, DSCO_TEST_POSTURE and the fixture environment are required.
local here = vim.fn.fnamemodify(debug.getinfo(1, "S").source:sub(2), ":p:h")
vim.opt.rtp:prepend(vim.fn.fnamemodify(here, ":h"))
vim.o.swapfile = false

local dsco = require("dsco")
dsco.setup({
  bin = assert(os.getenv("DSCO_TEST_BIN"), "DSCO_TEST_BIN is required"),
  posture = assert(os.getenv("DSCO_TEST_POSTURE"), "DSCO_TEST_POSTURE is required"),
  model = "fixture-model",
  provider = "openai",
  keys = false,
  notify = false,
  -- The pre-precision rules, for comparison with the default.
  postures = {
    strict = { env = { DSCO_FLOW_GUARD = "strict" }, summary = "dsco defaults with the strict flow guard", brief = "" },
  },
})

dsco.command({ args = "Run the three fixture steps.", range = 0 })
local session = require("dsco.session").get("main")
-- A denied call ends a turn and may queue a follow-up; wait for the chain.
local finished = vim.wait(150000, function()
  return session.last_turn ~= nil and session.turn == nil and #session.queue == 0 and session.state == "idle"
end, 25)

local rows = {}
for _, tool in ipairs(session.tools) do
  rows[#rows + 1] = {
    turn = tool.turn,
    title = tool.title,
    status = tool.status,
    input = require("dsco.transcript").summarize_input(tool.raw_input),
    output = (tool.output or ""):sub(1, 200),
    denial = tool.denial and { kind = tool.denial.kind, var = tool.denial.var, recovery = tool.denial.recovery ~= nil } or vim.NIL,
  }
end

local turn = session.last_turn
local replies = {}
for _, h in ipairs(session.history) do
  replies[#replies + 1] = h.reply
end
io.stdout:write(vim.json.encode({
  finished = finished,
  posture = session.posture,
  turns = session.turns,
  stop = turn and turn.stop or vim.NIL,
  reply = table.concat(replies, "\n"),
  tools = rows,
  transcript = table.concat(vim.api.nvim_buf_get_lines(session.bufnr, 0, -1, false), "\n"),
}) .. "\n")
dsco.stop()
vim.wait(5000, function()
  return session.state == "dead"
end, 25)
os.exit(finished and 0 or 1)
