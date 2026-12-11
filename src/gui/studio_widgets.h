#pragma once
#include <QComboBox>
#include <QMap>
#include <QPlainTextEdit>
#include <QSyntaxHighlighter>

class QFrame;
class QCoreApplication;
class QMenu;
class QPushButton;
class QPaintEvent;
class QScrollArea;
class QVBoxLayout;

namespace fpga::gui {
class RuleSetComboBox final : public QComboBox {
public:
    explicit RuleSetComboBox(QWidget* parent=nullptr);
    void setDark(bool dark);
    void showPopup() override;
    void hidePopup() override;
protected:
    void mousePressEvent(QMouseEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void paintEvent(QPaintEvent*) override;
    bool eventFilter(QObject*,QEvent*) override;
private:
    bool dark_{};
    QFrame* popup_{};
    QList<QPushButton*> options_;
};
class StudioComboBox final : public QComboBox {
public:
    explicit StudioComboBox(QWidget* parent=nullptr);
    void setDark(bool dark);
    void showPopup() override;
    void hidePopup() override;
protected:
    void mousePressEvent(QMouseEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void paintEvent(QPaintEvent*) override;
    void enterEvent(QEnterEvent*) override;
    void leaveEvent(QEvent*) override;
    bool eventFilter(QObject*,QEvent*) override;
private:
    bool effectiveDark() const;
    void rebuildPopupOptions();
    bool hasExplicitDark_{false};
    bool dark_{false};
    bool hovered_{false};
    QFrame* popup_{nullptr};
    QFrame* card_{nullptr};
    QScrollArea* scrollArea_{nullptr};
    QWidget* optionsHost_{nullptr};
    QVBoxLayout* optionsLayout_{nullptr};
    QList<QPushButton*> options_;
};
class HdlHighlighter final : public QSyntaxHighlighter {
public:
    explicit HdlHighlighter(QTextDocument* document);
    void setDark(bool dark);
protected:
    void highlightBlock(const QString&) override;
private:
    bool dark_{};
};
class SourceEditor final : public QPlainTextEdit {
public:
    explicit SourceEditor(QWidget* parent=nullptr);
    void setDark(bool dark);
    void setEditorFont(const QFont& font);
    // Maps 1-based line number -> severity rank (1=Error/Critical, 2=Warning, 3=Suggestion/Info).
    void setDiagnostics(const QMap<int, int>& lineSeverities);
    [[nodiscard]] const QMap<int, int>& diagnostics() const noexcept { return diagnostics_; }
    void setSearchHighlight(const QString& query, bool matchCase, bool wholeWord,
                            int activeStart = -1, int activeLength = 0);
    void clearSearchHighlight();
    void paintGutter(QPaintEvent*);
    void selectLineAtY(int y);
protected:
    void resizeEvent(QResizeEvent*) override;
private:
    int gutterWidth()const;
    void highlightLine();
    QWidget* gutter_{};
    HdlHighlighter* highlighter_{};
    QMap<int, int> diagnostics_;
    QString searchQuery_;
    bool searchMatchCase_{false};
    bool searchWholeWord_{false};
    int searchActiveStart_{-1};
    int searchActiveLength_{0};
    bool dark_{};
};
QString studioStyleSheet(bool dark);
void polishRoundedComboPopup(QComboBox* combo);
void polishRoundedMenuPopup(QMenu* menu);
void installGlobalPopupPolishGuard(QCoreApplication* app);
}
