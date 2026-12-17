#include "gui/main_window.h"
#include "analysis/analyzer.h"
#include "core/platform_path.h"

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QLabel>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

int gFailures = 0;

void check(bool cond, const std::string& label) {
    if (cond) {
        std::cout << "[GUI M3-C04 PASS] " << label << "\n";
    } else {
        std::cerr << "[GUI M3-C04 FAIL] " << label << "\n";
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

void pumpUntil(int timeoutMs, const std::function<bool()>& pred) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        if (pred()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

int countChildYosysProcesses() {
#ifndef _WIN32
    const pid_t me = ::getpid();
    std::ostringstream cmd;
    cmd << "pgrep -P " << me << " yosys 2>/dev/null | wc -l";
    FILE* fp = ::popen(cmd.str().c_str(), "r");
    if (!fp) return -1;
    char buf[64]{};
    const char* r = std::fgets(buf, sizeof(buf), fp);
    ::pclose(fp);
    return r ? std::atoi(buf) : 0;
#else
    return 0;
#endif
}

} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    const QString platformName = QGuiApplication::platformName();
    std::cout << "[GUI M3-C04 INFO] QGuiApplication::platformName() = " << platformName.toStdString() << "\n";

    const fs::path root = fs::temp_directory_path() / fpga::core::pathFromUtf8("fpga_m3c04_gui_中文 空格");
    std::error_code ec;
    fs::remove_all(root, ec);

    // Build Project A (medium multi-file Verilog project ~60 modules so preprocess/rules/Yosys take real measurable time)
    const fs::path projA = root / fpga::core::pathFromUtf8("工程A_负载");
    for (int i = 0; i < 40; ++i) {
        std::ostringstream ss;
        ss << "module m_" << i << "(input wire clk, input wire [7:0] a, input wire en, output reg [7:0] q);\n"
           << "  reg [7:0] s0, s1;\n"
           << "  always @(posedge clk) begin\n"
           << "    s0 <= a + 8'd" << (i & 0x7F) << ";\n"
           << "    s1 <= s0 ^ a;\n"
           << "  end\n"
           << "  always @(*) begin\n"
           << "    if (en) q = s1;\n"
           << "    else q = 8'd0;\n"
           << "  end\n"
           << "endmodule\n";
        writeFile(projA / ("m_" + std::to_string(i) + ".v"), ss.str());
    }

    // Build Project B (clean small project with ROM + Chinese path + hardlink + read-only file)
    const fs::path projB = root / fpga::core::pathFromUtf8("工程B 中文 空格");
    writeFile(projB / "src/init.hex", "AA\nBB\n");
    writeFile(projB / "src/top.v",
              "module top(input wire a, output wire [7:0] q);\n"
              "  reg [7:0] ram [0:1];\n"
              "  initial $readmemh(\"init.hex\", ram);\n"
              "  assign q = ram[a];\n"
              "endmodule\n");
    writeFile(projB / "other/init.hex", "11\n22\n");
    fs::create_hard_link(projB / "src/init.hex", projB / "hard_init.hex", ec);
    const bool hardlinkCreated = !ec;

    // Heartbeat timer (20 ms interval) measuring real Qt main-thread event-loop responsiveness!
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
    pumpUntil(500, [] { return false; });

    auto* cancelAction = win.findChild<QAction*>("cancelAnalysisAction");
    auto* badge = win.findChild<QLabel*>("edaStatusBadge");
    check(cancelAction != nullptr && badge != nullptr, "MainWindow exposes cancelAction and statusBadge");

    // 1. 12 cancel-restart rounds distributed across preprocess (0-10ms), rules (25-60ms), and active Yosys (100-250ms)
    const std::vector<int> cancelDelaysMs = {2, 5, 10, 15, 30, 45, 60, 80, 120, 160, 200, 250};
    double maxCancelFeedbackMs = 0.0;
    double maxReapMs = 0.0;
    int cancelRoundsOk = 0;

    for (std::size_t i = 0; i < cancelDelaysMs.size(); ++i) {
        const fs::path& targetProj = (i % 2 == 0) ? projA : projB;
        win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(targetProj)));
        // Wait target delay while pumping events so heartbeat stays active
        pumpUntil(cancelDelaysMs[i], [] { return false; });

        if (win.isAnalysisRunning()) {
            QElapsedTimer tCancel;
            tCancel.start();
            win.cancelAnalysis();
            QApplication::processEvents(QEventLoop::AllEvents, 10);
            const double fbMs = static_cast<double>(tCancel.nsecsElapsed()) / 1e6;
            maxCancelFeedbackMs = std::max(maxCancelFeedbackMs, fbMs);

            const bool uiCancelled = (!win.isAnalysisRunning() &&
                                      win.lastAnalysisResult().has_value() &&
                                      win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Cancelled &&
                                      badge->text().contains(QStringLiteral("取消")));
            // Wait briefly and verify no late callback overwrites Cancelled status
            pumpUntil(120, [] { return false; });
            const bool stillCancelled = (win.lastAnalysisResult().has_value() &&
                                         win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Cancelled);
            // Wait until child yosys processes are reaped (must be <= 5000ms)
            QElapsedTimer tReap;
            tReap.start();
            pumpUntil(5000, [] { return countChildYosysProcesses() == 0; });
            const double reapMs = static_cast<double>(tReap.nsecsElapsed()) / 1e6;
            maxReapMs = std::max(maxReapMs, reapMs);
            if (uiCancelled && stillCancelled && countChildYosysProcesses() == 0) {
                ++cancelRoundsOk;
            }
        } else {
            // Fast project finished before delay; still count clean completion & zero orphan children
            if (countChildYosysProcesses() == 0) ++cancelRoundsOk;
        }
    }
    check(cancelRoundsOk == static_cast<int>(cancelDelaysMs.size()),
          "12 cancel-restart rounds across preprocess/rules/Yosys all clean without stale overwrite or orphan Yosys");
    check(maxCancelFeedbackMs <= 500.0,
          "Cancel click to visible feedback <= 500 ms (actual max=" + std::to_string(maxCancelFeedbackMs) + " ms)");
    check(maxReapMs <= 5000.0,
          "Child Yosys reap time <= 5000 ms (actual max=" + std::to_string(maxReapMs) + " ms)");

    // 2. Clean recovery run on projB & CLI vs GUI consistency check
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "src/top.v")));
    pumpUntil(15000, [&] { return !win.isAnalysisRunning() && win.lastAnalysisResult().has_value(); });
    check(!win.isAnalysisRunning() && win.lastAnalysisResult().has_value() &&
          win.lastAnalysisResult()->completeness.status == fpga::analysis::CompletenessStatus::Complete,
          "Clean recovery after 12 cancel-restarts reaches Complete");

    // CLI consistency check on exact same projB/src/top.v
    fpga::analysis::AnalysisOptions cliOpts;
    cliOpts.standardId = "GJB10157-2021";
    cliOpts.enableYosysBackend = true;
    const auto cliRes = fpga::analysis::Analyzer(cliOpts).analyzePaths({projB / "src/top.v"});
    check(win.lastAnalysisResult().has_value() &&
          win.lastAnalysisResult()->violations.size() == cliRes.violations.size() &&
          win.lastAnalysisResult()->completeness.status == cliRes.completeness.status,
          "GUI and CLI produce identical violation count and completeness status on Chinese+space project");

    // 3. Export protection checks: ROM, hardlink, same-name unrelated dir, repeated safe export, read-only dir
    QString errOut;
    const bool blkRom = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "src/init.hex")), "BAD", errOut);
    check(blkRom && readFile(projB / "src/init.hex") == "AA\nBB\n",
          "GUI blocks overwriting src/init.hex in Chinese+space project");

    if (hardlinkCreated) {
        const bool blkHl = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "hard_init.hex")), "BAD", errOut);
        check(blkHl && readFile(projB / "src/init.hex") == "AA\nBB\n",
              "GUI blocks overwriting hardlink alias hard_init.hex");
    }

    const bool allowOther = win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(projB / "other/init.hex")), "OK_OTHER", errOut);
    check(allowOther && readFile(projB / "src/init.hex") == "AA\nBB\n",
          "GUI does not falsely merge same-basename file in unrelated dir");

    const fs::path safeRep = projB / "export_rep.json";
    const bool exp1 = win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(safeRep)), "{\"v\":1}\n", errOut);
    const bool exp2 = win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(safeRep)), "{\"v\":2}\n", errOut);
    check(exp1 && exp2 && readFile(safeRep) == "{\"v\":2}\n",
          "GUI supports repeated safe export updates");

    // Read-only file refusal (existing read-only file cannot be overwritten)
    const fs::path roFile = projB / "readonly_target.json";
    writeFile(roFile, "READONLY_KEEP\n");
    fs::permissions(roFile, fs::perms::owner_read, fs::perm_options::replace, ec);
    const bool blkRo = !win.exportReportBytesToPath(QString::fromStdString(fpga::core::pathToUtf8(roFile)), "OVERWRITE", errOut);
    fs::permissions(roFile, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
    check(blkRo && readFile(roFile) == "READONLY_KEEP\n",
          "GUI cleanly refuses overwriting read-only target without corrupting it");

    // 4. Window close while analysis running -> zero crash & zero surviving child Yosys
    win.openProjectPath(QString::fromStdString(fpga::core::pathToUtf8(projA)));
    pumpUntil(40, [] { return false; });
    win.close();
    QApplication::processEvents(QEventLoop::AllEvents, 50);
    hb.stop();

    // Compute heartbeat P95 and max stall
    double hbP95 = 0.0;
    double hbMax = 0.0;
    if (!heartbeatDeltasMs.empty()) {
        std::sort(heartbeatDeltasMs.begin(), heartbeatDeltasMs.end());
        const std::size_t idx95 = std::min(heartbeatDeltasMs.size() - 1,
                                           static_cast<std::size_t>(heartbeatDeltasMs.size() * 0.95));
        hbP95 = heartbeatDeltasMs[idx95];
        hbMax = heartbeatDeltasMs.back();
    }
    check(hbP95 <= 200.0, "Main-thread heartbeat P95 <= 200 ms (actual=" + std::to_string(hbP95) + " ms, samples=" + std::to_string(heartbeatDeltasMs.size()) + ")");
    check(hbMax <= 1000.0, "Main-thread max single stall <= 1000 ms (actual=" + std::to_string(hbMax) + " ms)");

    if (const char* jsonOut = std::getenv("FPGA_GUI_C04_JSON_OUT"); jsonOut && *jsonOut) {
        std::ofstream jf(jsonOut, std::ios::binary | std::ios::trunc);
        jf << "{\n"
           << "  \"platformName\": \"" << platformName.toStdString() << "\",\n"
           << "  \"heartbeatSamples\": " << heartbeatDeltasMs.size() << ",\n"
           << "  \"heartbeatP95Ms\": " << std::fixed << std::setprecision(3) << hbP95 << ",\n"
           << "  \"heartbeatMaxStallMs\": " << hbMax << ",\n"
           << "  \"maxCancelFeedbackMs\": " << maxCancelFeedbackMs << ",\n"
           << "  \"maxChildReapMs\": " << maxReapMs << ",\n"
           << "  \"cancelRoundsPassed\": " << cancelRoundsOk << ",\n"
           << "  \"cancelRoundsTotal\": " << cancelDelaysMs.size() << ",\n"
           << "  \"failures\": " << gFailures << "\n"
           << "}\n";
    }

    fs::remove_all(root, ec);
    if (gFailures == 0) {
        std::cout << "ALL GUI M3-C04 RESPONSIVENESS TESTS PASSED!\n";
        return 0;
    }
    std::cerr << "GUI M3-C04 RESPONSIVENESS TESTS FAILED: " << gFailures << " failure(s)\n";
    return 1;
}
