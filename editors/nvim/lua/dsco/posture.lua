-- Postures: named sets of dsco capability grants for an agent session.
--
-- dsco blocks egress (net or exec) once a session has both ingested untrusted
-- content and touched secret-shaped input. Both latches are sticky for the
-- life of the process. A posture removes one of the three legs up front, so
-- the guard stays armed and the session can never reach the blocked state:
--
--   build     no network, so no untrusted content can enter
--   research  no secrets access, so the private-data leg cannot latch; the
--             session is also read-only
--
-- The guard itself is only switched off by `unguarded`, which the operator
-- has to confirm by hand.
local config = require("dsco.config")

local M = {}

-- Every grant a posture owns. A named posture states all of them, so a stray
-- export in the shell that launched nvim cannot widen a session.
M.vars = {
  "DSCO_ALLOW_READ",
  "DSCO_ALLOW_WRITE",
  "DSCO_ALLOW_NET",
  "DSCO_ALLOW_RUN",
  "DSCO_ALLOW_SECRETS",
  "DSCO_ALLOW_CONTROL",
  "DSCO_ALLOW_EXFIL",
}

M.builtin = {
  build = {
    env = { DSCO_ALLOW_NET = "0" },
    summary = "offline: edit, grep, build and test freely; network tools denied",
    brief = "Network access is disabled in this session. Web, fetch and MCP tools and shell commands "
      .. "that reach the network are denied. Do not retry them. If you need outside information, say "
      .. "exactly what to look up and continue with the work that does not depend on it.",
  },
  research = {
    env = { DSCO_ALLOW_SECRETS = "0", DSCO_ALLOW_WRITE = "0" },
    summary = "online and read-only: web access allowed; no writes, no secret-shaped input",
    brief = "This is a read-only research session. File writes are denied, and so is any tool input "
      .. "that names credential material. Answer with findings, sources and file:line references. "
      .. "Do not attempt to edit the tree.",
  },
  guarded = {
    env = {},
    summary = "dsco defaults: full access; network egress is blocked only after a secret read plus untrusted content",
    brief = "",
  },
  unguarded = {
    env = { DSCO_ALLOW_EXFIL = "1" },
    confirm = true,
    summary = "exfiltration guard acknowledged off (DSCO_ALLOW_EXFIL=1)",
    brief = "",
  },
  -- Leave the launching environment untouched.
  inherit = { inherit = true, env = {}, summary = "whatever the environment nvim started with says", brief = "" },
}

function M.get(name)
  local custom = config.options.postures or {}
  return custom[name] or M.builtin[name]
end

function M.names()
  local seen, out = {}, {}
  for _, src in ipairs({ M.builtin, config.options.postures or {} }) do
    for name in pairs(src) do
      if not seen[name] then
        seen[name] = true
        out[#out + 1] = name
      end
    end
  end
  table.sort(out)
  return out
end

-- Apply a posture to an environment table in place.
function M.apply(env, name)
  local p = M.get(name)
  if not p then
    return nil, "unknown posture: " .. tostring(name)
  end
  if not p.inherit then
    for _, var in ipairs(M.vars) do
      env[var] = nil
    end
  end
  for var, value in pairs(p.env or {}) do
    env[var] = tostring(value)
  end
  return env
end

local function off(env, var)
  local v = env[var]
  if not v then
    return false
  end
  v = v:lower()
  return v == "0" or v == "false" or v == "off" or v == "deny"
end

-- Which trifecta legs a session with this environment can still reach.
-- `latchable` is true only when all three are open and the guard is on, which
-- is the one configuration where a turn can end up with exec blocked.
function M.legs(env)
  local untrusted = not off(env, "DSCO_ALLOW_NET")
  local private = not off(env, "DSCO_ALLOW_SECRETS")
  local egress = not off(env, "DSCO_ALLOW_NET") or not off(env, "DSCO_ALLOW_RUN")
  local exfil = env.DSCO_ALLOW_EXFIL
  local guard = not (exfil and exfil ~= "" and not off(env, "DSCO_ALLOW_EXFIL"))
  return {
    untrusted = untrusted,
    private = private,
    egress = egress,
    guard = guard,
    latchable = guard and untrusted and private and egress,
  }
end

function M.describe(name)
  local p = M.get(name)
  if not p then
    return "unknown posture"
  end
  local env = {}
  if p.inherit then
    env = vim.fn.environ()
  end
  M.apply(env, name)
  local legs = M.legs(env)
  local state
  if not legs.guard then
    state = "flow guard off"
  elseif legs.latchable then
    state = "flow guard armed"
  else
    state = "flow guard has nothing to block"
  end
  return ("%s: %s (%s)"):format(name, p.summary or "", state)
end

return M
