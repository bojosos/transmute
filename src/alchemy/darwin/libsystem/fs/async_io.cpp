#include "alchemy/darwin/libsystem/services_impl.hpp"

#include <deque>

namespace alchemy {

// Darwin's LP64 aiocb is an input record. The address, not the contents,
// identifies a request until its one successful retrieval by aio_return.
// One worker per process (started on demand) orders writes and fsync. Only
// the worker touches file data, never a descriptor looked up again by number.
struct DarwinServices::Impl::AsyncIO {
    using Address = std::uint64_t;
    enum class Kind { read, write, sync };
    static constexpr std::uint32_t again = 35, in_progress = 36, canceled = 89;
    struct Notification {
        std::uint32_t signal{};
        std::weak_ptr<NetworkQueue> events;
        Address user{};
        bool event{};
    };
    struct Batch {
        std::size_t remaining{};
        std::uint32_t signal{};
    };
    struct Request {
        std::shared_ptr<File> file;
        Kind kind;
        Address cb{}, offset{}, buffer{}, length{};
        Address result{};
        Notification notify;
        std::shared_ptr<Batch> batch;
        std::uint32_t error{in_progress};
        bool running{};
    };
    using Entry = std::shared_ptr<Request>;

    explicit AsyncIO(Impl& services) : owner(services) {}
    ~AsyncIO() {
        {
            std::lock_guard lock(gate);
            stopping = true;
        }
        changed.notify_all();
        if (worker.joinable()) worker.join();
    }

    Impl& owner;
    std::mutex gate;
    std::condition_variable changed;
    std::map<Address, Entry> requests;
    std::deque<Entry> queue;
    std::thread worker;
    bool stopping{};

    Notification notification(transmute::GuestMemory& memory, Address at) {
        Notification result;
        if (!at) return result;
        validate(memory, at, 32, false);
        const auto mode = memory.read32(at);
        const auto value = memory.read32(at + 4);
        if (mode == 1) { // SIGEV_SIGNAL
            if (!value || value >= 32 || value == 9 || value == 17) throw ServiceError{einval};
            result.signal = value;
        } else if (mode == 4) { // SIGEV_KEVENT
            if (!value || value >= 4096) throw ServiceError{einval};
            const auto target = owner.file(static_cast<int>(value));
            if (!target->queue) throw ServiceError{einval};
            result.events = target->queue;
            result.event = true;
            result.user = memory.read64(at + 8);
        } else if (mode) {
            throw ServiceError{einval}; // Darwin does not support SIGEV_THREAD
        }
        return result;
    }

    // Called with gate held, including cancellation. Publish pending signals
    // before notifying waiters, without invoking guest code on the I/O thread.
    void finish(Request& item, std::uint32_t error, Address result) {
        item.running = false;
        item.result = result;
        item.error = error;
        auto signal = item.notify.signal;
        if (item.batch && --item.batch->remaining == 0) signal = item.batch->signal;
        if (signal) {
            std::lock_guard lock(owner.mutex);
            if (owner.signal_actions[signal].handler != 1) {
                owner.process_pending |= 1U << (signal - 1);
                owner.signal_handled.notify_all();
            }
        }
        changed.notify_all();
    }

    void deliver_signals() {
        if (!owner.deliver_pending_signals || owner.overlay) return;
        const auto identity = owner.context.current_thread()->identity;
        std::uint32_t mask;
        {
            std::lock_guard lock(owner.mutex);
            if (!owner.process_pending) return;
            mask = owner.signal_masks[identity];
        }
        static_cast<void>(owner.deliver_pending_signals(mask));
    }

    Address execute(const Request& request) {
        if (request.kind != Kind::sync)
            return owner.positioned_io(owner.context.main_engine(), request.file, request.buffer,
                                       request.length, request.offset, request.kind == Kind::write, true);
        std::lock_guard lock(request.file->mutex);
        if (request.file->closed) throw ServiceError{ebadf};
        if (const auto flushed = host::files::flush(request.file->native); !flushed)
            throw ServiceError{crt_failure(flushed.error())};
        return 0;
    }

    void run() {
        std::unique_lock lock(gate);
        for (;;) {
            changed.wait(lock, [&] { return stopping || !queue.empty(); });
            if (stopping) return;
            auto request = std::move(queue.front());
            queue.pop_front();
            request->running = true;
            lock.unlock();
            Address result = 0;
            std::uint32_t error = 0;
            try { result = execute(*request); }
            catch (const ServiceError& failure) { error = failure.value; }
            catch (const std::bad_alloc&) { error = enomem; }
            catch (const std::exception&) { error = efault; } // guest buffer unmapped after submission
            lock.lock();
            finish(*request, error, result);
        }
    }

    Entry prepare(transmute::GuestMemory& memory, Address cb, Kind kind) {
        if (owner.overlay) throw ServiceError{45}; // a fork-exec overlay cannot share the parent's queue
        validate(memory, cb, 80, false);
        auto item = std::make_shared<Request>();
        item->cb = cb;
        item->kind = kind;
        item->offset = memory.read64(cb + 8);
        item->buffer = memory.read64(cb + 16);
        item->length = memory.read64(cb + 24);
        if (kind != Kind::sync && (!item->buffer || item->length > transfer_limit ||
            item->offset > INT64_MAX - item->length)) throw ServiceError{einval};
        item->notify = notification(memory, cb + 40);
        // Holding gate across the lookup pairs with close/dup2 removing the
        // descriptor under the table lock and draining it after releasing it.
        item->file = owner.file(static_cast<int>(memory.read32(cb)));
        const auto& file = *item->file;
        if (file.closed || (kind == Kind::read ? !file.readable : !file.writable)) throw ServiceError{ebadf};
        if (file.directory) throw ServiceError{eisdir};
        if (file.standard >= 0 || file.pipe || file.socket || file.queue || file.random_device || !file.native)
            throw ServiceError{29}; // ESPIPE
        return item;
    }

    // Validate a list and publish it under the same lock. No member of a
    // rejected list can start running or shadow a previously submitted cb.
    void enqueue(std::span<const Entry> entries) {
        if (entries.empty()) return;
        // Closing the last alias of a kqueue discards uncollected events.
        std::erase_if(requests, [](const auto& pair) {
            const auto& item = *pair.second;
            return item.error != in_progress && item.notify.event && item.notify.events.expired();
        });
        if (entries.size() > aio_process_limit - requests.size()) throw ServiceError{again};
        if (!worker.joinable()) {
            try { worker = std::thread([this] { run(); }); }
            catch (const std::system_error&) { throw ServiceError{again}; }
        }
        const auto initial = queue.size();
        try {
            for (const auto& item : entries) {
                if (!requests.emplace(item->cb, item).second) throw ServiceError{einval};
                try { queue.push_back(item); }
                catch (...) { requests.erase(item->cb); throw; }
            }
        } catch (...) {
            while (queue.size() != initial) {
                requests.erase(queue.back()->cb);
                queue.pop_back();
            }
            throw;
        }
        changed.notify_all();
    }

    Address submit(transmute::GuestMemory& memory, Address cb, Kind kind) {
        std::lock_guard lock(gate);
        const auto item = prepare(memory, cb, kind);
        enqueue(std::span(&item, 1));
        return 0;
    }

    Address list_io(transmute::GuestMemory& memory, int mode, Address list, int count, Address event) {
        if ((mode != 1 && mode != 2) || count < 1 || static_cast<std::size_t>(count) > aio_list_limit)
            throw ServiceError{einval};
        validate(memory, list, static_cast<Address>(count) * 8, false);
        std::unique_lock lock(gate);
        // Darwin validates the supplied sigevent before submitting any work,
        // even in LIO_WAIT mode where the list notification is unused.
        const auto requested = notification(memory, event);
        const auto notify = mode == 1 ? requested : Notification{};
        std::vector<Entry> entries;
        for (int i = 0; i < count; ++i) {
            const auto cb = memory.read64(list + 8 * i);
            if (!cb) continue;
            validate(memory, cb, 80, false);
            const auto opcode = memory.read32(cb + 72);
            if (!opcode) continue;
            if (opcode > 2) throw ServiceError{einval};
            auto item = prepare(memory, cb, opcode == 1 ? Kind::read : Kind::write);
            if (mode == 1 && !item->notify.event) {
                item->notify = notify;
                item->notify.signal = 0; // one completion signal for the whole list
            }
            entries.push_back(std::move(item));
        }
        if (notify.signal && !entries.empty()) {
            const auto batch = std::make_shared<Batch>(Batch{entries.size(), notify.signal});
            for (const auto& item : entries) item->batch = batch;
        }
        enqueue(entries);
        if (mode == 2) {
            changed.wait(lock, [&] {
                return std::none_of(entries.begin(), entries.end(), [](const auto& r) { return r->error == in_progress; });
            });
            for (const auto& r : entries) if (r->error) throw ServiceError{eio};
        }
        return 0;
    }

    Address status(Address cb, bool consume) {
        deliver_signals();
        std::lock_guard lock(gate);
        const auto it = requests.find(cb);
        if (owner.overlay || it == requests.end()) throw ServiceError{einval};
        const auto error = it->second->error;
        if (!consume) return error;
        if (error == in_progress) throw ServiceError{in_progress};
        if (it->second->notify.event) throw ServiceError{einval}; // collected by kevent
        const auto result = it->second->result;
        requests.erase(it);
        if (error) throw ServiceError{error};
        return result;
    }

    Address cancel(const File& file, Address cb, std::unique_lock<std::mutex>& lock, bool closing) {
        if (cb) {
            const auto found = requests.find(cb);
            if (found == requests.end() || found->second->file.get() != &file) throw ServiceError{einval};
        }
        bool removed = false;
        Entry active;
        for (const auto& [address, item] : requests) {
            if ((cb && address != cb) || item->file.get() != &file || item->error != in_progress) continue;
            if (item->running) { active = item; continue; }
            finish(*item, canceled, UINT64_MAX);
            removed = true;
        }
        if (removed) {
            std::erase_if(queue, [](const auto& item) { return item->error == canceled; });
            changed.notify_all();
        }
        // close cannot return while a read can still change its caller's memory.
        if (closing && active) changed.wait(lock, [&] { return !active->running; });
        return active ? 4 : removed ? 2 : 1; // NOTCANCELED, CANCELED, ALLDONE
    }

    Address suspend(transmute::GuestMemory& memory, Address list, int count, Address timeout) {
        using Clock = std::chrono::steady_clock;
        if (owner.overlay || count < 1 || static_cast<std::size_t>(count) > aio_process_limit) throw ServiceError{einval};
        validate(memory, list, static_cast<Address>(count) * 8, false);
        std::optional<Clock::time_point> deadline;
        if (timeout) {
            validate(memory, timeout, 16, false);
            const auto seconds = memory.read64(timeout), nanos = memory.read64(timeout + 8);
            if (seconds > INT64_MAX || nanos >= 1000000000) throw ServiceError{einval};
            const auto now = Clock::now();
            const auto room = std::chrono::duration_cast<std::chrono::seconds>(Clock::time_point::max() - now).count();
            if (seconds < static_cast<Address>(room))
                deadline = now + std::chrono::seconds(seconds) + std::chrono::nanoseconds(nanos);
        }
        std::vector<Entry> watched;
        std::unique_lock lock(gate);
        for (int i = 0; i < count; ++i) {
            const auto cb = memory.read64(list + 8 * i);
            if (!cb) continue;
            const auto it = requests.find(cb);
            if (it != requests.end()) watched.push_back(it->second);
        }
        if (watched.empty()) throw ServiceError{einval};
        const auto ready = [&] {
            return std::any_of(watched.begin(), watched.end(), [](const auto& item) { return item->error != in_progress; });
        };
        if (!deadline) changed.wait(lock, ready);
        else if (!changed.wait_until(lock, *deadline, ready)) throw ServiceError{again};
        lock.unlock();
        deliver_signals();
        return 0;
    }
};

bool DarwinServices::Impl::take_async_event(const NetworkQueue& queue, NetworkQueue::Watch& event) {
    if (!async_io || overlay) return false;
    std::lock_guard lock(async_io->gate);
    for (auto it = async_io->requests.begin(); it != async_io->requests.end(); ++it) {
        const auto& request = *it->second;
        if (request.error == AsyncIO::in_progress || request.notify.events.lock().get() != &queue) continue;
        event.ident = request.cb;
        event.filter = -3; // EVFILT_AIO
        event.udata = request.notify.user;
        event.ext0 = request.error;
        event.ext1 = request.error ? UINT64_MAX : request.result;
        async_io->requests.erase(it);
        return true;
    }
    return false;
}

bool DarwinServices::Impl::has_async_requests() const {
    if (!async_io) return false;
    std::lock_guard lock(async_io->gate);
    return !async_io->requests.empty();
}

void DarwinServices::Impl::drain_async_io(const File& record) {
    if (!async_io) return;
    std::unique_lock lock(async_io->gate);
    async_io->cancel(record, 0, lock, true);
}

void DarwinServices::Impl::install_async_io() {
    async_io = std::make_shared<AsyncIO>(*this);
    install("_aio_read", [this](auto& s, auto& m) { return async_io->submit(m, s.x[0], AsyncIO::Kind::read); });
    install("_aio_write", [this](auto& s, auto& m) { return async_io->submit(m, s.x[0], AsyncIO::Kind::write); });
    install("_aio_fsync", [this](auto& s, auto& m) {
        const auto mode = static_cast<std::uint32_t>(s.x[0]);
        if (mode && mode != 0x80 && mode != 0x400000) throw ServiceError{einval}; // O_SYNC / O_DSYNC
        return async_io->submit(m, s.x[1], AsyncIO::Kind::sync);
    });
    install("_aio_error", [this](auto& s, auto&) { return async_io->status(s.x[0], false); });
    install("_aio_return", [this](auto& s, auto&) { return async_io->status(s.x[0], true); });
    install("_aio_cancel", [this](auto& s, auto& m) {
        if (overlay) throw ServiceError{45};
        const auto fd = static_cast<int>(s.x[0]);
        if (s.x[1]) {
            validate(m, s.x[1], 80, false);
            if (static_cast<int>(m.read32(s.x[1])) != fd) throw ServiceError{ebadf};
        }
        std::unique_lock lock(async_io->gate);
        return async_io->cancel(*file(fd), s.x[1], lock, false);
    });
    install("_aio_suspend", [this](auto& s, auto& m) {
        return async_io->suspend(m, s.x[0], static_cast<int>(s.x[1]), s.x[2]);
    });
    install("_lio_listio", [this](auto& s, auto& m) {
        return async_io->list_io(m, static_cast<int>(s.x[0]), s.x[1], static_cast<int>(s.x[2]), s.x[3]);
    });
}

} // namespace alchemy
