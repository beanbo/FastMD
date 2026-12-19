#pragma once
#include "doc.h"
#include <cstring>
#include <memory>
#include <utility>

// A download is an unpublished temporary file until writing, closing and readback all succeed.
// Keep the verified file open without write/delete sharing until ShellExecute has taken it.
namespace update_file {
struct Installer {
    std::wstring path;
    HANDLE lock = INVALID_HANDLE_VALUE;
    bool testOnly = false;
    Installer() = default;
    Installer(const Installer&) = delete;
    ~Installer() { if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock); }
};

struct Temporary {
    std::wstring path;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool owned = false;
    bool Close() noexcept {
        return file == INVALID_HANDLE_VALUE || CloseHandle(std::exchange(file, INVALID_HANDLE_VALUE));
    }
    ~Temporary() {
        Close();
        if (owned) DeleteFileW(path.c_str());
    }
};

inline std::unique_ptr<Installer> Commit(const std::wstring& dir, const std::vector<uint8_t>& verified,
                                         bool testOnly, const std::atomic<bool>& closing) {
    if (dir.empty() || verified.size() < 4096 || verified.size() > (80u << 20) || closing) return {};
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    auto result = std::make_unique<Installer>();
    result->path = dir + L"\\FastMD-Setup.exe";
    result->testOnly = testOnly;
    Temporary tmp{dir + L"\\FastMD-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                  std::to_wstring(GetTickCount64()) + L".part"};
    tmp.file = CreateFileW(tmp.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (tmp.file == INVALID_HANDLE_VALUE) return {};
    tmp.owned = true;
    DWORD wrote = 0;
    if (!WriteFile(tmp.file, verified.data(), (DWORD)verified.size(), &wrote, nullptr) ||
        wrote != verified.size() || !FlushFileBuffers(tmp.file) || !tmp.Close() || closing) return {};
    // Compare with the already-hashed HTTP body in bounded chunks, including length.
    auto matches = [&](HANDLE file) {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || (uint64_t)size.QuadPart != verified.size()) return false;
        uint8_t bytes[16384];
        for (size_t pos = 0; pos < verified.size();) {
            DWORD n = (DWORD)std::min(sizeof(bytes), verified.size() - pos), got = 0;
            if (closing || !ReadFile(file, bytes, n, &got, nullptr) || got != n ||
                std::memcmp(verified.data() + pos, bytes, n) != 0) return false;
            pos += n;
        }
        return true;
    };
    tmp.file = CreateFileW(tmp.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (tmp.file == INVALID_HANDLE_VALUE || !matches(tmp.file) || !tmp.Close() || closing) return {};
    if (!MoveFileExW(tmp.path.c_str(), result->path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return {};
    tmp.owned = false;
    result->lock = CreateFileW(result->path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (result->lock == INVALID_HANDLE_VALUE || !matches(result->lock)) return {};
    return result;
}
}  // namespace update_file
