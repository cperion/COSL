-- cosl.lua — Neovim support for COSL: filetype, the language server, and colors by role.
--
--   require("cosl").setup({ root = "~/dev/col" })   -- with tools/ on your runtimepath, or
--   dofile(vim.fn.expand("~/dev/col/tools/cosl.lua")).setup({ root = "~/dev/col" })
--
-- Colors follow colorForth's idea: color shows the role a word plays, as the compiler saw it.
-- Where a name is born (definitions, parameters), what a closure captures from an outer function,
-- the special forms and macros that shape code, what gets called (your functions, the built-in
-- primitives, operators), modules, literals and comments. Plain uses of a value stay in your
-- normal text color, and brackets ( ) [ ] { } are a little faint (indentation already shows
-- structure). The server sends these roles as LSP semantic tokens; the colors come from your
-- colorscheme (see M.colors), so any theme works and base16 themes work by design.

local M = {}

-- Each role takes its color *from your colorscheme*. With a base16 scheme from tinted-theming
-- (tinted-vim), it is the base16 slot itself (`base16`, read from the scheme's tinted_guiXX
-- groups): base16 gives each slot a meaning, but schemes map the standard groups their own way
-- (tinted-vim sends Identifier to the text color, PreProc / Include / Special all to one cyan),
-- so the slots are the reliable part. Any other theme: the standard group whose meaning matches
-- (`from`). Links can't add bold or italic, so colors are copied and attributes added (again on
-- every :colorscheme). Override per role: setup({ colors = { macro = { from = "Keyword" } } }).
M.colors = {
  definition = { base16 = "08", from = "Identifier", bold = true },  -- where a name is born    red (colorForth red)
  captured   = { base16 = "08", from = "Identifier", italic = true },-- from an outer function  red, slanted
  keyword    = { base16 = "0E", from = "Keyword" },                  -- special forms: if, quote purple
  macro      = { base16 = "0A", from = "PreProc" },                  -- runs at compile time    yellow (colorForth yellow)
  call       = { base16 = "0D", from = "Function" },                 -- a function being called blue
  primitive  = { base16 = "0C", from = "Special" },                  -- a built-in being called cyan
  operator   = { from = "Operator" },                                -- + < .. and friends
  namespace  = { base16 = "0F", from = "Include" },                  -- a module                brown
  string     = { base16 = "0B", from = "String" },                   --                         green
  number     = { base16 = "09", from = "Number" },                   --                         orange
  constant   = { base16 = "09", from = "Constant" },                 -- nil true false          orange
  comment    = { base16 = "03", from = "Comment" },                  --                         base03
  paren      = { base16 = "03", from = "NonText" },                  -- faint: structure is in the indentation
}

-- Minimum contrast against the background (WCAG ratios: 4.5 is readable text). Themes use some
-- of these groups for deliberately faint things, and light themes often keep accents pale, so a
-- color below its target is mixed toward the theme's own text color until it reaches it: the hue
-- stays the theme's. Brackets aim lower, to stay faint (text is ~10). M.contrast = false: off.
M.contrast = { text = 4.5, paren = 3.5 }

local function channels(color) return math.floor(color / 65536) % 256, math.floor(color / 256) % 256, color % 256 end
local function luminance(color)
  local function linear(x) x = x / 255; return x <= 0.03928 and x / 12.92 or ((x + 0.055) / 1.055) ^ 2.4 end
  local r, g, b = channels(color)
  return 0.2126 * linear(r) + 0.7152 * linear(g) + 0.0722 * linear(b)
end
local function contrast(a, b)
  local x, y = luminance(a), luminance(b)
  if x < y then x, y = y, x end
  return (x + 0.05) / (y + 0.05)
end
local function mix(a, b, t)  -- t = 0 gives a, t = 1 gives b
  local ar, ag, ab = channels(a)
  local br, bg, bb = channels(b)
  local function lerp(x, y) return math.floor(x + (y - x) * t + 0.5) end
  return lerp(ar, br) * 65536 + lerp(ag, bg) * 256 + lerp(ab, bb)
end
local function readable(fg, target)
  local normal = vim.api.nvim_get_hl(0, { name = "Normal", link = false })
  if not (fg and target and normal.fg and normal.bg) then return fg end
  local color, step = fg, 0
  while contrast(color, normal.bg) < target and step < 20 do
    step = step + 1
    color = mix(fg, normal.fg, step / 20)
  end
  return color
end

local function resolve(spec, target)
  local out = spec
  if spec.from or spec.base16 then
    local slot = spec.base16 and vim.api.nvim_get_hl(0, { name = "tinted_gui" .. spec.base16, link = false }) or {}
    local color = slot.fg and slot or vim.api.nvim_get_hl(0, { name = spec.from or "Normal", link = false })
    out = { fg = color.fg, ctermfg = color.ctermfg }
    for key, value in pairs(spec) do if key ~= "from" and key ~= "base16" then out[key] = value end end
  end
  if M.contrast and out.fg then out = vim.tbl_extend("force", out, { fg = readable(out.fg, target) }) end
  return out
end

local function apply_colors(colors)
  local text, paren = M.contrast and M.contrast.text, M.contrast and M.contrast.paren
  local set = function(group, spec, target) vim.api.nvim_set_hl(0, group, resolve(spec, target or text)) end
  set("@lsp.mod.declaration.cosl", colors.definition)  -- modifiers outrank types, so a defined
  set("@lsp.mod.captured.cosl", colors.captured)       -- function is a definition, not a call
  set("@lsp.type.keyword.cosl", colors.keyword)
  set("@lsp.type.macro.cosl", colors.macro)
  set("@lsp.type.function.cosl", colors.call)
  set("@lsp.typemod.function.defaultLibrary.cosl", colors.primitive)
  set("@lsp.type.operator.cosl", colors.operator)
  set("@lsp.type.namespace.cosl", colors.namespace)
  set("@lsp.type.string.cosl", colors.string)
  set("@lsp.type.number.cosl", colors.number)
  set("@lsp.type.enumMember.cosl", colors.constant)
  set("@lsp.type.comment.cosl", colors.comment)
  set("coslParen", colors.paren, paren)
end

function M.setup(options)
  options = options or {}
  local root = vim.fn.expand(options.root or "~/dev/col")
  local colors = vim.tbl_deep_extend("force", M.colors, options.colors or {})
  vim.filetype.add({ extension = { cosl = "cosl" } })
  apply_colors(colors)
  local group = vim.api.nvim_create_augroup("Cosl", { clear = true })
  vim.api.nvim_create_autocmd("ColorScheme", { group = group, callback = function() apply_colors(colors) end })
  vim.api.nvim_create_autocmd("Syntax", {  -- (re)loading syntax clears matches, so add them here,
    group = group,                          -- after every Syntax handler ran (Vim's own clears first)
    pattern = "cosl",
    callback = function(event)
      vim.schedule(function()
        if not vim.api.nvim_buf_is_valid(event.buf) then return end
        vim.api.nvim_buf_call(event.buf, function()
          vim.cmd([=[syntax match coslParen /[(){}\[\]]/]=])
          vim.b.current_syntax = "cosl"
        end)
      end)
    end,
  })
  vim.api.nvim_create_autocmd("FileType", {
    group = group,
    pattern = "cosl",
    callback = function(event)
      vim.bo[event.buf].commentstring = "; %s"
      if vim.fn.executable(root .. "/cosl") ~= 1 then
        vim.notify("cosl: no binary at " .. root .. "/cosl (run make there); no language server", vim.log.levels.WARN)
        return
      end
      vim.lsp.start({
        name = "cosl",
        cmd = { root .. "/cosl", root .. "/tools/lsp.cosl" },
        root_dir = vim.fs.dirname(vim.api.nvim_buf_get_name(event.buf)),
      }, { bufnr = event.buf })
    end,
  })
end

return M
