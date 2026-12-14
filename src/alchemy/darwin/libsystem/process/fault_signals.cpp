// DarwinServices' synchronous fault signals: a guest fault (EXC_BAD_ACCESS,
// EXC_BAD_INSTRUCTION, EXC_BREAKPOINT, EXC_ARITHMETIC) runs the thread's
// sigaction handler for its signal, as xnu's trap delivery does, on the
// faulting thread and without a nested guest call: the engine's fault
// continuation (alchemy::fault_signal_delivery) points the thread at the
// handler with a signal frame on its stack, and the handler returns through
// __alchemy_sigreturn or leaves with siglongjmp.
#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/libsystem/process/signal_frame.hpp"

namespace alchemy {

namespace {

using signal_frame::kUcontext, signal_frame::kMcontext, signal_frame::kFrame;
constexpr std::uint64_t kRedZone = 128;
constexpr std::uint32_t kUnblockable = (1U << 8) | (1U << 16);   // SIGKILL, SIGSTOP

} // namespace

void DarwinServices::Impl::install_fault_signals() {
    // The handler's return address. sp is the frame again when it returns;
    // the thread resumes at the mcontext's pc (the faulting instruction unless
    // the handler moved it) with every register and the mask from the frame.
    const auto sigreturn = context.install_function("__alchemy_sigreturn", [this](auto& s, auto& m) {
        const auto frame = s.sp, machine = frame + kUcontext;
        bool readable = true;
        try { validate(m, frame, kUcontext + kMcontext, false); } catch (const ServiceError&) { readable = false; }
        if (!readable || m.read64(frame + 48) != machine || m.read64(frame + 40) != kMcontext)
            throw std::runtime_error("Darwin signal handler returned with sp off its signal frame");
        for (unsigned index = 0; index < 29; ++index) s.x[index] = m.read64(machine + 16 + index * 8);
        s.x[29] = m.read64(machine + 248); s.x[30] = m.read64(machine + 256);
        s.sp = m.read64(machine + 264); s.pc = m.read64(machine + 272); s.nzcv = m.read32(machine + 280);
        for (unsigned index = 0; index < 32; ++index) s.v[index] = {m.read64(machine + 288 + index * 16), m.read64(machine + 296 + index * 16)};
        s.fpsr = m.read32(machine + 800); s.fpcr = m.read32(machine + 804);
        const auto identity = context.current_thread()->identity;
        {
            std::lock_guard lock(mutex);
            signal_masks[identity] = m.read32(frame + 4) & ~kUnblockable;
            publish_signal_masks();
        }
        resume_at_pc() = true;
    }, "alchemy.internal");

    fault_signal_delivery() = [this, sigreturn](transmute::CpuState& s, transmute::GuestMemory& m, const FaultSignal& fault) {
        const auto signal = static_cast<std::size_t>(fault.signal);
        const auto bit = 1U << (signal - 1);
        const auto unhandled = [&] {
            if (fork_child) fork_child_signal(static_cast<std::uint32_t>(signal));
            return false;
        };
        const auto identity = context.current_thread()->identity;
        std::uint64_t top = s.sp - kRedZone;
        std::uint32_t mask;
        bool on_stack = false;
        SignalAction action;
        AlternateStack alternate;
        {
            std::lock_guard lock(mutex);
            action = signal_table()[signal];
            mask = signal_masks[identity];
            // Caught and not blocked; else xnu's default action (a trap is not ignorable).
            if (action.handler <= 1 || (mask & bit)) return unhandled();
            if (const auto found = alternate_stacks.find(identity); found != alternate_stacks.end()) alternate = found->second;
        }
        if ((action.flags & 1) && !alternate.disabled) {   // SA_ONSTACK: nested handlers stay below sp
            const bool running_on = s.sp > alternate.base && s.sp <= alternate.base + alternate.size;
            if (!running_on) top = alternate.base + alternate.size;
            on_stack = true;
        }
        const auto frame = (top - kFrame) & ~15ULL, machine = frame + kUcontext, info = machine + kMcontext;
        try { validate(m, frame, kFrame, true); }
        catch (const ServiceError&) { return unhandled(); }   // no room for the frame: the default action
        signal_frame::write(m, frame, s, mask, alternate, on_stack);
        m.write64(machine, fault.address); m.write32(machine + 8, fault.esr); m.write32(machine + 12, fault.exception);
        m.write32(info, static_cast<std::uint32_t>(fault.signal)); m.write32(info + 8, static_cast<std::uint32_t>(fault.code));
        m.write64(info + 24, fault.address);
        {
            std::lock_guard lock(mutex);
            if (action.flags & 4) signal_table()[signal] = SignalAction{};   // SA_RESETHAND
            // sa_mask and, without SA_NODEFER, the signal itself while the handler runs.
            signal_masks[identity] = (mask | action.mask | ((action.flags & 0x10) ? 0U : bit)) & ~kUnblockable;
            publish_signal_masks();
        }
        s.x[0] = fault.signal; s.x[1] = info; s.x[2] = frame;
        s.x[30] = sigreturn; s.sp = frame; s.pc = action.handler;
        resume_at_pc() = true;
        return true;
    };
}

} // namespace alchemy
