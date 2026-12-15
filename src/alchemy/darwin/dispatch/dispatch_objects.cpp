#include "alchemy/darwin/kit/completion/runtime/common.hpp"

#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <exception>
#include <map>
#include <optional>
#include <sstream>
#include <utility>
#include <vector>

// Dispatch objects as Objective-C objects (OS_OBJECT_USE_OBJC). On macOS a
// dispatch_queue_t is an OS_dispatch_queue_* instance: ARC retains and
// releases it through objc_retain/objc_release, Swift's Dispatch overlay
// treats DispatchQueue as the class OS_dispatch_queue, and code may message
// it (-description, -isKindOfClass:, ...). The dispatch provider
// (dispatch.cpp) writes these classes as the isa of its queues,
// groups, sources, semaphores and queue attributes; -retain/-release forward
// to dispatch_retain/dispatch_release, so the Objective-C runtime dispatches
// to them without the object store (as for OS_os_log, oslog.cpp).
//
// Hierarchy (as libdispatch's): OS_object > OS_dispatch_object >
// OS_dispatch_queue > OS_dispatch_queue_serial > OS_dispatch_queue_main,
// OS_dispatch_queue > OS_dispatch_queue_concurrent / _global, and
// OS_dispatch_object > OS_dispatch_queue_attr / _group / _source /
// _semaphore / _io.
//
// dispatch I/O channels (dispatch_io_create, _create_with_path, _create_with_io,
// _read, _write, _barrier, _close, _get_descriptor, _set_high_water,
// _set_low_water, _set_interval) are implemented here over the guest's
// read/write/pread/pwrite on dispatch worker threads; handlers are submitted to
// their queue in order with dispatch_async_and_wait_f, data is delivered as
// dispatch_data_t (copied, at most the high-water mark and, before the end, at
// least the low-water mark at a time), and the cleanup handler runs on the
// channel's queue once the channel is closed (or released) and no operation is
// pending. Related descriptor channels defer cleanup until they all close.
// Each path channel opens its own descriptor lazily. Strict intervals also
// deliver progress while a stream is waiting for readiness. dispatch_read
// and dispatch_write preserve file position order and enqueue completions
// in submission order once the descriptor's outstanding operations finish.
namespace alchemy::gui::completion_kit {
namespace {

using namespace rt;

constexpr std::uint64_t io_stream = 0, io_random = 1, io_stop = 1;
constexpr std::uint32_t error_canceled = 89;   // ECANCELED
constexpr std::uint64_t chunk = 64 * 1024;

struct ChannelPath {
    std::string name;
    std::uint64_t flags{}, mode{};
};

struct ChannelGroup {
    std::size_t users{1}, running{};
    bool barrier{}, reading{}, writing{};
    std::deque<Address> waiting;
    std::vector<std::pair<Address, Address>> cleanups;   // retained queue, copied block
};

struct Channel {
    std::int32_t descriptor{-1};
    std::uint64_t type{};
    Address queue{}, cleanup{};   // retained queue, copied block (0 when none)
    std::uint64_t references{1}, pending{};
    bool closed{}, stopped{}, cleaned{};
    std::shared_ptr<const ChannelPath> path;
    std::shared_ptr<ChannelGroup> group;
    std::uint32_t setup_error{}, open_error{};
    std::int64_t origin{};   // random offsets are relative to the file position at creation
    std::uint32_t kind{};
    [[nodiscard]] bool duplex() const { return kind == 0140000U || kind == 0020000U; }
    std::uint64_t barrier_thread{};
    std::uint64_t high_water{UINT64_MAX}, low_water{1024 * 1024}, interval{};
    bool strict_interval{};
};

struct Operation {
    Address channel{}, queue{}, handler{}, data{};
    std::int64_t offset{};
    std::uint64_t length{};
    bool write{};
    std::int32_t descriptor{-1};   // dispatch_read / dispatch_write: the descriptor (no channel)
    std::uint32_t error{};
    std::uint64_t written{};
    bool barrier{};
    std::uint64_t high_water{UINT64_MAX}, low_water{}, interval{};
};

struct DescriptorIO {
    std::deque<Address> pending;
    std::vector<std::pair<Address, Address>> completions;   // target queue, operation id
};

struct Channels {
    std::mutex mutex;
    std::map<Address, Channel> objects;
    std::map<std::int32_t, std::shared_ptr<ChannelGroup>> descriptors;
    std::map<Address, Operation> operations;
    std::map<std::int32_t, DescriptorIO> outstanding;
    Address next{1};
    Address io_class{};
    Address read_entry{}, deliver_entry{}, cleanup_entry{}, oneshot_entry{}, deliver_pair_entry{};
};

// Guest handlers, block dispose helpers and dispatch finalizers can all throw.
// Always retire the other obligations and preserve the original exception.
struct IOFailure {
    std::exception_ptr first;
    template<class Action> void attempt(Action action) {
        try { action(); }
        catch (...) { if (!first) first = std::current_exception(); }
    }
    void rethrow() const { if (first) std::rethrow_exception(first); }
};

void release_dispatch(Support& support, Address object) {
    if (object && !support.process.requested_exit())
        static_cast<void>(support.call(rt::libsystem, "_dispatch_release", {object}));
}

void release_operation(Support& support, const Operation& operation, IOFailure& failure) {
    failure.attempt([&] { release_dispatch(support, operation.data); });
    if (operation.handler && !support.process.requested_exit())
        failure.attempt([&] { block_release(support, operation.handler); });
    failure.attempt([&] { release_dispatch(support, operation.queue); });
}

// Until the operation is published, unwind only references we acquired.
// Once published, its eventual worker owns them even if activation fails.
template<class Publish>
void admit_operation(Support& support, Operation& operation, Publish publish) {
    Operation acquired;
    IOFailure failure;
    failure.attempt([&] {
        acquired.handler = block_copy(support, operation.handler);
        static_cast<void>(support.call(rt::libsystem, "_dispatch_retain", {operation.queue}));
        acquired.queue = operation.queue;
        if (operation.data) {
            static_cast<void>(support.call(rt::libsystem, "_dispatch_retain", {operation.data}));
            acquired.data = operation.data;
        }
        operation.handler = acquired.handler;
        publish();
    });
    if (failure.first) {
        release_operation(support, acquired, failure);
        failure.rethrow();
    }
}

// Each field owns exactly one reference, even if a map aliases its input.
// Clear the field before a release can invoke a guest finalizer.
struct IOBuffers {
    Support& support;
    Address data{}, incoming{}, map{};
    void release(Address& object) { release_dispatch(support, std::exchange(object, 0)); }
    void append(Address piece) {
        if (!data) { data = piece; return; }
        incoming = piece;
        const auto joined = support.call(rt::libsystem, "_dispatch_data_create_concat", {data, incoming});
        release_dispatch(support, std::exchange(data, joined));
        release(incoming);
    }
    void clear(IOFailure& failure) {
        failure.attempt([&] { release(map); });
        failure.attempt([&] { release(incoming); });
        failure.attempt([&] { release(data); });
    }
};

} // namespace

void install_dispatch_objects(Support& support) {
    using rt::libsystem;
    // Processes without the libdispatch provider (provider unit tests) have no
    // dispatch objects to classify.
    if (!support.process.resolve(libsystem, "_dispatch_async_f")) return;
    const auto object_class = support.declare_class("OS_object", "NSObject", libsystem);
    const auto dispatch_object = support.declare_class("OS_dispatch_object", "OS_object", libsystem);
    const auto queue = support.declare_class("OS_dispatch_queue", "OS_dispatch_object", libsystem);
    const auto serial = support.declare_class("OS_dispatch_queue_serial", "OS_dispatch_queue", libsystem);
    const auto main = support.declare_class("OS_dispatch_queue_main", "OS_dispatch_queue_serial", libsystem);
    const auto concurrent = support.declare_class("OS_dispatch_queue_concurrent", "OS_dispatch_queue", libsystem);
    const auto global = support.declare_class("OS_dispatch_queue_global", "OS_dispatch_queue", libsystem);
    const auto attribute = support.declare_class("OS_dispatch_queue_attr", "OS_dispatch_object", libsystem);
    const auto group_class = support.declare_class("OS_dispatch_group", "OS_dispatch_object", libsystem);
    const auto source = support.declare_class("OS_dispatch_source", "OS_dispatch_object", libsystem);
    const auto semaphore = support.declare_class("OS_dispatch_semaphore", "OS_dispatch_object", libsystem);
    static_cast<void>(object_class);
    static_cast<void>(queue);
    auto channels = std::make_shared<Channels>();
    channels->io_class = support.declare_class("OS_dispatch_io", "OS_dispatch_object", libsystem);
    for (const auto& [cls, protocol] : std::array<std::pair<Address, const char*>, 2>{{{dispatch_object, "OS_dispatch_object"}, {queue, "OS_dispatch_queue"}}})
        support.objc.add_native_protocol(cls, protocol);

    // dispatch_retain / dispatch_release resolved at call time: providers
    // installed later (dispatch data, I/O channels) wrap them.
    const auto forward = [&support](std::string_view symbol, Address object) {
        return support.call(libsystem, symbol, {object});
    };
    support.method(dispatch_object, "retain", [forward](CpuState& s, GuestMemory&) {
        static_cast<void>(forward("_dispatch_retain", s.x[0]));
    }, "@@:");
    support.method(dispatch_object, "release", [forward](CpuState& s, GuestMemory&) {
        static_cast<void>(forward("_dispatch_release", s.x[0]));
    }, "v@:");
    // -autorelease queues the object in the thread's innermost pool; the
    // pool's drain sends -release.
    support.method(dispatch_object, "autorelease", [&support](CpuState& s, GuestMemory&) {
        const auto thread = support.process.current_thread();
        if (thread->autorelease_pools.empty()) thread->unpooled_autoreleases.push_back(s.x[0]);
        else thread->autorelease_pools.back().objects.push_back(s.x[0]);
    }, "@@:");
    support.method(dispatch_object, "_tryRetain", [forward](CpuState& s, GuestMemory&) {
        static_cast<void>(forward("_dispatch_retain", s.x[0]));
        s.x[0] = 1;
    }, "B@:");
    support.method(dispatch_object, "_isDeallocating", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:");
    support.method(dispatch_object, "allowsWeakReference", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:");
    support.method(dispatch_object, "retainWeakReference", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:");
    const auto info_of = [&support, channels](Address object) -> std::optional<DispatchObjectInfo> {
        if (auto info = dispatch_object_info(support.process, object)) return info;
        std::lock_guard lock(channels->mutex);
        if (const auto found = channels->objects.find(object); found != channels->objects.end())
            return DispatchObjectInfo{"io", {}, found->second.references, false};
        return std::nullopt;
    };
    support.method(dispatch_object, "retainCount", [info_of](CpuState& s, GuestMemory&) {
        const auto info = info_of(s.x[0]);
        if (!info) fail("-[OS_dispatch_object retainCount] of an unknown dispatch object");
        s.x[0] = info->immortal ? UINT64_MAX : info->references;
    }, "Q@:");
    const auto describe = [&support, info_of](Address object) {
        const auto info = info_of(object);
        std::ostringstream text;
        const auto cls = support.objc.object_class(object);
        text << "<" << (cls ? support.cf.utf8(support.call(foundation_library, "_NSStringFromClass", {cls})) : std::string("OS_dispatch_object"));
        if (info && !info->label.empty()) text << ": " << info->label;
        text << "[0x" << std::hex << object << "]";
        if (info) text << " = { kind = " << info->kind << ", xref = " << std::dec << info->references << " }";
        text << ">";
        return text.str();
    };
    for (const auto* name : {"description", "debugDescription"})
        support.method(dispatch_object, name, [&support, describe](CpuState& s, GuestMemory&) {
            s.x[0] = string(support, describe(s.x[0]));
        }, "@@:");

    DispatchObjectClasses classes;
    classes.serial_queue = serial;
    classes.concurrent_queue = concurrent;
    classes.main_queue = main;
    classes.global_queue = global;
    classes.queue_attribute = attribute;
    classes.group = group_class;
    classes.source = source;
    classes.semaphore = semaphore;
    set_dispatch_object_classes(support.process, classes);

    // ---- dispatch I/O channels ------------------------------------------------------
    const auto submit = [&support](Address target, Address function, Address context, bool wait) {
        // Even when the I/O worker waits to keep progress callbacks ordered,
        // the handler is asynchronous work with the target's QoS and pool.
        static_cast<void>(support.call(libsystem, wait ? "_dispatch_async_and_wait_f" : "_dispatch_async_f",
                                       {target, context, function}));
    };
    const auto global_queue = [&support] { return support.call(libsystem, "_dispatch_get_global_queue", {0, 0}); };
    const auto enqueue_cleanup = [channels, submit](Address target, Address block, std::uint32_t error) {
        Address id{};
        {
            std::lock_guard lock(channels->mutex);
            id = channels->next++;
            auto& cleanup = channels->operations[id];
            cleanup.queue = target;
            cleanup.handler = block;
            cleanup.error = error;
        }
        submit(target, channels->cleanup_entry, id, false);
    };
    // The cleanup block of a caller-owned fd may close it. Defer all
    // such blocks until the last related channel relinquishes the fd.
    const auto maybe_cleanup = [&support, channels, enqueue_cleanup](Address object) {
        std::vector<std::pair<Address, Address>> cleanups;
        std::int32_t owned_descriptor{-1};
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(object);
            if (found == channels->objects.end()) return;
            auto& value = found->second;
            if (!value.closed || value.pending || value.cleaned) return;
            value.cleaned = true;
            if (value.path) owned_descriptor = std::exchange(value.descriptor, -1);
            if (value.cleanup) value.group->cleanups.emplace_back(value.queue, std::exchange(value.cleanup, 0));
            if (!--value.group->users) {
                if (const auto it = channels->descriptors.find(value.descriptor);
                    it != channels->descriptors.end() && it->second == value.group)
                    channels->descriptors.erase(it);
                cleanups.swap(value.group->cleanups);
            }
        }
        IOFailure failure;
        if (owned_descriptor >= 0 && !support.process.requested_exit())
            failure.attempt([&] { static_cast<void>(support.call(libsystem, "_close", {static_cast<Address>(owned_descriptor)})); });
        for (const auto& [target, block] : cleanups)
            if (!support.process.requested_exit()) failure.attempt([&] { enqueue_cleanup(target, block, 0); });
        failure.rethrow();
    };
    const auto release_channel = [&support, channels, maybe_cleanup](Address object) {
        bool destroy{};
        Address queue_object{};
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(object);
            if (found == channels->objects.end()) fail("dispatch_release of an unknown dispatch I/O channel");
            auto& value = found->second;
            if (--value.references) return;
            value.closed = true;   // the last release closes the channel
        }
        IOFailure failure;
        failure.attempt([&] { maybe_cleanup(object); });
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(object);
            if (found != channels->objects.end() && found->second.cleaned && !found->second.pending) {
                queue_object = found->second.queue;
                channels->objects.erase(found);
                destroy = true;
            }
        }
        if (destroy) {
            failure.attempt([&] { release_dispatch(support, queue_object); });
            if (!support.process.requested_exit())
                failure.attempt([&] { dispatch_object_disposed(support.process, object); });
            failure.attempt([&] { support.process.release_guest(object); });
        }
        failure.rethrow();
    };
    // dispatch_retain/dispatch_release accept channels (a reference handler of
    // the dispatch provider, which owns both exports).
    if (!support.process.resolve(libsystem, "_dispatch_retain")) fail("_dispatch_retain is not provided");
    add_dispatch_reference_handler(support.process, [channels, release_channel](Address object, bool retain) {
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(object);
            if (found == channels->objects.end()) return false;
            if (retain) ++found->second.references;
        }
        if (!retain) release_channel(object);
        return true;
    }, [channels] {
        std::lock_guard lock(channels->mutex);
        // A one-shot dispatch_read or dispatch_write has no channel.
        return !channels->objects.empty() || !channels->operations.empty() || !channels->outstanding.empty();
    });
    // void handler(bool done, dispatch_data_t data, int error) on the target queue.
    channels->deliver_entry = support.process.install_function("___alchemy_completion_dispatch_io_deliver", [&support](CpuState& s, GuestMemory& m) {
        const auto block = m.read64(s.x[0]), data = m.read64(s.x[0] + 16);
        const auto done = m.read64(s.x[0] + 8), error = m.read64(s.x[0] + 24);
        static_cast<void>(invoke_block(support, block, {done, data, error}));
        s.x[0] = 0;
    }, "alchemy.internal");
    channels->cleanup_entry = support.process.install_function("___alchemy_completion_dispatch_io_cleanup", [&support, channels](CpuState& s, GuestMemory&) {
        Operation operation;
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->operations.find(s.x[0]);
            if (found == channels->operations.end()) fail("dispatch I/O cleanup without its record");
            operation = found->second;
            channels->operations.erase(found);
        }
        IOFailure failure;
        failure.attempt([&] { static_cast<void>(invoke_block(support, operation.handler, {operation.error})); });
        release_operation(support, operation, failure);
        failure.rethrow();
        s.x[0] = 0;
    }, "alchemy.internal");
    // Hands one handler call to the operation's queue and waits for it, so
    // calls stay in order on concurrent queues too.
    const auto deliver = [&support, channels, submit](const Operation& operation, bool done, Address data, std::uint32_t error) {
        if (support.process.requested_exit()) return;
        GuestBlock record(support, 32);
        auto& m = support.memory();
        m.write64(record, operation.handler);
        m.write64(record + 8, done ? 1 : 0);
        m.write64(record + 16, data);
        m.write64(record + 24, error);
        submit(operation.queue, channels->deliver_entry, record, true);
    };
    // Reserve stream positions at admission. A worker-side mutex would let a
    // later write win the race, and could strand every worker behind one read.
    // A barrier blocks both directions and all random operations in the group.
    const auto schedule = [&support, channels, submit, global_queue](const std::shared_ptr<ChannelGroup>& group) {
        std::vector<std::pair<Address, Address>> ready;
        {
            std::lock_guard lock(channels->mutex);
            if (group->barrier) return;
            for (auto it = group->waiting.begin(); it != group->waiting.end();) {
                const auto& operation = channels->operations.at(*it);
                const auto& channel = channels->objects.at(operation.channel);
                if (operation.barrier) {
                    if (group->running) break;
                    group->barrier = true;
                } else if (channel.path && channel.descriptor < 0 && !channel.open_error && group->running) {
                    break;   // only one worker may perform the initial open
                } else if (channel.type == io_stream) {
                    auto& active = channel.duplex() && operation.write ? group->writing : group->reading;
                    if (active) { ++it; continue; }
                    active = true;
                }
                ++group->running;
                ready.emplace_back(operation.barrier ? operation.queue : 0, *it);
                it = group->waiting.erase(it);
                if (group->barrier) break;
            }
        }
        IOFailure failure;
        for (const auto& [target, id] : ready) {
            if (support.process.requested_exit()) break;
            failure.attempt([&] { submit(target ? target : global_queue(), channels->read_entry, id, false); });
        }
        failure.rethrow();
    };
    const auto finish = [&support, channels, maybe_cleanup, release_channel, schedule](const Operation& operation, IOFailure& failure) {
        release_operation(support, operation, failure);
        if (!operation.channel) return; // a callback on an already closed channel
        std::shared_ptr<ChannelGroup> group;
        {
            std::lock_guard lock(channels->mutex);
            auto& channel = channels->objects.at(operation.channel);
            group = channel.group;
            --channel.pending;
            --group->running;
            if (operation.barrier) {
                group->barrier = false;
                channel.barrier_thread = 0;
            } else if (channel.type == io_stream) {
                (channel.duplex() && operation.write ? group->writing : group->reading) = false;
            }
        }
        if (!support.process.requested_exit()) failure.attempt([&] { schedule(group); });
        failure.attempt([&] { maybe_cleanup(operation.channel); });
        failure.attempt([&] { release_channel(operation.channel); }); // the reference the operation held
    };
    // Only the first worker, or the channel's own barrier, can open a path.
    // A failure here belongs to the I/O operation. Setup errors, in contrast,
    // have already been submitted to the cleanup handler at creation.
    const auto open_path = [&support, channels](Address object) {
        std::shared_ptr<const ChannelPath> path;
        {
            std::lock_guard lock(channels->mutex);
            const auto& channel = channels->objects.at(object);
            if (!channel.path || channel.descriptor >= 0 || channel.setup_error || channel.open_error || channel.stopped) return;
            path = channel.path;
        }
        GuestBlock name(support, path->name);
        CallRegs registers{};
        registers.x[0] = name;
        registers.x[1] = path->flags;
        registers.push_variadic(path->mode);
        std::int32_t descriptor{};
        std::uint32_t error{};
        do {
            descriptor = static_cast<std::int32_t>(support.call(libsystem, "_open", registers).x0);
            error = descriptor < 0 ? guest_errno(support) : 0;
        } while (error == alchemy::libsystem::darwin::eintr && !support.process.requested_exit());
        std::lock_guard lock(channels->mutex);
        auto& channel = channels->objects.at(object);
        channel.descriptor = descriptor;
        channel.open_error = error;
    };
    const auto perform = [&support, channels, deliver, open_path](Operation& operation, IOBuffers& buffers, GuestMemory& m) {
        std::int32_t descriptor{};
        std::uint64_t type{}, high_water{UINT64_MAX}, low_water{};
        std::uint32_t open_error{};
        bool pipe{};
        if (!operation.channel) {
            // Closed channels still deliver asynchronously, even when called
            // from the same serial queue as the completion handler.
            static_cast<void>(invoke_block(support, operation.handler, {1, operation.data, error_canceled}));
            return;
        }
        if (operation.barrier) {
            const auto thread = support.process.current_thread()->identity;
            {
                std::lock_guard lock(channels->mutex);
                channels->objects.at(operation.channel).barrier_thread = thread;
            }
            static_cast<void>(invoke_block(support, operation.handler, {}));
            return;
        }
        open_path(operation.channel);
        {
            std::lock_guard lock(channels->mutex);
            const auto& channel = channels->objects.at(operation.channel);
            descriptor = channel.descriptor;
            type = channel.type;
            open_error = channel.setup_error ? channel.setup_error : channel.open_error;
            pipe = channel.kind == 0010000U;
            high_water = operation.high_water;
            low_water = operation.low_water;
            if (!open_error && type == io_random) {
                if (operation.offset > INT64_MAX - channel.origin) open_error = alchemy::libsystem::darwin::einval;
                else operation.offset += channel.origin;
            }
        }
        const auto stopped = [&] {
            std::lock_guard lock(channels->mutex);
            return channels->objects.at(operation.channel).stopped;
        };
        using Clock = std::chrono::steady_clock;
        auto last_tick = operation.interval ? Clock::now() : Clock::time_point{};
        const auto wait_ready = [&](std::uint32_t events, const auto& on_interval) -> std::uint32_t {
            if (type != io_stream && !operation.interval) return 0;
            GuestBlock pollfd_buf(support, 8, false);
            for (;;) {
                if (stopped() || support.process.requested_exit()) return error_canceled;
                std::uint64_t timeout = 20;
                if (operation.interval) {
                    auto elapsed = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - last_tick).count());
                    if (elapsed >= operation.interval) {
                        on_interval();
                        if (stopped() || support.process.requested_exit()) return error_canceled;
                        last_tick = Clock::now();
                        elapsed = 0;
                    }
                    timeout = std::min(timeout, 1 + (operation.interval - elapsed - 1) / 1000000);
                }
                if (type != io_stream) return 0;
                m.write32(pollfd_buf, static_cast<std::uint32_t>(descriptor));
                m.write32(pollfd_buf + 4, events);
                const auto ready = static_cast<std::int32_t>(support.call(libsystem, "_poll", {pollfd_buf, 1, timeout}));
                if (ready < 0) {
                    const auto err = guest_errno(support);
                    if (err == alchemy::libsystem::darwin::eintr) continue;
                    return err;
                }
                if (ready > 0) return 0;
            }
        };
        std::uint32_t error{};
        const auto retry = [&](std::uint32_t code) {
            return code == alchemy::libsystem::darwin::eintr || (type == io_stream && code == alchemy::libsystem::darwin::eagain);
        };
        const auto invalid_offset = [&](std::uint64_t progress) {
            return type == io_random && (operation.offset < 0 || progress > static_cast<std::uint64_t>(INT64_MAX - operation.offset));
        };
        if (stopped()) open_error = error_canceled;
        if (!open_error && type == io_stream) {
            const auto flags = static_cast<std::int32_t>(support.call(libsystem, "_fcntl", {static_cast<Address>(descriptor), 3}));
            if (flags < 0) open_error = guest_errno(support);
            else if ((flags & 3) == (operation.write ? 0 : 1)) open_error = alchemy::libsystem::darwin::ebadf;
        }
        if (open_error) {
            deliver(operation, true, operation.data, open_error);
        } else if (!operation.write) {
            GuestBlock buffer(support, chunk, false);
            std::uint64_t consumed{};
            // Data waiting for the low-water mark (a retained dispatch_data_t, 0 when none).
            auto& held = buffers.data;
            std::uint64_t held_size{};
            const auto hand_over = [&](bool done, std::uint32_t code) {
                const auto empty = support.process.resolve(libsystem, "__dispatch_data_empty");
                deliver(operation, done, held ? held : (!code && empty ? empty->address : 0), code);
                buffers.release(held);
                held_size = 0;
            };
            while (consumed < operation.length) {
                if (stopped() || support.process.requested_exit()) { error = error_canceled; break; }
                if (invalid_offset(consumed)) { error = alchemy::libsystem::darwin::einval; break; }
                if (const auto wait_err = wait_ready(1 /*POLLIN*/, [&] { hand_over(false, 0); })) { error = wait_err; break; }
                const auto want = std::min({chunk, high_water - held_size, operation.length - consumed});
                const auto count = static_cast<std::int64_t>(type == io_random
                    ? support.call(libsystem, "_pread", {static_cast<Address>(descriptor), buffer, want, static_cast<Address>(operation.offset + static_cast<std::int64_t>(consumed))})
                    : support.call(libsystem, "_read", {static_cast<Address>(descriptor), buffer, want}));
                if (count < 0) {
                    const auto code = guest_errno(support);
                    if (retry(code)) continue;
                    error = code;
                    break;
                }
                if (count == 0) break;   // end of file
                consumed += static_cast<std::uint64_t>(count);
                buffers.append(support.call(libsystem, "_dispatch_data_create", {buffer, static_cast<Address>(count), 0, 0}));
                held_size += static_cast<std::uint64_t>(count);
                if (consumed < operation.length && held_size >= std::max<std::uint64_t>(low_water, 1)) hand_over(false, 0);
            }
            // EOF and errors each have a separate terminal delivery. Hand off
            // bytes below the low-water mark first, even on a short read.
            if (consumed < operation.length && held) hand_over(false, 0);
            hand_over(true, error);
        } else {
            GuestBlock pointer(support, 16);
            buffers.map = support.call(libsystem, "_dispatch_data_create_map", {operation.data, pointer, pointer + 8});
            const auto bytes = m.read64(pointer), size = m.read64(pointer + 8);
            std::uint64_t written{}, reported{};
            const auto report_progress = [&] {
                buffers.data = support.call(libsystem, "_dispatch_data_create_subrange", {operation.data, written, size - written});
                deliver(operation, false, buffers.data, 0);
                buffers.release(buffers.data);
                reported = written;
            };
            while (written < size) {
                if (stopped() || support.process.requested_exit()) { error = error_canceled; break; }
                if (invalid_offset(written)) { error = alchemy::libsystem::darwin::einval; break; }
                if (const auto wait_err = wait_ready(4 /*POLLOUT*/, report_progress)) { error = wait_err; break; }
                // POLLOUT guarantees PIPE_BUF bytes. A larger blocking write
                // could otherwise strand a DISPATCH_IO_STOP behind a full pipe.
                const auto want = std::min({pipe ? std::uint64_t{512} : chunk, size - written, high_water - (written - reported)});
                const auto count = static_cast<std::int64_t>(type == io_random
                    ? support.call(libsystem, "_pwrite", {static_cast<Address>(descriptor), bytes + written, want, static_cast<Address>(operation.offset + static_cast<std::int64_t>(written))})
                    : support.call(libsystem, "_write", {static_cast<Address>(descriptor), bytes + written, want}));
                if (count < 0) {
                    const auto code = guest_errno(support);
                    if (retry(code)) continue;
                    error = code;
                    break;
                }
                if (!count) { error = alchemy::libsystem::darwin::eio; break; }
                written += static_cast<std::uint64_t>(count);
                if (written < size && written - reported >= low_water) report_progress();
            }
            // The data not written, when the write ended early.
            if (written < size)
                buffers.data = support.call(libsystem, "_dispatch_data_create_subrange", {operation.data, written, size - written});
            buffers.release(buffers.map);
            deliver(operation, true, buffers.data, error);
        }
    };
    channels->read_entry = support.process.install_function("___alchemy_completion_dispatch_io_run", [&support, channels, perform, finish](CpuState& s, GuestMemory& m) {
        Operation operation;
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->operations.find(s.x[0]);
            if (found == channels->operations.end()) fail("dispatch I/O operation without its record");
            operation = found->second;
            channels->operations.erase(found);
        }
        IOBuffers buffers{support};
        IOFailure failure;
        failure.attempt([&] { perform(operation, buffers, m); });
        buffers.clear(failure);
        failure.attempt([&] { finish(operation, failure); });
        failure.rethrow();
        s.x[0] = 0;
    }, "alchemy.internal");

    const auto validate_mode = [](Channel& channel, std::uint32_t mode) {
        const auto kind = mode & 0170000U;
        channel.kind = kind;
        if (kind == 0040000U) channel.setup_error = alchemy::libsystem::darwin::eisdir;
        else if (channel.type == io_random && (kind == 0010000U || kind == 0140000U)) channel.setup_error = 29;   // ESPIPE
    };
    const auto inspect_descriptor = [&support, validate_mode](Channel& channel) {
        GuestBlock info(support, 144, false);
        const auto fd = static_cast<Address>(channel.descriptor);
        if (static_cast<std::int32_t>(support.call(libsystem, "_fstat", {fd, info})) < 0) {
            channel.setup_error = guest_errno(support);
            return;
        }
        validate_mode(channel, support.memory().read32(info + 4));
        if (channel.type == io_random && !channel.setup_error) {
            channel.origin = static_cast<std::int64_t>(support.call(libsystem, "_lseek", {fd, 0, 1}));
            if (channel.origin < 0) channel.setup_error = guest_errno(support);
        }
    };
    const auto publish_channel = [&support, channels, enqueue_cleanup](Channel channel, Address target, Address cleanup, GuestMemory& m) {
        channel.queue = target;
        static_cast<void>(support.call(libsystem, "_dispatch_retain", {target}));
        channel.cleanup = block_copy(support, cleanup);
        // A pending cleanup can outlive the channel, including its queue reference.
        if (channel.cleanup) static_cast<void>(support.call(libsystem, "_dispatch_retain", {target}));
        const auto error = channel.setup_error;
        const auto failed = error ? std::exchange(channel.cleanup, 0) : 0;
        const auto object = support.process.allocate_guest(32, 16);
        m.fill_bytes(object, 0, 32);
        m.write64(object, channels->io_class);
        {
            std::lock_guard lock(channels->mutex);
            // Direct creations on the same borrowed fd participate in the
            // same barriers, just like dispatch_io_create_with_io siblings.
            if (!channel.group && !channel.path && !channel.setup_error) {
                auto& shared = channels->descriptors[channel.descriptor];
                if (!shared) shared = std::make_shared<ChannelGroup>();
                else ++shared->users;
                channel.group = shared;
            }
            if (!channel.group) channel.group = std::make_shared<ChannelGroup>();
            channels->objects.emplace(object, std::move(channel));
        }
        if (failed) enqueue_cleanup(target, failed, error);
        return object;
    };
    support.function(libsystem, "_dispatch_io_create", [inspect_descriptor, publish_channel](CpuState& s, GuestMemory& m) {
        if (s.x[0] != io_stream && s.x[0] != io_random) { s.x[0] = 0; return; }
        if (!s.x[2]) fail("dispatch_io_create with a NULL queue");
        Channel channel;
        channel.type = s.x[0];
        channel.descriptor = static_cast<std::int32_t>(s.x[1]);
        inspect_descriptor(channel);
        s.x[0] = publish_channel(std::move(channel), s.x[2], s.x[3], m);
    });
    const auto start = [&support, channels, submit, schedule](Operation operation) {
        if (operation.barrier) {
            std::lock_guard lock(channels->mutex);
            operation.queue = channels->objects.at(operation.channel).queue;
        }
        Address id{};
        std::shared_ptr<ChannelGroup> group;
        admit_operation(support, operation, [&] {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(operation.channel);
            if (found == channels->objects.end()) fail("dispatch I/O on an unknown channel");
            auto& channel = found->second;
            id = channels->next++;
            if (channel.closed && !operation.barrier) {
                operation.channel = 0;
            } else {
                operation.high_water = channel.high_water;
                operation.low_water = channel.low_water;
                // Ordinary progress already delivers as soon as the low-water
                // mark is reached. Only these cases can need an earlier tick.
                if (channel.strict_interval || !channel.low_water) operation.interval = channel.interval;
                group = channel.group;
            }
            channels->operations.emplace(id, operation);
            if (group) {
                try { group->waiting.push_back(id); }
                catch (...) { channels->operations.erase(id); throw; }
                ++channel.pending;
                ++channel.references;
            }
        });
        if (group) schedule(group);
        else submit(operation.queue, channels->read_entry, id, false);
    };
    // void dispatch_io_read(dispatch_io_t, off_t, size_t, dispatch_queue_t, handler)
    support.function(libsystem, "_dispatch_io_read", [start](CpuState& s, GuestMemory&) {
        if (!s.x[4]) fail("dispatch_io_read with a NULL handler");
        start({s.x[0], s.x[3], s.x[4], 0, static_cast<std::int64_t>(s.x[1]), s.x[2], false});
    });
    // void dispatch_io_write(dispatch_io_t, off_t, dispatch_data_t, dispatch_queue_t, handler)
    support.function(libsystem, "_dispatch_io_write", [start](CpuState& s, GuestMemory&) {
        if (!s.x[4] || !s.x[2]) fail("dispatch_io_write with a NULL handler or data");
        start({s.x[0], s.x[3], s.x[4], s.x[2], static_cast<std::int64_t>(s.x[1]), 0, true});
    });
    // Validate without creating or truncating the file. Only an operation or a
    // barrier requesting the descriptor should cause a path channel to open.
    support.function(libsystem, "_dispatch_io_create_with_path", [&support, validate_mode, publish_channel](CpuState& s, GuestMemory& m) {
        if (s.x[0] != io_stream && s.x[0] != io_random) { s.x[0] = 0; return; }
        if (!s.x[4]) fail("dispatch_io_create_with_path with a NULL queue");
        if (!s.x[1] || m.read8(s.x[1]) != '/') { s.x[0] = 0; return; }   // an absolute path is required
        Channel channel;
        channel.type = s.x[0];
        channel.path = std::make_shared<ChannelPath>(ChannelPath{c_string(m, s.x[1]), s.x[2], static_cast<std::uint16_t>(s.x[3])});
        GuestBlock info(support, 144, false);
        const auto stat = (s.x[2] & 0x100U) ? "_lstat" : "_stat";   // O_NOFOLLOW
        if (static_cast<std::int32_t>(support.call(libsystem, stat, {s.x[1], info})) >= 0) {
            validate_mode(channel, m.read32(info + 4));
        } else {
            channel.setup_error = guest_errno(support);
            const std::string_view path = channel.path->name;
            if ((s.x[2] & 0x200U) && path.back() != '/') {   // O_CREAT
                GuestBlock parent(support, path.substr(0, std::max<std::size_t>(1, path.rfind('/'))));
                if (static_cast<std::int32_t>(support.call(libsystem, "_stat", {parent, info})) >= 0) {
                    if ((m.read32(info + 4) & 0170000U) == 0040000U) {
                        channel.setup_error = 0;
                        validate_mode(channel, 0100000U);
                    } else channel.setup_error = alchemy::libsystem::darwin::enotdir;
                }
            }
        }
        s.x[0] = publish_channel(std::move(channel), s.x[4], s.x[5], m);
    });
    // A derived path channel reopens its own descriptor. A derived descriptor
    // channel instead shares the original's serialization and cleanup lifetime.
    support.function(libsystem, "_dispatch_io_create_with_io", [channels, validate_mode, inspect_descriptor, publish_channel](CpuState& s, GuestMemory& m) {
        if (s.x[0] != io_stream && s.x[0] != io_random) { s.x[0] = 0; return; }
        if (!s.x[2]) fail("dispatch_io_create_with_io with a NULL queue");
        Channel channel;
        channel.type = s.x[0];
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(s.x[1]);
            if (found == channels->objects.end()) fail("dispatch_io_create_with_io of an unknown channel");
            const auto& original = found->second;
            if (original.closed) channel.setup_error = error_canceled;
            else if (original.setup_error) channel.setup_error = original.setup_error;
            else if (original.open_error) channel.setup_error = original.open_error;
            else {
                validate_mode(channel, original.kind);
                if (original.path) channel.path = original.path;
                else if (!channel.setup_error) {
                    channel.descriptor = original.descriptor;
                    channel.group = original.group;
                    ++channel.group->users;
                }
            }
        }
        if (!channel.path && !channel.setup_error) inspect_descriptor(channel);
        s.x[0] = publish_channel(std::move(channel), s.x[2], s.x[3], m);
    });
    support.function(libsystem, "_dispatch_io_barrier", [start](CpuState& s, GuestMemory&) {
        if (!s.x[1]) fail("dispatch_io_barrier with a NULL block");
        Operation barrier;
        barrier.channel = s.x[0];
        barrier.handler = s.x[1];
        barrier.barrier = true;
        start(barrier);
    });
    // dispatch_io_set_high_water / _set_low_water(channel, size_t) and
    // dispatch_io_set_interval(channel, uint64_t interval, flags).
    for (const auto& [name, which] : std::array<std::pair<const char*, int>, 3>{{
             {"_dispatch_io_set_high_water", 0}, {"_dispatch_io_set_low_water", 1}, {"_dispatch_io_set_interval", 2}}})
        support.function(libsystem, name, [channels, which](CpuState& s, GuestMemory&) {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(s.x[0]);
            if (found == channels->objects.end()) fail("dispatch I/O setting of an unknown channel");
            auto& value = found->second;
            if (which == 0) { value.high_water = s.x[1] ? s.x[1] : 1; if (value.low_water > value.high_water) value.low_water = value.high_water; }
            else if (which == 1) { value.low_water = s.x[1]; if (value.high_water < value.low_water) value.high_water = value.low_water; }
            else {
                value.interval = s.x[1];
                value.strict_interval = (s.x[2] & 1) != 0;
            }
        });
    // The operation owns the copied handler, queue and result until delivery.
    // A suspended completion queue must not stall later I/O on the same fd.
    channels->deliver_pair_entry = support.process.install_function("___alchemy_completion_dispatch_io_deliver_pair", [&support, channels](CpuState& s, GuestMemory&) {
        Operation operation;
        {
            std::lock_guard lock(channels->mutex);
            operation = channels->operations.at(s.x[0]);
            channels->operations.erase(s.x[0]);
        }
        IOFailure failure;
        failure.attempt([&] {
            Address data = operation.data;
            if (!data && !operation.write) {
                const auto empty = support.process.resolve(libsystem, "__dispatch_data_empty");
                if (empty) data = empty->address;
            }
            static_cast<void>(invoke_block(support, operation.handler, {data, operation.error}));
        });
        release_operation(support, operation, failure);
        failure.rethrow();
        s.x[0] = 0;
    }, "alchemy.internal");
    const auto perform_oneshot = [&support](Operation& operation, IOBuffers& buffers, GuestMemory& m, bool& retry) {
        const auto descriptor = static_cast<Address>(operation.descriptor);
        auto& error = operation.error;
        // A pipe end opened in the wrong direction would never poll ready.
        // Keep the file status flags intact, including on duplicated fds.
        const auto flags = static_cast<std::int32_t>(support.call(libsystem, "_fcntl", {descriptor, 3 /* F_GETFL */}));
        if (flags < 0) error = guest_errno(support);
        else if ((flags & 3) == (operation.write ? 0 : 1)) error = alchemy::libsystem::darwin::ebadf;
        GuestBlock pollfd(support, 8, false);
        const auto interrupted = [&](bool wait) {
            const auto code = guest_errno(support);
            if (code == alchemy::libsystem::darwin::eintr) return true;
            if (code == alchemy::libsystem::darwin::eagain) retry = wait;
            else error = code;
            return false;
        };
        // Wait for the first byte, then drain only what is available now.
        // A bounded poll lets the worker return to the global queue between
        // attempts so an idle pipe cannot monopolize an I/O worker.
        const auto ready = [&](bool wait) {
            while (!error) {
                if (support.process.requested_exit()) { error = error_canceled; break; }
                m.write32(pollfd, static_cast<std::uint32_t>(descriptor));
                m.write32(pollfd + 4, operation.write ? 4 : 1); // POLLOUT / POLLIN
                const auto status = static_cast<std::int32_t>(support.call(libsystem, "_poll", {pollfd, 1, wait ? 1ULL : 0ULL}));
                if (status > 0) return true; // read/write also determines EOF or the actual error
                if (status == 0) { retry = wait; break; }
                if (!interrupted(wait)) break;
            }
            return false;
        };
        if (!operation.write) {
            std::optional<GuestBlock> buffer;
            std::uint64_t consumed{};
            while (consumed < operation.length && ready(!consumed)) {
                const auto want = std::min<std::uint64_t>(chunk, operation.length - consumed);
                if (!buffer) buffer.emplace(support, static_cast<std::size_t>(want), false);
                const auto count = static_cast<std::int64_t>(support.call(libsystem, "_read", {descriptor, *buffer, want}));
                if (count < 0) { if (interrupted(!consumed)) continue; break; }
                if (count == 0) break;
                consumed += static_cast<std::uint64_t>(count);
                buffers.append(support.call(libsystem, "_dispatch_data_create", {*buffer, static_cast<Address>(count), 0, 0}));
            }
        } else {
            GuestBlock pointer(support, 16);
            buffers.map = support.call(libsystem, "_dispatch_data_create_map", {operation.data, pointer, pointer + 8});
            const auto bytes = m.read64(pointer), size = m.read64(pointer + 8);
            auto& written = operation.written;
            while (written < size && ready(true)) {
                const auto count = static_cast<std::int64_t>(support.call(libsystem, "_write", {descriptor, bytes + written, size - written}));
                if (count < 0) { if (interrupted(true)) continue; break; }
                if (!count) { error = alchemy::libsystem::darwin::eio; break; }
                written += static_cast<std::uint64_t>(count);
            }
            if (!retry && written < size)
                buffers.data = support.call(libsystem, "_dispatch_data_create_subrange", {operation.data, written, size - written});
        }
        return (flags & 2) != 0;
    };
    channels->oneshot_entry = support.process.install_function("___alchemy_completion_dispatch_io_oneshot", [&support, channels, submit, global_queue, perform_oneshot](CpuState& s, GuestMemory& m) {
        const auto id = s.x[0];
        Operation operation;
        {
            std::lock_guard lock(channels->mutex);
            operation = channels->operations.at(id);
        }
        IOFailure failure;
        IOBuffers buffers{support};
        bool retry{}, duplex{};
        failure.attempt([&] { duplex = perform_oneshot(operation, buffers, m, retry); });
        const bool aborted = static_cast<bool>(failure.first);
        if (aborted) retry = false;
        Address next{};
        std::vector<std::pair<Address, Address>> completions;
        {
            std::lock_guard lock(channels->mutex);
            auto& record = channels->operations.at(id);
            auto& io = channels->outstanding.at(operation.descriptor);
            auto& pending = io.pending;
            if (retry) {
                record.written = operation.written;
                // A full-duplex stream may need a write to unblock a read,
                // or vice versa. A regular file always polls ready. Keep FIFO
                // order within each direction when yielding the descriptor.
                if (duplex) {
                    const auto other = std::find_if(pending.begin(), pending.end(), [&](Address candidate) {
                        return channels->operations.at(candidate).write != operation.write;
                    });
                    if (other != pending.end()) std::rotate(pending.begin(), other, other + 1);
                }
                next = pending.front();
            } else {
                if (aborted) {
                    // A guest exception cannot be delivered as a Darwin
                    // errno. Drop only this operation from the ordered batch.
                    std::erase_if(io.completions, [id](const auto& entry) { return entry.second == id; });
                    channels->operations.erase(id);
                } else {
                    record.data = std::exchange(buffers.data, 0);
                    record.error = operation.error;
                }
                if (pending.size() > 1) {
                    pending.pop_front();
                    next = pending.front();
                } else if (io.completions.empty()) {
                    channels->outstanding.erase(operation.descriptor);
                } else {
                    // Keep the last id as owner while enqueuing the batch.
                    // A concurrent submit must not overtake these completions.
                    completions.swap(io.completions);
                }
            }
        }
        buffers.clear(failure);
        if (aborted) release_operation(support, operation, failure);
        else if (!retry) failure.attempt([&] { release_dispatch(support, operation.data); });
        if (!completions.empty()) {
            for (const auto& [target, completed] : completions) {
                if (support.process.requested_exit()) break;
                failure.attempt([&] { submit(target, channels->deliver_pair_entry, completed, false); });
            }
            std::lock_guard lock(channels->mutex);
            auto& pending = channels->outstanding.at(operation.descriptor).pending;
            pending.pop_front();
            if (pending.empty()) channels->outstanding.erase(operation.descriptor);
            else next = pending.front();
        }
        if (next && !support.process.requested_exit())
            failure.attempt([&] { submit(global_queue(), channels->oneshot_entry, next, false); });
        failure.rethrow();
        s.x[0] = 0;
    }, "alchemy.internal");
    for (const bool write : {false, true})
        support.function(libsystem, write ? "_dispatch_write" : "_dispatch_read", [&support, channels, submit, global_queue, write](CpuState& s, GuestMemory&) {
            if (!s.x[2] || !s.x[3] || (write && !s.x[1])) fail(write ? "dispatch_write with a NULL queue, data or handler" : "dispatch_read with a NULL queue or handler");
            Operation operation;
            operation.descriptor = static_cast<std::int32_t>(s.x[0]);
            operation.write = write;
            if (write) operation.data = s.x[1];
            else operation.length = s.x[1];
            operation.queue = s.x[2];
            operation.handler = s.x[3];
            Address id{};
            bool first{};
            admit_operation(support, operation, [&] {
                std::lock_guard lock(channels->mutex);
                id = channels->next++;
                auto& io = channels->outstanding[operation.descriptor];
                first = io.pending.empty();
                try {
                    channels->operations.emplace(id, operation);
                    io.pending.push_back(id);
                    io.completions.emplace_back(operation.queue, id);
                } catch (...) {
                    channels->operations.erase(id);
                    if (!io.pending.empty() && io.pending.back() == id) io.pending.pop_back();
                    if (io.pending.empty()) channels->outstanding.erase(operation.descriptor);
                    throw;
                }
            });
            if (first) submit(global_queue(), channels->oneshot_entry, id, false);
        });
    // void dispatch_io_close(dispatch_io_t, dispatch_io_close_flags_t)
    support.function(libsystem, "_dispatch_io_close", [channels, maybe_cleanup](CpuState& s, GuestMemory&) {
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(s.x[0]);
            if (found == channels->objects.end()) fail("dispatch_io_close of an unknown channel");
            found->second.closed = true;
            if (s.x[1] & io_stop) found->second.stopped = true;
        }
        maybe_cleanup(s.x[0]);
    });
    support.function(libsystem, "_dispatch_io_get_descriptor", [&support, channels, open_path](CpuState& s, GuestMemory&) {
        const auto thread = support.process.current_thread()->identity;
        bool request_open{};
        {
            std::lock_guard lock(channels->mutex);
            const auto found = channels->objects.find(s.x[0]);
            if (found == channels->objects.end()) fail("dispatch_io_get_descriptor of an unknown channel");
            request_open = !found->second.closed && found->second.group->barrier && found->second.barrier_thread == thread;
        }
        if (request_open) open_path(s.x[0]);
        std::lock_guard lock(channels->mutex);
        const auto& channel = channels->objects.at(s.x[0]);
        s.x[0] = channel.closed || channel.setup_error ? UINT64_MAX : static_cast<Address>(channel.descriptor);
    });
}

} // namespace alchemy::gui::completion_kit
