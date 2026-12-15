--!nonstrict
-- HDR Calibration panel - one card per HDR output, one row per calibrated value.
--
-- Every button is a request on "hdrcal.request"; the service answers with a fresh
-- "hdrcal.state" snapshot. The panel closes when a test starts, because the
-- pattern takes the whole output and the keyboard.

local ROWS = {
  { test = "peak", key = "row.peak", hint = "row.peak_hint", glyph = "sun-high", config = "hdr_max_luminance" },
  { test = "black", key = "row.black", hint = "row.black_hint", glyph = "moon", config = "hdr_min_luminance", note = "row.black_note" },
}
local EDID_FIELDS = { peak = "max", black = "min" }

-- Labels wrap only with maxWidth + maxLines. The panel is 600 wide with 10 of
-- padding; cards inside it pad another 10, and each setting's box another 8.
local TEXT_WIDTH = 580
local SETTING_TEXT_WIDTH = 544
-- The reset button is only shown when a value is saved; this slot keeps the
-- Calibrate buttons lined up either way.
local RESET_SLOT_WIDTH = 28

local snapshot = { available = false, outputs = {} }
local closeButton = true

local function tr(key, subst)
  return noctalia.tr(key, subst)
end

local function request(value)
  noctalia.state.set("hdrcal.request", value)
end

local function nits(test, value)
  if test == "black" then
    return string.format("%.4f", value)
  end
  return string.format("%d", math.floor(value + 0.5))
end

local function edidValue(output, test)
  local edid = type(output.edid) == "table" and output.edid[EDID_FIELDS[test]] or nil
  if type(edid) == "number" and edid > 0 then
    return edid
  end
  return nil
end

local function valueLabel(output, test)
  local running = snapshot.running
  if running ~= nil and running.connector == output.connector and running.test == test then
    if running.value ~= nil then
      return tr("value.live", { value = nits(test, running.value) }), "primary"
    end
    return tr("value.testing"), "primary"
  end
  local value = output.values[test]
  if value ~= nil then
    return tr("value.set", { value = nits(test, value) }), "on_surface"
  end
  local edid = edidValue(output, test)
  if edid ~= nil then
    return tr("value.edid", { value = nits(test, edid) }), "on_surface_variant"
  end
  return tr("value.unknown"), "on_surface_variant"
end

local function resetTooltip(output, spec)
  local edid = edidValue(output, spec.test)
  if edid ~= nil then
    return tr("button.reset_edid", { edid = nits(spec.test, edid), key = spec.config })
  end
  return tr("button.reset", { key = spec.config })
end

local function resetSlot(output, spec, busy)
  local children = {}
  if output.values[spec.test] ~= nil then
    table.insert(children, ui.button({
      glyph = "restore",
      variant = "ghost",
      controlSize = "sm",
      tooltip = resetTooltip(output, spec),
      enabled = not busy,
      onClick = function()
        request({ action = "reset", connector = output.connector, test = spec.test })
      end,
    }))
  end
  return ui.row({ width = RESET_SLOT_WIDTH, justify = "center", align = "center" }, children)
end

local function row(output, spec)
  local text, color = valueLabel(output, spec.test)
  local busy = snapshot.running ~= nil
  local line = ui.row({ gap = 8, align = "center" }, {
    ui.glyph({ name = spec.glyph, size = 16, color = "on_surface_variant" }),
    ui.column({ gap = 1, flexGrow = 1 }, {
      ui.label({ text = tr(spec.key), fontSize = 12, fontWeight = "medium" }),
      ui.label({ text = tr(spec.hint), fontSize = 10, color = "on_surface_variant", maxLines = 1 }),
    }),
    ui.label({ text = text, fontSize = 12, color = color }),
    ui.button({
      text = tr("button.test"),
      glyph = "player-play",
      variant = "outline",
      controlSize = "sm",
      tooltip = tr("button.test_tooltip", { key = spec.config }),
      enabled = not busy,
      onClick = function()
        panel.close()
        request({ action = "test", connector = output.connector, test = spec.test })
      end,
    }),
    resetSlot(output, spec, busy),
  })
  local children = { line }
  if spec.note ~= nil then
    table.insert(children, ui.label({ text = tr(spec.note), fontSize = 10, color = "on_surface_variant", maxWidth = SETTING_TEXT_WIDTH, maxLines = 4 }))
  end
  -- A box per setting, so a note reads as part of the setting above it.
  return ui.column({
    key = `{output.connector}-{spec.test}`,
    gap = 6,
    padding = 8,
    radius = 6,
    border = "outline_variant/0.4",
    borderWidth = 1,
  }, children)
end

local function outputCard(output)
  local mode = output.hdrMode or "off"
  local children = {
    ui.row({ gap = 8, align = "center" }, {
      ui.glyph({ name = "device-desktop", size = 18, color = "primary" }),
      ui.label({ text = output.label, fontWeight = "bold", fontSize = 13, flexGrow = 1 }),
      ui.label({ text = tr("card.hdr_mode", { mode = mode }), fontSize = 11, color = "on_surface_variant" }),
    }),
  }
  for _, spec in ipairs(ROWS) do
    table.insert(children, row(output, spec))
  end
  return ui.column({ gap = 8, padding = 10, radius = 8, fill = "surface_container/0.35" }, children)
end

local function render()
  local headerContent = {
    ui.glyph({ name = "hdr", size = 20, color = "primary" }),
    ui.label({ text = tr("title"), fontSize = 16, fontWeight = "bold", flexGrow = 1 }),
    ui.button({
      glyph = "refresh",
      variant = "ghost",
      tooltip = tr("button.refresh"),
      onClick = function()
        request({ action = "refresh" })
      end,
    }),
    ui.button({ glyph = "settings", variant = "ghost", tooltip = tr("button.settings"), onClick = "onSettings" }),
  }
  if closeButton then
    table.insert(headerContent, ui.button({ glyph = "close", variant = "ghost", onClick = "onCloseClicked" }))
  end
  local children = { ui.row({ align = "center", gap = 8 }, headerContent) }

  local cards = {}
  local others = {}
  for _, output in ipairs(snapshot.outputs or {}) do
    if output.hdrCapable then
      table.insert(cards, outputCard(output))
    else
      table.insert(others, output.label)
    end
  end

  if snapshot.available ~= true then
    table.insert(children, ui.label({ text = tr("panel.loading"), color = "on_surface_variant", fontSize = 12 }))
  elseif #cards == 0 then
    table.insert(children, ui.label({ text = tr("panel.no_hdr"), color = "on_surface_variant", fontSize = 12, maxWidth = TEXT_WIDTH, maxLines = 6 }))
  end
  table.insert(children, ui.scroll({ flexGrow = 1, gap = 8 }, cards))

  if #others > 0 then
    table.insert(children, ui.label({
      text = tr("panel.not_hdr", { outputs = table.concat(others, ", ") }),
      color = "on_surface_variant",
      fontSize = 10,
      maxWidth = TEXT_WIDTH, maxLines = 6,
    }))
  end
  table.insert(children, ui.separator({}))
  table.insert(children, ui.label({ text = tr("panel.how"), color = "on_surface_variant", fontSize = 11, maxWidth = TEXT_WIDTH, maxLines = 6 }))

  if type(snapshot.message) == "string" and snapshot.message ~= "" then
    table.insert(children, ui.label({ text = snapshot.message, color = "primary", fontSize = 11, maxWidth = TEXT_WIDTH, maxLines = 6 }))
  end
  if type(snapshot.error) == "string" and snapshot.error ~= "" then
    table.insert(children, ui.label({ text = snapshot.error, color = "error", fontSize = 11, maxWidth = TEXT_WIDTH, maxLines = 6 }))
  end

  panel.render(ui.column({ flexGrow = 1, gap = 10, padding = 10 }, children))
end

function onSettings()
  noctalia.openSettings()
end

function onCloseClicked()
  panel.close()
end

function onOpen(_context)
  closeButton = noctalia.getSetting("shell.show_close_buttons") ~= false
  snapshot = noctalia.state.get("hdrcal.state") or snapshot
  render()
  request({ action = "refresh" })
end

noctalia.state.watch("hdrcal.state", function(value)
  if type(value) == "table" then
    snapshot = value
    render()
  end
end)
