-- The prompt composer: a small scratch buffer to write a prompt in, with all
-- of vim available. Nothing here blocks. A blocking input() prompt is aborted
-- by any error another plugin raises while it is open, and it holds one line.
local config = require("dsco.config")

local M = {}

local state = {} -- session name -> { buf, on_submit }

local function windows(buf)
  local out = {}
  for _, w in ipairs(vim.fn.win_findbuf(buf)) do
    if vim.api.nvim_win_get_tabpage(w) == vim.api.nvim_get_current_tabpage() then
      out[#out + 1] = w
    end
  end
  return out
end

local function close(buf)
  for _, w in ipairs(windows(buf)) do
    pcall(vim.api.nvim_win_close, w, true)
  end
end

local function buffer(session)
  local st = state[session.name]
  if st and vim.api.nvim_buf_is_valid(st.buf) then
    return st
  end
  local b = vim.api.nvim_create_buf(false, true)
  pcall(vim.api.nvim_buf_set_name, b, "dsco://prompt/" .. session.name)
  -- nofile: a draft is never unsaved work, so it cannot block :q or :qa, and
  -- :wa (which writes every modified buffer) can never send it.
  vim.bo[b].buftype = "nofile"
  vim.bo[b].bufhidden = "hide"
  vim.bo[b].swapfile = false
  vim.bo[b].filetype = "markdown"
  st = { buf = b }
  state[session.name] = st

  -- Typing exactly :w in this buffer sends. It is an abbreviation for a
  -- buffer-local command, so no write of any other kind can trigger it.
  vim.api.nvim_buf_create_user_command(b, "DscoSend", function()
    M.submit(session)
  end, { desc = "Send the composed prompt" })
  vim.api.nvim_buf_call(b, function()
    vim.cmd([[cnoreabbrev <buffer> <expr> w (getcmdtype() ==# ':' && getcmdline() ==# 'w') ? 'DscoSend' : 'w']])
  end)

  local function map(mode, lhs, fn, desc)
    vim.keymap.set(mode, lhs, fn, { buffer = b, nowait = true, silent = true, desc = desc })
  end
  map("n", "<CR>", function()
    M.submit(session)
  end, "dsco: send prompt")
  map({ "n", "i" }, "<C-s>", function()
    M.submit(session)
  end, "dsco: send prompt")
  map("n", "q", function()
    close(b)
  end, "dsco: close composer, keep the draft")
  return st
end

-- Open the composer for `session`. `on_submit(text)` runs when it is sent.
function M.open(session, on_submit)
  local st = buffer(session)
  st.on_submit = on_submit
  local wins = windows(st.buf)
  local win = wins[1]
  if win then
    vim.api.nvim_set_current_win(win)
  else
    local height = math.max(3, config.options.compose.height)
    vim.cmd(("botright %dsplit"):format(height))
    win = vim.api.nvim_get_current_win()
    vim.api.nvim_win_set_buf(win, st.buf)
    vim.wo[win].wrap = true
    vim.wo[win].linebreak = true
    vim.wo[win].number = false
    vim.wo[win].relativenumber = false
    vim.wo[win].signcolumn = "no"
    vim.wo[win].winfixheight = true
    vim.wo[win].winbar = ("%%{%%v:lua.require'dsco'.compose_bar('%s')%%}"):format(session.name)
  end
  local last = vim.api.nvim_buf_line_count(st.buf)
  local tail = vim.api.nvim_buf_get_lines(st.buf, last - 1, last, false)[1] or ""
  vim.api.nvim_win_set_cursor(win, { last, #tail })
  if config.options.compose.start_insert then
    vim.cmd("startinsert!")
  end
  return st.buf
end

function M.submit(session)
  local st = state[session.name]
  if not st or not vim.api.nvim_buf_is_valid(st.buf) then
    return false
  end
  local text = vim.trim(table.concat(vim.api.nvim_buf_get_lines(st.buf, 0, -1, false), "\n"))
  if text == "" then
    vim.notify("dsco: the prompt is empty", vim.log.levels.WARN)
    return false
  end
  vim.cmd("stopinsert")
  vim.api.nvim_buf_set_lines(st.buf, 0, -1, false, {})
  close(st.buf)
  local on_submit = st.on_submit
  st.on_submit = nil
  if on_submit then
    on_submit(text)
  end
  return true
end

function M.buf(session)
  local st = state[session.name]
  return st and vim.api.nvim_buf_is_valid(st.buf) and st.buf or nil
end

return M
