#pragma once

#include <QGuiApplication>
#include <QWidget>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fpga::gui {

// Synchronizes the native Windows 10/11 title bar color (light/dark) with the
// application's appearance mode via DWMWA_USE_IMMERSIVE_DARK_MODE.
inline void applyNativeWindowTheme(QWidget* widget, bool dark) {
#ifdef _WIN32
    if (!widget || !widget->isWindow()) return;
    if (QGuiApplication::platformName() != QLatin1String("windows")) return;
    const auto hwnd = reinterpret_cast<HWND>(widget->winId());
    if (!hwnd) return;
    HMODULE dwmapi = GetModuleHandleW(L"dwmapi.dll");
    if (!dwmapi) dwmapi = LoadLibraryW(L"dwmapi.dll");
    if (!dwmapi) return;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(
        GetProcAddress(dwmapi, "DwmSetWindowAttribute"));
    if (!setAttr) return;
    const BOOL useDark = dark ? TRUE : FALSE;
    // Attribute 20: Windows 10 20H1+ / Windows 11; attribute 19: Windows 10 1903/1909 fallback.
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmwaUseImmersiveDarkModeLegacy = 19;
    if (FAILED(setAttr(hwnd, kDwmwaUseImmersiveDarkMode, &useDark, sizeof(useDark)))) {
        setAttr(hwnd, kDwmwaUseImmersiveDarkModeLegacy, &useDark, sizeof(useDark));
    }
    // Windows 11 22000+: seamlessly match native title bar & border to workbench palette.
    // Silently ignored on Windows 10.
    constexpr DWORD kDwmwaBorderColor = 34;
    constexpr DWORD kDwmwaCaptionColor = 35;
    constexpr DWORD kDwmwaTextColor = 36;
    const COLORREF captionColor = dark ? RGB(0x13, 0x15, 0x1A) : RGB(0xF4, 0xF5, 0xF8);
    const COLORREF textColor = dark ? RGB(0xF2, 0xF4, 0xF8) : RGB(0x1A, 0x1D, 0x24);
    const COLORREF borderColor = dark ? RGB(0x2E, 0x33, 0x42) : RGB(0xCF, 0xD6, 0xE3);
    setAttr(hwnd, kDwmwaCaptionColor, &captionColor, sizeof(captionColor));
    setAttr(hwnd, kDwmwaTextColor, &textColor, sizeof(textColor));
    setAttr(hwnd, kDwmwaBorderColor, &borderColor, sizeof(borderColor));
#else
    static_cast<void>(widget);
    static_cast<void>(dark);
#endif
}

// Disables Windows 10/11 DWM non-client frame, square drop shadow, and conflicting
// corner rounding on translucent frameless popup HWNDs (QMenu, combo popups, etc.)
// so only Qt's anti-aliased rounded surface renders with zero outer square corners.
inline void disableNativePopupSquareFrame(QWidget* popup) {
#ifdef _WIN32
    if (!popup || !popup->isWindow()) return;
    if (QGuiApplication::platformName() != QLatin1String("windows")) return;
    const auto hwnd = reinterpret_cast<HWND>(popup->winId());
    if (!hwnd) return;
    HMODULE dwmapi = GetModuleHandleW(L"dwmapi.dll");
    if (!dwmapi) dwmapi = LoadLibraryW(L"dwmapi.dll");
    if (!dwmapi) return;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(
        GetProcAddress(dwmapi, "DwmSetWindowAttribute"));
    if (!setAttr) return;
    // DWMWA_NCRENDERING_POLICY = 2, DWMNCRP_DISABLED = 1
    constexpr DWORD kDwmwaNcRenderingPolicy = 2;
    const DWORD ncPolicyDisabled = 1;
    setAttr(hwnd, kDwmwaNcRenderingPolicy, &ncPolicyDisabled, sizeof(ncPolicyDisabled));
    // Windows 11 22000+: DWMWA_WINDOW_CORNER_PREFERENCE = 33, DWMWCP_DONOTROUND = 1
    constexpr DWORD kDwmwaWindowCornerPreference = 33;
    const DWORD doNotRound = 1;
    setAttr(hwnd, kDwmwaWindowCornerPreference, &doNotRound, sizeof(doNotRound));
    // Windows 11 22000+: DWMWA_BORDER_COLOR = 34, DWMWA_COLOR_NONE = 0xFFFFFFFE
    constexpr DWORD kDwmwaBorderColor = 34;
    const COLORREF noBorder = 0xFFFFFFFEu;
    setAttr(hwnd, kDwmwaBorderColor, &noBorder, sizeof(noBorder));
#else
    static_cast<void>(popup);
#endif
}

} // namespace fpga::gui
