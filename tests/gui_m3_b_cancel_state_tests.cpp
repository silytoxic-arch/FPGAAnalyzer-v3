#include "gui/main_window.h"
#include "analysis/completeness.h"
#include "core/platform_path.h"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QLabel>
#include <QPushButton>
#include <QStatusBar>
#include <QThread>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string_view>

namespace fs = std::filesystem;
using namespace fpga;

namespace {

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[GUI M3-B FAIL] " << msg << '\n';
        ++g_failures;
    } else {
        std::cout << "[GUI M3-B PASS] " << msg << '\n';
    }
}

void writeFile(const fs::path& p, std::string_view text) {
    if (p.has_parent_path()) fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void waitUntilIdle(gui::MainWindow& win, int timeoutMs = 15000) {
    QElapsedTimer timer;
    timer.start();
    while (win.isAnalysisRunning() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(10);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

bool hasExplicitPlatformArg(int argc, char* argv[]) {
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "-platform") return true;
    }
    return false;
}

} // namespace

int main(int argc, char* argv[]) {
    // M3-B-R06: Respect explicit -platform (e.g. cocoa) or QT_QPA_PLATFORM; only default to offscreen when unset.
    if (!hasExplicitPlatformArg(argc, argv) && !qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication app(argc, argv);
    std::cout << "[GUI M3-B INFO] QGuiApplication::platformName() = "
              << QGuiApplication::platformName().toStdString() << '\n';

    const auto tmpRoot = fs::temp_directory_path() /
        ("fpga_gui_m3_b_tests_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto proj1 = tmpRoot / "proj1";
    const auto proj2 = tmpRoot / "proj2";
    const std::string kDefsContent = "`define N 8\n";
    writeFile(proj1 / "defs.vh", kDefsContent);
    const std::string kRomContent = "01\n02\n";
    writeFile(proj1 / "init.hex", kRomContent);
    const std::string kClean1Content =
        "// FILE_NAME   : clean1.v\n"
        "// AUTHOR      : tester\n"
        "// REV_DATE    : 2026-12-15\n"
        "// Description : clean\n"
        "// History     : v1\n"
        "`include \"defs.vh\"\n"
        "module clean1(input wire a, output wire [`N-1:0] y);\n"
        "  parameter FILE = \"init.hex\";\n"
        "  reg [`N-1:0] mem [0:1];\n"
        "  initial $readmemh(FILE, mem);\n"
        "  assign y = mem[a];\n"
        "endmodule\n";
    writeFile(proj1 / "clean1.v", kClean1Content);
    writeFile(proj2 / "clean2.v",
        "// FILE_NAME   : clean2.v\n"
        "// AUTHOR      : tester\n"
        "// REV_DATE    : 2026-12-15\n"
        "// Description : clean2\n"
        "// History     : v1\n"
        "module clean2(input wire a, output wire y); assign y = ~a; endmodule\n");

    {
        gui::MainWindow win;
        auto* cancelAction = win.findChild<QAction*>("cancelAnalysisAction");
        auto* cancelBtn = win.findChild<QPushButton*>("cancelAnalysisButton");
        auto* autoFixAction = win.findChild<QAction*>("autoFixAction");
        auto* exportHtmlAction = win.findChild<QAction*>("exportHtmlAction");
        auto* statusBadge = win.findChild<QLabel*>("edaStatusBadge");

        check(cancelAction != nullptr && cancelBtn != nullptr,
              "GUI exposes cancelAnalysisAction and cancelAnalysisButton");
        check(autoFixAction != nullptr && statusBadge != nullptr,
              "GUI exposes autoFixAction and persistent edaStatusBadge");

        // 1. Complete run (Success)
        win.openSourceFiles({QString::fromStdString(core::pathToUtf8(proj1 / "clean1.v"))});
        waitUntilIdle(win);
        check(win.lastAnalysisResult().has_value() && win.lastAnalysisResult()->completeness.complete,
              "GUI state 1 (Success): complete run finishes with completeness.complete == true");
        check(autoFixAction->isEnabled(), "GUI state 1: autoFixAction enabled on complete result");
        check(statusBadge->text().contains(QStringLiteral("分析完整")),
              "GUI state 1: persistent statusBadge shows complete");

        // 1b. M3-B-R01 & R04 GUI Export Write Guard: refuse overwriting clean1.v and included defs.vh, allow report.html twice!
        {
            QString exportErr;
            const QByteArray dummyHtml("<html><body>test report</body></html>");
            const bool blockedSrc = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(proj1 / "clean1.v")), dummyHtml, exportErr);
            check(!blockedSrc && readFile(proj1 / "clean1.v") == kClean1Content,
                  "GUI R01: refuses overwriting explicit HDL source clean1.v (content intact)");

            const bool blockedHdr = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(proj1 / "defs.vh")), dummyHtml, exportErr);
            check(!blockedHdr && readFile(proj1 / "defs.vh") == kDefsContent,
                  "GUI R01: refuses overwriting resolved included header defs.vh (content intact)");

            const bool blockedRom = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(proj1 / "init.hex")), dummyHtml, exportErr);
            check(!blockedRom && readFile(proj1 / "init.hex") == kRomContent,
                  "GUI F01: refuses overwriting parameterized ROM init.hex (content intact)");

            const auto safeReport = proj1 / "gui_report.html";
            const bool safeOk1 = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(safeReport)), dummyHtml, exportErr);
            const QByteArray dummyHtml2("<html><body>updated report v2</body></html>");
            const bool safeOk2 = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(safeReport)), dummyHtml2, exportErr);
            check(safeOk1 && safeOk2 && readFile(safeReport) == "<html><body>updated report v2</body></html>",
                  "GUI R04: allows repeated legitimate report export inside project directory");
        }

        // 2. Cancel & repeated cancel (Success -> Cancel)
        win.triggerAnalysis();
        const auto cancelledTaskId = win.activeTaskId();
        win.cancelAnalysis();
        win.cancelAnalysis(); // Repeated cancel must stay safe and idempotent!
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        check(!win.isAnalysisRunning(), "GUI state 2 (Cancel): cancelAnalysis clears running state promptly");
        check(win.lastAnalysisResult().has_value() &&
              win.lastAnalysisResult()->completeness.status == analysis::CompletenessStatus::Cancelled,
              "GUI state 2: lastResult reflects Cancelled status");
        check(!autoFixAction->isEnabled(), "GUI state 2: autoFixAction disabled on Cancelled");
        if (exportHtmlAction) {
            check(!exportHtmlAction->isEnabled(), "GUI state 2: exportHtmlAction disabled on Cancelled");
        }
        check(statusBadge->text().contains(QStringLiteral("已取消")),
              "GUI state 2: statusBadge shows Cancelled");

        // 3. Late callback discard (old taskId MUST NOT overwrite current cancelled/new state!)
        {
            analysis::AnalysisResult staleOk;
            staleOk.standardId = "GJB10157-2021";
            staleOk.filesAnalyzed = 1;
            staleOk.rulesStageExecuted = true;
            staleOk.completeness.status = analysis::CompletenessStatus::Complete;
            staleOk.completeness.complete = true;
            staleOk.completeness.eligibleForProjectGate = true;
            win.applyCompletedAnalysisTask(cancelledTaskId, std::move(staleOk));
            check(win.lastAnalysisResult().has_value() &&
                  win.lastAnalysisResult()->completeness.status == analysis::CompletenessStatus::Cancelled,
                  "GUI state 3: late callback from cancelled taskId is strictly discarded");
        }

        // 4. Zero-violation non-complete (partial) -> autoFix disabled, export allowed with warning, badge shows partial!
        {
            analysis::AnalysisResult partialZero;
            partialZero.standardId = "GJB10157-2021";
            partialZero.filesAnalyzed = 1;
            partialZero.rulesStageExecuted = true;
            partialZero.yosysBackendRequested = true;
            partialZero.yosysBackendState = "failed";
            partialZero.completeness.status = analysis::CompletenessStatus::Partial;
            partialZero.completeness.complete = false;
            partialZero.completeness.eligibleForProjectGate = false;
            partialZero.completeness.reasons.push_back(
                {"yosys_synthesis_failed", "yosys", "yosys", "injected zero-violation partial"});
            win.applyCompletedAnalysisTask(win.activeTaskId(), std::move(partialZero));
            check(!autoFixAction->isEnabled(), "GUI state 4: autoFixAction disabled on zero-violation partial");
            if (exportHtmlAction) {
                check(exportHtmlAction->isEnabled(), "GUI state 4: partial report export remains enabled with warning");
            }
            check(statusBadge->text().contains(QStringLiteral("部分完成")),
                  "GUI state 4: statusBadge shows Partial on zero-violation partial");
        }

        // 5. Failed state (Cancel -> Failed) -> export & autoFix both disabled!
        {
            analysis::AnalysisResult failedRes;
            failedRes.standardId = "GJB10157-2021";
            failedRes.fatalFailure = true;
            failedRes.completeness.status = analysis::CompletenessStatus::Failed;
            failedRes.completeness.complete = false;
            failedRes.completeness.eligibleForProjectGate = false;
            failedRes.completeness.reasons.push_back(
                {"analysis_error", "discovery", "project", "injected failure"});
            win.applyCompletedAnalysisTask(win.activeTaskId(), std::move(failedRes));
            check(!autoFixAction->isEnabled(), "GUI state 5 (Failed): autoFixAction disabled on Failed");
            if (exportHtmlAction) {
                check(!exportHtmlAction->isEnabled(), "GUI state 5: exportHtmlAction disabled on Failed");
            }
            check(statusBadge->text().contains(QStringLiteral("分析失败")),
                  "GUI state 5: statusBadge shows Failed");
            QString exportErr;
            check(!win.exportReportBytesToPath(
                      QString::fromStdString(core::pathToUtf8(proj1 / "blocked_failed.html")),
                      QByteArray("x"), exportErr),
                  "GUI state 5: exportReportBytesToPath refuses export while Failed");
        }

        // 6. Switch project mid-run & recover to Complete (Failed -> Success)
        win.triggerAnalysis();
        win.openProjectPath(QString::fromStdString(core::pathToUtf8(proj2)));
        waitUntilIdle(win);
        check(win.lastAnalysisResult().has_value() && win.lastAnalysisResult()->completeness.complete,
              "GUI state 6 (Success recovery): switching project mid-run recovers cleanly to Complete");
        check(autoFixAction->isEnabled(), "GUI state 6: autoFixAction re-enabled on clean Complete");

        // 6b. M3-B-CLOSE-01: Cross-file `# (.FILE("init.hex"))` & `#/*foo*/(` ROM export protection in GUI
        {
            const fs::path projClose01 = tmpRoot / "proj_close01_gui";
            fs::create_directories(projClose01);
            writeFile(projClose01 / "default.hex", "11\n22\n");
            writeFile(projClose01 / "init.hex", "AA\nBB\n");
            writeFile(projClose01 / "child.v",
                "module child(input wire a, output wire [7:0] q);\n"
                "  parameter FILE = \"default.hex\";\n"
                "  reg [7:0] mem [0:1];\n"
                "  initial $readmemh(FILE, mem);\n"
                "  assign q = mem[a];\n"
                "endmodule\n");
            writeFile(projClose01 / "main.v",
                "module top(input wire a, output wire [7:0] q);\n"
                "  child # /*gui*/ (.FILE(\"init.hex\")) u(a,q);\n"
                "endmodule\n");
            win.openProjectPath(QString::fromStdString(core::pathToUtf8(projClose01)));
            waitUntilIdle(win);
            QString exportErr;
            const bool initBlocked = !win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(projClose01 / "init.hex")),
                QByteArray("SHOULD_NOT_OVERWRITE"), exportErr);
            std::ifstream ifsInit(projClose01 / "init.hex", std::ios::binary);
            const std::string initAfter((std::istreambuf_iterator<char>(ifsInit)), {});
            check(initBlocked && initAfter == "AA\nBB\n",
                  "GUI CLOSE-01: exportReportBytesToPath blocks overwriting cross-file #/*gui*/( ROM init.hex");
        }

        // 6c. M3-B-PATCH-01 (T05): 256 distinct wrap->child instances with target init.hex at last position
        {
            const fs::path projPatch01 = tmpRoot / "proj_patch01_256_last_gui";
            fs::create_directories(projPatch01);
            writeFile(projPatch01 / "default.hex", "AA\n55\n");
            writeFile(projPatch01 / "init.hex", "DE\nAD\n");
            writeFile(projPatch01 / "child.v",
                "module child(input wire a, output wire [7:0] q);\n"
                "  parameter FILE = \"default.hex\";\n"
                "  reg [7:0] mem [0:1];\n"
                "  initial $readmemh(FILE, mem);\n"
                "  assign q = mem[a];\n"
                "endmodule\n");
            writeFile(projPatch01 / "wrap.v",
                "module wrap #(parameter P = \"default.hex\")\n"
                "  (input wire a, output wire [7:0] q);\n"
                "  child #(.FILE(P)) c(a, q);\n"
                "endmodule\n");
            std::ostringstream top256;
            top256 << "module top(input wire a, output wire [7:0] q);\n";
            for (int idx = 0; idx < 255; ++idx) {
                const std::string rname = "r" + std::to_string(idx) + ".hex";
                writeFile(projPatch01 / rname, "12\n34\n");
                top256 << "  wrap #(.P(\"" << rname << "\")) w" << idx << "(a,);\n";
            }
            top256 << "  wrap #(.P(\"init.hex\")) last(a, q);\n"
                   << "endmodule\n";
            writeFile(projPatch01 / "top.v", top256.str());
            std::error_code symEc;
            const fs::path symInit = projPatch01 / "link_init.hex";
            fs::create_symlink(projPatch01 / "init.hex", symInit, symEc);
            const bool madeSym = !symEc;

            win.openProjectPath(QString::fromStdString(core::pathToUtf8(projPatch01)));
            waitUntilIdle(win);
            check(win.lastAnalysisResult().has_value() &&
                  win.lastAnalysisResult()->dependencyDiscoveryIncomplete &&
                  win.lastAnalysisResult()->dependencyDiscoveryIncompleteReason == "parameter_environment_limit_exceeded",
                  "GUI PATCH-01 (T05): 256-last propagates dependencyDiscoveryIncomplete=parameter_environment_limit_exceeded to MainWindow");

            QString exportErr;
            const bool initBlocked = !win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(projPatch01 / "init.hex")),
                QByteArray("SHOULD_NOT_OVERWRITE_256"), exportErr);
            std::ifstream ifsInit(projPatch01 / "init.hex", std::ios::binary);
            const std::string initAfter((std::istreambuf_iterator<char>(ifsInit)), {});
            const bool validReason =
                exportErr.contains(QStringLiteral("parameter_environment_limit_exceeded")) ||
                exportErr.contains(QStringLiteral("拒绝覆盖受保护输入或依赖文件"));
            check(initBlocked && initAfter == "DE\nAD\n" && validReason,
                  "GUI PATCH-01 (T05): 256-last export to init.hex refused cleanly without overwriting");

            // Also verify fail-closed incomplete-discovery protection on another existing file in the project
            const fs::path otherExisting = projPatch01 / "existing_asset.dat";
            writeFile(otherExisting, "KEEP_ME\n");
            QString failClosedErr;
            const bool failClosedBlocked = !win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(otherExisting)),
                QByteArray("SHOULD_NOT_OVERWRITE_OTHER"), failClosedErr);
            check(failClosedBlocked &&
                  readFile(otherExisting) == "KEEP_ME\n" &&
                  failClosedErr.contains(QStringLiteral("parameter_environment_limit_exceeded")),
                  "GUI PATCH-01 (T05): 256-last fail-closed guard blocks existing asset with parameter_environment_limit_exceeded");

            if (madeSym) {
                QString symErr;
                const bool symBlocked = !win.exportReportBytesToPath(
                    QString::fromStdString(core::pathToUtf8(symInit)),
                    QByteArray("SHOULD_NOT_OVERWRITE_SYM"), symErr);
                std::ifstream ifsInit2(projPatch01 / "init.hex", std::ios::binary);
                const std::string initAfter2((std::istreambuf_iterator<char>(ifsInit2)), {});
                check(symBlocked && initAfter2 == "DE\nAD\n" &&
                      fs::is_symlink(symInit) && fs::read_symlink(symInit) == (projPatch01 / "init.hex"),
                      "GUI PATCH-01 (T05): 256-last export to symlink alias refused without touching link/target");
            }

            QString safeErr;
            const fs::path safeOut = tmpRoot / "gui_patch01_safe_export.json";
            const bool safeOk = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(safeOut)),
                QByteArray("{\"ok\":true}\n"), safeErr);
            check(safeOk && fs::exists(safeOut),
                  "GUI PATCH-01 (T05): 256-last export to safe new path succeeds");
        }

        // 6d. M3-B-PATCH-02 (T04): External project `src/main.v` + `src/init.hex` + nested `src/src/main.v`
        {
            const fs::path projPatch02 = tmpRoot / "proj_patch02_nested_gui";
            fs::create_directories(projPatch02 / "src/src");
            writeFile(projPatch02 / "src/init.hex", "01\n02\n");
            writeFile(projPatch02 / "src/main.v",
                "module top(input wire a, output wire [7:0] q);\n"
                "  reg [7:0] ram [0:1];\n"
                "  initial $readmemh(\"init.hex\", ram);\n"
                "  assign q = ram[a];\n"
                "endmodule\n");
            writeFile(projPatch02 / "src/src/main.v", "module other; endmodule\n");

            win.openProjectPath(QString::fromStdString(core::pathToUtf8(projPatch02 / "src/main.v")));
            waitUntilIdle(win);
            QString romErr;
            const bool romBlocked = !win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(projPatch02 / "src/init.hex")),
                QByteArray("SHOULD_NOT_OVERWRITE_PATCH02"), romErr);
            check(romBlocked && readFile(projPatch02 / "src/init.hex") == "01\n02\n",
                  "GUI PATCH-02 (T04): opening src/main.v with nested src/src/main.v blocks overwriting src/init.hex");

            QString okErr1, okErr2;
            const fs::path repPath = projPatch02 / "result.json";
            const bool ok1 = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(repPath)), QByteArray("{\"run\":1}\n"), okErr1);
            const bool ok2 = win.exportReportBytesToPath(
                QString::fromStdString(core::pathToUtf8(repPath)), QByteArray("{\"run\":2}\n"), okErr2);
            check(ok1 && ok2 && readFile(repPath) == "{\"run\":2}\n",
                  "GUI PATCH-02 (T04): repeated safe report export to result.json succeeds cleanly");
        }

        // 7. Close window while running -> no hang / no use-after-free on destructor!
        win.triggerAnalysis();
        win.close();
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    }

    std::error_code rmEc;
    fs::remove_all(tmpRoot, rmEc);

    if (g_failures > 0) {
        std::cerr << "GUI M3-B TESTS FAILED: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "ALL GUI M3-B TESTS PASSED!\n";
    return 0;
}
