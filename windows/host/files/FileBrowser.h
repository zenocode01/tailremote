#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tv::files {

inline constexpr size_t kMaxListEntries = 5000;
inline constexpr size_t kMaxSelectionEntries = 128;
inline constexpr size_t kMaxArchiveEntries = 5000;
inline constexpr size_t kMaxCopyEntries = 20000;
inline constexpr uint64_t kMaxArchiveBytes = 256ULL * 1024ULL * 1024ULL;
inline constexpr size_t kMaxPathBytes = 2048;

struct Root {
    std::string name;   // "C:"
    std::string label;  // Volume label, may be empty
    std::string path;   // "C:\\"
    std::string kind;   // "fixed" or "removable"
};

struct Entry {
    std::string name;
    std::string path;
    bool dir = false;
    bool hidden = false;
    bool link = false;
    uint64_t size = 0;
    int64_t mtime = 0;  // Unix epoch milliseconds
};

struct Listing {
    std::string path;
    std::string parent; // Empty at a drive root
    std::vector<Entry> entries;
    bool truncated = false;
};

struct Roots {
    std::vector<Root> drives;
    std::string home;
};

// Pure path validation/normalization. Accepts only drive-letter rooted local
// paths ("C:\dir\file"); rejects relative paths, UNC/device paths, "..",
// alternate data streams, control characters, and non-local drives.
bool normalizeLocalPath(const std::string& utf8Path, std::wstring& outPath, std::string* err = nullptr);

// All operations below impersonate the active console user when running as SYSTEM.
Roots listRoots(std::string* err = nullptr);

// An empty utf8Path opens the current user's profile directory.
bool listDirectory(const std::string& utf8Path, Listing& out, std::string* err = nullptr, int* httpStatus = nullptr);

bool makeDirectory(const std::string& utf8Dir, const std::string& utf8Name, std::string& outPath,
                   std::string* err = nullptr, int* httpStatus = nullptr);

bool renameEntry(const std::string& utf8Path, const std::string& utf8NewName, std::string& outPath,
                 std::string* err = nullptr, int* httpStatus = nullptr);

// permanent=false sends items to the Recycle Bin. Used by tests with permanent=true.
bool deleteEntries(const std::vector<std::string>& utf8Paths, bool permanent, size_t& deletedCount,
                   std::string* err = nullptr, int* httpStatus = nullptr);

// Returns an open read handle (ownership passes to the caller) and the leaf name/size.
HANDLE openDownload(const std::string& utf8Path, std::string& outName, uint64_t& outSize,
                    std::string* err = nullptr, int* httpStatus = nullptr);

// Builds an uncompressed (store) ZIP archive of the given files/folders in memory.
bool buildArchive(const std::vector<std::string>& utf8Paths, std::string& outZip,
                  std::string* err = nullptr, int* httpStatus = nullptr);

// Copies/moves items into an existing local destination folder, auto-renaming collisions.
bool copyEntries(const std::vector<std::string>& utf8Paths, const std::string& utf8DestDir, size_t& copiedCount,
                 std::string* err = nullptr, int* httpStatus = nullptr);
bool moveEntries(const std::vector<std::string>& utf8Paths, const std::string& utf8DestDir, size_t& movedCount,
                 std::string* err = nullptr, int* httpStatus = nullptr);

// Bounded case-insensitive recursive filename search under utf8Root (empty = home).
bool searchEntries(const std::string& utf8Root, const std::string& utf8Query, std::vector<Entry>& results,
                   bool& truncated, std::string* err = nullptr, int* httpStatus = nullptr);

} // namespace tv::files
