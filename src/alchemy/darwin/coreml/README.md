# CoreML

`/System/Library/Frameworks/CoreML.framework/Versions/A/CoreML` (alchemy-fx).

* **CPU inference** reads the public [Core ML protobuf format](https://github.com/apple/coremltools/tree/main/mlmodel/format)
  directly from a guest file URL. Compilation resolves layer connections, shapes
  and weights into an immutable CPU program. It returns a temporary Alchemy
  `.mlmodelc` directory containing the validated source. The next load can
  reuse that program if the bytes match. A moved bundle or another process
  compiles the saved source again. Both compile and load support completion
  handlers. The guest owns cleanup of the returned directory.
* **Regression** supports one Double output from GLMRegressor, with numeric
  scalar or fixed multi-array inputs in declaration order. It supports the
  identity, logit and probit transforms.
* **Neural networks** support one fixed multi-array input and one multi-array
  output. Sequential layers include dense inner products with Float32 weights
  and optional bias, linear, ReLU, leaky ReLU, tanh, sigmoid and channel-wise
  softmax. The evaluator handles legacy and exact shape mappings. Limits are
  64 MiB per model, 4,194,304 elements per tensor and 1,024 layers.
* **Prediction** queries the supplied MLFeatureProvider by name and checks
  feature types, array shapes and element types. It returns an
  MLDictionaryFeatureProvider and supports matching output backings.
  Model descriptions expose names, types and array constraints. MLMultiArray
  stores Double, Float32, Float16 or Int32 values in guest memory with
  nonnegative strides. Configuration, hints and prediction options retain
  their value semantics.
* **Limits** include no Apple-compiled bundles, ML Programs, flexible shapes,
  image inputs, quantized weights, compute plans or GPU execution. Unsupported
  models and invalid inputs return nil with a `com.apple.CoreML` NSError.
  The CPU evaluator has no external runtime dependency.
* **Registration:** `install_coreml`, one row of the installer table after the
  fill-only set (fill-only, through `gui::values::Provider`). Chrome 155 first
  linked the framework. darktable's bundled ONNX Runtime (libonnxruntime's
  CoreML execution provider) imports MLComputePlan, MLDictionaryFeatureProvider,
  MLFeatureValue, MLModel, MLModelConfiguration, MLMultiArray, MLOptimizationHints
  and MLPredictionOptions; its CPU provider does the work when no model loads.
* **Tests** run as `alchemy_gui_coreml` and `alchemy_gui_coreml_inference`.
