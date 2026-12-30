// Fake cursor overlay: a small click-through window that shows where this copy's own mouse is.
//
// The desktop has one real cursor, which belongs to whoever sits at the keyboard and mouse of the PC. A copy with its
// own mouse gets a fake cursor instead (kbm_hook.cpp keeps the position). While the game wants a visible cursor
// (menus), this overlay draws an arrow at that position; while the game hides the cursor (mouse look) the overlay is
// hidden. The idea is ProtoInput's FakeCursor (MIT, see THIRD_PARTY.md); the window is a layered,
// transparent-to-input popup that runs on its own thread and is owned by the game's window. It is not topmost: an
// owned window stays right above its owner and below whatever is in front of the owner, so the arrow never hovers
// over another application (alt-tab to Discord) and goes away when the game window is minimised.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "kbm_internal.h"

namespace cl {
namespace {

constexpr int kSize = 32;
constexpr int kMaxSize = 256;
const wchar_t kClass[] = L"CouchlinkFakeCursor";
std::atomic<bool> g_started{false};
std::atomic<HANDLE> g_wake_event{nullptr};

// Arrow outline, hotspot at the first point.
const POINT kArrow[] = {{0, 0}, {0, 20}, {5, 15}, {9, 23}, {13, 21}, {9, 14}, {16, 14}};
constexpr int kArrowN = sizeof(kArrow) / sizeof(kArrow[0]);

bool Inside(double x, double y) {
    bool in = false;
    for (int i = 0, j = kArrowN - 1; i < kArrowN; j = i++) {
        double xi = kArrow[i].x, yi = kArrow[i].y, xj = kArrow[j].x, yj = kArrow[j].y;
        if (((yi > y) != (yj > y)) && (x < (xj - xi) * (y - yi) / (yj - yi) + xi)) in = !in;
    }
    return in;
}

double EdgeDistance(double x, double y) {
    double best = 1e9;
    for (int i = 0, j = kArrowN - 1; i < kArrowN; j = i++) {
        double ax = kArrow[j].x, ay = kArrow[j].y, bx = kArrow[i].x, by = kArrow[i].y;
        double dx = bx - ax, dy = by - ay;
        double t = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy);
        t = t < 0 ? 0 : (t > 1 ? 1 : t);
        double px = ax + t * dx - x, py = ay + t * dy - y;
        best = std::min(best, std::sqrt(px * px + py * py));
    }
    return best;
}

// White arrow with a black outline, premultiplied alpha, top-down BGRA.
void RenderArrow(uint32_t* px) {
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            int in = 0;
            for (int sy = 0; sy < 3; ++sy)
                for (int sx = 0; sx < 3; ++sx)
                    if (Inside(x + (sx + 0.5) / 3.0, y + (sy + 0.5) / 3.0)) ++in;
            double cx = x + 0.5, cy = y + 0.5;
            double d = EdgeDistance(cx, cy);
            uint32_t argb = 0;
            if (in > 0 && d > 0.9) {
                argb = 0xFFFFFFFFu;  // fill
            } else if (d <= 1.4 && (in > 0 || d <= 1.2)) {
                argb = 0xFF000000u;  // outline
            }
            px[y * kSize + x] = argb;
        }
    }
}

struct Overlay {
    HWND wnd = nullptr;
    HDC mem = nullptr;
    HBITMAP bmp = nullptr;
    uint32_t* bits = nullptr;
    int w = 0;
    int h = 0;
    int hot_x = 0;
    int hot_y = 0;
};

LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

bool EnsureBitmap(Overlay& o, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    if (o.bmp && o.w == w && o.h == h) return true;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        return false;
    }
    SelectObject(o.mem, bmp);
    if (o.bmp) DeleteObject(o.bmp);
    o.bmp = bmp;
    o.bits = static_cast<uint32_t*>(bits);
    o.w = w;
    o.h = h;
    return true;
}

bool RenderCursorShape(Overlay& o, HCURSOR shape) {
    if (shape) {
        ICONINFO ii = {};
        if (GetIconInfo(shape, &ii)) {
            int w = 0, h = 0;
            BITMAP bm = {};
            if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
                w = bm.bmWidth;
                h = std::abs(bm.bmHeight);
            } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
                w = bm.bmWidth;
                h = std::abs(bm.bmHeight) / 2;
            }
            if (w <= 0 || h <= 0) {
                w = GetSystemMetrics(SM_CXCURSOR);
                h = GetSystemMetrics(SM_CYCURSOR);
            }
            w = std::clamp(w, 1, kMaxSize);
            h = std::clamp(h, 1, kMaxSize);
            int hot_x = std::clamp(static_cast<int>(ii.xHotspot), 0, w - 1);
            int hot_y = std::clamp(static_cast<int>(ii.yHotspot), 0, h - 1);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);

            if (EnsureBitmap(o, w, h)) {
                const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
                std::memset(o.bits, 0, n * sizeof(uint32_t));
                if (DrawIconEx(o.mem, 0, 0, shape, w, h, 0, nullptr, DI_NORMAL)) {
                    GdiFlush();
                    bool has_alpha = false;
                    for (size_t i = 0; i < n; ++i) {
                        if ((o.bits[i] >> 24) != 0) {
                            has_alpha = true;
                            break;
                        }
                    }
                    if (has_alpha) {
                        // UpdateLayeredWindow requires premultiplied RGB <= alpha.
                        for (size_t i = 0; i < n; ++i) {
                            uint32_t p = o.bits[i];
                            uint32_t a = p >> 24;
                            uint32_t r = std::min((p >> 16) & 0xFFu, a);
                            uint32_t g = std::min((p >> 8) & 0xFFu, a);
                            uint32_t b = std::min(p & 0xFFu, a);
                            o.bits[i] = (a << 24) | (r << 16) | (g << 8) | b;
                        }
                    } else {
                        // Legacy masked or monochrome cursor: GDI leaves alpha 0, so recover opacity from DI_MASK.
                        std::vector<uint32_t> color(o.bits, o.bits + n);
                        std::fill(o.bits, o.bits + n, 0x00FFFFFFu);
                        if (!DrawIconEx(o.mem, 0, 0, shape, w, h, 0, nullptr, DI_MASK)) {
                            // Cursor may have been destroyed between passes; fall back to arrow below.
                            goto fallback;
                        }
                        GdiFlush();
                        for (size_t i = 0; i < n; ++i) {
                            bool opaque = (o.bits[i] & 0x00FFFFFFu) == 0 || (color[i] & 0x00FFFFFFu) != 0;
                            o.bits[i] = opaque ? (0xFF000000u | (color[i] & 0x00FFFFFFu)) : 0u;
                        }
                    }
                    o.hot_x = hot_x;
                    o.hot_y = hot_y;
                    return true;
                }
            }
        }
    }
fallback:
    if (!EnsureBitmap(o, kSize, kSize)) return false;
    RenderArrow(o.bits);
    o.hot_x = 0;
    o.hot_y = 0;
    return true;
}

bool CreateOverlay(Overlay& o) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    RegisterClassW(&wc);
    o.wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kClass,
                            L"couchlink fake cursor", WS_POPUP, 0, 0, kSize, kSize, nullptr, nullptr, wc.hInstance, nullptr);
    if (!o.wnd) return false;
    HDC screen = GetDC(nullptr);
    o.mem = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (!o.mem) {
        DestroyWindow(o.wnd);
        o.wnd = nullptr;
        return false;
    }
    if (!RenderCursorShape(o, nullptr)) {
        DeleteDC(o.mem);
        o.mem = nullptr;
        DestroyWindow(o.wnd);
        o.wnd = nullptr;
        return false;
    }
    return true;
}

// Makes `game` the overlay's owner, matches its topmost state, and puts the overlay directly above it in the z-order
// (a window in front of the game stays in front of the cursor).
void FollowOwner(HWND overlay, HWND game, bool topmost) {
    SetWindowLongPtrW(overlay, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(game));
    bool cur_top = (GetWindowLongPtrW(overlay, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    if (cur_top != topmost) {
        SetWindowPos(overlay, topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    HWND above = GetWindow(game, GW_HWNDPREV);
    if (above == overlay) return;
    SetWindowPos(overlay, above ? above : (topmost ? HWND_TOPMOST : HWND_TOP), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

DWORD WINAPI OverlayThread(LPVOID) {
    Overlay o;
    if (!CreateOverlay(o)) {
        Note("fake cursor: cannot create the overlay window");
        return 1;
    }
    bool shown = false;
    HWND owner = nullptr;
    bool owner_topmost = false;
    HCURSOR last_shape = nullptr;
    uint64_t last_gen = 0;
    bool shape_ready = false;
    POINT last = {-32768, -32768};
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        KbmCursorView v = KbmCursor();
        bool want = v.visible && v.window && IsWindowVisible(v.window) && !IsIconic(v.window);
        if (want) {
            bool topmost = (GetWindowLongPtrW(v.window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            if (v.window != owner || topmost != owner_topmost) {
                owner = v.window;
                owner_topmost = topmost;
                FollowOwner(o.wnd, owner, owner_topmost);
            }
            bool shape_changed = !shape_ready || v.shape != last_shape || v.shape_gen != last_gen;
            if (shape_changed && RenderCursorShape(o, v.shape)) {
                last_shape = v.shape;
                last_gen = v.shape_gen;
                shape_ready = true;
            }
            POINT pos = {v.screen.x - o.hot_x, v.screen.y - o.hot_y};
            if (!shown || shape_changed || pos.x != last.x || pos.y != last.y) {
                POINT src = {0, 0};
                SIZE size = {o.w, o.h};
                BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                UpdateLayeredWindow(o.wnd, nullptr, &pos, &size, o.mem, &src, 0, &bf, ULW_ALPHA);
                last = pos;
            }
            if (!shown) {
                ShowWindow(o.wnd, SW_SHOWNOACTIVATE);
                FollowOwner(o.wnd, owner, owner_topmost);
                shown = true;
            }
        } else if (shown) {
            ShowWindow(o.wnd, SW_HIDE);
            shown = false;
        }
        HANDLE ev = g_wake_event.load(std::memory_order_acquire);
        if (ev) {
            MsgWaitForMultipleObjects(1, &ev, FALSE, 16, QS_ALLINPUT);
        } else {
            Sleep(8);
        }
    }
}

}  // namespace

void StartFakeCursor() {
    if (g_started.exchange(true)) return;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev) g_wake_event.store(ev, std::memory_order_release);
    HANDLE t = CreateThread(nullptr, 0, OverlayThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

void WakeFakeCursor() {
    HANDLE ev = g_wake_event.load(std::memory_order_acquire);
    if (ev) SetEvent(ev);
}

}  // namespace cl
