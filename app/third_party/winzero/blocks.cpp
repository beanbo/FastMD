#include "winzero/blocks.h"
#include <windows.h>
#include <algorithm>

namespace wz {
namespace {
struct FileHandle {
    HANDLE value;
    ~FileHandle() { if (value && value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
};
constexpr DWORD sharing=FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE;
bool SameFile(const BY_HANDLE_FILE_INFORMATION& a,const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber==b.dwVolumeSerialNumber &&
        a.nFileIndexLow==b.nFileIndexLow && a.nFileIndexHigh==b.nFileIndexHigh &&
        a.nFileSizeHigh==b.nFileSizeHigh && a.nFileSizeLow==b.nFileSizeLow &&
        !CompareFileTime(&a.ftLastWriteTime,&b.ftLastWriteTime);
}
}
struct BlockReader::Impl {
    std::filesystem::path path;
    BY_HANDLE_FILE_INFORMATION initial{};
    DWORD error=0;
    bool Unchanged(HANDLE handle) const {
        BY_HANDLE_FILE_INFORMATION now{};
        return !error && GetFileInformationByHandle(handle,&now) && SameFile(initial,now);
    }
};
BlockReader::BlockReader(const std::filesystem::path& path):file_(std::make_unique<Impl>()) {
    std::error_code ec;
    file_->path=std::filesystem::absolute(path,ec);
    if (ec || path.empty()) { file_->error=ERROR_INVALID_NAME; return; }
    FileHandle open{CreateFileW(file_->path.c_str(),GENERIC_READ,sharing,nullptr,
                                            OPEN_EXISTING,FILE_FLAG_OVERLAPPED,nullptr)};
    auto h=open.value;
    if (h==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h,&file_->initial))
        file_->error=GetLastError();
    else if (GetFileType(h)!=FILE_TYPE_DISK) file_->error=ERROR_NOT_SUPPORTED;
}
BlockReader::~BlockReader()=default;
uint32_t BlockReader::Error() const { return file_->error; }
uint64_t BlockReader::Size() const {
    return (uint64_t(file_->initial.nFileSizeHigh)<<32)|file_->initial.nFileSizeLow;
}
bool BlockReader::Current() const {
    if (Error()) return false;
    FileHandle check{CreateFileW(file_->path.c_str(),FILE_READ_ATTRIBUTES,sharing,nullptr,
                                 OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr)};
    BY_HANDLE_FILE_INFORMATION info{};
    return check.value!=INVALID_HANDLE_VALUE && GetFileInformationByHandle(check.value,&info) &&
           SameFile(file_->initial,info);
}
BlockRead BlockReader::Read(uint64_t at,std::span<uint8_t> dest,std::stop_token stop) const {
    if (Error()) return {ReadState::Error,0,Error()};
    if (stop.stop_requested()) return {ReadState::Cancelled,0};
    // Do not pin the target between requests. A long-lived handle can prevent atomic replacement.
    FileHandle open{CreateFileW(file_->path.c_str(),GENERIC_READ,sharing,nullptr,
                                OPEN_EXISTING,FILE_FLAG_OVERLAPPED,nullptr)};
    auto h=open.value;
    if (h==INVALID_HANDLE_VALUE) return {ReadState::Error,0,GetLastError()};
    if (!file_->Unchanged(h)) return {ReadState::Changed,0};
    if (dest.empty()) return {ReadState::Complete,0};
    if (at>=Size()) return {ReadState::End,0};
    FileHandle done{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    if (!done.value) return {ReadState::Error,0,GetLastError()};
    size_t count=0;
    while (count<dest.size() && at<Size()) {
        if (stop.stop_requested()) return {ReadState::Cancelled,count};
        DWORD length=static_cast<DWORD>(std::min<uint64_t>({1u<<20,Size()-at,dest.size()-count}));
        OVERLAPPED operation{};
        operation.hEvent=done.value;
        operation.Offset=static_cast<DWORD>(at);
        operation.OffsetHigh=static_cast<DWORD>(at>>32);
        DWORD bytes=0;
        if (!ReadFile(h,dest.data()+count,length,&bytes,&operation)) {
            DWORD error=GetLastError();
            if (error==ERROR_IO_PENDING) {
                std::stop_callback cancel(stop,[&] { CancelIoEx(h,&operation); });
                error=GetOverlappedResult(h,&operation,&bytes,TRUE) ? ERROR_SUCCESS : GetLastError();
            }
            if (error==ERROR_OPERATION_ABORTED && stop.stop_requested()) return {ReadState::Cancelled,count};
            if (error==ERROR_HANDLE_EOF) return {ReadState::Changed,count};
            if (error) return {ReadState::Error,count,error};
        }
        if (!bytes) return {ReadState::Changed,count};
        count+=bytes;
        at+=bytes;
    }
    if (stop.stop_requested()) return {ReadState::Cancelled,count};
    if (!file_->Unchanged(h)) return {ReadState::Changed,count};
    return {count==dest.size() ? ReadState::Complete : ReadState::End,count};
}
BlockRead BlockReader::Walk(uint64_t offset,std::span<uint8_t> buffer,const Visitor& visit,
                            std::stop_token stop) const {
    if (buffer.empty() || !visit) return {ReadState::Error,0,ERROR_INVALID_PARAMETER};
    uint64_t total=0;
    for (;;) {
        const auto part=Read(offset,buffer,stop);
        if (part.state!=ReadState::Complete && part.state!=ReadState::End)
            return {part.state,total,part.error};
        if (part.bytes) {
            total+=part.bytes;
            if (!visit(offset,buffer.first(static_cast<size_t>(part.bytes))) || stop.stop_requested())
                return {ReadState::Cancelled,total};
            offset+=part.bytes;
        }
        if (part.state==ReadState::End || offset==Size())
            return {Current() ? ReadState::End : ReadState::Changed,total};
    }
}
}  // namespace wz
