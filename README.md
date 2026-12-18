# Magic Lamp

Windows pour down into the dock when they are minimized, and back out of it when
they are restored, on Omarchy.

It is drawn inside Hyprland by a small add-on, so it works however the window
was minimized (a key, the title bar button, the dock) and with any dock. A dock
that reports where its icons are (Hangar does) gets each window poured into its
own thumbnail or app icon; with any other dock the window drains into the far
end of the dock on its monitor, and with no dock into the middle of the bottom
edge.

## Install

    omarchy plugin add https://github.com/thecalamityjoe87/omarchy-magic-lamp --enable

The first start builds the add-on for the Hyprland version you are running,
which can take half a minute, and loads it. After that the cached build is used.

**It compiles and loads native code into Hyprland.** `tools/load.sh` builds
`hypr-plugin/magic-lamp.cpp` with `g++` into `~/.local/share/magic-lamp/` and loads
it with `hyprctl plugin load`. No binaries are shipped. Like any Hyprland
plugin, it runs inside the compositor; it hooks one function,
`CGlobalWindowController::moveWindowToWorkspace`.

## Settings

    omarchy-shell thecalamityjoe87.magic-lamp set duration 400
    omarchy-shell thecalamityjoe87.magic-lamp set restore false

| Key | Values | |
|---|---|---|
| `duration` | 120 to 1200 | How long the flight into the dock takes, in ms (default 720); coming back out is a little quicker |
| `restore` | `true`, `false` | Animate restoring, too |

Turning Hyprland's animations off (`omarchy toggle animations`) turns this off
as well.

## Good to know

- Needs `base-devel`. The add-on is built for the running Hyprland the first
  time, and again after a Hyprland update.
- Omarchy minimizes to the special workspace `minimized`; that is what this
  watches for.
- The dock is found by its layer name, `omarchy-dock` (Omarchy's own dock and
  Hangar use it).

## For dock authors

A dock can tell Magic Lamp where each window belongs, whenever its layout
changes. One call replaces everything known for that monitor; places are boxes
in global logical coordinates:

    hyprctl magiclamp spots <monitor> win:<address>=x,y,w,h icon:<address>=x,y,w,h next=x,y,w,h

- `win:<address>`: the thumbnail of a minimized window (`0x…`, as `hyprctl clients` shows it)
- `icon:<address>`: the icon of the app that window belongs to
- `next`: where the next minimized window's thumbnail will appear

A minimizing window aims at `win:`, then `next`, then `icon:`, and eases onto its
thumbnail as soon as the dock reports one. `hyprctl magiclamp spots <monitor>`
with nothing after it forgets that monitor. Calls fail quietly when Magic Lamp
is not loaded.

`hyprctl magiclamp` shows what the add-on is using, including the places it has
been told.
