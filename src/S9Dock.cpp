/* S9 Dock（C++ / Win32 原生版）
 *
 * 前行者 EWEADN S9 Pro 鼠标电量胶囊，常驻 Windows 任务栏。
 * 对应 Electron 版的全部功能：
 *   1. 任务栏电量胶囊（白色圆角胶囊 + 鼠标图标 + 百分比，宽度随文字自适应，右边固定向左长）
 *   2. HID 直连设备：60 秒轮询电量、读性能档位、写轮询率/工作模式（写后读回校验）
 *   3. 右键自绘菜单：电量 + 进度条、模式徽章（正常/狂暴 互切）、立即刷新、
 *      开机自启开关、低电量提醒开关 + 阈值 15/20/30 循环、退出
 *   4. 低电量：胶囊数字与描边变红 + 自绘提示条（替代系统通知）
 *   5. 全屏（游戏 / 网页全屏视频）自动隐身，退出全屏自动回来
 *   6. 任务栏 owner 挂接 + 20 秒守护、显示器变化重新定位
 *   7. 单实例、开机自启、设置持久化、异常日志
 *
 * 设备协议（逆向自官方 Hub，与 Electron 版逐字节一致）
 *   通道  Feature Report reportId = 3，64 字节
 *   帧    [SUM, 0x50, RW, TYPE, CMD, SUB, DATA...]，SUM = byte1..62 之和 & 0xFF
 *   读电量     CMD=0x4F SUB=0x81                -> 应答[6]
 *   读性能信息 CMD=0x4F SUB=0x40
 *                data[1] 低3位=无线档 / data[5] 高2位=工作模式，bit2 也表示模式3
 *   写轮询率   CMD=0x35 SUB=0x01  DATA=[index]  1000→0 500→1 250→2 125→3 8000→4 4000→5 2000→6
 *   写工作模式 CMD=0x35 SUB=0x05  DATA=[flags|mode]  正常0x00 高速0x40 游戏0x80 狂暴0x04
 */

#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX

#include <windows.h>
#include <windowsx.h>
#include <gdiplus.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Gdiplus;

/* ============================ 常量 ============================ */

static const wchar_t* kPillClass  = L"S9DockPill";
static const wchar_t* kMenuClass  = L"S9DockMenu";
static const wchar_t* kToastClass = L"S9DockToast";
static const wchar_t* kAppName    = L"S9 Dock";

#define WM_APP_LEVEL       (WM_APP + 1)   // wParam = level+1（0 = 未读到）
#define WM_APP_PERF        (WM_APP + 2)   // wParam = mode+1（0 = 切换失败），lParam = rateIndex | rateHz<<8
#define WM_APP_RAISE       (WM_APP + 3)   // 第二个实例请求把胶囊拉到前面

#define TIMER_FS       2
#define TIMER_WATCH    3
#define TIMER_FIRST    4
#define TIMER_PENDING  5
#define TIMER_TOAST    6
#define TIMER_RETRY    7
#define TIMER_MENU     8
#define TIMER_STARTUP  9

/* 设计尺寸（96 DPI 下的像素），运行时统一乘 g_scale */
static const int BAR_W = 66, BAR_H = 39, PILL_H = 30;
static const int BAR_GAP_RIGHT = 340, BAR_GAP_Y = 4;
static const int TRAY_CHEVRON_GAP = 8;  // 胶囊右缘距托盘折叠箭头左缘的逻辑间距
static const int MENU_W = 240, MENU_H = 213;
static const int MENU_CARD_X = 6, MENU_CARD_Y = 6, MENU_CARD_W = 228, MENU_CARD_H = 193;
static const int TOAST_W = 312, TOAST_H = 84;

static const int THRESHOLD_STEPS[] = {15, 20, 30};

/* ============================ 状态 ============================ */

static HINSTANCE g_inst = nullptr;
static ULONG_PTR g_gpToken = 0;
static float g_scale = 1.0f;

static HWND g_pill = nullptr, g_menu = nullptr, g_toast = nullptr;
static std::atomic<HWND> g_pillAtom{nullptr};
static UINT g_wmTaskbarCreated = 0;
static bool g_startupDelay = false;
static int  g_pillW = BAR_W, g_pillH = BAR_H;

static int  g_level = -1;          // -1 = 从未读到
static bool g_haveLevel = false;
static int  g_mode = -1;
static int  g_rateHz = 0, g_rateIndex = -1;
static bool g_perfKnown = false;
static std::wstring g_pendingLabel;
static bool g_pending = false;

static bool g_autostart = false;
static bool g_lowAlert = true;
static int  g_lowThreshold = 20;
static bool g_lowNotified = false;

static bool g_inGame = false;
static bool g_quitting = false;
static bool g_pillHover = false;
static bool g_pillVisible = true;
static bool g_taskbarDark = false;

static bool g_menuOpen = false;
static ULONGLONG g_menuShownAt = 0;
static int g_menuHot = 0;          // 热区编号

static RECT g_rChip{}, g_rRefresh{}, g_rAutoRow{}, g_rAlertRow{}, g_rTh{}, g_rQuit{};

static std::wstring g_toastTitle, g_toastBody;

/* ============================ 小工具 ============================ */

static inline float S(float v) { return v * g_scale; }
static inline int   SI(int v)   { return (int)std::lround(v * g_scale); }

static Color Cl(BYTE a, BYTE r, BYTE g, BYTE b) { return Color(a, r, g, b); }

static std::wstring Fmt(const wchar_t* fmt, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(buf, 512, fmt, ap);
    va_end(ap);
    buf[511] = 0;
    return std::wstring(buf);
}

static std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, nullptr, nullptr);
    return out;
}

static std::wstring ExePath() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    return std::wstring(buf, n);
}

static std::wstring DataDir() {
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p)) && p) {
        r = p;
        CoTaskMemFree(p);
    } else {
        wchar_t tmp[MAX_PATH] = {0};
        DWORD n = GetTempPathW(_countof(tmp), tmp);
        if (n > 0) {
            r.assign(tmp, n);
            while (!r.empty() && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
        }
    }
    r += L"\\S9 Dock";
    return r;
}

static void EnsureDir(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
}

static void Log(const std::wstring& msg) {
    static std::mutex m;
    std::lock_guard<std::mutex> lk(m);
    std::wstring dir = DataDir();
    EnsureDir(dir);
    std::wstring path = dir + L"\\error.log";

    SYSTEMTIME st;
    GetLocalTime(&st);
    std::wstring line = Fmt(L"[%04d-%02d-%02dT%02d:%02d:%02d] %s\r\n",
                            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                            msg.c_str());

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        ULONGLONG sz = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (sz > 256 * 1024) {
            std::wstring bak = dir + L"\\error.log.bak";
            MoveFileExW(path.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string u8 = WideToUtf8(line);
    DWORD written = 0;
    SetFilePointer(h, 0, nullptr, FILE_END);
    WriteFile(h, u8.data(), (DWORD)u8.size(), &written, nullptr);
    CloseHandle(h);
}

/* ============================ 设置 ============================ */

static std::wstring SettingsPath() { return DataDir() + L"\\settings.json"; }

static void LoadSettings() {
    FILE* f = _wfopen(SettingsPath().c_str(), L"rb");
    if (!f) return;
    std::string raw;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) raw.append(buf, n);
    fclose(f);

    auto findBool = [&](const char* key, bool& out) {
        std::string k = std::string("\"") + key + "\"";
        size_t p = raw.find(k);
        if (p == std::string::npos) return;
        p = raw.find(':', p);
        if (p == std::string::npos) return;
        size_t t = raw.find_first_not_of(" \t\r\n", p + 1);
        if (t == std::string::npos) return;
        if (raw.compare(t, 4, "true") == 0) out = true;
        else if (raw.compare(t, 5, "false") == 0) out = false;
    };
    auto findInt = [&](const char* key, int& out) {
        std::string k = std::string("\"") + key + "\"";
        size_t p = raw.find(k);
        if (p == std::string::npos) return;
        p = raw.find(':', p);
        if (p == std::string::npos) return;
        out = atoi(raw.c_str() + p + 1);
    };

    findBool("autostart", g_autostart);
    findBool("lowAlert", g_lowAlert);
    findInt("lowThreshold", g_lowThreshold);
    if (g_lowThreshold != 15 && g_lowThreshold != 20 && g_lowThreshold != 30) g_lowThreshold = 20;
}

static void SaveSettings() {
    EnsureDir(DataDir());
    std::string out = "{\n";
    out += "  \"autostart\": ";
    out += (g_autostart ? "true" : "false");
    out += ",\n  \"lowAlert\": ";
    out += (g_lowAlert ? "true" : "false");
    out += ",\n  \"lowThreshold\": " + std::to_string(g_lowThreshold);
    out += "\n}\n";
    FILE* f = _wfopen(SettingsPath().c_str(), L"wb");
    if (!f) return;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
}

/* ---------------- 开机自启（HKCU Run，无需 Electron helper） ---------------- */

static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunName = L"com.s9pro.dock";

static bool IsAutostartOn() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    wchar_t buf[1024] = {0};
    DWORD cb = sizeof(buf) - sizeof(wchar_t), type = 0;
    LONG r = RegQueryValueExW(k, kRunName, nullptr, &type, (LPBYTE)buf, &cb);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || cb <= 2) return false;
    std::wstring val(buf);
    std::wstring exe = ExePath();
    auto toLower = [](std::wstring s) {
        for (auto& ch : s) ch = (wchar_t)towlower(ch);
        return s;
    };
    return toLower(val).find(toLower(exe)) != std::wstring::npos;
}

static bool ApplyAutostart(bool on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;

    LONG r;
    if (on) {
        std::wstring cmd = L"\"" + ExePath() + L"\" --startup";
        r = RegSetValueExW(k, kRunName, 0, REG_SZ, (const BYTE*)cmd.c_str(),
                           (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, kRunName);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

/* ============================ 画布 / 绘图助手 ============================ */

struct Canvas {
    int w = 0, h = 0;
    HDC mdc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    void* bits = nullptr;
    Graphics* g = nullptr;

    Canvas(int W, int H) : w(W), h(H) {
        if (W <= 0 || H <= 0) return;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        HDC sdc = GetDC(nullptr);
        if (!sdc) return;
        mdc = CreateCompatibleDC(sdc);
        bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!mdc || !bmp) {
            if (bmp) { DeleteObject(bmp); bmp = nullptr; }
            if (mdc) { DeleteDC(mdc); mdc = nullptr; }
            return;
        }
        old = SelectObject(mdc, bmp);
        if (bits) memset(bits, 0, (size_t)W * H * 4);

        g = new Graphics(mdc);
        g->SetSmoothingMode(SmoothingModeAntiAlias);
        g->SetPixelOffsetMode(PixelOffsetModeHalf);
        g->SetTextRenderingHint(TextRenderingHintAntiAlias);
        g->SetCompositingMode(CompositingModeSourceOver);
    }
    bool Valid() const { return g != nullptr && mdc != nullptr && bmp != nullptr; }
    ~Canvas() {
        delete g;
        if (mdc && old) SelectObject(mdc, old);
        if (bmp) DeleteObject(bmp);
        if (mdc) DeleteDC(mdc);
    }
    void Present(HWND hwnd) {
        if (!hwnd || !Valid()) return;
        RECT r;
        if (!GetWindowRect(hwnd, &r)) return;
        HDC sdc = GetDC(nullptr);
        if (!sdc) return;
        POINT dst{r.left, r.top};
        POINT src{0, 0};
        SIZE sz{w, h};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd, sdc, &dst, &sz, mdc, &src, 0, &bf, ULW_ALPHA);
        ReleaseDC(nullptr, sdc);
    }
};

static void RoundRect(GraphicsPath& p, RectF r, float rad) {
    float d = rad * 2;
    if (d > r.Width) d = r.Width;
    if (d > r.Height) d = r.Height;
    p.Reset();
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
}

/* 柔和投影：多层半透明圆角矩形近似高斯模糊 */
static void SoftShadow(Graphics& g, RectF card, float rad, float dy, int layers, int alpha) {
    for (int i = layers; i >= 1; --i) {
        float infl = i * S(0.9f);
        RectF r(card.X - infl, card.Y - infl + dy, card.Width + infl * 2, card.Height + infl * 2);
        GraphicsPath p;
        RoundRect(p, r, rad + infl);
        int a = alpha * (layers - i + 1) / (layers * 2);
        SolidBrush b(Cl((BYTE)std::max(2, a), 16, 24, 40));
        g.FillPath(&b, &p);
    }
}

static float MeasureW(Graphics& g, const std::wstring& s, Font& f) {
    StringFormat fmt;
    fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    RectF box(0, 0, 2000, 200);
    RectF out;
    g.MeasureString(s.c_str(), (INT)s.size(), &f, box, &fmt, &out);
    return out.Width;
}

static void DrawTxt(Graphics& g, const std::wstring& s, Font& f, RectF rc, Color c,
                    StringAlignment ha = StringAlignmentNear,
                    StringAlignment va = StringAlignmentCenter) {
    StringFormat fmt;
    fmt.SetAlignment(ha);
    fmt.SetLineAlignment(va);
    fmt.SetFormatFlags(StringFormatFlagsNoWrap);
    SolidBrush br(c);
    g.DrawString(s.c_str(), (INT)s.size(), &f, rc, &fmt, &br);
}

static float MeasureTightW(Graphics& g, const std::wstring& s, Font& f) {
    const StringFormat* generic = StringFormat::GenericTypographic();
    StringFormat fmt(generic);
    fmt.SetFormatFlags(fmt.GetFormatFlags() | StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    RectF box(0, 0, 2000, 200);
    RectF out;
    g.MeasureString(s.c_str(), (INT)s.size(), &f, box, &fmt, &out);
    return out.Width;
}

static void DrawTxtTight(Graphics& g, const std::wstring& s, Font& f, RectF rc, Color c,
                         StringAlignment ha = StringAlignmentNear,
                         StringAlignment va = StringAlignmentCenter) {
    const StringFormat* generic = StringFormat::GenericTypographic();
    StringFormat fmt(generic);
    fmt.SetAlignment(ha);
    fmt.SetLineAlignment(va);
    fmt.SetFormatFlags(fmt.GetFormatFlags() | StringFormatFlagsNoWrap);
    SolidBrush br(c);
    g.DrawString(s.c_str(), (INT)s.size(), &f, rc, &fmt, &br);
}

static Font MakeFont(float px, INT32 style) {
    return Font(L"Microsoft YaHei UI", px, style, UnitPixel);
}

/* 读取 Windows 任务栏深/浅色主题（SystemUsesLightTheme == 0 表示深色任务栏） */
static bool QueryTaskbarDark() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD val = 1, cb = sizeof(val), type = 0;
    LONG r = RegQueryValueExW(k, L"SystemUsesLightTheme", nullptr, &type, (LPBYTE)&val, &cb);
    RegCloseKey(k);
    return r == ERROR_SUCCESS && type == REG_DWORD && val == 0;
}

/* 胶囊内迷你横向电池图标：18×11 比例，带正极小帽与按真实电量比例填充的电芯 */
static void DrawPillBatteryIcon(Graphics& g, float x, float y, float w, float h,
                                int pct, bool haveLevel, Color strokeC, Color fillC) {
    float capW = S(1.7f);
    float capGap = S(1.1f);
    float bodyW = w - capW - capGap;
    float sw = std::max(1.25f, S(1.35f));

    GraphicsPath bp;
    RoundRect(bp, RectF(x, y, bodyW, h), S(2.4f));
    Pen pen(strokeC, sw);
    g.DrawPath(&pen, &bp);

    /* 右侧电池正极小帽 */
    float capH = h * 0.42f;
    GraphicsPath cp;
    RoundRect(cp, RectF(x + bodyW + capGap, y + (h - capH) * 0.5f, capW, capH), S(0.8f));
    SolidBrush capBr(strokeC);
    g.FillPath(&capBr, &cp);

    /* 内部按电量比例填充的电芯 */
    if (haveLevel) {
        float pad = S(2.1f);
        float maxW = std::max(1.0f, bodyW - pad * 2.0f);
        float innerH = std::max(2.0f, h - pad * 2.0f);
        int clamped = std::max(0, std::min(100, pct));
        float fillW = std::max(S(1.8f), maxW * clamped / 100.0f);
        if (clamped == 0) fillW = 0.0f;
        if (fillW > 0.0f) {
            GraphicsPath fp;
            RoundRect(fp, RectF(x + pad, y + pad, fillW, innerH), S(1.1f));
            SolidBrush fb(fillC);
            g.FillPath(&fb, &fp);
        }
    }
}

/* 小图标：都用线条画，尺寸 13×13 的设计框 */
static void IconRefresh(Graphics& g, RectF r, Color c, float sw) {
    Pen pen(c, sw);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    g.DrawArc(&pen, r.X + 1.2f * g_scale, r.Y + 1.2f * g_scale,
              r.Width - 2.4f * g_scale, r.Height - 2.4f * g_scale, -60, 300);
    float ax = r.X + r.Width * 0.80f, ay = r.Y + r.Height * 0.16f;
    g.DrawLine(&pen, ax - 3.1f * g_scale, ay, ax, ay);
    g.DrawLine(&pen, ax, ay, ax, ay + 3.1f * g_scale);
}

static void IconPower(Graphics& g, RectF r, Color c, float sw) {
    Pen pen(c, sw);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    float cx = r.X + r.Width * 0.5f;
    g.DrawLine(&pen, cx, r.Y + 1.0f * g_scale, cx, r.Y + r.Height * 0.45f);
    g.DrawArc(&pen, r.X + 1.4f * g_scale, r.Y + 2.4f * g_scale,
              r.Width - 2.8f * g_scale, r.Height - 2.8f * g_scale, -50, 280);
}

static void IconBell(Graphics& g, RectF r, Color c, float sw) {
    float x = r.X, y = r.Y, w = r.Width, h = r.Height;
    GraphicsPath p;
    p.StartFigure();
    p.AddBezier(x + w * 0.18f, y + h * 0.68f,
                x + w * 0.18f, y + h * 0.28f,
                x + w * 0.34f, y + h * 0.14f,
                x + w * 0.50f, y + h * 0.14f);
    p.AddBezier(x + w * 0.50f, y + h * 0.14f,
                x + w * 0.66f, y + h * 0.14f,
                x + w * 0.82f, y + h * 0.28f,
                x + w * 0.82f, y + h * 0.68f);
    Pen pen(c, sw);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    pen.SetLineJoin(LineJoinRound);
    g.DrawPath(&pen, &p);
    g.DrawLine(&pen, x + w * 0.16f, y + h * 0.68f, x + w * 0.84f, y + h * 0.68f);
    g.DrawArc(&pen, x + w * 0.36f, y + h * 0.66f, w * 0.28f, h * 0.26f, 0, 170);
}

static void IconExit(Graphics& g, RectF r, Color c, float sw) {
    Pen pen(c, sw);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    float x = r.X, y = r.Y, w = r.Width, h = r.Height;
    g.DrawLine(&pen, x + w * 0.60f, y + h * 0.16f, x + w * 0.86f, y + h * 0.16f);
    g.DrawLine(&pen, x + w * 0.86f, y + h * 0.16f, x + w * 0.86f, y + h * 0.84f);
    g.DrawLine(&pen, x + w * 0.86f, y + h * 0.84f, x + w * 0.60f, y + h * 0.84f);
    g.DrawLine(&pen, x + w * 0.12f, y + h * 0.50f, x + w * 0.62f, y + h * 0.50f);
    g.DrawLine(&pen, x + w * 0.46f, y + h * 0.34f, x + w * 0.62f, y + h * 0.50f);
    g.DrawLine(&pen, x + w * 0.46f, y + h * 0.66f, x + w * 0.62f, y + h * 0.50f);
}

static void IconBattery(Graphics& g, RectF r, Color c, float sw) {
    Pen pen(c, sw);
    float x = r.X, y = r.Y + r.Height * 0.16f, w = r.Width * 0.82f, h = r.Height * 0.68f;
    GraphicsPath p;
    RoundRect(p, RectF(x, y, w, h), 2.0f * g_scale);
    g.DrawPath(&pen, &p);
    SolidBrush b(c);
    g.FillRectangle(&b, x + w + 1.2f * g_scale, y + h * 0.30f, 1.6f * g_scale, h * 0.40f);
    g.FillRectangle(&b, x + 2.0f * g_scale, y + 2.0f * g_scale, w * 0.45f, h - 4.0f * g_scale);
}

/* ============================ 设备协议 ============================ */

static const USHORT DEV_VID = 0x372e;
static const USHORT DEV_PID = 0x1026;
static const BYTE FEATURE_RID = 3;
static const int FRAME_LEN = 63;      // 载荷 63 字节 + reportId = 64
static const int REPORT_LEN = 64;
static const int POLL_MS = 10 * 60 * 1000;      // 活跃时每 10 分钟后台查询一次电量（极致省电）
static const DWORD IDLE_SKIP_MS = 60 * 1000;    // 键鼠闲置超过 60 秒跳过后台轮询，绝不唤醒休眠鼠标

static std::atomic<bool> g_needWakePoll{false};
static std::atomic<ULONGLONG> g_lastBatteryReadAt{0};

static DWORD UserIdleMs() {
    LASTINPUTINFO lii{};
    lii.cbSize = sizeof(lii);
    if (!GetLastInputInfo(&lii)) return 0;
    return GetTickCount() - lii.dwTime;
}

struct PerfInfo {
    int mode = 0;
    int rateIndex = 0;
    int rateHz = 1000;
    int flagBits = 0;
};

static HANDLE g_hid = nullptr;
static PerfInfo g_lastPerf;
static std::mutex g_hidMutex;
static std::mutex g_stopMx;
static std::condition_variable g_stopCv;
static std::atomic<bool> g_workerStop{false};

/* 可中断的线程等待：收到退出信号时立刻返回 false，避免退出卡顿 */
static bool WorkerSleep(int ms) {
    if (ms <= 0) return !g_workerStop.load();
    std::unique_lock<std::mutex> lk(g_stopMx);
    return !g_stopCv.wait_for(lk, std::chrono::milliseconds(ms), [] {
        return g_workerStop.load();
    });
}

static void BuildFrame(BYTE* p63, BYTE cmd, BYTE sub, const BYTE* data, int dataLen, bool isWrite, BYTE type) {
    memset(p63, 0, FRAME_LEN);
    p63[1] = 0x50;
    p63[2] = isWrite ? 0x01 : 0x00;
    p63[3] = type;
    p63[4] = cmd;
    p63[5] = sub;
    for (int i = 0; i < dataLen && 6 + i < FRAME_LEN; ++i) p63[6 + i] = data[i];
    BYTE sum = 0;
    for (int i = 1; i < FRAME_LEN; ++i) sum = (BYTE)(sum + p63[i]);
    p63[0] = sum;
}

/* 发一帧 + 等回包。
 * 注意：Windows 的 HID 缓冲区把 reportId 放在第 0 字节，设备应答同样从第 0 字节起，
 * 所以 64 字节整体就是 JS 侧的 u：u[0]=0x03 u[1]=0x50 u[3]=0x0B，电量在 u[6]。 */
static bool Xfer(HANDLE h, const BYTE* p63, BYTE* out64, int waitMs) {
    BYTE buf[REPORT_LEN];
    buf[0] = FEATURE_RID;
    memcpy(buf + 1, p63, FRAME_LEN);
    if (!HidD_SetFeature(h, buf, REPORT_LEN)) return false;

    if (!WorkerSleep(waitMs)) return false;

    BYTE rbuf[REPORT_LEN];
    memset(rbuf, 0, sizeof(rbuf));
    rbuf[0] = FEATURE_RID;
    if (!HidD_GetFeature(h, rbuf, REPORT_LEN)) return false;
    memcpy(out64, rbuf, REPORT_LEN);
    return true;
}

static bool ValidReply(const BYTE* u) {
    return u[0] == 0x03 && u[1] == 0x50 && u[3] == 0x0b;
}

static bool g_hidConnected = false;

static bool OpenHidDevice() {
    if (g_hid) return true;

    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO di = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return false;

    HANDLE bestVendor = nullptr;
    HANDLE fallback = nullptr;
    SP_DEVICE_INTERFACE_DATA did{};
    did.cbSize = sizeof(did);

    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(di, nullptr, &guid, i, &did); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(di, &did, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* detail = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &did, detail, need, nullptr, nullptr)) continue;

        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES att{};
        att.Size = sizeof(att);
        if (!HidD_GetAttributes(h, &att) || att.VendorID != DEV_VID || att.ProductID != DEV_PID) {
            CloseHandle(h);
            continue;
        }

        PHIDP_PREPARSED_DATA prep = nullptr;
        bool usable = false;
        bool isVendorPage = false;
        if (HidD_GetPreparsedData(h, &prep)) {
            HIDP_CAPS caps{};
            if (HidP_GetCaps(prep, &caps) == HIDP_STATUS_SUCCESS) {
                usable = caps.FeatureReportByteLength >= REPORT_LEN;
                isVendorPage = (caps.UsagePage >= 0xFF00);
            }
            HidD_FreePreparsedData(prep);
        }
        if (!usable) {
            CloseHandle(h);
            continue;
        }
        if (isVendorPage && !bestVendor) {
            bestVendor = h;
            break;
        }
        if (!fallback) {
            fallback = h;
        } else {
            CloseHandle(h);
        }
    }

    SetupDiDestroyDeviceInfoList(di);

    if (bestVendor) {
        if (fallback) CloseHandle(fallback);
        g_hid = bestVendor;
    } else if (fallback) {
        g_hid = fallback;
    } else {
        return false;
    }

    if (!g_hidConnected) {
        g_hidConnected = true;
        Log(L"[hid] 已打开 S9 Pro 供应商接口");
    }
    return true;
}

static void CloseHidDevice() {
    if (g_hid) {
        CloseHandle(g_hid);
        g_hid = nullptr;
    }
    if (g_hidConnected) {
        g_hidConnected = false;
    }
}

/* 设备休眠时只回 5 字节占位包；后台常规轮询最多试 2 次不强行唤醒，主动操作可试 6 次 */
static bool ReadBattery(int& outLevel, int maxTries = 6) {
    static bool s_lastNotFound = false;
    static bool s_lastReadFail = false;

    if (!OpenHidDevice()) {
        if (!s_lastNotFound) {
            s_lastNotFound = true;
            Log(L"[hid] 未找到可用的 S9 Pro 接口");
        }
        return false;
    }
    s_lastNotFound = false;

    BYTE frame[FRAME_LEN], reply[REPORT_LEN] = {0};
    BuildFrame(frame, 0x4f, 0x81, nullptr, 0, false, 0);

    int tries = std::max(1, maxTries);
    int retryGap = (tries <= 2) ? 160 : 320;
    for (int i = 0; i < tries; ++i) {
        if (g_workerStop.load()) return false;
        if (Xfer(g_hid, frame, reply, 60) && ValidReply(reply) && reply[6] <= 100) {
            outLevel = reply[6];
            s_lastReadFail = false;
            return true;
        }
        if (i + 1 < tries && !WorkerSleep(retryGap)) return false;
    }
    if (tries > 2 && !s_lastReadFail) {
        s_lastReadFail = true;
        Log(Fmt(L"[hid] 读电量失败 err=%lu 首字节=%02x %02x %02x %02x lv=%u",
                GetLastError(), reply[0], reply[1], reply[2], reply[3], (unsigned)reply[6]));
    }
    return false;
}

static bool ReadPerfRaw(PerfInfo& out) {
    if (!OpenHidDevice()) return false;
    BYTE frame[FRAME_LEN], reply[REPORT_LEN] = {0};
    BuildFrame(frame, 0x4f, 0x40, nullptr, 0, false, 0);

    for (int i = 0; i < 6; ++i) {
        if (g_workerStop.load()) return false;
        if (Xfer(g_hid, frame, reply, 90) && ValidReply(reply)) {
            const BYTE* d = reply + 6;
            BYTE flags = d[5];
            out.mode = (flags & 0x04) ? 3 : ((flags & 0xc0) >> 6);
            out.rateIndex = d[1] & 0x07;
            static const int rateTable[8] = {1000, 500, 250, 125, 8000, 4000, 2000, 1000};
            out.rateHz = rateTable[out.rateIndex];
            out.flagBits = flags & 0x31;
            return true;
        }
        if (!WorkerSleep(320)) return false;
    }
    return false;
}

static bool WriteRate(int index) {
    if (!OpenHidDevice()) return false;
    BYTE frame[FRAME_LEN], reply[REPORT_LEN] = {0};
    BYTE data[1] = {(BYTE)index};
    BuildFrame(frame, 0x35, 0x01, data, 1, true, 0);
    return Xfer(g_hid, frame, reply, 150) && reply[0] == 0x03;
}

static bool WriteMode(BYTE flagBits, BYTE modeValue) {
    if (!OpenHidDevice()) return false;
    BYTE frame[FRAME_LEN], reply[REPORT_LEN] = {0};
    BYTE data[1] = {(BYTE)((flagBits & 0x31) | modeValue)};
    BuildFrame(frame, 0x35, 0x05, data, 1, true, 0);
    return Xfer(g_hid, frame, reply, 150) && reply[0] == 0x03;
}

/* ============================ 工作线程 ============================ */

/* JOB_POLL_FULL: 主动完整读取（电量 + 性能档位，允许唤醒重试）
 * JOB_POLL_BG:   后台省电轮询（仅在键鼠活跃时读 1 帧电量，不读性能档位，不强行唤醒） */
enum JobType { JOB_POLL_FULL = 0, JOB_PRESET_OFFICE = 1, JOB_PRESET_GAME = 2, JOB_POLL_BG = 3 };

static std::mutex g_jobMx;
static std::condition_variable g_jobCv;
static std::deque<std::pair<int, int>> g_jobs;
static std::thread g_worker;

static void Enqueue(int type, int arg = 0) {
    {
        std::lock_guard<std::mutex> lk(g_jobMx);
        if (type == JOB_POLL_FULL || type == JOB_POLL_BG) {
            for (const auto& j : g_jobs) {
                if (j.first == JOB_POLL_FULL) return;
                if (type == JOB_POLL_BG && j.first == JOB_POLL_BG) return;
            }
            if (type == JOB_POLL_FULL) {
                for (auto it = g_jobs.begin(); it != g_jobs.end();) {
                    if (it->first == JOB_POLL_BG) it = g_jobs.erase(it);
                    else ++it;
                }
            }
        } else if (type == JOB_PRESET_OFFICE || type == JOB_PRESET_GAME) {
            for (auto it = g_jobs.begin(); it != g_jobs.end();) {
                if (it->first == JOB_PRESET_OFFICE || it->first == JOB_PRESET_GAME)
                    it = g_jobs.erase(it);
                else
                    ++it;
            }
        }
        g_jobs.emplace_back(type, arg);
    }
    g_jobCv.notify_one();
}

static void PostLevel(int level) {
    HWND h = g_pillAtom.load();
    if (h) PostMessageW(h, WM_APP_LEVEL, (WPARAM)(level + 1), 0);
}

static void PostPerf(const PerfInfo& p) {
    HWND h = g_pillAtom.load();
    if (h) PostMessageW(h, WM_APP_PERF, (WPARAM)(p.mode + 1),
                        (LPARAM)((p.rateIndex & 0xff) | (p.rateHz << 8)));
}

static void PostPerfFail() {
    HWND h = g_pillAtom.load();
    if (h) PostMessageW(h, WM_APP_PERF, 0, 0);
}

static void DoPreset(bool boost) {
    std::lock_guard<std::mutex> lk(g_hidMutex);
    if (!OpenHidDevice()) {
        Log(L"[preset] 设备未连接");
        PostPerfFail();
        return;
    }
    PerfInfo before;
    if (!ReadPerfRaw(before)) {
        Log(L"[preset] 读取当前档位失败");
        CloseHidDevice();
        PostPerfFail();
        return;
    }

    int targetMode = boost ? 3 : 0;
    int targetRateIdx = boost ? 4 : 0;
    int targetRateHz = boost ? 8000 : 1000;
    BYTE modeByte = boost ? 0x04 : 0x00;

    bool goingUp = targetRateHz > before.rateHz || targetMode > before.mode;
    bool ok;
    if (goingUp) {
        ok = WriteRate(targetRateIdx) && WriteMode((BYTE)before.flagBits, modeByte);
    } else {
        ok = WriteMode((BYTE)before.flagBits, modeByte) && WriteRate(targetRateIdx);
    }
    if (!ok) {
        Log(L"[preset] 写指令无应答");
        CloseHidDevice();
        PostPerfFail();
        return;
    }

    if (!WorkerSleep(200)) {
        PostPerfFail();
        return;
    }
    PerfInfo after;
    if (!ReadPerfRaw(after)) {
        Log(L"[preset] 写后读回校验失败");
        CloseHidDevice();
        PostPerfFail();
        return;
    }
    g_lastPerf = after;
    PostPerf(after);

    Log(Fmt(L"[preset] 目标 %s -> 读回 mode=%d rate=%dHz (idx=%d) 前 mode=%d rateIdx=%d",
            boost ? L"狂暴" : L"正常", after.mode, after.rateHz, after.rateIndex,
            before.mode, before.rateIndex));
    if (after.rateIndex != targetRateIdx || after.mode != targetMode) {
        Log(Fmt(L"[preset] 校验未通过（期望 mode=%d rate=%d）", targetMode, targetRateHz));
    } else {
        Log(Fmt(L"[preset] 校验通过（%s %s）", boost ? L"狂暴" : L"正常", boost ? L"8000Hz" : L"1000Hz"));
    }
}

static void WorkerLoop() {
    while (!g_workerStop.load()) {
        std::pair<int, int> job{JOB_POLL_BG, 0};
        {
            std::unique_lock<std::mutex> lk(g_jobMx);
            bool got = g_jobCv.wait_for(lk, std::chrono::milliseconds(POLL_MS), [] {
                return !g_jobs.empty() || g_workerStop.load();
            });
            if (g_workerStop.load()) break;
            if (got && !g_jobs.empty()) {
                job = g_jobs.front();
                g_jobs.pop_front();
            }
            /* 超时（没有显式任务）走后台省电轮询 JOB_POLL_BG */
        }

        if (job.first == JOB_PRESET_OFFICE || job.first == JOB_PRESET_GAME) {
            DoPreset(job.first == JOB_PRESET_GAME);
            continue;
        }

        bool fullPoll = (job.first == JOB_POLL_FULL);
        if (!fullPoll && UserIdleMs() >= IDLE_SKIP_MS) {
            /* 键鼠闲置超过 60 秒：不发送任何 HID 包，让鼠标安心深度休眠 */
            g_needWakePoll.store(true);
            continue;
        }

        std::lock_guard<std::mutex> hl(g_hidMutex);
        int lvl = -1;
        if (ReadBattery(lvl, fullPoll ? 6 : 2)) {
            g_lastBatteryReadAt.store(GetTickCount64());
            g_needWakePoll.store(false);
            PostLevel(lvl);
            if (fullPoll) {
                PerfInfo p;
                if (ReadPerfRaw(p)) {
                    g_lastPerf = p;
                    PostPerf(p);
                }
            }
        } else {
            if (fullPoll) {
                PostLevel(-1);
                CloseHidDevice();
            } else {
                /* 后台轻询没回有效包大概率是鼠标已休眠，不急着强行唤醒，等下次活跃再读 */
                g_needWakePoll.store(true);
            }
        }
    }

    std::lock_guard<std::mutex> hl(g_hidMutex);
    CloseHidDevice();
}

/* ============================ 全屏检测 ============================ */

static std::vector<HWND> g_enumList;

static BOOL CALLBACK EnumProc(HWND h, LPARAM) {
    g_enumList.push_back(h);
    return TRUE;
}

static bool IsSkipClass(const wchar_t* cls) {
    static const wchar_t* skip[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
        L"Windows.UI.Core.CoreWindow", L"MultitaskingViewFrame", L"ForegroundStaging",
        L"ApplicationManager_DesktopShellWindow", L"XamlExplorerHostIslandWindow",
        L"SysShadow", L"IME", L"MSCTFIME UI", L"ThumbnailDeviceHelperWnd",
        L"TaskListThumbnailWnd", L"S9DockPill", L"S9DockMenu", L"S9DockToast"
    };
    for (auto s : skip) if (wcscmp(s, cls) == 0) return true;
    return false;
}

typedef HRESULT(WINAPI* PFN_QUNS)(int*);

static HWND g_fsHwnd = nullptr;   // 最近一次判定为全屏的窗口（仅调试日志用）

static bool ScreenTaken() {
    static PFN_QUNS quns = []() -> PFN_QUNS {
        HMODULE m = GetModuleHandleW(L"shell32.dll");
        return m ? (PFN_QUNS)GetProcAddress(m, "SHQueryUserNotificationState") : nullptr;
    }();

    if (quns) {
        int st = 0;
        if (SUCCEEDED(quns(&st)) && st == 3) {   // QUNS_RUNNING_D3D_FULL_SCREEN
            g_fsHwnd = GetForegroundWindow();
            return true;
        }
    }

    g_enumList.clear();
    EnumWindows(EnumProc, 0);

    DWORD myPid = GetCurrentProcessId();
    for (HWND w : g_enumList) {
        if (!IsWindowVisible(w)) continue;
        if (IsIconic(w)) continue;

        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == 0 || pid == myPid) continue;

        wchar_t cls[256] = {0};
        GetClassNameW(w, cls, 256);
        if (IsSkipClass(cls)) continue;

        int cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(w, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked))) && cloaked)
            continue;

        LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (ex & WS_EX_TOOLWINDOW) continue;

        RECT r;
        if (!GetWindowRect(w, &r)) continue;
        if (r.right <= r.left || r.bottom <= r.top) continue;

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        /* 任意显示器上的全屏窗口都算：副屏全屏游戏/视频同样要隐藏胶囊 */
        if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) continue;

        const int tol = 8;
        if (!(r.left <= mi.rcMonitor.left + tol && r.top <= mi.rcMonitor.top + tol &&
              r.right >= mi.rcMonitor.right - tol && r.bottom >= mi.rcMonitor.bottom - tol))
            continue;

        long long area = (long long)(r.right - r.left) * (r.bottom - r.top);
        long long marea = (long long)(mi.rcMonitor.right - mi.rcMonitor.left) *
                          (mi.rcMonitor.bottom - mi.rcMonitor.top);
        if (marea <= 0 || area * 100 < marea * 96) continue;

        bool taskbarReserves = mi.rcWork.bottom != mi.rcMonitor.bottom ||
                               mi.rcWork.right != mi.rcMonitor.right ||
                               mi.rcWork.left != mi.rcMonitor.left ||
                               mi.rcWork.top != mi.rcMonitor.top;
        LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
        if ((style & WS_CAPTION) && IsZoomed(w) && !taskbarReserves) continue;

        g_fsHwnd = w;
        return true;
    }
    return false;
}

/* ============================ 任务栏挂接 / 定位 ============================ */

static void RaisePill() {
    if (!g_pill) return;
    SetWindowPos(g_pill, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void AttachToTaskbar() {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray || !g_pill) return;

    /* 跨进程 GWLP_HWNDPARENT 在新版 Windows 上通常被系统拒绝；
     * 每个 tray 句柄仅尝试一次，避免每 20 秒失败并刷屏日志。 */
    static HWND s_triedTray = nullptr;
    if (tray != s_triedTray) {
        s_triedTray = tray;
        if (GetWindow(g_pill, GW_OWNER) != tray) {
            SetWindowLongPtrW(g_pill, GWLP_HWNDPARENT, (LONG_PTR)tray);
            if (GetWindow(g_pill, GW_OWNER) != tray)
                Log(Fmt(L"[attach] 跨进程挂接不可用，使用 TOPMOST 置顶维持（tray=0x%p）", (void*)tray));
        }
    }
    RaisePill();
}

static void PrimaryMonitor(MONITORINFO& mi) {
    mi = MONITORINFO{};
    mi.cbSize = sizeof(mi);
    POINT pt{0, 0};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
}

static HWND g_trayNotify = nullptr;
static HWINEVENTHOOK g_trayHook = nullptr;
static DWORD g_trayHookPid = 0;

static void PlaceMenu(bool show);
static void PlaceToast(bool show);

static HWND FindTrayNotify() {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) return nullptr;
    return FindWindowExW(tray, nullptr, L"TrayNotifyWnd", nullptr);
}

static POINT ComputePillPos(int pillW) {
    MONITORINFO mi;
    PrimaryMonitor(mi);
    RECT b = mi.rcMonitor, wa = mi.rcWork;

    int ph = SI(BAR_H);
    int rightEdge = b.right - SI(BAR_GAP_RIGHT);
    int bottomGap = b.bottom - wa.bottom;
    int y = (bottomGap >= SI(24))
                ? wa.bottom + (bottomGap - ph) / 2
                : wa.bottom - ph - SI(BAR_GAP_Y);

    /* 优先紧贴系统托盘 TrayNotifyWnd（向上折叠箭头）左缘，随托盘图标增减自动平移 */
    HWND notify = FindTrayNotify();
    RECT nr{};
    if (notify && IsWindowVisible(notify) && GetWindowRect(notify, &nr)) {
        if (nr.right > nr.left && nr.left > b.left + SI(40) && nr.left < b.right) {
            rightEdge = nr.left - SI(TRAY_CHEVRON_GAP);
            int nh = nr.bottom - nr.top;
            if (nh >= SI(24)) y = nr.top + (nh - ph) / 2;
        }
    }

    int x = (int)std::max<long long>((long long)b.left + SI(8), (long long)rightEdge - pillW);
    return POINT{x, y};
}

static void RepositionPill(bool resizeWindow = false) {
    if (!g_pill) return;
    POINT p = ComputePillPos(g_pillW);
    if (resizeWindow) {
        SetWindowPos(g_pill, HWND_TOPMOST, p.x, p.y, g_pillW, g_pillH, SWP_NOACTIVATE);
    } else {
        SetWindowPos(g_pill, HWND_TOPMOST, p.x, p.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

static void SyncPillWithTray() {
    if (!g_pill || g_inGame || g_startupDelay || g_quitting) return;
    POINT target = ComputePillPos(g_pillW);
    RECT cur{};
    if (!GetWindowRect(g_pill, &cur)) return;
    if (target.x == cur.left && target.y == cur.top) return;

    SetWindowPos(g_pill, HWND_TOPMOST, target.x, target.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    if (g_menuOpen && g_menu && IsWindow(g_menu)) PlaceMenu(false);
    if (g_toast && IsWindow(g_toast) && IsWindowVisible(g_toast)) PlaceToast(false);
}

static void CALLBACK TrayWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                      LONG idObject, LONG idChild, DWORD, DWORD) {
    if (event != EVENT_OBJECT_LOCATIONCHANGE) return;
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
    if (!hwnd || hwnd != g_trayNotify) return;
    SyncPillWithTray();
}

static void EnsureTrayHook() {
    HWND notify = FindTrayNotify();
    g_trayNotify = notify;
    if (!notify) return;

    DWORD pid = 0;
    GetWindowThreadProcessId(notify, &pid);
    if (pid == 0) return;

    if (g_trayHook && g_trayHookPid == pid) return;
    if (g_trayHook) {
        UnhookWinEvent(g_trayHook);
        g_trayHook = nullptr;
        g_trayHookPid = 0;
    }
    g_trayHook = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
        nullptr, TrayWinEventProc, pid, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_trayHook) g_trayHookPid = pid;
}

static void RemoveTrayHook() {
    if (g_trayHook) {
        UnhookWinEvent(g_trayHook);
        g_trayHook = nullptr;
        g_trayHookPid = 0;
    }
    g_trayNotify = nullptr;
}

/* ============================ 胶囊绘制 ============================ */

static bool LowActive() {
    return g_lowAlert && g_haveLevel && g_level <= g_lowThreshold;
}

static bool PillBoostActive() {
    return g_perfKnown && g_mode == 3;
}

static int PillWidthForCurrent() {
    HDC sdc = GetDC(nullptr);
    int w = SI(74);
    if (sdc) {
        Graphics g(sdc);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        Font numF = MakeFont(12.5f * g_scale, FontStyleBold);
        Font pctF = MakeFont(10.0f * g_scale, FontStyleBold);
        float tw = 0.0f;
        if (g_haveLevel) {
            std::wstring num = std::to_wstring(g_level);
            tw = MeasureTightW(g, num, numF) + S(1.0f) + MeasureTightW(g, L"%", pctF);
        } else {
            tw = MeasureTightW(g, L"--", numF);
        }
        float boostW = PillBoostActive() ? S(9.0f) : 0.0f;
        /* 画布左右各留 2px 柔和阴影余量 + 胶囊左右各 10px 内边距 + 18px 电池图标 + 6px 间距 */
        w = (int)std::ceil(S(4.0f) + S(20.0f) + S(18.0f) + S(6.0f) + tw + boostW) + 1;
        ReleaseDC(nullptr, sdc);
    }
    return std::max(SI(68), std::min(SI(148), w));
}

static void SetPillWidth(int w) {
    if (w == g_pillW) return;
    g_pillW = w;
    RepositionPill(true);   // 右边缘固定，向左长
}

static void PaintPill() {
    Canvas cv(g_pillW, g_pillH);
    if (!cv.Valid()) return;
    Graphics& g = *cv.g;

    const bool dark = g_taskbarDark;
    const bool has = g_haveLevel;
    const int pct = has ? std::max(0, std::min(100, g_level)) : 0;
    const bool low = LowActive();
    const bool boost = PillBoostActive();

    /* 颜色体系：绿（>50%）/ 暖琥珀（<=50%）/ 柔红（<=低电阈值） */
    Color accentC = (!has)
                        ? (dark ? Cl(255, 160, 170, 184) : Cl(255, 138, 146, 158))
                        : (pct <= g_lowThreshold
                               ? (dark ? Cl(255, 255, 93, 86) : Cl(255, 217, 58, 52))
                               : (pct <= 50
                                      ? (dark ? Cl(255, 245, 166, 35) : Cl(255, 208, 126, 16))
                                      : (dark ? Cl(255, 53, 208, 127) : Cl(255, 24, 160, 90))));

    float padX = S(2.0f);
    float pillH = S(PILL_H);
    float top = (g_pillH - pillH) * 0.5f;
    RectF pill(padX, top, (float)g_pillW - padX * 2.0f, pillH);
    float rad = pillH * 0.5f;

    /* 轻柔底部投影（不再厚重黑边） */
    if (!dark) {
        for (int i = 2; i >= 1; --i) {
            float infl = i * S(0.65f);
            RectF sr(pill.X - infl * 0.4f, pill.Y + S(0.8f) * i,
                     pill.Width + infl * 0.8f, pill.Height);
            GraphicsPath sp;
            RoundRect(sp, sr, rad);
            SolidBrush sb(Cl((BYTE)(i == 1 ? 12 : 6), 16, 24, 40));
            g.FillPath(&sb, &sp);
        }
    }

    GraphicsPath body;
    RoundRect(body, pill, rad);

    /* 半透明磨砂胶囊底 */
    Color baseFill = dark
                         ? (g_pillHover ? Cl(42, 255, 255, 255) : Cl(24, 255, 255, 255))
                         : (g_pillHover ? Cl(214, 255, 255, 255) : Cl(166, 255, 255, 255));
    SolidBrush bgBrush(baseFill);
    g.FillPath(&bgBrush, &body);

    /* ③ 液态水位填充层：裁剪在全圆角胶囊内，按电量百分比从左到右柔和渐变填充 */
    if (has && pct > 0) {
        GraphicsState st = g.Save();
        g.SetClip(&body, CombineModeReplace);

        float fillW = pill.Width * pct / 100.0f;
        RectF waterR(pill.X, pill.Y, fillW, pill.Height);

        BYTE aLeft = dark ? 44 : 34;
        BYTE aRight = dark ? 76 : 56;
        if (g_pillHover) {
            aLeft = (BYTE)std::min(255, (int)aLeft + 10);
            aRight = (BYTE)std::min(255, (int)aRight + 12);
        }
        Color wLeft(aLeft, accentC.GetR(), accentC.GetG(), accentC.GetB());
        Color wRight(aRight, accentC.GetR(), accentC.GetG(), accentC.GetB());
        LinearGradientBrush wb(PointF(waterR.X, waterR.Y),
                               PointF(waterR.X + std::max(1.0f, waterR.Width), waterR.Y),
                               wLeft, wRight);
        g.FillRectangle(&wb, waterR);

        /* 水位右缘极淡光泽分界线（非 100% 满电时显示，增强液态层次感） */
        if (pct < 98) {
            Pen edgePen(Color(dark ? 95 : 80, accentC.GetR(), accentC.GetG(), accentC.GetB()),
                        std::max(1.0f, S(1.0f)));
            float ex = waterR.X + waterR.Width;
            g.DrawLine(&edgePen, ex, pill.Y + S(2.0f), ex, pill.Y + pill.Height - S(2.0f));
        }

        g.Restore(st);
    }

    /* 胶囊顶部细腻内高光 */
    {
        GraphicsPath innerHi;
        RectF hr(pill.X + S(1.0f), pill.Y + S(1.0f), pill.Width - S(2.0f), pill.Height - S(2.0f));
        RoundRect(innerHi, hr, std::max(1.0f, rad - S(1.0f)));
        Pen hiPen(dark ? Cl(24, 255, 255, 255) : Cl(145, 255, 255, 255), std::max(1.0f, S(1.0f)));
        g.DrawPath(&hiPen, &innerHi);
    }

    /* 外描边 */
    Color border = low
                       ? Color(dark ? 185 : 168, accentC.GetR(), accentC.GetG(), accentC.GetB())
                       : (dark
                              ? (g_pillHover ? Cl(66, 255, 255, 255) : Cl(40, 255, 255, 255))
                              : (g_pillHover ? Cl(52, 16, 24, 40) : Cl(30, 16, 24, 40)));
    Pen pen(border, std::max(1.0f, S(1.0f)));
    g.DrawPath(&pen, &body);

    /* 前景内容：迷你横向电池图标 + 主次分明百分比 +（狂暴模式红点） */
    Font numF = MakeFont(12.5f * g_scale, FontStyleBold);
    Font pctF = MakeFont(10.0f * g_scale, FontStyleBold);

    std::wstring numTxt = has ? std::to_wstring(g_level) : L"--";
    float numW = MeasureTightW(g, numTxt, numF);
    float pctW = has ? (S(1.0f) + MeasureTightW(g, L"%", pctF)) : 0.0f;
    float tw = numW + pctW;

    float iconW = S(18.0f), iconH = S(11.0f);
    float gap = S(6.0f);
    float dotSpace = boost ? S(9.0f) : 0.0f;
    float contentW = iconW + gap + tw + dotSpace;
    float startX = pill.X + (pill.Width - contentW) * 0.5f;
    float cy = pill.Y + pill.Height * 0.5f;

    Color strokeC = low ? accentC : (dark ? Cl(255, 214, 220, 229) : Cl(255, 67, 78, 94));
    DrawPillBatteryIcon(g, startX, cy - iconH * 0.5f, iconW, iconH, pct, has, strokeC, accentC);

    Color textC = (!has)
                      ? (dark ? Cl(255, 160, 170, 184) : Cl(255, 138, 146, 158))
                      : (low ? accentC : (dark ? Cl(255, 241, 244, 248) : Cl(255, 30, 37, 48)));

    float tx = startX + iconW + gap;
    DrawTxtTight(g, numTxt, numF, RectF(tx, pill.Y, numW + S(2.0f), pill.Height), textC,
                 StringAlignmentNear, StringAlignmentCenter);
    if (has) {
        Color pctC(185, textC.GetR(), textC.GetG(), textC.GetB());
        DrawTxtTight(g, L"%", pctF, RectF(tx + numW + S(1.0f), pill.Y + S(1.0f), pctW + S(2.0f), pill.Height),
                     pctC, StringAlignmentNear, StringAlignmentCenter);
    }

    if (boost) {
        float dotR = S(2.5f);
        float dx = tx + tw + S(4.0f);
        SolidBrush glow(Cl(70, 255, 77, 79));
        g.FillEllipse(&glow, dx - S(1.2f), cy - dotR - S(1.2f), (dotR + S(1.2f)) * 2.0f, (dotR + S(1.2f)) * 2.0f);
        SolidBrush dot(Cl(255, 255, 77, 79));
        g.FillEllipse(&dot, dx, cy - dotR, dotR * 2.0f, dotR * 2.0f);
    }

    cv.Present(g_pill);
}

/* ============================ 菜单绘制 ============================ */

static std::wstring PerfLabel() {
    if (g_pending) return g_pendingLabel;
    if (!g_perfKnown) return L"读取中…";
    switch (g_mode) {
        case 0: return L"正常模式";
        case 1: return L"高速模式";
        case 2: return L"游戏模式";
        case 3: return L"狂暴模式";
        default: return L"未知模式";
    }
}

static void LayoutMenu() {
    auto R = [](int x, int y, int w, int h) {
        RECT r{SI(x), SI(y), SI(x + w), SI(y + h)};
        return r;
    };
    /* 数字行 17..35；模式徽章右对齐 */
    g_rRefresh  = R(11, 58, 218, 31);
    g_rAutoRow  = R(11, 96, 218, 31);
    g_rAlertRow = R(11, 127, 218, 31);
    g_rQuit     = R(190, 165, 24, 24);
    g_rTh       = R(0, 0, 0, 0);
    g_rChip     = R(0, 0, 0, 0);
}

static void PaintMenu() {
    Canvas cv(SI(MENU_W), SI(MENU_H));
    if (!cv.Valid()) return;
    Graphics& g = *cv.g;

    RectF card(S(MENU_CARD_X), S(MENU_CARD_Y), S(MENU_CARD_W), S(MENU_CARD_H));

    SoftShadow(g, card, S(12), S(6), 6, 26);

    /* 卡片：白 → 浅灰渐变 */
    GraphicsPath cardPath;
    RoundRect(cardPath, card, S(12));
    LinearGradientBrush bg(PointF(card.X, card.Y), PointF(card.X, card.Y + card.Height),
                           Cl(255, 255, 255, 255), Cl(255, 245, 247, 249));
    g.FillPath(&bg, &cardPath);
    Pen bpen(Cl(255, 226, 230, 236), std::max(1.0f, S(1)));
    g.DrawPath(&bpen, &cardPath);

    /* ---------- 状态区 ---------- */
    bool has = g_haveLevel;
    int pct = has ? std::max(0, std::min(100, g_level)) : 0;
    Color numColor = !has ? Cl(255, 138, 146, 158)
                          : (pct <= g_lowThreshold ? Cl(255, 217, 58, 52)
                                                   : (pct <= 50 ? Cl(255, 169, 104, 18)
                                                                : Cl(255, 24, 160, 90)));

    Font numFont = MakeFont(15.0f * g_scale, FontStyleBold);
    std::wstring numTxt = has ? std::to_wstring(g_level) : L"--";
    float numW = MeasureW(g, numTxt, numFont);
    DrawTxt(g, numTxt, numFont, RectF(S(20), S(17), numW + S(4), S(18)), numColor,
            StringAlignmentNear, StringAlignmentCenter);

    Font pctFont = MakeFont(10.0f * g_scale, FontStyleBold);
    float pw = MeasureW(g, L"%", pctFont);
    DrawTxt(g, L"%", pctFont, RectF(S(20) + numW + S(1), S(17), pw + S(2), S(18)),
            Color(200, numColor.GetR(), numColor.GetG(), numColor.GetB()),
            StringAlignmentNear, StringAlignmentCenter);

    /* 模式徽章 */
    bool boost = (g_mode == 3);
    std::wstring perf = PerfLabel();
    Font chipFont = MakeFont(10.0f * g_scale, FontStyleBold);
    float ctw = MeasureW(g, perf, chipFont);
    float chipH = S(18);
    float chipW = S(7) + S(4) + S(4) + ctw + S(4) + S(7) + S(6);
    float chipR = S(220);
    RectF chip(chipR - chipW, S(17), chipW, chipH);

    BYTE chipAlpha = g_pending ? 140 : 255;
    Color chipBg = boost ? Cl((BYTE)(chipAlpha * 12 / 100), 217, 58, 52)
                         : Cl((BYTE)(chipAlpha * 16 / 100), 242, 164, 92);
    Color chipBorder = boost ? Cl((BYTE)(chipAlpha * 26 / 100), 217, 58, 52)
                             : Cl((BYTE)(chipAlpha * 20 / 100), 169, 104, 18);
    Color chipFg = boost ? Cl(chipAlpha, 217, 58, 52) : Cl(chipAlpha, 169, 104, 18);

    GraphicsPath chipPath;
    RoundRect(chipPath, chip, chipH * 0.5f);
    SolidBrush chipBrush(chipBg);
    g.FillPath(&chipBrush, &chipPath);
    Pen chipPen(chipBorder, std::max(1.0f, S(1)));
    g.DrawPath(&chipPen, &chipPath);

    float dotR = S(2);
    SolidBrush dotBrush(chipFg);
    g.FillEllipse(&dotBrush, chip.X + S(7), chip.Y + chipH * 0.5f - dotR, dotR * 2, dotR * 2);

    DrawTxt(g, perf, chipFont, RectF(chip.X + S(11), chip.Y, ctw + S(2), chipH), chipFg,
            StringAlignmentNear, StringAlignmentCenter);

    /* 上下小三角 */
    {
        float ax = chip.X + chip.Width - S(12);
        float ay = chip.Y + chipH * 0.5f;
        SolidBrush ab(chipFg);
        PointF up[3] = {PointF(ax, ay - S(1.2f)), PointF(ax + S(4), ay - S(1.2f)), PointF(ax + S(2), ay - S(3.6f))};
        PointF dn[3] = {PointF(ax, ay + S(1.2f)), PointF(ax + S(4), ay + S(1.2f)), PointF(ax + S(2), ay + S(3.6f))};
        g.FillPolygon(&ab, up, 3);
        g.FillPolygon(&ab, dn, 3);
    }
    g_rChip = RECT{
        (LONG)std::lround(chip.X),
        (LONG)std::lround(chip.Y),
        (LONG)std::lround(chip.X + chip.Width),
        (LONG)std::lround(chip.Y + chip.Height)
    };

    /* 进度条 */
    RectF meter(S(20), S(41), S(200), S(3));
    GraphicsPath meterPath;
    RoundRect(meterPath, meter, S(1.5f));
    SolidBrush meterBg(Cl(255, 232, 235, 240));
    g.FillPath(&meterBg, &meterPath);

    if (has && pct > 0) {
        RectF fillR(meter.X, meter.Y, meter.Width * pct / 100.0f, meter.Height);
        GraphicsPath fillPath;
        RoundRect(fillPath, fillR, S(1.5f));
        LinearGradientBrush fb(PointF(fillR.X, fillR.Y), PointF(fillR.X + fillR.Width, fillR.Y),
                               Color(140, numColor.GetR(), numColor.GetG(), numColor.GetB()), numColor);
        g.FillPath(&fb, &fillPath);
    }

    /* 分隔线 */
    auto Sep = [&](int y) {
        SolidBrush b(Cl(255, 235, 238, 242));
        g.FillRectangle(&b, S(16), S(y), S(208), std::max(1.0f, S(1)));
    };
    Sep(54);
    Sep(92);
    Sep(161);

    /* ---------- 菜单项 ---------- */
    Font itemFont = MakeFont(12.5f * g_scale, FontStyleRegular);
    Color txtColor(255, 28, 36, 48);

    auto ItemBg = [&](RECT r, bool hot) {
        if (!hot) return;
        RectF rr((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top));
        GraphicsPath p;
        RoundRect(p, rr, S(7));
        SolidBrush b(Cl(255, 240, 242, 245));
        g.FillPath(&b, &p);
    };

    /* 立即刷新 */
    ItemBg(g_rRefresh, g_menuHot == 1);
    {
        float iy = S(58) + (S(31) - S(13)) * 0.5f;
        IconRefresh(g, RectF(S(20), iy, S(13), S(13)), Cl(255, 24, 160, 90), std::max(1.4f, S(1.5f)));
        Font lf = MakeFont(12.5f * g_scale, FontStyleRegular);
        DrawTxt(g, L"立即刷新", lf, RectF(S(42), S(58), S(150), S(31)), txtColor);
    }

    /* 开机自启 */
    ItemBg(g_rAutoRow, g_menuHot == 2);
    {
        float iy = S(96) + (S(31) - S(13)) * 0.5f;
        IconPower(g, RectF(S(20), iy, S(13), S(13)), Color(170, 28, 36, 48), std::max(1.4f, S(1.5f)));
        DrawTxt(g, L"开机自启", itemFont, RectF(S(42), S(96), S(120), S(31)), txtColor);

        bool on = IsAutostartOn();
        float sx = S(220) - S(34), sy = S(96) + (S(31) - S(19)) * 0.5f;
        GraphicsPath sp;
        RoundRect(sp, RectF(sx, sy, S(34), S(19)), S(9.5f));
        SolidBrush sb(on ? Cl(255, 24, 160, 90) : Cl(255, 219, 223, 229));
        g.FillPath(&sb, &sp);
        float kx = on ? sx + S(34) - S(17) : sx + S(2);
        SolidBrush kb(Cl(255, 255, 255, 255));
        g.FillEllipse(&kb, kx, sy + S(2), S(15), S(15));
    }

    /* 低电量提醒 + 阈值 */
    ItemBg(g_rAlertRow, g_menuHot == 3);
    {
        float iy = S(127) + (S(31) - S(13)) * 0.5f;
        bool alertOn = g_lowAlert;
        Color iconC = alertOn ? Color(170, 28, 36, 48) : Color(90, 28, 36, 48);
        IconBell(g, RectF(S(20), iy, S(13), S(13)), iconC, std::max(1.4f, S(1.5f)));
        DrawTxt(g, L"低电量提醒", itemFont, RectF(S(42), S(127), S(120), S(31)), txtColor);

        bool on = alertOn;
        float sx = S(220) - S(34), sy = S(127) + (S(31) - S(19)) * 0.5f;

        std::wstring thTxt = Fmt(L"%d%%", g_lowThreshold);
        Font thFont = MakeFont(10.0f * g_scale, FontStyleBold);
        float thw = MeasureW(g, thTxt, thFont) + S(12);
        float thx = sx - S(6) - thw;
        RectF thR(thx, S(127) + (S(31) - S(17)) * 0.5f, thw, S(17));
        GraphicsPath tp;
        RoundRect(tp, thR, S(8.5f));
        SolidBrush tb(Cl(255, 243, 245, 247));
        g.FillPath(&tb, &tp);
        Pen tpen(on ? Cl(255, 226, 230, 236) : Cl(70, 226, 230, 236), std::max(1.0f, S(1)));
        g.DrawPath(&tpen, &tp);
        DrawTxt(g, thTxt, thFont, thR, on ? Color(255, 85, 96, 110) : Color(90, 85, 96, 110),
                StringAlignmentCenter, StringAlignmentCenter);
        g_rTh = RECT{
            (LONG)std::lround(thR.X),
            (LONG)std::lround(thR.Y),
            (LONG)std::lround(thR.X + thR.Width),
            (LONG)std::lround(thR.Y + thR.Height)
        };

        GraphicsPath sp;
        RoundRect(sp, RectF(sx, sy, S(34), S(19)), S(9.5f));
        SolidBrush sb(on ? Cl(255, 24, 160, 90) : Cl(255, 219, 223, 229));
        g.FillPath(&sb, &sp);
        float kx = on ? sx + S(34) - S(17) : sx + S(2);
        SolidBrush kb(Cl(255, 255, 255, 255));
        g.FillEllipse(&kb, kx, sy + S(2), S(15), S(15));
    }

    /* 退出按钮 */
    {
        bool hot = g_menuHot == 4;
        RectF qr(S(190), S(165), S(24), S(24));
        GraphicsPath qp;
        RoundRect(qp, qr, S(7));
        SolidBrush qb(hot ? Cl(255, 252, 233, 232) : Cl(255, 247, 248, 250));
        g.FillPath(&qb, &qp);
        Pen qpen(hot ? Cl(255, 243, 190, 187) : Cl(255, 226, 230, 236), std::max(1.0f, S(1)));
        g.DrawPath(&qpen, &qp);
        Color ic = hot ? Cl(255, 217, 58, 52) : Cl(150, 90, 101, 114);
        IconExit(g, RectF(S(195), S(170), S(13), S(13)), ic, std::max(1.3f, S(1.4f)));
    }

    cv.Present(g_menu);
}

/* ============================ 菜单逻辑 ============================ */

static void ShowMenu();
static void HideMenu();
static void TogglePerf();

/* 按当前缩放重算菜单位置与尺寸；show=false 用于 DPI 切换后原位重排 */
static void PlaceMenu(bool show) {
    if (!g_menu || !IsWindow(g_menu) || !g_pill || !IsWindow(g_pill)) return;

    RECT pr;
    GetWindowRect(g_pill, &pr);

    MONITORINFO mi;
    PrimaryMonitor(mi);

    int x = pr.right - SI(MENU_W - MENU_CARD_X);
    int pillTop = pr.top + SI((BAR_H - PILL_H) / 2);
    int y = pillTop - SI(MENU_CARD_Y + MENU_CARD_H) - SI(6);

    int minX = (int)mi.rcWork.left + SI(6);
    int maxX = (int)mi.rcWork.right - SI(MENU_W) - SI(6);
    int minY = (int)mi.rcWork.top + SI(6);
    int maxY = (int)mi.rcWork.bottom - SI(MENU_H) - SI(6);
    x = std::max(minX, std::min(x, maxX));
    y = std::max(minY, std::min(y, maxY));

    SetWindowPos(g_menu, HWND_TOPMOST, x, y, SI(MENU_W), SI(MENU_H),
                 show ? SWP_SHOWWINDOW : SWP_NOACTIVATE);
}

static void ShowMenu() {
    if (g_inGame) return;

    /* 自愈：万一菜单窗口被外部销毁，重新建一个，避免"右键再也打不开" */
    if (!g_menu || !IsWindow(g_menu)) {
        g_menu = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
            kMenuClass, kAppName, WS_POPUP,
            0, 0, SI(MENU_W), SI(MENU_H), nullptr, nullptr, g_inst, nullptr);
        if (!g_menu) return;
        LayoutMenu();
    }

    PlaceMenu(true);
    g_menuShownAt = GetTickCount64();
    g_menuOpen = true;
    g_menuHot = 0;
    SetTimer(g_menu, TIMER_MENU, 120, nullptr);
    SetForegroundWindow(g_menu);
    SetFocus(g_menu);
    PaintMenu();
    if (!g_perfKnown) Enqueue(JOB_POLL_FULL);
}

static void HideMenu() {
    if (!g_menu || !g_menuOpen) return;
    g_menuOpen = false;
    g_menuHot = 0;
    KillTimer(g_menu, TIMER_MENU);
    ShowWindow(g_menu, SW_HIDE);
}

static void TogglePerf() {
    if (g_pending) return;
    bool boost = !(g_perfKnown && g_mode == 3);
    g_pending = true;
    g_pendingLabel = boost ? L"狂暴模式" : L"正常模式";
    Enqueue(boost ? JOB_PRESET_GAME : JOB_PRESET_OFFICE);
    if (g_menu) {
        SetTimer(g_menu, TIMER_PENDING, 6000, nullptr);
        PaintMenu();
    }
}

static void CycleThreshold() {
    int idx = 0;
    for (int i = 0; i < 3; ++i)
        if (THRESHOLD_STEPS[i] == g_lowThreshold) idx = i;
    g_lowThreshold = THRESHOLD_STEPS[(idx + 1) % 3];
    g_lowNotified = false;
    SaveSettings();
    if (g_pill) PaintPill();
    if (g_menu && g_menuOpen) PaintMenu();
}

/* ============================ 提示条（低电量） ============================ */

static void PaintToast() {
    Canvas cv(SI(TOAST_W), SI(TOAST_H));
    if (!cv.Valid()) return;
    Graphics& g = *cv.g;

    RectF card(S(6), S(6), S(300), S(64));
    SoftShadow(g, card, S(12), S(4), 5, 24);

    GraphicsPath cp;
    RoundRect(cp, card, S(12));
    LinearGradientBrush bg(PointF(card.X, card.Y), PointF(card.X, card.Y + card.Height),
                           Cl(255, 255, 255, 255), Cl(255, 246, 248, 250));
    g.FillPath(&bg, &cp);
    Pen bp(Cl(255, 226, 230, 236), std::max(1.0f, S(1)));
    g.DrawPath(&bp, &cp);

    float cx = card.X + S(22);
    float cy = card.Y + card.Height * 0.5f;
    SolidBrush dot(Cl(255, 217, 58, 52));
    g.FillEllipse(&dot, cx - S(9), cy - S(9), S(18), S(18));
    IconBattery(g, RectF(cx - S(6.5f), cy - S(7), S(13), S(14)), Cl(255, 255, 255, 255), std::max(1.3f, S(1.4f)));

    Font tf = MakeFont(12.5f * g_scale, FontStyleBold);
    Font bf = MakeFont(11.0f * g_scale, FontStyleRegular);
    DrawTxt(g, g_toastTitle, tf, RectF(card.X + S(42), card.Y + S(12), card.Width - S(54), S(20)),
            Cl(255, 28, 36, 48), StringAlignmentNear, StringAlignmentCenter);
    DrawTxt(g, g_toastBody, bf, RectF(card.X + S(42), card.Y + S(32), card.Width - S(54), S(20)),
            Cl(255, 85, 96, 110), StringAlignmentNear, StringAlignmentCenter);

    cv.Present(g_toast);
}

/* 提示条同样按当前缩放定位，DPI 切换后直接复用 */
static void PlaceToast(bool show) {
    if (!g_toast || !IsWindow(g_toast) || !g_pill || !IsWindow(g_pill)) return;

    RECT pr;
    GetWindowRect(g_pill, &pr);
    MONITORINFO mi;
    PrimaryMonitor(mi);

    int x = pr.right - SI(TOAST_W);
    int y = pr.top - SI(TOAST_H) + SI(4);
    int minX = (int)mi.rcWork.left + SI(6);
    int maxX = (int)mi.rcWork.right - SI(TOAST_W) - SI(6);
    x = std::max(minX, std::min(x, maxX));
    y = std::max((int)mi.rcWork.top + SI(6), y);

    UINT flags = SWP_NOACTIVATE;
    if (show) flags |= SWP_SHOWWINDOW;
    SetWindowPos(g_toast, HWND_TOPMOST, x, y, SI(TOAST_W), SI(TOAST_H), flags);
}

static void ShowToast(const std::wstring& title, const std::wstring& body) {
    if (!g_toast) return;
    g_toastTitle = title;
    g_toastBody = body;

    PlaceToast(true);
    PaintToast();
    SetTimer(g_toast, TIMER_TOAST, 6000, nullptr);
}

/* ============================ 胶囊窗口过程 ============================ */

static void CheckLowBattery(int level) {
    if (level < 0) return;
    if (g_inGame) return;

    if (!g_lowAlert) {
        if (level > g_lowThreshold + 5) g_lowNotified = false;
        return;
    }
    if (level <= g_lowThreshold) {
        if (g_lowNotified) return;
        g_lowNotified = true;
        if (g_pill) PaintPill();
        ShowToast(L"鼠标电量偏低", Fmt(L"前行者 S9 Pro 剩余 %d%%，建议充电", level));
    } else if (level > g_lowThreshold + 5) {
        g_lowNotified = false;
    }
}

static void EnterGameMode(bool on) {
    if (g_inGame == on) return;
    g_inGame = on;

    if (on) {
        wchar_t cls[128] = {0}, ttl[128] = {0};
        if (g_fsHwnd && IsWindow(g_fsHwnd)) {
            GetClassNameW(g_fsHwnd, cls, 128);
            GetWindowTextW(g_fsHwnd, ttl, 128);
        }
        Log(Fmt(L"[fs] 进入 全屏（class=%s title=%s）", cls, ttl));
    } else {
        g_fsHwnd = nullptr;
        Log(L"[fs] 退出 全屏");
    }

    if (on) {
        HideMenu();
        if (g_toast) ShowWindow(g_toast, SW_HIDE);
        if (g_pill && g_pillVisible) {
            ShowWindow(g_pill, SW_HIDE);
            g_pillVisible = false;
        }
        return;
    }

    if (g_quitting || g_startupDelay) return;
    if (g_pill && !g_pillVisible) {
        ShowWindow(g_pill, SW_SHOWNOACTIVATE);
        g_pillVisible = true;
    }
    RaisePill();
    AttachToTaskbar();
    RepositionPill(true);
    if (g_haveLevel) {
        /* 仅在全屏期间尚未提醒过时补弹，不再反复重置 g_lowNotified 造成切屏骚扰 */
        CheckLowBattery(g_level);
    }
}

static LRESULT CALLBACK PillProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_wmTaskbarCreated && msg == g_wmTaskbarCreated) {
        EnsureTrayHook();
        if (!g_inGame && !g_startupDelay) {
            AttachToTaskbar();
            RepositionPill(true);
        }
        return 0;
    }

    switch (msg) {
        case WM_CREATE: {
            if (g_startupDelay) {
                SetTimer(hwnd, TIMER_STARTUP, 8000, nullptr);
            } else {
                SetTimer(hwnd, TIMER_FIRST, 600, nullptr);
            }
            SetTimer(hwnd, TIMER_FS, 250, nullptr);
            SetTimer(hwnd, TIMER_WATCH, 20000, nullptr);
            return 0;
        }

        case WM_TIMER: {
            switch (wp) {
                case TIMER_STARTUP:
                    KillTimer(hwnd, TIMER_STARTUP);
                    if (g_startupDelay) {
                        g_startupDelay = false;
                        g_scale = GetDpiForWindow(hwnd) / 96.0f;
                        if (g_scale < 0.5f || g_scale > 4.0f) g_scale = 1.0f;
                        g_pillH = SI(BAR_H);
                        g_pillW = PillWidthForCurrent();
                        LayoutMenu();
                        PaintPill();
                        PaintMenu();
                        if (!g_inGame) {
                            RepositionPill(true);
                            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                            g_pillVisible = true;
                            AttachToTaskbar();
                        }
                        SetTimer(hwnd, TIMER_FIRST, 300, nullptr);
                    }
                    break;
                case TIMER_FIRST:
                    KillTimer(hwnd, TIMER_FIRST);
                    Enqueue(JOB_POLL_FULL);
                    SetTimer(hwnd, TIMER_RETRY, 3000, nullptr);
                    break;
                case TIMER_RETRY:
                    KillTimer(hwnd, TIMER_RETRY);
                    if (!g_haveLevel) Enqueue(JOB_POLL_FULL);
                    break;
                case TIMER_FS: {
                    bool taken = ScreenTaken();
                    if (taken != g_inGame) EnterGameMode(taken);
                    /* 兜底：全屏期间不管谁把胶囊显示出来，250ms 内再摁回去 */
                    else if (taken && g_pill && IsWindowVisible(g_pill)) {
                        ShowWindow(g_pill, SW_HIDE);
                        g_pillVisible = false;
                    }
                    if (!taken && !g_startupDelay) {
                        EnsureTrayHook();
                        SyncPillWithTray();
                    }
                    break;
                }
                case TIMER_WATCH:
                    if (!g_inGame && !g_startupDelay) {
                        RaisePill();
                        AttachToTaskbar();
                        RepositionPill(true);
                    }
                    /* 若此前因键鼠闲置跳过了定时轮询，等用户恢复操作后顺便补读 1 次电量 */
                    if (!g_startupDelay && g_needWakePoll.load() && UserIdleMs() < 15000) {
                        ULONGLONG last = g_lastBatteryReadAt.load();
                        if (last == 0 || GetTickCount64() - last >= (ULONGLONG)POLL_MS) {
                            g_needWakePoll.store(false);
                            Enqueue(JOB_POLL_BG);
                        }
                    }
                    break;
            }
            return 0;
        }

        case WM_APP_LEVEL: {
            int lv = (int)wp - 1;
            if (lv < 0) {
                if (!g_haveLevel) {
                    PaintPill();
                }
                return 0;
            }
            g_haveLevel = true;
            g_level = lv;
            SetPillWidth(PillWidthForCurrent());
            PaintPill();
            if (g_menu && g_menuOpen) PaintMenu();
            CheckLowBattery(g_level);
            return 0;
        }

        case WM_APP_PERF: {
            if (wp == 0) {
                /* 切换失败：立即解除 pending 状态 */
                g_pending = false;
                if (g_menu) KillTimer(g_menu, TIMER_PENDING);
                if (g_menu && g_menuOpen) PaintMenu();
                return 0;
            }
            int mode = (int)wp - 1;
            int rateIndex = (int)(lp & 0xff);
            int rateHz = (int)((lp >> 8) & 0xffff);
            if (mode < 0) return 0;
            {
                static int lastLoggedMode = -1, lastLoggedHz = -1;
                if (mode != lastLoggedMode || rateHz != lastLoggedHz) {
                    lastLoggedMode = mode;
                    lastLoggedHz = rateHz;
                    Log(Fmt(L"[perf] mode=%d rateIdx=%d rate=%dHz", mode, rateIndex, rateHz));
                }
            }
            bool boostChanged = (PillBoostActive() != (mode == 3));
            g_mode = mode;
            g_rateIndex = rateIndex;
            g_rateHz = rateHz;
            g_perfKnown = true;
            g_pending = false;
            if (boostChanged) {
                SetPillWidth(PillWidthForCurrent());
                PaintPill();
            }
            if (g_menu) KillTimer(g_menu, TIMER_PENDING);
            if (g_menu && g_menuOpen) PaintMenu();
            return 0;
        }

        case WM_APP_RAISE: {
            if (g_startupDelay) {
                KillTimer(hwnd, TIMER_STARTUP);
                g_startupDelay = false;
                RepositionPill(true);
                Enqueue(JOB_POLL_FULL);
            }
            if (!g_inGame) {
                if (!g_pillVisible) {
                    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                    g_pillVisible = true;
                }
                RaisePill();
                AttachToTaskbar();
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!g_pillHover) {
                g_pillHover = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                PaintPill();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            if (g_pillHover) {
                g_pillHover = false;
                PaintPill();
            }
            return 0;
        }

        case WM_RBUTTONUP:
            ShowMenu();
            return 0;

        case WM_LBUTTONUP:
            return 0;   // 左键不响应（电量卡片已按需求移除）

        case WM_DISPLAYCHANGE:
        case WM_SETTINGCHANGE: {
            g_taskbarDark = QueryTaskbarDark();
            SetPillWidth(PillWidthForCurrent());
            PaintPill();
            if (!g_inGame && !g_startupDelay) {
                RepositionPill(true);
                AttachToTaskbar();
            }
            return 0;
        }

        case WM_DPICHANGED: {
            UINT newDpi = HIWORD(wp);
            float sc = (newDpi > 0 ? newDpi : GetDpiForWindow(hwnd)) / 96.0f;
            if (sc >= 0.5f && sc <= 4.0f) g_scale = sc;
            g_pillH = SI(BAR_H);
            SetPillWidth(PillWidthForCurrent());
            if (!g_inGame && !g_startupDelay) RepositionPill(true);
            PaintPill();

            /* 菜单和提示条是独立顶层窗口，不会跟着胶囊缩放，必须显式重排+重绘 */
            if (g_menu && IsWindow(g_menu)) {
                LayoutMenu();
                PlaceMenu(g_menuOpen);
                PaintMenu();
            }
            if (g_toast && IsWindow(g_toast) && IsWindowVisible(g_toast)) {
                PlaceToast(true);
                PaintToast();
            }
            return 0;
        }

        case WM_DESTROY:
            g_pillAtom.store(nullptr);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ============================ 菜单窗口过程 ============================ */

static int HitTestMenu(int x, int y) {
    auto In = [&](RECT r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };
    if (In(g_rChip)) return 5;
    if (In(g_rQuit)) return 4;
    if (!g_lowAlert) {
        /* 提醒关掉时阈值不可点 */
    } else if (In(g_rTh)) return 3;
    if (In(g_rAlertRow)) return 3;
    if (In(g_rAutoRow)) return 2;
    if (In(g_rRefresh)) return 1;
    return 0;
}

static LRESULT CALLBACK MenuProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        /* 菜单是常驻窗口，被要求关闭时只隐藏，绝不销毁，否则句柄失效后再也弹不出来 */
        case WM_CLOSE: {
            HideMenu();
            return 0;
        }

        case WM_MOUSEMOVE: {
            int hot = HitTestMenu(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (hot != g_menuHot) {
                g_menuHot = hot;
                PaintMenu();
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }

        case WM_MOUSELEAVE: {
            if (g_menuHot) {
                g_menuHot = 0;
                PaintMenu();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            auto In = [&](RECT r) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; };

            if (In(g_rChip)) {
                TogglePerf();
                return 0;
            }
            if (In(g_rQuit)) {
                g_quitting = true;
                HideMenu();
                PostMessageW(g_pill, WM_CLOSE, 0, 0);
                return 0;
            }
            if (In(g_rRefresh)) {
                Enqueue(JOB_POLL_FULL);
                HideMenu();
                return 0;
            }
            if (In(g_rAutoRow)) {
                bool want = !IsAutostartOn();
                if (ApplyAutostart(want)) {
                    g_autostart = want;
                    SaveSettings();
                } else {
                    Log(L"[autostart] 修改注册表开机自启失败");
                }
                PaintMenu();
                return 0;
            }
            if (g_lowAlert && In(g_rTh)) {
                CycleThreshold();
                return 0;
            }
            if (In(g_rAlertRow)) {
                g_lowAlert = !g_lowAlert;
                if (!g_lowAlert) g_lowNotified = false;
                SaveSettings();
                if (g_pill) PaintPill();
                PaintMenu();
                if (g_lowAlert && g_haveLevel) CheckLowBattery(g_level);
                return 0;
            }

            /* 卡片外点击 → 收起 */
            RECT card{SI(MENU_CARD_X), SI(MENU_CARD_Y), SI(MENU_CARD_X + MENU_CARD_W),
                      SI(MENU_CARD_Y + MENU_CARD_H)};
            if (!In(card)) HideMenu();
            return 0;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wp) == WA_INACTIVE) {
                if (GetTickCount64() - g_menuShownAt > 220) HideMenu();
            }
            return 0;
        }

        case WM_KEYDOWN: {
            if (wp == VK_ESCAPE) HideMenu();
            return 0;
        }

        case WM_TIMER: {
            if (wp == TIMER_PENDING) {
                KillTimer(hwnd, TIMER_PENDING);
                if (g_pending) {
                    g_pending = false;
                    PaintMenu();
                }
            } else if (wp == TIMER_MENU) {
                /* 胶囊是 NOACTIVATE 窗口，菜单未必真能拿到前台；
                 * 所以除了 WM_ACTIVATE，再自己盯一下 ESC 和"点到外面"。 */
                if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
                    HideMenu();
                    return 0;
                }
                bool pressed = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) ||
                               (GetAsyncKeyState(VK_RBUTTON) & 0x8000);
                if (pressed && GetTickCount64() - g_menuShownAt > 150) {
                    POINT pt;
                    GetCursorPos(&pt);
                    RECT wr;
                    GetWindowRect(hwnd, &wr);
                    if (!PtInRect(&wr, pt)) HideMenu();
                }
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ============================ 提示条窗口过程 ============================ */

static LRESULT CALLBACK ToastProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            KillTimer(hwnd, TIMER_TOAST);
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_TIMER:
            if (wp == TIMER_TOAST) {
                KillTimer(hwnd, TIMER_TOAST);
                ShowWindow(hwnd, SW_HIDE);
            }
            return 0;
        case WM_LBUTTONUP:
            KillTimer(hwnd, TIMER_TOAST);
            ShowWindow(hwnd, SW_HIDE);
            ShowMenu();
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* ============================ 窗口创建 ============================ */

static bool RegisterClasses() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = g_inst;
    wc.hIcon = LoadIconW(g_inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpfnWndProc = PillProc;
    wc.lpszClassName = kPillClass;
    if (!RegisterClassExW(&wc)) return false;

    wc.lpfnWndProc = MenuProc;
    wc.lpszClassName = kMenuClass;
    if (!RegisterClassExW(&wc)) return false;

    wc.lpfnWndProc = ToastProc;
    wc.lpszClassName = kToastClass;
    if (!RegisterClassExW(&wc)) return false;
    return true;
}

static void CreateWindows() {
    g_taskbarDark = QueryTaskbarDark();
    g_pillW = PillWidthForCurrent();
    g_pillH = SI(BAR_H);
    POINT p = ComputePillPos(g_pillW);

    g_pill = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        kPillClass, kAppName, WS_POPUP,
        p.x, p.y, g_pillW, g_pillH, nullptr, nullptr, g_inst, nullptr);
    g_pillAtom.store(g_pill);

    g_menu = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kMenuClass, kAppName, WS_POPUP,
        0, 0, SI(MENU_W), SI(MENU_H), nullptr, nullptr, g_inst, nullptr);

    g_toast = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kToastClass, kAppName, WS_POPUP,
        0, 0, SI(TOAST_W), SI(TOAST_H), nullptr, nullptr, g_inst, nullptr);

    LayoutMenu();
    PaintPill();
    PaintMenu();

    if (!g_startupDelay) {
        ShowWindow(g_pill, SW_SHOWNOACTIVATE);
        g_pillVisible = true;
        RaisePill();
        AttachToTaskbar();
    } else {
        g_pillVisible = false;
    }
    EnsureTrayHook();
}

/* ============================ 入口 ============================ */

static bool HasArg(const wchar_t* name) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool found = false;
    for (int i = 1; i < argc; ++i)
        if (_wcsicmp(argv[i], name) == 0) found = true;
    if (argv) LocalFree(argv);
    return found;
}

extern "C" int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    /* 单实例优先检查：避免重复启动时浪费 GDI+/COM 初始化与泄漏 */
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\S9Dock.Cpp.SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kPillClass, nullptr);
        if (other) PostMessageW(other, WM_APP_RAISE, 0, 0);
        CloseHandle(mutex);
        return 0;
    }

    GdiplusStartupInput gpIn;
    if (GdiplusStartup(&g_gpToken, &gpIn, nullptr) != Ok) {
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_inst = inst;
    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    LoadSettings();
    /* 以系统注册表真实状态同步自启设置，不强行覆盖用户在启动项中的修改 */
    g_autostart = IsAutostartOn();

    /* 开机启动：以隐藏窗口等待 8 秒，既避开登录项争抢，又允许手动双击立刻拉起 */
    g_startupDelay = HasArg(L"--startup");

    g_scale = GetDpiForSystem() / 96.0f;
    if (g_scale < 0.5f || g_scale > 4.0f) g_scale = 1.0f;

    if (!RegisterClasses()) {
        Log(L"[fatal] RegisterClass 失败");
        CoUninitialize();
        GdiplusShutdown(g_gpToken);
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    CreateWindows();

    g_worker = std::thread(WorkerLoop);

    /* 调试用：--test-toast 直接弹一次低电量提示条 */
    if (HasArg(L"--test-toast")) {
        g_lowNotified = true;
        ShowToast(L"鼠标电量偏低", L"前行者 S9 Pro 剩余 18%，建议充电");
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_quitting = true;
    RemoveTrayHook();
    g_pillAtom.store(nullptr);
    g_workerStop.store(true);
    g_stopCv.notify_all();
    g_jobCv.notify_all();
    if (g_worker.joinable()) g_worker.join();

    if (g_menu && IsWindow(g_menu)) DestroyWindow(g_menu);
    if (g_toast && IsWindow(g_toast)) DestroyWindow(g_toast);
    g_menu = nullptr;
    g_toast = nullptr;
    g_pill = nullptr;

    CoUninitialize();
    GdiplusShutdown(g_gpToken);
    if (mutex) CloseHandle(mutex);
    return 0;
}
