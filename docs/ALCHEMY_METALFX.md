# How Alchemy runs MetalFX

When a macOS app asks MetalFX to enlarge a frame, Alchemy runs its own
reconstruction shader on the host GPU through Vulkan. **There is no neural
network in this path.** No trained weights, DLSS library, Core ML prediction,
or Apple implementation is loaded. The app chooses when to call the scaler.
Launching an app through Alchemy alone does not turn on upscaling.

[Open the interactive comparison](figures/metalfx/compare.html) locally.
Drag the divider across the sun, then try the 4× grid crop. Either side can
show the input, spatial output, temporal output or reference.

![Temporal reconstruction of three reflective spheres on a perspective grid at sunset](figures/metalfx/temporal.png)

*Frame nine, reconstructed from 480 × 270 to 960 × 540 on an Intel Iris Xe.
The [ARM64 guest](../scripts/metalfx/render.m) requested MetalFX through
Objective-C, waited for the command buffer, and saved the output texture.*

## What actually ran

1. **Guest CPU code.** Clang and Mach-O LLD built the demo against the
   [Alchemy SDK](../runtime/README.md#building-an-alchemy-sdk). The SDK's
   headers describe the interface and its text stubs let the linker resolve
   imports. The stubs contain no executable implementation. At launch,
   Alchemy resolves the imports to registered providers. Transmute/fx runs
   the guest's ARM64 instructions on the x64 CPU.
2. **Framework call.** The app creates an `MTLFXTemporalScalerDescriptor`,
   picks sizes and formats, and asks for a scaler on its Metal device.
   Alchemy's [MetalFX provider](../src/alchemy/darwin/metalfx/install.cpp)
   supplies the classes and selectors. Its [host implementation](../src/alchemy/darwin/metalfx/scaler.cpp)
   checks device support and allocates a compute pipeline and two history
   textures. Shader source is [compiled at build time](../cmake/darwin/metalfx.cmake)
   into spatial and temporal SPIR-V variants.
3. **GPU work.** At `encodeToCommandBuffer:`, the provider checks the texture
   sizes, formats, usage, device and aliasing. It binds the images and
   parameters, then records an 8 × 8 workgroup dispatch in the app's command
   buffer. Committing the buffer sends the work through the Metal-on-Vulkan
   backend. Each shader invocation produces one output pixel. The app can
   feed the output directly to its next pass.
4. **Capture.** This demo calls `waitUntilCompleted` and `getBytes:` to save
   the pixels with ImageIO. A game can keep the result on the GPU. An sRGB
   destination needs an additional GPU copy from encoded UNORM storage in
   the same command buffer.

The essential call sequence in the [demo](../scripts/metalfx/render.m)
uses the same device, scaler and command queue across frames.

```objc
t.colorTexture = color;
t.depthTexture = depthTexture;
t.motionTexture = motionTexture;
t.outputTexture = outputTexture;
t.jitterOffsetX = jitterX;
t.jitterOffsetY = jitterY;
t.reset = firstFrame || cameraCut;
id<MTLCommandBuffer> cb = [queue commandBuffer];
[t encodeToCommandBuffer:cb];
[cb commit];
```

## Where the extra detail comes from

**Spatial mode** uses only this frame in two passes of
[scaler.comp](../src/alchemy/darwin/metalfx/scaler.comp): an edge-adaptive
12-tap directional Lanczos2 pass (EASU) into an internal `RGBA16F` texture,
clamped to the four central taps, followed by a 5-tap contrast-adaptive
sharpening pass (RCAS, default `0.2` stops; set `ALCHEMY_METALFX_SHARPNESS=-1`
to disable sharpening). A line missed by all input samples stays missing.

**Temporal mode** gets more observations by sampling the scene at slightly
different positions on successive frames. The app supplies that offset
(*jitter*), depth and motion. The shader removes the jitter when locating
the current sample, selects the closest depth across a 3 × 3 neighborhood to
dilate motion vectors, resamples history with depth-aware Catmull-Rom filtering
(falling back to surviving bilinear taps across depth edges), and clips history
in YCoCg space using 3 × 3 neighborhood variance tightened under motion.

Imagine the orange sphere moving away from a patch of floor. The old
pixel might belong to the sphere. The shader checks the stored depth of
each of four neighboring history samples and drops samples whose depth
disagrees. It clips the surviving color to a small margin around the current
neighborhood, then blends it with the current reconstruction.

```text
history fraction = 0.8 × surviving interpolation weight × (1 − reactive mask)
output RGB       = current RGB × (1 − history fraction) + clipped history RGB × history fraction
```

The first frame, a reset or a fully rejected lookup gives current color
only. A reactive mask can suppress history for transparent effects. Two
RGBA16F textures alternate between reading the previous color and depth
and writing the next pair. The scaler retains accumulated history, so nine
frames of input require two history textures. Submit frames in order.

## Render results

The [saved captures](figures/metalfx/compare.html) and scores below come
from the Iris Xe demo run. Rebuilding the SDK or running the regression
tests leaves these checked-in images unchanged.

| Final input, 480 × 270 | Spatial output, 960 × 540 |
|---|---|
| [![Source frame](figures/metalfx/input.png)](figures/metalfx/input.png) | [![Spatial result](figures/metalfx/spatial.png)](figures/metalfx/spatial.png) |
| **Temporal output, 960 × 540** | **Reference, 960 × 540** |
| [![Temporal result](figures/metalfx/temporal.png)](figures/metalfx/temporal.png) | [![Supersampled reference](figures/metalfx/reference.png)](figures/metalfx/reference.png) |

The guest computes an analytic scene on its translated CPU path, uploads
the inputs and runs both reconstruction filters on the GPU. The camera
pans one output pixel per frame for nine frames. The subpixel offsets visit
a 3 × 3 pattern and end in the center. Both filters see identical color on
the last frame. The independent reference averages 4 × 4 scene samples per
output pixel at the final position. It never passes through a scaler.

| Final frame | Mean absolute error, lower is better | PSNR, higher is better |
|---|---:|---:|
| Nearest-neighbor enlargement | 2.4361 | 26.255 dB |
| Spatial (EASU, `ALCHEMY_METALFX_SHARPNESS=-1`) | 2.2875 | 27.744 dB |
| Spatial (EASU + RCAS, default `0.2` stops) | 2.6010 | 27.210 dB |
| Temporal (dilated velocity + YCoCg variance clip) | 1.8703 | 30.259 dB |

These are full-frame RGB comparisons in the demo's 8-bit perceptual color
space. Alpha is excluded. Mean absolute error is in channel levels out of
255. PSNR is `10 log10(255² / mean squared error)`. RCAS boosts high-frequency
local edge contrast, which intentionally lowers PSNR against a smooth 4 × 4
box-averaged reference relative to EASU-only (previously 27.644 dB with 4 × 4
Catmull-Rom). Temporal YCoCg variance clipping tightens ghosting bounds compared
to the earlier 30.335 dB RGB-box clamp on this static-scene pan.
Look at the arc of the sun and the highlight along the blue sphere. The
thin grid near the horizon still breaks into dots, and some fine stripes
fade. The reference shows how much detail remains to recover.

This measures reconstruction error on one synthetic scene. It says nothing
about frame rate, performance relative to native macOS, equivalence to
Apple's MetalFX, or image quality relative to DLSS. The run did not test
particles, animation with independent object motion, or camera cuts.
The [GPU regression tests](../src/alchemy/darwin/metalfx/tests/scaler_tests.cpp)
separately check motion, reset, jitter, depth rejection, masks and sRGB.

## Where Core ML fits

An application that loads a supported `.mlmodel` takes a separate path.
Alchemy's [Core ML provider](../src/alchemy/darwin/coreml/install.cpp)
reads the model, resolves its inputs and layers, and validates shapes and
weights. The [CPU evaluator](../src/alchemy/darwin/coreml/inference.cpp)
runs the supported regression or sequential network steps and returns
feature values to the app. It can execute small fixed-shape networks with
dense layers, activations and softmax. Unsupported models report an error.
There is no DirectML, ONNX Runtime or Neural Engine dependency in this code.

A learned upscaler would need a trained model, its expected inputs and
preprocessing, an inference backend with a suitable GPU memory path, and
validation against moving scenes. The current temporal shader uses explicit
math and thresholds. The only previous-frame data it needs is the history
described above. Frame interpolation and denoised temporal scaling remain
unsupported.

## Reproduce the captures on Windows

Use an [FX build](ALCHEMY_BUILD.md) configured for Release with tests,
Clang, Mach-O LLD, Vulkan headers and `glslangValidator`. The host needs
a Vulkan device supporting the required sampled and storage image formats
and formatless storage writes. Run from the repository root in the build
environment. The SDK builder expects a new output directory. Reuse an
already verified SDK by skipping the second command.

```powershell
cmake --build build-fx --config Release --target alchemy-fx alchemy_personality_fixtures alchemy_metal_scalers --parallel 2
python -I scripts/build_alchemy_sdk.py --build build-fx --out artifacts/AlchemySDK-arm64
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/metalfx/render.ps1
ctest --test-dir build-fx -C Release -R '^alchemy_metal_scalers$' --output-on-failure
```

The [runner](../scripts/metalfx/render.ps1) writes four PNGs to
`artifacts/metalfx-render` and prints the device and error scores. It
accepts `-Build`, `-Sdk`, `-OutDir` and `-Rebase`. In the recorded Iris Xe run
all four PNGs matched byte for byte at the default guest load address and
at `0x120000000`. The runner stops if either scaler is unavailable.

The [CMake fragment](../cmake/darwin/metalfx.cmake) registers
`alchemy_metal_scalers` only with Vulkan headers and `glslangValidator`.
CTest records a skip (exit 77) when the GPU test finds no Metal device
or no support for formatless storage image writes. The separate
`alchemy_gui_metalfx` case exercises descriptors and unsupported devices.
