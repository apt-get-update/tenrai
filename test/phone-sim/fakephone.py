#!/usr/bin/python3
"""The phone's system services for test/phone-sim.sh, on private D-Buses.

System bus: ohmd (policy), mce (keepalive), BlueZ and oFono (one headset with
A2DP and HFP). Session bus: one MPRIS player. The test drives them through the
object /sim (interface sim.Phone); what Tenrai asks of them is one line each
in $SIM_LOG.

With $SIM_OHMD the phone's own ohmd runs instead of the fake one (run.py
starts it): its decisions are logged, and App Support's sound bridge asks it.
"""
import os
import socket
import time

import dbus
import dbus.lowlevel
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

ADAPTER = "/org/bluez/hci0"
ADDR = "00:11:22:33:44:55"
HEADSET = "AA:BB:CC:DD:EE:FF"
DEV = ADAPTER + "/dev_" + HEADSET.replace(":", "_")
SEP = DEV + "/sep1"
FD = SEP + "/fd0"
CARD = "/card_1"
A2DP_SRC = "0000110a-0000-1000-8000-00805f9b34fb"
A2DP_SINK = "0000110b-0000-1000-8000-00805f9b34fb"
HFP_HF = "0000111e-0000-1000-8000-00805f9b34fb"
HFP_AG = "0000111f-0000-1000-8000-00805f9b34fb"
PROPS = "org.freedesktop.DBus.Properties"
SBC_CAPS = dbus.Array([dbus.Byte(b) for b in (0xFF, 0xFF, 2, 53)], "y")

LOG = open(os.environ["SIM_LOG"], "a", buffering=1)


def note(text):
    LOG.write("%.3f phone %s\n" % (time.monotonic(), text))


def text(v):
    """A D-Bus value as plain text for the log."""
    if isinstance(v, (dbus.Array, tuple, list)):
        return " ".join(text(x) for x in v)
    return str(int(v)) if isinstance(v, (dbus.Boolean, dbus.Byte)) else str(v)


class Props(dbus.service.Object):
    """An object with properties: iface -> {name: value}."""

    def __init__(self, bus, path, ifaces):
        super().__init__(bus, path)
        self.path, self.ifaces = path, ifaces

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        return self.ifaces[iface][name]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        return self.ifaces.get(iface, {})

    @dbus.service.method(PROPS, in_signature="ssv")
    def Set(self, iface, name, value):
        note("set %s %s" % (name, text(value)))
        self.change(iface, name, value)

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    def change(self, iface, name, value):
        self.ifaces[iface][name] = value
        self.PropertiesChanged(iface, {name: value}, dbus.Array([], "s"))


# --- ohmd and mce ---


class Ohm(dbus.service.Object):
    @dbus.service.method("com.nokia.policy", in_signature="sas")
    def register(self, name, signals):
        note("ohm register %s" % name)


class OhmDevices(dbus.service.Object):
    @dbus.service.method("com.sailfish.policy", in_signature="a(sii)")
    def deviceStateChangedMany(self, states):
        for s in states:
            note("ohm device %s" % text(s))

    @dbus.service.method("com.sailfish.policy", in_signature="sii")
    def deviceStateChanged(self, name, driver, available):
        note("ohm device %s %d %d" % (name, driver, available))


class Bridge:
    """App Support's sound bridge, as its log shows it (17/12/2026, 1.11.0).

    A resource set of class player for what Android plays. A call (Android's
    mode 3) tears it down and takes one of class aliencall; the caller's voice
    is one more Android sound, so it asks for player again. Both ask for the
    sound alone: the process runs with "-m output" (its cmdline, both phones),
    the microphone is another one's. Only what ohmd grants may be played: it is
    noted.
    """
    MANAGER = ("org.maemo.resource.manager", "/org/maemo/resource/manager",
               "org.maemo.resource.manager")
    REGISTER, UNREGISTER, ACQUIRE, RELEASE, STATUS = 0, 1, 3, 4, 9    # libresource's res-msg.h
    PLAYBACK = 1

    def __init__(self, bus):
        self.bus, self.count, self.sets = bus, 0, {}
        bus.add_message_filter(self.on_message)

    def send(self, member, kind, id_, *args, sig="iuu", then=None):
        self.count += 1
        msg = dbus.lowlevel.MethodCallMessage(*self.MANAGER, member)
        msg.append(kind, id_, self.count, *args, signature=sig)
        self.bus.send_message_with_reply(msg, lambda reply: then and then())

    def take(self, name, klass, resources):
        self.count += 1
        id_ = self.sets[name] = self.count
        self.send("register", self.REGISTER, id_, resources, 0, 0, 0, str(os.getpid()), klass, 0,
                  sig="iuuuuuussu", then=lambda: self.send("acquire", self.ACQUIRE, id_))

    def drop(self, name):
        if name in self.sets:
            id_ = self.sets.pop(name)
            self.send("release", self.RELEASE, id_)
            self.send("unregister", self.UNREGISTER, id_)

    def on_message(self, _, msg):
        if msg.get_interface() != "org.maemo.resource.client":
            return dbus.lowlevel.HANDLER_RESULT_NOT_YET_HANDLED
        _, id_, reqno, resources = [int(a) for a in msg.get_args_list()]
        name = next((n for n, i in self.sets.items() if i == id_), None)
        if name and msg.get_member() == "grant":
            note("android %s granted %d" % (name, resources))
        if not msg.get_no_reply():
            reply = dbus.lowlevel.MethodReturnMessage(msg)
            reply.append(self.STATUS, id_, reqno, 0, "OK", signature="iuuis")
            self.bus.send_message(reply)
        return dbus.lowlevel.HANDLER_RESULT_HANDLED

    def music(self, on):
        if on:
            self.take("sound", "player", self.PLAYBACK)
        else:
            self.drop("sound")

    def call(self, on):
        self.drop("sound")
        if on:
            self.take("voice", "aliencall", self.PLAYBACK)
            self.take("sound", "player", self.PLAYBACK)
        else:
            self.drop("voice")


class Mce(dbus.service.Object):
    IFACE = "com.nokia.mce.request"

    @dbus.service.method(IFACE, in_signature="s", out_signature="i")
    def req_cpu_keepalive_period(self, who):
        return 60

    @dbus.service.method(IFACE, in_signature="s")
    def req_cpu_keepalive_start(self, who):
        note("mce keepalive start")

    @dbus.service.method(IFACE, in_signature="s")
    def req_cpu_keepalive_stop(self, who):
        note("mce keepalive stop")


# --- BlueZ and oFono ---


def drain(sock, what):
    """Reads the headset's end of a link; notes the first sound and the end."""
    seen = []

    def on(_, cond):
        data = b""
        if cond & GLib.IO_IN:
            data = sock.recv(4096)
            if data and not seen:
                seen.append(True)
                note("%s sound" % what)
        if data:
            return True
        note("%s closed" % what)
        sock.close()
        return False

    GLib.io_add_watch(sock.fileno(), GLib.IO_IN | GLib.IO_HUP, on)


class Adapter(Props):
    def __init__(self, bus, bluez):
        self.bluez = bluez
        super().__init__(bus, ADAPTER, {
            "org.bluez.Adapter1": {
                "Address": ADDR, "Name": "phone", "Alias": "phone",
                "Class": dbus.UInt32(0x5A020C), "Powered": True,
                "UUIDs": dbus.Array([A2DP_SRC, HFP_AG], "s")},
            "org.bluez.Media1": {"SupportedUUIDs": dbus.Array([A2DP_SRC, A2DP_SINK], "s")},
        })

    @dbus.service.method("org.bluez.Media1", in_signature="oa{sv}", sender_keyword="sender")
    def RegisterApplication(self, path, options, sender):
        # Real BlueZ asks the application for its endpoints before it answers.
        self.bluez.bus.call_async(
            sender, path, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", "", (),
            lambda objs: self.bluez.application(sender, objs), lambda e: note("bluez app %s" % e))

    @dbus.service.method("org.bluez.Media1", in_signature="oa{sv}")
    def RegisterPlayer(self, path, props):
        pass

    @dbus.service.method("org.bluez.Media1", in_signature="o")
    def UnregisterApplication(self, path):
        pass


class Device(Props):
    @dbus.service.method("org.bluez.Device1", in_signature="s")
    def ConnectProfile(self, uuid):
        pass

    @dbus.service.method("org.bluez.Device1", in_signature="s")
    def DisconnectProfile(self, uuid):
        pass


class Transport(Props):
    IFACE = "org.bluez.MediaTransport1"

    @dbus.service.method(IFACE, out_signature="hqq")
    def Acquire(self):
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        drain(ours, "a2dp")
        fd = dbus.types.UnixFd(theirs.fileno())
        theirs.close()
        self.change(self.IFACE, "State", "active")
        note("a2dp acquired")
        return fd, dbus.UInt16(672), dbus.UInt16(672)

    @dbus.service.method(IFACE)
    def Release(self):
        self.change(self.IFACE, "State", "idle")


class Card(dbus.service.Object):
    """oFono's HFP audio card of the headset."""

    def __init__(self, bus, bluez):
        super().__init__(bus, CARD)
        self.bluez = bluez

    @dbus.service.method("org.ofono.HandsfreeAudioCard", out_signature="hy")
    def Acquire(self):
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        drain(ours, "sco")
        fd = dbus.types.UnixFd(theirs.fileno())
        theirs.close()
        note("sco acquired")
        return fd, dbus.Byte(self.bluez.codec)


class Root(dbus.service.Object):
    """/ : BlueZ's object manager, and oFono's HandsfreeAudioManager."""

    HFP = "org.ofono.HandsfreeAudioManager"
    OM = "org.freedesktop.DBus.ObjectManager"

    def __init__(self, bus):
        super().__init__(bus, "/")
        self.bus = bus
        self.endpoint = None      # the sound server's SBC source endpoint
        self.objects = {}
        self.card = None
        self.codec = 1
        self.connected = False
        self.adapter = self.add(Adapter(bus, self), quiet=True)

    def add(self, obj, quiet=False):
        self.objects[obj.path] = obj
        if not quiet:
            self.InterfacesAdded(obj.path, obj.ifaces)
        return obj

    def drop(self, path):
        obj = self.objects.pop(path, None)
        if obj:
            self.InterfacesRemoved(path, list(obj.ifaces))
            obj.remove_from_connection()

    @dbus.service.method(OM, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {p: o.ifaces for p, o in self.objects.items()}

    @dbus.service.signal(OM, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass

    @dbus.service.method(HFP, in_signature="oay")
    def Register(self, agent, codecs):
        self.codec = int(codecs[-1])

    @dbus.service.method(HFP, out_signature="a(oa{sv})")
    def GetCards(self):
        return [(CARD, self.card_props())] if self.card else dbus.Array([], "(oa{sv})")

    @dbus.service.signal(HFP, signature="oa{sv}")
    def CardAdded(self, path, props):
        pass

    @dbus.service.signal(HFP, signature="o")
    def CardRemoved(self, path):
        pass

    @staticmethod
    def card_props():
        # gateway: the phone's side of the link
        return {"RemoteAddress": HEADSET, "LocalAddress": ADDR, "Type": "gateway"}

    def application(self, sender, objs):
        for path, ifaces in objs.items():
            ep = ifaces.get("org.bluez.MediaEndpoint1")
            if ep and ep["UUID"].lower() == A2DP_SRC and int(ep["Codec"]) == 0:
                self.endpoint = (sender, path)
        note("bluez endpoint %s" % (self.endpoint[1] if self.endpoint else "none"))
        if self.connected and FD not in self.objects:
            self.configure()

    def connect(self):
        self.connected = True
        self.add(Device(self.bus, DEV, {"org.bluez.Device1": {
            "Address": HEADSET, "Name": "Sim headset", "Alias": "Sim headset",
            "Adapter": dbus.ObjectPath(ADAPTER), "Icon": "audio-headset",
            "Class": dbus.UInt32(0x240404), "Paired": True, "Trusted": True,
            "Connected": True, "ServicesResolved": False,
            "UUIDs": dbus.Array([A2DP_SINK, HFP_HF], "s")}}))
        self.add(Props(self.bus, SEP, {"org.bluez.MediaEndpoint1": {
            "UUID": A2DP_SINK, "Codec": dbus.Byte(0), "Capabilities": SBC_CAPS,
            "Device": dbus.ObjectPath(DEV), "DelayReporting": False}}))
        if self.endpoint:
            self.configure()

    def configure(self):
        def selected(conf):
            props = {
                "Device": dbus.ObjectPath(DEV), "UUID": A2DP_SRC, "Codec": dbus.Byte(0),
                "Configuration": dbus.Array(conf, "y"), "State": "idle",
                "Volume": dbus.UInt16(64), "Endpoint": dbus.ObjectPath(SEP)}
            t = Transport(self.bus, FD, {Transport.IFACE: props})
            self.bus.call_async(sender, path, "org.bluez.MediaEndpoint1", "SetConfiguration",
                                "oa{sv}", (FD, props), lambda: done(t), failed)

        def done(t):
            self.add(t)
            self.card = Card(self.bus, self)
            self.CardAdded(CARD, self.card_props())
            self.objects[DEV].change("org.bluez.Device1", "ServicesResolved", dbus.Boolean(True))
            note("bluez connected")

        def failed(e):
            note("bluez failed %s" % e)

        sender, path = self.endpoint
        self.bus.call_async(sender, path, "org.bluez.MediaEndpoint1", "SelectConfiguration",
                            "ay", (SBC_CAPS,), selected, failed)

    def disconnect(self):
        self.connected = False
        if self.card:
            self.CardRemoved(CARD)
            self.card.remove_from_connection()
            self.card = None
        self.objects[DEV].change("org.bluez.Device1", "Connected", dbus.Boolean(False))
        for path in (FD, SEP, DEV):
            self.drop(path)


# --- a music player ---


class Player(Props):
    IFACE = "org.mpris.MediaPlayer2.Player"

    def __init__(self, bus):
        super().__init__(bus, "/org/mpris/MediaPlayer2", {
            self.IFACE: {"PlaybackStatus": "Playing"},
            "org.mpris.MediaPlayer2": {"Identity": "sim"}})

    @dbus.service.method(IFACE)
    def Pause(self):
        note("player pause")
        self.change(self.IFACE, "PlaybackStatus", "Paused")

    @dbus.service.method(IFACE)
    def Play(self):
        note("player play")
        self.change(self.IFACE, "PlaybackStatus", "Playing")


# --- the test's hand ---


class Sim(dbus.service.Object):
    IFACE = "sim.Phone"

    def __init__(self, bus, root):
        super().__init__(bus, "/sim")
        self.bus, self.root = bus, root

    @dbus.service.method(IFACE, in_signature="sa{sv}")
    def Action(self, name, args):
        """One decision of ohmd's, as its audio_actions signal carries it."""
        msg = dbus.lowlevel.SignalMessage("/com/nokia/policy/decision", "com.nokia.policy",
                                          "audio_actions")
        msg.append(dbus.UInt32(0), {"com.nokia.policy." + name: [list(args.items())]},
                   signature="ua{saa(sv)}")
        self.bus.send_message(msg)

    @dbus.service.method(IFACE, in_signature="sb")
    def Android(self, what, on):
        """An Android app starts or ends its music, or its call."""
        getattr(bridge, what)(on)

    @dbus.service.method(IFACE)
    def Connect(self):
        self.root.connect()

    @dbus.service.method(IFACE)
    def Disconnect(self):
        self.root.disconnect()

    @dbus.service.method(IFACE, in_signature="q")
    def HeadsetVolume(self, v):
        """The headset's own volume button."""
        self.root.objects[FD].change(Transport.IFACE, "Volume", dbus.UInt16(v))


def on_info(*args):
    note("ohm info %s" % text(args))


def on_decision(_, actions):
    """The real ohmd's decisions, one line each."""
    for name, rows in actions.items():
        for row in rows:
            note("ohmd %s %s" % (name.rsplit(".", 1)[-1],
                                 " ".join("%s=%s" % (k, text(v)) for k, v in row)))


dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
system, session = dbus.SystemBus(), dbus.SessionBus()
names = ["com.nokia.mce", "org.bluez", "org.ofono", "sim.Phone"]
if "SIM_OHMD" in os.environ:
    keep = []
    system.add_signal_receiver(on_decision, "audio_actions", "com.nokia.policy",
                               path="/com/nokia/policy/decision")
else:
    keep = [Ohm(system, "/com/nokia/policy"), OhmDevices(system, "/com/sailfish/policy")]
    names.append("org.freedesktop.ohm")
bridge = Bridge(system)
keep += [
    Mce(system, "/com/nokia/mce/request"), Player(session)]
root = Root(system)
sim = Sim(system, root)
system.add_signal_receiver(on_info, "info", "com.nokia.policy")
names = [dbus.service.BusName(n, system) for n in names]
names.append(dbus.service.BusName("org.mpris.MediaPlayer2.sim", session))
note("ready")
GLib.MainLoop().run()
