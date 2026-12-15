// Native test-only Yosys spawn-counting proxy (M0 benchmark cross-verification).
// Built ONLY when -DFPGA_BUILD_BENCHMARKS=ON; never installed or packaged.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

std::string classifyArgs(int argc, char** argv) {
    bool hasVersion = false;
    bool hasProbe = false;
    bool hasScript = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "-V" || a == "--version") hasVersion = true;
        else if (a == "-h" || a == "--help") hasProbe = true;
        else if (a == "-p" && i + 1 < argc) {
            const std::string_view next(argv[i + 1]);
            if (next.find("help") != std::string_view::npos) hasProbe = true;
            else hasScript = true;
        } else if (a == "-s" || a == "--scriptfile" || a == "-c" || a == "--tcl-scriptfile") {
            hasScript = true;
        }
    }
    if (hasVersion) return "version";
    if (hasProbe && !hasScript) return "probe";
    if (hasScript) return "elaborate";
    return "other";
}

bool appendLogLine(const std::string& logPath, const std::string& line, std::string& errOut) {
    if (logPath.empty()) {
        errOut = "FPGA_YOSYS_SPY_LOG is empty";
        return false;
    }
#ifndef _WIN32
    const int fd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0) {
        errOut = std::string("open failed: ") + std::strerror(errno);
        return false;
    }
    const std::string full = line + "\n";
    const ssize_t written = ::write(fd, full.data(), full.size());
    const int writeErr = errno;
    const int closeRc = ::close(fd);
    if (written != static_cast<ssize_t>(full.size()) || closeRc != 0) {
        errOut = std::string("write/close failed: ") + std::strerror(writeErr);
        return false;
    }
    return true;
#else
    std::ofstream out(logPath, std::ios::binary | std::ios::app);
    if (!out) {
        errOut = "ofstream open failed";
        return false;
    }
    out << line << "\n";
    out.flush();
    if (!out) {
        errOut = "ofstream write/flush failed";
        return false;
    }
    return true;
#endif
}

} // namespace

int main(int argc, char** argv) {
    const char* targetEnv = std::getenv("FPGA_YOSYS_SPY_TARGET");
    const char* logEnv = std::getenv("FPGA_YOSYS_SPY_LOG");
    if (!targetEnv || targetEnv[0] == '\0') {
        std::cerr << "fpga_yosys_spy: FPGA_YOSYS_SPY_TARGET is not set\n";
        return 127;
    }
    const std::string target(targetEnv);
    const std::string logPath = logEnv ? std::string(logEnv) : std::string();
    const std::string category = classifyArgs(argc, argv);

    const auto wallStart = std::chrono::system_clock::now();
    const auto tsNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        wallStart.time_since_epoch()).count();
    const auto monoStart = std::chrono::steady_clock::now();

    int exitCode = 127;
    long long childPid = -1;
    std::uint64_t peakRssBytes = 0;

#ifdef _WIN32
    auto quoteWin = [](const std::string& a) {
        std::string q = "\"";
        for (char c : a) {
            if (c == '"') q += "\\\"";
            else q.push_back(c);
        }
        q.push_back('"');
        return q;
    };
    std::string cmdLine = quoteWin(target);
    for (int i = 1; i < argc; ++i) {
        cmdLine.push_back(' ');
        cmdLine += quoteWin(argv[i]);
    }
    std::vector<char> mutableCmd(cmdLine.begin(), cmdLine.end());
    mutableCmd.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, 0,
                       nullptr, nullptr, &si, &pi)) {
        childPid = static_cast<long long>(pi.dwProcessId);
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        if (GetExitCodeProcess(pi.hProcess, &code)) {
            exitCode = static_cast<int>(code);
        }
        PROCESS_MEMORY_COUNTERS pmc{};
        if (GetProcessMemoryInfo(pi.hProcess, &pmc, sizeof(pmc))) {
            peakRssBytes = static_cast<std::uint64_t>(pmc.PeakWorkingSetSize);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#else
    const pid_t pid = ::fork();
    if (pid == 0) {
        std::vector<char*> childArgv;
        childArgv.reserve(static_cast<std::size_t>(argc) + 1);
        childArgv.push_back(const_cast<char*>(target.c_str()));
        for (int i = 1; i < argc; ++i) childArgv.push_back(argv[i]);
        childArgv.push_back(nullptr);
        ::execv(target.c_str(), childArgv.data());
        _exit(127);
    } else if (pid > 0) {
        childPid = static_cast<long long>(pid);
        int status = 0;
        struct rusage ru{};
        if (::wait4(pid, &status, 0, &ru) == pid) {
            if (WIFEXITED(status)) exitCode = WEXITSTATUS(status);
            else if (WIFSIGNALED(status)) exitCode = 128 + WTERMSIG(status);
#ifdef __APPLE__
            peakRssBytes = static_cast<std::uint64_t>(ru.ru_maxrss);
#else
            peakRssBytes = static_cast<std::uint64_t>(ru.ru_maxrss) * 1024ULL;
#endif
        }
    }
#endif

    const auto monoEnd = std::chrono::steady_clock::now();
    const double durationMs = std::chrono::duration<double, std::milli>(monoEnd - monoStart).count();

    std::string json = "{\"ts_ns\":" + std::to_string(tsNs) +
        ",\"pid\":" + std::to_string(childPid) +
        ",\"category\":\"" + category + "\"" +
        ",\"target\":\"" + jsonEscape(target) + "\"" +
        ",\"rc\":" + std::to_string(exitCode) +
        ",\"duration_ms\":" + std::to_string(durationMs) +
        ",\"child_peak_rss_bytes\":" + std::to_string(peakRssBytes) +
        ",\"argv\":[";
    for (int i = 1; i < argc; ++i) {
        if (i > 1) json.push_back(',');
        json += "\"" + jsonEscape(argv[i]) + "\"";
    }
    json += "]}";
    std::string logErr;
    if (!appendLogLine(logPath, json, logErr)) {
        std::cerr << "[fpga_yosys_spy LOG_WRITE_FAILED] " << logErr << "\n";
        if (const char* errMarker = std::getenv("FPGA_YOSYS_SPY_ERR_FILE"); errMarker && errMarker[0] != '\0') {
            std::ofstream ef(errMarker, std::ios::binary | std::ios::app);
            if (ef) ef << "LOG_WRITE_FAILED: " << logErr << "\n";
        }
    }
    return exitCode;
}
