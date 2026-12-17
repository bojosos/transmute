// Host layer tests for the GUI-only areas (ui, audio, midi, media_codec; compiled into
// alchemy-fx, so alchemy_host_tests, which links alchemy_core alone, cannot
// reach them). A real backend answers its queries and refuses what does not
// exist without opening anything; on the null backend every call fails with
// Error::unsupported.
#include "alchemy/host/audio.hpp"
#include "alchemy/host/camera.hpp"
#include "alchemy/host/gl.hpp"
#include "alchemy/host/gpu.hpp"
#include "alchemy/host/host.hpp"
#include "alchemy/host/media_codec.hpp"
#include "alchemy/host/midi.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/speech.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/host/time.hpp"
#include "alchemy/host/ui.hpp"

#if defined(ALCHEMY_HOST_LINUX)
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace host = alchemy::host;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void null_backend() {
    host::midi::Devices devices;
    require(devices.inputs().error() == host::Error::unsupported && devices.outputs().error() == host::Error::unsupported,
        "null MIDI lists fail");
    require(devices.open_input(0, {}).error() == host::Error::unsupported, "null MIDI input fails");
    require(host::audio::endpoints().error() == host::Error::unsupported, "null audio endpoints fail");
    require(host::ui::monitors().error() == host::Error::unsupported && host::ui::idle_ms().error() == host::Error::unsupported &&
                host::ui::keyboard_kind().error() == host::Error::unsupported &&
                host::ui::reduce_motion().error() == host::Error::unsupported &&
                host::ui::high_contrast().error() == host::Error::unsupported,
        "null ui queries fail");
    require(host::ui::FrameTimer::create().error() == host::Error::unsupported, "null frame timer fails");
    require(host::ui::sample_thread_stack(host::process::current_thread_id(), 4).error() == host::Error::unsupported,
        "null stack sampling fails");
    host::ui::AlertDialog alert;
    alert.buttons = {"OK"};
    require(host::ui::show_alert(alert).error() == host::Error::unsupported &&
                host::ui::run_file_dialog({}).error() == host::Error::unsupported,
        "null dialogs fail");
    require(!host::ui::create_window_server(), "the null backend has no window server");
    require(host::ui::screen_reader().error() == host::Error::unsupported && host::ui::dark_appearance().error() == host::Error::unsupported &&
                host::ui::shell_open("x").error() == host::Error::unsupported && host::ui::desktop_picture().error() == host::Error::unsupported,
        "null shell calls fail");
    require(host::ui::spelling_languages().error() == host::Error::unsupported &&
                host::ui::check_spelling("en-US", u"teh").error() == host::Error::unsupported,
        "null spell checking fails");
    require(host::ui::notifications_supported().error() == host::Error::unsupported &&
                host::ui::post_notification({"id", "App", "Title", "", "Body", false}).error() == host::Error::unsupported &&
                host::ui::withdraw_notification("id").error() == host::Error::unsupported &&
                host::ui::clear_notifications().error() == host::Error::unsupported,
        "null notifications fail");
    require(host::ui::wait_for_input({}, 0, false).error() == host::Error::unsupported && !host::ui::is_gui_thread(),
        "null run-loop waits fail");
    require(host::gpu::decode_image(std::vector<std::uint8_t>(8, 1)).error() == host::Error::unsupported &&
                host::gpu::vulkan_get_instance_proc_addr().error() == host::Error::not_found,
        "null gpu calls fail");
    require(host::gpu::system_fonts().error() == host::Error::unsupported && !host::gpu::registered_fonts() &&
                host::gpu::layout_text({}).error() == host::Error::unsupported,
        "null fonts fail");
    require(host::gpu::raster_metrics({"Arial", 64}).error() == host::Error::unsupported, "null raster text fails");
    namespace mc = host::media_codec;
    require(mc::encoders(mc::Codec::h264).error() == host::Error::unsupported && mc::open_video({}).error() == host::Error::unsupported &&
                mc::open_audio({mc::Codec::aac, 48000, 2}).error() == host::Error::unsupported,
        "null media encoders fail");
}

// The host's media encoders, where it has them: a machine without one of them reports the skip.
void media_codecs() {
    namespace mc = host::media_codec;
    const auto names = [](mc::Codec c) {
        return c == mc::Codec::h264 ? "H.264" : c == mc::Codec::hevc ? "HEVC" : c == mc::Codec::vp9 ? "VP9" : c == mc::Codec::av1 ? "AV1" : "AAC";
    };
    // A backend without host codecs (null; Linux built or run without GStreamer) says so for every codec.
    if (mc::encoders(mc::Codec::h264).error() == host::Error::unsupported) {
        for (const auto codec : {mc::Codec::h264, mc::Codec::hevc, mc::Codec::vp9, mc::Codec::av1, mc::Codec::aac})
            require(mc::encoders(codec).error() == host::Error::unsupported && mc::decoders(codec).error() == host::Error::unsupported,
                std::string("no host ") + names(codec) + " codecs");
        std::cout << "no host media codecs on this backend: skipped" << std::endl;
        return;
    }
    // Video: 60 pictures of a moving gradient, a keyframe forced at 45.
    for (const auto codec : {mc::Codec::h264, mc::Codec::hevc}) {
        const auto listed = mc::encoders(codec);
        require(static_cast<bool>(listed), std::string(names(codec)) + " encoders are listed");
        if (listed->empty()) { std::cout << "no " << names(codec) << " encoder on this host: skipped\n"; continue; }
        for (const auto& c : *listed) require(!c.id.empty() && c.codec == codec, "an encoder has an id");
        mc::VideoSettings settings;
        settings.codec = codec;
        settings.width = 320;
        settings.height = 240;
        settings.frame_rate = 30;
        settings.keyframe_interval = 30;
        const auto opened = mc::open_video(settings);
        if (!opened) { std::cout << "no " << names(codec) << " encoder took 320x240 here (" << host::name(opened.error()) << "): skipped\n"; continue; }
        auto* encoder = *opened;
        std::vector<std::uint8_t> luma(320 * 240), chroma(320 * 120);
        std::vector<mc::Sample> samples;
        for (int i = 0; i < 60; ++i) {
            for (std::uint32_t y = 0; y < 240; ++y)
                for (std::uint32_t x = 0; x < 320; ++x) luma[y * 320 + x] = static_cast<std::uint8_t>((x + y + i * 4) & 0xff);
            std::fill(chroma.begin(), chroma.end(), static_cast<std::uint8_t>(128 + (i & 15)));
            mc::Picture p{320, 240, luma.data(), 320, chroma.data(), 320, i * 333333LL, 333333};
            const auto st = mc::encode(encoder, p, i == 45, samples);
            require(static_cast<bool>(st), std::string(names(codec)) + " (" + mc::component(encoder).name + ") encodes picture " +
                    std::to_string(i) + ": " + std::string(host::name(st.error())));
        }
        require(static_cast<bool>(mc::drain(encoder, samples)), std::string(names(codec)) + " drains");
        require(samples.size() == 60, std::string(names(codec)) + ": a sample per picture, " + std::to_string(samples.size()));
        require(samples.front().keyframe && samples.front().pts == 0, std::string(names(codec)) + ": the first sample is a keyframe");
        bool forced = false;
        for (const auto& s : samples) {
            std::size_t at = 0;
            while (at + 4 <= s.data.size()) at += 4 + ((std::size_t(s.data[at]) << 24) | (s.data[at + 1] << 16) | (s.data[at + 2] << 8) | s.data[at + 3]);
            require(at == s.data.size() && !s.data.empty(), std::string(names(codec)) + ": samples are length-prefixed NAL units");
            forced = forced || (s.pts == 45 * 333333LL && s.keyframe);
        }
        require(forced, std::string(names(codec)) + ": the forced keyframe");
        const auto sets = mc::parameter_sets(encoder);
        const auto type = [codec](const std::vector<std::uint8_t>& u) { return codec == mc::Codec::hevc ? (u[0] >> 1) & 0x3f : u[0] & 0x1f; };
        require(sets.size() == (codec == mc::Codec::hevc ? 3u : 2u) && type(sets[0]) == (codec == mc::Codec::hevc ? 32 : 7),
            std::string(names(codec)) + ": the parameter sets");
        std::cout << names(codec) << " encoder: " << mc::component(encoder).name << (mc::component(encoder).hardware ? " (hardware)" : "") << '\n';
        const auto first_id = mc::component(encoder).id;
        // Decoded back by the host's decoder: every picture, its time, and the last picture close to what went in.
        const auto video_decoders = mc::decoders(codec);
        require(static_cast<bool>(video_decoders), std::string(names(codec)) + " decoders are listed");
        if (video_decoders->empty()) {
            std::cout << "no " << names(codec) << " decoder on this host: skipped\n";
        } else {
            const auto opened_decoder = mc::open_video_decoder({codec, sets, 320, 240, {}});
            require(static_cast<bool>(opened_decoder), std::string(names(codec)) + " decoder opens");
            std::vector<mc::DecodedPicture> pictures;
            for (const auto& s : samples) require(static_cast<bool>(mc::decode(*opened_decoder, s, pictures)), std::string(names(codec)) + " decodes");
            require(static_cast<bool>(mc::drain(*opened_decoder, pictures)), std::string(names(codec)) + " decoder drains");
            require(pictures.size() == 60, std::string(names(codec)) + ": a picture per sample, " + std::to_string(pictures.size()));
            for (std::size_t i = 0; i < pictures.size(); ++i)
                require(pictures[i].width == 320 && pictures[i].height == 240 && pictures[i].bit_depth == 8 && pictures[i].pts == static_cast<std::int64_t>(i) * 333333,
                        std::string(names(codec)) + ": picture " + std::to_string(i) + " in presentation order, displayed size");
            // The last picture against the last input (luma, PSNR).
            double error = 0;
            for (std::uint32_t y = 0; y < 240; ++y)
                for (std::uint32_t x = 0; x < 320; ++x) {
                    const double d = double(pictures.back().luma[y * pictures.back().luma_stride + x]) - luma[y * 320 + x];
                    error += d * d;
                }
            const double psnr = 10 * std::log10(255.0 * 255.0 / std::max(error / (320.0 * 240.0), 1e-9));
            require(psnr > 30, std::string(names(codec)) + ": the decoded picture matches, PSNR " + std::to_string(psnr));
            std::cout << names(codec) << " decoder: " << mc::component(*opened_decoder).name
                      << (mc::component(*opened_decoder).hardware ? " (hardware)" : "") << ", PSNR " << psnr << " dB\n";
            mc::flush(*opened_decoder);
            mc::close(*opened_decoder);
            // Software-only decode when allow_hardware=false (if a software decoder exists).
            mc::VideoDecoderSettings sw_settings{codec, sets, 320, 240, {}, false, false};
            if (const auto sw = mc::open_video_decoder(sw_settings)) {
                require(!mc::component(*sw).hardware, std::string(names(codec)) + ": allow_hardware=false opens software");
                std::vector<mc::DecodedPicture> sw_pics;
                for (std::size_t i = 0; i < std::min<std::size_t>(samples.size(), 10); ++i)
                    require(static_cast<bool>(mc::decode(*sw, samples[i], sw_pics)), std::string(names(codec)) + " sw decodes");
                require(static_cast<bool>(mc::drain(*sw, sw_pics)) && sw_pics.size() == std::min<std::size_t>(samples.size(), 10),
                        std::string(names(codec)) + " sw drains");
                mc::close(*sw);
            }
            // Contradictory allow_hardware=false && require_hardware=true always fails with not_found.
            mc::VideoDecoderSettings bad_hw{codec, sets, 320, 240, {}, false, true};
            require(mc::open_video_decoder(bad_hw).error() == host::Error::not_found,
                    std::string(names(codec)) + ": contradictory hardware flags rejected");
        }
        mc::close(encoder);
        // Every other component by its id: ten pictures, a sample each (software encoders are synchronous
        // transforms, hardware ones asynchronous).
        for (const auto& other : *listed) {
            if (other.id == first_id) continue;
            auto by_id = settings;
            by_id.component = other.id;
            const auto again = mc::open_video(by_id);
            if (!again) { std::cout << names(codec) << " encoder " << other.name << " refused 320x240 (" << host::name(again.error()) << ")\n"; continue; }
            std::vector<mc::Sample> few;
            bool ok = true;
            for (int i = 0; i < 10; ++i) {
                mc::Picture p{320, 240, luma.data(), 320, chroma.data(), 320, i * 333333LL, 333333};
                const auto st = mc::encode(*again, p, false, few);
                if (!st && other.hardware) {
                    std::cout << names(codec) << " encoder " << other.name << " (hardware) failed on picture " << i << " (" << host::name(st.error()) << "): skipped\n";
                    ok = false;
                    break;
                }
                require(static_cast<bool>(st), other.name + " encodes");
            }
            if (!ok) { mc::close(*again); continue; }
            const auto drained = mc::drain(*again, few);
            if (!drained && other.hardware) {
                std::cout << names(codec) << " encoder " << other.name << " (hardware) failed to drain (" << host::name(drained.error()) << "): skipped\n";
                mc::close(*again);
                continue;
            }
            require(static_cast<bool>(drained) && few.size() == 10 && few.front().keyframe && mc::parameter_sets(*again).size() >= 2,
                other.name + ": ten samples, the first a keyframe: " + std::to_string(few.size()));
            std::cout << names(codec) << " encoder: " << other.name << (other.hardware ? " (hardware)" : "") << '\n';
            mc::close(*again);
        }
        // A profile and level asked for are the stream's (the SPS's profile_idc and level_idc), and an encoder takes
        // pictures again after a drain (VTCompressionSessionCompleteFrames, then more frames).
        {
            auto levelled = settings;
            levelled.profile = codec == mc::Codec::h264 ? mc::Profile::h264_main : mc::Profile::hevc_main;
            levelled.level = codec == mc::Codec::h264 ? 31 : 93;   // 3.1
            const auto again = mc::open_video(levelled);
            require(static_cast<bool>(again), std::string(names(codec)) + ": main profile, level 3.1 opens");
            std::vector<mc::Sample> few;
            for (int i = 0; i < 5; ++i) {
                mc::Picture p{320, 240, luma.data(), 320, chroma.data(), 320, i * 333333LL, 333333};
                require(static_cast<bool>(mc::encode(*again, p, false, few)), std::string(names(codec)) + ": level 3.1 encodes");
            }
            require(static_cast<bool>(mc::drain(*again, few)) && few.size() == 5, std::string(names(codec)) + ": five samples before the drain");
            for (int i = 5; i < 10; ++i) {
                mc::Picture p{320, 240, luma.data(), 320, chroma.data(), 320, i * 333333LL, 333333};
                require(static_cast<bool>(mc::encode(*again, p, false, few)), std::string(names(codec)) + ": encodes after a drain");
            }
            require(static_cast<bool>(mc::drain(*again, few)) && few.size() == 10, std::string(names(codec)) + ": ten samples after a second drain, " +
                std::to_string(few.size()));
            // The SPS without its emulation prevention bytes: H.264 profile_idc and level_idc at 1 and 3; HEVC's
            // general_profile_idc (low 5 bits) and general_level_idc at 3 and 14 (after the 2-byte header).
            const auto sets_now = mc::parameter_sets(*again);
            const auto& sps = sets_now.at(codec == mc::Codec::hevc ? 1 : 0);
            std::vector<std::uint8_t> raw;
            for (std::size_t i = 0, zeros = 0; i < sps.size(); ++i) {
                if (zeros >= 2 && sps[i] == 3) { zeros = 0; continue; }
                raw.push_back(sps[i]);
                zeros = sps[i] == 0 ? zeros + 1 : 0;
            }
            const unsigned profile = codec == mc::Codec::h264 ? raw.at(1) : raw.at(3) & 0x1f, level = codec == mc::Codec::h264 ? raw.at(3) : raw.at(14);
            require(profile == (codec == mc::Codec::h264 ? 77 : 1) && level == levelled.level,
                std::string(names(codec)) + ": profile " + std::to_string(profile) + ", level_idc " + std::to_string(level));
            mc::close(*again);
        }
        // Reordered frames (B-frames where the encoder makes them): the decoder gives every picture back in presentation
        // order, from the first one on. Test each distinct encoder that accepts the settings so hosts with a hardware
        // encoder that makes no B-frames still exercise software encoders that do.
        if (!video_decoders->empty()) {
            std::vector<std::string> seen_ids;
            for (const auto& candidate : *listed) {
                if (std::find(seen_ids.begin(), seen_ids.end(), candidate.id) != seen_ids.end()) continue;
                seen_ids.push_back(candidate.id);
                auto reordered = settings;
                reordered.frame_reordering = true;
                reordered.component = candidate.id;
                const auto again = mc::open_video(reordered);
                if (!again) continue;
                std::vector<mc::Sample> coded;
                bool rok = true;
                for (int i = 0; i < 20; ++i) {
                    mc::Picture p{320, 240, luma.data(), 320, chroma.data(), 320, i * 333333LL, 333333};
                    const auto st = mc::encode(*again, p, false, coded);
                    if (!st && candidate.hardware) { rok = false; break; }
                    require(static_cast<bool>(st), std::string(names(codec)) + ": a reordered encode");
                }
                if (!rok) { mc::close(*again); continue; }
                const auto rdrained = mc::drain(*again, coded);
                if (!rdrained && candidate.hardware) { mc::close(*again); continue; }
                require(static_cast<bool>(rdrained) && coded.size() == 20, std::string(names(codec)) + ": twenty reordered samples");
                bool out_of_order = false;
                for (std::size_t i = 1; i < coded.size(); ++i) out_of_order = out_of_order || coded[i].pts < coded[i - 1].pts;
                const auto decoder = mc::open_video_decoder({codec, mc::parameter_sets(*again), 320, 240, {}});
                require(static_cast<bool>(decoder), std::string(names(codec)) + ": a decoder for the reordered stream");
                std::vector<mc::DecodedPicture> shown;
                for (const auto& sample : coded) require(static_cast<bool>(mc::decode(*decoder, sample, shown)), std::string(names(codec)) + ": decodes reordered");
                require(static_cast<bool>(mc::drain(*decoder, shown)) && shown.size() == 20, std::string(names(codec)) + ": twenty pictures");
                for (std::size_t i = 0; i < shown.size(); ++i)
                    require(shown[i].pts == static_cast<std::int64_t>(i) * 333333, std::string(names(codec)) + " (" + candidate.name + "): reordered picture " +
                                                                                     std::to_string(i) + " in presentation order (" + std::to_string(shown[i].pts) + ")");
                std::cout << names(codec) << " (" << candidate.name << "): " << (out_of_order ? "B-frames" : "no reordering from this encoder") << ", decoded in presentation order" << '\n';
                mc::close(*decoder);
                mc::close(*again);
            }
        }
        settings.width = 321;
        require(mc::open_video(settings).error() == host::Error::invalid_argument, "odd sizes are refused");
        settings.width = 320;
        settings.component = "no such encoder";
        require(mc::open_video(settings).error() == host::Error::not_found, "an unknown component is not found");
    }
    // AAC: one second of a sine at the encoder's own rate and channels.
    const auto listed = mc::encoders(mc::Codec::aac);
    require(static_cast<bool>(listed), "AAC encoders are listed");
    if (listed->empty()) { std::cout << "no AAC encoder on this host: skipped\n"; return; }
    const auto& c = listed->front();
    require(!c.sample_rates.empty() && !c.channel_counts.empty() && !c.bit_rates.empty(), "the AAC encoder says what it takes");
    const auto rate = std::find(c.sample_rates.begin(), c.sample_rates.end(), 48000u) != c.sample_rates.end() ? 48000u : c.sample_rates.front();
    const auto channels = std::find(c.channel_counts.begin(), c.channel_counts.end(), 2u) != c.channel_counts.end() ? 2u : c.channel_counts.front();
    const auto opened = mc::open_audio({mc::Codec::aac, rate, channels, 0, c.id});
    require(static_cast<bool>(opened), "an AAC encoder opens: " + std::string(host::name(opened.error())) + " (" + c.name + ", " + std::to_string(rate) + " Hz, " +
                                           std::to_string(channels) + " ch, " + std::to_string(c.bit_rates.size()) + " bit rates)");
    auto* encoder = *opened;
    require(mc::frames_per_packet(encoder) == 1024 && std::find(c.bit_rates.begin(), c.bit_rates.end(), mc::bit_rate(encoder)) != c.bit_rates.end(),
        "1024 frames a packet, at a bit rate it lists");
    const auto config = mc::configuration(encoder);
    require(config.size() >= 2 && (config[0] >> 3) == 2 && ((config[1] >> 3) & 15) == channels, "an AAC-LC AudioSpecificConfig of the channels");
    std::vector<std::int16_t> pcm(std::size_t(rate) * channels);
    for (std::size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<std::int16_t>(10000 * std::sin(0.05 * double(i / channels)));
    std::vector<mc::Sample> packets;
    for (std::size_t at = 0; at < pcm.size(); at += 1000 * channels)
        require(static_cast<bool>(mc::encode(encoder, std::span(pcm).subspan(at, std::min<std::size_t>(1000 * channels, pcm.size() - at)), packets)), "AAC encodes");
    require(static_cast<bool>(mc::drain(encoder, packets)), "AAC drains");
    const auto expected = (rate + 1023) / 1024;
    require(packets.size() >= expected && packets.size() <= expected + 3, "AAC packets for a second: " + std::to_string(packets.size()));
    for (const auto& p : packets) require(!p.data.empty() && p.data.size() < 6144 * channels, "an AAC frame");
    std::cout << "AAC encoder: " << c.name << ", " << rate << " Hz, " << channels << " ch, " << mc::bit_rate(encoder) << " b/s, "
              << packets.size() << " packets\n";
    // Decoded: a 1024-frame block per packet, those the decoder holds back (its recorded delay) at the drain.
    const auto audio_decoders = mc::decoders(mc::Codec::aac);
    require(static_cast<bool>(audio_decoders), "AAC decoders are listed");
    if (audio_decoders->empty()) {
        std::cout << "no AAC decoder on this host: skipped\n";
    } else {
        const auto opened_decoder = mc::open_audio_decoder({mc::Codec::aac, rate, channels, config, {}});
        require(static_cast<bool>(opened_decoder), "an AAC decoder opens");
        std::vector<std::int16_t> decoded;
        for (const auto& p : packets) require(static_cast<bool>(mc::decode(*opened_decoder, p.data, decoded)), "AAC decodes");
        const auto before = decoded.size() / channels;
        require(static_cast<bool>(mc::drain(*opened_decoder, decoded)), "the AAC decoder drains");
        const auto held = decoded.size() / channels - before;
        std::cout << "AAC decoder " << mc::component(*opened_decoder).name << " " << mc::component(*opened_decoder).id << ": holds back " << held
                  << ", recorded " << mc::component(*opened_decoder).delay << '\n';
        require(decoded.size() / channels == packets.size() * 1024 && held == mc::component(*opened_decoder).delay,
                "the AAC decoder gives a block a packet and holds back its recorded delay");
        mc::close(*opened_decoder);
    }
    mc::close(encoder);
    require(mc::open_audio({mc::Codec::aac, 7, channels}).error() == host::Error::invalid_argument, "a rate no encoder takes is refused");
    // Each AAC encoder's recorded delay is what decoding its output measures (the host's decoder; skipped without one).
    for (const auto& component : *listed) {
        const auto r = std::find(component.sample_rates.begin(), component.sample_rates.end(), 48000u) != component.sample_rates.end() ? 48000u : component.sample_rates.front();
        const auto n = std::find(component.channel_counts.begin(), component.channel_counts.end(), 2u) != component.channel_counts.end() ? 2u : component.channel_counts.front();
        const auto measured = mc::measure_delay({mc::Codec::aac, r, n, 0, component.id});
        if (!measured && measured.error() == host::Error::not_found) { std::cout << "no AAC decoder to measure " << component.name << " with: skipped\n"; continue; }
        require(static_cast<bool>(measured), component.name + ": the delay is measured");
        std::cout << "AAC encoder " << component.name << " " << component.id << ": measured delay " << *measured << ", recorded " << component.delay << '\n';
        require(*measured == component.delay, component.name + ": the measured delay is the recorded one");
    }
}

// The sans-serif family the font tests use: Arial on win32, DejaVu Sans on
// Linux (fontconfig's default sans-serif family; Arial is not installed there).
struct SansFamily {
    std::string family, postscript;
};
SansFamily sans_family() {
    if (host::backend() == "win32") return {"Arial", "ArialMT"};
    return {"DejaVu Sans", "DejaVuSans"};
}

void images_area() {
    // Image files: a PNG round trip; bytes that are no image are refused.
    const host::gpu::Pixels pixels{2, 1, {255, 0, 0, 255, 0, 0, 255, 128}};
    const auto png = host::gpu::encode_image(pixels, host::gpu::ImageFormat::png);
    require(png && png->size() > 8, "encode a PNG");
    const auto decoded = host::gpu::decode_image(*png);
    require(decoded && decoded->width == 2 && decoded->height == 1 && decoded->rgba == pixels.rgba, "the PNG decodes to its pixels");
    require(!host::gpu::decode_image(std::vector<std::uint8_t>(16, 7)), "bytes that are no image");
    // ImageIO's frames: a two-frame GIF; a header read has no pixels.
    const host::gpu::Pixels frames[] = {pixels, pixels};
    const auto gif = host::gpu::encode_image_frames(host::gpu::ImageFormat::gif, frames, 0.85);
    require(gif && host::gpu::image_frame_count(*gif).value_or(0) == 2, "a two-frame GIF");
    const auto header = host::gpu::image_frame(*png, 0, false);
    require(header && header->width == 2 && header->height == 1 && header->rgba.empty() && header->has_alpha, "a PNG frame header");
    const auto frame = host::gpu::image_frame(*png, 0, true);
    require(frame && frame->rgba == pixels.rgba && frame->orientation == 1, "a PNG frame's pixels");
    require(host::gpu::image_frame(*png, 1, false).error() == host::Error::out_of_range, "no second PNG frame");
    // A GIF keeps a transparent pixel transparent (its transparent index).
    const host::gpu::Pixels clear{2, 1, {255, 0, 0, 255, 0, 0, 0, 0}};
    const auto clear_gif = host::gpu::encode_image(clear, host::gpu::ImageFormat::gif);
    const auto clear_frame = clear_gif ? host::gpu::image_frame(*clear_gif, 0, true) : host::Result<host::gpu::ImageFrame>(host::Error::io);
    require(clear_frame && clear_frame->has_alpha && clear_frame->rgba.size() == 8 && clear_frame->rgba[3] == 255 && clear_frame->rgba[7] == 0,
        "a GIF's transparent pixel");
}

void fonts_area() {
    // Fonts: a system family, its glyphs, metrics, outlines and tables; a layout and a fallback.
    namespace gpu = host::gpu;
    const auto sans = sans_family();
    const auto system = gpu::system_fonts();
    require(system && *system && *system == *gpu::system_fonts(), "the system fonts (one collection)");
    const auto sans_face = gpu::family_font(*system, sans.family, gpu::font_weight::normal, gpu::font_style::normal, gpu::font_stretch::normal);
    require(static_cast<bool>(sans_face), "the sans family");
    const auto info = sans_face->info();
    require(info && info->family == sans.family && info->metrics.units_per_em > 0 && info->metrics.ascent > 0 && !info->monospace,
        "the sans family's names and metrics");
    require(sans_face->same_face(*sans_face) && sans_face->glyph_count() > 100, "a face is itself; the sans family has glyphs");
    const std::uint32_t letters[] = {'A', 0x10ffff};
    const auto glyphs = sans_face->glyphs(letters);
    require(glyphs && (*glyphs)[0] != 0 && (*glyphs)[1] == 0, "a glyph for A, none for U+10FFFF");
    const std::uint16_t a[] = {(*glyphs)[0]};
    const auto metrics = sans_face->glyph_metrics(a);
    require(metrics && (*metrics)[0].advance_width > 0, "A's advance");
    const gpu::Point origin[] = {{0, 0}};
    const auto outline = sans_face->outlines(12, a, origin, {});
    require(outline && !outline->empty() && outline->front().op == gpu::PathOp::move, "A's outline");
    const auto head = sans_face->table(0x68656164);   // 'head'
    require(head && head->size() >= 54 && sans_face->table(0x7a7a7a7a).error() == host::Error::not_found, "font tables");
    const auto named = gpu::named_font(*system, gpu::FontName::postscript, sans.postscript);
    require(named && named->same_face(*sans_face), "the sans family by PostScript name");
    const auto names = gpu::family_names(*system);
    require(names && std::find(names->begin(), names->end(), sans.family) != names->end(), "the sans family is a system family");
    const auto faces = gpu::family_faces(*system, sans.family);
    require(faces && faces->size() >= 2, "the sans family's faces");
    require(!gpu::family_font(*system, "No Such Family 4711", 400, 0, 5), "an unknown family");
    // The Windows UI families the macOS layer maps Apple names to resolve on
    // every host (on Linux, fontconfig's stand-ins for them).
    const auto ui_face = gpu::family_font(*system, "Segoe UI", 400, 0, 5);
    const auto mono_face = gpu::family_font(*system, "Consolas", 400, 0, 5);
    require(ui_face && mono_face && mono_face->info() && mono_face->info()->monospace && ui_face->info() && !ui_face->info()->monospace,
        "the system UI and monospace families");
    require(gpu::register_font_file({}).error() == host::Error::invalid_argument &&
                gpu::register_font_file(std::vector<std::uint8_t>(64, 1)).error() == host::Error::unsupported,
        "font files that are not fonts");

    gpu::TextLayoutRequest request;
    request.text = u"Hello";
    request.base.collection = *system;
    request.base.family = sans.family;
    request.width = request.height = 10000;
    const auto layout = gpu::layout_text(request);
    require(layout && layout->lines.size() == 1 && layout->lines[0].length == 5 && layout->runs.size() == 1 &&
                layout->runs[0].glyphs.size() == 5 && layout->runs[0].font.same_face(*sans_face),
        "a one-line layout in the sans family");
    const auto fallback = gpu::fallback_font(u"\u4e2d", sans.family, 400, 0, 5);
    require(fallback && fallback->length == 1 && !fallback->font.same_face(*sans_face), "a fallback face for a CJK character");

    // Lines end after their newline (and the spaces a wrap leaves); spans' tags reach their runs.
    request.text = u"ab\ncd";
    const auto two_lines = gpu::layout_text(request);
    require(two_lines && two_lines->lines.size() == 2 && two_lines->lines[0].length == 3 && two_lines->lines[0].newline_length == 1 &&
                two_lines->lines[1].length == 2 && two_lines->lines[1].newline_length == 0,
        "a newline ends a line");
    request.text = u"Hello world";
    request.base.size = 12;
    request.width = 40;
    const auto wrapped = gpu::layout_text(request);
    require(wrapped && wrapped->lines.size() == 2 && wrapped->lines[0].length == 6 && wrapped->lines[1].length == 5, "a word wraps");
    request.width = 10000;
    gpu::TextSpan spans[2];
    spans[0] = request.base;
    spans[0].start = 0;
    spans[0].length = 5;
    spans[0].tag = 7;
    spans[1] = request.base;
    spans[1].start = 5;
    spans[1].length = 6;
    spans[1].tag = 9;
    request.spans = spans;
    const auto tagged = gpu::layout_text(request);
    require(tagged && tagged->runs.size() == 2 && tagged->runs[0].tag == 7 && tagged->runs[0].text_position == 0 &&
                tagged->runs[0].text_length == 5 && tagged->runs[1].tag == 9 && tagged->runs[1].text_position == 5 &&
                tagged->runs[1].clusters.size() == 6 && tagged->runs[1].x > tagged->runs[0].x,
        "spans' tags reach their runs");
}

void canvas_area() {
    // 2D: a square filled on a surface, read back.
    namespace gpu = host::gpu;
    auto surface = gpu::Surface::create(8, 8);
    require(surface && *surface, "a surface");
    const gpu::PathElement square[] = {{gpu::PathOp::move, {gpu::Point{2, 2}}}, {gpu::PathOp::line, {gpu::Point{6, 2}}},
                                       {gpu::PathOp::line, {gpu::Point{6, 6}}}, {gpu::PathOp::line, {gpu::Point{2, 6}}},
                                       {gpu::PathOp::close, {}}};
    const auto geometry = gpu::Geometry::path(square, false);
    require(geometry && *geometry, "a square geometry");
    require(static_cast<bool>((*surface)->begin()), "begin drawing");
    (*surface)->set_transform({});
    gpu::Brush red;
    red.color = {1, 0, 0, 1};
    require(static_cast<bool>((*surface)->fill(*geometry, red)), "fill the square");
    require(static_cast<bool>((*surface)->end()), "end drawing");
    {
        const auto locked = (*surface)->lock({0, 0, 8, 8}, false);   // one lock at a time (WIC)
        require(locked && locked->at(4, 4, {0, 0, 8, 8})[2] == 255 && locked->at(4, 4, {0, 0, 8, 8})[3] == 255 &&
                    locked->at(0, 0, {0, 0, 8, 8})[3] == 0,
            "the square is red, the corner clear");
    }

    // Stroke hits and widening; an axis clip; pixels written through a lock.
    require(geometry->stroke_contains({4, 2.2}, 1).value_or(false) && !geometry->stroke_contains({4, 4}, 1).value_or(true),
        "a point on the stroke, one inside");
    const auto outline = geometry->widened(2, {}, {});
    require(outline && outline->size() > 4 && outline->front().op == gpu::PathOp::move, "the stroke's outline");
    {
        const auto written = (*surface)->lock({0, 0, 8, 8}, true);
        require(static_cast<bool>(written), "a lock for writing");
        written->at(6, 7, {0, 0, 8, 8})[3] = 255;
    }
    require(static_cast<bool>((*surface)->begin()), "begin again");
    (*surface)->push_axis_clip({0, 0, 3, 8}, false);
    gpu::Brush blue;
    blue.color = {0, 0, 1, 1};
    require(static_cast<bool>((*surface)->fill_rect({0, 0, 8, 8}, blue)), "fill under a clip");
    (*surface)->pop_axis_clip();
    require(static_cast<bool>((*surface)->end()), "end again");
    const auto clipped = (*surface)->lock({0, 0, 8, 8}, false);
    require(clipped && clipped->at(1, 1, {0, 0, 8, 8})[0] == 255 && clipped->at(6, 7, {0, 0, 8, 8})[3] == 255 &&
                clipped->at(4, 4, {0, 0, 8, 8})[2] == 255 && clipped->at(7, 0, {0, 0, 8, 8})[3] == 0,
        "the clip kept the fill left; the written pixel stayed");
}

void raster_text_area() {
    // System text rasterizing: the sans family at 64 pixels.
    namespace gpu = host::gpu;
    const auto sans = sans_family();
    const gpu::RasterFont raster{sans.family, 256};
    const auto metrics = gpu::raster_metrics(raster);
    require(metrics && metrics->ascent > 40 && metrics->descent > 5 && metrics->cap_height, "the sans family's raster metrics");
    const auto width = gpu::raster_width(raster, u"Hello");
    const auto prefix = gpu::raster_prefix_widths(raster, u"Hello");
    require(width && *width > 50 && prefix && prefix->size() == 5 && prefix->back() == *width && (*prefix)[0] < (*prefix)[1],
        "advances of a line");
    const auto coverage = gpu::raster_coverage(raster, u"H", 64, 80, 2, 60);
    require(coverage && coverage->size() == 64u * 80u && *std::max_element(coverage->begin(), coverage->end()) > 0.9F,
        "an H is drawn");
}

void midi_area() {
    host::midi::Devices devices;
    const auto inputs = devices.inputs();
    const auto outputs = devices.outputs();
    require(inputs && outputs, "MIDI ports list");
    const std::uint8_t note[] = {0x90, 60, 0};
    require(!devices.open_input(inputs->size() + 1000, {}), "a missing MIDI input is refused");
    require(!devices.send(outputs->size() + 1000, note), "a missing MIDI output is refused");
}

void audio_area() {
    const auto endpoints = host::audio::endpoints();
    require(static_cast<bool>(endpoints) || endpoints.error() == host::Error::unsupported, "audio endpoints list (or no audio on this host)");
    if (!endpoints) return;
    for (const auto& endpoint : endpoints->endpoints) require(!endpoint.uid.empty(), "audio endpoints have uids");
    require(host::audio::open_output("no such endpoint 4711", 0, 0, [](float*, std::uint32_t, std::uint32_t) {}).error() == host::Error::not_found,
        "an unknown output endpoint is not found");
    // The default output asks for frames once started; they are silence, so nothing is heard.
    if (endpoints->default_output.empty()) return;
    std::atomic<std::uint32_t> rendered{0}, channels{0};
    const auto output = host::audio::open_output("", 0, 0, [&](float* samples, std::uint32_t frames, std::uint32_t) {
        std::fill(samples, samples + std::size_t(frames) * channels, 0.0F);
        rendered += frames;
    });
    require(static_cast<bool>(output), "the default output opens");
    const auto format = host::audio::output_format(*output);
    require(format.sample_rate > 0 && format.channels > 0 && format.period_frames > 0, "its format");
    channels = format.channels;   // before the start: render is not called until then
    require(static_cast<bool>(host::audio::start_output(*output)), "the default output starts");
    const auto deadline = host::time::monotonic_ns() + 2'000'000'000ULL;
    while (rendered < format.sample_rate / 20 && host::time::monotonic_ns() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    host::audio::stop_output(*output);
    const std::uint32_t after_stop = rendered;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(after_stop >= format.sample_rate / 20 && rendered == after_stop, "50 ms of silence rendered, none after the stop");
    // Process loopback of this process alone (never another program's audio): its silent output comes back, in the
    // asked default format. A process that does not exist is not found.
    std::atomic<std::uint64_t> looped{0};
    const auto tap = host::audio::open_loopback({0, true}, 0, 0, [&](const float*, std::uint32_t frames, std::uint64_t) { looped += frames; });
    if (!tap) {
        require(tap.error() == host::Error::unsupported, std::string("process loopback opens, or is unsupported here: ") + std::string(host::name(tap.error())));
        std::cout << "no process loopback on this backend: skipped" << std::endl;
    } else {
        const auto tap_format = host::audio::input_format(*tap);
        require(tap_format.sample_rate == 48000 && tap_format.channels == 2, "the loopback's default format");
        require(static_cast<bool>(host::audio::start_output(*output)) && static_cast<bool>(host::audio::start_input(*tap)), "the output and its loopback start");
        const auto until = host::time::monotonic_ns() + 3'000'000'000ULL;
        while (looped < 2400 && host::time::monotonic_ns() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        host::audio::stop_input(*tap);
        host::audio::stop_output(*output);
        require(looped >= 2400, "this process's own silence comes back: " + std::to_string(looped.load()) + " frames");
        host::audio::close_input(*tap);
        std::cout << "process loopback of this process: " << looped.load() << " frames at " << tap_format.sample_rate << " Hz" << std::endl;
    }
    const auto missing = host::audio::open_loopback({0x7ffffff0u, true}, 0, 0, [](const float*, std::uint32_t, std::uint64_t) {});
    require(!missing && (missing.error() == host::Error::not_found || missing.error() == host::Error::unsupported), "no loopback of a process that does not exist");
    host::audio::close_output(*output);
}

void camera_area() {
    // Privacy settings can prevent format probing even for listed devices.
    const auto cameras = host::camera::cameras();
    require(static_cast<bool>(cameras), "cameras list");
    const bool denied = host::camera::camera_access() == host::camera::Access::denied;
    for (const auto& camera : *cameras) {
        require(!camera.id.empty(), "cameras have ids");
        if (!denied) require(!camera.formats.empty(), "accessible cameras have formats");
    }
    const auto unknown = host::camera::open("no such camera 4711", 0, 0, 0, [](const host::camera::Picture&) {});
    require(!unknown && (unknown.error() == host::Error::not_found || unknown.error() == host::Error::unsupported), "an unknown camera is refused");
}

void speech_area() {
    const auto voices = host::speech::voices();
    require(static_cast<bool>(voices) || voices.error() == host::Error::unsupported, "speech voices list (or no speech on this host)");
}

#if defined(ALCHEMY_HOST_LINUX)
void linux_desktop_gui_features();
void linux_wayland_mock_compositor_test();
#endif

void real_backend() {
    const auto monitors = host::ui::monitors();
    require(static_cast<bool>(monitors), "monitors list");
    for (const auto& monitor : *monitors) require(!monitor.primary || (monitor.left == 0 && monitor.top == 0), "the primary monitor is at the origin");
    require(static_cast<bool>(host::ui::idle_ms()) && static_cast<bool>(host::ui::keyboard_kind()), "input queries answer");
    require(static_cast<bool>(host::ui::reduce_motion()) && static_cast<bool>(host::ui::high_contrast()), "accessibility settings answer");

    auto timer = host::ui::FrameTimer::create();
    require(timer && static_cast<bool>(*timer), "a frame timer");
    const auto start = host::time::monotonic_ns();
    require(static_cast<bool>(timer->wait(2'000'000, 1000)), "the frame timer waits");
    const auto waited = host::time::monotonic_ns() - start;
    require(waited >= 1'000'000 && waited < 900'000'000, "the frame timer waits about its delay");
    require(static_cast<bool>(timer->wait(5'000'000'000, 20)), "a wait ends at its limit");
    require(!host::ui::FrameTimer().wait(1, 1), "no timer, no wait");

    // Dialogs (nothing is shown: an alert needs a button).
    require(host::ui::show_alert({}).error() == host::Error::invalid_argument, "an alert without buttons is refused");
    require(host::ui::disable_windows({}, 0).empty(), "no windows, none disabled");
    host::ui::enable_windows({});
    require(static_cast<bool>(host::ui::screen_reader()) && static_cast<bool>(host::ui::dark_appearance()) &&
                static_cast<bool>(host::ui::desktop_picture()),
            "shell settings answer");
    require(static_cast<bool>(host::ui::reveal_files({})), "revealing nothing opens nothing");
    {
        const auto supported = host::ui::notifications_supported();
        require(supported && *supported, "desktop notifications supported on real backend");
        if (const auto cloak = host::process::environment("ALCHEMY_GUI_CLOAK"); cloak && !cloak->empty() && *cloak != "0") {
            require(static_cast<bool>(host::ui::post_notification({"test-1", "AlchemyTest", "Hello", "Sub", "Body", true})),
                    "cloaked post_notification succeeds");
            require(static_cast<bool>(host::ui::withdraw_notification("test-1")), "cloaked withdraw_notification succeeds");
            require(static_cast<bool>(host::ui::clear_notifications()), "cloaked clear_notifications succeeds");
        } else {
            require(static_cast<bool>(host::ui::withdraw_notification("nonexistent-test-id")),
                    "withdrawing unknown notification is a no-op");
        }
    }
    // Vulkan: the loader is the system's (or there is none).
    {
        const auto loader = host::gpu::vulkan_get_instance_proc_addr();
        require(loader ? *loader != nullptr : loader.error() == host::Error::not_found, "the Vulkan loader");
        require(host::gpu::vulkan_surface_extension() == (host::backend() == "win32" ? "VK_KHR_win32_surface" : "VK_KHR_xcb_surface"),
                "the window surface extension");
        require(host::ui::window_client_size(0).error() == host::Error::not_found, "no window, no client area");
    }

    // The run loop's waits: a signaled event, a timeout, the handle limit.
    {
        const auto event = host::sync::create_event(false, false);
        require(static_cast<bool>(event), "an event");
        const host::OwnedHandle owned(*event);
        const host::Handle handles[] = {*event};
        require(host::ui::wait_for_input(handles, 0, false).error() == host::Error::timed_out, "an unsignaled event times out");
        require(static_cast<bool>(host::sync::set_event(*event)), "set the event");
        const auto woken = host::ui::wait_for_input(handles, 1000, true);
        require(woken && *woken == 0, "a signaled event wakes the wait");
        require(host::ui::wait_limit() >= 2 && host::ui::wait_for_input({}, 0, false).error() == host::Error::invalid_argument,
            "the wait needs a handle");
        require(!host::ui::in_modal_loop(), "not in a modal loop");
    }

    // Spell checking: whatever languages the host has; an unknown one finds nothing.
    const auto languages = host::ui::spelling_languages();
    require(static_cast<bool>(languages), "spelling languages list");
    const auto unknown = host::ui::check_spelling("xx-XX", u"teh qiuck");
    require(unknown && unknown->empty(), "an unknown language finds nothing");
    for (const auto& language : *languages)
        if (language == "en-US") {
            const auto found = host::ui::check_spelling(language, u"the qiuck fox");
            require(found && found->size() == 1 && (*found)[0].start == 4 && (*found)[0].length == 5, "a misspelled word is found");
            const auto guesses = host::ui::spelling_suggestions(language, u"qiuck");
            require(guesses && !guesses->empty(), "suggestions for a misspelled word");
        }
    const auto server = host::ui::create_window_server();
    require(server != nullptr, "a window server");

    // Another thread's host stack, sampled while it sleeps.
    std::atomic<std::uint64_t> sleeper_id{0};
    std::atomic<bool> stop{false};
    std::thread sleeper([&] {
        sleeper_id = host::process::current_thread_id();
        while (!stop) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    });
    while (!sleeper_id) std::this_thread::yield();
    const auto stack = host::ui::sample_thread_stack(sleeper_id, 24);
    stop = true;
    sleeper.join();
    require(stack && !stack->empty() && stack->size() <= 24 && !stack->front().module.empty(), "a sleeping thread's host stack");
    require(host::ui::sample_thread_stack(sleeper_id, 24).error() != host::Error::none, "an exited thread cannot be sampled");
#if defined(ALCHEMY_HOST_LINUX)
    linux_desktop_gui_features();
    linux_wayland_mock_compositor_test();
#endif
}

#if defined(ALCHEMY_HOST_LINUX)
struct ScopedEnv {
    std::string name;
    bool had_value{};
    std::string old_value;
    explicit ScopedEnv(const char* key) : name(key) {
        if (const char* current = std::getenv(key)) {
            had_value = true;
            old_value = current;
        }
    }
    void set(const char* value) const { ::setenv(name.c_str(), value, 1); }
    void unset() const { ::unsetenv(name.c_str()); }
    ~ScopedEnv() {
        if (had_value) ::setenv(name.c_str(), old_value.c_str(), 1);
        else ::unsetenv(name.c_str());
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
};

xcb_atom_t intern_atom_sync(xcb_connection_t* conn, const char* name) {
    auto* reply = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0, static_cast<std::uint16_t>(std::strlen(name)), name), nullptr);
    if (!reply) return XCB_NONE;
    const xcb_atom_t value = reply->atom;
    std::free(reply);
    return value;
}

void linux_desktop_gui_features() {
    namespace gui = alchemy::gui;

    // Cloaked mode must refuse modal alerts and file panels immediately without blocking.
    {
        ScopedEnv cloak("ALCHEMY_GUI_CLOAK");
        cloak.set("1");
        host::ui::AlertDialog alert;
        alert.instruction = "Cloaked alert check";
        alert.buttons = {"OK"};
        require(host::ui::show_alert(alert).error() == host::Error::unsupported, "cloaked show_alert returns unsupported");
        require(host::ui::run_file_dialog({}).error() == host::Error::unsupported, "cloaked run_file_dialog returns unsupported");
    }

    // Default-scale window server checks: XDND v5, cursor confinement, relative mouse, IME.
    {
        ScopedEnv gdk_scale("GDK_SCALE");
        ScopedEnv qt_scale("QT_SCALE_FACTOR");
        gdk_scale.unset();
        qt_scale.unset();

        auto server = host::ui::create_window_server();
        require(server != nullptr, "Linux window server constructs");
        if (!server->interactive()) return;

        const auto screens = server->screens();
        require(!screens.empty(), "at least one screen");
        const double scale = screens[0].backing_scale;
        require(scale >= 1.0, "backing scale is at least 1.0");
        require(std::abs(screens[0].frame.size.width * scale - static_cast<double>(screens[0].pixel_width)) < 1.5 &&
                    std::abs(screens[0].frame.size.height * scale - static_cast<double>(screens[0].pixel_height)) < 1.5,
                "screen frame points match pixel dimensions divided by backing scale");

        struct RecordingSink final : gui::WindowEventSink {
            bool drag_entered{};
            bool dropped{};
            std::vector<std::string> dropped_paths;
            double delta_x{};
            double delta_y{};
            int motion_events{};
            void handle_event(const gui::Event& event) override {
                if (event.kind == gui::EventKind::notification) {
                    if (event.notification == gui::Notification::drag_entered) drag_entered = true;
                    else if (event.notification == gui::Notification::files_dropped) {
                        dropped = true;
                        dropped_paths = event.paths;
                    }
                } else if (event.kind == gui::EventKind::input && event.type == gui::event_type::mouse_moved) {
                    delta_x += event.delta_x;
                    delta_y += event.delta_y;
                    ++motion_events;
                }
            }
            std::uint64_t drag_operation(gui::WindowId) override { return gui::drag_operation::copy; }
        };

        auto sink = std::make_shared<RecordingSink>();
        gui::WindowDesc desc;
        desc.content_rect = {{40, 40}, {240, 160}};
        desc.title = "Alchemy Linux Host Test";
        desc.visible = true;
        desc.accepts_mouse_moved = true;
        const gui::WindowId win = server->create_window(desc, sink);
        const auto native = reinterpret_cast<std::uintptr_t>(server->native_handle(win));
        require(native != 0, "X11 window handle is non-zero");
        require(server->backing_scale(win) == scale, "window backing_scale matches screen");
        const auto px_size = server->content_pixel_size(win);
        const auto client_px = host::ui::window_client_size(native);
        require(client_px && std::abs(px_size.width - static_cast<double>(client_px->width)) < 1.0 &&
                    std::abs(px_size.height - static_cast<double>(client_px->height)) < 1.0,
                "content_pixel_size matches X11 client geometry");

        for (int i = 0; i < 10; ++i) {
            server->dispatch_messages();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // XDND v5: XdndAware property must advertise version 5 on created top-level windows.
        {
            xcb_connection_t* probe = xcb_connect(nullptr, nullptr);
            require(probe && !xcb_connection_has_error(probe), "probe XCB connection opens");
            const xcb_atom_t aware = intern_atom_sync(probe, "XdndAware");
            require(aware != XCB_NONE, "XdndAware atom exists");
            auto* reply = xcb_get_property_reply(
                probe, xcb_get_property(probe, 0, static_cast<xcb_window_t>(native), aware, XCB_ATOM_ATOM, 0, 1), nullptr);
            require(reply != nullptr && reply->type == XCB_ATOM_ATOM && reply->format == 32 &&
                        xcb_get_property_value_length(reply) == 4,
                    "XdndAware property is set on the window");
            const auto version = *static_cast<const std::uint32_t*>(xcb_get_property_value(reply));
            std::free(reply);
            xcb_disconnect(probe);
            require(version == 5u, "XdndAware advertises protocol version 5");
        }

        // XDND v5 full Enter -> Position -> Selection -> Status -> Drop -> Finished round-trip.
        server->set_accepts_file_drops(win, true);
        {
            std::atomic<bool> status_accepted{false};
            std::atomic<bool> finished_accepted{false};
            std::atomic<bool> sender_done{false};
            const auto target_xid = static_cast<xcb_window_t>(native);
            std::thread sender([&, target_xid] {
                int preferred = 0;
                xcb_connection_t* conn = xcb_connect(nullptr, &preferred);
                if (!conn || xcb_connection_has_error(conn)) {
                    if (conn) xcb_disconnect(conn);
                    sender_done = true;
                    return;
                }
                auto it = xcb_setup_roots_iterator(xcb_get_setup(conn));
                for (int i = 0; i < preferred && it.rem; ++i) xcb_screen_next(&it);
                xcb_screen_t* scr = it.data;
                const xcb_window_t src_win = xcb_generate_id(conn);
                const std::uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
                xcb_create_window(conn, XCB_COPY_FROM_PARENT, src_win, scr->root, -10, -10, 1, 1, 0,
                                  XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
                const xcb_atom_t xdnd_sel = intern_atom_sync(conn, "XdndSelection");
                const xcb_atom_t xdnd_enter = intern_atom_sync(conn, "XdndEnter");
                const xcb_atom_t xdnd_pos = intern_atom_sync(conn, "XdndPosition");
                const xcb_atom_t xdnd_status = intern_atom_sync(conn, "XdndStatus");
                const xcb_atom_t xdnd_drop = intern_atom_sync(conn, "XdndDrop");
                const xcb_atom_t xdnd_fin = intern_atom_sync(conn, "XdndFinished");
                const xcb_atom_t xdnd_copy = intern_atom_sync(conn, "XdndActionCopy");
                const xcb_atom_t uri_list = intern_atom_sync(conn, "text/uri-list");
                xcb_set_selection_owner(conn, src_win, xdnd_sel, XCB_CURRENT_TIME);

                xcb_client_message_event_t enter{};
                enter.response_type = XCB_CLIENT_MESSAGE;
                enter.format = 32;
                enter.window = target_xid;
                enter.type = xdnd_enter;
                enter.data.data32[0] = src_win;
                enter.data.data32[1] = 5u << 24;
                enter.data.data32[2] = uri_list;
                xcb_send_event(conn, 0, target_xid, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&enter));

                xcb_client_message_event_t pos{};
                pos.response_type = XCB_CLIENT_MESSAGE;
                pos.format = 32;
                pos.window = target_xid;
                pos.type = xdnd_pos;
                pos.data.data32[0] = src_win;
                pos.data.data32[2] = (100u << 16) | 100u;
                pos.data.data32[3] = XCB_CURRENT_TIME;
                pos.data.data32[4] = xdnd_copy;
                xcb_send_event(conn, 0, target_xid, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&pos));
                xcb_flush(conn);

                bool drop_sent = false;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
                while (std::chrono::steady_clock::now() < deadline && !finished_accepted) {
                    while (auto* ev = xcb_poll_for_event(conn)) {
                        const auto kind = ev->response_type & 0x7f;
                        if (kind == XCB_SELECTION_REQUEST) {
                            const auto& req = *reinterpret_cast<xcb_selection_request_event_t*>(ev);
                            xcb_selection_notify_event_t notify{};
                            notify.response_type = XCB_SELECTION_NOTIFY;
                            notify.time = req.time;
                            notify.requestor = req.requestor;
                            notify.selection = req.selection;
                            notify.target = req.target;
                            notify.property = XCB_NONE;
                            if (req.selection == xdnd_sel && req.target == uri_list) {
                                static constexpr char payload[] = "file:///tmp/alchemy%20drop.txt\r\n";
                                const xcb_atom_t prop = req.property != XCB_NONE ? req.property : req.target;
                                xcb_change_property(conn, XCB_PROP_MODE_REPLACE, req.requestor, prop, uri_list, 8,
                                                    sizeof(payload) - 1, payload);
                                notify.property = prop;
                            }
                            xcb_send_event(conn, 0, req.requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&notify));
                            xcb_flush(conn);
                        } else if (kind == XCB_CLIENT_MESSAGE) {
                            const auto& msg = *reinterpret_cast<xcb_client_message_event_t*>(ev);
                            if (msg.type == xdnd_status && !drop_sent) {
                                status_accepted = ((msg.data.data32[1] & 1u) != 0) && (msg.data.data32[4] == xdnd_copy);
                                xcb_client_message_event_t drop{};
                                drop.response_type = XCB_CLIENT_MESSAGE;
                                drop.format = 32;
                                drop.window = target_xid;
                                drop.type = xdnd_drop;
                                drop.data.data32[0] = src_win;
                                drop.data.data32[2] = XCB_CURRENT_TIME;
                                xcb_send_event(conn, 0, target_xid, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&drop));
                                xcb_flush(conn);
                                drop_sent = true;
                            } else if (msg.type == xdnd_fin) {
                                finished_accepted = (msg.data.data32[1] & 1u) != 0;
                            }
                        }
                        std::free(ev);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                xcb_destroy_window(conn, src_win);
                xcb_flush(conn);
                xcb_disconnect(conn);
                sender_done = true;
            });

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
            while (std::chrono::steady_clock::now() < deadline && (!sink->dropped || !sender_done)) {
                server->dispatch_messages();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            sender.join();
            require(sink->drag_entered && sink->dropped, "XDND drag_entered and files_dropped delivered");
            require(sink->dropped_paths.size() == 1 && sink->dropped_paths[0] == "/tmp/alchemy drop.txt",
                    "XDND percent-decoded file:// URI path");
            require(status_accepted && finished_accepted, "XDND replied with XdndStatus and XdndFinished");
        }

        // Cursor confinement and relative mouse mode round-trip on Xvfb.
        server->show(win, gui::ShowCommand::make_key_and_order_front);
        for (int i = 0; i < 10; ++i) {
            server->dispatch_messages();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        server->confine_cursor(win, gui::Rect{{0, 0}, {240, 160}});
        server->dispatch_messages();
        server->confine_cursor(win, std::nullopt);
        server->dispatch_messages();

        server->associate_mouse_and_cursor(false);
        for (int i = 0; i < 8; ++i) {
            server->dispatch_messages();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        sink->motion_events = 0;
        sink->delta_x = 0.0;
        sink->delta_y = 0.0;
        {
            xcb_connection_t* mover = xcb_connect(nullptr, nullptr);
            if (mover && !xcb_connection_has_error(mover)) {
                xcb_warp_pointer(mover, XCB_NONE, XCB_NONE, 0, 0, 0, 0, 16, 12);
                xcb_flush(mover);
            }
            if (mover) xcb_disconnect(mover);
        }
        const auto rel_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (std::chrono::steady_clock::now() < rel_deadline && sink->motion_events == 0) {
            server->dispatch_messages();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (sink->motion_events > 0)
            require(std::abs(sink->delta_x) > 0.0 || std::abs(sink->delta_y) > 0.0, "relative mouse reports non-zero motion delta");
        server->associate_mouse_and_cursor(true);
        server->dispatch_messages();

        // IME text input enable/disable and discard_marked_text.
        server->set_text_input_enabled(win, true);
        server->discard_marked_text(win);
        server->set_text_input_enabled(win, false);
        server->set_text_input_enabled(win, true);

        server->destroy_window(win);
        server->shutdown();
    }

    // HiDPI backing scale override (GDK_SCALE=2) scales points <-> X11 physical pixels consistently.
    {
        ScopedEnv gdk_scale("GDK_SCALE");
        ScopedEnv qt_scale("QT_SCALE_FACTOR");
        gdk_scale.set("2");
        qt_scale.unset();

        auto hidpi = host::ui::create_window_server();
        require(hidpi != nullptr, "HiDPI window server constructs");
        if (!hidpi->interactive()) return;
        const auto screens = hidpi->screens();
        require(!screens.empty() && screens[0].backing_scale == 2.0, "GDK_SCALE=2 sets screen backing_scale to 2.0");
        require(std::abs(screens[0].frame.size.width * 2.0 - static_cast<double>(screens[0].pixel_width)) < 1.5 &&
                    std::abs(screens[0].frame.size.height * 2.0 - static_cast<double>(screens[0].pixel_height)) < 1.5,
                "HiDPI screen frame is half the physical pixel dimensions");

        gui::WindowDesc desc;
        desc.content_rect = {{10, 20}, {100, 60}};
        desc.title = "HiDPI Test";
        desc.visible = false;
        const gui::WindowId win = hidpi->create_window(desc, nullptr);
        require(hidpi->backing_scale(win) == 2.0, "HiDPI window backing_scale is 2.0");
        const auto px = hidpi->content_pixel_size(win);
        require(px.width == 200.0 && px.height == 120.0, "HiDPI content_pixel_size is 2x content points");
        const auto client = host::ui::window_client_size(reinterpret_cast<std::uintptr_t>(hidpi->native_handle(win)));
        require(client && client->width == 200 && client->height == 120, "HiDPI X11 window client size is 200x120 pixels");
        hidpi->set_content_rect(win, {{15, 25}, {150, 80}});
        const auto resized_px = hidpi->content_pixel_size(win);
        require(resized_px.width == 300.0 && resized_px.height == 160.0, "HiDPI set_content_rect scales pixel size");
        hidpi->destroy_window(win);
        hidpi->shutdown();
    }
}

namespace wayland_mock {

struct wl_display;
struct wl_event_loop;
struct wl_event_source;
struct wl_client;
struct wl_global;
struct wl_resource;
struct wl_shm_buffer;

struct wl_message {
    const char* name;
    const char* signature;
    const struct wl_interface** types;
};
struct wl_interface {
    const char* name;
    int version;
    int method_count;
    const wl_message* methods;
    int event_count;
    const wl_message* events;
};
struct wl_array {
    std::size_t size;
    std::size_t alloc;
    void* data;
};

using wl_global_bind_func_t = void (*)(wl_client*, void*, std::uint32_t, std::uint32_t);
using wl_resource_destroy_func_t = void (*)(wl_resource*);
using wl_event_loop_fd_func_t = int (*)(int, std::uint32_t, void*);

struct ServerApi {
    wl_display* (*display_create)() = nullptr;
    void (*display_destroy)(wl_display*) = nullptr;
    int (*display_add_socket)(wl_display*, const char*) = nullptr;
    int (*display_init_shm)(wl_display*) = nullptr;
    wl_event_loop* (*display_get_event_loop)(wl_display*) = nullptr;
    void (*display_flush_clients)(wl_display*) = nullptr;
    std::uint32_t (*display_next_serial)(wl_display*) = nullptr;
    int (*event_loop_dispatch)(wl_event_loop*, int) = nullptr;
    wl_event_source* (*event_loop_add_fd)(wl_event_loop*, int, std::uint32_t, wl_event_loop_fd_func_t, void*) = nullptr;
    int (*event_source_remove)(wl_event_source*) = nullptr;
    wl_global* (*global_create)(wl_display*, const wl_interface*, int, void*, wl_global_bind_func_t) = nullptr;
    void (*global_destroy)(wl_global*) = nullptr;
    wl_resource* (*resource_create)(wl_client*, const wl_interface*, int, std::uint32_t) = nullptr;
    void (*resource_destroy)(wl_resource*) = nullptr;
    void (*resource_set_implementation)(wl_resource*, const void*, void*, wl_resource_destroy_func_t) = nullptr;
    void* (*resource_get_user_data)(wl_resource*) = nullptr;
    void (*resource_post_event)(wl_resource*, std::uint32_t, ...) = nullptr;
    wl_shm_buffer* (*shm_buffer_get)(wl_resource*) = nullptr;
    void (*shm_buffer_begin_access)(wl_shm_buffer*) = nullptr;
    void (*shm_buffer_end_access)(wl_shm_buffer*) = nullptr;
    void* (*shm_buffer_get_data)(wl_shm_buffer*) = nullptr;
    std::int32_t (*shm_buffer_get_width)(wl_shm_buffer*) = nullptr;
    std::int32_t (*shm_buffer_get_height)(wl_shm_buffer*) = nullptr;
    std::int32_t (*shm_buffer_get_stride)(wl_shm_buffer*) = nullptr;

    const wl_interface* wl_compositor_interface = nullptr;
    const wl_interface* wl_surface_interface = nullptr;
    const wl_interface* wl_region_interface = nullptr;
    const wl_interface* wl_output_interface = nullptr;
    const wl_interface* wl_seat_interface = nullptr;
    const wl_interface* wl_pointer_interface = nullptr;
    const wl_interface* wl_keyboard_interface = nullptr;

    wl_interface xdg_wm_base{};
    wl_interface xdg_positioner{};
    wl_interface xdg_surface{};
    wl_interface xdg_toplevel{};
    wl_interface xdg_popup{};
};

const ServerApi* load_server_api() {
    static const ServerApi* const api = []() -> const ServerApi* {
        void* client_lib = ::dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
        void* server_lib = ::dlopen("libwayland-server.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!client_lib || !server_lib) return nullptr;
        auto* a = new ServerApi;
        const auto bind = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(::dlsym(server_lib, name));
            return slot != nullptr;
        };
        if (!bind(a->display_create, "wl_display_create") ||
            !bind(a->display_destroy, "wl_display_destroy") ||
            !bind(a->display_add_socket, "wl_display_add_socket") ||
            !bind(a->display_init_shm, "wl_display_init_shm") ||
            !bind(a->display_get_event_loop, "wl_display_get_event_loop") ||
            !bind(a->display_flush_clients, "wl_display_flush_clients") ||
            !bind(a->display_next_serial, "wl_display_next_serial") ||
            !bind(a->event_loop_dispatch, "wl_event_loop_dispatch") ||
            !bind(a->event_loop_add_fd, "wl_event_loop_add_fd") ||
            !bind(a->event_source_remove, "wl_event_source_remove") ||
            !bind(a->global_create, "wl_global_create") ||
            !bind(a->global_destroy, "wl_global_destroy") ||
            !bind(a->resource_create, "wl_resource_create") ||
            !bind(a->resource_destroy, "wl_resource_destroy") ||
            !bind(a->resource_set_implementation, "wl_resource_set_implementation") ||
            !bind(a->resource_get_user_data, "wl_resource_get_user_data") ||
            !bind(a->resource_post_event, "wl_resource_post_event") ||
            !bind(a->shm_buffer_get, "wl_shm_buffer_get") ||
            !bind(a->shm_buffer_begin_access, "wl_shm_buffer_begin_access") ||
            !bind(a->shm_buffer_end_access, "wl_shm_buffer_end_access") ||
            !bind(a->shm_buffer_get_data, "wl_shm_buffer_get_data") ||
            !bind(a->shm_buffer_get_width, "wl_shm_buffer_get_width") ||
            !bind(a->shm_buffer_get_height, "wl_shm_buffer_get_height") ||
            !bind(a->shm_buffer_get_stride, "wl_shm_buffer_get_stride") ||
            !bind(a->wl_compositor_interface, "wl_compositor_interface") ||
            !bind(a->wl_surface_interface, "wl_surface_interface") ||
            !bind(a->wl_region_interface, "wl_region_interface") ||
            !bind(a->wl_output_interface, "wl_output_interface") ||
            !bind(a->wl_seat_interface, "wl_seat_interface") ||
            !bind(a->wl_pointer_interface, "wl_pointer_interface") ||
            !bind(a->wl_keyboard_interface, "wl_keyboard_interface")) {
            delete a;
            return nullptr;
        }
        static const wl_interface* kNull[8] = {};
        static const wl_interface* t_pos[] = {&a->xdg_positioner};
        static const wl_interface* t_xsurf[2] = {&a->xdg_surface, a->wl_surface_interface};
        static const wl_interface* t_tl[] = {&a->xdg_toplevel};
        static const wl_interface* t_pop[] = {&a->xdg_popup, &a->xdg_surface, &a->xdg_positioner};
        static const wl_interface* t_parent[] = {&a->xdg_toplevel};
        static const wl_interface* t_seat1[2] = {a->wl_seat_interface, nullptr};
        static const wl_interface* t_seat2[3] = {a->wl_seat_interface, nullptr, nullptr};
        static const wl_interface* t_menu[4] = {a->wl_seat_interface, nullptr, nullptr, nullptr};
        static const wl_interface* t_out[1] = {a->wl_output_interface};
        static const wl_interface* t_repos[] = {&a->xdg_positioner, nullptr};

        static const wl_message wm_reqs[] = {
            {"destroy", "", kNull}, {"create_positioner", "n", t_pos},
            {"get_xdg_surface", "no", t_xsurf}, {"pong", "u", kNull},
        };
        static const wl_message wm_evts[] = {{"ping", "u", kNull}};
        a->xdg_wm_base = {"xdg_wm_base", 6, 4, wm_reqs, 1, wm_evts};

        static const wl_message pos_reqs[] = {
            {"destroy", "", kNull}, {"set_size", "ii", kNull}, {"set_anchor_rect", "iiii", kNull},
            {"set_anchor", "u", kNull}, {"set_gravity", "u", kNull}, {"set_constraint_adjustment", "u", kNull},
            {"set_offset", "ii", kNull}, {"set_reactive", "3", kNull}, {"set_parent_size", "3ii", kNull},
            {"set_parent_configure", "3u", kNull},
        };
        a->xdg_positioner = {"xdg_positioner", 6, 10, pos_reqs, 0, nullptr};

        static const wl_message xs_reqs[] = {
            {"destroy", "", kNull}, {"get_toplevel", "n", t_tl}, {"get_popup", "n?oo", t_pop},
            {"set_window_geometry", "iiii", kNull}, {"ack_configure", "u", kNull},
        };
        static const wl_message xs_evts[] = {{"configure", "u", kNull}};
        a->xdg_surface = {"xdg_surface", 6, 5, xs_reqs, 1, xs_evts};

        static const wl_message tl_reqs[] = {
            {"destroy", "", kNull}, {"set_parent", "?o", t_parent}, {"set_title", "s", kNull},
            {"set_app_id", "s", kNull}, {"show_window_menu", "ouii", t_menu}, {"move", "ou", t_seat1},
            {"resize", "ouu", t_seat2}, {"set_max_size", "ii", kNull}, {"set_min_size", "ii", kNull},
            {"set_maximized", "", kNull}, {"unset_maximized", "", kNull}, {"set_fullscreen", "?o", t_out},
            {"unset_fullscreen", "", kNull}, {"set_minimized", "", kNull},
        };
        static const wl_message tl_evts[] = {
            {"configure", "iia", kNull}, {"close", "", kNull}, {"configure_bounds", "4ii", kNull},
            {"wm_capabilities", "5a", kNull},
        };
        a->xdg_toplevel = {"xdg_toplevel", 6, 14, tl_reqs, 4, tl_evts};

        static const wl_message pop_reqs[] = {
            {"destroy", "", kNull}, {"grab", "ou", t_seat1}, {"reposition", "3ou", t_repos},
        };
        static const wl_message pop_evts[] = {
            {"configure", "iiii", kNull}, {"popup_done", "", kNull}, {"repositioned", "3u", kNull},
        };
        a->xdg_popup = {"xdg_popup", 6, 3, pop_reqs, 3, pop_evts};
        return a;
    }();
    return api;
}

class Compositor {
public:
    Compositor() {
        api_ = load_server_api();
        if (!api_) return;
        std::string tmpl = "/tmp/alchemy-wl-test-XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* dir = ::mkdtemp(buf.data());
        if (!dir) return;
        runtime_dir_ = dir;
        socket_name_ = "alchemy-wayland-mock";

        {
            ScopedEnv xdg("XDG_RUNTIME_DIR");
            xdg.set(runtime_dir_.c_str());
            display_ = api_->display_create();
            if (!display_ || api_->display_add_socket(display_, socket_name_.c_str()) != 0) {
                cleanup();
                return;
            }
        }

        api_->display_init_shm(display_);
        loop_ = api_->display_get_event_loop(display_);
        if (::pipe2(wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
            cleanup();
            return;
        }
        wake_source_ = api_->event_loop_add_fd(loop_, wake_pipe_[0], 1, &on_wake, this);
        g_compositor_ = api_->global_create(display_, api_->wl_compositor_interface, 4, this, &bind_compositor);
        g_output_ = api_->global_create(display_, api_->wl_output_interface, 4, this, &bind_output);
        g_wm_base_ = api_->global_create(display_, &api_->xdg_wm_base, 4, this, &bind_wm_base);
        g_seat_ = api_->global_create(display_, api_->wl_seat_interface, 7, this, &bind_seat);

        running_ = true;
        thread_ = std::thread([this] {
            while (running_) {
                api_->event_loop_dispatch(loop_, 20);
                api_->display_flush_clients(display_);
            }
        });
        ready_ = true;
    }

    ~Compositor() {
        running_ = false;
        if (wake_pipe_[1] >= 0) {
            char b = 1;
            static_cast<void>(::write(wake_pipe_[1], &b, 1));
        }
        if (thread_.joinable()) thread_.join();
        cleanup();
    }

    bool ready() const noexcept { return ready_; }
    const std::string& runtime_dir() const noexcept { return runtime_dir_; }
    const std::string& socket_name() const noexcept { return socket_name_; }

    void run_on_server(std::function<void()> fn) {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        {
            std::lock_guard lk(tasks_mutex_);
            tasks_.push_back([&] {
                fn();
                api_->display_flush_clients(display_);
                std::lock_guard d(m);
                done = true;
                cv.notify_one();
            });
        }
        char b = 1;
        static_cast<void>(::write(wake_pipe_[1], &b, 1));
        std::unique_lock lk(m);
        cv.wait(lk, [&] { return done; });
    }

    void send_resize(std::int32_t w, std::int32_t h) {
        run_on_server([this, w, h] {
            if (!toplevel_res_ || !xdg_surface_res_) return;
            wl_array states{0, 0, nullptr};
            api_->resource_post_event(toplevel_res_, 0, w, h, &states);
            api_->resource_post_event(xdg_surface_res_, 0, api_->display_next_serial(display_));
        });
    }

    void send_pointer_and_keyboard() {
        run_on_server([this] {
            if (pointer_res_ && surface_res_) {
                api_->resource_post_event(pointer_res_, 0, api_->display_next_serial(display_), surface_res_, 20 * 256, 30 * 256);
                api_->resource_post_event(pointer_res_, 2, 100u, 50 * 256, 60 * 256);
                api_->resource_post_event(pointer_res_, 3, api_->display_next_serial(display_), 101u, 0x110u, 1u);
                api_->resource_post_event(pointer_res_, 3, api_->display_next_serial(display_), 102u, 0x110u, 0u);
                api_->resource_post_event(pointer_res_, 4, 103u, 0u, -10 * 256);
                api_->resource_post_event(pointer_res_, 5);
            }
            if (keyboard_res_ && surface_res_) {
                wl_array keys{0, 0, nullptr};
                api_->resource_post_event(keyboard_res_, 1, api_->display_next_serial(display_), surface_res_, &keys);
                api_->resource_post_event(keyboard_res_, 3, api_->display_next_serial(display_), 200u, 30u /* KEY_A */, 1u);
                api_->resource_post_event(keyboard_res_, 3, api_->display_next_serial(display_), 201u, 30u /* KEY_A */, 0u);
                api_->resource_post_event(keyboard_res_, 2, api_->display_next_serial(display_), surface_res_);
            }
        });
    }

    struct Snapshot {
        std::string title;
        std::uint32_t ack_count{};
        std::uint32_t commit_count{};
        std::int32_t committed_scale{};
        std::int32_t committed_width{};
        std::int32_t committed_height{};
        std::vector<std::uint8_t> committed_pixels;
    };

    Snapshot snapshot() {
        Snapshot s;
        run_on_server([&] {
            s.title = last_title_;
            s.ack_count = ack_count_;
            s.commit_count = commit_count_;
            s.committed_scale = committed_scale_;
            s.committed_width = committed_w_;
            s.committed_height = committed_h_;
            s.committed_pixels = committed_pixels_;
        });
        return s;
    }

private:
    void cleanup() {
        if (wake_source_ && api_) { api_->event_source_remove(wake_source_); wake_source_ = nullptr; }
        if (wake_pipe_[0] >= 0) { ::close(wake_pipe_[0]); wake_pipe_[0] = -1; }
        if (wake_pipe_[1] >= 0) { ::close(wake_pipe_[1]); wake_pipe_[1] = -1; }
        if (g_seat_ && api_) { api_->global_destroy(g_seat_); g_seat_ = nullptr; }
        if (g_wm_base_ && api_) { api_->global_destroy(g_wm_base_); g_wm_base_ = nullptr; }
        if (g_output_ && api_) { api_->global_destroy(g_output_); g_output_ = nullptr; }
        if (g_compositor_ && api_) { api_->global_destroy(g_compositor_); g_compositor_ = nullptr; }
        if (display_ && api_) { api_->display_destroy(display_); display_ = nullptr; }
        if (!runtime_dir_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(runtime_dir_, ec);
            runtime_dir_.clear();
        }
    }

    static int on_wake(int fd, std::uint32_t, void* data) {
        auto& self = *static_cast<Compositor*>(data);
        char buf[64];
        while (::read(fd, buf, sizeof(buf)) > 0) {}
        std::deque<std::function<void()>> batch;
        {
            std::lock_guard lk(self.tasks_mutex_);
            batch.swap(self.tasks_);
        }
        for (auto& fn : batch) fn();
        return 0;
    }

    struct CompositorImpl {
        void (*create_surface)(wl_client*, wl_resource*, std::uint32_t);
        void (*create_region)(wl_client*, wl_resource*, std::uint32_t);
    };
    struct SurfaceImpl {
        void (*destroy)(wl_client*, wl_resource*);
        void (*attach)(wl_client*, wl_resource*, wl_resource*, std::int32_t, std::int32_t);
        void (*damage)(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t);
        void (*frame)(wl_client*, wl_resource*, std::uint32_t);
        void (*set_opaque_region)(wl_client*, wl_resource*, wl_resource*);
        void (*set_input_region)(wl_client*, wl_resource*, wl_resource*);
        void (*commit)(wl_client*, wl_resource*);
        void (*set_buffer_transform)(wl_client*, wl_resource*, std::int32_t);
        void (*set_buffer_scale)(wl_client*, wl_resource*, std::int32_t);
        void (*damage_buffer)(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t);
        void (*offset)(wl_client*, wl_resource*, std::int32_t, std::int32_t);
    };
    struct RegionImpl {
        void (*destroy)(wl_client*, wl_resource*);
        void (*add)(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t);
        void (*subtract)(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t);
    };
    struct OutputImpl { void (*release)(wl_client*, wl_resource*); };
    struct SeatImpl {
        void (*get_pointer)(wl_client*, wl_resource*, std::uint32_t);
        void (*get_keyboard)(wl_client*, wl_resource*, std::uint32_t);
        void (*get_touch)(wl_client*, wl_resource*, std::uint32_t);
        void (*release)(wl_client*, wl_resource*);
    };
    struct PointerImpl {
        void (*set_cursor)(wl_client*, wl_resource*, std::uint32_t, wl_resource*, std::int32_t, std::int32_t);
        void (*release)(wl_client*, wl_resource*);
    };
    struct KeyboardImpl { void (*release)(wl_client*, wl_resource*); };
    struct XdgWmBaseImpl {
        void (*destroy)(wl_client*, wl_resource*);
        void (*create_positioner)(wl_client*, wl_resource*, std::uint32_t);
        void (*get_xdg_surface)(wl_client*, wl_resource*, std::uint32_t, wl_resource*);
        void (*pong)(wl_client*, wl_resource*, std::uint32_t);
    };
    struct XdgSurfaceImpl {
        void (*destroy)(wl_client*, wl_resource*);
        void (*get_toplevel)(wl_client*, wl_resource*, std::uint32_t);
        void (*get_popup)(wl_client*, wl_resource*, std::uint32_t, wl_resource*, wl_resource*);
        void (*set_window_geometry)(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t);
        void (*ack_configure)(wl_client*, wl_resource*, std::uint32_t);
    };
    struct XdgToplevelImpl {
        void (*destroy)(wl_client*, wl_resource*);
        void (*set_parent)(wl_client*, wl_resource*, wl_resource*);
        void (*set_title)(wl_client*, wl_resource*, const char*);
        void (*set_app_id)(wl_client*, wl_resource*, const char*);
        void (*show_window_menu)(wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::int32_t, std::int32_t);
        void (*move)(wl_client*, wl_resource*, wl_resource*, std::uint32_t);
        void (*resize)(wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::uint32_t);
        void (*set_max_size)(wl_client*, wl_resource*, std::int32_t, std::int32_t);
        void (*set_min_size)(wl_client*, wl_resource*, std::int32_t, std::int32_t);
        void (*set_maximized)(wl_client*, wl_resource*);
        void (*unset_maximized)(wl_client*, wl_resource*);
        void (*set_fullscreen)(wl_client*, wl_resource*, wl_resource*);
        void (*unset_fullscreen)(wl_client*, wl_resource*);
        void (*set_minimized)(wl_client*, wl_resource*);
    };

    static void destroy_res(wl_client*, wl_resource* res) { load_server_api()->resource_destroy(res); }

    static void bind_compositor(wl_client* client, void* data, std::uint32_t ver, std::uint32_t id) {
        auto& self = *static_cast<Compositor*>(data);
        auto* res = self.api_->resource_create(client, self.api_->wl_compositor_interface, static_cast<int>(ver), id);
        static const CompositorImpl impl = {
            [](wl_client* c, wl_resource* r, std::uint32_t sid) {
                auto& s = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(r));
                auto* surf = s.api_->resource_create(c, s.api_->wl_surface_interface, 4, sid);
                if (!s.surface_res_) s.surface_res_ = surf;
                static const SurfaceImpl simpl = {
                    [](wl_client*, wl_resource* sr) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(sr));
                        if (st.surface_res_ == sr) st.surface_res_ = nullptr;
                        st.api_->resource_destroy(sr);
                    },
                    [](wl_client*, wl_resource* sr, wl_resource* buf, std::int32_t, std::int32_t) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(sr));
                        if (sr == st.surface_res_) st.pending_buffer_ = buf;
                    },
                    [](wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
                    [](wl_client*, wl_resource*, std::uint32_t) {},
                    [](wl_client*, wl_resource*, wl_resource*) {},
                    [](wl_client*, wl_resource*, wl_resource*) {},
                    [](wl_client*, wl_resource* sr) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(sr));
                        if (sr != st.surface_res_) return;
                        if (!st.initial_configured_ && st.xdg_surface_res_ && st.toplevel_res_) {
                            st.initial_configured_ = true;
                            wl_array states{0, 0, nullptr};
                            st.api_->resource_post_event(st.toplevel_res_, 0, 0, 0, &states);
                            st.api_->resource_post_event(st.xdg_surface_res_, 0, st.api_->display_next_serial(st.display_));
                        }
                        if (st.pending_buffer_) {
                            if (auto* shm = st.api_->shm_buffer_get(st.pending_buffer_)) {
                                st.api_->shm_buffer_begin_access(shm);
                                st.committed_w_ = st.api_->shm_buffer_get_width(shm);
                                st.committed_h_ = st.api_->shm_buffer_get_height(shm);
                                const std::int32_t stride = st.api_->shm_buffer_get_stride(shm);
                                const auto* px = static_cast<const std::uint8_t*>(st.api_->shm_buffer_get_data(shm));
                                st.committed_pixels_.assign(px, px + static_cast<std::size_t>(stride) * st.committed_h_);
                                st.api_->shm_buffer_end_access(shm);
                                st.committed_scale_ = st.pending_scale_;
                                ++st.commit_count_;
                            }
                            st.api_->resource_post_event(st.pending_buffer_, 0 /* wl_buffer.release */);
                            st.pending_buffer_ = nullptr;
                        }
                    },
                    [](wl_client*, wl_resource*, std::int32_t) {},
                    [](wl_client*, wl_resource* sr, std::int32_t factor) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(sr));
                        if (sr == st.surface_res_) st.pending_scale_ = factor;
                    },
                    [](wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
                    [](wl_client*, wl_resource*, std::int32_t, std::int32_t) {},
                };
                s.api_->resource_set_implementation(surf, &simpl, &s, nullptr);
            },
            [](wl_client* c, wl_resource* r, std::uint32_t rid) {
                auto& s = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(r));
                auto* reg = s.api_->resource_create(c, s.api_->wl_region_interface, 1, rid);
                static const RegionImpl rimpl = {
                    &destroy_res,
                    [](wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
                    [](wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
                };
                s.api_->resource_set_implementation(reg, &rimpl, &s, nullptr);
            },
        };
        self.api_->resource_set_implementation(res, &impl, &self, nullptr);
    }

    static void bind_output(wl_client* client, void* data, std::uint32_t ver, std::uint32_t id) {
        auto& self = *static_cast<Compositor*>(data);
        auto* res = self.api_->resource_create(client, self.api_->wl_output_interface, static_cast<int>(ver), id);
        static const OutputImpl impl = {&destroy_res};
        self.api_->resource_set_implementation(res, &impl, &self, nullptr);
        self.api_->resource_post_event(res, 0, 0, 0, 520, 290, 0, "Alchemy", "MockHiDPI", 0);
        self.api_->resource_post_event(res, 1, 0x3u, 3840, 2160, 60000);
        if (ver >= 2) self.api_->resource_post_event(res, 3, 2);
        if (ver >= 4) self.api_->resource_post_event(res, 4, "MOCK-DP-1");
        if (ver >= 2) self.api_->resource_post_event(res, 2);
    }

    static void bind_wm_base(wl_client* client, void* data, std::uint32_t ver, std::uint32_t id) {
        auto& self = *static_cast<Compositor*>(data);
        auto* res = self.api_->resource_create(client, &self.api_->xdg_wm_base, static_cast<int>(ver), id);
        static const XdgWmBaseImpl impl = {
            &destroy_res,
            [](wl_client*, wl_resource*, std::uint32_t) {},
            [](wl_client* c, wl_resource* r, std::uint32_t xsid, wl_resource* surf) {
                auto& s = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(r));
                s.surface_res_ = surf;
                auto* xs = s.api_->resource_create(c, &s.api_->xdg_surface, 4, xsid);
                s.xdg_surface_res_ = xs;
                s.initial_configured_ = false;
                static const XdgSurfaceImpl xsimpl = {
                    [](wl_client*, wl_resource* xr) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(xr));
                        if (st.xdg_surface_res_ == xr) st.xdg_surface_res_ = nullptr;
                        st.api_->resource_destroy(xr);
                    },
                    [](wl_client* c2, wl_resource* xr, std::uint32_t tlid) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(xr));
                        auto* tl = st.api_->resource_create(c2, &st.api_->xdg_toplevel, 4, tlid);
                        st.toplevel_res_ = tl;
                        static const XdgToplevelImpl tlimpl = {
                            [](wl_client*, wl_resource* tr) {
                                auto& m = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(tr));
                                if (m.toplevel_res_ == tr) m.toplevel_res_ = nullptr;
                                m.api_->resource_destroy(tr);
                            },
                            [](wl_client*, wl_resource*, wl_resource*) {},
                            [](wl_client*, wl_resource* tr, const char* title) {
                                auto& m = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(tr));
                                m.last_title_ = title ? title : "";
                            },
                            [](wl_client*, wl_resource*, const char*) {},
                            [](wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::int32_t, std::int32_t) {},
                            [](wl_client*, wl_resource*, wl_resource*, std::uint32_t) {},
                            [](wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::uint32_t) {},
                            [](wl_client*, wl_resource*, std::int32_t, std::int32_t) {},
                            [](wl_client*, wl_resource*, std::int32_t, std::int32_t) {},
                            [](wl_client*, wl_resource*) {},
                            [](wl_client*, wl_resource*) {},
                            [](wl_client*, wl_resource*, wl_resource*) {},
                            [](wl_client*, wl_resource*) {},
                            [](wl_client*, wl_resource*) {},
                        };
                        st.api_->resource_set_implementation(tl, &tlimpl, &st, nullptr);
                    },
                    [](wl_client*, wl_resource*, std::uint32_t, wl_resource*, wl_resource*) {},
                    [](wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {},
                    [](wl_client*, wl_resource* xr, std::uint32_t) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(xr));
                        ++st.ack_count_;
                    },
                };
                s.api_->resource_set_implementation(xs, &xsimpl, &s, nullptr);
            },
            [](wl_client*, wl_resource*, std::uint32_t) {},
        };
        self.api_->resource_set_implementation(res, &impl, &self, nullptr);
    }

    static void bind_seat(wl_client* client, void* data, std::uint32_t ver, std::uint32_t id) {
        auto& self = *static_cast<Compositor*>(data);
        auto* res = self.api_->resource_create(client, self.api_->wl_seat_interface, static_cast<int>(ver), id);
        static const SeatImpl impl = {
            [](wl_client* c, wl_resource* r, std::uint32_t pid) {
                auto& s = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(r));
                auto* p = s.api_->resource_create(c, s.api_->wl_pointer_interface, 7, pid);
                s.pointer_res_ = p;
                static const PointerImpl pimpl = {
                    [](wl_client*, wl_resource*, std::uint32_t, wl_resource*, std::int32_t, std::int32_t) {},
                    [](wl_client*, wl_resource* pr) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(pr));
                        if (st.pointer_res_ == pr) st.pointer_res_ = nullptr;
                        st.api_->resource_destroy(pr);
                    },
                };
                s.api_->resource_set_implementation(p, &pimpl, &s, nullptr);
            },
            [](wl_client* c, wl_resource* r, std::uint32_t kid) {
                auto& s = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(r));
                auto* k = s.api_->resource_create(c, s.api_->wl_keyboard_interface, 7, kid);
                s.keyboard_res_ = k;
                static const KeyboardImpl kimpl = {
                    [](wl_client*, wl_resource* kr) {
                        auto& st = *static_cast<Compositor*>(load_server_api()->resource_get_user_data(kr));
                        if (st.keyboard_res_ == kr) st.keyboard_res_ = nullptr;
                        st.api_->resource_destroy(kr);
                    },
                };
                s.api_->resource_set_implementation(k, &kimpl, &s, nullptr);
                // Minimal XKB v1 keymap mapping evdev KEY_A (30 -> XKB keycode 38) to 'a'.
                static constexpr char kMinimalKeymap[] = R"XKB(
xkb_keymap {
  xkb_keycodes "(unnamed)" {
    minimum = 8;
    maximum = 255;
    <AC01> = 38;
  };
  xkb_types "(unnamed)" {
    type "ONE_LEVEL" { modifiers = none; level_name[Level1] = "Any"; };
  };
  xkb_compatibility "(unnamed)" {
    interpret.useModMapMods = AnyLevel;
    interpret.repeat = False;
  };
  xkb_symbols "(unnamed)" {
    key <AC01> { [ a ] };
  };
};
)XKB";
                const std::size_t sz = sizeof(kMinimalKeymap);
                const int fd = ::memfd_create("alchemy-mock-keymap", MFD_CLOEXEC);
                if (fd >= 0) {
                    if (::ftruncate(fd, static_cast<off_t>(sz)) == 0 &&
                        ::write(fd, kMinimalKeymap, sz) == static_cast<ssize_t>(sz)) {
                        s.api_->resource_post_event(k, 0 /* keymap */, 1u /* xkb_v1 */, fd,
                                                    static_cast<std::uint32_t>(sz));
                    }
                    ::close(fd);
                }
                s.api_->resource_post_event(k, 5 /* repeat_info */, 25, 400);
            },
            [](wl_client*, wl_resource*, std::uint32_t) {},
            &destroy_res,
        };
        self.api_->resource_set_implementation(res, &impl, &self, nullptr);
        self.api_->resource_post_event(res, 0 /* capabilities */, 3u /* pointer | keyboard */);
        if (ver >= 2) self.api_->resource_post_event(res, 1 /* name */, "mock-seat");
    }

    const ServerApi* api_{};
    wl_display* display_{};
    wl_event_loop* loop_{};
    wl_event_source* wake_source_{};
    wl_global* g_compositor_{};
    wl_global* g_output_{};
    wl_global* g_wm_base_{};
    wl_global* g_seat_{};
    wl_resource* surface_res_{};
    wl_resource* xdg_surface_res_{};
    wl_resource* toplevel_res_{};
    wl_resource* pointer_res_{};
    wl_resource* keyboard_res_{};
    wl_resource* pending_buffer_{};
    std::int32_t pending_scale_{1};
    bool initial_configured_{};
    std::string last_title_;
    std::uint32_t ack_count_{};
    std::uint32_t commit_count_{};
    std::int32_t committed_scale_{};
    std::int32_t committed_w_{};
    std::int32_t committed_h_{};
    std::vector<std::uint8_t> committed_pixels_;

    int wake_pipe_[2]{-1, -1};
    std::mutex tasks_mutex_;
    std::deque<std::function<void()>> tasks_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    std::string runtime_dir_;
    std::string socket_name_;
    bool ready_{};
};

} // namespace wayland_mock

// Isolated in-process mock Wayland compositor test (headless-safe; never touches
// any user desktop or Xvfb session; skips cleanly if libwayland isn't installed).
void linux_wayland_mock_compositor_test() {
    namespace gui = alchemy::gui;
    if (!wayland_mock::load_server_api()) {
        std::cout << "libwayland-client/server not installed: Wayland mock compositor test skipped\n";
        return;
    }

    wayland_mock::Compositor compositor;
    require(compositor.ready(), "mock Wayland compositor started");

    ScopedEnv xdg_runtime("XDG_RUNTIME_DIR");
    ScopedEnv wl_display("WAYLAND_DISPLAY");
    ScopedEnv backend("ALCHEMY_LINUX_BACKEND");
    xdg_runtime.set(compositor.runtime_dir().c_str());
    wl_display.set(compositor.socket_name().c_str());
    backend.unset();   // verify automatic Wayland backend selection

    auto server = host::ui::create_window_server();
    require(server != nullptr && server->interactive(), "Wayland WindowSystem connects to mock compositor");
    require(host::gpu::vulkan_surface_extension() == "VK_KHR_wayland_surface",
            "vulkan_surface_extension reports VK_KHR_wayland_surface while Wayland is active");

    const auto screens = server->screens();
    require(screens.size() == 1 && screens[0].backing_scale == 2.0 &&
                screens[0].pixel_width == 3840 && screens[0].pixel_height == 2160 &&
                std::abs(screens[0].frame.size.width - 1920.0) < 0.5 &&
                std::abs(screens[0].frame.size.height - 1080.0) < 0.5,
            "Wayland screens() reports 2x HiDPI wl_output");
    const auto mons = host::ui::monitors();
    require(mons && mons->size() == 1 && (*mons)[0].primary && (*mons)[0].left == 0 && (*mons)[0].top == 0 &&
                (*mons)[0].width == 3840 && (*mons)[0].height == 2160,
            "Wayland monitors() reflects wl_output");

    struct Sink final : gui::WindowEventSink {
        bool resized{};
        gui::Size resized_to{};
        bool entered{}, moved{}, clicked{}, scrolled{};
        bool became_key{}, resigned_key{}, key_a_down{};
        std::string key_a_chars;

        void handle_event(const gui::Event& e) override {
            if (e.kind == gui::EventKind::notification) {
                if (e.notification == gui::Notification::resized) { resized = true; resized_to = e.rect.size; }
                else if (e.notification == gui::Notification::became_key) became_key = true;
                else if (e.notification == gui::Notification::resigned_key) resigned_key = true;
            } else if (e.kind == gui::EventKind::input) {
                if (e.type == gui::event_type::mouse_entered) entered = true;
                else if (e.type == gui::event_type::mouse_moved) moved = true;
                else if (e.type == gui::event_type::left_mouse_down && e.click_count == 1) clicked = true;
                else if (e.type == gui::event_type::scroll_wheel && e.delta_y > 0) scrolled = true;
                else if (e.type == gui::event_type::key_down && e.key_code == 0x00) {
                    key_a_down = true;
                    key_a_chars = e.characters;
                }
            }
        }
    };

    auto sink = std::make_shared<Sink>();
    gui::WindowDesc desc;
    desc.content_rect = {{0, 0}, {100, 60}};
    desc.title = "Alchemy Wayland Mock";
    desc.visible = true;
    desc.accepts_mouse_moved = true;
    const gui::WindowId win = server->create_window(desc, sink);
    const auto native = reinterpret_cast<std::uintptr_t>(server->native_handle(win));
    require(native != 0 && server->backing_scale(win) == 2.0, "Wayland window created at 2x backing scale");

    const auto csz0 = host::ui::window_client_size(native);
    require(csz0 && csz0->width == 200 && csz0->height == 120, "Wayland window_client_size is 2x points (200x120)");

    for (int i = 0; i < 20 && compositor.snapshot().ack_count < 1; ++i) {
        server->dispatch_messages();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(compositor.snapshot().title == "Alchemy Wayland Mock" && compositor.snapshot().ack_count >= 1,
            "xdg_toplevel title and initial configure acked");

    // Compositor resize (160x90 pt -> 320x180 px) also exercises run_loop wait_for_input on Wayland fd.
    std::thread resize_trigger([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        compositor.send_resize(160, 90);
    });
    const auto woken = host::ui::wait_for_input({}, 1000, true);
    resize_trigger.join();
    require(woken && *woken == 0, "wait_for_input wakes on Wayland display fd");
    server->dispatch_messages();
    require(sink->resized && sink->resized_to.width == 160.0 && sink->resized_to.height == 90.0,
            "Wayland xdg_toplevel configure resize delivered");
    const auto csz1 = host::ui::window_client_size(native);
    require(csz1 && csz1->width == 320 && csz1->height == 180, "Wayland window_client_size updated to 320x180");

    // present_bitmap commits a valid wl_shm buffer with exact BGRA pixels at buffer_scale 2.
    std::vector<std::uint8_t> bgra(320u * 180u * 4u);
    for (std::uint32_t y = 0; y < 180; ++y)
        for (std::uint32_t x = 0; x < 320; ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * 320u + x) * 4u;
            bgra[off + 0] = static_cast<std::uint8_t>(x & 0xff);
            bgra[off + 1] = static_cast<std::uint8_t>(y & 0xff);
            bgra[off + 2] = 0x5au;
            bgra[off + 3] = 0xffu;
        }
    server->present_bitmap(win, {320, 180, 320 * 4, bgra.data()});
    for (int i = 0; i < 40 && compositor.snapshot().commit_count < 1; ++i) {
        server->dispatch_messages();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto snap = compositor.snapshot();
    require(snap.committed_width == 320 && snap.committed_height == 180 && snap.committed_scale == 2 &&
                snap.committed_pixels == bgra,
            "Wayland present_bitmap committed exact 320x180 SHM pixels at scale 2");

    // Synthetic pointer + keyboard events reach WindowEventSink.
    compositor.send_pointer_and_keyboard();
    for (int i = 0; i < 60 && !(sink->scrolled && sink->resigned_key); ++i) {
        server->dispatch_messages();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(sink->entered && sink->moved && sink->clicked && sink->scrolled,
            "Wayland pointer events reached WindowEventSink");
    require(sink->became_key && sink->key_a_down && sink->key_a_chars == "a" && sink->resigned_key,
            "Wayland keyboard events reached WindowEventSink");

    server->destroy_window(win);
    server->shutdown();
    server.reset();
    require(host::gpu::vulkan_surface_extension() == "VK_KHR_xcb_surface",
            "vulkan_surface_extension reverts to XCB after Wayland shutdown");
}
#endif

} // namespace

// ALCHEMY_HOST_TEST_FONT_REPORT=<font file>: the host's reading of a font
// file (names, metrics, glyphs, outlines, a layout), printed for comparing
// two hosts' output (the same file, for example Windows's arial.ttf, read
// on win32 and on Linux).
void font_report(const std::string& path) {
    namespace gpu = host::gpu;
    std::ifstream file(path, std::ios::binary);
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    require(!bytes.empty(), "the font file reads");
    const auto font = gpu::font_from_data(bytes);
    require(static_cast<bool>(font), "the font file loads");
    const auto info = font->info();
    require(static_cast<bool>(info), "the font's info");
    std::cout << std::fixed << std::setprecision(3);
    const auto& m = info->metrics;
    std::cout << "family=" << info->family << " style=" << info->style_name << " full=" << info->full_name << " postscript=" << info->postscript
              << "\nweight=" << info->weight << " style=" << info->style << " stretch=" << info->stretch << " monospace=" << info->monospace
              << " symbol=" << info->symbol << " color=" << info->color << "\nupem=" << m.units_per_em << " ascent=" << m.ascent
              << " descent=" << m.descent << " leading=" << m.leading << " cap=" << m.cap_height << " x=" << m.x_height
              << " underline=" << m.underline_position << "/" << m.underline_thickness << " box=" << m.box_left << "," << m.box_bottom << ","
              << m.box_width << "," << m.box_height << " slant=" << m.slant << "\nglyph_count=" << font->glyph_count() << '\n';
    const std::uint32_t text[] = {'A', 'g', 'x', ' ', 0xe9, 0x4e2d, 0x1f600};
    const auto glyphs = font->glyphs(text);
    require(static_cast<bool>(glyphs), "glyphs");
    const auto metrics = font->glyph_metrics(*glyphs);
    require(static_cast<bool>(metrics), "glyph metrics");
    for (std::size_t index = 0; index < glyphs->size(); ++index) {
        const auto& g = (*metrics)[index];
        std::cout << "U+" << std::hex << text[index] << std::dec << " glyph=" << (*glyphs)[index] << " advance=" << g.advance_width << "/"
                  << g.advance_height << " bearings=" << g.left_bearing << "," << g.right_bearing << "," << g.top_bearing << ","
                  << g.bottom_bearing << " vorigin=" << g.vertical_origin_y << '\n';
    }
    const std::uint16_t two[] = {(*glyphs)[0], (*glyphs)[1]};
    const gpu::Point places[] = {{0, 0}, {10, 2}};
    const auto outline = font->outlines(12, two, places, {1, 0, 0, 1, 5, 20});
    require(static_cast<bool>(outline), "outlines");
    std::cout << "outline elements=" << outline->size() << '\n';
    for (const auto& element : *outline) {
        std::cout << "  " << static_cast<int>(element.op);
        const int points = element.op == gpu::PathOp::close ? 0 : element.op == gpu::PathOp::cubic ? 3 : element.op == gpu::PathOp::quad ? 2 : 1;
        for (int index = 0; index < points; ++index) std::cout << " " << element.points[index].x << "," << element.points[index].y;
        std::cout << '\n';
    }
    for (const std::uint32_t tag : {0x68656164u, 0x68686561u, 0x4f532f32u, 0x706f7374u, 0x47535542u}) {
        const auto table = font->table(tag);
        std::cout << "table " << std::hex << tag << std::dec << " " << (table ? static_cast<long long>(table->size()) : -1LL) << '\n';
    }
    require(static_cast<bool>(gpu::register_font_file(bytes)), "the font file registers");
    gpu::TextLayoutRequest request;
    const std::u16string sample = u"Hello, world! Fig. AVA office\twrap me";
    request.text = sample;
    request.base.collection = gpu::registered_fonts();
    request.base.family = info->family;
    request.base.size = 12;
    request.width = 150;
    request.height = 1000;
    const auto layout = gpu::layout_text(request);
    require(static_cast<bool>(layout), "a layout in the registered font");
    for (const auto& line : layout->lines) std::cout << "line " << line.length << " newline " << line.newline_length << '\n';
    for (const auto& run : layout->runs) {
        std::cout << "run at " << run.text_position << "+" << run.text_length << " size " << run.size << " rtl " << run.rtl << " x " << run.x
                  << " y " << run.y << " same " << run.font.same_face(*font) << "\n  glyphs";
        for (const auto glyph : run.glyphs) std::cout << " " << glyph;
        std::cout << "\n  advances";
        for (const auto advance : run.advances) std::cout << " " << advance;
        std::cout << "\n  clusters";
        for (const auto cluster : run.clusters) std::cout << " " << cluster;
        std::cout << '\n';
    }
    // System text rasterizing of the family (the registered file where the host's raster fonts see it).
    for (const int quarters : {48, 64, 256}) {
        const gpu::RasterFont raster{info->family, quarters};
        const auto metrics = gpu::raster_metrics(raster);
        const auto prefix = gpu::raster_prefix_widths(raster, u"Hello, AVA!");
        const auto coverage = gpu::raster_coverage(raster, u"Hag", 120, 90, 2, 70);
        require(metrics && prefix && coverage, "raster text");
        double ink = 0;
        for (const auto value : *coverage) ink += value;
        std::cout << "raster " << quarters / 4.0 << "px ascent " << metrics->ascent << " descent " << metrics->descent << " leading " << metrics->leading
                  << " average " << metrics->average_width << " max " << metrics->max_width << " cap " << metrics->cap_height.value_or(-1) << " x "
                  << metrics->x_height.value_or(-1) << "\n  prefix";
        for (const auto width : *prefix) std::cout << " " << width;
        std::cout << "\n  ink " << ink << '\n';
    }
}

// ALCHEMY_HOST_TEST_CANVAS_REPORT=<output file>: one fixed scene drawn on a
// 256 x 256 surface, its premultiplied BGRA rows written to the file, for
// comparing two hosts' pixels. ALCHEMY_HOST_TEST_FONT_FILE=<font file> adds
// a line of glyphs from that file (the same file on both hosts).
void canvas_report(const std::string& output) {
    namespace gpu = host::gpu;
    constexpr std::uint32_t size = 256;
    auto made = gpu::Surface::create(size, size);
    require(static_cast<bool>(made), "a surface");
    auto& surface = **made;
    const auto path = [](std::initializer_list<gpu::PathElement> elements, bool even_odd = false) {
        const std::vector<gpu::PathElement> list(elements);
        auto geometry = gpu::Geometry::path(list, even_odd);
        require(static_cast<bool>(geometry), "a geometry");
        return *geometry;
    };
    const auto move = [](double x, double y) { return gpu::PathElement{gpu::PathOp::move, {gpu::Point{x, y}}}; };
    const auto line = [](double x, double y) { return gpu::PathElement{gpu::PathOp::line, {gpu::Point{x, y}}}; };
    const auto cubic = [](double x1, double y1, double x2, double y2, double x, double y) {
        return gpu::PathElement{gpu::PathOp::cubic, {gpu::Point{x1, y1}, gpu::Point{x2, y2}, gpu::Point{x, y}}};
    };
    const auto quad = [](double x1, double y1, double x, double y) { return gpu::PathElement{gpu::PathOp::quad, {gpu::Point{x1, y1}, gpu::Point{x, y}}}; };
    const gpu::PathElement close{gpu::PathOp::close, {}};
    const auto solid = [](double r, double g, double b, double a) {
        gpu::Brush brush;
        brush.color = {r, g, b, a};
        return brush;
    };
    require(static_cast<bool>(surface.begin()), "begin");
    // A translucent backdrop and an antialiased circle (cubics).
    require(static_cast<bool>(surface.fill_rect({4, 4, 252, 60}, solid(0.2, 0.4, 0.8, 0.5))), "fill_rect");
    const double k = 0.5523 * 24;
    require(static_cast<bool>(surface.fill(path({move(40, 8), cubic(40 + k, 8, 64, 32 - k, 64, 32), cubic(64, 32 + k, 40 + k, 56, 40, 56),
                                                 cubic(40 - k, 56, 16, 32 + k, 16, 32), cubic(16, 32 - k, 40 - k, 8, 40, 8), close}),
                                            solid(1, 0.5, 0, 1))),
        "fill a circle");
    // An even-odd star and a quadratic, under a rotation.
    surface.set_transform({0.866, 0.5, -0.5, 0.866, 120, -40});
    require(static_cast<bool>(surface.fill(path({move(100, 10), line(118, 60), line(72, 28), line(128, 28), line(82, 60), close}, true),
                                            solid(0, 0.6, 0.2, 0.9))),
        "fill a star");
    surface.set_transform({});
    require(static_cast<bool>(surface.fill(path({move(150, 60), quad(200, 0, 250, 60), close}), solid(0.5, 0, 0.5, 1))), "fill a quad");
    // Strokes: miter joins, round caps with dashes, a square-capped dot.
    gpu::StrokeStyle miter;
    miter.miter_limit = 10;
    require(static_cast<bool>(surface.stroke(path({move(10, 80), line(60, 70), line(20, 110)}), solid(0, 0, 0, 1), 6, miter)), "stroke miter");
    gpu::StrokeStyle dashed;
    dashed.cap = gpu::StrokeStyle::Cap::round;
    dashed.join = gpu::StrokeStyle::Join::round;
    dashed.dashes = {2, 1.5};
    dashed.dash_offset = 0.5;
    require(static_cast<bool>(surface.stroke(path({move(80, 75), cubic(120, 60, 140, 120, 180, 90)}), solid(0.8, 0, 0, 1), 4, dashed)),
        "stroke dashes");
    gpu::StrokeStyle bevel;
    bevel.join = gpu::StrokeStyle::Join::bevel;
    bevel.cap = gpu::StrokeStyle::Cap::square;
    require(static_cast<bool>(surface.stroke(path({move(200, 70), line(240, 70), line(220, 110), close}), solid(0, 0.3, 0.3, 1), 3, bevel)),
        "stroke bevel");
    // A linear gradient with opacity; tiles under a scale.
    gpu::Brush gradient;
    gradient.kind = gpu::Brush::Kind::linear_gradient;
    const gpu::GradientStop stops[] = {{0, {1, 0, 0, 1}}, {0.5, {1, 1, 0, 0.5}}, {1, {0, 0, 1, 1}}};
    gradient.stops = stops;
    gradient.start = {10, 0};
    gradient.end = {120, 0};
    gradient.opacity = 0.8;
    require(static_cast<bool>(surface.fill_rect({10, 120, 120, 150}, gradient)), "gradient");
    const std::uint8_t checker[] = {255, 255, 255, 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 255};   // 2 x 2, BGRA
    gpu::Brush tiles;
    tiles.kind = gpu::Brush::Kind::tiles;
    tiles.tiles = {2, 2, checker};
    tiles.tiles_transform = {4, 0, 0, 4, 130, 120};
    tiles.opacity = 1;
    require(static_cast<bool>(surface.fill_rect({130, 120, 250, 150}, tiles)), "tiles");
    // Bitmaps: a 4 x 4 gradient scaled up, nearest and linear.
    std::vector<std::uint8_t> bitmap;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) bitmap.insert(bitmap.end(), {static_cast<std::uint8_t>(x * 80), static_cast<std::uint8_t>(y * 80), 0, 255});
    require(static_cast<bool>(surface.draw_bitmap({4, 4, bitmap.data()}, {10, 160, 50, 200}, 1, gpu::Interpolation::nearest)), "bitmap nearest");
    require(static_cast<bool>(surface.draw_bitmap({4, 4, bitmap.data()}, {60, 160, 100, 200}, 0.7, gpu::Interpolation::linear)), "bitmap linear");
    // Clips: an aliased axis clip and an antialiased circle clip around a fill.
    surface.push_axis_clip({110, 160, 150, 200}, false);
    require(static_cast<bool>(surface.fill_rect({100, 150, 160, 210}, solid(0, 0.5, 1, 1))), "fill in an axis clip");
    surface.pop_axis_clip();
    require(static_cast<bool>(surface.push_clip(path({move(180, 160), cubic(180 + k, 160, 204, 184 - k, 204, 184), cubic(204, 184 + k, 180 + k, 208, 180, 208),
                                                      cubic(180 - k, 208, 156, 184 + k, 156, 184), cubic(156, 184 - k, 180 - k, 160, 180, 160), close}),
                                                 true)),
        "a geometry clip");
    require(static_cast<bool>(surface.fill_rect({150, 150, 210, 210}, solid(1, 0, 0.5, 1))), "fill in a geometry clip");
    surface.pop_clip();
    // Blends: copy and add.
    if (surface.blend_modes()) {
        surface.set_blend(gpu::Blend::copy);
        require(static_cast<bool>(surface.fill_rect({215, 160, 235, 200}, solid(0, 1, 0, 0.5))), "copy");
        surface.set_blend(gpu::Blend::add);
        require(static_cast<bool>(surface.fill_rect({225, 170, 250, 210}, solid(0.5, 0, 0, 0.5))), "add");
        surface.set_blend(gpu::Blend::source_over);
    }
    // A widened path, filled, and aliased drawing.
    gpu::StrokeStyle round;
    round.join = gpu::StrokeStyle::Join::round;
    round.cap = gpu::StrokeStyle::Cap::round;
    const auto outline = path({move(20, 220), line(60, 240), line(100, 215)}).widened(8, round, {});
    require(outline && !outline->empty(), "a widened path");
    require(static_cast<bool>(surface.fill(*gpu::Geometry::path(*outline, false), solid(0.3, 0.3, 0.3, 1))), "fill the widened path");
    surface.set_antialias(false);
    require(static_cast<bool>(surface.fill(path({move(110, 215), line(140, 225), line(115, 250), close}), solid(0, 0, 0, 1))), "aliased fill");
    surface.set_antialias(true);
    // Glyphs from the given font file.
    if (const auto file_name = host::process::environment("ALCHEMY_HOST_TEST_FONT_FILE")) {
        std::ifstream file(*file_name, std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const auto font = gpu::font_from_data(bytes);
        require(static_cast<bool>(font), "the font file loads");
        const std::uint32_t text[] = {'H', 'a', 'g', 'e', 'l'};
        const auto glyphs = font->glyphs(text);
        const auto metrics = font->glyph_metrics(*glyphs);
        const double em = 20, units = font->info()->metrics.units_per_em;
        std::vector<gpu::Point> offsets;
        double pen = 0;
        for (const auto& m : *metrics) {
            offsets.push_back({pen, 0});
            pen += m.advance_width * em / units;
        }
        surface.set_transform({1, 0, 0, 1, 150, 245});
        require(static_cast<bool>(surface.draw_glyphs(*font, em, *glyphs, offsets, solid(0, 0, 0, 1))), "glyphs");
        surface.set_transform({});
    }
    require(static_cast<bool>(surface.end()), "end");
    const auto locked = surface.lock({0, 0, static_cast<std::int32_t>(size), static_cast<std::int32_t>(size)}, false);
    require(static_cast<bool>(locked), "lock");
    std::ofstream out(output, std::ios::binary);
    for (std::uint32_t y = 0; y < size; ++y) out.write(reinterpret_cast<const char*>(locked->data + static_cast<std::size_t>(y) * locked->stride), size * 4);
    require(static_cast<bool>(out), "the report is written");
}

// ALCHEMY_HOST_TEST_IMAGE_REPORT=<file>;<file>...: each image file's frames
// as the host reads them (facts, pixel sums and a checksum), for comparing
// two hosts. ALCHEMY_HOST_TEST_IMAGE_OUT=<directory> also writes a fixed
// test image in every format there, for the other host to read back.
void image_report(const std::string& list) {
    namespace gpu = host::gpu;
    if (const auto directory = host::process::environment("ALCHEMY_HOST_TEST_IMAGE_OUT")) {
        gpu::Pixels pixels{37, 23, {}};
        for (std::uint32_t y = 0; y < pixels.height; ++y)
            for (std::uint32_t x = 0; x < pixels.width; ++x)
                pixels.rgba.insert(pixels.rgba.end(), {static_cast<std::uint8_t>(x * 7), static_cast<std::uint8_t>(y * 11),
                                                      static_cast<std::uint8_t>((x * y) & 0xff), static_cast<std::uint8_t>(x < 4 ? 0 : 255)});
        const std::pair<gpu::ImageFormat, const char*> formats[] = {{gpu::ImageFormat::png, "png"}, {gpu::ImageFormat::jpeg, "jpg"},
                                                                    {gpu::ImageFormat::tiff, "tif"}, {gpu::ImageFormat::bmp, "bmp"},
                                                                    {gpu::ImageFormat::gif, "gif"}};
        for (const auto& [format, extension] : formats) {
            const auto bytes = gpu::encode_image(pixels, format);
            require(static_cast<bool>(bytes), std::string("encode ") + extension);
            std::ofstream out(*directory + "/" + host::backend().data() + "." + extension, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        }
    }
    std::size_t start = 0;
    while (start < list.size()) {
        const auto end = std::min(list.find(';', start), list.size());
        const auto name = list.substr(start, end - start);
        start = end + 1;
        if (name.empty()) continue;
        std::ifstream file(name, std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const auto slash = name.find_last_of("/\\");
        std::cout << (slash == std::string::npos ? name : name.substr(slash + 1));
        const auto count = gpu::image_frame_count(bytes);
        if (!count) {
            std::cout << " error " << host::name(count.error()) << '\n';
            continue;
        }
        std::cout << " frames " << *count << '\n';
        for (std::size_t index = 0; index < *count; ++index) {
            const auto frame = gpu::image_frame(bytes, index, true);
            if (!frame) {
                std::cout << "  frame " << index << " error " << host::name(frame.error()) << '\n';
                continue;
            }
            std::uint64_t sums[4]{}, hash = 1469598103934665603ULL;
            for (std::size_t i = 0; i < frame->rgba.size(); ++i) {
                sums[i % 4] += frame->rgba[i];
                hash = (hash ^ frame->rgba[i]) * 1099511628211ULL;
            }
            const double n = std::max<double>(1, static_cast<double>(frame->width) * frame->height);
            std::cout << "  frame " << index << " " << frame->width << "x" << frame->height << " alpha " << frame->has_alpha << " dpi "
                      << frame->dpi_x << "/" << frame->dpi_y << " delay " << frame->delay << " orientation " << frame->orientation << " bits "
                      << frame->bits_per_component << " mean " << sums[0] / n << " " << sums[1] / n << " " << sums[2] / n << " " << sums[3] / n
                      << " hash " << std::hex << hash << std::dec << '\n';
        }
    }
}

void gl_direct_surface_and_cursor_area() {
    auto server = host::ui::create_window_server();
    if (!server || !server->interactive()) return;

    struct NullSink final : alchemy::gui::WindowEventSink {
        void handle_event(const alchemy::gui::Event&) override {}
    };
    auto sink = std::make_shared<NullSink>();

    alchemy::gui::WindowDesc desc;
    desc.title = "Alchemy GL Surface Test";
    desc.content_rect = {{40, 40}, {160, 120}};
    desc.style_mask = alchemy::gui::style::titled;
    desc.visible = true;

    const auto win = server->create_window(desc, sink);
    server->show(win, alchemy::gui::ShowCommand::order_front);

    // Cursor parity: nested hide/unhide reference counting, transparent cursor, and reset-to-arrow.
    alchemy::gui::Image invisible;
    invisible.width = 16;
    invisible.height = 16;
    invisible.rgba.assign(16 * 16 * 4, 0);
    const auto blank_cursor = server->create_cursor(invisible, {0, 0});
    server->set_cursor(blank_cursor);
    server->set_cursor_visible(false);
    server->set_cursor_visible(false);
    server->set_cursor_visible(true);
    server->set_cursor_visible(true);
    server->set_cursor(0);
    server->destroy_cursor(blank_cursor);

    host::gl::Format fmt;
    fmt.core = false;
    fmt.double_buffer = true;
    fmt.color_bits = 24;
    fmt.alpha_bits = 8;
    auto ctx_res = host::gl::create_context(fmt, nullptr);
    if (!ctx_res) {
        server->destroy_window(win);
        return;
    }
    host::gl::Context* ctx = *ctx_res;
    require(static_cast<bool>(host::gl::make_current(ctx)), "gl make_current succeeds");

    using GlGen = void (*)(std::int32_t, std::uint32_t*);
    using GlDel = void (*)(std::int32_t, const std::uint32_t*);
    using GlBindFb = void (*)(std::uint32_t, std::uint32_t);
    using GlBindRb = void (*)(std::uint32_t, std::uint32_t);
    using GlRbStorage = void (*)(std::uint32_t, std::uint32_t, std::int32_t, std::int32_t);
    using GlFbRb = void (*)(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
    auto* gen_fb = reinterpret_cast<GlGen>(host::gl::proc("glGenFramebuffers"));
    auto* del_fb = reinterpret_cast<GlDel>(host::gl::proc("glDeleteFramebuffers"));
    auto* bind_fb = reinterpret_cast<GlBindFb>(host::gl::proc("glBindFramebuffer"));
    auto* gen_rb = reinterpret_cast<GlGen>(host::gl::proc("glGenRenderbuffers"));
    auto* del_rb = reinterpret_cast<GlDel>(host::gl::proc("glDeleteRenderbuffers"));
    auto* bind_rb = reinterpret_cast<GlBindRb>(host::gl::proc("glBindRenderbuffer"));
    auto* rb_storage = reinterpret_cast<GlRbStorage>(host::gl::proc("glRenderbufferStorage"));
    auto* fb_rb = reinterpret_cast<GlFbRb>(host::gl::proc("glFramebufferRenderbuffer"));

    std::uint32_t fbo = 0, rbo = 0;
    if (gen_fb && bind_fb && gen_rb && bind_rb && rb_storage && fb_rb) {
        gen_fb(1, &fbo);
        gen_rb(1, &rbo);
        bind_fb(0x8D40 /* GL_FRAMEBUFFER */, fbo);
        bind_rb(0x8D41 /* GL_RENDERBUFFER */, rbo);
        rb_storage(0x8D41, 0x8058 /* GL_RGBA8 */, 160, 120);
        fb_rb(0x8D40, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, 0x8D41, rbo);
    }

    auto surf1 = host::gl::create_surface(ctx, server->native_handle(win), 0, 0, 160, 120);
    if (host::backend() == "win32" && host::gl::format(ctx).double_buffer) {
        const bool can_blit = (bind_fb || host::gl::proc("glBindFramebufferEXT")) &&
                              (host::gl::proc("glBlitFramebuffer") || host::gl::proc("glBlitFramebufferEXT"));
        require(static_cast<bool>(surf1) == can_blit, "direct surface availability matches framebuffer blit support");
    }
    if (surf1) {
        host::gl::resize_surface(*surf1, 4, 6, 140, 100);
        require(static_cast<bool>(host::gl::present_surface(ctx, *surf1, fbo, 160, 120, 0)),
                "host::gl::present_surface blits cleanly");
        host::gl::destroy_surface(*surf1);
        server->destroy_window(win);

        // Order 2: parent window destroyed while child surface is still attached.
        const auto win2 = server->create_window(desc, sink);
        server->show(win2, alchemy::gui::ShowCommand::order_front);
        auto surf2 = host::gl::create_surface(ctx, server->native_handle(win2), 0, 0, 160, 120);
        require(static_cast<bool>(surf2), "host::gl::create_surface #2 succeeds");
        require(static_cast<bool>(host::gl::present_surface(ctx, *surf2, fbo, 160, 120, 0)),
                "host::gl::present_surface #2 succeeds");
        server->destroy_window(win2);
        require(!host::gl::present_surface(ctx, *surf2, fbo, 160, 120, 0),
                "present_surface after parent destroy returns error cleanly");
        host::gl::destroy_surface(*surf2);
        std::cout << "direct OpenGL surface test passed (" << host::backend() << ")\n";
    } else {
        require(surf1.error() == host::Error::unsupported, "unexpected create_surface error");
        server->destroy_window(win);
    }

    require(static_cast<bool>(host::gl::make_current(ctx)), "gl context remains usable after surface teardown");
    if (del_fb && fbo) del_fb(1, &fbo);
    if (del_rb && rbo) del_rb(1, &rbo);
    host::gl::destroy_context(ctx);
}

int main() {
    try {
        if (const auto report = host::process::environment("ALCHEMY_HOST_TEST_IMAGE_REPORT")) {
            std::cout << std::fixed << std::setprecision(3);
            image_report(*report);
            return 0;
        }
        if (const auto report = host::process::environment("ALCHEMY_HOST_TEST_FONT_REPORT")) {
            font_report(*report);
            return 0;
        }
        if (const auto report = host::process::environment("ALCHEMY_HOST_TEST_CANVAS_REPORT")) {
            canvas_report(*report);
            return 0;
        }
        // ALCHEMY_HOST_TEST_SKIP_AREAS=fonts,canvas,... leaves those areas out,
        // so a backend in progress can test the areas it has written. "platform"
        // is the rest of the real backend (ui, Vulkan, the run loop, spelling,
        // the window server, thread samples).
        const auto skipped = host::process::environment("ALCHEMY_HOST_TEST_SKIP_AREAS").value_or(std::string());
        const auto run_area = [&](std::string_view name, void (*area)()) {
            std::size_t start = 0;
            while (start <= skipped.size()) {
                const auto end = std::min(skipped.find(',', start), skipped.size());
                if (std::string_view(skipped).substr(start, end - start) == name) {
                    std::cout << "skipped area " << name << '\n';
                    return;
                }
                start = end + 1;
            }
            area();
        };
        if (host::backend() == "null") null_backend();
        else {
            run_area("images", images_area);
            run_area("fonts", fonts_area);
            run_area("canvas", canvas_area);
            run_area("raster_text", raster_text_area);
            run_area("midi", midi_area);
            run_area("audio", audio_area);
            run_area("camera", camera_area);
            run_area("speech", speech_area);
            run_area("platform", real_backend);
            run_area("gl_surface", gl_direct_surface_and_cursor_area);
            run_area("media_codecs", media_codecs);
        }
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "host GUI tests passed (" << host::backend() << ")\n";
    return 0;
}
