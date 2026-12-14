#pragma once

#include "alchemy/process_context.hpp"

namespace alchemy {

// ARM64 stacks grow down. Run deeper frames first and registrations within
// a frame in FIFO order. Drop each token before entering guest code, which
// can cancel another handler or register one for a subsequent unwind.
template<class Select, class Invoke>
void unwind_objc_handlers(ThreadContext& thread, Select selected, Invoke invoke) {
    auto& entries = thread.objc_exception_handlers;
    if (entries.empty()) return;
    const auto last = entries.back().token;
    for (;;) {
        auto next = entries.end();
        for (auto it = entries.begin(); it != entries.end() && it->token <= last; ++it) {
            if ((next == entries.end() || it->sp < next->sp) && selected(*it)) next = it;
        }
        if (next == entries.end()) return;
        const auto handler = *next;
        entries.erase(next);
        invoke(handler.function, handler.context);
    }
}

} // namespace alchemy
