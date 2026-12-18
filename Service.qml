import QtQuick
import Quickshell
import Quickshell.Io
import qs.Commons as Commons

// Magic Lamp service. The animation happens inside Hyprland, in the add-on built
// from hypr-plugin/magic-lamp.cpp. This builds that add-on for the running
// Hyprland when needed, loads it, hands it the settings, and unloads it when the
// plugin is disabled or removed. It runs nothing in the background in between.
Item {
  id: root

  property var shell: null
  property var manifest: null

  readonly property string loader: Qt.resolvedUrl("tools/load.sh").toString().replace(/^file:\/\//, "")
  // Outside the plugin folder: saving in there reloads the plugin.
  readonly property string stateDir: Quickshell.env("HOME") + "/.local/state/omarchy/magic-lamp"

  readonly property var defaults: ({ restore: true, duration: 720 })
  property var settings: root.defaults
  property bool loaded: false

  Commons.Translations { id: strings; directory: Qt.resolvedUrl("i18n") }

  // Only known keys, of the right type and in range: the file can be edited by hand.
  function clean(raw) {
    var out = {}
    var src = raw && typeof raw === "object" ? raw : {}
    for (var k in root.defaults)
      out[k] = typeof src[k] === typeof root.defaults[k] ? src[k] : root.defaults[k]
    out.duration = isFinite(out.duration) ? Math.round(Math.max(120, Math.min(1200, out.duration))) : 720
    return out
  }

  function setSetting(key, value) {
    var next = {}
    for (var k in root.settings) next[k] = root.settings[k]
    next[key] = value
    root.settings = root.clean(next)
    file.setText(JSON.stringify(root.settings, null, 2) + "\n")
    apply.restart()
  }

  function notify(key) {
    Quickshell.execDetached(["omarchy-notification-send", "-u", "normal",
      strings.t("title"), strings.t(key)])
  }

  FileView {
    id: file
    path: root.stateDir + "/config.json"
    blockLoading: true
    printErrors: false
    onLoaded: {
      try { root.settings = root.clean(JSON.parse(file.text())) } catch (e) { root.settings = root.defaults }
    }
  }

  Timer {
    id: apply
    interval: 60
    onTriggered: {
      if (!root.loaded) return
      Quickshell.execDetached(["hyprctl", "magiclamp", "set",
        "enabled=1", "restore=" + (root.settings.restore ? 1 : 0), "duration=" + root.settings.duration])
    }
  }

  Process {
    id: load
    command: ["bash", "-c", "mkdir -p \"$1\" && exec \"$2\" load", "magic-lamp", root.stateDir, root.loader]
    running: true
    stdout: SplitParser { onRead: function(line) { console.log(line) } }
    stderr: SplitParser { onRead: function(line) { console.warn("magic-lamp:", line) } }
    onExited: function(exitCode) {
      if (exitCode === 0) { root.loaded = true; apply.restart() }
      else if (exitCode === 2) root.notify("error.tools")
      else if (exitCode === 3) root.notify("error.restart")
      else if (exitCode === 4) root.notify("error.build")
      else root.notify("error.load")
    }
  }

  IpcHandler {
    target: "thecalamityjoe87.magic-lamp"
    // value is JSON: true, 400
    function set(key: string, value: string): string {
      if (!(key in root.defaults)) return "unknown setting: " + key
      try { root.setSetting(key, JSON.parse(value)) } catch (e) { return "not JSON: " + value }
      return key + "=" + JSON.stringify(root.settings[key])
    }
    function get(): string { return JSON.stringify(root.settings) }
  }

  Component.onDestruction: Quickshell.execDetached([root.loader, "unload"])
}
