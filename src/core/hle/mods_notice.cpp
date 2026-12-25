#include "core/hle/mods_notice.h"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <thread>

#include <windows.h>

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

} // namespace hle::mods
