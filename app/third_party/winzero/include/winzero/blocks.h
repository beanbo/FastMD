#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <stop_token>

namespace wz {
enum class ReadState { Complete, End, Cancelled, Changed, Error };

struct BlockRead {
    ReadState state;
    uint64_t bytes;
    uint32_t error = 0;
};

// A fixed-length view checked against file identity, length and last-write time. Run I/O and Current() off the UI thread.
// The caller owns the buffer. A callback may borrow it only until the callback returns.
class BlockReader {
public:
    using Visitor = std::function<bool(uint64_t, std::span<const uint8_t>)>;
    explicit BlockReader(const std::filesystem::path&);
    ~BlockReader();
    uint32_t Error() const;
    uint64_t Size() const;
    bool Current() const;
    BlockRead Read(uint64_t offset, std::span<uint8_t>, std::stop_token = {}) const;
    BlockRead Walk(uint64_t offset, std::span<uint8_t>, const Visitor&, std::stop_token = {}) const;
private:
    struct Impl;
    std::unique_ptr<Impl> file_;
};
}  // namespace wz
