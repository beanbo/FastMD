// Edit mode's file half (docs/EDIT-MODE.md §10): what the editor believes is on disk, the byte-exact encoding rules,
// the write itself and the recovery file that stands around it.
//
// No `g` and no window here - only the Win32 file API - so fastmd-edit-tests drives every path of it, faults included,
// on temporary files. The glue (edit.cpp) decides when to call it and what to show.
#pragma once
#include "doc.h"

// Save states, in the numbering of Q_EDIT_SAVE_STATE (§13.2). SaveSource answers with the error classes of §10.4.
enum SaveState : uint8_t { SS_SAVED, SS_PENDING, SS_SAVING, SS_BUSY, SS_DENIED, SS_READONLY, SS_MISSING, SS_CONFLICT,
                           SS_UNENCODABLE, SS_FAILED, SS_UNKNOWN, SS_OFF };

// The baseline (§10.1, §10.2): the text, bytes, encoding and identity believed to be on disk. It is set only from bytes
// just read and verified, or just written - never from a load that failed.
struct DiskState {
    bool valid = false;
    std::wstring text;
    UINT cp = CP_UTF8;              // 65001, 1200 (UTF-16 LE) or an ANSI code page's number - never CP_ACP
    std::string header;             // the byte-order mark as the file has it (0, 2, 3 or 5 bytes)
    uint64_t length = 0, hash = 0;  // byte length and FNV-1a-64 of all the bytes, header included
    uint32_t volume = 0;            // identity: volume serial number and file index
    uint64_t index = 0;
    FILETIME mtime{};
    uint64_t size = 0;
    DWORD attributes = 0;
    bool remote = false, cloud = false;
    uint32_t crlf = 0, lf = 0, cr = 0;  // the line ends of `text` (§7.2)
};

// the line end the editor writes where a line has none of its own (§7.2): the most frequent, ties CRLF then LF, LF
// for a file without any
const wchar_t* DiskEol(const DiskState& d);
void CountEols(const std::wstring& text, DiskState& d);
uint64_t Fnv64(const void* p, size_t n, uint64_t h = 14695981039346656037ull);
bool StatefulCodePage(UINT cp);  // ISO-2022, ISCII, UTF-7: their bytes cannot be rewritten in place

// §10.1: encodes text in cp, byte for byte what the file would hold. false = a character has no bytes of its own in
// cp (*bad = its offset, *reason = "UNENCODABLE" or "LONE_SURROGATE"), or the encoder failed ("ENCODER_ERROR").
bool EncodeText(UINT cp, const wchar_t* p, size_t n, std::string& out, size_t* bad, const char** reason);

// Reads the whole file in 1 MB chunks, the stamp and identity from the same handle (`d` gets volume, index, mtime,
// size, attributes, remote, cloud). SS_SAVED = read; SS_UNKNOWN = a short read or a size that changed meanwhile, never
// "empty" or "changed" (D5); otherwise the error class of the open.
SaveState ReadDisk(const wchar_t* path, std::string& bytes, DiskState* d, DWORD* err);

// The entry checks that need only the bytes (§10.1), in order: no NUL byte unless the file is BOM-detected UTF-16, not
// UTF-16 BE, UTF-16 of even length, not a stateful code page, and the byte-exact round trip header + Encode(text) ==
// bytes. `out` gets the text, code page, header, length, hash and line ends whatever the answer, so a caller can
// compare the text first. acp: the code page bytes that are not UTF-8 are read in (AnsiCodePage()).
enum DiskRefusal : uint8_t { DR_OK, DR_BINARY, DR_UTF16BE, DR_UTF16ODD, DR_STATEFUL, DR_LOSSY };
DiskRefusal DecodeDisk(const std::string& bytes, UINT acp, DiskState& out);

// ---- recovery files (§10.5): <volume:8 hex>-<file index:16 hex>-<pid>-<n>.rec, created new (never over another), a
// header (FMDREC2) and the bytes of one version of the file from pb to pe
// What the file on disk says about a recovery file found for it (ClassifyRecovery).
enum RecoveryVerdict : uint8_t {
    RV_TORN,       // the bytes around the saved range are that version's own and nothing wrote the file since: Restore
    RV_CHANGED,    // the file moved on since (or cannot be read): only a copy can be offered
    RV_DONE,       // the file holds what the save wrote: nothing was lost, the recovery file can go
    RV_UNTOUCHED,  // the file holds the version the recovery file was for: the save never began to write
};
struct RecoveryInfo {
    std::wstring file;                   // the recovery file
    std::wstring path;                   // the document it belongs to
    uint64_t preSize = 0, mtime = 0;     // the version it restores: its length and stamp (FILETIME ticks)
    uint64_t pb = 0, pe = 0;             // it holds that version's bytes [pb, pe) (pe == preSize: to the end)
    uint64_t prefixHash = 0;             // a hash of that version's bytes [0, pb) ...
    uint64_t suffixHash = 0;             // ... of [pe, preSize) ...
    uint64_t tailHash = 0;               // ... and of the ones it holds (editfile.cpp's RangeHash)
    uint64_t oldHash = 0;                // FNV-1a-64 of all of them (Fnv64, as the baseline's)
    UINT cp = 0;
    std::string header;
    DWORD pid = 0;                       // the process that wrote it, and when that process started (FILETIME ticks)
    uint64_t created = 0;
    bool hasResult = false;              // the file as the last save that used this one left it (a crash after that
    uint64_t newLen = 0, newHash = 0;    // lost nothing)
    uint64_t resultOff = 0;              // where that is kept in `file`
    uint64_t tailOff = 0, tailLen = 0;   // where the saved bytes start in `file`, and how many
    uint64_t written = 0;                // when the recovery file was last written (FILETIME ticks)
    RecoveryVerdict verdict = RV_TORN;
};
std::wstring RecoveryName(uint32_t volume, uint64_t index, DWORD pid, uint32_t n);
bool ReadRecovery(const std::wstring& file, RecoveryInfo& out);  // the header and the saved bytes checked (hashes)
// Leftovers for a file identity whose header names `path` (case-insensitively): skipped are the files of another
// FastMD process that is still running (the same pid and start time: it is saving, or holds it between flushes);
// this process's own are included. Oldest first.
std::vector<RecoveryInfo> FindRecovery(const std::wstring& dir, uint32_t volume, uint64_t index, const std::wstring& path);
// what the file's bytes and stamp now say about a leftover (the verdicts above)
RecoveryVerdict ClassifyRecovery(const RecoveryInfo& r, const std::string& bytes, uint64_t mtime);
// [Восстановить]: only for a torn file, checked again under an exclusive handle (else ERROR_INVALID_DATA and nothing
// written). The bytes it replaces go to a recovery file of its own first; then the saved bytes go back at pb, the old
// length is restored, and it is flushed.
bool RecoveryRestore(const RecoveryInfo& r, const wchar_t* target, const std::wstring& recoveryDir, DWORD* err);
// [Открыть копию]: the previous file rebuilt beside it as `out` - the current bytes up to pb, then the saved ones (and,
// for a save in place, the current ones after pe). `out` must not exist yet: a copy made earlier may be open (and
// edited) in another window, so it is never written over.
bool RecoveryRebuild(const RecoveryInfo& r, const wchar_t* current, const wchar_t* out);
// A flush point with a recovery file held between flushes (SaveResult::pending): the target is flushed, then the
// recovery file deleted. false = the flush failed and the recovery file stays.
bool RecoveryFlushPending(const RecoveryInfo& r, const wchar_t* target);
// A recovery file done with (its save went through, was rolled back or superseded) is deleted. A scanner - an
// antivirus, the indexer - that has the new file open without letting others delete it makes that fail for a moment:
// the file then goes on a list, is deleted again at the next save, search and flush point, and FindRecovery passes it
// over meanwhile. (Left as it was, once the document changed it read as an interrupted save: the strip, and every save
// refused - the final gate.)
void DropRecovery(const std::wstring& file);
void RetryDroppedRecovery();

// ---- the write (§10.3)
struct SaveRequest {
    const wchar_t* path = nullptr;
    const std::wstring* text = nullptr;  // the snapshot to write
    const DiskState* disk = nullptr;     // the baseline it was edited from (valid)
    std::wstring recoveryDir;            // ...\recovery\ ; the recovery file is written there around the write
    bool flushPoint = false;             // leave, close, session end, Ctrl+S: a local volume is flushed too
    bool fullProof = false;              // FASTMD_EDIT_SELFCHECK: the whole output is decoded back whatever its size
    const RecoveryInfo* pending = nullptr;  // the last save's SaveResult::pending, if it left one
    // The whole file written anew instead of the changed bytes only: in toCp with toHeader (the encoding strip's
    // "Save as UTF-8"), or in the baseline's own encoding when toCp is 0 (an overwrite of bytes that cannot be spliced).
    bool whole = false;
    UINT toCp = 0;
    std::string toHeader;
};
struct SaveResult {
    SaveState state = SS_FAILED;
    const char* reason = "";             // UNENCODABLE, LONE_SURROGATE, BOM_LOOKALIKE, ENCODER_ERROR, or what failed
    DWORD error = 0;
    uint32_t bad = UINT32_MAX;           // the first character that cannot be saved (offset in the snapshot)
    bool adopted = false;                // the file was re-encoded outside with the same text: `disk` is the new baseline
    DiskState disk;                      // SS_SAVED (or `adopted`): the baseline from now on
    std::wstring recoveryKept;           // the write failed and so did the rollback: this file holds the old bytes
    // Saves that are not flushed (a slow local volume between flush points) keep one recovery file standing for the
    // last flushed version: here when there is one (file not empty). The caller hands it to the next save and, at a
    // flush point, to RecoveryFlushPending.
    RecoveryInfo pending;
    double flushMs = -1;                 // the target's flush took this long (-1: not flushed)
};
SaveResult SaveSource(const SaveRequest& rq);

// ---- around edit mode (§10.4-§10.7, §10.11)
// The write probe at entry (D17): the file opened for writing and closed at once. SS_SAVED = writable, else the error
// class (SS_DENIED for a read-only file, a denied ACL, Controlled Folder Access - which says so once, before any typing).
SaveState WriteProbe(const wchar_t* path, DWORD* err);
// A file written whole under a temporary name beside it, flushed, then moved over the target (Save As: a new file, so
// the in-place rule does not apply). false = nothing was replaced. replace = false: an existing target is left alone
// (ERROR_ALREADY_EXISTS) - the recovery strip's copies.
bool WriteNewFile(const wchar_t* path, const std::string& bytes, DWORD* err, bool replace = true);
// The journal of unsaved edits (§10.6): recovery\<volume>-<index>-<pid>.unsaved, the whole source as UTF-16 after a
// header (FMDJRN1: the document's path, when, a hash of the text the disk held then, its code page, the writer). Written
// under a temporary name, flushed, moved into place; local files only.
struct JournalInfo {
    std::wstring file, path, text;
    uint64_t time = 0;                  // when it was written (FILETIME ticks)
    uint64_t diskHash = 0;              // Fnv64 of the UTF-16 text the disk held (the baseline's text)
    UINT cp = 0;
    DWORD pid = 0;
    uint64_t created = 0;               // the writer's start time: a live one is not offered
};
bool WriteJournal(const std::wstring& dir, uint32_t volume, uint64_t index, bool encrypted, const std::wstring& path,
                  uint64_t diskHash, UINT cp, const std::wstring& text, std::wstring* file);
// journals left for this file identity by processes that are gone (and this one's own), newest first
std::vector<JournalInfo> FindJournals(const std::wstring& dir, uint32_t volume, uint64_t index, const std::wstring& path);
constexpr uint32_t kDraftVolume = 0xFFFFFFFEu;
std::vector<JournalInfo> FindDraftJournals(const std::wstring& dir);
uint64_t TextHash(const std::wstring& t);  // Fnv64 of the UTF-16 units: what a journal compares the disk text with
// Recovery files, journals and kept disk versions older than 14 days go at edit entry (D22) - except those of the file
// being entered (names starting `keep`, its identity): the strip may be offering them right now.
void PurgeRecovery(const std::wstring& dir, uint32_t days, const std::wstring& keep);
std::wstring RecoveryPrefix(uint32_t volume, uint64_t index);  // "<volume>-<index>-", what every name for the file starts with
// "Overwrite the file with my edits": the disk's version is kept beside the recovery files until the document closes.
bool WriteTheirs(const std::wstring& dir, uint32_t volume, uint64_t index, const std::string& bytes, std::wstring* file);
std::wstring EditMutexName(uint32_t volume, uint64_t index);  // Local\FastMD.edit.<volume>-<index> (§10.11)

// FASTMD_TEST_FAIL_WRITE=<kind>[:<n>][,always][,norollback] (§13.5), read once. Tests of the core set it directly.
void SetFailWriteForTests(const wchar_t* spec);
// Tests: 0 = flush as measured (§10.3 step 7), 1 = a local volume is flushed at flush points only (as a slow one is)
void SetFlushPolicyForTests(int policy);
