#include "gui/v2_dialogs.h"
#include "gui/studio_widgets.h"
#include "gui/win32_window_theme.h"

#include "analysis/ruleset_io.h"
#include "analysis/standard_profiles.h"
#include "core/application_info.h"
#include "core/platform_path.h"
#include "core/safe_file_io.h"
#include "core/platform_path.h"
#include "report/report_writer.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QColor>
#include <QComboBox>
#include <QDate>
#include <QFileDialog>
#include <QFontDatabase>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSet>
#include <QSplitter>
#include <QSvgRenderer>
#include <QSyntaxHighlighter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTextCharFormat>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace fpga::gui {
namespace {

QString qstr(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<int>(sv.size()));
}

QString displayPath(const std::filesystem::path& path) {
#ifdef _WIN32
    return QString::fromStdWString(path.wstring());
#else
    return qstr(core::pathToUtf8(path));
#endif
}

class DiffHighlighter final : public QSyntaxHighlighter {
public:
    DiffHighlighter(QTextDocument* doc, bool dark) : QSyntaxHighlighter(doc), dark_(dark) {}
protected:
    void highlightBlock(const QString& text) override {
        QTextCharFormat fmt;
        if (text.startsWith("+++") || text.startsWith("---")) {
            fmt.setFontWeight(QFont::Bold);
            fmt.setForeground(dark_ ? QColor("#cbd5e1") : QColor("#334155"));
            setFormat(0, text.size(), fmt);
        } else if (text.startsWith("@@")) {
            fmt.setForeground(dark_ ? QColor("#7dd3fc") : QColor("#0369a1"));
            setFormat(0, text.size(), fmt);
        } else if (text.startsWith('+')) {
            fmt.setForeground(dark_ ? QColor("#86efac") : QColor("#166534"));
            fmt.setBackground(dark_ ? QColor(22, 101, 52, 60) : QColor(220, 252, 231));
            setFormat(0, text.size(), fmt);
        } else if (text.startsWith('-')) {
            fmt.setForeground(dark_ ? QColor("#fca5a5") : QColor("#991b1b"));
            fmt.setBackground(dark_ ? QColor(153, 27, 27, 60) : QColor(254, 226, 226));
            setFormat(0, text.size(), fmt);
        }
    }
private:
    bool dark_{false};
};

QString chapterLabelForRule(const std::string& standardId, std::string_view clauseId) {
    if (standardId == "GJB10157-2021") {
        const auto pub = analysis::standardRuleDisplayId(clauseId);
        const auto dash = pub.find('-', 2);
        if (dash != std::string::npos) {
            return QStringLiteral("第 %1 组规则").arg(qstr(pub.substr(2, dash - 2)));
        }
    }
    // Extract 4.X from GJB9765.4.X...
    if (clauseId.starts_with("GJB9765.4.")) {
        const auto rest = clauseId.substr(10);
        const auto dot = rest.find('.');
        const auto sec = dot == std::string_view::npos ? rest : rest.substr(0, dot);
        return QStringLiteral("GJB 9765 第 4.%1 节").arg(qstr(sec));
    }
    return QStringLiteral("其他条款");
}

} // namespace

// ============================================================================
// FsmGraphCanvas (True Vector SVG Renderer with Smooth Zoom & Pan)
// ============================================================================

FsmGraphCanvas::FsmGraphCanvas(QWidget* parent)
    : QWidget(parent), renderer_(std::make_unique<QSvgRenderer>()) {
    setObjectName("fsmGraphCanvas");
    setMinimumSize(220, 160);
    setMouseTracking(true);
    setCursor(Qt::OpenHandCursor);
    setToolTip(QStringLiteral("矢量 SVG 状态转移图：滚轮无级缩放，左键拖拽平移。"));
}

FsmGraphCanvas::~FsmGraphCanvas() = default;

void FsmGraphCanvas::setFsm(const analysis::FsmDiagramSummary* fsm) {
    if (fsm) fsm_ = *fsm;
    else fsm_.reset();
    zoom_ = 1.0;
    pan_ = QPointF(0.0, 0.0);
    rebuildSvg();
}

void FsmGraphCanvas::setDark(bool dark) {
    dark_ = dark;
    rebuildSvg();
}

void FsmGraphCanvas::setShowConditions(bool show) {
    showConditions_ = show;
    rebuildSvg();
}

void FsmGraphCanvas::zoomIn() {
    zoom_ = std::clamp(zoom_ * 1.25, 0.30, 6.0);
    update();
}

void FsmGraphCanvas::zoomOut() {
    zoom_ = std::clamp(zoom_ / 1.25, 0.30, 6.0);
    update();
}

void FsmGraphCanvas::resetView() {
    zoom_ = 1.0;
    pan_ = QPointF(0.0, 0.0);
    update();
}

void FsmGraphCanvas::rebuildSvg() {
    if (fsm_) {
        svgXml_ = report::renderFsmSvg(*fsm_, dark_, showConditions_);
        renderer_->load(QByteArray(svgXml_.data(), static_cast<int>(svgXml_.size())));
    } else {
        svgXml_.clear();
        renderer_->load(QByteArray());
    }
    update();
}

bool FsmGraphCanvas::renderToPng(const QString& path, double scale) const {
    if (!renderer_ || !renderer_->isValid()) return false;
    QSize sz = renderer_->defaultSize();
    if (sz.isEmpty()) sz = QSize(1040, 660);
    const QSize outSz(static_cast<int>(std::round(sz.width() * scale)),
                      static_cast<int>(std::round(sz.height() * scale)));
    QImage img(outSz, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    renderer_->render(&p, QRectF(0, 0, outSz.width(), outSz.height()));
    p.end();
    return img.save(path, "PNG");
}

void FsmGraphCanvas::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const QColor bg = dark_ ? QColor("#1E212A") : QColor("#FFFFFF");
    const QColor mutedInk = dark_ ? QColor("#97A0B3") : QColor("#86868B");
    p.fillRect(rect(), bg);

    if (!fsm_ || fsm_->states.empty() || !renderer_ || !renderer_->isValid()) {
        p.setPen(mutedInk);
        p.drawText(rect().adjusted(16, 16, -16, -16), Qt::AlignCenter | Qt::TextWordWrap,
                   QStringLiteral("当前工程未检出可绘制的状态机，或等待运行分析后自动生成矢量状态图"));
        return;
    }

    QSizeF vb = renderer_->defaultSize();
    if (vb.isEmpty()) vb = QSizeF(900.0, 560.0);
    const double availW = std::max(100.0, static_cast<double>(width()) - 8.0);
    const double availH = std::max(100.0, static_cast<double>(height()) - 8.0);
    const double baseScale = std::min(availW / vb.width(), availH / vb.height());
    const double drawW = vb.width() * baseScale * zoom_;
    const double drawH = vb.height() * baseScale * zoom_;
    const double left = (width() - drawW) * 0.5 + pan_.x();
    const double top = (height() - drawH) * 0.5 + pan_.y();

    p.setClipRect(rect().adjusted(1, 1, -1, -1));
    renderer_->render(&p, QRectF(left, top, drawW, drawH));

    // Compact zoom indicator badge at bottom-right
    p.setClipping(false);
    QFont badgeFont = font();
    badgeFont.setPointSize(9);
    p.setFont(badgeFont);
    p.setPen(mutedInk);
    p.drawText(rect().adjusted(0, 0, -10, -6), Qt::AlignRight | Qt::AlignBottom,
               QStringLiteral("矢量 SVG · %1%").arg(qRound(zoom_ * 100.0)));
}

void FsmGraphCanvas::wheelEvent(QWheelEvent* event) {
    const double factor = event->angleDelta().y() > 0 ? 1.15 : (1.0 / 1.15);
    zoom_ = std::clamp(zoom_ * factor, 0.30, 6.0);
    update();
    event->accept();
}

void FsmGraphCanvas::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        dragging_ = true;
        lastMousePos_ = event->position();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void FsmGraphCanvas::mouseMoveEvent(QMouseEvent* event) {
    if (dragging_) {
        pan_ += (event->position() - lastMousePos_);
        lastMousePos_ = event->position();
        update();
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void FsmGraphCanvas::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && dragging_) {
        dragging_ = false;
        setCursor(Qt::OpenHandCursor);
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

// ============================================================================
// DesignInsightsDialog
// ============================================================================

namespace {
void configureResizableTable(QTableWidget* table, const std::vector<int>& initialWidths) {
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->setShowGrid(true);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideRight);
    table->setFrameShape(QFrame::Box);
    table->setFrameShadow(QFrame::Plain);
    table->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    table->verticalHeader()->hide();
    table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    table->verticalHeader()->setDefaultSectionSize(24);
    auto* hdr = table->horizontalHeader();
    hdr->setStretchLastSection(true);
    hdr->setMinimumSectionSize(72);
    hdr->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    hdr->setSectionResizeMode(QHeaderView::Interactive);
    hdr->setToolTip(QStringLiteral("拖动列标题分隔线可自由调节列宽，末列自动填充右侧空间"));
    for (int col = 0; col < table->columnCount() && col < static_cast<int>(initialWidths.size()); ++col) {
        table->setColumnWidth(col, initialWidths[static_cast<std::size_t>(col)]);
    }
}
} // namespace

DesignInsightsDialog::DesignInsightsDialog(const analysis::AnalysisResult& result, bool dark,
                                           JumpCallback onJump, QWidget* parent)
    : QDialog(parent), fsms_(result.fsmDiagrams) {
    setObjectName("designInsightsDialog");
    setWindowTitle(QStringLiteral("设计可视化与状态机分析"));
    setWindowFlags(Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint |
                   Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint);
    setAttribute(Qt::WA_DeleteOnClose);
    setMinimumSize(780, 540);
    resize(1080, 680);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(8, 8, 8, 8);
    layout->setSpacing(6);
    auto* tabs = new QTabWidget(this);
    tabs->setObjectName("designInsightsTabs");
    tabs->setElideMode(Qt::ElideNone);

    // Tab 1: FSM State Graph (True Vector SVG + Zoom/Pan + Transition Conditions Table)
    auto* fsmPage = new QWidget(tabs);
    auto* fsmLayout = new QVBoxLayout(fsmPage);
    auto* fsmTop = new QHBoxLayout;
    fsmTop->addWidget(new QLabel(QStringLiteral("选择状态机："), fsmPage));
    auto* fsmSelector = new StudioComboBox(fsmPage);
    fsmSelector->setObjectName("fsmSelectorCombo");
    fsmSelector->setDark(dark);
    fsmSelector_ = fsmSelector;
    for (const auto& f : fsms_) {
        fsmSelector_->addItem(QStringLiteral("%1 :: %2 (%3 态)")
            .arg(qstr(f.moduleName), qstr(f.stateSignal)).arg(f.states.size()));
    }
    fsmTop->addWidget(fsmSelector_, 1);
    auto* showCondCheck = new QCheckBox(QStringLiteral("显示转移条件"), fsmPage);
    showCondCheck->setObjectName("fsmShowConditionsCheck");
    showCondCheck->setChecked(true);
    fsmTop->addWidget(showCondCheck);
    auto* zoomInBtn = new QPushButton(QStringLiteral("放大 +"), fsmPage);
    zoomInBtn->setObjectName("fsmZoomInButton");
    auto* zoomOutBtn = new QPushButton(QStringLiteral("缩小 -"), fsmPage);
    zoomOutBtn->setObjectName("fsmZoomOutButton");
    auto* resetZoomBtn = new QPushButton(QStringLiteral("100%"), fsmPage);
    resetZoomBtn->setObjectName("fsmResetZoomButton");
    auto* layoutToggleBtn = new QPushButton(QStringLiteral("左右分栏"), fsmPage);
    layoutToggleBtn->setObjectName("fsmLayoutToggleButton");
    layoutToggleBtn->setToolTip(QStringLiteral("在“上下分栏”与“左右分栏”之间切换，可自由拖动中间分隔条调节宽度或高度"));
    auto* exportSvgBtn = new QPushButton(QStringLiteral("导出 SVG…"), fsmPage);
    exportSvgBtn->setObjectName("exportFsmSvgButton");
    exportSvgBtn->setEnabled(!fsms_.empty());
    auto* exportPngBtn = new QPushButton(QStringLiteral("导出 PNG…"), fsmPage);
    exportPngBtn->setObjectName("exportFsmPngButton");
    exportPngBtn->setEnabled(!fsms_.empty());
    fsmTop->addWidget(zoomInBtn);
    fsmTop->addWidget(zoomOutBtn);
    fsmTop->addWidget(resetZoomBtn);
    fsmTop->addWidget(layoutToggleBtn);
    fsmTop->addWidget(exportSvgBtn);
    fsmTop->addWidget(exportPngBtn);
    fsmLayout->addLayout(fsmTop);

    fsmSummaryLabel_ = new QLabel(fsmPage);
    fsmSummaryLabel_->setWordWrap(true);
    fsmLayout->addWidget(fsmSummaryLabel_);

    auto* fsmSplitter = new QSplitter(Qt::Vertical, fsmPage);
    fsmSplitter->setObjectName("fsmContentSplitter");
    fsmSplitter->setHandleWidth(7);
    fsmSplitter->setChildrenCollapsible(false);
    fsmCanvas_ = new FsmGraphCanvas(fsmSplitter);
    fsmCanvas_->setDark(dark);
    fsmCanvas_->setMinimumSize(360, 240);
    fsmSplitter->addWidget(fsmCanvas_);

    auto* tableBox = new QWidget(fsmSplitter);
    auto* tableBoxLayout = new QVBoxLayout(tableBox);
    tableBoxLayout->setContentsMargins(0, 4, 0, 0);
    tableBoxLayout->setSpacing(4);
    auto* tableHint = new QLabel(
        QStringLiteral("状态转移条件明细（拖动列标题分隔线可自由调节左右列宽，拖动上方/中间分隔条可调节画布与表格比例）"),
        tableBox);
    tableHint->setObjectName("caption");
    tableBoxLayout->addWidget(tableHint);

    fsmTransitionsTable_ = new QTableWidget(0, 4, tableBox);
    fsmTransitionsTable_->setObjectName("fsmTransitionsTable");
    fsmTransitionsTable_->setHorizontalHeaderLabels({
        QStringLiteral("源状态"), QStringLiteral("目标状态"),
        QStringLiteral("转移条件"), QStringLiteral("位翻转 (ΔH)")});
    configureResizableTable(fsmTransitionsTable_, {155, 155, 520, 110});
    fsmTransitionsTable_->setSortingEnabled(true);
    tableBoxLayout->addWidget(fsmTransitionsTable_, 1);
    tableBox->setMinimumSize(280, 140);
    fsmSplitter->addWidget(tableBox);
    fsmSplitter->setStretchFactor(0, 3);
    fsmSplitter->setStretchFactor(1, 2);
    fsmSplitter->setSizes({420, 200});
    fsmLayout->addWidget(fsmSplitter, 1);

    connect(layoutToggleBtn, &QPushButton::clicked, this, [fsmSplitter, layoutToggleBtn] {
        const bool toHorizontal = (fsmSplitter->orientation() == Qt::Vertical);
        fsmSplitter->setOrientation(toHorizontal ? Qt::Horizontal : Qt::Vertical);
        layoutToggleBtn->setText(toHorizontal ? QStringLiteral("上下分栏") : QStringLiteral("左右分栏"));
        fsmSplitter->setSizes(toHorizontal ? QList<int>{620, 420} : QList<int>{420, 200});
    });

    connect(showCondCheck, &QCheckBox::toggled, fsmCanvas_, &FsmGraphCanvas::setShowConditions);
    connect(zoomInBtn, &QPushButton::clicked, fsmCanvas_, &FsmGraphCanvas::zoomIn);
    connect(zoomOutBtn, &QPushButton::clicked, fsmCanvas_, &FsmGraphCanvas::zoomOut);
    connect(resetZoomBtn, &QPushButton::clicked, fsmCanvas_, &FsmGraphCanvas::resetView);
    connect(exportSvgBtn, &QPushButton::clicked, this, [this] {
        const int idx = fsmSelector_->currentIndex();
        if (idx < 0 || static_cast<std::size_t>(idx) >= fsms_.size()) return;
        const auto& fsm = fsms_[static_cast<std::size_t>(idx)];
        const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出 FSM 状态转移图 (SVG)"),
            QStringLiteral("%1_%2.svg").arg(qstr(fsm.moduleName), qstr(fsm.stateSignal)),
            QStringLiteral("SVG 矢量图 (*.svg)"));
        if (path.isEmpty()) return;
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return;
        const auto& svg = fsmCanvas_->svgXml();
        file.write(svg.data(), static_cast<qint64>(svg.size()));
        file.commit();
    });
    connect(exportPngBtn, &QPushButton::clicked, this, [this] {
        const int idx = fsmSelector_->currentIndex();
        if (idx < 0 || static_cast<std::size_t>(idx) >= fsms_.size()) return;
        const auto& fsm = fsms_[static_cast<std::size_t>(idx)];
        const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出 FSM 状态转移图 (PNG)"),
            QStringLiteral("%1_%2.png").arg(qstr(fsm.moduleName), qstr(fsm.stateSignal)),
            QStringLiteral("PNG 图片 (*.png)"));
        if (path.isEmpty()) return;
        if (!fsmCanvas_->renderToPng(path, 2.0)) {
            fsmCanvas_->grab().save(path, "PNG");
        }
    });

    connect(fsmSelector_, &QComboBox::currentIndexChanged, this, &DesignInsightsDialog::selectFsm);
    if (!fsms_.empty()) selectFsm(0);
    else fsmSummaryLabel_->setText(QStringLiteral("当前分析结果中未识别到状态机。"));
    tabs->addTab(fsmPage, QStringLiteral("FSM 状态转移图 (%1)").arg(fsms_.size()));

    // Tab 3: Clock & Reset Topology + Whitebox/Blackbox Elaborated Instance Classification
    auto* topoPage = new QWidget(tabs);
    auto* topoLayout = new QVBoxLayout(topoPage);
    std::size_t whiteboxCount = result.structure.size();
    std::size_t blackboxCount = 0;
    std::size_t unresolvedCount = 0;
    for (const auto& u : result.structure) {
        for (const auto& inst : u.instances) {
            if (inst.external) ++blackboxCount;
            else if (!inst.resolved) ++unresolvedCount;
        }
    }
    auto* topoBanner = new QLabel(
        QStringLiteral("设计层次细化统计：白盒模块（源码已解析）%1 个 · 黑盒 IP / 器件原语 %2 个 · 未解析子实例 %3 个")
            .arg(whiteboxCount).arg(blackboxCount).arg(unresolvedCount),
        topoPage);
    topoBanner->setObjectName("topologySummaryLabel");
    topoBanner->setWordWrap(true);
    topoBanner->setStyleSheet(dark
        ? QStringLiteral("QLabel#topologySummaryLabel { background: #1E2430; border: 1px solid #2E3342; border-radius: 8px; padding: 8px 12px; color: #CBD5E1; font-size: 12px; }")
        : QStringLiteral("QLabel#topologySummaryLabel { background: #F5F6FA; border: 1px solid #DDE1EA; border-radius: 8px; padding: 8px 12px; color: #334155; font-size: 12px; }"));
    topoLayout->addWidget(topoBanner);

    auto* topoTree = new QTreeWidget(topoPage);
    topoTree->setObjectName("clockResetTopologyTree");
    topoTree->setHeaderLabels({QStringLiteral("模块 / 域对象 / 子实例"), QStringLiteral("分类与属性"), QStringLiteral("位置与统计")});
    for (const auto& u : result.structure) {
        auto* modItem = new QTreeWidgetItem(topoTree, {
            qstr(u.name),
            u.topLevel ? QStringLiteral("白盒顶层模块 (Whitebox Top)") : QStringLiteral("白盒模块 (Whitebox)"),
            QStringLiteral("端口 %1 / 时钟 %2 / 复位 %3 / 子实例 %4")
                .arg(u.ports.size()).arg(u.clocks.size())
                .arg(u.resets.size()).arg(u.instances.size())});
        for (const auto& clk : u.clocks) {
            new QTreeWidgetItem(modItem, {QStringLiteral("时钟: %1").arg(qstr(clk.signal)),
                QStringLiteral("Clock Domain"), QStringLiteral("Line %1").arg(clk.location.line)});
        }
        for (const auto& rst : u.resets) {
            new QTreeWidgetItem(modItem, {QStringLiteral("复位: %1").arg(qstr(rst.signal)),
                QStringLiteral("%1 / %2")
                    .arg(rst.asynchronous ? QStringLiteral("异步复位") : QStringLiteral("同步复位"))
                    .arg(rst.activeHigh ? QStringLiteral("高有效") : QStringLiteral("低有效")),
                QStringLiteral("Line %1").arg(rst.location.line)});
        }
        for (const auto& inst : u.instances) {
            const QString instKind = inst.external
                ? QStringLiteral("黑盒 IP / 原语 (Blackbox)")
                : (inst.resolved ? QStringLiteral("已解析白盒实例") : QStringLiteral("未解析实例 (缺失源码)"));
            auto* instItem = new QTreeWidgetItem(modItem, {
                QStringLiteral("实例 %1 : %2").arg(qstr(inst.name), qstr(inst.target)),
                instKind,
                QStringLiteral("Line %1").arg(inst.location.line)});
            if (inst.external) {
                instItem->setForeground(1, dark ? QColor("#93c5fd") : QColor("#1d4ed8"));
            } else if (!inst.resolved) {
                instItem->setForeground(1, dark ? QColor("#fbbf24") : QColor("#b45309"));
            }
        }
        modItem->setExpanded(true);
    }
    topoTree->header()->setSectionResizeMode(QHeaderView::Interactive);
    topoTree->header()->setStretchLastSection(true);
    topoTree->setColumnWidth(0, 280);
    topoTree->setColumnWidth(1, 210);
    topoTree->setColumnWidth(2, 380);
    topoLayout->addWidget(topoTree, 1);
    tabs->addTab(topoPage, QStringLiteral("时钟与复位拓扑 (%1)").arg(result.structure.size()));

    // Tab 4: Module Complexity Heatmap & Hierarchy SVG/XML Export
    auto* metricsPage = new QWidget(tabs);
    auto* metricsLayout = new QVBoxLayout(metricsPage);
    auto* metricsTop = new QHBoxLayout;
    const auto qg = analysis::computeQualityGateSummary(result);
    auto* qgLabel = new QLabel(
        QStringLiteral("质量门禁评级：%1 级 · 强制条款通过率 %2% · 缺陷密度 %3 / 千行代码（双击模块跳源码）")
            .arg(QChar(qg.grade))
            .arg(qg.mandatoryPassRate, 0, 'f', 1)
            .arg(qg.densityPerKloc, 0, 'f', 1),
        metricsPage);
    qgLabel->setWordWrap(true);
    metricsTop->addWidget(qgLabel, 1);
    auto* exportHierXmlBtn = new QPushButton(QStringLiteral("导出层次 XML…"), metricsPage);
    exportHierXmlBtn->setObjectName("exportHierarchyXmlButton");
    auto* exportHierBtn = new QPushButton(QStringLiteral("导出层次拓扑 (SVG)…"), metricsPage);
    exportHierBtn->setObjectName("exportHierarchySvgButton");
    metricsTop->addWidget(exportHierXmlBtn);
    metricsTop->addWidget(exportHierBtn);
    metricsLayout->addLayout(metricsTop);

    auto* metricsTable = new QTableWidget(static_cast<int>(result.moduleMetrics.size()), 8, metricsPage);
    metricsTable->setObjectName("moduleMetricsTable");
    metricsTable->setHorizontalHeaderLabels({QStringLiteral("模块"), QStringLiteral("寄存器"),
        QStringLiteral("组合赋值"), QStringLiteral("时钟域"), QStringLiteral("复位域"),
        QStringLiteral("子实例"), QStringLiteral("FSM"), QStringLiteral("最大分支深度")});
    metricsTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    metricsTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    metricsTable->setSortingEnabled(false);
    metricsTable->verticalHeader()->hide();
    for (int i = 0; i < static_cast<int>(result.moduleMetrics.size()); ++i) {
        const auto& m = result.moduleMetrics[static_cast<std::size_t>(i)];
        auto* nameItem = new QTableWidgetItem(qstr(m.moduleName));
        nameItem->setData(Qt::UserRole, displayPath(m.location.file));
        nameItem->setData(Qt::UserRole + 1, static_cast<int>(m.location.line));
        metricsTable->setItem(i, 0, nameItem);
        const auto numItem = [](std::size_t v) {
            auto* it = new QTableWidgetItem;
            it->setData(Qt::DisplayRole, static_cast<qulonglong>(v));
            return it;
        };
        metricsTable->setItem(i, 1, numItem(m.registerCount));
        metricsTable->setItem(i, 2, numItem(m.combAssignCount));
        metricsTable->setItem(i, 3, numItem(m.clockCount));
        metricsTable->setItem(i, 4, numItem(m.resetCount));
        metricsTable->setItem(i, 5, numItem(m.instanceCount));
        metricsTable->setItem(i, 6, numItem(m.fsmCount));
        auto* depthItem = numItem(m.maxBranchDepth);
        if (m.maxBranchDepth >= 5) depthItem->setForeground(dark ? QColor("#fca5a5") : QColor("#b91c1c"));
        else if (m.maxBranchDepth >= 4) depthItem->setForeground(dark ? QColor("#fbbf24") : QColor("#b45309"));
        metricsTable->setItem(i, 7, depthItem);
    }
    metricsTable->setSortingEnabled(true);
    configureResizableTable(metricsTable, {220, 96, 100, 92, 92, 92, 82, 130});
    connect(metricsTable, &QTableWidget::cellDoubleClicked, this, [metricsTable, onJump](int row, int) {
        if (!onJump) return;
        if (const auto* cell = metricsTable->item(row, 0)) {
            onJump(cell->data(Qt::UserRole).toString(), cell->data(Qt::UserRole + 1).toInt());
        }
    });
    const auto hierarchySvg = report::renderHierarchySvg(result, dark);
    const auto hierarchyXml = report::renderHierarchyXml(result);
    connect(exportHierXmlBtn, &QPushButton::clicked, this, [this, hierarchyXml] {
        const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出细化设计层次结构 (XML)"),
            QStringLiteral("hierarchy.xml"), QStringLiteral("XML 层次文件 (*.xml)"));
        if (path.isEmpty()) return;
        std::string writeErr;
        if (!core::atomicWriteFile(core::pathFromUtf8(path.toUtf8().toStdString()), hierarchyXml, writeErr)) {
            QMessageBox::warning(this, QStringLiteral("导出失败"),
                QString::fromUtf8(writeErr.data(), static_cast<int>(writeErr.size())));
        }
    });
    connect(exportHierBtn, &QPushButton::clicked, this, [this, hierarchySvg] {
        const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出设计层次拓扑图 (SVG)"),
            QStringLiteral("design_hierarchy.svg"), QStringLiteral("SVG 矢量图 (*.svg)"));
        if (path.isEmpty()) return;
        std::string writeErr;
        if (!core::atomicWriteFile(core::pathFromUtf8(path.toUtf8().toStdString()), hierarchySvg, writeErr)) {
            QMessageBox::warning(this, QStringLiteral("导出失败"),
                QString::fromUtf8(writeErr.data(), static_cast<int>(writeErr.size())));
        }
    });
    metricsLayout->addWidget(metricsTable, 1);
    tabs->addTab(metricsPage, QStringLiteral("复杂度与层次 (%1)").arg(result.moduleMetrics.size()));

    layout->addWidget(tabs, 1);
    auto* footer = new QHBoxLayout;
    footer->addStretch();
    auto* closeBtn = new QPushButton(QStringLiteral("关闭"), this);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footer->addWidget(closeBtn);
    layout->addLayout(footer);
    applyNativeWindowTheme(this, dark);
}

void DesignInsightsDialog::selectFsm(int index) {
    if (index < 0 || static_cast<std::size_t>(index) >= fsms_.size()) {
        fsmCanvas_->setFsm(nullptr);
        if (fsmTransitionsTable_) fsmTransitionsTable_->setRowCount(0);
        return;
    }
    const auto& f = fsms_[static_cast<std::size_t>(index)];
    fsmCanvas_->setFsm(&f);
    QStringList unreachList, deadList;
    for (const auto& s : f.unreachableStates) unreachList.push_back(qstr(s));
    for (const auto& s : f.deadlockStates) deadList.push_back(qstr(s));
    fsmSummaryLabel_->setText(
        QStringLiteral("模块 %1 · 状态寄存器 %2 · 状态数 %3 · 转移边 %4 · 安全属性：%5 · 不可达态：%6 · 死锁态：%7")
            .arg(qstr(f.moduleName), qstr(f.stateSignal))
            .arg(f.states.size()).arg(f.transitions.size())
            .arg(f.hasSafeAttribute ? QStringLiteral("已声明") : QStringLiteral("未声明"))
            .arg(unreachList.isEmpty() ? QStringLiteral("无") : unreachList.join(", "))
            .arg(deadList.isEmpty() ? QStringLiteral("无") : deadList.join(", ")));
    if (fsmTransitionsTable_) {
        fsmTransitionsTable_->setSortingEnabled(false);
        fsmTransitionsTable_->setRowCount(static_cast<int>(f.transitions.size()));
        for (int i = 0; i < static_cast<int>(f.transitions.size()); ++i) {
            const auto& tr = f.transitions[static_cast<std::size_t>(i)];
            fsmTransitionsTable_->setItem(i, 0, new QTableWidgetItem(qstr(tr.fromState)));
            fsmTransitionsTable_->setItem(i, 1, new QTableWidgetItem(qstr(tr.toState)));
            const QString condText = tr.condition.empty()
                ? QStringLiteral("无条件转移 (always)")
                : qstr(tr.condition);
            auto* condItem = new QTableWidgetItem(condText);
            condItem->setToolTip(condText);
            fsmTransitionsTable_->setItem(i, 2, condItem);
            auto* hItem = new QTableWidgetItem(QStringLiteral("ΔH=%1").arg(tr.hammingDistance));
            if (tr.hammingDistance > 1) hItem->setForeground(QColor("#d97706"));
            fsmTransitionsTable_->setItem(i, 3, hItem);
        }
        fsmTransitionsTable_->setSortingEnabled(true);
    }
}

// ============================================================================
// RuleTreeDialog
// ============================================================================

RuleTreeDialog::RuleTreeDialog(const QString& standardId,
                               const QStringList& currentlyDisabled,
                               bool mandatoryOnly,
                               const std::vector<analysis::RuleSeverityOverride>& currentOverrides,
                               QWidget* parent)
    : QDialog(parent), standardId_(standardId) {
    setObjectName("ruleTreeDialog");
    setWindowTitle(QStringLiteral("可视化规则树配置 — %1").arg(standardId));
    setWindowFlags(Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint |
                   Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint);
    resize(1120, 660);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto* headerBar = new QWidget(this);
    headerBar->setObjectName("edaDialogHeader");
    auto* headerLay = new QHBoxLayout(headerBar);
    headerLay->setContentsMargins(10, 6, 10, 6);
    headerLay->setSpacing(6);
    searchEdit_ = new QLineEdit(headerBar);
    searchEdit_->setObjectName("ruleTreeSearch");
    searchEdit_->setPlaceholderText(QStringLiteral("搜索规则编号、检测层次或关键字（如 R-10-2、细化网表、状态机）…"));
    searchEdit_->setClearButtonEnabled(true);
    searchEdit_->setMinimumWidth(260);
    headerLay->addWidget(searchEdit_, 1);

    mandatoryCheck_ = new QCheckBox(QStringLiteral("仅强制 R 类门禁"), headerBar);
    mandatoryCheck_->setObjectName("ruleTreeMandatoryCheck");
    mandatoryCheck_->setChecked(mandatoryOnly);
    headerLay->addWidget(mandatoryCheck_);

    auto* selectAllBtn = new QPushButton(QStringLiteral("全部启用"), headerBar);
    auto* onlyCompulsoryBtn = new QPushButton(QStringLiteral("仅选强制 (R)"), headerBar);
    auto* importRulesetBtn = new QPushButton(QStringLiteral("导入规则集…"), headerBar);
    importRulesetBtn->setObjectName("importRulesetButton");
    auto* exportRulesetBtn = new QPushButton(QStringLiteral("导出规则集…"), headerBar);
    exportRulesetBtn->setObjectName("exportRulesetButton");
    auto* exportBtn = new QPushButton(QStringLiteral("导出 .fpga-lint.conf…"), headerBar);
    headerLay->addWidget(selectAllBtn);
    headerLay->addWidget(onlyCompulsoryBtn);
    headerLay->addWidget(importRulesetBtn);
    headerLay->addWidget(exportRulesetBtn);
    headerLay->addWidget(exportBtn);
    layout->addWidget(headerBar);

    auto* splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setHandleWidth(1);
    splitter->setChildrenCollapsible(false);

    const bool isDarkDialog = parent && parent->palette().color(QPalette::Window).lightness() < 128;
    ruleTree_ = new QTreeWidget(splitter);
    ruleTree_->setObjectName("ruleTreeWidget");
    ruleTree_->setAlternatingRowColors(true);
    ruleTree_->setFocusPolicy(Qt::NoFocus);
    ruleTree_->setStyleSheet(isDarkDialog
        ? QStringLiteral(
            "QTreeWidget#ruleTreeWidget { outline: 0; show-decoration-selected: 1; }"
            "QTreeWidget#ruleTreeWidget::item { min-height: 28px; padding-top: 0px; padding-bottom: 0px; border: none; outline: none; }"
            "QTreeWidget#ruleTreeWidget::item:selected { background: #1B3A5C; color: #F2F4F8; border: none; outline: none; }"
            "QTreeWidget#ruleTreeWidget::indicator { width: 15px; height: 15px; background: transparent; border: none; }"
            "QTreeWidget#ruleTreeWidget::indicator:unchecked { image: url(:/branding/check-unchecked-dark.png); }"
            "QTreeWidget#ruleTreeWidget::indicator:checked { image: url(:/branding/check-checked-dark.png); }"
            "QTreeWidget#ruleTreeWidget::indicator:indeterminate { image: url(:/branding/check-partial-dark.png); }"
            "QTreeWidget#ruleTreeWidget::branch { background: transparent; border: none; image: none; }"
            "QTreeWidget#ruleTreeWidget::branch:hover, QTreeWidget#ruleTreeWidget::branch:selected, QTreeWidget#ruleTreeWidget::branch:selected:active, QTreeWidget#ruleTreeWidget::branch:selected:!active { background: transparent; border: none; }"
            "QTreeWidget#ruleTreeWidget::branch:has-children:!has-siblings:closed, QTreeWidget#ruleTreeWidget::branch:closed:has-children:has-siblings { background: transparent; border: none; image: url(:/branding/tree-closed-dark.png); }"
            "QTreeWidget#ruleTreeWidget::branch:open:has-children:!has-siblings, QTreeWidget#ruleTreeWidget::branch:open:has-children:has-siblings { background: transparent; border: none; image: url(:/branding/tree-open-dark.png); }")
        : QStringLiteral(
            "QTreeWidget#ruleTreeWidget { outline: 0; show-decoration-selected: 1; }"
            "QTreeWidget#ruleTreeWidget::item { min-height: 28px; padding-top: 0px; padding-bottom: 0px; border: none; outline: none; }"
            "QTreeWidget#ruleTreeWidget::item:selected { background: #D6E9FF; color: #1D1D1F; border: none; outline: none; }"
            "QTreeWidget#ruleTreeWidget::indicator { width: 15px; height: 15px; background: transparent; border: none; }"
            "QTreeWidget#ruleTreeWidget::indicator:unchecked { image: url(:/branding/check-unchecked-light.png); }"
            "QTreeWidget#ruleTreeWidget::indicator:checked { image: url(:/branding/check-checked-light.png); }"
            "QTreeWidget#ruleTreeWidget::indicator:indeterminate { image: url(:/branding/check-partial-light.png); }"
            "QTreeWidget#ruleTreeWidget::branch { background: transparent; border: none; image: none; }"
            "QTreeWidget#ruleTreeWidget::branch:hover, QTreeWidget#ruleTreeWidget::branch:selected, QTreeWidget#ruleTreeWidget::branch:selected:active, QTreeWidget#ruleTreeWidget::branch:selected:!active { background: transparent; border: none; }"
            "QTreeWidget#ruleTreeWidget::branch:has-children:!has-siblings:closed, QTreeWidget#ruleTreeWidget::branch:closed:has-children:has-siblings { background: transparent; border: none; image: url(:/branding/tree-closed-light.png); }"
            "QTreeWidget#ruleTreeWidget::branch:open:has-children:!has-siblings, QTreeWidget#ruleTreeWidget::branch:open:has-children:has-siblings { background: transparent; border: none; image: url(:/branding/tree-open-light.png); }"));
    ruleTree_->setHeaderLabels({QStringLiteral("规则编号"), QStringLiteral("类别"),
                                QStringLiteral("检测层次"), QStringLiteral("严重等级"),
                                QStringLiteral("规则摘要")});
    std::set<QString> disabledSet;
    for (const auto& d : currentlyDisabled) disabledSet.insert(d.trimmed().toLower());
    std::map<std::string, analysis::Severity> overrideMap;
    for (const auto& ov : currentOverrides) overrideMap[ov.ruleId] = ov.severity;

    std::map<QString, QTreeWidgetItem*> chapters;
    const std::string stdStr = standardId.toStdString();
    for (const auto& entry : analysis::standardRuleInventory()) {
        if (entry.standardId != stdStr) continue;
        const auto pubId = qstr(analysis::standardRuleDisplayId(entry.clauseId));
        const auto clauseQ = qstr(entry.clauseId);
        const auto detail = analysis::findStandardRuleDetail(entry.clauseId);
        const auto factLayer = qstr(analysis::standardRuleFactLayer(entry.clauseId));
        const QString chapter = chapterLabelForRule(stdStr, entry.clauseId);
        auto*& parentItem = chapters[chapter];
        if (!parentItem) {
            parentItem = new QTreeWidgetItem(ruleTree_, {chapter});
            parentItem->setExpanded(true);
        }
        auto* item = new QTreeWidgetItem(parentItem, {
            pubId,
            entry.compulsory ? QStringLiteral("强制 (R)") : QStringLiteral("建议 (A)"),
            factLayer,
            QString(),
            detail ? qstr(detail->summary) : QString()
        });
        item->setSizeHint(0, QSize(0, 28));
        item->setSizeHint(3, QSize(124, 28));
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        const bool isDisabled = disabledSet.contains("all") ||
            disabledSet.contains(pubId.toLower()) ||
            disabledSet.contains(clauseQ.toLower());
        item->setCheckState(0, isDisabled ? Qt::Unchecked : Qt::Checked);
        item->setData(0, Qt::UserRole, pubId);
        item->setData(0, Qt::UserRole + 1, entry.compulsory);
        item->setData(0, Qt::UserRole + 2, clauseQ);
        item->setData(0, Qt::UserRole + 3, static_cast<int>(entry.severity));

        const bool isDark = parent && parent->palette().color(QPalette::Window).lightness() < 128;
        const QString defaultLabel = QStringLiteral("默认 (%1)").arg(
            entry.severity == analysis::Severity::Error ? QStringLiteral("错误")
            : entry.severity == analysis::Severity::Warning ? QStringLiteral("警告")
            : QStringLiteral("建议"));

        auto* sevBtn = new QPushButton(ruleTree_);
        sevBtn->setObjectName("ruleSeverityButton");
        sevBtn->setFixedSize(116, 26);
        sevBtn->setCursor(Qt::PointingHandCursor);
        sevBtn->setProperty("defaultLabel", defaultLabel);

        auto applySevBtnState = [sevBtn, isDark, defaultLabel](int sevVal) {
            sevBtn->setProperty("severityValue", sevVal);
            QString label = defaultLabel;
            QString fg = isDark ? QStringLiteral("#e2e8f0") : QStringLiteral("#1e293b");
            QString bg = isDark ? QStringLiteral("#232833") : QStringLiteral("#ffffff");
            QString bd = isDark ? QStringLiteral("#3f4756") : QStringLiteral("#cbd5e1");
            if (sevVal == static_cast<int>(analysis::Severity::Error)) {
                label = QStringLiteral("错误");
                fg = isDark ? QStringLiteral("#fca5a5") : QStringLiteral("#b91c1c");
                bg = isDark ? QStringLiteral("#3b1d24") : QStringLiteral("#fef2f2");
                bd = isDark ? QStringLiteral("#7f1d1d") : QStringLiteral("#fecaca");
            } else if (sevVal == static_cast<int>(analysis::Severity::Warning)) {
                label = QStringLiteral("警告");
                fg = isDark ? QStringLiteral("#fcd34d") : QStringLiteral("#b45309");
                bg = isDark ? QStringLiteral("#382b15") : QStringLiteral("#fffbeb");
                bd = isDark ? QStringLiteral("#78350f") : QStringLiteral("#fde68a");
            } else if (sevVal == static_cast<int>(analysis::Severity::Suggestion)) {
                label = QStringLiteral("建议");
                fg = isDark ? QStringLiteral("#93c5fd") : QStringLiteral("#1d4ed8");
                bg = isDark ? QStringLiteral("#1a2b42") : QStringLiteral("#eff6ff");
                bd = isDark ? QStringLiteral("#1e40af") : QStringLiteral("#bfdbfe");
            }
            sevBtn->setText(label + QStringLiteral(" ▾"));
            sevBtn->setStyleSheet(QStringLiteral(
                "QPushButton#ruleSeverityButton { padding: 0px 8px; font-size: 12px; font-weight: 500; "
                "border: 1px solid %1; border-radius: 5px; background: %2; color: %3; text-align: center; }"
                "QPushButton#ruleSeverityButton:hover { border-color: #2563eb; }"
                "QPushButton#ruleSeverityButton::menu-indicator { image: none; width: 0px; }")
                .arg(bd, bg, fg));
        };

        auto* sevMenu = new QMenu(sevBtn);
        sevMenu->setObjectName("ruleSeverityMenu");
        polishRoundedMenuPopup(sevMenu);
        sevMenu->setMinimumWidth(132);
        sevMenu->setStyleSheet(isDark
            ? QStringLiteral(
                "QMenu#ruleSeverityMenu { background-color: #1e2430; border: 1px solid #3f4756; "
                "border-radius: 6px; padding: 4px; color: #f1f5f9; font-size: 12px; }"
                "QMenu#ruleSeverityMenu::item { background-color: transparent; padding: 6px 20px 6px 12px; border-radius: 4px; }"
                "QMenu#ruleSeverityMenu::item:selected { background-color: #3b82f6; color: #ffffff; }")
            : QStringLiteral(
                "QMenu#ruleSeverityMenu { background-color: #ffffff; border: 1px solid #cbd5e1; "
                "border-radius: 6px; padding: 4px; color: #1e293b; font-size: 12px; }"
                "QMenu#ruleSeverityMenu::item { background-color: transparent; padding: 6px 20px 6px 12px; border-radius: 4px; }"
                "QMenu#ruleSeverityMenu::item:selected { background-color: #2563eb; color: #ffffff; }"));
        const std::array<std::pair<QString, int>, 4> choices{{
            {defaultLabel, -1},
            {QStringLiteral("错误"), static_cast<int>(analysis::Severity::Error)},
            {QStringLiteral("警告"), static_cast<int>(analysis::Severity::Warning)},
            {QStringLiteral("建议"), static_cast<int>(analysis::Severity::Suggestion)}
        }};
        for (const auto& [lbl, val] : choices) {
            auto* act = sevMenu->addAction(lbl);
            connect(act, &QAction::triggered, sevBtn, [applySevBtnState, val] {
                applySevBtnState(val);
            });
        }
        sevBtn->setMenu(sevMenu);

        int initVal = -1;
        const auto ovIt = overrideMap.find(std::string(entry.clauseId));
        const auto ovIt2 = overrideMap.find(pubId.toStdString());
        if (ovIt != overrideMap.end() && ovIt->second != entry.severity) {
            initVal = static_cast<int>(ovIt->second);
        } else if (ovIt2 != overrideMap.end() && ovIt2->second != entry.severity) {
            initVal = static_cast<int>(ovIt2->second);
        }
        applySevBtnState(initVal);

        auto* cellWrap = new QWidget(ruleTree_);
        cellWrap->setStyleSheet(QStringLiteral("background: transparent;"));
        auto* cellLay = new QHBoxLayout(cellWrap);
        cellLay->setContentsMargins(4, 4, 6, 4);
        cellLay->setSpacing(0);
        cellLay->addWidget(sevBtn, 0, Qt::AlignVCenter);
        cellLay->addStretch();
        ruleTree_->setItemWidget(item, 3, cellWrap);
    }
    ruleTree_->header()->setSectionResizeMode(QHeaderView::Interactive);
    ruleTree_->header()->setStretchLastSection(true);
    ruleTree_->setColumnWidth(0, 150);
    ruleTree_->setColumnWidth(1, 86);
    ruleTree_->setColumnWidth(2, 92);
    ruleTree_->setColumnWidth(3, 136);
    splitter->addWidget(ruleTree_);

    examplePreview_ = new QPlainTextEdit(splitter);
    examplePreview_->setObjectName("ruleExamplePreview");
    examplePreview_->setReadOnly(true);
    examplePreview_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    examplePreview_->setPlaceholderText(QStringLiteral("点击左侧任意规则可查看检测层次、判定说明与违规/合规 RTL 正反例对照…"));
    examplePreview_->setMinimumWidth(280);
    splitter->addWidget(examplePreview_);
    splitter->setStretchFactor(0, 2);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({720, 380});
    layout->addWidget(splitter, 1);

    connect(ruleTree_, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem* current, QTreeWidgetItem*) { updateRulePreview(current); });
    connect(searchEdit_, &QLineEdit::textChanged, this, &RuleTreeDialog::filterTree);
    connect(selectAllBtn, &QPushButton::clicked, this, [this] {
        for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
            auto* grp = ruleTree_->topLevelItem(i);
            for (int j = 0; j < grp->childCount(); ++j) grp->child(j)->setCheckState(0, Qt::Checked);
        }
    });
    connect(onlyCompulsoryBtn, &QPushButton::clicked, this, [this] {
        for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
            auto* grp = ruleTree_->topLevelItem(i);
            for (int j = 0; j < grp->childCount(); ++j) {
                auto* ch = grp->child(j);
                ch->setCheckState(0, ch->data(0, Qt::UserRole + 1).toBool() ? Qt::Checked : Qt::Unchecked);
            }
        }
    });
    connect(importRulesetBtn, &QPushButton::clicked, this, &RuleTreeDialog::importRuleset);
    connect(exportRulesetBtn, &QPushButton::clicked, this, &RuleTreeDialog::exportRuleset);
    connect(exportBtn, &QPushButton::clicked, this, &RuleTreeDialog::exportTemplate);

    auto* footerBar = new QWidget(this);
    footerBar->setObjectName("edaDialogFooter");
    auto* btnRow = new QHBoxLayout(footerBar);
    btnRow->setContentsMargins(10, 6, 10, 6);
    btnRow->setSpacing(8);
    auto* countHint = new QLabel(QStringLiteral("标准：%1 · 左侧勾选启用规则，右侧查看正反例说明").arg(standardId_), footerBar);
    countHint->setObjectName("caption");
    btnRow->addWidget(countHint, 1);
    auto* cancelBtn = new QPushButton(QStringLiteral("取消"), footerBar);
    auto* applyBtn = new QPushButton(QStringLiteral("应用配置"), footerBar);
    applyBtn->setObjectName("primary");
    applyBtn->setDefault(true);
    btnRow->addWidget(cancelBtn);
    btnRow->addWidget(applyBtn);
    layout->addWidget(footerBar);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(applyBtn, &QPushButton::clicked, this, &QDialog::accept);
    applyNativeWindowTheme(this, parent && parent->palette().color(QPalette::Window).lightness() < 128);
}

void RuleTreeDialog::filterTree(const QString& query) {
    const QString needle = query.trimmed().toLower();
    for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
        auto* grp = ruleTree_->topLevelItem(i);
        bool anyVisible = false;
        for (int j = 0; j < grp->childCount(); ++j) {
            auto* ch = grp->child(j);
            const bool match = needle.isEmpty() ||
                ch->text(0).toLower().contains(needle) ||
                ch->text(1).toLower().contains(needle) ||
                ch->text(2).toLower().contains(needle) ||
                ch->text(4).toLower().contains(needle);
            ch->setHidden(!match);
            if (match) anyVisible = true;
        }
        grp->setHidden(!anyVisible);
    }
}

void RuleTreeDialog::updateRulePreview(QTreeWidgetItem* item) {
    if (!examplePreview_) return;
    if (!item || !item->parent()) {
        examplePreview_->clear();
        return;
    }
    const auto clauseId = item->data(0, Qt::UserRole + 2).toString().toStdString();
    const auto pubId = item->data(0, Qt::UserRole).toString();
    const auto detail = analysis::findStandardRuleDetail(clauseId);
    const auto* ex = analysis::findStandardRuleExample(clauseId);
    const auto [badCode, goodCode] = analysis::findStandardRuleCodeSnippets(clauseId);
    QString text;
    text += QStringLiteral("规则：%1（内部条款 %2）  |  检测层次：%3  |  评估方式：%4\n")
        .arg(pubId, qstr(clauseId), qstr(analysis::standardRuleFactLayer(clauseId)),
             detail ? qstr(analysis::standardAssessmentModeName(detail->assessmentMode)) : QStringLiteral("automated"));
    if (detail) text += QStringLiteral("说明：%1\n").arg(qstr(detail->summary));
    if (!badCode.empty() && !goodCode.empty()) {
        text += QStringLiteral("\n[违规反例]\n%1\n\n[合规正例]\n%2\n")
            .arg(qstr(badCode), qstr(goodCode));
    } else if (ex) {
        text += QStringLiteral("\n%1\n%2\n").arg(qstr(ex->violating), qstr(ex->compliant));
    }
    examplePreview_->setPlainText(text);
}

std::vector<analysis::RuleSeverityOverride> RuleTreeDialog::severityOverrides() const {
    std::vector<analysis::RuleSeverityOverride> out;
    for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
        auto* grp = ruleTree_->topLevelItem(i);
        for (int j = 0; j < grp->childCount(); ++j) {
            auto* ch = grp->child(j);
            auto* w = ruleTree_->itemWidget(ch, 3);
            if (auto* btn = w ? w->findChild<QPushButton*>("ruleSeverityButton") : nullptr) {
                const int val = btn->property("severityValue").toInt();
                if (val >= 0) {
                    const auto defaultSev = static_cast<analysis::Severity>(ch->data(0, Qt::UserRole + 3).toInt());
                    const auto chosenSev = static_cast<analysis::Severity>(val);
                    if (chosenSev != defaultSev) {
                        out.push_back({ch->data(0, Qt::UserRole + 2).toString().toStdString(), chosenSev});
                    }
                }
            }
        }
    }
    return out;
}

void RuleTreeDialog::importRuleset() {
    const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("导入规则集配置"),
        QString(), QStringLiteral("规则集文件 (*.toml *.json *.xml *.lprp);;所有文件 (*)"));
    if (path.isEmpty()) return;
    std::string err;
#ifdef _WIN32
    const std::filesystem::path rulesetPath(path.toStdWString());
#else
    const std::filesystem::path rulesetPath(path.toUtf8().constData());
#endif
    const auto loaded = analysis::loadRulesetFile(rulesetPath, &err);
    if (!loaded) {
        QMessageBox::warning(this, QStringLiteral("导入失败"), qstr(err));
        return;
    }
    mandatoryCheck_->setChecked(loaded->mandatoryOnly);
    std::size_t applied = 0;
    for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
        auto* grp = ruleTree_->topLevelItem(i);
        for (int j = 0; j < grp->childCount(); ++j) {
            auto* ch = grp->child(j);
            const auto cid = ch->data(0, Qt::UserRole + 2).toString().toStdString();
            const auto it = loaded->rules.find(cid);
            if (it == loaded->rules.end()) continue;
            ch->setCheckState(0, it->second.enabled ? Qt::Checked : Qt::Unchecked);
            auto* w = ruleTree_->itemWidget(ch, 3);
            if (auto* btn = w ? w->findChild<QPushButton*>("ruleSeverityButton") : nullptr) {
                const auto defSev = static_cast<analysis::Severity>(ch->data(0, Qt::UserRole + 3).toInt());
                const int targetIdx = (it->second.severity == defSev) ? 0
                    : (it->second.severity == analysis::Severity::Error ||
                       it->second.severity == analysis::Severity::Critical) ? 1
                    : (it->second.severity == analysis::Severity::Warning) ? 2 : 3;
                if (auto* m = btn->menu(); m && targetIdx < m->actions().size()) {
                    m->actions()[targetIdx]->trigger();
                }
            }
            ++applied;
        }
    }
    QMessageBox::information(this, QStringLiteral("规则集已导入"),
        QStringLiteral("已从 %1 应用 %2 条规则的启用状态与严重等级。")
            .arg(QFileInfo(path).fileName()).arg(applied));
}

void RuleTreeDialog::exportRuleset() {
    const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出规则集配置"),
        QStringLiteral("gjb_ruleset.toml"),
        QStringLiteral("TOML 规则集 (*.toml);;JSON 规则集 (*.json);;通用 XML 规则集 (*.xml *.lprp)"));
    if (path.isEmpty()) return;
    analysis::RulesetProfile prof;
    prof.name = QFileInfo(path).baseName().toStdString();
    prof.standardId = standardId_.toStdString();
    prof.mandatoryOnly = mandatoryCheck_->isChecked();
    for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
        auto* grp = ruleTree_->topLevelItem(i);
        for (int j = 0; j < grp->childCount(); ++j) {
            auto* ch = grp->child(j);
            const auto cid = ch->data(0, Qt::UserRole + 2).toString().toStdString();
            auto sev = static_cast<analysis::Severity>(ch->data(0, Qt::UserRole + 3).toInt());
            auto* w = ruleTree_->itemWidget(ch, 3);
            if (auto* btn = w ? w->findChild<QPushButton*>("ruleSeverityButton") : nullptr) {
                const int val = btn->property("severityValue").toInt();
                if (val >= 0) sev = static_cast<analysis::Severity>(val);
            }
            prof.rules[cid] = {ch->checkState(0) == Qt::Checked, sev};
        }
    }
    std::string err;
#ifdef _WIN32
    const std::filesystem::path rulesetOutPath(path.toStdWString());
#else
    const std::filesystem::path rulesetOutPath(path.toUtf8().constData());
#endif
    if (!analysis::saveRulesetFile(rulesetOutPath, prof, &err)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), qstr(err));
        return;
    }
    QMessageBox::information(this, QStringLiteral("导出成功"),
        QStringLiteral("规则集已保存至：%1（共 %2 条规则）").arg(path).arg(prof.rules.size()));
}

QStringList RuleTreeDialog::disabledRules() const {
    QStringList out;
    for (int i = 0; i < ruleTree_->topLevelItemCount(); ++i) {
        auto* grp = ruleTree_->topLevelItem(i);
        for (int j = 0; j < grp->childCount(); ++j) {
            auto* ch = grp->child(j);
            if (ch->checkState(0) == Qt::Unchecked) {
                out.push_back(ch->data(0, Qt::UserRole).toString());
            }
        }
    }
    return out;
}

bool RuleTreeDialog::mandatoryOnly() const {
    return mandatoryCheck_->isChecked();
}

void RuleTreeDialog::exportTemplate() {
    const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("导出规则配置模板"),
        QStringLiteral(".fpga-lint.conf"), QStringLiteral("配置文件 (*.conf);;所有文件 (*)"));
    if (path.isEmpty()) return;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QMessageBox::warning(this, QStringLiteral("导出失败"), QStringLiteral("无法写入：%1").arg(path));
        return;
    }
    QString content;
    content += QStringLiteral("# FPGA HDL Static Analyzer v%1 规则模板\n")
                   .arg(QString::fromUtf8(fpga::application_info().version));
    content += QStringLiteral("standard %1\n").arg(standardId_ == "GJB9765-2020" ? "gjb9765" : "gjb10157");
    if (mandatoryOnly()) content += QStringLiteral("mandatory-only true\n");
    for (const auto& d : disabledRules()) content += QStringLiteral("disable %1\n").arg(d);
    file.write(content.toUtf8());
    file.commit();
}

// ============================================================================
// WaiverDialog
// ============================================================================

WaiverDialog::WaiverDialog(const analysis::Violation& violation, QWidget* parent)
    : QDialog(parent), violation_(violation) {
    setObjectName("waiverDialog");
    setWindowTitle(QStringLiteral("添加结构化豁免审批记录"));
    setMinimumWidth(480);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto* hdr = new QWidget(this);
    hdr->setObjectName("edaDialogHeader");
    auto* hdrLay = new QVBoxLayout(hdr);
    hdrLay->setContentsMargins(12, 8, 12, 8);
    auto* summary = new QLabel(QStringLiteral("目标规则：%1  ·  位置：%2:%3\n%4")
        .arg(qstr(analysis::standardRuleDisplayId(violation.ruleId)),
             displayPath(violation.file.filename()))
        .arg(violation.line)
        .arg(qstr(violation.message)), hdr);
    summary->setWordWrap(true);
    hdrLay->addWidget(summary);
    layout->addWidget(hdr);

    auto* bodyWrap = new QWidget(this);
    auto* form = new QFormLayout(bodyWrap);
    form->setContentsMargins(14, 12, 14, 12);
    form->setSpacing(8);
    reasonEdit_ = new QLineEdit(bodyWrap);
    reasonEdit_->setObjectName("waiverReasonEdit");
    reasonEdit_->setPlaceholderText(QStringLiteral("请填写技术豁免依据（如：硬件固定单周期握手已做静态时序确认）"));
    authorEdit_ = new QLineEdit(bodyWrap);
    authorEdit_->setObjectName("waiverAuthorEdit");
    authorEdit_->setPlaceholderText(QStringLiteral("申请人姓名或工号"));
    approverEdit_ = new QLineEdit(bodyWrap);
    approverEdit_->setObjectName("waiverApproverEdit");
    approverEdit_->setPlaceholderText(QStringLiteral("质量/评审审批人"));
    dateEdit_ = new QLineEdit(QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")), bodyWrap);
    dateEdit_->setObjectName("waiverDateEdit");
    form->addRow(QStringLiteral("豁免理由 *："), reasonEdit_);
    form->addRow(QStringLiteral("申请人："), authorEdit_);
    form->addRow(QStringLiteral("审批人："), approverEdit_);
    form->addRow(QStringLiteral("日期："), dateEdit_);
    layout->addWidget(bodyWrap, 1);

    auto* footer = new QWidget(this);
    footer->setObjectName("edaDialogFooter");
    auto* btns = new QHBoxLayout(footer);
    btns->setContentsMargins(12, 6, 12, 6);
    btns->setSpacing(8);
    btns->addStretch();
    auto* cancel = new QPushButton(QStringLiteral("取消"), footer);
    auto* ok = new QPushButton(QStringLiteral("保存豁免"), footer);
    ok->setObjectName("primary");
    ok->setDefault(true);
    btns->addWidget(cancel);
    btns->addWidget(ok);
    layout->addWidget(footer);

    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(ok, &QPushButton::clicked, this, [this] {
        if (reasonEdit_->text().trimmed().isEmpty()) {
            QMessageBox::warning(this, QStringLiteral("缺少豁免理由"),
                QStringLiteral("请填写清晰的豁免理由，以便在军标评审报告中追溯。"));
            return;
        }
        accept();
    });
    applyNativeWindowTheme(this, parent && parent->palette().color(QPalette::Window).lightness() < 128);
}

std::optional<analysis::StructuredWaiver> WaiverDialog::waiver() const {
    if (result() != QDialog::Accepted) return std::nullopt;
    analysis::StructuredWaiver w;
    w.ruleId = analysis::standardRuleDisplayId(violation_.ruleId);
    w.filePattern = core::pathToGenericUtf8(violation_.file.filename());
    w.line = violation_.line;
    if (violation_.signal) w.signal = *violation_.signal;
    w.reason = reasonEdit_->text().trimmed().toStdString();
    w.author = authorEdit_->text().trimmed().toStdString();
    w.approver = approverEdit_->text().trimmed().toStdString();
    w.createdAt = dateEdit_->text().trimmed().toStdString();
    return w;
}

// ============================================================================
// AutoFixDialog
// ============================================================================

AutoFixDialog::AutoFixDialog(analysis::AutoFixPlan plan, bool dark, QWidget* parent)
    : QDialog(parent), plan_(std::move(plan)) {
    setObjectName("autoFixDialog");
    setWindowTitle(QStringLiteral("安全自动修复预览 (Unified Diff)"));
    resize(840, 560);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* hdrBar = new QWidget(this);
    hdrBar->setObjectName("edaDialogHeader");
    auto* hdrLay = new QHBoxLayout(hdrBar);
    hdrLay->setContentsMargins(12, 7, 12, 7);
    auto* header = new QLabel(plan_.patches.empty()
        ? QStringLiteral("当前分析结果中没有可安全自动修复的问题。")
        : QStringLiteral("共检测到 %1 个文件、%2 处语义无风险修复项（尾随空格、VHDL 缩进、缺省分支骨架、文件头模板）。请核对下方 Diff 后再应用：")
              .arg(plan_.patches.size()).arg(plan_.totalEdits), hdrBar);
    header->setWordWrap(true);
    hdrLay->addWidget(header);
    layout->addWidget(hdrBar);

    auto* diffView = new QPlainTextEdit(this);
    diffView->setObjectName("autoFixDiffView");
    diffView->setReadOnly(true);
    diffView->setLineWrapMode(QPlainTextEdit::NoWrap);
    diffView->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    new DiffHighlighter(diffView->document(), dark);
    std::string combinedDiff;
    for (const auto& patch : plan_.patches) combinedDiff += patch.unifiedDiff;
    diffView->setPlainText(combinedDiff.empty()
        ? QStringLiteral("（无变更）")
        : qstr(combinedDiff));
    layout->addWidget(diffView, 1);

    auto* footerBar = new QWidget(this);
    footerBar->setObjectName("edaDialogFooter");
    auto* btns = new QHBoxLayout(footerBar);
    btns->setContentsMargins(12, 6, 12, 6);
    btns->setSpacing(8);
    btns->addStretch();
    auto* closeBtn = new QPushButton(QStringLiteral("取消"), footerBar);
    auto* applyBtn = new QPushButton(QStringLiteral("应用修复并重新分析"), footerBar);
    applyBtn->setObjectName("primary");
    applyBtn->setEnabled(!plan_.patches.empty());
    btns->addWidget(closeBtn);
    btns->addWidget(applyBtn);
    layout->addWidget(footerBar);

    connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);
    connect(applyBtn, &QPushButton::clicked, this, [this] {
        std::vector<std::string> errs;
        if (!analysis::applyAutoFixPlan(plan_, errs)) {
            QStringList msgs;
            for (const auto& e : errs) msgs.push_back(qstr(e));
            QMessageBox::critical(this, QStringLiteral("应用修复失败"), msgs.join('\n'));
            return;
        }
        applied_ = true;
        accept();
    });
    applyNativeWindowTheme(this, dark);
}

// ============================================================================
// ReportCompareDialog
// ============================================================================

ReportCompareDialog::ReportCompareDialog(const analysis::ReportComparison& comparison,
                                         JumpCallback onJump, QWidget* parent)
    : QDialog(parent) {
    setObjectName("reportCompareDialog");
    setWindowTitle(QStringLiteral("历史报告回归对比"));
    setAttribute(Qt::WA_DeleteOnClose);
    resize(860, 560);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* hdrBar = new QWidget(this);
    hdrBar->setObjectName("edaDialogHeader");
    auto* hdrLay = new QHBoxLayout(hdrBar);
    hdrLay->setContentsMargins(12, 7, 12, 7);
    auto* summary = new QLabel(
        QStringLiteral("对比基线：%1  |  新增回归：+%2  |  已修复：-%3  |  存量未变：%4（双击新增项跳转源码）")
            .arg(displayPath(comparison.baselineReportPath.filename()))
            .arg(comparison.added.size())
            .arg(comparison.fixed.size())
            .arg(comparison.unchangedCount),
        hdrBar);
    summary->setWordWrap(true);
    hdrLay->addWidget(summary);
    layout->addWidget(hdrBar);

    auto* tabs = new QTabWidget(this);
    tabs->setTabPosition(QTabWidget::South);

    auto* addedTable = new QTableWidget(static_cast<int>(comparison.added.size()), 4, tabs);
    addedTable->setObjectName("regressionAddedTable");
    addedTable->setHorizontalHeaderLabels({QStringLiteral("规则"), QStringLiteral("文件"),
                                           QStringLiteral("行号"), QStringLiteral("新增问题描述")});
    addedTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    addedTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    addedTable->setAlternatingRowColors(true);
    addedTable->verticalHeader()->hide();
    addedTable->verticalHeader()->setDefaultSectionSize(24);
    for (int i = 0; i < static_cast<int>(comparison.added.size()); ++i) {
        const auto& v = comparison.added[static_cast<std::size_t>(i)];
        auto* ruleItem = new QTableWidgetItem(qstr(analysis::standardRuleDisplayId(v.ruleId)));
        ruleItem->setData(Qt::UserRole, displayPath(v.file));
        ruleItem->setData(Qt::UserRole + 1, static_cast<int>(v.line));
        addedTable->setItem(i, 0, ruleItem);
        addedTable->setItem(i, 1, new QTableWidgetItem(displayPath(v.file.filename())));
        addedTable->setItem(i, 2, new QTableWidgetItem(QString::number(v.line)));
        addedTable->setItem(i, 3, new QTableWidgetItem(qstr(v.message)));
    }
    addedTable->horizontalHeader()->setStretchLastSection(true);
    addedTable->resizeColumnsToContents();
    connect(addedTable, &QTableWidget::cellDoubleClicked, this, [addedTable, onJump](int row, int) {
        if (!onJump) return;
        if (const auto* cell = addedTable->item(row, 0)) {
            onJump(cell->data(Qt::UserRole).toString(), cell->data(Qt::UserRole + 1).toInt());
        }
    });
    tabs->addTab(addedTable, QStringLiteral("新增回归 (+%1)").arg(comparison.added.size()));

    auto* fixedTable = new QTableWidget(static_cast<int>(comparison.fixed.size()), 4, tabs);
    fixedTable->setObjectName("regressionFixedTable");
    fixedTable->setHorizontalHeaderLabels({QStringLiteral("规则"), QStringLiteral("文件"),
                                           QStringLiteral("行号"), QStringLiteral("已修复问题")});
    fixedTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    fixedTable->setAlternatingRowColors(true);
    fixedTable->verticalHeader()->hide();
    fixedTable->verticalHeader()->setDefaultSectionSize(24);
    for (int i = 0; i < static_cast<int>(comparison.fixed.size()); ++i) {
        const auto& f = comparison.fixed[static_cast<std::size_t>(i)];
        fixedTable->setItem(i, 0, new QTableWidgetItem(qstr(f.ruleId)));
        fixedTable->setItem(i, 1, new QTableWidgetItem(
            displayPath(core::pathFromUtf8(f.file).filename())));
        fixedTable->setItem(i, 2, new QTableWidgetItem(QString::number(f.line)));
        fixedTable->setItem(i, 3, new QTableWidgetItem(qstr(f.message)));
    }
    fixedTable->horizontalHeader()->setStretchLastSection(true);
    fixedTable->resizeColumnsToContents();
    tabs->addTab(fixedTable, QStringLiteral("已修复 (-%1)").arg(comparison.fixed.size()));

    layout->addWidget(tabs, 1);
    auto* footerBar = new QWidget(this);
    footerBar->setObjectName("edaDialogFooter");
    auto* footLay = new QHBoxLayout(footerBar);
    footLay->setContentsMargins(12, 6, 12, 6);
    footLay->addStretch();
    auto* closeBtn = new QPushButton(QStringLiteral("关闭"), footerBar);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footLay->addWidget(closeBtn);
    layout->addWidget(footerBar);
    applyNativeWindowTheme(this, parent && parent->palette().color(QPalette::Window).lightness() < 128);
}

// ============================================================================
// RtlSearchDialog (Modern Studio-Native RTL Search)
// ============================================================================

RtlSearchDialog::RtlSearchDialog(RtlSearchCallbacks callbacks, QWidget* parent)
    : QDialog(parent), callbacks_(std::move(callbacks)) {
    setObjectName("rtlSearchDialog");
    setWindowTitle(QStringLiteral("查找 RTL 关键字"));
    setWindowFlags(Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint | Qt::WindowCloseButtonHint);
    setModal(false);
    setMinimumWidth(620);

    const bool isDark = parent && parent->palette().color(QPalette::Window).lightness() < 128;

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(8);

    // Row 1: Unified search input + live counter badge + prev/next navigation
    auto* searchRow = new QHBoxLayout;
    searchRow->setSpacing(8);

    queryEdit_ = new QLineEdit(this);
    queryEdit_->setObjectName("rtlSearchInput");
    queryEdit_->setPlaceholderText(QStringLiteral("搜索信号名、模块名、宏或 RTL 关键字…"));
    queryEdit_->setClearButtonEnabled(true);
    queryEdit_->setMinimumHeight(34);
    searchRow->addWidget(queryEdit_, 1);

    historyBtn_ = new QPushButton(QStringLiteral("历史 ▾"), this);
    historyBtn_->setObjectName("rtlSearchHistoryButton");
    historyBtn_->setToolTip(QStringLiteral("查看最近查找记录"));
    historyBtn_->setCursor(Qt::PointingHandCursor);
    historyBtn_->setFixedHeight(34);
    searchRow->addWidget(historyBtn_);

    matchBadge_ = new QLabel(QStringLiteral("0 处"), this);
    matchBadge_->setObjectName("rtlSearchMatchBadge");
    matchBadge_->setAlignment(Qt::AlignCenter);
    matchBadge_->setMinimumWidth(64);
    matchBadge_->setFixedHeight(34);
    matchBadge_->setStyleSheet(isDark
        ? QStringLiteral("QLabel#rtlSearchMatchBadge { background: #1B212E; color: #97A0B3; border: 1px solid #2E3342; border-radius: 7px; padding: 0 10px; font-size: 12px; font-weight: 600; }")
        : QStringLiteral("QLabel#rtlSearchMatchBadge { background: #F4F5F7; color: #5E6574; border: 1px solid #D8DCE6; border-radius: 7px; padding: 0 10px; font-size: 12px; font-weight: 600; }"));
    searchRow->addWidget(matchBadge_);

    auto* prevBtn = new QPushButton(QStringLiteral("‹ 上一个"), this);
    prevBtn->setObjectName("rtlSearchPrevButton");
    prevBtn->setFixedHeight(34);
    prevBtn->setCursor(Qt::PointingHandCursor);

    auto* nextBtn = new QPushButton(QStringLiteral("下一个 ›"), this);
    nextBtn->setObjectName("primary");
    nextBtn->setDefault(true);
    nextBtn->setFixedHeight(34);
    nextBtn->setCursor(Qt::PointingHandCursor);

    searchRow->addWidget(prevBtn);
    searchRow->addWidget(nextBtn);
    root->addLayout(searchRow);

    // Row 2: Compact toggle chips (left) + Workbench-style scope segmented bar (right)
    auto* toolbarRow = new QHBoxLayout;
    toolbarRow->setSpacing(8);

    const QString chipCss = isDark
        ? QStringLiteral(
            "QPushButton { background: #181B22; color: #97A0B3; border: 1px solid #2E3342; border-radius: 6px; padding: 4px 10px; font-size: 12px; font-weight: 500; }"
            "QPushButton:hover { color: #F2F4F8; border-color: #3D4456; }"
            "QPushButton:checked { background: #1B3554; color: #4DA3FF; border-color: #4DA3FF; font-weight: 600; }")
        : QStringLiteral(
            "QPushButton { background: #F8F9FB; color: #5E6574; border: 1px solid #D8DCE6; border-radius: 6px; padding: 4px 10px; font-size: 12px; font-weight: 500; }"
            "QPushButton:hover { color: #1A1D24; border-color: #BCC3D2; }"
            "QPushButton:checked { background: #E7F2FE; color: #0071E3; border-color: #0071E3; font-weight: 600; }");

    auto makeChip = [&](const QString& label, const QString& tip, bool checked) {
        auto* btn = new QPushButton(label, this);
        btn->setCheckable(true);
        btn->setChecked(checked);
        btn->setToolTip(tip);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setStyleSheet(chipCss);
        return btn;
    };

    matchCaseChip_ = makeChip(QStringLiteral("Aa 区分大小写"), QStringLiteral("严格匹配字母大小写"), false);
    wholeWordChip_ = makeChip(QStringLiteral("全词匹配"), QStringLiteral("仅匹配完整标识符边界"), false);
    wrapChip_ = makeChip(QStringLiteral("循环查找"), QStringLiteral("到达文件末尾后自动从头继续"), true);
    toolbarRow->addWidget(matchCaseChip_);
    toolbarRow->addWidget(wholeWordChip_);
    toolbarRow->addWidget(wrapChip_);
    toolbarRow->addStretch(1);

    auto* scopeFrame = new QFrame(this);
    scopeFrame->setObjectName("severitySegmentedBar");
    auto* scopeLay = new QHBoxLayout(scopeFrame);
    scopeLay->setContentsMargins(3, 3, 3, 3);
    scopeLay->setSpacing(2);
    auto* scopeGroup = new QButtonGroup(this);
    const std::array<QString, 3> scopeNames{
        QStringLiteral("当前文件"), QStringLiteral("已打开文件"), QStringLiteral("整个工程")
    };
    for (int i = 0; i < 3; ++i) {
        auto* btn = new QPushButton(scopeNames[static_cast<std::size_t>(i)], scopeFrame);
        btn->setCheckable(true);
        btn->setProperty("filter", true);
        btn->setCursor(Qt::PointingHandCursor);
        if (i == 0) btn->setChecked(true);
        scopeButtons_[static_cast<std::size_t>(i)] = btn;
        scopeGroup->addButton(btn, i);
        scopeLay->addWidget(btn);
        connect(btn, &QPushButton::clicked, this, [this, i] {
            searchScope_ = i;
            if (!queryEdit_->text().isEmpty()) runScopeSearch();
        });
    }
    toolbarRow->addWidget(scopeFrame);

    auto* listAllBtn = new QPushButton(QStringLiteral("列出全部"), this);
    listAllBtn->setObjectName("rtlSearchListAllButton");
    listAllBtn->setCursor(Qt::PointingHandCursor);
    listAllBtn->setFixedHeight(30);
    toolbarRow->addWidget(listAllBtn);
    root->addLayout(toolbarRow);

    // Subtle status line
    statusLabel_ = new QLabel(QStringLiteral("输入关键字即可在源码中实时高亮，按回车跳转到下一处匹配"), this);
    statusLabel_->setObjectName("caption");
    root->addWidget(statusLabel_);

    // Row 3: Studio-native card panel for all matches (expanded on demand)
    resultsPanel_ = new QFrame(this);
    resultsPanel_->setObjectName("tablePanel");
    resultsPanel_->setFrameShape(QFrame::Box);
    resultsPanel_->setLineWidth(1);
    auto* panelLay = new QVBoxLayout(resultsPanel_);
    panelLay->setContentsMargins(0, 0, 0, 0);
    panelLay->setSpacing(0);

    auto* headerWrap = new QWidget(resultsPanel_);
    headerWrap->setObjectName("statisticsTitleBar");
    auto* headerLay = new QHBoxLayout(headerWrap);
    headerLay->setContentsMargins(12, 8, 10, 8);
    headerLay->setSpacing(8);
    resultsTitle_ = new QLabel(QStringLiteral("匹配结果"), headerWrap);
    resultsTitle_->setObjectName("statisticsPanelTitle");
    auto* collapseBtn = new QPushButton(QStringLiteral("收起"), headerWrap);
    collapseBtn->setFixedHeight(24);
    collapseBtn->setCursor(Qt::PointingHandCursor);
    headerLay->addWidget(resultsTitle_, 1);
    headerLay->addWidget(collapseBtn);
    panelLay->addWidget(headerWrap);

    resultsTable_ = new QTableWidget(0, 3, resultsPanel_);
    resultsTable_->setObjectName("rtlSearchResultsTable");
    resultsTable_->setHorizontalHeaderLabels({QStringLiteral("文件"), QStringLiteral("行号"), QStringLiteral("匹配代码")});
    resultsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    resultsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    resultsTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    resultsTable_->setAlternatingRowColors(true);
    resultsTable_->setShowGrid(false);
    resultsTable_->verticalHeader()->hide();
    resultsTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    resultsTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    resultsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    resultsTable_->setColumnWidth(0, 165);
    resultsTable_->setMinimumHeight(210);
    panelLay->addWidget(resultsTable_, 1);
    resultsPanel_->setVisible(false);
    root->addWidget(resultsPanel_, 1);

    auto runStep = [this](bool backward) {
        const auto q = queryEdit_->text();
        if (q.isEmpty()) {
            statusLabel_->setText(QStringLiteral("请输入要查找的关键字。"));
            return;
        }
        recordHistory(q);
        if (callbacks_.findStep) {
            const auto [curIdx, total] = callbacks_.findStep(
                q, backward, wholeWordChip_->isChecked(),
                matchCaseChip_->isChecked(), wrapChip_->isChecked());
            if (total <= 0) {
                matchBadge_->setText(QStringLiteral("0 处"));
                statusLabel_->setText(QStringLiteral("当前文件中未找到“%1”，可切换到“整个工程”范围检索。").arg(q));
            } else if (curIdx <= 0) {
                matchBadge_->setText(QStringLiteral("%1 处").arg(total));
                statusLabel_->setText(QStringLiteral("已到达文件边界（当前文件共 %1 处匹配）。").arg(total));
            } else {
                matchBadge_->setText(QStringLiteral("%1 / %2").arg(curIdx).arg(total));
                statusLabel_->setText(QStringLiteral("当前文件：第 %1 / %2 处匹配").arg(curIdx).arg(total));
            }
        }
    };

    connect(nextBtn, &QPushButton::clicked, this, [runStep] { runStep(false); });
    connect(prevBtn, &QPushButton::clicked, this, [runStep] { runStep(true); });
    connect(queryEdit_, &QLineEdit::returnPressed, this, [runStep] { runStep(false); });
    connect(listAllBtn, &QPushButton::clicked, this, [this] { runScopeSearch(); });

    auto onOptionsChanged = [this] {
        updateLiveCounter();
        if (resultsPanel_->isVisible() && !queryEdit_->text().isEmpty()) {
            runScopeSearch();
        }
    };
    connect(queryEdit_, &QLineEdit::textChanged, this, onOptionsChanged);
    connect(wholeWordChip_, &QPushButton::toggled, this, onOptionsChanged);
    connect(matchCaseChip_, &QPushButton::toggled, this, onOptionsChanged);

    connect(historyBtn_, &QPushButton::clicked, this, [this, isDark] {
        auto* menu = new QMenu(this);
        polishRoundedMenuPopup(menu);
        menu->setStyleSheet(isDark
            ? QStringLiteral(
                "QMenu { background-color: #1E212A; border: 1px solid #3D4456; border-radius: 6px; padding: 4px; color: #F2F4F8; }"
                "QMenu::item { background-color: transparent; padding: 5px 16px; border-radius: 4px; }"
                "QMenu::item:selected { background-color: #0A84FF; color: #FFFFFF; }")
            : QStringLiteral(
                "QMenu { background-color: #FFFFFF; border: 1px solid #C5C5CB; border-radius: 6px; padding: 4px; color: #1D1D1F; }"
                "QMenu::item { background-color: transparent; padding: 5px 16px; border-radius: 4px; }"
                "QMenu::item:selected { background-color: #0A84FF; color: #FFFFFF; }"));
        if (history_.isEmpty()) {
            auto* emptyAct = menu->addAction(QStringLiteral("暂无最近查找记录"));
            emptyAct->setEnabled(false);
        } else {
            for (const auto& item : history_) {
                auto* act = menu->addAction(item);
                connect(act, &QAction::triggered, this, [this, item] {
                    queryEdit_->setText(item);
                    queryEdit_->selectAll();
                    queryEdit_->setFocus();
                });
            }
        }
        menu->popup(historyBtn_->mapToGlobal(QPoint(0, historyBtn_->height() + 4)));
        connect(menu, &QMenu::aboutToHide, menu, &QObject::deleteLater);
    });

    connect(collapseBtn, &QPushButton::clicked, this, [this] {
        resultsPanel_->setVisible(false);
        adjustSize();
    });

    auto jumpRow = [this](int row) {
        if (row < 0 || row >= lastHits_.size() || !callbacks_.jumpToHit) return;
        callbacks_.jumpToHit(lastHits_[row], queryEdit_->text(),
                             wholeWordChip_->isChecked(), matchCaseChip_->isChecked());
    };
    connect(resultsTable_, &QTableWidget::cellClicked, this, [jumpRow](int row, int) { jumpRow(row); });
    connect(resultsTable_, &QTableWidget::cellDoubleClicked, this, [jumpRow](int row, int) { jumpRow(row); });

    adjustSize();
    applyNativeWindowTheme(this, isDark);
}

void RtlSearchDialog::setInitialQuery(const QString& query) {
    if (!query.trimmed().isEmpty()) {
        queryEdit_->setText(query.trimmed());
    }
    focusQueryInput();
    updateLiveCounter();
}

void RtlSearchDialog::focusQueryInput() {
    queryEdit_->setFocus();
    queryEdit_->selectAll();
}

void RtlSearchDialog::closeEvent(QCloseEvent* event) {
    if (callbacks_.onClosed) callbacks_.onClosed();
    QDialog::closeEvent(event);
}

void RtlSearchDialog::recordHistory(const QString& query) {
    if (query.isEmpty()) return;
    history_.removeAll(query);
    history_.prepend(query);
    while (history_.size() > 12) history_.removeLast();
}

void RtlSearchDialog::updateLiveCounter() {
    const auto q = queryEdit_->text();
    if (callbacks_.liveHighlight) {
        callbacks_.liveHighlight(q, wholeWordChip_->isChecked(), matchCaseChip_->isChecked());
    }
    if (q.isEmpty()) {
        matchBadge_->setText(QStringLiteral("0 处"));
        statusLabel_->setText(QStringLiteral("输入关键字即可在源码中实时高亮，按回车跳转到下一处匹配"));
        return;
    }
    const int n = callbacks_.countCurrent
        ? callbacks_.countCurrent(q, wholeWordChip_->isChecked(), matchCaseChip_->isChecked())
        : 0;
    matchBadge_->setText(QStringLiteral("%1 处").arg(n));
    statusLabel_->setText(n > 0
        ? QStringLiteral("当前文件实时匹配 %1 处，按回车跳转或点击“列出全部”查看明细").arg(n)
        : QStringLiteral("当前文件无匹配，可切换到“已打开文件”或“整个工程”查看"));
}

void RtlSearchDialog::runScopeSearch() {
    const auto q = queryEdit_->text();
    if (q.isEmpty()) {
        statusLabel_->setText(QStringLiteral("请输入要查找的关键字。"));
        return;
    }
    recordHistory(q);
    QList<RtlSearchHit> hits;
    QString scopeLabel;
    if (searchScope_ == 0) {
        scopeLabel = QStringLiteral("当前文件");
        if (callbacks_.findInCurrent) {
            hits = callbacks_.findInCurrent(q, wholeWordChip_->isChecked(), matchCaseChip_->isChecked());
        }
    } else if (searchScope_ == 1) {
        scopeLabel = QStringLiteral("已打开文件");
        if (callbacks_.findInOpenFiles) {
            hits = callbacks_.findInOpenFiles(q, wholeWordChip_->isChecked(), matchCaseChip_->isChecked());
        }
    } else {
        scopeLabel = QStringLiteral("整个工程");
        if (callbacks_.findInProject) {
            hits = callbacks_.findInProject(q, wholeWordChip_->isChecked(), matchCaseChip_->isChecked());
        }
    }
    showResults(scopeLabel, q, hits);
}

void RtlSearchDialog::showResults(const QString& scopeLabel, const QString& query,
                                  const QList<RtlSearchHit>& hits) {
    lastHits_ = hits;
    QSet<QString> uniqueFiles;
    resultsTable_->setRowCount(hits.size());
    QFont monoFont(QStringLiteral("SF Mono"));
    monoFont.setStyleHint(QFont::Monospace);
    monoFont.setPointSize(12);
    for (int i = 0; i < hits.size(); ++i) {
        const auto& h = hits[i];
        uniqueFiles.insert(h.filePath);
        auto* fileItem = new QTableWidgetItem(h.fileName);
        fileItem->setToolTip(h.filePath);
        auto* lineItem = new QTableWidgetItem(QString::number(h.line));
        lineItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        auto* codeItem = new QTableWidgetItem(h.lineText.trimmed());
        codeItem->setFont(monoFont);
        codeItem->setToolTip(h.lineText);
        resultsTable_->setItem(i, 0, fileItem);
        resultsTable_->setItem(i, 1, lineItem);
        resultsTable_->setItem(i, 2, codeItem);
    }
    resultsTitle_->setText(QStringLiteral("%1 · “%2” 共 %3 处（%4 个文件）")
        .arg(scopeLabel, query).arg(hits.size()).arg(uniqueFiles.size()));
    statusLabel_->setText(QStringLiteral("已在%1中找到 %2 处匹配，点击结果行即可直达源码位置。")
        .arg(scopeLabel).arg(hits.size()));
    if (!resultsPanel_->isVisible()) {
        resultsPanel_->setVisible(true);
        resize(std::max(width(), 680), std::max(height(), 460));
    }
}

} // namespace fpga::gui
