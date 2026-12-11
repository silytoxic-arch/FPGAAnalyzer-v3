#include "gui/studio_widgets.h"
#include "gui/win32_window_theme.h"
#include <QAbstractItemView>
#include <QApplication>
#include <QEnterEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QListView>
#include <QMenu>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QRegularExpression>
#include <QTextBlock>
#include <QResizeEvent>
#include <QTextFormat>
#include <algorithm>

namespace fpga::gui {
RuleSetComboBox::RuleSetComboBox(QWidget* parent):QComboBox(parent) {
    addItem(QStringLiteral("GJB 10157—2021"),QStringLiteral("GJB10157-2021"));
    addItem(QStringLiteral("GJB 9765—2020"),QStringLiteral("GJB9765-2020"));
    setMinimumSize(195,26);setMaximumHeight(28);setAccessibleName(tr("分析规则集"));
    popup_=new QFrame(this,Qt::Popup|Qt::FramelessWindowHint|Qt::NoDropShadowWindowHint);
    popup_->setObjectName("ruleSetPopup");popup_->setAccessibleName(tr("选择规则集"));
    popup_->setAttribute(Qt::WA_TranslucentBackground,true);
    popup_->setAutoFillBackground(false);
    auto* outerLay=new QVBoxLayout(popup_);outerLay->setContentsMargins(0,0,0,0);outerLay->setSpacing(0);
    auto* card=new QFrame(popup_);card->setObjectName("ruleSetPopupCard");
    outerLay->addWidget(card);
    auto* layout=new QVBoxLayout(card);layout->setContentsMargins(6,6,6,6);layout->setSpacing(4);
    for(int i=0;i<2;++i) {
        auto* button=new QPushButton(card);button->setObjectName("ruleOption");button->setCheckable(true);
        button->setMinimumHeight(62);button->setAccessibleName(itemText(i)+(i==0?" · Verilog / SystemVerilog":" · VHDL"));
        auto* row=new QHBoxLayout(button);row->setContentsMargins(13,9,13,9);row->setSpacing(12);
        auto* symbol=new QLabel(i==0?QStringLiteral("‹›"):QStringLiteral("⋈"));symbol->setObjectName("ruleOptionSymbol");symbol->setFixedWidth(25);
        auto* texts=new QVBoxLayout;texts->setSpacing(3);
        auto* title=new QLabel(itemText(i));title->setObjectName("ruleOptionTitle");
        auto* subtitle=new QLabel(i==0?QStringLiteral("Verilog / SystemVerilog"):QStringLiteral("VHDL"));subtitle->setObjectName("ruleOptionSubtitle");
        texts->addWidget(title);texts->addWidget(subtitle);
        auto* check=new QLabel;check->setObjectName("ruleOptionCheck");check->setFixedWidth(18);
        row->addWidget(symbol);row->addLayout(texts,1);row->addWidget(check);
        for(auto* label:button->findChildren<QLabel*>())label->setAttribute(Qt::WA_TransparentForMouseEvents);
        button->installEventFilter(this);options_.push_back(button);layout->addWidget(button);
        connect(button,&QPushButton::clicked,this,[this,i]{setCurrentIndex(i);hidePopup();setFocus(Qt::PopupFocusReason);});
    }
    connect(this,&QComboBox::currentIndexChanged,this,[this]{update();});
}
void RuleSetComboBox::setDark(bool dark) {
    dark_=dark;auto colors=palette();colors.setColor(QPalette::Window,QColor(dark?"#111113":"#f5f5f7"));colors.setColor(QPalette::Base,QColor(dark?"#1c1c1e":"#ffffff"));colors.setColor(QPalette::Text,QColor(dark?"#f5f5f7":"#1d1d1f"));colors.setColor(QPalette::Highlight,QColor(dark?"#72b7ff":"#0066cc"));setPalette(colors);popup_->setPalette(colors);popup_->setStyleSheet(studioStyleSheet(dark));update();
}
void RuleSetComboBox::showPopup() {
    if(!isEnabled())return;
    for(int i=0;i<options_.size();++i){options_[i]->setChecked(i==currentIndex());options_[i]->findChild<QLabel*>("ruleOptionCheck")->setText(i==currentIndex()?QStringLiteral("✓"):QString{});}
    popup_->setPalette(palette());popup_->setStyleSheet(studioStyleSheet(dark_));popup_->setFixedSize(std::max(width(),300),140);
    auto point=mapToGlobal(QPoint(0,height()+6));
    if(const auto* activeScreen=screen()?screen():QApplication::primaryScreen()) {
        const auto available=activeScreen->availableGeometry();
        point.setX(std::clamp(point.x(),available.left(),std::max(available.left(),available.right()-popup_->width())));
        if(point.y()+popup_->height()>available.bottom())point.setY(mapToGlobal(QPoint(0,0)).y()-popup_->height()-6);
    }
    popup_->move(point);popup_->ensurePolished();popup_->layout()->activate();popup_->show();disableNativePopupSquareFrame(popup_);options_[std::max(0,currentIndex())]->setFocus(Qt::PopupFocusReason);update();
}
void RuleSetComboBox::mousePressEvent(QMouseEvent* event) {
    if(event->button()==Qt::LeftButton){setFocus(Qt::MouseFocusReason);if(popup_->isVisible())hidePopup();else showPopup();event->accept();return;}
    QComboBox::mousePressEvent(event);
}
void RuleSetComboBox::keyPressEvent(QKeyEvent* event) {
    if(event->key()==Qt::Key_Space||event->key()==Qt::Key_Return||event->key()==Qt::Key_Enter||event->key()==Qt::Key_Down){showPopup();event->accept();return;}
    if(event->key()==Qt::Key_Escape){hidePopup();event->accept();return;}
    QComboBox::keyPressEvent(event);
}
void RuleSetComboBox::hidePopup(){popup_->hide();QComboBox::hidePopup();update();}
bool RuleSetComboBox::eventFilter(QObject* object,QEvent* event) {
    if(event->type()==QEvent::KeyPress){auto* key=static_cast<QKeyEvent*>(event);auto* button=qobject_cast<QPushButton*>(object);const auto index=options_.indexOf(button);
        if(key->key()==Qt::Key_Escape){hidePopup();setFocus();return true;}
        if(key->key()==Qt::Key_Up||key->key()==Qt::Key_Down){options_[(index+(key->key()==Qt::Key_Down?1:options_.size()-1))%options_.size()]->setFocus();return true;}
        if(key->key()==Qt::Key_Home||key->key()==Qt::Key_End){options_[key->key()==Qt::Key_Home?0:options_.size()-1]->setFocus();return true;}
        if(key->key()==Qt::Key_Return||key->key()==Qt::Key_Enter){button->click();return true;}
    }
    return QComboBox::eventFilter(object,event);
}
void RuleSetComboBox::paintEvent(QPaintEvent*) {
    const bool dark=dark_;
    QPainter painter(this);painter.setRenderHint(QPainter::Antialiasing);
    const QColor border=hasFocus()||popup_->isVisible()?QColor("#0A84FF"):QColor(dark?"#3E4456":"#C5C5CB");
    painter.setPen(QPen(border,hasFocus()||popup_->isVisible()?1.4:1.0));
    painter.setBrush(QColor(dark?"#262933":"#FFFFFF"));
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.8,0.8,-0.8,-0.8),4.5,4.5);
    painter.setOpacity(isEnabled()?1.0:0.5);
    auto labelFont=font();labelFont.setPixelSize(11);labelFont.setWeight(QFont::Medium);painter.setFont(labelFont);
    painter.setPen(QColor(dark?"#F2F4F8":"#1D1D1F"));
    const QString text = itemText(currentIndex()) + (currentIndex()==0?QStringLiteral(" (Verilog)"):QStringLiteral(" (VHDL)"));
    const QRect textRect(8,0,std::max(0,width()-32),height());
    painter.drawText(textRect,Qt::AlignVCenter|Qt::AlignLeft,fontMetrics().elidedText(text,Qt::ElideRight,textRect.width()));
    // Native macOS blue chevron capsule matching reference EDA controls
    const QRectF cap(width()-20.0,(height()-16.0)/2.0,15.0,16.0);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor("#0A84FF"));
    painter.drawRoundedRect(cap,3.2,3.2);
    QPainterPath chev;
    const double cx=cap.center().x(), cy=cap.center().y();
    chev.moveTo(cx-2.8,cy-1.6);chev.lineTo(cx,cy-4.2);chev.lineTo(cx+2.8,cy-1.6);
    chev.moveTo(cx-2.8,cy+1.6);chev.lineTo(cx,cy+4.2);chev.lineTo(cx+2.8,cy+1.6);
    painter.setPen(QPen(Qt::white,1.25,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    painter.drawPath(chev);
}

StudioComboBox::StudioComboBox(QWidget* parent) : QComboBox(parent) {
    setMinimumHeight(24);
    setMaximumHeight(28);
    setCursor(Qt::PointingHandCursor);
    popup_ = new QFrame(this, Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    popup_->setObjectName(QStringLiteral("studioComboPopup"));
    popup_->setAttribute(Qt::WA_TranslucentBackground, true);
    popup_->setAutoFillBackground(false);
    popup_->installEventFilter(this);

    auto* outerLay = new QVBoxLayout(popup_);
    outerLay->setContentsMargins(0, 0, 0, 0);
    outerLay->setSpacing(0);

    card_ = new QFrame(popup_);
    card_->setObjectName(QStringLiteral("studioComboPopupCard"));
    outerLay->addWidget(card_);

    auto* cardLay = new QVBoxLayout(card_);
    cardLay->setContentsMargins(5, 5, 5, 5);
    cardLay->setSpacing(0);

    scrollArea_ = new QScrollArea(card_);
    scrollArea_->setObjectName(QStringLiteral("studioComboScroll"));
    scrollArea_->setFrameShape(QFrame::NoFrame);
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scrollArea_->viewport()->setAutoFillBackground(false);

    optionsHost_ = new QWidget(scrollArea_);
    optionsHost_->setObjectName(QStringLiteral("studioComboHost"));
    optionsLayout_ = new QVBoxLayout(optionsHost_);
    optionsLayout_->setContentsMargins(0, 0, 0, 0);
    optionsLayout_->setSpacing(2);
    scrollArea_->setWidget(optionsHost_);
    cardLay->addWidget(scrollArea_);

    connect(this, &QComboBox::currentIndexChanged, this, [this] { update(); });
}

void StudioComboBox::setDark(bool dark) {
    hasExplicitDark_ = true;
    dark_ = dark;
    update();
}

bool StudioComboBox::effectiveDark() const {
    if (hasExplicitDark_) return dark_;
    const QWidget* ref = window() ? window() : this;
    return ref->palette().color(QPalette::Window).lightness() < 128;
}

void StudioComboBox::rebuildPopupOptions() {
    for (auto* btn : options_) {
        optionsLayout_->removeWidget(btn);
        btn->deleteLater();
    }
    options_.clear();

    const int itemCount = count();
    const int cur = currentIndex();
    for (int i = 0; i < itemCount; ++i) {
        auto* btn = new QPushButton(optionsHost_);
        btn->setObjectName(QStringLiteral("studioComboOption"));
        btn->setCheckable(true);
        btn->setChecked(i == cur);
        btn->setFixedHeight(32);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setAccessibleName(itemText(i));

        auto* row = new QHBoxLayout(btn);
        row->setContentsMargins(10, 0, 10, 0);
        row->setSpacing(8);
        auto* label = new QLabel(itemText(i), btn);
        label->setObjectName(i == cur ? QStringLiteral("studioComboOptionTextSelected")
                                      : QStringLiteral("studioComboOptionText"));
        auto* check = new QLabel(i == cur ? QStringLiteral("✓") : QString(), btn);
        check->setObjectName(QStringLiteral("studioComboOptionCheck"));
        check->setFixedWidth(16);
        check->setAlignment(Qt::AlignCenter);
        row->addWidget(label, 1);
        row->addWidget(check);
        for (auto* child : btn->findChildren<QLabel*>()) {
            child->setAttribute(Qt::WA_TransparentForMouseEvents);
        }
        btn->installEventFilter(this);
        optionsLayout_->addWidget(btn);
        options_.push_back(btn);
        connect(btn, &QPushButton::clicked, this, [this, i] {
            setCurrentIndex(i);
            hidePopup();
            setFocus(Qt::PopupFocusReason);
        });
    }
}

void StudioComboBox::showPopup() {
    if (!isEnabled() || count() == 0) return;
    const bool dark = effectiveDark();
    rebuildPopupOptions();
    popup_->setStyleSheet(studioStyleSheet(dark));

    const QFontMetrics fm(font());
    int maxTextWidth = 0;
    for (int i = 0; i < count(); ++i) {
        maxTextWidth = std::max(maxTextWidth, fm.horizontalAdvance(itemText(i)));
    }
    const int visibleRows = std::min(count(), 10);
    const bool needsScroll = count() > 10;
    const int popupWidth = std::max(width(), maxTextWidth + (needsScroll ? 68 : 54));
    const int contentHeight = visibleRows * 32 + std::max(0, visibleRows - 1) * 2;
    const int popupHeight = contentHeight + 12;

    int finalWidth = popupWidth;
    auto point = mapToGlobal(QPoint(0, height() + 4));
    if (const auto* activeScreen = screen() ? screen() : QApplication::primaryScreen()) {
        const auto available = activeScreen->availableGeometry();
        finalWidth = std::min(finalWidth, std::max(180, available.width() - 24));
        point.setX(std::clamp(point.x(), available.left() + 8,
            std::max(available.left() + 8, available.right() - finalWidth - 8)));
        if (point.y() + popupHeight > available.bottom() - 8) {
            point.setY(std::max(available.top() + 8, mapToGlobal(QPoint(0, 0)).y() - popupHeight - 4));
        }
    }
    popup_->setFixedSize(finalWidth, popupHeight);
    popup_->move(point);
    popup_->ensurePolished();
    popup_->layout()->activate();
    popup_->show();
    disableNativePopupSquareFrame(popup_);
    if (!options_.isEmpty()) {
        const int idx = std::clamp(currentIndex(), 0, static_cast<int>(options_.size()) - 1);
        options_[idx]->setFocus(Qt::PopupFocusReason);
        scrollArea_->ensureWidgetVisible(options_[idx], 0, 8);
    }
    update();
}

void StudioComboBox::hidePopup() {
    if (popup_) popup_->hide();
    QComboBox::hidePopup();
    update();
}

void StudioComboBox::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        setFocus(Qt::MouseFocusReason);
        if (popup_->isVisible()) hidePopup();
        else showPopup();
        event->accept();
        return;
    }
    QComboBox::mousePressEvent(event);
}

void StudioComboBox::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Space || event->key() == Qt::Key_Return ||
        event->key() == Qt::Key_Enter || event->key() == Qt::Key_Down) {
        showPopup();
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        hidePopup();
        event->accept();
        return;
    }
    QComboBox::keyPressEvent(event);
}

void StudioComboBox::enterEvent(QEnterEvent* event) {
    hovered_ = true;
    update();
    QComboBox::enterEvent(event);
}

void StudioComboBox::leaveEvent(QEvent* event) {
    hovered_ = false;
    update();
    QComboBox::leaveEvent(event);
}

bool StudioComboBox::eventFilter(QObject* object, QEvent* event) {
    if (object == popup_ && event->type() == QEvent::Hide) {
        update();
    } else if (event->type() == QEvent::KeyPress && !options_.isEmpty()) {
        auto* key = static_cast<QKeyEvent*>(event);
        auto* button = qobject_cast<QPushButton*>(object);
        const int index = options_.indexOf(button);
        if (key->key() == Qt::Key_Escape) {
            hidePopup();
            setFocus();
            return true;
        }
        if ((key->key() == Qt::Key_Up || key->key() == Qt::Key_Down) && index >= 0) {
            const int next = (index + (key->key() == Qt::Key_Down ? 1 : options_.size() - 1)) % options_.size();
            options_[next]->setFocus();
            scrollArea_->ensureWidgetVisible(options_[next], 0, 8);
            return true;
        }
        if (key->key() == Qt::Key_Home || key->key() == Qt::Key_End) {
            const int target = key->key() == Qt::Key_Home ? 0 : options_.size() - 1;
            options_[target]->setFocus();
            scrollArea_->ensureWidgetVisible(options_[target], 0, 8);
            return true;
        }
        if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) && button) {
            button->click();
            return true;
        }
    }
    return QComboBox::eventFilter(object, event);
}

void StudioComboBox::paintEvent(QPaintEvent*) {
    const bool dark = effectiveDark();
    const bool open = popup_ && popup_->isVisible();
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);

    const QColor border = (hasFocus() || open)
        ? QColor(dark ? "#4DA3FF" : "#0A84FF")
        : hovered_
            ? QColor(dark ? "#4B536A" : "#A6A6AE")
            : QColor(dark ? "#353C4E" : "#C5C5CB");
    const QColor bg = isEnabled()
        ? QColor(dark ? "#242731" : "#FFFFFF")
        : QColor(dark ? "#1B1D24" : "#F2F2F5");
    painter.setPen(QPen(border, (hasFocus() || open) ? 1.4 : 1.0));
    painter.setBrush(bg);
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.8, 0.8, -0.8, -0.8), 4.5, 4.5);

    painter.setOpacity(isEnabled() ? 1.0 : 0.5);
    painter.setPen(QColor(dark ? "#F2F4F8" : "#1D1D1F"));
    const QRect textRect(8, 0, std::max(0, width() - 28), height());
    const QString shown = fontMetrics().elidedText(currentText(), Qt::ElideRight, textRect.width());
    painter.drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft, shown);

    // Compact native macOS blue double-chevron capsule matching reference EDA controls
    const QRectF cap(width() - 19.0, (height() - 15.0) / 2.0, 14.0, 15.0);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(isEnabled() ? (dark ? "#0A84FF" : "#0A84FF") : "#AEAEB2"));
    painter.drawRoundedRect(cap, 3.0, 3.0);
    QPainterPath chev;
    const double cx = cap.center().x(), cy = cap.center().y();
    chev.moveTo(cx - 2.6, cy - 1.5); chev.lineTo(cx, cy - 3.9); chev.lineTo(cx + 2.6, cy - 1.5);
    chev.moveTo(cx - 2.6, cy + 1.5); chev.lineTo(cx, cy + 3.9); chev.lineTo(cx + 2.6, cy + 1.5);
    painter.setPen(QPen(Qt::white, 1.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(chev);
}
HdlHighlighter::HdlHighlighter(QTextDocument* document):QSyntaxHighlighter(document){}
void HdlHighlighter::setDark(bool dark){dark_=dark;rehighlight();}
void HdlHighlighter::highlightBlock(const QString& text) {
    static const QRegularExpression keyword(QStringLiteral(R"(\b(module|endmodule|input|output|inout|wire|reg|logic|always|always_ff|always_comb|always_latch|assign|begin|end|if|else|elsif|posedge|negedge|parameter|localparam|case|casex|casez|endcase|default|generate|endgenerate|function|endfunction|task|endtask|for|while|entity|architecture|signal|variable|constant|process|then|is|of|port|generic|component|library|use|when|others|downto|to|std_logic|std_logic_vector|rising_edge|falling_edge)\b)"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression number(QStringLiteral(R"(\b[0-9]+(?:'[sS]?[bBoOdDhH][a-fA-F0-9_xXzZ?]+)?)"));

    QTextCharFormat keywordFmt;
    keywordFmt.setForeground(QColor(dark_ ? "#C678DD" : "#9B2393"));
    QTextCharFormat numberFmt;
    numberFmt.setForeground(QColor(dark_ ? "#61AFEF" : "#1C00CF"));
    QTextCharFormat stringFmt;
    stringFmt.setForeground(QColor(dark_ ? "#E5C07B" : "#C41A16"));
    QTextCharFormat lineCommentFmt;
    lineCommentFmt.setForeground(QColor(dark_ ? "#7F8C98" : "#5D6C79"));
    QTextCharFormat blockCommentFmt;
    blockCommentFmt.setForeground(QColor(dark_ ? "#98b7a0" : "#65756a"));

    auto highlightCodeSpan = [&](int start, int length) {
        if (length <= 0) return;
        const QString slice = text.mid(start, length);
        for (auto it = keyword.globalMatch(slice); it.hasNext();) {
            const auto m = it.next();
            setFormat(start + m.capturedStart(), m.capturedLength(), keywordFmt);
        }
        for (auto it = number.globalMatch(slice); it.hasNext();) {
            const auto m = it.next();
            setFormat(start + m.capturedStart(), m.capturedLength(), numberFmt);
        }
    };

    const int n = static_cast<int>(text.size());
    bool inBlock = previousBlockState() == 1;
    setCurrentBlockState(0);

    int i = 0;
    int codeStart = inBlock ? -1 : 0;
    int blockStart = inBlock ? 0 : -1;

    while (i < n) {
        if (inBlock) {
            if (i + 1 < n && text[i] == QLatin1Char('*') && text[i + 1] == QLatin1Char('/')) {
                i += 2;
                setFormat(blockStart, i - blockStart, blockCommentFmt);
                inBlock = false;
                blockStart = -1;
                codeStart = i;
                continue;
            }
            ++i;
            continue;
        }

        const QChar ch = text[i];
        const QChar next = (i + 1 < n) ? text[i + 1] : QChar();

        // Single-line comments (// or --): consume to end of line so //*** never starts a block comment.
        if ((ch == QLatin1Char('/') && next == QLatin1Char('/')) ||
            (ch == QLatin1Char('-') && next == QLatin1Char('-'))) {
            if (codeStart >= 0 && i > codeStart) highlightCodeSpan(codeStart, i - codeStart);
            setFormat(i, n - i, lineCommentFmt);
            codeStart = -1;
            i = n;
            break;
        }

        // Multi-line block comment start: /*
        if (ch == QLatin1Char('/') && next == QLatin1Char('*')) {
            if (codeStart >= 0 && i > codeStart) highlightCodeSpan(codeStart, i - codeStart);
            codeStart = -1;
            inBlock = true;
            blockStart = i;
            i += 2;
            continue;
        }

        // String literal: "..." (ignore // or /* inside strings)
        if (ch == QLatin1Char('"')) {
            if (codeStart >= 0 && i > codeStart) highlightCodeSpan(codeStart, i - codeStart);
            const int strStart = i++;
            while (i < n) {
                if (text[i] == QLatin1Char('\\') && i + 1 < n) {
                    i += 2;
                    continue;
                }
                if (text[i] == QLatin1Char('"')) {
                    ++i;
                    break;
                }
                ++i;
            }
            setFormat(strStart, i - strStart, stringFmt);
            codeStart = i;
            continue;
        }

        ++i;
    }

    if (inBlock) {
        setFormat(blockStart, n - blockStart, blockCommentFmt);
        setCurrentBlockState(1);
    } else if (codeStart >= 0 && n > codeStart) {
        highlightCodeSpan(codeStart, n - codeStart);
    }
}
namespace {
class Gutter final : public QWidget {
public:
    explicit Gutter(SourceEditor* editor) : QWidget(editor), editor_(editor) {
        setObjectName("sourceGutter");
        setCursor(Qt::PointingHandCursor);
    }
    void paintEvent(QPaintEvent* e) override { editor_->paintGutter(e); }
    void mousePressEvent(QMouseEvent* e) override {
        if (e->button() == Qt::LeftButton) {
            editor_->selectLineAtY(static_cast<int>(e->position().y()));
            e->accept();
            return;
        }
        QWidget::mousePressEvent(e);
    }
private:
    SourceEditor* editor_;
};
}
SourceEditor::SourceEditor(QWidget* parent):QPlainTextEdit(parent) {
    gutter_=new Gutter(this);highlighter_=new HdlHighlighter(document());
    setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    connect(this,&QPlainTextEdit::blockCountChanged,this,[this]{setViewportMargins(gutterWidth(),0,0,0);});
    connect(this,&QPlainTextEdit::updateRequest,this,[this](const QRect& r,int dy){if(dy)gutter_->scroll(0,dy);else gutter_->update(0,r.y(),gutter_->width(),r.height());});
    connect(this,&QPlainTextEdit::cursorPositionChanged,this,[this]{highlightLine();});
    connect(this,&QPlainTextEdit::selectionChanged,this,[this]{highlightLine();});
    connect(this,&QPlainTextEdit::textChanged,this,[this]{highlightLine();});
    setViewportMargins(gutterWidth(),0,0,0);setTabStopDistance(fontMetrics().horizontalAdvance(' ')*4);
    setDark(false);
}
void SourceEditor::setEditorFont(const QFont& f) {
    QPlainTextEdit::setFont(f);
    if (document()) document()->setDefaultFont(f);
    if (gutter_) gutter_->setFont(f);
    setViewportMargins(gutterWidth(), 0, 0, 0);
    setTabStopDistance(fontMetrics().horizontalAdvance(' ') * 4);
    if (gutter_) gutter_->update();
    viewport()->update();
}
void SourceEditor::selectLineAtY(int y) {
    auto block = firstVisibleBlock();
    while (block.isValid()) {
        const auto geom = blockBoundingGeometry(block).translated(contentOffset());
        if (y >= geom.top() && y <= geom.bottom()) {
            QTextCursor cursor(block);
            setTextCursor(cursor);
            setFocus(Qt::MouseFocusReason);
            break;
        }
        if (geom.top() > y) break;
        block = block.next();
    }
}
int SourceEditor::gutterWidth()const{return 30+fontMetrics().horizontalAdvance('9')*std::max(2,static_cast<int>(QString::number(blockCount()).size()));}
void SourceEditor::resizeEvent(QResizeEvent* event){QPlainTextEdit::resizeEvent(event);const auto r=contentsRect();gutter_->setGeometry(r.left(),r.top(),gutterWidth(),r.height());}
void SourceEditor::setDark(bool dark){
    dark_=dark;
    QPalette pal = palette();
    const QColor selBg(dark_ ? "#38BDF8" : "#7DD3FC");
    const QColor selFg(dark_ ? "#0B1120" : "#0F172A");
    pal.setColor(QPalette::Highlight, selBg);
    pal.setColor(QPalette::HighlightedText, selFg);
    pal.setColor(QPalette::Inactive, QPalette::Highlight, QColor(dark_ ? "#1E4D6B" : "#BAE6FD"));
    pal.setColor(QPalette::Inactive, QPalette::HighlightedText, QColor(dark_ ? "#E2E8F0" : "#0F172A"));
    setPalette(pal);
    highlighter_->setDark(dark);
    gutter_->update();
    highlightLine();
}
void SourceEditor::setDiagnostics(const QMap<int, int>& lineSeverities){diagnostics_=lineSeverities;gutter_->update();highlightLine();}
void SourceEditor::setSearchHighlight(const QString& query, bool matchCase, bool wholeWord,
                                      int activeStart, int activeLength) {
    searchQuery_ = query;
    searchMatchCase_ = matchCase;
    searchWholeWord_ = wholeWord;
    searchActiveStart_ = activeStart;
    searchActiveLength_ = activeLength;
    highlightLine();
}
void SourceEditor::clearSearchHighlight() {
    if (searchQuery_.isEmpty() && searchActiveStart_ < 0) return;
    searchQuery_.clear();
    searchActiveStart_ = -1;
    searchActiveLength_ = 0;
    highlightLine();
}
void SourceEditor::highlightLine(){
    if (document()->isEmpty()) {
        setExtraSelections({});
        return;
    }
    QList<QTextEdit::ExtraSelection> selections;
    for(auto it=diagnostics_.cbegin();it!=diagnostics_.cend();++it){
        const auto block=document()->findBlockByLineNumber(it.key()-1);
        if(!block.isValid())continue;
        QTextEdit::ExtraSelection diag;
        const int rank=it.value();
        QColor tint=rank==1?(dark_?QColor(180,35,50,52):QColor(254,226,226,155))
                   :rank==2?(dark_?QColor(180,115,20,48):QColor(254,243,199,160))
                           :(dark_?QColor(40,95,165,42):QColor(219,234,254,130));
        diag.format.setBackground(tint);
        diag.format.setProperty(QTextFormat::FullWidthSelection,true);
        diag.cursor=QTextCursor(block);
        diag.cursor.clearSelection();
        selections.push_back(diag);
    }
    QTextEdit::ExtraSelection line;
    line.format.setBackground(QColor(dark_?"#173653":"#eaf2ff"));
    line.format.setProperty(QTextFormat::FullWidthSelection,true);
    line.cursor=textCursor();
    line.cursor.clearSelection();
    selections.push_back(line);

    // Smart occurrence highlighting when user selects a single HDL identifier
    if (searchQuery_.isEmpty()) {
        const QTextCursor selCur = textCursor();
        if (selCur.hasSelection()) {
            const QString selectedText = selCur.selectedText();
            static const QRegularExpression kIdentRe(QStringLiteral("^[A-Za-z_][A-Za-z0-9_$]{1,79}$"));
            if (kIdentRe.match(selectedText).hasMatch()) {
                QTextCursor scan(document());
                const int selStart = selCur.selectionStart();
                const int selEnd = selCur.selectionEnd();
                int occCount = 0;
                constexpr int kMaxOccurrences = 500;
                while (occCount < kMaxOccurrences) {
                    scan = document()->find(selectedText, scan,
                                            QTextDocument::FindWholeWords | QTextDocument::FindCaseSensitively);
                    if (scan.isNull()) break;
                    if (scan.selectionStart() == selStart && scan.selectionEnd() == selEnd) {
                        continue;
                    }
                    QTextEdit::ExtraSelection occ;
                    occ.format.setBackground(QColor(dark_ ? "#164E63" : "#CCFBF1"));
                    occ.format.setForeground(QColor(dark_ ? "#E0F2FE" : "#0F172A"));
                    occ.cursor = scan;
                    selections.push_back(occ);
                    ++occCount;
                }
            }
        }
    }

    if (!searchQuery_.isEmpty()) {
        QTextDocument::FindFlags flags;
        if (searchMatchCase_) flags |= QTextDocument::FindCaseSensitively;
        if (searchWholeWord_) flags |= QTextDocument::FindWholeWords;
        QTextCursor cursor(document());
        int matchCount = 0;
        constexpr int kMaxInlineHighlights = 2000;
        while (matchCount < kMaxInlineHighlights) {
            cursor = document()->find(searchQuery_, cursor, flags);
            if (cursor.isNull()) break;
            QTextEdit::ExtraSelection hit;
            const bool isActive = searchActiveStart_ >= 0 &&
                cursor.selectionStart() == searchActiveStart_ &&
                (cursor.selectionEnd() - cursor.selectionStart()) == searchActiveLength_;
            if (isActive) {
                hit.format.setBackground(QColor(dark_ ? "#22C55E" : "#4ADE80"));
                hit.format.setForeground(QColor(dark_ ? "#052E16" : "#0F172A"));
            } else {
                hit.format.setBackground(QColor(dark_ ? "#1E4620" : "#BBF7D0"));
                hit.format.setForeground(QColor(dark_ ? "#DCFCE7" : "#14532D"));
            }
            hit.cursor = cursor;
            selections.push_back(hit);
            ++matchCount;
        }
    }
    setExtraSelections(selections);
}
void SourceEditor::paintGutter(QPaintEvent* event){
    QPainter painter(gutter_);
    painter.setRenderHint(QPainter::Antialiasing,true);
    painter.fillRect(event->rect(),QColor(dark_?"#181B22":"#F6F7FA"));
    painter.setPen(QColor(dark_?"#2A2E3B":"#E2E5EE"));
    painter.drawLine(gutter_->width()-1,event->rect().top(),gutter_->width()-1,event->rect().bottom());
    auto block=firstVisibleBlock();
    int number=block.blockNumber();
    int top=qRound(blockBoundingGeometry(block).translated(contentOffset()).top());
    int bottom=top+qRound(blockBoundingRect(block).height());
    painter.setFont(font());
    while(block.isValid()&&top<=event->rect().bottom()){
        if(block.isVisible()&&bottom>=event->rect().top()){
            const int lineNo=number+1;
            const auto diagIt=diagnostics_.constFind(lineNo);
            if(diagIt!=diagnostics_.cend()){
                const int rank=diagIt.value();
                const QColor dot=rank==1?QColor(dark_?"#FF6961":"#D92D20")
                                :rank==2?QColor(dark_?"#FFD60A":"#D97706")
                                        :QColor(dark_?"#4DA3FF":"#0071E3");
                painter.setPen(Qt::NoPen);
                painter.setBrush(dot);
                const int cy=top+fontMetrics().height()/2;
                painter.drawEllipse(QPointF(8.0, static_cast<qreal>(cy)), 3.5, 3.5);
            }
            painter.setPen(QColor(dark_?"#6F778A":"#8C93A4"));
            painter.drawText(14,top,gutter_->width()-22,fontMetrics().height(),Qt::AlignRight,QString::number(lineNo));
        }
        block=block.next();top=bottom;bottom=top+qRound(blockBoundingRect(block).height());++number;
    }
}

QString studioStyleSheet(bool dark) {
    QString css=QStringLiteral(R"(
        QWidget { color: @ink; font-size: 12px; @uiFontDecl }
        QMainWindow, QWidget#workbench { background: @page; }
        QMenuBar { background: @chrome; color: @ink; border-bottom: 1px solid @border; padding: 1px 6px; spacing: 2px; }
        QMenuBar::item { background: transparent; padding: 4px 9px; border-radius: 4px; }
        QMenuBar::item:selected { background: @navHover; color: @ink; }
        QMenuBar::item:pressed { background: @selection; color: @accent; }

        /* V3 Native EDA Dock Chrome */
        QWidget#edaToolbar { background: @chrome; border-bottom: 1px solid @borderStrong; }
        QWidget#edaDockPanel, QWidget#navigation { background: @surface; border: 0; }
        QWidget#edaDockHeader { background: @dockHeader; border-bottom: 1px solid @border; min-height: 22px; max-height: 22px; }
        QLabel#edaDockTitle { background: transparent; color: @ink; font-size: 11px; font-weight: 600; }
        QToolButton#edaDockHeaderBtn { background: transparent; border: 0; border-radius: 3px; color: @secondary; padding: 1px 4px; font-size: 11px; min-width: 16px; max-height: 16px; }
        QToolButton#edaDockHeaderBtn:hover { background: @navHover; color: @ink; }
        QWidget#edaDockTabBar { background: @tabBarBg; border-top: 1px solid @border; min-height: 26px; max-height: 26px; }
        QPushButton[dockTab="true"] { background: @surface; color: @ink; border: 1px solid @border; border-radius: 4px; padding: 2px 10px; min-height: 18px; max-height: 20px; font-size: 11px; font-weight: 500; outline: 0; }
        QPushButton[dockTab="true"]:hover:!checked { background: @navHover; border-color: @borderStrong; }
        QPushButton[dockTab="true"]:checked { background: @primary; color: #FFFFFF; border: 1px solid @primary; font-weight: 600; }
        QWidget#edaFilterStrip { background: @dockHeader; border-bottom: 1px solid @border; min-height: 28px; }
        QWidget#edaSchematicStrip { background: @subtle; border-bottom: 1px solid @border; }
        QWidget#edaDialogHeader { background: @dockHeader; border-bottom: 1px solid @border; }
        QWidget#edaDialogFooter { background: @statusBarBg; border-top: 1px solid @border; }
        QLabel#edaStatusBadge { background: @surface; color: @ink; border: 1px solid @border; border-radius: 3px; padding: 1px 8px; font-size: 10.5px; font-weight: 600; }

        QLabel#brandTitle { font-size: 13px; font-weight: 700; }
        QLabel#caption { color: @secondary; font-size: 11px; }
        QLabel#heading { font-size: 13px; font-weight: 700; }
        QLabel#metricValue { font-size: 14px; font-weight: 700; }

        QHeaderView { background: @subtle; border: 0; }
        QTableCornerButton::section { background: @subtle; border: 0; }
        QComboBox { combobox-popup: 0; background: @surface; color: @ink; border: 1px solid @borderStrong; border-radius: 4px; padding: 2px 24px 2px 8px; min-height: 20px; }
        QComboBox:hover { border-color: @accent; }
        QComboBox:focus, QComboBox:on { border: 1.5px solid @accent; }
        QComboBox::drop-down { subcontrol-origin: padding; subcontrol-position: top right; border: 0; width: 22px; background: transparent; }
        QComboBox QAbstractItemView { background-color: @surface; color: @ink; border: 1px solid @borderStrong; border-radius: 6px; padding: 4px; outline: 0; selection-background-color: @selection; selection-color: @ink; }
        QComboBox QAbstractItemView::item { padding: 5px 10px; min-height: 18px; border-radius: 4px; background: transparent; color: @ink; }
        QComboBox QAbstractItemView::item:hover { background: @subtle; color: @ink; }
        QComboBox QAbstractItemView::item:selected { background: @selection; color: @ink; font-weight: 600; }

        QStatusBar { background: @statusBarBg; color: @ink; border-top: 1px solid @border; padding: 2px 8px; font-size: 11px; min-height: 22px; }
        QStatusBar::item { border: 0; }

        QPushButton { background: @surface; color: @ink; border: 1px solid @borderStrong; border-radius: 4px; padding: 3px 9px; min-height: 16px; font-size: 11.5px; font-weight: 500; outline: 0; }
        QPushButton:hover { background: @navHover; border-color: @borderStrong; }
        QPushButton:pressed { background: @selection; border-color: @accent; }
        QPushButton:focus { border: 1.5px solid @accent; }
        QPushButton:disabled { color: @muted; background: @subtle; border-color: @border; }
        QPushButton#primary { color: #FFFFFF; background: @primary; border: 1px solid @primary; font-weight: 600; }
        QPushButton#primary:hover { background: @primaryHover; border-color: @primaryHover; }
        QPushButton#primary:pressed { background: @primaryPressed; }
        QPushButton#primary:disabled { color: @muted; background: @subtle; border-color: @border; }
        QPushButton#edaIconBtn { background: transparent; border: 1px solid transparent; border-radius: 4px; padding: 2px 6px; min-height: 20px; font-size: 12px; font-weight: 600; }
        QPushButton#edaIconBtn:hover { background: @navHover; border-color: @border; }
        QPushButton#edaIconBtn:pressed { background: @selection; border-color: @accent; }

        QFrame#severitySegmentedBar { background: @surface; border: 1px solid @borderStrong; border-radius: 4px; }
        QPushButton[filter="true"] { border: 0; border-radius: 3px; padding: 2px 8px; background: transparent; color: @secondary; font-size: 11px; font-weight: 500; min-height: 16px; }
        QPushButton[filter="true"]:hover { color: @ink; background: @subtle; }
        QPushButton[filter="true"]:checked { background: @primary; color: #FFFFFF; font-weight: 600; border: 0; }

        QWidget#panel, QWidget#codePanel { background: @surface; border: 0; border-radius: 0; }
        QLabel#panelTitle { background: @dockHeader; color: @ink; font-size: 11px; font-weight: 600; }
        QFrame#tablePanel, QFrame#statisticsPanel { background: @surface; border: 1px solid @border; border-radius: 0; }
        QLabel#tablePanelTitle, QWidget#statisticsTitleBar { background: @dockHeader; color: @ink; font-weight: 600; font-size: 11px; border-bottom: 1px solid @border; }
        QLabel#statisticsPanelTitle { color: @ink; font-weight: 600; font-size: 11px; }
        QLabel#notice { color: @secondary; background: transparent; font-size: 11px; padding: 3px 4px; }

        QPlainTextEdit { color: @ink; background: @surface; border: 0; padding: 6px 8px; selection-background-color: @textSelection; selection-color: @textSelectionInk; }
        QPlainTextEdit#sourceEditor { selection-background-color: @textSelection; selection-color: @textSelectionInk; padding: 4px; }
        QPlainTextEdit#violationDetails { background: @surface; color: @ink; padding: 8px 10px; font-size: 12px; }
        QToolButton#editorToolBtn { background: @surface; color: @ink; border: 1px solid @borderStrong; border-radius: 4px; padding: 1px 7px; font-size: 11px; font-weight: 500; min-height: 19px; max-height: 21px; }
        QToolButton#editorToolBtn:hover { background: @navHover; border-color: @accent; }
        QToolButton#editorToolBtn::menu-indicator { image: none; width: 0px; }

        QTreeWidget { background: @surface; alternate-background-color: @tableAlt; color: @ink; border: 0; outline: 0; show-decoration-selected: 1; font-size: 11.5px; }
        QTreeWidget::item { padding: 1px 4px; min-height: 20px; border: none; outline: none; }
        QTreeWidget::item:hover { background: @navHover; }
        QTreeWidget::item:selected, QTreeWidget::item:selected:active, QTreeWidget::item:selected:!active { background: @selection; color: @ink; font-weight: 600; }
        QTreeWidget::branch { background: transparent; border: none; image: none; }
        QTreeWidget::branch:hover, QTreeWidget::branch:selected, QTreeWidget::branch:selected:active, QTreeWidget::branch:selected:!active { background: transparent; border: none; }
        QTreeWidget::branch { background: transparent; border: none; }
        QTreeWidget::branch:selected, QTreeWidget::branch:selected:active, QTreeWidget::branch:selected:!active { background: @selection; }
        QTreeWidget::branch:has-children:!has-siblings:closed, QTreeWidget::branch:closed:has-children:has-siblings { border: none; image: url(:/branding/tree-closed-@theme.png); }
        QTreeWidget::branch:open:has-children:!has-siblings, QTreeWidget::branch:open:has-children:has-siblings { border: none; image: url(:/branding/tree-open-@theme.png); }

        QTableWidget { background: @surface; alternate-background-color: @tableAlt; color: @ink; border: 0; gridline-color: @grid; selection-background-color: @selection; selection-color: @ink; outline: 0; font-size: 11.5px; }
        QTableWidget::item { padding: 2px 8px; border-bottom: 1px solid @grid; }
        QTableWidget::item:selected { background: @selection; color: @ink; }
        QHeaderView::section { background: @subtle; color: @secondary; border: 0; border-right: 1px solid @grid; border-bottom: 1px solid @border; padding: 4px 8px; font-size: 11px; font-weight: 600; }

        QLineEdit { background: @surface; color: @ink; border: 1px solid @borderStrong; border-radius: 4px; padding: 2px 7px; min-height: 18px; font-size: 11.5px; selection-background-color: @selection; }
        QLineEdit:hover { border-color: @accent; }
        QLineEdit:focus { background: @surface; border: 1.5px solid @accent; }

        QDialog, QFileDialog { background: @surface; color: @ink; }
        QMenu { background-color: @surface; color: @ink; border: 1px solid @borderStrong; padding: 4px; border-radius: 6px; }
        QMenu::item { background-color: transparent; padding: 5px 18px 5px 14px; border-radius: 4px; font-size: 12px; }
        QMenu::item:selected { background-color: @primary; color: #FFFFFF; }
        QMenu::item:disabled { color: @muted; background-color: transparent; }
        QMenu::separator { height: 1px; background: @grid; margin: 4px 8px; }
        QToolTip { background-color: @surface; color: @ink; border: 1px solid @borderStrong; border-radius: 0px; padding: 3px 7px; font-size: 11px; }

        QFrame#ruleSetPopup, QFrame#studioComboPopup { background: transparent; border: 0; }
        QFrame#ruleSetPopupCard { background: @surface; border: 1px solid @borderStrong; border-radius: 8px; }
        QFrame#studioComboPopupCard { background: @surface; border: 1px solid @borderStrong; border-radius: 6px; }
        QScrollArea#studioComboScroll, QWidget#studioComboHost { background: transparent; border: 0; }
        QPushButton#studioComboOption { min-height: 26px; max-height: 26px; border: 0; border-radius: 4px; background: transparent; padding: 0; text-align: left; }
        QPushButton#studioComboOption:hover, QPushButton#studioComboOption:focus { background: @subtle; }
        QPushButton#studioComboOption:checked { background: @selection; }
        QPushButton#studioComboOption QLabel { background: transparent; border: 0; }
        QLabel#studioComboOptionText { color: @ink; font-size: 12px; font-weight: 400; }
        QLabel#studioComboOptionTextSelected { color: @accent; font-size: 12px; font-weight: 600; }
        QLabel#studioComboOptionCheck { color: @accent; font-size: 12px; font-weight: 700; }
        QPushButton#ruleOption { min-height: 62px; max-height: 62px; border: 0; border-radius: 6px; background: @surface; padding: 0; text-align: left; }
        QPushButton#ruleOption:hover, QPushButton#ruleOption:focus { background: @subtle; border: 1px solid @accent; }
        QPushButton#ruleOption:checked { background: @selection; }
        QPushButton#ruleOption QLabel { background: transparent; border: 0; }
        QLabel#ruleOptionTitle { font-size: 12px; font-weight: 600; }
        QLabel#ruleOptionSubtitle { font-size: 11px; color: @secondary; }
        QLabel#ruleOptionSymbol, QLabel#ruleOptionCheck { color: @accent; font-size: 18px; }

        QSplitter::handle { background: @border; }
        QSplitter::handle:hover { background: @accent; }

        QTabWidget::pane { background: @surface; border: 1px solid @border; border-radius: 0; top: -1px; }
        QTabWidget::tab-bar { alignment: left; }
        QTabBar::tab { color: @ink; background: @surface; padding: 3px 11px; margin-right: 3px; border: 1px solid @border; border-radius: 4px; font-size: 11px; font-weight: 500; }
        QTabBar::tab:selected { color: #FFFFFF; background: @primary; border: 1px solid @primary; font-weight: 600; }
        QTabBar::tab:hover:!selected { background: @navHover; }

        QTabBar#sourceTabs::tab { background: @surface; color: @ink; border: 1px solid @border; border-radius: 4px; padding: 2px 10px; margin: 2px 3px 2px 0; font-size: 11px; }
        QTabBar#sourceTabs::tab:selected { color: #FFFFFF; background: @primary; border: 1px solid @primary; font-weight: 600; }
        QTabBar#sourceTabs::tab:hover:!selected { background: @navHover; }

        QCheckBox { spacing: 7px; padding: 3px 0; font-size: 11.5px; }
        QCheckBox::indicator, QTreeView::indicator, QTableView::indicator { width: 15px; height: 15px; background: transparent; border: none; }
        QCheckBox::indicator:unchecked, QTreeView::indicator:unchecked, QTableView::indicator:unchecked { image: url(:/branding/check-unchecked-@theme.png); }
        QCheckBox::indicator:checked, QTreeView::indicator:checked, QTableView::indicator:checked { image: url(:/branding/check-checked-@theme.png); }
        QCheckBox::indicator:indeterminate, QTreeView::indicator:indeterminate, QTableView::indicator:indeterminate { image: url(:/branding/check-partial-@theme.png); }

        QScrollBar:vertical { background: transparent; width: 8px; margin: 1px; }
        QScrollBar:horizontal { background: transparent; height: 8px; margin: 1px; }
        QScrollBar::handle { background: @scrollThumb; border-radius: 4px; min-height: 24px; min-width: 24px; }
        QScrollBar::handle:hover { background: @secondary; }
        QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }
        QScrollBar::add-page, QScrollBar::sub-page { background: transparent; }
    )");
    const QList<QPair<QString,QString>> colors={
#ifdef _WIN32
        {"@uiFontDecl", QStringLiteral("font-family: \"Segoe UI\", \"Microsoft YaHei UI\", \"Microsoft YaHei\", sans-serif;")},
#else
        {"@uiFontDecl", QString()},
#endif
        {"@borderStrong",dark?"#4B536A":"#C5C5CB"},
        {"@border",dark?"#353C4E":"#D1D1D6"},
        {"@chrome",dark?"#1C1E26":"#E8E8EC"},
        {"@dockHeader",dark?"#232630":"#EFEFF2"},
        {"@tabBarBg",dark?"#1E212B":"#EAEAEF"},
        {"@statusBarBg",dark?"#1C1E26":"#ECECEF"},
        {"@page",dark?"#161820":"#E8E8EC"},
        {"@sidebar",dark?"#1B1E27":"#F2F2F5"},
        {"@surface",dark?"#1E212A":"#FFFFFF"},
        {"@subtle",dark?"#252934":"#F4F4F6"},
        {"@tableAlt",dark?"#222631":"#F7F8FA"},
        {"@navHover",dark?"#2B3040":"#E2E3E8"},
        {"@ink",dark?"#F2F4F8":"#1D1D1F"},
        {"@secondary",dark?"#97A0B3":"#515155"},
        {"@muted",dark?"#636B7E":"#86868B"},
        {"@grid",dark?"#2A2F3D":"#E4E4E8"},
        {"@scrollThumb",dark?"#3E4556":"#C2C2C8"},
        {"@accent",dark?"#4DA3FF":"#0A84FF"},
        {"@selection",dark?"#1B3A5C":"#D6E9FF"},
        {"@textSelectionInk",dark?"#0B1120":"#0F172A"},
        {"@textSelection",dark?"#38BDF8":"#7DD3FC"},
        {"@primaryHover",dark?"#3196FF":"#0071E3"},
        {"@primaryPressed",dark?"#0062CC":"#005BBF"},
        {"@primary",dark?"#0A84FF":"#0A84FF"},
        {"@theme",dark?"dark":"light"}
    };
    for(const auto& [key,value]:colors)css.replace(key,value);
    return css;
}

void polishRoundedComboPopup(QComboBox* combo) {
    if (!combo) return;
    auto* view = new QListView(combo);
    view->setFrameShape(QFrame::NoFrame);
    view->setMouseTracking(true);
    view->setUniformItemSizes(true);
    view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->setAutoFillBackground(false);
    if (view->viewport()) {
        view->viewport()->setAutoFillBackground(false);
    }
    combo->setView(view);
    combo->setMaxVisibleItems(12);
    if (auto* container = view->window(); container && container != combo->window()) {
        container->setObjectName(QStringLiteral("comboPopupContainer"));
        container->setWindowFlags(container->windowFlags() | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
        container->setAttribute(Qt::WA_TranslucentBackground, true);
        container->setStyleSheet(QStringLiteral("QWidget#comboPopupContainer { background: transparent; border: none; }"));
    }
}

void polishRoundedMenuPopup(QMenu* menu) {
    if (!menu) return;
    const auto needed = Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint;
    if ((menu->windowFlags() & needed) != needed && !menu->isVisible()) {
        menu->setWindowFlags(menu->windowFlags() | needed);
    }
    menu->setAttribute(Qt::WA_TranslucentBackground, true);
    menu->setAutoFillBackground(false);
    if (menu->testAttribute(Qt::WA_WState_Created)) {
        disableNativePopupSquareFrame(menu);
    }
}

namespace {
class GlobalPopupPolishGuard final : public QObject {
public:
    explicit GlobalPopupPolishGuard(QObject* parent) : QObject(parent) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        const auto type = event->type();
        if (type == QEvent::Polish) {
            if (auto* menu = qobject_cast<QMenu*>(watched)) {
                polishRoundedMenuPopup(menu);
            }
        } else if (type == QEvent::Show || type == QEvent::WinIdChange) {
            if (auto* menu = qobject_cast<QMenu*>(watched)) {
                if (!menu->testAttribute(Qt::WA_TranslucentBackground)) {
                    polishRoundedMenuPopup(menu);
                }
                disableNativePopupSquareFrame(menu);
            } else if (auto* widget = qobject_cast<QWidget*>(watched)) {
                if (widget->isWindow() &&
                    widget->testAttribute(Qt::WA_TranslucentBackground) &&
                    (widget->windowFlags() & Qt::Popup)) {
                    disableNativePopupSquareFrame(widget);
                }
            }
        }
        return QObject::eventFilter(watched, event);
    }
};
} // namespace

void installGlobalPopupPolishGuard(QCoreApplication* app) {
    if (!app) return;
    if (app->property("_fpgaPopupPolishGuardInstalled").toBool()) return;
    app->setProperty("_fpgaPopupPolishGuardInstalled", true);
    app->installEventFilter(new GlobalPopupPolishGuard(app));
}
}
