#include "alchemy/darwin_process.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/process.hpp"
#include "../src/alchemy/darwin/libsystem/process/open_file_status.hpp"
#include "test_runner.hpp"

#include <array>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
// The reference x64 JIT is built for Windows hosts only (src/jit_x64_unavailable.cpp
// elsewhere): other hosts run the interpreter cases.
#ifdef _WIN32
constexpr bool kHaveX64Jit = true;
#else
constexpr bool kHaveX64Jit = false;
#endif

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

// Exercise the launch section and readiness protocol without depending on
// guest CPU state. Include embedded zeroes and cross a 64 KiB boundary.
std::vector<std::uint8_t> fork_payload() {
    std::vector<std::uint8_t> bytes(65536 + 13);
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>(i * 17);
    return bytes;
}

constexpr std::uint32_t fork_signal_exit = alchemy::child_signal_exit_marker | 9u;

int fork_test_child(std::string_view handle) {
    const auto launch = alchemy::read_child_launch(handle);
    require(launch.fork_snapshot == fork_payload(), "fork snapshot damaged in transit");
    require(launch.argv.size() == 1 && launch.envp.size() == 1 && launch.envp.front() == "FORK=child",
            "fork metadata damaged in transit");
    if (launch.argv.front() == "fail") return 2;
    if (launch.argv.front() == "conflict" || (launch.argv.front() == "retry" && launch.special_ports.empty()))
        return alchemy::fork_image_conflict_exit;
    if (launch.argv.front() == "status") {
        require(launch.fds.size() == 4, "incomplete status transport");
        const auto& fds = launch.fds;
        const alchemy::host::OwnedHandle original(alchemy::host::Handle{static_cast<std::uintptr_t>(fds[0].handle)});
        const alchemy::host::OwnedHandle alias(alchemy::host::Handle{static_cast<std::uintptr_t>(fds[1].handle)});
        require(original && alias && original.get() != alias.get() &&
                fds[0].status && fds[0].status == fds[1].status && fds[0].status->load() == 12,
                "late status update or open-file alias lost");
        require(fds[2].status && fds[3].status && fds[2].status->load() == 0 && fds[3].status->load() == 4 &&
                fds[0].status->section_handle() == fds[3].status->section_handle(),
                "independent statuses did not share one inherited page");
        fds[1].status->set_nonblocking(false);
        fds[2].status->store(0xffff);
        require(fds[0].status->load() == 8 && fds[3].status->load() == 4, "status update crossed slots");
    }
    alchemy::acknowledge_fork(launch);
    require(launch.fork_snapshot.empty() && launch.ready_event && !*launch.ready_event, "fork resources still held");
    if (launch.argv.front() == "signal") {
        alchemy::host::process::report_exit(fork_signal_exit);
        return static_cast<int>(fork_signal_exit);
    }
    // The same exit status after acknowledgement is an ordinary guest exit.
    return alchemy::fork_image_conflict_exit;
}

void test_fork_transport(const char* program, const std::string& scenario) {
    if (alchemy::host::backend() == "null") transmute::test_detail::skip_test("no host child processes");
    alchemy::SpawnRequest request;
    request.target.host_program = program;
    request.target.argv = {scenario};
    alchemy::host::OwnedHandle source;
    if (scenario == "status") {
        const auto file = alchemy::host::files::open_null(alchemy::host::files::Access::read_write);
        require(static_cast<bool>(file), "open status fixture handle");
        source.reset(*file);
        alchemy::ChildFd original;
        original.fd = 3;
        original.handle = source.get().value;
        original.status = std::make_shared<alchemy::OpenFileStatus>(8);
        auto alias = original;
        alias.fd = 4;
        alchemy::ChildFd directory;
        directory.fd = 5;
        directory.kind = alchemy::ChildFdKind::directory;
        directory.path = ".";
        directory.status = std::make_shared<alchemy::OpenFileStatus>();
        alchemy::ChildFd random;
        random.fd = 6;
        random.kind = alchemy::ChildFdKind::random;
        random.status = std::make_shared<alchemy::OpenFileStatus>(4);
        request.fds = {original, alias, directory, random};
        require(!original.status->section_handle(), "unexported status eagerly allocated a page");
    }
    unsigned attempts = 0;
    request.special_ports = [&](std::uint32_t) {
        std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> ports;
        // The child has inherited its handles but has not decoded the launch.
        if (scenario == "status") request.fds[0].status->set_nonblocking(true);
        if (++attempts > 1) ports.push_back({1, {1}});
        return ports;
    };
    request.envp = {"FORK=child"};
    request.launch_options = {"--fork-test-child"};
    request.fork_snapshot = fork_payload();
    try {
        const auto child = alchemy::spawn_child(request);
        const alchemy::host::OwnedHandle process(alchemy::host::Handle{reinterpret_cast<std::uintptr_t>(child.process)});
        const auto status = alchemy::host::process::wait_exit(process.get());
        require(scenario == "restore" || scenario == "retry" || scenario == "signal" || scenario == "status",
                "fork succeeded without child acknowledgement");
        const auto expected = scenario == "signal" ? fork_signal_exit : alchemy::fork_image_conflict_exit;
        require(status && *status == expected, "acknowledged fork exit status lost");
        if (scenario == "status")
            require(request.fds[0].status->load() == 8 && request.fds[2].status->load() == 12 &&
                    request.fds[3].status->load() == 4, "child status changes did not reach the parent");
    } catch (const alchemy::ProcessError& error) {
        if (!(scenario == "fail" && error.error() == 5) && !(scenario == "conflict" && error.error() == 12)) throw;
    }
    require(attempts == (scenario == "retry" || scenario == "conflict" ? 2u : 1u), "incorrect fork retry count");
}

void run_fixture(const std::filesystem::path& path, std::string_view expected,
                 std::uint32_t exit_code, bool jit, bool relocate = false,
                 std::span<const std::string> arguments = {},
                 std::span<const std::string> environment = {}) {
    std::string output;
    alchemy::RunOptions options;
    options.jit = jit;
    options.jit_stats = jit;
    if (relocate) options.load_base = 0x180000000ULL;
    const auto result = alchemy::run_program(path, arguments, options,
        [&](unsigned fd, std::span<const std::uint8_t> bytes) {
            require(fd == 1, "unexpected stderr output");
            output.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            return alchemy::OutputResult{bytes.size(), 0};
        }, environment);
    if (output != expected) {
        throw std::runtime_error("guest output differs: expected [" + std::string(expected) +
            "], received [" + output + "], exit " + std::to_string(result.exit_code));
    }
    require(result.exit_code == exit_code, "guest exit code differs");
    if (jit) require(result.jit.native_guest_instructions > 0, "JIT executed no translated instructions");
}
}

int main(int argc, char** argv) {
    try {
        // spawn_child re-executes this test binary in place of alchemy. Hosts
        // with narrow exit codes prepend the same status channel as the CLI.
        const int first = argc == 8 && std::string_view(argv[1]) == "--alchemy-child-status" ? 3 : 1;
        if (argc == first + 5 && std::string_view(argv[first]) == "--fork-test-child" &&
            std::string_view(argv[first + 1]) == "--alchemy-child-spec") {
            if (first == 3) {
                const alchemy::host::Handle channel{static_cast<std::uintptr_t>(std::stoull(argv[2]))};
                require(static_cast<bool>(alchemy::host::process::adopt_exit_channel(channel)), "invalid fork exit channel");
            }
            return fork_test_child(argv[first + 2]);
        }
        transmute::test_detail::TestRunner runner;
        runner.configure(argc, argv);
        if (argc != 9 && argc != 10) throw std::runtime_error("expected eight fixture paths and optional external binary");
        runner.run("fork_restore_ack", [&] { test_fork_transport(argv[1], "restore"); });
        runner.run("fork_file_status", [&] { test_fork_transport(argv[1], "status"); });
        runner.run("fork_restore_signal", [&] { test_fork_transport(argv[1], "signal"); });
        runner.run("fork_restore_failure", [&] { test_fork_transport(argv[1], "fail"); });
        runner.run("fork_image_retry", [&] { test_fork_transport(argv[1], "retry"); });
        runner.run("fork_image_conflict", [&] { test_fork_transport(argv[1], "conflict"); });
#if defined(__linux__) || defined(_WIN32)
        runner.run("guest_path_host_shadow", [&] {
            // The driver is a real host image, the fixture a guest Mach-O.
            alchemy::ExecEnvironment environment;
            bool guest_first = false;
            environment.map_path = [&](std::string_view path) -> std::filesystem::path {
                if (guest_first && path == "/usr/bin/echo") return argv[1];
                return argv[0];
            };
            std::vector<std::string> envp{"PATH=/usr/bin:/bin"};
            require(alchemy::search_path("echo", envp, environment) == "/bin/echo",
                    "a host system binary shadowed the guest utility");
            require(alchemy::search_path("echo", {"PATH=/usr/bin/:/bin/"}, environment) == "/bin/echo",
                    "a trailing slash hid a guest utility");
            bool refused = false;
            try { static_cast<void>(alchemy::resolve_exec("/usr/bin/echo", {"echo"}, envp, environment)); }
            catch (const alchemy::ProcessError& error) { refused = error.error() == 8; }
            require(refused, "an explicit host executable did not fail with ENOEXEC");
            require(alchemy::search_path("echo", {"PATH=.:/bin"}, environment) == "./echo",
                    "a caller-supplied executable lost its normal format check");
            guest_first = true;
            require(alchemy::search_path("echo", envp, environment) == "/usr/bin/echo",
                    "a genuine guest executable lost PATH precedence");
        });
#endif
        // Children of a multi-process app do not preload their app's translation cache unless asked to.
        runner.run("child_preload_setting", [] {
            require(alchemy::child_preload_setting(true, std::nullopt) == "0", "a child turns preloading off");
            require(alchemy::child_preload_setting(true, std::string()) == "0", "an empty setting counts as unset");
            require(!alchemy::child_preload_setting(true, std::string("2")), "an explicit setting is kept");
            require(!alchemy::child_preload_setting(false, std::nullopt), "a top-level process keeps the default");
            require(!alchemy::child_preload_setting(false, std::string("0")), "a top-level process keeps its setting");
        });
        for (const bool jit : {false, true}) {
            if (jit && !kHaveX64Jit) continue;
            const std::string mode = jit ? "jit" : "interpreter";
            runner.run("hello_" + mode, [&] { run_fixture(argv[1], "Hello World from MacOS: 27\n", 0, jit); });
            runner.run("hello_rebased_" + mode, [&] { run_fixture(argv[1], "Hello World from MacOS: 27\n", 0, jit, true); });
            runner.run("guest_dylib_initializer_" + mode, [&] { run_fixture(argv[2], "dylib 42\n", 0, jit); });
            runner.run("guest_dylib_rebased_" + mode, [&] { run_fixture(argv[2], "dylib 42\n", 0, jit, true); });
            runner.run("raw_syscalls_" + mode, [&] { run_fixture(argv[3], "syscall hello\n", 0, jit); });
            runner.run("startup_" + mode, [&] {
                const std::array<std::string, 2> arguments{"first", "second"};
                const std::array<std::string, 1> environment{"ALCHEMY_TEST=present"};
                run_fixture(argv[4], "first\nargc 3 % second\n", 7, jit, false, arguments, environment);
            });
            runner.run("constructor_exit_" + mode, [&] { run_fixture(argv[5], "", 9, jit); });
            runner.run("unsupported_format_" + mode, [&] {
                bool rejected = false;
                try { run_fixture(argv[6], "", 0, jit); }
                catch (const std::exception& error) {
                    rejected = std::string_view(error.what()).find("unsupported") != std::string_view::npos;
                }
                require(rejected, "unsupported format did not fail explicitly");
            });
            runner.run("unsupported_strong_import_" + mode, [&] {
                bool rejected = false;
                try { run_fixture(argv[7], "", 0, jit); }
                catch (const std::exception& error) {
                    rejected = std::string_view(error.what()).find("alchemy_missing_export") != std::string_view::npos;
                }
                require(rejected, "missing strong system export did not fail before execution");
            });
            runner.run("unresolved_weak_import_" + mode, [&] { run_fixture(argv[8], "weak import null\n", 0, jit); });
            runner.run("missing_guest_dylib_" + mode, [&] {
                const auto directory = std::filesystem::path(argv[2]).parent_path() / "missing_guest_dependency";
                std::filesystem::create_directory(directory);
                const auto copy = directory / "dylib_app";
                std::filesystem::copy_file(argv[2], copy, std::filesystem::copy_options::overwrite_existing);
                bool rejected = false;
                try { run_fixture(copy, "", 0, jit); }
                catch (const std::exception& error) {
                    rejected = std::string_view(error.what()).find("missing guest dylib") != std::string_view::npos;
                }
                std::filesystem::remove(copy);
                std::filesystem::remove(directory);
                require(rejected, "missing guest dependency did not fail before execution");
            });
            if (argc == 10) {
                runner.run("external_sample_" + mode, [&] { run_fixture(argv[9], "Hello World from MacOS: 27\n", 0, jit); });
                runner.run("external_sample_rebased_" + mode, [&] { run_fixture(argv[9], "Hello World from MacOS: 27\n", 0, jit, true); });
            }
        }
        runner.finish();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
