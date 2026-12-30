#include "HostInternal.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace tv::host_detail {
namespace {

constexpr wchar_t kOverlayClass[] = L"TailRemotePrivacyOverlay";
constexpr wchar_t kHostClass[] = L"TailRemotePrivacyHost";
constexpr UINT kMsgSet = WM_APP + 1;

std::mutex gMutex;
HWND gHostWindow = nullptr;
std::atomic<bool> gEnabled{false};

LRESULT CALLBACK overlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

BOOL CALLBACK enumMonitors(HMONITOR monitor, HDC, LPRECT, LPARAM) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi)) return TRUE;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kOverlayClass, L"", WS_POPUP,
        mi.rcMonitor.left, mi.rcMonitor.top,
        mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
        nullptr, nullptr, inst, nullptr);
    if (!hwnd) return TRUE;
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return TRUE;
}

LRESULT CALLBACK hostProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kMsgSet) {
        const bool enable = wp != 0;
        if (enable == gEnabled) return 1;
        if (enable) {
            EnumDisplayMonitors(nullptr, nullptr, enumMonitors, 0);
            if (!gEnabled) gEnabled = true;
        } else {
            EnumWindows([](HWND w, LPARAM) -> BOOL {
                wchar_t cls[64]{};
                if (GetClassNameW(w, cls, ARRAYSIZE(cls)) && wcscmp(cls, kOverlayClass) == 0) DestroyWindow(w);
                return TRUE;
            }, 0);
            gEnabled = false;
        }
        return 1;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND ensureHostWindow() {
    if (gHostWindow) return gHostWindow;
    std::atomic<HWND> created{nullptr};
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return nullptr;
    std::thread([&created, ready] {
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSW wc{};
        wc.lpfnWndProc = overlayProc;
        wc.hInstance = inst;
        wc.lpszClassName = kOverlayClass;
        wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 0));
        RegisterClassW(&wc);
        WNDCLASSW hc{};
        hc.lpfnWndProc = hostProc;
        hc.hInstance = inst;
        hc.lpszClassName = kHostClass;
        RegisterClassW(&hc);
        HWND host = CreateWindowExW(0, kHostClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
        created.store(host);
        SetEvent(ready);
        if (!host) return;
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }).detach();
    WaitForSingleObject(ready, 5000);
    CloseHandle(ready);
    gHostWindow = created.load();
    return gHostWindow;
}

bool setPrivacyLocked(bool enable) {
    HWND host = ensureHostWindow();
    if (!host) return false;
    return SendMessageW(host, kMsgSet, enable ? 1 : 0, 0) != 0;
}

} // namespace

bool setPrivacyEnabled(bool enabled) {
    std::lock_guard lock(gMutex);
    return setPrivacyLocked(enabled);
}

void registerPrivacyRoutes(http::Server& srv) {
    srv.Get("/api/privacy", [](const Req&, Res& res) {
        bool enabled = false;
        {
            std::lock_guard lock(gMutex);
            enabled = gEnabled;
        }
        auto doc = MutJsonDoc::object();
        doc.root().set("enabled", enabled);
        reply(res, doc);
    });
    srv.Post("/api/privacy", [](const Req& r, Res& res) {
        auto doc = parseBody(r.body);
        if (!doc || !doc.isObject() || !doc.root()["enabled"].isBool()) {
            return replyError(res, "Missing enabled flag", 400);
        }
        const bool enabled = doc.root().boolean("enabled", false);
        if (!setPrivacyEnabled(enabled)) return replyError(res, "Could not toggle privacy mode.", 500);
        auto out = MutJsonDoc::object();
        out.root().set("enabled", enabled);
        reply(res, out);
    });
}

} // namespace tv::host_detail
