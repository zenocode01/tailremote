#include "FileBrowser.h"
#include "I18n.h"
#include "WinFs.h"
#include "transfer/TransferInternal.h"
#include "transfer/TransferPath.h"
#include <objbase.h>
#include <shlobj.h>
#include <shellapi.h>
#include <algorithm>
#include <cwctype>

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
    if (utf8Paths.size() > kMaxDeleteEntries) return fail(err, httpStatus, 400, "Too many items selected.");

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
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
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
    outSize = static_cast<uint64_t>(sz.QuadPart);
    outName = i18n::toUtf8(fs::filename(path));
    return h;
}

} // namespace tv::files
