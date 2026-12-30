#include "HostInternal.h"
#include "transfer/TransferInternal.h"
#include <windows.h>
#include <mutex>
#include <thread>
#include <vector>

namespace tv::host_detail {
namespace {

constexpr wchar_t kOverlayClass[] = L"TailRemotePrivacyOverlay";
std::mutex gMutex;
HANDLE gProc = nullptr;
bool gEnabled = false;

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

bool launchOverlayProcess(bool systemToken) {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe)) == 0) return false;
    const std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --privacy-overlay " +
                             std::to_wstring(GetCurrentProcessId());
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    BOOL ok = FALSE;
    HANDLE token = nullptr;
    if (systemToken) {
        token = transfer_detail::querySessionUserToken();
        if (!token) return false;
        si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
        ok = CreateProcessAsUserW(token, exe, cmdbuf.data(), nullptr, nullptr, FALSE,
                                  CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
        CloseHandle(token);
    } else {
        ok = CreateProcessW(exe, cmdbuf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    }
    if (!ok) return false;
    CloseHandle(pi.hThread);
    gProc = pi.hProcess;
    return true;
}

bool setPrivacyLocked(bool enable) {
    if (enable == gEnabled) return true;
    if (enable) {
        bool isSystem = false;
        transfer_detail::isLocalSystemProcess(isSystem);
        if (!launchOverlayProcess(isSystem)) return false;
        gEnabled = true;
        return true;
    }
    if (gProc) {
        TerminateProcess(gProc, 0);
        WaitForSingleObject(gProc, 2000);
        CloseHandle(gProc);
        gProc = nullptr;
    }
    gEnabled = false;
    return true;
}

} // namespace

void runPrivacyOverlayProcess(DWORD parentPid) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = overlayProc;
    wc.hInstance = inst;
    wc.lpszClassName = kOverlayClass;
    wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 0));
    RegisterClassW(&wc);
    EnumDisplayMonitors(nullptr, nullptr, enumMonitors, 0);
    const DWORD mainThread = GetCurrentThreadId();
    if (HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parentPid)) {
        std::thread([parent, mainThread] {
            WaitForSingleObject(parent, INFINITE);
            CloseHandle(parent);
            PostThreadMessageW(mainThread, WM_QUIT, 0, 0);
        }).detach();
    }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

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
