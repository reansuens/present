# present

Show your laptop screen, or just one workspace of it, on a second screen.
Written for the [mango](https://github.com/mangowm/mango) Wayland compositor.

```sh
present              # mirror the whole laptop screen
present --window 3   # show only workspace 3, live, while you work elsewhere
present --window 0   # workspace 10 (Super+0)
```

Close the terminal window or press Ctrl+C to stop. While it runs, Ctrl+M shows
or hides your mouse pointer on the second screen. The pointer starts hidden.

With `--window`, the second screen shows the windows of that workspace and
nothing else. Switch workspaces, read your notes or open a chat on the laptop
and the audience does not see it.

## Install

You need mango, `wl-mirror`, `wlr-randr`, `jq`, `wayland`, `wayland-protocols`,
`make` and a C compiler. The default terminal is `alacritty`.

```sh
git clone https://github.com/reansuens/present
cd present
make install         # puts present and wsmirror in ~/.local/bin
```

Then add the lines from [mango.conf.example](mango.conf.example) to your mango
config and reload mango. Read the comments there: one line has to go above your
own key bindings.

## Settings

| Variable           | Default    | Meaning                        |
|--------------------|------------|--------------------------------|
| `PRESENT_FROM`     | `eDP-1`    | the screen you work on         |
| `PRESENT_TO`       | `HDMI-A-1` | the screen the audience sees   |
| `PRESENT_TERMINAL` | `$TERMINAL`, else `alacritty` | used when present has to open its own window |

## What to expect

- While present runs, the second screen is moved out of the mouse's reach.
  Anything already open on it is hidden until you stop.
- With `--window`, the laptop screen changes scale to match the second screen,
  so text on the laptop looks a little different. It is restored when you stop.
- A workspace you have not opened since starting present can look soft. Visit
  it once and it becomes sharp.
- With `--window`, the pointer shows only while you are on that workspace.
- Menus and pop-ups have not been tested with `--window`.
- If a crash leaves the second screen out of place, reload mango. If Ctrl+M
  stays bound, run `mmsg dispatch setkeymode,default`.

Tested on one setup: mango 0.16, a 2880x1620 laptop at scale 2 and a 1920x1080
HDMI monitor.

## How it works

`bin/present` sets up the screens and cleans up afterwards. The full mirror is
`wl-mirror`. `src/wsmirror.c` handles the rest: it captures each window of a
workspace (mango can capture windows that are not visible), lays them out as on
the laptop, and draws the mouse pointer, which screen captures leave out.

`protocols/wlr-layer-shell-unstable-v1.xml` comes from
[wlr-protocols](https://gitlab.freedesktop.org/wlroots/wlr-protocols) and keeps
its own licence notice.
