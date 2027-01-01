#include "core/hle/mods_notice.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <numeric>
#include <thread>

#include <windows.h>
#include <windowsx.h>

#include "common/common.h"

namespace hle::mods {

struct BuildNotice::Impl {
    std::thread thread;
    std::atomic<bool> stop{false};
    bool waiting = false;
    ULONGLONG t0 = GetTickCount64();
    int dpi = 96;
    HFONT title = nullptr, text = nullptr;

    int S(int v) const { return MulDiv(v, dpi, 96); }

    void Draw(HDC win, const RECT& r) {
        HDC dc = CreateCompatibleDC(win); // (drawn off screen: no flicker)
        HBITMAP bmp = CreateCompatibleBitmap(win, r.right, r.bottom);
        const HGDIOBJ old_bmp = SelectObject(dc, bmp);
        const auto fill = [&](RECT q, COLORREF c) {
            HBRUSH b = CreateSolidBrush(c);
            FillRect(dc, &q, b);
            DeleteObject(b);
        };
        fill(r, RGB(16, 20, 32));
        SetBkMode(dc, TRANSPARENT);
        const HGDIOBJ old_font = SelectObject(dc, title);
        SetTextColor(dc, RGB(255, 221, 0));
        RECT q{S(24), S(18), r.right - S(24), S(52)};
        DrawTextW(dc, L"Preparing your mods", -1, &q, DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, text);
        SetTextColor(dc, RGB(230, 232, 240));
        q = {S(24), S(58), r.right - S(24), S(128)};
        DrawTextW(dc,
                  waiting ? L"Another start of the game is already preparing them. This one goes on when it is done."
                          : L"This can take a few minutes. It is needed only the first time you use this set of mods. "
                            L"The game then starts by itself.",
                  -1, &q, DT_WORDBREAK | DT_NOPREFIX);
        const ULONGLONG ms = GetTickCount64() - t0;
        RECT bar{S(24), S(136), r.right - S(24), S(144)};
        fill(bar, RGB(44, 52, 76));
        const int len = (bar.right - bar.left) / 4, span = bar.right - bar.left - len;
        const int phase = int(ms % 3000), x = MulDiv(phase < 1500 ? phase : 3000 - phase, span, 1500);
        fill({bar.left + x, bar.top, bar.left + x + len, bar.bottom}, RGB(255, 221, 0));
        wchar_t t[32];
        swprintf_s(t, L"%llu:%02llu", ms / 60000, ms / 1000 % 60);
        SetTextColor(dc, RGB(150, 158, 180));
        q = {S(24), S(152), r.right - S(24), S(176)};
        DrawTextW(dc, t, -1, &q, DT_SINGLELINE | DT_RIGHT | DT_NOPREFIX);
        BitBlt(win, 0, 0, r.right, r.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old_font);
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    // The picture as a file: hidden test runs look at it there.
    void Save(const wchar_t* file) {
        const RECT r{0, 0, S(460), S(184)};
        BITMAPINFOHEADER h{sizeof(h), r.right, r.bottom, 1, 32};
        void* px = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&h), DIB_RGB_COLORS, &px, nullptr, 0);
        const HGDIOBJ old = SelectObject(dc, bmp);
        Draw(dc, r);
        GdiFlush();
        const DWORD size = DWORD(r.right * r.bottom * 4);
        const BITMAPFILEHEADER f{0x4D42, DWORD(sizeof(f) + sizeof(h) + size), 0, 0, DWORD(sizeof(f) + sizeof(h))};
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(&f), sizeof(f)).write(reinterpret_cast<const char*>(&h), sizeof(h));
        out.write(static_cast<const char*>(px), size);
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    static LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        switch (m) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            if (self) {
                PAINTSTRUCT ps;
                HDC win = BeginPaint(w, &ps);
                RECT r;
                GetClientRect(w, &r);
                self->Draw(win, r);
                EndPaint(w, &ps);
                return 0;
            }
            break;
        case WM_TIMER:
            InvalidateRect(w, nullptr, FALSE);
            // (the mods are ready while the question below is still open: it must not hold the game up)
            if (HWND q = GetLastActivePopup(w); self && self->stop && q != w)
                EndDialog(q, IDNO);
            return 0;
        case WM_CLOSE:
            if (MessageBoxW(w, L"Stop preparing the mods? The game will not start this time.", L"MUA3 Native",
                            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES &&
                self && !self->stop) {
                LOG_WARN("Mods", "stopped by the player while the mods were being prepared");
                TerminateProcess(GetCurrentProcess(), 0); // (the compiler ends with it: mods_exefs.cpp's job)
            }
            return 0;
        }
        return DefWindowProcW(w, m, wp, lp);
    }

    void Run() {
        dpi = int(GetDpiForSystem());
        const auto font = [&](int px, int weight) {
            return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        };
        title = font(22, FW_BOLD), text = font(15, FW_NORMAL);
        if (const wchar_t* file = _wgetenv(L"MUA3_MOD_NOTICE_TEST")) {
            Save(file);
            return Done();
        }
        WNDCLASSW wc{};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) /* the arrow */;
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1)); // (the game's icon, when the exe has one)
        wc.lpszClassName = L"MUA3ModNotice";
        RegisterClassW(&wc);
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT r{0, 0, S(460), S(184)};
        AdjustWindowRect(&r, style, FALSE);
        const int cx = r.right - r.left, cy = r.bottom - r.top;
        HWND w = CreateWindowExW(0, wc.lpszClassName, L"MUA3 Native", style, (GetSystemMetrics(SM_CXSCREEN) - cx) / 2,
                                 (GetSystemMetrics(SM_CYSCREEN) - cy) / 2, cx, cy, nullptr, nullptr, wc.hInstance, nullptr);
        if (w) {
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetTimer(w, 1, 33, nullptr);
            ShowWindow(w, SW_SHOWNORMAL);
            SetForegroundWindow(w);
        }
        while (!stop) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (w)
            DestroyWindow(w);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        Done();
    }
    void Done() {
        DeleteObject(title);
        DeleteObject(text);
    }
};

BuildNotice::BuildNotice(bool waiting) {
    // hidden test games show no window; MUA3_MOD_NOTICE_TEST=<file.bmp> writes what it would show
    if (std::getenv("MUA3_HEADLESS") && !std::getenv("MUA3_MOD_NOTICE_TEST"))
        return;
    impl_ = new Impl;
    impl_->waiting = waiting;
    impl_->thread = std::thread([i = impl_] { i->Run(); });
}
BuildNotice::~BuildNotice() {
    if (!impl_)
        return;
    impl_->stop = true;
    impl_->thread.join();
    delete impl_;
}

namespace {

struct LeftOutWindow {
    std::wstring text;
    int dpi = 96, height = 0;
    HFONT title = nullptr, body = nullptr;
    ULONGLONG t0 = GetTickCount64();
    bool done = false;
    static constexpr int kWidth = 520, kSeconds = 60;

    int S(int v) const { return MulDiv(v, dpi, 96); }
    RECT Button() const { return {S(24), height - S(54), S(204), height - S(18)}; }

    void Draw(HDC win, const RECT& r) {
        HDC dc = CreateCompatibleDC(win);
        HBITMAP bmp = CreateCompatibleBitmap(win, r.right, r.bottom);
        const HGDIOBJ old_bmp = SelectObject(dc, bmp), old_font = SelectObject(dc, title);
        const auto fill = [&](const RECT& q, COLORREF c) {
            HBRUSH b = CreateSolidBrush(c);
            FillRect(dc, &q, b);
            DeleteObject(b);
        };
        fill(r, RGB(16, 20, 32));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 221, 0));
        RECT q{S(24), S(18), r.right - S(24), S(52)};
        DrawTextW(dc, L"Some of your mods are not loaded", -1, &q, DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, body);
        SetTextColor(dc, RGB(230, 232, 240));
        q = {S(24), S(58), r.right - S(24), r.bottom - S(66)};
        DrawTextW(dc, text.c_str(), -1, &q, DT_WORDBREAK | DT_NOPREFIX);
        q = Button();
        fill(q, RGB(255, 221, 0));
        SetTextColor(dc, RGB(16, 20, 32));
        DrawTextW(dc, L"Start the game", -1, &q, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
        SetTextColor(dc, RGB(150, 158, 180));
        q = {q.right + S(16), q.top, r.right - S(24), q.bottom};
        const int left = std::max(0, kSeconds - int((GetTickCount64() - t0) / 1000));
        DrawTextW(dc, (L"Starts by itself in " + std::to_wstring(left) + L" s").c_str(), -1, &q,
                  DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        BitBlt(win, 0, 0, r.right, r.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old_font);
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    static LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<LeftOutWindow*>(GetWindowLongPtrW(w, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(w, m, wp, lp);
        const POINT at{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const RECT b = self->Button();
        switch (m) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(w, &ps);
            RECT r;
            GetClientRect(w, &r);
            self->Draw(dc, r);
            EndPaint(w, &ps);
            return 0;
        }
        case WM_TIMER:
            InvalidateRect(w, nullptr, FALSE);
            self->done |= GetTickCount64() - self->t0 >= ULONGLONG(kSeconds) * 1000;
            return 0;
        case WM_LBUTTONUP:
            self->done |= PtInRect(&b, at) != 0;
            return 0;
        case WM_KEYDOWN:
            self->done |= wp == VK_RETURN || wp == VK_SPACE || wp == VK_ESCAPE;
            return 0;
        case WM_CLOSE:
            self->done = true;
            return 0;
        }
        return DefWindowProcW(w, m, wp, lp);
    }

    void Save(const wchar_t* file) {
        BITMAPINFOHEADER h{sizeof(h), S(kWidth), height, 1, 32};
        void* px = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&h), DIB_RGB_COLORS, &px, nullptr, 0);
        const HGDIOBJ old = SelectObject(dc, bmp);
        Draw(dc, {0, 0, h.biWidth, h.biHeight});
        GdiFlush();
        const DWORD size = DWORD(h.biWidth * h.biHeight * 4);
        const BITMAPFILEHEADER f{0x4D42, DWORD(sizeof(f) + sizeof(h) + size), 0, 0, DWORD(sizeof(f) + sizeof(h))};
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(&f), sizeof(f)).write(reinterpret_cast<const char*>(&h), sizeof(h));
        out.write(static_cast<const char*>(px), size);
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    void Run(const wchar_t* file) {
        dpi = int(GetDpiForSystem());
        const auto font = [&](int px, int weight) {
            return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        };
        title = font(22, FW_BOLD), body = font(15, FW_NORMAL);
        HDC dc = CreateCompatibleDC(nullptr);
        const HGDIOBJ old = SelectObject(dc, body);
        RECT q{0, 0, S(kWidth - 48), 0};
        DrawTextW(dc, text.c_str(), -1, &q, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        SelectObject(dc, old);
        DeleteDC(dc);
        height = S(58) + q.bottom + S(70);
        if (file)
            Save(file);
        else
            Show();
        DeleteObject(title);
        DeleteObject(body);
    }

    void Show() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) /* the arrow */;
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"MUA3ModsLeftOut";
        RegisterClassW(&wc);
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
        RECT r{0, 0, S(kWidth), height};
        AdjustWindowRect(&r, style, FALSE);
        const int cx = r.right - r.left, cy = r.bottom - r.top;
        HWND w = CreateWindowExW(0, wc.lpszClassName, L"MUA3 Native", style, (GetSystemMetrics(SM_CXSCREEN) - cx) / 2,
                                 (GetSystemMetrics(SM_CYSCREEN) - cy) / 2, cx, cy, nullptr, nullptr, wc.hInstance, nullptr);
        if (w) {
            SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetTimer(w, 1, 250, nullptr);
            ShowWindow(w, SW_SHOWNORMAL);
            SetForegroundWindow(w);
            MSG msg;
            while (!done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            DestroyWindow(w);
        }
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }
};

} // namespace

void TellLeftOut(const std::vector<LeftOut>& groups, bool heroes, const std::string& told) {
    // hidden test games show no window and note nothing; MUA3_MOD_LEFTOUT_TEST=<file.bmp> writes what it would show
    const wchar_t* file = _wgetenv(L"MUA3_MOD_LEFTOUT_TEST");
    if (std::getenv("MUA3_HEADLESS") && !file)
        return;
    const fs::path note = fs::u8path(told);
    std::error_code ec;
    const size_t count = std::accumulate(groups.begin(), groups.end(), size_t(0), [](size_t n, const LeftOut& g) { return n + g.mods.size(); });
    if (!count) {
        fs::remove(note, ec);
        return;
    }
    std::string set;
    for (const LeftOut& g : groups) {
        if (g.mods.empty())
            continue;
        std::vector<std::string> sorted = g.mods;
        std::sort(sorted.begin(), sorted.end());
        set += std::to_string(int(g.why)) + "\n";
        for (const std::string& m : sorted)
            set += m + "\n";
    }
    {
        std::ifstream f(note, std::ios::binary);
        if (std::string(std::istreambuf_iterator<char>(f), {}) == set) {
            LOG_INFO("Mods", "the message about the mods that are not loaded was shown before");
            return;
        }
    }
    LeftOutWindow w;
    for (const LeftOut& g : groups) {
        if (g.mods.empty())
            continue;
        if (!w.text.empty())
            w.text += L"\n\n";
        const size_t shown = g.mods.size() > 7 ? 6 : g.mods.size();
        for (size_t i = 0; i < shown; i++) {
            std::wstring n = fs::u8path(g.mods[i]).wstring();
            if (n.size() > 52)
                n = n.substr(0, 50) + L"...";
            w.text += L"\u2022 " + n + L"\n";
        }
        if (shown < g.mods.size())
            w.text += L"\u2022 and " + std::to_wstring(g.mods.size() - shown) + L" more\n";
        w.text += L"\n";
        switch (g.why) {
        case NoCode::ToolsMissing:
            w.text += L"They need changes to the game's code, and that code must be built on this PC with Microsoft's C++ Build Tools. "
                      L"These are not installed (or were removed).\n\n"
                      L"To use the mods, run MUA3 Setup, choose \"Update or repair\" and install the C++ tools there. Keep them installed "
                      L"for as long as you use mods like these. Or turn these mods off on the MODS page.";
            break;
        case NoCode::SdkMissing:
            w.text += L"They need changes to the game's code, and that code must be built on this PC. The setup files needed for this are "
                      L"missing or from an older version.\n\n"
                      L"To use the mods, update the game with MUA3 Setup (\"Update or repair\"). Or turn these mods off on the "
                      L"MODS page.";
            break;
        case NoCode::Failed:
            w.text += L"They need changes to the game's code, and building that code on this PC failed. The reason is in mods\\mods.log.\n\n"
                      L"To use the mods, check the C++ tools with MUA3 Setup (\"Update or repair\"). Or turn these mods off on "
                      L"the MODS page.";
            break;
        case NoCode::SlotsOff:
            w.text += L"They use the Hero Select screen of Slot Expansion, which is turned off. Without it Hero Select would not open.\n\n"
                      L"On the MODS page, turn Slot Expansion on or turn these mods off.";
            break;
        case NoCode::SlotsNotThere:
            w.text += L"They use the Hero Select screen of Slot Expansion, which is not installed. Without it Hero Select would not "
                      L"open.\n\n"
                      L"Install Slot Expansion too, or turn these mods off on the MODS page.";
            break;
        }
    }
    if (heroes)
        w.text += L"\n\nNew characters are missing too. If a saved team has one of them, the game can freeze: better not play "
                  L"that save until the mods work again.";
    std::thread([&] { w.Run(file); }).join(); // (its own thread: this one's message queue is the game's)
    fs::create_directories(note.parent_path(), ec);
    std::ofstream(note, std::ios::binary) << set;
    LOG_INFO("Mods", "told the player that {} mod(s) are not loaded", count);
}

} // namespace hle::mods
