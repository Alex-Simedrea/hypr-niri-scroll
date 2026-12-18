# hypr-niri-scroll

A Hyprland 0.57+ C++ plugin that ports [Niri](https://github.com/niri-wm/niri)'s exact 2D touchpad gesture physics into Hyprland's scrolling layout — built purely on Hyprland's native `Event::bus()` API (no `CFunctionHook`, works on both **ARM64 / Apple Silicon** and **x86_64**).

## Features

- **3-finger horizontal column scroll** (exact port of Niri's `SwipeTracker` + `src/layout/scrolling.rs` + `src/animation/spring.rs`):
  - 150 ms sliding-window velocity tracker (`DECELERATION_TOUCHPAD = 0.997`)
  - Resolution-independent scaling (`VIEW_GESTURE_WORKING_AREA_MOVEMENT = 1200.0`)
  - Boundary snap-point filtering (prevents snapping past the first/last column edge unless intentionally dragged past)
  - Furthest-visible column focus selection in swipe direction
  - Critically-damped spring (`damping_ratio = 1.0`, `stiffness = 800`, `epsilon = 0.0001`), coalesced to native display refresh rate (120 Hz) via `render.preChecks` + `RENDER_POST`
- **3-finger vertical workspace switch** (exact port of Niri's `src/layout/monitor.rs` + `src/rubber_band.rs`):
  - 1:1 vertical tracking under your fingers (`WORKSPACE_GESTURE_MOVEMENT = 300.0`)
  - Exact `RubberBand(stiffness = 0.5, limit = 0.05)` resistance at top/bottom bounds
  - Trailing empty workspace slot at the bottom when the last workspace has windows
  - Critically-damped spring (`damping_ratio = 1.0`, `stiffness = 1000`, `epsilon = 0.0001`), catchable mid-flight
- **Bonus Lua module (`lua/scrolling-memory.lua`):** remembers each app's last scrolling column width using Hyprland 0.57's native `scrolling_width` window rule (zero timers).

## Requirements

- Hyprland `0.57+` with headers (`pkg-config --cflags hyprland`)
- C++23 compiler (`g++`)

## Build & Install

```bash
make
make install
hyprctl plugin load "$(readlink -f ~/.local/share/hypr-niri-scroll/current.so)"
```

### Autostart (Omarchy / Hyprland Lua)

Add to `~/.config/hypr/autostart.lua`:

```lua
o.exec_on_start(os.getenv("HOME") .. "/.local/bin/niri-scroll-load")
```

After a Hyprland update that bumps the plugin ABI, run:

```bash
~/.local/bin/niri-scroll-rebuild
```

### Optional: Per-app column width memory

Copy `lua/scrolling-memory.lua` to `~/.config/hypr/scrolling-memory.lua` and add to `~/.config/hypr/hyprland.lua`:

```lua
require("hypr.scrolling-memory")
```
