// Linux host backend, area "input" (include/alchemy/host/input.hpp).
// Scans /dev/input/event* via evdev (EVIOCGBIT / EVIOCGABS / EVIOCGKEY / FF_RUMBLE)
// with zero extra link dependencies.

#include "alchemy/host/input.hpp"
#include "alchemy/host/time.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>

namespace alchemy::host::input::detail {
namespace {

constexpr std::uint64_t kRescanIntervalNs = 500'000'000ULL;

template <std::size_t Bits>
struct Bitset {
    static constexpr std::size_t kWordBits = sizeof(unsigned long) * 8;
    static constexpr std::size_t kWords = (Bits + kWordBits - 1) / kWordBits;
    std::array<unsigned long, kWords> words{};

    [[nodiscard]] bool test(std::size_t bit) const noexcept {
        if (bit >= Bits) return false;
        return (words[bit / kWordBits] & (1UL << (bit % kWordBits))) != 0;
    }
};

struct AxisRange {
    bool present{};
    std::int32_t minimum{};
    std::int32_t maximum{};
    std::int32_t value{};
};

float normalize_signed_axis(const AxisRange& range, bool invert) noexcept {
    if (!range.present || range.maximum <= range.minimum) return 0.0f;
    const double span = static_cast<double>(range.maximum) - static_cast<double>(range.minimum);
    const double mid = (static_cast<double>(range.maximum) + static_cast<double>(range.minimum)) * 0.5;
    double norm = (static_cast<double>(range.value) - mid) / (span * 0.5);
    if (invert) norm = -norm;
    return static_cast<float>(std::clamp(norm, -1.0, 1.0));
}

float normalize_trigger_axis(const AxisRange& range) noexcept {
    if (!range.present || range.maximum <= range.minimum) return 0.0f;
    const double span = static_cast<double>(range.maximum) - static_cast<double>(range.minimum);
    const double norm = (static_cast<double>(range.value) - static_cast<double>(range.minimum)) / span;
    return static_cast<float>(std::clamp(norm, 0.0, 1.0));
}

struct EvdevDevice {
    int fd{-1};
    std::string path;
    GamepadInfo info;
    GamepadState state;
    bool writable{};
    std::int16_t ff_id{-1};
    AxisRange abs_x{}, abs_y{}, abs_rx{}, abs_ry{}, abs_z{}, abs_rz{}, hat_x{}, hat_y{};
    bool btn_tl2_down{}, btn_tr2_down{};
    std::uint32_t key_buttons{};

    void close_fd() noexcept {
        if (fd >= 0) {
            if (ff_id >= 0) {
                const int effect_id = ff_id;
                static_cast<void>(::ioctl(fd, EVIOCRMFF, effect_id));
                ff_id = -1;
            }
            ::close(fd);
            fd = -1;
        }
    }
};

void set_button_bit(std::uint32_t& mask, std::uint32_t bit, bool down) noexcept {
    if (down) mask |= bit;
    else mask &= ~bit;
}

void apply_key(EvdevDevice& dev, std::uint16_t code, bool down) noexcept {
    switch (code) {
    case BTN_SOUTH:      set_button_bit(dev.key_buttons, button_a, down); break;
    case BTN_EAST:       set_button_bit(dev.key_buttons, button_b, down); break;
    case BTN_WEST:       set_button_bit(dev.key_buttons, button_x, down); break;
    case BTN_NORTH:      set_button_bit(dev.key_buttons, button_y, down); break;
    case BTN_TL:         set_button_bit(dev.key_buttons, button_left_shoulder, down); break;
    case BTN_TR:         set_button_bit(dev.key_buttons, button_right_shoulder, down); break;
    case BTN_SELECT:     set_button_bit(dev.key_buttons, button_back, down); break;
    case BTN_START:      set_button_bit(dev.key_buttons, button_start, down); break;
    case BTN_MODE:       set_button_bit(dev.key_buttons, button_guide, down); break;
    case BTN_THUMBL:     set_button_bit(dev.key_buttons, button_left_thumb, down); break;
    case BTN_THUMBR:     set_button_bit(dev.key_buttons, button_right_thumb, down); break;
    case BTN_DPAD_UP:    set_button_bit(dev.key_buttons, button_dpad_up, down); break;
    case BTN_DPAD_DOWN:  set_button_bit(dev.key_buttons, button_dpad_down, down); break;
    case BTN_DPAD_LEFT:  set_button_bit(dev.key_buttons, button_dpad_left, down); break;
    case BTN_DPAD_RIGHT: set_button_bit(dev.key_buttons, button_dpad_right, down); break;
    case BTN_TL2:        dev.btn_tl2_down = down; break;
    case BTN_TR2:        dev.btn_tr2_down = down; break;
    default: break;
    }
}

void rebuild_state(EvdevDevice& dev, std::uint64_t now_ns, bool bump_packet) noexcept {
    std::uint32_t buttons = dev.key_buttons;
    if (dev.hat_x.present) {
        if (dev.hat_x.value < 0) buttons |= button_dpad_left;
        else if (dev.hat_x.value > 0) buttons |= button_dpad_right;
    }
    if (dev.hat_y.present) {
        if (dev.hat_y.value < 0) buttons |= button_dpad_up;
        else if (dev.hat_y.value > 0) buttons |= button_dpad_down;
    }
    const float lx = normalize_signed_axis(dev.abs_x, false);
    const float ly = normalize_signed_axis(dev.abs_y, true);   // evdev Y+ is down; canonical is Y+ up
    const float rx = normalize_signed_axis(dev.abs_rx, false);
    const float ry = normalize_signed_axis(dev.abs_ry, true);
    const float lt = dev.abs_z.present ? normalize_trigger_axis(dev.abs_z) : (dev.btn_tl2_down ? 1.0f : 0.0f);
    const float rt = dev.abs_rz.present ? normalize_trigger_axis(dev.abs_rz) : (dev.btn_tr2_down ? 1.0f : 0.0f);

    if (bump_packet || buttons != dev.state.buttons ||
        lx != dev.state.left_x || ly != dev.state.left_y ||
        rx != dev.state.right_x || ry != dev.state.right_y ||
        lt != dev.state.left_trigger || rt != dev.state.right_trigger) {
        dev.state.buttons = buttons;
        dev.state.left_x = lx;
        dev.state.left_y = ly;
        dev.state.right_x = rx;
        dev.state.right_y = ry;
        dev.state.left_trigger = lt;
        dev.state.right_trigger = rt;
        dev.state.timestamp_ns = now_ns;
        ++dev.state.packet_number;
    }
}

void read_abs_info(int fd, std::uint16_t code, const Bitset<ABS_CNT>& abs_bits, AxisRange& out) noexcept {
    if (!abs_bits.test(code)) return;
    struct input_absinfo absinfo{};
    if (::ioctl(fd, EVIOCGABS(code), &absinfo) == 0) {
        out.present = true;
        out.minimum = absinfo.minimum;
        out.maximum = absinfo.maximum;
        out.value = absinfo.value;
    }
}

void resync_device(EvdevDevice& dev, std::uint64_t now_ns) noexcept {
    Bitset<KEY_CNT> keys{};
    if (::ioctl(dev.fd, EVIOCGKEY(sizeof(keys.words)), keys.words.data()) >= 0) {
        dev.key_buttons = 0;
        dev.btn_tl2_down = false;
        dev.btn_tr2_down = false;
        constexpr std::array<std::uint16_t, 17> codes{
            BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE,
            BTN_THUMBL, BTN_THUMBR, BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT, BTN_TL2, BTN_TR2
        };
        for (const auto code : codes) apply_key(dev, code, keys.test(code));
    }
    auto sync_abs = [&](std::uint16_t code, AxisRange& range) {
        if (!range.present) return;
        struct input_absinfo absinfo{};
        if (::ioctl(dev.fd, EVIOCGABS(code), &absinfo) == 0) range.value = absinfo.value;
    };
    sync_abs(ABS_X, dev.abs_x);
    sync_abs(ABS_Y, dev.abs_y);
    sync_abs(ABS_RX, dev.abs_rx);
    sync_abs(ABS_RY, dev.abs_ry);
    sync_abs(ABS_Z, dev.abs_z);
    sync_abs(ABS_RZ, dev.abs_rz);
    sync_abs(ABS_HAT0X, dev.hat_x);
    sync_abs(ABS_HAT0Y, dev.hat_y);
    rebuild_state(dev, now_ns, true);
}

bool try_open_gamepad(const std::string& path, std::uint32_t id, std::uint64_t now_ns, EvdevDevice& out) {
    bool writable = true;
    int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && (errno == EACCES || errno == EPERM)) {
        writable = false;
        fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    }
    if (fd < 0) return false;

    auto close_on_fail = [&] { ::close(fd); return false; };

    Bitset<EV_CNT> ev_bits{};
    if (::ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits.words)), ev_bits.words.data()) < 0) return close_on_fail();
    if (!ev_bits.test(EV_KEY) || !ev_bits.test(EV_ABS)) return close_on_fail();

    // Reject accelerometers and touchpad-only secondary nodes (e.g. DualShock/DualSense).
    Bitset<INPUT_PROP_CNT> prop_bits{};
    if (::ioctl(fd, EVIOCGPROP(sizeof(prop_bits.words)), prop_bits.words.data()) >= 0) {
        if (prop_bits.test(INPUT_PROP_ACCELEROMETER)) return close_on_fail();
    }

    Bitset<KEY_CNT> key_bits{};
    Bitset<ABS_CNT> abs_bits{};
    if (::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits.words)), key_bits.words.data()) < 0) return close_on_fail();
    if (::ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits.words)), abs_bits.words.data()) < 0) return close_on_fail();

    const bool has_gamepad_btn = key_bits.test(BTN_SOUTH) || key_bits.test(BTN_EAST) ||
                                 key_bits.test(BTN_WEST) || key_bits.test(BTN_NORTH) ||
                                 key_bits.test(BTN_TRIGGER);
    if (!has_gamepad_btn) return close_on_fail();
    if (!abs_bits.test(ABS_X) || !abs_bits.test(ABS_Y)) return close_on_fail();

    out = EvdevDevice{};
    out.fd = fd;
    out.path = path;
    out.writable = writable;
    out.info.id = id;
    out.info.location_id = 0x2000U + id;

    struct input_id dev_id{};
    if (::ioctl(fd, EVIOCGID, &dev_id) == 0) {
        out.info.vendor_id = dev_id.vendor;
        out.info.product_id = dev_id.product;
        out.info.version = dev_id.version;
        out.info.transport = (dev_id.bustype == BUS_BLUETOOTH) ? Transport::bluetooth : Transport::usb;
    }
    char name_buf[256]{};
    if (::ioctl(fd, EVIOCGNAME(sizeof(name_buf) - 1), name_buf) > 0) {
        out.info.name = name_buf;
    } else {
        out.info.name = "Game Controller";
    }
    char uniq_buf[128]{};
    if (::ioctl(fd, EVIOCGUNIQ(sizeof(uniq_buf) - 1), uniq_buf) > 0) {
        out.info.serial = uniq_buf;
    }

    if (writable && ev_bits.test(EV_FF)) {
        Bitset<FF_CNT> ff_bits{};
        int effects = 0;
        if (::ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff_bits.words)), ff_bits.words.data()) >= 0 &&
            ::ioctl(fd, EVIOCGEFFECTS, &effects) >= 0 &&
            effects >= 1 && ff_bits.test(FF_RUMBLE)) {
            out.info.has_rumble = true;
        }
    }

    read_abs_info(fd, ABS_X, abs_bits, out.abs_x);
    read_abs_info(fd, ABS_Y, abs_bits, out.abs_y);
    read_abs_info(fd, ABS_RX, abs_bits, out.abs_rx);
    read_abs_info(fd, ABS_RY, abs_bits, out.abs_ry);
    read_abs_info(fd, ABS_Z, abs_bits, out.abs_z);
    read_abs_info(fd, ABS_RZ, abs_bits, out.abs_rz);
    read_abs_info(fd, ABS_HAT0X, abs_bits, out.hat_x);
    read_abs_info(fd, ABS_HAT0Y, abs_bits, out.hat_y);

    resync_device(out, now_ns);
    return true;
}

struct LinuxInputState {
    std::mutex mutex;
    std::uint32_t next_id{1};
    std::uint64_t last_scan_ns{};
    std::map<std::string, EvdevDevice> by_path;

    ~LinuxInputState() {
        for (auto& [_, dev] : by_path) dev.close_fd();
    }
};

LinuxInputState& input_state() {
    static LinuxInputState instance;
    return instance;
}

} // namespace

Result<std::vector<GamepadSnapshot>> backend_poll_gamepads() {
    const std::uint64_t now_ns = host::time::monotonic_ns();
    auto& mgr = input_state();
    std::lock_guard lock(mgr.mutex);

    if (mgr.last_scan_ns == 0 || now_ns - mgr.last_scan_ns >= kRescanIntervalNs) {
        mgr.last_scan_ns = now_ns;
        if (DIR* dir = ::opendir("/dev/input")) {
            while (const struct dirent* ent = ::readdir(dir)) {
                if (std::strncmp(ent->d_name, "event", 5) != 0) continue;
                const std::string full = std::string("/dev/input/") + ent->d_name;
                if (mgr.by_path.contains(full)) continue;
                const std::uint32_t candidate_id = mgr.next_id;
                EvdevDevice dev;
                if (try_open_gamepad(full, candidate_id, now_ns, dev)) {
                    ++mgr.next_id;
                    if (mgr.next_id == 0) mgr.next_id = 1;
                    mgr.by_path.emplace(full, std::move(dev));
                }
            }
            ::closedir(dir);
        }
    }

    std::vector<std::string> disconnected;
    std::vector<GamepadSnapshot> out;
    out.reserve(mgr.by_path.size());

    for (auto& [path, dev] : mgr.by_path) {
        bool dropped = false;
        bool alive = true;
        std::array<struct input_event, 64> events{};
        for (;;) {
            const ssize_t n = ::read(dev.fd, events.data(), sizeof(events));
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                alive = false;
                break;
            }
            if (n == 0) break;
            const std::size_t count = static_cast<std::size_t>(n) / sizeof(struct input_event);
            for (std::size_t i = 0; i < count; ++i) {
                const auto& ev = events[i];
                if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                    dropped = true;
                } else if (ev.type == EV_KEY) {
                    apply_key(dev, ev.code, ev.value != 0);
                } else if (ev.type == EV_ABS) {
                    switch (ev.code) {
                    case ABS_X:     dev.abs_x.value = ev.value; break;
                    case ABS_Y:     dev.abs_y.value = ev.value; break;
                    case ABS_RX:    dev.abs_rx.value = ev.value; break;
                    case ABS_RY:    dev.abs_ry.value = ev.value; break;
                    case ABS_Z:     dev.abs_z.value = ev.value; break;
                    case ABS_RZ:    dev.abs_rz.value = ev.value; break;
                    case ABS_HAT0X: dev.hat_x.value = ev.value; break;
                    case ABS_HAT0Y: dev.hat_y.value = ev.value; break;
                    default: break;
                    }
                }
            }
        }
        if (!alive) {
            disconnected.push_back(path);
            continue;
        }
        if (dropped) resync_device(dev, now_ns);
        else rebuild_state(dev, now_ns, false);
        out.push_back(GamepadSnapshot{dev.info, dev.state});
    }

    for (const auto& path : disconnected) {
        const auto it = mgr.by_path.find(path);
        if (it != mgr.by_path.end()) {
            it->second.close_fd();
            mgr.by_path.erase(it);
        }
    }

    return out;
}

Status backend_set_rumble(std::uint32_t id, float low_frequency, float high_frequency, std::uint32_t duration_ms) {
    auto& mgr = input_state();
    std::lock_guard lock(mgr.mutex);
    EvdevDevice* target = nullptr;
    for (auto& [_, dev] : mgr.by_path) {
        if (dev.info.id == id) {
            target = &dev;
            break;
        }
    }
    if (!target) return Error::not_found;
    if (!target->info.has_rumble || target->fd < 0) return Error::unsupported;

    const std::uint16_t strong = static_cast<std::uint16_t>(low_frequency * 65535.0f + 0.5f);
    const std::uint16_t weak = static_cast<std::uint16_t>(high_frequency * 65535.0f + 0.5f);

    if (strong == 0 && weak == 0) {
        if (target->ff_id >= 0) {
            struct input_event stop{};
            stop.type = EV_FF;
            stop.code = static_cast<std::uint16_t>(target->ff_id);
            stop.value = 0;
            static_cast<void>(::write(target->fd, &stop, sizeof(stop)));
        }
        return {};
    }

    struct ff_effect effect{};
    effect.type = FF_RUMBLE;
    effect.id = target->ff_id;
    effect.u.rumble.strong_magnitude = strong;
    effect.u.rumble.weak_magnitude = weak;
    effect.replay.length = (duration_ms == 0 || duration_ms > 0xFFFFU)
                               ? static_cast<std::uint16_t>(0xFFFFU)
                               : static_cast<std::uint16_t>(duration_ms);
    effect.replay.delay = 0;
    if (::ioctl(target->fd, EVIOCSFF, &effect) < 0) {
        return errno == ENODEV ? Error::not_found : Error::io;
    }
    target->ff_id = effect.id;

    struct input_event play{};
    play.type = EV_FF;
    play.code = static_cast<std::uint16_t>(target->ff_id);
    play.value = 1;
    if (::write(target->fd, &play, sizeof(play)) < 0) {
        return errno == ENODEV ? Error::not_found : Error::io;
    }
    return {};
}

} // namespace alchemy::host::input::detail
