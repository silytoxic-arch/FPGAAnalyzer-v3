#include "gui/main_window.h"
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QDockWidget>
#include <QPlainTextEdit>
#include <QTableWidget>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <QMenuBar>
#include <QStatusBar>
#include <QStackedWidget>
#include <QPushButton>
#include <QElapsedTimer>
#include <QThread>
#include <QDir>
#include <QLabel>
#include <QComboBox>
#include <QFileDialog>
#include <QFileSystemModel>
#include <QFileInfo>
#include <QLineEdit>
#include <QTemporaryDir>
#include <QFile>
#include <QIcon>
#include <QHeaderView>
#include <QDialog>
#include <QTabBar>
#include <QTextBlock>
#include <QTextLayout>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <array>
#include <algorithm>
#include <iostream>

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    fpga::gui::MainWindow window;
    window.show();
    int failures = 0;
    QTimer::singleShot(100, &window, [&] {
        auto checkAtLine = [&](bool ok, int line) {
            if (!ok) { ++failures; std::cerr << "GUI check failed at line " << line << '\n'; }
        };
#define check(...) checkAtLine((__VA_ARGS__), __LINE__)
        auto dragColumnBoundary = [&](QTableWidget* table, int column, int delta, int inset = 6) {
            auto* header = table->horizontalHeader();
            auto* surface = header->viewport();
            const int widthBeforeDrag = header->sectionSize(column);
            const int edgeBeforeDrag = header->sectionViewportPosition(column) + widthBeforeDrag;
            const int x = header->sectionViewportPosition(column) + header->sectionSize(column) - inset;
            const int y = header->height() / 2;
            const QPoint start(x, y);
            const QPoint end(x + delta, y);
            QMouseEvent press(QEvent::MouseButtonPress, QPointF(start),
                              QPointF(surface->mapToGlobal(start)),
                              Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(surface, &press);
            QMouseEvent move(QEvent::MouseMove, QPointF(end),
                             QPointF(surface->mapToGlobal(end)),
                             Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(surface, &move);
            app.processEvents();
            check(surface->findChild<QFrame*>("columnResizeGuide") == nullptr);
            check(header->sectionSize(column) == widthBeforeDrag + delta);
            check(header->sectionViewportPosition(column) + header->sectionSize(column) == edgeBeforeDrag + delta);
            check(table->columnViewportPosition(column) + table->columnWidth(column) == edgeBeforeDrag + delta);
            QMouseEvent release(QEvent::MouseButtonRelease, QPointF(end),
                                QPointF(surface->mapToGlobal(end)),
                                Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(surface, &release);
            app.processEvents();
            check(header->sectionSize(column) == widthBeforeDrag + delta);
        };
        check(window.isVisible());
        check(window.windowTitle() == QStringLiteral("FPGA HDL Static Analyzer"));
        const QIcon brandingIcon(QStringLiteral(":/branding/app-icon.png"));
        check(!brandingIcon.isNull());
        check(!brandingIcon.pixmap(32, 32).isNull());
        check(window.menuBar()->actions().size() == 4);
        check(window.findChildren<QDockWidget*>().isEmpty());
        auto* statistics = window.findChild<QTableWidget*>("statisticsTable");
        check(statistics && statistics->columnCount() == 6 && statistics->rowCount() == 0);
        std::array<int, 6> defaultStatisticsWidths{};
        std::array<int, 6> resizedStatisticsWidths{};
        if (statistics) {
            auto* header = statistics->horizontalHeader();
            check(!header->stretchLastSection());
            check(statistics->horizontalScrollBarPolicy() == Qt::ScrollBarAsNeeded);
            for (int column = 0; column < statistics->columnCount(); ++column) {
                check(header->sectionResizeMode(column) == QHeaderView::Interactive);
                defaultStatisticsWidths[column] = statistics->columnWidth(column);
                resizedStatisticsWidths[column] = statistics->columnWidth(column) + 45;
                header->resizeSection(column, resizedStatisticsWidths[column]);
                check(statistics->columnWidth(column) == resizedStatisticsWidths[column]);
            }
        }
        auto* project = window.findChild<QTreeWidget*>("projectTree");
        check(project && project->columnCount() == 3);
        check(project && project->headerItem()->text(0) == QStringLiteral("设计单元 / 实例"));
        auto* editor = window.findChild<QPlainTextEdit*>("sourceEditor");
        check(editor && editor->isReadOnly() && window.centralWidget()->objectName() == "workbench");
        auto* problems = window.findChild<QTableWidget*>("problemsTable");
        check(problems && problems->rowCount() == 0 && problems->columnCount() == 6);
        check(problems && problems->horizontalHeaderItem(0)->text() == QStringLiteral("级别"));
        if (problems) {
            check(problems->frameShape() == QFrame::Box && problems->showGrid());
            check(problems->horizontalScrollMode() == QAbstractItemView::ScrollPerPixel);
            auto* frame = window.findChild<QFrame*>("tablePanel");
            check(frame && frame->frameShape() == QFrame::Box && frame->lineWidth() == 1);
            check(problems->layoutDirection() == Qt::LeftToRight);
            check(problems->horizontalScrollBarPolicy() == Qt::ScrollBarAsNeeded);
            for (int column = 0; column < problems->columnCount(); ++column)
                check(problems->horizontalHeader()->sectionResizeMode(column) == QHeaderView::Interactive);
            const int before = problems->columnWidth(1);
            const int neighborBefore = problems->columnWidth(2);
            const int nextBefore = problems->horizontalHeader()->sectionViewportPosition(2);
            dragColumnBoundary(problems, 1, -32);
            check(problems->columnWidth(1) == before - 32);
            check(problems->columnWidth(2) == neighborBefore);
            check(problems->horizontalHeader()->sectionViewportPosition(2) == nextBefore - 32);
            dragColumnBoundary(problems, 1, 32);
            check(problems->columnWidth(1) == before);
            check(problems->columnWidth(2) == neighborBefore);
            check(problems->horizontalHeader()->sectionViewportPosition(2) == nextBefore);
            const int firstBefore = problems->columnWidth(0);
            const int firstNeighborBefore = problems->columnWidth(1);
            dragColumnBoundary(problems, 0, 28);
            check(problems->columnWidth(0) == firstBefore + 28);
            check(problems->columnWidth(1) == firstNeighborBefore);
            check(problems->horizontalHeader()->sectionViewportPosition(1) == firstBefore + 28);
            dragColumnBoundary(problems, 0, -28);
            check(problems->columnWidth(0) == firstBefore);
            check(problems->columnWidth(1) == firstNeighborBefore);
        }
        check(window.findChild<QPlainTextEdit*>("violationDetails") != nullptr);
        auto* pages = window.findChild<QStackedWidget*>("workspacePages");
        auto* statisticsNavigation = window.findChild<QPushButton*>("statisticsNavigation");
        check(pages && pages->count() == 4 && pages->currentIndex() == 0);
        check(window.findChild<QTreeWidget*>("projectExplorerTree") != nullptr);
        check(window.findChild<QWidget*>("embeddedFsmCanvas") != nullptr);
        check(window.findChild<QTableWidget*>("rightClockTable") != nullptr);
        check(window.findChild<QTableWidget*>("rightComplexityTable") != nullptr);
        check(window.findChild<QPlainTextEdit*>("messagesLog") != nullptr);
        check(window.findChild<QTableWidget*>("waiversTable") != nullptr);
        check(window.findChild<QLabel*>("edaStatusBadge") != nullptr);
        check(statisticsNavigation != nullptr);
        if (statisticsNavigation) statisticsNavigation->click();
        check(pages && pages->currentIndex() == 1);
        app.processEvents();
        if (statistics) {
            check(statistics->frameShape() == QFrame::Box && statistics->showGrid());
            check(statistics->horizontalScrollMode() == QAbstractItemView::ScrollPerPixel);
            auto* frame = window.findChild<QFrame*>("statisticsPanel");
            check(frame && frame->frameShape() == QFrame::Box && frame->lineWidth() == 1);
            check(window.findChild<QWidget*>("statisticsTitleBar") != nullptr);
            check(statistics->layoutDirection() == Qt::LeftToRight);
            statistics->horizontalScrollBar()->setValue(0);
            const int before = statistics->columnWidth(0);
            const int neighborBefore = statistics->columnWidth(1);
            const int nextBefore = statistics->horizontalHeader()->sectionViewportPosition(1);
            dragColumnBoundary(statistics, 0, -32);
            check(statistics->columnWidth(0) == before - 32);
            check(statistics->columnWidth(1) == neighborBefore);
            check(statistics->horizontalHeader()->sectionViewportPosition(1) == nextBefore - 32);
            dragColumnBoundary(statistics, 0, 32);
            check(statistics->columnWidth(0) == before);
            check(statistics->columnWidth(1) == neighborBefore);
            check(statistics->horizontalHeader()->sectionViewportPosition(1) == nextBefore);
            resizedStatisticsWidths[0] = statistics->columnWidth(0);
            statistics->horizontalScrollBar()->setValue(40);
            check(statistics->horizontalHeader()->sectionViewportPosition(0) < 0);
            const int scrolledBefore = statistics->columnWidth(1);
            const int scrolledNeighborBefore = statistics->columnWidth(2);
            const int scrolledOffset = statistics->horizontalScrollBar()->value();
            const int scrolledEdge = statistics->horizontalHeader()->sectionViewportPosition(1)
                                     + statistics->columnWidth(1);
            dragColumnBoundary(statistics, 1, -24);
            check(statistics->columnWidth(1) == scrolledBefore - 24);
            check(statistics->columnWidth(2) == scrolledNeighborBefore);
            check(statistics->horizontalScrollBar()->value() == scrolledOffset);
            check(statistics->horizontalHeader()->sectionViewportPosition(1)
                  + statistics->columnWidth(1) == scrolledEdge - 24);
            dragColumnBoundary(statistics, 1, 24);
            check(statistics->columnWidth(1) == scrolledBefore);
            check(statistics->columnWidth(2) == scrolledNeighborBefore);
            statistics->horizontalScrollBar()->setValue(statistics->horizontalScrollBar()->maximum());
            const int farRightBefore = statistics->columnWidth(4);
            const int farRightNeighborBefore = statistics->columnWidth(5);
            const int farRightEdge = statistics->horizontalHeader()->sectionViewportPosition(4)
                                   + statistics->columnWidth(4);
            dragColumnBoundary(statistics, 4, -24);
            check(statistics->columnWidth(4) == farRightBefore - 24);
            check(statistics->columnWidth(5) == farRightNeighborBefore);
            check(statistics->horizontalScrollBar()->value() == statistics->horizontalScrollBar()->maximum());
            check(statistics->horizontalHeader()->sectionViewportPosition(4)
                  + statistics->columnWidth(4) == farRightEdge - 24);
            dragColumnBoundary(statistics, 4, 24);
            check(statistics->columnWidth(4) == farRightBefore);
            check(statistics->columnWidth(5) == farRightNeighborBefore);
            statistics->horizontalScrollBar()->setValue(0);
        }
        // Every visible result column must resize its header and body before release.
        for(auto* table:{problems,statistics}) {
            pages->setCurrentIndex(table==statistics?1:0);app.processEvents();
            for(int column=0;column<table->columnCount();++column){
                auto* header=table->horizontalHeader();auto* scroll=table->horizontalScrollBar();
                const int edge=header->sectionPosition(column)+header->sectionSize(column);
                scroll->setValue(std::clamp(edge-header->viewport()->width()+24,0,scroll->maximum()));app.processEvents();
                std::array<int,6> widths{};for(int i=0;i<6;++i)widths[i]=table->columnWidth(i);
                const int delta=widths[column]-16>=header->minimumSectionSize()?-16:16;
                dragColumnBoundary(table,column,delta);
                for(int i=0;i<6;++i)check(table->columnWidth(i)==widths[i]+(i==column?delta:0));
                dragColumnBoundary(table,column,-delta);
                for(int i=0;i<6;++i)check(table->columnWidth(i)==widths[i]);
            }
            table->horizontalScrollBar()->setValue(0);app.processEvents();
        }
        pages->setCurrentIndex(1);app.processEvents();
        check(statistics && statistics->horizontalScrollBar()->maximum() > 0);
        check(window.findChild<QAction*>("openProjectAction") != nullptr);
        auto* analyze = window.findChild<QAction*>("runAnalysisAction");
        check(analyze && !analyze->isEnabled());
        check(window.statusBar()->currentMessage().contains(QStringLiteral("就绪")));
        auto* standard = window.findChild<QComboBox*>("standardSelector");
        check(standard && standard->count() == 2);
        check(standard && standard->itemData(0).toString() == "GJB10157-2021");
        check(standard && standard->itemData(1).toString() == "GJB9765-2020");
        // Native Studio UI: theme, popup choices and configuration use real Qt widgets.
        auto* darkAction=window.findChild<QAction*>("appearance2");auto* lightAction=window.findChild<QAction*>("appearance1");
        check(darkAction&&lightAction);
        if(darkAction)darkAction->trigger();app.processEvents();
        check(window.palette().color(QPalette::Base).lightness()<128);check(standard->palette().color(QPalette::Base).lightness()<128);
        if(lightAction)lightAction->trigger();app.processEvents();
        check(window.palette().color(QPalette::Base).lightness()>128);
        if(standard){standard->showPopup();app.processEvents();auto* popup=standard->findChild<QFrame*>("ruleSetPopup");check(popup&&popup->isVisible());
            const auto options=popup?popup->findChildren<QPushButton*>("ruleOption"):QList<QPushButton*>{};check(options.size()==2);for(auto* option:options){check(option->height()>=60);auto* title=option->findChild<QLabel*>("ruleOptionTitle");check(title&&title->isVisible()&&!title->text().isEmpty());}
            if(options.size()==2){options[1]->click();check(standard->currentIndex()==1);check(!popup->isVisible());standard->showPopup();options[0]->click();check(standard->currentIndex()==0);}
        }
        auto* settingsAction=window.findChild<QAction*>("analysisSettingsAction");check(settingsAction!=nullptr);
        if(settingsAction){settingsAction->trigger();app.processEvents();auto* config=window.findChild<QDialog*>("analysisSettingsDialog");check(config&&config->isVisible());
            auto* draft=config?config->findChild<QComboBox*>("dialogStandardSelector"):nullptr;check(draft&&draft->count()==2);
            if(draft)draft->setCurrentIndex(1);if(config)config->reject();QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);check(standard->currentIndex()==0);
            settingsAction->trigger();app.processEvents();config=window.findChild<QDialog*>("analysisSettingsDialog");draft=config?config->findChild<QComboBox*>("dialogStandardSelector"):nullptr;
            check(config && config->findChild<QScrollArea*>("analysisSettingsScrollArea") != nullptr);
            check(config && config->findChild<QLineEdit*>("topModuleEdit") != nullptr);
            check(config && config->findChild<QLineEdit*>("includeDirsEdit") != nullptr);
            check(config && config->findChild<QLineEdit*>("definesEdit") != nullptr);
            check(config && config->findChild<QLineEdit*>("blackBoxesEdit") != nullptr);
            check(config && config->findChild<QLineEdit*>("disabledRulesEdit") != nullptr);
            check(config && config->findChild<QComboBox*>("fsmPrioritySelector") != nullptr);
            check(config && config->findChild<QComboBox*>("fpgaTechSelector") != nullptr);
            check(config && config->findChild<QComboBox*>("initialBlocksSelector") != nullptr);
            auto* yosysBox = config ? config->findChild<QCheckBox*>("yosysBackendCheckbox") : nullptr;
            check(yosysBox && yosysBox->isChecked());
            if(auto* bb=config?config->findChild<QLineEdit*>("blackBoxesEdit"):nullptr)bb->setText("BUFG");
            if(draft)draft->setCurrentIndex(1);auto* save=config?config->findChild<QPushButton*>("primary"):nullptr;check(save!=nullptr);if(save)save->click();check(standard->currentIndex()==1);standard->setCurrentIndex(0);QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
            settingsAction->trigger();app.processEvents();config=window.findChild<QDialog*>("analysisSettingsDialog");
            auto* bbPersisted=config?config->findChild<QLineEdit*>("blackBoxesEdit"):nullptr;
            check(bbPersisted && bbPersisted->text()=="BUFG");
            if(bbPersisted)bbPersisted->clear();
            if(auto* saveClear=config?config->findChild<QPushButton*>("primary"):nullptr)saveClear->click();
            QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
        }
        check(window.findChild<QTabBar*>("sourceTabs")!=nullptr);check(editor->findChild<QWidget*>("sourceGutter")!=nullptr);
        editor->setPlainText("module sample; wire value; endmodule");app.processEvents();check(!editor->document()->firstBlock().layout()->formats().isEmpty());editor->clear();
        // Exercise the unified V3 EDA toolbar Open button across workspace tabs.
        auto* openButton = window.findChild<QPushButton*>("edaOpenProjectButton");
        check(openButton && openButton->isEnabled());
        if (openButton) {
            openButton->click();
            app.processEvents();
            auto* dialog = window.findChild<QFileDialog*>("rtlSourceDialog");
            check(dialog && dialog->isVisible());
            check(dialog && dialog->testOption(QFileDialog::DontUseNativeDialog));
            check(dialog && dialog->fileMode() == QFileDialog::ExistingFiles);
            if (dialog) {
                const auto models = dialog->findChildren<QFileSystemModel*>();
                check(!models.isEmpty());
                for (auto* model : models) check(model->testOption(QFileSystemModel::DontWatchForChanges));
            }
            if (dialog) dialog->reject();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            check(!analyze->isEnabled());
        }
        pages->setCurrentIndex(1);
        const auto originalFixturePath = qEnvironmentVariable("FPGA_GUI_TEST_PROJECT");
        QTemporaryDir publicFixtureFolder;
        QString fixturePath;
        if(!originalFixturePath.isEmpty()) {
            check(publicFixtureFolder.isValid());
            for(const auto* name:{"gjb10157_defparam.sv","gjb9765_case_buffer.vhd"})
                check(QFile::copy(QDir(originalFixturePath).filePath(name),publicFixtureFolder.filePath(name)));
            // Private detector fixtures contain a legacy STYLE disable setting;
            // the public GUI intentionally rejects those alternate identifiers.
            fixturePath=publicFixtureFolder.path();
        }
        if (!fixturePath.isEmpty()) {
            window.findChild<QAction*>("openProjectAction")->trigger();
            app.processEvents();
            auto* dialog = window.findChild<QFileDialog*>("rtlSourceDialog");
            check(dialog && dialog->isVisible());
            if (dialog) {
                dialog->setDirectory(fixturePath);
                auto* fileName = dialog->findChild<QLineEdit*>("fileNameEdit");
                check(fileName != nullptr);
                if (fileName) fileName->setText("\"gjb10157_defparam.sv\" \"gjb9765_case_buffer.vhd\"");
                check(QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection));
            }
            check(standard && !standard->isEnabled());
            QElapsedTimer timer;
            timer.start();
            while (!analyze->isEnabled() && timer.elapsed() < 15000) {
                app.processEvents();
                QThread::msleep(5);
            }
            check(analyze->isEnabled());
            check(window.statusBar()->currentMessage().contains(QStringLiteral("已分析 2 个文件")));
            check(window.windowTitle() == QStringLiteral("FPGA HDL Static Analyzer — 2 个 RTL 文件"));
            check(standard && standard->isEnabled());
            check(window.statusBar()->currentMessage().contains(QStringLiteral("规则评估 110 条")));
            check(statistics->rowCount() > 0 && problems->rowCount() > 0);
            for (int column = 0; column < statistics->columnCount(); ++column) {
                check(statistics->horizontalHeader()->sectionResizeMode(column) == QHeaderView::Interactive);
                check(statistics->columnWidth(column) == resizedStatisticsWidths[column]);
            }
            check(project->topLevelItemCount() == 1);
            auto* search=window.findChild<QLineEdit*>("problemSearch");check(search!=nullptr);
            if(search){search->setText("no-such-issue-273");for(int row=0;row<problems->rowCount();++row)check(problems->isRowHidden(row));search->clear();for(int row=0;row<problems->rowCount();++row)check(!problems->isRowHidden(row));}
            auto* errorsOnly=window.findChild<QPushButton*>("severityFilter1");auto* allIssues=window.findChild<QPushButton*>("severityFilter0");check(errorsOnly&&allIssues);
            if(errorsOnly&&allIssues){errorsOnly->click();for(int row=0;row<problems->rowCount();++row)if(!problems->isRowHidden(row))check(problems->item(row,0)->text().contains(QStringLiteral("错误"))||problems->item(row,0)->text().contains(QStringLiteral("严重")));allIssues->click();}
            QTemporaryDir reportFolder;check(reportFolder.isValid());
            const QStringList exportActions{"exportHtmlAction","exportSarifAction","exportStatisticsAction"};
            // Actions are also reachable through the real File menu; locate by text for existing public actions.
            const QStringList exportWords{QStringLiteral("HTML"),QStringLiteral("SARIF"),QStringLiteral("CSV")};
            const QStringList suffixes{"html","sarif","csv"};
            for(int i=0;i<3;++i){QAction* action=nullptr;for(auto* candidate:window.findChildren<QAction*>())if(candidate->text().contains(exportWords[i])&&candidate->text().contains(QStringLiteral("导出"))){action=candidate;break;}check(action&&action->isEnabled());if(!action)continue;action->trigger();app.processEvents();auto* exportDialog=window.findChild<QFileDialog*>("reportExportDialog");check(exportDialog&&exportDialog->isVisible());if(exportDialog){exportDialog->setDirectory(reportFolder.path());exportDialog->selectFile(QStringLiteral("result.")+suffixes[i]);if(auto* nameEdit=exportDialog->findChild<QLineEdit*>("fileNameEdit"))nameEdit->setText(QStringLiteral("result.")+suffixes[i]);check(QMetaObject::invokeMethod(exportDialog,"accept",Qt::DirectConnection));}app.processEvents();if(auto* resDlg=window.findChild<QDialog*>("exportResultDialog")){resDlg->accept();}QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);app.processEvents();QFile reportFile(reportFolder.filePath(QStringLiteral("result.")+suffixes[i]));check(reportFile.open(QIODevice::ReadOnly));check(!reportFile.readAll().isEmpty());}
            const auto output = qEnvironmentVariable("FPGA_GUI_SCREENSHOT_DIR");
            if (!output.isEmpty()) {
                for (int column = 0; column < statistics->columnCount(); ++column)
                    statistics->horizontalHeader()->resizeSection(column, defaultStatisticsWidths[column]);
                statistics->horizontalScrollBar()->setValue(0);
                QDir().mkpath(output);
                app.processEvents();
                check(window.grab().save(output + "/statistics.png"));
                for (int column = 0; column < statistics->columnCount(); ++column)
                    statistics->horizontalHeader()->resizeSection(column, resizedStatisticsWidths[column]);
            }
            int fileRow = -1;
            for (int row = 0; row < statistics->rowCount(); ++row) {
                if (!statistics->item(row, 0)->data(Qt::UserRole + 1).toString().isEmpty()) { fileRow = row; break; }
            }
            check(fileRow >= 0);
            if (fileRow >= 0) statistics->cellDoubleClicked(fileRow, 0);
            check(pages->currentIndex() == 0 && !editor->toPlainText().isEmpty());
            problems->cellClicked(0, 0);
            check(!window.findChild<QPlainTextEdit*>("violationDetails")->toPlainText().isEmpty());
            if (!output.isEmpty()) {
                app.processEvents();
                check(window.grab().save(output + "/analysis.png"));
                check(!project->isHeaderHidden() && project->columnCount() == 3 && !project->isColumnHidden(1) && !project->isColumnHidden(2));
                for (auto* btn : window.findChildren<QPushButton*>()) {
                    if (btn->text() == QStringLiteral("设计层次")) {
                        btn->click();
                        break;
                    }
                }
                if (project->topLevelItemCount() > 0) {
                    project->expandAll();
                    project->setCurrentItem(project->topLevelItem(0));
                }
                app.processEvents();
                check(window.grab().save(output + "/design-hierarchy.png"));
                for (auto* btn : window.findChildren<QPushButton*>()) {
                    if (btn->text() == QStringLiteral("工程浏览器")) {
                        btn->click();
                        break;
                    }
                }
                app.processEvents();
                if(darkAction)darkAction->trigger();app.processEvents();check(window.grab().save(output+"/analysis-dark.png"));
                if(lightAction)lightAction->trigger();app.processEvents();
                if(settingsAction)settingsAction->trigger();app.processEvents();auto* config=window.findChild<QDialog*>("analysisSettingsDialog");
                if(config){auto* choice=config->findChild<QComboBox*>("dialogStandardSelector");if(choice)choice->showPopup();app.processEvents();auto* popup=choice?choice->findChild<QFrame*>("ruleSetPopup"):nullptr;if(popup)check(popup->grab().save(output+"/rule-menu.png"));if(choice)choice->hidePopup();check(config->grab().save(output+"/analysis-settings.png"));config->reject();QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);}
            }
            standard->setCurrentIndex(1);
            timer.restart();
            while (!analyze->isEnabled() && timer.elapsed() < 15000) {
                app.processEvents();
                QThread::msleep(5);
            }
            check(analyze->isEnabled() && standard->isEnabled());
            check(window.statusBar()->currentMessage().contains(QStringLiteral("规则评估 112 条")));
            // v2 GUI checks: verify new actions & non-blocking DesignInsights dialog
            check(window.findChild<QAction*>("importEdaProjectAction") != nullptr);
            check(window.findChild<QAction*>("ruleTreeAction") != nullptr);
            check(window.findChild<QAction*>("autoFixAction") != nullptr);
            check(window.findChild<QAction*>("waivedListAction") != nullptr);
            check(window.findChild<QAction*>("compareReportAction") != nullptr);
            auto* insightsAction = window.findChild<QAction*>("designInsightsAction");
            check(insightsAction && insightsAction->isEnabled());
            if (insightsAction) {
                insightsAction->trigger();
                app.processEvents();
                auto* insightsDlg = window.findChild<QDialog*>("designInsightsDialog");
                check(insightsDlg && insightsDlg->isVisible());
                check(insightsDlg && insightsDlg->findChild<QTableWidget*>("cdcMatrixTable") == nullptr);
                check(insightsDlg && insightsDlg->findChild<QWidget*>("fsmGraphCanvas") != nullptr);
                auto* fsmTable = insightsDlg ? insightsDlg->findChild<QTableWidget*>("fsmTransitionsTable") : nullptr;
                check(fsmTable != nullptr);
                if (fsmTable) {
                    check(fsmTable->horizontalHeader()->stretchLastSection());
                    for (int c = 0; c < fsmTable->columnCount(); ++c) {
                        check(fsmTable->horizontalHeader()->sectionResizeMode(c) == QHeaderView::Interactive);
                    }
                    const int w0 = fsmTable->columnWidth(2);
                    fsmTable->horizontalHeader()->resizeSection(2, w0 + 40);
                    check(fsmTable->columnWidth(2) == w0 + 40);
                    // Shrinking left columns must never leave blank space on the right
                    fsmTable->horizontalHeader()->resizeSection(0, 90);
                    fsmTable->horizontalHeader()->resizeSection(1, 90);
                    fsmTable->horizontalHeader()->resizeSection(2, 80);
                    app.processEvents();
                    int totalW = 0;
                    for (int c = 0; c < fsmTable->columnCount(); ++c) totalW += fsmTable->columnWidth(c);
                    check(totalW >= fsmTable->viewport()->width());
                }
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("fsmLayoutToggleButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("fsmZoomInButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("fsmZoomOutButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("fsmResetZoomButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("exportFsmSvgButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("exportFsmPngButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QTableWidget*>("moduleMetricsTable") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QLabel*>("topologySummaryLabel") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("exportHierarchyXmlButton") != nullptr);
                check(insightsDlg && insightsDlg->findChild<QPushButton*>("exportHierarchySvgButton") != nullptr);
                if (insightsDlg) insightsDlg->accept();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            }
            // A single source with spaces in its name must not scan its directory.
            QTemporaryDir temporary;
            check(temporary.isValid());
            const auto singlePath = temporary.filePath("RTL source with spaces.vhd");
            check(QFile::copy(QDir(fixturePath).filePath("gjb9765_case_buffer.vhd"), singlePath));
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            window.findChild<QAction*>("openProjectAction")->trigger();
            app.processEvents();
            dialog = window.findChild<QFileDialog*>("rtlSourceDialog");
            check(dialog && dialog->isVisible());
            if (dialog) {
                dialog->setDirectory(temporary.path());
                auto* fileName = dialog->findChild<QLineEdit*>("fileNameEdit");
                check(fileName != nullptr);
                if (fileName) fileName->setText("\"RTL source with spaces.vhd\"");
                check(QMetaObject::invokeMethod(dialog, "accept", Qt::DirectConnection));
            }
            timer.restart();
            while (!analyze->isEnabled() && timer.elapsed() < 15000) {
                app.processEvents();
                QThread::msleep(5);
            }
            check(analyze->isEnabled());
            check(window.statusBar()->currentMessage().contains(QStringLiteral("已分析 1 个文件")));
            check(window.windowTitle() == QStringLiteral("FPGA HDL Static Analyzer — RTL source with spaces.vhd"));
            const auto previousTitle = window.windowTitle();
            const auto previousStatus = window.statusBar()->currentMessage();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            window.findChild<QAction*>("openProjectAction")->trigger();
            app.processEvents();
            dialog = window.findChild<QFileDialog*>("rtlSourceDialog");
            check(dialog && dialog->isVisible());
            if (dialog) dialog->reject();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            check(window.windowTitle() == previousTitle && window.statusBar()->currentMessage() == previousStatus);
        }
        window.close();
        app.quit();
    });
    app.exec();
    if (failures) std::cerr << failures << " GUI checks failed\n";
    return failures == 0 ? 0 : 1;
}
