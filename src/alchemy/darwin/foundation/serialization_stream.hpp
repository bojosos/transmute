#pragma once

#include "alchemy/core_foundation.hpp"
#include "alchemy/objc_runtime.hpp"

#include <algorithm>
#include <array>

namespace alchemy::gui {

// JSON and property lists use caller-owned, already-open streams. Dispatch
// through Objective-C so guest subclasses can supply their own I/O.
struct SerializationStream {
    using Address = std::uint64_t;
    static constexpr Address chunk_size = 64 * 1024;
    ProcessContext& process;
    ObjcRuntime& objc;
    CoreFoundation& cf;
    transmute::GuestMemory& memory;
    Address stream;
    Address error_out;

    Address failure(Address code) const {
        if (error_out) {
            auto error = stream ? objc.send(stream, "streamError").x0 : 0;
            if (!error) {
                CallRegs args{};
                args.x[2] = objc.send(cf.string("NSCocoaErrorDomain"), "autorelease").x0;
                args.x[3] = code;
                error = objc.send(objc.find_class("NSError"), "errorWithDomain:code:userInfo:", args).x0;
            }
            memory.write64(error_out, error);
        }
        return 0;
    }

    Address read_data() const {
        if (!stream) return failure(3842); // NSPropertyListReadStreamError
        struct Scratch {
            ProcessContext& process;
            Address address;
            ~Scratch() { process.release_guest(address); }
        } buffer{process, process.allocate_guest(chunk_size)};
        const auto data = objc.send(objc.find_class("NSMutableData"), "dataWithCapacity:").x0;
        CallRegs args{};
        args.x[2] = buffer.address;
        args.x[3] = chunk_size;
        for (;;) {
            const auto count = objc.send(stream, "read:maxLength:", args).x0;
            if (!count) return data;
            // Negative NSInteger results also exceed the unsigned chunk size.
            if (count > chunk_size) return failure(3842);
            static_cast<void>(cf.invoke("CFDataAppendBytes", std::array<Address, 3>{data, buffer.address, count}));
        }
    }

    Address write_data(Address data) const {
        if (!data) return 0; // The serializer already supplied the error.
        if (!stream) return failure(3851); // NSPropertyListWriteStreamError
        const auto length = cf.length(data);
        const auto bytes = objc.send(data, "bytes").x0;
        Address offset = 0;
        while (offset < length) {
            CallRegs args{};
            args.x[2] = bytes + offset;
            args.x[3] = std::min<Address>(length - offset, chunk_size);
            const auto count = objc.send(stream, "write:maxLength:", args).x0;
            // A full fixed-size buffer returns zero. Retrying would never finish.
            if (!count || count > args.x[3]) return failure(3851);
            offset += count;
        }
        return offset;
    }
};

} // namespace alchemy::gui
