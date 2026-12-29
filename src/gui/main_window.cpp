#include "gui/main_window.h"
#include "gui/studio_widgets.h"
#include "gui/v2_dialogs.h"
#include "gui/win32_window_theme.h"

#include "analysis/analysis_cache.h"
#include "analysis/auto_fixer.h"
#include "analysis/baseline.h"
#include "analysis/report_diff.h"
#include "analysis/rule_localization.h"
#include "analysis/software_metrics.h"
#include "analysis/standard_profiles.h"
#include "analysis/waiver_store.h"
#include "analysis/yosys_backend.h"
#include "core/application_info.h"
#include "core/safe_file_io.h"
#include "project/config_file.h"
#include "project/eda_project_importer.h"
#include "project/file_list.h"
#include "report/report_writer.h"
#include "report/problem_descriptions.h"

#include <QAction>
#include <QBrush>
#include <QClipboard>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QApplication>
#include <QActionGroup>
#include <QStyleHints>
#include <QDialog>
#include <QCheckBox>
#include <QLineEdit>
#include <QTabBar>
#include <QSignalBlocker>
#include <QDockWidget>
#include <QFile>
#include <QFileDialog>
#include <QFileSystemModel>
#include <QFrame>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QStackedWidget>
#include <QSplitter>
#include <QButtonGroup>
#include <QHeaderView>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QKeySequence>
#include <QPlainTextEdit>
#include <QSaveFile>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QStatusBar>
#include <QTableWidget>
#include <QTimer>
#include <QTextBlock>
#include <QToolButton>
#include <QTextCursor>
#include <QTextDocument>
#include <QToolBar>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QtConcurrentRun>

#include <filesystem>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string_view>
#include <utility>

namespace fpga::gui {
namespace {

constexpr int FilePathRole = Qt::UserRole + 1;
constexpr int LineRole = Qt::UserRole + 2;
constexpr int ViolationIndexRole = Qt::UserRole + 3;
class SeverityItem final : public QTableWidgetItem {
public:
    SeverityItem(const QString& label, analysis::Severity level):QTableWidgetItem(label) {
        int rank=4;
        switch(level){case analysis::Severity::Critical:rank=0;break;case analysis::Severity::Error:rank=1;break;
        case analysis::Severity::Warning:rank=2;break;case analysis::Severity::Suggestion:rank=3;break;case analysis::Severity::Info:break;}
        setData(Qt::UserRole+4,rank);
    }
    bool operator<(const QTableWidgetItem& other)const override {
        const auto rank=data(Qt::UserRole+4).toInt(), right=other.data(Qt::UserRole+4).toInt();
        return rank!=right ? rank<right : data(ViolationIndexRole).toULongLong()<other.data(ViolationIndexRole).toULongLong();
    }
};


// Aggregate rows stay above files for either sort direction and every column.
class StatisticsItem final : public QTableWidgetItem {
public:
    StatisticsItem(const QString& text, int summaryOrder)
        : QTableWidgetItem(text), summaryOrder_(summaryOrder) {}
    bool operator<(const QTableWidgetItem& other) const override {
        const auto* right = dynamic_cast<const StatisticsItem*>(&other);
        if (right && summaryOrder_ != right->summaryOrder_) {
            const auto* table = tableWidget();
            const bool descending = table && table->horizontalHeader()->sortIndicatorOrder() == Qt::DescendingOrder;
            return descending ? summaryOrder_ > right->summaryOrder_ : summaryOrder_ < right->summaryOrder_;
        }
        return QTableWidgetItem::operator<(other);
    }
private:
    int summaryOrder_;
};

// Resize the actual section on every pointer move. Retain the viewport offset
// when the content shrinks at the right edge, so the border follows the pointer
// instead of jumping as the scrollbar range clamps. Ordinary scrolling or a
// viewport resize releases the temporary trailing space.
class ColumnResizeHeader final : public QHeaderView {
public:
    explicit ColumnResizeHeader(QWidget* parent) : QHeaderView(Qt::Horizontal, parent),
        table_(qobject_cast<QTableWidget*>(parent)) {
        setLayoutDirection(Qt::LeftToRight);
        setMouseTracking(true);
        setSectionResizeMode(QHeaderView::Interactive);
        setStretchLastSection(false);
        setCascadingSectionResizes(false);
        setSectionsMovable(false);
        if (table_) {
            auto* scroll = table_->horizontalScrollBar();
            connect(scroll, &QScrollBar::rangeChanged, this, [this, scroll](int, int maximum) {
                if (!adjustingScroll_ && preservedOffset_ >= 0 && maximum < preservedOffset_) {
                    adjustingScroll_ = true;
                    scroll->setMaximum(preservedOffset_);
                    scroll->setValue(preservedOffset_);
                    adjustingScroll_ = false;
                }
            });
            connect(scroll, &QScrollBar::valueChanged, this, [this](int value) {
                if (!adjustingScroll_ && resizingColumn_ < 0 && preservedOffset_ >= 0 &&
                    value != preservedOffset_) {
                    preservedOffset_ = -1;
                    QTimer::singleShot(0, this, [this] { table_->doItemsLayout(); });
                }
            });
        }
    }
protected:
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            const int column = boundaryAt(qRound(event->position().x()));
            if (column >= 0) {
                resizingColumn_ = column;
                dragStartGlobalX_ = event->globalPosition().x();
                dragStartWidth_ = sectionSize(column);
                preservedOffset_ = table_ ? table_->horizontalScrollBar()->value() : -1;
                event->accept();
                return;
            }
        }
        QHeaderView::mousePressEvent(event);
    }
    void mouseMoveEvent(QMouseEvent* event) override {
        if (resizingColumn_ >= 0) {
            resizeAt(event->globalPosition().x());
            event->accept();
            return;
        }
        if (boundaryAt(qRound(event->position().x())) >= 0) {
            viewport()->setCursor(Qt::SplitHCursor);
            event->accept();
            return;
        }
        viewport()->setCursor(Qt::ArrowCursor);
        QHeaderView::mouseMoveEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent* event) override {
        if (resizingColumn_ >= 0 && event->button() == Qt::LeftButton) {
            resizeAt(event->globalPosition().x());
            resizingColumn_ = -1;
            event->accept();
            return;
        }
        QHeaderView::mouseReleaseEvent(event);
    }
    void resizeEvent(QResizeEvent* event) override {
        if (resizingColumn_ < 0) preservedOffset_ = -1;
        QHeaderView::resizeEvent(event);
    }
    void leaveEvent(QEvent* event) override {
        if (resizingColumn_ < 0) viewport()->setCursor(Qt::ArrowCursor);
        QHeaderView::leaveEvent(event);
    }
private:
    void resizeAt(qreal globalX) {
        const int width = std::clamp(dragStartWidth_ + qRound(globalX - dragStartGlobalX_),
                                     minimumSectionSize(), maximumSectionSize());
        resizeSection(resizingColumn_, width);
        if (table_) {
            if (preservedOffset_ >= 0) {
                adjustingScroll_ = true;
                table_->horizontalScrollBar()->setValue(preservedOffset_);
                adjustingScroll_ = false;
            }
            table_->viewport()->update();
        }
    }
    int boundaryAt(int x) const {
        constexpr int hitRadius = 8;
        for (int visual = 0; visual < count(); ++visual) {
            const int column = logicalIndex(visual);
            if (isSectionHidden(column)) continue;
            const int right = sectionViewportPosition(column) + sectionSize(column);
            if (right >= 0 && right <= viewport()->width() && std::abs(x - right) <= hitRadius)
                return column;
        }
        return -1;
    }
    QTableWidget* table_{};
    int resizingColumn_{-1};
    int preservedOffset_{-1};
    qreal dragStartGlobalX_{};
    int dragStartWidth_{};
    bool adjustingScroll_{};
};

// QTableWidget stops painting cell dividers after the last data row. Keep the
// column boundaries visible across the entire result frame, including when a
// scan returns no rows, so the draggable header edges have a clear target.
class ResultTable final : public QTableWidget {
public:
    ResultTable(int rows, int columns, QWidget* parent) : QTableWidget(rows, columns, parent) {}

protected:
    void paintEvent(QPaintEvent* event) override {
        QTableWidget::paintEvent(event);
        if (!showGrid()) return;
        const int filledBottom = rowCount() > 0
            ? rowViewportPosition(rowCount() - 1) + rowHeight(rowCount() - 1)
            : 0;
        if (filledBottom >= viewport()->height()) return;
        QPainter painter(viewport());
        painter.setClipRect(event->rect());
        painter.setPen(QColor(palette().color(QPalette::Window).lightness()<128?"#414147":"#d8d9df"));
        for (int column = 0; column < columnCount(); ++column) {
            if (isColumnHidden(column)) continue;
            const int edge = columnViewportPosition(column) + columnWidth(column) - 1;
            if (edge >= 0 && edge < viewport()->width())
                painter.drawLine(edge, std::max(0, filledBottom), edge, viewport()->height() - 1);
        }
        const int rowHeight = verticalHeader()->defaultSectionSize();
        if (rowHeight > 0) {
            for (int y = std::max(0, filledBottom) + rowHeight - 1;
                 y < viewport()->height(); y += rowHeight)
                painter.drawLine(0, y, viewport()->width() - 1, y);
        }
    }
};

QString chineseRuleSummary(std::string_view ruleId) {
    if (const auto detail = analysis::findStandardRuleDetail(ruleId)) {
        return QString::fromUtf8(detail->summary.data(), static_cast<int>(detail->summary.size()));
    }
    const auto summary = analysis::chineseRuleSummary(ruleId);
    return QString::fromUtf8(summary.data(), static_cast<int>(summary.size()));
}

std::filesystem::path filesystemPath(const QString& path) {
#ifdef _WIN32
    return std::filesystem::path(path.toStdWString());
#else
    return std::filesystem::path(path.toUtf8().constData());
#endif
}

QString displayPath(const std::filesystem::path& path) {
#ifdef _WIN32
    return QString::fromStdWString(path.wstring());
#else
    const auto value = path.string();
    return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
#endif
}

QString severityText(analysis::Severity severity) {
    switch (severity) {
    case analysis::Severity::Critical: return QStringLiteral("严重");
    case analysis::Severity::Error: return QStringLiteral("错误");
    case analysis::Severity::Warning: return QStringLiteral("警告");
    case analysis::Severity::Suggestion: return QStringLiteral("建议");
    case analysis::Severity::Info: return QStringLiteral("提示");
    }
    return {};
}

QString designUnitKindText(parser::DesignUnitKind kind) {
    switch (kind) {
    case parser::DesignUnitKind::VerilogModule: return QStringLiteral("Verilog 模块");
    case parser::DesignUnitKind::VhdlEntity: return QStringLiteral("VHDL 实体");
    }
    return QStringLiteral("未知");
}

QColor severityColor(analysis::Severity severity) {
    switch (severity) {
    case analysis::Severity::Critical:
    case analysis::Severity::Error: return QColor("#AD4D47");
    case analysis::Severity::Warning: return QColor("#986528");
    case analysis::Severity::Suggestion:
    case analysis::Severity::Info: return QColor("#49645B");
    }
    return {};
}

QStringList splitListField(const QString& text, bool splitSpaces) {
    QString normalized = text;
    normalized.replace(QChar(';'), QChar(','));
    normalized.replace(QChar('\n'), QChar(','));
    if (splitSpaces) normalized.replace(QChar(' '), QChar(','));
    QStringList items;
    for (const auto& part : normalized.split(QChar(','), Qt::SkipEmptyParts)) {
        const auto trimmed = part.trimmed();
        if (!trimmed.isEmpty()) items.push_back(trimmed);
    }
    return items;
}

analysis::AnalysisResult analyzeProject(const QString& projectPath, const QStringList& sourcePaths,
                                       const QString& standardId,
                                       const GuiProjectOverrides& overrides,
                                       const std::shared_ptr<std::atomic<bool>>& cancelToken = nullptr,
                                       const std::shared_ptr<std::atomic<int>>& stageToken = nullptr) {
    const auto root = filesystemPath(projectPath);
    analysis::AnalysisOptions options;
    options.standardId = standardId.toStdString();
    options.cancelToken = cancelToken;
    options.activeStageToken = stageToken;
    options.projectRoot = root;
    std::optional<std::filesystem::path> baselinePath;
    std::vector<std::filesystem::path> fileListInputs;
    const auto configPath = root / ".fpga-lint.conf";
    std::error_code error;
    if (std::filesystem::is_regular_file(configPath, error)) {
        auto loaded = project::loadConfigFile(configPath);
        if (!loaded.errors.empty()) {
            analysis::AnalysisResult result;
            result.errors = std::move(loaded.errors);
            return result;
        }
        options = std::move(loaded.config.analysis);
        options.standardId = standardId.toStdString();
        options.cancelToken = cancelToken;
        options.projectRoot = root;
        baselinePath = std::move(loaded.config.baseline);
        for (const auto& fileList : loaded.config.fileLists) {
            auto list = project::loadFileList(fileList);
            if (!list.errors.empty()) {
                analysis::AnalysisResult result;
                result.errors = std::move(list.errors);
                return result;
            }
            fileListInputs.insert(fileListInputs.end(),
                std::make_move_iterator(list.inputs.begin()),
                std::make_move_iterator(list.inputs.end()));
            options.includeDirectories.insert(options.includeDirectories.end(),
                std::make_move_iterator(list.includeDirectories.begin()),
                std::make_move_iterator(list.includeDirectories.end()));
            options.defines.insert(options.defines.end(),
                std::make_move_iterator(list.defines.begin()),
                std::make_move_iterator(list.defines.end()));
        }
    }
    // Apply explicit GUI project overrides on top of .fpga-lint.conf defaults.
    if (!overrides.topModule.trimmed().isEmpty()) {
        options.topModule = overrides.topModule.trimmed().toStdString();
    }
    for (const auto& dir : splitListField(overrides.includeDirs, false)) {
        auto path = filesystemPath(dir);
        if (path.is_relative()) path = root / path;
        options.includeDirectories.push_back(path.lexically_normal());
    }
    for (const auto& macro : splitListField(overrides.defines, true)) {
        options.defines.push_back(macro.toStdString());
    }
    for (const auto& box : splitListField(overrides.blackBoxes, true)) {
        options.blackBoxes.push_back(box.toStdString());
    }
    for (const auto& rule : splitListField(overrides.disabledRules, true)) {
        options.disabledRules.push_back(rule.toStdString());
    }
    if (overrides.fsmPriority != analysis::FsmOptimizationPriority::Unspecified) {
        options.fsmOptimizationPriority = overrides.fsmPriority;
    }
    if (overrides.fpgaTechnology != analysis::FpgaTechnology::Unspecified) {
        options.powerOnPolicy.technology = overrides.fpgaTechnology;
    }
    if (overrides.acceptInitialBlocks.has_value()) {
        options.powerOnPolicy.acceptInitialBlocks = overrides.acceptInitialBlocks;
    }
    for (const auto& cpath : splitListField(overrides.constraintFiles, false)) {
        auto path = filesystemPath(cpath);
        if (path.is_relative()) path = root / path;
        options.constraintFiles.push_back(path.lexically_normal());
    }
    options.mandatoryOnly = overrides.mandatoryOnly;
    options.enableIncrementalCache = overrides.enableIncrementalCache;
    options.enableYosysBackend = overrides.enableYosysBackend;
    if (!overrides.severityOverrides.empty()) {
        options.severityOverrides = overrides.severityOverrides;
    }
    std::optional<std::filesystem::path> waiversFile;
    if (!overrides.waiversPath.trimmed().isEmpty()) {
        auto wpath = filesystemPath(overrides.waiversPath.trimmed());
        if (wpath.is_relative()) wpath = root / wpath;
        waiversFile = wpath.lexically_normal();
    } else if (std::filesystem::is_regular_file(root / ".fpga-waivers.json", error)) {
        waiversFile = root / ".fpga-waivers.json";
    }
    if (waiversFile) {
        auto loadedWaivers = analysis::loadWaiverFile(*waiversFile);
        if (!loadedWaivers.errors.empty()) {
            analysis::AnalysisResult werr;
            werr.errors = std::move(loadedWaivers.errors);
            return werr;
        }
        options.waivers.insert(options.waivers.end(),
            std::make_move_iterator(loadedWaivers.waivers.begin()),
            std::make_move_iterator(loadedWaivers.waivers.end()));
    }
    if(options.standardId=="GJB10157-2021") {
        for(const auto& id:options.disabledRules)if(id!="all"&&
            (!(id.starts_with("R-")||id.starts_with("A-"))||!analysis::findStandardRuleDetail("gjb10157",id))) {
            analysis::AnalysisResult invalid;invalid.errors.push_back("Verilog 配置仅接受 R-X-X、A-X-X 标准规则编号。");return invalid;
        }
        if(!options.severityOverrides.empty()){analysis::AnalysisResult invalid;invalid.errors.push_back("Verilog 规则等级固定为错误或建议，请移除配置文件中的等级覆盖。");return invalid;}
    }
    std::vector<std::filesystem::path> inputs;
    for (const auto& path : sourcePaths) inputs.push_back(filesystemPath(path));
    if (inputs.empty()) {
        if (!fileListInputs.empty()) inputs = std::move(fileListInputs);
        else inputs.push_back(root); // Legacy directory/CLI startup compatibility.
    }
    const auto optionsCopy = options;
    auto result = analysis::Analyzer(std::move(options)).analyzePaths(inputs);
    if (baselinePath) {
        auto baseline = analysis::loadBaseline(*baselinePath);
        if (!baseline.errors.empty()) {
            result.errors.insert(result.errors.end(), baseline.errors.begin(), baseline.errors.end());
        } else {
            analysis::applyBaseline(result, baseline.entries);
        }
    }
    result.completeness = analysis::reduceAnalysisCompleteness(result, optionsCopy);
    return result;
}

std::unique_ptr<QSettings> createAppSettings() {
    const QString overrideDir = qEnvironmentVariable("FPGA_ANALYZER_SETTINGS_DIR").trimmed();
    if (!overrideDir.isEmpty()) {
        QDir().mkpath(overrideDir);
        const QString iniPath = QDir(overrideDir).filePath(QStringLiteral("FPGAHDLStaticAnalyzer.ini"));
        return std::make_unique<QSettings>(iniPath, QSettings::IniFormat);
    }
    return std::make_unique<QSettings>(
        QSettings::defaultFormat(), QSettings::UserScope,
        QStringLiteral("FPGAAnalyzer"), QStringLiteral("FPGAHDLStaticAnalyzer"));
}

} // namespace

QString MainWindow::resolvedSettingsFilePath() {
    const QString overrideDir = qEnvironmentVariable("FPGA_ANALYZER_SETTINGS_DIR").trimmed();
    if (!overrideDir.isEmpty()) {
        return QDir(overrideDir).filePath(QStringLiteral("FPGAHDLStaticAnalyzer.ini"));
    }
    QSettings probe(QSettings::defaultFormat(), QSettings::UserScope,
                    QStringLiteral("FPGAAnalyzer"), QStringLiteral("FPGAHDLStaticAnalyzer"));
    return probe.fileName();
}

MainWindow::~MainWindow() {
    closing_ = true;
    cancelAllInflightTasks();
    for (auto& [tok, fut] : inflightTasks_) {
        if (tok) tok->store(true, std::memory_order_release);
        if (fut.isRunning()) {
            fut.waitForFinished();
        }
    }
    inflightTasks_.clear();
}

void MainWindow::closeEvent(QCloseEvent* event) {
    closing_ = true;
    cancelAllInflightTasks();
    QMainWindow::closeEvent(event);
}

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    const auto info = application_info();
    setWindowTitle(QString::fromUtf8(info.name.data(), static_cast<int>(info.name.size())));
    resize(1440, 940);
    setMinimumSize(980, 680);

    sourceEditor_ = new SourceEditor(this);
    sourceEditor_->setObjectName("sourceEditor");
    sourceEditor_->setReadOnly(true);
    sourceEditor_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    sourceEditor_->setLineWrapMode(QPlainTextEdit::NoWrap);
    sourceEditor_->setPlaceholderText(tr("选择 RTL 源码文件后即可分析；支持多选 Verilog、SystemVerilog 和 VHDL。"));
    sourceEditor_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    setCursor(Qt::ArrowCursor);
    projectTree_ = new QTreeWidget(this);
    projectTree_->setObjectName("projectTree");
    projectTree_->setColumnCount(3);
    projectTree_->setHeaderLabels({tr("设计单元 / 实例"), tr("类型"), tr("源文件")});
    projectTree_->header()->setStretchLastSection(true);
    projectTree_->header()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    projectTree_->header()->setSectionResizeMode(0, QHeaderView::Interactive);
    projectTree_->header()->setSectionResizeMode(1, QHeaderView::Interactive);
    projectTree_->header()->setSectionResizeMode(2, QHeaderView::Interactive);
    projectTree_->setColumnWidth(0, 158);
    projectTree_->setColumnWidth(1, 68);
    projectTree_->setColumnWidth(2, 130);
    projectTree_->setTextElideMode(Qt::ElideRight);
    projectTree_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    projectTree_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    projectTree_->viewport()->setCursor(Qt::ArrowCursor);
    auto* emptyRoot = new QTreeWidgetItem(projectTree_, {tr("尚未加载工程"), tr("—"), tr("点击左上角打开源码")});
    emptyRoot->setFlags(Qt::NoItemFlags);
    projectTree_->setHeaderHidden(false);
    projectTree_->setColumnHidden(1, false);
    projectTree_->setColumnHidden(2, false);

    problemsTable_ = new ResultTable(0, 6, this);
    problemsTable_->setObjectName("problemsTable");
    problemsTable_->setLayoutDirection(Qt::LeftToRight);
    problemsTable_->setHorizontalHeader(new ColumnResizeHeader(problemsTable_));
    problemsTable_->setHorizontalHeaderLabels(
        {tr("级别"), tr("规则"), tr("问题描述"), tr("单元 / 信号"), tr("文件"), tr("行号")});
    problemsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    problemsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    problemsTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    problemsTable_->setSortingEnabled(true);
    problemsTable_->horizontalHeader()->setMinimumSectionSize(48);
    // Room for the required checkbox and the full severity label.
    problemsTable_->setColumnWidth(0, 104);
    problemsTable_->setColumnWidth(1, 110);
    problemsTable_->setColumnWidth(2, 380);
    problemsTable_->setColumnWidth(3, 128);
    problemsTable_->setColumnWidth(4, 165);
    problemsTable_->setColumnWidth(5, 68);
    problemsTable_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);

    statisticsTable_ = new ResultTable(0, 6, this);
    statisticsTable_->setObjectName("statisticsTable");
    statisticsTable_->setLayoutDirection(Qt::LeftToRight);
    statisticsTable_->setHorizontalHeader(new ColumnResizeHeader(statisticsTable_));
    statisticsTable_->setHorizontalHeaderLabels(
        {tr("文件 / 语言汇总"), tr("语言 / 文件数"), tr("总行数"), tr("代码行"), tr("注释行"), tr("空白行")});
    statisticsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    statisticsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    statisticsTable_->setSortingEnabled(true);
    statisticsTable_->horizontalHeader()->setMinimumSectionSize(60);
    statisticsTable_->setColumnWidth(0, 420);
    statisticsTable_->setColumnWidth(1, 190);
    for (int column = 2; column < 6; ++column) statisticsTable_->setColumnWidth(column, 125);
    statisticsTable_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    statisticsTable_->setToolTip(tr("统计原始源码，包含条件编译分支。混合代码/注释行计为代码行；总行数 = 代码行 + 注释行 + 空白行。双击文件查看源码。语言汇总保持在顶部，点击表头对文件明细排序。"));

    softwareMetricsTable_ = new QTableWidget(0, 4, this);
    softwareMetricsTable_->setObjectName("softwareMetricsTable");
    softwareMetricsTable_->setLayoutDirection(Qt::LeftToRight);
    softwareMetricsTable_->setHorizontalHeaderLabels(
        {tr("序号"), tr("度量数据"), tr("度量值"), tr("采集说明 / 明细")});
    softwareMetricsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    softwareMetricsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    softwareMetricsTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    softwareMetricsTable_->setAlternatingRowColors(false);
    softwareMetricsTable_->setWordWrap(true);
    softwareMetricsTable_->setShowGrid(true);
    softwareMetricsTable_->setGridStyle(Qt::SolidLine);
    softwareMetricsTable_->setFrameShape(QFrame::Box);
    softwareMetricsTable_->setFrameShadow(QFrame::Plain);
    softwareMetricsTable_->setLineWidth(1);
    softwareMetricsTable_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    softwareMetricsTable_->verticalHeader()->hide();
    softwareMetricsTable_->verticalHeader()->setDefaultSectionSize(30);
    softwareMetricsTable_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    softwareMetricsTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    softwareMetricsTable_->horizontalHeader()->setStretchLastSection(true);
    softwareMetricsTable_->setColumnWidth(0, 48);
    softwareMetricsTable_->setColumnWidth(1, 180);
    softwareMetricsTable_->setColumnWidth(2, 180);

    violationDetails_ = new QPlainTextEdit(this);
    violationDetails_->setObjectName("violationDetails");
    violationDetails_->setReadOnly(true);
    violationDetails_->setPlaceholderText(tr("选择问题后可查看详细说明和修改建议。"));

    installGlobalPopupPolishGuard(QCoreApplication::instance());

    auto* fileMenu = menuBar()->addMenu(tr("文件(&F)"));
    polishRoundedMenuPopup(fileMenu);
    openProjectAction_ = fileMenu->addAction(tr("打开 RTL 源码(&O)…"));
    openProjectAction_->setObjectName("openProjectAction");
    openProjectAction_->setShortcut(QKeySequence::Open);
    importEdaAction_ = fileMenu->addAction(tr("导入 EDA 工程 (.xpr/.qsf/.prj)…"));
    importEdaAction_->setObjectName("importEdaProjectAction");
    fileMenu->addSeparator();
    exportDescriptionsAction_ = fileMenu->addAction(tr("导出勾选问题描述（Word）…"));
    exportDescriptionsAction_->setObjectName("exportDescriptionsAction");
    exportDescriptionsAction_->setEnabled(false);
    exportHtmlAction_ = fileMenu->addAction(tr("导出 HTML 报告(&H)…"));
    exportSarifAction_ = fileMenu->addAction(tr("导出 SARIF 报告(&S)…"));
    exportStatisticsAction_ = fileMenu->addAction(tr("导出行数统计 CSV(&C)…"));
    exportStatisticsAction_->setEnabled(false);
    exportHtmlAction_->setEnabled(false);
    exportSarifAction_->setEnabled(false);
    fileMenu->addSeparator();
    auto* exitAction = fileMenu->addAction(tr("退出(&X)"));

    auto* analysisMenu = menuBar()->addMenu(tr("分析(&A)"));
    polishRoundedMenuPopup(analysisMenu);
    analyzeAction_ = analysisMenu->addAction(tr("运行分析(&R)"));
    analyzeAction_->setObjectName("runAnalysisAction");
    analyzeAction_->setEnabled(false);
    analyzeAction_->setShortcut(QKeySequence(QStringLiteral("Ctrl+R")));
    cancelAction_ = analysisMenu->addAction(tr("停止分析(&S)"));
    cancelAction_->setObjectName("cancelAnalysisAction");
    cancelAction_->setEnabled(false);
    cancelAction_->setShortcut(QKeySequence(QStringLiteral("Ctrl+.")));
    ruleTreeAction_ = analysisMenu->addAction(tr("可视化规则树配置…"));
    ruleTreeAction_->setObjectName("ruleTreeAction");
    ruleTreeAction_->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+R")));
    autoFixAction_ = analysisMenu->addAction(tr("安全自动修复预览…"));
    autoFixAction_->setObjectName("autoFixAction");
    autoFixAction_->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+F")));
    autoFixAction_->setEnabled(false);
    waivedListAction_ = analysisMenu->addAction(tr("查看结构化豁免清单…"));
    waivedListAction_->setObjectName("waivedListAction");
    waivedListAction_->setEnabled(false);
    compareReportAction_ = analysisMenu->addAction(tr("与历史 JSON 报告对比…"));
    compareReportAction_->setObjectName("compareReportAction");
    compareReportAction_->setEnabled(false);

    auto* viewMenu = menuBar()->addMenu(tr("视图(&V)"));
    polishRoundedMenuPopup(viewMenu);
    designInsightsAction_ = viewMenu->addAction(tr("设计可视化与 FSM 状态图…"));
    designInsightsAction_->setObjectName("designInsightsAction");
    designInsightsAction_->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+D")));
    designInsightsAction_->setEnabled(false);
    viewMenu->addSeparator();
    findAction_ = viewMenu->addAction(tr("查找 RTL 关键字…(&F)"));
    findAction_->setObjectName("findRtlAction");
    findAction_->setShortcut(QKeySequence::Find);
    connect(findAction_, &QAction::triggered, this, &MainWindow::showFindDialog);
    auto* helpMenu = menuBar()->addMenu(tr("帮助(&H)"));
    polishRoundedMenuPopup(helpMenu);
    auto* aboutAction = helpMenu->addAction(tr("关于(&B)"));

    auto* workbench = new QWidget(this);
    workbench->setObjectName("workbench");
    workbench->setCursor(Qt::ArrowCursor);
    auto* rootShell = new QVBoxLayout(workbench);
    rootShell->setContentsMargins(0, 0, 0, 0);
    rootShell->setSpacing(0);

    // Helper: create a crisp 22px native EDA dock titlebar matching reference image
    auto makeDockHeader = [](const QString& title, QWidget* parent, QLabel** outLabel,
                             QToolButton** outPopout = nullptr) {
        auto* bar = new QWidget(parent);
        bar->setObjectName("edaDockHeader");
        auto* lay = new QHBoxLayout(bar);
        lay->setContentsMargins(6, 0, 6, 0);
        lay->setSpacing(4);
        if (outPopout) {
            auto* popBtn = new QToolButton(bar);
            popBtn->setObjectName("edaDockHeaderBtn");
            popBtn->setText(QStringLiteral("⬈"));
            popBtn->setToolTip(QStringLiteral("独立窗口打开"));
            lay->addWidget(popBtn);
            *outPopout = popBtn;
        } else {
            auto* glyph = new QLabel(QStringLiteral("▪"), bar);
            glyph->setObjectName("caption");
            lay->addWidget(glyph);
        }
        auto* lbl = new QLabel(title, bar);
        lbl->setObjectName("edaDockTitle");
        lbl->setAlignment(Qt::AlignCenter);
        lay->addWidget(lbl, 1);
        auto* rightSpacer = new QWidget(bar);
        rightSpacer->setFixedWidth(18);
        lay->addWidget(rightSpacer);
        if (outLabel) *outLabel = lbl;
        return bar;
    };

    // =========================================================================
    // 1. TOP COMPACT NATIVE EDA TOOLBAR (36px)
    // =========================================================================
    auto* edaToolbar = new QWidget(workbench);
    edaToolbar->setObjectName("edaToolbar");
    edaToolbar->setFixedHeight(36);
    auto* tbLay = new QHBoxLayout(edaToolbar);
    tbLay->setContentsMargins(8, 4, 10, 4);
    tbLay->setSpacing(6);

    auto* openBtn = new QPushButton(tr("打开源码"), edaToolbar);
    openBtn->setObjectName("edaOpenProjectButton");
    openBtn->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    openBtn->setToolTip(tr("打开 RTL 源文件或工程目录 (Ctrl+O)"));
    connect(openBtn, &QPushButton::clicked, openProjectAction_, &QAction::trigger);
    tbLay->addWidget(openBtn);

    auto* settingsButton = new QPushButton(tr("工程配置"), edaToolbar);
    settingsButton->setObjectName("analysisSettingsButton");
    connect(settingsButton, &QPushButton::clicked, this, &MainWindow::showAnalysisSettings);
    tbLay->addWidget(settingsButton);

    auto* runBtn = new QPushButton(tr("▶ 运行"), edaToolbar);
    runBtn->setObjectName("primary");
    runBtn->setEnabled(analyzeAction_->isEnabled());
    connect(analyzeAction_, &QAction::changed, runBtn, [this, runBtn] {
        runBtn->setEnabled(analyzeAction_->isEnabled());
    });
    connect(runBtn, &QPushButton::clicked, analyzeAction_, &QAction::trigger);
    tbLay->addWidget(runBtn);

    auto* cancelBtn = new QPushButton(tr("停止"), edaToolbar);
    cancelBtn->setObjectName("cancelAnalysisButton");
    cancelBtn->setToolTip(tr("取消当前正在运行的静态与 RTLIL 分析任务"));
    cancelBtn->setEnabled(false);
    connect(cancelAction_, &QAction::changed, cancelBtn, [this, cancelBtn] {
        cancelBtn->setEnabled(cancelAction_->isEnabled());
    });
    connect(cancelBtn, &QPushButton::clicked, cancelAction_, &QAction::trigger);
    tbLay->addWidget(cancelBtn);

    auto* sep1 = new QFrame(edaToolbar);
    sep1->setFrameShape(QFrame::VLine);
    sep1->setFixedHeight(18);
    tbLay->addWidget(sep1);

    auto* stdLbl = new QLabel(tr("标准:"), edaToolbar);
    stdLbl->setObjectName("caption");
    tbLay->addWidget(stdLbl);
    standardSelector_ = new RuleSetComboBox(edaToolbar);
    standardSelector_->setObjectName("standardSelector");
    standardSelector_->setToolTip(tr("选择分析规则集标准"));
    tbLay->addWidget(standardSelector_);

    auto* ruleTreeBtn = new QPushButton(tr("规则树"), edaToolbar);
    ruleTreeBtn->setObjectName("ruleTreeButton");
    connect(ruleTreeBtn, &QPushButton::clicked, ruleTreeAction_, &QAction::trigger);
    tbLay->addWidget(ruleTreeBtn);

    auto* insightsBtn = new QPushButton(tr("设计视图"), edaToolbar);
    insightsBtn->setObjectName("designInsightsButton");
    insightsBtn->setEnabled(false);
    connect(designInsightsAction_, &QAction::changed, insightsBtn, [this, insightsBtn] {
        insightsBtn->setEnabled(designInsightsAction_->isEnabled());
    });
    connect(insightsBtn, &QPushButton::clicked, designInsightsAction_, &QAction::trigger);
    tbLay->addWidget(insightsBtn);

    auto* autoFixBtn = new QPushButton(tr("自动修复"), edaToolbar);
    autoFixBtn->setObjectName("autoFixButton");
    autoFixBtn->setEnabled(false);
    connect(autoFixAction_, &QAction::changed, autoFixBtn, [this, autoFixBtn] {
        autoFixBtn->setEnabled(autoFixAction_->isEnabled());
    });
    connect(autoFixBtn, &QPushButton::clicked, autoFixAction_, &QAction::trigger);
    tbLay->addWidget(autoFixBtn);

    auto* cmpBtn = new QPushButton(tr("历史对比"), edaToolbar);
    cmpBtn->setObjectName("compareReportButton");
    cmpBtn->setEnabled(false);
    connect(compareReportAction_, &QAction::changed, cmpBtn, [this, cmpBtn] {
        cmpBtn->setEnabled(compareReportAction_->isEnabled());
    });
    connect(cmpBtn, &QPushButton::clicked, compareReportAction_, &QAction::trigger);
    tbLay->addWidget(cmpBtn);

    auto* exportMenuBtn = new QToolButton(edaToolbar);
    exportMenuBtn->setObjectName("editorToolBtn");
    exportMenuBtn->setText(tr("导出报告 ▾"));
    exportMenuBtn->setPopupMode(QToolButton::InstantPopup);
    auto* exportDropMenu = new QMenu(exportMenuBtn);
    polishRoundedMenuPopup(exportDropMenu);
    exportDropMenu->addAction(exportDescriptionsAction_);
    exportDropMenu->addAction(exportHtmlAction_);
    exportDropMenu->addAction(exportSarifAction_);
    exportDropMenu->addAction(exportStatisticsAction_);
    exportMenuBtn->setMenu(exportDropMenu);
    tbLay->addWidget(exportMenuBtn);

    tbLay->addStretch(1);
    projectName_ = new QLabel(tr("尚未加载工程"), edaToolbar);
    projectName_->setObjectName("caption");
    tbLay->addWidget(projectName_);
    rootShell->addWidget(edaToolbar);

    // =========================================================================
    // 2. MAIN VERTICAL SPLIT: UPPER 3-COLUMN WORKBENCH | BOTTOM DOCK
    // =========================================================================
    auto* mainVerticalSplit = new QSplitter(Qt::Vertical, workbench);
    mainVerticalSplit->setObjectName("sourceProblemsSplitter");
    mainVerticalSplit->setHandleWidth(1);
    mainVerticalSplit->setChildrenCollapsible(false);

    auto* upperSplit = new QSplitter(Qt::Horizontal, mainVerticalSplit);
    upperSplit->setObjectName("workspaceSplitter");
    upperSplit->setHandleWidth(1);
    upperSplit->setChildrenCollapsible(false);

    // -------------------------------------------------------------------------
    // 2A. LEFT DOCK: Project Explorer + Design Hierarchy (Tabified Bottom Bar)
    // -------------------------------------------------------------------------
    auto* navigation = new QWidget(upperSplit);
    navigation->setObjectName("navigation");
    navigation->setCursor(Qt::ArrowCursor);
    navigation->setMinimumWidth(200);
    auto* navLay = new QVBoxLayout(navigation);
    navLay->setContentsMargins(0, 0, 0, 0);
    navLay->setSpacing(0);
    navLay->addWidget(makeDockHeader(tr("工程浏览器"), navigation, &leftDockTitle_));

    leftDockStack_ = new QStackedWidget(navigation);
    leftDockStack_->setObjectName("leftDockStack");

    // Tab 0: Project Explorer (2-column Item | Details)
    projectExplorerTree_ = new QTreeWidget(leftDockStack_);
    projectExplorerTree_->setObjectName("projectExplorerTree");
    projectExplorerTree_->setColumnCount(2);
    projectExplorerTree_->setHeaderLabels({tr("项目"), tr("详情")});
    projectExplorerTree_->setAlternatingRowColors(true);
    projectExplorerTree_->setIndentation(14);
    projectExplorerTree_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    projectExplorerTree_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    projectExplorerTree_->header()->setStretchLastSection(true);
    projectExplorerTree_->setColumnWidth(0, 128);
    projectExplorerTree_->viewport()->setCursor(Qt::ArrowCursor);
    {
        auto* idleItem = new QTreeWidgetItem(projectExplorerTree_, {tr("尚未加载工程"), tr("点击左上角打开源码")});
        idleItem->setFlags(Qt::NoItemFlags);
    }
    connect(projectExplorerTree_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item, int) {
        if (!item) return;
        const auto path = item->data(0, FilePathRole).toString();
        const int line = item->data(0, LineRole).toInt();
        if (!path.isEmpty()) loadSourceLocation(path, std::max(1, line));
    });
    leftDockStack_->addWidget(projectExplorerTree_);

    // Tab 1: Design Hierarchy (projectTree_) — pure native EDA multi-column tree matching Project Explorer
    projectTree_->setParent(leftDockStack_);
    projectTree_->setAlternatingRowColors(true);
    projectTree_->setFocusPolicy(Qt::StrongFocus);
    projectTree_->setIndentation(14);
    projectTree_->setRootIsDecorated(true);
    projectTree_->setAnimated(false);
    projectTree_->setUniformRowHeights(true);
    projectTree_->setToolTip(tr("展开查看顶层与子模块调用关系，双击节点跳转到对应源码。"));
    leftDockStack_->addWidget(projectTree_);
    navLay->addWidget(leftDockStack_, 1);

    // Left Dock Bottom Tab Bar (Blue active pill tabs matching reference!)
    auto* leftTabBar = new QWidget(navigation);
    leftTabBar->setObjectName("edaDockTabBar");
    auto* leftTabLay = new QHBoxLayout(leftTabBar);
    leftTabLay->setContentsMargins(6, 2, 6, 2);
    leftTabLay->setSpacing(4);
    leftTabLay->addStretch();
    auto* leftTabGroup = new QButtonGroup(this);
    const std::array leftTabNames{tr("工程浏览器"), tr("设计层次")};
    for (int i = 0; i < 2; ++i) {
        auto* tb = new QPushButton(leftTabNames[i], leftTabBar);
        tb->setObjectName(i == 0 ? "projectExplorerTab" : "designHierarchyTab");
        tb->setProperty("dockTab", true);
        tb->setCheckable(true);
        leftTabGroup->addButton(tb, i);
        leftTabLay->addWidget(tb);
        connect(tb, &QPushButton::clicked, this, [this, i, name = leftTabNames[i]] {
            leftDockStack_->setCurrentIndex(i);
            if (leftDockTitle_) leftDockTitle_->setText(name);
        });
        if (i == 0) tb->setChecked(true);
    }
    leftTabLay->addStretch();
    navLay->addWidget(leftTabBar);
    upperSplit->addWidget(navigation);

    // -------------------------------------------------------------------------
    // 2B. CENTER WORKSPACE: Full-Bleed Native Source Editor
    // -------------------------------------------------------------------------
    auto* editorPanel = new QWidget(upperSplit);
    editorPanel->setObjectName("codePanel");
    auto* epLayout = new QVBoxLayout(editorPanel);
    epLayout->setContentsMargins(0, 0, 0, 0);
    epLayout->setSpacing(0);

    auto* srcHeaderBar = new QWidget(editorPanel);
    srcHeaderBar->setObjectName("edaFilterStrip");
    auto* srcHeaderLay = new QHBoxLayout(srcHeaderBar);
    srcHeaderLay->setContentsMargins(6, 2, 6, 2);
    srcHeaderLay->setSpacing(5);

    sourceTabs_ = new QTabBar(srcHeaderBar);
    sourceTabs_->setObjectName("sourceTabs");
    sourceTabs_->setDrawBase(false);
    sourceTabs_->setExpanding(false);
    sourceTabs_->setElideMode(Qt::ElideNone);
    sourceTabs_->setUsesScrollButtons(true);
    sourceTabs_->setVisible(false);
    connect(sourceTabs_, &QTabBar::currentChanged, this, [this](int tab) {
        if (tab >= 0) loadSourceLocation(sourceTabs_->tabData(tab).toString(), 1);
    });
    srcHeaderLay->addWidget(sourceTabs_, 1);

    sourceTitle_ = new QLabel(tr("源码预览"), srcHeaderBar);
    sourceTitle_->setObjectName("caption");
    srcHeaderLay->addWidget(sourceTitle_);

    encodingButton_ = new QToolButton(srcHeaderBar);
    encodingButton_->setObjectName("editorToolBtn");
    encodingButton_->setPopupMode(QToolButton::InstantPopup);
    encodingButton_->setCursor(Qt::PointingHandCursor);
    encodingButton_->setToolTip(tr("切换源码预览字符编码（不修改磁盘原文件）"));
    encodingButton_->setText(tr("编码: 自动 ▾"));
    srcHeaderLay->addWidget(encodingButton_);

    fontButton_ = new QToolButton(srcHeaderBar);
    fontButton_->setObjectName("editorToolBtn");
    fontButton_->setPopupMode(QToolButton::InstantPopup);
    fontButton_->setCursor(Qt::PointingHandCursor);
    fontButton_->setToolTip(tr("切换代码显示字体与字号"));
    fontButton_->setText(tr("字体 ▾"));
    srcHeaderLay->addWidget(fontButton_);

    auto* findBtn = new QPushButton(tr("查找"), srcHeaderBar);
    findBtn->setObjectName("sourceFindButton");
    findBtn->setToolTip(tr("在当前文件或工程 RTL 中查找关键字 (%1)")
        .arg(QKeySequence(QKeySequence::Find).toString(QKeySequence::NativeText)));
    findBtn->setFixedHeight(21);
    findBtn->setCursor(Qt::PointingHandCursor);
    connect(findBtn, &QPushButton::clicked, this, &MainWindow::showFindDialog);
    srcHeaderLay->addWidget(findBtn);

    epLayout->addWidget(srcHeaderBar);
    sourceEditor_->setParent(editorPanel);
    sourceEditor_->setPlaceholderText(tr("拖入或打开 RTL 源码文件，或双击左侧工程树、模块实例与底部违规条目查看源码。"));
    epLayout->addWidget(sourceEditor_, 1);

    connect(sourceEditor_, &QPlainTextEdit::cursorPositionChanged, this, [this] {
        if (loadedSourcePath_.isEmpty() || !sourceTitle_) return;
        const int lineNo = sourceEditor_->textCursor().blockNumber() + 1;
        sourceTitle_->setText(tr("%1 : L%2").arg(QFileInfo(loadedSourcePath_).fileName()).arg(lineNo));
        if (!lastResult_ || !problemsTable_) return;
        const auto target = filesystemPath(loadedSourcePath_).lexically_normal();
        for (int row = 0; row < problemsTable_->rowCount(); ++row) {
            if (problemsTable_->isRowHidden(row)) continue;
            const auto* item = problemsTable_->item(row, 0);
            if (!item) continue;
            const auto idx = static_cast<std::size_t>(item->data(ViolationIndexRole).toULongLong());
            if (idx >= lastResult_->violations.size()) continue;
            const auto& v = lastResult_->violations[idx];
            if (static_cast<int>(v.line) == lineNo && v.file.lexically_normal() == target) {
                if (problemsTable_->currentRow() != row) {
                    const QSignalBlocker block(problemsTable_);
                    problemsTable_->setCurrentCell(row, 0);
                    problemsTable_->selectRow(row);
                    const auto recommendation = v.recommendation.empty()
                        ? tr("请根据规则要求检查并修正相关 HDL 代码；如果该结构属于明确的设计意图，可在评审后添加局部规则豁免。")
                        : QString::fromStdString(v.recommendation);
                    QString contextLine;
                    if (v.module || v.signal) {
                        QStringList parts;
                        if (v.module) parts.push_back(tr("设计单元：%1").arg(QString::fromStdString(*v.module)));
                        if (v.signal) parts.push_back(tr("信号：%1").arg(QString::fromStdString(*v.signal)));
                        contextLine = QStringLiteral("\n\n上下文\n") + parts.join(QStringLiteral(" · "));
                    }
                    QString exampleBlock;
                    const auto factLayer = analysis::standardRuleFactLayer(v.ruleId);
                    const auto [badCode, goodCode] = analysis::findStandardRuleCodeSnippets(v.ruleId);
                    if (!badCode.empty() && !goodCode.empty()) {
                        exampleBlock = tr("\n\n正反例参考（检测层次：%1）\n[违规示例]\n%2\n\n[合规示例]\n%3")
                            .arg(QString::fromUtf8(factLayer.data(), static_cast<int>(factLayer.size())))
                            .arg(QString::fromUtf8(badCode.data(), static_cast<int>(badCode.size())))
                            .arg(QString::fromUtf8(goodCode.data(), static_cast<int>(goodCode.size())));
                    }
                    violationDetails_->setPlainText(
                        tr("%1［%2］\n\n%8\n\n分析依据（%10）\n%3\n\n修改建议\n%4%9%11\n\n位置\n%5:%6:%7")
                            .arg(QString::fromStdString(analysis::standardRuleDisplayId(v.ruleId)))
                            .arg(severityText(v.severity))
                            .arg(chineseRuleSummary(v.ruleId))
                            .arg(recommendation)
                            .arg(displayPath(v.file))
                            .arg(v.line).arg(v.column)
                            .arg(QString::fromStdString(v.message))
                            .arg(contextLine)
                            .arg(QString::fromUtf8(factLayer.data(), static_cast<int>(factLayer.size())))
                            .arg(exampleBlock));
                }
                break;
            }
        }
    });
    upperSplit->addWidget(editorPanel);

    // -------------------------------------------------------------------------
    // 2C. RIGHT DOCK: Embedded Live Vector FSM Schematic + Clock/Reset + Complexity
    // -------------------------------------------------------------------------
    auto* rightDock = new QWidget(upperSplit);
    rightDock->setObjectName("edaDockPanel");
    rightDock->setMinimumWidth(260);
    auto* rightLay = new QVBoxLayout(rightDock);
    rightLay->setContentsMargins(0, 0, 0, 0);
    rightLay->setSpacing(0);
    QToolButton* rightPopBtn = nullptr;
    rightLay->addWidget(makeDockHeader(tr("FSM 状态机矢量图"), rightDock, &rightDockTitle_, &rightPopBtn));
    if (rightPopBtn) {
        connect(rightPopBtn, &QToolButton::clicked, this, &MainWindow::showDesignInsights);
    }

    rightDockStack_ = new QStackedWidget(rightDock);
    rightDockStack_->setObjectName("rightDockStack");

    // Right Tab 0: Live Vector FSM Schematic (exact reference CDC Schematic panel layout!)
    auto* fsmDockPage = new QWidget(rightDockStack_);
    auto* fsmDockLay = new QVBoxLayout(fsmDockPage);
    fsmDockLay->setContentsMargins(0, 0, 0, 0);
    fsmDockLay->setSpacing(0);

    auto* schStrip = new QWidget(fsmDockPage);
    schStrip->setObjectName("edaSchematicStrip");
    auto* schStripLay = new QVBoxLayout(schStrip);
    schStripLay->setContentsMargins(6, 4, 6, 4);
    schStripLay->setSpacing(3);
    auto* schRow1 = new QHBoxLayout;
    schRow1->setSpacing(4);
    rightFsmSelector_ = new StudioComboBox(schStrip);
    rightFsmSelector_->setObjectName("rightFsmSelector");
    rightFsmSelector_->setMinimumWidth(120);
    schRow1->addWidget(rightFsmSelector_, 1);
    auto* zInBtn = new QPushButton(QStringLiteral("+"), schStrip);
    auto* zOutBtn = new QPushButton(QStringLiteral("-"), schStrip);
    auto* zFitBtn = new QPushButton(tr("适应"), schStrip);
    auto* expPngBtn = new QPushButton(QStringLiteral("PNG"), schStrip);
    auto* expSvgBtn = new QPushButton(QStringLiteral("SVG"), schStrip);
    for (auto* b : {zInBtn, zOutBtn, zFitBtn, expPngBtn, expSvgBtn}) {
        b->setFixedHeight(21);
        schRow1->addWidget(b);
    }
    zInBtn->setFixedWidth(26);
    zOutBtn->setFixedWidth(26);
    zInBtn->setStyleSheet(QStringLiteral("padding: 1px 4px; font-weight: 700;"));
    zOutBtn->setStyleSheet(QStringLiteral("padding: 1px 4px; font-weight: 700;"));
    schStripLay->addLayout(schRow1);

    rightFsmSummary_ = new QLabel(tr("等待工程分析后自动绘制状态机矢量图"), schStrip);
    rightFsmSummary_->setObjectName("caption");
    rightFsmSummary_->setWordWrap(true);
    schStripLay->addWidget(rightFsmSummary_);
    fsmDockLay->addWidget(schStrip);

    rightFsmCanvas_ = new FsmGraphCanvas(fsmDockPage);
    rightFsmCanvas_->setObjectName("embeddedFsmCanvas");
    fsmDockLay->addWidget(rightFsmCanvas_, 1);

    connect(rightFsmSelector_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::selectRightFsm);
    connect(zInBtn, &QPushButton::clicked, rightFsmCanvas_, &FsmGraphCanvas::zoomIn);
    connect(zOutBtn, &QPushButton::clicked, rightFsmCanvas_, &FsmGraphCanvas::zoomOut);
    connect(zFitBtn, &QPushButton::clicked, rightFsmCanvas_, &FsmGraphCanvas::resetView);
    connect(expSvgBtn, &QPushButton::clicked, this, [this] {
        if (!rightFsmCanvas_ || rightFsmCanvas_->svgXml().empty()) return;
        const auto target = QFileDialog::getSaveFileName(this, tr("导出状态机矢量图 (SVG)"),
            QStringLiteral("fsm_diagram.svg"), tr("SVG 矢量图 (*.svg)"));
        if (target.isEmpty()) return;
        QSaveFile f(target);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            const auto& xml = rightFsmCanvas_->svgXml();
            f.write(xml.data(), static_cast<qint64>(xml.size()));
            f.commit();
            statusBar()->showMessage(tr("已导出 SVG：%1").arg(target), 4000);
        }
    });
    connect(expPngBtn, &QPushButton::clicked, this, [this] {
        if (!rightFsmCanvas_ || rightFsmCanvas_->svgXml().empty()) return;
        const auto target = QFileDialog::getSaveFileName(this, tr("导出状态机图片 (PNG)"),
            QStringLiteral("fsm_diagram.png"), tr("PNG 图片 (*.png)"));
        if (target.isEmpty()) return;
        if (rightFsmCanvas_->renderToPng(target, 2.0)) {
            statusBar()->showMessage(tr("已导出 PNG：%1").arg(target), 4000);
        }
    });
    rightDockStack_->addWidget(fsmDockPage);

    // Right Tab 1: Clock & Reset Topology Table
    rightClockTable_ = new QTableWidget(0, 4, rightDockStack_);
    rightClockTable_->setObjectName("rightClockTable");
    rightClockTable_->setHorizontalHeaderLabels({tr("模块"), tr("信号"), tr("类型"), tr("极性 / 触发")});
    rightClockTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    rightClockTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    rightClockTable_->setAlternatingRowColors(true);
    rightClockTable_->setShowGrid(true);
    rightClockTable_->verticalHeader()->hide();
    rightClockTable_->verticalHeader()->setDefaultSectionSize(24);
    rightClockTable_->horizontalHeader()->setStretchLastSection(true);
    rightClockTable_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    connect(rightClockTable_, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        if (const auto* cell = rightClockTable_->item(row, 0)) {
            const auto path = cell->data(FilePathRole).toString();
            const int line = cell->data(LineRole).toInt();
            if (!path.isEmpty()) loadSourceLocation(path, std::max(1, line));
        }
    });
    rightDockStack_->addWidget(rightClockTable_);

    // Right Tab 2: Module Complexity Table
    rightComplexityTable_ = new QTableWidget(0, 4, rightDockStack_);
    rightComplexityTable_->setObjectName("rightComplexityTable");
    rightComplexityTable_->setHorizontalHeaderLabels({tr("模块"), tr("代码行"), tr("实例"), tr("过程/时钟")});
    rightComplexityTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    rightComplexityTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    rightComplexityTable_->setAlternatingRowColors(true);
    rightComplexityTable_->setShowGrid(true);
    rightComplexityTable_->verticalHeader()->hide();
    rightComplexityTable_->verticalHeader()->setDefaultSectionSize(24);
    rightComplexityTable_->horizontalHeader()->setStretchLastSection(true);
    rightComplexityTable_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    rightDockStack_->addWidget(rightComplexityTable_);

    rightLay->addWidget(rightDockStack_, 1);

    auto* rightTabBar = new QWidget(rightDock);
    rightTabBar->setObjectName("edaDockTabBar");
    auto* rightTabLay = new QHBoxLayout(rightTabBar);
    rightTabLay->setContentsMargins(6, 2, 6, 2);
    rightTabLay->setSpacing(4);
    rightTabLay->addStretch();
    auto* rightTabGroup = new QButtonGroup(this);
    const std::array rightTabNames{tr("FSM 状态机图"), tr("时钟与复位"), tr("复杂度")};
    for (int i = 0; i < 3; ++i) {
        auto* tb = new QPushButton(rightTabNames[i], rightTabBar);
        tb->setObjectName(QStringLiteral("rightDockTab%1").arg(i));
        tb->setProperty("dockTab", true);
        tb->setCheckable(true);
        rightTabGroup->addButton(tb, i);
        rightTabLay->addWidget(tb);
        connect(tb, &QPushButton::clicked, this, [this, i, name = rightTabNames[i]] {
            rightDockStack_->setCurrentIndex(i);
            if (rightDockTitle_) rightDockTitle_->setText(i == 0 ? tr("FSM 状态机矢量图") : name);
        });
        if (i == 0) tb->setChecked(true);
    }
    rightTabLay->addStretch();
    rightLay->addWidget(rightTabBar);
    upperSplit->addWidget(rightDock);

    upperSplit->setStretchFactor(0, 0);
    upperSplit->setStretchFactor(1, 1);
    upperSplit->setStretchFactor(2, 0);
    upperSplit->setSizes({260, 760, 410});
    mainVerticalSplit->addWidget(upperSplit);

    // =========================================================================
    // 3. BOTTOM DOCK: Rule Violations (+ Right Inspector) | Code Metrics | Messages | Waivers
    // =========================================================================
    auto* bottomDock = new QWidget(mainVerticalSplit);
    bottomDock->setObjectName("edaDockPanel");
    bottomDock->setMinimumHeight(210);
    auto* bottomLay = new QVBoxLayout(bottomDock);
    bottomLay->setContentsMargins(0, 0, 0, 0);
    bottomLay->setSpacing(0);
    bottomLay->addWidget(makeDockHeader(tr("规则违规"), bottomDock, &bottomDockTitle_));

    pages_ = new QStackedWidget(bottomDock);
    pages_->setObjectName("workspacePages");

    // --- Page 0: Rule Violations Table + Right Rule Inspector (Exact reference bottom layout!) ---
    {
        auto* page0 = new QWidget(pages_);
        auto* p0Lay = new QVBoxLayout(page0);
        p0Lay->setContentsMargins(0, 0, 0, 0);
        p0Lay->setSpacing(0);

        auto* filterStrip = new QWidget(page0);
        filterStrip->setObjectName("edaFilterStrip");
        auto* filters = new QHBoxLayout(filterStrip);
        filters->setContentsMargins(8, 3, 10, 3);
        filters->setSpacing(6);

        auto* segFrame = new QFrame(filterStrip);
        segFrame->setObjectName("severitySegmentedBar");
        auto* segLay = new QHBoxLayout(segFrame);
        segLay->setContentsMargins(2, 2, 2, 2);
        segLay->setSpacing(2);
        auto* filterGroup = new QButtonGroup(this);
        const std::array filterNames{tr("全部"), tr("错误"), tr("警告"), tr("建议")};
        for (int i = 0; i < 4; ++i) {
            auto* button = new QPushButton(filterNames[i], segFrame);
            button->setCheckable(true);
            button->setProperty("filter", true);
            button->setObjectName(QStringLiteral("severityFilter%1").arg(i));
            filterButtons_[i] = button;
            filterGroup->addButton(button, i);
            segLay->addWidget(button);
            connect(button, &QPushButton::clicked, this, [this, i] { severityFilter_ = i; filterProblems(); });
        }
        filterButtons_[0]->setChecked(true);
        filters->addWidget(segFrame);

        auto* checkVisible = new QPushButton(tr("勾选可见"), filterStrip);
        checkVisible->setObjectName("checkVisibleProblems");
        filters->addWidget(checkVisible);
        connect(checkVisible, &QPushButton::clicked, this, [this] {
            const QSignalBlocker block(problemsTable_);
            for (int row = 0; row < problemsTable_->rowCount(); ++row)
                if (!problemsTable_->isRowHidden(row))
                    if (auto* cell = problemsTable_->item(row, 0)) cell->setCheckState(Qt::Checked);
            updateCheckedProblems();
        });

        auto* clearChecked = new QPushButton(tr("清空勾选"), filterStrip);
        clearChecked->setObjectName("clearCheckedProblems");
        filters->addWidget(clearChecked);
        connect(clearChecked, &QPushButton::clicked, this, [this] {
            const QSignalBlocker block(problemsTable_);
            for (int row = 0; row < problemsTable_->rowCount(); ++row)
                if (auto* cell = problemsTable_->item(row, 0)) cell->setCheckState(Qt::Unchecked);
            updateCheckedProblems();
        });

        auto* waiveBtn = new QPushButton(tr("豁免…"), filterStrip);
        waiveBtn->setObjectName("waiveSelectedProblemButton");
        connect(waiveBtn, &QPushButton::clicked, this, [this] {
            if (problemsTable_ && problemsTable_->currentRow() >= 0) {
                addStructuredWaiverForRow(problemsTable_->currentRow());
            }
        });
        filters->addWidget(waiveBtn);

        auto* exportChecked = new QPushButton(tr("导出勾选"), filterStrip);
        exportChecked->setObjectName("exportCheckedProblems");
        exportChecked->setToolTip(tr("导出所有已勾选问题，包含筛选后隐藏的勾选项。"));
        exportChecked->setEnabled(false);
        filters->addWidget(exportChecked);
        connect(exportChecked, &QPushButton::clicked, exportDescriptionsAction_, &QAction::trigger);

        problemSearch_ = new QLineEdit(filterStrip);
        problemSearch_->setObjectName("problemSearch");
        problemSearch_->setPlaceholderText(tr("筛选规则、文件或问题…"));
        problemSearch_->setAccessibleName(tr("筛选问题"));
        problemSearch_->setMaximumWidth(260);
        problemSearch_->setClearButtonEnabled(true);
        filters->addWidget(problemSearch_);
        connect(problemSearch_, &QLineEdit::textChanged, this, [this] { filterProblems(); });

        filters->addStretch();
        visibleProblemCount_ = new QLabel(tr("0 条命中"), filterStrip);
        visibleProblemCount_->setObjectName("caption");
        filters->addWidget(visibleProblemCount_);
        p0Lay->addWidget(filterStrip);

        auto* vSplit = new QSplitter(Qt::Horizontal, page0);
        vSplit->setObjectName("sourceInspectorSplitter");
        vSplit->setHandleWidth(1);
        vSplit->setChildrenCollapsible(false);

        auto* problemsPanel = new QFrame(vSplit);
        problemsPanel->setObjectName("tablePanel");
        problemsPanel->setAttribute(Qt::WA_StyledBackground, true);
        problemsPanel->setFrameShape(QFrame::Box);
        problemsPanel->setFrameShadow(QFrame::Plain);
        problemsPanel->setLineWidth(1);
        auto* pTableLay = new QVBoxLayout(problemsPanel);
        pTableLay->setContentsMargins(0, 0, 0, 0);
        pTableLay->setSpacing(0);
        problemsTable_->setParent(problemsPanel);
        problemsTable_->setToolTip(tr("单击问题查看源码与修改建议；点击表头排序。"));
        pTableLay->addWidget(problemsTable_, 1);
        vSplit->addWidget(problemsPanel);

        violationDetails_->setParent(vSplit);
        violationDetails_->setMinimumWidth(260);
        vSplit->addWidget(violationDetails_);
        vSplit->setStretchFactor(0, 7);
        vSplit->setStretchFactor(1, 3);
        vSplit->setSizes({1000, 420});

        p0Lay->addWidget(vSplit, 1);
        pages_->addWidget(page0);
    }

    // --- Page 1: Code Scale & 8 Software Metrics (Side-by-Side Dense EDA Tables) ---
    {
        auto* page1 = new QWidget(pages_);
        auto* p1Lay = new QVBoxLayout(page1);
        p1Lay->setContentsMargins(0, 0, 0, 0);
        p1Lay->setSpacing(0);

        auto* titleBar = new QWidget(page1);
        titleBar->setObjectName("statisticsTitleBar");
        auto* exports = new QHBoxLayout(titleBar);
        exports->setContentsMargins(10, 3, 10, 3);
        exports->setSpacing(8);
        metricsInlineSummary_ = new QLabel(
            tr("代码规模与软件度量信息（8 项核心指标） · 总行数 = 代码行 + 注释行 + 空白行"), titleBar);
        metricsInlineSummary_->setObjectName("statisticsPanelTitle");
        exports->addWidget(metricsInlineSummary_, 1);
        for (auto* action : {exportStatisticsAction_, exportHtmlAction_}) {
            auto* button = new QPushButton(action == exportStatisticsAction_ ? tr("导出 CSV") : tr("导出 HTML"), titleBar);
            button->setEnabled(false);
            connect(action, &QAction::changed, button, [action, button] { button->setEnabled(action->isEnabled()); });
            connect(button, &QPushButton::clicked, action, &QAction::trigger);
            exports->addWidget(button);
        }
        p1Lay->addWidget(titleBar);

        auto* metricsSplit = new QSplitter(Qt::Horizontal, page1);
        metricsSplit->setObjectName("metricsSplitter");
        metricsSplit->setHandleWidth(1);
        metricsSplit->setChildrenCollapsible(false);

        softwareMetricsTable_->setParent(metricsSplit);
        softwareMetricsTable_->setAlternatingRowColors(true);
        softwareMetricsTable_->verticalHeader()->setDefaultSectionSize(24);
        metricsSplit->addWidget(softwareMetricsTable_);

        auto* statisticsPanel = new QFrame(metricsSplit);
        statisticsPanel->setObjectName("statisticsPanel");
        statisticsPanel->setAttribute(Qt::WA_StyledBackground, true);
        statisticsPanel->setFrameShape(QFrame::Box);
        statisticsPanel->setFrameShadow(QFrame::Plain);
        statisticsPanel->setLineWidth(1);
        auto* stLay = new QVBoxLayout(statisticsPanel);
        stLay->setContentsMargins(0, 0, 0, 0);
        stLay->setSpacing(0);
        statisticsTable_->setParent(statisticsPanel);
        stLay->addWidget(statisticsTable_, 1);
        metricsSplit->addWidget(statisticsPanel);

        metricsSplit->setStretchFactor(0, 5);
        metricsSplit->setStretchFactor(1, 5);
        metricsSplit->setSizes({700, 720});
        p1Lay->addWidget(metricsSplit, 1);
        pages_->addWidget(page1);
    }

    // --- Page 2: Messages & Phase Timings Log ---
    {
        messagesLog_ = new QPlainTextEdit(pages_);
        messagesLog_->setObjectName("messagesLog");
        messagesLog_->setReadOnly(true);
        messagesLog_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
        messagesLog_->setPlaceholderText(tr("分析日志、各阶段耗时统计（timingsMs）与 RTLIL 引擎状态将在此实时记录。"));
        pages_->addWidget(messagesLog_);
    }

    // --- Page 3: Inline Structured Waivers List ---
    {
        waiversTable_ = new QTableWidget(0, 6, pages_);
        waiversTable_->setObjectName("waiversTable");
        waiversTable_->setHorizontalHeaderLabels({tr("规则"), tr("位置"), tr("原问题描述"),
                                                  tr("豁免理由"), tr("申请人 / 审批人"), tr("日期")});
        waiversTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        waiversTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
        waiversTable_->setAlternatingRowColors(true);
        waiversTable_->setShowGrid(true);
        waiversTable_->verticalHeader()->hide();
        waiversTable_->verticalHeader()->setDefaultSectionSize(24);
        waiversTable_->horizontalHeader()->setStretchLastSection(true);
        waiversTable_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        pages_->addWidget(waiversTable_);
    }

    bottomLay->addWidget(pages_, 1);

    // Bottom Dock Tab Strip (Matches reference: Messages | Rule Violations | Code Metrics | Waivers)
    auto* bottomTabBar = new QWidget(bottomDock);
    bottomTabBar->setObjectName("edaDockTabBar");
    auto* bottomTabLay = new QHBoxLayout(bottomTabBar);
    bottomTabLay->setContentsMargins(8, 2, 8, 2);
    bottomTabLay->setSpacing(4);
    bottomTabLay->addStretch();
    auto* bottomGroup = new QButtonGroup(this);
    struct BottomTabSpec { int pageIdx; const char* objName; QString title; };
    const std::array<BottomTabSpec, 4> bottomTabs{{
        {2, "messagesNavigation", tr("消息日志")},
        {0, "analysisNavigation", tr("规则违规")},
        {1, "statisticsNavigation", tr("代码规模与度量")},
        {3, "waiversNavigation", tr("豁免清单")},
    }};
    for (const auto& spec : bottomTabs) {
        auto* btn = new QPushButton(spec.title, bottomTabBar);
        btn->setObjectName(QString::fromLatin1(spec.objName));
        btn->setProperty("dockTab", true);
        btn->setCheckable(true);
        bottomGroup->addButton(btn, spec.pageIdx);
        bottomTabLay->addWidget(btn);
        connect(btn, &QPushButton::clicked, this, [this, idx = spec.pageIdx, title = spec.title] {
            pages_->setCurrentIndex(idx);
            if (bottomDockTitle_) bottomDockTitle_->setText(title);
        });
        if (spec.pageIdx == 0 || spec.pageIdx == 1) {
            auto* act = viewMenu->addAction(spec.title);
            connect(act, &QAction::triggered, btn, &QPushButton::click);
        }
        if (spec.pageIdx == 0) btn->setChecked(true);
    }
    connect(pages_, &QStackedWidget::currentChanged, this, [this, bottomGroup](int page) {
        if (auto* b = bottomGroup->button(page)) {
            b->setChecked(true);
            if (bottomDockTitle_) bottomDockTitle_->setText(b->text());
        }
    });
    bottomTabLay->addStretch();
    bottomLay->addWidget(bottomTabBar);

    mainVerticalSplit->addWidget(bottomDock);
    mainVerticalSplit->setStretchFactor(0, 62);
    mainVerticalSplit->setStretchFactor(1, 38);
    mainVerticalSplit->setSizes({560, 290});
    rootShell->addWidget(mainVerticalSplit, 1);

    auto* sidebarAction = viewMenu->addAction(tr("显示左侧工程导航"));
    sidebarAction->setCheckable(true);
    sidebarAction->setChecked(true);
    sidebarAction->setObjectName("toggleSidebarAction");
    connect(sidebarAction, &QAction::toggled, navigation, &QWidget::setVisible);

    auto* rightDockAction = viewMenu->addAction(tr("显示右侧状态机与拓扑面板"));
    rightDockAction->setCheckable(true);
    rightDockAction->setChecked(true);
    rightDockAction->setObjectName("toggleRightDockAction");
    connect(rightDockAction, &QAction::toggled, rightDock, &QWidget::setVisible);

    // Status bar right-side permanent badge (matches reference "Strict CDC blocked" badge!)
    statusBadge_ = new QLabel(tr("GJB 10157-2021 · RTLIL 就绪"), this);
    statusBadge_->setObjectName("edaStatusBadge");
    statusBar()->addPermanentWidget(statusBadge_);

    for (auto* table : {problemsTable_, softwareMetricsTable_, statisticsTable_,
                        rightClockTable_, rightComplexityTable_, waiversTable_}) {
        if (table && table->viewport()) table->viewport()->setCursor(Qt::ArrowCursor);
    }
    for (auto* table : {problemsTable_, statisticsTable_}) {
        table->setAlternatingRowColors(true);
        table->setShowGrid(true);
        table->setGridStyle(Qt::SolidLine);
        table->setFrameShape(QFrame::Box);
        table->setFrameShadow(QFrame::Plain);
        table->setLineWidth(1);
        table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
        table->verticalHeader()->hide();
        table->verticalHeader()->setDefaultSectionSize(24);
        table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        table->horizontalHeader()->setToolTip(tr("拖动列标题右侧的分隔线：向左收窄，向右加宽；超出框体时使用底部滚动条。"));
    }
    setCentralWidget(workbench);
    auto* settingsAction=analysisMenu->addAction(tr("分析配置…"));settingsAction->setObjectName("analysisSettingsAction");
    connect(settingsAction,&QAction::triggered,this,&MainWindow::showAnalysisSettings);
    auto* appearanceMenu=viewMenu->addMenu(tr("外观"));polishRoundedMenuPopup(appearanceMenu);auto* appearanceGroup=new QActionGroup(this);
    const QStringList appearances{tr("跟随系统"),tr("浅色"),tr("深色")};
    for(int i=0;i<appearances.size();++i){auto* action=appearanceMenu->addAction(appearances[i]);action->setObjectName(QStringLiteral("appearance%1").arg(i));action->setCheckable(true);appearanceGroup->addAction(action);if(i==0)action->setChecked(true);connect(action,&QAction::triggered,this,[this,i]{applyAppearance(i);});}

    // 源码编码菜单（视图菜单 + 源码预览标题栏快捷按钮共享同一菜单）
    auto* encodingMenu = viewMenu->addMenu(tr("源码编码"));
    polishRoundedMenuPopup(encodingMenu);
    encodingMenu->setObjectName("sourceEncodingMenu");
    encodingGroup_ = new QActionGroup(this);
    encodingGroup_->setExclusive(true);
    struct EncodingEntry { const char* id; QString label; };
    const std::vector<EncodingEntry> encodings{
        {"auto",      tr("自动识别（UTF-8 / GB18030）")},
        {"utf-8",     tr("使用 UTF-8 编码")},
        {"utf-8-bom", tr("使用 UTF-8-BOM 编码")},
        {"gb18030",   tr("使用 GB18030 / GBK（中文 ANSI）编码")},
        {"utf-16le",  tr("使用 UCS-2 / UTF-16 Little Endian 编码")},
        {"utf-16be",  tr("使用 UCS-2 / UTF-16 Big Endian 编码")},
        {"latin1",    tr("使用 ISO-8859-1 (Latin-1) 编码")},
    };
    for (const auto& enc : encodings) {
        auto* act = encodingMenu->addAction(enc.label);
        const QString encId = QString::fromLatin1(enc.id);
        act->setCheckable(true);
        act->setData(encId);
        act->setObjectName(QStringLiteral("encoding_%1").arg(encId));
        encodingGroup_->addAction(act);
        connect(act, &QAction::triggered, this, [this, encId] { setSourceEncoding(encId); });
    }
    if (encodingButton_) encodingButton_->setMenu(encodingMenu);

    // 代码字体菜单（视图菜单 + 源码预览标题栏快捷按钮共享同一菜单）
    auto* fontMenu = viewMenu->addMenu(tr("代码字体"));
    polishRoundedMenuPopup(fontMenu);
    fontMenu->setObjectName("codeFontMenu");
    fontFamilyGroup_ = new QActionGroup(this);
    fontFamilyGroup_->setExclusive(true);
    const QStringList installedFamilies = QFontDatabase::families();
    const QStringList preferredFonts{
        QStringLiteral("JetBrains Mono"),
        QStringLiteral("Cascadia Mono"),
        QStringLiteral("Cascadia Code"),
        QStringLiteral("Fira Code"),
        QStringLiteral("SF Mono"),
        QStringLiteral("Menlo"),
        QStringLiteral("Monaco"),
        QStringLiteral("Consolas"),
        QStringLiteral("Source Code Pro"),
        QStringLiteral("DejaVu Sans Mono"),
        QStringLiteral("Courier New"),
        QStringLiteral("PingFang SC"),
        QStringLiteral("Microsoft YaHei"),
        QStringLiteral("SimSun"),
        QStringLiteral("Songti SC"),
    };
    {
        auto* defAct = fontMenu->addAction(tr("系统默认等宽字体"));
        defAct->setCheckable(true);
        defAct->setData(QString());
        fontFamilyGroup_->addAction(defAct);
        connect(defAct, &QAction::triggered, this, [this] { applyEditorFont(QString(), codeFontSize_); });
    }
    fontMenu->addSeparator();
    for (const auto& fam : preferredFonts) {
        if (!installedFamilies.contains(fam, Qt::CaseInsensitive)) continue;
        auto* act = fontMenu->addAction(fam);
        act->setCheckable(true);
        act->setData(fam);
        fontFamilyGroup_->addAction(act);
        connect(act, &QAction::triggered, this, [this, fam] { applyEditorFont(fam, codeFontSize_); });
    }
    fontMenu->addSeparator();
    auto* sizeMenu = fontMenu->addMenu(tr("字号大小"));
    polishRoundedMenuPopup(sizeMenu);
    fontSizeGroup_ = new QActionGroup(this);
    fontSizeGroup_->setExclusive(true);
    for (const int pt : {10, 11, 12, 13, 14, 15, 16, 18}) {
        auto* act = sizeMenu->addAction(QStringLiteral("%1 pt").arg(pt));
        act->setCheckable(true);
        act->setData(pt);
        fontSizeGroup_->addAction(act);
        connect(act, &QAction::triggered, this, [this, pt] { applyEditorFont(codeFontFamily_, pt); });
    }
    fontMenu->addSeparator();
    auto* customFontAct = fontMenu->addAction(tr("选择其他系统字体…"));
    connect(customFontAct, &QAction::triggered, this, &MainWindow::chooseCustomEditorFont);
    if (fontButton_) fontButton_->setMenu(fontMenu);

    // 恢复上次保存的编码与代码字体偏好
    {
        auto settings = createAppSettings();
        const QString savedEnc = settings->value(QStringLiteral("editor/encoding"), QStringLiteral("auto")).toString();
        const QString savedFont = settings->value(QStringLiteral("editor/fontFamily"), QString()).toString();
        const int savedSize = std::clamp(settings->value(QStringLiteral("editor/fontPointSize"), 13).toInt(), 9, 28);
        setSourceEncoding(savedEnc);
        applyEditorFont(savedFont, savedSize);
    }
#if QT_VERSION >= QT_VERSION_CHECK(6,5,0)
    connect(QGuiApplication::styleHints(),&QStyleHints::colorSchemeChanged,this,[this]{if(appearanceMode_==0)applyAppearance(0);});
#endif
    applyAppearance(0);

    connect(openProjectAction_, &QAction::triggered, this, &MainWindow::openProject);
    connect(importEdaAction_, &QAction::triggered, this, &MainWindow::importEdaProject);
    connect(analyzeAction_, &QAction::triggered, this, &MainWindow::runAnalysis);
    connect(ruleTreeAction_, &QAction::triggered, this, &MainWindow::showRuleTreeDialog);
    connect(designInsightsAction_, &QAction::triggered, this, &MainWindow::showDesignInsights);
    connect(autoFixAction_, &QAction::triggered, this, &MainWindow::showAutoFixDialog);
    connect(waivedListAction_, &QAction::triggered, this, &MainWindow::showWaivedListDialog);
    connect(compareReportAction_, &QAction::triggered, this, &MainWindow::showCompareReportDialog);
    problemsTable_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(problemsTable_, &QWidget::customContextMenuRequested, this, &MainWindow::showProblemContextMenu);
    connect(standardSelector_, &QComboBox::currentIndexChanged, this, [this] {
        if (!projectPath_.isEmpty() && !analysisRunning_) runAnalysis();
    });
    connect(cancelAction_, &QAction::triggered, this, &MainWindow::cancelAnalysis);
    connect(exportDescriptionsAction_, &QAction::triggered, this, [this] { exportReport("docx"); });
    connect(problemsTable_, &QTableWidget::itemChanged,this,[this]{updateCheckedProblems();});
    connect(exportHtmlAction_, &QAction::triggered, this, [this] { exportReport("html"); });
    connect(exportSarifAction_, &QAction::triggered, this, [this] { exportReport("sarif"); });
    connect(exportStatisticsAction_, &QAction::triggered, this, [this] { exportReport("csv"); });
    connect(statisticsTable_, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        const auto path = statisticsTable_->item(row, 0)->data(FilePathRole).toString();
        if (!path.isEmpty()) loadSourceLocation(path, 1);
    });
    connect(exitAction, &QAction::triggered, this, &QWidget::close);
    connect(aboutAction, &QAction::triggered, this, [this] {
        const auto application = application_info();
        const auto version = QString::fromUtf8(application.version.data(),
                                               static_cast<int>(application.version.size()));
        QMessageBox::about(this, tr("关于 FPGA HDL Static Analyzer"),
            tr("FPGA HDL Static Analyzer %1\n支持多语言 HDL 代码检查、RTL 风险检查、设计层次分析和报告导出。")
                .arg(version));
    });
    connect(problemsTable_, &QTableWidget::cellActivated,
            this, [this](int row, int) { showViolation(row); });
    connect(problemsTable_, &QTableWidget::cellClicked,
            this, [this](int row, int) { showViolation(row); });
    connect(projectTree_, &QTreeWidget::itemActivated,
            this, [this](QTreeWidgetItem* item, int) { openTreeLocation(item); });

    statusBar()->showMessage(tr("就绪 — 请选择 RTL 源码文件开始分析（支持多选）"));
}

void MainWindow::applyAppearance(int mode) {
    appearanceMode_=mode;
    bool dark=mode==2;
#if QT_VERSION >= QT_VERSION_CHECK(6,5,0)
    if(mode==0)dark=QGuiApplication::styleHints()->colorScheme()==Qt::ColorScheme::Dark;
#else
    if(mode==0)dark=QApplication::palette().color(QPalette::Window).lightness()<128;
#endif
    QPalette colors=palette();
    const QColor ink(dark?"#F2F4F8":"#1A1D24"),surface(dark?"#1E212A":"#FFFFFF"),selection(dark?"#1B3554":"#E7F2FE"),accent(dark?"#4DA3FF":"#0071E3");
    colors.setColor(QPalette::Window,QColor(dark?"#13151A":"#F4F5F8"));colors.setColor(QPalette::WindowText,ink);colors.setColor(QPalette::Text,ink);colors.setColor(QPalette::ButtonText,ink);colors.setColor(QPalette::Base,surface);colors.setColor(QPalette::Button,surface);colors.setColor(QPalette::AlternateBase,QColor(dark?"#252934":"#F5F6FA"));colors.setColor(QPalette::Highlight,accent);colors.setColor(QPalette::HighlightedText,dark?QColor("#13151A"):QColor("#FFFFFF"));colors.setColor(QPalette::ToolTipBase,surface);colors.setColor(QPalette::ToolTipText,ink);
    setPalette(colors);setStyleSheet(studioStyleSheet(dark));
    applyNativeWindowTheme(this, dark);
    for (auto* dlg : findChildren<QDialog*>()) {
        if (dlg->isWindow()) applyNativeWindowTheme(dlg, dark);
    }
    static_cast<SourceEditor*>(sourceEditor_)->setDark(dark);
    if (rightFsmCanvas_) rightFsmCanvas_->setDark(dark);
    if(lastResult_)for(int row=0;row<problemsTable_->rowCount();++row) {
        auto* cell=problemsTable_->item(row,0);if(!cell)continue;
        const auto index=cell->data(ViolationIndexRole).toULongLong();if(index>=lastResult_->violations.size())continue;
        const auto severity=lastResult_->violations[index].severity;
        const QColor tone=severity==analysis::Severity::Critical||severity==analysis::Severity::Error?QColor(dark?"#ff9caa":"#b42332"):severity==analysis::Severity::Warning?QColor(dark?"#efc06a":"#885400"):accent;
        cell->setForeground(tone);
    }
    for(auto* guide:findChildren<QFrame*>("columnResizeGuide"))guide->setStyleSheet(QStringLiteral("background: %1;").arg(accent.name()));
    for(auto* combo:findChildren<QComboBox*>()) {
        if(auto* choice=dynamic_cast<RuleSetComboBox*>(combo)) choice->setDark(dark);
        else if(auto* styled=dynamic_cast<StudioComboBox*>(combo)) styled->setDark(dark);
    }
    sourceEditor_->viewport()->update();standardSelector_->update();
}

void MainWindow::showAnalysisSettings() {
    if(auto* existing=findChild<QDialog*>("analysisSettingsDialog")){existing->raise();existing->activateWindow();return;}
    auto* dialog=new QDialog(this);dialog->setObjectName("analysisSettingsDialog");dialog->setWindowTitle(tr("分析配置"));dialog->setAttribute(Qt::WA_DeleteOnClose);dialog->setMinimumWidth(560);
    int maxDialogH = 660;
    if (auto* scr = screen() ? screen() : QGuiApplication::primaryScreen()) {
        maxDialogH = std::clamp(scr->availableGeometry().height() - 120, 480, 680);
    }
    dialog->resize(580, maxDialogH);

    auto* outerLayout=new QVBoxLayout(dialog);outerLayout->setContentsMargins(0,0,0,0);outerLayout->setSpacing(0);
    auto* dlgHdr=new QWidget(dialog);dlgHdr->setObjectName("edaDialogHeader");
    auto* dlgHdrLay=new QVBoxLayout(dlgHdr);dlgHdrLay->setContentsMargins(14,8,14,8);dlgHdrLay->setSpacing(2);
    auto* heading=new QLabel(tr("工程与分析配置 (Project Settings)"),dlgHdr);heading->setObjectName("heading");dlgHdrLay->addWidget(heading);
    auto* description=new QLabel(tr("为当前工作空间选择规则集、工程上下文与引擎选项（留空则沿用 .fpga-lint.conf）。"),dlgHdr);description->setObjectName("caption");description->setWordWrap(true);dlgHdrLay->addWidget(description);
    outerLayout->addWidget(dlgHdr);

    auto* scrollArea = new QScrollArea(dialog);
    scrollArea->setObjectName("analysisSettingsScrollArea");
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scrollArea->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; border: 0; }"));

    auto* formContainer = new QWidget(scrollArea);
    formContainer->setStyleSheet(QStringLiteral("background: transparent;"));
    auto* layout = new QVBoxLayout(formContainer);
    layout->setContentsMargins(14, 10, 14, 10);
    layout->setSpacing(7);

    auto* label=new QLabel(tr("规则集"),formContainer);label->setObjectName("caption");layout->addWidget(label);
    auto* choice=new RuleSetComboBox(formContainer);choice->setObjectName("dialogStandardSelector");choice->setDark(palette().color(QPalette::Window).lightness()<128);choice->setCurrentIndex(standardSelector_->currentIndex());choice->setEnabled(!analysisRunning_);layout->addWidget(choice);label->setBuddy(choice);

    const auto addLineField = [&](const QString& title, const char* objectName,
                                  const QString& placeholder, const QString& current) {
        auto* fieldLabel = new QLabel(title, formContainer);
        fieldLabel->setObjectName("caption");
        layout->addWidget(fieldLabel);
        auto* edit = new QLineEdit(current, formContainer);
        edit->setObjectName(objectName);
        edit->setPlaceholderText(placeholder);
        edit->setEnabled(!analysisRunning_);
        layout->addWidget(edit);
        fieldLabel->setBuddy(edit);
        return edit;
    };
    auto* topModuleEdit = addLineField(tr("顶层设计单元（--top-module）"), "topModuleEdit",
        tr("例如：fpga_top（留空则自动推断）"), projectOverrides_.topModule);
    auto* includeDirsEdit = addLineField(tr("头文件目录（-I，逗号或分号分隔）"), "includeDirsEdit",
        tr("例如：rtl/inc; third_party/include"), projectOverrides_.includeDirs);
    auto* definesEdit = addLineField(tr("预定义宏（-D，逗号或空格分隔）"), "definesEdit",
        tr("例如：SYNTHESIS=1, DATA_WIDTH=16"), projectOverrides_.defines);
    auto* blackBoxesEdit = addLineField(tr("外部黑盒 IP（--blackbox，逗号或空格分隔）"), "blackBoxesEdit",
        tr("例如：BUFG, MMCM_ADV, FIFO_IP"), projectOverrides_.blackBoxes);
    auto* disabledRulesEdit = addLineField(tr("禁用规则编号（--disable，逗号或空格分隔）"), "disabledRulesEdit",
        tr("例如：A-1-1, A-1-8"), projectOverrides_.disabledRules);
    auto* constraintsEdit = addLineField(tr("时序约束文件（.xdc/.sdc/.ucf，逗号或分号分隔）"), "constraintsEdit",
        tr("例如：constraints/top.xdc; timing.sdc"), projectOverrides_.constraintFiles);
    auto* waiversEdit = addLineField(tr("结构化豁免清单（.fpga-waivers.json）"), "waiversEdit",
        tr("留空则自动读取工程目录 .fpga-waivers.json"), projectOverrides_.waiversPath);

    auto* policyRow = new QHBoxLayout;
    policyRow->setSpacing(10);
    auto* fsmCol = new QVBoxLayout;
    auto* fsmLabel = new QLabel(tr("FSM 优化目标"));
    fsmLabel->setObjectName("caption");
    const bool settingsDark = palette().color(QPalette::Window).lightness() < 128;
    auto* fsmBox = new StudioComboBox(formContainer);
    fsmBox->setObjectName("fsmPrioritySelector");
    fsmBox->setDark(settingsDark);
    fsmBox->addItem(tr("未指定"), static_cast<int>(analysis::FsmOptimizationPriority::Unspecified));
    fsmBox->addItem(tr("面积优先"), static_cast<int>(analysis::FsmOptimizationPriority::Area));
    fsmBox->addItem(tr("速度优先"), static_cast<int>(analysis::FsmOptimizationPriority::Speed));
    fsmBox->setCurrentIndex(std::max(0, fsmBox->findData(static_cast<int>(projectOverrides_.fsmPriority))));
    fsmBox->setEnabled(!analysisRunning_);
    fsmCol->addWidget(fsmLabel);
    fsmCol->addWidget(fsmBox);
    policyRow->addLayout(fsmCol);

    auto* techCol = new QVBoxLayout;
    auto* techLabel = new QLabel(tr("FPGA 器件类型"));
    techLabel->setObjectName("caption");
    auto* techBox = new StudioComboBox(formContainer);
    techBox->setObjectName("fpgaTechSelector");
    techBox->setDark(settingsDark);
    techBox->addItem(tr("未指定"), static_cast<int>(analysis::FpgaTechnology::Unspecified));
    techBox->addItem(tr("SRAM"), static_cast<int>(analysis::FpgaTechnology::Sram));
    techBox->addItem(tr("非 SRAM"), static_cast<int>(analysis::FpgaTechnology::NonSram));
    techBox->setCurrentIndex(std::max(0, techBox->findData(static_cast<int>(projectOverrides_.fpgaTechnology))));
    techBox->setEnabled(!analysisRunning_);
    techCol->addWidget(techLabel);
    techCol->addWidget(techBox);
    policyRow->addLayout(techCol);

    auto* initCol = new QVBoxLayout;
    auto* initLabel = new QLabel(tr("上电 initial 策略"));
    initLabel->setObjectName("caption");
    auto* initBox = new StudioComboBox(formContainer);
    initBox->setObjectName("initialBlocksSelector");
    initBox->setDark(settingsDark);
    initBox->addItem(tr("未指定"), -1);
    initBox->addItem(tr("接受"), 1);
    initBox->addItem(tr("忽略"), 0);
    const int initVal = !projectOverrides_.acceptInitialBlocks ? -1 : (*projectOverrides_.acceptInitialBlocks ? 1 : 0);
    initBox->setCurrentIndex(std::max(0, initBox->findData(initVal)));
    initBox->setEnabled(!analysisRunning_);
    initCol->addWidget(initLabel);
    initCol->addWidget(initBox);
    policyRow->addLayout(initCol);
    layout->addLayout(policyRow);

    auto* info=new QCheckBox(tr("显示建议及提示级问题"),formContainer);info->setObjectName("showInfoCheckbox");info->setChecked(showInfo_);layout->addWidget(info);
    auto* mandatoryCheck=new QCheckBox(tr("仅强制要求（R 类）门禁检查 (--mandatory-only)"),formContainer);mandatoryCheck->setObjectName("mandatoryOnlyCheckbox");mandatoryCheck->setChecked(projectOverrides_.mandatoryOnly);mandatoryCheck->setEnabled(!analysisRunning_);layout->addWidget(mandatoryCheck);
    auto* cacheCheck=new QCheckBox(tr("启用文件级增量分析缓存"),formContainer);cacheCheck->setObjectName("incrementalCacheCheckbox");cacheCheck->setChecked(projectOverrides_.enableIncrementalCache);cacheCheck->setEnabled(!analysisRunning_);layout->addWidget(cacheCheck);
    auto* yosysCheck = new QCheckBox(
        tr("启用内置 RTLIL 综合细化校验（默认开启，精确校验锁存器/细化位宽/组合环路/多驱动）"),
        formContainer);
    yosysCheck->setObjectName("yosysBackendCheckbox");
    yosysCheck->setChecked(projectOverrides_.enableYosysBackend);
    yosysCheck->setEnabled(!analysisRunning_);
    layout->addWidget(yosysCheck);
    layout->addStretch();
    scrollArea->setWidget(formContainer);
    outerLayout->addWidget(scrollArea, 1);

    auto* dlgFooter = new QWidget(dialog);
    dlgFooter->setObjectName("edaDialogFooter");
    auto* actions = new QHBoxLayout(dlgFooter);
    actions->setContentsMargins(14, 7, 14, 7);
    actions->setSpacing(8);
    auto* exportConfBtn = new QPushButton(tr("导出为 .fpga-lint.conf…"), dlgFooter);
    exportConfBtn->setObjectName("exportConfigButton");
    actions->addWidget(exportConfBtn);
    auto* note = new QLabel(tr("源码仅在本地处理"), dlgFooter);
    note->setObjectName("caption");
    actions->addWidget(note);
    actions->addStretch();
    auto* cancel = new QPushButton(tr("取消"), dlgFooter);
    auto* save = new QPushButton(tr("保存配置"), dlgFooter);
    save->setDefault(true);
    save->setProperty("primary", true);
    save->setObjectName("primary");
    actions->addWidget(cancel);
    actions->addWidget(save);
    outerLayout->addWidget(dlgFooter);
    connect(exportConfBtn,&QPushButton::clicked,dialog,[this,choice,mandatoryCheck,topModuleEdit,includeDirsEdit,definesEdit,blackBoxesEdit,disabledRulesEdit,constraintsEdit,waiversEdit,fsmBox,techBox,initBox]{
        const auto suggested = projectPath_.isEmpty()
            ? QStringLiteral(".fpga-lint.conf")
            : QDir(projectPath_).filePath(QStringLiteral(".fpga-lint.conf"));
        const auto target = QFileDialog::getSaveFileName(this, tr("导出工程配置文件"), suggested,
            tr("FPGA Lint 配置 (*.conf);;所有文件 (*)"));
        if (target.isEmpty()) return;
        QString out;
        out += QStringLiteral("# FPGA HDL Static Analyzer v%1 工程配置\n")
                   .arg(QString::fromUtf8(fpga::application_info().version));
        out += QStringLiteral("standard %1\n").arg(choice->currentData().toString() == "GJB9765-2020" ? "gjb9765" : "gjb10157");
        if (!topModuleEdit->text().trimmed().isEmpty())
            out += QStringLiteral("top-module %1\n").arg(topModuleEdit->text().trimmed());
        for (const auto& inc : splitListField(includeDirsEdit->text(), false))
            out += QStringLiteral("include-dir %1\n").arg(inc);
        for (const auto& def : splitListField(definesEdit->text(), true))
            out += QStringLiteral("define %1\n").arg(def);
        for (const auto& bb : splitListField(blackBoxesEdit->text(), true))
            out += QStringLiteral("blackbox %1\n").arg(bb);
        for (const auto& dis : splitListField(disabledRulesEdit->text(), true))
            out += QStringLiteral("disable %1\n").arg(dis);
        for (const auto& cf : splitListField(constraintsEdit->text(), false))
            out += QStringLiteral("constraints %1\n").arg(cf);
        if (!waiversEdit->text().trimmed().isEmpty())
            out += QStringLiteral("waivers %1\n").arg(waiversEdit->text().trimmed());
        if (mandatoryCheck->isChecked()) out += QStringLiteral("mandatory-only true\n");
        const auto fp = static_cast<analysis::FsmOptimizationPriority>(fsmBox->currentData().toInt());
        if (fp == analysis::FsmOptimizationPriority::Area) out += QStringLiteral("fsm-priority area\n");
        else if (fp == analysis::FsmOptimizationPriority::Speed) out += QStringLiteral("fsm-priority speed\n");
        const auto tech = static_cast<analysis::FpgaTechnology>(techBox->currentData().toInt());
        if (tech == analysis::FpgaTechnology::Sram) out += QStringLiteral("fpga-technology sram\n");
        else if (tech == analysis::FpgaTechnology::NonSram) out += QStringLiteral("fpga-technology non-sram\n");
        const int iv = initBox->currentData().toInt();
        if (iv == 1) out += QStringLiteral("initial-blocks accept\n");
        else if (iv == 0) out += QStringLiteral("initial-blocks ignore\n");
        QSaveFile f(target);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            f.write(out.toUtf8());
            f.commit();
            statusBar()->showMessage(tr("配置已导出：%1").arg(target), 5000);
        }
    });
    connect(cancel,&QPushButton::clicked,dialog,&QDialog::reject);
    connect(save,&QPushButton::clicked,dialog,[this,dialog,choice,info,mandatoryCheck,cacheCheck,yosysCheck,topModuleEdit,includeDirsEdit,definesEdit,blackBoxesEdit,disabledRulesEdit,constraintsEdit,waiversEdit,fsmBox,techBox,initBox]{
        GuiProjectOverrides updated = projectOverrides_;
        updated.topModule = topModuleEdit->text().trimmed();
        updated.includeDirs = includeDirsEdit->text().trimmed();
        updated.defines = definesEdit->text().trimmed();
        updated.blackBoxes = blackBoxesEdit->text().trimmed();
        updated.disabledRules = disabledRulesEdit->text().trimmed();
        updated.constraintFiles = constraintsEdit->text().trimmed();
        updated.waiversPath = waiversEdit->text().trimmed();
        updated.mandatoryOnly = mandatoryCheck->isChecked();
        updated.enableIncrementalCache = cacheCheck->isChecked();
        updated.enableYosysBackend = yosysCheck->isChecked();
        updated.fsmPriority = static_cast<analysis::FsmOptimizationPriority>(fsmBox->currentData().toInt());
        updated.fpgaTechnology = static_cast<analysis::FpgaTechnology>(techBox->currentData().toInt());
        const int initChoice = initBox->currentData().toInt();
        updated.acceptInitialBlocks.reset();
        if (initChoice == 1) updated.acceptInitialBlocks = true;
        else if (initChoice == 0) updated.acceptInitialBlocks = false;
        const bool overridesChanged = !(updated == projectOverrides_);
        projectOverrides_ = std::move(updated);
        showInfo_=info->isChecked();
        filterProblems();
        const bool standardChanged = standardSelector_->currentIndex() != choice->currentIndex();
        standardSelector_->setCurrentIndex(choice->currentIndex());
        dialog->accept();
        if (overridesChanged && !standardChanged && !projectPath_.isEmpty() && !analysisRunning_) {
            runAnalysis();
        }
    });
    dialog->open();
    applyNativeWindowTheme(dialog, palette().color(QPalette::Window).lightness() < 128);
}

void MainWindow::filterProblems() {
    const auto query=problemSearch_?problemSearch_->text().trimmed():QString{};int visible=0;
    for(int row=0;row<problemsTable_->rowCount();++row) {
        bool admit=true;const auto* cell=problemsTable_->item(row,0);
        if(lastResult_&&cell){const auto index=cell->data(ViolationIndexRole).toULongLong();if(index<lastResult_->violations.size()){
            const auto level=lastResult_->violations[index].severity;
            if(!showInfo_&&(level==analysis::Severity::Info||level==analysis::Severity::Suggestion))admit=false;
            if(severityFilter_==1)admit&=level==analysis::Severity::Error||level==analysis::Severity::Critical;
            if(severityFilter_==2)admit&=level==analysis::Severity::Warning;
            if(severityFilter_==3)admit&=level==analysis::Severity::Info||level==analysis::Severity::Suggestion;
        }}
        if(!query.isEmpty()){bool matches=false;for(int column=0;column<problemsTable_->columnCount();++column)if(const auto* item=problemsTable_->item(row,column))matches|=item->text().contains(query,Qt::CaseInsensitive);admit&=matches;}
        problemsTable_->setRowHidden(row,!admit);visible+=admit;
    }
    if(visibleProblemCount_)visibleProblemCount_->setText(tr("显示 %1 / %2 个问题 · 无告警不等于已验证合规").arg(visible).arg(problemsTable_->rowCount()));
}

void MainWindow::openProject() {
    // An explicit non-blocking Qt picker avoids native panel display problems.
    if (auto* existing = findChild<QFileDialog*>("rtlSourceDialog")) {
        existing->raise();
        existing->activateWindow();
        return;
    }
    auto* dialog = new QFileDialog(this, tr("选择 RTL 源码文件（支持多选）"),
        projectPath_.isEmpty() ? QDir::homePath() : projectPath_);
    dialog->setObjectName("rtlSourceDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setOption(QFileDialog::DontUseNativeDialog);
    // On macOS, path completion can synchronously scan a directory while
    // registering FSEvents watches. Keep explicit navigation without watches
    // so a slow/unavailable mount cannot block the GUI event thread there.
    for (auto* model : dialog->findChildren<QFileSystemModel*>())
        model->setOption(QFileSystemModel::DontWatchForChanges, true);
    dialog->setFileMode(QFileDialog::ExistingFiles);
    dialog->setAcceptMode(QFileDialog::AcceptOpen);
    dialog->setNameFilters({tr("RTL 源码 (*.v *.vh *.sv *.svh *.vhd *.vhdl)"),
        tr("Verilog / SystemVerilog (*.v *.vh *.sv *.svh)"), tr("VHDL (*.vhd *.vhdl)")});
    dialog->setLabelText(QFileDialog::LookIn, tr("位置："));
    dialog->setLabelText(QFileDialog::FileName, tr("源码文件："));
    dialog->setLabelText(QFileDialog::FileType, tr("文件类型："));
    dialog->setLabelText(QFileDialog::Accept, tr("打开源码"));
    dialog->setLabelText(QFileDialog::Reject, tr("取消"));
    dialog->resize(860, 560);
    connect(dialog, &QFileDialog::accepted, this, [this, dialog] {
        const auto selected = dialog->selectedFiles();
        if (!selected.isEmpty()) openSourceFiles(selected);
    });
    dialog->open();
    applyNativeWindowTheme(dialog, palette().color(QPalette::Window).lightness() < 128);
    dialog->raise();
    dialog->activateWindow();
}

void MainWindow::pruneFinishedTasks() {
    std::erase_if(inflightTasks_, [](const auto& pair) {
        return pair.second.isFinished();
    });
}

void MainWindow::cancelAllInflightTasks() {
    if (activeCancelToken_) {
        activeCancelToken_->store(true, std::memory_order_release);
    }
    for (auto& [tok, _] : inflightTasks_) {
        if (tok) tok->store(true, std::memory_order_release);
    }
    ++activeTaskId_;
}

bool MainWindow::canExportCurrentResult() const noexcept {
    if (analysisRunning_ || !lastResult_.has_value()) return false;
    const auto st = lastResult_->completeness.status;
    return st != analysis::CompletenessStatus::Cancelled &&
           st != analysis::CompletenessStatus::Failed;
}

bool MainWindow::canAutoFixCurrentResult() const noexcept {
    return !analysisRunning_ && lastResult_.has_value() && lastResult_->completeness.complete;
}

void MainWindow::triggerAnalysis() {
    runAnalysis();
}

void MainWindow::cancelAnalysis() {
    if (!analysisRunning_) return;
    if (activeCancelToken_) {
        activeCancelToken_->store(true, std::memory_order_release);
    }
    ++activeTaskId_;
    analysisRunning_ = false;

    analysis::AnalysisResult cancelled;
    cancelled.standardId = standardSelector_->currentData().toString().toStdString();
    cancelled.projectRoot = filesystemPath(projectPath_);
    cancelled.cancelled = true;
    analysis::AnalysisOptions opts;
    opts.standardId = cancelled.standardId;
    opts.enableYosysBackend = projectOverrides_.enableYosysBackend;
    cancelled.completeness = analysis::reduceAnalysisCompleteness(cancelled, opts);
    lastResult_ = std::move(cancelled);

    if (messagesLog_) {
        messagesLog_->appendPlainText(tr("[分析取消] 已发出取消指令，当前任务终止，剩余产物不可作为最终放行结果。"));
    }
    updateCompletenessIndicator();
    setAnalysisRunning(false);
    statusBar()->showMessage(tr("⚪ 分析已取消（剩余产物非完整结果，已禁用导出与自动修复）"));
}

void MainWindow::openProjectPath(const QString& selected) {
    if (QFileInfo(selected).isFile()) {
        openSourceFiles({selected});
        return;
    }
    if (!QFileInfo(selected).isDir()) return;
    if (analysisRunning_) {
        cancelAllInflightTasks();
        analysisRunning_ = false;
    }
    sourcePaths_.clear();
    projectPath_ = QDir(selected).absolutePath();
    projectName_->setText(QFileInfo(projectPath_).fileName());
    projectName_->setToolTip(projectPath_);
    setWindowTitle(QStringLiteral("FPGA HDL Static Analyzer — %1").arg(QFileInfo(projectPath_).fileName()));
    analyzeAction_->setEnabled(true);
    runAnalysis();
}

void MainWindow::openSourceFiles(const QStringList& paths) {
    if (paths.isEmpty()) return;
    QStringList selected;
    for (const auto& path : paths) {
        const QFileInfo file(path);
        const auto suffix = file.suffix().toLower();
        if (!file.isFile() || !QStringList{"v", "vh", "sv", "svh", "vhd", "vhdl"}.contains(suffix)) {
            QMessageBox::warning(this, tr("无法打开源码"), tr("请选择有效的 RTL 源码文件：\n%1").arg(path));
            return;
        }
        selected.push_back(file.absoluteFilePath());
    }
    if (analysisRunning_) {
        cancelAllInflightTasks();
        analysisRunning_ = false;
    }
    selected.removeDuplicates();
    sourcePaths_ = selected;
    projectPath_ = QFileInfo(selected.first()).absolutePath();
    const auto name = selected.size() == 1 ? QFileInfo(selected.first()).fileName()
        : tr("%1 个 RTL 文件").arg(selected.size());
    projectName_->setText(name);
    projectName_->setToolTip(selected.join('\n'));
    setWindowTitle(QStringLiteral("FPGA HDL Static Analyzer — %1").arg(name));
    analyzeAction_->setEnabled(true);
    runAnalysis();
}

void MainWindow::setAnalysisRunning(bool running) {
    analysisRunning_ = running;
    standardSelector_->setEnabled(!running);
    if (running) exportDescriptionsAction_->setEnabled(false); else updateCheckedProblems();
    openProjectAction_->setEnabled(true); // M3-B06: allow switching project (cancels old task cleanly)
    if (importEdaAction_) importEdaAction_->setEnabled(!running);
    if (ruleTreeAction_) ruleTreeAction_->setEnabled(!running);
    analyzeAction_->setEnabled(!running && !projectPath_.isEmpty());
    if (cancelAction_) cancelAction_->setEnabled(running);
    const bool hasResult = !running && lastResult_.has_value();
    const bool canExport = canExportCurrentResult();
    const bool canFix = canAutoFixCurrentResult();
    exportHtmlAction_->setEnabled(canExport);
    exportSarifAction_->setEnabled(canExport);
    exportStatisticsAction_->setEnabled(canExport);
    if (designInsightsAction_) designInsightsAction_->setEnabled(hasResult && canExport);
    if (autoFixAction_) autoFixAction_->setEnabled(canFix);
    if (waivedListAction_) waivedListAction_->setEnabled(hasResult);
    if (compareReportAction_) compareReportAction_->setEnabled(hasResult && canExport);
    if (running) {
        statusBar()->showMessage(tr("正在分析 %1…（可随时点击“停止”取消）").arg(projectPath_));
        if (statusBadge_) {
            statusBadge_->setText(tr("分析运行中…"));
            statusBadge_->setStyleSheet(QStringLiteral("color: #175CD3; font-weight: 600;"));
        }
    }
}

void MainWindow::updateCompletenessIndicator() {
    if (!statusBadge_ || !lastResult_) return;
    const auto& ac = lastResult_->completeness;
    const auto qg = analysis::computeQualityGateSummary(*lastResult_);
    const QString stdLabel = lastResult_->standardId.empty()
        ? tr("Generic RTL")
        : QString::fromStdString(lastResult_->standardId);
    const QString rtlilSuffix = lastResult_->yosysBackendExecuted && !lastResult_->yosysSrcIdentityUnverified
        ? tr("RTLIL 已校验")
        : (lastResult_->yosysBackendRequested &&
           (lastResult_->yosysBackendState == "failed" || lastResult_->yosysBackendState == "unavailable" ||
            lastResult_->yosysBackendState == "partial" || lastResult_->yosysTimedOut))
            ? tr("RTLIL 失败降级")
            : (lastResult_->yosysBackendRequested && lastResult_->yosysBackendState == "skipped")
                ? tr("RTLIL 已跳过")
                : tr("RTLIL 待机");

    QString badgeText;
    QString badgeStyle;
    switch (ac.status) {
    case analysis::CompletenessStatus::Complete:
        if (qg.eligibleForGate) {
            badgeText = tr("🟢 分析完整 · %1 · %2").arg(stdLabel, rtlilSuffix);
            badgeStyle = QStringLiteral("color: #067647; font-weight: 600;");
        } else {
            badgeText = tr("🔵 范围完成（无工程门禁资格）· %1 · %2").arg(stdLabel, rtlilSuffix);
            badgeStyle = QStringLiteral("color: #175CD3; font-weight: 600;");
        }
        break;
    case analysis::CompletenessStatus::Partial:
        badgeText = tr("🟡 部分完成（暂定 · 不可放行）· %1 · %2 项原因").arg(rtlilSuffix).arg(ac.reasons.size());
        badgeStyle = QStringLiteral("color: #B54708; font-weight: 600;");
        break;
    case analysis::CompletenessStatus::Failed:
        badgeText = tr("🔴 分析失败（结果不可信）· %1 · %2 项原因").arg(rtlilSuffix).arg(ac.reasons.size());
        badgeStyle = QStringLiteral("color: #B42318; font-weight: 600;");
        break;
    case analysis::CompletenessStatus::Cancelled:
        badgeText = tr("⚪ 分析已取消（非完整结果）");
        badgeStyle = QStringLiteral("color: #475467; font-weight: 600;");
        break;
    }
    statusBadge_->setText(badgeText);
    statusBadge_->setStyleSheet(badgeStyle);
    QStringList tipLines;
    tipLines << tr("状态: %1 | 范围: %2 | 门禁资格: %3")
        .arg(QString::fromUtf8(analysis::completenessStatusName(ac.status).data()),
             QString::fromStdString(ac.scope),
             qg.eligibleForGate ? tr("具备") : tr("不具备"));
    for (const auto& r : ac.reasons) {
        tipLines << tr("[%1/%2] %3: %4")
            .arg(QString::fromStdString(r.stage),
                 QString::fromStdString(r.code),
                 QString::fromStdString(r.affectedScope),
                 QString::fromStdString(r.detail));
    }
    statusBadge_->setToolTip(tipLines.join('\n'));
}

void MainWindow::runAnalysis() {
    if (projectPath_.isEmpty()) return;
    if (analysisRunning_) {
        cancelAllInflightTasks();
        analysisRunning_ = false;
    }
    pruneFinishedTasks();
    lastResult_.reset();
    loadedSourcePath_.clear();
    problemsTable_->setRowCount(0);
    if (softwareMetricsTable_) softwareMetricsTable_->setRowCount(0);
    statisticsTable_->setRowCount(0);
    violationDetails_->clear();
    sourceEditor_->clear();
    static_cast<SourceEditor*>(sourceEditor_)->setDiagnostics({});
    sourceTitle_->setText(tr("源码预览 · 正在分析"));
    for (int i = 0; i < 8; ++i) {
        if (metricValues_[i]) metricValues_[i]->setText(QStringLiteral("—"));
        if (metricNotes_[i]) metricNotes_[i]->setText(tr("正在分析"));
    }
    const std::uint64_t taskId = ++activeTaskId_;
    auto cancelToken = std::make_shared<std::atomic<bool>>(false);
    auto stageToken = std::make_shared<std::atomic<int>>(0);
    activeCancelToken_ = cancelToken;
    activeStageToken_ = stageToken;

    if (messagesLog_) {
        messagesLog_->appendPlainText(tr("[分析启动 #%1] 工程：%2 · 标准：%3 · 文件数：%4")
            .arg(taskId).arg(projectPath_, standardSelector_->currentText()).arg(sourcePaths_.size()));
    }
    setAnalysisRunning(true);
    const auto standardId = standardSelector_->currentData().toString();
    const auto overrides = projectOverrides_;
    QPointer<MainWindow> self(this);
    auto fut = QtConcurrent::run([self, taskId, cancelToken, stageToken, path = projectPath_, files = sourcePaths_, standardId, overrides] {
        analysis::AnalysisResult res;
        try {
            res = analyzeProject(path, files, standardId, overrides, cancelToken, stageToken);
            stageToken->store(5, std::memory_order_release);
        } catch (const std::exception& ex) {
            res.errors.push_back(std::string("分析过程发生异常：") + ex.what());
            res.fatalFailure = true;
            analysis::AnalysisOptions opts;
            opts.standardId = standardId.toStdString();
            opts.enableYosysBackend = overrides.enableYosysBackend;
            res.completeness = analysis::reduceAnalysisCompleteness(res, opts);
        } catch (...) {
            res.errors.push_back("分析过程发生未知异常。");
            res.fatalFailure = true;
            analysis::AnalysisOptions opts;
            opts.standardId = standardId.toStdString();
            opts.enableYosysBackend = overrides.enableYosysBackend;
            res.completeness = analysis::reduceAnalysisCompleteness(res, opts);
        }
        if (self) {
            QMetaObject::invokeMethod(self, [self, taskId, r = std::move(res)]() mutable {
                if (self) {
                    self->applyCompletedAnalysisTask(taskId, std::move(r));
                }
            }, Qt::QueuedConnection);
        }
    });
    inflightTasks_.emplace_back(std::move(cancelToken), std::move(fut));
}

void MainWindow::analysisFinished() {
    // Legacy slot retained for header compatibility; active delivery goes via applyCompletedAnalysisTask.
}

void MainWindow::applyCompletedAnalysisTask(std::uint64_t taskId, analysis::AnalysisResult result) {
    pruneFinishedTasks();
    // M3-B06: Strictly discard late callbacks from cancelled or superseded tasks!
    if (closing_ || taskId != activeTaskId_) {
        if (messagesLog_ && !closing_) {
            messagesLog_->appendPlainText(
                tr("[忽略迟到回调] 丢弃过期任务 #%1 的返回结果（当前活动任务 #%2）。")
                    .arg(taskId).arg(activeTaskId_));
        }
        return;
    }
    lastResult_ = std::move(result);
    populateResult();
    updateCompletenessIndicator();
    setAnalysisRunning(false);
    if (messagesLog_ && !lastResult_->completeness.reasons.empty()) {
        messagesLog_->appendPlainText(tr("[完整性状态] status=%1（%2 项降级原因）：")
            .arg(QString::fromUtf8(analysis::completenessStatusName(lastResult_->completeness.status).data()))
            .arg(lastResult_->completeness.reasons.size()));
        for (const auto& r : lastResult_->completeness.reasons) {
            messagesLog_->appendPlainText(tr("  - [%1/%2] %3: %4")
                .arg(QString::fromStdString(r.stage),
                     QString::fromStdString(r.code),
                     QString::fromStdString(r.affectedScope),
                     QString::fromStdString(r.detail)));
        }
    }
    const QString baseStatusMsg = statusBar()->currentMessage();
    if (lastResult_->completeness.status == analysis::CompletenessStatus::Partial) {
        statusBar()->showMessage(tr("🟡 部分完成（暂定，自动修复已禁用）· %1").arg(baseStatusMsg));
    } else if (lastResult_->completeness.status == analysis::CompletenessStatus::Failed) {
        statusBar()->showMessage(tr("🔴 分析失败（已禁用导出与自动修复）· %1").arg(baseStatusMsg));
    } else if (lastResult_->completeness.status == analysis::CompletenessStatus::Cancelled) {
        statusBar()->showMessage(tr("⚪ 分析已取消（已禁用导出与自动修复）"));
    }
    if (!lastResult_->errors.empty() && !qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        QStringList shown;
        const std::size_t limit = std::min<std::size_t>(lastResult_->errors.size(), 10);
        for (std::size_t i = 0; i < limit; ++i) {
            shown.push_back(QString::fromStdString(lastResult_->errors[i]));
        }
        if (lastResult_->errors.size() > limit) {
            shown.push_back(tr("… 另有 %1 条错误未展开").arg(lastResult_->errors.size() - limit));
        }
        QMessageBox::warning(this, tr("分析完成，但存在错误"), shown.join(QChar('\n')));
    }
}

void MainWindow::populateResult() {
    statisticsTable_->setSortingEnabled(false);
    statisticsTable_->setRowCount(0);
    const auto appendStatistics = [&](const QString& label, const QString& language,
                                     const analysis::LineCounts& lines, const QString& path = {},
                                     int summaryOrder = std::numeric_limits<int>::max()) {
        const int row = statisticsTable_->rowCount();
        statisticsTable_->insertRow(row);
        auto* name = new StatisticsItem(label, summaryOrder);
        name->setData(FilePathRole, path);
        name->setToolTip(path.isEmpty() ? label : path);
        statisticsTable_->setItem(row, 0, name);
        statisticsTable_->setItem(row, 1, new StatisticsItem(language, summaryOrder));
        const std::array counts{lines.total, lines.code, lines.comment, lines.blank};
        for (int i = 0; i < 4; ++i) {
            auto* value = new StatisticsItem({}, summaryOrder);
            value->setData(Qt::DisplayRole, static_cast<qulonglong>(counts[i]));
            statisticsTable_->setItem(row, i + 2, value);
        }
    };
    const auto& statistics = lastResult_->lineStatistics;
    {const QSignalBlocker block(sourceTabs_);while(sourceTabs_->count())sourceTabs_->removeTab(0);for(const auto& file:statistics.files){const auto path=displayPath(file.file);const int tab=sourceTabs_->addTab(QFileInfo(path).fileName());sourceTabs_->setTabData(tab,path);sourceTabs_->setTabToolTip(tab,path);}sourceTabs_->setVisible(sourceTabs_->count()>0);}
    std::size_t instances = 0, warnings = 0, infos = 0;
    for (const auto& unit : lastResult_->structure) instances += unit.instances.size();
    for (const auto& issue : lastResult_->violations) {
        if (issue.severity == analysis::Severity::Info || issue.severity == analysis::Severity::Suggestion) ++infos;
        else ++warnings;
    }
    const auto swMetrics = analysis::computeSoftwareMetrics(*lastResult_);
    const std::array topCounts{statistics.files.size(), instances, warnings, infos};
    for (int i = 0; i < 4; ++i) {
        if (metricValues_[i]) metricValues_[i]->setText(QLocale().toString(static_cast<qulonglong>(topCounts[i])));
    }
    if (metricValues_[4]) metricValues_[4]->setText(QLocale().toString(static_cast<qulonglong>(swMetrics.totalLines)));
    if (metricValues_[5]) metricValues_[5]->setText(QLocale().toString(static_cast<qulonglong>(swMetrics.effectiveLines)));
    if (metricValues_[6]) metricValues_[6]->setText(QStringLiteral("%1%").arg(swMetrics.commentRate, 0, 'f', 1));
    if (metricValues_[7]) metricValues_[7]->setText(QLocale().toString(static_cast<qulonglong>(swMetrics.totalModules)));
    const bool isDarkNow = palette().color(QPalette::Window).lightness() < 128;
    const bool isCompleteNow = lastResult_->completeness.complete;
    if (metricValues_[2]) {
        if (warnings > 0) {
            metricValues_[2]->setStyleSheet(QStringLiteral("color: %1;").arg(isDarkNow ? "#FF6961" : "#D92D20"));
        } else if (!isCompleteNow) {
            // M3-B06: Zero violations under non-complete analysis must NEVER appear green / passed!
            metricValues_[2]->setStyleSheet(QStringLiteral("color: %1;").arg(isDarkNow ? "#F59E0B" : "#B54708"));
        } else {
            metricValues_[2]->setStyleSheet(QStringLiteral("color: %1;").arg(isDarkNow ? "#32D74B" : "#067647"));
        }
    }
    if (metricValues_[3]) {
        metricValues_[3]->setStyleSheet(infos > 0
            ? QStringLiteral("color: %1;").arg(isDarkNow ? "#4DA3FF" : "#0071E3")
            : QString());
    }
    if (metricNotes_[0]) metricNotes_[0]->setText(tr("%1 个设计单元").arg(lastResult_->structure.size()));
    if (metricNotes_[1]) metricNotes_[1]->setText(tr("设计单元间实例关系"));
    if (metricNotes_[2]) {
        metricNotes_[2]->setText(!isCompleteNow
            ? tr("分析未完整 · 不可视为 0 告警通过")
            : tr("需要优先检查"));
    }
    if (metricNotes_[3]) metricNotes_[3]->setText(tr("编码规范与设计建议"));
    if (metricNotes_[4]) metricNotes_[4]->setText(tr("%1 个 HDL 文件 · 有效+注释+空行").arg(statistics.files.size()));
    const double effectivePct = swMetrics.totalLines
        ? 100.0 * static_cast<double>(swMetrics.effectiveLines) / static_cast<double>(swMetrics.totalLines)
        : 0.0;
    if (metricNotes_[5]) metricNotes_[5]->setText(tr("占总行数 %1%").arg(effectivePct, 0, 'f', 1));
    if (metricNotes_[6]) metricNotes_[6]->setText(tr("单独注释 %1 行 · 空行 %2 行")
                                 .arg(QLocale().toString(static_cast<qulonglong>(swMetrics.commentLines)),
                                      QLocale().toString(static_cast<qulonglong>(swMetrics.blankLines))));
    if (metricNotes_[7]) metricNotes_[7]->setText(tr(">1000行: %1 · 时钟域: %2 · IP核: %3")
                                 .arg(swMetrics.modulesOver1000Lines)
                                 .arg(swMetrics.clockDomains.size())
                                 .arg(swMetrics.ipCores.size()));
    if (metricsInlineSummary_) {
        metricsInlineSummary_->setText(
            tr("总行数: %1   有效行: %2 (%3%)   注释率: %4%   模块: %5   >1000行: %6   时钟域: %7   IP核: %8")
                .arg(QLocale().toString(static_cast<qulonglong>(swMetrics.totalLines)))
                .arg(QLocale().toString(static_cast<qulonglong>(swMetrics.effectiveLines)))
                .arg(effectivePct, 0, 'f', 1)
                .arg(swMetrics.commentRate, 0, 'f', 1)
                .arg(swMetrics.totalModules)
                .arg(swMetrics.modulesOver1000Lines)
                .arg(swMetrics.clockDomains.size())
                .arg(swMetrics.ipCores.size()));
    }

    if (softwareMetricsTable_) {
        softwareMetricsTable_->setRowCount(0);
        const auto addMetricRow = [&](int index, const QString& name,
                                      const QString& value, const QString& detail) {
            const int r = softwareMetricsTable_->rowCount();
            softwareMetricsTable_->insertRow(r);
            auto* idxItem = new QTableWidgetItem(QString::number(index));
            idxItem->setTextAlignment(Qt::AlignCenter);
            auto* nameItem = new QTableWidgetItem(name);
            auto* valItem = new QTableWidgetItem(value);
            QFont boldFont = valItem->font();
            boldFont.setBold(true);
            valItem->setFont(boldFont);
            auto* detailItem = new QTableWidgetItem(detail);
            detailItem->setToolTip(detail);
            softwareMetricsTable_->setItem(r, 0, idxItem);
            softwareMetricsTable_->setItem(r, 1, nameItem);
            softwareMetricsTable_->setItem(r, 2, valItem);
            softwareMetricsTable_->setItem(r, 3, detailItem);
        };

        // 1. 代码总行数
        addMetricRow(
            1, tr("代码总行数"),
            QLocale().toString(static_cast<qulonglong>(swMetrics.totalLines)),
            tr("代码总行数 = 有效行数(%1) + 单独注释行(%2) + 空行(%3)")
                .arg(QLocale().toString(static_cast<qulonglong>(swMetrics.effectiveLines)),
                     QLocale().toString(static_cast<qulonglong>(swMetrics.commentLines)),
                     QLocale().toString(static_cast<qulonglong>(swMetrics.blankLines))));
        // 2. 代码有效行数
        addMetricRow(
            2, tr("代码有效行数"),
            QLocale().toString(static_cast<qulonglong>(swMetrics.effectiveLines)),
            tr("占代码总行数 %1%（混合代码/注释行计为有效行）").arg(effectivePct, 0, 'f', 1));
        // 3. 注释率
        addMetricRow(
            3, tr("注释率"),
            QStringLiteral("%1%").arg(swMetrics.commentRate, 0, 'f', 1),
            tr("单独注释行 / 代码总行数（%1 / %2）")
                .arg(QLocale().toString(static_cast<qulonglong>(swMetrics.commentLines)),
                     QLocale().toString(static_cast<qulonglong>(swMetrics.totalLines))));
        // 4. 总模块数
        addMetricRow(
            4, tr("总模块数"),
            QStringLiteral("%1 个").arg(swMetrics.totalModules),
            tr("统计硬件描述语言代码（Verilog / SystemVerilog / VHDL）模块与实体总数"));
        // 5. 规模大于 1000 行的模块数
        QString largeDetail = tr("统计规模超过 1000 行的硬件描述语言模块数");
        if (!swMetrics.largeModules.empty()) {
            QStringList names;
            for (std::size_t i = 0; i < swMetrics.largeModules.size(); ++i) {
                const auto& m = swMetrics.largeModules[i];
                names << QStringLiteral("%1. %2（%3 行）")
                             .arg(i + 1)
                             .arg(QString::fromUtf8(m.name.c_str()),
                                  QLocale().toString(static_cast<qulonglong>(m.lineCount)));
            }
            largeDetail = names.join(QStringLiteral("\n"));
        }
        addMetricRow(
            5, tr("规模大于 1000 行的模块数"),
            QStringLiteral("%1 个").arg(swMetrics.modulesOver1000Lines),
            largeDetail);
        // 6. 最大模块的代码行数
        QString maxVal = QStringLiteral("0");
        QString maxDetail = tr("统计除顶层文件外的硬件描述语言最大模块行数");
        if (swMetrics.maxNonTopModuleLines > 0) {
            maxVal = tr("%1 行 (%2)")
                         .arg(QLocale().toString(static_cast<qulonglong>(swMetrics.maxNonTopModuleLines)),
                              QString::fromUtf8(swMetrics.maxNonTopModuleName.c_str()));
            maxDetail = tr("除顶层文件外的最大模块：%1（%2）")
                            .arg(QString::fromUtf8(swMetrics.maxNonTopModuleName.c_str()),
                                 QFileInfo(QString::fromUtf8(swMetrics.maxNonTopModuleFile.c_str())).fileName());
        } else if (swMetrics.maxOverallModuleLines > 0) {
            maxDetail = tr("当前工程仅含顶层文件（顶层最大模块 %1 共 %2 行）")
                            .arg(QString::fromUtf8(swMetrics.maxOverallModuleName.c_str()),
                                 QLocale().toString(static_cast<qulonglong>(swMetrics.maxOverallModuleLines)));
        }
        addMetricRow(6, tr("最大模块的代码行数"), maxVal, maxDetail);
        // 7. 时钟域
        QStringList clkList;
        for (const auto& clk : swMetrics.clockDomains) {
            clkList << QString::fromUtf8(clk.c_str());
        }
        addMetricRow(
            7, tr("时钟域"),
            QStringLiteral("%1 个").arg(swMetrics.clockDomains.size()),
            clkList.isEmpty()
                ? tr("未在当前 HDL 源码中识别到显式时钟域")
                : tr("已识别时钟域：%1").arg(clkList.join(QStringLiteral(", "))));
        // 8. IP 核（竖向逐条展示：名称 [类型 · 版本]）
        QStringList ipList;
        for (std::size_t i = 0; i < swMetrics.ipCores.size(); ++i) {
            const auto& ip = swMetrics.ipCores[i];
            ipList << QStringLiteral("%1. %2  [%3 · %4]")
                          .arg(i + 1)
                          .arg(QString::fromUtf8(ip.name.c_str()),
                               QString::fromUtf8(ip.type.c_str()),
                               QString::fromUtf8(ip.version.c_str()));
        }
        addMetricRow(
            8, tr("IP 核"),
            QStringLiteral("%1 个").arg(swMetrics.ipCores.size()),
            ipList.isEmpty()
                ? tr("未检出外部/封装 IP 核（可在“分析配置”中配置黑盒 IP 名称）")
                : ipList.join(QStringLiteral("\n")));

        const QFontMetrics smFm(softwareMetricsTable_->font());
        const int lineStep = std::max(18, smFm.lineSpacing() + 2);
        for (int r = 0; r < softwareMetricsTable_->rowCount(); ++r) {
            const auto* item = softwareMetricsTable_->item(r, 3);
            const int lines = item ? (item->text().count(QLatin1Char('\n')) + 1) : 1;
            const int rowH = (lines <= 1) ? 30 : (lines * lineStep + 14);
            softwareMetricsTable_->setRowHeight(r, rowH);
        }
    }
    sourceTitle_->setText(tr("源码预览"));
    int summaryOrder = 0;
    for (const auto& language : statistics.languages) {
        const auto label = analysis::lineStatisticsLanguageName(language.language);
        appendStatistics(QString::fromUtf8(label.data(), static_cast<int>(label.size())),
                         tr("%1 个文件").arg(language.files), language.lines, {}, summaryOrder++);
    }
    appendStatistics(tr("全部 HDL"), tr("%1 个文件").arg(statistics.files.size()),
                     statistics.total, {}, summaryOrder);
    for (const auto& file : statistics.files) {
        const auto language = analysis::lineStatisticsLanguageName(file.language);
        appendStatistics(QDir(projectPath_).relativeFilePath(displayPath(file.file)),
                         QString::fromUtf8(language.data(), static_cast<int>(language.size())),
                         file.lines, displayPath(file.file));
    }
    statisticsTable_->setSortingEnabled(true);
    projectTree_->clear();
    const bool isDarkTree = palette().color(QPalette::Window).lightness() < 128;
    const QColor mutedCol(isDarkTree ? "#97A0B3" : "#515155");
    const QColor warnCol(isDarkTree ? "#FBBF24" : "#B54708");
    const QColor topCol(isDarkTree ? "#4DA3FF" : "#0A84FF");
    const auto shortKindTag = [](parser::DesignUnitKind kind) -> QString {
        return kind == parser::DesignUnitKind::VhdlEntity ? QStringLiteral("entity") : QStringLiteral("module");
    };

    auto* root = new QTreeWidgetItem(projectTree_, {
        QFileInfo(projectPath_).fileName(),
        tr("%1 模块").arg(static_cast<qulonglong>(lastResult_->structure.size())),
        projectPath_});
    root->setExpanded(true);
    {
        auto f = root->font(0);
        f.setBold(true);
        root->setFont(0, f);
        root->setForeground(1, mutedCol);
        root->setForeground(2, mutedCol);
    }

    // Index all design units for fast parent -> child instantiation lookup.
    std::map<std::string, const parser::DesignUnitInfo*> exactUnits;
    std::map<std::string, const parser::DesignUnitInfo*> lowerUnits;
    auto toLowerAscii = [](const std::string& s) {
        std::string out = s;
        for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return out;
    };
    for (const auto& unit : lastResult_->structure) {
        exactUnits.try_emplace(unit.name, &unit);
        lowerUnits.try_emplace(toLowerAscii(unit.name), &unit);
    }
    const auto resolveUnit = [&](const std::string& target, parser::DesignUnitKind parentKind)
        -> const parser::DesignUnitInfo* {
        if (parentKind != parser::DesignUnitKind::VhdlEntity) {
            if (const auto it = exactUnits.find(target); it != exactUnits.end()) return it->second;
        }
        if (const auto it = lowerUnits.find(toLowerAscii(target)); it != lowerUnits.end()) return it->second;
        return nullptr;
    };

    std::set<const parser::DesignUnitInfo*> placedUnits;
    auto populateUnitChildren = [&](auto&& self, QTreeWidgetItem* parentItem,
                                    const parser::DesignUnitInfo& unit,
                                    std::set<std::string>& ancestorStack, int depth) -> void {
        for (const auto& instance : unit.instances) {
            const auto instanceFile = displayPath(instance.location.file);
            const auto instName = QString::fromStdString(instance.name);
            const auto targetName = QString::fromStdString(instance.target);
            const auto* targetUnit = (!instance.external && instance.resolved)
                ? resolveUnit(instance.target, unit.kind)
                : nullptr;
            const std::string targetKey = toLowerAscii(instance.target);

            if (targetUnit && !ancestorStack.contains(targetKey) && depth < 12) {
                placedUnits.insert(targetUnit);
                const auto targetFile = displayPath(targetUnit->location.file);
                const auto label = tr("%1 : %2").arg(instName, targetName);
                auto* child = new QTreeWidgetItem(parentItem, {
                    label, shortKindTag(targetUnit->kind),
                    tr("%1:%2").arg(QFileInfo(targetFile).fileName()).arg(targetUnit->location.line)});
                child->setForeground(1, mutedCol);
                child->setForeground(2, mutedCol);
                child->setData(0, FilePathRole, targetFile);
                child->setData(0, LineRole, static_cast<qulonglong>(targetUnit->location.line));
                const QString tip = tr("子模块：%1（实例名：%2）\n调用位置：%3:%4\n定义位置：%5:%6\n端口 %7 · 时钟 %8 · 复位 %9 · 子实例 %10")
                    .arg(targetName, instName, QFileInfo(instanceFile).fileName())
                    .arg(instance.location.line)
                    .arg(QFileInfo(targetFile).fileName())
                    .arg(targetUnit->location.line)
                    .arg(static_cast<qulonglong>(targetUnit->ports.size()))
                    .arg(static_cast<qulonglong>(targetUnit->clocks.size()))
                    .arg(static_cast<qulonglong>(targetUnit->resets.size()))
                    .arg(static_cast<qulonglong>(targetUnit->instances.size()));
                child->setToolTip(0, tip);
                child->setToolTip(2, tr("%1:%2").arg(targetFile).arg(targetUnit->location.line));
                ancestorStack.insert(targetKey);
                self(self, child, *targetUnit, ancestorStack, depth + 1);
                ancestorStack.erase(targetKey);
                if (depth < 2 && child->childCount() > 0) {
                    child->setExpanded(true);
                }
            } else if (targetUnit && ancestorStack.contains(targetKey)) {
                auto* child = new QTreeWidgetItem(parentItem, {
                    tr("%1 : %2").arg(instName, targetName),
                    tr("循环"),
                    tr("%1:%2").arg(QFileInfo(instanceFile).fileName()).arg(instance.location.line)});
                child->setForeground(1, warnCol);
                child->setForeground(2, mutedCol);
                child->setData(0, FilePathRole, instanceFile);
                child->setData(0, LineRole, static_cast<qulonglong>(instance.location.line));
                child->setToolTip(0, tr("检测到递归/循环实例化：%1 → %2（%3:%4）")
                    .arg(instName, targetName, QFileInfo(instanceFile).fileName()).arg(instance.location.line));
            } else if (instance.external) {
                auto* child = new QTreeWidgetItem(parentItem, {
                    tr("%1 : %2").arg(instName, targetName),
                    tr("IP/黑盒"),
                    tr("%1:%2").arg(QFileInfo(instanceFile).fileName()).arg(instance.location.line)});
                child->setForeground(0, mutedCol);
                child->setForeground(1, mutedCol);
                child->setForeground(2, mutedCol);
                child->setData(0, FilePathRole, instanceFile);
                child->setData(0, LineRole, static_cast<qulonglong>(instance.location.line));
                child->setToolTip(0, tr("外部黑盒 IP / 器件原语：%1（实例名：%2）\n调用位置：%3:%4")
                    .arg(targetName, instName, QFileInfo(instanceFile).fileName()).arg(instance.location.line));
            } else {
                auto* child = new QTreeWidgetItem(parentItem, {
                    tr("%1 : %2").arg(instName, targetName),
                    tr("未解析"),
                    tr("%1:%2").arg(QFileInfo(instanceFile).fileName()).arg(instance.location.line)});
                child->setForeground(1, warnCol);
                child->setForeground(2, mutedCol);
                child->setData(0, FilePathRole, instanceFile);
                child->setData(0, LineRole, static_cast<qulonglong>(instance.location.line));
                child->setToolTip(0, tr("未解析子模块：%1（实例名：%2，未在当前源码中找到定义）\n调用位置：%3:%4")
                    .arg(targetName, instName, QFileInfo(instanceFile).fileName()).arg(instance.location.line));
            }
        }
    };

    std::vector<const parser::DesignUnitInfo*> hierarchyTops;
    std::vector<const parser::DesignUnitInfo*> standaloneTops;
    for (const auto& unit : lastResult_->structure) {
        if (!unit.topLevel) continue;
        if (!unit.instances.empty()) hierarchyTops.push_back(&unit);
        else standaloneTops.push_back(&unit);
    }
    std::ranges::sort(hierarchyTops, [](const auto* a, const auto* b) {
        if (a->instances.size() != b->instances.size()) return a->instances.size() > b->instances.size();
        return a->name < b->name;
    });
    std::ranges::sort(standaloneTops, [](const auto* a, const auto* b) { return a->name < b->name; });

    const auto addTopNode = [&](QTreeWidgetItem* parent, const parser::DesignUnitInfo& unit, bool expand) {
        placedUnits.insert(&unit);
        const auto file = displayPath(unit.location.file);
        auto* item = new QTreeWidgetItem(parent, {
            QString::fromStdString(unit.name),
            tr("top"),
            tr("%1:%2").arg(QFileInfo(file).fileName()).arg(unit.location.line)});
        auto font = item->font(0);
        font.setBold(true);
        item->setFont(0, font);
        item->setForeground(1, topCol);
        auto topTypeFont = item->font(1);
        topTypeFont.setBold(true);
        item->setFont(1, topTypeFont);
        item->setForeground(2, mutedCol);
        item->setData(0, FilePathRole, file);
        item->setData(0, LineRole, static_cast<qulonglong>(unit.location.line));
        item->setToolTip(0, tr("顶层设计单元：%1（%2）\n源文件：%3:%4\n端口 %5 · 时钟 %6 · 复位 %7 · 直接调用子实例 %8")
            .arg(QString::fromStdString(unit.name), designUnitKindText(unit.kind),
                 QFileInfo(file).fileName())
            .arg(unit.location.line)
            .arg(static_cast<qulonglong>(unit.ports.size()))
            .arg(static_cast<qulonglong>(unit.clocks.size()))
            .arg(static_cast<qulonglong>(unit.resets.size()))
            .arg(static_cast<qulonglong>(unit.instances.size())));
        std::set<std::string> stack{toLowerAscii(unit.name)};
        populateUnitChildren(populateUnitChildren, item, unit, stack, 0);
        if (expand && item->childCount() > 0) item->setExpanded(true);
    };

    for (const auto* unit : hierarchyTops) {
        addTopNode(root, *unit, true);
    }
    if (hierarchyTops.empty()) {
        for (const auto* unit : standaloneTops) addTopNode(root, *unit, false);
    } else if (!standaloneTops.empty()) {
        auto* group = new QTreeWidgetItem(root, {
            tr("独立模块"),
            tr("%1 个").arg(static_cast<qulonglong>(standaloneTops.size())), {}});
        group->setForeground(0, mutedCol);
        group->setForeground(1, mutedCol);
        group->setToolTip(0, tr("未被其他模块调用且未调用子模块的独立设计单元"));
        for (const auto* unit : standaloneTops) {
            placedUnits.insert(unit);
            const auto file = displayPath(unit->location.file);
            auto* item = new QTreeWidgetItem(group, {
                QString::fromStdString(unit->name),
                shortKindTag(unit->kind),
                tr("%1:%2").arg(QFileInfo(file).fileName()).arg(unit->location.line)});
            item->setForeground(1, mutedCol);
            item->setForeground(2, mutedCol);
            item->setData(0, FilePathRole, file);
            item->setData(0, LineRole, static_cast<qulonglong>(unit->location.line));
            item->setToolTip(0, tr("独立模块：%1（%2）\n源文件：%3:%4")
                .arg(QString::fromStdString(unit->name), designUnitKindText(unit->kind),
                     QFileInfo(file).fileName()).arg(unit->location.line));
        }
        group->setExpanded(false);
    }

    // Fallback for any disconnected cyclic modules not reachable from a top-level root.
    std::vector<const parser::DesignUnitInfo*> unplaced;
    for (const auto& unit : lastResult_->structure) {
        if (!placedUnits.contains(&unit)) unplaced.push_back(&unit);
    }
    if (!unplaced.empty()) {
        auto* otherGroup = new QTreeWidgetItem(root, {
            tr("其他模块"),
            tr("%1 个").arg(static_cast<qulonglong>(unplaced.size())), {}});
        otherGroup->setForeground(0, mutedCol);
        otherGroup->setForeground(1, mutedCol);
        for (const auto* unit : unplaced) {
            const auto file = displayPath(unit->location.file);
            auto* item = new QTreeWidgetItem(otherGroup, {
                QString::fromStdString(unit->name),
                shortKindTag(unit->kind),
                tr("%1:%2").arg(QFileInfo(file).fileName()).arg(unit->location.line)});
            item->setForeground(1, mutedCol);
            item->setForeground(2, mutedCol);
            item->setData(0, FilePathRole, file);
            item->setData(0, LineRole, static_cast<qulonglong>(unit->location.line));
            std::set<std::string> stack{toLowerAscii(unit->name)};
            populateUnitChildren(populateUnitChildren, item, *unit, stack, 1);
        }
    }
    projectTree_->setColumnWidth(0, 158);
    projectTree_->setColumnWidth(1, 68);
    projectTree_->setColumnWidth(2, 130);

    const QSignalBlocker problemSignals(problemsTable_);
    problemsTable_->setSortingEnabled(false);
    problemsTable_->setRowCount(static_cast<int>(lastResult_->violations.size()));
    std::size_t criticalCount = 0;
    std::size_t errorCount = 0;
    std::size_t warningCount = 0;
    std::size_t infoCount = 0;
    for (std::size_t index = 0; index < lastResult_->violations.size(); ++index) {
        const auto& violation = lastResult_->violations[index];
        switch (violation.severity) {
        case analysis::Severity::Critical: ++criticalCount; break;
        case analysis::Severity::Error: ++errorCount; break;
        case analysis::Severity::Warning: ++warningCount; break;
        case analysis::Severity::Suggestion:
        case analysis::Severity::Info: ++infoCount; break;
        }
        const int row = static_cast<int>(index);
        auto* severity = new SeverityItem(severityText(violation.severity),violation.severity);
        severity->setFlags(Qt::ItemIsEnabled|Qt::ItemIsSelectable|Qt::ItemIsUserCheckable);
        severity->setCheckState(Qt::Unchecked);
        severity->setForeground(QBrush(severityColor(violation.severity)));
        severity->setData(ViolationIndexRole, static_cast<qulonglong>(index));
        problemsTable_->setItem(row, 0, severity);
        problemsTable_->setItem(row, 1, new QTableWidgetItem(QString::fromStdString(
            analysis::standardRuleDisplayId(violation.ruleId))));
        problemsTable_->setItem(row, 2, new QTableWidgetItem(chineseRuleSummary(violation.ruleId)));
        QString context;
        if (violation.module) context = QString::fromStdString(*violation.module);
        if (violation.signal) {
            if (!context.isEmpty()) context += " / ";
            context += QString::fromStdString(*violation.signal);
        }
        problemsTable_->setItem(row, 3, new QTableWidgetItem(context));
        const auto path = displayPath(violation.file);
        problemsTable_->setItem(row, 4, new QTableWidgetItem(QDir(projectPath_).relativeFilePath(path)));
        auto* line = new QTableWidgetItem;
        line->setData(Qt::DisplayRole, static_cast<qulonglong>(violation.line));
        problemsTable_->setItem(row, 5, line);
        for (int column = 0; column < 6; ++column) {
            auto* cell = problemsTable_->item(row, column);
            cell->setToolTip(column == 4 ? path : cell->text());
        }
    }
    problemsTable_->setSortingEnabled(true);
    problemsTable_->sortItems(0,Qt::AscendingOrder);
    updateCheckedProblems();
    const bool verilogProfile=lastResult_->standardId=="GJB10157-2021";
    filterButtons_[2]->setVisible(!verilogProfile);
    if(verilogProfile&&severityFilter_==2){severityFilter_=0;filterButtons_[0]->setChecked(true);}
    const std::array labels{tr("全部"),tr("错误"),tr("警告"),verilogProfile?tr("建议"):tr("建议 / 提示")};
    const std::array totals{lastResult_->violations.size(),criticalCount+errorCount,warningCount,infoCount};
    for(int i=0;i<4;++i)filterButtons_[i]->setText(tr("%1 %2").arg(labels[i]).arg(totals[i]));
    filterProblems();applyAppearance(appearanceMode_);
    if(sourceTabs_->count()>0&&pages_->currentIndex()==0)loadSourceLocation(sourceTabs_->tabData(0).toString(),1);
    QString standardStatus;
    if (!lastResult_->standardId.empty()) {
        std::size_t autoClean = 0, violated = 0, project = 0, incompleteRules = 0;
        for (const auto& assessment : lastResult_->standardAssessments) {
            if (assessment.incomplete) ++incompleteRules;
            switch (assessment.state) {
            case analysis::StandardRuleState::Violated: ++violated; break;
            case analysis::StandardRuleState::ProjectContextRequired: ++project; break;
            case analysis::StandardRuleState::Passed:
            case analysis::StandardRuleState::ManualReviewRequired:
                if (!assessment.incomplete) ++autoClean;
                break;
            }
        }
        standardStatus = tr("；规则评估 %1 条（已自动扫描未检出违规 %2、违反 %3、工程上下文复核 %4%5；未检出不代表人工终审免责）")
            .arg(lastResult_->standardAssessments.size()).arg(autoClean).arg(violated).arg(project)
            .arg(incompleteRules > 0 ? tr("、检查未完成 %1").arg(incompleteRules) : QString());
        if (lastResult_->yosysBackendExecuted) {
            standardStatus += tr(" · RTLIL 细化校验已启用");
        } else if (lastResult_->yosysBackendRequested && lastResult_->yosysBackendState == "failed") {
            standardStatus += tr(" · RTLIL 细化校验未完成（已降级）");
        } else if (lastResult_->yosysBackendRequested && lastResult_->yosysBackendState == "skipped") {
            standardStatus += tr(" · RTLIL 细化校验已跳过");
        }
    }
    statusBar()->showMessage(tr("已分析 %1 个文件 — %2 个设计单元，%3 个问题（严重：%4 错误：%5 警告：%6 提示：%7），已豁免 %8，基线命中 %9%10")
        .arg(lastResult_->filesAnalyzed).arg(lastResult_->designUnits)
        .arg(lastResult_->violations.size()).arg(criticalCount).arg(errorCount)
        .arg(warningCount).arg(infoCount)
        .arg(lastResult_->suppressedViolations + lastResult_->waivedViolations.size())
        .arg(lastResult_->baselinedViolations).arg(standardStatus));
    populateV3Docks();
}

void MainWindow::selectRightFsm(int index) {
    if (!lastResult_ || !rightFsmCanvas_ || !rightFsmSummary_) return;
    if (index < 0 || index >= static_cast<int>(lastResult_->fsmDiagrams.size())) {
        rightFsmCanvas_->setFsm(nullptr);
        rightFsmSummary_->setText(tr("当前工程未检出状态机"));
        return;
    }
    const auto& fsm = lastResult_->fsmDiagrams[static_cast<std::size_t>(index)];
    rightFsmCanvas_->setFsm(&fsm);
    std::size_t maxHamming = 0;
    for (const auto& edge : fsm.transitions) {
        maxHamming = std::max(maxHamming, edge.hammingDistance);
    }
    const QString initStr = fsm.initialStates.empty()
        ? tr("未指定")
        : QString::fromStdString(fsm.initialStates.front());
    const QString riskStr = (!fsm.deadlockStates.empty() || !fsm.unreachableStates.empty())
        ? tr(" · 死锁 %1 / 不可达 %2").arg(fsm.deadlockStates.size()).arg(fsm.unreachableStates.size())
        : tr(" · 无死锁/不可达");
    rightFsmSummary_->setText(
        tr("状态 %1 · 转移 %2 · 初始 %3%4%5")
            .arg(fsm.states.size())
            .arg(fsm.transitions.size())
            .arg(initStr)
            .arg(riskStr)
            .arg(maxHamming > 0 ? tr(" · 最大位翻 %1b").arg(maxHamming) : QString()));
}

void MainWindow::populateV3Docks() {
    if (!lastResult_) return;

    // 1. Project Explorer (2-column Item | Details matching reference image)
    if (projectExplorerTree_) {
        projectExplorerTree_->clear();
        const QString projLabel = projectPath_.isEmpty() ? tr("当前工程") : QFileInfo(projectPath_).fileName();
        auto* root = new QTreeWidgetItem(projectExplorerTree_, {projLabel, projectPath_});
        QFont bf = root->font(0);
        bf.setBold(true);
        root->setFont(0, bf);

        new QTreeWidgetItem(root, {tr("规则标准"),
            QString::fromStdString(lastResult_->standardId.empty() ? "Generic RTL" : lastResult_->standardId)});

        auto* srcGroup = new QTreeWidgetItem(root, {tr("源文件"),
            tr("%1 个文件").arg(lastResult_->lineStatistics.files.size())});
        for (const auto& f : lastResult_->lineStatistics.files) {
            const QString fp = displayPath(f.file);
            const auto langName = analysis::lineStatisticsLanguageName(f.language);
            auto* item = new QTreeWidgetItem(srcGroup, {QFileInfo(fp).fileName(),
                tr("%1 行 (%2)").arg(f.lines.total).arg(QString::fromUtf8(langName.data(), static_cast<int>(langName.size())))});
            item->setData(0, FilePathRole, fp);
            item->setData(0, LineRole, 1);
            item->setToolTip(0, fp);
            item->setToolTip(1, fp);
        }

        auto* modGroup = new QTreeWidgetItem(root, {tr("模块清单"),
            tr("%1 个单元").arg(lastResult_->structure.size())});
        for (const auto& unit : lastResult_->structure) {
            const QString fp = displayPath(unit.location.file);
            auto* item = new QTreeWidgetItem(modGroup, {QString::fromStdString(unit.name),
                designUnitKindText(unit.kind)});
            item->setData(0, FilePathRole, fp);
            item->setData(0, LineRole, static_cast<int>(unit.location.line));
            item->setToolTip(0, tr("%1:%2").arg(fp).arg(unit.location.line));
        }

        if (!lastResult_->resolvedIncludes.empty()) {
            auto* incGroup = new QTreeWidgetItem(root, {tr("解析头文件"),
                tr("%1 个依赖").arg(lastResult_->resolvedIncludes.size())});
            for (const auto& inc : lastResult_->resolvedIncludes) {
                const QString ip = displayPath(inc);
                auto* item = new QTreeWidgetItem(incGroup, {QFileInfo(ip).fileName(), ip});
                item->setData(0, FilePathRole, ip);
                item->setData(0, LineRole, 1);
            }
        }
        root->setExpanded(true);
        srcGroup->setExpanded(true);
        modGroup->setExpanded(true);
    }

    // 2. Right Dock Tab 0: Live Vector FSM Schematic
    if (rightFsmSelector_) {
        const QSignalBlocker blk(rightFsmSelector_);
        rightFsmSelector_->clear();
        for (const auto& fsm : lastResult_->fsmDiagrams) {
            rightFsmSelector_->addItem(tr("%1 :: %2 (%3 状态)")
                .arg(QString::fromStdString(fsm.moduleName),
                     QString::fromStdString(fsm.stateSignal))
                .arg(fsm.states.size()));
        }
        if (!lastResult_->fsmDiagrams.empty()) {
            rightFsmSelector_->setCurrentIndex(0);
            selectRightFsm(0);
        } else {
            selectRightFsm(-1);
        }
    }

    // 3. Right Dock Tab 1: Clock & Reset Topology
    if (rightClockTable_) {
        rightClockTable_->setRowCount(0);
        for (const auto& unit : lastResult_->structure) {
            for (const auto& clk : unit.clocks) {
                const int r = rightClockTable_->rowCount();
                rightClockTable_->insertRow(r);
                auto* mItem = new QTableWidgetItem(QString::fromStdString(unit.name));
                mItem->setData(FilePathRole, displayPath(clk.location.file));
                mItem->setData(LineRole, static_cast<int>(clk.location.line));
                rightClockTable_->setItem(r, 0, mItem);
                rightClockTable_->setItem(r, 1, new QTableWidgetItem(QString::fromStdString(clk.signal)));
                rightClockTable_->setItem(r, 2, new QTableWidgetItem(tr("时钟")));
                rightClockTable_->setItem(r, 3, new QTableWidgetItem(clk.risingEdge ? tr("上升沿") : tr("下降沿")));
            }
            for (const auto& rst : unit.resets) {
                const int r = rightClockTable_->rowCount();
                rightClockTable_->insertRow(r);
                auto* mItem = new QTableWidgetItem(QString::fromStdString(unit.name));
                mItem->setData(FilePathRole, displayPath(rst.location.file));
                mItem->setData(LineRole, static_cast<int>(rst.location.line));
                rightClockTable_->setItem(r, 0, mItem);
                rightClockTable_->setItem(r, 1, new QTableWidgetItem(QString::fromStdString(rst.signal)));
                rightClockTable_->setItem(r, 2, new QTableWidgetItem(rst.asynchronous ? tr("异步复位") : tr("同步复位")));
                rightClockTable_->setItem(r, 3, new QTableWidgetItem(rst.activeHigh ? tr("高有效") : tr("低有效")));
            }
        }
        rightClockTable_->resizeColumnsToContents();
    }

    // 4. Right Dock Tab 2: Module Complexity
    if (rightComplexityTable_) {
        rightComplexityTable_->setRowCount(0);
        for (const auto& unit : lastResult_->structure) {
            const int r = rightComplexityTable_->rowCount();
            rightComplexityTable_->insertRow(r);
            rightComplexityTable_->setItem(r, 0, new QTableWidgetItem(QString::fromStdString(unit.name)));
            rightComplexityTable_->setItem(r, 1, new QTableWidgetItem(QString::number(unit.lineCount)));
            rightComplexityTable_->setItem(r, 2, new QTableWidgetItem(QString::number(unit.instances.size())));
            rightComplexityTable_->setItem(r, 3, new QTableWidgetItem(
                tr("%1 过程 / %2 时钟").arg(unit.sequentialProcesses.size()).arg(unit.clocks.size())));
        }
        rightComplexityTable_->resizeColumnsToContents();
    }

    // 5. Bottom Dock Page 2: Messages & Phase Timings Log
    if (messagesLog_) {
        const auto& tm = lastResult_->timings;
        messagesLog_->appendPlainText(
            tr("[分析完成] 文件 %1 · 单元 %2 · 违规 %3 · 豁免 %4 | 耗时: 总计 %5 ms (预处理 %6 ms / 解析 %7 ms / 规则 %8 ms / RTLIL %9 ms)")
                .arg(lastResult_->filesAnalyzed)
                .arg(lastResult_->designUnits)
                .arg(lastResult_->violations.size())
                .arg(lastResult_->waivedViolations.size())
                .arg(tm.totalMs, 0, 'f', 1)
                .arg(tm.preprocessMs, 0, 'f', 1)
                .arg(tm.parseAndFileRulesMs, 0, 'f', 1)
                .arg(tm.standardRulesMs, 0, 'f', 1)
                .arg(tm.yosysMs, 0, 'f', 1));
        if (!lastResult_->yosysBackendStatus.empty()) {
            const QString tag = (lastResult_->yosysBackendRequested && !lastResult_->yosysBackendExecuted &&
                                 lastResult_->yosysBackendState == "failed")
                ? tr("[RTLIL 未完成] %1")
                : tr("[RTLIL] %1");
            messagesLog_->appendPlainText(tag.arg(QString::fromStdString(lastResult_->yosysBackendStatus)));
        }
        for (const auto& assessment : lastResult_->standardAssessments) {
            if (!assessment.incomplete) continue;
            messagesLog_->appendPlainText(tr("[检查未完成] %1 (%2)：%3")
                .arg(QString::fromStdString(analysis::standardRuleDisplayId(assessment.clauseId)))
                .arg(QString::fromStdString(assessment.incompleteReasonCode))
                .arg(QString::fromStdString(assessment.incompleteDetail)));
        }
        for (const auto& err : lastResult_->errors) {
            messagesLog_->appendPlainText(tr("[错误] %1").arg(QString::fromStdString(err)));
        }
    }

    // 6. Bottom Dock Page 3: Inline Waivers Table
    if (waiversTable_) {
        waiversTable_->setRowCount(static_cast<int>(lastResult_->waivedViolations.size()));
        for (int i = 0; i < static_cast<int>(lastResult_->waivedViolations.size()); ++i) {
            const auto& w = lastResult_->waivedViolations[static_cast<std::size_t>(i)];
            waiversTable_->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(
                analysis::standardRuleDisplayId(w.violation.ruleId))));
            waiversTable_->setItem(i, 1, new QTableWidgetItem(tr("%1:%2")
                .arg(displayPath(w.violation.file.filename())).arg(w.violation.line)));
            waiversTable_->setItem(i, 2, new QTableWidgetItem(QString::fromStdString(w.violation.message)));
            waiversTable_->setItem(i, 3, new QTableWidgetItem(QString::fromStdString(w.waiver.reason)));
            waiversTable_->setItem(i, 4, new QTableWidgetItem(tr("%1 / %2")
                .arg(QString::fromStdString(w.waiver.author), QString::fromStdString(w.waiver.approver))));
            waiversTable_->setItem(i, 5, new QTableWidgetItem(QString::fromStdString(w.waiver.createdAt)));
        }
        waiversTable_->resizeColumnsToContents();
    }

    // 7. Bottom Status Bar Right Badge (driven solely by unified AnalysisCompleteness!)
    updateCompletenessIndicator();
}

void MainWindow::showRuleTreeDialog() {
    if (analysisRunning_) return;
    const auto stdId = standardSelector_->currentData().toString();
    const auto currentDisabled = splitListField(projectOverrides_.disabledRules, true);
    RuleTreeDialog dialog(stdId, currentDisabled, projectOverrides_.mandatoryOnly,
                          projectOverrides_.severityOverrides, this);
    if (dialog.exec() != QDialog::Accepted) return;
    projectOverrides_.disabledRules = dialog.disabledRules().join(QStringLiteral(", "));
    projectOverrides_.mandatoryOnly = dialog.mandatoryOnly();
    projectOverrides_.severityOverrides = dialog.severityOverrides();
    if (!projectPath_.isEmpty()) runAnalysis();
}

void MainWindow::showDesignInsights() {
    if (!lastResult_) return;
    if (auto* existing = findChild<QDialog*>("designInsightsDialog")) {
        existing->raise();
        existing->activateWindow();
        return;
    }
    const bool dark = palette().color(QPalette::Window).lightness() < 128;
    auto* dialog = new DesignInsightsDialog(*lastResult_, dark,
        [this](const QString& file, int line) {
            if (!file.isEmpty()) loadSourceLocation(file, line);
        }, this);
    dialog->show();
    applyNativeWindowTheme(dialog, palette().color(QPalette::Window).lightness() < 128);
}

void MainWindow::showAutoFixDialog() {
    if (!canAutoFixCurrentResult()) {
        if (lastResult_ && !lastResult_->completeness.complete) {
            QMessageBox::warning(this, tr("禁止自动修复"),
                tr("当前分析状态为 %1（未完整完成），为保护源码安全已禁用自动修复。")
                    .arg(QString::fromUtf8(analysis::completenessStatusName(lastResult_->completeness.status).data())));
        }
        return;
    }
    auto plan = analysis::buildAutoFixPlan(*lastResult_);
    const bool dark = palette().color(QPalette::Window).lightness() < 128;
    AutoFixDialog dialog(std::move(plan), dark, this);
    if (dialog.exec() == QDialog::Accepted && dialog.applied()) {
        loadedSourcePath_.clear();
        statusBar()->showMessage(tr("已应用安全自动修复，正在重新分析…"), 4000);
        runAnalysis();
    }
}

void MainWindow::importEdaProject() {
    if (analysisRunning_) return;
    auto* dialog = new QFileDialog(this, tr("导入 EDA 工程 (.xpr / .qsf / .prj)"),
        projectPath_.isEmpty() ? QDir::homePath() : projectPath_);
    dialog->setObjectName("edaProjectDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setOption(QFileDialog::DontUseNativeDialog);
    for (auto* model : dialog->findChildren<QFileSystemModel*>()) {
        model->setOption(QFileSystemModel::DontWatchForChanges, true);
    }
    dialog->setFileMode(QFileDialog::ExistingFile);
    dialog->setNameFilters({tr("EDA 工程 (*.xpr *.qsf *.prj)"),
                            tr("Vivado 工程 (*.xpr)"),
                            tr("Quartus 工程 (*.qsf)"),
                            tr("Libero / Synplify 工程 (*.prj)")});
    connect(dialog, &QFileDialog::accepted, this, [this, dialog] {
        const auto files = dialog->selectedFiles();
        if (files.isEmpty()) return;
        const auto imported = project::importEdaProject(filesystemPath(files.first()));
        if (!imported.errors.empty()) {
            QStringList errs;
            for (const auto& e : imported.errors) errs.push_back(QString::fromStdString(e));
            QMessageBox::warning(this, tr("导入 EDA 工程失败"), errs.join('\n'));
            return;
        }
        QStringList hdlList;
        bool allVhdl = !imported.hdlFiles.empty();
        for (const auto& f : imported.hdlFiles) {
            if (analysis::Analyzer::languageFromPath(f) != core::HdlLanguage::Vhdl) allVhdl = false;
            hdlList.push_back(displayPath(f));
        }
        QStringList cList, incList, defList;
        for (const auto& c : imported.constraintFiles) cList.push_back(displayPath(c));
        for (const auto& inc : imported.includeDirectories) incList.push_back(displayPath(inc));
        for (const auto& d : imported.defines) defList.push_back(QString::fromStdString(d));
        projectOverrides_.constraintFiles = cList.join(QStringLiteral("; "));
        projectOverrides_.includeDirs = incList.join(QStringLiteral("; "));
        projectOverrides_.defines = defList.join(QStringLiteral(", "));
        if (imported.topModule) projectOverrides_.topModule = QString::fromStdString(*imported.topModule);
        if (imported.inferredTechnology != analysis::FpgaTechnology::Unspecified) {
            projectOverrides_.fpgaTechnology = imported.inferredTechnology;
        }
        if (allVhdl) {
            const QSignalBlocker block(standardSelector_);
            standardSelector_->setCurrentIndex(1);
        }
        if (!hdlList.isEmpty()) {
            openSourceFiles(hdlList);
        } else {
            QMessageBox::information(this, tr("导入完成"),
                tr("已导入工程配置（%1 个约束文件），但未解析到 HDL 源文件。").arg(cList.size()));
        }
    });
    dialog->open();
    applyNativeWindowTheme(dialog, palette().color(QPalette::Window).lightness() < 128);
}

void MainWindow::showProblemContextMenu(const QPoint& pos) {
    if (!lastResult_) return;
    const auto idx = problemsTable_->indexAt(pos);
    if (!idx.isValid()) return;
    const int row = idx.row();
    QMenu menu(this);
    polishRoundedMenuPopup(&menu);
    auto* jumpAct = menu.addAction(tr("跳转到源码位置"));
    auto* copyAct = menu.addAction(tr("复制问题详情到剪贴板"));
    auto* waiveAct = menu.addAction(tr("添加结构化豁免（记录理由与审批人）…"));
    auto* chosen = menu.exec(problemsTable_->viewport()->mapToGlobal(pos));
    if (chosen == jumpAct) showViolation(row);
    else if (chosen == copyAct) {
        if (const auto* cell = problemsTable_->item(row, 0)) {
            const auto vIdx = cell->data(ViolationIndexRole).toULongLong();
            if (vIdx < lastResult_->violations.size()) {
                const auto& v = lastResult_->violations[vIdx];
                const auto text = tr("[%1] %2:%3 — %4\n修改建议：%5")
                    .arg(QString::fromStdString(analysis::standardRuleDisplayId(v.ruleId)),
                         displayPath(v.file)).arg(v.line)
                    .arg(QString::fromStdString(v.message),
                         QString::fromStdString(v.recommendation));
                if (auto* cb = QGuiApplication::clipboard()) cb->setText(text);
                statusBar()->showMessage(tr("已复制问题详情到剪贴板"), 3000);
            }
        }
    }
    else if (chosen == waiveAct) addStructuredWaiverForRow(row);
}

void MainWindow::addStructuredWaiverForRow(int row) {
    if (!lastResult_ || row < 0 || row >= problemsTable_->rowCount()) return;
    const auto* item = problemsTable_->item(row, 0);
    if (!item) return;
    const auto vIdx = item->data(ViolationIndexRole).toULongLong();
    if (vIdx >= lastResult_->violations.size()) return;
    const auto& violation = lastResult_->violations[vIdx];

    WaiverDialog dialog(violation, this);
    if (dialog.exec() != QDialog::Accepted) return;
    const auto created = dialog.waiver();
    if (!created) return;

    const auto root = filesystemPath(projectPath_);
    const auto waiverFile = projectOverrides_.waiversPath.trimmed().isEmpty()
        ? (root / ".fpga-waivers.json")
        : filesystemPath(projectOverrides_.waiversPath.trimmed());
    std::vector<analysis::StructuredWaiver> allWaivers;
    std::error_code ec;
    if (std::filesystem::is_regular_file(waiverFile, ec)) {
        auto existing = analysis::loadWaiverFile(waiverFile);
        allWaivers = std::move(existing.waivers);
    }
    allWaivers.push_back(*created);
    std::string saveErr;
    if (!analysis::saveWaiverFile(waiverFile, allWaivers, &saveErr)) {
        QMessageBox::critical(this, tr("保存豁免失败"), QString::fromStdString(saveErr));
        return;
    }
    projectOverrides_.waiversPath = displayPath(waiverFile);
    statusBar()->showMessage(tr("已写入豁免记录至 %1，正在重新分析…").arg(displayPath(waiverFile)), 4000);
    runAnalysis();
}

void MainWindow::showWaivedListDialog() {
    if (!lastResult_) return;
    auto* dialog = new QDialog(this);
    dialog->setObjectName("waivedListDialog");
    dialog->setWindowTitle(tr("结构化豁免项及审批理由清单 (%1)").arg(lastResult_->waivedViolations.size()));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->resize(820, 440);
    auto* layout = new QVBoxLayout(dialog);
    auto* table = new QTableWidget(static_cast<int>(lastResult_->waivedViolations.size()), 6, dialog);
    table->setHorizontalHeaderLabels({tr("规则"), tr("位置"), tr("原问题描述"),
                                      tr("豁免理由"), tr("申请人 / 审批人"), tr("日期")});
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->verticalHeader()->hide();
    for (int i = 0; i < static_cast<int>(lastResult_->waivedViolations.size()); ++i) {
        const auto& w = lastResult_->waivedViolations[static_cast<std::size_t>(i)];
        table->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(
            analysis::standardRuleDisplayId(w.violation.ruleId))));
        table->setItem(i, 1, new QTableWidgetItem(tr("%1:%2")
            .arg(displayPath(w.violation.file.filename())).arg(w.violation.line)));
        table->setItem(i, 2, new QTableWidgetItem(QString::fromStdString(w.violation.message)));
        table->setItem(i, 3, new QTableWidgetItem(QString::fromStdString(w.waiver.reason)));
        table->setItem(i, 4, new QTableWidgetItem(tr("%1 / %2")
            .arg(QString::fromStdString(w.waiver.author), QString::fromStdString(w.waiver.approver))));
        table->setItem(i, 5, new QTableWidgetItem(QString::fromStdString(w.waiver.createdAt)));
    }
    table->horizontalHeader()->setStretchLastSection(true);
    table->resizeColumnsToContents();
    layout->addWidget(table, 1);
    auto* closeBtn = new QPushButton(tr("关闭"), dialog);
    connect(closeBtn, &QPushButton::clicked, dialog, &QDialog::accept);
    layout->addWidget(closeBtn, 0, Qt::AlignRight);
    dialog->show();
    applyNativeWindowTheme(dialog, palette().color(QPalette::Window).lightness() < 128);
}

void MainWindow::showCompareReportDialog() {
    if (!lastResult_) return;
    const auto path = QFileDialog::getOpenFileName(this, tr("选择历史 JSON 分析报告"),
        projectPath_.isEmpty() ? QDir::homePath() : projectPath_,
        tr("JSON 分析报告 (*.json);;所有文件 (*)"));
    if (path.isEmpty()) return;
    const auto prev = analysis::loadPreviousJsonReport(filesystemPath(path));
    if (!prev.errors.empty()) {
        QStringList errs;
        for (const auto& e : prev.errors) errs.push_back(QString::fromStdString(e));
        QMessageBox::warning(this, tr("无法读取历史报告"), errs.join('\n'));
        return;
    }
    const auto cmp = analysis::compareWithPreviousReport(
        *lastResult_, prev.violations, filesystemPath(path),
        prev.projectRoot, prev.completenessStatus, prev.reportContradictory);
    auto* dlg = new ReportCompareDialog(cmp,
        [this](const QString& file, int line) {
            if (!file.isEmpty()) loadSourceLocation(file, line);
        }, this);
    dlg->show();
}

void MainWindow::showViolation(int row) {
    if (!lastResult_ || row < 0) return;
    const auto* item = problemsTable_->item(row, 0);
    if (!item) return;
    const auto index = item->data(ViolationIndexRole).toULongLong();
    if (index >= lastResult_->violations.size()) return;
    const auto& violation = lastResult_->violations[index];
    const auto recommendation = violation.recommendation.empty()
        ? tr("请根据规则要求检查并修正相关 HDL 代码；如果该结构属于明确的设计意图，可在评审后添加局部规则豁免。")
        : QString::fromStdString(violation.recommendation);
    QString contextLine;
    if (violation.module || violation.signal) {
        QStringList parts;
        if (violation.module) parts.push_back(tr("设计单元：%1").arg(QString::fromStdString(*violation.module)));
        if (violation.signal) parts.push_back(tr("信号：%1").arg(QString::fromStdString(*violation.signal)));
        contextLine = QStringLiteral("\n\n上下文\n") + parts.join(QStringLiteral(" · "));
    }
    QString exampleBlock;
    const auto factLayer = analysis::standardRuleFactLayer(violation.ruleId);
    const auto [badCode, goodCode] = analysis::findStandardRuleCodeSnippets(violation.ruleId);
    if (!badCode.empty() && !goodCode.empty()) {
        exampleBlock = tr("\n\n正反例参考（检测层次：%1）\n[违规示例]\n%2\n\n[合规示例]\n%3")
            .arg(QString::fromUtf8(factLayer.data(), static_cast<int>(factLayer.size())))
            .arg(QString::fromUtf8(badCode.data(), static_cast<int>(badCode.size())))
            .arg(QString::fromUtf8(goodCode.data(), static_cast<int>(goodCode.size())));
    }
    violationDetails_->setPlainText(
        tr("%1［%2］\n\n%8\n\n分析依据（%10）\n%3\n\n修改建议\n%4%9%11\n\n位置\n%5:%6:%7")
            .arg(QString::fromStdString(analysis::standardRuleDisplayId(violation.ruleId)))
            .arg(severityText(violation.severity))
            .arg(chineseRuleSummary(violation.ruleId))
            .arg(recommendation)
            .arg(displayPath(violation.file))
            .arg(violation.line).arg(violation.column)
            .arg(QString::fromStdString(violation.message))
            .arg(contextLine)
            .arg(QString::fromUtf8(factLayer.data(), static_cast<int>(factLayer.size())))
            .arg(exampleBlock));
    if (!violation.file.empty()) {
        loadSourceLocation(displayPath(violation.file),
                           static_cast<int>(violation.line),
                           static_cast<int>(violation.column));
    }
}

void MainWindow::showFindDialog() {
    auto* existing = static_cast<RtlSearchDialog*>(findChild<QDialog*>("rtlSearchDialog"));
    QString initial;
    if (sourceEditor_) {
        const auto selected = sourceEditor_->textCursor().selectedText();
        if (!selected.isEmpty() && !selected.contains(QChar(0x2029)) && selected.size() <= 120) {
            initial = selected;
        }
    }
    if (existing) {
        if (!initial.isEmpty()) existing->setInitialQuery(initial);
        else existing->focusQueryInput();
        existing->show();
        existing->raise();
        existing->activateWindow();
        return;
    }

    auto readSourceText = [this](const QString& filePath) -> QString {
        if (filePath == loadedSourcePath_ && sourceEditor_) {
            return sourceEditor_->toPlainText();
        }
        if (lastResult_) {
            const auto target = filesystemPath(filePath).lexically_normal();
            for (const auto& snapshot : lastResult_->sourceSnapshots) {
                if (snapshot.path().lexically_normal() == target) {
                    const auto decoded = report::decodeSourceWithEncoding(
                        snapshot.content(), sourceEncoding_.toStdString());
                    return QString::fromUtf8(decoded.data(), static_cast<int>(decoded.size()));
                }
            }
        }
        QFile f(filePath);
        if (!f.open(QIODevice::ReadOnly)) return {};
        const auto bytes = f.readAll();
        const auto decoded = report::decodeSourceWithEncoding(
            std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())),
            sourceEncoding_.toStdString());
        return QString::fromUtf8(decoded.data(), static_cast<int>(decoded.size()));
    };

    auto scanTextMatches = [](const QString& filePath, const QString& text, const QString& query,
                              bool wholeWord, bool matchCase) -> QList<RtlSearchHit> {
        QList<RtlSearchHit> hits;
        if (query.isEmpty() || text.isEmpty()) return hits;
        const auto isWordChar = [](QChar ch) {
            return ch.isLetterOrNumber() || ch == QLatin1Char('_');
        };
        const Qt::CaseSensitivity cs = matchCase ? Qt::CaseSensitive : Qt::CaseInsensitive;
        const QString fileName = QFileInfo(filePath).fileName();
        const auto lines = text.split(QLatin1Char('\n'));
        int runningOffset = 0;
        for (int lineIdx = 0; lineIdx < lines.size(); ++lineIdx) {
            const QString& lineText = lines[lineIdx];
            int pos = 0;
            while (pos <= lineText.size() - query.size()) {
                const int found = lineText.indexOf(query, pos, cs);
                if (found < 0) break;
                bool ok = true;
                if (wholeWord) {
                    const bool leftOk = found == 0 || !isWordChar(lineText.at(found - 1));
                    const int after = found + query.size();
                    const bool rightOk = after >= lineText.size() || !isWordChar(lineText.at(after));
                    ok = leftOk && rightOk;
                }
                if (ok) {
                    RtlSearchHit hit;
                    hit.filePath = filePath;
                    hit.fileName = fileName;
                    hit.line = lineIdx + 1;
                    hit.column = found + 1;
                    hit.charOffset = runningOffset + found;
                    hit.length = static_cast<int>(query.size());
                    hit.lineText = lineText;
                    hits.push_back(std::move(hit));
                    if (hits.size() >= 5000) return hits;
                }
                pos = found + std::max<int>(1, static_cast<int>(query.size()));
            }
            runningOffset += static_cast<int>(lineText.size()) + 1;
        }
        return hits;
    };

    RtlSearchCallbacks cb;
    cb.findStep = [this](const QString& query, bool backward, bool wholeWord,
                         bool matchCase, bool wrap) -> std::pair<int, int> {
        if (!sourceEditor_ || query.isEmpty()) return {0, 0};
        QTextDocument* doc = sourceEditor_->document();
        QTextDocument::FindFlags baseFlags;
        if (matchCase) baseFlags |= QTextDocument::FindCaseSensitively;
        if (wholeWord) baseFlags |= QTextDocument::FindWholeWords;

        // Gather all match spans in document for accurate "i / total" display.
        QList<std::pair<int, int>> allMatches;
        QTextCursor scan(doc);
        while (true) {
            scan = doc->find(query, scan, baseFlags);
            if (scan.isNull()) break;
            allMatches.push_back({scan.selectionStart(), scan.selectionEnd()});
            if (allMatches.size() >= 5000) break;
        }
        if (allMatches.isEmpty()) {
            static_cast<SourceEditor*>(sourceEditor_)->setSearchHighlight(query, matchCase, wholeWord, -1, 0);
            return {0, 0};
        }

        QTextDocument::FindFlags stepFlags = baseFlags;
        if (backward) stepFlags |= QTextDocument::FindBackward;
        QTextCursor cur = sourceEditor_->textCursor();
        QTextCursor found = doc->find(query, cur, stepFlags);
        if (found.isNull() && wrap) {
            QTextCursor edge(doc);
            edge.movePosition(backward ? QTextCursor::End : QTextCursor::Start);
            found = doc->find(query, edge, stepFlags);
        }
        if (found.isNull()) {
            static_cast<SourceEditor*>(sourceEditor_)->setSearchHighlight(query, matchCase, wholeWord, -1, 0);
            return {0, static_cast<int>(allMatches.size())};
        }
        sourceEditor_->setTextCursor(found);
        sourceEditor_->centerCursor();
        const int matchStart = found.selectionStart();
        const int matchLen = found.selectionEnd() - found.selectionStart();
        static_cast<SourceEditor*>(sourceEditor_)->setSearchHighlight(
            query, matchCase, wholeWord, matchStart, matchLen);
        int ordinal = 1;
        for (int i = 0; i < allMatches.size(); ++i) {
            if (allMatches[i].first == matchStart) { ordinal = i + 1; break; }
        }
        return {ordinal, static_cast<int>(allMatches.size())};
    };

    cb.countCurrent = [this, scanTextMatches](const QString& query, bool wholeWord, bool matchCase) -> int {
        if (!sourceEditor_ || query.isEmpty()) return 0;
        return static_cast<int>(scanTextMatches(loadedSourcePath_, sourceEditor_->toPlainText(),
                                                query, wholeWord, matchCase).size());
    };

    cb.findInCurrent = [this, scanTextMatches](const QString& query, bool wholeWord, bool matchCase) {
        if (!sourceEditor_ || query.isEmpty()) return QList<RtlSearchHit>{};
        return scanTextMatches(loadedSourcePath_, sourceEditor_->toPlainText(), query, wholeWord, matchCase);
    };

    cb.findInOpenFiles = [this, readSourceText, scanTextMatches](const QString& query, bool wholeWord, bool matchCase) {
        QList<RtlSearchHit> out;
        if (query.isEmpty()) return out;
        QStringList files;
        if (sourceTabs_) {
            for (int i = 0; i < sourceTabs_->count(); ++i) {
                const auto p = sourceTabs_->tabData(i).toString();
                if (!p.isEmpty() && !files.contains(p)) files.push_back(p);
            }
        }
        if (files.isEmpty() && !loadedSourcePath_.isEmpty()) files.push_back(loadedSourcePath_);
        for (const auto& f : files) {
            out.append(scanTextMatches(f, readSourceText(f), query, wholeWord, matchCase));
            if (out.size() >= 5000) break;
        }
        return out;
    };

    cb.findInProject = [this, readSourceText, scanTextMatches](const QString& query, bool wholeWord, bool matchCase) {
        QList<RtlSearchHit> out;
        if (query.isEmpty()) return out;
        QStringList files;
        if (lastResult_) {
            for (const auto& f : lastResult_->lineStatistics.files) {
                const auto p = displayPath(f.file);
                if (!p.isEmpty() && !files.contains(p)) files.push_back(p);
            }
        }
        for (const auto& p : sourcePaths_) {
            if (!p.isEmpty() && !files.contains(p)) files.push_back(p);
        }
        if (files.isEmpty() && !loadedSourcePath_.isEmpty()) files.push_back(loadedSourcePath_);
        for (const auto& f : files) {
            out.append(scanTextMatches(f, readSourceText(f), query, wholeWord, matchCase));
            if (out.size() >= 5000) break;
        }
        return out;
    };

    cb.jumpToHit = [this](const RtlSearchHit& hit, const QString& query, bool wholeWord, bool matchCase) {
        if (!hit.filePath.isEmpty()) {
            loadSourceLocation(hit.filePath, hit.line);
        }
        if (!sourceEditor_) return;
        const auto block = sourceEditor_->document()->findBlockByLineNumber(std::max(0, hit.line - 1));
        if (block.isValid()) {
            const int start = block.position() + std::max(0, hit.column - 1);
            const int len = std::max(0, hit.length);
            QTextCursor cursor(sourceEditor_->document());
            cursor.setPosition(start);
            cursor.setPosition(start + len, QTextCursor::KeepAnchor);
            sourceEditor_->setTextCursor(cursor);
            sourceEditor_->centerCursor();
            static_cast<SourceEditor*>(sourceEditor_)->setSearchHighlight(
                query, matchCase, wholeWord, start, len);
        }
    };

    cb.liveHighlight = [this](const QString& query, bool wholeWord, bool matchCase) {
        if (!sourceEditor_) return;
        if (query.isEmpty()) {
            static_cast<SourceEditor*>(sourceEditor_)->clearSearchHighlight();
        } else {
            static_cast<SourceEditor*>(sourceEditor_)->setSearchHighlight(
                query, matchCase, wholeWord, -1, 0);
        }
    };

    cb.onClosed = [this] {
        if (sourceEditor_) {
            static_cast<SourceEditor*>(sourceEditor_)->clearSearchHighlight();
        }
    };

    auto* dialog = new RtlSearchDialog(std::move(cb), this);
    dialog->setInitialQuery(initial);
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void MainWindow::openTreeLocation(QTreeWidgetItem* item) {
    if (!item) return;
    const auto path = item->data(0, FilePathRole).toString();
    if (!path.isEmpty()) loadSourceLocation(path, item->data(0, LineRole).toInt());
}

void MainWindow::loadSourceLocation(const QString& path, int line, int column) {
    QString resolvedPath = path;
    if (!QFileInfo::exists(resolvedPath)) {
        QStringList bases = sourcePaths_;
        if (!projectPath_.isEmpty()) bases.push_back(projectPath_);
        for (const auto& base : bases) {
            const QFileInfo bi(base);
            const QDir baseDir = bi.isDir() ? QDir(bi.absoluteFilePath()) : bi.absoluteDir();
            const QString cand = baseDir.filePath(path);
            if (QFileInfo::exists(cand)) {
                resolvedPath = QFileInfo(cand).canonicalFilePath();
                break;
            }
        }
    }
    if (loadedSourcePath_ != resolvedPath) {
        std::optional<std::string> decoded;
        if (lastResult_) {
            const auto target = filesystemPath(resolvedPath).lexically_normal();
            for (const auto& snapshot : lastResult_->sourceSnapshots) {
                if (snapshot.path().lexically_normal() == target) {
                    decoded = report::decodeSourceWithEncoding(
                        snapshot.content(), sourceEncoding_.toStdString());
                    break;
                }
            }
        }
        if (!decoded) {
            QFile file(resolvedPath);
            if (!file.open(QIODevice::ReadOnly)) {
                statusBar()->showMessage(tr("无法打开源文件：%1").arg(resolvedPath), 5000);
                return;
            }
            const auto bytes = file.readAll();
            decoded = report::decodeSourceWithEncoding(
                std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())),
                sourceEncoding_.toStdString());
        }
        sourceEditor_->setPlainText(QString::fromUtf8(decoded->data(), static_cast<int>(decoded->size())));
        loadedSourcePath_ = resolvedPath;
    }
    // Refresh inline diagnostic markers (gutter dots + subtle row tints) for the active file
    {
        QMap<int, int> fileDiagnostics;
        if (lastResult_) {
            const auto target = filesystemPath(resolvedPath).lexically_normal();
            for (const auto& v : lastResult_->violations) {
                if (v.line == 0 || v.file.lexically_normal() != target) continue;
                const int rank = (v.severity == analysis::Severity::Critical || v.severity == analysis::Severity::Error) ? 1
                               : (v.severity == analysis::Severity::Warning) ? 2 : 3;
                const int lineNo = static_cast<int>(v.line);
                if (!fileDiagnostics.contains(lineNo) || rank < fileDiagnostics[lineNo]) {
                    fileDiagnostics[lineNo] = rank;
                }
            }
        }
        static_cast<SourceEditor*>(sourceEditor_)->setDiagnostics(fileDiagnostics);
    }
    {const QSignalBlocker block(sourceTabs_);for(int tab=0;tab<sourceTabs_->count();++tab)if(sourceTabs_->tabData(tab).toString()==resolvedPath){sourceTabs_->setCurrentIndex(tab);break;}}
    pages_->setCurrentIndex(0);
    sourceTitle_->setText(line > 0
        ? (column > 0
            ? tr("%1 · 第 %2 行 第 %3 列").arg(QFileInfo(resolvedPath).fileName()).arg(line).arg(column)
            : tr("%1 · 第 %2 行").arg(QFileInfo(resolvedPath).fileName()).arg(line))
        : tr("%1 · 行号待确认").arg(QFileInfo(resolvedPath).fileName()));
    sourceTitle_->setToolTip(resolvedPath);
    if (line <= 0) return;
    const auto block = sourceEditor_->document()->findBlockByLineNumber(std::max(0, line - 1));
    if (block.isValid()) {
        QTextCursor cursor(block);
        if (column > 1) {
            // Convert 1-based physical UTF-8 byte column to UTF-16 character offset within the line
            const QString lineText = block.text();
            const QByteArray utf8 = lineText.toUtf8();
            int prefixBytes = std::min(column - 1, static_cast<int>(utf8.size()));
            while (prefixBytes > 0 &&
                   (static_cast<unsigned char>(utf8.at(prefixBytes)) & 0xC0) == 0x80) {
                --prefixBytes;
            }
            const int utf16Offset = std::min(
                static_cast<int>(QString::fromUtf8(utf8.constData(), prefixBytes).size()),
                static_cast<int>(lineText.size()));
            cursor.setPosition(block.position() + utf16Offset);
        }
        sourceEditor_->setTextCursor(cursor);
        sourceEditor_->centerCursor();
        sourceEditor_->setFocus();
    }
}

void MainWindow::setSourceEncoding(const QString& encodingId) {
    const QString normalized = encodingId.isEmpty() ? QStringLiteral("auto") : encodingId;
    sourceEncoding_ = normalized;
    {
        auto settings = createAppSettings();
        settings->setValue(QStringLiteral("editor/encoding"), sourceEncoding_);
    }

    if (encodingGroup_) {
        bool matched = false;
        for (auto* act : encodingGroup_->actions()) {
            if (act->data().toString() == sourceEncoding_) {
                act->setChecked(true);
                matched = true;
                break;
            }
        }
        if (!matched && !encodingGroup_->actions().isEmpty()) {
            encodingGroup_->actions().first()->setChecked(true);
            sourceEncoding_ = QStringLiteral("auto");
        }
    }
    if (encodingButton_) {
        QString shortLabel = tr("自动");
        if (sourceEncoding_ == QStringLiteral("utf-8")) shortLabel = QStringLiteral("UTF-8");
        else if (sourceEncoding_ == QStringLiteral("utf-8-bom")) shortLabel = QStringLiteral("UTF-8-BOM");
        else if (sourceEncoding_ == QStringLiteral("gb18030")) shortLabel = QStringLiteral("GB18030");
        else if (sourceEncoding_ == QStringLiteral("utf-16le")) shortLabel = QStringLiteral("UTF-16 LE");
        else if (sourceEncoding_ == QStringLiteral("utf-16be")) shortLabel = QStringLiteral("UTF-16 BE");
        else if (sourceEncoding_ == QStringLiteral("latin1")) shortLabel = QStringLiteral("Latin-1");
        encodingButton_->setText(tr("编码: %1 ▾").arg(shortLabel));
    }

    // Re-decode and refresh currently open file in place, preserving cursor line
    if (!loadedSourcePath_.isEmpty() && sourceEditor_) {
        const int curLine = sourceEditor_->textCursor().blockNumber() + 1;
        const QString path = loadedSourcePath_;
        loadedSourcePath_.clear();
        loadSourceLocation(path, curLine);
        statusBar()->showMessage(tr("已切换源码预览编码为 %1").arg(sourceEncoding_.toUpper()), 3000);
    }
}

void MainWindow::applyEditorFont(const QString& family, int pointSize) {
    codeFontFamily_ = family;
    codeFontSize_ = std::clamp(pointSize, 9, 28);
    {
        auto settings = createAppSettings();
        settings->setValue(QStringLiteral("editor/fontFamily"), codeFontFamily_);
        settings->setValue(QStringLiteral("editor/fontPointSize"), codeFontSize_);
    }

    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    if (!codeFontFamily_.isEmpty()) {
        font.setFamily(codeFontFamily_);
    } else {
#ifdef _WIN32
        const QStringList installed = QFontDatabase::families();
        if (installed.contains(QStringLiteral("Cascadia Mono"), Qt::CaseInsensitive)) {
            font.setFamily(QStringLiteral("Cascadia Mono"));
        } else if (installed.contains(QStringLiteral("Consolas"), Qt::CaseInsensitive)) {
            font.setFamily(QStringLiteral("Consolas"));
        }
#endif
    }
    font.setPointSize(codeFontSize_);
    font.setStyleStrategy(QFont::PreferAntialias);
    font.setHintingPreference(QFont::PreferVerticalHinting);
    if (sourceEditor_) {
        static_cast<SourceEditor*>(sourceEditor_)->setEditorFont(font);
    }
    if (fontFamilyGroup_) {
        for (auto* act : fontFamilyGroup_->actions()) {
            act->setChecked(act->data().toString().compare(codeFontFamily_, Qt::CaseInsensitive) == 0);
        }
    }
    if (fontSizeGroup_) {
        for (auto* act : fontSizeGroup_->actions()) {
            act->setChecked(act->data().toInt() == codeFontSize_);
        }
    }
    if (fontButton_) {
        const QString labelFamily = codeFontFamily_.isEmpty() ? font.family() : codeFontFamily_;
        fontButton_->setText(tr("字体: %1 %2pt ▾").arg(labelFamily).arg(codeFontSize_));
    }
}

void MainWindow::chooseCustomEditorFont() {
    QFont current = sourceEditor_ ? sourceEditor_->font()
                                  : QFontDatabase::systemFont(QFontDatabase::FixedFont);
    bool ok = false;
    const QFont chosen = QFontDialog::getFont(&ok, current, this, tr("选择代码显示字体"));
    if (ok) {
        applyEditorFont(chosen.family(), chosen.pointSize() > 0 ? chosen.pointSize() : codeFontSize_);
    }
}

void MainWindow::updateCheckedProblems() {
    std::size_t count=0;
    for(int row=0;row<problemsTable_->rowCount();++row)if(const auto* item=problemsTable_->item(row,0);item&&item->checkState()==Qt::Checked)++count;
    const bool enabled=count>0&&canExportCurrentResult();
    if(exportDescriptionsAction_)exportDescriptionsAction_->setEnabled(enabled);
    if(auto* button=findChild<QPushButton*>("exportCheckedProblems")){button->setEnabled(enabled);button->setText(tr("导出勾选 (%1)").arg(count));button->setMinimumWidth(std::max(124,button->sizeHint().width()));}
}

void MainWindow::showExportResultDialog(bool success, const QString& format,
                                        const QString& targetPath, std::size_t itemCount,
                                        qint64 byteSize, const QString& errorDetail) {
    if (auto* prev = findChild<QDialog*>(QStringLiteral("exportResultDialog"))) {
        prev->close();
        prev->deleteLater();
    }
    const bool dark = palette().color(QPalette::Window).lightness() < 128;
    const bool isDocx = (format == QLatin1String("docx"));
    const QString typeLabel = isDocx
        ? tr("Word 问题描述单 (.docx)")
        : format == QLatin1String("html")
            ? tr("HTML 交互报告 (.html)")
            : format == QLatin1String("csv")
                ? tr("代码行数统计 (.csv)")
                : tr("SARIF 2.1.0 报告 (.sarif)");
    const QString titleText = isDocx
        ? (success ? tr("问题单导出成功") : tr("问题单导出失败"))
        : (success ? tr("报告导出成功") : tr("报告导出失败"));
    const QString subtitleText = success
        ? (isDocx
            ? tr("已将勾选的 %1 条问题导出为 Word 问题描述单，可直接打开审阅或归档。").arg(itemCount)
            : tr("分析报告已成功写入目标位置，可直接打开查看。"))
        : (isDocx
            ? tr("未能完成 Word 问题单导出，请确认目标文件未被 Word 占用且目录具备写入权限。")
            : tr("未能完成报告导出，请检查目标路径是否可写或文件是否被其他程序占用。"));

    auto formatBytes = [](qint64 n) -> QString {
        if (n < 1024) return QStringLiteral("%1 B").arg(n);
        if (n < 1024 * 1024) return QStringLiteral("%1 KB").arg(static_cast<double>(n) / 1024.0, 0, 'f', 1);
        return QStringLiteral("%1 MB").arg(static_cast<double>(n) / (1024.0 * 1024.0), 0, 'f', 2);
    };

    class StatusBadgeWidget final : public QWidget {
    public:
        StatusBadgeWidget(bool ok, bool isDark, QWidget* parent)
            : QWidget(parent), ok_(ok), dark_(isDark) {
            setFixedSize(38, 38);
        }
    protected:
        void paintEvent(QPaintEvent*) override {
            QPainter p(this);
            p.setRenderHint(QPainter::Antialiasing, true);
            const QColor bg = ok_
                ? QColor(dark_ ? "#163826" : "#E6F7EC")
                : QColor(dark_ ? "#3E1A1D" : "#FDECEC");
            const QColor fg = ok_
                ? QColor(dark_ ? "#34D399" : "#15803D")
                : QColor(dark_ ? "#F87171" : "#D92D20");
            p.setPen(QPen(fg.lighter(dark_ ? 105 : 135), 1.2));
            p.setBrush(bg);
            p.drawEllipse(QRectF(2.0, 2.0, 34.0, 34.0));
            QPen iconPen(fg, 2.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.setPen(iconPen);
            if (ok_) {
                p.drawLine(QPointF(12.0, 19.5), QPointF(17.0, 24.5));
                p.drawLine(QPointF(17.0, 24.5), QPointF(26.5, 13.5));
            } else {
                p.drawLine(QPointF(13.5, 13.5), QPointF(24.5, 24.5));
                p.drawLine(QPointF(24.5, 13.5), QPointF(13.5, 24.5));
            }
        }
    private:
        bool ok_;
        bool dark_;
    };

    auto* dlg = new QDialog(this, Qt::Dialog | Qt::WindowTitleHint | Qt::WindowCloseButtonHint);
    dlg->setObjectName(QStringLiteral("exportResultDialog"));
    dlg->setWindowTitle(titleText);
    dlg->setWindowModality(Qt::WindowModal);
    dlg->setAttribute(Qt::WA_DeleteOnClose, true);
    dlg->setMinimumWidth(476);
    dlg->setMaximumWidth(620);
    dlg->setStyleSheet(studioStyleSheet(dark));

    auto* root = new QVBoxLayout(dlg);
    root->setContentsMargins(18, 16, 18, 14);
    root->setSpacing(12);

    auto* headerRow = new QHBoxLayout;
    headerRow->setSpacing(12);
    auto* badge = new StatusBadgeWidget(success, dark, dlg);
    headerRow->addWidget(badge, 0, Qt::AlignTop);

    auto* titleCol = new QVBoxLayout;
    titleCol->setSpacing(3);
    auto* titleLbl = new QLabel(titleText, dlg);
    titleLbl->setObjectName(QStringLiteral("exportResultTitle"));
    titleLbl->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 600; color: %1; background: transparent;")
                                .arg(dark ? "#F2F4F8" : "#1D1D1F"));
    auto* subLbl = new QLabel(subtitleText, dlg);
    subLbl->setObjectName(QStringLiteral("exportResultSubtitle"));
    subLbl->setWordWrap(true);
    subLbl->setStyleSheet(QStringLiteral("font-size: 12px; color: %1; background: transparent;")
                              .arg(dark ? "#97A0B3" : "#515155"));
    titleCol->addWidget(titleLbl);
    titleCol->addWidget(subLbl);
    headerRow->addLayout(titleCol, 1);
    root->addLayout(headerRow);

    auto* card = new QFrame(dlg);
    card->setObjectName(QStringLiteral("exportResultCard"));
    card->setStyleSheet(QStringLiteral(
        "QFrame#exportResultCard { background: %1; border: 1px solid %2; border-radius: 6px; }")
                            .arg(dark ? "#252934" : "#F5F6F9", dark ? "#353C4E" : "#D8DCE4"));
    auto* cardLay = new QVBoxLayout(card);
    cardLay->setContentsMargins(12, 10, 12, 10);
    cardLay->setSpacing(6);

    auto addRow = [&](const QString& key, const QString& value, bool emphasizeError = false) {
        if (value.isEmpty()) return;
        auto* row = new QHBoxLayout;
        row->setSpacing(10);
        auto* kLbl = new QLabel(key, card);
        kLbl->setFixedWidth(68);
        kLbl->setAlignment(Qt::AlignTop | Qt::AlignLeft);
        kLbl->setStyleSheet(QStringLiteral("font-size: 11.5px; color: %1; background: transparent;")
                                .arg(dark ? "#97A0B3" : "#63666F"));
        auto* vLbl = new QLabel(value, card);
        vLbl->setWordWrap(true);
        vLbl->setTextInteractionFlags(Qt::TextSelectableByMouse);
        const QString valColor = emphasizeError
            ? (dark ? "#FCA5A5" : "#B42318")
            : (dark ? "#F2F4F8" : "#1D1D1F");
        vLbl->setStyleSheet(QStringLiteral("font-size: 11.5px; font-weight: %1; color: %2; background: transparent;")
                                .arg(emphasizeError ? "600" : "500", valColor));
        row->addWidget(kLbl, 0, Qt::AlignTop);
        row->addWidget(vLbl, 1);
        cardLay->addLayout(row);
    };

    addRow(tr("文件类型"), typeLabel);
    if (isDocx && itemCount > 0) {
        addRow(tr("导出条目"), tr("共 %1 条勾选问题").arg(itemCount));
    }
    if (success && byteSize > 0) {
        addRow(tr("文件大小"), formatBytes(byteSize));
    }
    if (!targetPath.isEmpty()) {
        addRow(tr("保存路径"), QDir::toNativeSeparators(targetPath));
    }
    if (!success && !errorDetail.isEmpty()) {
        addRow(tr("失败原因"), errorDetail, true);
    }
    root->addWidget(card);

    auto* btnRow = new QHBoxLayout;
    btnRow->setSpacing(8);
    if (success && !targetPath.isEmpty()) {
        auto* openDirBtn = new QPushButton(tr("打开所在目录"), dlg);
        openDirBtn->setObjectName(QStringLiteral("exportResultOpenDirBtn"));
        connect(openDirBtn, &QPushButton::clicked, dlg, [targetPath] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(targetPath).absolutePath()));
        });
        btnRow->addWidget(openDirBtn);

        auto* openFileBtn = new QPushButton(tr("打开文件"), dlg);
        openFileBtn->setObjectName(QStringLiteral("exportResultOpenFileBtn"));
        connect(openFileBtn, &QPushButton::clicked, dlg, [targetPath] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(targetPath));
        });
        btnRow->addWidget(openFileBtn);
    }
    btnRow->addStretch(1);
    auto* okBtn = new QPushButton(tr("确定"), dlg);
    okBtn->setObjectName(QStringLiteral("primary"));
    okBtn->setMinimumWidth(88);
    okBtn->setDefault(true);
    okBtn->setAutoDefault(true);
    connect(okBtn, &QPushButton::clicked, dlg, &QDialog::accept);
    btnRow->addWidget(okBtn);
    root->addLayout(btnRow);

    dlg->adjustSize();
    dlg->open();
    okBtn->setFocus();
    applyNativeWindowTheme(dlg, dark);
}

std::vector<std::filesystem::path> MainWindow::collectProtectedExportPaths(
    bool* discoveryIncompleteOut,
    std::string* incompleteReasonOut) const {
    std::vector<std::filesystem::path> inputs;
    if (!sourcePaths_.isEmpty()) {
        for (const auto& sp : sourcePaths_) inputs.push_back(filesystemPath(sp));
    } else if (!projectPath_.isEmpty()) {
        inputs.push_back(filesystemPath(projectPath_));
    }
    analysis::AnalysisOptions opt;
    for (const auto& token : projectOverrides_.includeDirs.split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts)) {
        opt.includeDirectories.push_back(filesystemPath(token));
    }
    for (const auto& token : projectOverrides_.defines.split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts)) {
        opt.defines.push_back(token.toUtf8().toStdString());
    }
    for (const auto& token : projectOverrides_.constraintFiles.split(QRegularExpression(QStringLiteral("[,;]+")), Qt::SkipEmptyParts)) {
        const auto trimmed = token.trimmed();
        if (!trimmed.isEmpty()) opt.constraintFiles.push_back(filesystemPath(trimmed));
    }
    auto disc = analysis::discoverProtectedInputsAndDependencies(inputs, opt);
    bool incomplete = disc.incomplete;
    std::string incompleteReason = disc.incompleteReason;
    std::vector<std::filesystem::path> protectedInputs = std::move(disc.protectedFiles);
    if (!projectOverrides_.waiversPath.trimmed().isEmpty()) {
        protectedInputs.push_back(filesystemPath(projectOverrides_.waiversPath.trimmed()));
    }
    if (!projectPath_.isEmpty()) {
        const auto projFs = filesystemPath(projectPath_);
        std::error_code ec;
        const auto confDir = std::filesystem::is_directory(projFs, ec) ? projFs : projFs.parent_path();
        if (!confDir.empty()) {
            const auto autoConf = confDir / ".fpga-lint.conf";
            if (std::filesystem::is_regular_file(autoConf, ec)) protectedInputs.push_back(autoConf);
            const auto autoWaiv = confDir / ".fpga-waivers.json";
            if (std::filesystem::is_regular_file(autoWaiv, ec)) protectedInputs.push_back(autoWaiv);
        }
    }
    if (lastResult_) {
        if (lastResult_->dependencyDiscoveryIncomplete) {
            incomplete = true;
            if (incompleteReason.empty()) incompleteReason = lastResult_->dependencyDiscoveryIncompleteReason;
        }
        for (const auto& s : lastResult_->sourceSnapshots) protectedInputs.push_back(s.path());
        for (const auto& inc : lastResult_->resolvedIncludes) protectedInputs.push_back(inc);
        for (const auto& asset : lastResult_->resolvedAssetFiles) protectedInputs.push_back(asset);
    }
    if (discoveryIncompleteOut) *discoveryIncompleteOut = incomplete;
    if (incompleteReasonOut) *incompleteReasonOut = incompleteReason;
    return protectedInputs;
}

bool MainWindow::exportReportBytesToPath(const QString& target, const QByteArray& bytes, QString& errorOut) const {
    errorOut.clear();
    if (!canExportCurrentResult()) {
        errorOut = tr("当前分析结果不允许导出最终报告（分析未就绪、已取消或失败）。");
        return false;
    }
    const auto targetPath = filesystemPath(target);
    bool discoveryIncomplete = false;
    std::string incompleteReason;
    const auto protectedInputs = collectProtectedExportPaths(&discoveryIncomplete, &incompleteReason);
    if (const auto hit = core::findProtectedPathCollision(targetPath, protectedInputs)) {
        errorOut = tr("拒绝覆盖受保护输入或依赖文件：%1").arg(displayPath(*hit));
        return false;
    }
    if (discoveryIncomplete) {
        std::error_code lsec;
        const auto lst = std::filesystem::symlink_status(targetPath, lsec);
        const bool existsOrLink =
            (lsec && lsec != std::errc::no_such_file_or_directory) ||
            (!lsec && lst.type() != std::filesystem::file_type::not_found);
        if (existsOrLink) {
            errorOut = tr("拒绝覆盖已存在文件（依赖发现不完整：%1），请另选尚不存在的新文件路径或工程外部目录导出。")
                           .arg(QString::fromUtf8(incompleteReason.empty() ? "unresolved_dynamic_dependency" : incompleteReason.c_str()));
            return false;
        }
    }
    std::string writeErr;
    if (!core::atomicWriteFile(targetPath, std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())), writeErr)) {
        errorOut = writeErr.empty()
            ? tr("目标文件无法打开或写入失败")
            : QString::fromUtf8(writeErr.data(), static_cast<int>(writeErr.size()));
        return false;
    }
    return true;
}

void MainWindow::exportReport(const QString& format) {
    if (!canExportCurrentResult()) {
        if (lastResult_) {
            QMessageBox::warning(this, tr("禁止导出最终报告"),
                tr("当前分析状态为 %1，已取消或失败的产物禁止作为最终报告导出。")
                    .arg(QString::fromUtf8(analysis::completenessStatusName(lastResult_->completeness.status).data())));
        }
        return;
    }
    const bool isPartialExport = !lastResult_->completeness.complete;
    if (isPartialExport && messagesLog_) {
        messagesLog_->appendPlainText(tr("[部分结果导出提示] 正在导出非完整（partial）分析的 %1 报告，结果不可作为最终放行依据。").arg(format.toUpper()));
    }
    const auto extension = format == "docx" ? "docx" : format == "html" ? "html" : format == "csv" ? "csv" : "sarif";
    const auto filter = format == "docx" ? tr("Word 问题描述 (*.docx)") : format == "html" ? tr("HTML 报告 (*.html)") :
                        format == "csv" ? tr("行数统计 CSV (*.csv)") : tr("SARIF 报告 (*.sarif)");
    const auto suggested = QDir(projectPath_).filePath(QString("fpga-lint-report.") + extension);
    std::ostringstream content;
    std::size_t exportedCount = 0;
    if (format == "docx") {
        std::vector<std::size_t> selected;
        for (int row = 0; row < problemsTable_->rowCount(); ++row) {
            if (const auto* item = problemsTable_->item(row, 0); item && item->checkState() == Qt::Checked) {
                selected.push_back(item->data(ViolationIndexRole).toULongLong());
            }
        }
        exportedCount = selected.size();
        try {
            report::writeProblemDescriptions(*lastResult_, selected, content);
        } catch (const std::exception& error) {
            showExportResultDialog(false, format, QString(), exportedCount, 0, QString::fromUtf8(error.what()));
            return;
        }
    } else if (format == "html") {
        report::writeHtml(*lastResult_, content);
    } else if (format == "csv") {
        report::writeLineStatisticsCsv(*lastResult_, content);
    } else {
        report::writeSarif(*lastResult_, content);
    }
    const auto output = content.str();
    const QByteArray bytes(output.data(), static_cast<int>(output.size()));
    auto* dialog = new QFileDialog(this, format == "docx" ? tr("导出勾选问题单") : tr("导出分析报告"));
    dialog->setObjectName("reportExportDialog");
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setOption(QFileDialog::DontUseNativeDialog, true);
    dialog->setAcceptMode(QFileDialog::AcceptSave);
    dialog->setFileMode(QFileDialog::AnyFile);
    dialog->setNameFilter(filter);
    dialog->setDefaultSuffix(extension);
    dialog->selectFile(suggested);
    connect(dialog, &QFileDialog::accepted, this, [this, dialog, bytes, format, exportedCount, isPartialExport] {
        const auto targets = dialog->selectedFiles();
        if (targets.isEmpty()) return;
        const auto target = targets.front();
        QString errReason;
        if (!exportReportBytesToPath(target, bytes, errReason)) {
            statusBar()->showMessage(errReason, 6000);
            showExportResultDialog(false, format, target, exportedCount, 0, errReason);
            return;
        }
        statusBar()->showMessage(isPartialExport
            ? tr("🟡 已导出部分结果报告（非完整，不可作为放行依据）：%1").arg(target)
            : tr("报告已导出：%1").arg(target), 6000);
        showExportResultDialog(true, format, target, exportedCount, bytes.size());
    });
    dialog->open();
    applyNativeWindowTheme(dialog, palette().color(QPalette::Window).lightness() < 128);
}

} // namespace fpga::gui
