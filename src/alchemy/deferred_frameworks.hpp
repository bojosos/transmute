#pragma once

#ifdef ALCHEMY_WITH_GUI
namespace alchemy {

class CoreFoundation;
class MachOImage;
class ObjcRuntime;
class ProcessContext;

// Scoped to run_program. Inspection, SDK export generation and standalone
// provider installations always get the complete table. Only the launch
// thread can own pending work: finish it before creating any guest worker.
class DeferredFrameworks {
public:
    DeferredFrameworks(ProcessContext& context, const MachOImage& main);
    ~DeferredFrameworks();
    DeferredFrameworks(const DeferredFrameworks&) = delete;
    DeferredFrameworks& operator=(const DeferredFrameworks&) = delete;

    static bool begin(ProcessContext& context, ObjcRuntime& objc, CoreFoundation& cf);
    static bool pending(const ProcessContext& context) {
        return current_ && &current_->context_ == &context && !current_->failed_;
    }
    static void check_image(ProcessContext& context, const MachOImage& image);
    static bool complete(ProcessContext& context, const char* reason);

private:
    static thread_local DeferredFrameworks* current_;
    DeferredFrameworks* previous_;
    ProcessContext& context_;
    ObjcRuntime* objc_{};
    CoreFoundation* cf_{};
    bool failed_{};
};

} // namespace alchemy
#endif
