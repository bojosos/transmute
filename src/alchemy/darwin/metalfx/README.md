# MetalFX

`/System/Library/Frameworks/MetalFX.framework/Versions/A/MetalFX` (alchemy-fx).

[Walkthrough, render results and reproduction steps](../../../../docs/ALCHEMY_METALFX.md)

* **Spatial and temporal upscaling.** Alchemy implements its own reconstruction filters. The spatial path runs
  two passes inspired by FSR1: a 12-tap edge-adaptive directional Lanczos2 pass (EASU) into an internal `RGBA16F`
  working-space image, followed by a 5-tap robust contrast-adaptive sharpening pass (RCAS; default `0.2` stops,
  override with `ALCHEMY_METALFX_SHARPNESS=<stops>` where `< 0` disables sharpening), supporting perceptual,
  linear SDR and HDR modes. The temporal shader reconstructs the jittered input, dilates motion vectors across a
  3×3 closest-depth neighborhood, resamples previous scene color with depth-aware 4×4 Catmull-Rom (falling back to
  surviving bilinear taps across depth discontinuities), applies YCoCg variance clipping tightened under motion,
  and honors the optional reactive mask. Two per-scaler GPU textures retain RGB and depth. The first frame and a
  frame with `reset` ignore history. Automatic exposure uses a local luminance estimate. Exact pixel equivalence
  to Apple's algorithms is not expected. `ALCHEMY_METALFX_BACKEND=auto|builtin|xess|fsr` is recognized; external
  XeSS/FSR adapters are optional and require verified vendor headers (`ALCHEMY_XESS_INCLUDE` /
  `ALCHEMY_FFX_INCLUDE`), otherwise requesting `xess` or `fsr` logs a one-time notice and uses the built-in
  shaders.
* **Execution.** Each `encodeToCommandBuffer:` records a compute dispatch in the caller's Metal command buffer.
  Bindings are captured at encode time and retained through submission. Submit a temporal scaler's frames in order.
  A destination in sRGB format gets a GPU copy from an encoded UNORM image in that same command buffer, because
  Vulkan storage images do not perform sRGB encoding. No CPU readback or extra queue submission is needed.
* **Requirements.** Vulkan headers and `glslangValidator` at build time, then a Metal-on-Vulkan device with formatless
  storage writes and the required sampled and storage image formats. Otherwise `+supportsDevice:` answers NO and
  the factory returns nil. Single-sample 2D color textures use RGBA8/BGRA8 unorm (including sRGB), RGBA16F/32F,
  RGB10A2 unorm or RG11B10F where supported. Input scales range from 1× to 3×. Temporal depth accepts Depth16,
  Depth32F, Depth24/Stencil8, Depth32F/Stencil8 or R32F,
  motion accepts RG16F/32F or RG16Snorm, reactive masks accept R8Unorm or R16F and explicit exposure uses 1×1 R32F.
* **Unavailable.** Denoised temporal scaling, frame interpolation and a caller-supplied Metal compiler. These
  factories return nil. The descriptors retain their properties even on unsupported devices.
* **Registration:** `install_metalfx`, one row of the installer table after the fill-only set (fill-only, through
  `gui::values::Provider`). Godot 4.7 first linked the framework: without it, Godot did not load.
* **Tests:** `alchemy_gui_metalfx` checks the descriptors and unsupported devices. `alchemy_metal_scalers` runs
  both filters through Objective-C and checks real output pixels, sRGB encoding, jitter, motion reprojection,
  reactive masks, depth rejection and reset.
