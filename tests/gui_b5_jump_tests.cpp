#include "gui/main_window.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextCursor>
#include <QThread>
#include <QTimer>

#include <fstream>
#include <iostream>
#include <string>

namespace {

void writeUtf8(const QString& path, const std::string& content) {
    QFileInfo fi(path);
    QDir().mkpath(fi.absolutePath());
    std::ofstream out(path.toStdString(), std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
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
            std::cerr << "[GUI-B5 FAIL] " << msg << "\n";
            ++failures;
        }
    };

    QTimer::singleShot(100, &window, [&] {
        auto* analyzeAction = window.findChild<QAction*>("runAnalysisAction");
        auto* openAction = window.findChild<QAction*>("openProjectAction");
        auto* problemsTable = window.findChild<QTableWidget*>("problemsTable");
        auto* sourceEditor = window.findChild<QPlainTextEdit*>("sourceEditor");
        auto* standardSelector = window.findChild<QComboBox*>("standardSelector");
        auto* sourceTitle = window.findChild<QLabel*>("caption");
        check(analyzeAction && openAction && problemsTable && sourceEditor && standardSelector && sourceTitle,
              "Required MainWindow widgets found");
        if (!analyzeAction || !openAction || !problemsTable || !sourceEditor || !standardSelector || !sourceTitle) {
            app.exit(1);
            return;
        }

        auto waitIdle = [&]() {
            QElapsedTimer timer;
            timer.start();
            QThread::msleep(30);
            app.processEvents();
            while (window.isAnalysisRunning() && timer.elapsed() < 30000) {
                app.processEvents();
                QThread::msleep(10);
            }
            app.processEvents();
            return !window.isAnalysisRunning();
        };

        auto selectStandard = [&](const QString& substr) {
            for (int i = 0; i < standardSelector->count(); ++i) {
                if (standardSelector->itemText(i).contains(substr, Qt::CaseInsensitive) ||
                    standardSelector->itemData(i).toString().contains(substr, Qt::CaseInsensitive)) {
                    const QSignalBlocker block(standardSelector);
                    standardSelector->setCurrentIndex(i);
                    return true;
                }
            }
            return false;
        };

        auto openAndAnalyze = [&](const QString& fullFilePath) {
            window.openSourceFiles({fullFilePath});
            check(waitIdle(), "Analysis finished within 30s");
        };

        auto findAndClickRow = [&](const QString& ruleId, int expectedLine, const QString& fileSuffix) -> int {
            for (int r = 0; r < problemsTable->rowCount(); ++r) {
                if (problemsTable->isRowHidden(r)) continue;
                const QString rRule = problemsTable->item(r, 1) ? problemsTable->item(r, 1)->text() : QString();
                const QString rFile = problemsTable->item(r, 4) ? problemsTable->item(r, 4)->text() : QString();
                const int rLine = problemsTable->item(r, 5) ? problemsTable->item(r, 5)->text().toInt() : -1;
                if (rRule == ruleId && rLine == expectedLine &&
                    (fileSuffix.isEmpty() || rFile.endsWith(fileSuffix))) {
                    problemsTable->selectRow(r);
                    problemsTable->setCurrentCell(r, 0);
                    Q_EMIT problemsTable->cellClicked(r, 0);
                    app.processEvents();
                    return r;
                }
            }
            return -1;
        };

        QTemporaryDir tmp;
        check(tmp.isValid(), "Temporary directory created");

        // Case 1: VHDL UTF-8 multibyte physical byte column (A-14-11 '+' at UTF-8 byte col 32 => UTF-16 offset 27)
        //         + A-14-13 (same-line multi-statement) + A-14-14 (same-line port map at col 14)
        const QString vhdlDir = tmp.path() + "/vhdl_case";
        const QString vhdlPath = vhdlDir + "/utf8_jump.vhd";
        writeUtf8(vhdlPath,
            "library ieee;\n"
            "use ieee.std_logic_1164.all;\n"
            "entity sub_leaf is\n"
            "  port(p1 : in std_logic; p2 : out std_logic);\n"
            "end entity;\n"
            "entity utf8_jump is\n"
            "  port(a, b : in integer; s_in : in std_logic; q : out integer; y, z : out std_logic);\n"
            "end entity;\n"
            "architecture rtl of utf8_jump is\n"
            "  constant s : string := \"中文\";\n"
            "begin\n"
            "  p0: process(a, b) begin\n"
            "    if s = \"中文\" then q <= a+b; end if;\n"
            "  end process;\n"
            "  u0: sub_leaf port map(\n"
            "    p1 => s_in, p2 => y\n"
            "  );\n"
            "  z <= s_in;\n"
            "end architecture;\n");

        check(selectStandard("9765"), "Selected GJB9765-2020 standard");
        openAndAnalyze(vhdlPath);

        // Click A-14-11 on line 13: UTF-8 byte col 32 -> UTF-16 char offset 27 -> char '+'!
        const int rowA1411 = findAndClickRow("A-14-11", 13, "utf8_jump.vhd");
        check(rowA1411 >= 0, "Found A-14-11 at line 13 in problemsTable");
        if (rowA1411 >= 0) {
            const auto cur = sourceEditor->textCursor();
            const int curLine = cur.blockNumber() + 1;
            const int curUtf16Col = cur.positionInBlock(); // 0-based
            const QString lineText = cur.block().text();
            const QChar chAtCursor = (curUtf16Col < lineText.size()) ? lineText.at(curUtf16Col) : QChar();
            std::cout << "[GUI-B5] A-14-11 jump: line=" << curLine
                      << " utf16_offset=" << curUtf16Col
                      << " char='" << chAtCursor.toLatin1() << "'\n";
            check(curLine == 13, "A-14-11 cursor landed on line 13");
            check(curUtf16Col == 27 && chAtCursor == '+',
                  "A-14-11 UTF-8 byte col 32 mapped to exact UTF-16 offset 27 ('+')");
        }

        // Click A-14-14 on line 16: `    p1 => s_in, p2 => y` -> `p2` starts at col 17 (0-based offset 16)
        const int rowA1414 = findAndClickRow("A-14-14", 16, "utf8_jump.vhd");
        check(rowA1414 >= 0, "Found A-14-14 at line 16 in problemsTable");
        if (rowA1414 >= 0) {
            const auto cur = sourceEditor->textCursor();
            const int curLine = cur.blockNumber() + 1;
            const int curCol = cur.positionInBlock();
            const QString lineText = cur.block().text();
            const QString tokAtCursor = lineText.mid(curCol, 2);
            std::cout << "[GUI-B5] A-14-14 jump: line=" << curLine
                      << " offset=" << curCol
                      << " tok='" << tokAtCursor.toStdString() << "'\n";
            check(curLine == 16, "A-14-14 cursor landed on line 16");
            check(tokAtCursor == "p2", "A-14-14 cursor landed directly on second port formal 'p2'");
        }

        // Click A-14-13 on line 13: same-line multi-statement (col 1 -> offset 0)
        const int rowA1413 = findAndClickRow("A-14-13", 13, "utf8_jump.vhd");
        check(rowA1413 >= 0, "Found A-14-13 at line 13 in problemsTable");
        if (rowA1413 >= 0) {
            const auto cur = sourceEditor->textCursor();
            check(cur.blockNumber() + 1 == 13 && cur.positionInBlock() == 0,
                  "A-14-13 cursor landed on line 13 col 1");
        }

        // Case 2: Verilog macro expansion + include chain (top.sv -> mid.svh -> leaf.svh)
        const QString svDir = tmp.path() + "/sv_inc_case";
        writeUtf8(svDir + "/leaf.svh",
            "// leaf header line 1\n"
            "// leaf header line 2\n"
            "`define DUP_W(dst, v1, v2) \\\n"
            "  dst = v1; \\\n"
            "  dst = v2;\n"
            "always @* begin\n"
            "  leaf_q = d_in;\n"
            "  leaf_q = ~d_in;\n"
            "end\n");
        writeUtf8(svDir + "/mid.svh",
            "// mid header\n"
            "`include \"leaf.svh\"\n");
        writeUtf8(svDir + "/top_inc.sv",
            "module top_inc(\n"
            "  input  wire d_in,\n"
            "  output reg  leaf_q,\n"
            "  output reg  macro_q\n"
            ");\n"
            "`include \"mid.svh\"\n"
            "always @* begin\n"
            "  `DUP_W(macro_q, d_in, ~d_in)\n"
            "end\n"
            "endmodule\n");

        check(selectStandard("10157"), "Selected GJB10157-2021 standard");
        openAndAnalyze(svDir + "/top_inc.sv");

        auto hasSourceTitleEndingWith = [&](const QString& suffix) -> QString {
            for (auto* lbl : window.findChildren<QLabel*>("caption")) {
                if (lbl->toolTip().endsWith(suffix)) return lbl->toolTip();
            }
            return {};
        };

        // Jump to macro-expanded R-10-5 at top_inc.sv:8
        const int rowMacro = findAndClickRow("R-10-5", 8, "top_inc.sv");
        check(rowMacro >= 0, "Found macro R-10-5 at top_inc.sv:8");
        if (rowMacro >= 0) {
            const auto cur = sourceEditor->textCursor();
            const auto loadedTip = hasSourceTitleEndingWith("top_inc.sv");
            check(cur.blockNumber() + 1 == 8, "Macro R-10-5 cursor landed on line 8 of top_inc.sv");
            check(!loadedTip.isEmpty(), "Editor loaded top_inc.sv for macro violation");
            check(cur.block().text().contains("`DUP_W(macro_q"),
                  "Editor line 8 in top_inc.sv matches macro invocation");
            std::cout << "[GUI-B5] Macro R-10-5 jump: file=" << loadedTip.toStdString()
                      << " line=" << (cur.blockNumber() + 1)
                      << " text='" << cur.block().text().trimmed().toStdString() << "'\n";
        }

        // Jump to include-chain R-10-5 at leaf.svh:8
        const int rowLeaf = findAndClickRow("R-10-5", 8, "leaf.svh");
        check(rowLeaf >= 0, "Found include-chain R-10-5 at leaf.svh:8");
        if (rowLeaf >= 0) {
            const auto cur = sourceEditor->textCursor();
            const auto loadedTip = hasSourceTitleEndingWith("leaf.svh");
            check(cur.blockNumber() + 1 == 8, "Include-chain R-10-5 cursor landed on line 8 of leaf.svh");
            check(!loadedTip.isEmpty(), "Editor switched to included header leaf.svh");
            check(cur.block().text().contains("leaf_q = ~d_in;"),
                  "Editor line 8 in leaf.svh matches exact duplicate assignment");
            std::cout << "[GUI-B5] Include-chain R-10-5 jump: file=" << loadedTip.toStdString()
                      << " line=" << (cur.blockNumber() + 1)
                      << " text='" << cur.block().text().trimmed().toStdString() << "'\n";
        }

        if (failures == 0) {
            std::cout << "gui_b5_jump_tests PASSED (UTF-8 physical byte column, A-14-11/13/14, macro, include-chain GUI jumps verified).\n";
        }
        app.exit(failures == 0 ? 0 : 1);
    });

    return app.exec();
}
