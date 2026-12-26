#!/usr/bin/python3
"""The real apps, as they ask for sound: cases for test/phone-sim.sh -a DIR.

DIR/cases.py is one line: from apps import APP_CASES as CASES

Each class does what one app does, in its order, with its own stream
properties, buffers, D-Bus calls and routes. Beside a value: the file and line
it comes from, at the version on the Jolla Phone (26/12/2026):
  Rustrx 0.9.6 (moWerk/rustrx)            xmatic 0.50.1 (JimKnopfIoT/harbour-xmatic a36e9a4)
  Flowplayer 2.7.0 (spidernik84)          voicecall 0.9.0, telepathy-ring 2.5.16 (sailfishos)
  qtmultimedia 5.6.2+git34, ohm-plugins-misc 1.13.0, libresource 0.25.2 (sailfishos)
  jolla-mediaplayer 1.3.27                closed: its QML files on the phone
  App Support's sound, plugins sailfish 1.11.0 and pulseaudio 1.28.0
                                          closed: sailfish.so, pulseaudio.so, disassembled
"unknown" is what these do not show; a value we picked for it says so.
The ohmd_* cases ask the phone's own ohmd for every grant.
"""
import array
import ctypes
import json
import math
import os
import subprocess
import threading
import time

import dbus
import dbus.bus
import dbus.lowlevel
import dbus.service

from sim import FIRST, IHF, LINEOUT, MIC_HZ, PROPS, Failed, Known, caller_on, steps, wait

MPRIS = "org.mpris.MediaPlayer2"
MPRIS_PATH = "/org/mpris/MediaPlayer2"
PLAYER = MPRIS + ".Player"


def hold(seconds):
    """Time goes by, and our players still answer D-Bus (time.sleep would stop them)."""
    end = time.monotonic() + seconds
    wait("time", lambda: time.monotonic() >= end, seconds + 5)


def sine(rate, channels):
    """A second of 500 Hz at run.py's TONE: a square wave's peak would grow when resampled."""
    return array.array("h", [int(16423 * math.sin(2 * math.pi * 500 * i / rate))
                             for i in range(rate) for _ in range(channels)]).tobytes()


# --- libpulse: what pacat cannot ask for (an exact buffer, a corked stream) ---


class Spec(ctypes.Structure):
    _fields_ = [("format", ctypes.c_int), ("rate", ctypes.c_uint32), ("channels", ctypes.c_uint8)]


class Attr(ctypes.Structure):
    _fields_ = [(n, ctypes.c_uint32) for n in ("maxlength", "tlength", "prebuf", "minreq", "fragsize")]


READY = {"context": 4, "stream": 2}                     # pulse/def.h
S16LE, NONE = 3, 0xFFFFFFFF
INTERPOLATE, AUTO_TIMING, ADJUST = 0x2, 0x8, 0x2000     # PA_STREAM_*
IO = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p)
KEPT = []       # the callbacks: libpulse's thread still calls them when a case has let its app go

pa = ctypes.CDLL("libpulse.so.0")
for _f in ("pa_threaded_mainloop_new", "pa_threaded_mainloop_get_api", "pa_proplist_new",
           "pa_context_new_with_proplist", "pa_stream_new_with_proplist", "pa_stream_cork"):
    getattr(pa, _f).restype = ctypes.c_void_p


class Client:
    """An app's connection to PulseAudio, and its streams."""

    def __init__(self, ph, name, **props):
        self.ph, self.props, self.streams = ph, props, []
        self.loop = ctypes.c_void_p(pa.pa_threaded_mainloop_new())
        api = ctypes.c_void_p(pa.pa_threaded_mainloop_get_api(self.loop))
        self.ctx = ctypes.c_void_p(pa.pa_context_new_with_proplist(api, name.encode(), self.plist({})))
        server = "unix:%s/run/pulse/native" % ph.dir
        wait("pipewire-pulse", lambda: os.path.exists(server[5:]))
        pa.pa_context_connect(self.ctx, server.encode(), 0, None)
        pa.pa_threaded_mainloop_start(self.loop)
        wait("PulseAudio", lambda: pa.pa_context_get_state(self.ctx) == READY["context"])

    def plist(self, props):
        p = ctypes.c_void_p(pa.pa_proplist_new())
        for k, v in dict(self.props, **props).items():
            pa.pa_proplist_sets(p, k.encode(), v.encode())
        return p

    def play(self, name, rate, channels, attr, flags, **props):
        return Stream(self, name, rate, channels, attr, flags, props)

    def record(self, name, rate, channels, attr, flags, **props):
        return Stream(self, name, rate, channels, attr, flags, props, True)

    def close(self):
        """The app ends: its streams go with its connection."""
        with Lock(self):
            pa.pa_context_disconnect(self.ctx)
        pa.pa_threaded_mainloop_stop(self.loop)


class Lock:
    def __init__(self, client):
        self.loop = client.loop

    def __enter__(self):
        pa.pa_threaded_mainloop_lock(self.loop)

    def __exit__(self, *_):
        pa.pa_threaded_mainloop_unlock(self.loop)


class Stream:
    """One stream: plays run.py's tone, or keeps what the microphone gives."""

    def __init__(self, client, name, rate, channels, attr, flags, props, record=False):
        self.client, self.rate, self.channels, self.heard = client, rate, channels, bytearray()
        tone, at = sine(rate, channels) * 2, 0

        def write(s, size, _):
            nonlocal at
            size = min(size - size % (2 * channels), len(tone) // 2)
            pa.pa_stream_write(ctypes.c_void_p(s), tone[at:at + size],
                               ctypes.c_size_t(size), None, ctypes.c_int64(0), 0)
            at = (at + size) % (len(tone) // 2)

        def read(s, _size, _):
            s, data, n = ctypes.c_void_p(s), ctypes.c_void_p(), ctypes.c_size_t()
            pa.pa_stream_peek(s, ctypes.byref(data), ctypes.byref(n))
            if data.value and n.value:
                self.heard += ctypes.string_at(data.value, n.value)
            if n.value:
                pa.pa_stream_drop(s)

        self.io = IO(read if record else write)
        KEPT.append(self.io)
        with Lock(client):
            self.s = ctypes.c_void_p(pa.pa_stream_new_with_proplist(
                client.ctx, name.encode(), ctypes.byref(Spec(S16LE, rate, channels)), None, client.plist(props)))
            attr = ctypes.byref(attr) if attr else None
            if record:
                pa.pa_stream_set_read_callback(self.s, self.io, None)
                pa.pa_stream_connect_record(self.s, None, attr, flags)
            else:
                pa.pa_stream_set_write_callback(self.s, self.io, None)
                pa.pa_stream_connect_playback(self.s, None, attr, flags, None, None)
        wait("the stream " + name, lambda: pa.pa_stream_get_state(self.s) == READY["stream"])
        client.streams.append(self)

    def index(self):
        return str(pa.pa_stream_get_index(self.s))

    def cork(self, on):
        with Lock(self.client):
            pa.pa_stream_cork(self.s, int(on), None, None)

    def close(self):
        if self in self.client.streams:
            self.client.streams.remove(self)
            with Lock(self.client):
                pa.pa_stream_disconnect(self.s)

    def hears(self, what, seconds=1.0):
        """The app's microphone gives the phone's test tone, at the right pitch, now."""
        del self.heard[:]
        want = int(self.rate * 2 * self.channels * seconds)
        wait(what + ": sound from the microphone", lambda: len(self.heard) >= 2 * want)
        a = array.array("h", bytes(self.heard[:2 * want]))[want // 2:][::self.channels]
        peak = max(max(a), -min(a), 1)
        db, hz = 20 * math.log10(peak / 32768), sum((x < 0) != (y < 0) for x, y in zip(a, a[1:])) / 2 / seconds
        if db < -20 or abs(hz - MIC_HZ) > MIC_HZ / 20:
            raise Failed("%s: the microphone at %.0f dB, %.0f Hz; %d Hz wanted" % (what, db, hz, MIC_HZ))


# --- the phone's services an app talks to ---


class Resources:
    """An app's resource set at ohmd (libresource, src/libresource/src/res-msg.h).

    audio: the group and the streams it names (resource_set_configure_audio);
    the policy finds the app's streams by app_id, which Sailfish's libpulse
    puts on them as policy.application.id. Without the phone's ohmd every
    grant comes at once."""

    MANAGER = ("org.maemo.resource.manager", "/org/maemo/resource/manager", "org.maemo.resource.manager")
    REGISTER, UNREGISTER, ACQUIRE, RELEASE, AUDIO, STATUS = 0, 1, 3, 4, 7, 9
    EQUALS = 0                                 # resmsg_method_equals
    PLAYBACK, RECORDING = 1, 4
    ALWAYS_REPLY = 2                           # resource_set_create's mode

    def __init__(self, ph, klass, what, app_id, granted=None, stream="*", mode=0):
        self.ph, self.granted, self.count, self.has, self.asked = ph, granted, 0, 0, False
        if not ph.ohmd:
            return
        self.bus = dbus.bus.BusConnection(ph.env["DBUS_SYSTEM_BUS_ADDRESS"])
        self.bus.add_message_filter(self.on_message)
        self.ready = False
        self.send("register", self.REGISTER, "uuuussu", what, 0, 0, 0, app_id, klass, mode, then=self.registered)
        wait("ohmd's answer to register", lambda: self.ready)
        self.send("audio", self.AUDIO, "sssis", klass, app_id, "media.name", self.EQUALS, stream)

    def registered(self):
        self.ready = True

    def send(self, member, kind, sig="", *args, then=None):
        self.count += 1
        msg = dbus.lowlevel.MethodCallMessage(*self.MANAGER, member)
        msg.append(kind, 1, self.count, *args, signature="iuu" + sig)
        self.bus.send_message_with_reply(msg, lambda _: then and then())

    def acquire(self):
        self.asked = True
        if self.ph.ohmd:
            self.send("acquire", self.ACQUIRE)
        else:
            self.set(self.PLAYBACK)

    def release(self):
        self.asked = False
        if self.ph.ohmd:
            self.send("release", self.RELEASE)

    def drop(self):
        self.release()
        if self.ph.ohmd:
            self.send("unregister", self.UNREGISTER)

    def set(self, has):
        was, self.has = self.has, has
        if self.granted and bool(was) != bool(has):
            self.granted(bool(has))

    def on_message(self, _, msg):
        if msg.get_interface() != "org.maemo.resource.client":
            return dbus.lowlevel.HANDLER_RESULT_NOT_YET_HANDLED
        args = msg.get_args_list()
        if not msg.get_no_reply():
            reply = dbus.lowlevel.MethodReturnMessage(msg)
            reply.append(self.STATUS, args[1], args[2], 0, "OK", signature="iuuis")
            self.bus.send_message(reply)
        if msg.get_member() == "grant":
            self.set(int(args[3]))
        return dbus.lowlevel.HANDLER_RESULT_HANDLED


def session(ph):
    return dbus.bus.BusConnection(ph.env["DBUS_SESSION_BUS_ADDRESS"])


def pactl(ph, *args):
    ph.pactl(*args)


def info(ph, kind):
    return json.loads(ph.pactl("-f", "json", "list", kind) or "[]")


# --- the music players ---


class MusicPlayer(dbus.service.Object):
    """A native player: GStreamer's pulsesink, an MPRIS name, ohmd's class player."""

    NAME = ROLE = None
    # pulsesink's defaults (gst-inspect-1.0: buffer-time 200 ms, latency-time 10 ms) and flags.
    # The rate is the file's; ours is 44.1 kHz, stereo.
    RATE, CHANNELS = 44100, 2
    ATTR = Attr(NONE, 35280, NONE, 1764, NONE)
    FLAGS = INTERPOLATE | AUTO_TIMING | ADJUST

    def __init__(self, ph):
        self.ph, self.status, self.stream = ph, "Stopped", None
        self.client = Client(ph, self.NAME, **{"policy.application.id": self.NAME,
                                               "application.process.binary": self.BINARY})
        self.bus = session(ph)
        self.name = dbus.service.BusName(MPRIS + "." + self.NAME, self.bus)
        super().__init__(self.bus, MPRIS_PATH)
        self.res = Resources(ph, "player", Resources.PLAYBACK, self.NAME, self.on_grant)

    def start(self):
        """The user starts a song."""
        self.status = "Playing"
        self.res.acquire()
        wait("ohmd's grant for " + self.NAME, lambda: self.res.has)
        props = {"media.role": self.ROLE} if self.ROLE else {}
        self.stream = self.client.play("Playback Stream", self.RATE, self.CHANNELS, self.ATTR, self.FLAGS, **props)

    def tell(self, status):
        self.status = status
        self.PropertiesChanged(PLAYER, {"PlaybackStatus": status}, dbus.Array([], "s"))

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, _iface, _name):
        return self.status

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    @dbus.service.method(PLAYER)
    def Pause(self):
        self.stream.cork(True)
        self.tell("Paused")

    @dbus.service.method(PLAYER)
    def Play(self):
        self.stream.cork(False)
        self.tell("Playing")

    def is_(self, status):
        wait("%s %s" % (self.NAME, status), lambda: self.status == status, now=lambda: self.status)


class Flowplayer(MusicPlayer):
    NAME = "flowplayerng"                      # serviceName, harbour-flowplayer-ng.qml:730
    BINARY = "harbour-flowplayer-ng"
    ROLE = "x-maemo"                           # PULSE_PROP_media.role, audioresource.cpp:39

    def __init__(self, ph):
        super().__init__(ph)
        self.by_bt = False
        # player.cpp:255-282: it follows the headset's transport on the system bus
        self.watch = dbus.bus.BusConnection(ph.env["DBUS_SYSTEM_BUS_ADDRESS"])
        self.watch.add_signal_receiver(self.on_bluez, "PropertiesChanged", PROPS, "org.bluez")

    def on_grant(self, has):
        """player.cpp:288-312: lost: asks again, and pauses. Given back: it stays paused."""
        if not has and self.status == "Playing":
            self.res.release()
            self.res.acquire()
            self.Pause()

    def on_bluez(self, iface, changed, _):
        state = changed.get("State") if iface == "org.bluez.MediaTransport1" else None
        if state == "idle" and self.status == "Playing":
            self.by_bt = True
            self.Pause()
        elif state == "active" and self.status == "Paused" and self.by_bt:
            self.by_bt = False
            self.Play()


class MediaPlayer(MusicPlayer):
    NAME = "jolla-mediaplayer"                 # serviceName, mediaplayer/AudioPlayer.qml:563
    BINARY = "jolla-mediaplayer"
    ROLE = None                                # none in its files, in libgstmediaplayer.so or in libresourceqt.so

    def on_grant(self, has):
        """qgstreamerplayercontrol.cpp:567-596: lost: pauses; given back: plays, if the user wants it."""
        if self.stream and self.status != ("Playing" if has else "Paused"):
            (self.Play if has else self.Pause)()


class AppSupport:
    """Android apps. All that plays comes from one process, appsupportaudio -m output -s
    (seen: /proc/PID/cmdline). Both its sets ask for the sound alone (sailfish.so
    0x3978-0x39a0, 0x3dec-0x3e20: the microphone only in the modes duplex and input). The
    microphone is a second process it spawns (-s), which asks for nothing ("Skip %s with input").

    A stream's name is its Android type. Music has no property of its own; a
    recording is "record-voice" when Android is in a call (sailfish.so 0x4e3c).
    pulseaudio.so: S16LE, no buffer request, flags 0x200a (0x66b8). The rate is
    what Android asks: unknown, 48 kHz stereo here. VLC on this phone is the
    Android app (org.videolan.vlc 3.7.2): to Tenrai it is this music. What
    MPRIS name App Support gives it: unknown, so nothing here pauses it by MPRIS."""

    FLAGS = INTERPOLATE | AUTO_TIMING | ADJUST

    def __init__(self, ph):
        self.ph = ph
        self.client, self.mic = (Client(ph, "AppSupport", **{
            "application.process.binary": "appsupportaudio", "policy.application.id": app_id})
            for app_id in ("appsupport", "appsupport-input"))
        self.media = self.voice = self.sound = self.rec = None

    def set(self, klass, stream):
        return Resources(self.ph, klass, Resources.PLAYBACK, "appsupport", stream=stream,
                         mode=Resources.ALWAYS_REPLY)

    def music(self):
        """Its media set: class player, for the stream "music" (sailfish.so 0x398c-0x39dc)."""
        self.media = self.set("player", "music")
        self.media.acquire()
        wait("ohmd's grant for Android's sound", lambda: self.media.has)
        self.sound = self.client.play("music", 48000, 2, None, self.FLAGS)

    def call(self):
        """Android goes to mode 3: the media set goes, then one of class aliencall, for the stream
        "voice" (0x3d70-0x3e54); the microphone; the caller is one more music stream, so the media
        set is asked for anew."""
        if self.media:
            self.media.drop()
        if self.sound:
            self.sound.close()
        self.voice = self.set("aliencall", "voice")
        self.voice.acquire()
        self.rec = self.mic.record("record-voice", 48000, 1, None, self.FLAGS)
        try:
            self.music()
        except Failed:
            raise Known("the phone's policy refuses the caller's voice: "
                        "its aliencall does not share the sound") from None

    def end(self):
        self.rec.close()
        self.sound.close()
        self.media.drop()
        self.voice.drop()
        self.media = self.voice = self.sound = self.rec = None


# --- the Matrix calls ---


class CallApp:
    """What both Matrix apps do: two streams of role phone, 48 kHz mono, in 10 ms frames."""

    def __init__(self, ph):
        self.ph, self.play, self.rec, self.speaker = ph, None, None, False

    def open(self):
        props = {"application.name": self.APP, "media.role": "phone", "policy.application.id": self.BINARY,
                 "application.process.binary": self.BINARY}
        self.client = Client(self.ph, self.APP, **props)
        self.rec = self.client.record(self.REC, 48000, 1, Attr(NONE, NONE, NONE, NONE, 960), self.FLAGS)
        self.play = self.client.play(self.STREAM, 48000, 1, Attr(NONE, self.TLENGTH, 960, 960, NONE), self.FLAGS)

    def close(self):
        self.play.close()
        self.rec.close()
        self.client.close()

    def sinks(self):
        return info(self.ph, "sinks")

    def fast(self):
        """The sink both look for: droid.output.low_latency = "true"."""
        return next((s for s in self.sinks() if s["properties"].get("droid.output.low_latency") == "true"), None)

    def input(self):
        return next((i for i in info(self.ph, "sink-inputs") if str(i["index"]) == self.play.index()), None)


class Rustrx(CallApp):
    """core/src/core/rtc_audio.rs:221-239 (the streams), src/CallRoute.cpp (the route)."""
    APP, BINARY = "Rustrx native call", "harbour-rustrx"
    STREAM, REC = "Rustrx call", "Rustrx call microphone"
    TLENGTH, FLAGS = 48 * 40 * 2, ADJUST       # 40 ms
    # CallRoutePlan.h: kPlugged, kBtHandsFree (PulseAudio's names of the profiles), kBtMusic
    PLUGGED = (("output-usb_headset", "usb"), ("output-usb_device", "usb"),
               ("output-wired_headset", "wired"), ("output-wired_headphone", "wired"))
    HANDS_FREE, BT_MUSIC = ("handsfree_head_unit", "headset_head_unit"), "a2dp_sink"

    def __init__(self, ph):
        super().__init__(ph)
        self.before, self.paused = None, []
        # Service.qml:52-57: a set of class aliencall, registered and never acquired
        self.res = Resources(ph, "aliencall", Resources.PLAYBACK, self.BINARY)

    def players(self, status, method):
        """src/OtherPlayers.cpp: pauses the MPRIS players that play; at the end those it paused."""
        bus = session(self.ph)
        for name in [str(n) for n in bus.list_names() if n.startswith(MPRIS + ".")]:
            got = []
            bus.call_async(name, MPRIS_PATH, PROPS, "Get", "ss", (PLAYER, "PlaybackStatus"), got.append, got.append)
            wait("an answer of " + name, lambda g=got: g)
            if got[0] == status and (method == "Pause" or name in self.paused):
                bus.call_async(name, MPRIS_PATH, PLAYER, method, "", (), None, None)
                if method == "Pause":
                    self.paused.append(name)

    def card(self):
        return next(c for c in info(self.ph, "cards") if "communication" in c["profiles"])

    def phone_sink(self):
        return next(s for s in self.sinks() if any(p["name"] == "output-earpiece" for p in s["ports"]))

    def route(self):
        """One pass, listCards to moveNextInput: the card's profile, the port, the stream's sink."""
        card = self.card()
        if self.before is None:
            self.before = [card["active_profile"], None]
        if card["active_profile"] != "communication":
            pactl(self.ph, "set-card-profile", card["name"], "communication")
        sink = self.phone_sink()
        if self.before[1] is None:
            self.before[1] = sink["active_port"]
        there = {p["name"] for p in sink["ports"] if p["availability"] != "not available"}
        port, bt = next((n for n, _ in self.PLUGGED if n in there), None), None
        for c in info(self.ph, "cards"):
            if not port and c["name"].startswith("bluez_card."):
                bt = next((p for p in self.HANDS_FREE + (self.BT_MUSIC,) if p in c["profiles"]), None)
                if bt:
                    pactl(self.ph, "set-card-profile", c["name"], bt)
                    port = "output-bluetooth_sco" if bt != self.BT_MUSIC else None
        port = "output-speaker" if self.speaker else port or "output-earpiece"
        if sink["active_port"] != port:
            pactl(self.ph, "set-sink-port", sink["name"], port)
        fast, own = self.fast(), self.play and self.input()
        on = own and next((s for s in self.sinks() if s["index"] == own["sink"]), None)
        # pullBack: only off the phone's card, a bluez_sink.* or the null sink
        if fast and on and on["index"] != fast["index"] and (
                on["properties"].get("device.id") == fast["properties"].get("device.id")
                or on["name"].startswith("bluez_sink.") or on["name"] == "sink.null"):
            pactl(self.ph, "move-sink-input", self.play.index(), fast["name"])

    def call(self):
        """The players pause (harbour-rustrx.qml:659), the route, the streams, and the
        route again 300, 1000 and 2500 ms later (Keys.h:449)."""
        self.players("Playing", "Pause")
        self.route()
        self.open()
        for pause in (0.3, 0.7, 1.5):
            hold(pause)
            self.route()

    def set_speaker(self, on):
        self.speaker = on
        self.route()

    def end(self):
        """The streams go, the profile and the port are put back (restoreProfile, restorePort),
        the players play again 2 s later (Tunables.qml:154)."""
        self.close()
        profile, port = self.before
        pactl(self.ph, "set-card-profile", self.card()["name"], profile)
        pactl(self.ph, "set-sink-port", self.phone_sink()["name"], port)
        self.before, self.speaker, self.play = None, False, None
        hold(2)
        self.players("Paused", "Play")
        self.paused = []


class RustrxClassic(Rustrx):
    """Its older 1:1 calls, in GStreamer: the microphone is of role phone, the caller of role x-maemo,
    marked rustrx.call=far (src/Voip.cpp:1993-2010). 48 kHz mono is ours: the caps are the codec's."""

    def open(self):
        self.client = Client(self.ph, self.BINARY, **{"application.process.binary": self.BINARY,
                                                      "policy.application.id": self.BINARY})
        flags = INTERPOLATE | AUTO_TIMING | ADJUST
        self.rec = self.client.record("Record Stream", 48000, 1, None, flags, **{"media.role": "phone"})
        self.play = self.client.play("Playback Stream", 48000, 1, Attr(NONE, 19200, NONE, 960, NONE), flags,
                                     **{"media.role": "x-maemo", "rustrx.call": "far"})


class Xmatic(CallApp):
    """core/src/rtc/audio.rs:141-207 (the streams), src/callaudiorouter.cpp (the route)."""
    APP = STREAM = REC = "xmatic call"
    BINARY = "harbour-xmatic"
    TLENGTH = 960 * 12                         # PLAY_TARGET_FRAMES, 120 ms
    FLAGS = INTERPOLATE | AUTO_TIMING | ADJUST

    def ring(self):
        """An incoming call: its ringtone is Qt Multimedia's Audio (qml), so a set of class player
        that names every stream of the app, and that stays for the call's streams after it."""
        self.res = Resources(self.ph, "player", Resources.PLAYBACK, self.BINARY)
        self.res.acquire()
        wait("ohmd's grant for the ringtone", lambda: self.res.has)
        c = Client(self.ph, self.BINARY, **{"policy.application.id": self.BINARY,
                                            "application.process.binary": self.BINARY})
        c.play("Playback Stream", 48000, 2, MusicPlayer.ATTR, MusicPlayer.FLAGS)
        hold(1)
        c.close()
        self.res.release()

    def port(self):
        """applyPort: always one of these two, a headset or not (callaudiorouter.cpp:357)."""
        pactl(self.ph, "set-sink-port", self.sink, "output-speaker" if self.speaker else "output-earpiece")

    def call(self):
        self.open()
        sinks = self.sinks()
        self.sink = next(s["name"] for s in sinks if {"output-speaker", "output-earpiece"} <=
                         {p["name"] for p in s["ports"]})
        self.to = self.fast() or next(s for s in sinks if s["name"] == self.sink)
        # callaudiorouter.cpp:306-331: once: the sink, unmuted, half the volume, the port
        pactl(self.ph, "move-sink-input", self.play.index(), self.to["name"])
        pactl(self.ph, "set-sink-input-mute", self.play.index(), "0")
        pactl(self.ph, "set-sink-input-volume", self.play.index(), "50%")
        self.port()
        self.over = threading.Event()
        self.timer = threading.Thread(target=self.watch, daemon=True)
        self.timer.start()

    def watch(self):
        """Every second (line 145): moved or muted, but not to a headset: put back, port too."""
        while not self.over.wait(1):
            own = self.input()
            if not own or (own["sink"] == self.to["index"] and not own["mute"]):
                continue
            if any("bluez" in s["name"] and s["index"] == own["sink"] for s in self.sinks()):
                continue
            pactl(self.ph, "move-sink-input", self.play.index(), self.to["name"])
            pactl(self.ph, "set-sink-input-mute", self.play.index(), "0")
            self.port()

    def set_speaker(self, on):
        self.speaker = on
        self.port()

    def end(self):
        """stop(): the loudspeaker, unless it is on already (line 387)."""
        self.over.set()
        self.timer.join()
        if not self.speaker:
            self.speaker = True
            self.port()
        self.close()
        self.speaker = False


# --- a cellular call ---


class Profiled(dbus.service.Object):
    """The phone's ring profile: ohmd asks for it as it joins the session bus, and dies without an answer."""
    IFACE = "com.nokia.profiled"

    @dbus.service.method(IFACE, out_signature="s")
    def get_profile(self):
        return "general"

    @dbus.service.method(IFACE, in_signature="s", out_signature="a(sss)")
    def get_values(self, _profile):
        return [("ringing.alert.type", "Ringing", "")]


class Telephone:
    """telepathy-ring's channel, as ohmd's telephony plugin hears it on the session bus
    (telephony.c: channels_new, members_changed, channel_closed), and voicecall's buttons at
    ohmd's media plugin (playbackmanagerplugin.cpp:109,139). ngfd's ringtone: ringtone.ini."""
    TP = "org.freedesktop.Telepathy."
    CONN = "/org/freedesktop/Telepathy/Connection/ring/tel/ring"
    PEER, SELF = 2, 1

    def __init__(self, ph):
        self.ph, self.bus, self.count, self.bell = ph, session(ph), 0, None
        self.profiled = Profiled(dbus.service.BusName("com.nokia.profiled", self.bus), "/com/nokia/profiled")
        # ohm-session-agent tells ohmd the session bus
        msg = dbus.lowlevel.SignalMessage("/com/nokia/policy", "com.nokia.policy", "NewSession")
        msg.append(ph.env["DBUS_SESSION_BUS_ADDRESS"], signature="s")
        ph.system.send_message(msg)
        for name in ("com.nokia.policy.telephony", "org.maemo.Playback.Manager"):
            wait("ohmd on the session bus: " + name, lambda n=name: self.bus.name_has_owner(n), 15)

    def signal(self, path, iface, member, sig, *args):
        msg = dbus.lowlevel.SignalMessage(path, self.TP + iface, member)
        msg.append(*args, signature=sig)
        self.bus.send_message(msg)
        self.bus.flush()

    def members(self, added=(), local=(), remote=(), removed=(), actor=0):
        self.signal(self.path, "Channel.Interface.Group", "MembersChanged", "sauauauauuu", "",
                    list(added), list(removed), list(local), list(remote), actor, 0)

    def channel(self, out):
        self.count += 1
        self.path = "%s/channel%d" % (self.CONN, self.count)
        ch = self.TP + "Channel."
        self.signal(self.CONN, "Connection.Interface.Requests", "NewChannels", "a(oa{sv})", [(self.path, {
            ch + "ChannelType": ch + "Type.StreamedMedia", ch + "TargetID": "+10",
            ch + "TargetHandle": dbus.UInt32(self.PEER), ch + "Requested": out,
            ch + "InitiatorHandle": dbus.UInt32(self.SELF if out else self.PEER),
            ch + "Interfaces": dbus.Array([ch + "Interface." + i for i in ("Group", "Hold", "CallState")], "s")})])

    def ring(self):
        """An incoming call rings: ring-call-channel.c:285-320, and ngfd."""
        self.channel(False)
        self.members([self.PEER], local=[self.SELF], actor=self.PEER)
        self.bell = self.ph.play("ring", "event.id=phone-incoming-call",
                                 "module-stream-restore.id=x-ringtone-volume")

    def answer(self):
        """ring-call-channel.c:1597-1625."""
        self.bell.stop()
        self.members([self.SELF, self.PEER], actor=self.SELF)
        self.ph.modem(True)

    def button(self, method, on):
        self.bus.call_async("org.maemo.Playback.Manager", "/org/maemo/Playback/Manager",
                            "org.maemo.Playback.Manager", method, "b", (on,), None, None)

    def hang_up(self):
        """ring-call-channel.c:1828, then the channel is closed."""
        self.ph.modem(False)
        self.members(removed=[self.SELF, self.PEER], actor=self.SELF)
        self.signal(self.path, "Channel", "Closed", "")


# --- the cases ---

VOIP, HP = steps("hp", "voip"), steps("hp")


def on(ph, device, level=None):
    """A call's voice comes out here (any of the HAL's outputs), this loud if told."""
    if level is None:
        caller_on(ph, device)
        return
    wait("the caller on %s at %.1f dB" % (device, level - 6), lambda: any(
        o["device"] == device and abs(o["level"] - level + 6) < 1.5 for o in ph.hal()["outs"].values()),
        now=lambda: ph.hal()["outs"])


def player_round(ph, player):
    """The volume steps, headphones in and out, a headset there and back."""
    player.start()
    for n in (5, 9):
        ph.step(n)
        ph.heard("speaker", IHF[n])
    ph.set_jack(1)
    ph.heard("headphone", LINEOUT[8])
    ph.set_jack(0)
    if isinstance(player, MusicPlayer):
        player.is_("Paused")                   # unplugged: it does not go on aloud
        ph.silent()
        player.Play()
    ph.heard("speaker", IHF[9])
    since = ph.mark()
    ph.bluetooth()
    ph.expect("a2dp sound", since)
    ph.silent()
    hold(1)
    if isinstance(player, MusicPlayer):
        player.is_("Playing")
    ph.bluetooth(False)
    if isinstance(player, MusicPlayer):        # WirePlumber's linking/mpris-pause.lua
        player.is_("Paused")
        player.Play()
    ph.heard("speaker", IHF[9])


def matrix_round(ph, app):
    """The earpiece with its volume steps, the microphone, the speaker button, the end."""
    app.call()
    ph.routed("communication", "earpiece")
    ph.at_step(5, len(VOIP))
    own = -18 if isinstance(app, Xmatic) else 0    # xmatic plays at half volume, cubic
    for n in (8, 6):
        ph.step(n)
        on(ph, "earpiece", VOIP[n] + own)
    app.rec.hears("in the call")
    app.set_speaker(True)
    ph.routed("communication", "speaker")
    on(ph, "speaker")
    since = ph.mark()
    hold(3)
    ph.never("patch-out .* earpiece|hal mode", since)
    app.rec.hears("on the speaker")
    app.set_speaker(False)
    ph.routed("communication", "earpiece")
    app.end()
    ph.routed("normal")
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[FIRST])


def headset_on(ph):
    """A headset connects, and its call side is up (oFono's, some seconds after the music's)."""
    ph.bluetooth()
    wait("the headset's call profile", lambda: any(
        c["profiles"].get("headset-head-unit", {}).get("available") for c in info(ph, "cards")), 15)


def matrix_bluetooth(ph, app):
    """The call on the headset, held, and music after it."""
    headset_on(ph)
    player = Flowplayer(ph)
    player.start()
    ph.expect("a2dp sound")
    since = ph.mark()
    app.call()
    ph.routed("communication", "sco", "sco-mic")
    ph.expect("sco acquired", since)
    hold(3)
    ph.never("sco closed|patch-out .* earpiece", since)
    app.end()
    ph.routed("normal")
    ph.expect("sco closed", since)
    player.is_("Playing")
    ph.expect("a2dp sound", since)


def music_and_call(ph, app):
    """Music before, in and after a call, twice: paused for it, back at its level after it."""
    player = Flowplayer(ph)
    player.start()
    ph.step(6)
    ph.heard("speaker", IHF[6])
    for _ in range(2):
        app.call()
        ph.routed("communication", "earpiece")
        player.is_("Paused")
        on(ph, "earpiece")
        app.rec.hears("in the call")
        app.end()
        ph.routed("normal", "speaker")
        player.is_("Playing")
        ph.heard("speaker", IHF[6])


def flowplayer(ph):
    """Flowplayer: the volume steps, headphones in and out, Bluetooth and back"""
    player_round(ph, Flowplayer(ph))


def media_player(ph):
    """Jolla Media Player: the same"""
    player_round(ph, MediaPlayer(ph))


def android_music(ph):
    """Android's music (VLC): the same"""
    app = AppSupport(ph)
    app.start = app.music
    player_round(ph, app)


def rustrx_call(ph):
    """a Rustrx call from silence: earpiece, its steps, microphone, speaker button, and back"""
    matrix_round(ph, Rustrx(ph))


def rustrx_music(ph):
    """two Rustrx calls over Flowplayer: both pause it, it plays again after each"""
    music_and_call(ph, Rustrx(ph))


def rustrx_bluetooth(ph):
    """a Rustrx call with a Bluetooth headset on: on the headset, and the music back after"""
    matrix_bluetooth(ph, Rustrx(ph))


def xmatic_call(ph):
    """an xmatic call from silence: earpiece, its steps, microphone, speaker button, and back"""
    matrix_round(ph, Xmatic(ph))


def xmatic_music(ph):
    """two xmatic calls over Flowplayer: it pauses, and plays again after each"""
    music_and_call(ph, Xmatic(ph))


def xmatic_bluetooth(ph):
    """an xmatic call with a Bluetooth headset on: on the headset, and the music back after"""
    matrix_bluetooth(ph, Xmatic(ph))


def second_call(ph, app):
    app.call()
    ph.routed("communication", "earpiece")
    app.close()
    since = ph.mark()
    app.call()
    ph.routed("communication", "earpiece")
    hold(3)                                    # past the 2 s the policy waits
    ph.never("hal mode normal", since)
    ph.routed("communication", "earpiece")
    app.rec.hears("in the second call")


def rustrx_again(ph):
    """a Rustrx call right after another: it keeps the call mode and the microphone"""
    second_call(ph, Rustrx(ph))


def xmatic_again(ph):
    """an xmatic call right after another: the same"""
    second_call(ph, Xmatic(ph))


def xmatic_one_output(ph):
    """xmatic moves its call to the fast output: the caller plays there only, not on two outputs"""
    app = Xmatic(ph)
    app.call()
    hold(2)
    n = links(ph, app.play)
    if n != 2:                                 # left and right
        raise Failed("the caller has %d links, 2 wanted" % n)


def xmatic_volume(ph):
    """the volume keys move an xmatic call: it plays past the role loopback, on the fast output"""
    app = Xmatic(ph)
    app.call()
    hold(7)                                    # the output it left is closed: only its own is measured
    for n in (8, 2):
        ph.step(n)
        wait("the caller at %.1f dB" % (VOIP[n] - 24), lambda n=n: abs(max(
            o["level"] for o in ph.hal()["outs"].values()) - VOIP[n] + 24) < 1.5, now=lambda: ph.hal()["outs"])


def late_speaker(ph, app):
    """The speaker button when the call has lasted a while: idle outputs are closed by then (5 s)."""
    app.call()
    on(ph, "earpiece")
    hold(8)
    app.set_speaker(True)
    on(ph, "speaker")
    app.set_speaker(False)
    on(ph, "earpiece")


def rustrx_late_speaker(ph):
    """the speaker button in a Rustrx call that has lasted a while"""
    late_speaker(ph, Rustrx(ph))


def xmatic_late_speaker(ph):
    """the speaker button in an xmatic call that has lasted a while"""
    late_speaker(ph, Xmatic(ph))


def matrix_headset(ph, app):
    """The call on a wired headset, with its microphone; pulled out, on the earpiece."""
    ph.set_jack(2)
    ph.expect("ohm device headset -1 1")
    app.call()
    ph.routed("communication", "headset", "headset-mic")
    app.rec.hears("on the headset")
    hold(2)
    ph.routed("communication", "headset", "headset-mic")
    ph.set_jack(0)
    ph.routed("communication", "earpiece", "mic")


def rustrx_headset(ph):
    """a Rustrx call with a wired headset in, then pulled out"""
    matrix_headset(ph, Rustrx(ph))


def xmatic_headset(ph):
    """an xmatic call with a wired headset in, then pulled out"""
    matrix_headset(ph, Xmatic(ph))


def matrix_joined(ph, app):
    """A headset that connects in the middle of the call takes it."""
    app.call()
    on(ph, "earpiece")
    since = ph.mark()
    ph.sim("Connect")
    ph.expect("sco acquired", since, 15)
    ph.routed("communication", "sco", "sco-mic")
    since = ph.mark()
    hold(3)
    ph.never("sco closed|patch-out .* earpiece", since)


def rustrx_joined(ph):
    """a Bluetooth headset that connects in a Rustrx call takes it"""
    matrix_joined(ph, Rustrx(ph))


def xmatic_joined(ph):
    """a Bluetooth headset that connects in an xmatic call takes it"""
    matrix_joined(ph, Xmatic(ph))


def links(ph, stream):
    """How many links the stream has: WirePlumber's roles cork by taking them away."""
    dump = json.loads(subprocess.run(["pw-dump"], env=ph.env, capture_output=True, text=True, check=True).stdout)
    nodes = {o["id"] for o in dump if o["type"].endswith("Node") and
             str(o["info"]["props"].get("object.serial")) == stream.index()}
    return sum(o["type"].endswith("Link") and o["info"]["output-node-id"] in nodes for o in dump)


def over_android(ph, app):
    """Android's music has no MPRIS name here: only the roles can stop it in a call."""
    droid = AppSupport(ph)
    droid.music()
    ph.step(6)
    ph.heard("speaker", IHF[6])
    app.call()
    ph.routed("communication", "earpiece")
    wait("Android's music stopped", lambda: links(ph, droid.sound) == 0, now=lambda: links(ph, droid.sound))
    app.end()
    ph.heard("speaker", IHF[6])


def rustrx_over_android(ph):
    """a Rustrx call over Android's music: the music stops for it, and comes back"""
    over_android(ph, Rustrx(ph))


def xmatic_over_android(ph):
    """an xmatic call over Android's music: the music stops for it, and comes back"""
    over_android(ph, Xmatic(ph))


# --- with the phone's own ohmd ---


def taken(ph, player):
    """A set of a higher class takes the sound for 2 s (class camera, a stand-in: no app's numbers)."""
    ph.step(6)
    player.start()
    ph.heard("speaker", IHF[6])
    other = Resources(ph, "camera", Resources.PLAYBACK | Resources.RECORDING, "stand-in")
    other.acquire()
    player.is_("Paused")
    ph.silent()
    hold(2)
    other.drop()


def ohmd_flowplayer_taken(ph):
    """ohmd takes Flowplayer's sound and gives it back: it pauses, and waits for its play button"""
    player = Flowplayer(ph)
    taken(ph, player)
    wait("the sound given back", lambda: player.res.has)
    hold(2)
    player.is_("Paused")
    player.Play()
    ph.heard("speaker", IHF[6])


def ohmd_media_player_taken(ph):
    """ohmd takes Media Player's sound and gives it back: it pauses, and plays again by itself"""
    player = MediaPlayer(ph)
    taken(ph, player)
    player.is_("Playing")
    ph.heard("speaker", IHF[6])


def ohmd_android_app_call(ph):
    """an Android call over Android's music, with the sets App Support really asks for"""
    ph.step(6)
    app = AppSupport(ph)
    app.music()
    ph.heard("speaker", IHF[6])
    app.call()
    on(ph, "earpiece")
    ph.never("hal mode communication", 0)
    app.rec.hears("in Android's call")
    app.end()
    ph.routed("normal", "speaker")


def ohmd_android_app_volume(ph):
    """the volume keys move the caller in an Android call: he plays as music there"""
    app = AppSupport(ph)
    app.call()
    on(ph, "earpiece")
    count = int(ph.get("StepCount"))
    for n in (count - 2, 2):
        ph.step(n)
        on(ph, "earpiece", (VOIP if count == len(VOIP) else HP)[n])


def rustrx_classic(ph):
    """a classic Rustrx call: the caller plays as media; earpiece, microphone, and the volume keys move him"""
    app = RustrxClassic(ph)
    app.call()
    ph.routed("communication", "earpiece")
    on(ph, "earpiece")
    app.rec.hears("in the call")
    for n in (8, 4):
        ph.step(n)
        on(ph, "earpiece", VOIP[n])
    app.set_speaker(True)
    on(ph, "speaker")


def telephone_round(ph, tel, ear="earpiece"):
    """The caller, the speaker button, the microphone button, the end."""
    tel.ring()
    on(ph, "speaker")                          # how loud: ohmd's say (softer with headphones in)
    hold(1)
    tel.answer()
    ph.routed("call", ear)
    tel.button("RequestPrivacyOverride", True)
    ph.routed("call", "speaker")
    tel.button("RequestPrivacyOverride", False)
    ph.routed("call", ear)
    tel.button("RequestMute", True)
    wait("the microphone muted", lambda: ph.hal()["muted"])
    tel.button("RequestMute", False)
    wait("the microphone on", lambda: not ph.hal()["muted"])
    tel.hang_up()


def ohmd_cellular(ph):
    """a phone call over Media Player on the loudspeaker: ring, answer, its buttons; the music stays paused"""
    # Jolla's policy: what played aloud before a call does not start aloud after it (policy.dres:735-757)
    tel, player = Telephone(ph), MediaPlayer(ph)
    ph.step(6)
    player.start()
    ph.heard("speaker", IHF[6])
    telephone_round(ph, tel)
    ph.routed("normal", "speaker")
    hold(2)
    player.is_("Paused")
    player.Play()
    ph.heard("speaker", IHF[6])


def ohmd_cellular_headphones(ph):
    """the same with headphones in: the call is on them, and the music plays again after it"""
    tel, player = Telephone(ph), MediaPlayer(ph)
    ph.set_jack(1)
    player.start()
    ph.heard("headphone", LINEOUT[8])
    telephone_round(ph, tel, "headphone")
    ph.routed("normal", "headphone")
    player.is_("Playing")
    ph.heard("headphone", LINEOUT[8])


def ohmd_cellular_over_android(ph):
    """a phone call over Android's music: silent in it, back after it"""
    tel, app = Telephone(ph), AppSupport(ph)
    ph.step(6)
    app.music()
    ph.heard("speaker", IHF[6])
    telephone_round(ph, tel)
    ph.routed("normal", "speaker")
    ph.heard("speaker", IHF[6])


def cellular_over(ph, app):
    """A phone call in a Matrix call: it takes the HAL, and the Matrix call goes on after it."""
    tel = Telephone(ph)
    app.call()
    ph.routed("communication", "earpiece")
    tel.ring()
    hold(1)
    tel.answer()
    ph.routed("call", "earpiece")
    hold(3)
    ph.routed("call", "earpiece")
    tel.hang_up()
    ph.routed("communication", "earpiece")
    on(ph, "earpiece")
    app.rec.hears("after the phone call")


def ohmd_cellular_over_rustrx(ph):
    """a phone call that comes in a Rustrx call: answered, and the Rustrx call goes on after it"""
    cellular_over(ph, Rustrx(ph))


def ohmd_cellular_over_xmatic(ph):
    """a phone call that comes in an xmatic call: the same"""
    cellular_over(ph, Xmatic(ph))


def ohmd_rustrx(ph):
    """two Rustrx calls over Flowplayer: ohmd lets the caller sound, and the music comes back"""
    music_and_call(ph, Rustrx(ph))


def ohmd_xmatic(ph):
    """an xmatic call that rings over Flowplayer: ohmd lets the caller sound"""
    player, app = Flowplayer(ph), Xmatic(ph)
    player.start()
    app.ring()
    app.call()
    ph.routed("communication", "earpiece")
    on(ph, "earpiece")
    app.rec.hears("in the call")


APP_CASES = [flowplayer, media_player, android_music,
             rustrx_call, rustrx_music, rustrx_again, rustrx_late_speaker, rustrx_headset, rustrx_bluetooth,
             rustrx_joined, rustrx_over_android, rustrx_classic,
             xmatic_call, xmatic_one_output, xmatic_volume, xmatic_music, xmatic_again, xmatic_late_speaker,
             xmatic_headset, xmatic_bluetooth, xmatic_joined, xmatic_over_android,
             ohmd_flowplayer_taken, ohmd_media_player_taken, ohmd_rustrx, ohmd_xmatic,
             ohmd_android_app_call, ohmd_android_app_volume,
             ohmd_cellular, ohmd_cellular_headphones, ohmd_cellular_over_android,
             ohmd_cellular_over_rustrx, ohmd_cellular_over_xmatic]
