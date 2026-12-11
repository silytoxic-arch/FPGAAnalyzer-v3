#include "cli/command_line.h"
#include "core/platform_path.h"
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <shellapi.h>
#endif

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    int wideArgc = 0;
    LPWSTR* wideArgv = CommandLineToArgvW(GetCommandLineW(), &wideArgc);
    std::vector<std::string> ownedArgs;
    std::vector<std::string_view> arguments;
    if (wideArgv) {
        ownedArgs.reserve(wideArgc > 1 ? static_cast<std::size_t>(wideArgc - 1) : 0);
        for (int i = 1; i < wideArgc; ++i) {
            ownedArgs.push_back(fpga::core::wideToUtf8(wideArgv[i]));
        }
        LocalFree(wideArgv);
        arguments.reserve(ownedArgs.size());
        for (const auto& arg : ownedArgs) {
            arguments.emplace_back(arg);
        }
    } else {
        for (int i = 1; i < argc; ++i) {
            arguments.emplace_back(argv[i]);
        }
    }
#else
    std::vector<std::string_view> arguments;
    arguments.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int i = 1; i < argc; ++i) {
        arguments.emplace_back(argv[i]);
    }
#endif
    return fpga::cli::run(arguments, std::cout, std::cerr);
}
