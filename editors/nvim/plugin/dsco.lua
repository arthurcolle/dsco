if vim.g.loaded_dsco then
  return
end
vim.g.loaded_dsco = true

if vim.fn.has("nvim-0.10") == 0 then
  vim.notify("dsco.nvim needs Neovim 0.10 or newer", vim.log.levels.ERROR)
  return
end

vim.api.nvim_create_user_command("Dsco", function(cmd)
  local dsco = require("dsco")
  if not dsco.did_setup then
    dsco.setup()
  end
  dsco.command(cmd)
end, {
  nargs = "*",
  range = true,
  desc = "Drive a dsco agent (:Dsco help)",
  complete = function(arglead, cmdline)
    return require("dsco").complete(arglead, cmdline)
  end,
})
