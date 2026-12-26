-- Newline-delimited JSON-RPC 2.0 over a child process's stdio.
local M = {}

local Rpc = {}
Rpc.__index = Rpc

local STDERR_KEEP = 40

-- spec: cmd, env (exact environment), cwd, on_notify(method, params),
-- on_request(method, params, respond), on_exit(code, signal), on_noise(line)
function M.start(spec)
  local self = setmetatable({
    spec = spec,
    next_id = 0,
    pending = {},
    buf = "",
    alive = false,
    stderr = {},
  }, Rpc)

  local function on_stdout(_, data)
    if not data then
      return
    end
    local buf = self.buf .. data
    local lines, start = {}, 1
    while true do
      local nl = buf:find("\n", start, true)
      if not nl then
        break
      end
      lines[#lines + 1] = buf:sub(start, nl - 1)
      start = nl + 1
    end
    self.buf = buf:sub(start)
    if #lines > 0 then
      vim.schedule(function()
        for _, line in ipairs(lines) do
          local ok, err = pcall(self._dispatch, self, line)
          if not ok and self.spec.on_error then
            self.spec.on_error(tostring(err))
          end
        end
      end)
    end
  end

  local function on_stderr(_, data)
    if not data then
      return
    end
    for line in data:gmatch("[^\n]+") do
      self.stderr[#self.stderr + 1] = line
      if #self.stderr > STDERR_KEEP then
        table.remove(self.stderr, 1)
      end
    end
  end

  local ok, proc = pcall(vim.system, spec.cmd, {
    stdin = true,
    stdout = on_stdout,
    stderr = on_stderr,
    env = spec.env,
    clear_env = spec.env ~= nil,
    cwd = spec.cwd,
  }, function(result)
    vim.schedule(function()
      self.alive = false
      local pending = self.pending
      self.pending = {}
      for _, cb in pairs(pending) do
        cb({ code = -32000, message = "agent process exited" }, nil)
      end
      if spec.on_exit then
        spec.on_exit(result.code, result.signal)
      end
    end)
  end)
  if not ok then
    return nil, tostring(proc)
  end
  self.proc = proc
  self.alive = true
  return self
end

function Rpc:_write(line)
  if not self.alive then
    return false
  end
  return (pcall(self.proc.write, self.proc, line))
end

function Rpc:_dispatch(line)
  if line == "" then
    return
  end
  local ok, msg = pcall(vim.json.decode, line, { luanil = { object = true, array = true } })
  if not ok or type(msg) ~= "table" then
    if self.spec.on_noise then
      self.spec.on_noise(line)
    end
    return
  end
  if msg.method then
    if msg.id ~= nil then
      local id = msg.id
      self.spec.on_request(msg.method, msg.params or {}, function(result, err)
        if err then
          self:_write(vim.json.encode({ jsonrpc = "2.0", id = id, error = err }) .. "\n")
        else
          self:_write(vim.json.encode({ jsonrpc = "2.0", id = id, result = result }) .. "\n")
        end
      end)
    else
      self.spec.on_notify(msg.method, msg.params or {})
    end
  elseif msg.id ~= nil then
    local cb = self.pending[msg.id]
    self.pending[msg.id] = nil
    if cb then
      cb(msg.error, msg.result)
    end
  end
end

function Rpc:request(method, params, cb)
  return self:request_raw(method, vim.json.encode(params), cb)
end

-- `params_json` is already-serialized JSON. Used where key order matters.
function Rpc:request_raw(method, params_json, cb)
  self.next_id = self.next_id + 1
  local id = self.next_id
  self.pending[id] = cb
  local line = ('{"jsonrpc":"2.0","id":%d,"method":%s,"params":%s}\n'):format(id, vim.json.encode(method), params_json)
  if not self:_write(line) then
    self.pending[id] = nil
    vim.schedule(function()
      cb({ code = -32000, message = "agent process is not running" }, nil)
    end)
  end
  return id
end

function Rpc:notify(method, params)
  self:_write(vim.json.encode({ jsonrpc = "2.0", method = method, params = params }) .. "\n")
end

-- Close stdin so the agent exits on EOF; signal it if it lingers.
function Rpc:stop()
  if not self.alive then
    return
  end
  pcall(self.proc.write, self.proc, nil)
  local proc = self.proc
  vim.defer_fn(function()
    if self.alive then
      pcall(proc.kill, proc, 15)
    end
  end, 2000)
end

function Rpc:stderr_tail(n)
  local out = {}
  for i = math.max(1, #self.stderr - (n or 8) + 1), #self.stderr do
    out[#out + 1] = self.stderr[i]
  end
  return out
end

return M
