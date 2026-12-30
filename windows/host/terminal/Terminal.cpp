#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <userenv.h>
#include "Terminal.h"
#include "transfer/TransferInternal.h"
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE ProcThreadAttributeValue(22, FALSE, TRUE, FALSE)
#endif

namespace tv::terminal {
namespace {

constexpr size_t kMaxBufferBytes = 256 * 1024;

struct Session {
    std::string id;
    HPCON hpc = nullptr;
    std::mutex hpcMutex;
    HANDLE proc = nullptr;
    HANDLE inputWrite = nullptr;
    std::thread reader;
    std::mutex inputMutex;
    std::mutex outputMutex;
    std::string buffer;
    uint64_t base = 0;
    uint64_t end = 0;
    bool exited = false;
    int exitCode = 0;
    uint64_t exitedAt = 0;
    std::atomic<bool> closing{false};
};

std::mutex gMutex;
std::map<std::string, std::shared_ptr<Session>> gSessions;
unsigned gSeq = 0;

void fail(std::string* err, int* httpStatus, int status, const char* msg) {
    if (httpStatus) *httpStatus = status;
    if (err) *err = msg;
}

void appendOutput(Session& s, const char* data, size_t len) {
    std::lock_guard lock(s.outputMutex);
    s.buffer.append(data, len);
    s.end += len;
    if (s.buffer.size() > kMaxBufferBytes) {
        const size_t drop = s.buffer.size() - kMaxBufferBytes;
        s.buffer.erase(0, drop);
        s.base += drop;
    }
}

void destroySession(const std::shared_ptr<Session>& s) {
    if (!s) return;
    s->closing.store(true);
    {
        std::lock_guard lock(s->inputMutex);
        if (s->inputWrite) {
            CloseHandle(s->inputWrite);
            s->inputWrite = nullptr;
        }
    }
    bool alreadyExited = false;
    {
        std::lock_guard lock(s->outputMutex);
        alreadyExited = s->exited;
    }
    if (!alreadyExited && s->proc) TerminateProcess(s->proc, 0);
    {
        std::lock_guard lock(s->hpcMutex);
        if (s->hpc) {
            ClosePseudoConsole(s->hpc);
            s->hpc = nullptr;
        }
    }
    if (s->reader.joinable()) s->reader.join();
    if (s->proc) {
        CloseHandle(s->proc);
        s->proc = nullptr;
    }
}

std::string makeId() {
    GUID g{};
    if (SUCCEEDED(CoCreateGuid(&g))) {
        wchar_t buf[40]{};
        StringFromGUID2(g, buf, 40);
        std::string out;
        for (auto c : std::wstring_view(buf).substr(1, 36)) {
            if (c != L'-') out.push_back(static_cast<char>(c));
        }
        return out;
    }
    std::lock_guard lock(gMutex);
    return "term-" + std::to_string(GetTickCount64()) + "-" + std::to_string(++gSeq);
}

} // namespace

bool createSession(int cols, int rows, std::string& outId, std::string* err, int* httpStatus) {
    if (cols < 20 || cols > 400) cols = 80;
    if (rows < 5 || rows > 200) rows = 24;

    std::vector<std::shared_ptr<Session>> expired;
    {
        std::lock_guard lock(gMutex);
        const uint64_t now = GetTickCount64();
        for (auto it = gSessions.begin(); it != gSessions.end();) {
            bool prune = false;
            {
                std::lock_guard olock(it->second->outputMutex);
                prune = it->second->exited && now - it->second->exitedAt > 120000;
            }
            if (prune) {
                expired.push_back(it->second);
                it = gSessions.erase(it);
            } else {
                ++it;
            }
        }
        if (gSessions.size() >= 8) {
            fail(err, httpStatus, 429, "Too many terminal sessions.");
            return false;
        }
    }
    for (const auto& s : expired) destroySession(s);

    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    auto closePair = [&] {
        if (inRead) CloseHandle(inRead);
        if (inWrite) CloseHandle(inWrite);
        if (outRead) CloseHandle(outRead);
        if (outWrite) CloseHandle(outWrite);
    };
    if (!CreatePipe(&inRead, &inWrite, nullptr, 0) || !CreatePipe(&outRead, &outWrite, nullptr, 0)) {
        closePair();
        fail(err, httpStatus, 500, "Could not create terminal pipes.");
        return false;
    }

    HPCON hpc = nullptr;
    const HRESULT hr = CreatePseudoConsole(COORD{static_cast<SHORT>(cols), static_cast<SHORT>(rows)}, inRead, outWrite, 0, &hpc);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    inRead = nullptr;
    outWrite = nullptr;
    if (FAILED(hr) || !hpc) {
        if (inWrite) CloseHandle(inWrite);
        if (outRead) CloseHandle(outRead);
        fail(err, httpStatus, 500, "Could not create a pseudo console.");
        return false;
    }

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<BYTE> attrBuf(attrSize);
    auto* attrList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    const bool attrInitialized = attrSize > 0 && InitializeProcThreadAttributeList(attrList, 1, 0, &attrSize);
    if (!attrInitialized ||
        !UpdateProcThreadAttribute(attrList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr)) {
        if (attrInitialized) DeleteProcThreadAttributeList(attrList);
        ClosePseudoConsole(hpc);
        if (inWrite) CloseHandle(inWrite);
        if (outRead) CloseHandle(outRead);
        fail(err, httpStatus, 500, "Could not attach the pseudo console.");
        return false;
    }

    wchar_t sysRoot[MAX_PATH]{};
    GetEnvironmentVariableW(L"SystemRoot", sysRoot, ARRAYSIZE(sysRoot));
    std::wstring shell = std::wstring(sysRoot) + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (GetFileAttributesW(shell.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wchar_t comspec[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"ComSpec", comspec, ARRAYSIZE(comspec)) > 0) shell = comspec;
    }
    std::wstring cmdLine = L"\"" + shell + L"\" -NoLogo";
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');
    wchar_t profile[MAX_PATH]{};
    std::wstring cwd;
    if (GetEnvironmentVariableW(L"USERPROFILE", profile, ARRAYSIZE(profile)) > 0) cwd = profile;

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attrList;
    PROCESS_INFORMATION pi{};
    BOOL started = FALSE;
    bool isSystem = false;
    transfer_detail::isLocalSystemProcess(isSystem);
    if (isSystem) {
        HANDLE token = transfer_detail::querySessionUserToken();
        if (token) {
            LPVOID envBlock = nullptr;
            std::wstring userCwd;
            PWSTR profile = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, token, &profile)) && profile) {
                userCwd.assign(profile);
                CoTaskMemFree(profile);
            }
            if (CreateEnvironmentBlock(&envBlock, token, FALSE)) {
                si.StartupInfo.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
                started = CreateProcessAsUserW(token, nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                                               EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, envBlock,
                                               userCwd.empty() ? nullptr : userCwd.c_str(), &si.StartupInfo, &pi);
                DestroyEnvironmentBlock(envBlock);
            }
            CloseHandle(token);
        }
    } else {
        started = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                                 EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, nullptr,
                                 cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
    }
    DeleteProcThreadAttributeList(attrList);
    if (!started) {
        ClosePseudoConsole(hpc);
        if (inWrite) CloseHandle(inWrite);
        if (outRead) CloseHandle(outRead);
        fail(err, httpStatus, 500, "Could not start the shell process.");
        return false;
    }
    CloseHandle(pi.hThread);

    auto session = std::make_shared<Session>();
    session->id = makeId();
    session->hpc = hpc;
    session->proc = pi.hProcess;
    session->inputWrite = inWrite;
    outId = session->id;

    auto self = session;
    session->reader = std::thread([self, outRead] {
        char buf[4096];
        for (;;) {
            DWORD got = 0;
            const BOOL ok = ReadFile(outRead, buf, sizeof(buf), &got, nullptr);
            if (!ok || got == 0) break;
            appendOutput(*self, buf, got);
        }
        CloseHandle(outRead);
        std::lock_guard lock(self->outputMutex);
        DWORD code = 0;
        if (self->proc && GetExitCodeProcess(self->proc, &code)) self->exitCode = static_cast<int>(code);
        self->exited = true;
        self->exitedAt = GetTickCount64();
    });

    {
        std::lock_guard lock(gMutex);
        gSessions[session->id] = session;
    }
    return true;
}

bool writeInput(const std::string& id, const std::string& data, std::string* err, int* httpStatus) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard lock(gMutex);
        auto it = gSessions.find(id);
        if (it == gSessions.end()) {
            fail(err, httpStatus, 404, "Terminal session not found.");
            return false;
        }
        s = it->second;
    }
    if (data.empty()) return true;
    std::lock_guard lock(s->inputMutex);
    if (!s->inputWrite) {
        fail(err, httpStatus, 409, "Terminal session has ended.");
        return false;
    }
    size_t off = 0;
    while (off < data.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - off, 8192));
        if (!WriteFile(s->inputWrite, data.data() + off, chunk, &written, nullptr) || written == 0) {
            fail(err, httpStatus, 409, "Terminal session has ended.");
            return false;
        }
        off += written;
    }
    return true;
}

bool resizeSession(const std::string& id, int cols, int rows, std::string* err, int* httpStatus) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard lock(gMutex);
        auto it = gSessions.find(id);
        if (it == gSessions.end()) {
            fail(err, httpStatus, 404, "Terminal session not found.");
            return false;
        }
        s = it->second;
    }
    if (cols < 20 || cols > 400 || rows < 5 || rows > 200) {
        fail(err, httpStatus, 400, "Invalid terminal size.");
        return false;
    }
    std::lock_guard lock(s->hpcMutex);
    if (s->closing.load() || !s->hpc) {
        fail(err, httpStatus, 409, "Terminal session has ended.");
        return false;
    }
    if (FAILED(ResizePseudoConsole(s->hpc, COORD{static_cast<SHORT>(cols), static_cast<SHORT>(rows)}))) {
        fail(err, httpStatus, 500, "Could not resize terminal.");
        return false;
    }
    return true;
}

bool readOutput(const std::string& id, uint64_t after, OutputChunk& out, std::string* err, int* httpStatus) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard lock(gMutex);
        auto it = gSessions.find(id);
        if (it == gSessions.end()) {
            fail(err, httpStatus, 404, "Terminal session not found.");
            return false;
        }
        s = it->second;
    }
    std::lock_guard lock(s->outputMutex);
    if (after < s->base) {
        out.dropped = true;
        after = s->base;
    }
    if (after > s->end) after = s->end;
    out.data = s->buffer.substr(static_cast<size_t>(after - s->base));
    out.next = s->end;
    out.exited = s->exited;
    out.exitCode = s->exitCode;
    return true;
}

bool closeSession(const std::string& id) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard lock(gMutex);
        auto it = gSessions.find(id);
        if (it == gSessions.end()) return false;
        s = it->second;
        gSessions.erase(it);
    }
    destroySession(s);
    return true;
}

} // namespace tv::terminal
