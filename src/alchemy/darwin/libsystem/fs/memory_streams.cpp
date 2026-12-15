#include "alchemy/darwin/libsystem/services_impl.hpp"

// Streams without a descriptor (StreamBackend, services_impl.hpp):
//   fmemopen(buf, size, mode)       a fixed buffer of size bytes (allocated and freed with the
//                                   stream when buf is NULL). "r" reads the size bytes, "w"
//                                   starts empty, "a" at the first NUL; "+" allows both. Unless
//                                   the mode has "b", the contents stay NUL-terminated when
//                                   there is room. Writes past the end are short (ENOSPC).
//   open_memstream(bufp, sizep)     a write stream into a malloc'd buffer that grows (through the
//   open_wmemstream(bufp, sizep)    guest's realloc, so the caller frees it); *bufp and *sizep
//                                   follow every write, seek, fflush and fclose. The wide form
//                                   stores wchar_t decoded with the stream's bound codec.
//   funopen(cookie, read, write, seek, close)  the guest's functions, called on the calling
//                                   thread with the cookie; fropen/fwopen are macros over it.
namespace alchemy {

namespace {

constexpr std::uint32_t enospc = 28, espipe = 29, eilseq = 92;

// A pushed-back wide character occupies its encoded width in the file.
std::uint64_t pushback_bytes(int c, DarwinLocaleServices::Encoding encoding) {
    if (c < 0) return 0;
    std::array<std::uint8_t, 4> bytes{};
    return DarwinLocaleServices::encode_bytes(encoding, static_cast<std::uint32_t>(c), bytes);
}

// Darwin accepts the NetBSD mode letters, GNU numeric sizes, and the BSD
// aliases. The environment limit applies only to automatic buffer selection.
struct BufferChoice { std::uint8_t mode; std::uint32_t size; };
BufferChoice buffer_choice(std::string_view spec) {
    constexpr BufferChoice direct{2, 1};
    if (spec.empty()) return direct;
    std::uint8_t mode = 0;
    switch (spec.front()) {
    case 'U': case 'u': case '0': return direct;
    case 'L': case 'l': mode = 1; spec.remove_prefix(1); break;
    case 'F': case 'f': case 'B': spec.remove_prefix(1); break;
    default: break;
    }
    constexpr std::uint64_t maximum = 1U << 24;
    std::uint64_t size = 0;
    while (!spec.empty() && spec.front() >= '0' && spec.front() <= '9') {
        size = std::min(maximum, size * 10 + static_cast<unsigned>(spec.front() - '0'));
        spec.remove_prefix(1);
    }
    if (spec.starts_with('K') || spec.starts_with('k')) { size *= 1024; spec.remove_prefix(1); }
    else if (spec.starts_with('M')) { size *= 1024 * 1024; spec.remove_prefix(1); }
    if (spec.starts_with('B')) spec.remove_prefix(1);
    if (!spec.empty()) return direct;
    return {mode, static_cast<std::uint32_t>(size ? std::min(maximum, size) : 1024)};
}

std::uint64_t seek_position(std::uint64_t base, std::int64_t offset) {
    if (base > static_cast<std::uint64_t>(INT64_MAX) || (offset > 0 && base > static_cast<std::uint64_t>(INT64_MAX - offset)))
        throw ServiceError{eoverflow};
    const auto target = static_cast<std::int64_t>(base) + offset;
    if (target < 0) throw ServiceError{einval};
    return static_cast<std::uint64_t>(target);
}

// The calling guest thread's errno (a callback's failure), or `fallback`.
std::uint32_t guest_errno(ProcessContext& context, std::uint32_t fallback) {
    const auto thread = context.current_thread();
    if (!thread || !thread->errno_address) return fallback;
    const auto value = context.calling_engine().read32(thread->errno_address);
    return value ? value : fallback;
}

std::uint64_t guest_call(ProcessContext& context, std::string_view name, std::initializer_list<std::uint64_t> arguments) {
    const auto found = context.resolve(system_library, name);
    if (!found) throw std::runtime_error("Darwin memory streams require " + std::string(name.substr(1)));
    return EngineAdapter(context.calling_engine()).call(found->address, std::span(arguments.begin(), arguments.size()));
}

class FixedBuffer final : public StreamBackend {
public:
    FixedBuffer(ProcessContext& context, std::uint64_t buffer, std::uint64_t capacity, bool owned, bool readable, bool writable,
                bool append, bool binary, std::uint64_t size)
        : context_(context), buffer_(buffer), capacity_(capacity), size_(size), owned_(owned), readable_(readable),
          writable_(writable), append_(append), binary_(binary) {
        if (append) position_ = size;
    }
    std::uint64_t read(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) override {
        if (!readable_) throw ServiceError{ebadf};
        const auto count = position_ >= size_ ? 0 : std::min(size, size_ - position_);
        if (count) memory.copy_bytes(address, buffer_ + position_, count);
        position_ += count;
        return count;
    }
    std::uint64_t write(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) override {
        if (!writable_) throw ServiceError{ebadf};
        if (append_) position_ = size_;
        if (!size) return 0;
        if (position_ >= capacity_) throw ServiceError{enospc};
        const auto count = std::min(size, capacity_ - position_);
        memory.copy_bytes(buffer_ + position_, address, count);
        position_ += count;
        size_ = std::max(size_, position_);
        if (!binary_ && size_ < capacity_) memory.write8(buffer_ + size_, 0);
        return count;
    }
    std::uint64_t seek(transmute::GuestMemory&, std::int64_t offset, int whence) override {
        const auto target = seek_position(whence == 0 ? 0 : whence == 1 ? position_ : size_, offset);
        if (target > capacity_) throw ServiceError{einval};
        position_ = target;
        return position_;
    }
    std::uint64_t close(transmute::GuestMemory&) override {
        if (owned_) static_cast<void>(guest_call(context_, "_free", {buffer_}));
        return 0;
    }

private:
    ProcessContext& context_;
    std::uint64_t buffer_, capacity_, size_, position_{};
    bool owned_, readable_, writable_, append_, binary_;
};

class GrowingBuffer final : public StreamBackend {
public:
    GrowingBuffer(ProcessContext& context, transmute::GuestMemory& memory, std::uint64_t buffer_cell,
                  std::uint64_t size_cell, std::optional<DarwinLocaleServices::Encoding> wide)
        : context_(context), buffer_cell_(buffer_cell), size_cell_(size_cell), element_(wide ? 4 : 1),
          encoding_(wide.value_or(DarwinLocaleServices::Encoding::single_byte)) {
        reserve(memory, 64);
        publish(memory);
    }
    std::uint64_t read(transmute::GuestMemory&, std::uint64_t, std::uint64_t) override { throw ServiceError{ebadf}; }
    std::uint64_t write(transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t size) override {
        if (!size) return 0;
        if (size > allocation_limit) throw ServiceError{enomem};
        if (element_ == 1) {
            place(memory, size);
            memory.copy_bytes(buffer_ + position_, address, size);
            advance(memory, size);
            return size;
        }
        // A stream buffer may split the encoded bytes of a wide character.
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        memory.read_bytes(address, bytes);
        std::vector<std::uint32_t> characters;
        auto prefix = pending_;
        for (const auto byte : bytes) {
            prefix = (prefix << 8) | byte;
            const auto value = DarwinLocaleServices::decode_bytes(encoding_, prefix);
            if (value == DarwinLocaleServices::invalid) { pending_ = 0; throw ServiceError{eilseq}; }
            if (value == DarwinLocaleServices::incomplete) continue;
            characters.push_back(value);
            prefix = 0;
        }
        if (!characters.empty()) {
            place(memory, characters.size());
            for (std::size_t index = 0; index < characters.size(); ++index) memory.write32(buffer_ + (position_ + index) * 4, characters[index]);
            advance(memory, characters.size());
        }
        pending_ = prefix;
        return size;
    }
    std::uint64_t seek(transmute::GuestMemory& memory, std::int64_t offset, int whence) override {
        position_ = seek_position(whence == 0 ? 0 : whence == 1 ? position_ : length_, offset);
        publish(memory);
        return position_;
    }
    void flush(transmute::GuestMemory& memory) override { publish(memory); }
    std::uint64_t close(transmute::GuestMemory& memory) override { publish(memory); return 0; }

private:
    void reserve(transmute::GuestMemory& memory, std::uint64_t elements) {
        // A sparse seek can be arbitrarily far beyond the buffer. Include
        // the terminator in the allocator limit before doubling the capacity.
        if (elements >= allocation_limit / element_) throw ServiceError{enomem};
        if (buffer_ && elements + 1 <= capacity_) return;
        auto capacity = std::max<std::uint64_t>(capacity_, 64);
        while (capacity < elements + 1) capacity *= 2;
        const auto grown = guest_call(context_, "_realloc", {buffer_, capacity * element_});
        if (!grown) throw ServiceError{enomem};
        memory.fill_bytes(grown + capacity_ * element_, 0, (capacity - capacity_) * element_);
        buffer_ = grown;
        capacity_ = capacity;
    }
    // Room for `count` elements at the position (a seek past the end leaves zeros between).
    void place(transmute::GuestMemory& memory, std::uint64_t count) {
        if (count > static_cast<std::uint64_t>(INT64_MAX) - position_) throw ServiceError{eoverflow};
        reserve(memory, position_ + count);
        if (position_ > length_) memory.fill_bytes(buffer_ + length_ * element_, 0, (position_ - length_) * element_);
    }
    void advance(transmute::GuestMemory& memory, std::uint64_t count) {
        position_ += count;
        length_ = std::max(length_, position_);
        if (element_ == 1) memory.write8(buffer_ + length_, 0); else memory.write32(buffer_ + length_ * 4, 0);
        publish(memory);
    }
    void publish(transmute::GuestMemory& memory) {
        memory.write64(buffer_cell_, buffer_);
        memory.write64(size_cell_, std::min(length_, position_));
    }
    ProcessContext& context_;
    std::uint64_t buffer_cell_, size_cell_, element_;
    std::uint64_t buffer_{}, capacity_{}, length_{}, position_{};
    DarwinLocaleServices::Encoding encoding_;
    std::uint32_t pending_{};
};

class Callbacks final : public StreamBackend {
public:
    Callbacks(ProcessContext& context, std::uint64_t cookie, std::uint64_t read, std::uint64_t write, std::uint64_t seek, std::uint64_t close)
        : context_(context), cookie_(cookie), read_(read), write_(write), seek_(seek), close_(close) {}
    std::uint64_t read(transmute::GuestMemory&, std::uint64_t address, std::uint64_t size) override {
        if (!read_) throw ServiceError{ebadf};
        return transfer(read_, address, size);
    }
    std::uint64_t write(transmute::GuestMemory&, std::uint64_t address, std::uint64_t size) override {
        if (!write_) throw ServiceError{ebadf};
        return transfer(write_, address, size);
    }
    // fpos_t (*seekfn)(void* cookie, fpos_t offset, int whence)
    std::uint64_t seek(transmute::GuestMemory&, std::int64_t offset, int whence) override {
        if (!seek_) throw ServiceError{espipe};
        const std::array<std::uint64_t, 3> arguments{cookie_, std::bit_cast<std::uint64_t>(offset), static_cast<std::uint64_t>(whence)};
        const auto result = static_cast<std::int64_t>(EngineAdapter(context_.calling_engine()).call(seek_, arguments));
        if (result < 0) throw ServiceError{guest_errno(context_, espipe)};
        return static_cast<std::uint64_t>(result);
    }
    std::uint64_t close(transmute::GuestMemory&) override {
        if (!close_) return 0;
        const std::array<std::uint64_t, 1> arguments{cookie_};
        if (static_cast<std::int32_t>(EngineAdapter(context_.calling_engine()).call(close_, arguments)) < 0)
            throw ServiceError{guest_errno(context_, eio)};
        return 0;
    }

private:
    // int (*fn)(void* cookie, char* buffer, int count)
    std::uint64_t transfer(std::uint64_t function, std::uint64_t address, std::uint64_t size) {
        const auto count = std::min<std::uint64_t>(size, INT32_MAX);
        const std::array<std::uint64_t, 3> arguments{cookie_, address, count};
        const auto result = static_cast<std::int32_t>(EngineAdapter(context_.calling_engine()).call(function, arguments));
        if (result < 0) throw ServiceError{guest_errno(context_, eio)};
        return std::min<std::uint64_t>(static_cast<std::uint64_t>(result), count);
    }
    ProcessContext& context_;
    std::uint64_t cookie_, read_, write_, seek_, close_;
};

} // namespace

// Darwin LP64 FILE. Keep the inline getc/putc counters at zero so that
// compiled callers still enter the checked __srget/__swbuf paths. _p and
// _bf describe the actual bytes, including a caller-supplied setvbuf buffer.
void DarwinServices::Impl::publish_buffer(transmute::GuestMemory& memory, const Stream& value) {
    if (fork_child) return; // the worker has its own buffer, but shares the parent's FILE address
    const auto& buffer = *value.buffer;
    const auto base = buffer.data ? buffer.data : value.address + 119;
    memory.write64(value.address, base + buffer.used);
    memory.write32(value.address + 12, 0);
    const auto flags = (memory.read8(value.address + 16) & ~0x83U) | buffer.mode | (buffer.owned ? 0x80U : 0U);
    memory.write8(value.address + 16, static_cast<std::uint8_t>(flags));
    memory.write64(value.address + 24, base);
    memory.write32(value.address + 32, buffer.size ? buffer.size : 1);
    std::lock_guard lock(mutex);
    streams.at(value.address).buffered_output = buffer.mode != 2 && (flags & 0x18U) != 0;
}

void DarwinServices::Impl::discard_stream_buffer(const Stream& value) {
    if (value.buffer->owned) release(value.buffer->data);
    *value.buffer = {};
}

void DarwinServices::Impl::configure_stream_buffer(transmute::GuestMemory& memory, const Stream& value,
                                                    std::uint64_t data, std::uint8_t mode, std::uint32_t size) {
    StreamBuffer next;
    next.mode = mode;
    next.size = 1;
    if (mode != 2) {
        if (!size) { data = 0; size = 1024; }
        if (data) validate(memory, data, size, true);
        next.size = size;
        next.data = data ? data : allocate(size);
        next.owned = !data;
    }
    discard_stream_buffer(value);
    *value.buffer = next;
    publish_buffer(memory, value);
}

void DarwinServices::Impl::prepare_stream_buffer(transmute::GuestMemory& memory, const Stream& value) {
    if (value.buffer->size || fork_child) return;
    BufferChoice choice{2, 1};
    if (!value.backend) {
        // As in Darwin, read the environment once, at the first automatic
        // selection. Explicit setvbuf calls always take precedence.
        std::lock_guard lock(mutex);
        if (!stdio_environment) {
            std::array<std::string, 4> names;
            const auto load = [&](std::size_t index, std::string_view prefix) {
                for (const auto& entry : context.environment) if (entry.starts_with(prefix)) {
                    names[index] = entry.substr(prefix.size(), 15);
                    break;
                }
            };
            load(3, "STDBUF=");
            load(0, "STDBUF0="); load(1, "STDBUF1="); load(2, "STDBUF2=");
            load(0, "_STDBUF_I="); load(1, "_STDBUF_O="); load(2, "_STDBUF_E=");
            stdio_environment = std::move(names);
        }
        const auto& names = *stdio_environment;
        const auto fd = static_cast<unsigned>(value.descriptor);
        choice = buffer_choice(fd < 3 && !names[fd].empty() ? names[fd] : names[3]);
    }
    if (choice.mode == 2) value.buffer->size = 1;   // initial direct mode
    else configure_stream_buffer(memory, value, 0, choice.mode, choice.size);
}

void DarwinServices::Impl::stream_error(transmute::GuestMemory& memory, const Stream& value) {
    if (fork_child) return;
    std::lock_guard lock(mutex);
    const auto found = streams.find(value.address);
    if (found == streams.end() || found->second.lock != value.lock) return;
    found->second.error = true;
    memory.write8(value.address + 16, static_cast<std::uint8_t>(memory.read8(value.address + 16) | 0x40U));
}

void DarwinServices::Impl::flush_output(transmute::GuestMemory& memory, const Stream& value) {
    auto& buffer = stream_buffer(memory, value);
    if (!buffer.used) return;
    // Reset first so a funopen write callback can reenter fflush without
    // writing the same bytes twice. On a short write retain the unsent tail.
    const auto base = buffer.data;
    const auto pending = buffer.used;
    buffer.used = 0;
    if (!fork_child) memory.write64(value.address, base);
    std::uint32_t sent = 0;
    try {
        while (sent < pending) {
            const auto count = value.backend ? value.backend->write(memory, base + sent, pending - sent)
                : write(memory, value.descriptor, base + sent, pending - sent, (memory.read8(value.address + 17) & 1U) != 0);
            if (!count) throw ServiceError{eio};
            sent += static_cast<std::uint32_t>(count);
        }
    } catch (const ServiceError&) {
        if (buffer.data == base && !buffer.used) {
            buffer.used = pending - sent;
            if (sent) memory.copy_bytes(base, base + sent, buffer.used, true);
            if (!fork_child) memory.write64(value.address, base + buffer.used);
        }
        stream_error(memory, value);
        throw;
    }
}

void DarwinServices::Impl::flush_stream(transmute::GuestMemory& memory, const Stream& value) {
    flush_output(memory, value);
    if (value.backend) value.backend->flush(memory);
    if (fork_child) return; // the worker cannot discard the parent's input

    // Reads fetch exactly the requested bytes. The only read-ahead to
    // reconcile with the underlying offset is ungetc/ungetwc pushback.
    // Detach it first so a funopen seek callback may itself call fflush.
    int pushed;
    DarwinLocaleServices::Encoding encoding;
    {
        std::lock_guard lock(mutex);
        const auto found = streams.find(value.address);
        if (found == streams.end() || found->second.lock != value.lock || found->second.pushed < 0) return;
        pushed = std::exchange(found->second.pushed, -1);
        encoding = found->second.encoding;
    }
    const auto restore = [&] {
        std::lock_guard lock(mutex);
        const auto found = streams.find(value.address);
        if (found != streams.end() && found->second.lock == value.lock && found->second.pushed < 0)
            found->second.pushed = pushed;
    };
    const auto offset = -static_cast<std::int64_t>(pushback_bytes(pushed, encoding));
    try {
        if (value.backend) value.backend->seek(memory, offset, 1);
        else seek(value.descriptor, std::bit_cast<std::uint64_t>(offset), 1);
    } catch (const ServiceError& error) {
        restore();
        if (error.value != espipe) throw;
    } catch (...) {
        restore();
        throw;
    }
}

void DarwinServices::Impl::flush_streams(transmute::GuestMemory& memory, bool exiting) {
    std::vector<Stream> snapshot;
    {
        std::lock_guard lock(mutex);
        // In particular, never wait for another thread blocked reading
        // stdin while the last exit handler tries to flush stdout.
        for (const auto& entry : streams) {
            const auto& value = entry.second;
            if (value.buffered_output || (!exiting && (value.backend || (!fork_child && value.pushed >= 0))))
                snapshot.push_back(value);
        }
    }
    std::optional<ServiceError> failure;
    for (const auto& value : snapshot) {
        std::lock_guard stream_lock(*value.lock);
        {
            std::lock_guard lock(mutex);
            const auto found = streams.find(value.address);
            if (found == streams.end() || found->second.lock != value.lock) continue;
        }
        try { flush_stream(memory, value); }
        catch (const ServiceError& error) { if (!failure) failure = error; }
    }
    if (failure) throw *failure;
}

std::uint64_t DarwinServices::Impl::close_stream(transmute::GuestMemory& memory, const Stream& value) {
    std::lock_guard stream_lock(*value.lock);
    // Even a failed flush must close the backend and retire the FILE.
    std::optional<ServiceError> failure;
    std::uint64_t result = 0;
    try { flush_stream(memory, value); } catch (const ServiceError& error) { failure = error; }
    try { result = value.backend ? value.backend->close(memory) : close(value.descriptor); }
    catch (const ServiceError& error) { if (!failure) failure = error; }
    discard_stream_buffer(value);
    { std::lock_guard lock(mutex); streams.erase(value.address); }
    context.release_guest(value.address);
    if (failure) throw *failure;
    return result;
}

std::uint64_t DarwinServices::Impl::stream_write(transmute::GuestMemory& memory, const Stream& value,
                                                 std::uint64_t address, std::uint64_t size) {
    const auto flags = memory.read8(value.address + 16);
    if (!(flags & 0x18U)) throw ServiceError{ebadf};
    if ((flags & 0x10U) && !fork_child) {
        // Switching an update stream to output ends the read phase.
        std::lock_guard lock(mutex);
        auto& current = streams.at(value.address);
        current.pushed = -1;
        current.pending_bytes = 0;
        if (current.eof) {
            current.eof = false;
            memory.write8(value.address + 16, static_cast<std::uint8_t>(flags & ~0x20U));
        }
    }
    prepare_stream_buffer(memory, value);
    auto& buffer = stream_buffer(memory, value);
    if (buffer.mode == 2)
        return value.backend ? value.backend->write(memory, address, size)
            : write(memory, value.descriptor, address, size, (memory.read8(value.address + 17) & 1U) != 0);
    if (buffer.used == buffer.size) flush_output(memory, value);
    auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(size, buffer.size - buffer.used));
    bool newline = false;
    if (buffer.mode == 1) {
        std::array<std::uint8_t, 4096> bytes;
        count = std::min(count, static_cast<std::uint32_t>(bytes.size()));
        validate(memory, address, count, false);
        memory.read_bytes(address, std::span(bytes).first(count));
        const auto end = bytes.begin() + count;
        const auto found = std::find(bytes.begin(), end, '\n');
        newline = found != end;
        if (newline) count = static_cast<std::uint32_t>(found - bytes.begin()) + 1;
        memory.write_bytes(buffer.data + buffer.used, std::span(bytes).first(count));
    } else {
        validate(memory, address, count, false);
        memory.copy_bytes(buffer.data + buffer.used, address, count);
    }
    buffer.used += count;
    if (!fork_child) memory.write64(value.address, buffer.data + buffer.used);
    if (newline || buffer.used == buffer.size) flush_output(memory, value);
    return count;
}

std::uint64_t DarwinServices::Impl::stream_seek(transmute::GuestMemory& memory, const Stream& value,
                                                std::uint64_t offset, int whence, bool tell) {
    if (whence < 0 || whence > 2) throw ServiceError{einval};
    std::lock_guard stream_lock(*value.lock);
    if (!tell) flush_output(memory, value);
    // ungetc changes the logical position without moving the descriptor.
    // Consult the live stream after taking its lock, including for SEEK_CUR.
    std::uint64_t unread = 0;
    if (whence == 1) {
        std::lock_guard lock(mutex);
        const auto& current = streams.at(value.address);
        unread = pushback_bytes(current.pushed, current.encoding);
    }
    if (!tell && unread) {
        if (std::bit_cast<std::int64_t>(offset) < INT64_MIN + static_cast<std::int64_t>(unread))
            throw ServiceError{eoverflow};
        offset -= unread;
    }
    // Buffered __SAPP output starts at EOF even when a shared descriptor
    // was last positioned elsewhere. A query must leave the buffer intact.
    const auto pending = tell ? stream_buffer(memory, value).used : 0U;
    if (pending && !value.backend && (memory.read8(value.address + 17) & 1U)) whence = 2;
    const auto position = value.backend ? value.backend->seek(memory, std::bit_cast<std::int64_t>(offset), whence)
                                        : seek(value.descriptor, offset, whence);
    if (tell) {
        if (position > static_cast<std::uint64_t>(INT64_MAX) - pending) throw ServiceError{eoverflow};
        if (position + pending < unread) throw ServiceError{espipe};
        return position + pending - unread;
    }
    // Only successful seeks discard pushback and clear the EOF indicator.
    std::lock_guard lock(mutex);
    auto& current = streams.at(value.address);
    current.eof = false;
    current.pushed = -1;
    current.pending_bytes = 0;
    memory.write8(value.address + 16, static_cast<std::uint8_t>(memory.read8(value.address + 16) & ~0x20U));
    return position;
}

void DarwinServices::Impl::install_memory_streams() {
    // FILE* fmemopen(void* buf, size_t size, const char* mode)
    install("_fmemopen", [this](auto& s, auto& m) {
        const auto mode = text(m, s.x[2], 16);
        if (mode.empty() || std::string_view("rwa").find(mode[0]) == std::string_view::npos || !s.x[1]) throw ServiceError{einval};
        const bool plus = mode.find('+') != std::string::npos, binary = mode.find('b') != std::string::npos;
        const bool readable = mode[0] == 'r' || plus, writable = mode[0] != 'r' || plus;
        auto buffer = s.x[0];
        const bool owned = !buffer;
        if (owned && !plus) throw ServiceError{einval};
        if (owned) {
            buffer = guest_call(context, "_calloc", {1, s.x[1]});
            if (!buffer) throw ServiceError{enomem};
        } else validate(m, buffer, s.x[1], writable);
        std::uint64_t size = s.x[1];
        if (mode[0] == 'w') { size = 0; m.write8(buffer, 0); }
        else if (mode[0] == 'a') {
            size = 0;
            while (size < s.x[1] && m.read8(buffer + size)) ++size;
        }
        try {
            return new_backend_stream(std::make_shared<FixedBuffer>(context, buffer, s.x[1], owned, readable, writable, mode[0] == 'a', binary, size),
                                      readable, writable);
        } catch (...) { if (owned) static_cast<void>(guest_call(context, "_free", {buffer})); throw; }
    }, 0);
    // FILE* open_memstream(char** bufp, size_t* sizep) / open_wmemstream(wchar_t** bufp, size_t* sizep)
    for (const auto wide : {false, true})
        install(wide ? "_open_wmemstream" : "_open_memstream", [this, wide](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1]) throw ServiceError{einval};
            validate(m, s.x[0], 8, true);
            validate(m, s.x[1], 8, true);
            std::optional<DarwinLocaleServices::Encoding> encoding;
            if (wide) {
                encoding = locale_services.current_encoding();
                // Preserve the full Unicode backing store for C locale callers.
                if (*encoding == DarwinLocaleServices::Encoding::single_byte) encoding = DarwinLocaleServices::Encoding::utf8;
            }
            return new_backend_stream(std::make_shared<GrowingBuffer>(context, m, s.x[0], s.x[1], encoding), false, true, encoding);
        }, 0);
    // FILE* funopen(const void* cookie, readfn, writefn, seekfn, closefn)
    install("_funopen", [this](auto& s, auto&) {
        if (!s.x[1] && !s.x[2]) throw ServiceError{einval};
        return new_backend_stream(std::make_shared<Callbacks>(context, s.x[0], s.x[1], s.x[2], s.x[3], s.x[4]), s.x[1] != 0, s.x[2] != 0);
    }, 0);
}

} // namespace alchemy
