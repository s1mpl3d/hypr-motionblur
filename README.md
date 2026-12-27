# NOT TESTED YET

Never run on a real GPU or with Roblox. Only tested with a synthetic pattern on lavapipe (CPU Vulkan), so performance is unknown.

# motion blur Vulkan layer

Optical flow motion blur applied to each frame right before it is presented. Runs inside the game process, so it needs no specific compositor and adds no extra composition step.

## Install

Needs a C++20 compiler, the Vulkan headers and `glslangValidator` (Fedora: `sudo dnf install gcc-c++ make vulkan-headers vulkan-loader-devel glslang`).

```
make install
```

## Use

The layer only loads with `MOTIONBLUR=1`. In XylarBlox, add it to the custom environment variables.

- `MOTIONBLUR_STRENGTH=1.0`: blur length as a fraction of one frame at 60 FPS
- `MOTIONBLUR_HUD=0`: disable HUD protection
- `DISABLE_MOTIONBLUR=1`: force off

When it works, `motionblur: active on WxH` is printed to stderr.

Uninstall with `make uninstall`.

## Limits

- Vulkan only: XylarBlox's OpenGL renderer (old built-in AMD GPUs) is not covered.
- Flatpak XylarBlox does not see layers installed on the host.
- Only 8-bit RGBA/BGRA swapchains; anything else passes through untouched.
- Unknown whether Roblox reacts to the layer. Use at your own risk.

## Test

`make test` needs a driver with `VK_EXT_headless_surface`, such as lavapipe.
