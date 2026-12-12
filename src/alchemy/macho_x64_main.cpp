#include "alchemy/macho_x64.hpp"
#include "alchemy/path.hpp"

#include <iostream>

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        if (argc < 2) {
            std::cerr << "Usage: alchemy-x64 program [arguments...]\n";
            return 1;
        }
        const auto path = std::filesystem::absolute(argv[1]);
        std::vector<std::string> arguments{alchemy::guest_path_string(path)};
        for (int i = 2; i < argc; ++i) arguments.push_back(alchemy::path_utf8(argv[i]));
        auto image = alchemy::MachOImage::load(path, alchemy::MachOArchitecture::x86_64);
        return static_cast<int>(alchemy::run_macho_x64(std::move(image), arguments).exit_code);
    } catch (const std::exception& error) {
        std::cerr << "alchemy-x64: " << error.what() << '\n';
        return 1;
    }
}
