-- :checkhealth dsco
local config = require("dsco.config")

local M = {}

function M.check()
  local h = vim.health
  h.start("dsco.nvim")
  if vim.fn.has("nvim-0.10") == 1 then
    h.ok("Neovim " .. tostring(vim.version()))
  else
    h.error("Neovim 0.10 or newer is required")
  end

  local bin = config.options.bin or config.options.agents.dsco.cmd[1]
  local exe = vim.fn.exepath(bin)
  if exe == "" then
    h.error(bin .. " is not on PATH", { "Install dsco or set `bin` in setup()" })
  else
    local r = vim.system({ exe, "--version" }, { text = true, timeout = 10000, env = { DSCO_SECURE_STORE_NO_PROMPT = "1" } }):wait()
    local first = vim.split(r.stdout or "", "\n", { plain = true })[1] or ""
    h.ok(("agent binary %s (%s)"):format(exe, first ~= "" and first or "version unknown"))
    local cwd_bin = vim.uv.fs_realpath(vim.fn.getcwd() .. "/dsco")
    if cwd_bin and cwd_bin == vim.uv.fs_realpath(exe) then
      h.warn("the agent binary is the one in this working tree; a rebuild replaces it under running agents")
    end
  end

  if vim.fn.executable("git") == 1 then
    h.ok("git found (per-turn review)")
  else
    h.warn("git not found: :Dsco review, diff and undo are unavailable")
  end

  local posture = require("dsco.posture")
  for _, name in ipairs({ config.options.posture, config.options.research_posture }) do
    if posture.get(name) then
      h.ok("posture " .. posture.describe(name))
    else
      h.error("configured posture does not exist: " .. tostring(name))
    end
  end
end

return M
