#pragma once

#include "analysis/analyzer.h"
#include "analysis/auto_fixer.h"
#include "analysis/waiver_store.h"

#include <QDialog>
#include <QPointF>
#include <QString>
#include <QWidget>

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class QComboBox;
class QCheckBox;
class QFrame;
class QLabel;
class QLineEdit;
class QMouseEvent;
class QPlainTextEdit;
class QPushButton;
class QSvgRenderer;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;
class QWheelEvent;

namespace fpga::gui {

// True interactive Vector SVG renderer for FSM visualization (QSvgRenderer + zoom & drag-pan).
class FsmGraphCanvas final : public QWidget {
public:
    explicit FsmGraphCanvas(QWidget* parent = nullptr);
    ~FsmGraphCanvas() override;
    void setFsm(const analysis::FsmDiagramSummary* fsm);
    void setDark(bool dark);
    void setShowConditions(bool show);
    void zoomIn();
    void zoomOut();
    void resetView();
    [[nodiscard]] const std::string& svgXml() const noexcept { return svgXml_; }
    [[nodiscard]] bool renderToPng(const QString& path, double scale = 2.0) const;

protected:
    void paintEvent(QPaintEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    void rebuildSvg();

    std::optional<analysis::FsmDiagramSummary> fsm_;
    std::string svgXml_;
    std::unique_ptr<QSvgRenderer> renderer_;
    bool dark_{false};
    bool showConditions_{true};
    double zoom_{1.0};
    QPointF pan_{0.0, 0.0};
    bool dragging_{false};
    QPointF lastMousePos_{0.0, 0.0};
};

// Interactive Vector SVG FSM Graph + Clock/Reset Topology + Complexity dialog.
class DesignInsightsDialog final : public QDialog {
public:
    using JumpCallback = std::function<void(const QString& file, int line)>;
    DesignInsightsDialog(const analysis::AnalysisResult& result, bool dark,
                         JumpCallback onJump, QWidget* parent = nullptr);

private:
    void selectFsm(int index);

    std::vector<analysis::FsmDiagramSummary> fsms_;
    QComboBox* fsmSelector_{nullptr};
    QLabel* fsmSummaryLabel_{nullptr};
    FsmGraphCanvas* fsmCanvas_{nullptr};
    QTableWidget* fsmTransitionsTable_{nullptr};
};

// Interactive chapter-grouped rule tree configuration dialog (222 GJB rules)
// with per-rule severity overrides, fact-layer badges, code examples, and ruleset I/O.
class RuleTreeDialog final : public QDialog {
public:
    RuleTreeDialog(const QString& standardId,
                   const QStringList& currentlyDisabled,
                   bool mandatoryOnly,
                   const std::vector<analysis::RuleSeverityOverride>& currentOverrides = {},
                   QWidget* parent = nullptr);

    [[nodiscard]] QStringList disabledRules() const;
    [[nodiscard]] bool mandatoryOnly() const;
    [[nodiscard]] std::vector<analysis::RuleSeverityOverride> severityOverrides() const;

private:
    void filterTree(const QString& query);
    void updateRulePreview(QTreeWidgetItem* item);
    void importRuleset();
    void exportRuleset();
    void exportTemplate();

    QString standardId_;
    QLineEdit* searchEdit_{nullptr};
    QCheckBox* mandatoryCheck_{nullptr};
    QTreeWidget* ruleTree_{nullptr};
    QPlainTextEdit* examplePreview_{nullptr};
};

// Structured waiver creation dialog (reason, author, approver, date).
class WaiverDialog final : public QDialog {
public:
    WaiverDialog(const analysis::Violation& violation, QWidget* parent = nullptr);
    [[nodiscard]] std::optional<analysis::StructuredWaiver> waiver() const;

private:
    analysis::Violation violation_;
    QLineEdit* reasonEdit_{nullptr};
    QLineEdit* authorEdit_{nullptr};
    QLineEdit* approverEdit_{nullptr};
    QLineEdit* dateEdit_{nullptr};
};

// Safe Auto-Fix Unified Diff preview & apply dialog.
class AutoFixDialog final : public QDialog {
public:
    explicit AutoFixDialog(analysis::AutoFixPlan plan, bool dark, QWidget* parent = nullptr);
    [[nodiscard]] bool applied() const noexcept { return applied_; }

private:
    analysis::AutoFixPlan plan_;
    bool applied_{false};
};

// Historical JSON Report Regression Comparison dialog (+Added / -Fixed / =Unchanged).
class ReportCompareDialog final : public QDialog {
public:
    using JumpCallback = std::function<void(const QString& file, int line)>;
    ReportCompareDialog(const analysis::ReportComparison& comparison,
                        JumpCallback onJump, QWidget* parent = nullptr);
};

struct RtlSearchHit {
    QString filePath;
    QString fileName;
    int line{1};
    int column{1};
    int charOffset{0};
    int length{0};
    QString lineText;
};

struct RtlSearchCallbacks {
    // Returns {1-based current match index (0 if not found), total matches in current file}.
    std::function<std::pair<int, int>(const QString& query, bool backward,
                                      bool wholeWord, bool matchCase, bool wrap)> findStep;
    std::function<int(const QString& query, bool wholeWord, bool matchCase)> countCurrent;
    std::function<QList<RtlSearchHit>(const QString& query, bool wholeWord, bool matchCase)> findInCurrent;
    std::function<QList<RtlSearchHit>(const QString& query, bool wholeWord, bool matchCase)> findInOpenFiles;
    std::function<QList<RtlSearchHit>(const QString& query, bool wholeWord, bool matchCase)> findInProject;
    std::function<void(const RtlSearchHit& hit, const QString& query,
                       bool wholeWord, bool matchCase)> jumpToHit;
    std::function<void(const QString& query, bool wholeWord, bool matchCase)> liveHighlight;
    std::function<void()> onClosed;
};

// Non-modal RTL Keyword Find dialog matching the application's studio aesthetic.
class RtlSearchDialog final : public QDialog {
public:
    RtlSearchDialog(RtlSearchCallbacks callbacks, QWidget* parent = nullptr);
    void setInitialQuery(const QString& query);
    void focusQueryInput();

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void recordHistory(const QString& query);
    void showResults(const QString& scopeLabel, const QString& query, const QList<RtlSearchHit>& hits);
    void runScopeSearch();
    void updateLiveCounter();

    RtlSearchCallbacks callbacks_;
    int searchScope_{0}; // 0=当前文件, 1=已打开文件, 2=整个工程
    QLineEdit* queryEdit_{nullptr};
    QPushButton* historyBtn_{nullptr};
    QPushButton* matchCaseChip_{nullptr};
    QPushButton* wholeWordChip_{nullptr};
    QPushButton* wrapChip_{nullptr};
    std::array<QPushButton*, 3> scopeButtons_{};
    QLabel* matchBadge_{nullptr};
    QLabel* statusLabel_{nullptr};
    QFrame* resultsPanel_{nullptr};
    QLabel* resultsTitle_{nullptr};
    QTableWidget* resultsTable_{nullptr};
    QStringList history_;
    QList<RtlSearchHit> lastHits_;
};

} // namespace fpga::gui
