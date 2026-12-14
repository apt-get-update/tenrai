#!/usr/bin/python3
# A fake BlueZ (and oFono) on a private D-Bus, for test/bt-switch.sh: one adapter,
# one headset, and the sound server's A2DP endpoint (110a in Adapter1.UUIDs) that
# the fake systemctl takes away and brings back through the Ctl object.
# MODE: ok    ConnectProfile(A2DP) gives a transport at once
#       busy  the first ConnectProfile after each server start fails (as on the phone towards PulseAudio),
#             so tenrai-switch must fall back to Disconnect + Connect
import os
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

ADAPTER = "/org/bluez/hci1"
DEV = ADAPTER + "/dev_97_6A_D5_01_7B_5B"
A2DP_SRC = "0000110a-0000-1000-8000-00805f9b34fb"
A2DP_SINK = "0000110b-0000-1000-8000-00805f9b34fb"
HFP = "0000111e-0000-1000-8000-00805f9b34fb"
PROPS = "org.freedesktop.DBus.Properties"
MODE = os.environ.get("MODE", "ok")
LOG = open(os.environ["FAKE_LOG"], "a", buffering=1)


class Node(dbus.service.Object):
    """A path that only exists so that busctl tree walks through it."""


class Props(dbus.service.Object):
    iface = ""

    def __init__(self, bus, path, props):
        super().__init__(bus, path)
        self.props = props

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        return self.props[name]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        return self.props


class Adapter(Props):
    def __init__(self, bus):
        super().__init__(bus, ADAPTER, {"UUIDs": dbus.Array([A2DP_SRC], "s")})

    def endpoint(self, on):
        self.props["UUIDs"] = dbus.Array([A2DP_SRC] if on else [], "s")


class Device(Props):
    def __init__(self, bus, adapter):
        super().__init__(bus, DEV, {
            "Connected": dbus.Boolean(True),
            "Alias": dbus.String("Q.1513"),
            "UUIDs": dbus.Array([A2DP_SINK, HFP], "s"),
        })
        self.bus, self.adapter = bus, adapter
        self.sep = self.fd = None
        self.refusals = 1 if MODE == "busy" else 0
        self.transport(True)

    def transport(self, on):
        if on and not self.fd:
            self.sep = Node(self.bus, DEV + "/sep1")
            self.fd = Node(self.bus, DEV + "/sep1/fd0")
        elif not on and self.fd:
            self.fd.remove_from_connection()
            self.sep.remove_from_connection()
            self.sep = self.fd = None

    def a2dp(self):
        if A2DP_SRC not in self.adapter.props["UUIDs"]:
            raise dbus.DBusException("br-connection-unknown", name="org.bluez.Error.Failed")
        self.transport(True)

    @dbus.service.method("org.bluez.Device1", in_signature="s")
    def ConnectProfile(self, uuid):
        LOG.write("ConnectProfile %s\n" % uuid[4:8])
        if uuid == A2DP_SINK:
            if self.refusals:
                self.refusals -= 1
                raise dbus.DBusException("br-connection-unknown", name="org.bluez.Error.Failed")
            self.a2dp()

    @dbus.service.method("org.bluez.Device1")
    def Disconnect(self):
        LOG.write("Disconnect\n")
        self.props["Connected"] = dbus.Boolean(False)
        self.transport(False)

    @dbus.service.method("org.bluez.Device1")
    def Connect(self):
        LOG.write("Connect\n")
        self.props["Connected"] = dbus.Boolean(True)
        self.a2dp()


class Root(Node):
    """/ : oFono's HandsfreeAudioManager lives here too (the HFP link stays up)."""

    @dbus.service.method("org.ofono.HandsfreeAudioManager", out_signature="a(oa{sv})")
    def GetCards(self):
        return [("/card_1", {"RemoteAddress": "97:6A:D5:01:7B:5B"})]


class Ctl(dbus.service.Object):
    """What the fake systemctl does to the sound server."""

    def __init__(self, bus, adapter, device):
        super().__init__(bus, "/test")
        self.adapter, self.device = adapter, device

    @dbus.service.method("test.Ctl")
    def Stop(self):
        LOG.write("server stop\n")
        self.adapter.endpoint(False)
        self.device.transport(False)

    @dbus.service.method("test.Ctl", in_signature="u")
    def Start(self, ms):
        LOG.write("server start\n")
        if MODE == "busy":
            self.device.refusals = 1
        GLib.timeout_add(ms, lambda: self.adapter.endpoint(True) or False)


dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SystemBus()
names = [dbus.service.BusName(n, bus) for n in ("org.bluez", "org.ofono")]
root = Root(bus, "/")
nodes = [Node(bus, "/org"), Node(bus, "/org/bluez")]
adapter = Adapter(bus)
device = Device(bus, adapter)
ctl = Ctl(bus, adapter, device)
print("ready", flush=True)
sys.stdout.close()
GLib.MainLoop().run()
