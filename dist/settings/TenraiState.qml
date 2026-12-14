// Tenrai's state, read from systemd as tenrai-switch reads it: PipeWire is the sound server
// when pulseaudio.service has the 90-tenrai.conf drop-in. switchTo() starts
// tenrai-switch@<mode>.service and polls until that oneshot has finished.
import QtQuick 2.0
import Nemo.DBus 2.0

QtObject {
    id: state

    property bool pipewire
    property bool busy
    property bool known

    function refresh() {
        pulseaudio.typedCall("Get", [{ "type": "s", "value": "org.freedesktop.systemd1.Unit" },
                                     { "type": "s", "value": "DropInPaths" }],
            function (paths) {
                var on = false
                for (var i = 0; i < paths.length; i++)
                    if (String(paths[i]).indexOf("/90-tenrai.conf", String(paths[i]).length - 15) !== -1)
                        on = true
                state.pipewire = on
                state.known = true
            },
            function (error) { console.warn("tenrai: cannot read pulseaudio.service:", error) })
    }

    function switchTo(mode) {
        if (busy)
            return
        busy = true
        _job = "tenrai-switch@" + mode + ".service"
        _ticks = 0
        manager.typedCall("StartUnit", [{ "type": "s", "value": _job }, { "type": "s", "value": "replace" }],
            function () { poll.start() },
            function (error) { console.warn("tenrai: cannot start", _job, error); state.busy = false; state.refresh() })
    }

    property string _job
    property int _ticks

    property DBusInterface manager: DBusInterface {
        bus: DBus.SessionBus
        service: "org.freedesktop.systemd1"
        path: "/org/freedesktop/systemd1"
        iface: "org.freedesktop.systemd1.Manager"
    }

    property DBusInterface pulseaudio: DBusInterface {
        bus: DBus.SessionBus
        service: "org.freedesktop.systemd1"
        path: "/org/freedesktop/systemd1/unit/pulseaudio_2eservice"
        iface: "org.freedesktop.DBus.Properties"
    }

    property DBusInterface job: DBusInterface {
        bus: DBus.SessionBus
        service: "org.freedesktop.systemd1"
        // tenrai-switch@pipewire.service → tenrai_2dswitch_40pipewire_2eservice
        path: "/org/freedesktop/systemd1/unit/" + state._job.replace(/-/g, "_2d").replace("@", "_40").replace(".", "_2e")
        iface: "org.freedesktop.DBus.Properties"
    }

    // A oneshot is "activating" while tenrai-switch runs, then "inactive" (or "failed").
    property Timer poll: Timer {
        interval: 500
        repeat: true
        onTriggered: {
            state._ticks++
            state.job.typedCall("Get", [{ "type": "s", "value": "org.freedesktop.systemd1.Unit" },
                                        { "type": "s", "value": "ActiveState" }],
                function (s) {
                    if ((s !== "activating" && state._ticks > 1) || state._ticks > 120) {
                        stop()
                        state.busy = false
                        state.refresh()
                    }
                })
        }
    }

    Component.onCompleted: refresh()
}
