#pragma once

#include "alchemy/darwin/kit/support/support_kit.hpp"

#include <exception>
#include <initializer_list>

namespace alchemy::gui::support_kit {

// Each guest call can itself unwind. Keep the first failure while completing
// independent cleanup and never enter the guest again during process shutdown.
struct ThreadLifetime {
    Support& support;
    std::exception_ptr failure{};

    template<class Action> void attempt(Action action) {
        try { action(); }
        catch (...) { if (!failure) failure = std::current_exception(); }
    }
    template<class Action> void guest(Action action) {
        if (!support.process.requested_exit()) attempt(action);
    }
    void rethrow() const { if (failure) std::rethrow_exception(failure); }

    template<class Action> void pooled(Action action) {
        Address token{};
        bool pushed{};
        guest([&] {
            token = support.call(objc_library, "_objc_autoreleasePoolPush", {});
            pushed = true;
            guest(action);
        });
        if (pushed) guest([&] { support.call(objc_library, "_objc_autoreleasePoolPop", {token}); });
    }

    // The new pthread owns its input as soon as create succeeds, even if
    // destroying the attributes subsequently fails. No detach race or read
    // of an uninitialized pthread_t on the failure path.
    bool launch(Address entry, Address argument, Address stack_size = 0) {
        Address storage{};
        bool initialized{}, started{};
        const auto checked = [&](std::string_view name, std::initializer_list<Address> arguments) {
            const auto code = static_cast<std::uint32_t>(support.call(libsystem_library, name, arguments));
            if (code) fail("NSThread: " + std::string(name.substr(1)) + " failed (" + std::to_string(code) + ")");
        };
        guest([&] {
            storage = support.process.allocate_guest(64 + 8, 16); // pthread_attr_t, pthread_t
            checked("_pthread_attr_init", {storage});
            initialized = true;
            if (stack_size) checked("_pthread_attr_setstacksize", {storage, stack_size});
            checked("_pthread_attr_setdetachstate", {storage, 2}); // PTHREAD_CREATE_DETACHED
            checked("_pthread_create", {storage + 64, storage, entry, argument});
            started = true;
        });
        if (initialized) guest([&] { checked("_pthread_attr_destroy", {storage}); });
        if (storage) attempt([&] { support.process.release_guest(storage); });
        return started;
    }
};

} // namespace alchemy::gui::support_kit
