# MetalFX

`/System/Library/Frameworks/MetalFX.framework/Versions/A/MetalFX` (alchemy-fx).

[Walkthrough, render results and reproduction steps](../../../../docs/ALCHEMY_METALFX.md)

* **Spatial and temporal upscaling.** Alchemy implements its own reconstruction filters. The spatial shader uses a
  4×4 cubic filter with a local anti-ringing clamp and perceptual, linear SDR and HDR modes. The temporal shader
  reconstructs the jittered input, reprojects previous scene color using scaled motion vectors, rejects depth
  discontinuities, clips history to the current neighborhood and applies the optional reactive mask. Two per-scaler
  GPU textures retain RGB and depth. The first frame and a frame with `reset` ignore history. Automatic exposure
  uses a local luminance estimate. Exact pixel equivalence to Apple's algorithms is not expected.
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
