# Upscaling (FSR 4)

The engine can show the window's picture through **AMD FSR 4**, the machine-learning upscaler of
the FidelityFX SDK. The renderer still draws the frame at the resolution `--scale` asks for; FSR 4
then rebuilds it at the size the presenter draws it on the screen (the window, or the rectangle of
the window the picture fits in), and that is what is presented.

Off by default. On with `--fsr4` (a window run), the launcher's **Upscaler → FSR 4** row
(setting `upscaler = fsr4`), or `DREAM_FSR4=1` in the environment.

## The provider library

The engine does not contain AMD's shaders: it calls the **FidelityFX API** (`ffxCreateContext`,
`ffxQuery`, `ffxDispatch`), and a provider library answers. The one this was written for is
[fsr4up-vk](https://github.com/auz466/fsr4up-vk) — a native Linux Vulkan implementation of FSR
4.1.2 that builds `amd_fidelityfx_upscaler_vk.so` from your own copy of AMD's Windows DLL (its
FP8 network on RDNA 4, the INT8 networks elsewhere).

Put `amd_fidelityfx_upscaler_vk.so` beside the game executable, or name it:

- `DREAM_FSR4_LIB=/full/path/to/amd_fidelityfx_upscaler_vk.so`
- `DREAM_FSR4_DIR=/folder/that/has/it`

Looked for, in order: `DREAM_FSR4_LIB`, `DREAM_FSR4_DIR/amd_fidelityfx_upscaler_vk.so`, the
executable's folder, then the working directory.

## What the device must offer

The provider's requirements, enabled on the `VkDevice` only when the device has every one of them
(`Context: caps().fsr4`; without them `--fsr4` says the upscaler is unavailable and the ordinary
present path runs):

- Vulkan 1.3 (the instance asks for 1.3 when the loader has it; 1.1 otherwise, and then FSR 4 is
  off),
- `VK_KHR_cooperative_matrix`, `VK_EXT_shader_float8`, `VK_KHR_compute_shader_derivatives`,
  `VK_EXT_shader_image_atomic_int64`, `VK_KHR_push_descriptor` (when present),
- `cooperativeMatrix`, `shaderFloat8`, `shaderFloat8CooperativeMatrix`,
  `computeDerivativeGroupLinear`, `shaderImageInt64Atomics`, `subgroupSizeControl`,
  `vulkanMemoryModel`, `variablePointers`, `variablePointersStorageBuffer`,
  `storageBuffer16BitAccess`, `shaderInt8`, `shaderFloat16`, `shaderInt16`, `shaderInt64`,
  `shaderStorageImageWriteWithoutFormat`, `shaderStorageImageExtendedFormats`.

An AMD RX 9070 XT (RDNA 4, RADV) has all of them and runs the FP8 network.

## What it is given, each frame

- **colour** — the offscreen colour image the renderer drew (`R8G8B8A8_UNORM`), read as a
  perceptual (sRGB-encoded) picture: context flags `FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
  FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE`, dispatch flag `FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB`;
- **depth** — the frame's depth attachment, copied each frame into an `R32_SFLOAT` image by
  `engine/render/shaders/fsr4_depth.comp` (the provider's resources are colour-format views and a
  depth/stencil attachment cannot be one). The values are passed through as the attachment holds
  them: 1 nearest, the PowerVR's `1/w` convention, the "depth inverted" the context is told;
- **motion vectors** — an all-zero `R16G16_SFLOAT` field. The Dreamcast has none and the engine
  keeps no camera matrices, so movement is carried by the upscaler's own temporal handling and the
  depth. **This is the first cut's known limitation**: on a moving camera the temporal history is
  reprojected with zero motion, which costs sharpness and can ghost on fast movement;
- **output** — an `R8G8B8A8_UNORM` image at the size the frame is drawn on screen, presented by
  the presenter (`Presenter::draw_view`) exactly as the offscreen target was.

The upscaler only magnifies: when the frame is drawn smaller on screen than it is rendered (for
example `--scale 2` in a 960x720 window), `--fsr4` leaves the presenter's own averaging path in
place and says so once.

## Where the code is

| File | What |
|---|---|
| `engine/render/include/dream/render/vk/fsr4.h`, `engine/render/src/vk/fsr4.cpp` | `Fsr4`: loads the provider (dlopen), queries the versions, makes the upscale context for the shape (recreated when it changes), owns the output / motion / depth images and the depth-copy compute pipeline, records the dispatch |
| `engine/render/shaders/fsr4_depth.comp` | the depth copy: the depth attachment sampled, written into the `R32_SFLOAT` image |
| `engine/render/src/vk/context.cpp`, `.../context.h` | Vulkan 1.3 instance version, the provider's extensions and features, `caps().fsr4` |
| `engine/render/src/vk/offscreen.cpp`, `.../offscreen.h` | depth attachment kept (`STORE`) and `SAMPLED`, a depth-only view; `color_image()`, `depth_image()`, `depth_sample_view()`, `depth_format()` |
| `engine/render/third_party/ffx/` | FidelityFX API headers (MIT, AMD): `ffx_api.h`, `ffx_api_types.h`, `vk/ffx_api_vk.h`, `ffx_upscale.h` |
| `engine/runtime/boot/boot_main.cpp` | `--fsr4` / `DREAM_FSR4=1`, the drawn-rectangle calculation, the dispatch before the window's render pass, `Presenter::draw_view` from the upscaler's output |
| `src/core.cpp`, `src/frontend/menu_ui.cpp` | the `upscaler` setting (`off` / `fsr4`) and its launcher row |

The dispatch is recorded on the window's command buffer before its render pass. The frame's
colour and depth were submitted before, on the same queue; the dispatch's barriers move colour to
`GENERAL`, the depth attachment to `SHADER_READ_ONLY` (and back again after), and the output to
`SHADER_READ_ONLY` for the presenter. The upscale is skipped on frames that take the CPU-overlay
or FPS-counter path, and the history restarts after such a gap.

## Notes

- Frame interpolation (`fps = 120`, `--interpolate`): the blended in-between frames are not
  presented while FSR 4 runs. The upscaler works on the rendered frame, not the blend, so the
  picture is the game's own rate through FSR 4 instead of alternating between an upscaled frame
  and a plain one.
- `--validation` reports the provider's own shaders (AMD's SPIR-V: cooperative-matrix capability
  declared below SPIR-V 1.6, image format validation) — the driver runs them; run validation with
  `--fsr4` off to see the engine's own messages only.
- FSR 1 (EASU, the shader in `present.frag`, `DREAM_FSR=1`) is the cheap spatial fallback and
  stays; it needs nothing from the device.
- The upscale happens at present time — the guest's framebuffer in video memory is untouched, and
  screenshots (F12) still save the game's own pixels.
