#include "alchemy/macho_x64.hpp"
#include "alchemy/path.hpp"

#include <iostream>

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        alchemy::MachOX64Options options;
        int first = 1;
        while (first < argc && alchemy::path_utf8(argv[first]) == "--runtime-dir") {
            if (++first == argc) break;
            options.runtime_directories.push_back(std::filesystem::absolute(argv[first++]));
        }
        if (first < argc && alchemy::path_utf8(argv[first]) == "--") ++first;
        if (first >= argc) {
            std::cerr << "Usage: alchemy-x64 [--runtime-dir directory]... program [arguments...]\n";
            return 1;
        }
        const auto path = std::filesystem::absolute(argv[first]);
        std::vector<std::string> arguments{alchemy::guest_path_string(path)};
        for (int i = first + 1; i < argc; ++i) arguments.push_back(alchemy::path_utf8(argv[i]));
        auto image = alchemy::MachOImage::load(path, alchemy::MachOArchitecture::x86_64);
        return static_cast<int>(alchemy::run_macho_x64(std::move(image), arguments, {}, {}, options).exit_code);
    } catch (const std::exception& error) {
        std::cerr << "alchemy-x64: " << error.what() << '\n';
        return 1;
    }
}
