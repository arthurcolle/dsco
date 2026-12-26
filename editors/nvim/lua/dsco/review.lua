-- Per-turn review: what did the agent change during this turn, and nothing
-- else. The working tree is usually dirty before a turn starts, so a diff
-- against HEAD is useless. Instead each turn is bracketed by snapshots of the
-- tracked files, taken through a private copy of the index. The real index,
-- HEAD and every ref are left alone.
local config = require("dsco.config")

local M = {}

local function git(root, args, opts, cb)
  opts = opts or {}
  local cmd = { "git", "-C", root }
  vim.list_extend(cmd, args)
  local env = vim.tbl_extend("force", { GIT_OPTIONAL_LOCKS = "0" }, opts.env or {})
  vim.system(cmd, { text = true, env = env, timeout = opts.timeout or config.options.review.git_timeout_ms }, function(r)
    vim.schedule(function()
      cb(r.code == 0, r.stdout or "", r.stderr or "", r.code)
    end)
  end)
end

local function lines_of(text)
  local out = {}
  for line in text:gmatch("[^\n]+") do
    out[#out + 1] = line
  end
  return out
end

local function modified_bytes(root, paths)
  local total = 0
  for _, rel in ipairs(paths) do
    local st = vim.uv.fs_stat(root .. "/" .. rel)
    if st then
      total = total + st.size
    end
  end
  return total
end

-- cb(snapshot | nil, reason). A snapshot is { root, tree, untracked = set }.
function M.snapshot(cwd, cb)
  if not config.options.review.enabled then
    return cb(nil, "review disabled")
  end
  git(cwd, { "rev-parse", "--path-format=absolute", "--show-toplevel", "--git-path", "index" }, nil, function(ok, out)
    if not ok then
      return cb(nil, "not a git work tree")
    end
    local parts = lines_of(out)
    local root, index = parts[1], parts[2]
    if not root or not index then
      return cb(nil, "not a git work tree")
    end
    git(root, { "diff", "--name-only", "HEAD", "--" }, nil, function(ok_d, changed)
      local limit = config.options.review.max_snapshot_bytes
      if ok_d and modified_bytes(root, lines_of(changed)) > limit then
        return cb(nil, "modified tracked files exceed review.max_snapshot_bytes")
      end
      local tmp = vim.fn.tempname()
      if vim.uv.fs_stat(index) then
        vim.uv.fs_copyfile(index, tmp)
      end
      local env = { GIT_INDEX_FILE = tmp }
      git(root, { "add", "-u" }, { env = env }, function(ok_a, _, err_a)
        if not ok_a then
          vim.uv.fs_unlink(tmp)
          return cb(nil, "snapshot failed: " .. vim.trim(err_a))
        end
        git(root, { "write-tree" }, { env = env }, function(ok_w, tree, err_w)
          vim.uv.fs_unlink(tmp)
          if not ok_w then
            return cb(nil, "snapshot failed: " .. vim.trim(err_w))
          end
          git(root, { "ls-files", "--others", "--exclude-standard" }, nil, function(_, others)
            local untracked = {}
            for _, path in ipairs(lines_of(others)) do
              untracked[path] = true
            end
            cb({ root = root, tree = vim.trim(tree), untracked = untracked })
          end)
        end)
      end)
    end)
  end)
end

-- Parse `git diff -U0` into files with their changed line ranges.
local function parse_diff(text)
  local files, cur = {}, nil
  for _, line in ipairs(vim.split(text, "\n", { plain = true })) do
    local a, b = line:match("^diff %-%-git a/(.-) b/(.+)$")
    if a then
      cur = { path = b, status = "M", hunks = {} }
      files[#files + 1] = cur
    elseif cur then
      if line:match("^deleted file mode") then
        cur.status = "D"
      elseif line:match("^new file mode") then
        cur.status = "A"
      elseif line:match("^Binary files") then
        cur.binary = true
      else
        local old_n, new_start, new_n = line:match("^@@ %-%d+,?(%d*) %+(%d+),?(%d*) @@")
        if new_start then
          cur.hunks[#cur.hunks + 1] = {
            lnum = math.max(1, tonumber(new_start)),
            added = new_n == "" and 1 or tonumber(new_n),
            removed = old_n == "" and 1 or tonumber(old_n),
          }
        elseif line:sub(1, 1) == "+" and line:sub(1, 3) ~= "+++" then
          local hunk = cur.hunks[#cur.hunks]
          if hunk and not hunk.text then
            hunk.text = vim.trim(line:sub(2))
          end
        end
      end
    end
  end
  return files
end

-- Changes between a snapshot and the working tree as it is now.
-- cb({ files = {...}, created = {...} })
function M.changes(snap, cb)
  git(snap.root, { "diff", "--no-ext-diff", "--no-color", "--no-renames", "-U0", snap.tree, "--" }, nil, function(ok, out)
    local files = ok and parse_diff(out) or {}
    git(snap.root, { "ls-files", "--others", "--exclude-standard" }, nil, function(_, others)
      local created = {}
      for _, path in ipairs(lines_of(others)) do
        if not snap.untracked[path] then
          created[#created + 1] = path
        end
      end
      cb({ files = files, created = created })
    end)
  end)
end

function M.count(changes)
  return #changes.files + #changes.created
end

function M.quickfix_items(turn)
  local items = {}
  local root = turn.snapshot.root
  for _, file in ipairs(turn.changes.files) do
    local path = root .. "/" .. file.path
    if file.status == "D" then
      items[#items + 1] = { filename = path, lnum = 1, text = "deleted" }
    elseif #file.hunks == 0 then
      items[#items + 1] = { filename = path, lnum = 1, text = file.binary and "binary changed" or "changed" }
    else
      for _, h in ipairs(file.hunks) do
        items[#items + 1] = {
          filename = path,
          lnum = h.lnum,
          text = ("+%d -%d  %s"):format(h.added, h.removed, h.text or ""),
        }
      end
    end
  end
  for _, path in ipairs(turn.changes.created) do
    items[#items + 1] = { filename = root .. "/" .. path, lnum = 1, text = "new file" }
  end
  return items
end

function M.quickfix(turn, open)
  if not turn or not turn.changes then
    return 0
  end
  local items = M.quickfix_items(turn)
  vim.fn.setqflist({}, " ", { title = ("dsco turn %d changes"):format(turn.n), items = items })
  if open and #items > 0 then
    vim.cmd("botright copen")
  end
  return #items
end

-- Buffers with unsaved edits whose file the agent also changed.
function M.conflicts(turn)
  local changed = {}
  for _, file in ipairs(turn.changes.files) do
    changed[turn.snapshot.root .. "/" .. file.path] = true
  end
  local out = {}
  for _, b in ipairs(vim.api.nvim_list_bufs()) do
    if vim.api.nvim_buf_is_loaded(b) and vim.bo[b].modified then
      local name = vim.api.nvim_buf_get_name(b)
      if name ~= "" and changed[vim.uv.fs_realpath(name) or name] then
        out[#out + 1] = vim.fn.fnamemodify(name, ":.")
      end
    end
  end
  return out
end

-- Side-by-side diff of `path` (default: current file) against the state it
-- had when the turn began.
function M.diff_view(turn, path)
  if not turn or not turn.snapshot then
    return false, "no snapshot for the last turn"
  end
  local root = turn.snapshot.root
  local abs = vim.uv.fs_realpath(path or vim.api.nvim_buf_get_name(0))
  if not abs or abs:sub(1, #root + 1) ~= root .. "/" then
    return false, "file is outside the repository"
  end
  local rel = abs:sub(#root + 2)
  local r = vim.system({ "git", "-C", root, "show", turn.snapshot.tree .. ":" .. rel }, { text = true, timeout = 20000 }):wait()
  if r.code ~= 0 then
    return false, "file did not exist when the turn began"
  end
  if vim.uv.fs_realpath(vim.api.nvim_buf_get_name(0)) ~= abs then
    vim.cmd.edit(vim.fn.fnameescape(abs))
  end
  local ft = vim.bo.filetype
  vim.cmd("diffthis")
  vim.cmd("leftabove vnew")
  local b = vim.api.nvim_get_current_buf()
  local text = r.stdout:gsub("\n$", "")
  vim.api.nvim_buf_set_lines(b, 0, -1, false, vim.split(text, "\n", { plain = true }))
  vim.bo[b].buftype = "nofile"
  vim.bo[b].bufhidden = "wipe"
  vim.bo[b].modifiable = false
  vim.bo[b].filetype = ft
  pcall(vim.api.nvim_buf_set_name, b, ("dsco://turn-%d/%s"):format(turn.n, rel))
  vim.cmd("diffthis")
  vim.cmd("wincmd p")
  return true
end

-- Put back the tracked files a turn changed. A file is restored only if it
-- still holds exactly what the turn left in it; anything edited since is
-- skipped. Files the turn created are never deleted.
-- cb({ restored = {...}, skipped = {...}, created = {...} })
function M.undo(turn, cb)
  if not (turn and turn.snapshot and turn.changes and turn.end_tree) then
    return cb(nil, "the last turn has no snapshot to restore from")
  end
  local snap, files = turn.snapshot, turn.changes.files
  local restored, skipped = {}, {}
  local i = 0
  local function step()
    i = i + 1
    local file = files[i]
    if not file then
      vim.cmd("silent! checktime")
      return cb({ restored = restored, skipped = skipped, created = turn.changes.created })
    end
    git(snap.root, { "diff", "--quiet", turn.end_tree, "--", file.path }, nil, function(unchanged)
      if not unchanged then
        skipped[#skipped + 1] = file.path
        return step()
      end
      git(snap.root, { "restore", "--source=" .. snap.tree, "--worktree", "--", file.path }, nil, function(ok)
        local list = ok and restored or skipped
        list[#list + 1] = file.path
        step()
      end)
    end)
  end
  step()
end

return M
