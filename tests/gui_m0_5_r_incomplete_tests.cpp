#include "gui/main_window.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStatusBar>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

std::string makeFuncGraphVerilog(std::size_t n, bool cyclic) {
    std::ostringstream os;
    os << "module func_graph_gui_test(input wire [7:0] a, output wire [7:0] y);\n";
    for (std::size_t i = 0; i < n; ++i) {
        os << "  function automatic [7:0] f" << i << "(input [7:0] x);\n";
        if (i + 1 < n) {
            os << "    f" << i << " = f" << (i + 1) << "(x);\n";
        } else if (cyclic) {
            os << "    f" << i << " = f0(x);\n";
        } else {
            os << "    f" << i << " = x;\n";
        }
        os << "  endfunction\n";
    }
    os << "  assign y = f0(a);\nendmodule\n";
    return os.str();
}

void writeFile(const QString& path, const std::string& text) {
    std::ofstream out(path.toStdString(), std::ios::binary | std::ios::trunc);
    out << text;
}

} // namespace

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    fpga::gui::MainWindow window;
    window.resize(1360, 860);
    window.show();

    int failures = 0;
    auto check = [&](bool cond, const std::string& msg) {
        if (!cond) {
            std::cerr << "[GUI FAIL] " << msg << "\n";
            ++failures;
        }
    };

    const QString evidenceDir = qEnvironmentVariable("FPGA_M05R_GUI_EVIDENCE_DIR");
    std::ostringstream dumpLog;

    QTimer::singleShot(100, &window, [&] {
        auto* analyzeAction = window.findChild<QAction*>("runAnalysisAction");
        auto* openAction = window.findChild<QAction*>("openProjectAction");
        auto* messagesLog = window.findChild<QPlainTextEdit*>("messagesLog");
        auto* problemsTable = window.findChild<QTableWidget*>("problemsTable");
        auto* statusBadge = window.findChild<QLabel*>("edaStatusBadge");
        check(analyzeAction && openAction && messagesLog && problemsTable && statusBadge,
              "Required MainWindow widgets found");
        if (!analyzeAction || !openAction || !messagesLog || !problemsTable || !statusBadge) {
            app.exit(1);
            return;
        }

        auto openAndAnalyzeDir = [&](const QString& dirPath, const QString& fileNamesQuoted) {
            messagesLog->clear();
            openAction->trigger();
            app.processEvents();
            auto* dialog = window.findChild<QFileDialog*>("rtlSourceDialog");
            check(dialog && dialog->isVisible(), "rtlSourceDialog opened");
            if (dialog) {
                dialog->setDirectory(dirPath);
                auto* fileName = dialog->findChild<QLineEdit*>("fileNameEdit");
                check(fileName != nullptr, "fileNameEdit found");
                if (fileName) fileName->setText(fileNamesQuoted);
                QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection);
            }
            QElapsedTimer timer;
            timer.start();
            // Wait for background analysis to finish (briefly allow start + completion)
            QThread::msleep(50);
            app.processEvents();
            while (!analyzeAction->isEnabled() && timer.elapsed() < 30000) {
                app.processEvents();
                QThread::msleep(10);
            }
            app.processEvents();
            check(analyzeAction->isEnabled(), "Background analysis completed within 30s");
        };

        auto setYosysEnabled = [&](bool enabled) {
            if (auto* settingsAct = window.findChild<QAction*>("analysisSettingsAction")) {
                settingsAct->trigger();
                app.processEvents();
                if (auto* dlg = window.findChild<QDialog*>("analysisSettingsDialog")) {
                    if (auto* cb = dlg->findChild<QCheckBox*>("yosysBackendCheckbox")) {
                        cb->setChecked(enabled);
                    }
                    if (auto* saveBtn = dlg->findChild<QPushButton*>("primary")) {
                        saveBtn->click();
                    } else {
                        dlg->accept();
                    }
                    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                    app.processEvents();
                }
            }
        };

        QTemporaryDir temp;
        check(temp.isValid(), "QTemporaryDir valid");

        // Disable Yosys for 4097-function static recursion tests so Yosys doesn't elaborate 4097 functions
        setYosysEnabled(false);

        // Scenario 1: 4,097-node truncated Verilog file
        {
            const QString d1 = temp.filePath("case_4097");
            QDir().mkpath(d1);
            writeFile(d1 + "/over_4097.v", makeFuncGraphVerilog(4097, true));
            openAndAnalyzeDir(d1, QStringLiteral("\"over_4097.v\""));

            const QString statusMsg = window.statusBar()->currentMessage();
            const QString logText = messagesLog->toPlainText();
            dumpLog << "=== SCENARIO 1: 4097-node truncated ===\n"
                    << "statusBar: " << statusMsg.toStdString() << "\n"
                    << "statusBadge: " << statusBadge->text().toStdString() << "\n"
                    << "messagesLog:\n" << logText.toStdString() << "\n";

            check(statusMsg.contains(QStringLiteral("检查未完成 1")),
                  "GUI 4097 statusBar displays '检查未完成 1': " + statusMsg.toStdString());
            check(logText.contains(QStringLiteral("[检查未完成] R-12-5 (node_limit_exceeded)")),
                  "GUI 4097 messagesLog displays [检查未完成] R-12-5 (node_limit_exceeded)");
            check(logText.contains(QStringLiteral("4097")) && logText.contains(QStringLiteral("4096")),
                  "GUI 4097 messagesLog includes node count 4097 and limit 4096");
            // Verify R-12-5 is NOT counted in autoClean (total 110 rules: autoClean + violated + project + incomplete == 110)
            check(statusMsg.contains(QStringLiteral("规则评估 110 条")),
                  "GUI 4097 statusBar evaluates 110 GJB10157 rules");

            if (!evidenceDir.isEmpty()) {
                QDir().mkpath(evidenceDir);
                window.grab().save(evidenceDir + "/gui_m05r_4097_truncated.png");
            }
        }

        // Scenario 2: Coexistence (real_cyc.v with R-12-5 cycle + over_4097.v truncated)
        {
            const QString d2 = temp.filePath("case_coex");
            QDir().mkpath(d2);
            writeFile(d2 + "/real_cyc.v",
                      "module real_cyc(input wire [7:0] a, output wire [7:0] y);\n"
                      "  function automatic [7:0] fa(input [7:0] x); fa = fb(x); endfunction\n"
                      "  function automatic [7:0] fb(input [7:0] x); fb = fa(x); endfunction\n"
                      "  assign y = fa(a);\n"
                      "endmodule\n");
            writeFile(d2 + "/over_4097.v", makeFuncGraphVerilog(4097, true));
            openAndAnalyzeDir(d2, QStringLiteral("\"real_cyc.v\" \"over_4097.v\""));

            const QString statusMsg = window.statusBar()->currentMessage();
            const QString logText = messagesLog->toPlainText();
            bool hasR125Row = false;
            for (int r = 0; r < problemsTable->rowCount(); ++r) {
                if (auto* item = problemsTable->item(r, 1); item && item->text() == QStringLiteral("R-12-5")) {
                    hasR125Row = true;
                    break;
                }
            }
            dumpLog << "\n=== SCENARIO 2: Coexistence (real_cyc + over_4097) ===\n"
                    << "statusBar: " << statusMsg.toStdString() << "\n"
                    << "problemsTable rows: " << problemsTable->rowCount()
                    << ", hasR125Row: " << (hasR125Row ? "true" : "false") << "\n"
                    << "messagesLog:\n" << logText.toStdString() << "\n";

            check(statusMsg.contains(QStringLiteral("检查未完成 1")),
                  "GUI coexistence statusBar displays '检查未完成 1'");
            check(hasR125Row, "GUI coexistence problemsTable preserves real R-12-5 cycle violation (no downgrade)");
            check(logText.contains(QStringLiteral("[检查未完成] R-12-5 (node_limit_exceeded)")),
                  "GUI coexistence messagesLog displays [检查未完成] R-12-5 (node_limit_exceeded)");

            if (!evidenceDir.isEmpty()) {
                window.grab().save(evidenceDir + "/gui_m05r_coexistence.png");
            }
        }

        // Scenario 3: Yosys requested & failed (missing $readmemh ROM -> 0 static errors, Yosys fails!) -> visible failure/degradation in GUI!
        {
            const QString d3 = temp.filePath("case_yosys_fail");
            QDir().mkpath(d3);
            writeFile(d3 + "/bad_rom.v",
                      "module bad_rom(input wire clk, output reg [7:0] q);\n"
                      "  reg [7:0] mem [0:1];\n"
                      "  initial $readmemh(\"nonexistent_gui_r01_rom.hex\", mem);\n"
                      "  always @(posedge clk) q <= mem[0];\n"
                      "endmodule\n");
            // Open bad_rom.v first while Yosys is off (fast), then enable Yosys via settings Save -> auto re-runs on bad_rom.v!
            openAndAnalyzeDir(d3, QStringLiteral("\"bad_rom.v\""));
            messagesLog->clear();
            setYosysEnabled(true);
            QElapsedTimer timer;
            timer.start();
            QThread::msleep(50);
            app.processEvents();
            while (!analyzeAction->isEnabled() && timer.elapsed() < 30000) {
                app.processEvents();
                QThread::msleep(10);
            }
            app.processEvents();
            check(analyzeAction->isEnabled(), "GUI Yosys failure analysis completed within 30s");

            const QString statusMsg = window.statusBar()->currentMessage();
            const QString logText = messagesLog->toPlainText();
            const QString badgeText = statusBadge->text();
            dumpLog << "\n=== SCENARIO 3: GUI Yosys Failure Visibility ===\n"
                    << "statusBar: " << statusMsg.toStdString() << "\n"
                    << "statusBadge: " << badgeText.toStdString() << "\n"
                    << "problemsTable rows: " << problemsTable->rowCount() << "\n"
                    << "messagesLog:\n" << logText.toStdString() << "\n";

            check(statusMsg.contains(QStringLiteral("RTLIL 细化校验未完成（已降级）")),
                  "GUI Yosys failure statusBar shows degradation notice: " + statusMsg.toStdString());
            check(badgeText.contains(QStringLiteral("RTLIL 失败降级")),
                  "GUI Yosys failure badge shows 'RTLIL 失败降级': " + badgeText.toStdString());
            check(logText.contains(QStringLiteral("[RTLIL 未完成]")),
                  "GUI Yosys failure messagesLog shows [RTLIL 未完成]");
            check(problemsTable->rowCount() > 0, "GUI Yosys failure preserves static findings in problemsTable");

            if (!evidenceDir.isEmpty()) {
                window.grab().save(evidenceDir + "/gui_m05r_yosys_failed.png");
            }
        }

        if (!evidenceDir.isEmpty()) {
            writeFile(evidenceDir + "/gui_widget_assertions_dump.txt", dumpLog.str());
        }

        if (failures == 0) {
            std::cout << "ALL M0.5-R GUI WIDGET ASSERTIONS PASSED\n";
            app.exit(0);
        } else {
            std::cerr << "M0.5-R GUI WIDGET ASSERTIONS FAILED: " << failures << " failure(s)\n";
            app.exit(1);
        }
    });

    return app.exec();
}
