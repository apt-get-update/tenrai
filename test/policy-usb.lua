-- SPDX-FileCopyrightText: Copyright (c) 2026 misc-de
-- SPDX-License-Identifier: MIT
-- test/policy-usb.lua: sailfish/policy.lua's call routes with a USB headset or
-- DAC, on the PC (lua test/policy-usb.lua, from the repo root). WirePlumber's
-- Lua API is faked here, as far as the policy uses it: the droid card with its
-- routes, an ALSA USB card, a Bluetooth headset, the "tenrai" metadata and
-- the tenrai.call.usb-headset-mic setting. No PipeWire, no phone.

local failed, run = 0, 0

-- WirePlumber's API, faked --------------------------------------------------

local function glob (pattern, s)
  local p = "^" .. pattern:gsub ("[%.%-%+%?%(%)%[%]%^%$%%]", "%%%0"):gsub ("%*", ".*") .. "$"
  return s:find (p) ~= nil
end

local function matches (obj, constraints)
  for _, c in ipairs (constraints or {}) do
    local key, op, a, b = c[1], c[2], c[3], c[4]
    local v = obj.properties [key]
    if op == "=" and v ~= a then return false end
    if op == "#" and not (v and glob (a, v)) then return false end
    if op == "c" and v ~= a and v ~= b then return false end
  end
  return true
end

local objects = { device = {}, node = {}, metadata = {} }

local function om (kind)
  return {
    lookup = function (_, c)
      for _, o in ipairs (objects [kind]) do
        if matches (o, c) then return o end
      end
      return nil
    end,
    iterate = function (_, c)
      local i = 0
      return function ()
        repeat
          i = i + 1
          local o = objects [kind] [i]
          if o and matches (o, c) then return o end
        until o == nil
        return nil
      end
    end,
  }
end

local function params (list)
  return function (self, id)
    local i = 0
    local l = self [list] [id] or {}
    return function () i = i + 1; return l [i] end
  end
end

local function device (props, p)
  local d = { properties = props, params = p or {}, set = {} }
  d.iterate_params = params ("params")
  d.set_param = function (self, id, pod) self.set [id] = pod end
  return d
end

local events = {}
local settings = { ["tenrai.call.usb-headset-mic"] = false }
local hooks = {}

local env = setmetatable ({
  Log = { open_topic = function () return { info = function () end, warning = function () end } end },
  Plugin = { find = function ()
    return { call = function (_, what, kind, subject, data)
      if what == "get-object-manager" then return om (kind) end
      if what == "push-event" then table.insert (events, { kind, subject, data }) end
    end }
  end },
  Constraint = function (t) return t end,
  EventInterest = function (t) return t end,
  SimpleEventHook = function (t)
    return { register = function () hooks [t.name] = t end }
  end,
  Settings = {
    get_boolean = function (name) return settings [name] == true end,
    subscribe = function () end,
  },
  Json = {
    Object = function (t) return { to_string = function () return "{index:" .. t.index .. "}" end } end,
    Array = function () return { to_string = function () return "[]" end } end,
  },
  Properties = function () return {} end,
  Pod = { Object = function (t) return t end },
  Core = { timeout_add = function () return { destroy = function () end } end },
  require = function (name)
    if name == "linking-utils" then
      return { flags = {}, get_flags = function (self, id)
        self.flags [id] = self.flags [id] or {}
        return self.flags [id]
      end }
    end
    assert (name == "common-utils")
    return {
      parseParam = function (p, id) return p.id == id and p or nil end,
      arrayContains = function (a, v)
        for _, x in ipairs (a) do if x == v then return true end end
        return false
      end,
    }
  end,
}, { __index = _G })

local chunk = assert (loadfile ("sailfish/policy.lua", "t", env))
chunk ()

-- The phone -------------------------------------------------------------------

local ROUTES = { "output-speaker", "output-earpiece", "output-wired_headset",
  "output-wired_headphone", "output-bluetooth_sco", "output-usb_headset",
  "input-builtin_mic", "input-wired_headset", "input-bluetooth_sco_headset",
  "input-usb_headset" }

local function droid (without)
  local enum = {}
  for i, name in ipairs (ROUTES) do
    if name ~= without then
      table.insert (enum, { id = "EnumRoute", index = i, name = name,
        available = name:find ("wired") and "unknown" or "yes",
        devices = { name:find ("^output") and 0 or 1 }, profiles = { 1, 2, 3 } })
    end
  end
  return device ({ ["device.api"] = "droid-hal" }, {
    EnumRoute = enum,
    Profile = { { id = "Profile", index = 2, name = "voicecall" } },
  })
end

local function usbCard (mic)
  local enum = { { id = "EnumRoute", index = 0, name = "analog-output", direction = "Output" } }
  if mic then
    table.insert (enum, { id = "EnumRoute", index = 1, name = "analog-input-mic", direction = "Input" })
  end
  return device ({ ["device.api"] = "alsa", ["device.name"] = "alsa_card.usb-Generic_USB-C_Dongle-00" },
    { EnumRoute = enum })
end

local function hfp ()
  return device ({ ["device.api"] = "bluez5" },
    { EnumProfile = { { id = "EnumProfile", name = "headset-head-unit", available = "yes" } } })
end

local function meta (t)
  return { properties = { ["metadata.name"] = "tenrai" },
    find = function (_, _, key) return t [key] end,
    set = function () end }
end

-- state: mode, call.route, jack, the cards, the option
local function phone (s)
  objects.device = { droid (s.noUsbRoute and "output-usb_headset") }
  if s.usb ~= nil then table.insert (objects.device, usbCard (s.usb)) end
  if s.bt then table.insert (objects.device, hfp ()) end
  objects.metadata = { meta { ["call.route"] = s.route or "", jack = s.jack or "none" } }
  settings ["tenrai.call.usb-headset-mic"] = s.option == true
  env.mode = s.mode or "voip"
  env.usbHeld = nil  -- each case is a call of its own
  env.usbFailed = false
  objects.node = {}
end

local function say (what, ok, got)
  run = run + 1
  if ok then
    print ("ok    " .. what)
  else
    failed = failed + 1
    print ("FAIL  " .. what .. ": " .. tostring (got))
  end
end

-- A droid node (droid.lua's device.api) with spa-droid's droid.usb-call; its
-- notify::properties handlers are kept to fire by hand.
local function droidNode (usbCall)
  local n = { properties = { ["device.api"] = "droid-hal", ["node.name"] = "droid-sink",
    ["droid.usb-call"] = usbCall }, handlers = {} }
  n.connect = function (self, signal, f) self.handlers [signal] = f end
  return n
end

local function check (what, s, out, mic)
  run = run + 1
  phone (s)
  local o, m = env.wantedRoutes ()
  if o == out and m == mic then
    print ("ok    " .. what)
  else
    failed = failed + 1
    print (string.format ("FAIL  %s: %s, %s (want %s, %s)", what, tostring (o), tostring (m), out, mic))
  end
end

local USB, USB_MIC = "output-usb_headset", "input-usb_headset"
local EAR, MIC = "output-earpiece", "input-builtin_mic"

check ("no USB card: the earpiece, though the droid card lists output-usb_headset",
  {}, EAR, MIC)
check ("a USB dongle in an app's call: USB out, the phone's mic",
  { usb = true }, USB, MIC)
check ("tenrai.call.usb-headset-mic: USB out, the USB mic",
  { usb = true, option = true }, USB, USB_MIC)
check ("the option, but the card records nothing: the phone's mic",
  { usb = false, option = true }, USB, MIC)
check ("a cellular call, ohmd on the earpiece, a USB card: USB",
  { mode = "call", route = "earpieceforcall", usb = true }, USB, MIC)
check ("a cellular call, ohmd chose USB: USB",
  { mode = "call", route = "usbheadsetforcall", usb = true, option = true }, USB, USB_MIC)
check ("ohmd chose USB, but no card: the earpiece (UBports' bug)",
  { mode = "call", route = "usbheadsetforcall" }, EAR, MIC)
check ("the call screen's speaker wins over USB",
  { mode = "call", route = "ihfforcall", usb = true }, "output-speaker", MIC)
check ("ohmd chose the jack's headset: it wins over USB",
  { mode = "call", route = "headsetforcall", usb = true }, "output-wired_headset", "input-wired_headset")
check ("an app's call, Bluetooth and USB: Bluetooth",
  { usb = true, bt = true }, "output-bluetooth_sco", "input-bluetooth_sco_headset")
check ("an app's call, a jack headset and USB: the jack (Android's order)",
  { usb = true, jack = "headset" }, "output-wired_headset", "input-wired_headset")
check ("a droid card without the USB route: the earpiece",
  { usb = true, noUsbRoute = true }, EAR, MIC)

-- The HAL takes the card in a call: WirePlumber's ALSA device goes, the call stays.
check ("a call on USB", { mode = "call", route = "earpieceforcall", usb = true, option = true }, USB, USB_MIC)
table.remove (objects.device, 2)
run = run + 1
local o, m = env.wantedRoutes ()
if o == USB and m == USB_MIC then
  print ("ok    the card taken by the HAL: the call stays on USB, with its mic")
else
  failed = failed + 1
  print (string.format ("FAIL  the card taken by the HAL: %s, %s", tostring (o), tostring (m)))
end
-- The call ends: the policy's update clears what it held.
objects.metadata = { meta { call = "none" } }
env.update (true)
check ("the next call, no card: the earpiece", { mode = "call", route = "earpieceforcall" }, EAR, MIC)

-- spa-droid gives the USB card up in the call (droid.usb-call = "failed").
phone { mode = "call", route = "earpieceforcall", usb = true }
local node = droidNode ("waiting")
objects.node = { node }
hooks ["tenrai/watch-usb-call"].execute ({ get_subject = function () return node end })
o = env.wantedRoutes ()
say ("a call on USB, the handover still waiting: USB", o == USB, o)
events = {}
node.properties ["droid.usb-call"] = "failed"
node.handlers ["notify::properties"] (node)
say ("droid.usb-call = failed: the policy re-selects the routes",
  #events > 0 and events [#events] [1] == "select-routes", #events)
o, m = env.wantedRoutes ()
say ("failed mid-call: the earpiece and the phone's mic", o == EAR and m == MIC, o)
say ("failed mid-call: the card the HAL held is let go", env.usbHeld == nil, env.usbHeld)
-- spa-droid lets the route go: the node says "off", the card is still in.
node.properties ["droid.usb-call"] = "off"
events = {}
node.handlers ["notify::properties"] (node)
say ("droid.usb-call back to off: no re-selection of its own", #events == 0, #events)
o = env.wantedRoutes ()
say ("the same call, the card still in: no flip back to USB", o == EAR, o)
env.appOut = USB
o = env.wantedRoutes ()
env.appOut = nil
say ("the same call, an app asks for USB: still the earpiece", o == EAR, o)
-- The call ends; the next one may try the card again.
objects.metadata = { meta { call = "none" } }
env.update (true)
say ("the call over: the failure is forgotten", env.usbFailed == false, env.usbFailed)
objects.metadata = { meta { ["call.route"] = "earpieceforcall", jack = "none" } }
env.mode = "call"
o = env.wantedRoutes ()
say ("the next call, the card in: USB again", o == USB, o)

-- Failed, with a wired headset in the jack: the next route is the jack.
phone { mode = "voip", usb = true }
objects.node = { droidNode ("failed") }
o = env.wantedRoutes ()
say ("failed, nothing else: the earpiece", o == EAR, o)
objects.metadata = { meta { ["call.route"] = "", jack = "headset" } }
o = env.wantedRoutes ()
say ("failed, a headset in the jack: the jack", o == "output-wired_headset", o)
-- Outside a call a stale "failed" means nothing.
phone { mode = "normal", usb = true }
objects.node = { droidNode ("failed") }
say ("outside a call: the USB card is seen", env.usbState () ~= nil, env.usbState ())

-- An app that picks the USB port with nothing plugged in is not followed.
phone {}
env.appOut = USB
run = run + 1
o = env.wantedRoutes ()
env.appOut = nil
if o == EAR then
  print ("ok    an app's USB choice with no card: the earpiece")
else
  failed = failed + 1
  print ("FAIL  an app's USB choice with no card: " .. tostring (o))
end

-- The select-routes hook puts both USB routes on the card's two devices.
phone { usb = true, option = true }
local selected = {}
hooks ["tenrai/find-call-routes"].execute ({
  get_subject = function () return objects.device [1] end,
  get_data = function () return nil end,
  set_data = function (_, _, v) selected = v end,
})
run = run + 1
if selected ["0"] == "{index:6}" and selected ["1"] == "{index:10}" then
  print ("ok    select-routes: output-usb_headset and input-usb_headset on the card")
else
  failed = failed + 1
  print ("FAIL  select-routes: " .. tostring (selected ["0"]) .. ", " .. tostring (selected ["1"]))
end

-- A media stream pinned to droid-sink loses the pin (the role hook then picks
-- the media loopback, where the volume step is); calls, alarms and the role
-- loopbacks' own streams keep theirs.
local function unpin (props, target)
  local data = { target = { properties = { ["node.name"] = target } } }
  hooks ["tenrai/media-unpin"].execute ({
    get_subject = function () return { id = 7, properties = props } end,
    get_data = function (_, k) return data [k] end,
    set_data = function (_, k, v) data [k] = v end,
  })
  return data.target == nil
end
for _, c in ipairs {
  { "music pinned to droid-sink: through the media loopback",
    { ["media.role"] = "Music" }, "droid-sink", true },
  { "a call pinned to droid-sink keeps it", { ["media.role"] = "Communication" }, "droid-sink", false },
  { "an alarm pinned to droid-sink keeps it", { ["media.role"] = "Alarm" }, "droid-sink", false },
  { "a role loopback's stream keeps droid-sink",
    { ["media.role"] = "Multimedia", ["node.link-group"] = "x" }, "droid-sink", false },
  { "music pinned to the DAC keeps it", { ["media.role"] = "Music" }, "alsa_output.usb", false },
} do
  run = run + 1
  if unpin (c [2], c [3]) == c [4] then
    print ("ok    " .. c [1])
  else
    failed = failed + 1
    print ("FAIL  " .. c [1])
  end
end

print (string.format ("%d of %d passed", run - failed, run))
os.exit (failed == 0 and 0 or 1)
