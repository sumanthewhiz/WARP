// MainWindow.cpp - see MainWindow.h.
//
// Controls are standard BUTTON, EDIT and RichEdit windows, so keyboard navigation, focus and accessibility
// come from Windows; buttons, toggles and tabs are drawn through NM_CUSTOMDRAW (common controls 6). Shapes
// are drawn with GDI+ (antialiased), text with GDI (ClearType). Sizes are in device-independent pixels
// scaled to the window's DPI.
#include "framework.h"
#include "MainWindow.h"
#include "Resource.h"
#include "UiViews.h"
#include "Json.h"

#include <objidl.h>
#include <gdiplus.h>
#include <dwmapi.h>
#include <richedit.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <memory>
#include <thread>
#include <vector>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace MainWindow
{
namespace
{
    namespace G = UiViews::Glyphs;
    constexpr int kTabs = 5;
    const wchar_t* const kTabNames[kTabs] = { L"Overview", L"Activity", L"Summaries", L"Search", L"Status" };

    enum : int
    {
        IdTab = 1100,                                   // + tab index
        IdPause = 1110, IdMore, IdPeriod, IdChipDocuments, IdChipImages, IdChipApps, IdChipWeb, IdDetails,
        IdSearch, IdPrimary, IdRefresh, IdCopy, IdContent,
        IdMenuPeriod = 1200,                            // + period index
        IdMenuPause15 = 1300, IdMenuPause60, IdMenuPauseTomorrow,
        IdMenuDelete15, IdMenuDelete60, IdMenuDeleteToday, IdMenuDeleteAll,
        IdMenuThemeSystem, IdMenuThemeLight, IdMenuThemeDark, IdMenuRaw, IdMenuAbout, IdMenuExit,
    };
    constexpr UINT_PTR kStatusTimer = 0x5701, kLoadingTimer = 0x5702, kNoticeTimer = 0x5703;
    constexpr UINT WM_UI_RESULT = WM_APP + 40, WM_UI_STATUS = WM_APP + 41, WM_UI_NOTICE = WM_APP + 42;
    const wchar_t* const kUiKey = L"Software\\WARP\\UI";

    struct Colors
    {
        COLORREF window, surface, border, text, secondary, tertiary, accent, onAccent, accentHover, accentPressed,
                 control, controlHover, controlPressed, controlBorder, chipOn, chipOnHover, good, warning, problem;
    };
    // Windows 11 light and dark palettes (Fluent): neutral layers, the default blue accent.
    const Colors kLight = {
        RGB(243, 243, 243), RGB(255, 255, 255), RGB(229, 229, 229), RGB(27, 27, 27), RGB(96, 96, 96), RGB(138, 138, 138),
        RGB(0, 95, 184), RGB(255, 255, 255), RGB(25, 108, 189), RGB(49, 123, 194),
        RGB(251, 251, 251), RGB(244, 244, 244), RGB(237, 237, 237), RGB(212, 212, 212), RGB(230, 240, 250), RGB(219, 233, 247),
        RGB(15, 123, 15), RGB(157, 93, 0), RGB(196, 43, 28) };
    const Colors kDark = {
        RGB(32, 32, 32), RGB(43, 43, 43), RGB(56, 56, 56), RGB(255, 255, 255), RGB(204, 204, 204), RGB(157, 157, 157),
        RGB(96, 205, 255), RGB(0, 0, 0), RGB(87, 189, 236), RGB(78, 171, 213),
        RGB(50, 50, 50), RGB(58, 58, 58), RGB(44, 44, 44), RGB(72, 72, 72), RGB(27, 54, 70), RGB(33, 66, 86),
        RGB(108, 203, 95), RGB(252, 225, 0), RGB(255, 153, 164) };

    enum class Look { Tab, Chip, Primary, Standard, Dropdown, Icon };

    struct Faces { std::wstring text, strong, display, icons, mono; };
    struct Fonts { HFONT ui = nullptr, strong = nullptr, title = nullptr, caption = nullptr, icon = nullptr, iconLarge = nullptr; };

    struct Result
    {
        uint64_t          seq = 0;
        int               tab = 0;
        bool              keepScroll = false, followUp = false, ok = false;
        UiViews::Document doc;
        std::string       raw;
    };

    struct State
    {
        HINSTANCE   inst = nullptr;
        HWND        hwnd = nullptr;
        Host        host;
        UINT        dpi = 96;
        Colors      c = kLight;
        Faces       faces;
        Fonts       fonts;
        HBRUSH      surfaceBrush = nullptr, windowBrush = nullptr;
        HICON       icon = nullptr;
        ULONG_PTR   gdiplus = 0;
        HMODULE     richEdit = nullptr;
        int         appearance = 0;          // 0 follows Windows, 1 light, 2 dark
        bool        dark = false;
        bool        raw = false;
        bool        placed = false;
        int         tab = 0;
        int         period[kTabs] = { 2, 2, 0, 2, 2 };   // Overview and Activity: Periods(); Summaries: SummaryPeriods()
        bool        kinds[4] = { true, true, true, true };
        bool        details = false;
        std::wstring query;
        uint64_t    seq = 0;
        uint64_t    tabSeq[kTabs] = {};
        bool        hasCache[kTabs] = {};
        UiViews::Document cache[kTabs];
        std::string lastRaw[kTabs];
        bool        searchFocused = false;
        std::atomic<bool> statusInFlight{ false };
        UiViews::StatusBar status;
        bool        haveStatus = false;
        std::wstring notice;
        RECT        rcTabs{}, rcCard{}, rcSearch{}, rcStatus{};
        struct
        {
            HWND tabs[kTabs] = {};
            HWND pause = nullptr, more = nullptr, period = nullptr, chips[4] = {}, details = nullptr, search = nullptr,
                 primary = nullptr, refresh = nullptr, copy = nullptr, content = nullptr;
        } ui;
    };
    State g;

    // ------------------------------------------------------------------------------------------
    // Metrics, fonts, theme
    // ------------------------------------------------------------------------------------------
    int S(int v) { return MulDiv(v, (int)g.dpi, 96); }

    bool HasFace(const wchar_t* face)
    {
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcsncpy_s(lf.lfFaceName, face, _TRUNCATE);
        bool found = false;
        HDC dc = GetDC(nullptr);
        EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int { *(bool*)p = true; return 0; },
                            (LPARAM)&found, 0);
        ReleaseDC(nullptr, dc);
        return found;
    }

    void DetectFaces()
    {
        const bool variable = HasFace(L"Segoe UI Variable Text") && HasFace(L"Segoe UI Variable Text Semibold");
        g.faces.text = variable ? L"Segoe UI Variable Text" : L"Segoe UI";
        g.faces.strong = variable ? L"Segoe UI Variable Text Semibold" : L"Segoe UI Semibold";
        g.faces.display = variable && HasFace(L"Segoe UI Variable Display Semib") ? L"Segoe UI Variable Display Semib" : g.faces.strong;
        g.faces.icons = HasFace(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
        g.faces.mono = HasFace(L"Cascadia Mono") ? L"Cascadia Mono" : L"Consolas";
    }

    HFONT MakeFont(const std::wstring& face, int tenthsOfPoint)
    {
        return CreateFontW(-MulDiv(tenthsOfPoint, (int)g.dpi, 720), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face.c_str());
    }

    void DestroyFonts()
    {
        for (HFONT* f : { &g.fonts.ui, &g.fonts.strong, &g.fonts.title, &g.fonts.caption, &g.fonts.icon, &g.fonts.iconLarge })
            if (*f) { DeleteObject(*f); *f = nullptr; }
    }

    void CreateFonts()
    {
        DestroyFonts();
        g.fonts.ui = MakeFont(g.faces.text, 105);
        g.fonts.strong = MakeFont(g.faces.strong, 105);
        g.fonts.title = MakeFont(g.faces.display, 150);
        g.fonts.caption = MakeFont(g.faces.text, 90);
        g.fonts.icon = MakeFont(g.faces.icons, 105);
        g.fonts.iconLarge = MakeFont(g.faces.icons, 120);
        if (g.icon) DestroyIcon(g.icon);
        g.icon = nullptr;
        LoadIconWithScaleDown(g.inst, MAKEINTRESOURCEW(IDI_WARP), S(28), S(28), &g.icon);
    }

    bool WindowsUsesDarkApps()
    {
        DWORD v = 1, size = sizeof(v);
        return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                            RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS && v == 0;
    }

    DWORD ReadPreference(const wchar_t* name, DWORD def)
    {
        DWORD v = def, size = sizeof(v);
        return RegGetValueW(HKEY_CURRENT_USER, kUiKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS ? v : def;
    }

    void WritePreference(const wchar_t* name, DWORD v)
    {
        HKEY k = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, kUiKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS)
        {
            RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
            RegCloseKey(k);
        }
    }

    UiViews::Palette Palette()
    {
        return { g.c.text, g.c.secondary, g.c.tertiary, g.c.accent, g.c.good, g.c.warning, g.c.problem };
    }

    UiViews::Fonts RtfFonts()
    {
        UiViews::Fonts f;
        f.body = g.faces.text;
        f.strong = g.faces.strong;
        f.icons = g.faces.icons;
        f.mono = g.faces.mono;
        return f;
    }

    // ------------------------------------------------------------------------------------------
    // Drawing helpers
    // ------------------------------------------------------------------------------------------
    Gdiplus::Color Gc(COLORREF c) { return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c)); }

    void RoundedPath(Gdiplus::GraphicsPath& p, const Gdiplus::RectF& r, float radius)
    {
        const float d = (std::min)(radius * 2, (std::min)(r.Width, r.Height));
        if (d <= 0.5f)
        {
            p.AddRectangle(r);
            return;
        }
        p.AddArc(r.X, r.Y, d, d, 180, 90);
        p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
        p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
        p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
        p.CloseFigure();
    }

    // A rounded rectangle filling rc; the border (if any) is drawn inside rc.
    void FillRounded(HDC dc, const RECT& rc, int radius, COLORREF fill, const COLORREF* border = nullptr, float width = 1.0f)
    {
        Gdiplus::Graphics gr(dc);
        gr.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const float inset = border ? width / 2.0f : 0.0f;
        Gdiplus::GraphicsPath path;
        RoundedPath(path, Gdiplus::RectF(rc.left + inset, rc.top + inset, (rc.right - rc.left) - 2 * inset, (rc.bottom - rc.top) - 2 * inset),
                    (float)radius);
        Gdiplus::SolidBrush brush(Gc(fill));
        gr.FillPath(&brush, &path);
        if (border)
        {
            Gdiplus::Pen pen(Gc(*border), width);
            gr.DrawPath(&pen, &path);
        }
    }

    void StrokeRounded(HDC dc, const RECT& rc, int radius, COLORREF color, float width)
    {
        Gdiplus::Graphics gr(dc);
        gr.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        const float inset = width / 2.0f;
        Gdiplus::GraphicsPath path;
        RoundedPath(path, Gdiplus::RectF(rc.left + inset, rc.top + inset, (rc.right - rc.left) - 2 * inset, (rc.bottom - rc.top) - 2 * inset),
                    (float)radius);
        Gdiplus::Pen pen(Gc(color), width);
        gr.DrawPath(&pen, &path);
    }

    void Dot(HDC dc, int cx, int cy, int radius, COLORREF color)
    {
        Gdiplus::Graphics gr(dc);
        gr.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush b(Gc(color));
        gr.FillEllipse(&b, (float)(cx - radius), (float)(cy - radius), (float)(2 * radius), (float)(2 * radius));
    }

    void Fill(HDC dc, const RECT& r, COLORREF color)
    {
        HBRUSH b = CreateSolidBrush(color);
        FillRect(dc, &r, b);
        DeleteObject(b);
    }

    void Text(HDC dc, const std::wstring& s, RECT r, HFONT font, COLORREF color, UINT format)
    {
        HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, color);
        DrawTextW(dc, s.c_str(), (int)s.size(), &r, format | DT_NOPREFIX);
        SelectObject(dc, old);
    }

    SIZE Measure(HFONT font, const std::wstring& s)
    {
        SIZE sz{};
        HDC dc = GetDC(g.hwnd);
        HGDIOBJ old = SelectObject(dc, font);
        GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
        SelectObject(dc, old);
        ReleaseDC(g.hwnd, dc);
        return sz;
    }

    std::wstring WindowText(HWND h)
    {
        wchar_t buf[256] = {};
        GetWindowTextW(h, buf, 256);
        return buf;
    }

    // ------------------------------------------------------------------------------------------
    // Controls
    // ------------------------------------------------------------------------------------------
    bool Paused() { return g.haveStatus ? g.status.paused : (g.host.paused && g.host.paused()); }

    Look LookOf(int id)
    {
        if (id >= IdTab && id < IdTab + kTabs) return Look::Tab;
        if ((id >= IdChipDocuments && id <= IdChipWeb) || id == IdDetails) return Look::Chip;
        if (id == IdPrimary) return Look::Primary;
        if (id == IdPeriod) return Look::Dropdown;
        if (id == IdMore) return Look::Icon;
        return Look::Standard;
    }

    wchar_t GlyphOf(int id)
    {
        switch (id)
        {
        case IdPause: return Paused() ? G::Play : G::Pause;
        case IdMore: return G::More;
        case IdRefresh: return G::Refresh;
        case IdCopy: return G::Copy;
        default: return 0;
        }
    }

    int ButtonWidth(HWND h)
    {
        const int id = GetDlgCtrlID(h);
        const std::wstring text = WindowText(h);
        switch (LookOf(id))
        {
        case Look::Icon: return S(36);
        case Look::Chip: return Measure(g.fonts.ui, text).cx + S(14 + 18 + 14);
        case Look::Dropdown: return Measure(g.fonts.ui, text).cx + S(14 + 10 + 14 + 14);
        case Look::Tab: return Measure(g.fonts.strong, text).cx + S(24);
        default: return Measure(g.fonts.ui, text).cx + S(GlyphOf(id) ? 14 + 16 + 8 + 16 : 32);
        }
    }

    HWND MakeButton(const wchar_t* text, int id, DWORD style)
    {
        HWND h = CreateWindowExW(0, WC_BUTTONW, text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | style, 0, 0, 0, 0, g.hwnd,
                                 (HMENU)(INT_PTR)id, g.inst, nullptr);
        SendMessageW(h, WM_SETFONT, (WPARAM)g.fonts.ui, FALSE);
        return h;
    }

    void Place(HWND h, int x, int y, int w, int height, bool show = true)
    {
        SetWindowPos(h, nullptr, x, y, w, height, SWP_NOZORDER | SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    }

    void Hide(HWND h) { ShowWindow(h, SW_HIDE); }

    LRESULT DrawButton(NMCUSTOMDRAW& cd)
    {
        if (cd.dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
        HWND h = cd.hdr.hwndFrom;
        const int id = (int)cd.hdr.idFrom;
        const Look look = LookOf(id);
        const bool hot = (cd.uItemState & CDIS_HOT) != 0;
        const bool pressed = (cd.uItemState & CDIS_SELECTED) != 0;
        const bool disabled = (cd.uItemState & CDIS_DISABLED) != 0;
        const bool focus = (cd.uItemState & CDIS_FOCUS) != 0 && !(SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
        const bool checked = SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED;
        const std::wstring text = WindowText(h);
        HDC dc = cd.hdc;
        RECT r = cd.rc;
        Fill(dc, r, g.c.window);
        const int radius = S(4);
        RECT body = r;
        InflateRect(&body, -S(1), -S(1));

        switch (look)
        {
        case Look::Tab:
        {
            Fill(dc, RECT{ r.left, r.bottom - 1, r.right, r.bottom }, g.c.border);     // the divider under the tab strip
            if ((hot || pressed) && !checked)
            {
                RECT hover = r;
                InflateRect(&hover, -S(2), -S(5));
                FillRounded(dc, hover, radius, pressed ? g.c.controlPressed : g.c.controlHover);
            }
            Text(dc, text, r, checked ? g.fonts.strong : g.fonts.ui, checked || hot ? g.c.text : g.c.secondary,
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (checked)
            {
                const int w = (std::max)(S(16), (int)Measure(g.fonts.strong, text).cx - S(4));
                const int cx = (r.left + r.right) / 2;
                const RECT bar{ cx - w / 2, r.bottom - S(3), cx + w / 2, r.bottom };
                FillRounded(dc, bar, S(2), g.c.accent);
            }
            break;
        }
        case Look::Chip:
        {
            const COLORREF fill = checked ? (hot ? g.c.chipOnHover : g.c.chipOn) : pressed ? g.c.controlPressed : hot ? g.c.controlHover : g.c.control;
            const COLORREF border = checked ? g.c.accent : g.c.controlBorder;
            FillRounded(dc, body, (body.bottom - body.top) / 2, fill, &border);
            const int textW = Measure(g.fonts.ui, text).cx;
            const int contentW = textW + S(checked ? 18 : 0);
            int x = (r.left + r.right - contentW) / 2;
            if (checked)
            {
                Text(dc, std::wstring(1, G::Check), RECT{ x, r.top, x + S(16), r.bottom }, g.fonts.icon, g.c.accent, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                x += S(18);
            }
            Text(dc, text, RECT{ x, r.top, r.right, r.bottom }, g.fonts.ui, checked ? g.c.accent : g.c.text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            break;
        }
        case Look::Primary:
        {
            const COLORREF fill = disabled ? g.c.control : pressed ? g.c.accentPressed : hot ? g.c.accentHover : g.c.accent;
            if (disabled) FillRounded(dc, body, radius, fill, &g.c.controlBorder);
            else FillRounded(dc, body, radius, fill);
            Text(dc, text, r, g.fonts.ui, disabled ? g.c.tertiary : g.c.onAccent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            break;
        }
        case Look::Icon:
        {
            if (hot || pressed) FillRounded(dc, body, radius, pressed ? g.c.controlPressed : g.c.controlHover);
            Text(dc, std::wstring(1, GlyphOf(id)), r, g.fonts.iconLarge, g.c.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            break;
        }
        case Look::Standard:
        case Look::Dropdown:
        {
            const COLORREF fill = pressed ? g.c.controlPressed : hot ? g.c.controlHover : g.c.control;
            FillRounded(dc, body, radius, fill, &g.c.controlBorder);
            const wchar_t glyph = GlyphOf(id);
            if (look == Look::Dropdown)
            {
                Text(dc, text, RECT{ r.left + S(14), r.top, r.right - S(34), r.bottom }, g.fonts.ui, g.c.text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                Text(dc, std::wstring(1, G::ChevronDown), RECT{ r.right - S(30), r.top, r.right - S(12), r.bottom }, g.fonts.icon, g.c.secondary,
                     DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            }
            else if (glyph)
            {
                const int textW = Measure(g.fonts.ui, text).cx;
                int x = (r.left + r.right - (S(16 + 8) + textW)) / 2;
                Text(dc, std::wstring(1, glyph), RECT{ x, r.top, x + S(16), r.bottom }, g.fonts.icon, g.c.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                x += S(16 + 8);
                Text(dc, text, RECT{ x, r.top, r.right, r.bottom }, g.fonts.ui, disabled ? g.c.tertiary : g.c.text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
            else Text(dc, text, r, g.fonts.ui, disabled ? g.c.tertiary : g.c.text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            break;
        }
        }
        if (focus)
        {
            RECT ring = r;
            if (look == Look::Tab) InflateRect(&ring, -S(1), -S(4));
            StrokeRounded(dc, ring, look == Look::Chip ? (ring.bottom - ring.top) / 2 : S(5), g.c.text, (float)S(2));
        }
        return CDRF_SKIPDEFAULT;
    }

    // ------------------------------------------------------------------------------------------
    // Layout and painting
    // ------------------------------------------------------------------------------------------
    constexpr int kHeader = 60, kTabsHeight = 40, kControl = 32, kStatusBar = 30, kMargin = 24;

    void SetContentPadding()
    {
        RECT rc;
        GetClientRect(g.ui.content, &rc);
        rc.left += S(24);
        rc.right -= S(16);
        rc.top += S(18);
        rc.bottom -= S(12);
        if (rc.right > rc.left && rc.bottom > rc.top) SendMessageW(g.ui.content, EM_SETRECT, 0, (LPARAM)&rc);
    }

    void LayoutCommandBar(int left, int right, int top)
    {
        const int h = S(kControl), gap = S(8), groupGap = S(16);
        for (HWND w : { g.ui.period, g.ui.chips[0], g.ui.chips[1], g.ui.chips[2], g.ui.chips[3], g.ui.details, g.ui.search, g.ui.primary,
                        g.ui.refresh, g.ui.copy })
            Hide(w);
        g.rcSearch = RECT{};
        const auto t = (Tab)g.tab;
        // Right-hand actions.
        int x = right;
        auto placeRight = [&](HWND w)
        {
            const int width = ButtonWidth(w);
            x -= width;
            Place(w, x, top, width, h);
            x -= gap;
        };
        if (t == Tab::Search) placeRight(g.ui.primary);
        else if (t == Tab::Status) { placeRight(g.ui.refresh); placeRight(g.ui.copy); }
        else placeRight(g.ui.refresh);
        const int rightEdge = x - groupGap + gap;

        // Left-hand filters.
        int cx = left;
        auto placeLeft = [&](HWND w, int gapBefore)
        {
            const int width = ButtonWidth(w);
            if (cx + gapBefore + width > rightEdge) return;
            cx += cx > left ? gapBefore : 0;
            Place(w, cx, top, width, h);
            cx += width;
        };
        const bool kinds = t == Tab::Overview || t == Tab::Activity || t == Tab::Search;
        const bool details = t == Tab::Activity || t == Tab::Summaries || t == Tab::Search;
        if (t == Tab::Search)
        {
            int chipsWidth = 0;
            for (HWND w : g.ui.chips) chipsWidth += ButtonWidth(w) + S(6);
            chipsWidth += ButtonWidth(g.ui.details) + groupGap;
            const int boxW = (std::max)(S(200), (std::min)(S(520), rightEdge - left - chipsWidth - groupGap));
            g.rcSearch = RECT{ left, top, left + boxW, top + h };
            TEXTMETRICW tm{};
            HDC dc = GetDC(g.hwnd);
            HGDIOBJ old = SelectObject(dc, g.fonts.ui);
            GetTextMetricsW(dc, &tm);
            SelectObject(dc, old);
            ReleaseDC(g.hwnd, dc);
            const int editH = tm.tmHeight + S(2);
            Place(g.ui.search, left + S(36), top + (h - editH) / 2, boxW - S(36) - S(10), editH);
            cx = left + boxW;
            for (int i = 0; i < 4; ++i) placeLeft(g.ui.chips[i], i == 0 ? groupGap : S(6));
        }
        else if (t != Tab::Status)
        {
            placeLeft(g.ui.period, 0);
            if (kinds)
                for (int i = 0; i < 4; ++i) placeLeft(g.ui.chips[i], i == 0 ? groupGap : S(6));
        }
        if (details) placeLeft(g.ui.details, groupGap);
    }

    void Layout()
    {
        if (!g.hwnd || !g.ui.content) return;
        RECT rc;
        GetClientRect(g.hwnd, &rc);
        const int W = rc.right, H = rc.bottom, m = S(kMargin), h = S(kControl);
        // Header: recording controls on the right.
        int x = W - m;
        Place(g.ui.more, x - S(36), (S(kHeader) - h) / 2 + S(2), S(36), h);
        x -= S(36) + S(8);
        const int pw = ButtonWidth(g.ui.pause);
        Place(g.ui.pause, x - pw, (S(kHeader) - h) / 2 + S(2), pw, h);
        // Tabs: the first tab's text lines up with the margin.
        int tx = m - S(12);
        for (int i = 0; i < kTabs; ++i)
        {
            const int w = ButtonWidth(g.ui.tabs[i]);
            Place(g.ui.tabs[i], tx, S(kHeader), w, S(kTabsHeight));
            tx += w;
        }
        g.rcTabs = RECT{ 0, S(kHeader), W, S(kHeader) + S(kTabsHeight) };
        const int cmdTop = g.rcTabs.bottom + S(16);
        LayoutCommandBar(m, W - m, cmdTop);
        g.rcStatus = RECT{ 0, H - S(kStatusBar), W, H };
        g.rcCard = RECT{ m, cmdTop + h + S(16), W - m, g.rcStatus.top - S(16) };
        if (g.rcCard.bottom < g.rcCard.top + S(40)) g.rcCard.bottom = g.rcCard.top + S(40);
        Place(g.ui.content, g.rcCard.left + S(1), g.rcCard.top + S(1), g.rcCard.right - g.rcCard.left - S(2), g.rcCard.bottom - g.rcCard.top - S(2));
        SetContentPadding();
        InvalidateRect(g.hwnd, nullptr, FALSE);
    }

    void PaintStatusBar(HDC dc)
    {
        const RECT& s = g.rcStatus;
        Fill(dc, RECT{ s.left, s.top, s.right, s.top + 1 }, g.c.border);
        const int m = S(kMargin);
        const int cy = (s.top + s.bottom) / 2;
        COLORREF dot = g.c.tertiary;
        std::wstring first = L"Starting", rest;
        if (g.haveStatus)
        {
            switch (g.status.state)
            {
            case UiViews::StatusBar::State::Recording: dot = g.c.good; break;
            case UiViews::StatusBar::State::Paused: dot = g.c.warning; break;
            case UiViews::StatusBar::State::Problem: dot = g.c.problem; break;
            default: break;
            }
            first = g.status.recording;
            for (const std::wstring* part : { &g.status.summaries, &g.status.processor })
                if (!part->empty()) rest += L"  \x00B7  " + *part;
        }
        Dot(dc, m + S(4), cy, S(4), dot);
        const int x = m + S(16);
        const int firstW = Measure(g.fonts.caption, first).cx;
        Text(dc, first, RECT{ x, s.top, x + firstW + S(2), s.bottom }, g.fonts.caption, g.c.text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        std::wstring right = g.notice;
        COLORREF rightColor = g.c.accent;
        if (right.empty() && g.haveStatus && !g.status.problem.empty())
        {
            right = g.status.problem;
            rightColor = g.c.problem;
        }
        if (right.empty())
        {
            right = L"WARP " + g.host.version;
            rightColor = g.c.tertiary;
        }
        const int rightW = Measure(g.fonts.caption, right).cx;
        Text(dc, right, RECT{ s.right - m - rightW, s.top, s.right - m, s.bottom }, g.fonts.caption, rightColor, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        Text(dc, rest, RECT{ x + firstW, s.top, s.right - m - rightW - S(24), s.bottom }, g.fonts.caption, g.c.secondary,
             DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    void Paint(HDC target)
    {
        RECT rc;
        GetClientRect(g.hwnd, &rc);
        const int W = rc.right, H = rc.bottom;
        if (W <= 0 || H <= 0) return;
        HDC dc = CreateCompatibleDC(target);
        HBITMAP bmp = CreateCompatibleBitmap(target, W, H);
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        Fill(dc, rc, g.c.window);

        // Header: the app's mark and name.
        const int m = S(kMargin);
        const int iconSize = S(28);
        const int top = (S(kHeader) - iconSize) / 2 + S(2);
        if (g.icon) DrawIconEx(dc, m, top, g.icon, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        const int tx = m + iconSize + S(12);
        Text(dc, L"WARP", RECT{ tx, S(10), tx + S(200), S(36) }, g.fonts.title, g.c.text, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
        Text(dc, L"Windows Activity Reasoning Platform", RECT{ tx, S(36), tx + S(420), S(54) }, g.fonts.caption, g.c.secondary,
             DT_LEFT | DT_TOP | DT_SINGLELINE);

        // Tabs sit on a divider.
        Fill(dc, RECT{ 0, g.rcTabs.bottom - 1, W, g.rcTabs.bottom }, g.c.border);

        // The search field (Search tab).
        if (!IsRectEmpty(&g.rcSearch))
        {
            FillRounded(dc, g.rcSearch, S(4), g.c.surface, &g.c.controlBorder);
            if (g.searchFocused)
            {
                const RECT line{ g.rcSearch.left + S(1), g.rcSearch.bottom - S(2), g.rcSearch.right - S(1), g.rcSearch.bottom };
                FillRounded(dc, line, S(1), g.c.accent);
            }
            Text(dc, std::wstring(1, G::Search), RECT{ g.rcSearch.left + S(12), g.rcSearch.top, g.rcSearch.left + S(30), g.rcSearch.bottom },
                 g.fonts.icon, g.c.secondary, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }

        // The content card.
        FillRounded(dc, g.rcCard, S(8), g.c.surface, &g.c.border);
        PaintStatusBar(dc);

        BitBlt(target, 0, 0, W, H, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBmp);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    // ------------------------------------------------------------------------------------------
    // Content
    // ------------------------------------------------------------------------------------------
    struct StreamSource { const std::string* text; size_t pos; };

    DWORD CALLBACK StreamIn(DWORD_PTR cookie, LPBYTE buffer, LONG size, LONG* written)
    {
        auto* s = reinterpret_cast<StreamSource*>(cookie);
        const size_t n = (std::min)((size_t)size, s->text->size() - s->pos);
        memcpy(buffer, s->text->data() + s->pos, n);
        s->pos += n;
        *written = (LONG)n;
        return 0;
    }

    void ShowDocument(const UiViews::Document& doc, bool keepScroll)
    {
        HWND c = g.ui.content;
        POINT scroll{};
        if (keepScroll) SendMessageW(c, EM_GETSCROLLPOS, 0, (LPARAM)&scroll);
        const std::string rtf = UiViews::ToRtf(doc, Palette(), RtfFonts());
        SendMessageW(c, WM_SETREDRAW, FALSE, 0);
        StreamSource src{ &rtf, 0 };
        EDITSTREAM es{ (DWORD_PTR)&src, 0, StreamIn };
        SendMessageW(c, EM_STREAMIN, SF_RTF, (LPARAM)&es);
        SendMessageW(c, EM_SETSEL, 0, 0);
        SendMessageW(c, EM_SETSCROLLPOS, 0, (LPARAM)&scroll);
        SendMessageW(c, WM_SETREDRAW, TRUE, 0);
        // Repaint all of it now: the new document replaces the old one in a single frame.
        RedrawWindow(c, nullptr, nullptr, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    void ShowTabContent(bool keepScroll)
    {
        const int t = g.tab;
        if (g.raw && !g.lastRaw[t].empty()) ShowDocument(UiViews::RawJson(g.lastRaw[t], UiViews::Clock::System()), keepScroll);
        else if (g.hasCache[t]) ShowDocument(g.cache[t], keepScroll);
        else ShowDocument(UiViews::Document(), false);
    }

    std::string KindsJson()
    {
        static const char* const names[4] = { "document", "image", "app", "web" };
        std::string out = "[";
        for (int i = 0; i < 4; ++i)
            if (g.kinds[i]) out += std::string(out.size() > 1 ? "," : "") + "\"" + names[i] + "\"";
        return out + "]";
    }

    using Builder = std::function<UiViews::Document(const WarpJson::Value&, const UiViews::Clock&)>;

    void Request(int tab, const std::string& json, Builder build, bool keepScroll, bool followUp = false)
    {
        const uint64_t seq = ++g.seq;
        g.tabSeq[tab] = seq;
        if (!g.hasCache[tab] && tab == g.tab) SetTimer(g.hwnd, kLoadingTimer, 350, nullptr);
        const Host host = g.host;
        const HWND hwnd = g.hwnd;
        std::thread([seq, tab, json, build, keepScroll, followUp, host, hwnd]()
        {
            auto* r = new Result();
            r->seq = seq;
            r->tab = tab;
            r->keepScroll = keepScroll;
            r->followUp = followUp;
            try
            {
                if (!host.ready || !host.ready())
                    r->doc = UiViews::Message(L"WARP is starting", L"Your history appears here in a moment.");
                else
                {
                    r->raw = host.call(json);
                    const WarpJson::ParseResult pr = WarpJson::Parse(r->raw);
                    if (!pr.ok) r->doc = UiViews::Message(L"WARP sent an unreadable answer", L"See WARP's log for details.");
                    else if (!pr.value.get("ok").asBool(false)) r->doc = UiViews::ApiError(pr.value);
                    else
                    {
                        r->doc = build(pr.value, UiViews::Clock::System());
                        r->ok = true;
                    }
                }
            }
            catch (...)
            {
                r->doc = UiViews::Message(L"Something went wrong", L"See WARP's log for details.");
            }
            if (!PostMessageW(hwnd, WM_UI_RESULT, 0, (LPARAM)r)) delete r;
        }).detach();
    }

    void RequestOverview(bool waitForModel)
    {
        const int64_t secs = UiViews::Periods()[g.period[(int)Tab::Overview]].secs;
        const std::string json = "{\"op\":\"GetContextSummary\",\"window_secs\":" + std::to_string(secs) + ",\"wait_ms\":" +
                                 (waitForModel ? "120000" : "0") + ",\"include_items\":true,\"kinds\":" + KindsJson() + "}";
        Request((int)Tab::Overview, json, [secs](const WarpJson::Value& v, const UiViews::Clock& c) { return UiViews::Overview(v, secs, c); },
                waitForModel, waitForModel);
    }

    void Load(bool keepScroll)
    {
        const auto t = (Tab)g.tab;
        switch (t)
        {
        case Tab::Overview: RequestOverview(false); break;
        case Tab::Activity:
        {
            const int64_t secs = UiViews::Periods()[g.period[g.tab]].secs;
            const bool details = g.details;
            const auto appName = g.host.appName;
            Request(g.tab, "{\"op\":\"QueryActivity\",\"window_secs\":" + std::to_string(secs) + ",\"limit\":400,\"include_detailed\":" +
                               (details ? "true" : "false") + ",\"kinds\":" + KindsJson() + "}",
                    [secs, details, appName](const WarpJson::Value& v, const UiViews::Clock& c) { return UiViews::Activity(v, secs, details, c, appName); },
                    keepScroll);
            break;
        }
        case Tab::Summaries:
        {
            const int64_t secs = UiViews::SummaryPeriods()[g.period[g.tab]].secs;
            const bool details = g.details;
            Request(g.tab, "{\"op\":\"ListContextSummaries\",\"window_secs\":" + std::to_string(secs) + ",\"limit\":200}",
                    [secs, details](const WarpJson::Value& v, const UiViews::Clock& c) { return UiViews::Summaries(v, secs, details, c); }, keepScroll);
            break;
        }
        case Tab::Search:
        {
            if (g.query.empty())
            {
                g.cache[g.tab] = UiViews::Message(L"Search your history",
                                                  L"Find documents, images, apps and web pages by name or by what their summaries say.");
                g.hasCache[g.tab] = true;
                g.lastRaw[g.tab].clear();
                ++g.tabSeq[g.tab];
                ShowTabContent(false);
                return;
            }
            std::string q;
            WarpJson::Writer w(q);
            w.String(g.query);
            const std::wstring query = g.query;
            const bool details = g.details;
            Request(g.tab, "{\"op\":\"SearchActivity\",\"query\":" + q + ",\"limit\":50,\"kinds\":" + KindsJson() + "}",
                    [query, details](const WarpJson::Value& v, const UiViews::Clock& c) { return UiViews::Search(v, query, details, c); }, keepScroll);
            break;
        }
        case Tab::Status:
            Request(g.tab, "{\"op\":\"GetStatus\"}", [](const WarpJson::Value& v, const UiViews::Clock& c) { return UiViews::Status(v, c); }, keepScroll);
            break;
        }
    }

    void PollStatus()
    {
        if (!g.hwnd || g.statusInFlight.exchange(true)) return;
        const Host host = g.host;
        const HWND hwnd = g.hwnd;
        std::thread([host, hwnd]()
        {
            auto* b = new UiViews::StatusBar();
            try
            {
                if (host.ready && host.ready())
                {
                    const WarpJson::ParseResult pr = WarpJson::Parse(host.call("{\"op\":\"GetStatus\"}"));
                    if (pr.ok) *b = UiViews::StatusBarFrom(pr.value, UiViews::Clock::System());
                }
                else b->recording = L"Starting";
            }
            catch (...) {}
            if (!PostMessageW(hwnd, WM_UI_STATUS, 0, (LPARAM)b))
            {
                delete b;
                g.statusInFlight = false;
            }
        }).detach();
    }

    void Notify(const std::wstring& text)
    {
        g.notice = text;
        SetTimer(g.hwnd, kNoticeTimer, 8000, nullptr);
        InvalidateRect(g.hwnd, &g.rcStatus, FALSE);
    }

    void UpdatePauseButton()
    {
        const wchar_t* label = Paused() ? L"Resume" : L"Pause";
        if (WindowText(g.ui.pause) != label)
        {
            SetWindowTextW(g.ui.pause, label);
            Layout();
        }
        InvalidateRect(g.ui.pause, nullptr, FALSE);
    }

    void SelectTab(int tab)
    {
        tab = (std::max)(0, (std::min)(kTabs - 1, tab));
        g.tab = tab;
        for (int i = 0; i < kTabs; ++i)
        {
            SendMessageW(g.ui.tabs[i], BM_SETCHECK, i == tab ? BST_CHECKED : BST_UNCHECKED, 0);
            InvalidateRect(g.ui.tabs[i], nullptr, FALSE);
        }
        const auto& periods = tab == (int)Tab::Summaries ? UiViews::SummaryPeriods() : UiViews::Periods();
        SetWindowTextW(g.ui.period, periods[(std::min)((size_t)g.period[tab], periods.size() - 1)].label);
        Layout();
        ShowTabContent(false);
        if (IsWindowVisible(g.hwnd)) Load(false);
        if (tab == (int)Tab::Search) SetFocus(g.ui.search);
    }

    void RunSearch()
    {
        wchar_t buf[300] = {};
        GetWindowTextW(g.ui.search, buf, 300);
        std::wstring q = buf;
        while (!q.empty() && iswspace(q.back())) q.pop_back();
        size_t i = 0;
        while (i < q.size() && iswspace(q[i])) ++i;
        g.query = q.substr(i);
        g.hasCache[(int)Tab::Search] = false;
        Load(false);
    }

    // ------------------------------------------------------------------------------------------
    // Menus and dialogs
    // ------------------------------------------------------------------------------------------
    int PopupAt(HWND anchor, HMENU menu, bool alignRight)
    {
        RECT r;
        GetWindowRect(anchor, &r);
        TPMPARAMS tpm{ sizeof(tpm), r };
        const UINT flags = TPM_RETURNCMD | TPM_NONOTIFY | TPM_VERTICAL | (alignRight ? TPM_RIGHTALIGN : TPM_LEFTALIGN);
        return (int)TrackPopupMenuEx(menu, flags, alignRight ? r.right : r.left, r.bottom + S(2), g.hwnd, &tpm);
    }

    void ApplyTheme(bool rerender);

    void OnPeriod()
    {
        const auto& periods = g.tab == (int)Tab::Summaries ? UiViews::SummaryPeriods() : UiViews::Periods();
        HMENU menu = CreatePopupMenu();
        for (size_t i = 0; i < periods.size(); ++i)
        {
            MENUITEMINFOW mi{ sizeof(mi) };
            mi.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_STRING;
            mi.fType = MFT_STRING | MFT_RADIOCHECK;
            mi.fState = (int)i == g.period[g.tab] ? MFS_CHECKED : 0;
            mi.wID = IdMenuPeriod + (UINT)i;
            mi.dwTypeData = const_cast<wchar_t*>(periods[i].label);
            InsertMenuItemW(menu, (UINT)i, TRUE, &mi);
        }
        const int cmd = PopupAt(g.ui.period, menu, false);
        DestroyMenu(menu);
        if (cmd >= IdMenuPeriod && cmd < IdMenuPeriod + (int)periods.size() && cmd - IdMenuPeriod != g.period[g.tab])
        {
            g.period[g.tab] = cmd - IdMenuPeriod;
            SetWindowTextW(g.ui.period, periods[g.period[g.tab]].label);
            Layout();
            g.hasCache[g.tab] = false;
            Load(false);
        }
    }

    int64_t TomorrowMorning()
    {
        time_t now = time(nullptr);
        struct tm lt = {};
        localtime_s(&lt, &now);
        lt.tm_mday += 1;
        lt.tm_hour = 6;
        lt.tm_min = 0;
        lt.tm_sec = 0;
        return (int64_t)mktime(&lt);
    }

    void OnPause()
    {
        if (!g.host.setPausedUntil) return;
        if (Paused())
        {
            g.host.setPausedUntil(0);
            Notify(L"Recording resumed");
        }
        else
        {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, IdMenuPause15, L"Pause for 15 minutes");
            AppendMenuW(menu, MF_STRING, IdMenuPause60, L"Pause for 1 hour");
            AppendMenuW(menu, MF_STRING, IdMenuPauseTomorrow, L"Pause until tomorrow morning");
            const int cmd = PopupAt(g.ui.pause, menu, true);
            DestroyMenu(menu);
            const int64_t now = (int64_t)time(nullptr);
            int64_t until = 0;
            if (cmd == IdMenuPause15) until = now + 15 * 60;
            else if (cmd == IdMenuPause60) until = now + 3600;
            else if (cmd == IdMenuPauseTomorrow) until = TomorrowMorning();
            if (!until) return;
            if (!g.host.setPausedUntil(until)) Notify(L"Pausing is turned off by your organization");
            else Notify(L"Recording paused");
        }
        OnRecordingChanged();
    }

    // Task dialogs come to the front (WARP may start them from the background).
    HRESULT CALLBACK ForegroundCallback(HWND h, UINT msg, WPARAM, LPARAM, LONG_PTR)
    {
        if (msg == TDN_CREATED) SetForegroundWindow(h);
        return S_OK;
    }

    HRESULT CALLBACK AboutCallback(HWND h, UINT msg, WPARAM, LPARAM, LONG_PTR data)
    {
        if (msg == TDN_HYPERLINK_CLICKED && data)
            ShellExecuteW(h, L"open", reinterpret_cast<const std::wstring*>(data)->c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return S_OK;
    }

    HRESULT CALLBACK InstallCallback(HWND h, UINT msg, WPARAM, LPARAM, LONG_PTR)
    {
        if (msg == TDN_CREATED)
        {
            SendMessageW(h, TDM_SET_BUTTON_ELEVATION_REQUIRED_STATE, 100, TRUE);   // the administrator shield on Install
            SetForegroundWindow(h);
        }
        return S_OK;
    }

    // The content pane is read-only: Tab, Enter and Esc go to the window (keyboard users can leave it).
    LRESULT CALLBACK ContentProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
    {
        if (msg == WM_GETDLGCODE) return DefSubclassProc(h, msg, wParam, lParam) & ~(LRESULT)(DLGC_WANTTAB | DLGC_WANTALLKEYS);
        return DefSubclassProc(h, msg, wParam, lParam);
    }

    HICON DialogIcon()
    {
        HICON icon = nullptr;
        LoadIconWithScaleDown(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_WARP), GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), &icon);
        return icon;
    }

    void OnAbout()
    {
        TASKDIALOGCONFIG tc{ sizeof(tc) };
        tc.hwndParent = g.hwnd;
        tc.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_USE_HICON_MAIN;
        tc.hMainIcon = DialogIcon();
        tc.pszWindowTitle = L"About WARP";
        const std::wstring title = L"WARP " + g.host.version;
        tc.pszMainInstruction = title.c_str();
        const std::wstring content =
            L"Windows Activity Reasoning Platform\n\n"
            L"WARP keeps a private history of the documents, images, apps and web pages you use on this PC, and summarizes them "
            L"with an AI model that runs only on this PC. Apps such as Search can ask it what matters to you.\n\n"
            L"<a href=\"data\">Open the data folder</a>";
        tc.pszContent = content.c_str();
        tc.pszFooter = L"Summaries are written by Qwen3.5 (Apache-2.0) running on llama.cpp (MIT).";
        tc.pszFooterIcon = TD_INFORMATION_ICON;
        tc.dwCommonButtons = TDCBF_OK_BUTTON;
        tc.pfCallback = AboutCallback;
        tc.lpCallbackData = (LONG_PTR)&g.host.dataDir;
        TaskDialogIndirect(&tc, nullptr, nullptr, nullptr);
        if (tc.hMainIcon) DestroyIcon(tc.hMainIcon);
    }

    void OnMore()
    {
        HMENU del = CreatePopupMenu();
        AppendMenuW(del, MF_STRING, IdMenuDelete15, L"Last 15 minutes");
        AppendMenuW(del, MF_STRING, IdMenuDelete60, L"Last hour");
        AppendMenuW(del, MF_STRING, IdMenuDeleteToday, L"Today");
        AppendMenuW(del, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(del, MF_STRING, IdMenuDeleteAll, L"Everything...");
        HMENU look = CreatePopupMenu();
        const struct { int id; const wchar_t* text; int value; } themes[] = {
            { IdMenuThemeSystem, L"Use Windows setting", 0 }, { IdMenuThemeLight, L"Light", 1 }, { IdMenuThemeDark, L"Dark", 2 } };
        for (const auto& t : themes)
        {
            MENUITEMINFOW mi{ sizeof(mi) };
            mi.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_STRING;
            mi.fType = MFT_STRING | MFT_RADIOCHECK;
            mi.fState = g.appearance == t.value ? MFS_CHECKED : 0;
            mi.wID = (UINT)t.id;
            mi.dwTypeData = const_cast<wchar_t*>(t.text);
            InsertMenuItemW(look, GetMenuItemCount(look), TRUE, &mi);
        }
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)del, L"Delete activity");
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)look, L"Appearance");
        AppendMenuW(menu, MF_STRING | (g.raw ? MF_CHECKED : 0), IdMenuRaw, L"Show raw API responses");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IdMenuAbout, L"About WARP");
        AppendMenuW(menu, MF_STRING, IdMenuExit, L"Exit WARP");
        const int cmd = PopupAt(g.ui.more, menu, true);
        DestroyMenu(menu);   // also destroys the submenus
        switch (cmd)
        {
        case IdMenuDelete15: DeleteActivity(15 * 60, L"the last 15 minutes"); break;
        case IdMenuDelete60: DeleteActivity(3600, L"the last hour"); break;
        case IdMenuDeleteToday:
        {
            time_t now = time(nullptr);
            struct tm lt = {};
            localtime_s(&lt, &now);
            lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
            DeleteActivity((std::max<int64_t>)(60, (int64_t)now - (int64_t)mktime(&lt)), L"today");
            break;
        }
        case IdMenuDeleteAll: DeleteActivity(0, L"everything"); break;
        case IdMenuThemeSystem: case IdMenuThemeLight: case IdMenuThemeDark:
            g.appearance = cmd == IdMenuThemeSystem ? 0 : cmd == IdMenuThemeLight ? 1 : 2;
            WritePreference(L"Appearance", (DWORD)g.appearance);
            ApplyTheme(true);
            break;
        case IdMenuRaw:
            g.raw = !g.raw;
            WritePreference(L"RawResponses", g.raw ? 1 : 0);
            ShowTabContent(false);
            break;
        case IdMenuAbout: OnAbout(); break;
        case IdMenuExit: if (g.host.exit) g.host.exit(); break;
        default: break;
        }
    }

    void CopyDetails()
    {
        const std::string& raw = g.lastRaw[g.tab];
        if (raw.empty()) return;
        const std::wstring text = WarpJson::Utf8ToWide(UiViews::PrettyJson(raw));
        if (!OpenClipboard(g.hwnd)) return;
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (mem)
        {
            memcpy(GlobalLock(mem), text.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        }
        CloseClipboard();
        Notify(L"Status details copied");
    }

    // Popup menus (these, the tray's and the search box's) follow the window's theme. uxtheme's app
    // mode (ordinals 135 and 136) has no documented equivalent; it exists from Windows 10 1903
    // (build 18362) - older builds keep light menus.
    void ApplyMenuTheme(bool dark)
    {
        static const DWORD build = []
        {
            using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
            OSVERSIONINFOW v{ sizeof(v) };
            const auto get = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
            return get && get(&v) == 0 ? v.dwBuildNumber : 0UL;
        }();
        if (build < 18362) return;
        static const HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!ux) return;
        using SetPreferredAppModeFn = int(WINAPI*)(int);
        using FlushMenuThemesFn = void(WINAPI*)();
        static const auto setMode = reinterpret_cast<SetPreferredAppModeFn>(GetProcAddress(ux, MAKEINTRESOURCEA(135)));
        static const auto flush = reinterpret_cast<FlushMenuThemesFn>(GetProcAddress(ux, MAKEINTRESOURCEA(136)));
        if (!setMode) return;
        setMode(dark ? 2 : 3);    // ForceDark : ForceLight
        if (flush) flush();
    }

    void ApplyTheme(bool rerender)
    {
        g.dark = g.appearance == 2 || (g.appearance == 0 && WindowsUsesDarkApps());
        g.c = g.dark ? kDark : kLight;
        ApplyMenuTheme(g.dark);
        if (g.surfaceBrush) DeleteObject(g.surfaceBrush);
        if (g.windowBrush) DeleteObject(g.windowBrush);
        g.surfaceBrush = CreateSolidBrush(g.c.surface);
        g.windowBrush = CreateSolidBrush(g.c.window);
        if (g.hwnd)
        {
            BOOL dark = g.dark ? TRUE : FALSE;
            if (FAILED(DwmSetWindowAttribute(g.hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark))))
                DwmSetWindowAttribute(g.hwnd, 19, &dark, sizeof(dark));
        }
        if (g.ui.content)
        {
            SendMessageW(g.ui.content, EM_SETBKGNDCOLOR, 0, (LPARAM)g.c.surface);
            SetWindowTheme(g.ui.content, g.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
            if (rerender) ShowTabContent(true);
        }
        if (g.hwnd) RedrawWindow(g.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
    }

    void ApplyDpi(UINT dpi)
    {
        g.dpi = dpi ? dpi : 96;
        CreateFonts();
        for (HWND w : { g.ui.pause, g.ui.more, g.ui.period, g.ui.chips[0], g.ui.chips[1], g.ui.chips[2], g.ui.chips[3], g.ui.details,
                        g.ui.search, g.ui.primary, g.ui.refresh, g.ui.copy })
            if (w) SendMessageW(w, WM_SETFONT, (WPARAM)g.fonts.ui, FALSE);
        for (HWND w : g.ui.tabs)
            if (w) SendMessageW(w, WM_SETFONT, (WPARAM)g.fonts.ui, FALSE);
    }
}

// ----------------------------------------------------------------------------------------------
// Public
// ----------------------------------------------------------------------------------------------
void PrepareProcess()
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
}

void Init(HINSTANCE instance, Host host)
{
    g.inst = instance;
    g.host = std::move(host);
    Gdiplus::GdiplusStartupInput input;
    Gdiplus::GdiplusStartup(&g.gdiplus, &input, nullptr);
    g.richEdit = LoadLibraryW(L"Msftedit.dll");
    g.appearance = (int)(std::min)(2u, (unsigned)ReadPreference(L"Appearance", 0));
    g.raw = ReadPreference(L"RawResponses", 0) != 0;
    DetectFaces();
    ApplyTheme(false);
}

void Create(HWND window)
{
    g.hwnd = window;
    g.dpi = GetDpiForWindow(window);
    SetWindowTextW(window, L"WARP");
    CreateFonts();
    // Created in visual order, which is also the keyboard (Tab) order: header, tabs, command bar, content.
    g.ui.pause = MakeButton(L"Pause", IdPause, BS_PUSHBUTTON | WS_GROUP);
    g.ui.more = MakeButton(L"More options", IdMore, BS_PUSHBUTTON);
    for (int i = 0; i < kTabs; ++i)
        g.ui.tabs[i] = MakeButton(kTabNames[i], IdTab + i, BS_AUTORADIOBUTTON | BS_PUSHLIKE | (i == 0 ? WS_GROUP : 0));
    g.ui.period = MakeButton(UiViews::Periods()[2].label, IdPeriod, BS_PUSHBUTTON | WS_GROUP);
    g.ui.search = CreateWindowExW(0, WC_EDITW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | ES_AUTOHSCROLL, 0, 0, 0, 0, window,
                                  (HMENU)(INT_PTR)IdSearch, g.inst, nullptr);
    SendMessageW(g.ui.search, WM_SETFONT, (WPARAM)g.fonts.ui, FALSE);
    SendMessageW(g.ui.search, EM_SETCUEBANNER, TRUE, (LPARAM)L"Search names and summaries");
    SendMessageW(g.ui.search, EM_LIMITTEXT, 256, 0);
    SendMessageW(g.ui.search, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, 0);
    const wchar_t* const chipNames[4] = { L"Documents", L"Images", L"Apps", L"Web pages" };
    for (int i = 0; i < 4; ++i)
    {
        g.ui.chips[i] = MakeButton(chipNames[i], IdChipDocuments + i, BS_AUTOCHECKBOX | BS_PUSHLIKE | (i == 0 ? WS_GROUP : 0));
        SendMessageW(g.ui.chips[i], BM_SETCHECK, BST_CHECKED, 0);
    }
    g.ui.details = MakeButton(L"Details", IdDetails, BS_AUTOCHECKBOX | BS_PUSHLIKE | WS_GROUP);
    g.ui.primary = MakeButton(L"Search", IdPrimary, BS_PUSHBUTTON | WS_GROUP);
    g.ui.copy = MakeButton(L"Copy details", IdCopy, BS_PUSHBUTTON | WS_GROUP);
    g.ui.refresh = MakeButton(L"Refresh", IdRefresh, BS_PUSHBUTTON);
    g.ui.content = CreateWindowExW(0, MSFTEDIT_CLASS, L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | WS_GROUP | ES_MULTILINE |
                                   ES_READONLY | ES_AUTOVSCROLL | ES_NOOLEDRAGDROP, 0, 0, 0, 0, window, (HMENU)(INT_PTR)IdContent, g.inst, nullptr);
    SendMessageW(g.ui.content, EM_SETTARGETDEVICE, 0, 0);
    SendMessageW(g.ui.content, EM_SETTYPOGRAPHYOPTIONS, TO_ADVANCEDTYPOGRAPHY, TO_ADVANCEDTYPOGRAPHY);
    SendMessageW(g.ui.content, EM_SETEVENTMASK, 0, 0);
    SetWindowSubclass(g.ui.content, ContentProc, 1, 0);
    ApplyTheme(false);
    SelectTab((int)Tab::Overview);
}

void Show(Tab tab)
{
    Show();
    if ((int)tab != g.tab) SelectTab((int)tab);
}

void Show()
{
    if (!g.hwnd) return;
    if (!g.placed)
    {
        g.placed = true;
        const UINT dpi = GetDpiForWindow(g.hwnd);
        if (dpi != g.dpi) ApplyDpi(dpi);
        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
        const RECT wa = mi.rcWork;
        const int w = (std::min)((int)(wa.right - wa.left) - S(32), S(1120));
        const int h = (std::min)((int)(wa.bottom - wa.top) - S(32), S(780));
        SetWindowPos(g.hwnd, nullptr, wa.left + ((wa.right - wa.left) - w) / 2, wa.top + ((wa.bottom - wa.top) - h) / 2, w, h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
    }
    if (IsIconic(g.hwnd)) ShowWindow(g.hwnd, SW_RESTORE);
    else ShowWindow(g.hwnd, SW_SHOW);
    SetForegroundWindow(g.hwnd);
}

void OnRecordingChanged()
{
    if (!g.hwnd) return;
    g.haveStatus = false;
    UpdatePauseButton();
    PollStatus();
    if (IsWindowVisible(g.hwnd) && (g.tab == (int)Tab::Overview || g.tab == (int)Tab::Status)) Load(true);
}

void DeleteActivity(int64_t seconds, const wchar_t* label)
{
    Show();
    const bool all = seconds <= 0;
    TASKDIALOG_BUTTON buttons[] = { { 100, all ? L"Delete everything" : L"Delete" } };
    TASKDIALOGCONFIG tc{ sizeof(tc) };
    tc.hwndParent = g.hwnd;
    tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    tc.pszWindowTitle = L"Delete activity";
    tc.pszMainIcon = TD_WARNING_ICON;
    const std::wstring instruction = all ? std::wstring(L"Delete your whole WARP history?") : L"Delete activity from " + std::wstring(label) + L"?";
    tc.pszMainInstruction = instruction.c_str();
    tc.pszContent = all ? L"All recorded activity, item summaries and overviews are securely deleted. Recording continues afterwards. This can't be undone."
                        : L"Everything WARP recorded during this time is deleted, with the summaries and overviews that depend on it. This can't be undone.";
    tc.pButtons = buttons;
    tc.cButtons = 1;
    tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    tc.nDefaultButton = IDCANCEL;
    int pressed = 0;
    if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, nullptr)) || pressed != 100) return;
    Notify(L"Deleting...");
    const Host host = g.host;
    const HWND hwnd = g.hwnd;
    const std::wstring what = label ? label : L"";
    std::thread([host, hwnd, seconds, all, what]()
    {
        std::wstring msg;
        try
        {
            if (all) msg = host.clearAll && host.clearAll() ? L"All history deleted" : L"Deleting failed; see WARP's log";
            else
            {
                const int64_t now = (int64_t)time(nullptr);
                const WarpJson::ParseResult pr = WarpJson::Parse(host.call("{\"op\":\"Purge\",\"start\":" + std::to_string(now - seconds) +
                                                                           ",\"end\":" + std::to_string(now + 60) + "}"));
                if (pr.ok && pr.value.get("ok").asBool(false))
                    msg = L"Deleted " + UiViews::Count(pr.value.get("rows_deleted").asInt64(0), L"record", L"records") + L" from " + what;
                else msg = L"Deleting failed: " + WarpJson::Utf8ToWide(pr.value.get("error").get("message").asString());
            }
        }
        catch (...) { msg = L"Deleting failed; see WARP's log"; }
        auto* copy = new std::wstring(msg);
        if (!PostMessageW(hwnd, WM_UI_NOTICE, 0, (LPARAM)copy)) delete copy;
    }).detach();
}

bool PreTranslate(MSG& msg)
{
    if (!g.hwnd || (msg.hwnd != g.hwnd && !IsChild(g.hwnd, msg.hwnd))) return false;
    if (msg.message == WM_KEYDOWN)
    {
        const bool ctrl = GetKeyState(VK_CONTROL) < 0;
        if (ctrl && msg.wParam >= '1' && msg.wParam <= '5')
        {
            SelectTab((int)(msg.wParam - '1'));
            return true;
        }
        if (ctrl && msg.wParam == 'F')
        {
            SelectTab((int)Tab::Search);
            SetFocus(g.ui.search);
            SendMessageW(g.ui.search, EM_SETSEL, 0, -1);
            return true;
        }
        if (msg.wParam == VK_F5)
        {
            Load(true);
            return true;
        }
        if (msg.wParam == VK_RETURN && msg.hwnd == g.ui.search)
        {
            RunSearch();
            return true;
        }
    }
    return IsDialogMessageW(g.hwnd, &msg) != FALSE;
}

bool HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam, LRESULT& result)
{
    if (!g.hwnd || hwnd != g.hwnd) return false;
    result = 0;
    switch (message)
    {
    case WM_COMMAND:
    {
        const int id = LOWORD(wParam), code = HIWORD(wParam);
        if (id >= IdTab && id < IdTab + kTabs)
        {
            if (code == BN_CLICKED && id - IdTab != g.tab) SelectTab(id - IdTab);
            return true;
        }
        switch (id)
        {
        case IdPause: OnPause(); return true;
        case IdMore: OnMore(); return true;
        case IdPeriod: OnPeriod(); return true;
        case IdChipDocuments: case IdChipImages: case IdChipApps: case IdChipWeb:
        {
            const int i = id - IdChipDocuments;
            const bool on = SendMessageW(g.ui.chips[i], BM_GETCHECK, 0, 0) == BST_CHECKED;
            int count = 0;
            for (int k = 0; k < 4; ++k) count += (k == i ? on : g.kinds[k]) ? 1 : 0;
            if (count == 0)
            {
                // At least one kind stays selected.
                SendMessageW(g.ui.chips[i], BM_SETCHECK, BST_CHECKED, 0);
                return true;
            }
            g.kinds[i] = on;
            for (int t : { (int)Tab::Overview, (int)Tab::Activity, (int)Tab::Search }) g.hasCache[t] = false;
            Load(false);
            return true;
        }
        case IdDetails:
            g.details = SendMessageW(g.ui.details, BM_GETCHECK, 0, 0) == BST_CHECKED;
            Load(true);
            return true;
        case IdPrimary: RunSearch(); return true;
        case IdRefresh: Load(true); return true;
        case IdCopy: CopyDetails(); return true;
        case IdSearch:
            if (code == EN_SETFOCUS || code == EN_KILLFOCUS)
            {
                g.searchFocused = code == EN_SETFOCUS;
                InvalidateRect(hwnd, &g.rcSearch, FALSE);
            }
            return true;
        case IDOK:
            if (GetFocus() == g.ui.search) RunSearch();
            return true;
        case IDCANCEL:
            if (GetFocus() == g.ui.search && GetWindowTextLengthW(g.ui.search) > 0) SetWindowTextW(g.ui.search, L"");
            return true;
        default:
            return false;
        }
    }
    case WM_NOTIFY:
    {
        auto* hdr = reinterpret_cast<NMHDR*>(lParam);
        if (hdr->code == NM_CUSTOMDRAW && GetParent(hdr->hwndFrom) == hwnd && hdr->idFrom != IdContent && hdr->idFrom != IdSearch)
        {
            result = DrawButton(*reinterpret_cast<NMCUSTOMDRAW*>(lParam));
            return true;
        }
        return false;
    }
    case WM_CTLCOLOREDIT:
        if ((HWND)lParam == g.ui.search)
        {
            SetTextColor((HDC)wParam, g.c.text);
            SetBkColor((HDC)wParam, g.c.surface);
            result = (LRESULT)g.surfaceBrush;
            return true;
        }
        return false;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        SetBkColor((HDC)wParam, g.c.window);
        result = (LRESULT)g.windowBrush;
        return true;
    case WM_ERASEBKGND:
        result = 1;
        return true;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        Paint(dc);
        EndPaint(hwnd, &ps);
        return true;
    }
    case WM_PRINTCLIENT:          // the window drawn into a given DC (PrintWindow, magnifiers, animations)
        Paint((HDC)wParam);
        return true;
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) Layout();
        return true;
    case WM_GETMINMAXINFO:
    {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = S(880);
        mmi->ptMinTrackSize.y = S(560);
        return true;
    }
    case WM_DPICHANGED:
    {
        ApplyDpi(HIWORD(wParam));
        const RECT* r = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        ShowTabContent(true);
        return true;
    }
    case WM_SETTINGCHANGE:
        if (g.appearance == 0 && lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) ApplyTheme(true);
        return false;
    case WM_SHOWWINDOW:
        if (wParam)
        {
            // Focus rectangles appear once the keyboard is used (Tab, arrows), as everywhere in Windows.
            SendMessageW(hwnd, WM_CHANGEUISTATE, MAKEWPARAM(UIS_SET, UISF_HIDEFOCUS), 0);
            SetTimer(hwnd, kStatusTimer, 3000, nullptr);
            PollStatus();
            UpdatePauseButton();
            Load(g.hasCache[g.tab]);
        }
        else KillTimer(hwnd, kStatusTimer);
        return false;
    case WM_TIMER:
        if (wParam == kStatusTimer)
        {
            PollStatus();
            return true;
        }
        if (wParam == kLoadingTimer)
        {
            KillTimer(hwnd, kLoadingTimer);
            if (!g.hasCache[g.tab]) ShowDocument(UiViews::Message(L"Loading\x2026", L""), false);
            return true;
        }
        if (wParam == kNoticeTimer)
        {
            KillTimer(hwnd, kNoticeTimer);
            g.notice.clear();
            InvalidateRect(hwnd, &g.rcStatus, FALSE);
            return true;
        }
        return false;
    case WM_UI_RESULT:
    {
        std::unique_ptr<Result> r(reinterpret_cast<Result*>(lParam));
        if (!r || r->seq != g.tabSeq[r->tab]) return true;      // superseded by a newer request
        g.cache[r->tab] = r->doc;
        g.hasCache[r->tab] = true;
        g.lastRaw[r->tab] = r->raw;
        if (r->tab == g.tab)
        {
            KillTimer(hwnd, kLoadingTimer);
            ShowTabContent(r->keepScroll);
        }
        // An overview the model is still writing: wait for it once, showing the preview meanwhile.
        if (r->tab == (int)Tab::Overview && r->ok && r->doc.pending && !r->followUp) RequestOverview(true);
        return true;
    }
    case WM_UI_STATUS:
    {
        std::unique_ptr<UiViews::StatusBar> b(reinterpret_cast<UiViews::StatusBar*>(lParam));
        g.statusInFlight = false;
        if (b)
        {
            g.status = *b;
            g.haveStatus = true;
        }
        UpdatePauseButton();
        InvalidateRect(hwnd, &g.rcStatus, FALSE);
        return true;
    }
    case WM_UI_NOTICE:
    {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
        if (text) Notify(*text);
        for (bool& c : g.hasCache) c = false;
        PollStatus();
        Load(false);
        return true;
    }
    default:
        return false;
    }
}

void Shutdown()
{
    if (g.hwnd)
    {
        KillTimer(g.hwnd, kStatusTimer);
        KillTimer(g.hwnd, kLoadingTimer);
        KillTimer(g.hwnd, kNoticeTimer);
    }
    DestroyFonts();
    if (g.icon) { DestroyIcon(g.icon); g.icon = nullptr; }
    if (g.surfaceBrush) { DeleteObject(g.surfaceBrush); g.surfaceBrush = nullptr; }
    if (g.windowBrush) { DeleteObject(g.windowBrush); g.windowBrush = nullptr; }
    if (g.gdiplus) { Gdiplus::GdiplusShutdown(g.gdiplus); g.gdiplus = 0; }
    g.hwnd = nullptr;
}

bool AskConsent(HWND owner)
{
    TASKDIALOG_BUTTON buttons[] = { { 100, L"Start recording" }, { 101, L"Start paused" } };
    TASKDIALOGCONFIG tc{ sizeof(tc) };
    tc.hwndParent = owner && IsWindowVisible(owner) ? owner : nullptr;
    tc.dwFlags = TDF_USE_HICON_MAIN | TDF_EXPAND_FOOTER_AREA;
    tc.hMainIcon = DialogIcon();
    tc.pszWindowTitle = L"WARP";
    tc.pszMainInstruction = L"Keep a private history of your activity?";
    tc.pszContent =
        L"WARP records which documents, images, apps and web pages you use on this PC (names, titles, paths and URLs), "
        L"and writes a short summary of each with an AI model that runs only on this PC. Apps such as Search can use this "
        L"history to understand what matters to you.";
    tc.pszExpandedInformation =
        L"To write the summaries, WARP reads the text of the documents and web pages and the content of the images you open. "
        L"The content itself is never stored or sent anywhere - only the summaries are kept. WARP never records keystrokes or "
        L"screenshots.\n\nPrivate browsing windows, sign-in pages and excluded apps, sites and folders are never recorded or read. "
        L"You can pause, turn summaries off or delete your history at any time from WARP's window or its icon in the notification area.";
    tc.pszCollapsedControlText = L"What WARP reads and keeps";
    tc.pszExpandedControlText = L"Hide details";
    tc.pButtons = buttons;
    tc.cButtons = 2;
    tc.nDefaultButton = 100;
    tc.pfCallback = ForegroundCallback;
    int pressed = 0;
    const HRESULT hr = TaskDialogIndirect(&tc, &pressed, nullptr, nullptr);
    if (tc.hMainIcon) DestroyIcon(tc.hMainIcon);
    return SUCCEEDED(hr) && pressed == 100;
}

bool AskInstall()
{
    TASKDIALOG_BUTTON buttons[] = {
        { 100, L"Install\nNeeds administrator approval once" },
        { 101, L"Run without installing\nFile and app launch activity is not recorded" } };
    TASKDIALOGCONFIG tc{ sizeof(tc) };
    tc.dwFlags = TDF_USE_HICON_MAIN | TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
    tc.hMainIcon = DialogIcon();
    tc.pszWindowTitle = L"WARP";
    tc.pszMainInstruction = L"Finish setting up WARP";
    tc.pszContent = L"WARP needs a one-time installation so that it starts when you sign in and can record file and app activity.";
    tc.pButtons = buttons;
    tc.cButtons = 2;
    tc.nDefaultButton = 100;
    tc.pfCallback = InstallCallback;
    int pressed = 0;
    const HRESULT hr = TaskDialogIndirect(&tc, &pressed, nullptr, nullptr);
    if (tc.hMainIcon) DestroyIcon(tc.hMainIcon);
    return SUCCEEDED(hr) && pressed == 100;
}
}
