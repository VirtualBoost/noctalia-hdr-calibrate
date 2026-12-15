--!nonstrict
-- HDR Calibration service - the only entry that runs commands.
--
-- A test: force `hdr = "on"` on the output and send the monitor's own EDID
-- luminance as the HDR metadata, as runtime overrides; start the pattern helper,
-- then restore every override. On Enter the result goes into Umbriel's config file, which Umbriel
-- reloads by itself. The file is validated after the edit and put back on error.

-- hdr_max_average_luminance has no test: an OLED's power limiter dims the whole
-- frame evenly, so a full-screen pattern only finds the same clip point as the
-- peak test.
local TESTS = {
  peak = { key = "hdr_max_luminance", edid = "max", start = 100 },
  black = { key = "hdr_min_luminance", edid = "min", start = 0 },
}
-- During a test the metadata is the monitor's own EDID claim, not the configured
-- value. A monitor that tone-maps toward the metadata then has nothing to
-- compress, so it clips at its real limit. A stale saved value (from another
-- monitor mode, say) or a lifted 10000 would make it roll off instead, and the
-- square would only fade.
local EDID_METADATA = {
  { key = "hdr_max_luminance", field = "max", min = 1, max = 10000, decimals = 0 },
  { key = "hdr_max_average_luminance", field = "max_average", min = 1, max = 10000, decimals = 0 },
  { key = "hdr_min_luminance", field = "min", min = 0, max = 6.5535, decimals = 4 },
}
local COMMENT = "# measured with HDR Calibration"
local TIMEOUT_MS = 8000

local state = { available = false, outputs = {}, running = nil, message = nil, error = nil }
-- Overrides this service set, newest last: { key, previous = { value, override }? }.
local applied = {}
local refreshToken = 0

local function tr(key, subst)
  return noctalia.tr(key, subst)
end

local function publish()
  noctalia.state.set("hdrcal.state", state)
end

-- The helper ships as C source in native/ and is built into bin/. The setting
-- only matters for running some other build of it.
local function customHelper()
  local helper = noctalia.getConfig("helper_command")
  if type(helper) == "string" and noctalia.string.trim(helper) ~= "" then
    return noctalia.string.trim(helper)
  end
  return nil
end

local function helperPath()
  local helper = customHelper()
  if helper == nil then
    return (noctalia.pluginDir() or ".") .. "/bin/umbriel-hdr-pattern"
  end
  -- A bare name the session's PATH does not know (it rarely has ~/.local/bin)
  -- falls back to a user install.
  if not string.find(helper, "/") and not noctalia.commandExists(helper) then
    local local_ = noctalia.expandPath("~/.local/bin/" .. helper)
    if noctalia.fileExists(local_) then
      return local_
    end
  end
  return noctalia.expandPath(helper)
end

local function configPath()
  local path = noctalia.getConfig("config_path")
  if type(path) ~= "string" or path == "" then
    path = "~/.config/umbriel/config.toml"
  end
  return noctalia.expandPath(path)
end

local function shellQuote(text)
  return "'" .. (string.gsub(text, "'", "'\\''")) .. "'"
end

local function outputKey(configName, key)
  return `output."{configName}".{key}`
end

local function formatValue(test, value)
  if test == "black" then
    return string.format("%.4f", value)
  end
  return string.format("%d", math.floor(value + 0.5))
end

-- A JSON value from `config get` back into TOML for `config set`.
local function toToml(value)
  if type(value) == "string" then
    return '"' .. value .. '"'
  end
  return tostring(value)
end

local function findOutput(connector)
  for _, output in ipairs(state.outputs) do
    if output.connector == connector then
      return output
    end
  end
  return nil
end

-- ---- Outputs ----------------------------------------------------------------

-- Runs `make -C native` once per service start. make rebuilds only when the
-- source is newer than bin/, so this is quick and picks up plugin updates.
local helperBuilt = false
local buildWaiters = nil

local function ensureHelper(onDone)
  if helperBuilt or customHelper() ~= nil then
    onDone(true)
    return
  end
  if buildWaiters ~= nil then
    table.insert(buildWaiters, onDone)
    return
  end
  buildWaiters = { onDone }
  local function finish(ok)
    helperBuilt = ok
    local waiters = buildWaiters
    buildWaiters = nil
    for _, waiter in ipairs(waiters) do
      waiter(ok)
    end
  end
  local native = (noctalia.pluginDir() or ".") .. "/native"
  local started = noctalia.runAsync({ "make", "-C", native }, function(result)
    if result.exitCode == 0 then
      finish(true)
      return
    end
    local output = (result.stderr ~= nil and result.stderr ~= "") and result.stderr or (result.stdout or "")
    noctalia.log("hdr-calibrate: building the pattern helper failed: " .. output)
    local lastLine = string.match(noctalia.string.trim(output), "([^\n]*)$") or ""
    state.error = tr("error.build_failed", { message = lastLine })
    finish(false)
  end, 60000)
  if not started then
    state.error = tr("error.build_failed", { message = "make" })
    finish(false)
  end
end

local refreshOutputs

local function refresh()
  ensureHelper(function(ok)
    if ok then
      refreshOutputs()
    else
      publish()
    end
  end)
end

function refreshOutputs()
  refreshToken += 1
  local token = refreshToken
  noctalia.runAsync({ "umbriel", "outputs", "--json" }, function(result)
    if token ~= refreshToken then
      return
    end
    local list = result.exitCode == 0 and noctalia.json.decode(result.stdout) or nil
    if type(list) ~= "table" then
      state.available = false
      state.error = tr("error.no_umbriel")
      publish()
      return
    end

    local outputs = {}
    local pending = 0
    local function settle()
      pending -= 1
      if pending == 0 and token == refreshToken then
        state.outputs = outputs
        state.available = true
        publish()
      end
    end

    for _, item in ipairs(list) do
      if item.enabled ~= false and type(item.name) == "string" then
        local output = {
          connector = item.name,
          configName = item.config_name or item.name,
          label = `{item.model or item.name} ({item.name})`,
          hdrActive = item.hdr_active == true,
          hdrMode = nil,
          values = {},
          edid = nil,
          hdrCapable = false,
        }
        table.insert(outputs, output)
        pending += 2

        noctalia.runAsync({ helperPath(), "--edid", item.name }, function(edid)
          if edid.exitCode == 127 then
            state.error = tr("error.no_helper", { helper = helperPath() })
          elseif edid.exitCode == 0 then
            local parsed = noctalia.json.decode(edid.stdout)
            if type(parsed) == "table" then
              output.edid = parsed
              output.hdrCapable = parsed.pq == true
            end
          end
          settle()
        end, TIMEOUT_MS)

        noctalia.runAsync({ "umbriel", "config", "get", "--json", `output."{output.configName}"` }, function(config)
          local parsed = config.exitCode == 0 and noctalia.json.decode(config.stdout) or nil
          local table_ = type(parsed) == "table" and parsed.value or nil
          if type(table_) == "table" then
            output.hdrMode = table_.hdr
            for test, spec in pairs(TESTS) do
              if type(table_[spec.key]) == "number" then
                output.values[test] = table_[spec.key]
              end
            end
          end
          settle()
        end, TIMEOUT_MS)
      end
    end
    if pending == 0 then
      state.outputs = outputs
      state.available = true
      publish()
    end
  end, TIMEOUT_MS)
end

-- ---- Runtime overrides --------------------------------------------------------

local function setOverrides(pairs_, onDone)
  local index = 0
  local function step()
    index += 1
    local entry = pairs_[index]
    if entry == nil then
      onDone(true)
      return
    end
    noctalia.runAsync({ "umbriel", "config", "get", "--json", entry.key }, function(current)
      local previous = current.exitCode == 0 and noctalia.json.decode(current.stdout) or nil
      noctalia.runAsync({ "umbriel", "config", "set", entry.key, entry.value }, function(result)
        if result.exitCode ~= 0 then
          onDone(false, noctalia.string.trim(result.stderr .. result.stdout))
          return
        end
        table.insert(applied, { key = entry.key, previous = type(previous) == "table" and previous or nil })
        step()
      end, TIMEOUT_MS)
    end, TIMEOUT_MS)
  end
  step()
end

-- Undo this service's overrides, newest first. A key that already had an
-- override gets that value back; any other key returns to the file's value.
local function restoreOverrides(onDone)
  local function step()
    local entry = table.remove(applied)
    if entry == nil then
      if onDone ~= nil then
        onDone()
      end
      return
    end
    local argv = { "umbriel", "config", "unset", entry.key }
    if entry.previous ~= nil and entry.previous.override == true then
      argv = { "umbriel", "config", "set", entry.key, toToml(entry.previous.value) }
    end
    noctalia.runAsync(argv, function(_result)
      step()
    end, TIMEOUT_MS)
  end
  step()
end

-- ---- Config file --------------------------------------------------------------

local function splitLines(text)
  local lines = {}
  if text ~= "" and string.sub(text, -1) ~= "\n" then
    text ..= "\n"
  end
  for line in string.gmatch(text, "(.-)\n") do
    table.insert(lines, line)
  end
  return lines
end

local function isHeader(line)
  return string.match(line, "^%s*%[") ~= nil
end

local function isOutputHeader(line, configName)
  local bare = noctalia.string.trim((string.gsub(line, "%s+#.*$", "")))
  return bare == `[output."{configName}"]` or bare == `[output.'{configName}']`
end

-- Returns the header index and the index one past the section's last line.
local function findSection(lines, configName)
  for index, line in ipairs(lines) do
    if isOutputHeader(line, configName) then
      local stop = index + 1
      while stop <= #lines and not isHeader(lines[stop]) do
        stop += 1
      end
      return index, stop
    end
  end
  return nil, nil
end

local function keyPattern(key)
  return "^%s*" .. key .. "%s*="
end

-- Sets `key = value` in the output's table, adding the table or the key as needed.
local function setOutputKey(text, configName, key, value)
  local lines = splitLines(text)
  local line = `{key} = {value} {COMMENT}`
  local header, stop = findSection(lines, configName)
  if header == nil then
    if #lines > 0 and lines[#lines] ~= "" then
      table.insert(lines, "")
    end
    table.insert(lines, `[output."{configName}"]`)
    table.insert(lines, line)
    return table.concat(lines, "\n") .. "\n"
  end

  for index = header + 1, stop - 1 do
    if string.match(lines[index], keyPattern(key)) then
      local indent = string.match(lines[index], "^(%s*)") or ""
      lines[index] = indent .. line
      return table.concat(lines, "\n") .. "\n"
    end
  end

  -- After the last hdr_* key, else after the last key line: never after a comment,
  -- which may introduce the next table, and never into the blank lines before it.
  local insertAt = header + 1
  local afterHdrKey = nil
  for index = header + 1, stop - 1 do
    local trimmed = noctalia.string.trim(lines[index])
    if trimmed ~= "" and string.sub(trimmed, 1, 1) ~= "#" then
      insertAt = index + 1
      if string.match(lines[index], "^%s*hdr_") then
        afterHdrKey = index + 1
      end
    end
  end
  insertAt = afterHdrKey or insertAt
  table.insert(lines, insertAt, line)
  return table.concat(lines, "\n") .. "\n"
end

local function removeOutputKey(text, configName, key)
  local lines = splitLines(text)
  local header, stop = findSection(lines, configName)
  if header == nil then
    return text, false
  end
  for index = header + 1, stop - 1 do
    if string.match(lines[index], keyPattern(key)) then
      table.remove(lines, index)
      return table.concat(lines, "\n") .. "\n", true
    end
  end
  return text, false
end

-- Writes `newText`, keeps the old file as <path>.hdrcal.bak, and puts it back
-- if Umbriel rejects the result.
-- Umbriel reloads the file 150 ms after it changes, so a refresh straight after a
-- write still reads the old values. Show the written value at once, then confirm
-- with a refresh once the reload has happened.
local function refreshAfterReload(output, test, value)
  -- A refresh during the test (HDR modesets) may have replaced the output table.
  local current = findOutput(output.connector) or output
  current.values[test] = value
  publish()
  noctalia.runAsync({ "sleep", "0.5" }, function(_result)
    refresh()
  end, TIMEOUT_MS)
end

local function writeConfig(path, oldText, newText, onDone)
  noctalia.writeFile(path .. ".hdrcal.bak", oldText)
  local ok, err = noctalia.writeFile(path, newText)
  if not ok then
    onDone(false, err)
    return
  end
  noctalia.runAsync({ "umbriel", "config", "validate", "--json" }, function(result)
    local report = noctalia.json.decode(result.stdout)
    if type(report) == "table" and report.valid == false then
      noctalia.writeFile(path, oldText)
      local message = ""
      if type(report.diagnostics) == "table" and report.diagnostics[1] ~= nil then
        message = tostring(report.diagnostics[1].message)
      end
      onDone(false, tr("error.invalid_config", { message = message }))
      return
    end
    onDone(true)
  end, TIMEOUT_MS)
end

local function saveValue(output, test, value)
  local spec = TESTS[test]
  local path = configPath()
  local text, err = noctalia.readFile(path)
  if text == nil then
    state.error = tr("error.read_config", { path = path, message = tostring(err) })
    publish()
    return
  end
  local formatted = formatValue(test, value)
  writeConfig(path, text, setOutputKey(text, output.configName, spec.key, formatted), function(ok, message)
    if ok then
      state.message = tr("message.saved", { output = output.label, key = spec.key, value = formatted })
      noctalia.notify(tr("title"), state.message)
      refreshAfterReload(output, test, tonumber(formatted))
    else
      state.error = message
      noctalia.notifyError(tr("title"), message)
      refresh()
    end
  end)
end

local function resetValue(output, test)
  local spec = TESTS[test]
  local path = configPath()
  local text = noctalia.readFile(path)
  if text == nil then
    return
  end
  local newText, removed = removeOutputKey(text, output.configName, spec.key)
  if not removed then
    state.message = tr("message.not_in_file", { key = spec.key })
    publish()
    return
  end
  writeConfig(path, text, newText, function(ok, message)
    if ok then
      state.message = tr("message.reset", { output = output.label, key = spec.key })
      refreshAfterReload(output, test, nil)
    else
      state.error = message
      refresh()
    end
  end)
end

-- ---- Tests ------------------------------------------------------------------

local function endTest(onRestored)
  restoreOverrides(function()
    state.running = nil
    if onRestored ~= nil then
      onRestored()
    end
    publish()
  end)
end

local function fail(message)
  state.error = message
  noctalia.notifyError(tr("title"), message)
  endTest(nil)
end

local function launchHelper(output, test)
  local spec = TESTS[test]
  -- Always start low and work upward, so the old value cannot anchor the
  -- judgement: the square is plainly visible at first and you raise the value
  -- until it disappears (black level: until it first shows).
  local start = spec.start

  local command = table.concat({
    shellQuote(helperPath()),
    "--output", shellQuote(output.connector),
    "--test", test,
    "--value", formatValue(test, start),
    "--title", shellQuote(tr("pattern." .. test .. "_title")),
    "--goal", shellQuote(tr("pattern." .. test .. "_goal")),
    "--keys", shellQuote(tr("pattern." .. test .. "_keys")),
    "--unit", shellQuote(tr("pattern.unit")),
  }, " ")

  local started = noctalia.runStream(command, function(line)
    if state.running == nil then
      return
    end
    local word, rest = string.match(line, "^(%S+)%s*(.*)$")
    if word == "ready" then
      state.running.phase = "running"
      publish()
    elseif word == "value" then
      state.running.value = tonumber(rest)
      publish()
    elseif word == "result" then
      local value = tonumber(rest)
      endTest(function()
        if value ~= nil then
          saveValue(output, test, value)
        end
      end)
    elseif word == "cancel" then
      state.message = tr("message.cancelled")
      endTest(nil)
    elseif word == "error" then
      fail(rest)
    end
  end)
  if not started then
    fail(tr("error.no_helper", { helper = helperPath() }))
  end
end

local function startTest(request)
  if state.running ~= nil or TESTS[request.test] == nil then
    return
  end
  local output = findOutput(request.connector)
  if output == nil then
    return
  end

  state.running = { connector = output.connector, test = request.test, phase = "preparing", value = nil }
  state.message = nil
  state.error = nil
  publish()

  local overrides = { { key = outputKey(output.configName, "hdr"), value = '"on"' } }
  local edid = type(output.edid) == "table" and output.edid or {}
  for _, meta in ipairs(EDID_METADATA) do
    local value = edid[meta.field]
    if type(value) == "number" and value >= meta.min and value <= meta.max then
      table.insert(overrides, {
        key = outputKey(output.configName, meta.key),
        value = string.format("%." .. meta.decimals .. "f", value),
      })
    end
  end

  setOverrides(overrides, function(ok, message)
    if not ok then
      fail(tr("error.override", { message = message or "" }))
      return
    end
    -- Switching to HDR is a modeset; let the monitor settle before the pattern appears.
    noctalia.runAsync({ "sleep", "2" }, function(_result)
      launchHelper(output, request.test)
    end, TIMEOUT_MS)
  end)
end

-- ---- Wiring -------------------------------------------------------------------

noctalia.state.watch("hdrcal.request", function(request)
  if type(request) ~= "table" then
    return
  end
  if request.action == "refresh" then
    state.message = nil
    state.error = nil
    refresh()
  elseif request.action == "test" then
    startTest(request)
  elseif request.action == "reset" and state.running == nil then
    local output = findOutput(request.connector)
    if output ~= nil and TESTS[request.test] ~= nil then
      resetValue(output, request.test)
    end
  end
end)

function onOutputsChanged()
  if state.running == nil then
    refresh()
  end
end

function onConfigChanged()
  refresh()
end

-- A reload or shutdown mid-test must not leave HDR forced on.
function onExit(_signal, _reason)
  for index = #applied, 1, -1 do
    local entry = applied[index]
    if entry.previous ~= nil and entry.previous.override == true then
      noctalia.runAsync({ "umbriel", "config", "set", entry.key, toToml(entry.previous.value) })
    else
      noctalia.runAsync({ "umbriel", "config", "unset", entry.key })
    end
  end
  applied = {}
end

if noctalia.compositor.name() == "umbriel" then
  refresh()
else
  state.error = tr("error.no_umbriel")
  publish()
end
