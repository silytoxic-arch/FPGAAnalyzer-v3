#include "gui/main_window.h"
#include "analysis/completeness.h"
#include "core/platform_path.h"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QPushButton>
#include <QStatusBar>
#include <QThread>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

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

void waitUntilIdle(gui::MainWindow& win, int timeoutMs = 15000) {
    QElapsedTimer timer;
    timer.start();
    while (win.isAnalysisRunning() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(10);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
}

} // namespace

int main(int argc, char* argv[]) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);

    const auto tmpRoot = fs::temp_directory_path() /
        ("fpga_gui_m3_b_tests_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto proj1 = tmpRoot / "proj1";
    const auto proj2 = tmpRoot / "proj2";
    writeFile(proj1 / "clean1.v",
        "// FILE_NAME   : clean1.v\n"
        "// AUTHOR      : tester\n"
        "// REV_DATE    : 2026-12-15\n"
        "// Description : clean\n"
        "// History     : v1\n"
        "module clean1(input wire a, output wire y); assign y = a; endmodule\n");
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

        // 1. Complete run
        win.openProjectPath(QString::fromStdString(core::pathToUtf8(proj1)));
        waitUntilIdle(win);
        check(win.lastAnalysisResult().has_value() && win.lastAnalysisResult()->completeness.complete,
              "GUI state 1: complete run finishes with completeness.complete == true");
        check(autoFixAction->isEnabled(), "GUI state 1: autoFixAction enabled on complete result");
        check(statusBadge->text().contains(QStringLiteral("分析完整")),
              "GUI state 1: persistent statusBadge shows complete");

        // 2. Cancel & repeated cancel
        win.triggerAnalysis();
        const auto cancelledTaskId = win.activeTaskId();
        win.cancelAnalysis();
        win.cancelAnalysis(); // Repeated cancel must stay safe and idempotent!
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        check(!win.isAnalysisRunning(), "GUI state 2: cancelAnalysis clears running state promptly");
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

        // 5. Failed state -> export & autoFix both disabled!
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
            check(!autoFixAction->isEnabled(), "GUI state 5: autoFixAction disabled on Failed");
            if (exportHtmlAction) {
                check(!exportHtmlAction->isEnabled(), "GUI state 5: exportHtmlAction disabled on Failed");
            }
            check(statusBadge->text().contains(QStringLiteral("分析失败")),
                  "GUI state 5: statusBadge shows Failed");
        }

        // 6. Switch project mid-run & recover to Complete!
        win.triggerAnalysis();
        win.openProjectPath(QString::fromStdString(core::pathToUtf8(proj2)));
        waitUntilIdle(win);
        check(win.lastAnalysisResult().has_value() && win.lastAnalysisResult()->completeness.complete,
              "GUI state 6: switching project mid-run recovers cleanly to Complete");
        check(autoFixAction->isEnabled(), "GUI state 6: autoFixAction re-enabled on clean Complete");

        // 7. Close window while running -> no hang / no use-after-free on destructor!
        win.triggerAnalysis();
        win.close();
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
