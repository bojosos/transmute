#include "alchemy/darwin/corehaptics/install.hpp"

#include "alchemy/darwin/security/bridge.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/host/input.hpp"
#include "alchemy/host/time.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// CoreHaptics: AHAP key constants, pattern/event value classes, and real
// controller-backed CHHapticEngine + CHHapticPatternPlayer wired through a
// per-gamepad dual-locality rumble mixer into host::input::set_rumble.
// Standalone Mac hardware reports supportsHaptics = NO (no built-in actuator).
namespace alchemy::corehaptics {
namespace {

namespace fill = gui::fill;
using fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;

constexpr std::string_view core_haptics = "/System/Library/Frameworks/CoreHaptics.framework/Versions/A/CoreHaptics";
constexpr std::int64_t kChHapticErrorNotSupported = -4809;
constexpr std::int64_t kChHapticErrorEngineNotRunning = -4805;

struct ActivePlayer {
    std::uint64_t token{};
    std::uint32_t gamepad_id{};
    Locality locality{Locality::default_all};
    float base_intensity{1.0f};
    float base_sharpness{0.5f};
    float intensity_scale{1.0f};
    float sharpness_offset{0.0f};
    bool muted{};
    bool playing{};
    std::uint64_t expires_ns{}; // 0 = infinite
};

class RumbleMixer {
public:
    std::uint64_t allocate_token() { return next_token_.fetch_add(1, std::memory_order_relaxed); }

    void set_player(const ActivePlayer& entry) {
        std::lock_guard lock(mutex_);
        if (entry.playing) players_[entry.token] = entry;
        else players_.erase(entry.token);
        apply_locked(entry.gamepad_id);
    }

    void remove_player(std::uint64_t token, std::uint32_t gamepad_id) {
        std::lock_guard lock(mutex_);
        if (players_.erase(token) > 0) apply_locked(gamepad_id);
    }

    void stop_gamepad(std::uint32_t gamepad_id, bool send_zero) {
        std::lock_guard lock(mutex_);
        for (auto it = players_.begin(); it != players_.end(); ) {
            if (it->second.gamepad_id == gamepad_id) it = players_.erase(it);
            else ++it;
        }
        if (send_zero) static_cast<void>(host::input::set_rumble(gamepad_id, 0.0f, 0.0f, 0));
    }

private:
    void apply_locked(std::uint32_t gamepad_id) {
        const std::uint64_t now = host::time::monotonic_ns();
        float low = 0.0f;
        float high = 0.0f;
        std::uint32_t duration_ms = 0;
        bool has_infinite = false;

        for (auto it = players_.begin(); it != players_.end(); ) {
            auto& p = it->second;
            if (p.expires_ns != 0 && now >= p.expires_ns) {
                it = players_.erase(it);
                continue;
            }
            if (p.gamepad_id == gamepad_id && p.playing && !p.muted) {
                const float eff_intensity = std::clamp(p.base_intensity * p.intensity_scale, 0.0f, 1.0f);
                const float eff_sharpness = std::clamp(p.base_sharpness + p.sharpness_offset, 0.0f, 1.0f);
                switch (p.locality) {
                case Locality::left_handle:
                    low = std::max(low, eff_intensity);
                    break;
                case Locality::right_handle:
                    high = std::max(high, eff_intensity);
                    break;
                case Locality::default_all:
                case Locality::handles: {
                    const float low_weight = std::clamp(1.0f - 0.5f * eff_sharpness, 0.25f, 1.0f);
                    const float high_weight = std::clamp(0.5f + 0.5f * eff_sharpness, 0.25f, 1.0f);
                    low = std::max(low, eff_intensity * low_weight);
                    high = std::max(high, eff_intensity * high_weight);
                    break;
                }
                }
                if (p.expires_ns == 0) {
                    has_infinite = true;
                } else {
                    const std::uint64_t rem_ms = (p.expires_ns - now + 999'999ULL) / 1'000'000ULL;
                    duration_ms = std::max<std::uint32_t>(duration_ms, static_cast<std::uint32_t>(std::min<std::uint64_t>(rem_ms, 60'000ULL)));
                }
            }
            ++it;
        }
        static_cast<void>(host::input::set_rumble(gamepad_id, low, high, has_infinite ? 0U : duration_ms));
    }

    std::mutex mutex_;
    std::atomic<std::uint64_t> next_token_{1};
    std::map<std::uint64_t, ActivePlayer> players_;
};

RumbleMixer& rumble_mixer() {
    static RumbleMixer instance;
    return instance;
}

struct PatternState final : ObjectPayload {
    std::mutex mutex;
    double duration{};
    float intensity{1.0f};
    float sharpness{0.5f};
    bool infinite{};
};

struct EngineState final : ObjectPayload {
    std::mutex mutex;
    std::uint32_t gamepad_id{};
    Locality locality{Locality::default_all};
    bool running{};
    bool auto_shutdown{};
    bool plays_haptics_only{true};
    bool plays_audio_only{};
    bool muted_audio{};
    bool muted_haptics{};
    Address reset_handler{};
    Address stopped_handler{};
    std::vector<std::uint64_t> active_tokens;
};

struct PlayerState final : ObjectPayload {
    std::mutex mutex;
    std::uint64_t token{};
    std::uint32_t gamepad_id{};
    Locality locality{Locality::default_all};
    std::weak_ptr<EngineState> engine;
    float base_intensity{1.0f};
    float base_sharpness{0.5f};
    float intensity_scale{1.0f};
    float sharpness_offset{0.0f};
    double duration{};
    bool infinite{};
    bool playing{};
    bool loop_enabled{};
    double loop_end{};
    float playback_rate{1.0f};
    bool muted{};
    Address completion_handler{};
};

Address make_ns_error(ObjcRuntime& objc, CoreFoundation& cf, std::int64_t code) {
    const auto cls = objc.find_class("NSError");
    if (!cls) return 0;
    const auto domain = cf.string("com.apple.CoreHaptics");
    CallRegs regs{};
    regs.x[2] = domain;
    regs.x[3] = static_cast<Address>(code);
    regs.x[4] = 0;
    const auto err = objc.send(cls, "errorWithDomain:code:userInfo:", regs).x0;
    gui::security::bridge()->release(domain);
    return err;
}

class Provider final : public gui::values::Provider {
public:
    using gui::values::Provider::Provider;
    Address engine_class{};
    Address player_class{};
    Address caps_class{};
    void install();
};

void Provider::install() {
    ProcessContext::add_provider_library(std::string(core_haptics));
    string(core_haptics, "_CHHapticEventTypeHapticTransient", "HapticTransient");
    string(core_haptics, "_CHHapticEventTypeHapticContinuous", "HapticContinuous");
    string(core_haptics, "_CHHapticEventParameterIDHapticIntensity", "HapticIntensity");
    string(core_haptics, "_CHHapticEventParameterIDHapticSharpness", "HapticSharpness");
    string(core_haptics, "_CHHapticDynamicParameterIDHapticIntensityControl", "HapticIntensityControl");
    string(core_haptics, "_CHHapticDynamicParameterIDHapticSharpnessControl", "HapticSharpnessControl");
    string(core_haptics, "_CHHapticErrorDomain", "com.apple.CoreHaptics");
    {
        const double immediate = 0.0;
        const auto bits = std::bit_cast<std::uint64_t>(immediate);
        std::array<std::uint8_t, 8> bytes{};
        for (std::size_t i = 0; i < 8; ++i) bytes[i] = static_cast<std::uint8_t>((bits >> (i * 8)) & 0xFFU);
        data(core_haptics, "_CHHapticTimeImmediate", bytes);
    }

    const auto event_parameter = cls(core_haptics, "CHHapticEventParameter", "NSObject");
    object_properties(event_parameter, {"parameterID"});
    real_properties(event_parameter, {"value"}, true);
    method(event_parameter, "initWithParameterID:value:", [this](CpuState& s, GuestMemory&) {
        store(s.x[0], "parameterID", s.x[2]);
        const auto state = properties(s.x[0]);
        std::lock_guard lock(state->mutex);
        state->reals["value"] = fill::real32(s, 0);
    }, false, "@@:@f");

    const auto dynamic_parameter = cls(core_haptics, "CHHapticDynamicParameter", "NSObject");
    object_properties(dynamic_parameter, {"parameterID"});
    real_properties(dynamic_parameter, {"value"}, true);
    real_properties(dynamic_parameter, {"relativeTime"});
    method(dynamic_parameter, "initWithParameterID:value:relativeTime:", [this](CpuState& s, GuestMemory&) {
        store(s.x[0], "parameterID", s.x[2]);
        const auto state = properties(s.x[0]);
        std::lock_guard lock(state->mutex);
        state->reals["value"] = fill::real32(s, 0);
        state->reals["relativeTime"] = fill::real(s, 1);
    }, false, "@@:@fd");

    const auto haptic_event = cls(core_haptics, "CHHapticEvent", "NSObject");
    object_properties(haptic_event, {"type", "eventParameters"});
    real_properties(haptic_event, {"relativeTime", "duration"});
    method(haptic_event, "initWithEventType:parameters:relativeTime:", [this](CpuState& s, GuestMemory&) {
        store(s.x[0], "type", s.x[2]);
        store(s.x[0], "eventParameters", s.x[3]);
        const auto state = properties(s.x[0]);
        std::lock_guard lock(state->mutex);
        state->reals["relativeTime"] = fill::real(s, 0);
        state->reals["duration"] = 0.06; // standard transient pulse ~60 ms
    }, false, "@@:@@d");
    method(haptic_event, "initWithEventType:parameters:relativeTime:duration:", [this](CpuState& s, GuestMemory&) {
        store(s.x[0], "type", s.x[2]);
        store(s.x[0], "eventParameters", s.x[3]);
        const auto state = properties(s.x[0]);
        std::lock_guard lock(state->mutex);
        state->reals["relativeTime"] = fill::real(s, 0);
        state->reals["duration"] = fill::real(s, 1);
    }, false, "@@:@@dd");

    const auto pattern = cls(core_haptics, "CHHapticPattern", "NSObject");
    auto parse_events = [this](Address self, Address events_array) {
        const auto ps = objc.host_state<PatternState>(self);
        double max_end = 0.0;
        float intensity = 1.0f;
        float sharpness = 0.5f;
        bool saw_intensity = false;
        bool saw_sharpness = false;
        bool infinite = false;

        if (events_array) {
            const std::size_t count = cf.length(events_array);
            for (std::size_t i = 0; i < count; ++i) {
                const auto ev = cf.element(events_array, i);
                if (!ev) continue;
                const auto ev_props = properties(ev);
                double rel = 0.0;
                double dur = 0.06;
                Address params = 0;
                {
                    std::lock_guard lock(ev_props->mutex);
                    if (auto it = ev_props->reals.find("relativeTime"); it != ev_props->reals.end()) rel = it->second;
                    if (auto it = ev_props->reals.find("duration"); it != ev_props->reals.end()) dur = it->second;
                    if (auto it = ev_props->objects.find("eventParameters"); it != ev_props->objects.end()) params = it->second;
                }
                if (std::isinf(dur) || dur > 3600.0) {
                    infinite = true;
                } else {
                    max_end = std::max(max_end, std::max(0.0, rel) + std::max(0.0, dur));
                }
                if (params) {
                    const std::size_t pcount = cf.length(params);
                    for (std::size_t j = 0; j < pcount; ++j) {
                        const auto p = cf.element(params, j);
                        if (!p) continue;
                        const auto pp = properties(p);
                        Address pid = 0;
                        double pval = 0.0;
                        {
                            std::lock_guard lock(pp->mutex);
                            if (auto it = pp->objects.find("parameterID"); it != pp->objects.end()) pid = it->second;
                            if (auto it = pp->reals.find("value"); it != pp->reals.end()) pval = it->second;
                        }
                        const auto name = pid ? cf.utf8(pid) : std::string{};
                        if (name == "HapticIntensity") {
                            intensity = std::clamp(static_cast<float>(pval), 0.0f, 1.0f);
                            saw_intensity = true;
                        } else if (name == "HapticSharpness") {
                            sharpness = std::clamp(static_cast<float>(pval), 0.0f, 1.0f);
                            saw_sharpness = true;
                        }
                    }
                }
            }
        }
        std::lock_guard lock(ps->mutex);
        ps->duration = infinite ? std::numeric_limits<double>::infinity() : max_end;
        ps->infinite = infinite;
        if (saw_intensity) ps->intensity = intensity;
        if (saw_sharpness) ps->sharpness = sharpness;
    };
    method(pattern, "initWithEvents:parameters:error:", [parse_events](CpuState& s, GuestMemory& m) {
        if (s.x[4]) m.write64(s.x[4], 0);
        parse_events(s.x[0], s.x[2]);
    }, false, "@@:@@^@");
    method(pattern, "initWithEvents:parameterCurves:error:", [parse_events](CpuState& s, GuestMemory& m) {
        if (s.x[4]) m.write64(s.x[4], 0);
        parse_events(s.x[0], s.x[2]);
    }, false, "@@:@@^@");
    method(pattern, "initWithDictionary:error:", [this](CpuState& s, GuestMemory& m) {
        if (s.x[3]) m.write64(s.x[3], 0);
        const auto ps = objc.host_state<PatternState>(s.x[0]);
        std::lock_guard lock(ps->mutex);
        ps->duration = 0.1;
    }, false, "@@:@^@");
    method(pattern, "duration", [this](CpuState& s, GuestMemory&) {
        double dur = 0.0;
        if (const auto ps = objc.find_host_state<PatternState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            dur = ps->duration;
        }
        fill::return_real(s, dur);
    }, false, "d@:");

    // Hardware capabilities helper returned by +[CHHapticEngine capabilitiesForHardware].
    caps_class = cls(core_haptics, "__AlchemyCHHapticHardwareCapabilities", "NSObject");
    method(caps_class, "supportsHaptics", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "B@:");
    method(caps_class, "supportsAudio", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "B@:");

    // Pattern player (implements both CHHapticPatternPlayer and CHHapticAdvancedPatternPlayer).
    player_class = cls(core_haptics, "__AlchemyCHHapticPatternPlayer", "NSObject");
    auto sync_player = [](const std::shared_ptr<PlayerState>& ps) {
        ActivePlayer entry{};
        {
            std::lock_guard lock(ps->mutex);
            entry.token = ps->token;
            entry.gamepad_id = ps->gamepad_id;
            entry.locality = ps->locality;
            entry.base_intensity = ps->base_intensity;
            entry.base_sharpness = ps->base_sharpness;
            entry.intensity_scale = ps->intensity_scale;
            entry.sharpness_offset = ps->sharpness_offset;
            entry.muted = ps->muted;
            entry.playing = ps->playing;
            if (ps->playing && !ps->infinite && !ps->loop_enabled && ps->duration > 0.0) {
                const double dur_s = ps->duration / std::max(0.01f, ps->playback_rate);
                entry.expires_ns = host::time::monotonic_ns() + static_cast<std::uint64_t>(dur_s * 1e9);
            }
        }
        if (auto eng = ps->engine.lock()) {
            std::lock_guard elock(eng->mutex);
            if (!eng->running || eng->muted_haptics) entry.playing = false;
        } else {
            entry.playing = false;
        }
        rumble_mixer().set_player(entry);
    };
    method(player_class, "startAtTime:error:", [this, sync_player](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        const auto ps = objc.find_host_state<PlayerState>(s.x[0]);
        if (!ps) { s.x[0] = 0; return; }
        if (auto eng = ps->engine.lock()) {
            std::lock_guard elock(eng->mutex);
            if (!eng->running) {
                if (s.x[2]) m.write64(s.x[2], make_ns_error(objc, cf, kChHapticErrorEngineNotRunning));
                s.x[0] = 0;
                return;
            }
        }
        {
            std::lock_guard lock(ps->mutex);
            ps->playing = true;
        }
        sync_player(ps);
        s.x[0] = 1;
    }, false, "B@:d^@");
    method(player_class, "stopAtTime:error:", [this, sync_player](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            {
                std::lock_guard lock(ps->mutex);
                ps->playing = false;
            }
            sync_player(ps);
        }
        s.x[0] = 1;
    }, false, "B@:d^@");
    method(player_class, "cancelAndReturnError:", [this, sync_player](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            {
                std::lock_guard lock(ps->mutex);
                ps->playing = false;
            }
            sync_player(ps);
        }
        s.x[0] = 1;
    }, false, "B@:^@");
    method(player_class, "pauseAtTime:error:", [this, sync_player](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            { std::lock_guard lock(ps->mutex); ps->playing = false; }
            sync_player(ps);
        }
        s.x[0] = 1;
    }, false, "B@:d^@");
    method(player_class, "resumeAtTime:error:", [this, sync_player](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            { std::lock_guard lock(ps->mutex); ps->playing = true; }
            sync_player(ps);
        }
        s.x[0] = 1;
    }, false, "B@:d^@");
    method(player_class, "seekToOffset:error:", [](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        s.x[0] = 1;
    }, false, "B@:d^@");
    method(player_class, "sendParameters:atTime:error:", [this, sync_player](CpuState& s, GuestMemory& m) {
        if (s.x[3]) m.write64(s.x[3], 0);
        const auto ps = objc.find_host_state<PlayerState>(s.x[0]);
        if (!ps) { s.x[0] = 0; return; }
        if (s.x[2]) {
            const std::size_t count = cf.length(s.x[2]);
            std::lock_guard lock(ps->mutex);
            for (std::size_t i = 0; i < count; ++i) {
                const auto param = cf.element(s.x[2], i);
                if (!param) continue;
                const auto pp = properties(param);
                Address pid = 0;
                double val = 0.0;
                {
                    std::lock_guard plock(pp->mutex);
                    if (auto it = pp->objects.find("parameterID"); it != pp->objects.end()) pid = it->second;
                    if (auto it = pp->reals.find("value"); it != pp->reals.end()) val = it->second;
                }
                const auto name = pid ? cf.utf8(pid) : std::string{};
                if (name == "HapticIntensityControl") {
                    ps->intensity_scale = std::clamp(static_cast<float>(val), 0.0f, 1.0f);
                } else if (name == "HapticSharpnessControl") {
                    ps->sharpness_offset = std::clamp(static_cast<float>(val), -1.0f, 1.0f);
                }
            }
        }
        sync_player(ps);
        s.x[0] = 1;
    }, false, "B@:@d^@");
    method(player_class, "scheduleParameterCurve:atTime:error:", [](CpuState& s, GuestMemory& m) {
        if (s.x[3]) m.write64(s.x[3], 0);
        s.x[0] = 1;
    }, false, "B@:@d^@");
    method(player_class, "isMuted", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<PlayerState>(s.x[0]);
        std::lock_guard lock(ps->mutex);
        s.x[0] = ps->muted ? 1 : 0;
    }, false, "B@:");
    method(player_class, "setIsMuted:", [this, sync_player](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            { std::lock_guard lock(ps->mutex); ps->muted = s.x[2] != 0; }
            sync_player(ps);
        }
    }, false, "v@:B");
    method(player_class, "loopEnabled", [this](CpuState& s, GuestMemory&) {
        const auto ps = objc.find_host_state<PlayerState>(s.x[0]);
        std::lock_guard lock(ps->mutex);
        s.x[0] = ps->loop_enabled ? 1 : 0;
    }, false, "B@:");
    method(player_class, "setLoopEnabled:", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            ps->loop_enabled = s.x[2] != 0;
        }
    }, false, "v@:B");
    method(player_class, "loopEnd", [this](CpuState& s, GuestMemory&) {
        double v = 0.0;
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            v = ps->loop_end;
        }
        fill::return_real(s, v);
    }, false, "d@:");
    method(player_class, "setLoopEnd:", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            ps->loop_end = fill::real(s, 0);
        }
    }, false, "v@:d");
    method(player_class, "playbackRate", [this](CpuState& s, GuestMemory&) {
        float v = 1.0f;
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            v = ps->playback_rate;
        }
        fill::return_real32(s, v);
    }, false, "f@:");
    method(player_class, "setPlaybackRate:", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            ps->playback_rate = fill::real32(s, 0);
        }
    }, false, "v@:f");
    method(player_class, "completionHandler", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            std::lock_guard lock(ps->mutex);
            s.x[0] = ps->completion_handler;
        } else {
            s.x[0] = 0;
        }
    }, false, "@?@:");
    method(player_class, "setCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            const auto copied = s.x[2] ? bridge->block_copy(s.x[2]) : 0;
            Address prev{};
            { std::lock_guard lock(ps->mutex); prev = std::exchange(ps->completion_handler, copied); }
            if (prev) bridge->block_release(prev);
        }
    }, false, "v@:@?");
    method(player_class, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto ps = objc.find_host_state<PlayerState>(s.x[0])) {
            Address prev{};
            std::uint64_t tok{};
            std::uint32_t gid{};
            {
                std::lock_guard lock(ps->mutex);
                tok = ps->token;
                gid = ps->gamepad_id;
                ps->playing = false;
                prev = std::exchange(ps->completion_handler, 0);
            }
            if (tok && gid) rumble_mixer().remove_player(tok, gid);
            if (prev) bridge->block_release(prev);
        }
        static_cast<void>(objc.send_super(s.x[0], player_class, objc.selector("dealloc")));
    }, false, "v@:");

    // CHHapticEngine
    engine_class = cls(core_haptics, "CHHapticEngine", "NSObject");
    method(engine_class, "capabilitiesForHardware", [this](CpuState& s, GuestMemory&) {
        s.x[0] = bridge->autorelease(objc.allocate(caps_class));
    }, true, "@@:");
    method(engine_class, "initAndReturnError:", [this](CpuState& s, GuestMemory& m) {
        // Standalone Mac has no built-in haptic hardware; controller engines are created by GCDeviceHaptics.
        if (s.x[2]) m.write64(s.x[2], make_ns_error(objc, cf, kChHapticErrorNotSupported));
        release(s.x[0]);
        s.x[0] = 0;
    }, false, "@@:^@");
    method(engine_class, "startAndReturnError:", [this](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        if (!es || es->gamepad_id == 0) {
            if (s.x[2]) m.write64(s.x[2], make_ns_error(objc, cf, kChHapticErrorNotSupported));
            s.x[0] = 0;
            return;
        }
        std::lock_guard lock(es->mutex);
        es->running = true;
        s.x[0] = 1;
    }, false, "B@:^@");
    method(engine_class, "startWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        Address err = 0;
        if (!es || es->gamepad_id == 0) {
            err = make_ns_error(objc, cf, kChHapticErrorNotSupported);
        } else {
            std::lock_guard lock(es->mutex);
            es->running = true;
        }
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {err}));
    }, false, "v@:@?");
    method(engine_class, "stopWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            std::vector<std::uint64_t> tokens;
            std::uint32_t gid{};
            {
                std::lock_guard lock(es->mutex);
                es->running = false;
                gid = es->gamepad_id;
                tokens = es->active_tokens;
            }
            for (const auto tok : tokens) rumble_mixer().remove_player(tok, gid);
        }
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {0}));
    }, false, "v@:@?");
    method(engine_class, "prewarmWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {0}));
    }, false, "v@:@?");
    method(engine_class, "stopPrewarm", [](CpuState&, GuestMemory&) {}, false, "v@:");
    method(engine_class, "notifyWhenPlayersFinished:", [this](CpuState& s, GuestMemory&) {
        if (s.x[2]) static_cast<void>(bridge->invoke_block(s.x[2], {0}));
    }, false, "v@:@?");
    auto create_player = [this](CpuState& s, GuestMemory& m) {
        if (s.x[3]) m.write64(s.x[3], 0);
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        if (!es || es->gamepad_id == 0) {
            if (s.x[3]) m.write64(s.x[3], make_ns_error(objc, cf, kChHapticErrorNotSupported));
            s.x[0] = 0;
            return;
        }
        const auto player = objc.allocate(player_class);
        const auto ps = objc.host_state<PlayerState>(player);
        ps->token = rumble_mixer().allocate_token();
        ps->gamepad_id = es->gamepad_id;
        ps->locality = es->locality;
        ps->engine = es;
        if (s.x[2]) {
            if (const auto pat = objc.find_host_state<PatternState>(s.x[2])) {
                std::lock_guard lock(pat->mutex);
                ps->base_intensity = pat->intensity;
                ps->base_sharpness = pat->sharpness;
                ps->duration = pat->duration;
                ps->infinite = pat->infinite;
            }
        }
        {
            std::lock_guard lock(es->mutex);
            es->active_tokens.push_back(ps->token);
        }
        s.x[0] = bridge->autorelease(player);
    };
    method(engine_class, "createPlayerWithPattern:error:", create_player, false, "@@:@^@");
    method(engine_class, "createAdvancedPlayerWithPattern:error:", create_player, false, "@@:@^@");
    method(engine_class, "currentTime", [](CpuState& s, GuestMemory&) {
        fill::return_real(s, static_cast<double>(host::time::monotonic_ns()) * 1e-9);
    }, false, "d@:");
    method(engine_class, "isAutoShutdownEnabled", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = (es && es->auto_shutdown) ? 1 : 0;
    }, false, "B@:");
    method(engine_class, "setAutoShutdownEnabled:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            std::lock_guard lock(es->mutex);
            es->auto_shutdown = s.x[2] != 0;
        }
    }, false, "v@:B");
    method(engine_class, "playsHapticsOnly", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = (!es || es->plays_haptics_only) ? 1 : 0;
    }, false, "B@:");
    method(engine_class, "setPlaysHapticsOnly:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            std::lock_guard lock(es->mutex);
            es->plays_haptics_only = s.x[2] != 0;
        }
    }, false, "v@:B");
    method(engine_class, "playsAudioOnly", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = (es && es->plays_audio_only) ? 1 : 0;
    }, false, "B@:");
    method(engine_class, "setPlaysAudioOnly:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            std::lock_guard lock(es->mutex);
            es->plays_audio_only = s.x[2] != 0;
        }
    }, false, "v@:B");
    method(engine_class, "isMutedForAudio", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = (es && es->muted_audio) ? 1 : 0;
    }, false, "B@:");
    method(engine_class, "setIsMutedForAudio:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            std::lock_guard lock(es->mutex);
            es->muted_audio = s.x[2] != 0;
        }
    }, false, "v@:B");
    method(engine_class, "isMutedForHaptics", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = (es && es->muted_haptics) ? 1 : 0;
    }, false, "B@:");
    method(engine_class, "setIsMutedForHaptics:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            std::lock_guard lock(es->mutex);
            es->muted_haptics = s.x[2] != 0;
        }
    }, false, "v@:B");
    method(engine_class, "resetHandler", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = es ? es->reset_handler : 0;
    }, false, "@?@:");
    method(engine_class, "setResetHandler:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            const auto copied = s.x[2] ? bridge->block_copy(s.x[2]) : 0;
            Address prev{};
            { std::lock_guard lock(es->mutex); prev = std::exchange(es->reset_handler, copied); }
            if (prev) bridge->block_release(prev);
        }
    }, false, "v@:@?");
    method(engine_class, "stoppedHandler", [this](CpuState& s, GuestMemory&) {
        const auto es = objc.find_host_state<EngineState>(s.x[0]);
        s.x[0] = es ? es->stopped_handler : 0;
    }, false, "@?@:");
    method(engine_class, "setStoppedHandler:", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            const auto copied = s.x[2] ? bridge->block_copy(s.x[2]) : 0;
            Address prev{};
            { std::lock_guard lock(es->mutex); prev = std::exchange(es->stopped_handler, copied); }
            if (prev) bridge->block_release(prev);
        }
    }, false, "v@:@?");
    method(engine_class, "dealloc", [this](CpuState& s, GuestMemory&) {
        if (const auto es = objc.find_host_state<EngineState>(s.x[0])) {
            Address prev_reset{}, prev_stop{};
            std::vector<std::uint64_t> tokens;
            std::uint32_t gid{};
            {
                std::lock_guard lock(es->mutex);
                es->running = false;
                gid = es->gamepad_id;
                tokens = std::move(es->active_tokens);
                prev_reset = std::exchange(es->reset_handler, 0);
                prev_stop = std::exchange(es->stopped_handler, 0);
            }
            for (const auto tok : tokens) rumble_mixer().remove_player(tok, gid);
            if (prev_reset) bridge->block_release(prev_reset);
            if (prev_stop) bridge->block_release(prev_stop);
        }
        static_cast<void>(objc.send_super(s.x[0], engine_class, objc.selector("dealloc")));
    }, false, "v@:");
}

} // namespace

void install_corehaptics(gui::InstallContext& context) { std::make_shared<Provider>(context)->install(); }

std::uint64_t create_controller_haptic_engine(ProcessContext&, ObjcRuntime& objc, CoreFoundation&,
                                              std::uint32_t gamepad_id, Locality locality) {
    const auto engine_cls = objc.find_class("CHHapticEngine");
    if (!engine_cls || gamepad_id == 0) return 0;
    const auto obj = objc.allocate(engine_cls);
    const auto es = objc.host_state<EngineState>(obj);
    es->gamepad_id = gamepad_id;
    es->locality = locality;
    return gui::security::bridge()->autorelease(obj);
}

void notify_gamepad_disconnected(std::uint32_t gamepad_id) {
    rumble_mixer().stop_gamepad(gamepad_id, false);
}

} // namespace alchemy::corehaptics
