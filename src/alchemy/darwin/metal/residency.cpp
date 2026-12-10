// Residency sets (MTLResidencySet, macOS 15) and Metal IO (MTLIO, macOS 13+)
// (owner: A5).
//
// Residency sets: Vulkan keeps every allocation of the device resident for
// its whole life, so what a residency set asks for always holds. The set is
// real bookkeeping: it keeps (retains) its allocations, answers their count
// and size, and the queue and command buffer calls that attach it check
// their arguments and need nothing more.
//
// Metal IO: real host-backed asynchronous asset streaming via MTLIOFileHandle,
// MTLIOCommandQueue, and MTLIOCommandBuffer. Uncompressed file reads execute
// on a bounded host worker pool in queue order (honouring serial queues and
// enqueueBarrier), writing into MTLBuffers (shared or private via staging),
// guest memory pointers (loadBytes:), and MTLTextures (replace_region), with
// MTLEvent/MTLSharedEvent wait & signal synchronization and completed handlers.
#include "alchemy/darwin/metal/bridge.hpp"

#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/process.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace alchemy::metal::bridge {
namespace {

// MTLIOError (MTLIOCommandQueue.h): MTLIOErrorURLInvalid = 1, MTLIOErrorInternal = 2.
constexpr std::int64_t io_error_url_invalid = 1;
constexpr std::int64_t io_error_internal = 2;

// MTLIOStatus (MTLIOCommandBuffer.h).
constexpr std::int64_t io_status_pending = 0;
constexpr std::int64_t io_status_cancelled = 1;
constexpr std::int64_t io_status_error = 2;
constexpr std::int64_t io_status_complete = 3;

// ---- Residency sets --------------------------------------------------------------------

// The allocations are Held::owned (+1 each, released by -dealloc).
struct ResidencySetState final : Held {
    Address device{};
    std::uint64_t committed_size{};
};

std::shared_ptr<ResidencySetState> residency_set(Address object) { return state<ResidencySetState>(object, "MTLResidencySet"); }

// The objects of an id array pointer and count; nil elements are errors.
std::vector<Address> objects_at(GuestMemory& memory, Address pointer, std::uint64_t count) {
    if (count && !pointer) throw std::runtime_error("Alchemy Metal: null object array");
    std::vector<Address> result;
    result.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto object = memory.read64(pointer + 8 * i);
        if (!object) throw std::runtime_error("Alchemy Metal: nil element in an MTLAllocation or MTLResidencySet array");
        result.push_back(object);
    }
    return result;
}

void add(ResidencySetState& set, const std::vector<Address>& allocations) {
    for (const auto allocation : allocations) {
        {
            std::lock_guard lock(set.mutex);
            if (std::find(set.owned.begin(), set.owned.end(), allocation) != set.owned.end()) continue;
            set.owned.push_back(allocation);
        }
        runtime().retain(allocation);
    }
}

void remove(ResidencySetState& set, const std::vector<Address>& allocations) {
    std::vector<Address> released;
    {
        std::lock_guard lock(set.mutex);
        for (const auto allocation : allocations) {
            const auto found = std::find(set.owned.begin(), set.owned.end(), allocation);
            if (found == set.owned.end()) continue;
            set.owned.erase(found);
            released.push_back(allocation);
        }
    }
    for (const auto allocation : released) runtime().release(allocation);
}

std::vector<Address> snapshot(ResidencySetState& set) {
    std::lock_guard lock(set.mutex);
    return set.owned;
}

// ---- Metal IO (MTLIOFileHandle / MTLIOCommandQueue / MTLIOCommandBuffer) ---------------

class IOPool {
public:
    ~IOPool() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_)
            if (w.joinable()) w.join();
    }

    void post(std::function<void()> task) {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        if (workers_.empty()) {
            workers_.reserve(2);
            for (int i = 0; i < 2; ++i) workers_.emplace_back([this] { run(); });
        }
        queue_.push_back(std::move(task));
        cv_.notify_one();
    }

private:
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (stopping_) return;
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            try {
                task();
            } catch (...) {
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool stopping_{};
};

IOPool& io_pool() {
    static IOPool pool;
    return pool;
}

struct IOFileHandleState final : Held {
    Address device{};
    std::filesystem::path path;
    std::uint64_t file_size{};
};

struct IOCommandBufferCore;

struct IOQueueCore {
    bool serial{};
    std::mutex mutex;
    // Buffers that must complete before the next committed buffer begins
    // (for serial queues, the previous buffer; for concurrent queues, all
    // buffers committed prior to the most recent enqueueBarrier).
    std::vector<std::shared_ptr<IOCommandBufferCore>> pending_before_barrier;
    std::vector<std::shared_ptr<IOCommandBufferCore>> current_wave;
};

struct IOQueueState final : Held {
    Address device{};
    std::shared_ptr<IOQueueCore> core = std::make_shared<IOQueueCore>();
};

struct LoadBytesOp {
    Address pointer{};
    std::uint64_t size{};
    std::filesystem::path path;
    std::uint64_t source_offset{};
};

struct LoadBufferOp {
    std::shared_ptr<Buffer> buffer;
    std::uint64_t offset{};
    std::uint64_t size{};
    std::filesystem::path path;
    std::uint64_t source_offset{};
};

struct LoadTextureOp {
    std::shared_ptr<Texture> texture;
    std::uint32_t slice{};
    std::uint32_t level{};
    Region region;
    std::uint64_t bytes_per_row{};
    std::uint64_t bytes_per_image{};
    std::filesystem::path path;
    std::uint64_t source_offset{};
};

struct WaitEventOp {
    std::shared_ptr<Event> event;
    std::uint64_t value{};
};

struct SignalEventOp {
    std::shared_ptr<Event> event;
    std::uint64_t value{};
};

struct CopyStatusOp {
    std::shared_ptr<Buffer> buffer;
    std::uint64_t offset{};
};

using IOOp = std::variant<LoadBytesOp, LoadBufferOp, LoadTextureOp, WaitEventOp, SignalEventOp, CopyStatusOp>;

struct IOCommandBufferCore {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<std::int64_t> status{io_status_pending};
    std::atomic<bool> cancel_requested{false};
    bool committed{};
    bool finished{};
    std::string error_message;
    std::int64_t error_code{io_error_internal};

    std::vector<IOOp> ops;
    std::vector<std::shared_ptr<IOCommandBufferCore>> dependencies;

    bool wait(std::uint64_t timeout_ns) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, std::chrono::nanoseconds(timeout_ns), [this] { return finished; });
    }
};

struct IOCommandBufferState final : Held {
    Address device{};
    Address queue{};
    std::shared_ptr<IOQueueCore> queue_core;
    std::shared_ptr<IOCommandBufferCore> core = std::make_shared<IOCommandBufferCore>();
    std::vector<Address> completed_handlers;
    std::vector<Address> signaled_events;
    bool retained_references{true};
};

bool read_file_slice(const std::filesystem::path& path, std::uint64_t offset, std::uint64_t size,
                     std::vector<std::uint8_t>& out, std::string& error) {
    out.resize(static_cast<std::size_t>(size));
    if (size == 0) return true;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "failed to open MTLIO file: " + path.string();
        return false;
    }
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file) {
        error = "failed to seek in MTLIO file: " + path.string();
        return false;
    }
    file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
    if (static_cast<std::uint64_t>(file.gcount()) != size) {
        error = "short read from MTLIO file: " + path.string();
        return false;
    }
    return true;
}

void execute_io_buffer(const std::shared_ptr<IOCommandBufferCore>& core) {
    // Wait for barrier/serial predecessors first.
    for (const auto& dep : core->dependencies) {
        while (!dep->wait(10'000'000)) {
            if (core->cancel_requested.load()) break;
        }
    }

    std::int64_t final_status = io_status_complete;
    std::string err;

    if (core->cancel_requested.load()) {
        final_status = io_status_cancelled;
    } else {
        for (const auto& op : core->ops) {
            if (core->cancel_requested.load()) {
                final_status = io_status_cancelled;
                break;
            }
            if (const auto* wait_op = std::get_if<WaitEventOp>(&op)) {
                while (!wait_op->event->wait(wait_op->value, 10'000'000)) {
                    if (core->cancel_requested.load()) {
                        final_status = io_status_cancelled;
                        break;
                    }
                }
                if (final_status != io_status_complete) break;
            } else if (const auto* bytes_op = std::get_if<LoadBytesOp>(&op)) {
                std::vector<std::uint8_t> data;
                if (!read_file_slice(bytes_op->path, bytes_op->source_offset, bytes_op->size, data, err)) {
                    final_status = io_status_error;
                    break;
                }
                if (bytes_op->size && !bytes_op->pointer) {
                    err = "MTLIO loadBytes: destination pointer is null";
                    final_status = io_status_error;
                    break;
                }
                if (bytes_op->size) {
                    try {
                        runtime().process.main_engine().write_bytes(bytes_op->pointer, data);
                    } catch (const std::exception& e) {
                        err = e.what();
                        final_status = io_status_error;
                        break;
                    }
                }
            } else if (const auto* buf_op = std::get_if<LoadBufferOp>(&op)) {
                std::vector<std::uint8_t> data;
                if (!read_file_slice(buf_op->path, buf_op->source_offset, buf_op->size, data, err)) {
                    final_status = io_status_error;
                    break;
                }
                try {
                    if (buf_op->size) buf_op->buffer->write(buf_op->offset, data);
                } catch (const std::exception& e) {
                    err = e.what();
                    final_status = io_status_error;
                    break;
                }
            } else if (const auto* tex_op = std::get_if<LoadTextureOp>(&op)) {
                const std::uint64_t total_size =
                    tex_op->texture->copy_size(tex_op->bytes_per_row, tex_op->bytes_per_image, tex_op->region);
                std::vector<std::uint8_t> data;
                if (!read_file_slice(tex_op->path, tex_op->source_offset, total_size, data, err)) {
                    final_status = io_status_error;
                    break;
                }
                try {
                    tex_op->texture->replace_region(tex_op->region, tex_op->level, tex_op->slice, data,
                                                    tex_op->bytes_per_row, tex_op->bytes_per_image);
                } catch (const std::exception& e) {
                    err = e.what();
                    final_status = io_status_error;
                    break;
                }
            } else if (const auto* sig_op = std::get_if<SignalEventOp>(&op)) {
                try {
                    sig_op->event->signal(sig_op->value);
                } catch (const std::exception& e) {
                    err = e.what();
                    final_status = io_status_error;
                    break;
                }
            } else if (const auto* status_op = std::get_if<CopyStatusOp>(&op)) {
                const std::uint32_t value = static_cast<std::uint32_t>(final_status);
                const auto bytes = std::span(reinterpret_cast<const std::uint8_t*>(&value), sizeof(value));
                try {
                    status_op->buffer->write(status_op->offset, bytes);
                } catch (const std::exception& e) {
                    err = e.what();
                    final_status = io_status_error;
                    break;
                }
            }
        }
    }

    {
        std::lock_guard lock(core->mutex);
        core->status.store(final_status);
        if (!err.empty()) core->error_message = std::move(err);
        core->finished = true;
    }
    core->cv.notify_all();
}

} // namespace

void install_residency_and_io(Runtime& r) {
    const auto device = r.objc.find_class("AlchemyMTLDevice");
    const auto queue = r.objc.find_class("AlchemyMTLCommandQueue");
    const auto command_buffer = r.objc.find_class("AlchemyMTLCommandBuffer");
    if (!device || !queue || !command_buffer)
        throw std::runtime_error("Alchemy Metal: install_residency_and_io before the device, queue and command buffer classes");

    const auto set_class = r.define_class("AlchemyMTLResidencySet", "NSObject", false);
    r.objc.add_native_protocol(set_class, "MTLResidencySet");
    install_label(set_class);
    r.install_dealloc(set_class);
    r.method(set_class, "device", [](CpuState& s, GuestMemory&) { s.x[0] = residency_set(s.x[0])->device; });
    r.method(set_class, "addAllocation:", [](CpuState& s, GuestMemory&) {
        if (!s.x[2]) throw std::runtime_error("Alchemy Metal: -[MTLResidencySet addAllocation:] with nil");
        add(*residency_set(s.x[0]), {s.x[2]});
    }, false, "v@:@");
    r.method(set_class, "addAllocations:count:", [](CpuState& s, GuestMemory& m) {
        add(*residency_set(s.x[0]), objects_at(m, s.x[2], s.x[3]));
    }, false, "v@:^@Q");
    r.method(set_class, "removeAllocation:", [](CpuState& s, GuestMemory&) {
        remove(*residency_set(s.x[0]), {s.x[2]});
    }, false, "v@:@");
    r.method(set_class, "removeAllocations:count:", [](CpuState& s, GuestMemory& m) {
        remove(*residency_set(s.x[0]), objects_at(m, s.x[2], s.x[3]));
    }, false, "v@:^@Q");
    r.method(set_class, "removeAllAllocations", [](CpuState& s, GuestMemory&) {
        const auto set = residency_set(s.x[0]);
        remove(*set, snapshot(*set));
    }, false, "v@:");
    r.method(set_class, "containsAllocation:", [](CpuState& s, GuestMemory&) {
        const auto set = residency_set(s.x[0]);
        std::lock_guard lock(set->mutex);
        s.x[0] = std::find(set->owned.begin(), set->owned.end(), s.x[2]) != set->owned.end();
    }, false, "B@:@");
    r.method(set_class, "allocationCount", [](CpuState& s, GuestMemory&) {
        const auto set = residency_set(s.x[0]);
        std::lock_guard lock(set->mutex);
        s.x[0] = set->owned.size();
    }, false, "Q@:");
    r.method(set_class, "allAllocations", [&r](CpuState& s, GuestMemory&) {
        s.x[0] = r.autorelease(r.cf.array(snapshot(*residency_set(s.x[0]))));
    }, false, "@@:");
    // allocatedSize: the memory of the allocations as of the last commit.
    r.method(set_class, "allocatedSize", [](CpuState& s, GuestMemory&) {
        const auto set = residency_set(s.x[0]);
        std::lock_guard lock(set->mutex);
        s.x[0] = set->committed_size;
    }, false, "Q@:");
    r.method(set_class, "commit", [&r](CpuState& s, GuestMemory&) {
        const auto set = residency_set(s.x[0]);
        std::uint64_t size = 0;
        for (const auto allocation : snapshot(*set)) size += r.objc.send(allocation, "allocatedSize").x0;
        std::lock_guard lock(set->mutex);
        set->committed_size = size;
    }, false, "v@:");
    // Everything is resident already: residency requests have nothing to do.
    for (const auto selector : {"requestResidency", "endResidency"})
        r.method(set_class, selector, [](CpuState& s, GuestMemory&) { static_cast<void>(residency_set(s.x[0])); }, false, "v@:");

    // -[MTLDevice newResidencySetWithDescriptor:error:] (+1); the descriptor
    // class is in the descriptor table (metal_descriptors.cpp).
    r.method(device, "newResidencySetWithDescriptor:error:", [&r, set_class](CpuState& s, GuestMemory&) {
        auto value = std::make_shared<ResidencySetState>();
        value->device = s.x[0];
        if (s.x[2])
            if (const auto label = descriptor_object(s.x[2], "label")) value->label = r.objc.send(label, "copy").x0;
        s.x[0] = r.create(set_class, std::move(value));
    }, false, "@@:@^@");

    // Attaching sets to a queue or a command buffer: checked, nothing else to do.
    const auto check_one = [](CpuState& s, GuestMemory&) { static_cast<void>(residency_set(s.x[2])); };
    const auto check_many = [](CpuState& s, GuestMemory& m) {
        for (const auto set : objects_at(m, s.x[2], s.x[3])) static_cast<void>(residency_set(set));
    };
    for (const auto selector : {"addResidencySet:", "removeResidencySet:"}) r.method(queue, selector, check_one, false, "v@:@");
    for (const auto selector : {"addResidencySets:count:", "removeResidencySets:count:"})
        r.method(queue, selector, check_many, false, "v@:^@Q");
    r.method(command_buffer, "useResidencySet:", check_one, false, "v@:@");
    r.method(command_buffer, "useResidencySets:count:", check_many, false, "v@:^@Q");

    // ---- Metal IO classes -----------------------------------------------------------------
    const auto io_handle_class = r.define_class("AlchemyMTLIOFileHandle", "NSObject", false);
    r.objc.add_native_protocol(io_handle_class, "MTLIOFileHandle");
    install_label(io_handle_class);
    r.install_dealloc(io_handle_class);

    const auto io_queue_class = r.define_class("AlchemyMTLIOCommandQueue", "NSObject", false);
    r.objc.add_native_protocol(io_queue_class, "MTLIOCommandQueue");
    install_label(io_queue_class);
    r.install_dealloc(io_queue_class);

    const auto io_cb_class = r.define_class("AlchemyMTLIOCommandBuffer", "NSObject", false);
    r.objc.add_native_protocol(io_cb_class, "MTLIOCommandBuffer");
    install_label(io_cb_class);
    r.install_dealloc(io_cb_class);

    const auto make_io_cb = [&r, io_cb_class](IOQueueState& q, Address queue_obj, bool retained) -> Address {
        auto cb = std::make_shared<IOCommandBufferState>();
        cb->device = q.device;
        cb->queue = queue_obj;
        cb->queue_core = q.core;
        cb->retained_references = retained;
        if (retained) cb->keep(r.retain(queue_obj));
        return r.autorelease(r.create(io_cb_class, std::move(cb)));
    };

    r.method(io_queue_class, "device", [](CpuState& s, GuestMemory&) {
        s.x[0] = state<IOQueueState>(s.x[0], "MTLIOCommandQueue")->device;
    }, false, "@@:");
    r.method(io_queue_class, "commandBuffer", [make_io_cb](CpuState& s, GuestMemory&) {
        s.x[0] = make_io_cb(*state<IOQueueState>(s.x[0], "MTLIOCommandQueue"), s.x[0], true);
    }, false, "@@:");
    r.method(io_queue_class, "commandBufferWithUnretainedReferences", [make_io_cb](CpuState& s, GuestMemory&) {
        s.x[0] = make_io_cb(*state<IOQueueState>(s.x[0], "MTLIOCommandQueue"), s.x[0], false);
    }, false, "@@:");
    r.method(io_queue_class, "enqueueBarrier", [](CpuState& s, GuestMemory&) {
        const auto q = state<IOQueueState>(s.x[0], "MTLIOCommandQueue");
        std::lock_guard lock(q->core->mutex);
        q->core->pending_before_barrier = q->core->current_wave;
        q->core->current_wave.clear();
    }, false, "v@:");

    // MTLIOCommandBuffer methods.
    const auto io_cb = [](Address object) { return state<IOCommandBufferState>(object, "MTLIOCommandBuffer"); };
    r.method(io_cb_class, "status", [io_cb](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(io_cb(s.x[0])->core->status.load());
    }, false, "q@:");
    r.method(io_cb_class, "error", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        std::lock_guard lock(cb->core->mutex);
        if (cb->core->status.load() != io_status_error) { s.x[0] = 0; return; }
        s.x[0] = r.error("MTLIOErrorDomain", cb->core->error_code, cb->core->error_message);
    }, false, "@@:");
    r.method(io_cb_class, "enqueue", [io_cb](CpuState& s, GuestMemory&) {
        static_cast<void>(io_cb(s.x[0]));
    }, false, "v@:");
    r.method(io_cb_class, "addBarrier", [io_cb](CpuState& s, GuestMemory&) {
        // Commands inside one MTLIOCommandBuffer execute strictly in recorded order.
        static_cast<void>(io_cb(s.x[0]));
    }, false, "v@:");
    r.method(io_cb_class, "pushDebugGroup:", [io_cb](CpuState& s, GuestMemory&) {
        static_cast<void>(io_cb(s.x[0]));
    }, false, "v@:@");
    r.method(io_cb_class, "popDebugGroup", [io_cb](CpuState& s, GuestMemory&) {
        static_cast<void>(io_cb(s.x[0]));
    }, false, "v@:");
    r.method(io_cb_class, "tryCancel", [io_cb](CpuState& s, GuestMemory&) {
        io_cb(s.x[0])->core->cancel_requested.store(true);
    }, false, "v@:");
    r.method(io_cb_class, "addCompletedHandler:", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        if (cb->core->committed) throw std::runtime_error("Alchemy Metal: MTLIOCommandBuffer addCompletedHandler: after commit");
        if (s.x[2]) cb->completed_handlers.push_back(r.copy_block(s.x[2]));
    }, false, "v@:@?");
    r.method(io_cb_class, "loadBytes:size:sourceHandle:sourceHandleOffset:", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        const auto handle = state<IOFileHandleState>(s.x[4], "MTLIOFileHandle");
        if (cb->retained_references) cb->keep(r.retain(s.x[4]));
        cb->core->ops.push_back(LoadBytesOp{s.x[2], s.x[3], handle->path, s.x[5]});
    }, false, "v@:^vQ@Q");
    r.method(io_cb_class, "loadBuffer:offset:size:sourceHandle:sourceHandleOffset:", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        const auto buf = buffer_of_object(s.x[2]);
        const auto handle = state<IOFileHandleState>(s.x[5], "MTLIOFileHandle");
        if (!buf) throw std::runtime_error("Alchemy Metal: MTLIO loadBuffer: with nil buffer");
        if (cb->retained_references) {
            cb->keep(r.retain(s.x[2]));
            cb->keep(r.retain(s.x[5]));
        }
        cb->core->ops.push_back(LoadBufferOp{buf, s.x[3], s.x[4], handle->path, s.x[6]});
    }, false, "v@:@QQ@Q");
    r.method(io_cb_class, "loadTexture:slice:level:size:sourceBytesPerRow:sourceBytesPerImage:destinationOrigin:sourceHandle:sourceHandleOffset:",
        [&r, io_cb](CpuState& s, GuestMemory& m) {
            const auto cb = io_cb(s.x[0]);
            const auto tex = texture_of_object_ptr(s.x[2]);
            if (!tex) throw std::runtime_error("Alchemy Metal: MTLIO loadTexture: with nil texture");
            const auto slice = static_cast<std::uint32_t>(s.x[3]);
            const auto level = static_cast<std::uint32_t>(s.x[4]);
            const auto size = read_size(m, s.x[5]);
            const auto bytes_per_row = s.x[6];
            const auto bytes_per_image = s.x[7];
            const auto origin = read_size(m, m.read64(s.sp));
            const auto handle_obj = m.read64(s.sp + 8);
            const auto source_offset = m.read64(s.sp + 16);
            const auto handle = state<IOFileHandleState>(handle_obj, "MTLIOFileHandle");
            if (cb->retained_references) {
                cb->keep(r.retain(s.x[2]));
                cb->keep(r.retain(handle_obj));
            }
            cb->core->ops.push_back(LoadTextureOp{
                tex, slice, level, {origin[0], origin[1], origin[2], size[0], size[1], size[2]},
                bytes_per_row, bytes_per_image, handle->path, source_offset});
        }, false, "v@:@QQ{MTLSize=QQQ}QQ{MTLOrigin=QQQ}@Q");
    r.method(io_cb_class, "copyStatusToBuffer:offset:", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        const auto buf = buffer_of_object(s.x[2]);
        if (!buf) throw std::runtime_error("Alchemy Metal: MTLIO copyStatusToBuffer: with nil buffer");
        if (cb->retained_references) cb->keep(r.retain(s.x[2]));
        cb->core->ops.push_back(CopyStatusOp{buf, s.x[3]});
    }, false, "v@:@Q");
    r.method(io_cb_class, "waitForEvent:value:", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        const auto ev = event_of(s.x[2]);
        if (cb->retained_references) cb->keep(r.retain(s.x[2]));
        cb->core->ops.push_back(WaitEventOp{ev, s.x[3]});
    }, false, "v@:@Q");
    r.method(io_cb_class, "signalEvent:value:", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        const auto ev = event_of(s.x[2]);
        if (cb->retained_references) cb->keep(r.retain(s.x[2]));
        if (std::find(cb->signaled_events.begin(), cb->signaled_events.end(), s.x[2]) == cb->signaled_events.end()) {
            cb->signaled_events.push_back(r.retain(s.x[2]));
        }
        cb->core->ops.push_back(SignalEventOp{ev, s.x[3]});
    }, false, "v@:@Q");
    r.method(io_cb_class, "commit", [&r, io_cb](CpuState& s, GuestMemory&) {
        const auto self = s.x[0];
        const auto cb = io_cb(self);
        if (cb->core->committed) throw std::runtime_error("Alchemy Metal: MTLIOCommandBuffer committed twice");
        cb->core->committed = true;

        {
            std::lock_guard lock(cb->queue_core->mutex);
            if (cb->queue_core->serial) {
                cb->core->dependencies = cb->queue_core->current_wave;
                cb->queue_core->current_wave = {cb->core};
            } else {
                cb->core->dependencies = cb->queue_core->pending_before_barrier;
                cb->queue_core->current_wave.push_back(cb->core);
            }
        }

        const auto retained_self = r.retain(self);
        auto core = cb->core;
        auto handlers = std::move(cb->completed_handlers);
        cb->completed_handlers.clear();
        auto events = std::move(cb->signaled_events);
        cb->signaled_events.clear();

        io_pool().post([retained_self, core = std::move(core), handlers = std::move(handlers), events = std::move(events)]() mutable {
            execute_io_buffer(core);
            run_on_completion_thread([retained_self, handlers = std::move(handlers), events = std::move(events)] {
                auto& rt = runtime();
                for (const auto block : handlers) rt.invoke_block(block, {retained_self}, true);
                for (const auto ev : events) {
                    check_listeners(ev);
                    rt.release(ev);
                }
                rt.release(retained_self);
            });
        });
    }, false, "v@:");
    r.method(io_cb_class, "waitUntilCompleted", [io_cb](CpuState& s, GuestMemory&) {
        const auto cb = io_cb(s.x[0]);
        if (!cb->core->committed) throw std::runtime_error("Alchemy Metal: MTLIOCommandBuffer waitUntilCompleted before commit");
        const auto core = cb->core;
        wait_for([core](std::uint64_t timeout_ns) { return core->wait(timeout_ns); }, "MTLIO waitUntilCompleted");
    }, false, "v@:");

    // ---- MTLDevice factories for Metal IO -------------------------------------------------
    r.method(device, "newIOCommandQueueWithDescriptor:error:", [&r, io_queue_class](CpuState& s, GuestMemory& m) {
        const auto desc = s.x[2];
        const auto err_out = s.x[3];
        if (!desc) {
            r.set_error(m, err_out, "MTLIOErrorDomain", io_error_internal, "MTLIOCommandQueueDescriptor is nil");
            s.x[0] = 0;
            return;
        }
        auto q = std::make_shared<IOQueueState>();
        q->device = s.x[0];
        // MTLIOCommandQueueTypeConcurrent = 0, MTLIOCommandQueueTypeSerial = 1.
        q->core->serial = descriptor_u64(desc, "type") == 1;
        s.x[0] = r.create(io_queue_class, std::move(q));
    }, false, "@@:@^@");

    const auto open_io_handle = [&r, io_handle_class](CpuState& s, GuestMemory& m) {
        const auto url = s.x[2];
        const auto err_out = s.x[3];
        const auto path = host_path_from_url(url);
        if (path.empty()) {
            r.set_error(m, err_out, "MTLIOErrorDomain", io_error_url_invalid, "MTLIO file URL is nil or has no file path");
            s.x[0] = 0;
            return;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)) {
            r.set_error(m, err_out, "MTLIOErrorDomain", io_error_internal, "MTLIO file not found: " + path.string());
            s.x[0] = 0;
            return;
        }
        std::ifstream probe(path, std::ios::binary);
        if (!probe) {
            r.set_error(m, err_out, "MTLIOErrorDomain", io_error_internal, "MTLIO file cannot be opened: " + path.string());
            s.x[0] = 0;
            return;
        }
        auto h = std::make_shared<IOFileHandleState>();
        h->device = s.x[0];
        h->path = path;
        h->file_size = static_cast<std::uint64_t>(std::filesystem::file_size(path, ec));
        s.x[0] = r.create(io_handle_class, std::move(h));
    };
    r.method(device, "newIOHandleWithURL:error:", open_io_handle, false, "@@:@^@");
    r.method(device, "newIOFileHandleWithURL:error:", open_io_handle, false, "@@:@^@");

    // Compressed Apple-chunked MTLIO handles (Zlib/LZFSE/LZ4/LZMA/LZBitmap) fail honestly
    // so callers fall back to uncompressed streaming or CPU decompression.
    for (const auto* selector : {"newIOHandleWithURL:compressionMethod:error:",
                                 "newIOFileHandleWithURL:compressionMethod:error:"}) {
        r.method(device, selector, [&r](CpuState& s, GuestMemory& m) {
            r.set_error(m, s.x[4], "MTLIOErrorDomain", io_error_internal,
                        "compressed MTLIO file handles are not supported by Alchemy's Metal on Vulkan");
            s.x[0] = 0;
        }, false, "@@:@q^@");
    }
}

} // namespace alchemy::metal::bridge
