#!/usr/bin/python3
"""The cases of test/phone-sim.sh. Runs inside its sandbox, never by hand.

Each case gets a freshly started phone. A check waits for what it expects and
fails after WAIT seconds; it looks at what reaches the HAL (output, mode,
level), Bluetooth, ohmd or the player, not at Tenrai's own state.
"""
import array
import glob
import importlib
import itertools
import math
import os
import re
import shutil
import signal
import statistics
import subprocess
import sys
import threading
import time

import dbus
import dbus.connection
import dbus.lowlevel
import dbus.mainloop.glib
from gi.repository import GLib

WAIT = 8
TONE = -6.0       # dBFS, what the players send
SILENT = -100.0
SRC = "/src"
BUILD = os.environ["SIM_BUILD"]
QCOM = os.environ["SIM_PHONE"] == "xqbt52"     # the Xperia 10 III, else the Jolla Phone
VARIANT = "-xqbt52" if QCOM else ""
HALSIM = BUILD + "/halsim" + VARIANT + ".so"
RIL = ("/org/sailfishos/audiosystempassthrough", "org.SailfishOS.AudioSystemPassthrough")
MIC_HZ = 500                                   # halsim.c's in_read
VSID = ("297816064", "299651072")              # a SIM each, the HAL's VOICEMMODE1 and 2
ROOT = "/var/lib/nemo-pulseaudio-parameters/algs/mainvolume/"
FIFO = "/dev/input/event0"
QEMU = "/usr/bin/qemu-aarch64-static"
MV = ("/com/meego/mainvolume2", "com.Meego.MainVolume2")
SR = ("/org/pulseaudio/stream_restore1", "org.PulseAudio.Ext.StreamRestore1")
PROPS = "org.freedesktop.DBus.Properties"
RATE = 48000
# A 500 Hz square wave: its peak is its level, whatever the gain.
BLOCK = array.array("h", [s for i in range(RATE // 10)
                          for s in [16423 if (i // 48) % 2 else -16423] * 2]).tobytes()


class Failed(Exception):
    pass


class Known(Failed):
    """A fault of the phone's, not of what is tested: told, and no failure."""


def steps(route, kind="media"):
    """A route's volume steps in dB, from the same tables Tenrai reads."""
    with open(ROOT + route, encoding="utf-8") as f:
        line = re.search(r'mainvolume\.%s = "([^"]*)"' % kind, f.read()).group(1)
    return [int(p.split(":")[1]) / 100 for p in line.split(",")]


class Phone:
    def __init__(self, name, ohmd=False):
        self.ohmd = ohmd          # the phone's own, not the fake one
        self.dir = "/sim/" + name
        self.log = self.dir + "/phone.log"
        self.jack_file = self.dir + "/jack"
        self.procs, self.tones = {}, []
        self.fifo = self.peer = None
        self.signals = []
        self.line = False         # the modem has a call
        for d in ("run/pulse", "state", "cfg", "data/wireplumber/scripts/monitors",
                  "data/wireplumber/scripts/tenrai", "spa/droid"):
            os.makedirs(self.dir + "/" + d)
        for d in ("pipewire", "wireplumber"):
            shutil.copytree(SRC + "/dist/" + d, self.dir + "/cfg/" + d)
        scripts = self.dir + "/data/wireplumber/scripts/"
        shutil.copy(SRC + "/droid/wireplumber/droid.lua", scripts + "monitors/")
        shutil.copy(SRC + "/sailfish/policy.lua", scripts + "tenrai/")
        # WirePlumber's scripts with our package's patch, over the PC's own
        for d in ("lib", "linking"):
            shutil.copytree(SRC + "/wireplumber/upstream/src/scripts/" + d, scripts + d)
        for name in sorted(glob.glob(SRC + "/wireplumber/rpm/*.patch")):
            subprocess.run(["patch", "-s", "-p3", "-d", scripts, "-i", name], check=True)
        shutil.copy(BUILD + "/droid" + VARIANT + "/libspa-droid.so", self.dir + "/spa/droid/")
        with open(self.log, "w", encoding="utf-8"):
            pass
        self.env = dict(
            os.environ, XDG_RUNTIME_DIR=self.dir + "/run", XDG_STATE_HOME=self.dir + "/state",
            XDG_CONFIG_HOME=self.dir + "/cfg", XDG_DATA_HOME=self.dir + "/data",
            SPA_PLUGIN_DIR=self.dir + "/spa:/usr/lib/spa-0.2",
            WIREPLUMBER_MODULE_DIR=BUILD + "/sailfish:/usr/lib/wireplumber-0.5",
            GIO_USE_VFS="local", SIM_LOG=self.log, SIM_JACK=self.jack_file)

    # --- processes ---

    def spawn(self, name, *cmd, **env):
        out = open("%s/%s.log" % (self.dir, name), "a", encoding="utf-8")
        self.procs[name] = subprocess.Popen(cmd, env=dict(self.env, **env), stdout=out,
                                            stderr=out, stdin=subprocess.DEVNULL)

    def bus(self, kind):
        addr = "unix:path=%s/run/%s-bus" % (self.dir, kind)
        self.spawn(kind + "-bus", "dbus-daemon", "--session", "--nofork", "--nopidfile",
                   "--address=" + addr)
        self.env["DBUS_%s_BUS_ADDRESS" % kind.upper()] = addr
        wait("the %s bus" % kind, lambda: os.path.exists(addr[10:]))
        return addr

    def start(self):
        self.set_jack(0)
        if not os.path.exists(FIFO):
            os.mkfifo(FIFO)
        self.fifo = os.open(FIFO, os.O_RDWR | os.O_NONBLOCK)
        system = self.bus("system")
        self.bus("session")
        self.system = dbus.bus.BusConnection(system)
        if self.ohmd:
            self.env["SIM_OHMD"] = "1"
            self.spawn("ohmd", "bwrap", "--ro-bind", "/ohm", "/", "--proc", "/proc", "--dev", "/dev",
                       "--tmpfs", "/tmp", "--tmpfs", "/var", "--dir", "/var/lib/ohm",
                       "--bind", "/sim", "/sim", "--ro-bind", QEMU, "/qemu", "--setenv",
                       "LD_LIBRARY_PATH", glob.glob("/ohm/usr/lib64/swipl-*/lib/aarch64")[0][4:],
                       "/qemu", "/usr/sbin/ohmd", "--no-daemon", "--mlock=none")
            wait("ohmd", lambda: self.system.name_has_owner("org.freedesktop.ohm"), 20)
        self.spawn("fakephone", "/usr/bin/python3", SRC + "/test/phone-sim/fakephone.py")
        self.expect("phone ready")
        self.start_pipewire()
        self.start_wireplumber()

    def start_pipewire(self):
        self.spawn("pipewire", "pipewire", LD_PRELOAD=HALSIM)
        wait("pipewire", lambda: os.path.exists(self.dir + "/run/pipewire-0"))
        self.spawn("pulse", "pipewire-pulse")

    def start_wireplumber(self):
        since = self.mark()
        self.spawn("wireplumber", "wireplumber", LD_PRELOAD=HALSIM,
                   WIREPLUMBER_DEBUG="2,m-sailfish:5,s-tenrai:4,s-monitors:4," + os.environ["SIM_DEBUG"])
        if not self.ohmd:
            self.expect("ohm device droid|ohm device voicecall -1 1", since)
        wait("droid-sink as the default", lambda: self.default_sink() == "droid-sink")
        # The policy's first pick of the routes.
        wait("the loopbacks", lambda: "role.emergency" in self.pactl("list", "short", "sinks"))
        time.sleep(0.5)
        self.peer = None

    def kill(self, name, sig=signal.SIGKILL):
        p = self.procs.pop(name)
        p.send_signal(sig)
        return p.wait(10)

    def stop(self):
        for t in list(self.tones):
            t.stop()
        for name in ("wireplumber", "pulse", "pipewire"):
            if name in self.procs:
                self.kill(name, signal.SIGTERM)
        for name in list(self.procs):
            self.kill(name)
        if self.fifo is not None:
            os.close(self.fifo)

    def crashed(self):
        """What no case may leave behind: a dead daemon, a script error."""
        bad = ["%s died (%s)" % (n, p.returncode) for n, p in self.procs.items()
               if p.poll() is not None]
        with open(self.dir + "/wireplumber.log", encoding="utf-8", errors="replace") as f:
            bad += [line.strip() for line in f
                    if re.search(r"stack traceback|attempt to |CRITICAL|\.lua:\d+: ", line)]
        return bad

    # --- the logs ---

    def lines(self, since=0):
        with open(self.log, encoding="utf-8") as f:
            return f.read().splitlines()[since:]

    def mark(self):
        return len(self.lines())

    def expect(self, regex, since=0, timeout=WAIT):
        wait("'%s'" % regex, lambda: any(re.search(regex, s) for s in self.lines(since)), timeout)

    def never(self, regex, since):
        hit = [s for s in self.lines(since) if re.search(regex, s)]
        if hit:
            raise Failed("not expected: " + hit[0])

    def hal(self):
        """The HAL's state, from its log since the last start of PipeWire."""
        new = lambda: {"mode": "normal", "outs": {}, "ins": {}, "params": {}, "voice": None,
                       "line": None, "muted": False}
        st = new()
        for line in self.lines():
            w = line.split()
            if w[1] != "hal":
                continue
            what, a = w[2], w[3:]
            if what == "open":
                st = new()
            elif what == "open-out":
                st["outs"][a[0]] = {"port": a[1], "device": a[2], "level": -120.0}
            elif what == "patch-out" and a[0] in st["outs"]:
                st["outs"][a[0]]["device"] = a[1]
            elif what == "level" and a[0] in st["outs"]:
                st["outs"][a[0]]["level"] = float(a[1])
            elif what == "close-out":
                st["outs"].pop(a[0], None)
            elif what in ("open-in", "patch-in"):
                st["ins"][a[0]] = {"device": a[1], "source": a[2]}
            elif what == "close-in":
                st["ins"].pop(a[0], None)
            elif what == "mode":
                st["mode"] = a[0]
            elif what in ("voice-start", "voice-route"):
                st["line"] = a[-1]
            elif what == "voice-stop":
                st["line"] = None
            elif what == "mic-mute":
                st["muted"] = a[0] == "1"
            elif what == "voice-volume":
                st["voice"] = float(a[0])
            elif what == "param" and "=" in a[0]:
                k, v = a[0].rstrip(";").split("=", 1)
                st["params"][k] = v
                if k == "Set_SpeechCall_UL_Mute":
                    st["muted"] = v == "1"
        return st

    # --- checks ---

    def heard(self, device, db, port="primary"):
        """The tone comes out of this output, this loud (to 1 dB)."""
        want = TONE + db

        def ok():
            return any(o["port"] == port and o["device"] == device and
                       (abs(o["level"] - want) < 1.0 or (want < -80 and o["level"] < -80))
                       for o in self.hal()["outs"].values())
        wait("%s at %.1f dB" % (device, want), ok, now=lambda: self.hal()["outs"])

    def silent(self):
        wait("silence", lambda: all(o["level"] < SILENT for o in self.hal()["outs"].values()),
             now=lambda: self.hal()["outs"])

    def routed(self, mode, out=None, mic=None):
        def ok():
            st = self.hal()
            return st["mode"] == mode and \
                (not out or any(o["port"] == "primary" and o["device"] == out
                                for o in st["outs"].values())) and \
                (not mic or any(i["device"] == mic for i in st["ins"].values())) and \
                (not QCOM or st["line"] == (out if mode == "call" and out else st["line"]) and
                 (mode == "call") == bool(st["line"]))
        wait("HAL mode %s, %s, %s" % (mode, out, mic), ok, now=self.hal)

    def stays(self, seconds, regex, since=None):
        """Nothing like this in the logs for some time."""
        since = self.mark() if since is None else since
        time.sleep(seconds)
        self.never(regex, since)

    # --- what people and apps do ---

    def pactl(self, *args):
        return subprocess.run(("pactl",) + args, env=self.env, capture_output=True,
                              text=True, check=False, timeout=10).stdout

    def default_sink(self):
        return self.pactl("get-default-sink").strip()

    def play(self, name, *props, sink=None):
        return Tone(self, name, props, sink)

    def mic(self, seconds=1.0, *props, after=0.5):
        """What an app hears on the microphone for the last seconds: the level in dB, the pitch of
        the sound in it, and how much of the time there is none."""
        cmd = ["pacat", "-r", "--raw", "--format=s16le", "--rate=48000", "--channels=2",
               "--latency-msec=50", "--client-name=recorder"] + ["--property=" + p for p in props]
        p = subprocess.Popen(cmd, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        timer = threading.Timer(seconds + after + 5, p.kill)
        timer.start()
        data = p.stdout.read(int(RATE * 4 * (seconds + after)))
        timer.cancel()
        p.kill()
        p.wait()
        a = array.array("h", data[-(int(RATE * 4 * seconds) // 4 * 4):] or b"\0\0")
        peak = max(max(a), -min(a))
        left = a[::2]
        runs = [len(list(g)) for x, g in itertools.groupby(left, lambda v: (v > 0) - (v < 0)) if x]
        hz = RATE / 2 / statistics.median(runs) if runs else 0.0
        return (20 * math.log10(peak / 32768) if peak else -120.0), hz, left.count(0) / len(left)

    def mic_level(self, seconds=1.0, *props):
        return self.mic(seconds, *props)[0]

    def set_jack(self, state):
        """0 nothing, 1 headphones, 2 a headset with a microphone."""
        with open(self.jack_file, "w", encoding="utf-8") as f:
            f.write(str(state))
        if self.fifo is not None:
            os.write(self.fifo, b"\0" * 24)

    def sim(self, method, *args):
        self.system.call_blocking("sim.Phone", "/sim", "sim.Phone", method,
                                  {"Action": "sa{sv}", "HeadsetVolume": "q", "Android": "sb"}.get(method, ""), args)

    def ohm(self, name, **args):
        self.sim("Action", name, dbus.Dictionary(
            {k: dbus.Int32(v) if isinstance(v, int) else v for k, v in args.items()}, "sv"))

    def cellular(self, state, route=None):
        """The call screen: a call's state, and the output it chose."""
        if state == "inactive":
            self.modem(False)
        self.ohm("context", variable="call", value=state)
        if route:
            self.ohm("audio_route", type="sink", device=route)
        if state == "active":
            self.modem(True)

    def modem(self, on, sim=0):
        """Qualcomm's modem side tells the HAL of a call, as Jolla's helper hands it on:
        to the address tenrai-ril.service gives that helper."""
        if not QCOM or on == self.line:
            return
        self.line = on
        with open(SRC + "/dist/systemd/tenrai-ril.service", encoding="utf-8") as f:
            addr = re.search(r"_ADDRESS=(\S+)", f.read()).group(1).replace("%t", self.env["XDG_RUNTIME_DIR"])
        c = dbus.connection.Connection(addr)
        c.call_blocking(None, RIL[0], RIL[1], "set_parameters", "s",
                        ("vsid=%s;call_state=%d" % (VSID[sim], 2 if on else 1),))
        c.close()

    def bluetooth(self, on=True):
        since = self.mark()
        self.sim("Connect" if on else "Disconnect")
        if on:
            self.expect("bluez connected", since)
            wait("the headset as the default", lambda: "bluez" in self.default_sink())
        else:
            wait("the phone as the default", lambda: self.default_sink() == "droid-sink")

    # --- lipstick and ngfd: PulseAudio's D-Bus, on the module's own socket ---

    def pulse(self):
        if self.peer is None:
            session = dbus.bus.BusConnection(self.env["DBUS_SESSION_BUS_ADDRESS"])
            addr = session.call_blocking("org.pulseaudio.Server", "/org/pulseaudio/server_lookup1",
                                         PROPS, "Get", "ss",
                                         ("org.PulseAudio.ServerLookup1", "Address"))
            self.peer = dbus.connection.Connection(str(addr))
            self.peer.add_message_filter(self.on_message)
            for sig in ("StepsUpdated", "CallStateChanged", "MediaStateChanged",
                        "NotifyHighVolume", "NotifyListeningTime"):
                msg = dbus.lowlevel.MethodCallMessage(None, "/org/pulseaudio/core1", None,
                                                      "ListenForSignal")
                msg.append(MV[1] + "." + sig, dbus.Array([], "o"), signature="sao")
                self.peer.send_message_with_reply_and_block(msg, 5)
        return self.peer

    def on_message(self, _, msg):
        if isinstance(msg, dbus.lowlevel.SignalMessage):
            self.signals.append((msg.get_member(), [
                int(a) if isinstance(a, int) else str(a) for a in msg.get_args_list()]))
        return dbus.lowlevel.HANDLER_RESULT_NOT_YET_HANDLED

    def get(self, prop):
        return self.pulse().call_blocking(None, MV[0], PROPS, "Get", "ss", (MV[1], prop))

    def step(self, n):
        """A volume key: the step the volume bar moves to."""
        self.pulse().call_blocking(None, MV[0], PROPS, "Set", "ssv",
                                   (MV[1], "CurrentStep", dbus.UInt32(n)))

    def at_step(self, n, count=None):
        wait("step %s of %s" % (n, count), lambda: int(self.get("CurrentStep")) == n and
             (count is None or int(self.get("StepCount")) == count),
             now=lambda: "%s of %s" % (self.get("CurrentStep"), self.get("StepCount")))

    def level(self, entry, percent, mute=False):
        """ngfd sets the level of one of its sounds."""
        vol = dbus.UInt32(65536 * percent // 100)
        self.pulse().call_blocking(None, SR[0], SR[1], "AddEntry", "ssa(uu)bb",
                                   (entry, "", [(dbus.UInt32(0), vol)], mute, True))


class Tone:
    """A player: pacat with a tone at TONE dB."""

    def __init__(self, phone, name, props, sink):
        self.phone = phone
        cmd = ["pacat", "-p", "--raw", "--format=s16le", "--rate=48000", "--channels=2",
               "--latency-msec=100", "--client-name=" + name, "--stream-name=" + name]
        cmd += ["--property=" + p for p in props] + (["-d", sink] if sink else [])
        self.p = subprocess.Popen(cmd, env=phone.env, stdin=subprocess.PIPE,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        threading.Thread(target=self.feed, daemon=True).start()
        phone.tones.append(self)

    def feed(self):
        try:
            while True:
                self.p.stdin.write(BLOCK)
        except (OSError, ValueError):
            pass

    def stop(self):
        if self in self.phone.tones:
            self.phone.tones.remove(self)
        self.p.kill()
        self.p.wait()
        try:
            self.p.stdin.close()
        except OSError:      # what was still in the pipe
            pass


def wait(what, ok, timeout=WAIT, now=None):
    end = time.monotonic() + timeout
    while True:
        while GLib.MainContext.default().iteration(False):
            pass
        if ok():
            return
        if time.monotonic() > end:
            raise Failed("no %s after %d s%s" % (what, timeout, "; now: %s" % (now(),) if now else ""))
        time.sleep(0.05)


# --- the cases: each docstring is what it proves ---

IHF, LINEOUT, HP = steps("ihf"), steps("lineout"), steps("hp")
FIRST = 3      # the speaker's step nearest to Jolla's -25 dB, a new phone's level


def start(ph):
    """the phone starts: the HAL opened once, ohmd told, the usual nodes there"""
    sinks = ph.pactl("list", "short", "sinks") + ph.pactl("list", "short", "sources")
    for n in ("droid-sink", "droid-source", "droid-voip-sink", "droid-call-sink"):
        if n not in sinks:
            raise Failed("no " + n)
    if ("droid-fast-sink" in sinks) == QCOM:     # the Xperia's primary output is the fast one
        raise Failed("a droid-fast-sink on the Xperia, or none on the Jolla Phone")
    ph.expect("ohm register pulseaudio")
    ph.expect("ohm device ihf 1 -1")
    ph.expect("ohm device headset -1 0")
    if sum(" hal open" in s and "open-" not in s for s in ph.lines()) != 1:
        raise Failed("the HAL was not opened exactly once")


def music(ph):
    """music plays on the speaker, and the volume keys move it step by step"""
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[FIRST])
    ph.at_step(FIRST, len(IHF))
    for n in (5, 11, 1):
        ph.step(n)
        ph.heard("speaker", IHF[n])
    ph.step(0)
    ph.silent()


def untagged(ph):
    """a stream with no role, or pinned to the phone's sink, follows the volume keys too"""
    ph.step(6)
    t = ph.play("plain")
    ph.heard("speaker", IHF[6])
    t.stop()
    ph.silent()
    ph.play("pinned", "media.role=music", sink="droid-sink")
    ph.heard("speaker", IHF[6])


def alarm(ph):
    """an alarm rings with the media volume at 0, and ohmd hears of it"""
    ph.step(0)
    ph.play("music", "media.role=music")
    ph.play("clock", "event.id=alarm-clock-elapsed").p.poll()
    ph.heard("speaker", 0)
    ph.expect("ohm info media audio_playback alarm active")
    ph.tones[-1].stop()
    ph.silent()
    ph.expect("ohm info media audio_playback alarm inactive")


def ringtone(ph):
    """ngfd's ringtone plays at the level it set, and the music waits"""
    ph.level("x-ringtone-volume", 50)
    ph.step(11)
    ph.play("music", "media.role=music")
    ph.heard("speaker", 0)
    ring = ph.play("ring", "module-stream-restore.id=x-ringtone-volume")
    ph.heard("speaker", -18.1)     # 50 % on PulseAudio's cubic scale
    ring.stop()
    ph.heard("speaker", 0)


def headphones(ph):
    """headphones: the sound moves there and back, each output with its own volume"""
    ph.play("music", "media.role=music")
    ph.step(7)
    ph.heard("speaker", IHF[7])
    ph.set_jack(1)
    ph.heard("headphone", LINEOUT[8])        # -25 dB, the first time
    ph.expect("ohm device headphone -1 1")
    ph.step(10)
    ph.heard("headphone", LINEOUT[10])
    ph.set_jack(0)
    ph.heard("speaker", IHF[7])
    ph.expect("ohm device headphone -1 0")
    ph.set_jack(1)
    ph.heard("headphone", LINEOUT[10])


def headset(ph):
    """a wired headset: its microphone is used, an alarm still rings on the speaker"""
    ph.set_jack(2)
    ph.play("music", "media.role=music")
    ph.heard("headset", LINEOUT[8])
    if ph.mic_level() < -20:
        raise Failed("the microphone is silent")
    ph.routed("normal", "headset")
    if not any(" headset-mic " in s for s in ph.lines()):
        raise Failed("the headset's microphone was never opened")
    bell = ph.play("clock", "event.id=alarm-clock-elapsed")
    ph.heard("speaker", 0)
    bell.stop()
    ph.heard("headset", LINEOUT[8])


def loud(ph):
    """headphones left above the safe volume start at the safe step the next time"""
    ph.set_jack(1)
    ph.at_step(8, len(LINEOUT))
    ph.step(17)
    ph.at_step(17)
    time.sleep(1.5)                          # the state is saved with a delay
    ph.kill("wireplumber", signal.SIGTERM)
    ph.start_wireplumber()
    ph.at_step(11, len(LINEOUT))


def call(ph):
    """a phone call: HAL mode, earpiece, its own volume, speaker and mute buttons; the music comes back"""
    ph.step(6)
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[6])
    ph.cellular("active", "earpieceforcall")
    ph.routed("call", "earpiece")
    ph.expect("player pause")
    table = steps("hp", "call")
    ph.at_step(len(table) - 2, len(table))
    for n in (2, len(table) - 1):
        ph.step(n)
        want = 10 ** (table[n] / 20)
        wait("voice volume %.3f" % want, lambda w=want: abs((ph.hal()["voice"] or 9) - w) < 0.002,
             now=lambda: ph.hal()["voice"])
    ph.cellular("active", "ihfforcall")
    ph.routed("call", "speaker")
    ph.ohm("audio_mute", device="voicecall", mute="muted")
    wait("the mute", lambda: ph.hal()["muted"])
    ph.cellular("inactive", "ihf")
    ph.routed("normal", "speaker")
    wait("the mute gone", lambda: not ph.hal()["muted"])
    ph.expect("player play")
    ph.at_step(6, len(IHF))
    ph.heard("speaker", IHF[6])


def call_modem(ph):
    """the caller's voice starts with the modem's word, before or after the call screen's, on both SIMs"""
    for sim in (0, 1):
        ph.modem(True, sim)
        ph.stays(1, "voice-start")
        ph.ohm("context", variable="call", value="active")
        ph.ohm("audio_route", type="sink", device="earpieceforcall")
        ph.routed("call", "earpiece")
        ph.modem(False, sim)
        ph.cellular("inactive", "ihf")
        ph.routed("normal")
    ph.ohm("context", variable="call", value="active")
    ph.ohm("audio_route", type="sink", device="ihfforcall")
    wait("call mode", lambda: ph.hal()["mode"] == "call")
    ph.stays(1, "voice-start")
    ph.modem(True)
    ph.routed("call", "speaker")
    ph.cellular("active", "bthfpforcall")
    ph.routed("call", "sco")


def player(ph, method):
    """The user's own button on the music player."""
    dbus.bus.BusConnection(ph.env["DBUS_SESSION_BUS_ADDRESS"]).call_blocking(
        "org.mpris.MediaPlayer2.sim", "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player",
        method, "", ())


def call_user_pause(ph):
    """music the user played and paused again in a call stays paused after it"""
    ph.cellular("active", "earpieceforcall")
    ph.expect("player pause")
    player(ph, "Play")
    player(ph, "Pause")
    since = ph.mark()
    ph.cellular("inactive", "ihf")
    ph.routed("normal")
    ph.stays(2, "player play", since)


def unplug(ph):
    """headphones pulled out: the music player pauses; not when plugged in, nor with the sound on Bluetooth"""
    ph.set_jack(1)
    ph.expect("ohm device headphone -1 1")
    ph.stays(1, "player pause", 0)
    ph.set_jack(0)
    ph.expect("player pause")
    player(ph, "Play")
    ph.set_jack(1)
    ph.bluetooth()
    since = ph.mark()
    ph.set_jack(0)
    ph.stays(2, "player pause", since)


def unplug_in_call(ph):
    """headphones pulled out in a call: the music does not start on the speaker after it"""
    ph.set_jack(1)
    ph.cellular("active", "headphoneforcall")
    ph.expect("player pause")
    ph.set_jack(0)
    ph.expect("ohm device headphone -1 0")
    since = ph.mark()
    ph.cellular("inactive", "ihf")
    ph.routed("normal")
    ph.stays(2, "player play", since)


def mic_after_call(ph):
    """the microphone works before and after a call, also for an app that records through it"""
    if ph.mic_level() < -20:
        raise Failed("silent before the call")
    ph.cellular("active", "earpieceforcall")
    ph.routed("call", "earpiece")
    rec = threading.Thread(target=ph.mic_level, args=(4,))
    rec.start()
    time.sleep(1.5)
    ph.cellular("inactive", "ihf")
    ph.routed("normal")
    if ph.mic_level() < -20:
        raise Failed("silent after the call, with a recorder open in it")
    rec.join()
    if ph.mic_level() < -20:
        raise Failed("silent after the call")


def voip(ph):
    """an app's call: communication mode, earpiece, the VoIP volume steps, and it ends by itself"""
    ph.step(6)
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[6])
    t = ph.play("app", "media.role=phone")
    ph.routed("communication", "earpiece")
    ph.expect("player pause")
    ph.at_step(5, 10)                        # -16 dB, the first time
    ph.step(8)
    ph.heard("earpiece", steps("hp", "voip")[8])
    since = ph.mark()
    ph.stays(4, "hal mode", since)           # no flapping
    t.stop()
    ph.routed("normal", "speaker")
    ph.expect("player play")
    ph.heard("speaker", IHF[6])


def voip_mic(ph):
    """the microphone in an app's call, opened in it or before it: the app hears it, whole, at the right pitch"""
    def heard(what, got):
        if got[0] < -20 or abs(got[1] - MIC_HZ) > MIC_HZ / 20 or got[2] > 0.1:
            raise Failed("%s: the microphone at %.0f dB, %.0f Hz (%d wanted), silent %.0f %% of the time" % (
                what, got[0], got[1], MIC_HZ, got[2] * 100))

    t = ph.play("app", "media.role=phone")
    ph.routed("communication", "earpiece")
    heard("opened in the call", ph.mic(1.0, "media.role=phone", after=1))
    t.stop()
    ph.routed("normal", "speaker")
    got = []
    rec = threading.Thread(target=lambda: got.append(ph.mic(1.0, "media.role=phone", after=6)))
    rec.start()
    time.sleep(1.5)
    t = ph.play("app", "media.role=phone")
    ph.routed("communication", "earpiece", "mic")
    rec.join()
    heard("opened before the call", got[0])
    t.stop()
    ph.routed("normal", "speaker")
    heard("after the call", ph.mic(1.0, after=1))


def voip_speaker(ph):
    """the app's speaker button in its call wins, until the call ends"""
    t = ph.play("app", "media.role=phone")
    ph.routed("communication", "earpiece")
    ph.pactl("set-sink-port", "droid-sink", "output-speaker")
    ph.routed("communication", "speaker")
    ph.stays(2, "patch-out \\d+ earpiece")
    t.stop()
    ph.routed("normal", "speaker")
    ph.play("app", "media.role=phone")
    ph.routed("communication", "earpiece")


def android_call(ph):
    """an Android app's call: the HAL stays in normal mode, the sound goes to the earpiece"""
    since = ph.mark()
    android_tone(ph)
    android_mic(ph)
    ph.routed("normal", "earpiece")
    ph.never("hal mode communication", since)
    ph.kill("android mic")
    ph.routed("normal", "speaker")


def bluetooth(ph):
    """a Bluetooth headset: music moves there and back, volume goes to the headset itself"""
    ph.step(6)
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[6])
    ph.bluetooth()
    ph.expect("a2dp sound")
    ph.silent()
    ph.expect("ohm device bta2dp 1 -1")
    since = ph.mark()
    ph.step(12)
    ph.at_step(12, len(steps("bta2dp")))
    ph.expect(r"set Volume \d+", since)
    ph.bluetooth(False)
    ph.heard("speaker", IHF[6])
    ph.expect("ohm device bta2dp 0 -1", since)


def bluetooth_button(ph):
    """the headset's own volume button moves the phone's volume bar"""
    ph.bluetooth()
    ph.play("music", "media.role=music")
    ph.expect("a2dp sound")
    since = ph.mark()
    ph.step(10)
    ph.at_step(10)
    ph.expect(r"set Volume \d+", since)      # or the phone's own step comes after the button's
    ph.sim("HeadsetVolume", dbus.UInt16(127))
    ph.at_step(len(steps("bta2dp")) - 1)


def bluetooth_ringtone(ph):
    """a ringtone and an alarm ring on the phone while the music is on the headset"""
    ph.bluetooth()
    ph.play("music", "media.role=music")
    ph.expect("a2dp sound")
    ring = ph.play("ring", "event.id=phone-incoming-call")
    ph.heard("speaker", 0)
    ring.stop()
    ph.silent()
    ph.play("clock", "event.id=alarm-clock-elapsed")
    ph.heard("speaker", 0)


def bluetooth_call(ph):
    """a phone call on the headset: its call link held, the HAL on Bluetooth, music back after"""
    ph.bluetooth()
    ph.play("music", "media.role=music")
    ph.expect("a2dp sound")
    since = ph.mark()
    ph.cellular("active", "bthfpforcall")
    ph.routed("call", "sco")
    ph.expect("sco acquired", since)
    wait("BT_SCO on", lambda: ph.hal()["params"].get("BT_SCO") == "on",
         now=lambda: ph.hal()["params"])
    ph.stays(3, "sco closed", since)
    ph.cellular("active", "earpieceforcall")
    ph.routed("call", "earpiece")
    since = ph.mark()
    ph.cellular("active", "bthfpforcall")
    ph.routed("call", "sco")
    ph.expect("sco acquired", since)     # or there is no link to close below
    since = ph.mark()
    ph.cellular("inactive", "bta2dp")
    ph.routed("normal")
    ph.expect("sco closed", since)
    ph.expect("a2dp sound", since)


def bluetooth_voip(ph):
    """an app's call takes the headset by itself and gives the music back"""
    ph.bluetooth()
    ph.play("music", "media.role=music")
    ph.expect("a2dp sound")
    since = ph.mark()
    t = ph.play("app", "media.role=phone")
    ph.routed("communication", "sco")
    ph.expect("sco acquired", since)
    ph.stays(4, "sco closed|hal mode normal", since)
    t.stop()
    ph.routed("normal")
    ph.expect("sco closed", since)
    ph.expect("a2dp sound", since)


def usb(ph):
    """a USB DAC takes the music and gives it back; ohmd is told"""
    ph.step(6)
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[6])
    dac = "alsa_output.usb-Generic_USB-C_Dongle-00.analog-stereo"
    subprocess.run(["pw-cli", "create-node", "adapter",
                    "{ factory.name=support.null-audio-sink node.name=%s media.class=Audio/Sink "
                    "device.api=alsa object.linger=true audio.position=[ FL FR ] "
                    "priority.session=1109 priority.driver=1109 }" % dac],
                   env=ph.env, stdout=subprocess.DEVNULL, check=True)
    wait("the DAC as the default", lambda: ph.default_sink() == dac)
    ph.silent()
    ph.expect("ohm device usbdevice -1 1")
    subprocess.run(["pw-cli", "destroy", dac], env=ph.env, stdout=subprocess.DEVNULL, check=True)
    ph.heard("speaker", IHF[6])
    ph.expect("ohm device usbdevice -1 0", ph.lines().index(
        next(s for s in ph.lines() if "usbdevice -1 1" in s)))


def limit(ph):
    """ohmd silences a group of apps and gives the volume back"""
    ph.step(6)
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[6])
    ph.ohm("volume_limit", group="player", limit=0)
    ph.silent()
    ph.ohm("volume_limit", group="player", limit=100)
    ph.heard("speaker", IHF[6])


def keepalive(ph):
    """the CPU is kept awake while sound runs, and only then"""
    ph.never("mce keepalive start", 0)
    t = ph.play("music", "media.role=music")
    ph.expect("mce keepalive start")
    t.stop()
    ph.expect("mce keepalive stop")


def crash(ph):
    """WirePlumber, then PipeWire, killed: sound and volume are back after the restart"""
    ph.step(8)
    time.sleep(1.5)
    ph.kill("wireplumber")
    ph.start_wireplumber()
    ph.at_step(8, len(IHF))
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[8])
    ph.tones[-1].stop()
    for name in ("pipewire", "pulse", "wireplumber"):
        ph.kill(name)
    os.unlink(ph.dir + "/run/pipewire-0")
    ph.start_pipewire()
    ph.start_wireplumber()
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[8])


def crash_in_call(ph):
    """WirePlumber killed in a call: the call's route is back when ohmd repeats its state"""
    ph.cellular("active", "ihfforcall")
    ph.routed("call", "speaker")
    ph.kill("wireplumber")
    ph.start_wireplumber()
    ph.cellular("active", "earpieceforcall")
    ph.routed("call", "earpiece")
    ph.cellular("inactive", "ihf")
    ph.routed("normal")


def crash_in_voip(ph):
    """WirePlumber killed in an app's call: the call goes on"""
    ph.play("app", "media.role=phone")
    ph.routed("communication", "earpiece")
    ph.kill("wireplumber")
    ph.start_wireplumber()
    ph.routed("communication", "earpiece")
    ph.tones[-1].stop()
    ph.routed("normal", "speaker")


def android_tone(ph):
    ph.play("music", "application.process.binary=appsupportaudio")


def android_mic(ph):
    ph.spawn("android mic", "pacat", "-r", "--raw", "--stream-name=record-voice",
             "--property=application.process.binary=appsupportaudio", "/dev/null")


def ohmd_start(ph):
    """the phone's own ohmd takes Tenrai in, and music plays and follows the volume keys"""
    ph.expect("ohmd ")
    ph.play("music", "media.role=music")
    ph.heard("speaker", IHF[FIRST])
    ph.step(6)
    ph.heard("speaker", IHF[6])


def ohmd_android_music(ph):
    """an Android app's music: ohmd grants it, it is heard, and follows the volume keys"""
    ph.sim("Android", "music", True)
    ph.expect("android sound granted 1")
    android_tone(ph)
    ph.step(6)
    ph.heard("speaker", IHF[6])


def android_call_from_silence(ph):
    """The bridge's order: the call's grant, the microphone, the caller's voice."""
    ph.sim("Android", "call", True)
    ph.expect("android voice granted 1")
    android_mic(ph)
    try:
        ph.expect("android sound granted 1", timeout=3)
    except Failed:
        raise Known("the phone's policy refuses the caller's voice: its aliencall does not share the sound") from None
    android_tone(ph)


def caller_on(ph, device):
    wait("the caller on " + device, lambda: any(
        o["device"] == device and o["level"] > -60 for o in ph.hal()["outs"].values()),
        now=lambda: ph.hal()["outs"])


def ohmd_android_call(ph):
    """an Android call from silence: ohmd grants the microphone and the caller's voice, on the earpiece"""
    ph.step(6)
    android_call_from_silence(ph)
    caller_on(ph, "earpiece")
    ph.never("hal mode communication", 0)
    ph.kill("android mic")
    ph.sim("Android", "call", False)
    ph.routed("normal", "speaker")


def ohmd_android_call_bluetooth(ph):
    """the same on a Bluetooth headset: the caller and the microphone on its call link, and it closes after"""
    ph.bluetooth()
    ph.step(10)
    since = ph.mark()
    android_call_from_silence(ph)
    caller_on(ph, "sco")
    ph.routed("normal", "sco", "sco-mic")
    ph.expect("sco acquired", since)
    ph.stays(3, "sco closed|hal mode communication", since)
    for t in list(ph.tones):
        t.stop()
    ph.kill("android mic")
    ph.sim("Android", "call", False)
    ph.expect("sco closed", since)
    ph.routed("normal")


def ohmd_android_call_joined(ph):
    """a headset that connects in the middle of an Android call takes it"""
    ph.step(6)
    android_call_from_silence(ph)
    caller_on(ph, "earpiece")
    since = ph.mark()
    ph.sim("Connect")
    caller_on(ph, "sco")
    ph.expect("sco acquired", since)
    ph.stays(3, "sco closed|hal mode communication", since)


def ohmd_headphones(ph):
    """headphones with the phone's own ohmd: the music moves to them; pulled out, the player pauses"""
    ph.play("music", "media.role=music")
    ph.step(7)
    ph.heard("speaker", IHF[7])
    ph.set_jack(1)
    ph.heard("headphone", LINEOUT[8])
    ph.stays(1, "player pause", 0)
    ph.set_jack(0)
    ph.expect("player pause")
    ph.heard("speaker", IHF[7])


def ohmd_voip_speaker(ph):
    """the speaker button in an app's call, with the phone's own ohmd: it wins until the call ends"""
    voip_speaker(ph)


def round_of(lines):
    """What a recorded round (tenrai-test.sh hal) came to: the outputs that held for a second and more,
    in order; the microphones that did; how the HAL's streams are; when a call's voice ran (Qualcomm)."""
    outs, mics, streams, voice = [], set(), set(), [False]
    mode, out, mic, since = "normal", None, None, 0.0
    where = {}                               # the open outputs, the last routed one last

    def held(now):
        if now - since > 1.5:
            if out and outs[-1:] != [(mode, out)]:
                outs.append((mode, out))
            if mic:
                mics.add((mode,) + mic)

    for line in lines:
        w = line.split()
        on = {"pcm": "VoiceMMode1" in line, "voice-start": True, "voice-stop": False}.get(
            w[2] if w[1] == "hal" else w[1], voice[-1])
        if on != voice[-1]:
            voice.append(on)
        if w[1] != "hal":
            continue
        what, a = w[2], w[3:]
        new = (mode, out, mic)
        if what == "mode":
            new = (a[0], out, mic)
        elif what in ("open-out", "patch-out", "close-out"):
            where.pop(a[0], None)
            if what != "close-out":
                where[a[0]] = a[2 if what == "open-out" else 1]
            new = (mode, next(reversed(where.values()), None), mic)
        elif what in ("open-in", "patch-in"):
            new = (mode, out, (a[1], a[2]))
        elif what == "close-in":
            new = (mode, out, None)
        if what in ("open-in", "open-out"):
            streams.add((what,) + tuple(x for x in a if re.match("rate|mask|buffer|latency", x)))
        if new != (mode, out, mic):
            held(float(w[0]))
            (mode, out, mic), since = new, float(w[0])
    held(float(lines[-1].split()[0]))
    return outs, mics, streams, voice


def hal_recorded(ph):
    """the round recorded on the phone's real HAL: Tenrai asks the fake one for the same, and gets the same"""
    def say(key, value):
        subprocess.run(["pw-metadata", "-n", "tenrai", "0", key, value], env=ph.env,
                       stdout=subprocess.DEVNULL, check=True)

    def mic(name, role, seconds):
        ph.spawn(name, "pacat", "-r", "--raw", "--property=media.role=" + role, "/dev/null")
        time.sleep(seconds)
        ph.kill(name)

    ph.play("music", "media.role=music")
    time.sleep(4)
    mic("recorder", "music", 3)
    for jack in ("headphone", "none"):
        say("jack", jack)
        time.sleep(3)
    with open(SRC + "/test/phone-sim/hal-%s.log" % os.environ["SIM_PHONE"], encoding="utf-8") as f:
        real = [s for s in f.read().splitlines() if s]
    for _ in range(2 if any("step app-call-first" in s for s in real) else 1):
        t = ph.play("app", "media.role=phone")
        mic("app-mic", "phone", 5)
        t.stop()
        time.sleep(4)                        # as the round: the policy holds a call 2 s
    if any("step app-call-fast" in s for s in real):
        t = ph.play("app", "media.role=phone", sink="droid-fast-sink")
        time.sleep(9)
        ph.pactl("set-sink-port", "droid-sink", "output-speaker")
        time.sleep(4)
        t.stop()
        time.sleep(4)
    say("call.route", "earpieceforcall")
    say("call", "cellular")
    time.sleep(4)
    ph.modem(True)
    time.sleep(3)
    for route in ("ihfforcall", "bthfpforcall"):
        say("call.route", route)
        time.sleep(3)
    ph.modem(False)
    time.sleep(2)
    say("call", "none")
    time.sleep(3)
    mic("recorder", "music", 3)
    time.sleep(1)
    for what, there, here in zip(("outputs", "microphones", "streams", "a call's voice"), round_of(real), round_of(ph.lines())):
        if there != here:
            raise Failed("%s: the phone %s; here %s" % (what, there, here))


CASES = [start, hal_recorded, music, untagged, alarm, ringtone, headphones, headset, loud, unplug, call,
         call_user_pause, unplug_in_call,
         mic_after_call, voip, voip_mic, voip_speaker, android_call, bluetooth, bluetooth_button,
         bluetooth_ringtone, bluetooth_call, bluetooth_voip, usb, limit, keepalive, crash,
         crash_in_call, crash_in_voip, ohmd_start, ohmd_android_music, ohmd_android_call,
         ohmd_android_call_bluetooth, ohmd_android_call_joined, ohmd_headphones, ohmd_voip_speaker]


def main():
    args = [a for a in sys.argv[1:] if a != "-k"]
    cases = CASES
    if os.path.exists("/app/cases.py"):      # phone-sim.sh -a
        sys.modules["sim"] = sys.modules[__name__]
        sys.path.insert(0, "/app")
        cases = importlib.import_module("cases").CASES
    else:                                    # and the real apps' (apps.py)
        sys.modules["sim"] = sys.modules[__name__]
        cases = CASES + [call_modem] * QCOM + importlib.import_module("apps").APP_CASES
    if "-l" in args:
        for c in cases:
            print("%-20s %s" % (c.__name__, c.__doc__))
        return 0
    unknown = set(args) - {c.__name__ for c in cases}
    if unknown:
        print("phone-sim: no case " + " ".join(sorted(unknown)))
        return 2
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bad = 0
    for case in cases:
        if args and case.__name__ not in args:
            continue
        ohmd = case.__name__.startswith("ohmd_")
        if ohmd and not (os.path.exists("/ohm/usr/sbin/ohmd") and os.path.exists(QEMU)):
            print("SKIP  %-18s not run (no build/ohmd: test/phone-sim/ohmd.sh PHONE; or no %s)"
                  % (case.__name__, QEMU), flush=True)
            continue
        ph = Phone(case.__name__, ohmd)
        why, known = [], None
        try:
            ph.start()
            case(ph)
        except Known as e:
            known = e
        except (Failed, dbus.DBusException, OSError, subprocess.SubprocessError) as e:
            why.append(str(e))
        why += ph.crashed()
        ph.stop()
        print("%-5s %-18s %s" % ("FAIL" if why else "KNOWN" if known else "ok", case.__name__, case.__doc__), flush=True)
        for w in why + ([str(known)] if known else []):
            print("      " + w, flush=True)
        bad += bool(why)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
