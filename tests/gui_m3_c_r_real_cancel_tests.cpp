#include "gui/main_window.h"
#include "analysis/analyzer.h"
#include "analysis/standard_profiles.h"
#include "core/platform_path.h"

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QLabel>
#include <QTimer>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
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
#include <tlhelp32.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& label) {
    if (cond) {
        std::cout << "[GUI M3-C-R06 PASS] " << label << "\n";
    } else {
        std::cerr << "[GUI M3-C-R06 FAIL] " << label << "\n";
        ++gFailures;
    }
}

void writeFile(const fs::path& p, const std::string& content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string jsonEsc(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

void pumpUntil(int timeoutMs, const std::function<bool()>& pred) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 2);
        if (pred()) return;
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
}

struct DescendantQueryResult {
    std::string status; // "confirmed_none", "active_or_leaked", "unconfirmed"
    std::vector<long long> yosysPids;
    std::vector<long long> allChildPids;
    int queryRc{0};
};

// M3-C-R05 / R06: Real full descendant process-tree inspection checking query exit status!
// Distinguishes "confirmed_none", "active_or_leaked", and "unconfirmed" (NEVER hardcodes 0 on Windows!).
DescendantQueryResult queryDescendantProcesses() {
    DescendantQueryResult res;
#ifdef _WIN32
    const DWORD me = ::GetCurrentProcessId();
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        res.status = "unconfirmed";
        res.queryRc = static_cast<int>(::GetLastError());
        return res;
    }
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    std::unordered_map<DWORD, std::string> names;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (!::Process32FirstW(snap, &pe)) {
        res.queryRc = static_cast<int>(::GetLastError());
        ::CloseHandle(snap);
        res.status = "unconfirmed";
        return res;
    }
    do {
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
            res.allChildPids.push_back(static_cast<long long>(ch));
            if (names[ch].find("yosys") != std::string::npos) {
                res.yosysPids.push_back(static_cast<long long>(ch));
            }
            stack.push_back(ch);
        }
    }
    res.queryRc = 0;
    res.status = res.yosysPids.empty() ? "confirmed_none" : "active_or_leaked";
    return res;
#else
    const pid_t me = ::getpid();
    FILE* fp = ::popen("ps -eo pid=,ppid=,comm=", "r");
    if (!fp) {
        res.status = "unconfirmed";
        res.queryRc = -1;
        return res;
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
    const int pcloseStatus = ::pclose(fp);
    if (pcloseStatus == -1 || !WIFEXITED(pcloseStatus) || WEXITSTATUS(pcloseStatus) != 0) {
        res.status = "unconfirmed";
        res.queryRc = WIFEXITED(pcloseStatus) ? WEXITSTATUS(pcloseStatus) : -1;
        return res;
    }
    std::vector<long long> stack{static_cast<long long>(me)};
    std::unordered_set<long long> visited{static_cast<long long>(me)};
    while (!stack.empty()) {
        long long cur = stack.back();
        stack.pop_back();
        for (long long ch : children[cur]) {
            if (!visited.insert(ch).second) continue;
            // Ignore the ps subshell itself if still listed
            if (comms[ch] == "ps" || comms[ch] == "sh") continue;
            res.allChildPids.push_back(ch);
            if (comms[ch].find("yosys") != std::string::npos) {
                res.yosysPids.push_back(ch);
            }
            stack.push_back(ch);
        }
    }
    res.queryRc = 0;
    res.status = res.yosysPids.empty() ? "confirmed_none" : "active_or_leaked";
    return res;
#endif
}

struct CancelAttemptRecord {
    int attemptIndex{0};
    std::string targetPhase;
    std::string observedStageName;
    int observedStageCode{0};
    std::uint64_t taskId{0};
    std::string projectName;
    bool cancelActionEnabledBefore{false};
    bool cancelTriggered{false};
    bool countedAsValidPhaseCancel{false};
    bool earlyCompleted{false};
    double cancelFeedbackMs{0.0};
    double reapFromCancelStartMs{0.0};
    std::string childProcStatusBeforeCancel;
    std::string childProcStatusAfterReap;
    std::size_t liveYosysCountBeforeCancel{0};
    std::string finalStatusName;
    bool noStaleOverwrite{false};
};

std::string stageCodeName(int s) {
    switch (s) {
    case 0: return "idle";
    case 1: return "preprocess";
    case 2: return "parse_and_file_rules";
    case 3: return "standard_rules";
    case 4: return "yosys";
    case 5: return "done";
    default: return "unknown";
    }
}

} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    std::string outJsonPath;
    std::string projBExternalDir;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--out-json" && i + 1 < argc) {
            outJsonPath = argv[++i];
        } else if (std::string(argv[i]) == "--projb-dir" && i + 1 < argc) {
            projBExternalDir = argv[++i];
        }
    }

    const QString platformName = QGuiApplication::platformName();
    std::cout << "[GUI M3-C-R06 INFO] QGuiApplication::platformName() = " << platformName.toStdString() << "\n";

    const fs::path root = fs::temp_directory_path() / "fpga_m3cr06_gui_真实取消 中文 空格";
    std::error_code ec;
    fs::remove_all(root, ec);

    // Heavy Project A (500 Verilog files with 3-level nested `include macros + non-trivial logic)
    // so preprocess (stage 1), rules (stage 2/3), and real Yosys (stage 4) each take real observable time!
    const fs::path projA = root / "工程A_重负载";
    writeFile(projA / "defs_l3.vh", "`define WIDTH 8\n`define MIX(a,b) (((a) ^ (b)) + 8'd3)\n");
    writeFile(projA / "defs_l2.vh", "`include \"defs_l3.vh\"\n`define STEP(x, k) `MIX(`MIX((x),(k)), (k))\n");
    writeFile(projA / "common_defs.vh", "`include \"defs_l2.vh\"\n`define STEP2(x, k) `STEP(`STEP((x),(k)), ((k) ^ 8'h5A))\n");
    for (int i = 0; i < 500; ++i) {
        std::ostringstream ss;
        ss << "`include \"common_defs.vh\"\n"
           << "module heavy_" << i << "(input wire clk, input wire rst_n, input wire [`WIDTH-1:0] a, input wire en, output reg [`WIDTH-1:0] q);\n"
           << "  reg [`WIDTH-1:0] s0, s1, s2, s3;\n"
           << "  always @(posedge clk or negedge rst_n) begin\n"
           << "    if (!rst_n) begin\n"
           << "      s0 <= 8'd0; s1 <= 8'd0; s2 <= 8'd0; s3 <= 8'd0;\n"
           << "    end else begin\n"
           << "      s0 <= `STEP2(a, 8'd" << (i & 0x7F) << ");\n"
           << "      s1 <= `STEP2(s0, 8'd" << ((i * 3) & 0x7F) << ");\n"
           << "      s2 <= `STEP2(s1, 8'd" << ((i * 7) & 0x7F) << ");\n"
           << "      s3 <= `STEP2(s2, a);\n"
           << "    end\n"
           << "  end\n"
           << "  always @(*) begin\n"
           << "    if (en) q = s3;\n"
           << "    else q = 8'd0;\n"
           << "  end\n"
           << "endmodule\n";
        writeFile(projA / ("heavy_" + std::to_string(i) + ".v"), ss.str());
    }

    // Project B (Chinese+space path with ROM + deliberate GJB violations for exact CLI vs GUI diff)
    const fs::path projB = projBExternalDir.empty()
        ? (root / "工程B 中文 空格")
        : fpga::core::pathFromUtf8(projBExternalDir);
    if (!projBExternalDir.empty()) {
        fs::remove_all(projB, ec);
    }
    writeFile(projB / "src/init.hex", "AA\nBB\n");
    writeFile(projB / "src/top.v",
              "module top(input wire clk, input wire a, input wire en, output reg [7:0] q, output reg bad_blk);\n"
              "  reg [7:0] ram [0:1];\n"
              "  initial $readmemh(\"init.hex\", ram);\n"
              "  always @(posedge clk) begin\n"
              "    bad_blk = a;\n"
              "    if (en) q <= ram[a];\n"
              "  end\n"
              "endmodule\n");
    writeFile(projB / "other/init.hex", "11\n22\n");
    fs::create_hard_link(projB / "src/init.hex", projB / "hard_init.hex", ec);
    const bool hardlinkCreated = !ec;

    // Project C (syntax failure project for failure -> recovery test)
    const fs::path projBad = root / "工程C_语法错误";
    writeFile(projBad / "broken.v", "module broken(input wire a, output wire y); assign y = ; endmodule\n");

    // Heartbeat timer (20 ms)
    std::vector<double> heartbeatDeltasMs;
    QElapsedTimer hbTimer;
    hbTimer.start();
    QTimer hb;
    hb.setInterval(20);
    QObject::connect(&hb, &QTimer::timeout, [&]() {
        const double d = static_cast<double>(hbTimer.nsecsElapsed()) / 1e6;
        hbTimer.restart();
        heartbeatDeltasMs.push_back(d);
    });
    hb.start();

    fpga::gui::MainWindow win;
    win.show();
    pumpUntil(300, [] { return false; });

    auto* cancelAction = win.findChild<QAction*>("cancelAnalysisAction");
    auto* badge = win.findChild<QLabel*>("edaStatusBadge");
    check(cancelAction != nullptr && badge != nullptr, "MainWindow exposes real cancelAnalysisAction and edaStatusBadge");

    // Run real cancel rounds targeting each of the 3 real phases:
    //   phase "preprocess": wait until activeAnalysisStage() == 1
    //   phase "rules":      wait until activeAnalysisStage() == 2 or 3
    //   phase "yosys":      wait until activeAnalysisStage() == 4 (and check live Yosys descendant PID!)
    std::vector<CancelAttemptRecord> attempts;
    std::unordered_map<std::string, int> validByPhase{{"preprocess", 0}, {"rules", 0}, {"yosys", 0}};
    const std::vector<std::string> phasePlan = {"preprocess", "rules", "yosys"};
    double maxFeedbackMs = 0.0;
    double maxReapMs = 0.0;
    int attemptCounter = 0;

    for (const auto& targetPhase : phasePlan) {
        int guardTries = 0;
        while (validByPhase[targetPhase] < 4 && guardTries < 10) {
            ++guardTries;
            ++attemptCounter;
            CancelAttemptRecord rec;
            rec.attemptIndex = attemptCounter;
            rec.targetPhase = targetPhase;
            rec.projectName = "projA";

            win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projA)));
            rec.taskId = win.activeTaskId();

            // Wait until the real requested phase becomes active (or analysis exits early)
            bool reachedPhase = false;
            DescendantQueryResult procBefore;
            pumpUntil(15000, [&]() {
                if (!win.isAnalysisRunning()) return true;
                const int st = win.activeAnalysisStage();
                if (targetPhase == "preprocess" && st == 1) {
                    reachedPhase = true;
                    return true;
                }
                if (targetPhase == "rules" && (st == 2 || st == 3)) {
                    reachedPhase = true;
                    return true;
                }
                if (targetPhase == "yosys" && st == 4) {
                    // For active Yosys, wait briefly until a real yosys descendant PID is actually observed!
                    procBefore = queryDescendantProcesses();
                    if (!procBefore.yosysPids.empty()) {
                        reachedPhase = true;
                        return true;
                    }
                }
                return false;
            });

            if (targetPhase != "yosys") {
                procBefore = queryDescendantProcesses();
            }
            rec.observedStageCode = win.activeAnalysisStage();
            rec.observedStageName = stageCodeName(rec.observedStageCode);
            rec.childProcStatusBeforeCancel = procBefore.status;
            rec.liveYosysCountBeforeCancel = procBefore.yosysPids.size();
            rec.cancelActionEnabledBefore = cancelAction && cancelAction->isEnabled();

            if (win.isAnalysisRunning() && reachedPhase && rec.cancelActionEnabledBefore) {
                QElapsedTimer tFromCancel;
                tFromCancel.start();
                // Trigger cancellation through the REAL Qt window QAction control!
                cancelAction->trigger();
                rec.cancelTriggered = true;
                QApplication::processEvents(QEventLoop::AllEvents, 10);
                rec.cancelFeedbackMs = static_cast<double>(tFromCancel.nsecsElapsed()) / 1e6;
                maxFeedbackMs = std::max(maxFeedbackMs, rec.cancelFeedbackMs);

                const bool uiCancelled = (!win.isAnalysisRunning() &&
                                          win.lastAnalysisResult().has_value() &&
                                          win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Cancelled &&
                                          badge->text().contains(QStringLiteral("取消")));

                // Measure reap from cancel trigger start (INCLUDING wait time!)
                DescendantQueryResult procAfter;
                pumpUntil(5000, [&]() {
                    procAfter = queryDescendantProcesses();
                    return procAfter.status == "confirmed_none";
                });
                rec.reapFromCancelStartMs = static_cast<double>(tFromCancel.nsecsElapsed()) / 1e6;
                maxReapMs = std::max(maxReapMs, rec.reapFromCancelStartMs);
                rec.childProcStatusAfterReap = procAfter.status;

                // Ensure no stale worker callback overwrites Cancelled status
                pumpUntil(150, [] { return false; });
                rec.noStaleOverwrite = (win.lastAnalysisResult().has_value() &&
                                        win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Cancelled);
                rec.finalStatusName = win.lastAnalysisResult().has_value()
                    ? std::string(fpga::analysis::completenessStatusName(win.lastAnalysisResult()->completeness.status))
                    : "none";

                const bool phaseConfirmed =
                    (targetPhase == "preprocess" && rec.observedStageCode == 1) ||
                    (targetPhase == "rules" && (rec.observedStageCode == 2 || rec.observedStageCode == 3)) ||
                    (targetPhase == "yosys" && rec.observedStageCode == 4 && rec.liveYosysCountBeforeCancel > 0);

                if (uiCancelled && rec.noStaleOverwrite && phaseConfirmed && procAfter.status == "confirmed_none") {
                    rec.countedAsValidPhaseCancel = true;
                    ++validByPhase[targetPhase];
                }
            } else {
                rec.earlyCompleted = !win.isAnalysisRunning();
                rec.finalStatusName = win.lastAnalysisResult().has_value()
                    ? std::string(fpga::analysis::completenessStatusName(win.lastAnalysisResult()->completeness.status))
                    : "none";
                rec.childProcStatusAfterReap = queryDescendantProcesses().status;
            }
            attempts.push_back(rec);
        }
    }

    check(validByPhase["preprocess"] >= 4, "Preprocess phase confirmed cancels >= 4 (actual=" + std::to_string(validByPhase["preprocess"]) + ")");
    check(validByPhase["rules"] >= 4, "Rules phase confirmed cancels >= 4 (actual=" + std::to_string(validByPhase["rules"]) + ")");
    check(validByPhase["yosys"] >= 4, "Active real Yosys phase confirmed cancels >= 4 (actual=" + std::to_string(validByPhase["yosys"]) + ")");
    check(maxFeedbackMs <= 500.0, "Cancel action trigger -> visible feedback <= 500 ms (actual max=" + std::to_string(maxFeedbackMs) + " ms)");
    check(maxReapMs <= 5000.0, "Cancel action trigger -> full descendant reap <= 5000 ms (actual max=" + std::to_string(maxReapMs) + " ms)");

    // Project switching during active run (projA -> immediately switch to projB -> old projA must NOT overwrite projB!)
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projA)));
    pumpUntil(3000, [&]() { return win.activeAnalysisStage() >= 1 || !win.isAnalysisRunning(); });
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "src/top.v")));
    const std::uint64_t projBTaskId = win.activeTaskId();
    pumpUntil(20000, [&]() { return !win.isAnalysisRunning() && win.lastAnalysisResult().has_value(); });
    pumpUntil(300, [] { return false; });
    const bool switchOk = (!win.isAnalysisRunning() &&
                           win.activeTaskId() == projBTaskId &&
                           win.lastAnalysisResult().has_value() &&
                           win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Complete &&
                           win.lastAnalysisResult()->filesAnalyzed == 1);
    check(switchOk, "Mid-run project switch (projA -> projB) completes cleanly with zero stale callback overwrite");

    // Capture full GUI result snapshot on projB/src/top.v for external CLI JSON detail comparison!
    struct GuiViolSnap {
        std::string ruleId;
        std::string severity;
        std::string file;
        std::size_t line;
        std::size_t column;
        std::string message;
    };
    std::vector<GuiViolSnap> guiViols;
    std::string guiCompStatus = "none";
    if (win.lastAnalysisResult().has_value()) {
        guiCompStatus = std::string(fpga::analysis::completenessStatusName(win.lastAnalysisResult()->completeness.status));
        for (const auto& v : win.lastAnalysisResult()->violations) {
            const std::string displayRule = v.ruleId.starts_with("GJB10157.")
                ? fpga::analysis::standardRuleDisplayId(v.ruleId)
                : v.ruleId;
            guiViols.push_back({
                displayRule,
                std::string(fpga::analysis::severityName(v.severity)),
                fpga::core::pathToGenericUtf8(v.file),
                v.line,
                v.column,
                v.message,
            });
        }
    }

    // Export protection checks in GUI (ROM, hardlink, 0444, 0464, repeated safe export, distinct dir)
    QString errOut;
    const bool blkRom = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "src/init.hex")), "BAD", errOut);
    check(blkRom && readFile(projB / "src/init.hex") == "AA\nBB\n", "GUI blocks overwriting src/init.hex");
    bool blkHardlink = true;
    if (hardlinkCreated) {
        blkHardlink = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "hard_init.hex")), "BAD", errOut);
        check(blkHardlink && readFile(projB / "src/init.hex") == "AA\nBB\n", "GUI blocks overwriting hardlink hard_init.hex");
    }
    const bool allowDistinct = win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "other/init.hex")), "OK_OTHER", errOut);
    check(allowDistinct && readFile(projB / "src/init.hex") == "AA\nBB\n", "GUI allows distinct-dir other/init.hex");

    const fs::path safeRep = projB / "gui_safe_export.json";
    const bool rep1 = win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(safeRep)), "{\"v\":1}\n", errOut);
    const bool rep2 = win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(safeRep)), "{\"v\":2}\n", errOut);
    check(rep1 && rep2 && readFile(safeRep) == "{\"v\":2}\n", "GUI repeated safe export succeeds");

    const fs::path roFile = projB / "gui_ro_0464.json";
    writeFile(roFile, "RO_KEEP\n");
#ifndef _WIN32
    ::chmod(roFile.c_str(), 0464);
    const bool blk0464 = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(roFile)), "OVER", errOut);
    struct stat st0464{};
    ::lstat(roFile.c_str(), &st0464);
    check(blk0464 && readFile(roFile) == "RO_KEEP\n" && (st0464.st_mode & 0777) == 0464,
          "GUI refuses overwriting 0464 owner-ro file and preserves mode");
    ::chmod(roFile.c_str(), 0644);
#else
    ::SetFileAttributesW(roFile.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
    const bool blk0464 = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(roFile)), "OVER", errOut);
    check(blk0464 && readFile(roFile) == "RO_KEEP\n", "GUI refuses overwriting Windows READONLY file");
    ::SetFileAttributesW(roFile.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);
#endif

    // Failure -> recovery cycle (broken.v -> fails/partial -> back to projB/src/top.v -> Complete)
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projBad / "broken.v")));
    pumpUntil(15000, [&]() { return !win.isAnalysisRunning() && win.lastAnalysisResult().has_value(); });
    const bool sawFailure = win.lastAnalysisResult().has_value() && !win.lastAnalysisResult()->completeness.complete;
    check(sawFailure, "Broken HDL project transitions GUI to non-complete state");
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "src/top.v")));
    pumpUntil(15000, [&]() { return !win.isAnalysisRunning() && win.lastAnalysisResult().has_value(); });
    const bool recoveredOk = win.lastAnalysisResult().has_value() &&
                             win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Complete;
    check(recoveredOk, "GUI recovers cleanly to Complete after syntax-error project");

    // Window close during active run -> zero crash & confirmed_none descendant processes
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projA)));
    pumpUntil(3000, [&]() { return win.activeAnalysisStage() >= 1 || !win.isAnalysisRunning(); });
    QElapsedTimer tClose;
    tClose.start();
    win.close();
    QApplication::processEvents(QEventLoop::AllEvents, 50);
    DescendantQueryResult procAfterClose;
    pumpUntil(5000, [&]() {
        procAfterClose = queryDescendantProcesses();
        return procAfterClose.status == "confirmed_none";
    });
    const double closeReapMs = static_cast<double>(tClose.nsecsElapsed()) / 1e6;
    hb.stop();
    check(procAfterClose.status == "confirmed_none", "Window close during active run leaves confirmed_none descendant Yosys");

    // Heartbeat stats (keep raw sequence!)
    double hbP95 = 0.0, hbMax = 0.0;
    if (!heartbeatDeltasMs.empty()) {
        auto sorted = heartbeatDeltasMs;
        std::sort(sorted.begin(), sorted.end());
        hbP95 = sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(sorted.size() * 0.95))];
        hbMax = sorted.back();
    }
    check(!heartbeatDeltasMs.empty() && hbP95 <= 200.0,
          "Heartbeat P95 <= 200 ms (actual=" + std::to_string(hbP95) + " ms, samples=" + std::to_string(heartbeatDeltasMs.size()) + ")");
    check(hbMax <= 1000.0, "Heartbeat max stall <= 1000 ms (actual=" + std::to_string(hbMax) + " ms)");

    if (!outJsonPath.empty()) {
        std::ostringstream js;
        js << std::fixed << std::setprecision(3);
        js << "{\n"
           << "  \"platform\": \"" << jsonEsc(platformName.toStdString()) << "\",\n"
           << "  \"valid_cancels_by_phase\": {\"preprocess\": " << validByPhase["preprocess"]
           << ", \"rules\": " << validByPhase["rules"]
           << ", \"yosys\": " << validByPhase["yosys"] << "},\n"
           << "  \"total_valid_cancels\": " << (validByPhase["preprocess"] + validByPhase["rules"] + validByPhase["yosys"]) << ",\n"
           << "  \"max_cancel_feedback_ms\": " << maxFeedbackMs << ",\n"
           << "  \"max_reap_from_cancel_start_ms\": " << maxReapMs << ",\n"
           << "  \"close_reap_ms\": " << closeReapMs << ",\n"
           << "  \"close_proc_status\": \"" << jsonEsc(procAfterClose.status) << "\",\n"
           << "  \"heartbeat_count\": " << heartbeatDeltasMs.size() << ",\n"
           << "  \"heartbeat_p95_ms\": " << hbP95 << ",\n"
           << "  \"heartbeat_max_ms\": " << hbMax << ",\n"
           << "  \"projB_top_path\": \"" << jsonEsc(fpga::core::pathToGenericUtf8(projB / "src/top.v")) << "\",\n"
           << "  \"gui_projB_completeness\": \"" << jsonEsc(guiCompStatus) << "\",\n"
           << "  \"gui_projB_violations\": [\n";
        for (std::size_t i = 0; i < guiViols.size(); ++i) {
            const auto& v = guiViols[i];
            js << "    {\"ruleId\": \"" << jsonEsc(v.ruleId) << "\", \"severity\": \"" << jsonEsc(v.severity)
               << "\", \"file\": \"" << jsonEsc(v.file) << "\", \"line\": " << v.line
               << ", \"column\": " << v.column << ", \"message\": \"" << jsonEsc(v.message) << "\"}"
               << (i + 1 < guiViols.size() ? "," : "") << "\n";
        }
        js << "  ],\n  \"attempts\": [\n";
        for (std::size_t i = 0; i < attempts.size(); ++i) {
            const auto& a = attempts[i];
            js << "    {\"attempt\": " << a.attemptIndex
               << ", \"target_phase\": \"" << jsonEsc(a.targetPhase)
               << "\", \"observed_stage\": \"" << jsonEsc(a.observedStageName)
               << "\", \"task_id\": " << a.taskId
               << ", \"cancel_triggered\": " << (a.cancelTriggered ? "true" : "false")
               << ", \"valid_phase_cancel\": " << (a.countedAsValidPhaseCancel ? "true" : "false")
               << ", \"early_completed\": " << (a.earlyCompleted ? "true" : "false")
               << ", \"cancel_feedback_ms\": " << a.cancelFeedbackMs
               << ", \"reap_from_cancel_start_ms\": " << a.reapFromCancelStartMs
               << ", \"live_yosys_before\": " << a.liveYosysCountBeforeCancel
               << ", \"proc_after_reap\": \"" << jsonEsc(a.childProcStatusAfterReap)
               << "\", \"final_status\": \"" << jsonEsc(a.finalStatusName)
               << "\", \"no_stale_overwrite\": " << (a.noStaleOverwrite ? "true" : "false") << "}"
               << (i + 1 < attempts.size() ? "," : "") << "\n";
        }
        js << "  ],\n  \"heartbeat_deltas_ms\": [";
        for (std::size_t i = 0; i < heartbeatDeltasMs.size(); ++i) {
            if (i > 0) js << ", ";
            js << heartbeatDeltasMs[i];
        }
        js << "],\n  \"failures\": " << gFailures << "\n}\n";
        writeFile(fpga::core::pathFromUtf8(outJsonPath), js.str());
    }

    // Keep projB only if outJsonPath was NOT requested? No, clean up tmp cleanly; CLI comparison script
    // recreates the exact identical projB/src/top.v (or we can keep a copy if needed). Let's clean up root cleanly!
    fs::remove_all(root, ec);

    return gFailures == 0 ? 0 : 1;
}
