-- Editor state attached to a prompt: where the cursor is, what is selected,
-- what the compiler and the quickfix list are complaining about.
local config = require("dsco.config")

local M = {}

local SEVERITY = { "error", "warning", "info", "hint" }

local function rel(path)
  return vim.fn.fnamemodify(path, ":.")
end

local function is_file_buffer(buf)
  return vim.bo[buf].buftype == "" and vim.api.nvim_buf_get_name(buf) ~= ""
end

-- Buffers whose unsaved edits the agent cannot see: it reads the disk.
function M.unsaved()
  local out = {}
  for _, b in ipairs(vim.api.nvim_list_bufs()) do
    if vim.api.nvim_buf_is_loaded(b) and vim.bo[b].modified and is_file_buffer(b) then
      out[#out + 1] = rel(vim.api.nvim_buf_get_name(b))
    end
  end
  return out
end

-- opts: buf, range = { first, last } (1-based, inclusive), diagnostics, quickfix
function M.build(opts)
  opts = opts or {}
  local cfg = config.options.context
  local buf = opts.buf or vim.api.nvim_get_current_buf()
  local out = {}
  local name = vim.api.nvim_buf_get_name(buf)
  local label = is_file_buffer(buf) and rel(name) or (name ~= "" and name or "[scratch]")

  if cfg.file and is_file_buffer(buf) and not opts.range then
    local line = vim.api.nvim_buf_is_loaded(buf) and buf == vim.api.nvim_get_current_buf() and vim.api.nvim_win_get_cursor(0)[1]
    out[#out + 1] = "file: " .. label .. (line and (":" .. line) or "")
  end

  if opts.range then
    local first, last = opts.range[1], opts.range[2]
    local total = last - first + 1
    local cap = cfg.max_selection_lines
    local lines = vim.api.nvim_buf_get_lines(buf, first - 1, math.min(last, first - 1 + cap), false)
    out[#out + 1] = ("selection: %s:%d-%d"):format(label, first, last)
    out[#out + 1] = "```" .. (vim.bo[buf].filetype or "")
    vim.list_extend(out, lines)
    out[#out + 1] = "```"
    if total > cap then
      out[#out + 1] = ("(selection truncated: %d of %d lines shown)"):format(cap, total)
    end
  end

  if opts.diagnostics then
    local diags = vim.diagnostic.get(buf)
    table.sort(diags, function(a, b)
      if a.severity ~= b.severity then
        return a.severity < b.severity
      end
      return a.lnum < b.lnum
    end)
    if #diags > 0 then
      out[#out + 1] = ("diagnostics for %s (%d):"):format(label, #diags)
      for i = 1, math.min(#diags, cfg.max_diagnostics) do
        local d = diags[i]
        local msg = d.message:gsub("%s+", " ")
        out[#out + 1] = ("%s:%d:%d %s: %s"):format(label, d.lnum + 1, d.col + 1, SEVERITY[d.severity] or "note", msg)
      end
    end
  end

  if opts.quickfix then
    local qf = vim.fn.getqflist({ items = 0, title = 0 })
    local shown = 0
    local rows = {}
    for _, item in ipairs(qf.items or {}) do
      if item.valid == 1 and shown < cfg.max_quickfix then
        local file = item.bufnr > 0 and rel(vim.api.nvim_buf_get_name(item.bufnr)) or "?"
        rows[#rows + 1] = ("%s:%d:%d %s"):format(file, item.lnum, item.col, (item.text or ""):gsub("%s+", " "))
        shown = shown + 1
      end
    end
    if #rows > 0 then
      out[#out + 1] = ("quickfix list%s (%d):"):format(qf.title and qf.title ~= "" and (" [" .. qf.title .. "]") or "", #rows)
      vim.list_extend(out, rows)
    end
  end

  local unsaved = M.unsaved()
  if #unsaved > 0 then
    out[#out + 1] = "unsaved in the editor, so the copy on disk is stale: " .. table.concat(unsaved, ", ")
  end

  if #out == 0 then
    return nil
  end
  return "<editor-context>\n" .. table.concat(out, "\n") .. "\n</editor-context>"
end

return M
