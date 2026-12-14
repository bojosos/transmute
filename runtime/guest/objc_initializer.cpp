// Project-authored glue compiled into Alchemy's guest libc++abi. A native
// provider frame cannot participate in Darwin's exception unwinding.
#include <cxxabi.h>
#include <exception>

// Keep the original primary exception alive while the provider finishes
// class initialization, drains its pool and wakes any waiting threads.
extern "C" __attribute__((visibility("default")))
void* __alchemy_objc_run_initializer(void (*initialize)(void*, void*), void* receiver, void* selector) {
    try {
        initialize(receiver, selector);
        return nullptr;
    } catch (...) {
        if (void* primary = __cxxabiv1::__cxa_current_primary_exception()) return primary;
        throw; // Foreign exception, outside libc++abi's ownership.
    }
}

// Entered by a guest tail call, with the original caller's return address.
// The rethrow owns a reference of its own. Release the transferred reference
// as we unwind through this frame, including for a typed Objective-C catch.
extern "C" __attribute__((visibility("default"), noreturn))
void __alchemy_objc_resume_initializer(void* primary) {
    struct Release {
        void* value;
        ~Release() { __cxxabiv1::__cxa_decrement_exception_refcount(value); }
    } release{primary};
    __cxxabiv1::__cxa_rethrow_primary_exception(primary);
    std::terminate();
}
