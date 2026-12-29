#include "files/FileBrowser.h"
#include "I18n.h"
#include "WinFs.h"
#include <cstdio>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++gFailures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::wstring makeTempDir(const wchar_t* tag) {
    std::wstring base = tv::fs::join(
        tv::fs::tempDirectory(),
        std::wstring(L"tr-fb-test-") + tag + L"-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64()));
    tv::fs::createDirectories(base);
    DWORD longLen = GetLongPathNameW(base.c_str(), nullptr, 0);
    if (longLen > 1) {
        std::wstring expanded(longLen, L'\0');
        DWORD copied = GetLongPathNameW(base.c_str(), expanded.data(), longLen);
        if (copied > 0 && copied < longLen) {
            expanded.resize(copied);
            return expanded;
        }
    }
    return base;
}

bool writeAllFile(const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);
    return ok && written == content.size();
}

void testNormalizeLocalPath() {
    using namespace tv::files;
    std::wstring out;
    CHECK(normalizeLocalPath("C:\\", out) && out == L"C:\\");
    CHECK(normalizeLocalPath("c:/Users//alice/Desktop/", out) && out == L"C:\\Users\\alice\\Desktop");

    CHECK(!normalizeLocalPath("", out));
    CHECK(!normalizeLocalPath("relative\\file.txt", out));
    CHECK(!normalizeLocalPath("\\rooted\\file.txt", out));
    CHECK(!normalizeLocalPath("\\\\server\\share\\file.txt", out));
    CHECK(!normalizeLocalPath("\\\\?\\C:\\file.txt", out));
    CHECK(!normalizeLocalPath("C:relative", out));
    CHECK(!normalizeLocalPath("C:\\foo\\..\\bar", out));
    CHECK(!normalizeLocalPath("C:\\foo\\.\\bar", out));
    CHECK(!normalizeLocalPath("C:\\foo:bar", out));
    CHECK(!normalizeLocalPath(std::string("C:\\a") + '\x01' + "b", out));
    CHECK(!normalizeLocalPath(std::string(kMaxPathBytes + 1, 'a'), out));
}

void testListDirectory() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"list");
    CHECK(writeAllFile(tv::fs::join(dir, L"a.txt"), "hello"));
    CHECK(writeAllFile(tv::fs::join(dir, L"B.txt"), "world!"));
    const std::wstring hidden = tv::fs::join(dir, L"hidden.dat");
    CHECK(writeAllFile(hidden, "x"));
    CHECK(SetFileAttributesW(hidden.c_str(), FILE_ATTRIBUTE_HIDDEN) != 0);
    CHECK(CreateDirectoryW(tv::fs::join(dir, L"Alpha").c_str(), nullptr) != 0);
    CHECK(CreateDirectoryW(tv::fs::join(dir, L"beta").c_str(), nullptr) != 0);

    const std::string utf8 = tv::i18n::toUtf8(dir);
    std::wstring normalized;
    CHECK(normalizeLocalPath(utf8, normalized));

    Listing listing;
    std::string err;
    int status = 0;
    CHECK(listDirectory(utf8, listing, &err, &status));
    CHECK(listing.path == tv::i18n::toUtf8(normalized));
    CHECK(!listing.parent.empty());
    CHECK(!listing.truncated);
    CHECK(listing.entries.size() == 5);
    if (listing.entries.size() == 5) {
        CHECK(listing.entries[0].dir && listing.entries[0].name == "Alpha");
        CHECK(listing.entries[1].dir && listing.entries[1].name == "beta");
        CHECK(!listing.entries[2].dir && listing.entries[2].name == "a.txt");
        CHECK(listing.entries[2].size == 5);
        CHECK(listing.entries[2].mtime > 0);
        CHECK(!listing.entries[3].dir && listing.entries[3].name == "B.txt");
        CHECK(!listing.entries[4].dir && listing.entries[4].name == "hidden.dat");
        CHECK(listing.entries[4].hidden);
        CHECK(!listing.entries[0].hidden);
    }

    Listing missing;
    err.clear();
    status = 0;
    CHECK(!listDirectory(tv::i18n::toUtf8(tv::fs::join(dir, L"missing")), missing, &err, &status));
    CHECK(status == 404);

    Listing notDir;
    err.clear();
    status = 0;
    CHECK(!listDirectory(tv::i18n::toUtf8(tv::fs::join(dir, L"a.txt")), notDir, &err, &status));
    CHECK(status == 400);

    tv::fs::removeAll(dir);
}

void testMakeDirectoryAndRename() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"mkdir");
    const std::string utf8Dir = tv::i18n::toUtf8(dir);

    std::string outPath, err;
    int status = 0;
    CHECK(makeDirectory(utf8Dir, "New Folder", outPath, &err, &status));
    CHECK(tv::fs::isDirectory(tv::i18n::toWide(outPath)));
    err.clear();
    status = 0;
    CHECK(!makeDirectory(utf8Dir, "New Folder", outPath, &err, &status));
    CHECK(status == 409);
    for (const char* bad : {"", "..", "a/b", "a\\b", "CON", "name.", "a:b", "a*b"}) {
        err.clear();
        status = 0;
        CHECK(!makeDirectory(utf8Dir, bad, outPath, &err, &status));
        CHECK(status == 400);
    }
    err.clear();
    status = 0;
    CHECK(!makeDirectory(tv::i18n::toUtf8(tv::fs::join(dir, L"missing")), "x", outPath, &err, &status));
    CHECK(status == 404);

    CHECK(writeAllFile(tv::fs::join(dir, L"a.txt"), "data"));
    const std::string srcUtf8 = tv::i18n::toUtf8(tv::fs::join(dir, L"a.txt"));
    err.clear();
    status = 0;
    CHECK(renameEntry(srcUtf8, "c.txt", outPath, &err, &status));
    CHECK(!tv::fs::exists(tv::fs::join(dir, L"a.txt")));
    CHECK(tv::fs::exists(tv::fs::join(dir, L"c.txt")));

    CHECK(writeAllFile(tv::fs::join(dir, L"b.txt"), "other"));
    err.clear();
    status = 0;
    CHECK(!renameEntry(tv::i18n::toUtf8(tv::fs::join(dir, L"c.txt")), "b.txt", outPath, &err, &status));
    CHECK(status == 409);

    err.clear();
    status = 0;
    CHECK(!renameEntry(tv::i18n::toUtf8(tv::fs::join(dir, L"missing.txt")), "x.txt", outPath, &err, &status));
    CHECK(status == 404);

    err.clear();
    status = 0;
    CHECK(!renameEntry("C:\\", "D:\\", outPath, &err, &status));
    CHECK(status == 400);

    err.clear();
    status = 0;
    CHECK(!renameEntry(tv::i18n::toUtf8(tv::fs::join(dir, L"b.txt")), "bad/name", outPath, &err, &status));
    CHECK(status == 400);

    tv::fs::removeAll(dir);
}

void testDeleteEntries() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"delete");
    const std::wstring file1 = tv::fs::join(dir, L"del1.txt");
    const std::wstring nestedDir = tv::fs::join(dir, L"delDir");
    const std::wstring nestedFile = tv::fs::join(nestedDir, L"inner.txt");
    CHECK(writeAllFile(file1, "one"));
    CHECK(CreateDirectoryW(nestedDir.c_str(), nullptr) != 0);
    CHECK(writeAllFile(nestedFile, "two"));

    size_t deleted = 0;
    std::string err;
    int status = 0;
    CHECK(deleteEntries({tv::i18n::toUtf8(file1), tv::i18n::toUtf8(nestedDir)}, /*permanent=*/true, deleted,
                        &err, &status));
    CHECK(deleted == 2);
    CHECK(!tv::fs::exists(file1));
    CHECK(!tv::fs::exists(nestedDir));

    err.clear();
    status = 0;
    CHECK(!deleteEntries({"C:\\"}, /*permanent=*/true, deleted, &err, &status));
    CHECK(status == 400);
    CHECK(tv::fs::exists(L"C:\\"));

    err.clear();
    status = 0;
    CHECK(!deleteEntries({tv::i18n::toUtf8(tv::fs::join(dir, L"missing.txt"))}, true, deleted, &err, &status));
    CHECK(status == 404);

    err.clear();
    status = 0;
    CHECK(!deleteEntries({}, true, deleted, &err, &status));
    CHECK(status == 400);

    const std::wstring parentDir = tv::fs::join(dir, L"overlap");
    CHECK(CreateDirectoryW(parentDir.c_str(), nullptr) != 0);
    const std::wstring childFile = tv::fs::join(parentDir, L"child.txt");
    CHECK(writeAllFile(childFile, "x"));
    err.clear();
    status = 0;
    CHECK(!deleteEntries({tv::i18n::toUtf8(parentDir), tv::i18n::toUtf8(childFile)}, true, deleted, &err, &status));
    CHECK(status == 400);
    CHECK(tv::fs::exists(childFile));

    tv::fs::removeAll(dir);
}

void testOpenDownload() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"download");
    const std::wstring file = tv::fs::join(dir, L"\u6587\u4ef6 caf\u00e9.txt");
    const std::string payload = "tailremote-file-browser-download";
    CHECK(writeAllFile(file, payload));

    std::string name, err;
    uint64_t size = 0;
    int status = 0;
    HANDLE h = openDownload(tv::i18n::toUtf8(file), name, size, &err, &status);
    CHECK(h != INVALID_HANDLE_VALUE);
    if (h != INVALID_HANDLE_VALUE) {
        CHECK(size == payload.size());
        CHECK(name == tv::i18n::toUtf8(tv::fs::filename(file)));
        std::string read(size, '\0');
        DWORD got = 0;
        CHECK(ReadFile(h, read.data(), static_cast<DWORD>(read.size()), &got, nullptr) != 0);
        CHECK(got == read.size());
        CHECK(read == payload);
        CloseHandle(h);
    }

    err.clear();
    status = 0;
    CHECK(openDownload(tv::i18n::toUtf8(dir), name, size, &err, &status) == INVALID_HANDLE_VALUE);
    CHECK(status == 400);

    err.clear();
    status = 0;
    CHECK(openDownload(tv::i18n::toUtf8(tv::fs::join(dir, L"missing.txt")), name, size, &err, &status) ==
          INVALID_HANDLE_VALUE);
    CHECK(status == 404);

    err.clear();
    status = 0;
    CHECK(openDownload("relative.txt", name, size, &err, &status) == INVALID_HANDLE_VALUE);
    CHECK(status == 400);

    tv::fs::removeAll(dir);
}

void testBuildArchive() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"archive");
    const std::wstring root = tv::fs::join(dir, L"Root");
    CHECK(CreateDirectoryW(root.c_str(), nullptr) != 0);
    CHECK(CreateDirectoryW(tv::fs::join(root, L"sub").c_str(), nullptr) != 0);
    CHECK(writeAllFile(tv::fs::join(root, L"one.txt"), "abc"));
    CHECK(writeAllFile(tv::fs::join(root, L"sub\\two.bin"), "0123456789"));

    std::string zip, err;
    int status = 0;
    CHECK(buildArchive({tv::i18n::toUtf8(root)}, zip, &err, &status));
    CHECK(zip.size() > 22);
    CHECK(zip.rfind("PK\x03\x04", 0) == 0);
    CHECK(zip.find("PK\x05\x06") != std::string::npos);
    CHECK(zip.find("Root/one.txt") != std::string::npos);
    CHECK(zip.find("Root/sub/two.bin") != std::string::npos);
    CHECK(zip.find("abc") != std::string::npos);
    CHECK(zip.find("0123456789") != std::string::npos);

    err.clear();
    status = 0;
    CHECK(!buildArchive({}, zip, &err, &status));
    CHECK(status == 400);

    err.clear();
    status = 0;
    CHECK(!buildArchive({"C:\\"}, zip, &err, &status));
    CHECK(status == 400);

    tv::fs::removeAll(dir);
}

void testCopyAndMove() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"copy");
    const std::wstring srcDir = tv::fs::join(dir, L"src");
    const std::wstring subDir = tv::fs::join(srcDir, L"Dir");
    const std::wstring destDir = tv::fs::join(dir, L"dest");
    CHECK(CreateDirectoryW(srcDir.c_str(), nullptr) != 0);
    CHECK(CreateDirectoryW(subDir.c_str(), nullptr) != 0);
    CHECK(CreateDirectoryW(destDir.c_str(), nullptr) != 0);
    CHECK(writeAllFile(tv::fs::join(srcDir, L"a.txt"), "A-content"));
    CHECK(writeAllFile(tv::fs::join(subDir, L"inner.txt"), "I-content"));
    CHECK(writeAllFile(tv::fs::join(destDir, L"a.txt"), "old"));

    std::string err;
    int status = 0;
    size_t count = 0;
    const std::string srcUtf8 = tv::i18n::toUtf8(srcDir);
    const std::string destUtf8 = tv::i18n::toUtf8(destDir);
    CHECK(copyEntries({srcUtf8 + "\\a.txt", srcUtf8 + "\\Dir"}, destUtf8, count, &err, &status));
    CHECK(count == 2);
    CHECK(tv::fs::exists(tv::fs::join(destDir, L"a (1).txt")));
    CHECK(tv::fs::exists(tv::fs::join(destDir, L"Dir\\inner.txt")));

    // Copying into the same folder again auto-renames the folder.
    err.clear();
    status = 0;
    count = 0;
    CHECK(copyEntries({srcUtf8 + "\\Dir"}, destUtf8, count, &err, &status));
    CHECK(count == 1);
    CHECK(tv::fs::exists(tv::fs::join(destDir, L"Dir (1)\\inner.txt")));

    // Move a folder into the destination, avoiding existing names.
    err.clear();
    status = 0;
    count = 0;
    CHECK(moveEntries({srcUtf8 + "\\Dir"}, destUtf8, count, &err, &status));
    CHECK(count == 1);
    CHECK(!tv::fs::exists(subDir));
    CHECK(tv::fs::exists(tv::fs::join(destDir, L"Dir (2)\\inner.txt")));

    // Moving within the same parent folder is a no-op.
    err.clear();
    status = 0;
    count = 0;
    const std::string dir2Utf8 = tv::i18n::toUtf8(tv::fs::join(destDir, L"Dir (2)"));
    CHECK(moveEntries({dir2Utf8}, destUtf8, count, &err, &status));
    CHECK(count == 0);
    CHECK(tv::fs::exists(tv::fs::join(destDir, L"Dir (2)")));

    // Reject moving/copying a folder into itself or a child destination.
    err.clear();
    status = 0;
    CHECK(!moveEntries({dir2Utf8}, dir2Utf8, count, &err, &status));
    CHECK(status == 400);
    const std::wstring nested = tv::fs::join(destDir, L"Dir (2)\\nested");
    CHECK(CreateDirectoryW(nested.c_str(), nullptr) != 0);
    err.clear();
    status = 0;
    CHECK(!copyEntries({dir2Utf8}, tv::i18n::toUtf8(nested), count, &err, &status));
    CHECK(status == 400);

    // Reject roots, missing destinations, and file destinations.
    err.clear();
    status = 0;
    CHECK(!copyEntries({"C:\\"}, destUtf8, count, &err, &status));
    CHECK(status == 400);
    err.clear();
    status = 0;
    CHECK(!moveEntries({srcUtf8 + "\\a.txt"}, tv::i18n::toUtf8(tv::fs::join(dir, L"missing")), count, &err, &status));
    CHECK(status == 404);
    err.clear();
    status = 0;
    CHECK(!moveEntries({srcUtf8 + "\\a.txt"}, destUtf8 + "\\a.txt", count, &err, &status));
    CHECK(status == 400);

    tv::fs::removeAll(dir);
}

void testSearchEntries() {
    using namespace tv::files;
    const std::wstring dir = makeTempDir(L"search");
    CHECK(CreateDirectoryW(tv::fs::join(dir, L"sub").c_str(), nullptr) != 0);
    CHECK(writeAllFile(tv::fs::join(dir, L"Target.txt"), "x"));
    CHECK(writeAllFile(tv::fs::join(dir, L"sub\\other.txt"), "y"));
    CHECK(writeAllFile(tv::fs::join(dir, L"sub\\target2.log"), "z"));
    std::vector<Entry> results;
    bool truncated = false;
    std::string err;
    int status = 0;
    CHECK(searchEntries(tv::i18n::toUtf8(dir), "target", results, truncated, &err, &status));
    CHECK(!truncated);
    CHECK(results.size() == 2);
    bool sawTop = false, sawNested = false;
    for (const auto& e : results) {
        if (e.name == "Target.txt" && !e.dir) sawTop = true;
        if (e.name == "target2.log" && e.path.find("\\sub\\") != std::string::npos) sawNested = true;
    }
    CHECK(sawTop && sawNested);
    results.clear();
    CHECK(searchEntries(tv::i18n::toUtf8(dir), "no-such-name", results, truncated, &err, &status));
    CHECK(results.empty());
    err.clear();
    status = 0;
    CHECK(!searchEntries(tv::i18n::toUtf8(dir), "", results, truncated, &err, &status));
    CHECK(status == 400);
    tv::fs::removeAll(dir);
}

void testListRoots() {
    using namespace tv::files;
    std::string err;
    Roots roots = listRoots(&err);
    CHECK(err.empty());
    CHECK(!roots.drives.empty());
    bool foundSystemDrive = false;
    for (const auto& d : roots.drives) {
        CHECK(!d.path.empty() && d.path.back() == '\\');
        CHECK(d.kind == "fixed" || d.kind == "removable");
        if (d.name == "C:") foundSystemDrive = true;
    }
    CHECK(foundSystemDrive);
    CHECK(!roots.home.empty());
}

} // namespace

int main() {
    testNormalizeLocalPath();
    testListDirectory();
    testMakeDirectoryAndRename();
    testDeleteEntries();
    testOpenDownload();
    testBuildArchive();
    testCopyAndMove();
    testSearchEntries();
    testListRoots();
    if (gFailures) {
        std::fprintf(stderr, "%d check(s) failed\n", gFailures);
        return 1;
    }
    std::printf("all file browser checks passed\n");
    return 0;
}
