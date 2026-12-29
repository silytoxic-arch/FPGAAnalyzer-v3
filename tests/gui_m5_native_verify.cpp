#include "core/application_info.h"
#include "gui/main_window.h"
#include "gui/studio_widgets.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QWindow>

#include <algorithm>
#include <iostream>
#include <set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

void sendRealMouseClick(QWidget* target, const QPoint& localPos) {
    if (!target) return;
    const QPoint globalPos = target->mapToGlobal(localPos);
    QMouseEvent moveEv(QEvent::MouseMove, QPointF(localPos), QPointF(globalPos),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &moveEv);
    QMouseEvent pressEv(QEvent::MouseButtonPress, QPointF(localPos), QPointF(globalPos),
                        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &pressEv);
    QMouseEvent releaseEv(QEvent::MouseButtonRelease, QPointF(localPos), QPointF(globalPos),
                          Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &releaseEv);
    QCoreApplication::processEvents();
}

void sendRealKeyShortcut(QWidget* target, Qt::Key key, Qt::KeyboardModifiers mods) {
    if (!target) return;
    QKeyEvent press(QEvent::KeyPress, key, mods);
    QCoreApplication::sendEvent(target, &press);
    QKeyEvent release(QEvent::KeyRelease, key, mods);
    QCoreApplication::sendEvent(target, &release);
    QCoreApplication::processEvents();
}

bool waitUntil(int timeoutMs, const std::function<bool()>& pred) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents();
        if (pred()) return true;
        QThread::msleep(10);
    }
    QCoreApplication::processEvents();
    return pred();
}

QJsonObject inspectWidgetGeometry(QWidget* win, QWidget* w, const QString& name) {
    QJsonObject o;
    o["name"] = name;
    o["found"] = (w != nullptr);
    if (!w) {
        o["usable"] = false;
        return o;
    }
    const QRect r = w->rect();
    const QPoint tl = w->mapTo(win, QPoint(0, 0));
    const QRect inWin(tl, r.size());
    const QRect winRect = win->rect();
    const bool visible = w->isVisible();
    const bool positiveSize = (r.width() > 0 && r.height() > 0);
    const bool withinWindow = winRect.intersects(inWin) && inWin.left() >= -2 && inWin.top() >= -2 &&
                              inWin.right() <= winRect.right() + 2 && inWin.bottom() <= winRect.bottom() + 2;
    const QFontMetrics fm(w->font());
    const bool readableFont = fm.height() >= 8;
    o["visible"] = visible;
    o["width"] = r.width();
    o["height"] = r.height();
    o["in_window_x"] = inWin.x();
    o["in_window_y"] = inWin.y();
    o["within_window"] = withinWindow;
    o["font_point_size"] = w->font().pointSizeF();
    o["font_metrics_height"] = fm.height();
    o["usable"] = (visible && positiveSize && withinWindow && readableFont);
    return o;
}

#ifdef _WIN32
QJsonObject probeWin32DesktopSessionAndInput(fpga::gui::MainWindow& window,
                                             QPushButton* testBtn,
                                             QStackedWidget* pages,
                                             const QString& regime) {
    QJsonObject info;
    DWORD pid = GetCurrentProcessId();
    DWORD sessionId = 0xFFFFFFFFu;
    BOOL hasSession = ProcessIdToSessionId(pid, &sessionId);
    info["pid"] = static_cast<qint64>(pid);
    info["session_id_queried"] = bool(hasSession != 0);
    info["session_id"] = hasSession ? static_cast<qint64>(sessionId) : -1;
    info["is_service_session_0"] = (hasSession != 0 && sessionId == 0);
    info["sm_remotesession"] = GetSystemMetrics(SM_REMOTESESSION);
    info["sm_cxscreen"] = GetSystemMetrics(SM_CXSCREEN);
    info["sm_cyscreen"] = GetSystemMetrics(SM_CYSCREEN);
    info["sm_cmonitors"] = GetSystemMetrics(SM_CMONITORS);

    QString stationName;
    bool wsfVisible = false;
    HWINSTA hwinsta = GetProcessWindowStation();
    if (hwinsta) {
        wchar_t buf[256]{};
        DWORD needed = 0;
        if (GetUserObjectInformationW(hwinsta, UOI_NAME, buf, sizeof(buf), &needed)) {
            stationName = QString::fromWCharArray(buf);
        }
        USEROBJECTFLAGS uof{};
        if (GetUserObjectInformationW(hwinsta, UOI_FLAGS, &uof, sizeof(uof), &needed)) {
            wsfVisible = ((uof.dwFlags & WSF_VISIBLE) != 0);
        }
    }
    info["window_station"] = stationName;
    info["wsf_visible"] = wsfVisible;

    QString desktopName;
    HDESK hdesk = GetThreadDesktop(GetCurrentThreadId());
    if (hdesk) {
        wchar_t buf[256]{};
        DWORD needed = 0;
        if (GetUserObjectInformationW(hdesk, UOI_NAME, buf, sizeof(buf), &needed)) {
            desktopName = QString::fromWCharArray(buf);
        }
    }
    info["desktop_name"] = desktopName;

    HDC hdc = GetDC(nullptr);
    if (hdc) {
        info["gdi_logpixels_x"] = GetDeviceCaps(hdc, LOGPIXELSX);
        info["gdi_logpixels_y"] = GetDeviceCaps(hdc, LOGPIXELSY);
        ReleaseDC(nullptr, hdc);
    }

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    using GetDpiForSystemFn = UINT(WINAPI*)();
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    auto fnSysDpi = user32 ? reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(user32, "GetDpiForSystem")) : nullptr;
    auto fnWinDpi = user32 ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow")) : nullptr;
    if (fnSysDpi) info["system_dpi"] = static_cast<int>(fnSysDpi());

    HWND hwnd = reinterpret_cast<HWND>(window.winId());
    info["hwnd_hex"] = QString("0x%1").arg(reinterpret_cast<quintptr>(hwnd), 0, 16);
    info["is_window_valid"] = bool(hwnd && IsWindow(hwnd));
    info["is_window_visible"] = bool(hwnd && IsWindowVisible(hwnd));
    if (hwnd && fnWinDpi) {
        info["window_dpi"] = static_cast<int>(fnWinDpi(hwnd));
    }
    RECT wr{};
    if (hwnd && GetWindowRect(hwnd, &wr)) {
        info["win32_rect_left"] = static_cast<int>(wr.left);
        info["win32_rect_top"] = static_cast<int>(wr.top);
        info["win32_rect_right"] = static_cast<int>(wr.right);
        info["win32_rect_bottom"] = static_cast<int>(wr.bottom);
    }

    // Real Win32 OS SendInput probe targeting ONLY our own HWND button (never screenshots, never other apps)
    bool sendInputAttempted = false;
    bool foregroundAcquired = false;
    int sendInputSent = 0;
    DWORD sendInputErr = 0;
    bool sendInputDeliveredToButton = false;
    QStringList blockers;

    if (hasSession && sessionId == 0) blockers << "service_session_0";
    if (!stationName.isEmpty() && stationName.compare("WinSta0", Qt::CaseInsensitive) != 0) blockers << ("non_winsta0:" + stationName);
    if (!wsfVisible) blockers << "window_station_not_wsf_visible";
    if (!desktopName.isEmpty() && desktopName.compare("Default", Qt::CaseInsensitive) != 0) blockers << ("non_default_desktop:" + desktopName);
    if (regime == "offscreen") blockers << "offscreen_qpa_not_native";

    if (regime != "offscreen" && hwnd && IsWindow(hwnd) && testBtn && pages) {
        sendInputAttempted = true;
        pages->setCurrentIndex(0);
        QCoreApplication::processEvents();
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        QThread::msleep(150);
        QCoreApplication::processEvents();
        foregroundAcquired = (GetForegroundWindow() == hwnd);

        const int cxScreen = GetSystemMetrics(SM_CXSCREEN);
        const int cyScreen = GetSystemMetrics(SM_CYSCREEN);
        if (cxScreen > 1 && cyScreen > 1 && testBtn->isVisible()) {
            const QPoint centerGlobal = testBtn->mapToGlobal(testBtn->rect().center());
            // Convert Qt DIP global coordinates to Win32 physical pixels via devicePixelRatio
            const qreal dpr = window.windowHandle() ? window.windowHandle()->devicePixelRatio() : 1.0;
            const double physX = centerGlobal.x() * dpr;
            const double physY = centerGlobal.y() * dpr;
            const LONG absX = std::clamp<LONG>(static_cast<LONG>((physX * 65535.0) / (cxScreen - 1)), 0, 65535);
            const LONG absY = std::clamp<LONG>(static_cast<LONG>((physY * 65535.0) / (cyScreen - 1)), 0, 65535);
            INPUT inputs[3]{};
            inputs[0].type = INPUT_MOUSE;
            inputs[0].mi.dx = absX;
            inputs[0].mi.dy = absY;
            inputs[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
            inputs[1].type = INPUT_MOUSE;
            inputs[1].mi.dx = absX;
            inputs[1].mi.dy = absY;
            inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_ABSOLUTE;
            inputs[2].type = INPUT_MOUSE;
            inputs[2].mi.dx = absX;
            inputs[2].mi.dy = absY;
            inputs[2].mi.dwFlags = MOUSEEVENTF_LEFTUP | MOUSEEVENTF_ABSOLUTE;
            SetLastError(0);
            sendInputSent = static_cast<int>(SendInput(3, inputs, sizeof(INPUT)));
            sendInputErr = GetLastError();
            sendInputDeliveredToButton = waitUntil(600, [&] { return pages->currentIndex() == 1; });
        }
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        pages->setCurrentIndex(0);
        QCoreApplication::processEvents();
        if (sendInputSent != 3) blockers << QString("sendinput_returned_%1_err_%2").arg(sendInputSent).arg(sendInputErr);
        if (!foregroundAcquired) blockers << "foreground_window_not_acquired";
        if (!sendInputDeliveredToButton) blockers << "sendinput_click_not_delivered_to_hwnd_button";
    }

    info["sendinput_attempted"] = sendInputAttempted;
    info["foreground_acquired"] = foregroundAcquired;
    info["sendinput_events_sent"] = sendInputSent;
    info["sendinput_last_error"] = static_cast<qint64>(sendInputErr);
    info["sendinput_delivered_to_own_button"] = sendInputDeliveredToButton;
    info["interactive_desktop_blockers"] = QJsonArray::fromStringList(blockers);
    info["session_supports_real_desktop_input"] = (
        hasSession != 0 && sessionId != 0
        && stationName.compare("WinSta0", Qt::CaseInsensitive) == 0
        && wsfVisible
        && desktopName.compare("Default", Qt::CaseInsensitive) == 0
        && sendInputSent == 3
        && sendInputDeliveredToButton
    );
    return info;
}
#endif

} // namespace

int main(int argc, char* argv[]) {
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);

    QString phase = "session1";
    QString regime = "real_native_system_dpi";
    QString projectDir;
    QString configDir;
    QString exportDir;
    QString outJsonPath;
    bool testGuardRefusal = false;

    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        auto nextVal = [&]() -> QString { return (i + 1 < argc) ? QString::fromLocal8Bit(argv[++i]) : QString(); };
        if (arg == "--phase") phase = nextVal();
        else if (arg == "--regime") regime = nextVal();
        else if (arg == "--project-dir") projectDir = nextVal();
        else if (arg == "--config-dir") configDir = nextVal();
        else if (arg == "--export-dir") exportDir = nextVal();
        else if (arg == "--out-json") outJsonPath = nextVal();
        else if (arg == "--test-guard-refusal") testGuardRefusal = true;
    }

    if (projectDir.isEmpty() || configDir.isEmpty() || exportDir.isEmpty() || outJsonPath.isEmpty()) {
        std::cerr << "Usage: fpga_gui_m5_native_verify --phase <session1|restart> --regime <...> "
                     "--project-dir <dir> --config-dir <dir> --export-dir <dir> --out-json <file> [--test-guard-refusal]\n";
        return 2;
    }

    QDir().mkpath(configDir);
    QDir().mkpath(exportDir);

    if (!testGuardRefusal) {
        // Strictly isolate QSettings to our disposable temp config directory via BOTH IniFormat and env override
        qputenv("FPGA_ANALYZER_SETTINGS_DIR", configDir.toUtf8());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, configDir);
    } else {
        // Negative control: leave NativeFormat & clear override -> pre-window guard MUST refuse before constructing MainWindow!
        qunsetenv("FPGA_ANALYZER_SETTINGS_DIR");
        QSettings::setDefaultFormat(QSettings::NativeFormat);
    }

    QApplication app(argc, argv);
    QApplication::setApplicationName(QString::fromUtf8(fpga::application_info().name));
    QApplication::setApplicationVersion(QString::fromUtf8(fpga::application_info().version));

    // HARD PRE-WINDOW ISOLATION GUARD (M5-P1-01):
    // Verify the REAL QSettings path resolved by MainWindow is strictly an .ini inside canonical configDir
    // BEFORE constructing MainWindow or touching any OS preference store.
    const QString canonicalConfigDir = QFileInfo(configDir).canonicalFilePath();
    const QString resolvedSettingsPath = fpga::gui::MainWindow::resolvedSettingsFilePath();
    const QString resolvedParent = QFileInfo(resolvedSettingsPath).absolutePath();
    const QString canonicalResolvedParent = QFileInfo(resolvedParent).exists()
        ? QFileInfo(resolvedParent).canonicalFilePath()
        : QDir::cleanPath(resolvedParent);
    const QString cleanCfg = QDir::cleanPath(canonicalConfigDir);
    const QString cleanRes = QDir::cleanPath(canonicalResolvedParent);
    const bool insideDisposableDir = !cleanCfg.isEmpty() && (cleanRes == cleanCfg || cleanRes.startsWith(cleanCfg + "/"));
    const bool isIniFile = resolvedSettingsPath.endsWith(QStringLiteral(".ini"), Qt::CaseInsensitive);
    const bool touchesUserStore = resolvedSettingsPath.contains(QStringLiteral("/Library/Preferences"), Qt::CaseInsensitive)
                                  || resolvedSettingsPath.startsWith(QStringLiteral("\\"))
                                  || resolvedSettingsPath.contains(QStringLiteral("HKEY_"), Qt::CaseInsensitive);
    const bool preWindowIsolationOk = (insideDisposableDir && isIniFile && !touchesUserStore);

    if (!preWindowIsolationOk) {
        QJsonObject refusal;
        refusal["refused_before_window_creation"] = true;
        refusal["pre_window_isolation_guard_passed"] = false;
        refusal["test_guard_refusal_mode"] = testGuardRefusal;
        refusal["canonical_config_dir"] = cleanCfg;
        refusal["resolved_settings_path"] = resolvedSettingsPath;
        refusal["inside_disposable_dir"] = insideDisposableDir;
        refusal["is_ini_file"] = isIniFile;
        refusal["touches_user_store"] = touchesUserStore;
        QFile outF(outJsonPath);
        if (outF.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            outF.write(QJsonDocument(refusal).toJson(QJsonDocument::Indented));
            outF.close();
        }
        std::cerr << "PRE_WINDOW_ISOLATION_GUARD_REFUSED: resolved_settings_path="
                  << resolvedSettingsPath.toStdString()
                  << " canonical_config_dir=" << cleanCfg.toStdString() << '\n';
        return 4;
    }

    fpga::gui::MainWindow window;
    if (QScreen* primary = QGuiApplication::primaryScreen()) {
        const QRect avail = primary->availableGeometry();
        const int targetW = (avail.width() > 640) ? std::min(1360, avail.width() - 24) : 1360;
        const int targetH = (avail.height() > 480) ? std::min(860, avail.height() - 24) : 860;
        window.resize(targetW, targetH);
    } else {
        window.resize(1360, 860);
    }
    window.show();
    if (regime != "offscreen") {
        window.raise();
        window.activateWindow();
    }
    waitUntil(1500, [&] { return window.isVisible() && window.windowHandle() != nullptr && window.windowHandle()->isExposed(); });
    QCoreApplication::processEvents();

    QJsonObject report;
    report["phase"] = phase;
    report["regime"] = regime;
    report["application_name"] = QApplication::applicationName();
    report["application_version"] = QApplication::applicationVersion();
    report["qpa_platform_name"] = QGuiApplication::platformName();
    report["qt_scale_factor_env"] = qEnvironmentVariable("QT_SCALE_FACTOR");
    report["qt_qpa_platform_env"] = qEnvironmentVariable("QT_QPA_PLATFORM");
    report["pid"] = static_cast<qint64>(QCoreApplication::applicationPid());
    report["event_source_classification"] = QStringLiteral("test_driver_qt_synthetic_events_on_native_qpa");
    report["pre_window_isolation_guard_passed"] = preWindowIsolationOk;
    report["isolated_settings_file"] = resolvedSettingsPath;

    // Record screen / DPI facts
    QJsonArray screensArr;
    const auto screens = QGuiApplication::screens();
    for (int i = 0; i < screens.size(); ++i) {
        QScreen* s = screens[i];
        QJsonObject so;
        so["index"] = i;
        so["name"] = s->name();
        so["geometry"] = QString("%1x%2+%3+%4").arg(s->geometry().width()).arg(s->geometry().height()).arg(s->geometry().x()).arg(s->geometry().y());
        so["available_geometry"] = QString("%1x%2+%3+%4").arg(s->availableGeometry().width()).arg(s->availableGeometry().height()).arg(s->availableGeometry().x()).arg(s->availableGeometry().y());
        so["device_pixel_ratio"] = s->devicePixelRatio();
        so["logical_dpi_x"] = s->logicalDotsPerInchX();
        so["logical_dpi_y"] = s->logicalDotsPerInchY();
        so["physical_dpi_x"] = s->physicalDotsPerInchX();
        so["physical_dpi_y"] = s->physicalDotsPerInchY();
        screensArr.append(so);
    }
    report["screen_count"] = screens.size();
    report["screens"] = screensArr;

    QJsonObject winIdentity;
    winIdentity["window_title"] = window.windowTitle();
    winIdentity["win_id_hex"] = QString("0x%1").arg(static_cast<quintptr>(window.winId()), 0, 16);
    winIdentity["is_visible"] = window.isVisible();
    winIdentity["is_exposed"] = (window.windowHandle() != nullptr && window.windowHandle()->isExposed());
    winIdentity["window_device_pixel_ratio"] = window.windowHandle() ? window.windowHandle()->devicePixelRatio() : window.devicePixelRatioF();
    winIdentity["frame_geometry"] = QString("%1x%2+%3+%4")
        .arg(window.frameGeometry().width()).arg(window.frameGeometry().height())
        .arg(window.frameGeometry().x()).arg(window.frameGeometry().y());
    winIdentity["client_size"] = QString("%1x%2").arg(window.width()).arg(window.height());
    report["window_identity"] = winIdentity;

    auto* pages = window.findChild<QStackedWidget*>("workspacePages");
    auto* analysisNav = window.findChild<QPushButton*>("analysisNavigation");
    auto* statsNav = window.findChild<QPushButton*>("statisticsNavigation");
    auto* problems = window.findChild<QTableWidget*>("problemsTable");
    auto* statistics = window.findChild<QTableWidget*>("statisticsTable");
    auto* editor = window.findChild<QPlainTextEdit*>("sourceEditor");
    auto* details = window.findChild<QPlainTextEdit*>("violationDetails");
    auto* leftDockStack = window.findChild<QStackedWidget*>("leftDockStack");
    auto* projExplorer = window.findChild<QTreeWidget*>("projectExplorerTree");
    auto* projTree = window.findChild<QTreeWidget*>("projectTree");
    auto* stdSel = window.findChild<QComboBox*>("standardSelector");
    auto* analyzeAct = window.findChild<QAction*>("runAnalysisAction");
    auto* checkVisBtn = window.findChild<QPushButton*>("checkVisibleProblems");
    auto* clearChkBtn = window.findChild<QPushButton*>("clearCheckedProblems");
    auto* exportChkBtn = window.findChild<QPushButton*>("exportCheckedProblems");
    auto* sev1Btn = window.findChild<QPushButton*>("severityFilter1");
    auto* sev0Btn = window.findChild<QPushButton*>("severityFilter0");

#ifdef _WIN32
    report["win32_session_probe"] = probeWin32DesktopSessionAndInput(window, statsNav, pages, regime);
#endif

    // Multi-monitor switch test when >= 2 screens exist
    if (screens.size() >= 2 && window.windowHandle()) {
        QScreen* s0 = screens[0];
        QScreen* s1 = screens[1];
        window.move(s1->availableGeometry().topLeft() + QPoint(24, 24));
        waitUntil(800, [&] { return window.windowHandle()->screen() == s1; });
        const bool movedToS1 = (window.windowHandle()->screen() == s1);
        const qreal dprS1 = window.windowHandle()->devicePixelRatio();
        window.move(s0->availableGeometry().topLeft() + QPoint(24, 24));
        waitUntil(800, [&] { return window.windowHandle()->screen() == s0; });
        const bool returnedToS0 = (window.windowHandle()->screen() == s0);
        report["multi_monitor_switch"] = QJsonObject{
            {"status", (movedToS1 && returnedToS0) ? "passed" : "failed"},
            {"moved_to_screen_1", movedToS1},
            {"screen_1_dpr", dprS1},
            {"returned_to_screen_0", returnedToS0},
        };
    } else {
        report["multi_monitor_switch"] = QJsonObject{
            {"status", "unverified_single_display_host"},
            {"screen_count", screens.size()},
        };
    }

    QJsonArray actionsLog;
    QStringList failures;
    auto recordAction = [&](const QString& action, bool ok, const QJsonObject& detail = {}) {
        QJsonObject a;
        a["action"] = action;
        a["passed"] = ok;
        a["detail"] = detail;
        actionsLog.append(a);
        if (!ok) failures << action;
    };

    // Check key controls usability on page 0 (default left tab 0 = projectExplorerTree, plus tab 1 = projectTree)
    if (pages) pages->setCurrentIndex(0);
    if (leftDockStack) leftDockStack->setCurrentIndex(0);
    QCoreApplication::processEvents();
    QJsonArray controlsArr;
    bool allControlsUsable = true;
    const std::vector<std::pair<QString, QWidget*>> keyWidgets = {
        {"problemsTable", problems},
        {"sourceEditor", editor},
        {"violationDetails", details},
        {"projectExplorerTree", projExplorer},
        {"standardSelector", stdSel},
        {"analysisNavigation", analysisNav},
        {"statisticsNavigation", statsNav},
        {"checkVisibleProblems", checkVisBtn},
        {"clearCheckedProblems", clearChkBtn},
        {"exportCheckedProblems", exportChkBtn},
        {"severityFilter0", sev0Btn},
        {"severityFilter1", sev1Btn},
    };
    for (const auto& [nm, w] : keyWidgets) {
        QJsonObject c = inspectWidgetGeometry(&window, w, nm);
        if (!c["usable"].toBool()) allControlsUsable = false;
        controlsArr.append(c);
    }
    if (leftDockStack && projTree) {
        leftDockStack->setCurrentIndex(1);
        QCoreApplication::processEvents();
        QJsonObject cTree = inspectWidgetGeometry(&window, projTree, "projectTree_tab1");
        if (!cTree["usable"].toBool()) allControlsUsable = false;
        controlsArr.append(cTree);
        leftDockStack->setCurrentIndex(0);
        QCoreApplication::processEvents();
    }
    report["key_controls_geometry"] = controlsArr;
    recordAction("verify_key_controls_usable_at_dpi", allControlsUsable, {{"controls_checked", controlsArr.size()}});

    if (phase == "restart") {
        // Verify persisted isolated settings restored on restart!
        QSettings checkSettings(resolvedSettingsPath, QSettings::IniFormat);
        const QString restoredEnc = checkSettings.value(QStringLiteral("editor/encoding")).toString();
        const int restoredFontPt = checkSettings.value(QStringLiteral("editor/fontPointSize")).toInt();
        bool sawUtf8Btn = false;
        bool saw15PtBtn = false;
        for (auto* tb : window.findChildren<QToolButton*>()) {
            if (tb->text().contains(QStringLiteral("UTF-8"))) sawUtf8Btn = true;
            if (tb->text().contains(QStringLiteral("15pt"))) saw15PtBtn = true;
        }
        const int editorFontMetricsH = editor ? QFontMetrics(editor->font()).height() : 0;
        const bool settingsRestored = (restoredEnc == "utf-8" && restoredFontPt == 15
                                       && sawUtf8Btn && saw15PtBtn && editorFontMetricsH >= 12);
        recordAction("verify_persisted_settings_restored_after_restart", settingsRestored, {
            {"resolved_settings_file", resolvedSettingsPath},
            {"restored_encoding", restoredEnc},
            {"restored_font_point_size", restoredFontPt},
            {"encoding_button_shows_utf8", sawUtf8Btn},
            {"font_button_shows_15pt", saw15PtBtn},
            {"editor_font_metrics_height", editorFontMetricsH},
        });
    }

    // Open isolated synthetic project
    window.openProjectPath(projectDir);
    const bool initialDone = waitUntil(20000, [&] {
        return !window.isAnalysisRunning() && window.lastAnalysisResult().has_value()
               && problems && problems->rowCount() > 0 && analyzeAct && analyzeAct->isEnabled();
    });
    recordAction("open_project_and_initial_analysis", initialDone, {
        {"project_dir", projectDir},
        {"problem_rows", problems ? problems->rowCount() : -1},
        {"completeness_complete", window.lastAnalysisResult().has_value() ? window.lastAnalysisResult()->completeness.complete : false},
    });

    // Explicitly trigger re-analysis via real keyboard shortcut (Ctrl+R) / toolbar action
    const auto taskBefore = window.activeTaskId();
    sendRealKeyShortcut(&window, Qt::Key_R, Qt::ControlModifier);
    bool reTriggered = waitUntil(1500, [&] { return window.activeTaskId() != taskBefore; });
    if (!reTriggered && analyzeAct && analyzeAct->isEnabled()) {
        analyzeAct->trigger();
        reTriggered = waitUntil(1500, [&] { return window.activeTaskId() != taskBefore; });
    }
    const bool reDone = reTriggered && waitUntil(20000, [&] {
        return !window.isAnalysisRunning() && window.lastAnalysisResult().has_value()
               && problems && problems->rowCount() > 0;
    });
    QStringList observedRuleIds;
    if (problems) {
        std::set<QString> uniq;
        for (int r = 0; r < problems->rowCount(); ++r) {
            if (auto* it = problems->item(r, 1)) uniq.insert(it->text());
        }
        for (const auto& id : uniq) observedRuleIds << id;
    }
    recordAction("trigger_analysis_and_complete", reDone, {
        {"task_id_before", static_cast<qint64>(taskBefore)},
        {"task_id_after", static_cast<qint64>(window.activeTaskId())},
        {"problem_rows", problems ? problems->rowCount() : -1},
        {"observed_rule_ids", QJsonArray::fromStringList(observedRuleIds)},
    });

    // Inspect results: click row 0 in problemsTable, switch to statistics page, switch back
    bool inspectOk = false;
    QString detailsText;
    int statsRows = -1;
    if (problems && problems->rowCount() > 0 && details && editor && statsNav && analysisNav && pages && statistics) {
        const QRect rowRect = problems->visualItemRect(problems->item(0, 1));
        sendRealMouseClick(problems->viewport(), rowRect.center());
        problems->selectRow(0);
        QCoreApplication::processEvents();
        detailsText = details->toPlainText();

        sendRealMouseClick(statsNav, statsNav->rect().center());
        QCoreApplication::processEvents();
        const bool onStats = (pages->currentIndex() == 1);
        statsRows = statistics->rowCount();
        QJsonObject statsGeom = inspectWidgetGeometry(&window, statistics, "statisticsTable");

        sendRealMouseClick(analysisNav, analysisNav->rect().center());
        QCoreApplication::processEvents();
        const bool backOnAnalysis = (pages->currentIndex() == 0);

        inspectOk = (!detailsText.isEmpty() && !editor->toPlainText().isEmpty()
                     && onStats && statsRows >= 3 && statsGeom["usable"].toBool() && backOnAnalysis);
    }
    recordAction("inspect_results_and_switch_views", inspectOk, {
        {"violation_details_len", detailsText.size()},
        {"editor_text_len", editor ? editor->toPlainText().size() : 0},
        {"statistics_rows", statsRows},
    });

    if (phase == "session1") {
        // Filter check & check all visible problems via real mouse clicks
        bool checkFlowOk = false;
        if (sev1Btn && sev0Btn && checkVisBtn && exportChkBtn && problems) {
            sendRealMouseClick(sev1Btn, sev1Btn->rect().center());
            sendRealMouseClick(sev0Btn, sev0Btn->rect().center());
            sendRealMouseClick(checkVisBtn, checkVisBtn->rect().center());
            QCoreApplication::processEvents();
            checkFlowOk = exportChkBtn->isEnabled();
        }
        recordAction("filter_and_select_problems", checkFlowOk, {
            {"export_checked_enabled", exportChkBtn ? exportChkBtn->isEnabled() : false},
        });

        // Drive real GUI export dialogs for DOCX, HTML, SARIF, CSV
        auto runGuiExport = [&](const QString& fmt, const QString& fileName, const std::function<void()>& triggerFn) {
            const QString targetPath = QDir(exportDir).filePath(fileName);
            QFile::remove(targetPath);
            triggerFn();
            QCoreApplication::processEvents();
            QFileDialog* dlg = nullptr;
            waitUntil(2500, [&] {
                dlg = window.findChild<QFileDialog*>("reportExportDialog");
                return dlg != nullptr && dlg->isVisible();
            });
            bool dlgShown = (dlg != nullptr && dlg->isVisible());
            bool accepted = false;
            bool resultShown = false;
            QString resultTitle;
            if (dlgShown) {
                dlg->setOption(QFileDialog::DontConfirmOverwrite, true);
                dlg->setDirectory(exportDir);
                if (auto* edit = dlg->findChild<QLineEdit*>("fileNameEdit")) {
                    edit->setText(fileName);
                }
                accepted = QMetaObject::invokeMethod(dlg, "accept", Qt::DirectConnection);
                QCoreApplication::processEvents();
                QDialog* resDlg = nullptr;
                resultShown = waitUntil(4000, [&] {
                    resDlg = window.findChild<QDialog*>("exportResultDialog");
                    return resDlg != nullptr && resDlg->isVisible();
                });
                if (resDlg) {
                    if (auto* lbl = resDlg->findChild<QLabel*>("exportResultTitle")) {
                        resultTitle = lbl->text();
                    }
                    resDlg->accept();
                    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                    QCoreApplication::processEvents();
                }
            }
            const QFileInfo fi(targetPath);
            const bool ok = (dlgShown && accepted && resultShown
                             && resultTitle.contains(QStringLiteral("导出成功"))
                             && fi.exists() && fi.size() > 0);
            recordAction("gui_export_" + fmt, ok, {
                {"target_file", targetPath},
                {"dialog_shown", dlgShown},
                {"result_dialog_shown", resultShown},
                {"result_title", resultTitle},
                {"bytes_written", fi.exists() ? fi.size() : 0},
            });
        };

        if (exportChkBtn) {
            runGuiExport("docx", "m5_gui_checked.docx", [&] {
                sendRealMouseClick(exportChkBtn, exportChkBtn->rect().center());
            });
        }
        // Locate HTML / SARIF / CSV actions from File menu
        QAction* htmlAct = nullptr;
        QAction* sarifAct = nullptr;
        QAction* csvAct = nullptr;
        for (auto* act : window.findChildren<QAction*>()) {
            if (act->text().contains(QStringLiteral("HTML"))) htmlAct = act;
            else if (act->text().contains(QStringLiteral("SARIF"))) sarifAct = act;
            else if (act->text().contains(QStringLiteral("CSV"))) csvAct = act;
        }
        if (htmlAct) runGuiExport("html", "m5_gui_report.html", [&] { htmlAct->trigger(); });
        else recordAction("gui_export_html", false, {{"error", "html_action_not_found"}});

        if (sarifAct) runGuiExport("sarif", "m5_gui_report.sarif", [&] { sarifAct->trigger(); });
        else recordAction("gui_export_sarif", false, {{"error", "sarif_action_not_found"}});

        if (csvAct) runGuiExport("csv", "m5_gui_stats.csv", [&] { csvAct->trigger(); });
        else recordAction("gui_export_csv", false, {{"error", "csv_action_not_found"}});

        // Mutate isolated QSettings via real GUI actions (encoding -> utf-8, font size -> 15 pt)
        bool settingsChanged = false;
        auto* encUtf8 = window.findChild<QAction*>("encoding_utf-8");
        if (encUtf8) encUtf8->trigger();
        for (auto* act : window.findChildren<QAction*>()) {
            if (act->text() == QStringLiteral("15 pt")) {
                act->trigger();
                break;
            }
        }
        QCoreApplication::processEvents();
        QSettings verifySettings(resolvedSettingsPath, QSettings::IniFormat);
        verifySettings.sync();
        settingsChanged = (verifySettings.value(QStringLiteral("editor/encoding")).toString() == "utf-8"
                           && verifySettings.value(QStringLiteral("editor/fontPointSize")).toInt() == 15);
        recordAction("update_isolated_settings_before_close", settingsChanged, {
            {"resolved_settings_file", resolvedSettingsPath},
            {"saved_encoding", verifySettings.value(QStringLiteral("editor/encoding")).toString()},
            {"saved_font_point_size", verifySettings.value(QStringLiteral("editor/fontPointSize")).toInt()},
        });
    }

    // Cleanly close native window
    const bool closedOk = window.close();
    QCoreApplication::processEvents();
    recordAction("close_native_window", closedOk, {{"window_visible_after_close", window.isVisible()}});

    report["actions"] = actionsLog;
    report["failures"] = QJsonArray::fromStringList(failures);
    report["all_actions_passed"] = failures.isEmpty();

    QFile outF(outJsonPath);
    if (!outF.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        std::cerr << "Failed to write out-json: " << outJsonPath.toStdString() << '\n';
        return 3;
    }
    outF.write(QJsonDocument(report).toJson(QJsonDocument::Indented));
    outF.close();

    std::cout << "M5_GUI_VERIFY phase=" << phase.toStdString()
              << " regime=" << regime.toStdString()
              << " platform=" << QGuiApplication::platformName().toStdString()
              << " passed=" << (failures.isEmpty() ? "true" : "false")
              << " failures=" << failures.size() << '\n';
    return failures.isEmpty() ? 0 : 1;
}
