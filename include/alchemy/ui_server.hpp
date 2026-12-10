#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace alchemy {

struct UiOptions {
    std::filesystem::path root;
    std::vector<std::filesystem::path> runtime_directories;
    std::uint16_t port{0};         // 0: pick an ephemeral loopback port
    bool open_browser{true};       // auto-open chromeless desktop app window / browser
    bool allow_auto_runtime{true};
    bool exit_on_close{false};     // exit when the dedicated --app= desktop window closes
    std::string initial_install_path;   // optional path pre-filled in the Install Package view
};

// Local loopback desktop manager ("alchemy ui") serving a native macOS-inspired
// application library, .dmg/.zip/.pkg installer, doctor inspector, environment
// editor, and live process/log console over host::net (127.0.0.1 only).
class UiServer {
public:
    explicit UiServer(UiOptions options);
    ~UiServer();
    UiServer(const UiServer&) = delete;
    UiServer& operator=(const UiServer&) = delete;

    // Starts listening on 127.0.0.1 and spawns the background accept thread.
    void start();
    void stop();
    // Blocks until stop() is requested (used by `alchemy ui`).
    void run_forever();

    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::string url() const;
    [[nodiscard]] const std::string& token() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Entry point for `alchemy ui [--root DIR] [--port N] [--no-browser]`.
int run_ui_command(const UiOptions& options);

} // namespace alchemy
