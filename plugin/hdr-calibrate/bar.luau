--!nonstrict
-- HDR Calibration bar widget - a glyph that opens the panel. While a test runs it
-- shows the live value, so a pattern on another output is never a mystery.

local snapshot = { available = false }

local function render()
  if noctalia.compositor.name() ~= "umbriel" then
    barWidget.setVisible(false)
    return
  end
  barWidget.setVisible(true)

  local running = snapshot.running
  local children = { ui.glyph({ name = "hdr", color = running ~= nil and "primary" or nil }) }
  if running ~= nil and running.value ~= nil and not barWidget.isVertical() then
    table.insert(children, ui.label({ text = tostring(running.value), fontWeight = "medium" }))
  end
  barWidget.setTooltip(noctalia.tr("title"))
  barWidget.render(ui.row({ gap = 6, align = "center" }, children))
end

function update()
  render()
end

function onClick()
  noctalia.togglePanel("virtualboost/hdr-calibrate:panel")
end

noctalia.state.watch("hdrcal.state", function(value)
  if type(value) == "table" then
    snapshot = value
    render()
  end
end)

snapshot = noctalia.state.get("hdrcal.state") or snapshot
render()
