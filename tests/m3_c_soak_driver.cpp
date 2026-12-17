#include "analysis/analysis_cache.h"
#include "analysis/analyzer.h"
#include "analysis/completeness.h"
#include "analysis/yosys_backend.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

struct ProcMetrics {
    double rssMb{0.0};
    int threadCount{-1};
    int openFdCount{-1};
    int childYosysCount{-1};
    std::string procTreeStatus{"unconfirmed"}; // "confirmed_none", "leaked", "unconfirmed"
    std::vector<long long> descendantYosysPids;
};

ProcMetrics sampleProcMetrics() {
    ProcMetrics m;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof(pmc))) {
        m.rssMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
    }
    DWORD handleCount = 0;
    if (::GetProcessHandleCount(::GetCurrentProcess(), &handleCount)) {
        m.openFdCount = static_cast<int>(handleCount);
    }
    const DWORD me = ::GetCurrentProcessId();
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        m.procTreeStatus = "unconfirmed";
        return m;
    }
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    std::unordered_map<DWORD, std::string> names;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (!::Process32FirstW(snap, &pe)) {
        ::CloseHandle(snap);
        m.procTreeStatus = "unconfirmed";
        return m;
    }
    do {
        if (pe.th32ProcessID == me) m.threadCount = static_cast<int>(pe.cntThreads);
        children[pe.th32ParentProcessID].push_back(pe.th32ProcessID);
        std::wstring ws(pe.szExeFile);
        std::string nm;
        for (wchar_t ch : ws) nm.push_back(ch < 128 ? static_cast<char>(std::tolower(ch)) : '?');
        names[pe.th32ProcessID] = nm;
    } while (::Process32NextW(snap, &pe));
    ::CloseHandle(snap);

    std::vector<DWORD> stack{me};
    std::unordered_set<DWORD> visited{me};
    while (!stack.empty()) {
        DWORD cur = stack.back();
        stack.pop_back();
        for (DWORD ch : children[cur]) {
            if (!visited.insert(ch).second) continue;
            if (names[ch].find("yosys") != std::string::npos) {
                m.descendantYosysPids.push_back(static_cast<long long>(ch));
            }
            stack.push_back(ch);
        }
    }
    m.childYosysCount = static_cast<int>(m.descendantYosysPids.size());
    m.procTreeStatus = m.descendantYosysPids.empty() ? "confirmed_none" : "leaked";
    return m;
#else
#ifdef __APPLE__
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        m.rssMb = static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
    }
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t tcount = 0;
    if (task_threads(mach_task_self(), &threads, &tcount) == KERN_SUCCESS) {
        m.threadCount = static_cast<int>(tcount);
        for (mach_msg_type_number_t i = 0; i < tcount; ++i) {
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), tcount * sizeof(thread_act_t));
    }
    std::error_code ec;
    int fds = 0;
    for (const auto& entry : fs::directory_iterator("/dev/fd", ec)) {
        (void)entry;
        ++fds;
    }
    if (!ec) m.openFdCount = fds;
#endif
    // Full descendant process-tree inspection (children + grandchildren) checking ps exit status!
    const pid_t me = ::getpid();
    FILE* fp = ::popen("ps -eo pid=,ppid=,comm=", "r");
    if (!fp) {
        m.procTreeStatus = "unconfirmed";
        return m;
    }
    std::unordered_map<long long, std::vector<long long>> children;
    std::unordered_map<long long, std::string> comms;
    char line[512];
    while (std::fgets(line, sizeof(line), fp)) {
        long long pid = 0, ppid = 0;
        char comm[256]{};
        if (std::sscanf(line, " %lld %lld %255s", &pid, &ppid, comm) == 3) {
            children[ppid].push_back(pid);
            std::string c(comm);
            std::transform(c.begin(), c.end(), c.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            comms[pid] = c;
        }
    }
    const int pcloseSt = ::pclose(fp);
    if (pcloseSt == -1 || !WIFEXITED(pcloseSt) || WEXITSTATUS(pcloseSt) != 0) {
        m.procTreeStatus = "unconfirmed";
        return m;
    }
    std::vector<long long> stack{static_cast<long long>(me)};
    std::unordered_set<long long> visited{static_cast<long long>(me)};
    while (!stack.empty()) {
        long long cur = stack.back();
        stack.pop_back();
        for (long long ch : children[cur]) {
            if (!visited.insert(ch).second) continue;
            if (comms[ch].find("yosys") != std::string::npos) {
                m.descendantYosysPids.push_back(ch);
            }
            stack.push_back(ch);
        }
    }
    m.childYosysCount = static_cast<int>(m.descendantYosysPids.size());
    m.procTreeStatus = m.descendantYosysPids.empty() ? "confirmed_none" : "leaked";
    return m;
#endif
}

void writeFile(const fs::path& p, const std::string& s) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
}

int countTempEntries(const fs::path& dir) {
    std::error_code ec;
    int c = 0;
    if (!fs::exists(dir, ec)) return 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        (void)entry;
        ++c;
    }
    return c;
}

} // namespace

int main(int argc, char** argv) {
    int minSeconds = 7200;
    int minRounds = 100;
    fs::path ref23Path;
    fs::path tenKSepSrc;
    fs::path tenKSepInc;
    fs::path workDir;
    fs::path outJsonl;
    fs::path yosysPath;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto nextVal = [&]() -> std::string { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--min-seconds") minSeconds = std::atoi(nextVal().c_str());
        else if (a == "--min-rounds") minRounds = std::atoi(nextVal().c_str());
        else if (a == "--ref23") ref23Path = nextVal();
        else if (a == "--10k-src") tenKSepSrc = nextVal();
        else if (a == "--10k-inc") tenKSepInc = nextVal();
        else if (a == "--work-dir") workDir = nextVal();
        else if (a == "--out-jsonl") outJsonl = nextVal();
        else if (a == "--yosys") yosysPath = nextVal();
    }

    if (ref23Path.empty() || tenKSepSrc.empty() || workDir.empty() || outJsonl.empty()) {
        std::cerr << "Usage: fpga_m3_c_soak_driver --ref23 <dir> --10k-src <dir> --10k-inc <dir> --work-dir <dir> --out-jsonl <file> [--yosys <exe>] [--min-seconds N] [--min-rounds N]\n";
        return 2;
    }

    std::error_code ec;
    fs::create_directories(workDir, ec);
    fs::create_directories(outJsonl.parent_path(), ec);
    const fs::path l2CacheDir = workDir / "l2_cache_ref23";
    const fs::path corruptCacheDir = workDir / "corrupt_l2_cache";
    const fs::path dynProj = workDir / "dyn_edit_proj";
    const fs::path badProj = workDir / "bad_hdl_proj";
    const fs::path dynL2Dir = workDir / "dyn_l2_cache";

    writeFile(dynProj / "cfg.vh", "`define W 8\n");
    writeFile(dynProj / "rom.hex", "01\n02\n");
    writeFile(dynProj / "top.v",
              "`include \"cfg.vh\"\n"
              "module top(input wire a, output wire [`W-1:0] q);\n"
              "  reg [`W-1:0] ram [0:1];\n"
              "  initial $readmemh(\"rom.hex\", ram);\n"
              "  assign q = ram[a];\n"
              "endmodule\n");
    writeFile(badProj / "bad.v", "module broken(input wire a; assign ;\n");

    // Seed clean reference baseline violation count for ref23 (static)
    fpga::analysis::AnalysisOptions refOpts;
    refOpts.standardId = "GJB10157-2021";
    refOpts.enableYosysBackend = false;
    const auto cleanRefRes = fpga::analysis::Analyzer(refOpts).analyzePaths({ref23Path});
    const std::size_t expectedRefViolations = cleanRefRes.violations.size();

    std::ofstream jl(outJsonl, std::ios::binary | std::ios::trunc);
    const auto tStart = std::chrono::steady_clock::now();
    int round = 0;
    int failures = 0;

    for (;;) {
        const double elapsedS = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
        if (round >= minRounds && elapsedS >= static_cast<double>(minSeconds)) break;

        const auto tR0 = std::chrono::steady_clock::now();
        std::string kind;
        bool ok = true;
        std::string compStatus;
        std::size_t violCount = 0;
        std::string note;

        const int slot = round % 7;
        if (slot == 0) {
            kind = "ref23_static";
            fpga::analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = false;
            auto res = fpga::analysis::Analyzer(opts).analyzePaths({ref23Path});
            violCount = res.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(res.completeness.status));
            ok = (res.completeness.complete && violCount == expectedRefViolations);
        } else if (slot == 1) {
            kind = "ref23_yosys_l2";
            fpga::analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            if (!yosysPath.empty()) opts.yosysPath = yosysPath;
            opts.disableYosysCache = false;
            opts.yosysCacheDir = l2CacheDir;
            auto res = fpga::analysis::Analyzer(opts).analyzePaths({ref23Path});
            violCount = res.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(res.completeness.status));
            note = res.yosysCache.outcome + "|spawned=" + (res.yosysProcessSpawned ? "1" : "0");
            ok = (res.completeness.complete && res.yosysBackendState == "succeeded");
#if defined(FPGA_HAS_RUST_KERNEL)
            if (round >= 7 && !res.yosysCache.outcome.empty()) {
                ok = ok && (res.yosysCache.outcome == "hit" && !res.yosysProcessSpawned);
            }
#endif
        } else if (slot == 2) {
            kind = "switch_10k_sep_static";
            fpga::analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = false;
            if (!tenKSepInc.empty()) opts.includeDirectories.push_back(tenKSepInc);
            auto res = fpga::analysis::Analyzer(opts).analyzePaths({tenKSepSrc});
            violCount = res.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(res.completeness.status));
            ok = (res.completeness.complete && res.filesAnalyzed > 0);
        } else if (slot == 3) {
            kind = "dep_edit_and_yosys_invalidate";
            const int wVal = (round % 2 == 0) ? 8 : 16;
            writeFile(dynProj / "cfg.vh", "`define W " + std::to_string(wVal) + "\n");
            writeFile(dynProj / "rom.hex", (wVal == 8) ? "01\n02\n" : "0102\n0304\n");
            fpga::analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            if (!yosysPath.empty()) opts.yosysPath = yosysPath;
            opts.disableYosysCache = false;
            opts.yosysCacheDir = dynL2Dir;
            opts.projectRoot = dynProj;
            const fs::path prevCwd = fs::current_path();
            fs::current_path(dynProj);
            auto res = fpga::analysis::Analyzer(opts).analyzePaths({dynProj / "top.v"});
            fs::current_path(prevCwd);
            violCount = res.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(res.completeness.status));
            note = res.yosysCache.outcome;
            ok = (res.completeness.complete && res.yosysBackendState == "succeeded");
        } else if (slot == 4) {
            kind = "cancel_mid_yosys_and_recover";
            auto tok = std::make_shared<std::atomic<bool>>(false);
            auto stageTok = std::make_shared<std::atomic<int>>(0);
            fpga::analysis::AnalysisOptions opts;
            opts.standardId = "GJB10157-2021";
            opts.enableYosysBackend = true;
            if (!yosysPath.empty()) opts.yosysPath = yosysPath;
            opts.disableYosysCache = true;
            if (!tenKSepInc.empty()) opts.includeDirectories.push_back(tenKSepInc);
            opts.cancelToken = tok;
            opts.activeStageToken = stageTok;
            std::atomic<long long> observedYosysPid{0};
            std::atomic<double> reapMsFromCancel{0.0};
            std::thread canceller([tok, stageTok, &observedYosysPid, &reapMsFromCancel]() {
                const auto waitStart = std::chrono::steady_clock::now();
                // Wait until Yosys stage (4) is actually active AND a live descendant Yosys PID is observed!
                while (std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count() < 15.0) {
                    if (stageTok->load(std::memory_order_acquire) == 4) {
                        const auto pmLive = sampleProcMetrics();
                        if (!pmLive.descendantYosysPids.empty()) {
                            observedYosysPid.store(pmLive.descendantYosysPids.front(), std::memory_order_release);
                            break;
                        }
                    }
                    if (stageTok->load(std::memory_order_acquire) == 5) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
                const auto tCancelStart = std::chrono::steady_clock::now();
                tok->store(true, std::memory_order_release);
                while (std::chrono::duration<double>(std::chrono::steady_clock::now() - tCancelStart).count() < 10.0) {
                    const auto pmAfter = sampleProcMetrics();
                    if (pmAfter.procTreeStatus == "confirmed_none") {
                        reapMsFromCancel.store(
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tCancelStart).count(),
                            std::memory_order_release);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            });
            auto cRes = fpga::analysis::Analyzer(opts).analyzePaths({tenKSepSrc});
            stageTok->store(5, std::memory_order_release);
            canceller.join();
            // Immediate clean recovery on ref23
            auto rRes = fpga::analysis::Analyzer(refOpts).analyzePaths({ref23Path});
            violCount = rRes.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(cRes.completeness.status)) + "->" +
                         std::string(fpga::analysis::completenessStatusName(rRes.completeness.status));
            note = "yosys_pid=" + std::to_string(observedYosysPid.load()) +
                   "|reap_ms=" + std::to_string(static_cast<int>(reapMsFromCancel.load()));
            ok = (cRes.cancelled && observedYosysPid.load() > 0 && rRes.completeness.complete &&
                  rRes.violations.size() == expectedRefViolations);
        } else if (slot == 5) {
            kind = "fault_bad_hdl_and_corrupt_cache";
            // 1. Corrupt cache entry
            fs::create_directories(corruptCacheDir / "v3", ec);
            writeFile(corruptCacheDir / "v3/corrupt_entry.json", "{TRUNCATED_CORRUPT_CACHE");
            fpga::analysis::AnalysisOptions bOpts;
            bOpts.standardId = "GJB10157-2021";
            bOpts.enableYosysBackend = true;
            if (!yosysPath.empty()) bOpts.yosysPath = yosysPath;
            bOpts.disableYosysCache = false;
            bOpts.yosysCacheDir = corruptCacheDir;
            auto badRes = fpga::analysis::Analyzer(bOpts).analyzePaths({badProj / "bad.v"});
            // Must NOT claim complete on broken HDL
            const bool badHandled = (!badRes.completeness.complete);
            // Immediate recovery on clean ref23 with same corrupt cache dir
            auto recRes = fpga::analysis::Analyzer(refOpts).analyzePaths({ref23Path});
            violCount = recRes.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(badRes.completeness.status)) + "->" +
                         std::string(fpga::analysis::completenessStatusName(recRes.completeness.status));
            ok = (badHandled && recRes.completeness.complete && recRes.violations.size() == expectedRefViolations);
        } else {
            kind = "ref23_static_comparable_idle";
            auto res = fpga::analysis::Analyzer(refOpts).analyzePaths({ref23Path});
            violCount = res.violations.size();
            compStatus = std::string(fpga::analysis::completenessStatusName(res.completeness.status));
            ok = (res.completeness.complete && violCount == expectedRefViolations);
        }

        const double roundMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tR0).count();
        // Brief idle settle before sampling memory/fd/child metrics
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const ProcMetrics pm = sampleProcMetrics();
        if (pm.procTreeStatus != "confirmed_none") {
            ok = false;
            note += "|PROC_TREE=" + pm.procTreeStatus + "(" + std::to_string(pm.childYosysCount) + ")";
        }
        if (!ok) ++failures;

        const double nowElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
        jl << "{\"round\":" << round
           << ",\"kind\":\"" << kind << "\""
           << ",\"elapsed_s\":" << std::fixed << std::setprecision(2) << nowElapsed
           << ",\"round_ms\":" << std::setprecision(2) << roundMs
           << ",\"rss_mb\":" << std::setprecision(3) << pm.rssMb
           << ",\"threads\":" << pm.threadCount
           << ",\"open_fds\":" << pm.openFdCount
           << ",\"child_yosys\":" << pm.childYosysCount
           << ",\"proc_tree_status\":\"" << pm.procTreeStatus << "\""
           << ",\"work_entries\":" << countTempEntries(workDir)
           << ",\"violations\":" << violCount
           << ",\"completeness\":\"" << compStatus << "\""
           << ",\"ok\":" << (ok ? "true" : "false")
           << ",\"note\":\"" << note << "\"}\n";
        jl.flush();

        // Pace gently if we are well ahead of minRounds during a long 2h soak so we don't spin CPU unnecessarily
        if (minSeconds >= 600 && round >= 20) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        }
        ++round;
    }

    const double totalS = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
    std::cout << "SOAK FINISHED: rounds=" << round << " elapsed_s=" << totalS << " failures=" << failures << "\n";
    return (failures == 0) ? 0 : 1;
}
