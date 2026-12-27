# hypr-motionblur

Hyprland plugin (0.57, Lua config) that applies optical flow motion blur, color (vibrance and contrast), sharpening (CAS) and bloom to a window, directly in the compositor. It injects nothing into the game. It was made for Roblox on Sober, which closes when it detects vkBasalt or ReShade.

How it works: on each new window frame, it computes luma at 1/4 and 1/16 resolution, does block matching at 1/16, refines at 1/4 with subpixel precision and applies a 16-sample directional blur. The result replaces the window texture only at draw time.

## Usage

```sh
make
cp out/hypr-motionblur.so ~/.local/lib/hyprland/
hyprctl plugin load ~/.local/lib/hyprland/hypr-motionblur.so
hyprctl dispatch 'hl.plugin.motionblur.toggle'   # on/off
hyprctl dispatch 'hl.plugin.motionblur.post'     # color, sharpening and bloom on/off (off by default)
hyprctl dispatch "(function() hl.plugin.motionblur.strength(2) end)"  # blur strength (default 1)
hyprctl dispatch 'hl.plugin.motionblur.hud'      # HUD protection on/off (on by default)
```

To keep post-processing always on, put `hl.plugin.motionblur.post(true)` in your config, after `hl.plugin.load`.

The plugin acts on windows whose whole class matches a regex. The default is `org\.vinegarhq\.Sober`. To set it, put this in your config, after `hl.plugin.load`:

```lua
hl.plugin.motionblur.class([[org\.vinegarhq\.Sober|com\.valvesoftware\.Steam|steam_app_.*|cs2]])
```

You can also change it at runtime with `hyprctl dispatch "(function() hl.plugin.motionblur.class('...') end)"`, or through the `MOTIONBLUR_CLASS` variable in Hyprland's environment. An invalid regex is ignored and the previous one stays in effect. The other settings are constants at the top of `src/main.cpp`.

## Limits

- It only sees the final image, with no depth, so SSR, AO and DOF aren't possible.
- Optical flow may smear UI with repeating patterns. HUD protection drops static samples from the blur, so a static HUD doesn't bleed into the moving background. A HUD over a flat background may still blur.

Based on [Hypr-DarkWindow](https://github.com/micha4w/Hypr-DarkWindow) (MIT).
