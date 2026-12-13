# Swift overlays

This directory contains Alchemy's Swift overlays for Dispatch, OSLog,
CryptoKit, AVFoundation, CoreAudio, CoreMedia, CoreMediaIO, CoreMIDI and
Metal, plus their Clang declarations in `include/`. Other modules,
including Foundation and SwiftUI, live under
[`runtime/swift/`](../../../../runtime/swift/).

**Host dependencies:** none at run time; the overlays call the providers.

Use [the Swift build script](../../../../scripts/build_alchemy_swift.ps1)
with `-Library all` to build the overlays. CMake consumes the resulting
`artifacts/alchemy-swift-arm64` directory. See the [Swift runtime
guide](../../../../docs/ALCHEMY_SWIFT.md) for prerequisites and tests.
