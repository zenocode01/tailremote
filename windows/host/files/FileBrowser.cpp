#include "FileBrowser.h"
#include "I18n.h"
#include "WinFs.h"
#include "transfer/TransferInternal.h"
#include "transfer/TransferPath.h"
#include <objbase.h>
#include <shlobj.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <ctime>
#include <functional>
#include <unordered_set>

namespace tv::files {
namespace {

bool fail(std::string* err, int* httpStatus, int status, const char* msg) {
    if (httpStatus) *httpStatus = status;
    if (err) *err = msg;
    return false;
}

bool failWin(std::string* err, int* httpStatus, DWORD winErr, const char* fallback) {
    int status = 500;
    const char* msg = fallback;
    switch (winErr) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
            status = 404;
            msg = "The item was not found.";
            break;
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            status = 403;
            msg = "Access is denied.";
            break;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
            status = 409;
            msg = "A file or folder with that name already exists.";
            break;
        case ERROR_DIR_NOT_EMPTY:
            status = 409;
            msg = "The folder is not empty.";
            break;
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:
        case ERROR_DIRECTORY:
        case ERROR_INVALID_PARAMETER:
            status = 400;
            msg = "Invalid path.";
            break;
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            status = 409;
            msg = "The item is in use by another program.";
            break;
        default:
            break;
    }
    return fail(err, httpStatus, status, msg);
}

bool isLocalDriveRoot(wchar_t letter, std::string* kindOut = nullptr) {
    wchar_t root[4] = {letter, L':', L'\\', 0};
    const UINT type = GetDriveTypeW(root);
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) return false;
    if (kindOut) *kindOut = type == DRIVE_FIXED ? "fixed" : "removable";
    return true;
}

bool profileDirectory(std::wstring& out) {
    PWSTR p = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p);
    if (FAILED(hr) || !p) return false;
    out.assign(p);
    CoTaskMemFree(p);
    return true;
}

int64_t fileTimeToUnixMs(FILETIME ft) {
    const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    if (t < kEpochDiff100ns) return 0;
    return static_cast<int64_t>((t - kEpochDiff100ns) / 10000ULL);
}

bool validateNewName(const std::string& utf8Name, std::wstring& outWide, std::string* err, int* httpStatus) {
    if (utf8Name.empty() || utf8Name.size() > 720) return fail(err, httpStatus, 400, "Invalid name.");
    const std::wstring wide = i18n::toWide(utf8Name);
    if (wide.empty() || !transfer_path::isValidWindowsSegment(utf8Name)) {
        return fail(err, httpStatus, 400, "Invalid name.");
    }
    for (wchar_t c : wide) {
        if ((c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069) || c == 0x200E || c == 0x200F) {
            return fail(err, httpStatus, 400, "Invalid name.");
        }
    }
    outWide = wide;
    return true;
}

bool dedupeAndCheckOverlap(const std::vector<std::wstring>& paths, std::string* err, int* httpStatus) {
    std::vector<std::wstring> lower;
    lower.reserve(paths.size());
    for (const auto& p : paths) {
        std::wstring l = p;
        for (auto& c : l) c = static_cast<wchar_t>(std::towlower(c));
        lower.push_back(std::move(l));
    }
    for (size_t i = 0; i < lower.size(); ++i) {
        for (size_t j = 0; j < lower.size(); ++j) {
            if (i == j) continue;
            const auto& a = lower[i];
            const auto& b = lower[j];
            if (a.size() >= b.size() && a.compare(0, b.size(), b) == 0) {
                if (a.size() == b.size()) continue; // duplicate handled by caller
                if (b.back() == L'\\' || a[b.size()] == L'\\') {
                    return fail(err, httpStatus, 400, "Overlapping items are not allowed.");
                }
            }
        }
    }
    return true;
}

} // namespace

bool normalizeLocalPath(const std::string& utf8Path, std::wstring& outPath, std::string* err) {
    if (utf8Path.empty() || utf8Path.size() > kMaxPathBytes) {
        if (err) *err = "Invalid path.";
        return false;
    }
    for (unsigned char c : utf8Path) {
        if (c < 0x20 || c == 0x7F) {
            if (err) *err = "Invalid path.";
            return false;
        }
    }
    const std::wstring wide = i18n::toWide(utf8Path);
    if (wide.size() < 3 || wide.size() > 1024 || !fs::isDriveLetter(wide[0]) || wide[1] != L':' ||
        !fs::isSep(wide[2])) {
        if (err) *err = "Invalid path.";
        return false;
    }
    for (size_t i = 3; i < wide.size(); ++i) {
        if (wide[i] == L':') { // Reject alternate data streams and drive-relative segments.
            if (err) *err = "Invalid path.";
            return false;
        }
    }
    std::vector<std::wstring> segments;
    size_t pos = 2;
    while (pos < wide.size()) {
        while (pos < wide.size() && fs::isSep(wide[pos])) ++pos;
        if (pos >= wide.size()) break;
        const size_t start = pos;
        while (pos < wide.size() && !fs::isSep(wide[pos])) ++pos;
        std::wstring_view seg = std::wstring_view(wide).substr(start, pos - start);
        if (seg == L"." || seg == L"..") {
            if (err) *err = "Invalid path.";
            return false;
        }
        for (wchar_t c : seg) {
            if (c < 0x20 || c == L'<' || c == L'>' || c == L'"' || c == L'|' || c == L'?' || c == L'*') {
                if (err) *err = "Invalid path.";
                return false;
            }
        }
        segments.emplace_back(seg);
    }
    wchar_t letter = wide[0];
    if (letter >= L'a' && letter <= L'z') letter = static_cast<wchar_t>(letter - L'a' + L'A');
    if (!isLocalDriveRoot(letter)) {
        if (err) *err = "Only local drives are available.";
        return false;
    }
    std::wstring norm;
    norm.push_back(letter);
    norm.push_back(L':');
    norm.push_back(L'\\');
    for (size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) norm.push_back(L'\\');
        norm.append(segments[i]);
    }
    outPath = std::move(norm);
    return true;
}

Roots listRoots(std::string* err) {
    Roots out;
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        if (err) *err = imp.error.empty() ? "The active user session is unavailable." : imp.error;
        return out;
    }
    wchar_t drives[512]{};
    const DWORD n = GetLogicalDriveStringsW(ARRAYSIZE(drives), drives);
    if (n > 0 && n < ARRAYSIZE(drives)) {
        for (const wchar_t* p = drives; *p; p += wcslen(p) + 1) {
            if (wcslen(p) < 3) continue;
            const wchar_t letter = p[0];
            std::string kind;
            if (!isLocalDriveRoot(letter, &kind)) continue;
            Root r;
            r.name.push_back(static_cast<char>(letter));
            r.name += ":";
            r.path.push_back(static_cast<char>(letter));
            r.path += ":\\";
            r.kind = kind;
            wchar_t label[MAX_PATH + 1]{};
            if (GetVolumeInformationW(p, label, ARRAYSIZE(label), nullptr, nullptr, nullptr, nullptr, 0)) {
                r.label = i18n::toUtf8(label);
            }
            out.drives.push_back(std::move(r));
        }
    }
    std::wstring home;
    if (profileDirectory(home)) out.home = i18n::toUtf8(home);
    return out;
}

bool listDirectory(const std::string& utf8Path, Listing& out, std::string* err, int* httpStatus) {
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    std::wstring requested;
    if (utf8Path.empty()) {
        if (!profileDirectory(requested)) return fail(err, httpStatus, 404, "The home folder was not found.");
    } else {
        std::string pathErr;
        if (!normalizeLocalPath(utf8Path, requested, &pathErr)) {
            return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
        }
    }
    const DWORD attrs = GetFileAttributesW(requested.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return failWin(err, httpStatus, GetLastError(), "Could not open the folder.");
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return fail(err, httpStatus, 400, "Not a folder.");
    }

    struct SortEntry {
        Entry entry;
        std::wstring wideName;
    };
    std::vector<SortEntry> collected;
    std::wstring pattern = fs::join(requested, L"*");
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        return failWin(err, httpStatus, GetLastError(), "Could not open the folder.");
    }
    bool truncated = false;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (collected.size() >= kMaxListEntries) {
            truncated = true;
            break;
        }
        SortEntry item;
        item.wideName = fd.cFileName;
        item.entry.name = i18n::toUtf8(item.wideName);
        item.entry.path = i18n::toUtf8(fs::join(requested, item.wideName));
        item.entry.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        item.entry.hidden = (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
        item.entry.link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        item.entry.size = item.entry.dir ? 0 : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
        item.entry.mtime = fileTimeToUnixMs(fd.ftLastWriteTime);
        collected.push_back(std::move(item));
    } while (FindNextFileW(find, &fd));
    const DWORD enumErr = truncated ? ERROR_NO_MORE_FILES : GetLastError();
    FindClose(find);
    if (enumErr != ERROR_NO_MORE_FILES) {
        return failWin(err, httpStatus, enumErr, "Could not read the folder.");
    }

    std::sort(collected.begin(), collected.end(), [](const SortEntry& a, const SortEntry& b) {
        if (a.entry.dir != b.entry.dir) return a.entry.dir;
        const int c = CompareStringOrdinal(a.wideName.c_str(), static_cast<int>(a.wideName.size()),
                                           b.wideName.c_str(), static_cast<int>(b.wideName.size()), TRUE);
        if (c == CSTR_LESS_THAN) return true;
        if (c == CSTR_GREATER_THAN) return false;
        if (c == 0) return a.wideName < b.wideName;
        const int c2 = CompareStringOrdinal(a.wideName.c_str(), static_cast<int>(a.wideName.size()),
                                            b.wideName.c_str(), static_cast<int>(b.wideName.size()), FALSE);
        if (c2 == CSTR_LESS_THAN) return true;
        if (c2 == CSTR_GREATER_THAN) return false;
        return a.wideName < b.wideName;
    });

    out = Listing{};
    out.path = i18n::toUtf8(requested);
    out.truncated = truncated;
    if (!fs::isRootPath(requested)) {
        out.parent = i18n::toUtf8(fs::parentPath(requested));
    }
    out.entries.reserve(collected.size());
    for (auto& s : collected) out.entries.push_back(std::move(s.entry));
    return true;
}

bool makeDirectory(const std::string& utf8Dir, const std::string& utf8Name, std::string& outPath,
                   std::string* err, int* httpStatus) {
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    std::wstring dirWide;
    std::string pathErr;
    if (!normalizeLocalPath(utf8Dir, dirWide, &pathErr)) {
        return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid folder." : pathErr.c_str());
    }
    if (!fs::isDirectory(dirWide)) return fail(err, httpStatus, 404, "The folder was not found.");
    std::wstring nameWide;
    if (!validateNewName(utf8Name, nameWide, err, httpStatus)) return false;
    if (fs::isReparsePoint(dirWide)) return fail(err, httpStatus, 400, "Invalid folder.");

    const std::wstring target = fs::join(dirWide, nameWide);
    if (!CreateDirectoryW(target.c_str(), nullptr)) {
        return failWin(err, httpStatus, GetLastError(), "Could not create the folder.");
    }
    outPath = i18n::toUtf8(target);
    return true;
}

bool renameEntry(const std::string& utf8Path, const std::string& utf8NewName, std::string& outPath,
                 std::string* err, int* httpStatus) {
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    std::wstring src;
    std::string pathErr;
    if (!normalizeLocalPath(utf8Path, src, &pathErr)) {
        return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
    }
    if (fs::isRootPath(src)) return fail(err, httpStatus, 400, "Drive roots cannot be renamed.");
    std::wstring nameWide;
    if (!validateNewName(utf8NewName, nameWide, err, httpStatus)) return false;

    const DWORD attrs = GetFileAttributesW(src.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return failWin(err, httpStatus, GetLastError(), "The item was not found.");
    }
    const std::wstring dst = fs::join(fs::parentPath(src), nameWide);
    if (_wcsicmp(src.c_str(), dst.c_str()) == 0) {
        outPath = i18n::toUtf8(src);
        return true;
    }
    if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return fail(err, httpStatus, 409, "A file or folder with that name already exists.");
    }
    if (!MoveFileExW(src.c_str(), dst.c_str(), 0)) {
        const DWORD winErr = GetLastError();
        if (winErr == ERROR_ALREADY_EXISTS || winErr == ERROR_FILE_EXISTS) {
            return fail(err, httpStatus, 409, "A file or folder with that name already exists.");
        }
        return failWin(err, httpStatus, winErr, "Could not rename the item.");
    }
    outPath = i18n::toUtf8(dst);
    return true;
}

bool deleteEntries(const std::vector<std::string>& utf8Paths, bool permanent, size_t& deletedCount,
                   std::string* err, int* httpStatus) {
    deletedCount = 0;
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    if (utf8Paths.empty()) return fail(err, httpStatus, 400, "No items selected.");
    if (utf8Paths.size() > kMaxSelectionEntries) return fail(err, httpStatus, 400, "Too many items selected.");

    std::vector<std::wstring> paths;
    paths.reserve(utf8Paths.size());
    for (const auto& p : utf8Paths) {
        std::wstring norm;
        std::string pathErr;
        if (!normalizeLocalPath(p, norm, &pathErr)) {
            return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
        }
        if (fs::isRootPath(norm)) return fail(err, httpStatus, 400, "Drive roots cannot be deleted.");
        if (GetFileAttributesW(norm.c_str()) == INVALID_FILE_ATTRIBUTES) {
            const DWORD winErr = GetLastError();
            if (winErr == ERROR_FILE_NOT_FOUND || winErr == ERROR_PATH_NOT_FOUND) {
                return fail(err, httpStatus, 404, "The item was not found.");
            }
            return failWin(err, httpStatus, winErr, "Could not delete the selected items.");
        }
        bool duplicate = false;
        for (const auto& existing : paths) {
            if (_wcsicmp(existing.c_str(), norm.c_str()) == 0) { duplicate = true; break; }
        }
        if (!duplicate) paths.push_back(std::move(norm));
    }
    if (!dedupeAndCheckOverlap(paths, err, httpStatus)) return false;

    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didInitCom = SUCCEEDED(hrCom);
    struct ComGuard {
        bool com;
        ~ComGuard() { if (com) CoUninitialize(); }
    } comGuard{didInitCom};

    std::wstring from;
    from.reserve(paths.size() * 64 + 2);
    for (const auto& p : paths) {
        from.append(p);
        from.push_back(L'\0');
    }
    from.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | (permanent ? 0 : FOF_ALLOWUNDO);
    const int rc = SHFileOperationW(&op);
    if (rc == 0 && !op.fAnyOperationsAborted) {
        bool allGone = true;
        for (const auto& p : paths) {
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { allGone = false; break; }
        }
        if (allGone) {
            deletedCount = paths.size();
            return true;
        }
    }
    return fail(err, httpStatus, 500, "Could not delete the selected items.");
}

HANDLE openDownload(const std::string& utf8Path, std::string& outName, uint64_t& outSize,
                    std::string* err, int* httpStatus) {
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        fail(err, httpStatus, 500, imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
        return INVALID_HANDLE_VALUE;
    }
    std::wstring path;
    std::string pathErr;
    if (!normalizeLocalPath(utf8Path, path, &pathErr)) {
        fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
        return INVALID_HANDLE_VALUE;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        failWin(err, httpStatus, GetLastError(), "The file was not found.");
        return INVALID_HANDLE_VALUE;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        fail(err, httpStatus, 400, "Folders cannot be downloaded.");
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        failWin(err, httpStatus, GetLastError(), "Could not open the file.");
        return INVALID_HANDLE_VALUE;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER sz{};
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) != 0 ||
        !GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        CloseHandle(h);
        fail(err, httpStatus, 404, "The file is not available.");
        return INVALID_HANDLE_VALUE;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(h);
        fail(err, httpStatus, 400, "Links cannot be downloaded.");
        return INVALID_HANDLE_VALUE;
    }
    outSize = static_cast<uint64_t>(sz.QuadPart);
    outName = i18n::toUtf8(fs::filename(path));
    return h;
}

namespace {

uint32_t zipCrc32(const unsigned char* data, size_t len) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void put16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
}

void put32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

void dosTimeDate(int64_t mtimeMs, uint16_t& timeOut, uint16_t& dateOut) {
    timeOut = 0;
    dateOut = 0;
    if (mtimeMs <= 0) return;
    const time_t t = static_cast<time_t>(mtimeMs / 1000);
    struct tm tmv{};
    if (localtime_s(&tmv, &t) != 0) return;
    const int year = tmv.tm_year + 1900;
    if (year < 1980 || year > 2107) return;
    dateOut = static_cast<uint16_t>(((year - 1980) << 9) | ((tmv.tm_mon + 1) << 5) | tmv.tm_mday);
    timeOut = static_cast<uint16_t>((tmv.tm_hour << 11) | (tmv.tm_min << 5) | (tmv.tm_sec / 2));
}

std::string asciiLower(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string uniqueZipName(std::string name, std::unordered_set<std::string>& used) {
    if (used.insert(asciiLower(name)).second) return name;
    const size_t slash = name.find_last_of('/');
    const size_t dot = name.find_last_of('.');
    std::string base = name;
    std::string ext;
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        base = name.substr(0, dot);
        ext = name.substr(dot);
    }
    for (int i = 1; i < 10000; ++i) {
        std::string candidate = base + " (" + std::to_string(i) + ")" + ext;
        if (used.insert(asciiLower(candidate)).second) return candidate;
    }
    return name;
}

struct ArchiveFile {
    std::wstring path;
    std::string name;
    uint64_t size = 0;
    int64_t mtime = 0;
    bool dir = false;
};

struct ZipCentralEntry {
    uint32_t crc = 0;
    uint32_t size = 0;
    uint16_t time = 0;
    uint16_t date = 0;
    uint32_t offset = 0;
    std::string name;
    bool dir = false;
};

std::wstring lowerPath(const std::wstring& p) {
    std::wstring out = p;
    for (auto& c : out) c = static_cast<wchar_t>(std::towlower(c));
    return out;
}

bool samePathIgnoreCase(const std::wstring& a, const std::wstring& b) {
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

bool isSameOrChildPath(const std::wstring& child, const std::wstring& parent) {
    const std::wstring c = lowerPath(child);
    const std::wstring p = lowerPath(parent);
    if (c == p) return true;
    if (c.size() <= p.size() || c.compare(0, p.size(), p) != 0) return false;
    return p.back() == L'\\' || c[p.size()] == L'\\';
}

std::wstring uniqueChildPath(const std::wstring& dir, const std::wstring& leaf, bool isDir) {
    std::wstring candidate = fs::join(dir, leaf);
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
    const std::wstring stem = isDir ? leaf : fs::stem(leaf);
    const std::wstring ext = isDir ? std::wstring() : fs::extension(leaf);
    for (int i = 1; i < 10000; ++i) {
        candidate = fs::join(dir, stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
    }
    return {};
}

bool copyFileStream(const std::wstring& src, const std::wstring& dst) {
    HANDLE in = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE) return false;
    HANDLE out = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        CloseHandle(in);
        return false;
    }
    std::vector<char> buf(1u << 20);
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(in, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        DWORD done = 0;
        while (done < got) {
            DWORD written = 0;
            if (!WriteFile(out, buf.data() + done, got - done, &written, nullptr) || written == 0) { ok = false; break; }
            done += written;
        }
        if (!ok) break;
    }
    CloseHandle(in);
    if (!CloseHandle(out)) ok = false;
    if (!ok) DeleteFileW(dst.c_str());
    return ok;
}

bool copyTreeRecursive(const std::wstring& src, const std::wstring& dst, size_t& entries, std::string& err, int& status) {
    if (++entries > kMaxCopyEntries) {
        err = "Too many files to copy.";
        status = 400;
        return false;
    }
    const DWORD attrs = GetFileAttributesW(src.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        err = "The item was not found.";
        status = 404;
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (!copyFileStream(src, dst)) {
            err = "Could not copy a file.";
            status = 500;
            return false;
        }
        return true;
    }
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return true; // skip links/junctions inside copied folders
    if (!CreateDirectoryW(dst.c_str(), nullptr)) {
        err = GetLastError() == ERROR_ACCESS_DENIED ? "Access is denied." : "Could not copy a folder.";
        status = GetLastError() == ERROR_ACCESS_DENIED ? 403 : 500;
        return false;
    }
    WIN32_FIND_DATAW fd{};
    const std::wstring pattern = fs::join(src, L"*");
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        err = "Could not read a folder.";
        status = 500;
        return false;
    }
    bool ok = true;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        const std::wstring childSrc = fs::join(src, fd.cFileName);
        const std::wstring childDst = fs::join(dst, fd.cFileName);
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            ok = copyTreeRecursive(childSrc, childDst, entries, err, status);
        } else {
            if (++entries > kMaxCopyEntries) {
                err = "Too many files to copy.";
                status = 400;
                ok = false;
            } else if (!copyFileStream(childSrc, childDst)) {
                err = "Could not copy a file.";
                status = 500;
                ok = false;
            }
        }
        if (!ok) break;
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return ok;
}

bool resolveDestDirectory(const std::string& utf8, std::wstring& out, std::string* err, int* httpStatus) {
    std::string pathErr;
    if (!normalizeLocalPath(utf8, out, &pathErr)) {
        return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid destination folder." : pathErr.c_str());
    }
    const DWORD attrs = GetFileAttributesW(out.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return fail(err, httpStatus, 404, "The destination folder was not found.");
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return fail(err, httpStatus, 400, "The destination must be a folder.");
    }
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        return fail(err, httpStatus, 400, "Invalid destination folder.");
    }
    return true;
}

bool transferEntries(const std::vector<std::string>& utf8Paths, const std::string& utf8DestDir,
                     bool move, size_t& count, std::string* err, int* httpStatus) {
    count = 0;
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    if (utf8Paths.empty()) return fail(err, httpStatus, 400, "No items selected.");
    if (utf8Paths.size() > kMaxSelectionEntries) return fail(err, httpStatus, 400, "Too many items selected.");
    std::wstring destDir;
    if (!resolveDestDirectory(utf8DestDir, destDir, err, httpStatus)) return false;

    struct Op { std::wstring src, target; bool dir; };
    std::vector<Op> ops;
    for (const auto& utf8 : utf8Paths) {
        std::wstring src;
        std::string pathErr;
        if (!normalizeLocalPath(utf8, src, &pathErr)) {
            return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
        }
        if (fs::isRootPath(src)) return fail(err, httpStatus, 400, "Drive roots cannot be copied or moved.");
        const DWORD attrs = GetFileAttributesW(src.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            return failWin(err, httpStatus, GetLastError(), "The item was not found.");
        }
        const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (move && samePathIgnoreCase(fs::parentPath(src), destDir)) continue;
        if (isDir && isSameOrChildPath(destDir, src)) {
            return fail(err, httpStatus, 400, "Cannot copy or move a folder into itself.");
        }
        if (!move && isDir && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            return fail(err, httpStatus, 400, "Links cannot be copied.");
        }
        ops.push_back({src, {}, isDir});
    }

    std::vector<std::pair<std::wstring, std::wstring>> done;
    auto rollback = [&] {
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            if (move) MoveFileExW(it->second.c_str(), it->first.c_str(), 0);
            else fs::removeAll(it->second);
        }
    };

    for (auto& op : ops) {
        op.target = uniqueChildPath(destDir, fs::filename(op.src), op.dir);
        if (op.target.empty()) {
            rollback();
            return fail(err, httpStatus, 400, "Could not find an available name in the destination folder.");
        }
        if (move) {
            if (MoveFileExW(op.src.c_str(), op.target.c_str(), 0)) {
                done.emplace_back(op.src, op.target);
                ++count;
                continue;
            }
            const DWORD moveErr = GetLastError();
            if (moveErr != ERROR_NOT_SAME_DEVICE) {
                rollback();
                if (moveErr == ERROR_ALREADY_EXISTS || moveErr == ERROR_FILE_EXISTS) {
                    return fail(err, httpStatus, 409, "A file or folder with that name already exists.");
                }
                return failWin(err, httpStatus, moveErr, "Could not move the item.");
            }
            std::string copyErr;
            int copyStatus = 500;
            size_t entries = 0;
            bool copied = false;
            if (op.dir) copied = copyTreeRecursive(op.src, op.target, entries, copyErr, copyStatus);
            else if (copyFileStream(op.src, op.target)) copied = true;
            else copyErr = "Could not copy a file.";
            if (!copied) {
                fs::removeAll(op.target);
                rollback();
                return fail(err, httpStatus, copyStatus, copyErr.empty() ? "Could not move the item." : copyErr.c_str());
            }
            if (!fs::removeAll(op.src)) {
                rollback();
                return fail(err, httpStatus, 500, "Copied the item but could not remove the original.");
            }
            done.emplace_back(op.src, op.target);
            ++count;
            continue;
        }
        std::string copyErr;
        int copyStatus = 500;
        size_t entries = 0;
        bool copied = false;
        if (op.dir) copied = copyTreeRecursive(op.src, op.target, entries, copyErr, copyStatus);
        else if (copyFileStream(op.src, op.target)) copied = true;
        else copyErr = "Could not copy a file.";
        if (!copied) {
            fs::removeAll(op.target);
            rollback();
            return fail(err, httpStatus, copyStatus, copyErr.empty() ? "Could not copy the item." : copyErr.c_str());
        }
        done.emplace_back(op.src, op.target);
        ++count;
    }
    return true;
}

} // namespace

bool copyEntries(const std::vector<std::string>& utf8Paths, const std::string& utf8DestDir, size_t& copiedCount,
                 std::string* err, int* httpStatus) {
    return transferEntries(utf8Paths, utf8DestDir, /*move=*/false, copiedCount, err, httpStatus);
}

bool moveEntries(const std::vector<std::string>& utf8Paths, const std::string& utf8DestDir, size_t& movedCount,
                 std::string* err, int* httpStatus) {
    return transferEntries(utf8Paths, utf8DestDir, /*move=*/true, movedCount, err, httpStatus);
}

bool searchEntries(const std::string& utf8Root, const std::string& utf8Query, std::vector<Entry>& results,
                   bool& truncated, std::string* err, int* httpStatus) {
    results.clear();
    truncated = false;
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    std::wstring root;
    if (utf8Root.empty()) {
        if (!profileDirectory(root)) return fail(err, httpStatus, 404, "The folder was not found.");
    } else {
        std::string pathErr;
        if (!normalizeLocalPath(utf8Root, root, &pathErr)) {
            return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
        }
        if (!fs::isDirectory(root)) return fail(err, httpStatus, 404, "The folder was not found.");
    }
    if (utf8Query.empty() || utf8Query.size() > 200) return fail(err, httpStatus, 400, "Enter search text.");
    std::wstring query = i18n::toWide(utf8Query);
    for (auto& c : query) c = static_cast<wchar_t>(std::towlower(c));
    if (query.empty()) return fail(err, httpStatus, 400, "Enter search text.");

    struct StackItem { std::wstring dir; int depth; };
    struct Match { Entry entry; std::wstring wideName; };
    std::vector<StackItem> stack;
    stack.push_back({root, 0});
    std::vector<Match> matches;
    constexpr size_t kMaxResults = 200;
    constexpr size_t kMaxVisited = 20000;
    const uint64_t startMs = GetTickCount64();
    size_t visited = 0;
    bool stop = false;
    while (!stack.empty() && !stop) {
        StackItem item = std::move(stack.back());
        stack.pop_back();
        if (item.depth > 32) { truncated = true; continue; }
        const std::wstring pattern = fs::join(item.dir, L"*");
        WIN32_FIND_DATAW fd{};
        HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
        if (find == INVALID_HANDLE_VALUE) continue;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (++visited > kMaxVisited || GetTickCount64() - startMs > 3000) {
                truncated = true;
                stop = true;
                break;
            }
            const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (isDir && (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
            std::wstring lowerName = fd.cFileName;
            for (auto& c : lowerName) c = static_cast<wchar_t>(std::towlower(c));
            if (lowerName.find(query) != std::wstring::npos) {
                Match m;
                m.wideName = fd.cFileName;
                m.entry.name = i18n::toUtf8(m.wideName);
                m.entry.path = i18n::toUtf8(fs::join(item.dir, m.wideName));
                m.entry.dir = isDir;
                m.entry.hidden = (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
                m.entry.link = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                m.entry.size = isDir ? 0 : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
                m.entry.mtime = fileTimeToUnixMs(fd.ftLastWriteTime);
                matches.push_back(std::move(m));
                if (matches.size() >= kMaxResults) {
                    truncated = true;
                    stop = true;
                    break;
                }
            }
            if (isDir) stack.push_back({fs::join(item.dir, fd.cFileName), item.depth + 1});
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        if (a.entry.dir != b.entry.dir) return a.entry.dir;
        const int c = _wcsicmp(a.wideName.c_str(), b.wideName.c_str());
        if (c != 0) return c < 0;
        return a.wideName < b.wideName;
    });
    results.reserve(matches.size());
    for (auto& m : matches) results.push_back(std::move(m.entry));
    return true;
}

bool buildArchive(const std::vector<std::string>& utf8Paths, std::string& outZip,
                  std::string* err, int* httpStatus) {
    outZip.clear();
    transfer_detail::SessionUserImpersonation imp(true);
    if (!imp.ok) {
        return fail(err, httpStatus, 500,
                    imp.error.empty() ? "The active user session is unavailable." : imp.error.c_str());
    }
    if (utf8Paths.empty()) return fail(err, httpStatus, 400, "No items selected.");
    if (utf8Paths.size() > kMaxSelectionEntries) return fail(err, httpStatus, 400, "Too many items selected.");

    std::vector<ArchiveFile> files;
    uint64_t totalBytes = 0;
    bool collectFailed = false;
    std::string collectErr;
    int collectStatus = 500;

    auto failCollect = [&](int status, const char* msg) {
        if (!collectFailed) {
            collectFailed = true;
            collectStatus = status;
            collectErr = msg;
        }
        return false;
    };

    auto addFile = [&](const std::wstring& path, const std::wstring& leaf, const std::string& prefix, int64_t mtime) -> bool {
        uint64_t size = 0;
        if (!fs::fileSize(path, size)) return failCollect(500, "Could not read a file in the selection.");
        if (files.size() >= kMaxArchiveEntries) return failCollect(400, "Too many files to download.");
        if (size > kMaxArchiveBytes - totalBytes) return failCollect(400, "The selection is too large to download as a ZIP.");
        const std::string leafUtf8 = i18n::toUtf8(leaf);
        files.push_back({path, prefix.empty() ? leafUtf8 : prefix + "/" + leafUtf8, size, mtime, false});
        totalBytes += size;
        return true;
    };
    auto addDir = [&](const std::string& prefix) -> bool {
        if (files.size() >= kMaxArchiveEntries) return failCollect(400, "Too many files to download.");
        files.push_back({L"", prefix + "/", 0, 0, true});
        return true;
    };

    std::function<bool(const std::wstring&, const std::string&, int)> walkDir =
        [&](const std::wstring& dir, const std::string& prefix, int depth) -> bool {
            if (depth > 64) return failCollect(400, "The folder tree is too deep.");
            bool ok = true;
            const bool listed = fs::forEachDirEntry(dir, [&](const fs::DirEntry& e) -> bool {
                if (e.isReparsePoint() && e.isDirectory()) return true;
                const std::string childPrefix = prefix + "/" + i18n::toUtf8(e.name);
                if (e.isDirectory()) {
                    if (!addDir(childPrefix)) return false;
                    ok = walkDir(e.path, childPrefix, depth + 1);
                    return ok;
                }
                ok = addFile(e.path, e.name, prefix, fileTimeToUnixMs(e.lastWriteTime));
                return ok;
            });
            if (!ok || collectFailed) return false;
            if (!listed) return failCollect(GetLastError() == ERROR_ACCESS_DENIED ? 403 : 500, "Could not read a folder in the selection.");
            return true;
        };

    for (const auto& utf8 : utf8Paths) {
        std::wstring path;
        std::string pathErr;
        if (!normalizeLocalPath(utf8, path, &pathErr)) {
            return fail(err, httpStatus, 400, pathErr.empty() ? "Invalid path." : pathErr.c_str());
        }
        if (fs::isRootPath(path)) return fail(err, httpStatus, 400, "Drive roots cannot be downloaded.");
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            return failWin(err, httpStatus, GetLastError(), "The item was not found.");
        }
        const std::wstring leaf = fs::filename(path);
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                return fail(err, httpStatus, 400, "Links cannot be downloaded.");
            }
            if (!addDir(i18n::toUtf8(leaf))) {
                return fail(err, httpStatus, collectStatus, collectErr.empty() ? "Could not read the selection." : collectErr.c_str());
            }
            if (!walkDir(path, i18n::toUtf8(leaf), 0)) {
                return fail(err, httpStatus, collectStatus, collectErr.empty() ? "Could not read the selection." : collectErr.c_str());
            }
        } else {
            if (!addFile(path, leaf, "", fileTimeToUnixMs([&] {
                    WIN32_FILE_ATTRIBUTE_DATA data{};
                    GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data);
                    return data.ftLastWriteTime;
                }()))) {
                return fail(err, httpStatus, collectStatus, collectErr.empty() ? "Could not read the selection." : collectErr.c_str());
            }
        }
        if (collectFailed) {
            return fail(err, httpStatus, collectStatus, collectErr.empty() ? "Could not read the selection." : collectErr.c_str());
        }
    }

    std::unordered_set<std::string> usedNames;
    std::string zip;
    std::vector<ZipCentralEntry> central;
    central.reserve(files.size());
    for (const auto& f : files) {
        std::string data;
        if (!f.dir) {
            HANDLE h = CreateFileW(f.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (h == INVALID_HANDLE_VALUE) return fail(err, httpStatus, 500, "Could not read a file in the selection.");
            LARGE_INTEGER sz{};
            if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || static_cast<uint64_t>(sz.QuadPart) > kMaxArchiveBytes) {
                CloseHandle(h);
                return fail(err, httpStatus, 500, "Could not read a file in the selection.");
            }
            const size_t size = static_cast<size_t>(sz.QuadPart);
            data.assign(size, '\0');
            size_t done = 0;
            bool readOk = true;
            while (done < size) {
                DWORD got = 0;
                DWORD want = static_cast<DWORD>(std::min<size_t>(size - done, 1u << 20));
                if (!ReadFile(h, data.data() + done, want, &got, nullptr) || got == 0) {
                    readOk = false;
                    break;
                }
                done += got;
            }
            CloseHandle(h);
            if (!readOk) return fail(err, httpStatus, 500, "Could not read a file in the selection.");
        }

        const std::string name = uniqueZipName(f.name, usedNames);
        const uint32_t crc = f.dir ? 0 : zipCrc32(reinterpret_cast<const unsigned char*>(data.data()), data.size());
        uint16_t timeField = 0, dateField = 0;
        dosTimeDate(f.dir ? 0 : f.mtime, timeField, dateField);
        ZipCentralEntry cd;
        cd.crc = crc;
        cd.size = static_cast<uint32_t>(data.size());
        cd.time = timeField;
        cd.date = dateField;
        cd.offset = static_cast<uint32_t>(zip.size());
        cd.name = name;
        cd.dir = f.dir;
        put32(zip, 0x04034b50u);
        put16(zip, 20);
        put16(zip, 0x0800);
        put16(zip, 0);
        put16(zip, timeField);
        put16(zip, dateField);
        put32(zip, crc);
        put32(zip, cd.size);
        put32(zip, cd.size);
        put16(zip, static_cast<uint16_t>(name.size()));
        put16(zip, 0);
        zip.append(name);
        zip.append(data);
        central.push_back(std::move(cd));
    }
    const uint32_t cdOffset = static_cast<uint32_t>(zip.size());
    for (const auto& cd : central) {
        put32(zip, 0x02014b50u);
        put16(zip, 20);
        put16(zip, 20);
        put16(zip, 0x0800);
        put16(zip, 0);
        put16(zip, cd.time);
        put16(zip, cd.date);
        put32(zip, cd.crc);
        put32(zip, cd.size);
        put32(zip, cd.size);
        put16(zip, static_cast<uint16_t>(cd.name.size()));
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 0);
        put32(zip, cd.dir ? 0x10u : 0u);
        put32(zip, cd.offset);
        zip.append(cd.name);
    }
    const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cdOffset;
    put32(zip, 0x06054b50u);
    put16(zip, 0);
    put16(zip, 0);
    put16(zip, static_cast<uint16_t>(central.size()));
    put16(zip, static_cast<uint16_t>(central.size()));
    put32(zip, cdSize);
    put32(zip, cdOffset);
    put16(zip, 0);
    outZip = std::move(zip);
    return true;
}

} // namespace tv::files
