#include "alchemy/darwin/media/media.hpp"
#include "alchemy/darwin/media/media_codecs.hpp"

#include <algorithm>
#include <array>

// VideoToolbox, AVFoundation and the CoreVideo pixel-buffer gaps.
//
// - VideoToolbox: the string constants. Compression sessions (H.264, HEVC over
//   the host's encoders) and the encoder list are vt_compression.cpp's,
//   decompression sessions (AV1, VP9, VP8) vt_decompression.cpp's and pixel
//   transfer sessions pixel_transfer.cpp's. Hardware decoding is reported
//   unsupported; no supplemental or professional-workflow codec is available
//   to register.
// - AVFoundation: the capture string constants (device types, media types,
//   notification names). The capture classes are av_capture.cpp's (cameras
//   over host::camera, microphones over the CoreAudio HAL);
//   AVSampleBufferDisplayLayer is av_sample_buffer.cpp's.
// - CoreVideo: the dictionary keys, host time (mach_absolute_time's), the ITU-T
//   H.273 code points of the colour attachment values, whether a pixel buffer
//   matches attributes, and the Metal texture caches, real objects holding their
//   device. Pixel buffers and pools are core_video.cpp's.
namespace alchemy::gui::fill {
namespace {

constexpr std::int32_t cv_invalid_argument = -6661, cv_unsupported = -6663;

class Video final : public Provider {
public:
    using Provider::Provider;
    void install_video_toolbox();
    void install_av_foundation();
    void install_core_video();
    void install_code_points();
    void install_metal_texture_cache();
};

struct TextureCache final : ObjectPayload { Address device{}, texture_attributes{}; };
struct MetalTexture final : ObjectPayload { Address texture{}, image{}; };

// CVMetalTextureCache: a cache object that holds its Metal device. A texture
// from an image buffer (a CVPixelBuffer) is an MTLTexture over the buffer's
// IOSurface plane (-[MTLDevice newTextureWithDescriptor:iosurface:plane:]),
// so it sees the buffer's pixels; a buffer without an IOSurface is copied into
// a new texture when the texture is made. CVMetalTexture objects hold their
// texture and image; nothing is cached between calls, so flushing has nothing
// to drop.
void Video::install_metal_texture_cache() {
    const auto native = [this](const char* name) {
        const auto found = objc.find_class(name);
        return found ? found : objc.register_native_class(name, objc.find_class("NSObject"), 8);
    };
    const auto cache_class = native("__AlchemyCVMetalTextureCache");
    const auto texture_class = native("__AlchemyCVMetalTexture");
    register_type(cache_class, TypeId::cv_metal_texture_cache);
    register_type(texture_class, TypeId::cv_metal_texture);
    constant(core_video, "_CVMetalTextureCacheGetTypeID", static_cast<Address>(TypeId::cv_metal_texture_cache));
    constant(core_video, "_CVMetalTextureGetTypeID", static_cast<Address>(TypeId::cv_metal_texture));
    if (!has(core_video, "_CVMetalTextureCacheCreate")) {
        static_cast<void>(objc.add_native_method(cache_class, "dealloc", [self = shared_from_this(), this, cache_class](CpuState& s, GuestMemory&) {
            if (const auto value = objc.find_host_state<TextureCache>(s.x[0])) {
                release(std::exchange(value->device, 0));
                release(std::exchange(value->texture_attributes, 0));
            }
            static_cast<void>(objc.send_super(s.x[0], cache_class, objc.selector("dealloc")));
        }, false, "v@:"));
        static_cast<void>(objc.add_native_method(texture_class, "dealloc", [self = shared_from_this(), this, texture_class](CpuState& s, GuestMemory&) {
            if (const auto value = objc.find_host_state<MetalTexture>(s.x[0])) {
                release(std::exchange(value->texture, 0));
                release(std::exchange(value->image, 0));
            }
            static_cast<void>(objc.send_super(s.x[0], texture_class, objc.selector("dealloc")));
        }, false, "v@:"));
    }
    // CVMetalTextureCacheCreate(allocator, cacheAttributes, id<MTLDevice>, textureAttributes, CVMetalTextureCacheRef *out)
    raw(core_video, "_CVMetalTextureCacheCreate", [this, cache_class](CpuState& s, GuestMemory& m) {
        if (!s.x[4]) { s.x[0] = status(cv_invalid_argument); return; }
        m.write64(s.x[4], 0);
        if (!s.x[2]) { s.x[0] = status(cv_invalid_argument); return; }
        const auto cache = objc.allocate(cache_class);
        const auto state = objc.host_state<TextureCache>(cache);
        state->device = retain(s.x[2]);
        state->texture_attributes = s.x[3] ? retain(s.x[3]) : 0;
        m.write64(s.x[4], cache);
        s.x[0] = 0;
    });
    raw(core_video, "_CVMetalTextureCacheFlush", [this](CpuState& s, GuestMemory&) {
        if (s.x[0] && !objc.find_host_state<TextureCache>(s.x[0])) throw std::runtime_error("Alchemy: CVMetalTextureCacheFlush on an object that is not a texture cache");
    });
    // CVMetalTextureCacheCreateTextureFromImage(allocator, cache, CVImageBufferRef image, attributes, MTLPixelFormat,
    //     width, height, planeIndex, [stack] CVMetalTextureRef *out)
    raw(core_video, "_CVMetalTextureCacheCreateTextureFromImage", [this, texture_class](CpuState& s, GuestMemory& m) {
        const auto out = m.read64(s.sp);
        if (out) m.write64(out, 0);
        const auto cache = s.x[1] ? objc.find_host_state<TextureCache>(s.x[1]) : nullptr;
        const auto image = s.x[2];
        if (!cache || !image || !out) { s.x[0] = status(cv_invalid_argument); return; }
        if (call(core_foundation, "_CFGetTypeID", {image}) != call(core_video, "_CVPixelBufferGetTypeID", {})) {
            s.x[0] = status(cv_invalid_argument);
            return;
        }
        const auto format = s.x[4], width = s.x[5], height = s.x[6], plane = s.x[7];
        const auto descriptor_class = objc.find_class("MTLTextureDescriptor");
        if (!descriptor_class || !width || !height) { s.x[0] = status(cv_invalid_argument); return; }
        CallRegs make{};
        make.x[2] = format;
        make.x[3] = width;
        make.x[4] = height;
        make.x[5] = 0;
        const auto descriptor = objc.send(descriptor_class, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", make).x0;
        if (!descriptor) { s.x[0] = status(cv_invalid_argument); return; }
        const auto dict_u64 = [&](Address dict, std::string_view key) -> std::optional<std::uint64_t> {
            if (!dict || cf.kind(dict) != ObjectKind::dictionary) return std::nullopt;
            const auto name = cf.string(key);
            const auto found = cf.dictionary_value(dict, name);
            release(name);
            if (!found) return std::nullopt;
            const auto value = cf.number_value(found);
            return value ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(*value)) : std::nullopt;
        };
        const auto attr_u64 = [&](std::string_view key) -> std::optional<std::uint64_t> {
            if (const auto v = dict_u64(s.x[3], key)) return v;
            return dict_u64(cache->texture_attributes, key);
        };
        // Default MTLTextureUsage is ShaderRead (1), matching macOS CoreVideo:
        // forcing RenderTarget/ShaderWrite breaks non-renderable formats and triggers
        // unnecessary GPU->IOSurface readbacks on read-only sampled video frames.
        CallRegs usage{};
        usage.x[2] = attr_u64("MetalTextureUsage").value_or(1);
        static_cast<void>(objc.send(descriptor, "setUsage:", usage));
        if (const auto storage = attr_u64("MetalTextureStorageMode")) {
            CallRegs mode{};
            mode.x[2] = *storage;
            static_cast<void>(objc.send(descriptor, "setStorageMode:", mode));
        }
        Address texture{};
        if (const auto surface = call(core_video, "_CVPixelBufferGetIOSurface", {image})) {
            CallRegs r{};
            r.x[2] = descriptor;
            r.x[3] = surface;
            r.x[4] = plane;
            texture = objc.send(cache->device, "newTextureWithDescriptor:iosurface:plane:", r).x0;
        } else {
            // No IOSurface: lock the pixel buffer for reading and copy its pixels into a new texture.
            CallRegs r{};
            r.x[2] = descriptor;
            texture = objc.send(cache->device, "newTextureWithDescriptor:", r).x0;
            const bool locked = static_cast<std::int32_t>(call(core_video, "_CVPixelBufferLockBaseAddress", {image, 1})) == 0;
            const bool planar = call(core_video, "_CVPixelBufferIsPlanar", {image}) != 0;
            const auto base = planar ? call(core_video, "_CVPixelBufferGetBaseAddressOfPlane", {image, plane}) : call(core_video, "_CVPixelBufferGetBaseAddress", {image});
            const auto row = planar ? call(core_video, "_CVPixelBufferGetBytesPerRowOfPlane", {image, plane}) : call(core_video, "_CVPixelBufferGetBytesPerRow", {image});
            if (texture && base) {
                // -replaceRegion:mipmapLevel:withBytes:bytesPerRow: (MTLRegion {origin xyz, size whd} by value: 48 bytes, by reference)
                const auto region = process.allocate_guest(48, 8);
                const std::array<std::uint64_t, 6> values{0, 0, 0, width, height, 1};
                for (std::size_t i = 0; i < values.size(); ++i) m.write64(region + 8 * i, values[i]);
                CallRegs replace{};
                replace.x[2] = region;
                replace.x[3] = 0;
                replace.x[4] = base;
                replace.x[5] = row;
                static_cast<void>(objc.send(texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", replace));
                process.release_guest(region);
            }
            if (locked) static_cast<void>(call(core_video, "_CVPixelBufferUnlockBaseAddress", {image, 1}));
        }
        if (!texture) { s.x[0] = status(cv_invalid_argument); return; }
        const auto made = objc.allocate(texture_class);
        const auto state = objc.host_state<MetalTexture>(made);
        state->texture = texture;   // newTexture... is +1
        state->image = retain(image);
        m.write64(out, made);
        s.x[0] = 0;
    });
    raw(core_video, "_CVMetalTextureGetTexture", [this](CpuState& s, GuestMemory&) {
        const auto state = s.x[0] ? objc.find_host_state<MetalTexture>(s.x[0]) : nullptr;
        s.x[0] = state ? state->texture : 0;
    });
    constant(core_video, "_CVMetalTextureIsFlipped", 0);
    // CVMetalTextureGetCleanTexCoords(texture, lowerLeft[2], lowerRight[2], upperRight[2], upperLeft[2]): the whole texture.
    raw(core_video, "_CVMetalTextureGetCleanTexCoords", [](CpuState& s, GuestMemory& m) {
        const std::array<std::array<float, 2>, 4> corners{{{0, 1}, {1, 1}, {1, 0}, {0, 0}}};
        for (unsigned i = 0; i < 4; ++i)
            if (s.x[1 + i]) {
                m.write32(s.x[1 + i], std::bit_cast<std::uint32_t>(corners[i][0]));
                m.write32(s.x[1 + i] + 4, std::bit_cast<std::uint32_t>(corners[i][1]));
            }
    });
}

// CV{ColorPrimaries,TransferFunction,YCbCrMatrix}GetIntegerCodePointForString and
// ...GetStringForIntegerCodePoint: the ITU-T H.273 numbers of the attachment values. An unknown string
// is 2 (unspecified); an unknown number has no string (NULL). The strings are the exported constants.
void Video::install_code_points() {
    struct Point { int code; const char* symbol; const char* value; };
    using Table = std::vector<Point>;
    static const Table primaries{{1, "_kCVImageBufferColorPrimaries_ITU_R_709_2", "ITU_R_709_2"},
                                 {5, "_kCVImageBufferColorPrimaries_EBU_3213", "EBU_3213"},
                                 {6, "_kCVImageBufferColorPrimaries_SMPTE_C", "SMPTE_C"},
                                 {9, "_kCVImageBufferColorPrimaries_ITU_R_2020", "ITU_R_2020"},
                                 {11, "_kCVImageBufferColorPrimaries_DCI_P3", "DCI_P3"},
                                 {12, "_kCVImageBufferColorPrimaries_P3_D65", "P3_D65"},
                                 {22, "_kCVImageBufferColorPrimaries_P22", "P22"}};
    static const Table transfer{{1, "_kCVImageBufferTransferFunction_ITU_R_709_2", "ITU_R_709_2"},
                                {7, "_kCVImageBufferTransferFunction_SMPTE_240M_1995", "SMPTE_240M_1995"},
                                {8, "_kCVImageBufferTransferFunction_Linear", "Linear"},
                                {13, "_kCVImageBufferTransferFunction_sRGB", "IEC_sRGB"},
                                {14, "_kCVImageBufferTransferFunction_ITU_R_2020", "ITU_R_2020"},
                                {16, "_kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ", "SMPTE_ST_2084_PQ"},
                                {17, "_kCVImageBufferTransferFunction_SMPTE_ST_428_1", "SMPTE_ST_428_1"},
                                {18, "_kCVImageBufferTransferFunction_ITU_R_2100_HLG", "ITU_R_2100_HLG"}};
    static const Table matrix{{1, "_kCVImageBufferYCbCrMatrix_ITU_R_709_2", "ITU_R_709_2"},
                              {6, "_kCVImageBufferYCbCrMatrix_ITU_R_601_4", "ITU_R_601_4"},
                              {7, "_kCVImageBufferYCbCrMatrix_SMPTE_240M_1995", "SMPTE_240M_1995"},
                              {9, "_kCVImageBufferYCbCrMatrix_ITU_R_2020", "ITU_R_2020"}};
    for (const auto& entry : std::array<std::pair<const char*, const Table*>, 3>{{
             {"ColorPrimaries", &primaries}, {"TransferFunction", &transfer}, {"YCbCrMatrix", &matrix}}}) {
        const std::string kind = entry.first;
        const Table* table = entry.second;
        raw(core_video, "_CV" + kind + "GetIntegerCodePointForString", [this, table](CpuState& s, GuestMemory&) {
            const auto text = s.x[0] ? cf.utf8(s.x[0]) : std::string();
            const auto found = std::find_if(table->begin(), table->end(), [&](const Point& p) { return text == p.value; });
            s.x[0] = static_cast<std::uint64_t>(found != table->end() ? found->code : 2);
        });
        raw(core_video, "_CV" + kind + "GetStringForIntegerCodePoint", [this, table](CpuState& s, GuestMemory& m) {
            const auto code = static_cast<int>(static_cast<std::int32_t>(s.x[0]));
            const auto found = std::find_if(table->begin(), table->end(), [&](const Point& p) { return code == p.code; });
            s.x[0] = found != table->end() ? m.read64(symbol(core_video, found->symbol)) : 0;
        });
    }
}

void Video::install_video_toolbox() {
    // Compression sessions and the encoder list are vt_compression.cpp's, pixel transfer sessions and the VTSession
    // property calls pixel_transfer.cpp's, decompression sessions vt_decompression.cpp's.
    raw(video_toolbox, "_VTIsHardwareDecodeSupported", [](CpuState& s, GuestMemory&) {
        const auto codec = static_cast<std::uint32_t>(s.x[0]);
        s.x[0] = completion_kit::media::codecs::video_hardware_decode_supported(codec) ? 1 : 0;
    });
    // Stereo MV-HEVC neither decodes nor encodes.
    constant(video_toolbox, "_VTIsStereoMVHEVCDecodeSupported", 0);
    constant(video_toolbox, "_VTIsStereoMVHEVCEncodeSupported", 0);
    for (const auto* key : {"CodecType", "EncoderID", "CodecName", "EncoderName", "DisplayName", "GPURegistryID", "InstanceLimit",
                            "IsHardwareAccelerated", "PerformanceRating", "QualityRating", "SupportedSelectionProperties", "SupportsFrameReordering"})
        string(video_toolbox, "_kVTVideoEncoderList_" + std::string(key), key);   // each (unverified: naming convention)
    raw(video_toolbox, "_VTRegisterSupplementalVideoDecoderIfAvailable", [](CpuState&, GuestMemory&) {});   // none is available
    // No professional-workflow (ProRes RAW, ...) decoder or encoder exists here to register.
    raw(video_toolbox, "_VTRegisterProfessionalVideoWorkflowVideoDecoders", [](CpuState&, GuestMemory&) {});
    raw(video_toolbox, "_VTRegisterProfessionalVideoWorkflowVideoEncoders", [](CpuState&, GuestMemory&) {});
    // Compression property keys (the honoured ones and those sessions answer kVTPropertyNotSupportedErr for;
    // vt_compression.cpp) and profile levels, each (unverified: naming convention): the name after
    // kVTCompressionPropertyKey_ or kVTProfileLevel_.
    for (const auto* key : {"Quality", "PixelAspectRatio", "MaxH264SliceBytes", "ConstantBitRate", "MoreFramesBeforeStart", "MoreFramesAfterEnd",
                            "PrioritizeEncodingSpeedOverQuality", "SpatialAdaptiveQPLevel", "SuggestedLookAheadFrameCount", "PreserveDynamicHDRMetadata",
                            "MultiPassStorage", "MinAllowedFrameQP", "MaxAllowedFrameQP", "H264EntropyMode", "FieldDetail", "FieldCount",
                            "AllowTemporalCompression"})
        string(video_toolbox, "_kVTCompressionPropertyKey_" + std::string(key), key);
    for (const auto* level : {"H264_Baseline_1_3", "H264_Baseline_3_0", "H264_Baseline_3_1", "H264_Baseline_3_2", "H264_Baseline_4_1",
                              "H264_Main_3_0", "H264_Main_3_1", "H264_Main_3_2", "H264_Main_4_0", "H264_Main_4_1", "H264_Main_5_0", "H264_High_5_0"})
        string(video_toolbox, "_kVTProfileLevel_" + std::string(level), level);
    // Each (unverified: naming convention).
    for (const auto& [symbol, value] : std::array<std::pair<const char*, const char*>, 7>{{
             {"_kVTH264EntropyMode_CAVLC", "CAVLC"},
             {"_kVTH264EntropyMode_CABAC", "CABAC"},
             {"_kVTVideoEncoderSpecification_EncoderID", "EncoderID"},
             {"_kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID", "RequiredEncoderGPURegistryID"},
             {"_kVTPropertySupportedValueListKey", "SupportedValueList"},
             {"_kVTDecompressionProperty_FieldMode_DeinterlaceFields", "DeinterlaceFields"},
             {"_kVTDecompressionProperty_DeinterlaceMode_Temporal", "Temporal"}}})
        string(video_toolbox, symbol, value);
    for (const auto& [symbol, value] : std::array<std::pair<const char*, const char*>, 17>{{
             {"_kVTCompressionPropertyKey_AllowFrameReordering", "AllowFrameReordering"},
             {"_kVTCompressionPropertyKey_AverageBitRate", "AverageBitRate"},
             {"_kVTCompressionPropertyKey_DataRateLimits", "DataRateLimits"},
             {"_kVTCompressionPropertyKey_ExpectedFrameRate", "ExpectedFrameRate"},
             {"_kVTCompressionPropertyKey_MaxFrameDelayCount", "MaxFrameDelayCount"},
             {"_kVTCompressionPropertyKey_MaxKeyFrameInterval", "MaxKeyFrameInterval"},
             {"_kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration", "MaxKeyFrameIntervalDuration"},
             {"_kVTCompressionPropertyKey_ProfileLevel", "ProfileLevel"},
             {"_kVTCompressionPropertyKey_RealTime", "RealTime"},
             {"_kVTEncodeFrameOptionKey_ForceKeyFrame", "ForceKeyFrame"},
             {"_kVTProfileLevel_H264_Baseline_AutoLevel", "H264_Baseline_AutoLevel"},
             {"_kVTProfileLevel_H264_High_AutoLevel", "H264_High_AutoLevel"},
             {"_kVTProfileLevel_H264_Main_AutoLevel", "H264_Main_AutoLevel"},
             {"_kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder", "EnableHardwareAcceleratedVideoDecoder"},
             {"_kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder", "RequireHardwareAcceleratedVideoDecoder"},
             {"_kVTVideoDecoderSpecification_RequiredDecoderGPURegistryID", "RequiredDecoderGPURegistryID"},
             {"_kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder", "RequireHardwareAcceleratedVideoEncoder"}}})
        string(video_toolbox, symbol, value);
}

void Video::install_av_foundation() {
    // The device types of the macOS version Alchemy reports (14.0) are all here: a weak import of one that is
    // missing is NULL, and Chrome's capture service read through it (macOS 14's External, ContinuityCamera,
    // Microphone) and crashed on every start.
    for (const auto& [symbol, value] : std::array<std::pair<const char*, const char*>, 29>{{
             {"_AVCaptureDeviceTypeBuiltInWideAngleCamera", "AVCaptureDeviceTypeBuiltInWideAngleCamera"},
             {"_AVCaptureDeviceTypeExternalUnknown", "AVCaptureDeviceTypeExternalUnknown"},
             {"_AVCaptureDeviceTypeExternal", "AVCaptureDeviceTypeExternal"},
             {"_AVCaptureDeviceTypeContinuityCamera", "AVCaptureDeviceTypeContinuityCamera"},
             {"_AVCaptureDeviceTypeMicrophone", "AVCaptureDeviceTypeMicrophone"},
             {"_AVCaptureSessionPresetHigh", "AVCaptureSessionPresetHigh"},
             {"_AVFormatIDKey", "AVFormatIDKey"},
             {"_AVLinearPCMBitDepthKey", "AVLinearPCMBitDepthKey"},
             {"_AVLinearPCMIsBigEndianKey", "AVLinearPCMIsBigEndianKey"},
             {"_AVLinearPCMIsFloatKey", "AVLinearPCMIsFloatKey"},
             {"_AVLinearPCMIsNonInterleaved", "AVLinearPCMIsNonInterleaved"},
             {"_AVMetadataCommonKeyAlbumName", "albumName"},
             {"_AVMetadataCommonKeyArtist", "artist"},
             {"_AVMetadataCommonKeyCopyrights", "copyrights"},
             {"_AVMetadataCommonKeyPublisher", "publisher"},
             {"_AVMetadataCommonKeyTitle", "title"},
             {"_AVNumberOfChannelsKey", "AVNumberOfChannelsKey"},
             {"_AVSampleRateKey", "AVSampleRateKey"},
             {"_AVURLAssetPreferPreciseDurationAndTimingKey", "AVURLAssetPreferPreciseDurationAndTimingKey"},
             {"_AVCaptureDeviceWasConnectedNotification", "AVCaptureDeviceWasConnectedNotification"},
             {"_AVCaptureDeviceWasDisconnectedNotification", "AVCaptureDeviceWasDisconnectedNotification"},
             {"_AVCaptureSessionErrorKey", "AVCaptureSessionErrorKey"},
             {"_AVCaptureSessionRuntimeErrorNotification", "AVCaptureSessionRuntimeErrorNotification"},
             {"_AVLayerVideoGravityResize", "AVLayerVideoGravityResize"},
             {"_AVMediaTypeAudio", "soun"},
             {"_AVMediaTypeMuxed", "muxx"},
             {"_AVMediaTypeVideo", "vide"},
             {"_AVVideoScalingModeKey", "AVVideoScalingModeKey"},
             {"_AVVideoScalingModeResizeAspectFill", "AVVideoScalingModeResizeAspectFill"}}})
        string(av_foundation, symbol, value);
}

void Video::install_core_video() {
    for (const auto& [symbol, value] : std::array<std::pair<const char*, const char*>, 37>{{
             {"_kCVImageBufferFieldCountKey", "CVFieldCount"},
             {"_kCVImageBufferFieldDetailKey", "CVFieldDetail"},
             {"_kCVImageBufferFieldDetailTemporalTopFirst", "TemporalTopFirst"},
             {"_kCVImageBufferFieldDetailTemporalBottomFirst", "TemporalBottomFirst"},
             {"_kCVImageBufferFieldDetailSpatialFirstLineEarly", "SpatialFirstLineEarly"},
             {"_kCVImageBufferFieldDetailSpatialFirstLineLate", "SpatialFirstLineLate"},
             {"_kCVImageBufferPixelAspectRatioKey", "CVPixelAspectRatio"},
             {"_kCVImageBufferPixelAspectRatioHorizontalSpacingKey", "HorizontalSpacing"},
             {"_kCVImageBufferPixelAspectRatioVerticalSpacingKey", "VerticalSpacing"},
             {"_kCVPixelBufferCGBitmapContextCompatibilityKey", "CGBitmapContextCompatibility"},
             {"_kCVImageBufferColorPrimariesKey", "CVImageBufferColorPrimaries"},
             {"_kCVImageBufferColorPrimaries_EBU_3213", "EBU_3213"},
             {"_kCVImageBufferColorPrimaries_ITU_R_2020", "ITU_R_2020"},
             {"_kCVImageBufferColorPrimaries_ITU_R_709_2", "ITU_R_709_2"},
             {"_kCVImageBufferColorPrimaries_SMPTE_C", "SMPTE_C"},
             {"_kCVImageBufferContentLightLevelInfoKey", "ContentLightLevelInfo"},
             {"_kCVImageBufferGammaLevelKey", "CVImageBufferGammaLevel"},
             {"_kCVImageBufferMasteringDisplayColorVolumeKey", "MasteringDisplayColorVolume"},
             {"_kCVImageBufferTransferFunctionKey", "CVImageBufferTransferFunction"},
             {"_kCVImageBufferTransferFunction_ITU_R_2020", "ITU_R_2020"},
             {"_kCVImageBufferTransferFunction_ITU_R_2100_HLG", "ITU_R_2100_HLG"},
             {"_kCVImageBufferTransferFunction_ITU_R_709_2", "ITU_R_709_2"},
             {"_kCVImageBufferTransferFunction_Linear", "Linear"},
             {"_kCVImageBufferTransferFunction_SMPTE_240M_1995", "SMPTE_240M_1995"},
             {"_kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ", "SMPTE_ST_2084_PQ"},
             {"_kCVImageBufferTransferFunction_SMPTE_ST_428_1", "SMPTE_ST_428_1"},
             {"_kCVImageBufferTransferFunction_UseGamma", "UseGamma"},
             {"_kCVImageBufferTransferFunction_sRGB", "IEC_sRGB"},
             {"_kCVImageBufferYCbCrMatrixKey", "CVImageBufferYCbCrMatrix"},
             {"_kCVImageBufferYCbCrMatrix_ITU_R_2020", "ITU_R_2020"},
             {"_kCVImageBufferYCbCrMatrix_ITU_R_601_4", "ITU_R_601_4"},
             {"_kCVImageBufferYCbCrMatrix_ITU_R_709_2", "ITU_R_709_2"},
             {"_kCVImageBufferYCbCrMatrix_SMPTE_240M_1995", "SMPTE_240M_1995"},
             {"_kCVPixelBufferPoolAllocationThresholdKey", "AllocationThreshold"},
             {"_kCVPixelBufferPoolMinimumBufferCountKey", "MinimumBufferCount"},
             {"_kCVPixelBufferBytesPerRowAlignmentKey", "BytesPerRowAlignment"},
             {"_kCVImageBufferChromaLocationTopFieldKey", "CVImageBufferChromaLocationTopField"}}})
        string(core_video, symbol, value);
    // Host time: mach_absolute_time and its frequency from mach_timebase_info.
    raw(core_video, "_CVGetCurrentHostTime", [this](CpuState& s, GuestMemory&) { s.x[0] = call(libsystem, "_mach_absolute_time", {}); });
    raw(core_video, "_CVGetHostClockFrequency", [this](CpuState& s, GuestMemory& m) {
        const auto info = process.allocate_guest(8);
        static_cast<void>(call(libsystem, "_mach_timebase_info", {info}));
        const auto numer = m.read32(info), denom = m.read32(info + 4);
        process.release_guest(info);
        return_real(s, numer && denom ? 1e9 * denom / numer : 1e9);
    });
    raw(core_video, "_CVGetHostClockMinimumTimeDelta", [](CpuState& s, GuestMemory&) { s.x[0] = 1; });
    string(core_video, "_kCVImageBufferColorPrimaries_P22", "P22");   // (unverified: naming convention)
    install_code_points();
    // CVImageBufferCreateColorSpaceFromAttachments(CFDictionaryRef attachments): +1 CGColorSpace, or NULL when the
    // attachments name none CoreGraphics has. An ICC profile attachment makes its space; otherwise the primaries and
    // transfer function together: BT.709 with the BT.709, sRGB or linear transfer (ITU-R 709, sRGB, linear sRGB),
    // P3 D65 with sRGB or linear (Display P3, linear Display P3), BT.2020 with the BT.709 or BT.2020 transfer
    // (ITU-R 2020). PQ, HLG and the rest have no CoreGraphics space here.
    raw(core_video, "_CVImageBufferCreateColorSpaceFromAttachments", [this](CpuState& s, GuestMemory&) {
        const auto attachments = s.x[0];
        s.x[0] = 0;
        if (!attachments || cf.kind(attachments) != ObjectKind::dictionary) return;
        const auto value = [&](const char* key) {
            const auto name = cf.string(key);
            const auto found = cf.dictionary_value(attachments, name);
            release(name);
            return found;
        };
        if (const auto icc = value("CVImageBufferICCProfile"); icc && cf.kind(icc) == ObjectKind::data) {
            s.x[0] = call(core_graphics, "_CGColorSpaceCreateWithICCData", {icc});
            return;
        }
        const auto text = [&](const char* key) {
            const auto found = value(key);
            return found && cf.kind(found) == ObjectKind::string ? cf.utf8(found) : std::string();
        };
        const auto primaries = text("CVImageBufferColorPrimaries"), transfer = text("CVImageBufferTransferFunction");
        const char* space = nullptr;
        if (primaries == "ITU_R_709_2")
            space = transfer == "ITU_R_709_2" ? "kCGColorSpaceITUR_709" : transfer == "IEC_sRGB" ? "kCGColorSpaceSRGB"
                  : transfer == "Linear" ? "kCGColorSpaceLinearSRGB" : nullptr;
        else if (primaries == "P3_D65")
            space = transfer == "IEC_sRGB" ? "kCGColorSpaceDisplayP3" : transfer == "Linear" ? "kCGColorSpaceLinearDisplayP3" : nullptr;
        else if (primaries == "ITU_R_2020")
            space = transfer == "ITU_R_709_2" || transfer == "ITU_R_2020" ? "kCGColorSpaceITUR_2020" : nullptr;
        if (!space) return;
        const auto name = cf.string(space);
        s.x[0] = call(core_graphics, "_CGColorSpaceCreateWithName", {name});
        release(name);
    });
    // CVPixelBufferIsCompatibleWithAttributes(CVPixelBufferRef, CFDictionaryRef): the buffer's width,
    // height and pixel format (one or any of an array) against those the attributes name.
    raw(core_video, "_CVPixelBufferIsCompatibleWithAttributes", [this](CpuState& s, GuestMemory&) {
        const auto buffer = s.x[0], attributes = s.x[1];
        if (!buffer || call(core_foundation, "_CFGetTypeID", {buffer}) != call(core_video, "_CVPixelBufferGetTypeID", {})) { s.x[0] = 0; return; }
        if (!attributes || cf.kind(attributes) != ObjectKind::dictionary) { s.x[0] = 1; return; }
        const auto number = [this](Address value) { return value ? cf.number_value(value) : std::nullopt; };
        bool compatible = true;
        for (const auto& [key, value] : cf.dictionary_entries(attributes)) {
            const auto name = cf.utf8(key);
            if (name == "Width" || name == "Height") {
                const auto want = number(value);
                const auto have = call(core_video, name == "Width" ? "_CVPixelBufferGetWidth" : "_CVPixelBufferGetHeight", {buffer});
                if (want && static_cast<std::uint64_t>(*want) != have) compatible = false;
            } else if (name == "PixelFormatType") {
                const auto have = static_cast<double>(static_cast<std::uint32_t>(call(core_video, "_CVPixelBufferGetPixelFormatType", {buffer})));
                std::vector<Address> formats = cf.kind(value) == ObjectKind::array ? cf.array_values(value) : std::vector<Address>{value};
                if (std::none_of(formats.begin(), formats.end(), [&](Address f) { return number(f) == have; })) compatible = false;
            }
        }
        s.x[0] = compatible ? 1 : 0;
    });
    install_metal_texture_cache();
}

} // namespace

void install_video_toolbox(InstallContext& context) { std::make_shared<Video>(context)->install_video_toolbox(); }
void install_av_foundation(InstallContext& context) { std::make_shared<Video>(context)->install_av_foundation(); }
void install_core_video_gaps(InstallContext& context) { std::make_shared<Video>(context)->install_core_video(); }

} // namespace alchemy::gui::fill
