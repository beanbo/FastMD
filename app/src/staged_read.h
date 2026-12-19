#pragma once
#include "doc.h"
#include <winzero/blocks.h>

namespace staged {
constexpr size_t MinimumFile = 1u << 20;
constexpr size_t ProbeBytes = 128u << 10;
constexpr size_t FirstChars = 48u << 10;

struct Prefix {
    std::unique_ptr<wz::BlockReader> reader;
    std::wstring text;
    DiskBytes stamp{};
};

// A preview is never a save baseline. A null reader asks the caller to use its original decoder.
Prefix TryPrefix(const std::wstring& path);
enum class Status { Complete, Changed, Cancelled, Failed };
Status ReadAll(const wz::BlockReader& file, std::stop_token stop, UINT acp,
               std::wstring& text, TextEncoding& encoding);
}  // namespace staged
