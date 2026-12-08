-- Headless test of dsco.nvim against the real `dsco acp serve` adapter with a
-- scripted child (tests/fake_child.py). No model or network is involved.
--
--   DSCO_TEST_BIN=/path/to/dsco nvim --headless -u NONE -i NONE -l editors/nvim/tests/run.lua
local here = vim.fn.fnamemodify(debug.getinfo(1, "S").source:sub(2), ":p:h")
local plugin_root = vim.fn.fnamemodify(here, ":h")
vim.opt.rtp:prepend(plugin_root)
vim.o.swapfile = false

local results, failed = {}, 0
local verbose = os.getenv("DSCO_TEST_VERBOSE") ~= nil
local function check(name, cond, detail)
  results[#results + 1] = name
  if verbose then
    io.stderr:write(("%s %s\n"):format(cond and "ok  " or "FAIL", name))
  end
  if not cond then
    failed = failed + 1
    io.stderr:write(("FAIL %s: %s\n"):format(name, type(detail) == "string" and detail or vim.inspect(detail)))
  end
end

local function wait(ms, cond)
  return vim.wait(ms, cond, 20)
end

local function sh(cmd, cwd)
  local r = vim.system(cmd, { cwd = cwd, text = true, timeout = 30000 }):wait()
  assert(r.code == 0, table.concat(cmd, " ") .. ": " .. (r.stderr or ""))
  return vim.trim(r.stdout or "")
end

local function read(path)
  local f = io.open(path, "rb")
  if not f then
    return nil
  end
  local data = f:read("*a")
  f:close()
  return data
end

local function write(path, data)
  local f = assert(io.open(path, "wb"))
  f:write(data)
  f:close()
end

local function jsonl(path)
  local out = {}
  for line in (read(path) or ""):gmatch("[^\n]+") do
    out[#out + 1] = vim.json.decode(line)
  end
  return out
end

local bin = assert(os.getenv("DSCO_TEST_BIN"), "DSCO_TEST_BIN is required")
local tmp = vim.fn.tempname()
vim.fn.mkdir(tmp, "p")
local repo = tmp .. "/repo"
vim.fn.mkdir(repo, "p")
repo = vim.uv.fs_realpath(repo)
local prompt_log, env_log = tmp .. "/prompts.jsonl", tmp .. "/env.jsonl"

-- A repository that is already dirty before any agent runs.
sh({ "git", "init", "-q" }, repo)
sh({ "git", "config", "user.email", "test@example.invalid" }, repo)
sh({ "git", "config", "user.name", "test" }, repo)
write(repo .. "/a.txt", "one\ntwo\n")
write(repo .. "/b.txt", "committed b\n")
write(repo .. "/c.txt", "committed c\n")
sh({ "git", "add", "." }, repo)
sh({ "git", "commit", "-q", "-m", "init" }, repo)
write(repo .. "/b.txt", "committed b\noperator's uncommitted work\n")
vim.fn.chdir(repo)

-- Grants exported by the launching shell must not leak into a posture.
vim.env.DSCO_ALLOW_EXFIL = "1"
vim.env.DSCO_ALLOW_CONTROL = "1"

local dsco = require("dsco")
check("defaults: dsco's own grants are the starting posture", require("dsco.config").defaults.posture == "guarded")
-- Most of this suite exercises the offline build posture explicitly.
dsco.setup({
  bin = bin,
  posture = "build",
  keys = false,
  notify = false,
  env = {
    DSCO_ACP_DSCO_BIN = here .. "/fake_child.py",
    FAKE_PROMPT_LOG = prompt_log,
    FAKE_ENV_LOG = env_log,
    DSCO_SECURE_STORE_NO_PROMPT = "1",
  },
})
local sessions = require("dsco.session")
local review = require("dsco.review")
local gate = require("dsco.gate")
local posture = require("dsco.posture")
local context = require("dsco.context")
local transcript = require("dsco.transcript")

local function text_of(session)
  return table.concat(vim.api.nvim_buf_get_lines(session.bufnr, 0, -1, false), "\n")
end

local function run_turn(session, n, timeout)
  local ok = wait(timeout or 30000, function()
    return session.last_turn and session.last_turn.n == n and session.turn == nil
  end)
  check(("turn %d finished"):format(n), ok, { state = session.state, text = session.bufnr and text_of(session) })
  return session.last_turn
end

-- ── units ──────────────────────────────────────────────────────────────────

do
  local d = gate.parse(
    [[{"error":"governance_block","tool":"bash","stage":"capability","reason":"lethal-trifecta block: 'bash' would egress with untrusted-content ingestion + private-data access; set DSCO_ALLOW_EXFIL=1 to override","gsu_remaining":0.00,"recovery_options":[{"kind":"spawn_subinstance","requires_user_approval":true,"required_permissions":["run","exfil"]}]}]],
    "guarded"
  )
  check("gate: trifecta", d and d.kind == "trifecta" and d.recovery.needs_approval and d.hint:find("posture build"), d)
  d = gate.parse([[{"error":"governance_block","tool":"bash","stage":"capability","reason":"capability 'net' explicitly disabled (DSCO_ALLOW_NET=0) for tool 'bash'"}]], "build")
  check("gate: posture lockdown", d and d.kind == "posture" and d.var == "DSCO_ALLOW_NET" and d.hint:find("research"), d)
  d = gate.parse([[{"error":"governance_block","tool":"killswitch","stage":"capability","reason":"control capability denied: 'killswitch' would modify the gate/governance (grant DSCO_ALLOW_CONTROL=1 to authorize)"}]])
  check("gate: control", d and d.kind == "control", d)
  d = gate.parse('prefix {"error":"governance_block","tool":"bash","stage":"capability","reason":"lethal-trifecta block: cut off mid')
  check("gate: truncated payload", d == nil or d.kind ~= nil, d)
  check("gate: ordinary failure is not a denial", gate.parse("make: *** [all] Error 2") == nil)

  local env = { DSCO_ALLOW_EXFIL = "1", DSCO_ALLOW_CONTROL = "1", PATH = "/bin" }
  posture.apply(env, "build")
  check("posture: build is offline and strips stray grants", env.DSCO_ALLOW_NET == "0" and env.DSCO_ALLOW_EXFIL == nil and env.DSCO_ALLOW_CONTROL == nil and env.PATH == "/bin", env)
  check("posture: build cannot latch", posture.legs(env).latchable == false and posture.legs(env).guard == true)
  env = {}
  posture.apply(env, "research")
  check("posture: research has no secrets or writes", env.DSCO_ALLOW_SECRETS == "0" and env.DSCO_ALLOW_WRITE == "0" and env.DSCO_ALLOW_NET == nil, env)
  check("posture: research cannot latch", posture.legs(env).latchable == false)
  env = {}
  posture.apply(env, "guarded")
  check("posture: guarded can latch", posture.legs(env).latchable == true)
  env = {}
  posture.apply(env, "unguarded")
  check("posture: unguarded turns the guard off", posture.legs(env).guard == false and posture.get("unguarded").confirm == true)
  env = { DSCO_ALLOW_EXFIL = "1" }
  posture.apply(env, "inherit")
  check("posture: inherit leaves the environment alone", env.DSCO_ALLOW_EXFIL == "1")
  check("posture: unknown is an error", posture.apply({}, "nope") == nil)
end

do
  local scratch = { name = "unit", tools = {}, cancel = function() end }
  transcript.stream(scratch, "hel", "message")
  transcript.stream(scratch, "lo\nwor", "message")
  transcript.stream(scratch, "ld", "message")
  transcript.lines(scratch, "meta line")
  transcript.stream(scratch, "tail", "message")
  local lines = vim.api.nvim_buf_get_lines(scratch.bufnr, 0, -1, false)
  check("transcript: chunks split mid-line are rejoined", vim.deep_equal(lines, { "hello", "world", "meta line", "tail" }), lines)
end

-- ── turn 1: an edit, in a dirty tree ───────────────────────────────────────

vim.cmd.edit(repo .. "/a.txt")
local index_before = read(repo .. "/.git/index")
local refs_before = sh({ "git", "for-each-ref" }, repo) .. sh({ "git", "stash", "list" }, repo)

dsco.command({ args = "please do it SCENARIO:edit", range = 0 })
local main = sessions.get("main")
local turn = run_turn(main, 1)
local body = text_of(main)

check("session reports the build posture", main.posture == "build" and main:uses_postures())
check("transcript: turn header", body:find("## ▶ turn 1 [build]", 1, true), body)
check("transcript: agent text streamed", body:find("EDIT_DONE", 1, true) and body:find("working on it", 1, true), body)
check("transcript: completed tool lines", body:find("✓ bash  printf step", 1, true) and body:find("✓ edit_file  a.txt", 1, true), body)
check("transcript: routing note is condensed and kept out of the reply", body:find("  model " .. main.model, 1, true) and not body:find("[DSCO router]", 1, true) and not table.concat(turn.reply):find("DSCO router", 1, true) and main.routing:find("policy=", 1, true), body)
check("turn: stop reason and counters", turn.stop == "end_turn" and turn.tools == 2 and turn.denials == 0, turn)
check("usage recorded", main.usage and main.usage.used == 123, main.usage)

local prompts = jsonl(prompt_log)
local p1 = prompts[1] and prompts[1].prompt or ""
local _, marker_count = p1:gsub("SCENARIO:edit", "")
check("prompt reaches the child exactly once", #prompts == 1 and marker_count == 1, { n = #prompts, count = marker_count })
check("prompt carries editor context", p1:find("<editor-context>", 1, true) and p1:find("file: a.txt", 1, true), p1)
check("prompt carries the editor and posture brief", p1:find("operator's Neovim", 1, true) and p1:find("Network access is disabled", 1, true), p1)

local envs = jsonl(env_log)
local e1 = envs[1] or {}
check("child environment: offline, stray grants stripped", e1.DSCO_ALLOW_NET == "0" and e1.DSCO_ALLOW_EXFIL == nil and e1.DSCO_ALLOW_CONTROL == nil, e1)
local route = vim.system({ bin, "--route-explain" }, { text = true, timeout = 10000 }):wait()
local configured = (route.stdout or ""):match("default_model:%s*(%S+)")
check("model: session follows dsco's configured default", configured ~= nil and e1.DSCO_ACP_MODEL == configured and main.model == configured, { configured = configured, env = e1.DSCO_ACP_MODEL, routed = main.model })

local changed = {}
for _, f in ipairs(turn.changes.files) do
  changed[f.path] = f
end
check("review: only the turn's edit is reported", changed["a.txt"] ~= nil and changed["b.txt"] == nil and #turn.changes.files == 1, turn.changes)
check("review: hunk points at the added line", changed["a.txt"] and changed["a.txt"].hunks[1].lnum == 3 and changed["a.txt"].hunks[1].text == "agent line", changed["a.txt"])
check("review: created file listed", vim.deep_equal(turn.changes.created, { "new.txt" }), turn.changes.created)
check("review: real index, refs and stash untouched", read(repo .. "/.git/index") == index_before and refs_before == sh({ "git", "for-each-ref" }, repo) .. sh({ "git", "stash", "list" }, repo))
check("transcript: change summary", body:find("changed 2 files", 1, true), body)

dsco.review()
local qf = vim.fn.getqflist({ items = 0, title = 0 })
check("review: quickfix lists the hunk and the new file", #qf.items == 2 and qf.items[1].lnum == 3 and qf.title:find("turn 1", 1, true), qf)
vim.cmd("cclose")

local a_buf = vim.fn.bufnr(repo .. "/a.txt")
check("buffer reloaded with the agent's edit", vim.deep_equal(vim.api.nvim_buf_get_lines(a_buf, 0, -1, false), { "one", "two", "agent line" }), vim.api.nvim_buf_get_lines(a_buf, 0, -1, false))

vim.cmd.buffer(a_buf)
local ok_diff = review.diff_view(turn)
local diff_wins = vim.tbl_filter(function(w)
  return vim.wo[w].diff
end, vim.api.nvim_tabpage_list_wins(0))
check("diff: turn-start copy opened beside the file", ok_diff and #diff_wins == 2, #diff_wins)
vim.cmd("diffoff!")
vim.cmd("only")

-- ── turn 2: denials, and the recap ─────────────────────────────────────────

dsco.command({ args = "now SCENARIO:denied", range = 0 })
turn = run_turn(main, 2)
body = text_of(main)
local kinds = {}
for _, d in ipairs(main.denials) do
  kinds[#kinds + 1] = d.kind
end
check("denials: both classified", vim.deep_equal(kinds, { "trifecta", "posture" }) and turn.denials == 2, kinds)
check("transcript: denial shown with reason and hint", body:find("denied: trifecta", 1, true) and body:find("denied: posture", 1, true) and body:find("offline by posture", 1, true), body)
dsco.denials()
qf = vim.fn.getqflist({ items = 0 })
check("denials: quickfix points into the transcript", #qf.items == 2 and qf.items[1].bufnr == main.bufnr and vim.api.nvim_buf_get_lines(main.bufnr, qf.items[1].lnum - 1, qf.items[1].lnum, false)[1]:find("⛔", 1, true), qf)
vim.cmd("cclose")
prompts = jsonl(prompt_log)
local p2 = prompts[2] and prompts[2].prompt or ""
check("recap: earlier turn carried for the stateless agent", p2:find("turn 1 operator: please do it SCENARIO:edit", 1, true) and p2:find("EDIT_DONE", 1, true), p2)

vim.api.nvim_set_current_win(transcript.open(main, true))
local tool_row
for _, t in pairs(main.tools) do
  if t.id == "d1" then
    tool_row = vim.api.nvim_buf_get_extmark_by_id(main.bufnr, transcript.ns, t.mark, {})[1]
  end
end
vim.api.nvim_win_set_cursor(0, { tool_row + 1, 0 })
check("transcript: tool detail opens for the line under the cursor", transcript.tool_detail(main) == true)
vim.cmd("only")
vim.cmd.buffer(a_buf)

-- ── turns 3-4: approvals ───────────────────────────────────────────────────

-- Approvals are put in the transcript and answered by command: no menu, and
-- nothing that blocks the editor.
local select_calls = 0
local real_select = vim.ui.select
vim.ui.select = function()
  select_calls = select_calls + 1
end

dsco.command({ args = "SCENARIO:perm", range = 0 })
check("approval: request is pending, shown inline", wait(20000, function()
  return #main.perms == 1
end) and text_of(main):find("approval needed: bash  rm -rf scratch", 1, true) and text_of(main):find("destructive shell command", 1, true), text_of(main))
check("approval: no blocking menu by default", select_calls == 0, select_calls)
check("status shows the pending approval", dsco.statusline():find("approval pending", 1, true), dsco.statusline())
dsco.command({ args = "approve", range = 0 })
run_turn(main, 3)
check("approval: allowed by command", main:find_tool("p1").status == "completed" and main:find_tool("p1").output == "PERM_ALLOWED", main:find_tool("p1"))

dsco.command({ args = "SCENARIO:perm", range = 0 })
check("approval: second request pending", wait(20000, function()
  return #main.perms == 1
end), main.perms)
vim.api.nvim_set_current_win(transcript.open(main, true))
vim.api.nvim_feedkeys(vim.keycode("gr"), "mx", false)
turn = run_turn(main, 4)
local rejected = main:find_tool("p1")
check("approval: rejected with gr in the transcript", rejected.turn == 4 and rejected.status == "failed" and rejected.denial and rejected.denial.kind == "rejected" and #main.perms == 0, rejected)
vim.cmd("only")
vim.cmd.buffer(a_buf)
vim.ui.select = real_select

-- ── turns 5-6: queueing ────────────────────────────────────────────────────

dsco.command({ args = "first SCENARIO:echo", range = 0 })
dsco.command({ args = "second SCENARIO:echo", range = 0 })
check("queue: second prompt waits", #main.queue == 1 or main.turns == 6, { queue = #main.queue, turns = main.turns })
run_turn(main, 6)
check("queue: prompts ran in order", main.history[5].prompt:find("first", 1, true) and main.history[6].prompt:find("second", 1, true), main.history)

-- ── turn 7: cancel ─────────────────────────────────────────────────────────

dsco.command({ args = "SCENARIO:slow", range = 0 })
check("cancel: turn is streaming", wait(20000, function()
  return text_of(main):find("SLOW_START", 1, true) ~= nil
end))
local t0 = vim.uv.hrtime()
dsco.cancel()
turn = run_turn(main, 7, 15000)
check("cancel: turn ends as cancelled, promptly", turn and turn.stop == "cancelled" and (vim.uv.hrtime() - t0) / 1e9 < 12, turn and turn.stop)
check("cancel: session is usable again", main.state == "idle", main.state)

-- ── turn 8: undo, with one file edited after the turn ──────────────────────

local a_before = read(repo .. "/a.txt")
dsco.command({ args = "SCENARIO:edit2", range = 0 })
turn = run_turn(main, 8)
check("undo: turn changed two tracked files", #turn.changes.files == 2 and turn.end_tree ~= nil, turn.changes)
write(repo .. "/c.txt", read(repo .. "/c.txt") .. "operator edit after the turn\n")
local real_confirm = vim.fn.confirm
vim.fn.confirm = function()
  return 1
end
dsco.undo()
vim.fn.confirm = real_confirm
check("undo: finished", wait(20000, function()
  return #turn.changes.files == 0
end))
check("undo: untouched file restored to its pre-turn state", read(repo .. "/a.txt") == a_before, read(repo .. "/a.txt"))
check("undo: file edited since the turn is left alone", read(repo .. "/c.txt"):find("operator edit after the turn", 1, true) and read(repo .. "/c.txt"):find("agent touched c", 1, true), read(repo .. "/c.txt"))
check("undo: operator's earlier uncommitted work survives", read(repo .. "/b.txt") == "committed b\noperator's uncommitted work\n")
check("undo: files the agent created are kept", read(repo .. "/new.txt") ~= nil)

-- ── posture switching and the research session ─────────────────────────────

local real_input = vim.fn.input
vim.fn.input = function()
  return "nope"
end
dsco.set_posture("unguarded")
check("posture: unguarded needs typed confirmation", main.posture == "build", main.posture)
vim.fn.input = real_input

dsco.set_posture("guarded")
check("posture: switch stops the agent process", main.posture == "guarded" and main.state == "dead", main.state)
dsco.command({ args = "SCENARIO:echo", range = 0 })
run_turn(main, 9)
envs = jsonl(env_log)
local last = envs[#envs]
check("posture: guarded child has dsco defaults", last.DSCO_ALLOW_NET == nil and last.DSCO_ALLOW_EXFIL == nil and last.DSCO_ALLOW_SECRETS == nil, last)

dsco.research("what does upstream say SCENARIO:echo")
local res = sessions.get("research")
run_turn(res, 1)
envs = jsonl(env_log)
last = envs[#envs]
check("research: separate session, online and read-only", res ~= main and res.posture == "research" and last.DSCO_ALLOW_SECRETS == "0" and last.DSCO_ALLOW_WRITE == "0" and last.DSCO_ALLOW_NET == nil, last)
check("research: has its own transcript", res.bufnr ~= main.bufnr and text_of(res):find("ECHO_DONE", 1, true), text_of(res))
prompts = jsonl(prompt_log)
check("research: brief says read-only", prompts[#prompts].prompt:find("read-only research session", 1, true), prompts[#prompts].prompt)

-- ── a crashing child does not wedge the session ────────────────────────────

dsco.set_posture("build")
vim.api.nvim_set_current_win(vim.fn.win_findbuf(a_buf)[1])
dsco.command({ args = "SCENARIO:crash", range = 0 })
run_turn(main, 10)
dsco.command({ args = "after the crash SCENARIO:echo", range = 0 })
turn = run_turn(main, 11)
check("crash: next turn still works", turn and turn.stop == "end_turn" and text_of(main):find("ABOUT_TO_CRASH", 1, true), turn and turn.stop)

-- ── a denial ends a headless turn: continue past posture denials only ──────

local function settle(session, timeout)
  return wait(timeout or 30000, function()
    return session.turn == nil and #session.queue == 0 and session.state == "idle"
  end)
end

dsco.command({ args = "fetch the docs then build SCENARIO:netdeny", range = 0 })
check("continue: chain settles", settle(main), main.state)
body = text_of(main)
check("continue: posture denial re-prompts once and the task carries on", main.turns == 13 and main.history[12].reply == "(no reply)" and main.history[13].reply:find("CONTINUED_OK", 1, true), { turns = main.turns, h = main.history[13] })
check("continue: transcript says what happened", body:find("continuing without that call (1 of 2)", 1, true), body)
prompts = jsonl(prompt_log)
local cont = prompts[#prompts].prompt
check("continue: follow-up names the denied call and forbids retrying it", cont:find("the call `bash curl https://example.invalid/docs` is not permitted", 1, true) and cont:find("Do not make that call again", 1, true) and cont:find("turn 12 operator: fetch the docs then build", 1, true), cont)

dsco.command({ args = "SCENARIO:netloop", range = 0 })
check("continue: capped chain settles", settle(main), main.state)
check("continue: stops after continue_after_denial attempts", main.turns == 16 and text_of(main):find("not continuing again", 1, true), main.turns)

dsco.command({ args = "SCENARIO:trifecta_stop", range = 0 })
check("continue: trifecta chain settles", settle(main), main.state)
check("continue: a trifecta denial is never continued", main.turns == 17 and main.last_turn.stopped_on.kind == "trifecta" and text_of(main):find("dsco ends a headless run when a tool call is refused", 1, true), main.turns)

-- ── misc surface ───────────────────────────────────────────────────────────

-- A line that only starts with a subcommand word is a prompt.
local queued_before = main.turns
vim.fn.setqflist({}, "r")
dsco.command({ args = "review the gate code SCENARIO:echo", range = 0 })
dsco.command({ args = "fix the parser SCENARIO:echo", range = 0 })
check("command: prose starting with a subcommand word is prompted", settle(main) and main.turns == queued_before + 2 and main.history[#main.history].prompt == "fix the parser SCENARIO:echo" and main.history[#main.history - 1].prompt == "review the gate code SCENARIO:echo", main.history[#main.history])
vim.api.nvim_set_current_win(transcript.open(res, true))
dsco.command({ args = "follow-up from the research pane SCENARIO:echo", range = 0 })
check("command: a prompt typed in a transcript goes to that session", settle(res) and res.turns == 2 and main.turns == queued_before + 2, { res = res.turns, main = main.turns })
vim.cmd("only")
vim.cmd.buffer(a_buf)

vim.fn.setqflist({ { filename = repo .. "/a.txt", lnum = 2, col = 1, text = "error: expected ';'" } }, "r")
dsco.command({ args = "fix", range = 0 })
settle(main)
prompts = jsonl(prompt_log)
local main_prompts = vim.tbl_filter(function(p)
  return p.prompt:find("Fix the problems listed", 1, true) ~= nil
end, prompts)
check("fix: quickfix entries are sent as context", #main_prompts >= 1 and main_prompts[#main_prompts].prompt:find("a.txt:2:1 error: expected ';'", 1, true), main_prompts[#main_prompts])

-- ── the prompt composer ────────────────────────────────────────────────────

local compose = require("dsco.compose")
local turns_before = main.turns
vim.cmd.buffer(a_buf)
vim.api.nvim_win_set_cursor(0, { 2, 0 })
dsco.command({ args = "ask", range = 0 })
local cbuf = vim.api.nvim_get_current_buf()
check("compose: opens a scratch prompt buffer", cbuf == compose.buf(main) and vim.api.nvim_buf_get_name(cbuf):find("dsco://prompt/main", 1, true) and #vim.api.nvim_tabpage_list_wins(0) >= 2, vim.api.nvim_buf_get_name(cbuf))
vim.api.nvim_buf_set_lines(cbuf, 0, -1, false, { "first line SCENARIO:echo", "second line" })
check("compose: a draft never counts as unsaved work", vim.bo[cbuf].buftype == "nofile", vim.bo[cbuf].buftype)
vim.cmd("stopinsert")
vim.api.nvim_feedkeys(vim.keycode("<CR>"), "mx", false)
check("compose: <CR> sends", settle(main) and main.turns == turns_before + 1 and main.history[#main.history].prompt == "first line SCENARIO:echo\nsecond line", main.history[#main.history])
prompts = jsonl(prompt_log)
check("compose: context is the editor state when asked, not the composer", prompts[#prompts].prompt:find("file: a.txt:2", 1, true) and not prompts[#prompts].prompt:find("dsco://prompt", 1, true), prompts[#prompts].prompt)
check("compose: window closes and the buffer is cleared", #vim.fn.win_findbuf(cbuf) == 0 and vim.deep_equal(vim.api.nvim_buf_get_lines(cbuf, 0, -1, false), { "" }))

vim.cmd.buffer(a_buf)
dsco.command({ args = "ask", range = 2, line1 = 1, line2 = 2 })
vim.api.nvim_buf_set_lines(cbuf, 0, -1, false, { "about the selection SCENARIO:echo" })
vim.cmd("stopinsert")
vim.api.nvim_feedkeys("q", "mx", false)
check("compose: q closes and keeps the draft", #vim.fn.win_findbuf(cbuf) == 0 and vim.api.nvim_buf_get_lines(cbuf, 0, -1, false)[1] == "about the selection SCENARIO:echo" and main.turns == turns_before + 1)
vim.cmd.buffer(a_buf)
dsco.command({ args = "ask", range = 2, line1 = 1, line2 = 2 })
check("compose: reopening shows the draft", vim.api.nvim_get_current_buf() == cbuf and vim.api.nvim_buf_get_lines(cbuf, 0, -1, false)[1] == "about the selection SCENARIO:echo")
vim.cmd("stopinsert")
vim.cmd("silent wall")
check("compose: :wa does not send a draft", main.turns == turns_before + 1 and vim.api.nvim_buf_get_lines(cbuf, 0, -1, false)[1] == "about the selection SCENARIO:echo", main.turns)
vim.api.nvim_feedkeys(vim.keycode(":w<CR>"), "tx", false)
check("compose: :w sends", settle(main) and main.turns == turns_before + 2, main.turns)
prompts = jsonl(prompt_log)
check("compose: a visual range is attached", prompts[#prompts].prompt:find("selection: a.txt:1-2", 1, true), prompts[#prompts].prompt)
vim.cmd("only")
vim.cmd.buffer(a_buf)

-- ── plain words instead of commands ────────────────────────────────────────

local intent = require("dsco.intent")
check("words: stock phrases are recognised locally", intent.match("What changed?", {}) == "review_changes" and intent.match("undo that", {}) == "undo_last_turn" and intent.match(" STOP ", {}) == "cancel_turn" and intent.match("?", {}) == "help")
check("words: yes and no only answer a waiting request", intent.match("yes", {}) == nil and intent.match("no", {}) == nil and intent.match("yes", { pending = true }) == "approve_request" and intent.match("No.", { pending = true }) == "reject_request")
check("words: an ordinary task is not a phrase", intent.match("undo the change to the parser and add a test", {}) == nil)

local function last_prompt(session)
  return session.history[#session.history].prompt
end
local base = main.turns

-- An edit to act on.
dsco.command({ args = "SCENARIO:edit2", range = 0 })
settle(main)
check("words: setup turn changed files", main.turns == base + 1 and #main.last_turn.changes.files >= 1, main.turns)
vim.fn.setqflist({}, "r")
dsco.say("what changed")
qf = vim.fn.getqflist({ items = 0, title = 0 })
check("words: \"what changed\" lists the turn's edits, and prompts nothing", #qf.items >= 1 and qf.title:find("changes", 1, true) and main.turns == base + 1 and text_of(main):find('"what changed" → show what changed', 1, true), qf.title)
vim.cmd("cclose")

local c_before = read(repo .. "/c.txt")
vim.fn.confirm = function()
  return 1
end
dsco.say("undo")
check("words: \"undo\" restores the files", wait(20000, function()
  return #main.last_turn.changes.files == 0
end) and read(repo .. "/c.txt") ~= c_before and main.turns == base + 1, read(repo .. "/c.txt"))
vim.fn.confirm = real_confirm

dsco.say("yes")
settle(main)
check("words: \"yes\" with nothing waiting is a reply to the agent", main.turns == base + 2 and last_prompt(main) == "yes", last_prompt(main))
dsco.say("! what changed SCENARIO:echo")
settle(main)
check("words: a leading ! sends the line to the agent as written", main.turns == base + 3 and last_prompt(main) == "what changed SCENARIO:echo", last_prompt(main))

local function count(haystack, needle)
  local _, n = haystack:gsub(needle, "")
  return n
end

-- "stop" right after sending, before the prompt has left the editor.
local sent_before = #jsonl(prompt_log)
dsco.say("SCENARIO:slow")
dsco.say("stop")
check("words: \"stop\" straight after sending cancels before anything is sent", settle(main, 10000) and main.last_turn.stop == "cancelled" and #jsonl(prompt_log) == sent_before, { stop = main.last_turn.stop, sent = #jsonl(prompt_log) - sent_before })
base = base + 1

local slow_seen = count(text_of(main), "SLOW_START")
dsco.say("SCENARIO:slow")
check("words: slow turn is running", wait(20000, function()
  return main.turn ~= nil and count(text_of(main), "SLOW_START") > slow_seen
end))
check("words: hint while working", dsco.compose_bar("main"):find('type "stop"', 1, true), dsco.compose_bar("main"))
dsco.say("stop")
settle(main, 20000)
check("words: \"stop\" cancels the running turn", main.last_turn.stop == "cancelled" and main.turns == base + 4, main.last_turn.stop)

dsco.say("SCENARIO:perm")
check("words: request waiting", wait(20000, function()
  return #main.perms == 1
end))
check("words: hint while a request waits", dsco.compose_bar("main"):find('type "approve" or "reject"', 1, true), dsco.compose_bar("main"))
dsco.say("approve")
settle(main)
check("words: \"approve\" answers the request", main:find_tool("p1").output == "PERM_ALLOWED" and main.turns == base + 5, main:find_tool("p1"))

-- ── jev in the background ──────────────────────────────────────────────────

local jev = require("dsco.jev")
-- A Jev decision is asynchronous, so a turn appears a moment after say().
local function landed(session, turns, timeout)
  return wait(timeout or 30000, function()
    return session.turns >= turns and session.turn == nil and #session.queue == 0 and session.state == "idle"
  end)
end
local jev_log = tmp .. "/jev.jsonl"
local opts = require("dsco.config").options
opts.env.FAKE_JEV_LOG = jev_log
opts.jev.enabled = true
opts.jev.cmd = { here .. "/fake_jev.py" }
opts.jev.timeout_ms = 1200
base = main.turns
local res_base = res.turns

dsco.say("can you look up how kitty animates frames SCENARIO:echo")
check("jev: a web question goes to the research session", landed(res, res_base + 1) and res.turns == res_base + 1 and main.turns == base and text_of(res):find("jev → research (online, read-only) (0.97", 1, true), text_of(res))

dsco.say("fix the off-by-one in the parser SCENARIO:echo")
check("jev: a task goes to the build agent", landed(main, base + 1) and main.turns == base + 1 and text_of(main):find("jev → build agent (0.93", 1, true), main.turns)

dsco.say("maybe check something SCENARIO:echo")
check("jev: a low-confidence pick falls back to the build agent", landed(main, base + 2) and main.turns == base + 2 and res.turns == res_base + 1 and text_of(main):find("jev unsure: research at 0.52", 1, true), text_of(main))

dsco.say("BADLABEL SCENARIO:echo")
check("jev: a label outside the offered set is ignored", landed(main, base + 3) and main.turns == base + 3 and text_of(main):find("jev unavailable (label outside the offered set)", 1, true), text_of(main))

dsco.say("DENYJEV SCENARIO:echo")
check("jev: a refused decision falls back, with the reason shown", landed(main, base + 4) and main.turns == base + 4 and text_of(main):find("jev unavailable (transport_denied)", 1, true), text_of(main))

local t_slow = vim.uv.hrtime()
dsco.say("SLOWJEV SCENARIO:echo")
check("jev: a slow decision times out and the task still runs", landed(main, base + 5) and main.turns == base + 5 and (vim.uv.hrtime() - t_slow) / 1e9 < 8 and text_of(main):find("jev unavailable (timeout)", 1, true), text_of(main))
wait(4000, function()
  return false
end)

dsco.say("halt")
landed(main, base + 6)
check("jev: an action that does not apply right now becomes a task", main.turns == base + 6 and text_of(main):find("does not apply right now", 1, true), main.turns)

local calls_before = #jsonl(jev_log)
dsco.say(string.rep("long task text ", 80) .. " SCENARIO:echo")
landed(main, base + 7)
dsco.say("what changed")
check("jev: long lines and stock phrases are never sent", #jsonl(jev_log) == calls_before and main.turns == base + 7, #jsonl(jev_log))

dsco.say("SCENARIO:perm")
wait(20000, function()
  return #main.perms == 1
end)
dsco.say("sure, go on")
wait(1500, function()
  return false
end)
check("jev: a guess never approves a request", #main.perms == 1 and main.turn ~= nil, #main.perms)
dsco.say("not that")
landed(main, base + 8)
check("jev: a confident reject does answer it", main:find_tool("p1").denial and main:find_tool("p1").denial.kind == "rejected", main:find_tool("p1"))

dsco.say("SCENARIO:perm")
wait(20000, function()
  return #main.perms == 1
end)
dsco.say("halt")
landed(main, base + 9)
check("jev: with a request waiting, a cancel recommendation refuses that call instead", main.last_turn.stop == "end_turn" and main:find_tool("p1").denial and main:find_tool("p1").denial.kind == "rejected", main.last_turn.stop)
base = base + 1

vim.cmd.buffer(a_buf)
vim.api.nvim_buf_set_lines(a_buf, 0, 1, false, { "SECRET_FILE_CONTENT_MARKER" })
dsco.command({ args = "explain this file SCENARIO:echo", range = 2, line1 = 1, line2 = 2 })
landed(main, base + 9)
vim.cmd("silent edit!")
local sent = jsonl(jev_log)
local leak = false
for _, entry in ipairs(sent) do
  local blob = vim.json.encode(entry.arguments)
  if blob:find("SECRET_FILE_CONTENT_MARKER", 1, true) or blob:find("editor-context", 1, true) then
    leak = true
  end
end
local lastj = sent[#sent]
check("jev: only the typed line and three flags leave the editor", not leak and lastj.arguments.state == "operator typed: explain this file SCENARIO:echo\nconsole state: agent running=no; permission request pending=no; last turn changed files=no", lastj.arguments.state)
check("jev: the selection still reaches the agent", jsonl(prompt_log)[#jsonl(prompt_log)].prompt:find("SECRET_FILE_CONTENT_MARKER", 1, true) ~= nil)
check("jev: helper runs under default grants with exec switched off", lastj.tool == "jev_decide" and vim.deep_equal(lastj.grants, { DSCO_ALLOW_RUN = "0" }) and vim.deep_equal(lastj.arguments.options, intent.actions), lastj.grants)

-- An online session answers web questions itself; only an offline one hands
-- them to the separate research session.
dsco.set_posture("guarded")
local res_now, main_now = res.turns, main.turns
dsco.say("please look up the release notes SCENARIO:echo")
check("jev: an online session keeps web questions in the same conversation", landed(main, main_now + 1) and main.turns == main_now + 1 and res.turns == res_now and text_of(main):find("jev → research (online, read-only) (0.97", 1, true), { main = main.turns - main_now, res = res.turns - res_now })
dsco.set_posture("build")
check("jev: status reports it", table.concat(dsco.status(), "\n"):find("jev: on, %d+ decided, %d+ failed"), dsco.status())
opts.jev.enabled = false
jev.stop()

-- ── other plugins' errors must not wedge an approval or drop messages ──────

require("dsco.config").options.approval_ui = "select"
vim.ui.select = function()
  error("UnhandledPromiseRejection from some other plugin")
end
dsco.command({ args = "SCENARIO:perm", range = 0 })
check("hardening: a menu that throws leaves the request pending", wait(20000, function()
  return #main.perms == 1
end), main.perms)
dsco.command({ args = "approve", range = 0 })
check("hardening: the turn still completes", settle(main) and main:find_tool("p1").output == "PERM_ALLOWED" and main.last_turn.stop == "end_turn", main.last_turn and main.last_turn.stop)
vim.ui.select = real_select
require("dsco.config").options.approval_ui = "inline"

check("command completion", vim.deep_equal(dsco.complete("po", "Dsco po"), { "posture" }) and vim.tbl_contains(dsco.complete("b", "Dsco posture b"), "build"))
check("status lines", #dsco.status() >= 2)
check("context: selection block", (context.build({ buf = a_buf, range = { 1, 2 } }) or ""):find("selection: a.txt:1-2", 1, true))

dsco.stop()
check("stop: sessions end", wait(10000, function()
  return main.state == "dead" and res.state == "dead"
end))

vim.fn.delete(tmp, "rf")
io.stdout:write(vim.json.encode({ status = failed == 0 and "PASS" or "FAIL", checks = #results, failed = failed }) .. "\n")
os.exit(failed == 0 and 0 or 1)
