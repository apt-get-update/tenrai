// Settings → Sounds: the sound server, PipeWire or PulseAudio, as Jolla's own combo boxes there.
// The Patchmanager patch "tenrai-sounds" puts it under the volume slider.
import QtQuick 2.0
import Sailfish.Silica 1.0

ComboBox {
    id: server

    //: The sound server: PipeWire (Tenrai) or PulseAudio, as Sailfish OS ships it
    //% "Sound server"
    label: qsTrId("tenrai-la-sound_server")
    //% "Switching stops the sound for a few seconds."
    description: qsTrId("tenrai-la-sound_server_description")
    enabled: tenrai.known && !tenrai.busy

    menu: ContextMenu {
        MenuItem { text: "PipeWire" }
        MenuItem { text: "PulseAudio" }
    }

    // A pick breaks a binding: set the index again whenever the state changes, as SoundsPage does.
    function updateIndex() {
        currentIndex = tenrai.known ? (tenrai.pipewire ? 0 : 1) : -1
    }

    onCurrentIndexChanged: {
        if (tenrai.known && !tenrai.busy && currentIndex >= 0 && (currentIndex === 0) !== tenrai.pipewire)
            tenrai.switchTo(currentIndex === 0 ? "pipewire" : "pulseaudio")
    }

    TenraiState {
        id: tenrai

        onPipewireChanged: server.updateIndex()
        onKnownChanged: server.updateIndex()
    }

    Component.onCompleted: updateIndex()
}
