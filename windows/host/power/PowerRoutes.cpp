#include "HostInternal.h"
#include "transfer/TransferInternal.h"
#include <windows.h>
#include <powrprof.h>
#include <algorithm>
#include <cctype>
#include <string>
#include <thread>
#include <vector>

namespace tv::host_detail {
namespace {

bool enableShutdownPrivilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    LUID luid{};
    if (!LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &luid)) {
        CloseHandle(token);
        return false;
    }
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Luid = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    const DWORD err = GetLastError();
    CloseHandle(token);
    return ok && err == ERROR_SUCCESS;
}

bool lockDesktop() {
    bool isSystem = false;
    transfer_detail::isLocalSystemProcess(isSystem);
    if (!isSystem) return LockWorkStation() != FALSE;
    HANDLE token = transfer_detail::querySessionUserToken();
    if (!token) return false;
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    const std::wstring exe = std::wstring(sysDir) + L"\\rundll32.exe";
    std::wstring cmd = L"\"" + exe + L"\" user32.dll,LockWorkStation";
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(token, exe.c_str(), buf.data(), nullptr, nullptr, FALSE,
                                         CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
    CloseHandle(token);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

} // namespace

void registerPowerRoutes(http::Server& srv) {
    srv.Post("/api/power", [](const Req& r, Res& res) {
        auto doc = parseBody(r.body);
        if (!doc || !doc.isObject()) return replyError(res, "Invalid JSON body", 400);
        std::string action = doc.root().str("action");
        for (auto& c : action) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (action == "lock") {
            if (!lockDesktop()) return replyError(res, "Could not lock the desktop.", 500);
            replyEmpty(res);
            return;
        }
        if (action == "sleep" || action == "shutdown" || action == "restart") {
            if (!enableShutdownPrivilege()) return replyError(res, "Could not enable shutdown privilege.", 500);
        }
        if (action == "sleep") {
            std::thread([] {
                Sleep(500);
                SetSuspendState(FALSE, FALSE, FALSE);
            }).detach();
            replyEmpty(res);
            return;
        }
        if (action == "shutdown" || action == "restart") {
            const bool restart = action == "restart";
            std::thread([restart] {
                Sleep(800);
                ExitWindowsEx(restart ? EWX_REBOOT : EWX_POWEROFF,
                              SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED);
            }).detach();
            replyEmpty(res);
            return;
        }
        replyError(res, "Unknown power action", 400);
    });
}

} // namespace tv::host_detail
