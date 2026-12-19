#include "staged_read.h"
#include <cstring>
#include <new>

namespace staged {
Prefix TryPrefix(const std::wstring& path) {
    // One cheap metadata query on the small-file path. Do not issue speculative reads on a share.
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (path.empty() || (path.size() > 1 && path[0] == L'\\' && path[1] == L'\\') ||
        !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs) || attrs.nFileSizeHigh ||
        attrs.nFileSizeLow < MinimumFile || attrs.nFileSizeLow > (1u << 30) ||
        (attrs.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE)) || IsNetworkPath(path))
        return {};
    Prefix result;
    result.reader = std::make_unique<wz::BlockReader>(path);
    auto& file = *result.reader;
    if (file.Error() || file.Size() != attrs.nFileSizeLow) return {};
    // Capture the same identity and attributes that the editor uses for change detection.
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION fi{};
    const auto got = GetFileInformationByHandle(h, &fi);
    CloseHandle(h);
    if (!got || fi.nFileSizeHigh || fi.nFileSizeLow != file.Size()) return {};
    auto bytes = std::make_unique_for_overwrite<uint8_t[]>(ProbeBytes);
    auto part = file.Read(0, {bytes.get(), ProbeBytes});
    if (part.state != wz::ReadState::Complete || part.bytes != ProbeBytes || !file.Current()) return {};
    // Never cut a multi-byte code point or CRLF. Missing boundaries and legacy text take the full path.
    auto data = reinterpret_cast<const char*>(bytes.get());
    size_t n = ProbeBytes;
    while (n && data[n - 1] != '\n') --n;
    if (!n || std::memchr(data, 0, n)) return {};
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, (int)n, nullptr, 0)) return {};
    DecodeTextCp(data, (int)n, CP_UTF8, result.text, &result.stamp.enc);
    if (result.stamp.enc.cp != CP_UTF8 || result.text.size() <= FirstChars) return {};
    size_t cut = FindPrefixCut(result.text.data(), result.text.size(), FirstChars);
    if (cut == result.text.size()) return {};
    result.text.resize(cut);
    result.stamp.volume = fi.dwVolumeSerialNumber;
    result.stamp.index = ((uint64_t)fi.nFileIndexHigh << 32) | fi.nFileIndexLow;
    result.stamp.mtime = fi.ftLastWriteTime;
    result.stamp.size = file.Size();
    result.stamp.attributes = fi.dwFileAttributes;
    return result;
}

Status ReadAll(const wz::BlockReader& file, std::stop_token stop, UINT acp,
               std::wstring& text, TextEncoding& encoding) {
    if (stop.stop_requested()) return Status::Cancelled;
    if (file.Error() || !file.Size() || file.Size() > (1u << 30)) return Status::Failed;
    const auto n = (size_t)file.Size();
    auto bytes = std::make_unique_for_overwrite<uint8_t[]>(n);
    auto read = file.Read(0, {bytes.get(), n}, stop);
    if (read.state == wz::ReadState::Cancelled || stop.stop_requested()) return Status::Cancelled;
    if (read.state == wz::ReadState::Changed || !file.Current()) return Status::Changed;
    if (read.state != wz::ReadState::Complete || read.bytes != n) return Status::Failed;
    std::wstring decoded;
    TextEncoding actual{};
    DecodeTextCp(reinterpret_cast<const char*>(bytes.get()), (int)n, acp, decoded, &actual);
    if (stop.stop_requested()) return Status::Cancelled;
    if (decoded.empty()) return Status::Failed;
    if (!file.Current()) return Status::Changed;
    text.swap(decoded);
    encoding = actual;
    return Status::Complete;
}
}  // namespace staged
