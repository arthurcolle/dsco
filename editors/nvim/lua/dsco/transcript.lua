-- The transcript buffer for one agent session: append-only, streamed into.
local config = require("dsco.config")

local M = {}

local ns = vim.api.nvim_create_namespace("dsco")
M.ns = ns

local STATUS_ICON = { pending = "▸", in_progress = "▸", completed = "✓", failed = "✗" }
local STATUS_HL = { pending = "DscoToolPending", in_progress = "DscoToolPending", completed = "DscoToolDone", failed = "DscoToolFailed" }

function M.define_highlights()
  local links = {
    DscoToolPending = "Comment",
    DscoToolDone = "DiagnosticOk",
    DscoToolFailed = "DiagnosticError",
    DscoDenied = "DiagnosticWarn",
    DscoMeta = "Comment",
    DscoTurn = "Title",
  }
  for name, target in pairs(links) do
    vim.api.nvim_set_hl(0, name, { link = target, default = true })
  end
end

function M.buf(session)
  if session.bufnr and vim.api.nvim_buf_is_valid(session.bufnr) then
    return session.bufnr
  end
  local b = vim.api.nvim_create_buf(false, true)
  pcall(vim.api.nvim_buf_set_name, b, "dsco://" .. session.name)
  vim.bo[b].buftype = "nofile"
  vim.bo[b].bufhidden = "hide"
  vim.bo[b].swapfile = false
  vim.bo[b].modifiable = false
  vim.bo[b].filetype = config.options.transcript.filetype
  session.bufnr = b
  session.stream_style = nil
  session.fresh = true

  local function map(lhs, fn, desc)
    vim.keymap.set("n", lhs, fn, { buffer = b, nowait = true, silent = true, desc = desc })
  end
  map("q", function()
    pcall(vim.api.nvim_win_close, 0, false)
  end, "dsco: close transcript")
  map("<CR>", function()
    M.tool_detail(session)
  end, "dsco: tool call detail")
  map("<C-c>", function()
    session:cancel()
  end, "dsco: cancel turn")
  map("ga", function()
    session:answer(true)
  end, "dsco: approve pending request")
  map("gr", function()
    session:answer(false)
  end, "dsco: reject pending request")
  return b
end

-- Run `fn(buf)` with the buffer writable; windows parked on the last line
-- keep following the tail.
local function write(session, fn)
  local b = M.buf(session)
  local last = vim.api.nvim_buf_line_count(b)
  local follow = {}
  for _, w in ipairs(vim.fn.win_findbuf(b)) do
    if vim.api.nvim_win_get_cursor(w)[1] >= last then
      follow[#follow + 1] = w
    end
  end
  vim.bo[b].modifiable = true
  local ok, ret = pcall(fn, b)
  vim.bo[b].modifiable = false
  local new_last = vim.api.nvim_buf_line_count(b)
  for _, w in ipairs(follow) do
    pcall(vim.api.nvim_win_set_cursor, w, { new_last, 0 })
  end
  if not ok then
    error(ret)
  end
  return ret
end

-- Append whole lines. Returns the 0-based row of the first one.
local function append(session, b, lines)
  local row
  if session.fresh then
    session.fresh = false
    vim.api.nvim_buf_set_lines(b, 0, -1, false, lines)
    row = 0
  else
    row = vim.api.nvim_buf_line_count(b)
    vim.api.nvim_buf_set_lines(b, row, row, false, lines)
  end
  return row
end

local function highlight(b, row, count, group)
  for r = row, row + count - 1 do
    vim.api.nvim_buf_set_extmark(b, ns, r, 0, { line_hl_group = group })
  end
end

-- Whole lines of meta text; ends any streamed paragraph.
function M.lines(session, lines, group)
  if type(lines) == "string" then
    lines = vim.split(lines, "\n", { plain = true })
  end
  return write(session, function(b)
    session.stream_style = nil
    local row = append(session, b, lines)
    if group then
      highlight(b, row, #lines, group)
    end
    return row
  end)
end

-- Streamed model text. Chunks may split anywhere, including mid-line.
function M.stream(session, text, style)
  if text == "" then
    return
  end
  style = style or "message"
  write(session, function(b)
    if session.stream_style ~= style then
      if style == "thought" then
        local row = append(session, b, { "┆ thinking" })
        highlight(b, row, 1, "DscoMeta")
      elseif session.stream_style == "thought" then
        local row = append(session, b, { "┆" })
        highlight(b, row, 1, "DscoMeta")
      end
      append(session, b, { "" })
      session.stream_style = style
    end
    local parts = vim.split(text, "\n", { plain = true })
    local last = vim.api.nvim_buf_line_count(b)
    local tail = vim.api.nvim_buf_get_lines(b, last - 1, last, false)[1] or ""
    parts[1] = tail .. parts[1]
    vim.api.nvim_buf_set_lines(b, last - 1, last, false, parts)
  end)
end

local function squeeze(s, max)
  s = tostring(s):gsub("%s+", " ")
  if #s > max then
    s = s:sub(1, max - 1) .. "…"
  end
  return s
end

-- One-line summary of a tool call's input.
function M.summarize_input(raw)
  if type(raw) == "string" then
    return squeeze(raw, 100)
  end
  if type(raw) ~= "table" then
    return ""
  end
  for _, key in ipairs({ "command", "pattern", "file_path", "path", "url", "query", "action", "task", "prompt" }) do
    local v = raw[key]
    if type(v) == "string" and v ~= "" then
      local extra = ""
      if key == "pattern" and type(raw.path) == "string" then
        extra = "  " .. raw.path
      end
      return squeeze(v .. extra, 100)
    end
  end
  local ok, json = pcall(vim.json.encode, raw)
  return ok and squeeze(json, 100) or ""
end

local function tool_line(tool)
  local icon = STATUS_ICON[tool.status] or "▸"
  local line = ("  %s %s  %s"):format(icon, tool.title or "tool", M.summarize_input(tool.raw_input))
  if tool.denial then
    line = line .. "  — denied: " .. tool.denial.kind
  elseif tool.elapsed_ms and tool.elapsed_ms >= 1000 then
    line = line .. ("  (%.1fs)"):format(tool.elapsed_ms / 1000)
  end
  return line
end

-- Draw or redraw a tool call's line in place.
function M.tool(session, tool)
  write(session, function(b)
    local group = tool.denial and "DscoDenied" or STATUS_HL[tool.status] or "DscoToolPending"
    local row
    if tool.mark then
      local pos = vim.api.nvim_buf_get_extmark_by_id(b, ns, tool.mark, {})
      row = pos[1]
    end
    if row then
      vim.api.nvim_buf_set_lines(b, row, row + 1, false, { tool_line(tool) })
      vim.api.nvim_buf_set_extmark(b, ns, row, 0, { id = tool.mark, line_hl_group = group })
    else
      session.stream_style = nil
      row = append(session, b, { tool_line(tool) })
      tool.mark = vim.api.nvim_buf_set_extmark(b, ns, row, 0, { line_hl_group = group })
    end
  end)
end

-- 1-based line of the last transcript row, for quickfix entries.
function M.last_line(session)
  return vim.api.nvim_buf_line_count(M.buf(session))
end

function M.windows(session)
  if not session.bufnr or not vim.api.nvim_buf_is_valid(session.bufnr) then
    return {}
  end
  local wins = {}
  for _, w in ipairs(vim.fn.win_findbuf(session.bufnr)) do
    if vim.api.nvim_win_get_tabpage(w) == vim.api.nvim_get_current_tabpage() then
      wins[#wins + 1] = w
    end
  end
  return wins
end

function M.visible(session)
  return #M.windows(session) > 0
end

function M.open(session, focus)
  local b = M.buf(session)
  local wins = M.windows(session)
  if #wins > 0 then
    if focus then
      vim.api.nvim_set_current_win(wins[1])
    end
    return wins[1]
  end
  local opts = config.options.transcript
  local prev = vim.api.nvim_get_current_win()
  local pos = opts.position or "right"
  local size = opts.size or 0.42
  if pos == "bottom" then
    local height = size < 1 and math.floor(vim.o.lines * size) or size
    vim.cmd(("botright %dsplit"):format(math.max(5, height)))
  else
    local width = size < 1 and math.floor(vim.o.columns * size) or size
    vim.cmd(("%s %dvsplit"):format(pos == "left" and "topleft" or "botright", math.max(30, width)))
  end
  local win = vim.api.nvim_get_current_win()
  vim.api.nvim_win_set_buf(win, b)
  vim.wo[win].wrap = true
  vim.wo[win].linebreak = true
  vim.wo[win].number = false
  vim.wo[win].relativenumber = false
  vim.wo[win].signcolumn = "no"
  vim.wo[win].winbar = ("%%{%%v:lua.require'dsco'.winbar('%s')%%}"):format(session.name)
  vim.api.nvim_win_set_cursor(win, { vim.api.nvim_buf_line_count(b), 0 })
  if not focus and vim.api.nvim_win_is_valid(prev) then
    vim.api.nvim_set_current_win(prev)
  end
  return win
end

function M.toggle(session)
  local wins = M.windows(session)
  if #wins > 0 then
    for _, w in ipairs(wins) do
      pcall(vim.api.nvim_win_close, w, false)
    end
  else
    M.open(session, false)
  end
end

-- Show the full input and output of the tool call under the cursor.
function M.tool_detail(session)
  local b = M.buf(session)
  local row = vim.api.nvim_win_get_cursor(0)[1] - 1
  for _, tool in ipairs(session.tools) do
    if tool.mark then
      local pos = vim.api.nvim_buf_get_extmark_by_id(b, ns, tool.mark, {})
      if pos[1] == row then
        local lines = { "# " .. (tool.title or "tool") .. " (" .. (tool.status or "?") .. ")", "", "## input", "```json" }
        local ok, json = pcall(vim.json.encode, tool.raw_input)
        vim.list_extend(lines, vim.split(ok and json or tostring(tool.raw_input), "\n", { plain = true }))
        vim.list_extend(lines, { "```", "", "## output", "```" })
        vim.list_extend(lines, vim.split(tool.output or "", "\n", { plain = true }))
        lines[#lines + 1] = "```"
        if tool.denial then
          vim.list_extend(lines, { "", "## denial", tool.denial.reason, "", tool.denial.hint })
        end
        vim.lsp.util.open_floating_preview(lines, "markdown", { border = "rounded", max_width = 110, max_height = 30 })
        return true
      end
    end
  end
  return false
end

return M
