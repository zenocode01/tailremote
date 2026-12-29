#include "HostInternal.h"
#include <windows.h>
#include <mutex>
#include <vector>

namespace tv::host_detail {
namespace {

constexpr wchar_t kClass[] = L"TailRemotePrivacyOverlay";
std::mutex gMutex;
std::vector<HWND> gWindows;
bool gEnabled = false;
bool gClassRegistered = false;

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
        kClass, L"", WS_POPUP,
        mi.rcMonitor.left, mi.rcMonitor.top,
        mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
        nullptr, nullptr, inst, nullptr);
    if (!hwnd) return TRUE;
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    gWindows.push_back(hwnd);
    return TRUE;
}

bool setPrivacyLocked(bool enabled) {
    if (enabled == gEnabled) return true;
    if (enabled) {
        if (!gClassRegistered) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = overlayProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kClass;
            wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 0));
            if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
            gClassRegistered = true;
        }
        gWindows.clear();
        EnumDisplayMonitors(nullptr, nullptr, enumMonitors, 0);
        gEnabled = true;
        return true;
    }
    for (HWND hwnd : gWindows) {
        if (hwnd) DestroyWindow(hwnd);
    }
    gWindows.clear();
    gEnabled = false;
    return true;
}

} // namespace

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
        bool ok = false;
        {
            std::lock_guard lock(gMutex);
            ok = setPrivacyLocked(enabled);
        }
        if (!ok) return replyError(res, "Could not toggle privacy mode.", 500);
        auto out = MutJsonDoc::object();
        out.root().set("enabled", enabled);
        reply(res, out);
    });
}

} // namespace tv::host_detail
