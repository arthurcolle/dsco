-- Turn a dsco governance denial into something the operator can act on.
--
-- A denied tool call comes back as a failed tool result whose text is a JSON
-- object: {"error":"governance_block","tool":..,"stage":..,"reason":..,
-- "recovery_options":[..]}. This module parses it and names the cause.
local M = {}

local function decode(text)
  local ok, obj = pcall(vim.json.decode, text, { luanil = { object = true, array = true } })
  if ok and type(obj) == "table" then
    return obj
  end
end

-- Pull the block out of surrounding text, tolerating a truncated tail.
local function extract(text)
  local start = text:find('{"error":"governance_block"', 1, true)
  if not start then
    return nil
  end
  local body = text:sub(start)
  local obj = decode(body)
  if obj then
    return obj
  end
  local reason = body:match('"reason":"(.-)"[,}]')
  return {
    error = "governance_block",
    tool = body:match('"tool":"(.-)"'),
    stage = body:match('"stage":"(.-)"'),
    reason = reason and reason:gsub('\\"', '"') or nil,
  }
end

local function classify(stage, reason)
  reason = reason or ""
  if reason:find("lethal-trifecta", 1, true) then
    return "trifecta"
  end
  local var = reason:match("explicitly disabled %((DSCO_ALLOW_%u+)=0%)")
  if var then
    return "posture", var
  end
  if reason:find("control capability denied", 1, true) then
    return "control"
  end
  if reason:find("cannot grant exfil", 1, true) or reason:find("cannot override", 1, true) then
    return "scope"
  end
  if stage == "approval" then
    if reason:find("denied_by_user", 1, true) then
      return "rejected"
    end
    return "approval"
  end
  if stage == "killswitch" or stage == "circuit_breaker" then
    return "immune"
  end
  if reason:find("self_preservation", 1, true) or reason:find("self-preservation", 1, true) then
    return "self_preservation"
  end
  return "other"
end

local posture_hint = {
  DSCO_ALLOW_NET = "This session is offline by posture. Run the lookup with :Dsco research, then hand the "
    .. "result back by selecting it and prompting.",
  DSCO_ALLOW_SECRETS = "The input matched a credential marker and this posture has no secrets access. "
    .. "Rephrase without the marker, or do it from a build-posture session.",
  DSCO_ALLOW_WRITE = "This posture is read-only. Make the change from a build-posture session.",
  DSCO_ALLOW_RUN = "Subprocess execution is disabled by this posture.",
}

local function hint(kind, var, posture_name)
  if kind == "trifecta" then
    local tail = posture_name == "build" and ""
      or " A build-posture session (:Dsco posture build) is offline and cannot reach this state."
    return "The agent process read secret material and ingested untrusted content, so network egress "
      .. "is blocked until that process ends. Local work is unaffected and the next turn starts clean."
      .. tail
  elseif kind == "posture" then
    return posture_hint[var] or ("Disabled by posture (" .. tostring(var) .. "=0).")
  elseif kind == "control" then
    return "Control-plane tool. It needs DSCO_ALLOW_CONTROL=1, which no posture here sets."
  elseif kind == "scope" then
    return "A sub-instance asked for more authority than this session holds."
  elseif kind == "rejected" then
    return "You rejected this call."
  elseif kind == "approval" then
    return "The call needed an approval that never arrived."
  elseif kind == "immune" then
    return "A killswitch or circuit breaker is active. Inspect it with `dsco runtime gov`."
  elseif kind == "self_preservation" then
    return "The command would have disturbed a running dsco runtime."
  end
  return ""
end

-- Returns nil when `text` is not a governance denial.
function M.parse(text, posture_name)
  if type(text) ~= "string" or not text:find("governance_block", 1, true) then
    return nil
  end
  local obj = extract(text)
  if not obj or obj.error ~= "governance_block" then
    return nil
  end
  local kind, var = classify(obj.stage, obj.reason)
  local recovery = nil
  if type(obj.recovery_options) == "table" and obj.recovery_options[1] then
    local first = obj.recovery_options[1]
    recovery = {
      kind = first.kind,
      label = first.label,
      needs_approval = first.requires_user_approval == true,
      permissions = first.required_permissions,
    }
  end
  return {
    tool = obj.tool,
    stage = obj.stage,
    reason = obj.reason or "",
    kind = kind,
    var = var,
    hint = hint(kind, var, posture_name),
    recovery = recovery,
  }
end

return M
