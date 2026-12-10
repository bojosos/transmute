#include "alchemy/darwin/opengl/install.hpp"
#include "alchemy/darwin/opengl/opengl.hpp"
#include "alchemy/process_context.hpp"

namespace alchemy::opengl {

void install_opengl(gui::InstallContext& context) {
    // SDL2, SDL3, and macOS OpenGL apps dlopen OpenGL.framework/Libraries/libGL.dylib
    // (or the unversioned OpenGL.framework/OpenGL) to look up gl* entry points.
    context.process.add_provider_override([](std::string_view req) {
        return req == "/System/Library/Frameworks/OpenGL.framework/Libraries/libGL.dylib"
            || req == "/System/Library/Frameworks/OpenGL.framework/Versions/A/Libraries/libGL.dylib"
            || req == "/System/Library/Frameworks/OpenGL.framework/Versions/Current/Libraries/libGL.dylib"
            || req == "/System/Library/Frameworks/OpenGL.framework/OpenGL"
            || req == "/System/Library/Frameworks/OpenGL.framework/Versions/Current/OpenGL";
    }, std::string(opengl_library));
    install_gl_exports(context.process);
    install_cgl(context);
    install_nsopengl(context);
}

} // namespace alchemy::opengl
