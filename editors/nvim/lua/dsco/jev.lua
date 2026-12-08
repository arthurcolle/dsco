-- Jev in the background: cheap typed decisions from TypeSafe's System One,
-- reached through dsco's own governed client (the `jev_decide` tool).
--
-- The helper is a `dsco mcp serve` process that only this module talks to.
-- No model runs in it; the plugin sends it fixed-shape jev_decide calls and
-- nothing else, and it starts with subprocess execution switched off.
--
-- Every failure here is soft: the caller gets nil and carries on without Jev.
-- A dsco older than the precise flow guard refuses its own Jev client under
-- default grants; that shows up here as "transport_denied".
local config = require("dsco.config")
local posture = require("dsco.posture")
local rpc = require("dsco.rpc")

local M = {
  client = nil,
  ready = false,
  starting = {},
  stats = { calls = 0, decided = 0, failed = 0, last_error = nil, last_ms = nil },
}

local function command()
  local opts = config.options.jev
  if opts.cmd then
    return vim.deepcopy(opts.cmd)
  end
  local bin = config.options.bin or config.options.agents.dsco.cmd[1]
  local exe = vim.fn.exepath(bin)
  if exe == "" then
    return nil, "dsco binary not found on PATH"
  end
  return { exe, "mcp", "serve", "--toolsets", "all", "--tier", "trusted" }
end

local function environment()
  local env = vim.fn.environ()
  for key, value in pairs(config.options.env or {}) do
    if value == false then
      env[key] = nil
    else
      env[key] = tostring(value)
    end
  end
  for _, var in ipairs(posture.vars) do
    env[var] = nil
  end
  env.DSCO_ALLOW_RUN = "0"
  return env
end

local function fail_waiters(reason)
  local waiting = M.starting
  M.starting = {}
  for _, cb in ipairs(waiting) do
    cb(false, reason)
  end
end

local function start(cb)
  if M.client and M.client.alive and M.ready then
    return cb(true)
  end
  M.starting[#M.starting + 1] = cb
  if M.client and M.client.alive then
    return -- handshake in flight
  end
  local cmd, err = command()
  if not cmd then
    return fail_waiters(err)
  end
  M.ready = false
  local client, spawn_err
  client, spawn_err = rpc.start({
    cmd = cmd,
    env = environment(),
    on_notify = function() end,
    on_request = function(_, _, respond)
      respond(nil, { code = -32601, message = "method not found" })
    end,
    on_exit = function()
      if M.client == client then
        M.client = nil
        M.ready = false
        fail_waiters("jev helper exited")
      end
    end,
  })
  if not client then
    return fail_waiters("could not start the jev helper: " .. tostring(spawn_err))
  end
  M.client = client
  client:request("initialize", {
    protocolVersion = "2024-11-05",
    capabilities = vim.empty_dict(),
    clientInfo = { name = "dsco.nvim", version = "0.1.0" },
  }, function(init_err)
    if M.client ~= client then
      return
    end
    if init_err then
      client:stop()
      return fail_waiters("jev helper handshake failed: " .. tostring(init_err.message))
    end
    client:notify("notifications/initialized", vim.empty_dict())
    M.ready = true
    local waiting = M.starting
    M.starting = {}
    for _, waiter in ipairs(waiting) do
      waiter(true)
    end
  end)
end

local function parse(result)
  local text = result and result.content and result.content[1] and result.content[1].text
  if type(text) ~= "string" then
    return nil, "empty reply"
  end
  local ok, obj = pcall(vim.json.decode, text, { luanil = { object = true, array = true } })
  if not ok or type(obj) ~= "table" then
    -- A gate denial of the tool itself comes back as plain text.
    return nil, text:sub(1, 160)
  end
  local receipt = type(obj.receipt) == "table" and obj.receipt or {}
  if obj.ok ~= true or type(obj.choice) ~= "string" or obj.choice == "" then
    return nil, receipt.status or obj.reason or "no decision"
  end
  return { choice = obj.choice, confidence = tonumber(obj.confidence) or 0, receipt = receipt }
end

-- One CHOICE decision. spec: { domain, state, instruction, options }.
-- cb(decision | nil, reason). The callback runs exactly once.
function M.choose(spec, cb)
  local opts = config.options.jev
  local done = false
  local started = vim.uv.hrtime()
  local function finish(decision, reason)
    if done then
      return
    end
    done = true
    M.stats.calls = M.stats.calls + 1
    M.stats.last_ms = (vim.uv.hrtime() - started) / 1e6
    if decision then
      M.stats.decided = M.stats.decided + 1
      decision.ms = M.stats.last_ms
    else
      M.stats.failed = M.stats.failed + 1
      M.stats.last_error = reason
    end
    cb(decision, reason)
  end
  vim.defer_fn(function()
    finish(nil, "timeout")
  end, opts.timeout_ms)
  start(function(ok, why)
    if not ok then
      return finish(nil, why)
    end
    M.client:request("tools/call", {
      name = "jev_decide",
      arguments = {
        kind = "choice",
        domain = spec.domain,
        state = spec.state,
        instruction = spec.instruction,
        options = spec.options,
      },
    }, function(err, result)
      if err then
        return finish(nil, tostring(err.message))
      end
      local decision, reason = parse(result)
      -- The label must be one we offered; anything else is not a decision.
      if decision and not vim.tbl_contains(spec.options, decision.choice) then
        return finish(nil, "label outside the offered set")
      end
      finish(decision, reason)
    end)
  end)
end

function M.stop()
  if M.client then
    M.client:stop()
    M.client = nil
  end
  M.ready = false
end

return M
