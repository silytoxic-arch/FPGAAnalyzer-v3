#pragma once

#include "analysis/analyzer.h"

#include <QFuture>
#include <QFutureWatcher>
#include <QMainWindow>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <array>
#include <utility>
#include <vector>

class QAction;
class QPlainTextEdit;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QLabel;
class QStackedWidget;
class QPushButton;
class QComboBox;
class QLineEdit;
class QTabBar;
class QToolButton;
class QActionGroup;

namespace fpga::gui {
class FsmGraphCanvas;

struct GuiProjectOverrides {
    QString topModule;
    QString includeDirs;
    QString defines;
    QString blackBoxes;
    QString disabledRules;
    QString constraintFiles;
    QString waiversPath;
    bool mandatoryOnly{false};
    bool enableIncrementalCache{true};
    bool enableYosysBackend{true};
    std::vector<analysis::RuleSeverityOverride> severityOverrides;
    analysis::FsmOptimizationPriority fsmPriority{analysis::FsmOptimizationPriority::Unspecified};
    analysis::FpgaTechnology fpgaTechnology{analysis::FpgaTechnology::Unspecified};
    std::optional<bool> acceptInitialBlocks;

    bool operator==(const GuiProjectOverrides&) const = default;
};

class MainWindow final : public QMainWindow {
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;
    [[nodiscard]] static QString resolvedSettingsFilePath();
    void openProjectPath(const QString& path);
    void openSourceFiles(const QStringList& paths);
    void cancelAnalysis();
    void triggerAnalysis();
    [[nodiscard]] std::vector<std::filesystem::path> collectProtectedExportPaths(
        bool* discoveryIncompleteOut = nullptr,
        std::string* incompleteReasonOut = nullptr) const;
    [[nodiscard]] bool exportReportBytesToPath(const QString& target, const QByteArray& bytes, QString& errorOut) const;
    [[nodiscard]] bool isAnalysisRunning() const noexcept { return analysisRunning_; }
    [[nodiscard]] std::uint64_t activeTaskId() const noexcept { return activeTaskId_; }
    [[nodiscard]] int activeAnalysisStage() const noexcept {
        return activeStageToken_ ? activeStageToken_->load(std::memory_order_acquire) : 0;
    }
    [[nodiscard]] const std::optional<analysis::AnalysisResult>& lastAnalysisResult() const noexcept {
        return lastResult_;
    }
    void applyCompletedAnalysisTask(std::uint64_t taskId, analysis::AnalysisResult result);

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void applyAppearance(int mode);
    void showAnalysisSettings();
    void showRuleTreeDialog();
    void showDesignInsights();
    void showAutoFixDialog();
    void importEdaProject();
    void showProblemContextMenu(const QPoint& pos);
    void addStructuredWaiverForRow(int row);
    void showWaivedListDialog();
    void showCompareReportDialog();
    void showFindDialog();
    void filterProblems();
    void updateCheckedProblems();
    void openProject();
    void runAnalysis();
    void analysisFinished();
    void populateResult();
    void showViolation(int row);
    void openTreeLocation(QTreeWidgetItem* item);
    void loadSourceLocation(const QString& path, int line, int column = 0);
    void setSourceEncoding(const QString& encodingId);
    void applyEditorFont(const QString& family, int pointSize);
    void chooseCustomEditorFont();
    void exportReport(const QString& format);
    void showExportResultDialog(bool success, const QString& format,
                                const QString& targetPath, std::size_t itemCount,
                                qint64 byteSize, const QString& errorDetail = QString());
    void setAnalysisRunning(bool running);
    void updateCompletenessIndicator();
    void pruneFinishedTasks();
    void cancelAllInflightTasks();
    [[nodiscard]] bool canExportCurrentResult() const noexcept;
    [[nodiscard]] bool canAutoFixCurrentResult() const noexcept;
    void populateV3Docks();
    void selectRightFsm(int index);

    int appearanceMode_{0};
    int severityFilter_{0};
    bool showInfo_{true};
    QLineEdit* problemSearch_{};
    QLabel* visibleProblemCount_{};
    QTabBar* sourceTabs_{};
    std::array<QPushButton*,4> filterButtons_{};
    QString projectPath_;
    QStringList sourcePaths_;
    QString loadedSourcePath_;
    QString sourceEncoding_{QStringLiteral("auto")};
    QString codeFontFamily_;
    int codeFontSize_{13};
    QToolButton* encodingButton_{nullptr};
    QToolButton* fontButton_{nullptr};
    QActionGroup* encodingGroup_{nullptr};
    QActionGroup* fontFamilyGroup_{nullptr};
    QActionGroup* fontSizeGroup_{nullptr};
    GuiProjectOverrides projectOverrides_;
    QTreeWidget* projectTree_{nullptr};
    QTreeWidget* projectExplorerTree_{nullptr};
    QStackedWidget* leftDockStack_{nullptr};
    QLabel* leftDockTitle_{nullptr};
    QStackedWidget* rightDockStack_{nullptr};
    QLabel* rightDockTitle_{nullptr};
    FsmGraphCanvas* rightFsmCanvas_{nullptr};
    QComboBox* rightFsmSelector_{nullptr};
    QLabel* rightFsmSummary_{nullptr};
    QTableWidget* rightClockTable_{nullptr};
    QTableWidget* rightComplexityTable_{nullptr};
    QLabel* bottomDockTitle_{nullptr};
    QPlainTextEdit* messagesLog_{nullptr};
    QTableWidget* waiversTable_{nullptr};
    QLabel* metricsInlineSummary_{nullptr};
    QLabel* statusBadge_{nullptr};
    QPlainTextEdit* sourceEditor_{nullptr};
    QTableWidget* problemsTable_{nullptr};
    QTableWidget* softwareMetricsTable_{nullptr};
    QTableWidget* statisticsTable_{nullptr};
    QPlainTextEdit* violationDetails_{nullptr};
    QStackedWidget* pages_{nullptr};
    QComboBox* standardSelector_{nullptr};
    QLabel* projectName_{nullptr};
    QLabel* sourceTitle_{nullptr};
    std::array<QLabel*, 8> metricValues_{};
    std::array<QLabel*, 8> metricNotes_{};
    QAction* openProjectAction_{nullptr};
    QAction* importEdaAction_{nullptr};
    QAction* analyzeAction_{nullptr};
    QAction* cancelAction_{nullptr};
    QAction* ruleTreeAction_{nullptr};
    QAction* designInsightsAction_{nullptr};
    QAction* autoFixAction_{nullptr};
    QAction* waivedListAction_{nullptr};
    QAction* compareReportAction_{nullptr};
    QAction* findAction_{nullptr};
    QAction* exportDescriptionsAction_{};
    QAction* exportHtmlAction_{nullptr};
    QAction* exportSarifAction_{nullptr};
    QAction* exportStatisticsAction_{nullptr};
    bool analysisRunning_{false};
    bool closing_{false};
    std::uint64_t activeTaskId_{0};
    std::shared_ptr<std::atomic<bool>> activeCancelToken_;
    std::shared_ptr<std::atomic<int>> activeStageToken_;
    std::vector<std::pair<std::shared_ptr<std::atomic<bool>>, QFuture<void>>> inflightTasks_;
    std::optional<analysis::AnalysisResult> lastResult_;
};

} // namespace fpga::gui
