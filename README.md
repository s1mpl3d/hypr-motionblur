# NOT TESTED YET

Optical flow motion blur (plus optional sharpening, color and bloom) as a gamescope ReShade effect, for people not on Hyprland. It only processes the final image, outside the game process. The Hyprland plugin lives on the `main` branch.

## Usage

```sh
mkdir -p ~/.local/share/gamescope/reshade/Shaders
cp MotionBlur.fx ~/.local/share/gamescope/reshade/Shaders/
```

In XylarBlox, set the launch wrapper to:

```
gamescope --reshade-effect MotionBlur.fx -f --
```

Settings are the `#define`s at the top of the file.

## Known risks

- The shader compiles with gamescope's ReShade fork, but has never run.
- It needs the previous frame. gamescope marks render target textures as discardable at the start of each frame, so the GPU driver is allowed to drop them. If you see garbage or no blur, this is the likely cause.
- gamescope may run the effect again without a new game frame (cursor, overlay), which drops the blur for that redraw.
