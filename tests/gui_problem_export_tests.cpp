#include "gui/main_window.h"
#include <QApplication>
#include <QAction>
#include <QPushButton>
#include <QTableWidget>
#include <QFileDialog>
#include <QDialog>
#include <QLabel>
#include <QMenu>
#include <QTemporaryDir>
#include <QFile>
#include <QFileInfo>
#include <QLineEdit>
#include <QDir>
#include <QElapsedTimer>
#include <QThread>
#include <QTimer>
#include <QRegularExpression>
#include <QSet>
#include <QHeaderView>
#include <QMouseEvent>
#include <iostream>

int main(int argc,char** argv) {
    QApplication app(argc,argv);fpga::gui::MainWindow window;window.resize(1500,980);window.show();int failures=0;
    auto check=[&](bool ok,const char* text){if(!ok){std::cerr<<text<<'\n';++failures;}};
    QTimer::singleShot(0,&window,[&]{
        // Verify every QMenu in the workbench is polished for frameless translucent rounded rendering (zero mixed square+rounded corners)
        const auto allMenus = window.findChildren<QMenu*>();
        check(allMenus.size() >= 9, "all workbench menus created");
        for (auto* menu : allMenus) {
            check(menu->testAttribute(Qt::WA_TranslucentBackground), "menu translucent background");
            check((menu->windowFlags() & Qt::FramelessWindowHint) != 0, "menu frameless hint");
            check((menu->windowFlags() & Qt::NoDropShadowWindowHint) != 0, "menu no native drop shadow");
            check(!menu->autoFillBackground(), "menu no opaque autoFillBackground");
        }
        QTemporaryDir folder;QFile source(folder.filePath("demo.v"));check(source.open(QIODevice::WriteOnly),"fixture opened");
        source.write("module demo(input clk,input a,output reg q);\nalways @(posedge clk) begin\ncase(a)\n1'b0:q<=0;\n1'b0:q<=1;\nendcase\nend\ninitial q=0;\nendmodule\n");source.close();
        QFile second(folder.filePath("write_ctrl.v"));check(second.open(QIODevice::WriteOnly),"second RTL opened");second.write("module write_ctrl;\nwire active;\nendmodule\n");second.close();
        window.openSourceFiles({source.fileName(),second.fileName()});auto* analyze=window.findChild<QAction*>("runAnalysisAction");QElapsedTimer timer;timer.start();
        while(analyze&&!analyze->isEnabled()&&timer.elapsed()<12000){app.processEvents();QThread::msleep(5);}
        auto* table=window.findChild<QTableWidget*>("problemsTable");auto* output=window.findChild<QPushButton*>("exportCheckedProblems");
        check(table&&table->rowCount()>0&&analyze&&analyze->isEnabled(),"real source analysis completes");
        check(output&&!output->isEnabled(),"empty selection disables export");
        auto* statistics=window.findChild<QTableWidget*>("statisticsTable");
        check(statistics&&statistics->rowCount()==4,"two files and two summary rows");
        if(statistics){
            for(int column=0;column<6;++column)for(const auto order:{Qt::AscendingOrder,Qt::DescendingOrder}){
                statistics->sortItems(column,order);
                check(statistics->item(0,0)->text()=="Verilog","language summary pinned first for every sort");
                check(statistics->item(1,0)->text()==QStringLiteral("全部 HDL"),"overall summary precedes files");
                for(int row=2;row<4;++row)check(!statistics->item(row,0)->data(Qt::UserRole+1).toString().isEmpty(),"only file detail follows summaries");
                if(column==0)check(statistics->item(2,0)->text()==(order==Qt::AscendingOrder?"demo.v":"write_ctrl.v"),"file names still sort in requested direction");
                if(column==2)check(statistics->item(2,0)->text()==(order==Qt::AscendingOrder?"write_ctrl.v":"demo.v"),"numeric file totals still sort");
            }
        }

        if(statistics){
            if(auto* nav=window.findChild<QPushButton*>("statisticsNavigation"))nav->click();app.processEvents();
            auto* header=statistics->horizontalHeader();auto* surface=header->viewport();
            const int width=header->sectionSize(0),cellX=statistics->visualItemRect(statistics->item(2,1)).x();
            const int edge=header->sectionViewportPosition(0)+width,y=header->height()/2;
            const QPoint start(edge-4,y),end(edge-68,y);
            const auto artifact=qEnvironmentVariable("FPGA_UI_ARTIFACT_DIR");
            if(!artifact.isEmpty()){QDir().mkpath(artifact);window.grab().save(QDir(artifact).filePath("statistics-summary.png"));}
            QMouseEvent press(QEvent::MouseButtonPress,QPointF(start),QPointF(surface->mapToGlobal(start)),Qt::LeftButton,Qt::LeftButton,Qt::NoModifier);QCoreApplication::sendEvent(surface,&press);
            QMouseEvent move(QEvent::MouseMove,QPointF(end),QPointF(surface->mapToGlobal(end)),Qt::NoButton,Qt::LeftButton,Qt::NoModifier);QCoreApplication::sendEvent(surface,&move);app.processEvents();
            check(header->sectionSize(0)==width-64,"header resizes before release");
            check(statistics->visualItemRect(statistics->item(2,1)).x()==cellX-64,"populated cells move with header before release");
            if(!artifact.isEmpty())window.grab().save(QDir(artifact).filePath("statistics-live-resize.png"));
            QMouseEvent release(QEvent::MouseButtonRelease,QPointF(end),QPointF(surface->mapToGlobal(end)),Qt::LeftButton,Qt::NoButton,Qt::NoModifier);QCoreApplication::sendEvent(surface,&release);
            header->resizeSection(0,width);
            if(auto* nav=window.findChild<QPushButton*>("analysisNavigation"))nav->click();app.processEvents();
        }
        if(table&&output){
            int advice=-1;for(int row=0;row<table->rowCount();++row){const auto id=table->item(row,1)->text();check(id.startsWith("R-")||id.startsWith("A-"),"official IDs only");check(table->item(row,0)->text()==(id.startsWith("R-")?QStringLiteral("错误"):QStringLiteral("建议")),"fixed public grade");if(id=="A-11-1")advice=row;}
            check(advice>=0,"advice fixture found");
            if(advice>=0){table->item(advice,0)->setCheckState(Qt::Checked);table->sortItems(0,Qt::DescendingOrder);table->sortItems(0,Qt::AscendingOrder);check(output->isEnabled(),"check survives sorting");
                window.findChild<QPushButton*>("severityFilter1")->click();
                int checked=0;for(int row=0;row<table->rowCount();++row)if(table->item(row,0)->checkState()==Qt::Checked){++checked;check(table->isRowHidden(row),"selected advice hidden by error filter");}
                check(checked==1,"one stable checked issue");output->click();app.processEvents();
                auto* dialog=window.findChild<QFileDialog*>("reportExportDialog");check(dialog&&dialog->isVisible(),"real Word save dialog");
                const auto artifact=qEnvironmentVariable("FPGA_UI_ARTIFACT_DIR");if(!artifact.isEmpty())QDir().mkpath(artifact);const auto target=artifact.isEmpty()?folder.filePath("selected.docx"):QDir(artifact).filePath("勾选问题描述.docx");
                if(dialog){dialog->setDirectory(QFileInfo(target).absolutePath());if(auto* edit=dialog->findChild<QLineEdit*>("fileNameEdit"))edit->setText(QFileInfo(target).fileName());check(QMetaObject::invokeMethod(dialog,"accept",Qt::DirectConnection),"save accepted");app.processEvents();
                    auto* resultDlg = window.findChild<QDialog*>("exportResultDialog");
                    check(resultDlg && resultDlg->isVisible(), "export success dialog shown");
                    if (resultDlg) {
                        auto* tLbl = resultDlg->findChild<QLabel*>("exportResultTitle");
                        check(tLbl && tLbl->text().contains(QStringLiteral("导出成功")), "export success title shown");
                        if (!artifact.isEmpty()) resultDlg->grab().save(QDir(artifact).filePath("export-success-dialog.png"));
                        resultDlg->accept();
                        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                        app.processEvents();
                    }
                    QFile file(target);check(file.open(QIODevice::ReadOnly),"Word file saved");const auto bytes=file.readAll();check(bytes.startsWith("PK"),"real docx");QSet<QString> ids;auto matches=QRegularExpression("[RA]-[0-9]+-[0-9]+").globalMatch(QString::fromUtf8(bytes));while(matches.hasNext())ids.insert(matches.next().captured());check(ids==QSet<QString>{QStringLiteral("A-11-1")},"only checked advice exported despite sort/filter");}
                window.findChild<QPushButton*>("clearCheckedProblems")->click();check(!output->isEnabled(),"clear selection disables export");
                window.findChild<QPushButton*>("severityFilter0")->click();window.findChild<QPushButton*>("checkVisibleProblems")->click();check(output->isEnabled(),"visible selection supported");
                QSet<QString> expectedIds;
                for(int row=0;row<table->rowCount();++row){
                    check(table->item(row,0)->checkState()==Qt::Checked,"every visible issue checked");
                    expectedIds.insert(table->item(row,1)->text());
                }
                output->click();app.processEvents();
                auto* allDialog=window.findChild<QFileDialog*>("reportExportDialog");
                check(allDialog&&allDialog->isVisible(),"all checked issues open Word save dialog");
                if(allDialog){
                    const auto allTarget=folder.filePath("all-selected.docx");
                    allDialog->setDirectory(folder.path());
                    if(auto* edit=allDialog->findChild<QLineEdit*>("fileNameEdit"))edit->setText("all-selected.docx");
                    check(QMetaObject::invokeMethod(allDialog,"accept",Qt::DirectConnection),"all checked export accepted");
                    app.processEvents();
                    if (auto* res2 = window.findChild<QDialog*>("exportResultDialog")) {
                        res2->accept();
                        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                        app.processEvents();
                    }
                    QFile allFile(allTarget);check(allFile.open(QIODevice::ReadOnly),"all checked Word file saved");
                    const auto allBytes=allFile.readAll();QSet<QString> actualIds;
                    auto headings=QRegularExpression("([RA]-[0-9]+-[0-9]+)：").globalMatch(QString::fromUtf8(allBytes));
                    while(headings.hasNext())actualIds.insert(headings.next().captured(1));
                    check(actualIds==expectedIds,"all checked rule groups appear in exported Word body");
                }
                // Verify failure feedback dialog when target path cannot be written
#ifndef _WIN32
                {
                    const QString roDir = folder.filePath("readonly_export_dir");
                    QDir().mkpath(roDir);
                    QFile::setPermissions(roDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
                    output->click(); app.processEvents();
                    if (auto* failDialog = window.findChild<QFileDialog*>("reportExportDialog")) {
                        failDialog->setDirectory(roDir);
                        if (auto* edit = failDialog->findChild<QLineEdit*>("fileNameEdit")) edit->setText("cannot-write.docx");
                        QMetaObject::invokeMethod(failDialog, "accept", Qt::DirectConnection);
                        app.processEvents();
                        auto* failResultDlg = window.findChild<QDialog*>("exportResultDialog");
                        check(failResultDlg && failResultDlg->isVisible(), "export failure dialog shown");
                        if (failResultDlg) {
                            auto* fLbl = failResultDlg->findChild<QLabel*>("exportResultTitle");
                            check(fLbl && fLbl->text().contains(QStringLiteral("导出失败")), "export failure title shown");
                            if (!artifact.isEmpty()) failResultDlg->grab().save(QDir(artifact).filePath("export-failure-dialog.png"));
                            failResultDlg->accept();
                            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                            app.processEvents();
                        }
                    }
                    QFile::setPermissions(roDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
                }
#endif
                if(!artifact.isEmpty()){QDir().mkpath(artifact);window.grab().save(QDir(artifact).filePath("问题勾选界面.png"));}
            }
        }
        window.close();app.quit();
    });
    app.exec();return failures?1:0;
}
