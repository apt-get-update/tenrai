-- SPDX-FileCopyrightText: Copyright (c) 2026 misc-de
-- SPDX-License-Identifier: MIT
-- Tenrai's call policy for WirePlumber: the HAL mode and the routes of the
-- phone's sound card, and the headset's call link.
--
-- It works in WirePlumber's own events, as its find-voice-call-profile.lua
-- does for ModemManager: a hook on "select-profile" picks the card profile
-- (the profile is the HAL mode, see droid.lua), a hook on "select-routes"
-- picks earpiece, speaker or headset, and both are pushed again when the
-- state changes.
--
-- The state:
--   call:  a cellular call, from oFono through ohmd. module-sailfish writes it
--          into the "tenrai" metadata ("call" = cellular|none), with the
--          route the call screen chose ("call.route" = ohmd's device).
--   voip:  a running stream with a call role (Communication, Phone): an app's
--          call. The roles come from the apps, or from pipewire-pulse's
--          stream.rules for Sailfish's own services. An App Support call keeps
--          the HAL in NORMAL (see appSupportCall); a native call uses its
--          communication mode.
--   alert: a running ringtone, alarm or emergency stream: on the speaker.
--   jack:  what is in the jack ("jack" = headset|headphone|none, module-sailfish).
--   usb:   a USB sound card (WirePlumber's ALSA device, see usbCard).
-- The result goes back into the metadata as "mode" (call|voip|normal): the
-- module picks the volume steps by it.
--
-- One option, a WirePlumber setting (40-tenrai.conf, wireplumber.settings.schema):
--   tenrai.call.usb-headset-mic  a call on a USB headset takes its microphone,
--                                not the phone's (default false)

cutils = require ("common-utils")
lutils = require ("linking-utils")
log = Log.open_topic ("s-tenrai")

CALL_ROLES = { Communication = true, Phone = true, voip = true }
ALERT_ROLES = { Ringtone = true, Alarm = true, alarm = true, Emergency = true }

-- Routes, by the names the droid card gives them (PulseAudio's).
SPEAKER, EARPIECE = "output-speaker", "output-earpiece"
HEADSET, HEADPHONE = "output-wired_headset", "output-wired_headphone"
SCO, SCO_MIC = "output-bluetooth_sco", "input-bluetooth_sco_headset"
MIC, HEADSET_MIC = "input-builtin_mic", "input-wired_headset"
USB, USB_MIC = "output-usb_headset", "input-usb_headset"

HFP = "headset-head-unit"
A2DP = "a2dp-sink"

mode = "normal"
alert = false

function source ()
  return Plugin.find ("standard-event-source")
end

function om (kind)
  return source ():call ("get-object-manager", kind)
end

function metadata ()
  return om ("metadata"):lookup { Constraint { "metadata.name", "=", "tenrai" } }
end

function meta (key)
  local m = metadata ()
  return m and m:find (0, key) or nil
end

function droidCard ()
  return om ("device"):lookup { Constraint { "device.api", "=", "droid-hal" } }
end

-- A Bluetooth headset that can carry a call.
function hfpCard ()
  for dev in om ("device"):iterate { Constraint { "device.api", "=", "bluez5" } } do
    for p in dev:iterate_params ("EnumProfile") do
      local profile = cutils.parseParam (p, "EnumProfile")
      if profile and profile.name == HFP and profile.available ~= "no" then
        return dev
      end
    end
  end
  return nil
end

-- A USB headset or DAC. 40-tenrai.conf turns every ALSA card off but the USB
-- ones, so it is an ALSA device named alsa_card.usb-*. The droid card cannot
-- tell: spa-droid reports its USB routes available, plugged in or not (only
-- the wired ones are "no", droid-device.c), and a call routed to USB by the
-- route alone goes where nothing is plugged in (UBports' regression).
function usbCard ()
  return om ("device"):lookup {
    Constraint { "device.api", "=", "alsa" },
    Constraint { "device.name", "#", "alsa_card.usb-*" },
  }
end

-- In a call on USB the HAL plays to the card itself: spa-droid takes it from
-- WirePlumber (the D-Bus device reservation), and alsa.lua destroys the
-- device for that time. The card is still there, so the call keeps it until
-- it ends; what it had is kept here: { mic = it records }.
usbHeld = nil

-- spa-droid gave the call's USB card up (droid.usb-call = "failed" on a droid
-- node, droid-pcm.c usb_call_state): the reservation or the PCM handover
-- timed out, or the card was unplugged in the call. It holds a USB route back
-- until the handover is done, so a call left on USB would be silent. The call
-- never takes USB again; the next one may. The node shows "failed" only until
-- its route moves away ("off" then), hence the latch.
usbFailed = false

function usbCallFailed ()
  if not usbFailed and om ("node"):lookup {
    Constraint { "device.api", "=", "droid-hal" },
    Constraint { "droid.usb-call", "=", "failed" },
  } then
    log:warning ("tenrai: the USB card failed in this call, off USB until it ends")
    usbFailed = true
  end
  return usbFailed
end

-- The USB card as a call sees it, or nil. A dongle shows a capture whether
-- its plug has a microphone or not, so "mic" only says that it could have
-- one: the call takes the phone's mic unless tenrai.call.usb-headset-mic.
function usbState ()
  if mode ~= "normal" and usbCallFailed () then
    usbHeld = nil
    return nil
  end
  local card = usbCard ()
  if not card then
    return mode ~= "normal" and usbHeld or nil
  end
  local mic = false
  for p in card:iterate_params ("EnumRoute") do
    local route = cutils.parseParam (p, "EnumRoute")
    if route and route.direction == "Input" then
      mic = true
    end
  end
  return { mic = mic }
end

function usbMic (usb)
  return (usb and usb.mic and Settings.get_boolean ("tenrai.call.usb-headset-mic"))
      and USB_MIC or MIC
end

-- Is a stream with one of these roles running?
function running (roles)
  for node in om ("node"):iterate { Constraint { "media.class", "#", "Stream/*/Audio" } } do
    local role = node.properties ["media.role"]
    if role and roles [role] and node:get_state () == "running" then
      return true
    end
  end
  return false
end

-- Is there a stream with one of these roles, running or not? A call lasts as
-- long as its streams: they stop for a moment whenever the mode or the route
-- reopens the HAL's streams, and a call that ended there would flip the mode
-- back and forth (seen: voip, normal, voip... every 2 s, and the headset's
-- link dropped each time).
function present (roles)
  for node in om ("node"):iterate { Constraint { "media.class", "#", "Stream/*/Audio" } } do
    local role = node.properties ["media.role"]
    if role and roles [role] then
      return true
    end
  end
  return false
end

-- An App Support call (an Android app's call through the appsupportaudio
-- bridge): its voice capture is named record-voice (or voice), the downlink
-- stays music. The HAL must keep NORMAL ("default") for it, as 0.2.4 did, so
-- Android opens the media downlink the bridge carries to SCO; in the HAL's
-- communication mode Android routes that downlink to a voice path the bridge
-- does not open, and the call is silent. A native app's call (rustrx, xmatic)
-- keeps communication, for the HAL's echo cancellation.
APP_SUPPORT_VOICE = { ["record-voice"] = true, voice = true }
function appSupportCall ()
  local app, native = false, false
  for node in om ("node"):iterate { Constraint { "media.class", "#", "Stream/*/Audio" } } do
    local p = node.properties
    local role = p ["media.role"]
    if role and CALL_ROLES [role] then
      if p ["application.process.binary"] == "appsupportaudio" and
          APP_SUPPORT_VOICE [p ["media.name"]] then
        app = true
      else
        native = true
      end
    end
  end
  return app and not native
end

-- The call's route: in a cellular call the one the call screen chose (ohmd's
-- device: "ihfforcall", "bthfpforcall", "usbheadsetforcall", ...); in an app's
-- call, or when ohmd only has the earpiece while a USB card is in: a Bluetooth
-- headset, the jack, a USB headset or DAC, the earpiece.
-- That order is Android's fixed one (Engine.cpp, STRATEGY_PHONE: SCO when
-- forced, then wired, then USB, then the earpiece); USB is taken only when
-- the card is really there and the droid card has the route.
function callRoutes ()
  local chosen = mode == "call" and meta ("call.route") or ""
  local jack = meta ("jack") or "none"
  local usb = available (USB) and usbState () or nil
  local open = chosen == ""

  if chosen:find ("^ihf") then
    return SPEAKER, MIC
  elseif chosen:find ("^bt") or (open and hfpCard ()) then
    return SCO, SCO_MIC
  elseif chosen:find ("^headset") or (open and jack == "headset") then
    return HEADSET, HEADSET_MIC
  elseif chosen:find ("^headphone") or chosen:find ("^lineout") or
      (open and jack == "headphone") then
    return HEADPHONE, MIC
  elseif usb and (open or chosen:find ("^usb") or chosen:find ("^earpiece")) then
    return USB, usbMic (usb)
  end
  return EARPIECE, MIC
end

-- Outside a call: the jack's, but a ringtone or an alarm on the speaker, as
-- Jolla does on this phone (its "headset and speaker" route is the speaker).
function mediaRoutes ()
  local jack = meta ("jack") or "none"

  if alert then
    return SPEAKER, jack == "headset" and HEADSET_MIC or MIC
  elseif jack == "headset" then
    return HEADSET, HEADSET_MIC
  elseif jack == "headphone" then
    return HEADPHONE, MIC
  end
  return SPEAKER, MIC
end

-- The route an app chose in its call (its speaker or microphone button: a
-- port set through pipewire-pulse), as Android's setCommunicationDevice: it
-- wins until the call ends, while the card has it.
appOut, appMic = nil, nil
-- The routes this policy last selected: a Route that differs from them was
-- set by someone else.
lastOut, lastMic = nil, nil

-- The card has no jack detection (droid-device.c says "unknown" for its wired
-- routes): for them the jack decides.
WIRED = { [HEADSET] = true, [HEADPHONE] = true, [HEADSET_MIC] = true }

function available (name)
  if WIRED [name] and (meta ("jack") or "none") == "none" then
    return false
  end
  local card = droidCard ()
  if card then
    for p in card:iterate_params ("EnumRoute") do
      local route = cutils.parseParam (p, "EnumRoute")
      if route and route.name == name then
        return route.available ~= "no"
      end
    end
  end
  return false
end

-- The microphone that goes with an output the app chose.
function micFor (out)
  return (out == SCO and SCO_MIC) or (out == HEADSET and HEADSET_MIC) or
      (out == USB and usbMic (usbState ())) or MIC
end

function wantedRoutes ()
  if mode == "normal" then
    return mediaRoutes ()
  end
  local out, mic = callRoutes ()
  if mode == "voip" then
    if appOut and available (appOut) and (appOut ~= USB or usbState ()) then
      out, mic = appOut, micFor (appOut)
    end
    if appMic and available (appMic) and (appMic ~= USB_MIC or usbState ()) then
      mic = appMic
    end
  end
  if out == USB then
    usbHeld = usbState ()
  end
  return out, mic
end

function wantedProfile (dev)
  local api = dev.properties ["device.api"]
  if api == "droid-hal" then
    if mode == "call" then
      return "voicecall"
    elseif mode == "voip" and not appSupportCall () then
      return "communication"
    end
    return "default"
  elseif api == "bluez5" then
    local out = wantedRoutes ()
    return (mode ~= "normal" and out == SCO) and HFP or A2DP
  end
  return nil
end

function currentProfile (dev)
  local profile = nil
  for p in dev:iterate_params ("Profile") do
    profile = cutils.parseParam (p, "Profile")
  end
  return profile
end

-- The call link to the headset: the HAL carries the voice, PipeWire only
-- holds the link (WirePlumber's SCO offload, bluez5.hw-offload-sco).
function holdSco ()
  local want = mode ~= "normal" and (wantedRoutes ()) == SCO
  local dev = hfpCard ()
  if not dev then
    return
  end
  local profile = currentProfile (dev)
  if want and not (profile and profile.name == HFP) then
    return  -- the HFP nodes come with the profile; holdSco runs again then
  end
  dev:set_param ("Props", Pod.Object {
    "Spa:Pod:Object:Param:Props", "Props", bluetoothOffloadActive = want
  })
end

-- Push the policy again: the profiles, then the routes of the current one.
function reselect ()
  local src = source ()
  for dev in om ("device"):iterate () do
    local api = dev.properties ["device.api"]
    if api == "droid-hal" or api == "bluez5" then
      src:call ("push-event", "select-profile", dev, nil)
    end
  end

  local card = droidCard ()
  local profile = card and currentProfile (card)
  if profile then
    local ids = {}
    local seen = {}
    for p in card:iterate_params ("EnumRoute") do
      local route = cutils.parseParam (p, "EnumRoute")
      if route and (route.profiles == nil or cutils.arrayContains (route.profiles, profile.index)) then
        for _, id in ipairs (route.devices or {}) do
          if not seen [id] then
            seen [id] = true
            table.insert (ids, id)
          end
        end
      end
    end
    src:call ("push-event", "select-routes", card, {
      ["profile.changed"] = false,
      ["profile.name"] = profile.name,
      ["profile.active-device-ids"] = Json.Array (ids):to_string (),
    })
  end
  holdSco ()
end

-- Leaving an app's call waits: its streams may go and come back while the
-- HAL's streams reopen. The call ends when none has come back in 2 s.
LEAVE_MS = 2000
leaving = nil

function update (settled)
  local call = meta ("call") == "cellular"
  local new_mode = (call and "call") or (present (CALL_ROLES) and "voip") or "normal"
  local new_alert = running (ALERT_ROLES)

  if mode == "voip" and new_mode == "normal" and not settled then
    if not leaving then
      leaving = Core.timeout_add (LEAVE_MS, function ()
        leaving = nil
        update (true)
        return false
      end)
    end
    new_mode = "voip"
  elseif leaving and new_mode ~= "normal" then
    leaving:destroy ()
    leaving = nil
  end

  if new_mode == mode and new_alert == alert then
    return
  end
  log:info (string.format ("tenrai: %s%s", new_mode, new_alert and ", alert" or ""))
  if new_mode ~= mode then
    appOut, appMic = nil, nil  -- an app's choice lasts its call
  end
  if new_mode == "normal" then
    usbHeld = nil              -- the HAL gives the USB card back
    usbFailed = false          -- and the next call may try it again
  end
  mode, alert = new_mode, new_alert
  local m = metadata ()
  if m then
    m:set (0, "mode", "Spa:String", mode)
  end
  reselect ()
end

SimpleEventHook {
  name = "tenrai/find-call-profile",
  before = "device/find-stored-profile",
  interests = {
    EventInterest { Constraint { "event.type", "=", "select-profile" } },
  },
  execute = function (event)
    if event:get_data ("selected-profile") then
      return
    end
    local dev = event:get_subject ()
    local name = wantedProfile (dev)
    if not name then
      return
    end
    for p in dev:iterate_params ("EnumProfile") do
      local profile = cutils.parseParam (p, "EnumProfile")
      if profile and profile.name == name and profile.available ~= "no" then
        log:info (dev, "tenrai: profile " .. name)
        event:set_data ("selected-profile", profile)
        return
      end
    end
  end
}:register ()

-- An app in a call sets a port (pipewire-pulse sets the Route with save =
-- true; WirePlumber's own routes have save = false): keep its choice. A
-- volume change on the route is saved too, but on the route already there.
function readAppRoutes (dev)
  if mode ~= "voip" then
    return false
  end
  local changed = false
  for p in dev:iterate_params ("Route") do
    local route = cutils.parseParam (p, "Route")
    local name = route and route.save and route.name
    if name == EARPIECE and lastOut ~= EARPIECE then
      -- "Speaker off": xmatic sets it in every call, a headset on or not.
      -- Where the call is then, callRoutes knows.
      appOut, changed = nil, true
    elseif name and name:find ("^output%-") and name ~= lastOut and name ~= appOut then
      appOut, changed = name, true
    elseif name and name:find ("^input%-") and name ~= lastMic and name ~= appMic then
      appMic, changed = name, true
    end
  end
  if changed then
    log:info (string.format ("tenrai: the app's route %s, %s", appOut, appMic))
  end
  return changed
end

-- Before WirePlumber's stored and best routes: they pick by availability, a
-- phone picks by what is going on.
SimpleEventHook {
  name = "tenrai/find-call-routes",
  before = "device/find-stored-routes",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-routes" },
      Constraint { "device.api", "=", "droid-hal" },
    },
  },
  execute = function (event)
    local dev = event:get_subject ()
    local selected = event:get_data ("selected-routes") or Properties ()
    local profile = currentProfile (dev)
    -- A selection that waited in the queue runs before tenrai/app-route does,
    -- and would undo the choice that hook has not read yet.
    readAppRoutes (dev)
    local out, mic = wantedRoutes ()

    for p in dev:iterate_params ("EnumRoute") do
      local route = cutils.parseParam (p, "EnumRoute")
      if route and (route.name == out or route.name == mic) and route.available ~= "no" and
          (route.profiles == nil or (profile and cutils.arrayContains (route.profiles, profile.index))) then
        for _, id in ipairs (route.devices or {}) do
          selected [tostring (id)] = Json.Object { index = route.index }:to_string ()
        end
      end
    end
    log:info (dev, string.format ("tenrai: routes %s, %s", out, mic))
    lastOut, lastMic = out, mic
    event:set_data ("selected-routes", selected)
  end
}:register ()

-- Before WirePlumber's own hook: that one selects the routes again at once,
-- and the app's choice would be gone before it is read here.
SimpleEventHook {
  name = "tenrai/app-route",
  before = "device/store-or-restore-routes",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "device-params-changed" },
      Constraint { "event.subject.param-id", "=", "Route" },
    },
  },
  execute = function (event)
    local dev = event:get_subject ()
    if mode ~= "voip" or dev.properties ["device.api"] ~= "droid-hal" then
      return
    end
    if readAppRoutes (dev) then
      reselect ()
    end
  end
}:register ()

-- A media stream pinned to the phone's own sink (by the app, or a move) goes
-- through the multimedia loopback like the rest: the volume step is on the
-- loopback, and droid-sink itself stays at full volume (module-sailfish).
MEDIA_ROLES = { Multimedia = true, Music = true, Movie = true, Game = true,
                Production = true, ["x-maemo"] = true }

SimpleEventHook {
  name = "tenrai/media-unpin",
  after = "linking/find-defined-target",
  before = "linking/find-media-role-target",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "select-target" },
    },
  },
  execute = function (event)
    local target = event:get_data ("target")
    local si = event:get_subject ()
    local props = si.properties
    if not target or target.properties ["node.name"] ~= "droid-sink" or
        props ["node.link-group"] or not MEDIA_ROLES [props ["media.role"]] then
      return
    end
    local flags = lutils:get_flags (si.id)
    flags.has_defined_target = false
    flags.has_node_defined_target = false
    event:set_data ("target", nil)
    log:info (si, "tenrai: " .. tostring (props ["node.name"]) ..
        " pinned to droid-sink, through the media loopback")
  end
}:register ()

-- WirePlumber corks the lower roles by the links to the role loopbacks. A call
-- app that picks its own sink (xmatic: droid-fast-sink) has no such link, and
-- media goes on under the caller: cork for it, as the Communication loopback
-- would (40-tenrai.conf: priority 50, cork).
CALL_PRIORITY = 50
corked = false

function callBeside (gone)
  for l in om ("session-item"):iterate { type = "SiLink" } do
    local p = l.properties
    if l ~= gone and CALL_ROLES [p ["media.role"]] and p ["target.media.class"] == "Audio/Sink" and
        not cutils.parseBool (p ["is.role.policy.link"]) then
      return true
    end
  end
  return false
end

SimpleEventHook {
  name = "tenrai/cork-beside",
  after = "linking/rescan-media-role-links",
  interests = {
    EventInterest {
      Constraint { "event.type", "c", "session-item-added", "session-item-removed" },
      Constraint { "event.session-item.interface", "=", "link" },
    },
  },
  execute = function (event)
    local gone = event:get_properties () ["event.type"] == "session-item-removed" and event:get_subject () or nil
    local beside = callBeside (gone)
    if not beside and not corked then
      return
    end
    corked = beside
    local first = lutils.getPriorityMediaRoleLink ("Audio/Sink")
    for l in om ("session-item"):iterate { type = "SiLink",
        Constraint { "is.role.policy.link", "=", true },
        Constraint { "target.media.class", "=", "Audio/Sink" } } do
      local active = (l:get_active_features () & Feature.SessionItem.ACTIVE) ~= 0
      local prio = tonumber (l.properties ["policy.role-based.priority"]) or 0
      if l ~= gone and beside and active and prio < CALL_PRIORITY then
        l:deactivate (Feature.SessionItem.ACTIVE)
      elseif l ~= gone and not beside and not active and (l == first or lutils.getAction (first, l) ~= "cork") then
        l:activate (Feature.SessionItem.ACTIVE, function (_, e)
          if e then
            log:warning (l, "tenrai: media does not come back after the call: " .. tostring (e))
          end
        end)
      end
    end
  end
}:register ()

-- The state's sources: the streams, the metadata, the cards.
SimpleEventHook {
  name = "tenrai/update-on-streams",
  interests = {
    EventInterest {
      Constraint { "event.type", "c", "node-state-changed", "node-added", "node-removed" },
      Constraint { "media.class", "#", "Stream/*/Audio" },
    },
  },
  execute = function (event)
    update ()
  end
}:register ()

SimpleEventHook {
  name = "tenrai/update-on-metadata",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "metadata-changed" },
      Constraint { "metadata.name", "=", "tenrai" },
      Constraint { "event.subject.key", "c", "call", "call.route", "jack" },
    },
  },
  execute = function (event)
    local before = mode
    update ()
    if mode == before then
      reselect ()  -- the same mode, another route (the jack, the call screen)
    end
  end
}:register ()

-- A headset or a USB card that comes or goes in a call. A USB card that goes
-- because the HAL took it keeps the call (usbHeld).
SimpleEventHook {
  name = "tenrai/update-on-cards",
  interests = {
    EventInterest {
      Constraint { "event.type", "c", "device-added", "device-removed" },
      Constraint { "device.api", "c", "bluez5", "alsa" },
    },
  },
  execute = function (event)
    if mode ~= "normal" then
      reselect ()
    end
  end
}:register ()

-- spa-droid's USB handover, as the droid nodes' property droid.usb-call.
-- WirePlumber 0.5.19 makes no event of a node's info.props change (the
-- standard event source follows only params, state and metadata), but the
-- WpNode notifies "properties" (pipewire-object-mixin.c): watch each droid node.
SimpleEventHook {
  name = "tenrai/watch-usb-call",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "node-added" },
      Constraint { "device.api", "=", "droid-hal" },
    },
  },
  execute = function (event)
    event:get_subject ():connect ("notify::properties", function (node)
      if mode ~= "normal" and not usbFailed and
          node.properties ["droid.usb-call"] == "failed" then
        reselect ()
      end
    end)
  end
}:register ()

-- The USB microphone option, changed in a call (wpctl settings).
Settings.subscribe ("tenrai.call.usb-headset-mic", function ()
  if mode ~= "normal" then
    reselect ()
  end
end)

-- A call that keeps the HAL in NORMAL (App Support) never changes the droid
-- profile, so nothing re-runs route selection after the first pick. If the
-- headset's HFP was not up yet at call start, that pick saw no HFP card and
-- chose the earpiece: the downlink stays silent on the headset and the uplink
-- uses the phone mic. Re-select when a bluez card's profile changes, so the
-- call moves to SCO once HFP is up.
SimpleEventHook {
  name = "tenrai/update-on-bluez-profile",
  interests = {
    EventInterest {
      Constraint { "event.type", "=", "device-params-changed" },
      Constraint { "event.subject.param-id", "=", "Profile" },
      Constraint { "device.api", "=", "bluez5" },
    },
  },
  execute = function (event)
    if mode ~= "normal" then
      reselect ()
    end
  end
}:register ()

-- After WirePlumber's own offload hook, which lets the link go whenever an
-- HFP node is not running: in a call it must stay.
SimpleEventHook {
  name = "tenrai/hold-sco",
  after = "monitor/bluez/set-offload-active",
  interests = {
    EventInterest {
      Constraint { "event.type", "c", "node-added", "node-state-changed" },
      Constraint { "node.name", "#", "*.bluez_*put*" },
    },
  },
  execute = function (event)
    if mode ~= "normal" then
      holdSco ()
    end
  end
}:register ()
