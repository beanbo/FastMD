// No windows, registry, network or installer execution. Exercise the same parser and I/O as the viewer.
#include "staged_read.h"
#include "find_literal.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <utility>
#include <chrono>
#include <cstring>
#include <psapi.h>

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #expr); } while (0)
namespace mock {
enum Fault { None, Short, Flush, Close, Damage, Rename };
Fault fault;
BOOL Write(HANDLE f, LPCVOID p, DWORD n, LPDWORD count, LPOVERLAPPED ov) {
    return WriteFile(f, p, fault == Short ? n - 1 : n, count, ov);
}
BOOL Read(HANDLE f, LPVOID p, DWORD n, LPDWORD count, LPOVERLAPPED ov) {
    BOOL ok = ReadFile(f, p, n, count, ov);
    if (ok && *count && fault == Damage) ((char*)p)[0] ^= 1;
    return ok;
}
BOOL Sync(HANDLE f) { return fault != Flush && FlushFileBuffers(f); }
BOOL CloseFile(HANDLE f) { return CloseHandle(f) && fault != Close; }
BOOL Move(LPCWSTR a, LPCWSTR b, DWORD flags) { return fault != Rename && MoveFileExW(a, b, flags); }
}
#define WriteFile mock::Write
#define ReadFile mock::Read
#define FlushFileBuffers mock::Sync
#define CloseHandle mock::CloseFile
#define MoveFileExW mock::Move
#include "update_file.h"
#undef WriteFile
#undef ReadFile
#undef FlushFileBuffers
#undef CloseHandle
#undef MoveFileExW

// This target measures text and file handling. Formula rendering stays in the GUI tests.
bool TexAvailable() { return true; }
bool MermaidAvailable() { return true; }

namespace fs = std::filesystem;
namespace {
void Write(const fs::path& p, const std::string& data) {
    std::ofstream out(p, std::ios::binary);
    out.write(data.data(), data.size());
    out.close();
    CHECK(out);
}

void TestDownload(const fs::path& dir) {
    std::vector<uint8_t> body(65537, 'x');
    std::atomic<bool> closing{false};
    fs::path dest = dir / "FastMD-Setup.exe", other = dir / "unrelated.txt";
    Write(dest, "previous");
    Write(other, "untouched");
    for (auto fault : {mock::Short, mock::Flush, mock::Close, mock::Damage, mock::Rename}) {
        mock::fault = fault;
        CHECK(!update_file::Commit(dir.native(), body, true, closing));
        std::vector<uint8_t> contents;
        CHECK(ReadFileBytes(dest.c_str(), contents, 100) && std::string(contents.begin(), contents.end()) == "previous");
        CHECK(ReadFileBytes(other.c_str(), contents, 100) && std::string(contents.begin(), contents.end()) == "untouched");
        CHECK(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}) == 2);
    }
    mock::fault = mock::None;
    closing = true;
    CHECK(!update_file::Commit(dir.native(), body, true, closing));
    closing = false;
    auto installed = update_file::Commit(dir.native(), body, true, closing);
    CHECK(installed && installed->testOnly && installed->path == dest.native());
    CHECK(!DeleteFileW(dest.c_str()) && GetLastError() == ERROR_SHARING_VIOLATION);
    CHECK(!update_file::Commit(dir.native(), body, true, closing));  // second window
    std::vector<uint8_t> contents;
    CHECK(ReadFileBytes(dest.c_str(), contents, body.size()) && contents == body);
    installed.reset();
    CHECK(fs::remove(dest) && fs::remove(other));
}

void TestSearch() {
    std::mt19937 rnd(150);
    const std::wstring chars = L"aaabbbaЯя😀漢字#";
    for (size_t n = 0; n <= 256; ++n) {
        std::wstring s;
        for (size_t i = 0; i < n; ++i) s.push_back(chars[rnd() % chars.size()]);
        for (size_t length = 0; length < 25; ++length) {
            auto word = s.substr(rnd() % (n + 1), length);
            if (length % 3 == 2) word += L"😀";
            for (size_t i = 0; i <= n + 1; ++i) CHECK(FindLiteral(s, word, i) == s.find(word, i));
            CHECK(FindLiteral(s, word, std::wstring::npos) == s.find(word, std::wstring::npos));
        }
    }
    // A SIMD load at the final valid candidate may not read the following page.
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    auto* p = (char*)VirtualAlloc(nullptr, si.dwPageSize * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(p);
    DWORD old{};
    CHECK(VirtualProtect(p + si.dwPageSize, si.dwPageSize, PAGE_NOACCESS, &old));
    auto* end = (wchar_t*)(p + si.dwPageSize);
    std::fill_n(end - 64, 64, L'a');
    end[-1] = L'z';
    for (size_t n = 1; n <= 64; ++n) {
        std::wstring_view v(end - n, n);
        for (auto q : {L"az", L"aaaaaz", L"z", L"missing"}) CHECK(FindLiteral(v, q, 0) == v.find(q));
    }
    CHECK(VirtualFree(p, 0, MEM_RELEASE));
}

void TestReader(const fs::path& dir) {
    const auto path = dir / L"Тест с пробелами.md";
    std::string header = "# Title\r\n\r\n" + std::string(50000, 'x') + "\r\n\r\n";
    std::string contents = header + "# Other\n\n";
    contents.resize(staged::ProbeBytes - 2, 'b');
    contents += "😀\r\n";
    contents.resize(staged::MinimumFile + 7, 'c');
    for (auto bom : {std::string(), std::string("\xef\xbb\xbf")}) {
        auto body = bom + contents;
        Write(path, body);
        auto p = staged::TryPrefix(path.native());
        CHECK(p.reader && p.stamp.enc.header == bom.size() && p.stamp.size == body.size());
        std::wstring original, full = L"not published";
        DiskBytes info{};
        CHECK(ReadFileUtf16(path.c_str(), original, nullptr, nullptr, &info));
        CHECK(p.stamp.volume == info.volume && p.stamp.index == info.index);
        CHECK(p.text == original.substr(0, FindPrefixCut(original.data(), original.size(), staged::FirstChars)));
        std::stop_source stop;
        stop.request_stop();
        TextEncoding enc{};
        CHECK(staged::ReadAll(*p.reader, stop.get_token(), 1251, full, enc) == staged::Status::Cancelled);
        CHECK(full == L"not published");
        CHECK(staged::ReadAll(*p.reader, {}, 1251, full, enc) == staged::Status::Complete);
        CHECK(full == original && enc.header == bom.size() && enc.cp == CP_UTF8);
        const auto swap = dir / "replacement.md";
        Write(swap, std::string(body.size(), 'z'));
        CHECK(MoveFileExW(swap.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
        CHECK(staged::ReadAll(*p.reader, {}, 1251, full, enc) == staged::Status::Changed && full == original);
    }
    for (auto body : {std::string(), std::string("short"), std::string(staged::MinimumFile, 'x'),
                      std::string("\xff\xfe") + contents, std::string("\xff") + contents,
                      std::string("~~~\n") + contents, std::string(1, '\0') + contents}) {
        Write(path, body);
        CHECK(!staged::TryPrefix(path.native()).reader);
    }
    auto late = contents;
    late.resize(staged::ProbeBytes + 1, 'q');
    late.resize(staged::MinimumFile + 1, 'q');
    late.back() = '\xff';
    Write(path, late);
    auto p = staged::TryPrefix(path.native());
    std::wstring full;
    TextEncoding enc{};
    CHECK(p.reader && staged::ReadAll(*p.reader, {}, 1251, full, enc) == staged::Status::Complete);
    CHECK(enc.cp == 1251 && full.back() == L'я');
    CHECK(fs::remove(path));
    CHECK(staged::ReadAll(*p.reader, {}, 1251, full, enc) == staged::Status::Changed);

    // Neither a shortened file nor a new file under the same name is a continuation.
    Write(path, contents);
    auto old = staged::TryPrefix(path.native());
    CHECK(old.reader);
    fs::resize_file(path, 8192);
    full = L"keep";
    CHECK(staged::ReadAll(*old.reader, {}, 1251, full, enc) == staged::Status::Changed && full == L"keep");
    Write(path, contents);
    auto fresh = staged::TryPrefix(path.native());
    CHECK(fresh.reader && staged::ReadAll(*fresh.reader, {}, 1251, full, enc) == staged::Status::Complete);
    std::stop_source cancelled;
    auto token = cancelled.get_token();
    ParseOptions options;
    options.stop = &token;
    cancelled.request_stop();
    Doc model;
    CHECK(!ParseMarkdown(model, full.data(), full.size(), &options) && model.blocks.empty());
    std::wstring utf16(600000, L'Я');
    utf16.replace(0, 7, L"# T\r\rX\r");
    Write(path, std::string("\xFF\xFE") + std::string((char*)utf16.data(), utf16.size() * sizeof(wchar_t)));
    DiskBytes info{};
    CHECK(!staged::TryPrefix(path.native()).reader);
    CHECK(ReadFileUtf16(path.c_str(), full, nullptr, nullptr, &info) && full == utf16 && info.enc.cp == 1200);
    std::replace(contents.begin(), contents.end(), '\n', '\r');
    Write(path, contents);
    CHECK(!staged::TryPrefix(path.native()).reader);
    CHECK(ReadFileUtf16(path.c_str(), full, nullptr, nullptr, &info) && full.find(L'\n') == full.npos);
    CHECK(fs::remove(path));
}

using Clock = std::chrono::steady_clock;
double Millis(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Compile a separate loop for each algorithm, just as in find.cpp. Keep setup and the timed
// calls on the same machine code even when the compiler specializes the first invocation.
template<bool Fast>
__declspec(noinline) double Search(const std::wstring& text, const std::wstring& query,
                                   std::vector<size_t>& hits, size_t limit) {
    hits.clear();
    const auto start = Clock::now();
    size_t pos = 0;
    while (pos < text.size()) {
        pos = Fast ? FindLiteral(text, query, pos) : text.find(query, pos);
        if (pos == text.npos) break;
        hits.push_back(pos);
        if (hits.size() == limit) break;
        pos += query.size();
    }
    return Millis(start);
}

void MeasureSearch(const std::wstring& text, const std::wstring& query, const char* label) {
    std::vector<size_t> expected, found;
    const double first = Search<true>(text, query, found, SIZE_MAX);
    Search<false>(text, query, expected, SIZE_MAX);
    CHECK(expected == found);
    size_t total = found.size();
    constexpr size_t limit = 100000;  // FindMatches stops here. The check above compares all positions.
    std::vector<double> before, after;
    int runs = text.size() > 50000000 ? 9 : 15;
    for (int i = 0; i < runs; ++i) {
        if (i & 1) before.push_back(Search<false>(text, query, expected, limit));
        after.push_back(Search<true>(text, query, found, limit));
        if (!(i & 1)) before.push_back(Search<false>(text, query, expected, limit));
        CHECK(expected == found);
    }
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    printf("query=%s matches=%zu timed_matches=%zu first_all_ms=%.4f std_ms=%.4f fast_ms=%.4f\n",
           label, total, found.size(), first, before[runs / 2], after[runs / 2]);
}

void Profile(const wchar_t* path, bool editMap) {
    auto start = Clock::now();
    auto p = staged::TryPrefix(path);
    CHECK(p.reader);
    double prefixMs = Millis(start);
    std::wstring full;
    TextEncoding enc{};
    start = Clock::now();
    CHECK(staged::ReadAll(*p.reader, {}, 1251, full, enc) == staged::Status::Complete);
    double readMs = Millis(start);
    double oldMs;
    {
        std::wstring previous;
        DiskBytes info{};
        start = Clock::now();
        CHECK(ReadFileUtf16(path, previous, nullptr, nullptr, &info));
        auto cut = FindPrefixCut(previous.data(), previous.size(), staged::FirstChars);
        oldMs = Millis(start);
        CHECK(previous == full && info.enc.cp == enc.cp && info.enc.header == enc.header);
        CHECK(cut == p.text.size() && previous.compare(0, cut, p.text) == 0);
    }
    Doc model;
    start = Clock::now();
    CHECK(ParseMarkdown(model, full.data(), full.size()));
    double parseMs = Millis(start);
    PROCESS_MEMORY_COUNTERS memory{sizeof(memory)};
    CHECK(GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)));
    printf("bytes=%llu prefix=%zu total=%zu blocks=%zu old_ms=%.3f prefix_ms=%.3f read_ms=%.3f parse_ms=%.3f peak_MiB=%zu\n",
           p.reader->Size(), p.text.size(), full.size(), model.blocks.size(), oldMs, prefixMs, readMs, parseMs,
           memory.PeakWorkingSetSize >> 20);
    MeasureSearch(model.text, L"русский", "ru");
    MeasureSearch(model.text, L"Mixed script", "mixed");
    MeasureSearch(model.text, L"Markdown", "md");
    if (editMap) {
        model = Doc();
        ParseOptions options;
        options.wantMap = true;
        start = Clock::now();
        CHECK(ParseMarkdown(model, full.data(), full.size(), &options));
        double mapMs = Millis(start);
        CHECK(GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)));
        printf("map_ms=%.3f edit_blocks=%zu segments=%zu peak_with_map_MiB=%zu\n",
               mapMs, model.blocks.size(), model.segs.size(), memory.PeakWorkingSetSize >> 20);
    }
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc > 1) {
            bool editMap = std::wstring_view(argv[1]) == L"--edit-map";
            CHECK(!editMap || argc > 2);
            for (int i = editMap ? 2 : 1; i < argc; ++i) Profile(argv[i], editMap);
            return 0;
        }
        auto dir = fs::temp_directory_path() / (L"FastMD-io-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                                std::to_wstring(GetTickCount64()));
        CHECK(fs::create_directory(dir));
        TestDownload(dir);
        TestReader(dir);
        TestSearch();
        CHECK(fs::remove(dir));
        puts("PASS staged input, identity, cancellation, encodings, UTF-16 search and verified downloads");
        return 0;
    } catch (const std::exception& e) {
        fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
