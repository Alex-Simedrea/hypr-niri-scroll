-- Remember each app's last scrolling-layout column width using Hyprland's
-- native `scrolling_width` window rule (no timers, applied on frame 0).
-- Stored as class<TAB>fraction in ~/.local/state/omarchy/scrolling-widths.tsv.

local STATE_DIR = (os.getenv("XDG_STATE_HOME") or (os.getenv("HOME") .. "/.local/state")) .. "/omarchy"
local STATE_FILE = STATE_DIR .. "/scrolling-widths.tsv"
local RULE_PREFIX = "scrolling-memory-"

local MIN_FRAC = 0.15
local MAX_FRAC = 1.0
local DRIFT_EPS = 0.015

local saved_widths = {}
local live_widths = {}
local last_active_addr = nil

local function clamp(val, lo, hi)
  if val < lo then return lo end
  if val > hi then return hi end
  return val
end

local function regex_escape(s)
  return (s:gsub("([%.%+%-%*%?%[%]%^%$%(%)%{%}|\\])", "\\%1"))
end

local function rule_name(cls)
  return RULE_PREFIX .. cls:gsub("[^%w%-%._]", "_")
end

local function apply_rule(cls, frac)
  hl.window_rule({
    name = rule_name(cls),
    enabled = true,
    match = { class = "^" .. regex_escape(cls) .. "$" },
    scrolling_width = tonumber(string.format("%.3f", frac)),
  })
end

local function load_state()
  local f = io.open(STATE_FILE, "r")
  if not f then return end
  for line in f:lines() do
    local cls, frac_str = line:match("^([^\t]+)\t([%d%.]+)$")
    local frac = tonumber(frac_str)
    if cls and frac and frac >= MIN_FRAC and frac <= MAX_FRAC then
      saved_widths[cls] = frac
      apply_rule(cls, frac)
    end
  end
  f:close()
end

local function save_state()
  os.execute("mkdir -p " .. string.format("%q", STATE_DIR))
  local tmp = STATE_FILE .. ".tmp"
  local f = io.open(tmp, "w")
  if not f then return end
  local keys = {}
  for cls in pairs(saved_widths) do
    keys[#keys + 1] = cls
  end
  table.sort(keys)
  for _, cls in ipairs(keys) do
    f:write(string.format("%s\t%.3f\n", cls, saved_widths[cls]))
  end
  f:close()
  os.rename(tmp, STATE_FILE)
end

local function monitor_logical_width(mon)
  if not mon or not mon.width or not mon.scale or mon.scale <= 0 then
    return nil
  end
  local rotated = mon.transform and (mon.transform % 2 == 1)
  local px = rotated and mon.height or mon.width
  if not px or px <= 0 then return nil end
  return px / mon.scale
end

local function count_tiled_on_workspace(ws_id)
  local count = 0
  for _, w in ipairs(hl.get_windows({ mapped = true })) do
    if w.workspace and w.workspace.id == ws_id and not w.floating then
      count = count + 1
    end
  end
  return count
end

local function find_window_by_address(addr)
  if not addr then return nil end
  for _, w in ipairs(hl.get_windows({ mapped = true })) do
    if w.address == addr then
      return w
    end
  end
  return nil
end

local function measure_fraction(window)
  if not window or not window.class or window.class == "" then return nil end
  if window.floating or (window.fullscreen and window.fullscreen ~= 0) then return nil end
  local ws = window.workspace
  if not ws or ws.id < 1 or ws.tiled_layout ~= "scrolling" then return nil end
  if not window.size or not window.size.x or window.size.x <= 0 then return nil end

  local mon_w = monitor_logical_width(window.monitor)
  if not mon_w or mon_w <= 0 then return nil end

  local frac = clamp(window.size.x / mon_w, MIN_FRAC, MAX_FRAC)

  -- Ignore fullscreen_on_one_column stretching a lone window to ~100% width.
  if frac >= 0.95 and count_tiled_on_workspace(ws.id) <= 1 then
    return nil
  end

  return frac
end

local function record_window(window, persist)
  if not window or not window.class or window.class == "" then return end
  local addr = window.address

  local frac = measure_fraction(window)
  if frac then
    live_widths[addr] = { class = window.class, frac = frac }
  elseif persist and live_widths[addr] then
    frac = live_widths[addr].frac
  else
    return
  end

  local prev = saved_widths[window.class]
  if not prev or math.abs(prev - frac) >= DRIFT_EPS then
    saved_widths[window.class] = frac
    apply_rule(window.class, frac)
    if persist then
      save_state()
    end
  end
end

load_state()

-- Snapshot the previously active window whenever focus moves (captures manual resizes).
hl.on("window.active", function(window)
  if last_active_addr and (not window or last_active_addr ~= window.address) then
    local prev = find_window_by_address(last_active_addr)
    if prev then
      record_window(prev, true)
    end
  end
  last_active_addr = window and window.address or nil
  if window then
    record_window(window, false)
  end
end)

-- Save the final width when a window closes.
hl.on("window.destroy", function(window)
  if not window then return end
  record_window(window, true)
  live_widths[window.address] = nil
  if last_active_addr == window.address then
    last_active_addr = nil
  end
end)
