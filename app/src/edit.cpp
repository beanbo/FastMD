// Edit mode's glue (docs/EDIT-MODE.md §3.1): where the window-free core (editcore: mapping, operations, undo; editfile:
// encoding, the write, recovery) meets `g`. It holds the edit session - the caret in source space, the history, the
// save states - and runs entering and leaving, input, the model swap after every change, autosave with its retries,
// the conflict and adoption rules, the journal, the leave-document questions, the test hooks and the queries.
//
// Phase 1c built the swap, the baseline, the save and the recovery strip, which reading mode uses too (a ticked task
// box is a splice, a save and a swap, T2). Phase 2a adds the editor itself: the guards first (entry checks, the
// other-window mutex, the write probe, the leave-document rules, close and session end, conflicts, the modal queue, the
// journal), then the caret, navigation, typing, in-block Backspace / Delete, undo and autosave.
#include "app.h"
#include "editcore.h"
#include "editfile.h"
#include "html.h"
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>

namespace {
bool EnvOn(const wchar_t* name) {
    wchar_t v[8] = {};
    return GetEnvironmentVariableW(name, v, 8) > 0 && v[0] == L'1';
}
std::wstring EnvStr(const wchar_t* name) {
    wchar_t v[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(name, v, (DWORD)std::size(v));
    return n && n < std::size(v) ? std::wstring(v, n) : std::wstring();
}
// FASTMD_EDIT_SELFCHECK=1: the map is checked after every swap, and every save decodes its whole output (§13.5)
bool SelfCheckOn() {
    static const bool on = EnvOn(L"FASTMD_EDIT_SELFCHECK");
    return on;
}
bool HooksOn() { return EditTestHooks(); }
// FASTMD_CARET_STEADY=1: the caret is always drawn and never blinks, whatever the activation (T17)
bool CaretSteady() {
    static const bool on = EnvOn(L"FASTMD_CARET_STEADY");
    return on;
}
// FASTMD_EDIT_DEBOUNCE_CHARS: from this source length typing re-parses at most every 150 ms (§5.7; 0 = always)
uint32_t DeferChars() {
    static const uint32_t n = [] {
        std::wstring v = EnvStr(L"FASTMD_EDIT_DEBOUNCE_CHARS");
        return v.empty() ? 262144u : (uint32_t)wcstoul(v.c_str(), nullptr, 10);
    }();
    return n;
}
// FASTMD_AUTOSAVE_MS: the autosave delay (tests, T8)
DWORD AutosaveOverride() {
    static const DWORD ms = [] {
        std::wstring v = EnvStr(L"FASTMD_AUTOSAVE_MS");
        return v.empty() ? 0u : (DWORD)wcstoul(v.c_str(), nullptr, 10);
    }();
    return ms;
}

// FASTMD_TEST_ANSWER=leave:yes|no|cancel,leave2:…,rellinks:yes|no[,auto-dismiss:<ms>] (§13.5, T1): every question
// edit mode asks is answered from here - a kind not named answers cancel - so a test never waits on a message box;
// with auto-dismiss the real box is shown and cancelled after that long (modal re-entrancy).
struct TestAnswers { bool on = false; int leave = IDCANCEL, leave2 = IDCANCEL, rellinks = IDCANCEL; DWORD dismiss = 0; };
const TestAnswers& Answers() {
    static const TestAnswers a = [] {
        TestAnswers t;
        std::wstring v = EnvStr(L"FASTMD_TEST_ANSWER");
        if (v.empty()) return t;
        t.on = true;
        for (size_t at = 0; at <= v.size();) {
            size_t e = v.find(L',', at);
            if (e == std::wstring::npos) e = v.size();
            std::wstring item = v.substr(at, e - at);
            size_t c = item.find(L':');
            if (c != std::wstring::npos) {
                std::wstring k = item.substr(0, c), val = item.substr(c + 1);
                int ans = val == L"yes" ? IDYES : val == L"no" ? IDNO : IDCANCEL;
                if (k == L"leave") t.leave = ans;
                else if (k == L"leave2") t.leave2 = ans;
                else if (k == L"rellinks") t.rellinks = ans;
                else if (k == L"auto-dismiss") t.dismiss = (DWORD)wcstoul(val.c_str(), nullptr, 10);
            }
            at = e + 1;
        }
        return t;
    }();
    return a;
}

uint64_t Qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}
uint32_t Micros(uint64_t a, uint64_t b) {
    static const uint64_t f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return (uint64_t)q.QuadPart; }();
    return (uint32_t)((b - a) * 1000000 / f);
}

// the time of each swap, split as §5.8 asks: parse, carry + diff, install + layout (µs)
struct Sample { uint32_t parse, carry, install; };

// One save on the save worker (§10.3): sources of a million characters and more are written from a snapshot, off the
// UI thread; one at a time, and a flush point waits for it (without pumping) before it saves itself.
struct SaveJob {
    uint32_t serial = 0;
    std::wstring text, path, dir;
    DiskState disk;
    RecoveryInfo pending;
    bool hasPending = false, fullProof = false, flushPoint = false;
    SaveResult result;
    HANDLE thread = nullptr;
};

// what waits for the end of a modal loop (§10.10)
struct Deferred { UINT msg; WPARAM wp; LPARAM lp; };

const uint32_t kWorkerChars = 1u << 20;  // from here autosave runs on the save worker

struct Session {
    // ---- history, swaps, recovery (Phase 1c)
    UndoStack undo;                    // the document session's history (cleared by every load)
    SaveState saveState = SS_SAVED;    // what the last save (or the watcher, or the probe) found out
    uint32_t selfcheckFailures = 0;    // Q_MAP_SELFCHECK lp 1
    Sample ring[128] = {};
    uint32_t samples = 0;
    // §5.8's measure as written: from a typed character's WM_CHAR to the end of the next Present, the last 128 (µs)
    uint32_t keyRing[128] = {};
    uint32_t keySamples = 0;
    uint64_t charAt = 0;
    std::vector<RecoveryInfo> recovery;  // interrupted saves of the open file (the RECOVERY strip)
    RecoveryInfo pending;                // the recovery file standing for the last flush, while saves go unflushed
    // ---- the caret: source offsets are the truth (§6.1); the text positions are derived after every swap
    EditState st;
    TextPos focus{0, -1, -1}, anchor{0, -1, -1};
    uint16_t trail = 0;
    int dir = 1;                       // which way TextOfSrc resolves the caret after a change (after an insertion: +1)
    wchar_t pendingHigh = 0;           // a high surrogate waiting for its low half (§2.7)
    // ---- raw-while-typing (§6.9): what the model is parsed as while the caret stays where it was typed - an HTML block's
    // first `<` masked (the line reads as text), a picture or formula paragraph shown as its source
    std::vector<uint32_t> masks;
    std::vector<std::pair<uint32_t, uint32_t>> raw;
    // ---- entering and leaving
    HANDLE mutex = nullptr;            // Local\FastMD.edit.<volume>-<index> while editing (§10.11)
    DWORD enteredAt = 0;
    bool enteredByDouble = false;      // a third click right after it cancels the entry (UX-5)
    uint32_t entryReadPos = UINT32_MAX;  // ... and selects reading mode's paragraph at the double click's text position
    bool hintPending = false;          // the first entry's hint waits until that third click can no longer come
    uint32_t splicesSinceEntry = 0;
    DWORD leftAt = 0;                  // the Esc that left edit mode: the next one within 1 s never closes (UX-6)
    bool entryPending = false;         // asked for while a big document's full parse was running (§2.1)
    DWORD entryAskedAt = 0;
    EnterHow entryHow = ENTER_CARET;
    float entryX = 0, entryY = 0;
    float ctxX = 0, ctxY = 0;          // the right-click point of the reading context menu (CMD_EDIT_HERE)
    bool ctxValid = false;
    // ---- the bar's slide (§2.3, §12.1)
    float slideFrom = 0, slideTo = 0, maxComp = 0;
    float slideY = 0;                  // the scroll position the last step set, before the frame rounded it
    uint64_t slideT0 = 0;
    // ---- the caret's blink (§12.2)
    bool phaseOn = true, focused = false, sysCaret = false;
    uint32_t toggles = 0;
    // ---- saving (§10.3, §10.4)
    SaveJob* job = nullptr;
    uint32_t jobSerial = 0;
    bool saveArmed = false, retryArmed = false, journalArmed = false;
    int retryStep = 0;
    uint32_t toasted = 0;              // failure kinds already toasted this session (one toast per kind, D8)
    uint32_t failToasts = 0;           // how many (tests: Q_EDIT_SAVE_STATE lp 1)
    uint32_t lastBad = UINT32_MAX;     // the first character the last save could not encode
    std::string lastReason;
    std::wstring keptRecovery;         // a failed save kept the old bytes here (the status tooltip says so)
    DWORD lastSaveAt = 0;
    SaveState shownState = SS_SAVED, lastState = SS_SAVED;  // the status slot, and when its state last changed
    DWORD stateSince = 0;
    bool titleDirty = false;
    // ---- the strips' details
    uint64_t conflictDisk = 0, conflictOurs = 0;
    SaveState leaveWhy = SS_SAVED;
    std::wstring theirs;               // "Overwrite": the disk's version kept until the document closes
    // ---- the journal of unsaved edits (§10.6)
    std::wstring journalFile;          // this process's journal of the open file
    std::vector<JournalInfo> journals; // journals left for it (the RECOVERY strip, when no recovery file waits)
    uint64_t textHash = 0, textHashKey[4] = {};  // the hash a journal is checked against, and what it was taken of
    // ---- the modal queue (§10.10)
    std::vector<Deferred> deferred;
    bool closePending = false, restartPending = false;  // (the update's "Restart now", Phase 4 notes)
    bool themePending = false, fullDocPending = false, activatePending = false;  // what else waits for the loop's end
    DWORD activatedAt = 0;             // the last activation that looked at a read-only or missing file
    // ---- questions (Q_LAST_PROMPT)
    int lastPrompt = 0;
    uint32_t prompts = 0;
    // ---- UI Automation's events, raised when the typing or the moves pause (§12.8)
    bool uiaText = false, uiaSel = false;
    // ---- edit mode's file watch (§10.7)
    DWORD rereadMs = 0;
    uint32_t framesPartial = 0, framesFull = 0;  // Q_FRAME_STATS: the counts at the last query
} s;
bool g_autosaveHinted = false;         // the first splice of the process session says that edits save themselves

// ---- the open popup (§9.2): a source popup on an object, or the link / code-language popover with its field
struct Popup {
    PopupView view;                    // what editbar.cpp draws
    AtomBinding bind;                  // the source it edits, moved along with every change
    uint32_t lineBeg = 0, lineEnd = 0; // the lines that hold the object: every change of the session stays inside them
    std::wstring lines0;               // ... as they were: Esc puts them back, keeping makes one POPUP step of the rest
    std::wstring linesNow;             // ... as the popup last left them: when the source no longer holds them there, the
                                       // binding is off, and the popup writes nothing more (Phase 4 notes)
    EditState before;
    std::wstring applied[2];           // the fields' text last written into the source
    uint32_t previewSeq = 0, previewDone = 0;  // the preview worker's latest job, and the latest result taken
    std::wstring claimed;              // the render-table key it was last asked for
    std::string good;                  // the last source of the session that rendered (a failure shows it, outlined)
    bool confirmed = false;            // the link popover: a reference link's notice was seen, the next Enter changes it
    bool fresh = false;                // opened by an insert: Esc takes the insert back too, done goes on after it
    RECT posted[2] = {};               // where the fields were put last (client px)
    DWORD movedAt = 0;
} pop;
DWORD g_typedAt = 0;                   // the last keystroke that typed: the link bubble waits a second after it (§2.11)
bool g_rightClick = false;             // the press is a right click's: an object it lands on opens no popup

std::wstring RecoveryDir() {
    std::wstring d = DataDir();
    return d.empty() ? d : d + L"recovery\\";
}

// FNV-1a-32 over the UTF-16LE bytes of the text (Q_SRC_HASH; ui_smoke.py's src_hash computes the same)
uint32_t Fnv32(const std::wstring& t) {
    uint32_t h = 2166136261u;
    for (wchar_t c : t) {
        h = (h ^ (uint8_t)(c & 0xFF)) * 16777619u;
        h = (h ^ (uint8_t)(c >> 8)) * 16777619u;
    }
    return h;
}

bool HiddenIn(const Doc& d, const Block& b) {  // BlockHidden, for a Doc that is not installed yet
    if (!b.details || (b.details & 0x8000)) return false;
    uint32_t gi = (uint32_t)(b.details & 0x7FFF) - 1;
    return gi < d.detailsOpen.size() && !d.detailsOpen[gi];
}

// A carried layout draws its inline pictures by their index into the model: it stays only while those are the same.
bool SameImageIndices(const Doc& a, uint32_t i, const Doc& b, uint32_t j) {
    auto runs = [](const Doc& a, uint32_t ra, const Doc& b, uint32_t rb, uint32_t n) {
        for (uint32_t k = 0; k < n; k++)
            if ((a.runs[ra + k].flags & F_IMAGE) && a.runs[ra + k].image != b.runs[rb + k].image) return false;
        return true;
    };
    const Block& x = a.blocks[i];
    const Block& y = b.blocks[j];
    if (!runs(a, x.runOff, b, y.runOff, x.runCount)) return false;
    if (x.kind == BK_TABLE && x.aux < a.tables.size() && y.aux < b.tables.size()) {
        const Table& p = a.tables[x.aux];
        const Table& q = b.tables[y.aux];
        for (uint32_t c = 0; c < p.rows * p.cols; c++)
            if (!runs(a, a.cells[p.cellOff + c].runOff, b, b.cells[q.cellOff + c].runOff, a.cells[p.cellOff + c].runCount))
                return false;
    }
    return true;
}

// The first differing and the last equal offsets of two texts that share a prefix and a suffix of blocks: the part of
// the rendered text an edit replaced. false when the texts around it are not the same after all (then nothing that
// caches the text - find's lower-case copy, the selection - is carried).
struct TextSplit { uint32_t oldBeg, oldEnd, newBeg, newEnd; };
bool SplitText(const Doc& od, const Doc& nd, uint32_t p, uint32_t q, TextSplit& t) {
    uint32_t no = (uint32_t)od.blocks.size(), nn = (uint32_t)nd.blocks.size();
    t.oldBeg = p < no ? od.blocks[p].textOff : (uint32_t)od.text.size();
    t.newBeg = p < nn ? nd.blocks[p].textOff : (uint32_t)nd.text.size();
    t.oldEnd = q ? od.blocks[no - q].textOff : (uint32_t)od.text.size();
    t.newEnd = q ? nd.blocks[nn - q].textOff : (uint32_t)nd.text.size();
    if (t.oldBeg != t.newBeg || t.oldEnd < t.oldBeg || t.newEnd < t.newBeg ||
        od.text.size() - t.oldEnd != nd.text.size() - t.newEnd)
        return false;
    return od.text.compare(0, t.oldBeg, nd.text, 0, t.newBeg) == 0 &&
           od.text.compare(t.oldEnd, std::wstring::npos, nd.text, t.newEnd, std::wstring::npos) == 0;
}

bool SelfCheckNow(std::string* why) {
    if (g.doc.hasMap) return MapSelfCheck(g.doc, g.src, why);
    Doc m;  // reading mode parses without the map (§4.3): check a map parse of the same source
    m.baseDir = g.doc.baseDir;
    ParseOptions opt;
    opt.wantMap = true;
    ParseMarkdown(m, g.src.data(), g.src.size(), &opt);
    return MapSelfCheck(m, g.src, why);
}

uint32_t Percentile(std::vector<uint32_t> v, int pct) {
    if (v.empty()) return 0;
    for (size_t i = 1; i < v.size(); i++)  // at most 128 samples: an insertion sort is plenty
        for (size_t k = i; k > 0 && v[k - 1] > v[k]; k--) std::swap(v[k - 1], v[k]);
    return v[std::min(v.size() - 1, v.size() * pct / 100)];
}

template<class... Args>
std::wstring Format(StrId id, Args... args) {
    wchar_t b[1024];
    _snwprintf_s(b, _TRUNCATE, Tr(id), args...);
    return b;
}

// a byte count as the strips show it
std::wstring SizeText(uint64_t n) {
    wchar_t b[64];
    if (n < 1024) swprintf_s(b, Tr(S_ED_SIZE_B), (unsigned)n);
    else if (n < 1024 * 1024) swprintf_s(b, Tr(S_ED_SIZE_KB), n / 1024.0);
    else swprintf_s(b, Tr(S_ED_SIZE_MB), n / (1024.0 * 1024.0));
    return b;
}

std::wstring CodePageName(UINT cp) {
    CPINFOEXW info{};
    if (!GetCPInfoExW(cp, 0, &info)) return std::to_wstring(cp);
    // Windows pads the number with two blanks ("1251  (ANSI - кириллица)"): one reads better in a sentence
    std::wstring name;
    for (const wchar_t* p = info.CodePageName; *p; p++)
        if (*p != L' ' || name.empty() || name.back() != L' ') name += *p;
    return name;
}

// why a save failed, in the words of the strips and the questions (§2.5, §10.8)
const wchar_t* WhyText(SaveState st) {
    switch (st) {
    case SS_BUSY: return Tr(S_ED_WHY_BUSY);
    case SS_DENIED: case SS_READONLY: return Tr(S_ED_WHY_DENIED);
    case SS_MISSING: return Tr(S_ED_WHY_MISSING);
    case SS_CONFLICT: return Tr(S_ED_WHY_CONFLICT);
    case SS_UNENCODABLE: return Tr(S_ED_WHY_ENCODING);
    case SS_UNKNOWN: return Tr(S_ED_WHY_UNKNOWN);
    default: return Tr(S_ED_WHY_FAILED);
    }
}

// the character a save could not encode, as the strip quotes it
std::wstring BadCharText() {
    if (s.lastBad == UINT32_MAX || s.lastBad >= g.src.size()) return L"?";
    uint32_t n = s.lastBad + 1 < g.src.size() && g.src[s.lastBad] >= 0xD800 && g.src[s.lastBad] <= 0xDBFF ? 2 : 1;
    return g.src.substr(s.lastBad, n);
}

// ------------------------------------------------------------------------------------------------ questions (§10.8)
// A message box inside the modal scope, or the test's answer (FASTMD_TEST_ANSWER). kind: 1 LEAVE, 2 LEAVE2, 3 RELLINKS.
BOOL CALLBACK DismissOne(HWND h, LPARAM) {
    wchar_t cls[16];
    if (GetClassNameW(h, cls, 16) && !wcscmp(cls, L"#32770")) {
        PostMessageW(h, WM_COMMAND, IDCANCEL, 0);
        PostMessageW(h, WM_COMMAND, IDNO, 0);  // a Yes / No box has no Cancel
    }
    return TRUE;
}
DWORD WINAPI DismissBox(void* p) {
    Sleep((DWORD)(uintptr_t)p);
    EnumThreadWindows(GetWindowThreadProcessId(g.hwnd, nullptr), DismissOne, 0);
    return 0;
}
int Ask(int kind, const std::wstring& text, UINT buttons) {
    s.lastPrompt = kind;
    s.prompts++;
    const TestAnswers& a = Answers();
    if (a.on && !a.dismiss) {
        int ans = kind == 1 ? a.leave : kind == 2 ? a.leave2 : a.rellinks;
        if ((buttons & MB_TYPEMASK) == MB_YESNO && ans == IDCANCEL) ans = IDNO;
        return ans;
    }
    if (a.on && a.dismiss)
        if (HANDLE th = CreateThread(nullptr, 64 * 1024, DismissBox, (void*)(uintptr_t)a.dismiss, 0, nullptr)) CloseHandle(th);
    ModalScope modal;
    return MessageBoxW(g.hwnd, text.c_str(), L"FastMD", buttons | MB_ICONWARNING);
}
}  // namespace

bool EditTestHooks() {
    static const bool on = EnvOn(L"FASTMD_TEST_HOOKS");
    return on;
}

// ------------------------------------------------------------------------------------------------ the caret (§6, §12.2)
namespace {
bool InPhantom() { return s.st.phantom.kind != PH_NONE && s.st.phantom.in; }

// The phantom row (§6.7) as the view draws it: next to which block, how tall, where its caret stands - at the content
// edge of the container level it is in. It lives while the caret is in it or in its block; it goes otherwise.
void SyncPhantom() {
    Phantom& ph = s.st.phantom;
    int32_t pb = -1;
    if (ph.kind != PH_NONE && g.editing && g.doc.hasMap) {
        pb = PhantomBlock(g.doc, g.src, ph);
        if (pb < 0 || !PhantomAlive(g.doc, g.src, s.st, s.focus.block)) {
            ph = Phantom{};
            pb = -1;
        }
    }
    const Doc& d = g.doc;
    if (pb >= 0 && ph.kind == PH_AFTER) {  // after an HTML block drawn as several: after the last of them
        const BlockSrc& bs = d.blockSrc[pb];
        if ((bs.flags & BS_RAW) && bs.rawId >= 0)
            while ((size_t)pb + 1 < d.blocks.size() && d.blockSrc[pb + 1].rawId == bs.rawId) pb++;
    }
    float x = 0;
    if (pb >= 0) {
        float w;
        BlockBox((uint32_t)pb, &x, &w);  // a pending break: a line of the block itself
        if (ph.kind != PH_BREAK) {
            // the edge of the innermost container it is in: where a block directly inside that container starts
            x = TextLeft();
            int32_t ci = d.blockSrc[pb].container;
            int depth = 0;
            for (int32_t k = ci; k >= 0; k = d.containers[k].parent) depth++;
            for (; ci >= 0 && depth > ph.depth; depth--) ci = d.containers[ci].parent;
            if (ci >= 0) {
                const ContainerSrc& c = d.containers[ci];
                for (uint32_t k = c.firstBlock; k <= c.lastBlock && k < d.blocks.size(); k++)
                    if (d.blockSrc[k].container == ci && !(d.blockSrc[k].flags & BS_SYNTH)) {
                        BlockBox(k, &x, &w);
                        break;
                    }
            }
        }
    }
    // A styled row (§6.7) is as tall as its heading's line, and its caret stands after a list's marker or a quote's bar
    const uint8_t style = pb >= 0 && ph.kind != PH_BREAK ? ph.style : 0;
    float line = g.typo.lineH[style >= 1 && style <= 6 ? style : R_BODY], h = pb < 0 ? 0.f : ph.kind == PH_BREAK ? line : line + 16.f;
    if (style >= 7 && style <= 9) x += 32.f;
    else if (style == 10) x += 20.f;
    bool caret = pb >= 0 && ph.in;
    if (pb == g.phantomBlock && h == g.phantomH && (ph.kind == PH_BEFORE) == g.phantomBefore && x == g.phantomX &&
        caret == g.phantomCaret && style == g.phantomStyle)
        return;
    g.phantomStyle = style;
    g.phantomBlock = pb;
    g.phantomBefore = ph.kind == PH_BEFORE;
    g.phantomBreak = ph.kind == PH_BREAK;
    g.phantomCaret = caret;
    g.phantomH = h;
    g.phantomLine = line;
    g.phantomX = x;
    if (g.Y.size() == d.blocks.size()) RecomputeY();
    Invalidate();
}

// the caret's text position and everything view.cpp draws from, out of the session
void Publish() {
    if (g.sourceView) { g.srcCaret = s.st.focus; g.srcAnchor = s.st.anchor; }
    g.selFocus = s.focus.t;
    g.selAnchor = s.st.anchor == s.st.focus ? s.focus.t : s.anchor.t;
    g.caretBlock = s.focus.block;
    g.caretCell = s.focus.cell;
    g.caretTrail = s.trail;
    g.caretAff = s.st.lineAff;
    if (s.st.atom >= 0) {
        g.selAtomBlock = AtomBlockOf(g.doc, s.st.atom);
        g.selAtomImage = s.st.atom & kAtomBlock ? -1 : s.st.atom;
        g.selAnchor = g.selFocus;
    } else {
        g.selAtomBlock = g.selAtomImage = -1;
    }
    SyncPhantom();
}

// Where the caret is drawn, from where it is in the source (§6.4). Normalisation (F7): the caret goes to where typed
// text would really go - except in trailing blanks, which it stands in on purpose, and during a deferred burst.
void ResolveCaret(bool normalize) {
    if (!g.doc.hasMap) return;
    if (g.doc.blocks.empty()) {  // nothing left to stand in: typing starts the document again (OpType)
        s.focus = s.anchor = TextPos{0, -1, -1};
        s.trail = 0;
        s.st.atom = -1;
        Publish();
        return;
    }
    const uint32_t n = (uint32_t)g.src.size();
    s.st.focus = std::min(s.st.focus, n);
    s.st.anchor = std::min(s.st.anchor, n);
    uint16_t trail = 0;
    TextPos f = TextOfSrc(g.doc, g.src, s.st.focus, s.dir, &trail);
    if (f.block < 0) f = TextPos{0, 0, -1};
    // (a pending format keeps the caret where the command left it: out of a span it is being taken off, §8.2)
    if (normalize && !g.sourceView && !trail && s.st.burstBeg == UINT32_MAX && s.st.atom < 0 && !InPhantom() && !s.st.pendOn && !s.st.pendOff) {
        uint32_t k = SrcOfText(g.doc, g.src, f, MAP_CARET);
        if (k != UINT32_MAX && k <= n) {
            bool same = s.st.anchor == s.st.focus;
            s.st.focus = k;
            if (same) s.st.anchor = k;
        }
    }
    s.focus = f;
    s.trail = trail;
    if (s.st.anchor == s.st.focus) {
        s.anchor = f;
    } else {
        uint16_t tr = 0;
        s.anchor = TextOfSrc(g.doc, g.src, s.st.anchor, s.dir, &tr);
        if (s.anchor.block < 0) s.anchor = f;
    }
    if (s.st.atom >= 0 && AtomBlockOf(g.doc, s.st.atom) < 0) s.st.atom = -1;  // the atom is gone
    Publish();
}

// the hidden system caret follows the drawn one, for Magnifier and screen readers (§12.2)
void SystemCaret() {
    if (!s.sysCaret || !g.editing) return;
    float x, y, h;
    if (g.sourceView ? SourceRect(&x, &y, &h) : CaretPoint(g.selFocus, &x, &y, &h)) {
        float sc = Scale();
        SetCaretPos((int)std::lround(x * sc), (int)std::lround(y * sc));
    }
}

void UpdateCaretVisible() {
    bool v = g.editing && g.caretOn && s.st.atom < 0 && (CaretSteady() || (s.phaseOn && s.focused));
    if (v != g.caretVisible) {
        g.caretVisible = v;
        Invalidate();
    }
}

// the visible phase starts over on every key, click and move (§12.2)
void CaretRestart() {
    s.phaseOn = true;
    UpdateCaretVisible();
    UINT blink = GetCaretBlinkTime();
    if (g.editing && !CaretSteady() && blink != INFINITE && blink) SetTimer(g.hwnd, TIMER_CARET, blink, nullptr);
    else KillTimer(g.hwnd, TIMER_CARET);
    SystemCaret();
}

// The band [dy, dy + h) of the document is under the bar, a strip or the find bar, or below the window: the document
// moves by the overflow only, never re-centred (§12.1).
void RevealBand(float dy, float h) {
    float top = EditRevealTop(), target = g.scrollY;
    if (dy < g.scrollY + top) target = dy - top;
    else if (dy + h > g.scrollY + ViewH() - 48.f) target = std::min(dy - top, dy + h - ViewH() + 48.f);
    target = std::clamp(target, 0.f, MaxScroll());
    if (std::fabs(target - g.scrollY) > 0.5f) {
        g.userMoved = true;
        g.restoreBlock = -1;
        ScrollTo(target, false);
    }
}

}  // namespace

void RevealCaret() {
    if (g.sourceView) { SourceRevealCaret(); return; }
    if (!g.editing || g.doc.blocks.empty()) return;
    float cx = 0, dy, h;
    int32_t ab = s.st.atom >= 0 ? AtomBlockOf(g.doc, s.st.atom) : -1;
    if (ab >= 0 && (s.st.atom & kAtomBlock)) {
        EnsureLayout((uint32_t)ab);
        RecomputeY();
        dy = g.Y[ab];
        h = g.H[ab];
    } else if (g.phantomCaret && g.phantomBlock >= 0) {  // the phantom row (§6.7)
        EnsureLayout((uint32_t)g.phantomBlock);
        RecomputeY();
        dy = g.phantomY;
        h = g.phantomLine;
    } else if (!CaretGeomAt(g.selFocus, g.caretBlock, g.caretCell, &cx, &dy, &h, true)) {
        return;
    }
    RevealBand(dy, h);
    int32_t b = g.caretBlock;
    float vx, vw, cw;
    if (ab < 0 && b >= 0 && HScrollInfo((uint32_t)b, &vx, &vw, &cw)) {  // a code block or table wider than its box
        float cur = HScrollOf((uint32_t)b), x = cx - vx + cur;
        if (x < cur + 24.f || x > cur + vw - 64.f) HScrollSet((uint32_t)b, x - vw * 0.35f);
    }
}

namespace {
// A screen reader hears about a change of the text or of the selection once the typing or the moves pause (§12.8):
// every change re-arms the timer, and its tick raises what is pending.
void UiaLater(bool text) {
    (text ? s.uiaText : s.uiaSel) = true;
    if (g.hwnd) SetTimer(g.hwnd, TIMER_EDIT_UI, 100, nullptr);
}

void RawLifetime();
void CaretMoved() {
    s.undo.BreakCoalescing();
    s.pendingHigh = 0;
    RawLifetime();  // raw-while-typing ends where the caret leaves what it holds (§6.9)
    CaretRestart();
    UiaLater(false);
    BarChanged();  // the style label follows the caret's block
}

// ---- caret stops (§6.2), in text order
bool HasStops(int32_t b) {
    const Doc& d = g.doc;
    if (b < 0 || (size_t)b >= d.blocks.size() || !d.hasMap) return false;
    const BlockSrc& bs = d.blockSrc[b];
    if (BlockHidden(d.blocks[b]) || (bs.flags & BS_SYNTH)) return false;
    if ((bs.flags & BS_RAW) && bs.rawId >= 0 && bs.rawId != b) return false;  // an HTML block is one stop, at its first
    return true;
}
// the text range a position lives in: its block's text, or its cell's
bool RangeOfPos(const TextPos& p, uint32_t* lo, uint32_t* hi) {
    const Doc& d = g.doc;
    if (p.block < 0 || (size_t)p.block >= d.blocks.size()) return false;
    const Block& b = d.blocks[p.block];
    if (b.kind == BK_TABLE && b.aux < d.tables.size()) {
        const Table& tb = d.tables[b.aux];
        if (p.cell < 0 || (uint32_t)p.cell >= tb.rows * tb.cols) return false;
        const Cell& c = d.cells[tb.cellOff + p.cell];
        *lo = c.textOff;
        *hi = c.textOff + c.textLen;
        return true;
    }
    *lo = b.textOff;
    *hi = b.textOff + b.textLen;
    return true;
}
int32_t CellCount(int32_t b) {
    const Block& bl = g.doc.blocks[b];
    if (bl.kind != BK_TABLE || bl.aux >= g.doc.tables.size()) return 0;
    return (int32_t)(g.doc.tables[bl.aux].rows * g.doc.tables[bl.aux].cols);
}
TextPos CellEdge(int32_t b, int32_t c, bool end) {
    const Cell& cell = g.doc.cells[g.doc.tables[g.doc.blocks[b].aux].cellOff + c];
    return TextPos{end ? cell.textOff + cell.textLen : cell.textOff, b, c};
}
// the first and last caret stops of a block
TextPos FirstStopOf(int32_t b) {
    const Block& bl = g.doc.blocks[b];
    if (CellCount(b)) return CellEdge(b, 0, false);
    return TextPos{bl.textOff, b, -1};
}
TextPos LastStopOf(int32_t b) {
    const Block& bl = g.doc.blocks[b];
    if (int32_t n = CellCount(b)) return CellEdge(b, n - 1, true);
    if (IsAtomBlock(g.doc, b)) return TextPos{bl.textOff, b, -1};
    TextPos p{bl.textOff + bl.textLen, b, -1};
    while (p.t > bl.textOff && !CaretStop(g.doc, p)) p.t--;  // before a synthesized tail (the footnote's arrow)
    return p;
}
int32_t NextStopBlock(int32_t b, int dir) {
    for (int32_t i = b + dir; i >= 0 && (size_t)i < g.doc.blocks.size(); i += dir)
        if (HasStops(i)) return i;
    return -1;
}
TextPos DocFirst() {
    int32_t b = NextStopBlock(-1, 1);
    return b >= 0 ? FirstStopOf(b) : TextPos{0, -1, -1};
}
TextPos DocLast() {
    int32_t b = NextStopBlock((int32_t)g.doc.blocks.size(), -1);
    return b >= 0 ? LastStopOf(b) : TextPos{0, -1, -1};
}
// the atom stop of a block atom (an HTML block's first block)
TextPos AtomStop(int32_t b) {
    const BlockSrc& bs = g.doc.blockSrc[b];
    int32_t k = (bs.flags & BS_RAW) && bs.rawId >= 0 ? bs.rawId : b;
    return TextPos{g.doc.blocks[k].textOff, k, -1};
}
// the nearest caret stop to p, looking in dir first (0: either way)
TextPos SnapStop(TextPos p, int dir) {
    const Doc& d = g.doc;
    if (p.block < 0 || (size_t)p.block >= d.blocks.size()) return DocFirst();
    if (IsAtomBlock(d, p.block)) return AtomStop(p.block);
    if (!HasStops(p.block)) {
        int32_t b = NextStopBlock(p.block, dir < 0 ? -1 : 1);
        if (b < 0) b = NextStopBlock(p.block, dir < 0 ? 1 : -1);
        if (b < 0) return TextPos{0, -1, -1};
        return dir < 0 ? LastStopOf(b) : FirstStopOf(b);
    }
    if (CellCount(p.block) && p.cell < 0) {  // a table position names its cell
        for (int32_t c = 0; c < CellCount(p.block); c++) {
            TextPos q = CellEdge(p.block, c, false);
            uint32_t lo = q.t, hi = CellEdge(p.block, c, true).t;
            if (p.t >= lo && p.t <= hi) { p.cell = c; break; }
        }
        if (p.cell < 0) p = FirstStopOf(p.block);
    }
    if (CaretStop(d, p)) return p;
    uint32_t lo, hi;
    if (!RangeOfPos(p, &lo, &hi)) return FirstStopOf(p.block);
    p.t = std::clamp(p.t, lo, hi);
    for (uint32_t k = 1; k <= hi - lo + 1; k++) {
        int first = dir ? dir : 1;
        for (int sgn : {first, -first}) {
            int64_t t = (int64_t)p.t + sgn * (int64_t)k;
            if (t < lo || t > hi) continue;
            TextPos q{(uint32_t)t, p.block, p.cell};
            if (CaretStop(d, q)) return q;
        }
    }
    return FirstStopOf(p.block);
}

// ---- the cluster function of the app (§6.2): DirectWrite's clusters of the layout that draws the caret's text
struct ClusterCtx { int32_t block, cell; };
uint32_t AppClusters(const std::wstring& text, uint32_t pos, int dir, void* ctx) {
    const ClusterCtx* c = (const ClusterCtx*)ctx;
    if (!c || c->block < 0 || (size_t)c->block >= g.doc.blocks.size() || (size_t)c->block >= g.cache.size())
        return GraphemeLite(text, pos, dir, nullptr);
    const Block& b = g.doc.blocks[c->block];
    BlockLayout* L = EnsureLayout((uint32_t)c->block);
    IDWriteTextLayout* tl = nullptr;
    uint32_t off = b.textOff, len = b.textLen;
    if (b.kind == BK_TABLE && L->table && c->cell >= 0 && (size_t)c->cell < L->table->cells.size()) {
        tl = L->table->cells[c->cell];
        const Cell& cell = g.doc.cells[g.doc.tables[b.aux].cellOff + c->cell];
        off = cell.textOff;
        len = cell.textLen;
    } else if (b.kind == BK_TEXT || b.kind == BK_CODE) {
        tl = L->text;
    }
    UINT32 n = 0;
    if (!tl || tl->GetClusterMetrics(nullptr, 0, &n) != E_NOT_SUFFICIENT_BUFFER || !n) return GraphemeLite(text, pos, dir, nullptr);
    std::vector<DWRITE_CLUSTER_METRICS> m(n);
    if (FAILED(tl->GetClusterMetrics(m.data(), n, &n))) return GraphemeLite(text, pos, dir, nullptr);
    uint32_t sum = 0;
    for (UINT32 k = 0; k < n; k++) sum += m[k].length;
    if (sum != len || pos < off || pos > off + len) return GraphemeLite(text, pos, dir, nullptr);
    uint32_t at = off, prev = off;
    for (UINT32 k = 0; k < n; k++) {
        uint32_t next = at + m[k].length;
        if (dir > 0 && at <= pos && pos < next) return next;
        if (dir < 0 && at < pos && pos <= next) return at;
        prev = at;
        at = next;
    }
    (void)prev;
    return dir > 0 ? off + len : off;
}

ClusterCtx g_clusterCtx;
EditCtx Ctx() {
    g_clusterCtx = ClusterCtx{s.focus.block, s.focus.cell};
    EditCtx c{g.doc, g.src, g.eol.c_str(), AppClusters, &g_clusterCtx, GetTickCount64()};
    c.focusPos = s.focus;
    c.anchorPos = s.anchor;
    c.trail = s.trail;
    return c;
}

bool IsWordCh(wchar_t c) {
    WORD t = 0;
    GetStringTypeW(CT_CTYPE1, &c, 1, &t);
    return (t & (C1_ALPHA | C1_DIGIT)) || c == L'_' || (c >= 0xD800 && c <= 0xDFFF);
}
bool IsSpaceCh(wchar_t c) { return c == L' ' || c == L'\t' || c == L'\n' || c == 0xA0 || c == 0x3000; }

// ---- moves in text space (§6.8)
TextPos CharStep(TextPos p, int dir) {
    const Doc& d = g.doc;
    uint32_t lo, hi;
    if (IsAtomBlock(d, p.block) || !RangeOfPos(p, &lo, &hi)) {  // from an object block: the neighbouring stop
        int32_t b = NextStopBlock(p.block, dir);
        return b < 0 ? p : dir > 0 ? FirstStopOf(b) : LastStopOf(b);
    }
    if (dir > 0 ? p.t < hi : p.t > lo) {
        g_clusterCtx = ClusterCtx{p.block, p.cell};
        EditCtx c{d, g.src, g.eol.c_str(), AppClusters, &g_clusterCtx, 0};
        TextPos q{ClusterStep(c, p.t, dir, lo, hi), p.block, p.cell};
        while (!CaretStop(d, q) && (dir > 0 ? q.t < hi : q.t > lo)) q.t += dir;  // over an atom in one step
        if (CaretStop(d, q)) return q;
    }
    // over the edge: the next cell of a table, else the next block
    if (p.cell >= 0) {
        int32_t c = p.cell + dir;
        if (c >= 0 && c < CellCount(p.block)) return CellEdge(p.block, c, dir < 0);
    }
    int32_t b = NextStopBlock(p.block, dir);
    if (b < 0) return p;
    return dir > 0 ? FirstStopOf(b) : LastStopOf(b);
}
TextPos WordStep(TextPos p, int dir) {
    const std::wstring& t = g.doc.text;
    uint32_t lo, hi;
    if (IsAtomBlock(g.doc, p.block) || !RangeOfPos(p, &lo, &hi)) return CharStep(p, dir);
    uint32_t q = p.t;
    if (dir > 0) {
        if (q >= hi) return CharStep(p, 1);
        if (IsWordCh(t[q])) while (q < hi && IsWordCh(t[q])) q++;
        else while (q < hi && !IsWordCh(t[q]) && !IsSpaceCh(t[q])) q++;
        while (q < hi && IsSpaceCh(t[q])) q++;  // to the start of the next word, as Windows does
    } else {
        if (q <= lo) return CharStep(p, -1);
        while (q > lo && IsSpaceCh(t[q - 1])) q--;
        if (q > lo && IsWordCh(t[q - 1])) while (q > lo && IsWordCh(t[q - 1])) q--;
        else while (q > lo && !IsWordCh(t[q - 1]) && !IsSpaceCh(t[q - 1])) q--;
    }
    return SnapStop(TextPos{q, p.block, p.cell}, dir);
}
bool Before(const TextPos& a, const TextPos& b) {  // a comes before b in the text
    if (a.block != b.block) return a.block < b.block;
    if (a.cell != b.cell) return a.cell < b.cell;
    return a.t < b.t;
}
// The end of a line that wraps and the start of the next one are the same text position. The caret belongs to the line
// the reader aimed at (End, a click right of a line's end, ↓ into a shorter line): lineAff -1 draws it at the end of the
// upper line, after the character before it (§12.2) - never at the start of the next line, where it would jump to.
int8_t AffFor(const TextPos& q, float docY) {
    uint32_t lo, hi;
    if (IsAtomBlock(g.doc, q.block) || !RangeOfPos(q, &lo, &hi) || q.t <= lo || g.doc.text[q.t - 1] == L'\n') return 0;
    int8_t keep = g.caretAff;
    g.caretAff = 0;  // where the position is drawn by itself
    float x, y, h;
    bool ok = CaretGeomAt(q.t, q.block, q.cell, &x, &y, &h, true);
    g.caretAff = keep;
    return ok && y > docY + 0.5f ? -1 : 0;
}

// one visual line (or a page) up or down, keeping the column the caret started from; the gaps between blocks are
// skipped by probing at the next block's top or the previous block's bottom
TextPos LineStep(TextPos p, int dir, float page, int8_t* aff) {
    *aff = 0;
    float cx, dy, h;
    if (IsAtomBlock(g.doc, p.block)) {
        EnsureLayout((uint32_t)p.block);
        RecomputeY();
        cx = TextLeft();
        dy = g.Y[p.block];
        h = g.H[p.block];
    } else if (!CaretGeomAt(p.t, p.block, p.cell, &cx, &dy, &h, true)) {
        return p;
    }
    if (s.st.wantX < 0) s.st.wantX = cx;
    float x = s.st.wantX;
    float probe = page > 0 ? dy + dir * page : dir > 0 ? dy + h + 1.f : dy - 1.f;
    for (int tries = 0; tries < 24; tries++) {
        if (probe < 0 || probe > g.docH) break;
        DocHit hit;
        if (!HitTestDocAt(x, probe - g.scrollY, &hit) || hit.block < 0) break;
        if (hit.above) {  // in the gap above a block: its first line going down, the line before it going up
            int32_t b = hit.block;
            if (dir > 0) probe = g.Y[b] + 1.f;
            else {
                int32_t pb = b - 1;
                while (pb >= 0 && BlockHidden(g.doc.blocks[pb])) pb--;
                if (pb < 0) break;
                probe = g.Y[pb] + g.H[pb] - 1.f;
            }
            if (!HitTestDocAt(x, probe - g.scrollY, &hit) || hit.block < 0) break;
        }
        TextPos q = SnapStop(TextPos{hit.pos, hit.block, hit.cell}, dir);
        if (q.block >= 0 && (dir > 0 ? Before(p, q) : Before(q, p))) {
            *aff = AffFor(q, probe);
            return q;
        }
        probe += dir * std::max(6.f, h * 0.5f);
    }
    return dir > 0 ? DocLast() : DocFirst();
}
// the start or end of the caret's visual line (a table cell's start or end)
TextPos LineEdge(TextPos p, int dir, int8_t* aff) {
    *aff = 0;
    if (IsAtomBlock(g.doc, p.block)) return p;
    uint32_t lo, hi;
    if (p.cell >= 0 && RangeOfPos(p, &lo, &hi)) return SnapStop(TextPos{dir > 0 ? hi : lo, p.block, p.cell}, -dir);
    float cx, dy, h;
    if (!CaretGeomAt(p.t, p.block, p.cell, &cx, &dy, &h, true)) return p;
    DocHit hit;
    if (!HitTestDocAt(dir > 0 ? 1e6f : -1e6f, dy + h * 0.5f - g.scrollY, &hit) || hit.block != p.block) return p;
    TextPos q = SnapStop(TextPos{hit.pos, hit.block, hit.cell}, -dir);
    if (dir > 0) *aff = AffFor(q, dy + h * 0.5f);  // End stays on this line (and is the same again when pressed again)
    return q;
}
// a hard break right after p (§6.6): its blanks are the break, not trailing blanks the caret steps into
bool HardBreakAt(const TextPos& p) {
    return p.block >= 0 && p.t < g.doc.text.size() && g.doc.text[p.t] == L'\n' && g.doc.blocks[p.block].kind != BK_CODE;
}
}  // namespace

// Carry a resized table through a reparse, including edits to its body or insertions before it.
// In mapped documents the header's source line identifies the instance even when two tables look identical.
static void CarryTableWidths(const Doc& old, Doc& next, BlockDiff diff, uint32_t at, uint32_t removed, uint32_t inserted) {
    if (std::none_of(old.tables.begin(), old.tables.end(), [](const Table& t) { return !t.colWidths.empty(); })) return;
    const bool mapped = old.hasMap && next.hasMap;
    std::unordered_map<uint32_t, const Table*> byLine;
    if (mapped) {
        for (size_t i = 0; i < old.blocks.size(); i++) {
            const Block& b = old.blocks[i];
            if (b.kind != BK_TABLE || old.tables[b.aux].colWidths.empty()) continue;
            uint32_t line = old.blockSrc[i].line;
            if (at != UINT32_MAX && line >= at) {
                if (line < at + removed) continue;
                line = line - removed + inserted;
            }
            byLine.emplace(line, &old.tables[b.aux]);
        }
    }
    for (size_t i = 0; i < next.blocks.size(); i++) {
        const Block& b = next.blocks[i];
        if (b.kind != BK_TABLE) continue;
        const Table* from = nullptr;
        if (mapped) {
            auto it = byLine.find(next.blockSrc[i].line);
            if (it != byLine.end()) from = it->second;
        } else if (i < diff.p || i >= next.blocks.size() - diff.q) {
            size_t o = i < diff.p ? i : old.blocks.size() - (next.blocks.size() - i);
            if (old.blocks[o].kind == BK_TABLE) from = &old.tables[old.blocks[o].aux];
        }
        Table& to = next.tables[b.aux];
        if (!from || from->colWidths.empty() || to.cols != from->cols) continue;
        bool sameHeader = true;
        for (uint32_t col = 0; col < to.cols && sameHeader; col++) {
            const Cell& a = old.cells[from->cellOff + col];
            const Cell& z = next.cells[to.cellOff + col];
            sameHeader = old.text.compare(a.textOff, a.textLen, next.text, z.textOff, z.textLen) == 0;
        }
        if (sameHeader) to.colWidths = from->colWidths;
    }
}

// ------------------------------------------------------------------------------------------------ the swap (§5.5)
// A new model from the whole source, put in place of the old one so that whatever did not change stays exactly as it
// was: its layouts, heights, horizontal scroll and pictures, and the view does not move. at / oldLen / newLen: the
// source range the change replaced (at == UINT32_MAX: none, the entry parse). Nothing is pumped in here (R13).
// keepOld: the model before the change is handed back (typing checks what it rendered, §7.3).
void EditReparse(uint32_t at, uint32_t oldLen, uint32_t newLen, Doc* keepOld) {
    // 1. the splice primitive refuses both (and the reload timer waits for the modal loop), so neither can hold here
    if (g.fullPending || g.editModal > 0) DebugLog("EditReparse with the full parse pending or inside a modal");
    uint64_t t0 = Qpc();
    // 2. only the measure jobs read the model and stop within a block; the picture worker and the scaler hold their own
    JoinDocReaders();
    // 3. the whole source, always. Edit mode parses with the map; reading mode (a task tick, the test hook) without,
    // so it draws what a load would draw and "copy as Markdown" keeps its srcMap (§4.3)
    Doc nd;
    nd.baseDir = g.doc.baseDir;
    ParseOptions opt;
    opt.wantMap = true;
    if (!s.masks.empty()) opt.masks = &s.masks;  // raw-while-typing (§6.9)
    if (!s.raw.empty()) opt.raw = &s.raw;
    ParseMarkdown(nd, g.src.data(), g.src.size(), g.editing ? &opt : nullptr);
    uint64_t t1 = Qpc();
    // 4. pictures the render table knows are shown at once; a formula being typed keeps its old picture
    uint32_t editBeg = at, oldEnd = at == UINT32_MAX ? 0 : at + oldLen, newEnd = at == UINT32_MAX ? 0 : at + newLen;
    CarryRenders(g.doc, nd, editBeg, oldEnd, newEnd);
    if (nd.detailsOpen.size() == g.doc.detailsOpen.size()) nd.detailsOpen = g.doc.detailsOpen;
    // 5. the blocks that lay out the same before and after the change
    const uint32_t nOld = (uint32_t)g.doc.blocks.size(), nNew = (uint32_t)nd.blocks.size();
    BlockDiff df = DiffBlocks(g.doc, nd);
    CarryTableWidths(g.doc, nd, df, at, oldLen, newLen);
    const uint32_t p = df.p, q = df.q;
    uint64_t t2 = Qpc();

    // 6. What keeps the view in place, on the old geometry: the view's top when the change is below it (A), the first
    // changed block when it is the top one (B), else the first unchanged block after the change that is on screen (C).
    // In edit mode the top is where the bar, a strip and the find bar end.
    const float top = g.editing ? EditRevealTop() : 0.f;
    int mode = 0;
    float pTop = 0, off = 0;
    uint32_t anchorNew = 0;
    if (!g.sourceView && nOld && g.Y.size() == nOld) {
        uint32_t a = std::min<uint32_t>(FirstVisible(g.scrollY + top), nOld - 1);
        if (a == p) {
            mode = 1;
            pTop = g.Y[p] - g.scrollY;
        } else if (a > p) {
            uint32_t u = std::max(a, nOld - q);
            if (u < nOld && g.Y[u] < g.scrollY + ViewH()) {
                mode = 2;
                anchorNew = u + nNew - nOld;
                off = g.scrollY - g.Y[u];
            }
        }
    }
    TextSplit ts{};
    bool textSame = SplitText(g.doc, nd, p, q, ts);

    // 7. The per-block state: prefix and suffix blocks keep theirs (a layout that shows inline pictures only while
    // their indices are unchanged), the middle is estimated and measured again.
    std::vector<BlockLayout*> cache(nNew, nullptr);
    std::vector<float> H(nNew, 0.f), hx(nNew, 0.f);
    std::vector<uint8_t> known(nNew, 0), middle(nNew, 0);
    bool hxMoved = false;
    for (uint32_t i = 0; i < nNew; i++) {
        bool pre = i < p, suf = i >= nNew - q;
        if (!pre && !suf) {
            middle[i] = 1;
            continue;
        }
        uint32_t o = pre ? i : i + nOld - nNew;
        if (nd.blocks[i].kind == BK_TABLE &&
            nd.tables[nd.blocks[i].aux].colWidths != g.doc.tables[g.doc.blocks[o].aux].colWidths) {
            middle[i] = 1;
            continue;
        }
        if (o < g.cache.size() && g.cache[o]) {
            if (SameImageIndices(g.doc, o, nd, i)) cache[i] = g.cache[o];
            else delete g.cache[o];
            g.cache[o] = nullptr;
        }
        H[i] = o < g.H.size() ? g.H[o] : 0.f;
        known[i] = o < g.known.size() ? g.known[o] : 0;
        hx[i] = o < g.hx.size() ? g.hx[o] : 0.f;
        hxMoved |= hx[i] != 0 && o != i;
    }
    for (uint32_t o = p; o < nOld - q && o < g.hx.size(); o++) hxMoved |= g.hx[o] != 0;
    ClearLayoutCache();  // what is left are the old middle's layouts

    // 8. Install. The Doc object stays where it is, so a carried InlineImage (it points at g.doc) stays valid.
    Doc old = std::move(g.doc);
    g.doc = std::move(nd);
    if (g.sourceView) SourceIndexLines();
    g.cache.swap(cache);
    g.H.swap(H);
    g.known.swap(known);
    g.hx.swap(hx);
    g.Y.assign(nNew, 0.f);
    g.cachedCount = 0;
    for (uint32_t i = 0; i < nNew; i++) {
        if (g.cache[i]) g.cachedCount++;
        if (!middle[i]) continue;
        const Block& b = g.doc.blocks[i];
        if (HiddenIn(g.doc, b)) {
            g.H[i] = 0.f;
            g.known[i] = 1;
            continue;
        }
        bool exact = false;
        g.H[i] = BlockHeightEstimate(g.doc, g.typo, b, LayoutWidthFor(b, g.textW, g.wideW), &exact);
        g.known[i] = exact;  // an exact estimate needs no measuring (InitGeometry's rule)
    }
    float tw = g.textW, ww = g.wideW;
    UpdateColumns();  // the outline docks only while the document has headings
    bool relaid = std::fabs(tw - g.textW) > 0.1f || std::fabs(ww - g.wideW) > 0.1f;
    if (relaid) InitGeometry();  // the widths moved after all: Relayout()'s way
    // 9. The caret's block is laid out now (the paint path never lays out), then the anchor is applied.
    RecomputeY();
    if (g.editing) {
        ResolveCaret(true);
        if (g.caretBlock >= 0 && (size_t)g.caretBlock < g.cache.size() && !g.cache[g.caretBlock]) {
            float h0 = g.H[g.caretBlock];
            EnsureLayout((uint32_t)g.caretBlock);
            if (g.H[g.caretBlock] != h0) RecomputeY();
        }
    }
    // 10. the anchor on the new geometry; a glide in flight stops where it is
    if (!relaid && mode == 1 && p < nNew) g.scrollY = g.Y[p] - pTop;
    else if (!relaid && mode == 2 && anchorNew < nNew) g.scrollY = g.Y[anchorNew] + off;
    g.scrollY = std::clamp(g.scrollY, 0.f, MaxScroll());
    g.targetY = g.scrollY;
    g.animating = false;
    uint64_t t3 = Qpc();

    // 11. Bookkeeping. Index-keyed hover and focus state points at blocks that may not be there any more.
    g.jobsPending = 0;
    g.docSerial++;
    g.editSerial++;
    if (g.sourceView) g.lowerText.clear();
    if (!g.lowerText.empty()) {  // find's lower-case copy: the middle replaced, not rebuilt (R16)
        if (textSame && g.lowerText.size() == old.text.size()) {
            g.lowerText.replace(ts.oldBeg, ts.oldEnd - ts.oldBeg, ToLower(g.doc.text.substr(ts.newBeg, ts.newEnd - ts.newBeg)));
            if (g.lowerText.size() != g.doc.text.size()) g.lowerText.clear();
        } else {
            g.lowerText.clear();
        }
    }
    if (g.findOpen && !g.findQuery.empty()) {  // (texts that differ around the edit: the current match is kept by offset)
        if (g.sourceView) FindRefresh(editBeg, oldEnd, newEnd);
        else if (textSame) FindRefresh(ts.oldBeg, ts.oldEnd, ts.newEnd);
        else FindRefresh(UINT32_MAX, UINT32_MAX, UINT32_MAX);
    }
    g.hoverLink = g.hoverCode = g.hoverHBlock = g.dragHBlock = g.hbarFlash = g.hoverHeading = -1;
    g.dragTableBlock = g.hoverTableBlock = -1;
    g.tcolStartWidths.clear();
    g.hoverTask = g.downTask = g.focusLink = g.ctxLink = g.ctxImage = g.tocHover = -1;
    g.restoreBlock = -1;
    g.userMoved = true;
    if (hxMoved) g.hxSerial++;
    // 12. The selection: edit mode derived it from the source caret above; reading mode keeps it where the text around
    // it is the same.
    if (!g.editing) {
        auto move = [&](uint32_t t) -> uint32_t {
            if (!textSame) return std::min<uint32_t>(t, (uint32_t)g.doc.text.size());
            if (t <= ts.oldBeg) return t;
            if (t >= ts.oldEnd) return t - ts.oldEnd + ts.newEnd;
            return ts.newBeg;
        };
        g.selAnchor = move(g.selAnchor);
        g.selFocus = move(g.selFocus);
    }
    // 13. sources the table has not seen go to the picture worker
    StartImages();
    // 14. a screen reader hears about it once the typing pauses
    UiaLater(true);
    // 15.
    if (SelfCheckOn()) {
        std::string why;
        if (!SelfCheckNow(&why)) {
            s.selfcheckFailures++;
            DebugLog("map self-check failed after an edit: %s", why.c_str());
        }
    }
    if (!g.editing) MeasureUnknown();  // edit mode measures after a pause in typing (TIMER_EDIT_IDLE)
    // 16.
    s.ring[s.samples++ % std::size(s.ring)] = Sample{Micros(t0, t1), Micros(t1, t2), Micros(t2, t3)};
    if (keepOld) *keepOld = std::move(old);
    Invalidate();
}

// ------------------------------------------------------------------------------------------------ splice (§7.1)
// From here on the glue runs once per key, click, command, timer or save - never in a loop over the document's blocks as
// the swap above does - so nothing is inlined, for size (§1 principle 3; see editcore.cpp's operations).
#pragma inline_depth(0)
bool EditSplice(uint32_t at, uint32_t len, std::wstring text) {
    // the full parse of a big document reads g.src on its thread; the error document is not the file; inside a modal
    // loop (a sent WM_COPYDATA arrives there too) whoever opened it holds on to the model (§10.10)
    if (g.fullPending || g.loadFailed || !g.HasDocument() || g.editModal > 0) return false;
    if (at > g.src.size() || len > g.src.size() - at || SpliceSplits(g.src, at, len)) {
        DebugLog("splice refused: %u+%u would cut a character or a line end in two", at, len);
        ShowToast(Tr(S_ED_REFUSED), 3000);
        return false;
    }
    for (size_t i = 0; i < text.size(); i++) {  // a lone surrogate typed or pasted becomes U+FFFD; the file's own stay
        bool pair = i + 1 < text.size() && text[i] >= 0xD800 && text[i] <= 0xDBFF && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF;
        if (pair) i++;
        else if (text[i] >= 0xD800 && text[i] <= 0xDFFF) text[i] = 0xFFFD;
    }
    g.src.replace(at, len, text);
    return true;
}

// ------------------------------------------------------------------------------------------------ baseline and save
bool EditDirty() { return g.disk.valid && g.src != g.disk.text; }

BaselineResult EditBaseline(SaveState* st) {
    *st = SS_SAVED;
    if (g.disk.valid) return BL_OK;
    if (g.path.empty() || g.loadFailed || g.fullPending) return BL_REFUSED;
    std::string bytes;
    DWORD e = 0;
    DiskState d;
    *st = ReadDisk(g.path.c_str(), bytes, &d, &e);
    if (*st != SS_SAVED) return BL_UNREADABLE;
    DiskRefusal dr = DecodeDisk(bytes, AnsiCodePage(), d);
    if (dr == DR_UTF16BE) return BL_REFUSED;  // not decoded at all: nothing to compare
    if (d.text != g.src) return BL_CHANGED;   // it is not what the window shows (a reload comes first)
    if (dr != DR_OK) {
        DebugLog("baseline refused: %d", (int)dr);
        return BL_REFUSED;
    }
    d.valid = true;
    g.disk = std::move(d);
    g.eol = DiskEol(g.disk);
    return BL_OK;
}

// What the file on disk says about each recovery file on the strip; the ones of a save that went through (or never
// wrote a byte) are deleted without a word.
static void ClassifyLeftovers() {
    std::string bytes;
    DiskState now;
    DWORD e = 0;
    bool read = ReadDisk(g.path.c_str(), bytes, &now, &e) == SS_SAVED;
    uint64_t mtime = FileTimeU64(now.mtime);
    for (size_t i = 0; i < s.recovery.size();) {
        RecoveryInfo& r = s.recovery[i];
        r.verdict = read ? ClassifyRecovery(r, bytes, mtime) : RV_CHANGED;
        if (r.verdict == RV_DONE || r.verdict == RV_UNTOUCHED) {
            DebugLog("recovery file of a save that %s: deleted", r.verdict == RV_DONE ? "went through" : "never wrote");
            DropRecovery(r.file);
            s.recovery.erase(s.recovery.begin() + i);
        } else {
            i++;
        }
    }
}

namespace {
// what a save's result means for the baseline, the stamp and the recovery strip (both the synchronous save and the
// worker's end here)
SaveState TakeResult(SaveResult& r) {
    DebugLog("save: state %d (%s), error %lu, flush %.2f ms", (int)r.state, r.reason, r.error, r.flushMs);
    s.pending = std::move(r.pending);
    s.lastBad = r.bad;
    s.lastReason = r.reason;
    if (r.state == SS_SAVED || r.adopted) {
        g.disk = std::move(r.disk);
        if (r.adopted) g.eol = DiskEol(g.disk);  // re-encoded outside: its line ends from now on (D13)
    }
    if (r.state == SS_SAVED) {
        // our own write: the watcher sees the stamp it left and does not reload
        g.fileTime = g.disk.mtime;
        g.fileSize = g.disk.size;
        g.saves++;
        s.lastSaveAt = GetTickCount();
    }
    if (!r.recoveryKept.empty()) {
        // The write failed half-way and so did putting the old bytes back: the recovery file is now the only copy of
        // them. It goes on the strip at once (§10.3 step 9), not only at the next open.
        s.keptRecovery = r.recoveryKept;
        RecoveryInfo ri;
        if (ReadRecovery(r.recoveryKept, ri)) {
            s.recovery.push_back(std::move(ri));
            ClassifyLeftovers();
        }
        if (!s.recovery.empty()) StripShow(STRIP_RECOVERY);
    }
    return r.state;
}

SaveState SaveWith(bool flushPoint, bool whole, UINT toCp, const std::string& toHeader) {
    if (!g.disk.valid) return SS_FAILED;
    if (g.untitled) return s.saveState = SS_MISSING;
    if (g.src == g.disk.text && !whole) {  // equal bytes are never written (UX-5); a flush point still flushes
        if (flushPoint) EditLeaveDocument();
        return s.saveState = SS_SAVED;
    }
    // An interrupted save of this file waits on the strip: nothing is written until the reader has chosen what to do
    // with it - its recovery file may be the only copy of the bytes it holds, and a torn file is no baseline.
    if (!s.recovery.empty()) {
        DebugLog("save refused: a recovery file of this file is waiting on the strip");
        return s.saveState = SS_FAILED;
    }
    SaveRequest rq;
    rq.path = g.path.c_str();
    rq.text = &g.src;
    rq.disk = &g.disk;
    rq.recoveryDir = RecoveryDir();
    rq.flushPoint = flushPoint;
    rq.fullProof = SelfCheckOn();
    rq.pending = s.pending.file.empty() ? nullptr : &s.pending;
    rq.whole = whole;
    rq.toCp = toCp;
    rq.toHeader = toHeader;
    SaveResult r = SaveSource(rq);
    return s.saveState = TakeResult(r);
}
}  // namespace

SaveState EditSave(bool flushPoint) { return SaveWith(flushPoint, false, 0, std::string()); }

void EditPushStep(EditStep step) {
    if (s.undo.Depth() + s.undo.RedoDepth() == 0) return;  // reading mode adds to a history only where there is one
    s.undo.Push(std::move(step), GetTickCount64());
}

// ------------------------------------------------------------------------------------------------ saving states (§10.4)
namespace {
bool Paused(SaveState st) {  // no autosave until the reader acts: the strip says what
    return st == SS_CONFLICT || st == SS_UNENCODABLE || st == SS_READONLY || st == SS_DENIED || st == SS_MISSING;
}
bool Failing(SaveState st) { return st != SS_SAVED && st != SS_PENDING && st != SS_SAVING && st != SS_OFF; }

void UpdateTitle(bool force) {
    bool d = EditDirty();
    if (!force && d == s.titleDirty) return;
    s.titleDirty = d;
    if (g.hwnd) SetWindowTextW(g.hwnd, WindowTitle().c_str());
}

// the status slot's state changed: PENDING and SAVING show only after 300 ms (UX-24), so a repaint then
void StatusTick() {
    // the leave strip speaks of unsaved edits: whatever made them go (a disk version loaded, an undo, a save), so does
    // the strip (Phase 4 notes)
    if (!EditDirty()) StripHide(STRIP_LEAVE);
    SaveState st = EditSaveState();
    if (st != s.lastState) {
        s.lastState = st;
        s.stateSince = GetTickCount();
        if ((st == SS_PENDING || st == SS_SAVING) && g.hwnd) SetTimer(g.hwnd, TIMER_EDIT_UI, 320, nullptr);
    }
    BarChanged();
    UpdateTitle(false);
    CrashPrivacy(g.editing || EditDirty());
}

DWORD AutosaveDelay() {
    if (DWORD o = AutosaveOverride()) return o;
    size_t n = g.src.size();
    DWORD ms = n < (1u << 20) ? 800 : n < (8u << 20) ? 2000 : 5000;
    if (g.disk.remote || g.disk.cloud) {  // at least 5 s between saves on remote or cloud files (D8)
        DWORD since = GetTickCount() - s.lastSaveAt;
        if (s.lastSaveAt && since < 5000) ms = std::max<DWORD>(ms, 5000 - since);
    }
    return ms;
}

void ArmAutosave() {
    if (!g.cfg.autosave || Paused(s.saveState) || !EditDirty() || !g.hwnd) return;
    if (g.untitled) return;  // no disk file yet: the untitled document is protected by its journal instead
    SetTimer(g.hwnd, TIMER_EDIT_SAVE, AutosaveDelay(), nullptr);
    s.saveArmed = true;
}

// The identity the open file's journals are named by (§10.6): the file's volume and index - or, for a file on a share,
// a hash of its path, since a server need not keep a file's index from one session to the next. The journal itself is
// written into the local data folder: a share's files are the ones whose saves fail, so they need it most (Phase 4)
void JournalId(uint32_t* vol, uint64_t* index) {
    *vol = g.disk.volume;
    *index = g.disk.index;
    if (g.disk.remote || IsNetworkPath(g.path)) {
        const std::wstring p = ToLower(g.path);
        *vol = 0xFFFFFFFFu;
        *index = Fnv64(p.data(), p.size() * sizeof(wchar_t));
    }
}

// the journal protects edits the real save does not (§10.6): autosave off or failing
void ArmJournal() {
    if (!EditDirty() || !g.hwnd) return;
    if (g.untitled) {  // the in-memory Ctrl+N document has no file: its journal is the only crash protection
        SetTimer(g.hwnd, TIMER_EDIT_JOURNAL, 3000, nullptr);
        s.journalArmed = true;
        return;
    }
    if (g.cfg.autosave && !Failing(s.saveState)) return;
    SetTimer(g.hwnd, TIMER_EDIT_JOURNAL, 3000, nullptr);
    s.journalArmed = true;
}

void DeleteJournal() {
    KillTimer(g.hwnd, TIMER_EDIT_JOURNAL);
    s.journalArmed = false;
    if (!s.journalFile.empty()) {
        DeleteFileW(s.journalFile.c_str());
        s.journalFile.clear();
    }
}

bool WriteJournalNow() {
    s.journalArmed = false;
    if (!EditDirty()) return false;
    uint32_t vol;
    uint64_t index;
    JournalId(&vol, &index);
    return WriteJournal(RecoveryDir(), vol, index, (g.disk.attributes & FILE_ATTRIBUTE_ENCRYPTED) != 0, g.path,
                        TextHash(g.disk.text), g.disk.cp, g.src, &s.journalFile);
}

void ToastOnce(SaveState st) {
    if (st != SS_BUSY || (s.toasted & (1u << st))) return;  // transient trouble: one toast per kind per session
    s.toasted |= 1u << st;
    s.failToasts++;
    ShowToast(Tr(S_ED_BUSY_TOAST), 3000);
}

void ArmRetry(SaveState st) {
    static const DWORD steps[] = {500, 1000, 2000, 4000, 8000};
    DWORD ms = st == SS_FAILED ? 15000 : s.retryStep < (int)std::size(steps) ? steps[s.retryStep] : 15000;
    s.retryStep++;
    if (g.hwnd) SetTimer(g.hwnd, TIMER_EDIT_RETRY, ms, nullptr);
    s.retryArmed = true;
}

// the bytes our text takes in the file's encoding (the conflict strip's "yours")
uint64_t OurSize() {
    std::string out;
    size_t bad;
    const char* why;
    if (!EncodeText(g.disk.cp, g.src.data(), g.src.size(), out, &bad, &why)) return g.src.size();
    return out.size() + g.disk.header.size();
}

// A save answered: the state, the strips, the retry and the journal follow (§10.4).
void Saved(SaveState st) {
    s.saveState = st;
    switch (st) {
    case SS_SAVED:
        s.retryStep = 0;
        KillTimer(g.hwnd, TIMER_EDIT_RETRY);
        s.retryArmed = false;
        s.keptRecovery.clear();
        for (int k : {STRIP_READONLY, STRIP_MISSING, STRIP_CONFLICT, STRIP_ENCODING, STRIP_LEAVE}) StripHide(k);
        if (!EditDirty()) DeleteJournal();
        else ArmAutosave();  // typed on while the worker saved
        break;
    case SS_BUSY: case SS_UNKNOWN: case SS_FAILED:
        ToastOnce(st);
        ArmRetry(st);
        break;
    case SS_DENIED: case SS_READONLY:
        StripShow(STRIP_READONLY);
        break;
    case SS_MISSING:
        StripShow(STRIP_MISSING);
        ArmRetry(st);
        break;
    case SS_CONFLICT: {
        std::string bytes;
        DWORD e = 0;
        if (ReadDisk(g.path.c_str(), bytes, nullptr, &e) == SS_SAVED) s.conflictDisk = bytes.size();
        s.conflictOurs = OurSize();
        StripShow(STRIP_CONFLICT);
        KillTimer(g.hwnd, TIMER_EDIT_SAVE);
        s.saveArmed = false;
        break;
    }
    case SS_UNENCODABLE:
        StripShow(STRIP_ENCODING);
        KillTimer(g.hwnd, TIMER_EDIT_SAVE);
        s.saveArmed = false;
        break;
    default: break;
    }
    if (Failing(st)) ArmJournal();
    StatusTick();
}

// ---- the save worker (§10.3)
DWORD WINAPI SaveWorker(void* p) {
    SaveJob* j = (SaveJob*)p;
    if (DWORD ms = TestSlowMs().save) Sleep(ms);
    SaveRequest rq;
    rq.path = j->path.c_str();
    rq.text = &j->text;
    rq.disk = &j->disk;
    rq.recoveryDir = j->dir;
    rq.flushPoint = j->flushPoint;
    rq.fullProof = j->fullProof;
    rq.pending = j->hasPending ? &j->pending : nullptr;
    j->result = SaveSource(rq);
    if (g.hwnd && !g.closing) PostMessageW(g.hwnd, WM_APP_SAVED, j->serial, 0);
    return 0;
}

bool StartJob(bool flushPoint) {
    if (g.untitled) return false;
    if (s.job || !s.recovery.empty()) return false;
    auto* j = new SaveJob;
    j->serial = ++s.jobSerial;
    j->text = g.src;
    j->path = g.path;
    j->dir = RecoveryDir();
    j->disk = g.disk;
    j->hasPending = !s.pending.file.empty();
    j->pending = s.pending;
    j->fullProof = SelfCheckOn();
    j->flushPoint = flushPoint;
    j->thread = CreateThread(nullptr, 256 * 1024, SaveWorker, j, 0, nullptr);
    if (!j->thread) {
        delete j;
        return false;
    }
    s.pending = RecoveryInfo();  // the job holds it now
    s.job = j;
    StatusTick();
    return true;
}

// a flush point waits for the save in flight (never pumping) and takes its result
void WaitJob(DWORD ms = INFINITE) {
    if (!s.job) return;
    if (WaitForSingleObject(s.job->thread, ms) != WAIT_OBJECT_0) return;
    SaveJob* j = s.job;
    s.job = nullptr;
    CloseHandle(j->thread);
    SaveState st = TakeResult(j->result);
    delete j;
    Saved(st);
}

// The save now. Big sources go to the worker unless this is a flush point; a flush point waits for a save in flight
// first. Returns the state the file is in afterwards (SS_SAVED = the disk holds the text).
SaveState SaveNow(bool flushPoint) {
    EditPopupCommit();  // (a popup's text first: every save is a commit point, D20)
    if (g.hwnd) KillTimer(g.hwnd, TIMER_EDIT_SAVE);
    s.saveArmed = false;
    if (flushPoint) WaitJob();
    else if (s.job) return SS_SAVING;
    if (!g.disk.valid) return SS_FAILED;
    if (!EditDirty()) {
        if (flushPoint) EditLeaveDocument();
        Saved(SS_SAVED);
        return SS_SAVED;
    }
    if (!flushPoint && g.src.size() >= kWorkerChars && StartJob(false)) return SS_SAVING;
    SaveState st = EditSave(flushPoint);
    Saved(st);
    return st == SS_SAVED && !EditDirty() ? SS_SAVED : st == SS_SAVED ? SS_PENDING : st;
}

// Everything that must be on disk now (leaving, Ctrl+S, Ctrl+E, F5): SS_SAVED, or why not.
SaveState Flush() {
    EditSync();
    return SaveNow(true);
}
}  // namespace

SaveState EditSaveState() {
    if (!EditDirty()) return SS_SAVED;
    if (s.job) return SS_SAVING;
    if (Failing(s.saveState)) return s.saveState;
    if (!g.cfg.autosave) return SS_OFF;
    return SS_PENDING;
}

SaveState EditStatusShown() {
    SaveState st = EditSaveState();
    if (st != s.lastState) {
        s.lastState = st;
        s.stateSince = GetTickCount();
    }
    // nothing new for the first 300 ms of an edit or a save: a quick save never flickers through "Not saved"
    if ((st == SS_PENDING || st == SS_SAVING) && GetTickCount() - s.stateSince < 300) return s.shownState;
    s.shownState = st;
    return st;
}

std::wstring EditStatusTip() {
    SaveState st = EditStatusShown();
    StrId id;
    switch (st) {
    case SS_SAVED: id = S_ED_ST_SAVED; break;
    case SS_PENDING: id = S_ED_ST_PENDING; break;
    case SS_SAVING: id = S_ED_ST_SAVING; break;
    case SS_BUSY: id = S_ED_ST_BUSY; break;
    case SS_DENIED: case SS_READONLY: id = S_ED_ST_DENIED; break;
    case SS_MISSING: id = S_ED_ST_MISSING; break;
    case SS_CONFLICT: id = S_ED_ST_CONFLICT; break;
    case SS_UNENCODABLE: id = S_ED_ST_ENCODING; break;
    case SS_UNKNOWN: id = S_ED_ST_UNKNOWN; break;
    case SS_OFF: id = S_ED_ST_OFF; break;
    default: id = S_ED_ST_FAILED; break;
    }
    std::wstring t = Tr(id);
    if (st == SS_FAILED && !s.keptRecovery.empty()) t += L". " + Format(S_ED_ST_RECOVERY_FMT, s.keptRecovery.c_str());
    return t;
}

bool EditCanUndo() { return g.editing && s.undo.Depth() > 0; }
bool EditCanRedo() { return g.editing && s.undo.RedoDepth() > 0; }

int EditStyleId() {
    if (!g.editing || s.focus.block < 0 || (size_t)s.focus.block >= g.doc.blocks.size()) return 0;
    // a phantom row is a new paragraph whatever block it stands next to (§6.7) - or a heading once styled as one
    if (InPhantom()) return s.st.phantom.style <= 6 ? s.st.phantom.style : 0;
    if (s.st.atom >= 0) return 9;
    const Block& b = g.doc.blocks[s.focus.block];
    const BlockSrc* bs = g.doc.blockSrc.size() == g.doc.blocks.size() ? &g.doc.blockSrc[s.focus.block] : nullptr;
    if (bs && (bs->flags & BS_FOOTNOTE)) return 10;
    if (bs && (bs->flags & BS_RAWTEXT)) return 11;  // raw-while-typing (§6.9)
    if (b.kind == BK_TABLE) return 8;
    if (b.kind == BK_CODE) return 7;
    if (b.kind == BK_TEXT && b.heading) return b.heading;
    return 0;
}

// ---- the context matrix (§8.1) and what the bar shows as on
namespace {
enum Where { W_NONE, W_TEXT, W_CODE, W_CELL, W_FOOTNOTE, W_ATOM, W_PHANTOM, W_RAW };
Where Context() {
    const Doc& d = g.doc;
    if (!g.editing || !d.hasMap || d.blockSrc.size() != d.blocks.size()) return W_NONE;
    if (InPhantom()) return W_PHANTOM;
    if (s.st.atom >= 0) return W_ATOM;
    int32_t b = s.focus.block;
    if (b < 0 || (size_t)b >= d.blocks.size()) return d.blocks.empty() ? W_TEXT : W_NONE;
    if ((d.blockSrc[b].flags & BS_RAWTEXT) || !s.masks.empty()) return W_RAW;  // raw-while-typing (§6.9)
    if (IsAtomBlock(d, b)) return W_ATOM;
    if (d.blocks[b].kind == BK_TABLE) return W_CELL;
    if (d.blocks[b].kind == BK_CODE) return W_CODE;
    return d.blockSrc[b].flags & BS_FOOTNOTE ? W_FOOTNOTE : W_TEXT;
}

// Q_EDIT_ACTIVE (§13.2): bits 0-4 the FMT_* at the caret - of the character before it (at a block's start the one after
// it), for a selection of every character in it that shows -, a pending format included; 8 bullet item, 9 numbered,
// 10 task, 11 quote, 12 table cell, 13 code block, 14 object, 15 phantom (its style's list or quote bit too), 16
// footnote, 17 link; bits 24-31 the style id. Kept until the text, the caret or a pending format changes (the bar asks
// for it on every frame).
uint32_t ActiveBits() {
    struct Key { uint32_t serial, anchor, focus, pend, ph; int32_t atom; uint32_t on; } k{g.editSerial, s.st.anchor, s.st.focus,
        (uint32_t)s.st.pendOn << 16 | s.st.pendOff, (uint32_t)s.st.phantom.style << 8 | s.st.phantom.kind << 1 | s.st.phantom.in,
        s.st.atom, g.editing ? 1u + (uint32_t)g.docSerial * 2 : 0u};
    static Key last{};
    static uint32_t bits = 0;
    if (!memcmp(&k, &last, sizeof k)) return bits;
    last = k;
    uint32_t b = 0;
    const Doc& d = g.doc;
    const int32_t bi = s.focus.block;
    if (!g.editing) b = 0;
    else if (InPhantom()) {
        const uint8_t style = s.st.phantom.style;
        b = 1u << 15 | (style >= 7 && style <= 10 ? 1u << (style + 1) : 0) | (s.st.pendOn & 0xF);
    } else if (bi >= 0 && (size_t)bi < d.blocks.size() && d.hasMap && d.blockSrc.size() == d.blocks.size()) {
        const Block& bl = d.blocks[bi];
        if (s.st.atom >= 0) b |= 1u << 14;
        bool item = false;
        for (int32_t k2 = d.blockSrc[bi].container; k2 >= 0 && (size_t)k2 < d.containers.size(); k2 = d.containers[k2].parent) {
            const ContainerSrc& c = d.containers[k2];
            if (c.kind == CT_ITEM && !item) {  // the innermost item
                item = true;
                b |= c.taskOff != UINT32_MAX ? 1u << 10 : c.delim ? 1u << 9 : c.bullet ? 1u << 8 : 0;  // (a task is a task)
            }
            if (c.kind == CT_QUOTE || c.kind == CT_ALERT) b |= 1u << 11;
        }
        if (bl.kind == BK_TABLE) b |= 1u << 12;
        if (bl.kind == BK_CODE) b |= 1u << 13;
        if (d.blockSrc[bi].flags & BS_FOOTNOTE) b |= 1u << 16;
        uint32_t lo = s.focus.t, hi = s.focus.t, rs = bl.textOff, re = bl.textOff + bl.textLen;
        if (bl.kind == BK_TABLE && s.focus.cell >= 0 && bl.aux < d.tables.size()) {
            const Cell& cl = d.cells[d.tables[bl.aux].cellOff + s.focus.cell];
            rs = cl.textOff;
            re = cl.textOff + cl.textLen;
        }
        if (s.st.anchor != s.st.focus && s.anchor.block >= 0) {
            lo = std::min(s.anchor.t, s.focus.t);
            hi = std::min(std::max(s.anchor.t, s.focus.t), lo + 20000);  // (a whole book selected: its start will do)
        }
        if (s.st.atom < 0)
            for (uint16_t f : {FMT_BOLD, FMT_ITALIC, FMT_STRIKE, FMT_CODE, FMT_LINK}) {
                bool on = false;
                if (lo < hi) {
                    bool all = true;
                    for (uint32_t t = lo; t < hi && all; t++) {
                        wchar_t ch = d.text[t];
                        if (ch == L' ' || ch == L'\t' || ch == L'\n' || ch == 0xFFFC) continue;
                        on = true;
                        all = HasFormat(d, t, f);
                    }
                    on &= all;
                } else {
                    uint32_t t = lo > rs ? lo - 1 : lo;
                    on = t < re && HasFormat(d, t, f);
                }
                if (on) b |= f;
            }
        b = (b | (s.st.pendOn & 0xF)) & ~(uint32_t)s.st.pendOff;
        if (b & FMT_LINK) b |= 1u << 17;
    }
    b |= (uint32_t)EditStyleId() << 24;
    return bits = b;
}
}  // namespace

bool EditCmdEnabled(UINT cmd, int* why) {
    const Where c = Context();
    bool en = false;
    int w = 0;
    // text, code, cell, footnote, object, phantom (§8.1's rows; a raw leaf takes nothing)
    auto rule = [&](bool text, bool code, bool cell, bool foot, bool atom, bool ph) {
        switch (c) {
        case W_TEXT: en = text; break;
        case W_CODE: en = code; w = 2; break;
        case W_CELL: en = cell; w = 1; break;
        case W_FOOTNOTE: en = foot; w = 4; break;
        case W_ATOM: en = atom; w = 3; break;
        case W_PHANTOM: en = ph; break;
        case W_RAW: w = 5; break;
        default: break;
        }
    };
    switch (cmd) {
    case CMD_FMT_BOLD: case CMD_FMT_ITALIC: case CMD_FMT_STRIKE: case CMD_FMT_CODE: case CMD_INS_FORMULA:
        rule(true, false, true, true, false, true);
        break;
    case CMD_BLOCK_P: case CMD_BLOCK_H1: case CMD_BLOCK_H2: case CMD_BLOCK_H3: case CMD_BLOCK_H4:
    case CMD_BLOCK_H5: case CMD_BLOCK_H6: case CMD_LIST_BULLET: case CMD_LIST_NUMBER: case CMD_LIST_TASK: case CMD_QUOTE:
        rule(true, false, false, false, false, true);
        if (en && c == W_TEXT && ((cmd >= CMD_BLOCK_H1 && cmd <= CMD_BLOCK_H6) || cmd == CMD_QUOTE)) {
            // a task item's text: its box stands before it - no heading or quote can start there (Phase 4 notes)
            const Doc& d = g.doc;
            const int32_t ci = d.blockSrc[s.focus.block].container;
            if (ci >= 0 && (size_t)ci < d.containers.size() && d.containers[ci].kind == CT_ITEM &&
                d.containers[ci].taskOff != UINT32_MAX && d.containers[ci].firstBlock == (uint32_t)s.focus.block) {
                en = false;
                w = 6;
            }
        }
        break;
    case CMD_BLOCK_MENU: rule(true, true, false, false, false, true); break;  // (in code: the code's language)
    case CMD_LINK: rule(true, false, true, true, false, true); break;
    case CMD_INS_IMAGE: rule(true, true, true, true, true, true); break;  // (after code and objects: a paragraph of its own)
    case CMD_CODE_LANG: en = c == W_CODE; break;
    case CMD_LINK_REMOVE: {
        std::wstring dest, label;
        bool autolink;
        en = c != W_NONE && LinkOfCaret(Ctx(), s.st, &dest, &label, &autolink);
        break;
    }
    case CMD_ATOM_EDIT: {
        AtomBinding b;
        en = c == W_ATOM && s.st.atom >= 0 && BindAtom(g.doc, g.src, s.st.atom, &b);
        break;
    }
    case CMD_CODEBLOCK: case CMD_TABLE_MENU: case CMD_INS_TABLE: case CMD_INS_FORMULA_BLOCK: case CMD_DIAGRAM_MENU:
    case CMD_INS_DIAGRAM: case CMD_INS_HR:
        rule(true, true, true, false, true, true);
        break;
    case CMD_FORMULA_MENU: rule(true, true, true, true, true, true); break;  // (its rows grey themselves)
    case CMD_TABLE_ROW_ABOVE: case CMD_TABLE_ROW_BELOW: case CMD_TABLE_COL_LEFT: case CMD_TABLE_COL_RIGHT:
    case CMD_TABLE_DEL_ROW: case CMD_TABLE_DEL_COL: case CMD_TABLE_ALIGN_L: case CMD_TABLE_ALIGN_C: case CMD_TABLE_ALIGN_R:
    case CMD_TABLE_DEL: {
        en = c == W_CELL;
        const Doc& d = g.doc;
        if (en && (cmd == CMD_TABLE_ROW_ABOVE || cmd == CMD_TABLE_DEL_ROW)) {  // never above the header, nor the header
            const Block& bl = d.blocks[s.focus.block];
            en = bl.aux < d.tables.size() && s.focus.cell >= (int32_t)d.tables[bl.aux].cols;
        }
        break;
    }
    case CMD_EDIT_MORE: en = true; break;
    default: break;  // the link, the picture and the code language arrive with Phase 3b
    }
    if (why) *why = en ? 0 : w;
    return en;
}

bool EditCmdActive(UINT cmd) {
    const uint32_t b = ActiveBits();
    switch (cmd) {
    case CMD_FMT_BOLD: return b & FMT_BOLD;
    case CMD_FMT_ITALIC: return b & FMT_ITALIC;
    case CMD_FMT_STRIKE: return b & FMT_STRIKE;
    case CMD_FMT_CODE: return b & FMT_CODE;
    case CMD_LIST_BULLET: return b & (1u << 8);
    case CMD_LIST_NUMBER: return b & (1u << 9);
    case CMD_LIST_TASK: return b & (1u << 10);
    case CMD_QUOTE: return b & (1u << 11);
    case CMD_CODEBLOCK: return b & (1u << 13);
    }
    return false;
}

std::wstring EditStripText(int kind) {
    switch (kind) {
    case STRIP_CONFLICT: return Format(S_ED_CONFLICT_FMT, SizeText(s.conflictDisk).c_str(), SizeText(s.conflictOurs).c_str());
    case STRIP_ENCODING:
        if (s.lastReason == "BOM_LOOKALIKE") return Tr(S_ED_BOM_LOOKALIKE);
        return Format(S_ED_ENCODING_FMT, BadCharText().c_str(), CodePageName(g.disk.cp).c_str());
    case STRIP_LEAVE: return Format(S_ED_LEAVE_FMT, WhyText(s.leaveWhy));
    case STRIP_RECOVERY:
        if (!s.recovery.empty()) return Tr(EditRecoveryRestorable() ? S_ED_RECOVERY_INTERRUPTED : S_ED_RECOVERY_CHANGED);
        if (!s.journals.empty()) {
            FILETIME ft, lt;
            ft.dwLowDateTime = (DWORD)s.journals[0].time;
            ft.dwHighDateTime = (DWORD)(s.journals[0].time >> 32);
            SYSTEMTIME t{};
            FileTimeToLocalFileTime(&ft, &lt);
            FileTimeToSystemTime(&lt, &t);
            wchar_t when[64];
            swprintf_s(when, L"%02d.%02d.%04d %02d:%02d", t.wDay, t.wMonth, t.wYear, t.wHour, t.wMinute);
            return Format(S_ED_JOURNAL_FMT, when);
        }
        return L"";
    default: return L"";
    }
}

// the external version "Overwrite" kept aside lives until the document is closed (§10.5, D22: nothing lingers)
static void DropTheirs() {
    if (s.theirs.empty()) return;
    DeleteFileW(s.theirs.c_str());
    s.theirs.clear();
}

void EditOnLoad() {
    s.entryPending = s.fullDocPending = false;  // never edit a later document on an earlier request
    s.undo.Clear();  // a new document session (§11)
    s.saveState = SS_SAVED;
    s.recovery.clear();
    s.journals.clear();
    s.pending = RecoveryInfo();  // (EditLeaveDocument has flushed its file already)
    s.toasted = 0;
    s.retryStep = 0;
    s.keptRecovery.clear();
    s.lastBad = UINT32_MAX;
    s.lastReason.clear();
    s.st = EditState();
    s.focus = s.anchor = TextPos{0, -1, -1};
    s.trail = 0;
    s.journalFile.clear();
    DropTheirs();  // the overwritten disk version was kept for this document only
    StripHide(STRIP_RECOVERY);
    StripHide(STRIP_OTHER_WINDOW);
    StripHideEditing();
}

// A flush point (§10.3 step 7): leaving the document for another one or a reload, and the window closing. The recovery
// file that stood for the last flush while saves went unflushed goes once the file is flushed; a flush that fails
// leaves it, and the next open finds it.
void EditLeaveDocument() {
    WaitJob();
    RetryDroppedRecovery();
    if (s.pending.file.empty()) return;
    if (!RecoveryFlushPending(s.pending, g.path.c_str())) DebugLog("flush point: the flush failed, the recovery file stays");
    s.pending = RecoveryInfo();
}

// ------------------------------------------------------------------------------------------------ recovery (§10.5, §10.6)
// After the first frame of an open: a recovery file left for this file means a save was interrupted - unless the file
// shows the save went through or never began, and then it is deleted without a word. With none, a journal of unsaved
// edits of a window that is gone is offered the same way.
void EditAfterOpen() {
    s.recovery.clear();
    s.journals.clear();
    if (g.path.empty() && !BenchActive()) {
        s.journals = FindDraftJournals(RecoveryDir());
    } else if (!g.loadFailed && !BenchActive()) {
        s.recovery = FindRecovery(RecoveryDir(), g.disk.volume, g.disk.index, g.path);
        if (!s.recovery.empty()) ClassifyLeftovers();
        uint32_t vol;
        uint64_t index;
        JournalId(&vol, &index);
        if (s.recovery.empty()) s.journals = FindJournals(RecoveryDir(), vol, index, g.path);
    }
    if (s.recovery.empty() && s.journals.empty()) StripHide(STRIP_RECOVERY);
    else StripShow(STRIP_RECOVERY);
}

// The text the file holds now: the baseline once edit mode took one, else what was loaded (reading mode is never dirty).
// A journal is restored only onto the text it was written against (§10.6) - asked at the moment it matters, since a
// save, an adoption or another journal dealt with meanwhile changes the answer. The strip asks at every frame, so the
// hash is kept while what it was taken of stays the same (exact: fresh when acting on it).
static bool JournalFits(const JournalInfo& j, bool exact) {
    const std::wstring& t = g.disk.valid ? g.disk.text : g.src;
    const uint64_t key[4] = {g.docSerial, g.disk.valid ? g.disk.hash + 1 : 0, t.size(), (uint64_t)(uintptr_t)t.data()};
    if (exact || memcmp(key, s.textHashKey, sizeof key)) {
        s.textHash = TextHash(t);
        memcpy(s.textHashKey, key, sizeof key);
    }
    return j.diskHash == s.textHash;
}

bool EditRecoveryRestorable() {
    if (!s.recovery.empty()) return s.recovery.back().verdict == RV_TORN;
    if (g.untitled && EditDirty()) return false;
    return !s.journals.empty() && JournalFits(s.journals[0], false);
}

static void RecoveryDone() {
    if (!s.recovery.empty()) s.recovery.pop_back();
    else if (!s.journals.empty()) s.journals.erase(s.journals.begin());
    if (s.recovery.empty() && s.journals.empty()) StripHide(STRIP_RECOVERY);
    ForceFullRedraw();
    Invalidate();
}

namespace {
void ReplaceAll(const std::wstring& text, EditKind kind);
void PopupClose(int how);
}

// a copy of a lost version, written into FastMD's data folder (copies\) and opened in a window of its own
static void OpenCopy(const std::wstring& out) {
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, (DWORD)std::size(exe));
    std::wstring cl = L"\"" + std::wstring(exe) + L"\" \"" + out + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe, cl.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}
// A name of its own: a copy made earlier may be open in another window, edited and saved there, and is never written
// over - the next one is "… (2)", "… (3)" (and the file is created only where none is, CREATE_NEW). In the data folder,
// not %TEMP%: the reader may go on editing the copy, and Storage Sense empties %TEMP% (Phase 4 notes).
static std::wstring TempCopyName(StrId suffix) {
    std::wstring dir = DataDir();
    if (dir.empty()) return dir;
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"copies\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring name = DocumentName();
    size_t dot = name.find_last_of(L'.');
    std::wstring stem = dir + name.substr(0, dot) + Tr(suffix), ext = dot == std::wstring::npos ? L".md" : name.substr(dot);
    for (int n = 1; n < 100; n++) {
        std::wstring f = stem + (n > 1 ? L" (" + std::to_wstring(n) + L")" : L"") + ext;
        if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) return f;
    }
    return std::wstring();
}

// [Delete] on the strip: the file may be the only copy of what was lost - it goes to the Recycle Bin, not away for good
// (Phase 4 notes). A private data folder (FASTMD_DATA: the tests' profiles) deletes it outright.
static void RecycleFile(const std::wstring& file) {
    if (!EnvStr(L"FASTMD_DATA").empty()) {
        DeleteFileW(file.c_str());
        return;
    }
    std::wstring from = file;
    from += L'\0';  // (a list: double-terminated)
    SHFILEOPSTRUCTW op{};
    op.hwnd = g.hwnd;
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    ModalScope modal;
    if (SHFileOperationW(&op) != 0) DeleteFileW(file.c_str());
}

static void RecoveryCommand(UINT id) {
    PopupClose(1);  // (a restore changes the text: the popup's binding would be off, Phase 4 notes)
    if (!s.recovery.empty()) {
        const RecoveryInfo& r = s.recovery.back();  // the latest interrupted save
        switch (id) {
        case CMD_RECOVERY_OPEN: {  // the file as it was before that save
            std::wstring out = TempCopyName(S_ED_RECOVERED);
            if (out.empty() || !RecoveryRebuild(r, g.path.c_str(), out.c_str())) { ShowToast(Tr(S_ED_RECOVERY_FAILED), 3000); break; }
            OpenCopy(out);
            break;
        }
        case CMD_RECOVERY_RESTORE: {  // the saved bytes back at pb, the old length, then the file read again
            DWORD e = 0;
            if (r.verdict != RV_TORN || !RecoveryRestore(r, g.path.c_str(), RecoveryDir(), &e)) {
                DebugLog("recovery restore refused or failed: %lu", e);
                // the file is not the torn one any more (checked again under an exclusive handle): Restore goes
                if (e == ERROR_INVALID_DATA) s.recovery.back().verdict = RV_CHANGED;
                ForceFullRedraw();
                Invalidate();
                ShowToast(Tr(S_ED_RECOVERY_FAILED), 3000);
                break;
            }
            DropRecovery(r.file);
            RecoveryDone();
            ReloadDocument();
            break;
        }
        case CMD_RECOVERY_DELETE:
            RecycleFile(r.file);
            RecoveryDone();
            break;
        }
        return;
    }
    if (s.journals.empty()) return;
    JournalInfo j = s.journals[0];  // the newest journal of a window that is gone
    switch (id) {
    case CMD_RECOVERY_OPEN: {  // its text as a document of its own
        std::wstring out = TempCopyName(S_ED_JOURNAL_COPY);
        std::string bytes = "\xEF\xBB\xBF", body;
        size_t bad;
        const char* why;
        EncodeText(CP_UTF8, j.text.data(), j.text.size(), body, &bad, &why);
        DWORD e = 0;
        if (out.empty() || !WriteNewFile(out.c_str(), bytes + body, &e, false)) { ShowToast(Tr(S_ED_RECOVERY_FAILED), 3000); break; }
        OpenCopy(out);
        break;
    }
    case CMD_RECOVERY_RESTORE:  // into edit mode, the journal's text as one ADOPT step (§10.6)
        if (g.path.empty()) {
            if (EditDirty()) break;
            if (GetFileAttributesW(j.file.c_str()) == INVALID_FILE_ATTRIBUTES) { EditAfterOpen(); break; }
            if (!g.untitled) NewDocument();
            if (!g.untitled) break;
        }
        // Checked now, and again once edit mode has read the file: the journal fits only the text it was written against
        if (!JournalFits(j, true) || !EditEnter(ENTER_CARET) || !JournalFits(j, true)) {
            ShowToast(Tr(S_ED_RECOVERY_FAILED), 3000);
            ForceFullRedraw();  // (the strip loses its Restore button)
            Invalidate();
            break;
        }
        // the minimal differing middle as one step, never cutting a pair or a CRLF, the file's own text untouched
        ReplaceAll(j.text, EK_ADOPT);
        RevealCaret();
        // The restored text is in this window's own journal before the old one goes: with autosave off it would
        // otherwise live only in memory until the next journal tick (Phase 4 notes)
        if (WriteJournalNow() && CompareStringOrdinal(s.journalFile.c_str(), -1, j.file.c_str(), -1, TRUE) != CSTR_EQUAL)
            DeleteFileW(j.file.c_str());
        // Older journals written against the same text still "fit" it - a second Restore would put an older version
        // over this one: they are not offered again this session (their files stay, a later open decides)
        for (size_t k = s.journals.size(); k-- > 1;)
            if (s.journals[k].diskHash == j.diskHash) s.journals.erase(s.journals.begin() + (ptrdiff_t)k);
        RecoveryDone();
        ArmAutosave();
        ArmJournal();
        StatusTick();
        break;
    case CMD_RECOVERY_DELETE:
        RecycleFile(j.file);
        RecoveryDone();
        break;
    }
}

// ------------------------------------------------------------------------------------------------ changes (§7, §11)
namespace {
// after every change of the source in edit mode: the title, autosave, the journal, the first-edit toast
void AfterChange() {
    s.splicesSinceEntry++;
    if (!EditDirty()) StripHide(STRIP_LEAVE);  // a strip closes itself when its condition ends
    ArmAutosave();
    ArmJournal();
    if (g.hwnd) SetTimer(g.hwnd, TIMER_EDIT_IDLE, 1000, nullptr);
    if (!g_autosaveHinted && g.cfg.autosave && !Paused(s.saveState)) {
        g_autosaveHinted = true;
        ShowToast(Tr(S_ED_HINT_AUTOSAVE), 4000);
    }
    StatusTick();
}

// the range of the source a set of splices touched, for the swap (its picture carry-over)
void SpliceRange(const std::vector<Splice>& sps, uint32_t* at, uint32_t* oldLen, uint32_t* newLen) {
    if (sps.size() == 1) {
        *at = sps[0].at;
        *oldLen = (uint32_t)sps[0].removed.size();
        *newLen = (uint32_t)sps[0].inserted.size();
        return;
    }
    uint32_t lo = UINT32_MAX, hi = 0;
    int64_t delta = 0;
    for (const Splice& sp : sps) {
        lo = std::min(lo, sp.at);
        hi = std::max(hi, sp.at + (uint32_t)sp.removed.size());
        delta += (int64_t)sp.inserted.size() - (int64_t)sp.removed.size();
    }
    if (lo == UINT32_MAX) lo = 0;
    *at = lo;
    *oldLen = hi - lo;
    *newLen = (uint32_t)std::max<int64_t>(0, (int64_t)(hi - lo) + delta);
}

void Sanitize(std::wstring& text) {  // what EditSplice writes for a lone surrogate, so the history holds the same
    for (size_t i = 0; i < text.size(); i++) {
        bool pair = i + 1 < text.size() && text[i] >= 0xD800 && text[i] <= 0xDBFF && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF;
        if (pair) i++;
        else if (text[i] >= 0xD800 && text[i] <= 0xDFFF) text[i] = 0xFFFD;
    }
}

bool ApplyRaw(const std::vector<Splice>& sps) {  // all or nothing, through the splice primitive
    size_t k = 0;
    for (; k < sps.size(); k++) {
        const Splice& sp = sps[k];
        if (sp.at > g.src.size() || g.src.compare(sp.at, sp.removed.size(), sp.removed) != 0 ||
            !EditSplice(sp.at, (uint32_t)sp.removed.size(), sp.inserted))
            break;
    }
    if (k == sps.size()) return true;
    while (k-- > 0) g.src.replace(sps[k].at, sps[k].inserted.size(), sps[k].removed);
    return false;
}
void Revert(const std::vector<Splice>& sps) {
    for (size_t k = sps.size(); k-- > 0;) g.src.replace(sps[k].at, sps[k].inserted.size(), sps[k].removed);
}
// A phantom beside the caret's block stays beside it through a splice made here, not by the core's operations (Carry
// does it for those): a popup's text, typing in a big document. Left at its old offset, the next letter typed into it
// went where the text had been (the final gate).
void CarryPhantom(uint32_t at, uint32_t removed, uint32_t inserted) {
    Phantom& ph = s.st.phantom;
    if (ph.kind == PH_NONE) return;
    const std::vector<Splice> sp{Splice{at, std::wstring(removed, L' '), std::wstring(inserted, L' ')}};  // (the lengths)
    ph.anchorSrc = MapThrough(sp, ph.anchorSrc, ph.kind != PH_BEFORE);
}

// ---- raw-while-typing (§6.9)
uint32_t SrcLineStart(uint32_t s) {
    const std::wstring& t = g.src;
    s = std::min<uint32_t>(s, (uint32_t)t.size());
    while (s > 0 && t[s - 1] != L'\n' && t[s - 1] != L'\r') s--;
    return s;
}
uint32_t SrcLineEnd(uint32_t s) {
    while (s < g.src.size() && g.src[s] != L'\n' && g.src[s] != L'\r') s++;
    return s;
}
// Typing turned the caret's text block into an object - an HTML block, a picture or formula paragraph - mid-word: it is
// kept as text while the caret stays there, at the cost of one more parse on this keystroke only (F22). The swap had
// to move the typed caret `want` - onto the new object, or, when the HTML block shows nothing (`<!--`, or md4c's `<!`
// at a line's end) and swallows the rest of the document, into the block before - so it is put back.
void RawDetect(bool wasText, uint32_t want) {
    if (!wasText || !g.editing) return;
    const int32_t b = s.focus.block;
    const bool known = b >= 0 && (size_t)b < g.doc.blockSrc.size(), atom = known && IsAtomBlock(g.doc, b);
    const bool hidden = !atom && s.st.focus != want &&
                        (!known || want < g.doc.blockSrc[b].line || want > g.doc.blockSrc[b].outerEnd);
    // A fence opener typed on a line of its own (```js): the fence it opens has no end yet, and the rest of the document
    // would show as code while the language is typed. Its first fence character is masked - the line reads as text -
    // while the caret stays on it; Enter writes the closing fence (FenceEnter, Phase 4 notes).
    if (known && !atom && g.doc.blocks[b].kind == BK_CODE && (g.doc.blockSrc[b].flags & BS_FENCED) &&
        g.doc.blockSrc[b].line == SrcLineStart(want)) {
        uint32_t k = g.doc.blockSrc[b].line;
        while (k < want && g.src[k] != L'`' && g.src[k] != L'~') k++;
        if (k >= want) return;
        s.masks.push_back(k);
        s.st.focus = s.st.anchor = want;
        EditReparse(UINT32_MAX, 0, 0);
        UpdateCaretVisible();
        RevealCaret();
        return;
    }
    if (!atom && !hidden) return;
    if (hidden || (g.doc.blockSrc[b].flags & BS_HTML)) {  // the line's first `<` is hidden from the parser: it reads as text
        uint32_t k = SrcLineStart(want);
        while (k < want && g.src[k] != L'<') k++;
        if (k >= want) return;
        s.masks.push_back(k);
    } else if (g.doc.blocks[b].kind == BK_IMAGE) {  // shown as its source until the caret leaves it
        const BlockSrc& bs = g.doc.blockSrc[b];
        s.raw.push_back({bs.line, bs.outerEnd});
    } else if (g.doc.blocks[b].kind == BK_HR) {
        // `---` typed on a line of its own is a rule: it is selected, so Enter puts a new paragraph after it and the
        // words typed next go there - left nowhere, the caret dropped them (Phase 4 notes)
        s.st.atom = AtomOfBlock(g.doc, b);
        s.st.focus = s.st.anchor = g.doc.blockSrc[b].line;
        ResolveCaret(false);
        UpdateCaretVisible();
        RevealCaret();
        return;
    } else {
        return;
    }
    s.st.focus = s.st.anchor = want;
    s.st.atom = -1;
    EditReparse(UINT32_MAX, 0, 0);
    UpdateCaretVisible();
    RevealCaret();
}
// An override ends when the caret leaves what it holds - the masked line (a `<!--` nothing closes stays masked, or the
// rest of the document would vanish into it), the raw paragraph - and the model is parsed as it is.
void RawLifetime() {
    if (s.masks.empty() && s.raw.empty()) return;
    const std::wstring& t = g.src;
    const uint32_t f = std::min<uint32_t>(s.st.focus, (uint32_t)t.size()), fl = SrcLineStart(f);
    bool keep = false;
    for (uint32_t m : s.masks) {
        if (m >= t.size() || (t[m] != L'<' && t[m] != L'`' && t[m] != L'~')) continue;  // the masked character itself went
        keep |= SrcLineStart(m) == fl || (!t.compare(m, 4, L"<!--") && t.find(L"-->", m + 4) == std::wstring::npos);
    }
    for (const auto& k : s.raw) keep |= f >= k.first && f <= k.second;
    if (keep) return;
    s.masks.clear();
    s.raw.clear();
    EditReparse(UINT32_MAX, 0, 0);
    UpdateCaretVisible();
}

// An operation's result applied: the splices, the swap, the caret, one undo step (§7, §11). typed / fallbacks: the
// check of typing (§7.3 step 5) - the rendered text must be the old one with the typed characters at the caret. A step
// that wrote delimiters is checked after the swap (§7.5 step 5) and taken back when they did not render as asked - with
// a toast, unless `quiet` (the caller has another way: typing with a pending format goes in plain).
bool Apply(EditResult r, std::wstring_view typed = {}, const std::vector<TypeCandidate>* fallbacks = nullptr, bool quiet = false) {
    if (!r.refused.empty()) {
        DebugLog("edit refused: %s", r.refused.c_str());
        if (r.refused == "atom") ShowToast(Tr(S_ED_ATOM_HINT), 2500);
        else if (r.refused == "format") ShowToast(Tr(S_ED_CANT_FORMAT), 3000);
        else ShowToast(Tr(S_ED_REFUSED), 2000);
        return false;
    }
    for (Splice& sp : r.splices) Sanitize(sp.inserted);
    r.after.wantX = -1;  // an edit (or a caret an edit moved) starts a new column for ↑/↓, and a new visual line
    r.after.lineAff = 0;
    if (r.splices.empty()) {  // the caret alone: over a soft break, onto an atom
        s.st = r.after;
        s.dir = 1;
        ResolveCaret(s.st.atom < 0);
        UpdateCaretVisible();
        CaretMoved();
        RevealCaret();
        return true;
    }
    EditState before = s.st;
    if (!ApplyRaw(r.splices)) {
        ShowToast(Tr(S_ED_REFUSED), 2000);
        return false;
    }
    const uint32_t t0 = s.focus.t;
    const std::vector<uint32_t> masks = s.masks;
    const std::vector<std::pair<uint32_t, uint32_t>> raw = s.raw;
    for (uint32_t& m : s.masks) m = MapThrough(r.splices, m, false);  // raw-while-typing moves with the text (§6.9)
    for (auto& k : s.raw) k = {MapThrough(r.splices, k.first, false), MapThrough(r.splices, k.second, true)};
    s.st = r.after;
    s.dir = r.kind == EK_DEL_BACK ? -1 : 1;
    uint32_t at, oldLen, newLen;
    SpliceRange(r.splices, &at, &oldLen, &newLen);
    bool check = !typed.empty() && fallbacks;
    const bool verify = r.keep.on || !r.verify.empty() || r.shape.on;
    Doc old;
    EditReparse(at, oldLen, newLen, check || verify ? &old : nullptr);
    if (verify && !Verified(old, g.doc, r)) {
        // §7.5 step 5: the delimiters it wrote did not render as they must (a flank lost): taken back, refused
        Revert(r.splices);
        s.st = before;
        s.masks = masks;
        s.raw = raw;
        EditReparse(at, newLen, oldLen);
        // a join tried once more, with a blank between the two texts (Phase 4 notes)
        if (r.blankRetry) {
            BlankRetry(r);
            return Apply(std::move(r), {}, nullptr, quiet);
        }
        // (a key's step - a join, a split - was refused as a whole; a command's formatting could not be applied)
        const bool key = r.kind == EK_DEL_BACK || r.kind == EK_DEL_FWD || r.kind == EK_TYPE || r.kind == EK_PASTE || r.kind == EK_CUT;
        if (!quiet) ShowToast(Tr(key ? S_ED_REFUSED : S_ED_CANT_FORMAT), 3000);
        return false;
    }
    if (r.selA.block >= 0 && r.selB.block >= 0) {  // a formatting command's selection, found again by its text
        uint32_t lo = SrcOfText(g.doc, g.src, r.selA, MAP_INNER_START), hi = SrcOfText(g.doc, g.src, r.selB, MAP_INNER_END);
        if (lo != UINT32_MAX && hi != UINT32_MAX && lo <= hi) {
            bool fwd = s.st.anchor <= s.st.focus;
            s.st.anchor = fwd ? lo : hi;
            s.st.focus = fwd ? hi : lo;
            ResolveCaret(false);
        }
    }
    if (check && !TypedOk(old, t0, g.doc, typed)) {
        // It did not render as typed (a closer lost its flank, a formula stopped being one): the other places, in
        // order; if none renders right the first choice stays - typing is never blocked.
        const std::vector<Splice> first = r.splices;
        const EditState firstAfter = r.after;
        std::vector<Splice> cur = first;  // what the source holds now
        bool found = false;
        for (const TypeCandidate& c : *fallbacks) {
            Revert(cur);
            cur.clear();
            std::vector<Splice> alt{Splice{c.at, L"", c.text}};
            for (const Splice& sp : c.also) alt.push_back(sp);  // (F9-2: a `_` span written with `*`)
            if (!ApplyRaw(alt)) continue;
            cur = alt;
            s.st.focus = s.st.anchor = c.caret;
            uint32_t ca, co, cn;
            SpliceRange(alt, &ca, &co, &cn);
            EditReparse(ca, co, cn);
            if (TypedOk(old, t0, g.doc, c.rendered)) {
                found = true;
                break;
            }
        }
        if (!found) {
            Revert(cur);
            ApplyRaw(first);
            cur = first;
            s.st = firstAfter;
            EditReparse(at, oldLen, newLen);
        }
        r.splices = cur;
    }
    EditStep step;
    step.splices = r.splices;
    step.before = before;
    step.before.burstBeg = UINT32_MAX;
    step.after = s.st;
    step.kind = r.kind;
    s.undo.Push(std::move(step), GetTickCount64());
    if (r.kind != EK_TYPE && r.kind != EK_DEL_BACK && r.kind != EK_DEL_FWD) s.undo.BreakCoalescing();
    UpdateCaretVisible();
    CaretRestart();
    RevealCaret();
    AfterChange();
    RawLifetime();
    return true;
}

// ---- big documents (§5.7): typing is applied at once and the model catches up every 150 ms
bool DeferredDoc() { return g.src.size() >= DeferChars(); }

// A blank typed on in a burst where the rest of the source line is blank: a trailing blank, or - before a soft break -
// the second blank of an accidental hard break (§6.6). Only the model can tell the break from the end of the block,
// unless the next line is blank or there is none: then the block ends here, and trailing blanks are harmless.
bool BlankNeedsModel(uint32_t at) {
    const std::wstring& t = g.src;
    uint32_t p = at;
    while (p < t.size() && (t[p] == L' ' || t[p] == L'\t')) p++;
    if (p < t.size() && t[p] != L'\n' && t[p] != L'\r') return false;  // text follows on the line
    if (p < t.size() && t[p] == L'\r') p++;
    if (p < t.size() && t[p] == L'\n') p++;
    while (p < t.size() && (t[p] == L' ' || t[p] == L'\t' || t[p] == L'>')) p++;  // (a blank line inside a quote)
    return p < t.size() && t[p] != L'\n' && t[p] != L'\r';
}

bool TryDeferredType(const std::wstring& text) {
    if (!DeferredDoc() || s.st.anchor != s.st.focus || s.st.atom >= 0 || !NeedsTypeCheck(text) || InPhantom() ||
        !s.masks.empty() || !s.raw.empty() || s.st.pendOn || s.st.pendOff)
        return false;
    bool blank = false;
    for (wchar_t ch : text) {
        if (ch == L'\t') return false;
        blank |= ch == L' ';
    }
    EditState before = s.st;
    uint32_t at;
    if (s.st.burstBeg != UINT32_MAX) {  // on in a burst: at the caret, the model is stale
        at = s.st.focus;
        if (blank && BlankNeedsModel(at)) return false;
    } else {  // the first keystroke of a burst: the fresh model says where (§6.5, §6.6), and it must be a plain insertion
        if (s.focus.cell >= 0 || (s.trail && blank)) return false;
        EditResult r = OpType(Ctx(), s.st, text);
        if (!r.refused.empty() || r.splices.size() != 1 || !r.splices[0].removed.empty() || r.splices[0].inserted != text)
            return false;
        at = r.splices[0].at;
    }
    if (!EditSplice(at, 0, text)) return true;
    CarryPhantom(at, 0, (uint32_t)text.size());
    if (s.st.burstBeg == UINT32_MAX) {
        s.st.burstBeg = at;
        if (g.hwnd) SetTimer(g.hwnd, TIMER_EDIT_REPARSE, 150, nullptr);  // later keystrokes do not re-arm it
    }
    s.st.focus = s.st.anchor = at + (uint32_t)text.size();
    s.st.wantX = -1;
    s.st.lineAff = 0;
    EditStep step;
    step.splices.push_back(Splice{at, L"", text});
    step.before = before;
    step.before.burstBeg = UINT32_MAX;
    step.after = s.st;
    step.after.burstBeg = UINT32_MAX;
    step.kind = EK_TYPE;
    s.undo.Push(std::move(step), GetTickCount64());
    CaretRestart();
    AfterChange();
    return true;
}

bool TryDeferredBackspace() {
    if (s.st.burstBeg == UINT32_MAX || s.st.focus <= s.st.burstBeg || s.st.anchor != s.st.focus) return false;
    // one cluster (§5.7), and only one typed in this burst: the source there is what was typed, so its clusters are
    uint32_t at = GraphemeLite(g.src, s.st.focus, -1, nullptr);
    if (at < s.st.burstBeg || at >= s.st.focus) return false;
    std::wstring removed = g.src.substr(at, s.st.focus - at);
    EditState before = s.st;
    if (!EditSplice(at, (uint32_t)removed.size(), L"")) return true;
    CarryPhantom(at, (uint32_t)removed.size(), 0);
    s.st.focus = s.st.anchor = at;
    s.st.wantX = -1;
    EditStep step;
    step.splices.push_back(Splice{at, removed, L""});
    step.before = before;
    step.before.burstBeg = UINT32_MAX;
    step.after = s.st;
    step.after.burstBeg = UINT32_MAX;
    step.kind = EK_DEL_BACK;
    s.undo.Push(std::move(step), GetTickCount64());
    CaretRestart();
    AfterChange();
    return true;
}

void Type(std::wstring text) {
    g_typedAt = GetTickCount();  // (the link bubble waits for a pause, §2.11)
    if (s.st.atom >= 0) {  // never into the paragraph beside a selected atom (§2.10)
        ShowToast(Tr(S_ED_ATOM_HINT), 2500);
        return;
    }
    if (g.editModal > 0) return;
    Sanitize(text);  // (a lone low surrogate): the history must hold what the source gets, or undo finds a mismatch
    if (TryDeferredType(text)) return;
    EditSync();
    EditCtx c = Ctx();
    EditResult r = OpType(c, s.st, text);
    // The check of §7.3 step 5, but not for blanks (OpType put them where they belong, and one at a line's end shows as
    // nothing) nor after trailing blanks (they show once text follows): both would always "fail", at two swaps each. A
    // pending format has its own check (§8.2): when the formatted text does not render as asked it goes in plain, and
    // the format stays pending.
    const bool pending = s.st.pendOn || s.st.pendOff;
    bool blanks = std::all_of(text.begin(), text.end(), [](wchar_t ch) { return ch == L' ' || ch == L'\t'; });
    bool check = !blanks && !s.trail && !pending && NeedsTypeCheck(text) && r.splices.size() == 1 &&
                 r.splices[0].removed.empty() && s.st.anchor == s.st.focus && !InPhantom();
    std::vector<TypeCandidate> fb;
    if (check) fb = TypeFallbacks(c, s.st, r.splices[0].at, text);
    bool wasText = s.focus.block >= 0 && !IsAtomBlock(g.doc, s.focus.block);
    const uint32_t want = r.after.focus;  // (where the typing puts the caret, before the swap may have to move it)
    const bool formatted = pending && (r.keep.on || !r.verify.empty());
    if (Apply(std::move(r), check ? std::wstring_view(text) : std::wstring_view(), check ? &fb : nullptr, formatted)) {
        // Typing closed a span (`**bold*` + `*`): the caret stays after its closer - normalised it would go back in -
        // and the format is pending off, so the blank and the words after it are plain (Phase 4 notes)
        if (s.st.anchor == s.st.focus && !InPhantom() && s.st.atom < 0 && want <= g.src.size())
            if (uint16_t f = ClosedAt(g.doc, g.src, want)) {
                s.st.focus = s.st.anchor = want;
                s.st.pendOff |= f;
                ResolveCaret(false);
                UpdateCaretVisible();
            }
        RawDetect(wasText, want);
    } else if (formatted) {
        Apply(OpTypePlain(Ctx(), s.st, text));
    }
}

void Backspace(bool word) {
    g_typedAt = GetTickCount();
    if (g.editModal > 0) return;
    if (!word && TryDeferredBackspace()) return;
    EditSync();
    Apply(OpBackspace(Ctx(), s.st, word));
}

void DeleteKey(bool word) {
    g_typedAt = GetTickCount();
    if (g.editModal > 0) return;
    EditSync();
    Apply(OpDelete(Ctx(), s.st, word));
}

bool OpenAtomPopup(bool selectAll);
// Enter on a line typed as a block's opener (Phase 4 notes): a fence opener kept as text while it was typed (RawDetect)
// gets its closing fence, the caret on the empty line between; a paragraph that is only `$$` becomes a formula of its
// own with its source popup open, as the formula button's "On its own line" does. False: an ordinary Enter.
bool OpenerEnter() {
    const int32_t b = s.focus.block;
    if (s.st.anchor != s.st.focus || InPhantom() || b < 0 || (size_t)b >= g.doc.blocks.size() || !g.doc.hasMap) return false;
    const BlockSrc& bs = g.doc.blockSrc[b];
    const uint32_t line = SrcLineStart(s.st.focus);
    for (uint32_t m : s.masks) {
        if (m >= g.src.size() || (g.src[m] != L'`' && g.src[m] != L'~') || SrcLineStart(m) != line) continue;
        uint32_t n = 0;
        while (m + n < g.src.size() && g.src[m + n] == g.src[m]) n++;
        s.masks.clear();  // closed now: parsed as it is
        s.st.focus = s.st.anchor = SrcLineEnd(line);
        // (a paste writes the lines with the block's prefixes and the file's line ends; the caret onto the empty one)
        if (Apply(OpPaste(Ctx(), s.st, L"\n\n" + std::wstring(n, g.src[m]), false))) {
            uint32_t k = SrcLineEnd(line);
            if (k < g.src.size() && g.src[k] == L'\r') k++;
            if (k < g.src.size() && g.src[k] == L'\n') k++;
            s.st.focus = s.st.anchor = SrcLineEnd(k);
            ResolveCaret(false);
            UpdateCaretVisible();
        }
        return true;
    }
    if (g.doc.blocks[b].kind != BK_TEXT || g.doc.blocks[b].heading || (bs.flags & (BS_SYNTH | BS_RAW | BS_OBJECT | BS_FOOTNOTE)) ||
        bs.end != bs.lineEnd || g.src.compare(bs.beg, bs.end - bs.beg, L"$$") != 0 || s.st.focus != bs.end)
        return false;
    if (!Apply(OpPaste(Ctx(), s.st, L"\nx\n$$", false))) return true;
    const int32_t fb = s.focus.block;
    if (fb >= 0 && IsAtomBlock(g.doc, fb)) {
        s.st.atom = AtomOfBlock(g.doc, fb);
        s.st.focus = s.st.anchor = g.doc.blockSrc[fb].line;
        ResolveCaret(false);
        UpdateCaretVisible();
        if (OpenAtomPopup(true)) pop.fresh = true;
    }
    return true;
}

// Enter (0), Shift+Enter (1), Ctrl+Enter (2): §7.6
void EnterKey(int variant) {
    if (g.editModal > 0) return;
    EditSync();
    if (!variant && OpenerEnter()) return;
    Apply(OpEnter(Ctx(), s.st, variant));
}

void TabKey(bool shift) {  // §7.8
    if (g.editModal > 0) return;
    EditSync();
    Apply(OpTab(Ctx(), s.st, shift));
}

// Cut (§7.11): copied as Ctrl+C copies it, then the selection goes, as one step
void Cut() {
    if (g.editModal > 0 || !HasSelection()) return;
    EditSync();
    if (!CopySelectionRich()) return;  // (the clipboard stayed busy: the text is not taken away without a copy)
    EditResult r = OpDeleteSelection(Ctx(), s.st);
    r.kind = EK_CUT;
    Apply(std::move(r));
}

// ---- a picture alone on the clipboard (§7.11): saved as a PNG into `images\` beside the document, then put in as a
// picture file is. The "PNG" format (browsers, Office, the Snipping Tool: with its transparency) is written as it is; a
// bitmap (CF_DIBV5 / CF_DIB: PrintScreen and most programs) is encoded by WIC.
bool ReadGlobal(HANDLE h, std::vector<uint8_t>& out) {
    const SIZE_T n = h ? GlobalSize(h) : 0;
    const uint8_t* p = n ? (const uint8_t*)GlobalLock(h) : nullptr;
    if (!p) return false;
    out.assign(p, p + n);
    GlobalUnlock(h);
    return true;
}

// a packed DIB -> top-down BGRA rows. `alpha` when the header says the fourth byte is alpha (a V4/V5 header with an
// alpha mask) and some pixel uses it; otherwise opaque, as PrintScreen and most programs leave that byte 0 or junk.
bool DibPixels(const std::vector<uint8_t>& dib, std::vector<uint32_t>& px, UINT& w, UINT& h, bool& alpha) {
    BITMAPINFOHEADER bih;
    if (dib.size() < sizeof bih) return false;
    memcpy(&bih, dib.data(), sizeof bih);
    const int64_t hh = bih.biHeight < 0 ? -(int64_t)bih.biHeight : bih.biHeight;
    if (bih.biSize < sizeof bih || bih.biSize > dib.size() || bih.biWidth <= 0 || hh <= 0 || bih.biPlanes != 1 ||
        (uint64_t)bih.biWidth * hh > (1u << 27))
        return false;
    w = (UINT)bih.biWidth;
    h = (UINT)hh;
    const bool fields = bih.biCompression == BI_BITFIELDS;
    uint32_t mask[4] = {};  // R, G, B, A: after the old header, inside a V4/V5 one
    memcpy(mask, dib.data() + sizeof bih, std::min<size_t>(dib.size() - sizeof bih, bih.biSize >= 108 ? 16 : fields ? 12 : 0));
    // where the bits begin: the header, the masks an old header is followed by, the colour table
    size_t off = bih.biSize + (bih.biSize == sizeof bih && fields ? 12 : 0);
    off += 4 * (size_t)(bih.biClrUsed ? bih.biClrUsed : bih.biBitCount <= 8 ? 1u << bih.biBitCount : 0);
    const size_t stride = ((size_t)w * bih.biBitCount + 31) / 32 * 4;
    const bool plain = bih.biCompression == BI_RGB || fields;
    if (off > dib.size() || (plain ? dib.size() - off < stride * h : !bih.biSizeImage || dib.size() - off < bih.biSizeImage))
        return false;
    px.assign((size_t)w * h, 0);
    if (bih.biBitCount == 32 && plain && (!fields || (mask[0] == 0xFF0000 && mask[1] == 0xFF00 && mask[2] == 0xFF))) {
        for (UINT y = 0; y < h; y++)
            memcpy(&px[(size_t)y * w], dib.data() + off + stride * (bih.biHeight < 0 ? y : h - 1 - y), (size_t)w * 4);
        alpha = bih.biSize >= 108 && fields && mask[3] == 0xFF000000u;
        if (alpha) {
            alpha = false;
            for (uint32_t p : px) if (p >> 24) { alpha = true; break; }
        }
    } else {  // every other depth, palette and compression: GDI draws it into a 32-bit top-down section
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = (LONG)w;
        bi.bmiHeader.biHeight = -(LONG)h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bm = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        bool ok = false;
        if (bm) {
            HGDIOBJ old = SelectObject(dc, bm);
            ok = SetDIBitsToDevice(dc, 0, 0, w, h, 0, 0, 0, h, dib.data() + off, (const BITMAPINFO*)dib.data(), DIB_RGB_COLORS) > 0;
            GdiFlush();
            if (ok) memcpy(px.data(), bits, px.size() * 4);
            SelectObject(dc, old);
            DeleteObject(bm);
        }
        if (dc) DeleteDC(dc);
        if (!ok) return false;
        alpha = false;
    }
    if (!alpha)
        for (uint32_t& p : px) p |= 0xFF000000u;
    return true;
}

bool WritePng(const std::wstring& path, const std::vector<uint32_t>& px, UINT w, UINT h, bool alpha) {
    IWICImagingFactory* wic = nullptr;
    IWICBitmap* bm = nullptr;
    IWICStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    WICPixelFormatGUID fmt = alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;  // opaque: 3 bytes
    const bool ok =
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateBitmapFromMemory(w, h, alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat32bppBGR, w * 4,
                                              (UINT)(px.size() * 4), (BYTE*)px.data(), &bm)) &&
        SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) &&
        SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
        SUCCEEDED(fr->WriteSource(bm, nullptr)) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    SafeRelease(fr);
    SafeRelease(enc);
    SafeRelease(st);  // (closes the file)
    SafeRelease(bm);
    SafeRelease(wic);
    return ok;
}

// `<document folder>\images\image-YYYYMMDD-HHMMSS[-n].png`, a name not taken yet; empty when the folder cannot be made
std::wstring NewPicturePath() {
    std::wstring dir = DirOf(g.path) + L"images";
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[48];
    swprintf_s(name, L"\\image-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    for (int i = 1; i < 1000; i++) {
        std::wstring p = dir + name + (i > 1 ? L"-" + std::to_wstring(i) : std::wstring()) + L".png";
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    }
    return {};
}

// the file it was saved to, empty when it could not be (a half-written file is removed)
std::wstring SaveClipboardPicture(const std::vector<uint8_t>& png, const std::vector<uint8_t>& dib) {
    std::wstring path = NewPicturePath();
    if (path.empty()) return {};
    bool ok = false;
    if (!png.empty()) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            ok = WriteFile(f, png.data(), (DWORD)png.size(), &wrote, nullptr) && wrote == png.size();
            ok &= CloseHandle(f) != FALSE;
        }
    } else {
        std::vector<uint32_t> px;
        UINT w = 0, h = 0;
        bool alpha = false;
        ok = DibPixels(dib, px, w, h, alpha) && WritePng(path, px, w, h, alpha);
    }
    if (!ok) {
        DeleteFileW(path.c_str());
        path.clear();
    }
    return path;
}

// Paste (§7.11), from the first of: FastMD's own format (the balanced slice a copy in edit mode put there), picture
// files (CF_HDROP: `![stem](dest)` each; other files only get a toast), HTML from a browser/chat page (converted to
// Markdown so <pre> blocks and headings survive), then plain text taken as Markdown source, and a picture with no text
// beside it (PNG or a bitmap: a screenshot, a browser's "Copy image", whose HTML is only an <img>) - saved into
// `images\` beside the document, then put in as a picture file.
bool IsPicture(const std::wstring& path);
bool InsertPictures(const std::vector<std::wstring>& files);
void Paste() {
    if (g.editModal > 0) return;
    EditSync();
    static const UINT fmtMd = RegisterClipboardFormatW(L"FastMD Markdown");
    static const UINT fmtHtml = RegisterClipboardFormatW(L"HTML Format");
    std::wstring text, plain;
    std::string htmlBytes;
    std::vector<std::wstring> pics;
    std::vector<uint8_t> png, dib;
    bool priv = false, others = false;
    if (OpenClipboardRetry()) {
        if (HANDLE h = GetClipboardData(fmtMd)) {  // our own balanced slice wins
            priv = true;
            if (const wchar_t* p = (const wchar_t*)GlobalLock(h)) {
                text.assign(p, wcsnlen(p, GlobalSize(h) / sizeof(wchar_t)));
                GlobalUnlock(h);
            }
        } else {
            // Drop targets: Chromium also puts an empty CF_HDROP on the clipboard for a text copy. Only files
            // that actually enumerate out count - otherwise fall through to HTML/plain text.
            if (HANDLE hd = GetClipboardData(CF_HDROP)) {
                wchar_t f[MAX_PATH * 4];
                for (UINT i = 0, n = DragQueryFileW((HDROP)hd, 0xFFFFFFFF, nullptr, 0); i < n; i++)
                    if (DragQueryFileW((HDROP)hd, i, f, (UINT)std::size(f)))
                        (IsPicture(f) ? pics.push_back(f) : (void)(others = true));
            }
            if (pics.empty() && !others) {
                if (HANDLE hh = GetClipboardData(fmtHtml)) {  // web copy: keep <pre>/<code>/headings
                    if (const char* p = (const char*)GlobalLock(hh)) {
                        const size_t bytes = GlobalSize(hh);
                        if (bytes <= kMaxClipboardHtml) htmlBytes.assign(p, bytes);
                        GlobalUnlock(hh);
                    }
                }
                if (HANDLE hp = GetClipboardData(CF_UNICODETEXT)) {  // fallback if HTML converts to nothing
                    if (const wchar_t* p = (const wchar_t*)GlobalLock(hp)) {
                        plain.assign(p, wcsnlen(p, GlobalSize(hp) / sizeof(wchar_t)));
                        GlobalUnlock(hp);
                    }
                }
                if (htmlBytes.empty()) text = plain;
                // a picture with no text beside it: its PNG bytes when there, else the bitmap (cells copied from a
                // spreadsheet come with a bitmap too, and their text wins)
                if (plain.find_first_not_of(L" \t\r\n") == std::wstring::npos) {
                    static const UINT fmtPng = RegisterClipboardFormatW(L"PNG"), fmtMime = RegisterClipboardFormatW(L"image/png");
                    HANDLE p = GetClipboardData(fmtPng);
                    if (!p) p = GetClipboardData(fmtMime);
                    if (!ReadGlobal(p, png) || png.size() < 8 || memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8) != 0) {
                        png.clear();
                        if (!ReadGlobal(GetClipboardData(CF_DIBV5), dib)) ReadGlobal(GetClipboardData(CF_DIB), dib);
                    }
                    if (!png.empty() || !dib.empty()) {
                        htmlBytes.clear();
                        text.clear();
                    }
                }
            }
        }
        CloseClipboard();
    }
    if (!htmlBytes.empty()) {
        text = HtmlClipboardToMarkdown(htmlBytes.data(), htmlBytes.size());
        if (text.empty()) text = plain;
    }
    if (!pics.empty()) InsertPictures(pics);
    if (others) ShowToast(Tr(S_ED_ONLY_PICTURES), 3000);
    else if (!text.empty()) Apply(OpPaste(Ctx(), s.st, text, priv));
    else if (!png.empty() || !dib.empty()) {
        if (g.path.empty()) {  // a Ctrl+N draft has no folder to put the picture beside yet
            ShowToast(Tr(S_ED_PICTURE_NEEDS_SAVE), 4000);
            return;
        }
        std::wstring file = SaveClipboardPicture(png, dib);
        if (file.empty()) {
            ShowToast(Tr(S_ED_PASTE_PICTURE), 4000);
            return;
        }
        if (!InsertPictures({file})) {  // (refused, with its toast: the file it was saved to goes again)
            DeleteFileW(file.c_str());
            RemoveDirectoryW((DirOf(g.path) + L"images").c_str());  // (only when that left it empty)
            return;
        }
        ShowToast(Format(S_ED_PICTURE_SAVED_FMT, (L"images/" + FileNameOf(file)).c_str()), 2500);
    }
}

// ---- undo and redo (§11): verified - a history that no longer fits the text is dropped, never applied
void UndoRedo(bool redo) {
    if (g.editModal > 0 || g.fullPending) return;
    EditSync();
    const EditStep* st = redo ? s.undo.PeekRedo() : s.undo.PeekUndo();
    if (!st) return;
    std::string why;
    if (!ApplySplices(g.src, st->splices, !redo, &why)) {
        DebugLog("undo: %s", why.c_str());
        s.undo.Clear();
        ShowToast(Tr(S_ED_UNDO_RESET), 3000);
        BarChanged();
        return;
    }
    uint32_t at, oldLen, newLen;
    SpliceRange(st->splices, &at, &oldLen, &newLen);
    if (!redo) std::swap(oldLen, newLen);
    s.st = redo ? st->after : st->before;
    s.st.atom = -1;
    s.st.burstBeg = UINT32_MAX;
    s.st.pendOn = s.st.pendOff = 0;
    s.st.wantX = -1;
    s.st.lineAff = 0;
    s.dir = 1;
    s.masks.clear();  // raw-while-typing is about the text being typed, not the text a step brings back
    s.raw.clear();
    if (redo) s.undo.DidRedo();
    else s.undo.DidUndo();
    EditReparse(at, oldLen, newLen);
    UpdateCaretVisible();
    CaretRestart();
    RevealCaret();
    s.splicesSinceEntry++;
    if (!EditDirty()) StripHide(STRIP_LEAVE);
    ArmAutosave();
    ArmJournal();
    StatusTick();
}

// ---- the commands of §8 (Phase 3a): formatting, block styles, lists, quotes, code blocks, inserts, table operations.
// One the context matrix greys (§8.1) does nothing. An insert whose caret lands on an object - a formula or diagram
// block the renderers draw - selects it, as arriving there by the arrows would (§6.2).
void MoveCaret(TextPos next, bool shift, int8_t aff = 0, bool reveal = true);
bool OpenAtomPopup(bool selectAll);
void SelectFormulaFrom(uint32_t at);
void FormatCommand(UINT id, UINT arg) {
    if (g.editModal > 0 || g.fullPending) return;
    EditSync();
    PopoverClose();
    if (!EditCmdEnabled(id, nullptr)) return;
    EditCtx c = Ctx();
    EditResult r;
    switch (id) {
    case CMD_FMT_BOLD: r = OpToggleInline(c, s.st, FMT_BOLD); break;
    case CMD_FMT_ITALIC: r = OpToggleInline(c, s.st, FMT_ITALIC); break;
    case CMD_FMT_STRIKE: r = OpToggleInline(c, s.st, FMT_STRIKE); break;
    case CMD_FMT_CODE: r = OpToggleInline(c, s.st, FMT_CODE); break;
    case CMD_LIST_BULLET: case CMD_LIST_NUMBER: case CMD_LIST_TASK: r = OpList(c, s.st, 7 + (int)(id - CMD_LIST_BULLET)); break;
    case CMD_QUOTE: r = OpQuote(c, s.st); break;
    case CMD_CODEBLOCK: r = OpCodeBlock(c, s.st); break;
    case CMD_INS_TABLE: r = OpInsertTable(c, s.st, arg ? (int)(arg >> 4) : 3, arg ? (int)(arg & 15) : 3); break;
    case CMD_INS_FORMULA: case CMD_INS_FORMULA_BLOCK: r = OpInsertFormula(c, s.st, id == CMD_INS_FORMULA_BLOCK); break;
    case CMD_INS_DIAGRAM: r = OpInsertDiagram(c, s.st, (int)arg); break;
    case CMD_INS_HR: r = OpInsertHr(c, s.st); break;
    default:
        if (id >= CMD_BLOCK_P && id <= CMD_BLOCK_H6) r = OpBlockStyle(c, s.st, (int)(id - CMD_BLOCK_P));
        else if (id >= CMD_TABLE_ROW_ABOVE && id <= CMD_TABLE_DEL) r = OpTable(c, s.st, (int)(id - CMD_TABLE_ROW_ABOVE));
        else return;
    }
    const bool insert = id >= CMD_INS_TABLE && id <= CMD_INS_HR;
    uint32_t at = UINT32_MAX;  // where the insert begins: the new formula is the first one from there
    for (const Splice& sp : r.splices) at = std::min(at, sp.at);
    if (Apply(std::move(r)) && insert) {
        if (!InPhantom() && IsAtomBlock(g.doc, s.focus.block)) MoveCaret(AtomStop(s.focus.block), false, 0);
        if (id == CMD_INS_TABLE && s.focus.block >= 0 && (size_t)s.focus.block < g.H.size()) {  // the whole new table in view
            EnsureLayout((uint32_t)s.focus.block);
            RecomputeY();
            RevealBand(g.Y[s.focus.block], g.H[s.focus.block]);
        }
        if (id == CMD_INS_FORMULA) SelectFormulaFrom(at);
        // a formula or a diagram put in opens its source (§8.8): a formula's `x` selected, to be typed over
        if ((id == CMD_INS_FORMULA || id == CMD_INS_FORMULA_BLOCK || id == CMD_INS_DIAGRAM) && OpenAtomPopup(id != CMD_INS_DIAGRAM))
            pop.fresh = true;
    }
    BarChanged();
}

// The text a at `at` becoming b as one splice: only the middle that differs, never cutting a CRLF or a surrogate pair -
// so an undo step shows what changed (UX-17)
Splice MinimalSplice(uint32_t at, const std::wstring& a, const std::wstring& b) {
    size_t p = 0, n = std::min(a.size(), b.size());
    while (p < n && a[p] == b[p]) p++;
    size_t q = 0;
    while (q < n - p && a[a.size() - 1 - q] == b[b.size() - 1 - q]) q++;
    auto cut = [](const std::wstring& t, size_t i) {
        return i > 0 && i < t.size() && ((t[i - 1] == L'\r' && t[i] == L'\n') ||
                                         (t[i - 1] >= 0xD800 && t[i - 1] <= 0xDBFF && t[i] >= 0xDC00 && t[i] <= 0xDFFF));
    };
    while (p > 0 && (cut(a, p) || cut(b, p))) p--;
    while (q > 0 && (cut(a, a.size() - q) || cut(b, b.size() - q))) q--;
    return Splice{at + (uint32_t)p, a.substr(p, a.size() - q - p), b.substr(p, b.size() - q - p)};
}

// the source text in [0, n) replaced by `text` as one step of the given kind (adoption, discard): the minimal middle
// that differs is the splice, so undo visibly brings the other version back (UX-17). A popup open on the old text
// closes first, keeping what it holds as a step of its own: its binding would point into the new text (Phase 4 notes)
void ReplaceAll(const std::wstring& text, EditKind kind) {
    PopupClose(1);
    const Splice sp = MinimalSplice(0, g.src, text);
    const size_t p = sp.at;
    const std::wstring &removed = sp.removed, &inserted = sp.inserted;
    if (removed.empty() && inserted.empty()) return;
    EditState before = s.st;
    g.src.replace(p, removed.size(), inserted);  // not through EditSplice: the file's own text, lone surrogates and all
    EditStep step;
    step.splices.push_back(sp);
    step.before = before;
    // the caret keeps its place by source offset, clamped (§10.7)
    auto shift = [&](uint32_t o) -> uint32_t {
        if (o <= p) return o;
        if (o >= p + removed.size()) return (uint32_t)(o - removed.size() + inserted.size());
        return (uint32_t)(p + inserted.size());
    };
    s.st.focus = shift(s.st.focus);
    s.st.anchor = shift(s.st.anchor);
    s.st.atom = -1;
    s.st.burstBeg = UINT32_MAX;
    s.st.wantX = -1;
    s.st.lineAff = 0;
    s.st.phantom = Phantom{};  // another text: what the editor showed beside the old one goes
    s.st.pendOn = s.st.pendOff = 0;
    s.masks.clear();
    s.raw.clear();
    step.after = s.st;
    step.kind = kind;
    s.undo.Push(std::move(step), GetTickCount64());
    s.undo.BreakCoalescing();
    if (g.editing) EditReparse((uint32_t)p, (uint32_t)removed.size(), (uint32_t)inserted.size());
}

// ------------------------------------------------------------------------------------------------ source popups (§9)
// A click on an object, Enter or F2 on a selected one, a double click on it in reading mode or an insert opens its
// source popup: the source in a real EDIT on the input thread (IME works there), written into the document 120 ms
// after the typing pauses and drawn anew by the preview worker. Esc puts back the text the popup opened with (the
// session nets to nothing); Ctrl+Enter, a click beside it or a command keep what it holds, as one POPUP undo step.
// The link and code-language popovers (§2.4) are the same panel under the bar, with one field and a button.
bool PopupOn() { return pop.view.kind != PK_NONE; }
bool SourcePopup() { return pop.view.kind != PK_NONE && pop.view.kind < PK_LINK; }
bool g_inputToast = false;             // §9.3's toast, once
uint32_t g_previewSeq = 0;             // the preview worker's jobs, numbered for the process

COLORREF Ref(uint32_t rgb) { return RGB(rgb >> 16, (rgb >> 8) & 255, rgb & 255); }
// the fields' look: a source in the monospace font, an address or a path in the UI font, both 13 DIP of the screen;
// the theme's text on its background
PopupFields FieldsLook() {
    PopupFields f;
    f.fontPx = (int)std::lround(13.f * g.dpi / 96.f);
    f.face = pop.view.multi || pop.view.kind == PK_FORMULA ? g.typo.monoFamily : g.typo.uiFamily;
    f.fg = Ref(g_pal[P_TEXT]);
    f.bg = Ref(g_pal[P_BG]);
    f.dark = PaletteIsDark();
    return f;
}
void FieldRects(RECT rc[2]) {
    PopupRects pr;
    const float sc = Scale();
    for (int f = 0; f < 2; f++) {
        rc[f] = RECT{};
        if (!PopupGeometry(&pr)) continue;
        const float* e = pr.edit[f];
        rc[f] = RECT{(LONG)std::lround(e[0] * sc), (LONG)std::lround(e[1] * sc), (LONG)std::lround(e[2] * sc), (LONG)std::lround(e[3] * sc)};
    }
}
int LinesOf(const std::wstring& t) { return 1 + (int)std::count(t.begin(), t.end(), L'\n'); }

// the panel's fields on the input thread; false = there is none (§9.3)
bool ShowFields(const std::wstring* text, bool selectAll, int tab) {
    PopupFields f = FieldsLook();
    f.n = pop.view.fields;
    f.multi = pop.view.multi;
    f.scroll = f.multi && pop.view.kind != PK_FORMULA;  // (an inline formula is a line or two: no scrollbar)
    f.fixed1 = pop.view.fixed1;
    f.selectAll = selectAll;
    f.tab = tab;
    f.text[0] = text[0];
    f.text[1] = text[1];
    FieldRects(f.rc);
    memcpy(pop.posted, f.rc, sizeof f.rc);
    return PopupFieldsOpen(f);
}

// The object the popup edits, again after a change (an inline one is an image index, which other pictures move): the
// one whose source starts where the binding's does; -1 when the text made it something else (`$` typed in a formula)
void FindAtom() {
    const Doc& d = g.doc;
    int32_t atom = -1;
    if (pop.bind.kind != PK_NONE) {
        TextPos p = TextOfSrc(d, g.src, pop.bind.outerBeg, 1, nullptr);
        if (p.block >= 0 && IsAtomBlock(d, p.block) && d.blockSrc[p.block].line == SrcLineStart(pop.bind.outerBeg)) atom = AtomOfBlock(d, p.block);
        for (size_t i = 0; atom < 0 && i < d.images.size(); i++)
            if (d.images[i].outerBeg == pop.bind.outerBeg && d.images[i].outerEnd == pop.bind.outerEnd) atom = (int32_t)i;
    }
    s.st.atom = atom;
    s.st.focus = s.st.anchor = pop.bind.outerBeg;
    ResolveCaret(false);
    UpdateCaretVisible();
}

void PopupClose(int how);
// the object selected now: its source popup (a rule has none)
bool OpenAtomPopup(bool selectAll) {
    if (!g.editing || g.editModal > 0 || s.st.atom < 0) return false;
    EditSync();
    PopupClose(1);
    PopoverClose();
    AtomBinding b;
    if (!BindAtom(g.doc, g.src, s.st.atom, &b)) return false;
    const int32_t blk = AtomBlockOf(g.doc, s.st.atom);
    if (blk >= 0) EnsureLayout((uint32_t)blk);  // (the panel goes under its box)
    pop = Popup{};
    pop.bind = b;
    pop.before = s.st;
    pop.lineBeg = SrcLineStart(b.outerBeg);
    pop.lineEnd = b.outerEnd;
    while (pop.lineEnd < g.src.size() && g.src[pop.lineEnd] != L'\n' && g.src[pop.lineEnd] != L'\r') pop.lineEnd++;
    pop.lines0 = pop.linesNow = g.src.substr(pop.lineBeg, pop.lineEnd - pop.lineBeg);
    PopupView& v = pop.view;
    v.kind = b.kind;
    v.fields = b.fields;
    // (an inline formula's field is one line: Enter is done, as the hint's Ctrl+Enter - a line break would have gone
    // into the TeX as a blank, Phase 4 notes)
    v.multi = b.kind != PK_IMAGE && b.kind != PK_FORMULA;
    v.fixed1 = b.fixed1;
    v.lines = LinesOf(b.text[0]);
    if (b.fixed1) v.notice = Format(S_ED_POP_REF_FMT, b.label.c_str());
    pop.applied[0] = b.text[0];
    pop.applied[1] = b.text[1];
    const int32_t ii = !(s.st.atom & kAtomBlock) ? s.st.atom : blk >= 0 && g.doc.blocks[blk].kind == BK_IMAGE ? (int32_t)g.doc.blocks[blk].aux : -1;
    if (ii >= 0 && (size_t)ii < g.doc.images.size()) {
        const Image& im = g.doc.images[ii];
        if (im.mathKind && im.state == RS_OK && !im.renderFailed) pop.good = im.math;
    }
    const int tab =b.kind == PK_IMAGE ? 0 : b.kind == PK_DIAGRAM || b.kind == PK_HTML ? 4 : 2;
    if (!ShowFields(b.text, selectAll, tab)) {
        // §9.3: no input thread - the object's lines are shown as their source and edited in place, without IME
        pop = Popup{};
        if (!g_inputToast) ShowToast(Tr(S_ED_NO_INPUT), 4000);
        g_inputToast = true;
        const BlockSrc& bs = g.doc.blockSrc[blk];
        s.raw.push_back({bs.line, bs.outerEnd});
        s.st.focus = s.st.anchor = b.beg[0];
        s.st.atom = -1;
        EditReparse();
        UpdateCaretVisible();
        RevealCaret();
        return false;
    }
    if (b.kind == PK_FORMULA || b.kind == PK_FORMULA_BLOCK) PreviewWarm(1);  // (R22)
    if (b.kind == PK_DIAGRAM) PreviewWarm(2);
    BarChanged();
    UiaChromeChanged();
    return true;
}

// the inline formula an insert just wrote, from `at` on: selected, for its popup
void SelectFormulaFrom(uint32_t at) {
    const Doc& d = g.doc;
    int32_t best = -1;
    for (size_t i = 0; i < d.images.size(); i++)
        if (d.images[i].mathKind == 1 && d.images[i].outerBeg != UINT32_MAX && d.images[i].outerBeg >= at &&
            (best < 0 || d.images[i].outerBeg < d.images[best].outerBeg))
            best = (int32_t)i;
    if (best < 0) return;
    s.st.atom = best;
    s.st.focus = s.st.anchor = d.images[best].outerBeg;
    ResolveCaret(false);
    UpdateCaretVisible();
}

// Does the source still hold the popup's lines where it left them? Every path that changes the text around an open popup
// closes it first (an adoption, a discard, a journal's restore); this is the guard behind them: a binding that is off
// would write the popup's text over other text, and Esc would put the old lines back over it (Phase 4 notes)
bool PopupInPlace() {
    return pop.lineBeg <= pop.lineEnd && pop.lineEnd <= g.src.size() && pop.lineEnd - pop.lineBeg == pop.linesNow.size() &&
           !g.src.compare(pop.lineBeg, pop.linesNow.size(), pop.linesNow);
}

// what the fields hold, written into the source now (120 ms after the typing, and at every commit point)
void PopupApply() {
    KillTimer(g.hwnd, TIMER_EDIT_POPUP);
    if (!SourcePopup() || g.editModal > 0) return;
    if (!PopupInPlace()) {  // the source changed under it: nothing more is written (the popup's text stays in its field)
        DebugLog("popup: its lines moved under it, nothing written");
        return;
    }
    for (int f = 0; f < pop.view.fields; f++) {
        std::wstring t;
        PopupFieldText(f, &t);
        if (t == pop.applied[f] || (f == 1 && pop.view.fixed1)) continue;
        pop.applied[f] = t;
        // (an inline formula emptied is not written as `$$`: it goes with its delimiters when the popup closes)
        if (pop.view.kind == PK_FORMULA && t.find_first_not_of(L" \t\n") == std::wstring::npos) continue;
        Splice sp;
        std::string why;
        if (!AtomSplice(g.src, pop.bind, f, t, g.eol.c_str(), &sp, &why)) {  // a front matter's --- (§9.2)
            pop.view.error = Tr(S_ED_POP_FRONT_END);
            continue;
        }
        pop.view.error.clear();
        if (sp.removed == sp.inserted) continue;
        if (!ApplyRaw({sp})) {  // (never: the binding's edges are the parse's) - the binding is off: the popup goes
            PopupClose(1);
            return;
        }
        CarryPhantom(sp.at, (uint32_t)sp.removed.size(), (uint32_t)sp.inserted.size());
        pop.lineEnd = (uint32_t)(pop.lineEnd + sp.inserted.size() - sp.removed.size());
        pop.linesNow = g.src.substr(pop.lineBeg, pop.lineEnd - pop.lineBeg);
        s.st.focus = s.st.anchor = pop.bind.outerBeg;
        EditReparse(sp.at, (uint32_t)sp.removed.size(), (uint32_t)sp.inserted.size());
        FindAtom();
        AfterChange();
    }
    pop.view.lines = LinesOf(pop.applied[0]);
    BarChanged();
}

// a field's text not in the source yet (the 120 ms after the typing) - any field: a picture's path too (Q_EDIT_BUSY 256)
bool PopupTextPending() {
    if (!SourcePopup()) return false;
    for (int f = 0; f < pop.view.fields; f++) {
        std::wstring t;
        PopupFieldText(f, &t);
        if (t != pop.applied[f] && !(f == 1 && pop.view.fixed1)) return true;
    }
    return false;
}

void NewPhantomAt(int32_t b, bool before, int depth);
// After a popup: the caret after its object (a view scrolled away from it stays where it is). After an object of its
// own just put in, or one that is the last block, that is a new paragraph after it: the next words go there - not into
// the paragraph that follows, nor nowhere while the object stays selected (Phase 4 notes)
void CaretAfterAtom(bool reveal, bool fresh) {
    const int32_t atom = s.st.atom;
    TextPos p = s.focus;
    if (atom < 0) p = TextOfSrc(g.doc, g.src, pop.bind.outerEnd, 1, nullptr);
    else if (!(atom & kAtomBlock)) p.t++;
    else if (int32_t b = NextStopBlock(p.block, 1); b >= 0 && !fresh) p = FirstStopOf(b);
    else if (p.block >= 0) {
        s.st.atom = -1;
        NewPhantomAt(p.block, false, -1);
        return;
    }
    if (p.block >= 0) MoveCaret(SnapStop(p, 1), false, 0, reveal);
}

// how: 0 Esc - the text the popup opened with comes back; 1 kept (Ctrl+Enter, a click beside it, a command, leaving);
// 2 kept, its object scrolled out of sight (the view stays where the reader took it)
void PopupClose(int how) {
    if (!PopupOn()) return;
    PopupFieldsClose();
    KillTimer(g.hwnd, TIMER_EDIT_POPUP);
    if (!SourcePopup() || !PopupInPlace()) {  // a popover: what its field held goes with it (a popup that is off: the same)
        pop = Popup{};
    } else {
        if (how) PopupApply();
        uint32_t end = pop.lineEnd;
        std::wstring now = g.src.substr(pop.lineBeg, end - pop.lineBeg);
        if (!how && now != pop.lines0 && EditSplice(pop.lineBeg, end - pop.lineBeg, pop.lines0)) {
            end = pop.lineBeg + (uint32_t)pop.lines0.size();
            s.st = pop.before;
            EditReparse(pop.lineBeg, (uint32_t)now.size(), (uint32_t)pop.lines0.size());
            FindAtom();
            AfterChange();
        } else if (how && pop.view.kind == PK_FORMULA && pop.applied[0].find_first_not_of(L" \t\n") == std::wstring::npos) {
            // an inline formula left empty goes, with its $…$ and one blank it leaves over (§9.2)
            uint32_t a = pop.bind.outerBeg, e = pop.bind.outerEnd;
            const std::wstring& t = g.src;
            if (e < t.size() && t[e] == L' ' && (a == 0 || t[a - 1] == L' ' || t[a - 1] == L'\n' || t[a - 1] == L'\r')) e++;
            else if (a > 0 && t[a - 1] == L' ' && (e >= t.size() || t[e] == L'\n' || t[e] == L'\r')) a--;
            if (EditSplice(a, e - a, L"")) {
                CarryPhantom(a, e - a, 0);
                end -= e - a;
                s.st.atom = -1;
                s.st.focus = s.st.anchor = a;
                EditReparse(a, e - a, 0);
                AfterChange();
            }
        }
        if (s.st.atom >= 0 || how) CaretAfterAtom(how != 2, pop.fresh && how == 1);
        now = g.src.substr(pop.lineBeg, end - pop.lineBeg);
        if (how && now != pop.lines0) {  // the session as one step
            EditStep step;
            step.splices.push_back(MinimalSplice(pop.lineBeg, pop.lines0, now));
            step.before = pop.before;
            step.before.burstBeg = UINT32_MAX;
            step.after = s.st;
            step.kind = EK_POPUP;
            s.undo.Push(std::move(step), GetTickCount64());
            s.undo.BreakCoalescing();
        }
        const bool dropInsert = !how && pop.fresh;
        pop = Popup{};
        // Esc in the popup an insert opened: the insert goes too - its placeholder (`$x$`, a template) is no one's text
        // (the hint says «Esc — отменить»; Ctrl+Y brings it back, Phase 4 notes)
        if (dropInsert) {
            const EditStep* top = s.undo.PeekUndo();
            if (top && top->kind == EK_STRUCT) UndoRedo(false);
        }
    }
    SetFocus(g.hwnd);
    BarChanged();
    UiaChromeChanged();
}

std::wstring ClipboardText() {
    std::wstring t;
    if (!OpenClipboardRetry()) return t;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        if (const wchar_t* p = (const wchar_t*)GlobalLock(h)) {
            t.assign(p, wcsnlen(p, GlobalSize(h) / sizeof(wchar_t)));
            GlobalUnlock(h);
        }
    CloseClipboard();
    return t;
}

// The link popover (§8.3): the address of the caret's link - a reference link's definition's, with the notice -, or
// for a new link the clipboard's when it holds one (http, https, mailto)
void OpenLinkPopover() {
    EditSync();
    PopupClose(1);
    PopoverClose();
    std::wstring text[2], label;
    bool autolink = false, in = LinkOfCaret(Ctx(), s.st, &text[0], &label, &autolink);
    if (!in) {
        std::wstring clip = ClipboardText();
        if ((!_wcsnicmp(clip.c_str(), L"http://", 7) || !_wcsnicmp(clip.c_str(), L"https://", 8) || !_wcsnicmp(clip.c_str(), L"mailto:", 7)) &&
            clip.size() < 2048 && clip.find_first_of(L" \t\r\n") == std::wstring::npos)
            text[0] = clip;
    }
    pop = Popup{};
    pop.view.kind = PK_LINK;
    pop.view.fields = 1;
    pop.view.remove = in;
    if (!label.empty()) pop.view.notice = Format(S_ED_LINK_REF_FMT, label.c_str());
    if (!ShowFields(text, true, 0)) pop = Popup{};
    BarChanged();
    UiaChromeChanged();
}

// the code language of the caret's block (§8.7): its fence's info string
void OpenLangPopover() {
    EditSync();
    PopupClose(1);
    PopoverClose();
    if (Context() != W_CODE) return;
    const Block& bl = g.doc.blocks[s.focus.block];
    std::wstring text[2];
    if (bl.aux && bl.aux - 1 < g.doc.langNames.size()) text[0] = g.doc.langNames[bl.aux - 1];
    pop = Popup{};
    pop.view.kind = PK_CODELANG;
    pop.view.fields = 1;
    if (!ShowFields(text, true, 0)) pop = Popup{};
    BarChanged();
    UiaChromeChanged();
}

// Enter or [Done] in a popover: the link (a reference link's notice needs a first Enter to be seen) or the language
void PopoverDone() {
    std::wstring t;
    PopupFieldText(0, &t);
    const PopupKind kind = pop.view.kind;
    if (kind == PK_LINK && !pop.view.notice.empty() && !pop.confirmed) {
        pop.confirmed = true;
        BarChanged();
        return;
    }
    const bool confirmed = pop.confirmed;
    PopupClose(1);
    if (g.editModal > 0) return;
    Apply(kind == PK_LINK ? OpLink(Ctx(), s.st, t, confirmed) : OpCodeLang(Ctx(), s.st, t));
    BarChanged();
}

// ---- pictures from files (§8.8): the dialog, dropped files, CF_HDROP
bool IsPicture(const std::wstring& path) {
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring e = ToLower(path.substr(dot + 1));
    for (const wchar_t* x : {L"png", L"jpg", L"jpeg", L"gif", L"bmp", L"svg", L"webp", L"ico", L"tif", L"tiff"})
        if (e == x) return true;
    return false;
}
std::vector<std::wstring> PickPictures() {
    s.lastPrompt = 5;
    s.prompts++;
    std::vector<std::wstring> out;
    std::wstring preset = EnvStr(L"FASTMD_OPEN_FILE");
    if (!preset.empty() || Answers().on) {  // tests say which (|-separated; empty = cancelled)
        for (size_t i = 0; i < preset.size();) {
            size_t e = std::min(preset.find(L'|', i), preset.size());
            if (e > i) out.push_back(preset.substr(i, e - i));
            i = e + 1;
        }
        return out;
    }
    wchar_t file[MAX_PATH * 4] = L"";
    std::wstring dir = DirOf(g.path);
    std::wstring filter = std::wstring(Tr(S_FILTER_IMG)) + L'\0' + L"*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.svg;*.webp;*.ico;*.tif;*.tiff" +
                          L'\0' + Tr(S_FILTER_ALL) + L'\0' + L"*.*" + L'\0';
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = g.hwnd;
    of.lpstrFilter = filter.c_str();
    of.lpstrFile = file;
    of.nMaxFile = (DWORD)std::size(file);
    of.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    ModalScope modal;
    if (GetOpenFileNameW(&of)) out.push_back(file);
    return out;
}
// `![stem](dest)` for each, one after the other, at the caret (§8.8)
bool InsertPictures(const std::vector<std::wstring>& files) {
    std::wstring dests, alts;
    for (const std::wstring& f : files) {
        if (!dests.empty()) dests += L'\n', alts += L'\n';
        dests += PictureDest(DirOf(g.path), f);
        std::wstring name = FileNameOf(f);
        alts += name.substr(0, name.find_last_of(L'.'));
    }
    return !dests.empty() && g.editModal == 0 && Apply(OpInsertImage(Ctx(), s.st, dests, alts));
}
// [Choose file…] of a picture's popup: the path field gets it, as if typed
void ChoosePictureFile() {
    std::vector<std::wstring> f = PickPictures();
    if (f.empty() || !PopupOn()) return;
    std::wstring d = PictureDest(DirOf(g.path), f[0]);
    if (d.size() > 1 && d[0] == L'<') d = d.substr(1, d.size() - 2);
    PopupFieldsSetText(1, d);
}

// the index of the caret's link in Doc::links (the bubble's Open), -1 none
int LinkIndexAtCaret() {
    const Doc& d = g.doc;
    if (s.focus.block < 0 || (size_t)s.focus.block >= d.blocks.size()) return -1;
    const Block& b = d.blocks[s.focus.block];
    uint32_t off = b.runOff, n = b.runCount;
    if (s.focus.cell >= 0 && CellCount(s.focus.block) > s.focus.cell) {
        const Cell& c = d.cells[d.tables[b.aux].cellOff + s.focus.cell];
        off = c.runOff;
        n = c.runCount;
    }
    for (uint32_t k = off; k < off + n; k++) {
        const Run& r = d.runs[k];
        if ((r.flags & F_LINK) && r.start <= s.focus.t && s.focus.t <= r.start + r.len) return (int)r.link;
    }
    return -1;
}
}  // namespace

// ---- the popup's API (app.h)
const PopupView* EditPopup() { return PopupOn() ? &pop.view : nullptr; }

bool EditPopupAnchor(float box[4]) {
    if (!SourcePopup()) return false;
    const int32_t atom = s.st.atom;
    if (atom >= 0 && AtomRect(AtomBlockOf(g.doc, atom), atom & kAtomBlock ? -1 : atom, box)) return true;
    // the text made it something else meanwhile: where its source starts
    TextPos p = TextOfSrc(g.doc, g.src, pop.bind.outerBeg, 1, nullptr);
    float cx, dy, h;
    if (p.block < 0 || !CaretGeomAt(p.t, p.block, p.cell, &cx, &dy, &h, false)) return false;
    box[0] = cx;
    box[1] = dy - g.scrollY;
    box[2] = cx + 1.f;
    box[3] = dy - g.scrollY + h;
    return true;
}

void EditPopupPlaced(const float fields[2][4], bool offscreen) {
    if (!PopupOn()) return;
    if (offscreen) {  // the object left the screen: the popup closes, keeping its text (not while drawing: posted)
        if (SourcePopup() && !pop.view.hidden) PostMessageW(g.hwnd, WM_APP_EDITINPUT, EI_OFFSCREEN, 0);
        return;
    }
    const float sc = Scale();
    RECT rc[2];
    for (int f = 0; f < 2; f++)
        rc[f] = RECT{(LONG)std::lround(fields[f][0] * sc), (LONG)std::lround(fields[f][1] * sc), (LONG)std::lround(fields[f][2] * sc),
                     (LONG)std::lround(fields[f][3] * sc)};
    if (!memcmp(rc, pop.posted, sizeof rc)) return;
    // The panel moved (a scroll, the bar's slide, a picture that arrived): the fields hide while it moves - the canvas
    // draws their text meanwhile - and come back where it stopped (R18)
    memcpy(pop.posted, rc, sizeof rc);
    pop.movedAt = GetTickCount();
    if (!pop.view.hidden) {
        pop.view.hidden = true;
        PopupFieldsMove(rc, false);
    }
    SetTimer(g.hwnd, TIMER_EDIT_UI, 120, nullptr);
}

void EditPopupClickOutside(bool onOpener) {
    (void)onOpener;
    PopupClose(SourcePopup() ? 1 : 0);
}

void EditPopupDismiss() {
    if (PopupOn() && !SourcePopup()) PopupClose(0);
}

void EditOnInput(WPARAM ev, LPARAM lp) {
    if (!PopupOn() || !g.editing) return;
    switch (ev) {
    case EI_TEXT:
        if (SourcePopup()) SetTimer(g.hwnd, TIMER_EDIT_POPUP, 120, nullptr);
        break;
    case EI_FOCUS:
        pop.view.focus = (int)lp - 1;
        BarChanged();
        break;
    case EI_OFFSCREEN: PopupClose(2); break;
    case EI_KEY: {
        const UINT vk = LOWORD(lp);
        if (vk == VK_ESCAPE) Command(CMD_POPUP_CANCEL);
        else if (vk == VK_RETURN) Command(CMD_POPUP_DONE);
        else if (vk == 'S') Command(CMD_SAVE);
        else if (vk == 'W') PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
        break;
    }
    }
}

bool EditPopupCommit() {
    if (!PopupOn()) return false;
    MSG m;  // what the fields posted that the UI thread has not seen yet, in order: a queued Esc still cancels (D20)
    while (PopupOn() && PeekMessageW(&m, g.hwnd, WM_APP_EDITINPUT, WM_APP_EDITINPUT, PM_REMOVE)) EditOnInput(m.wParam, m.lParam);
    if (SourcePopup()) PopupApply();
    return true;
}

// The formula or diagram the popup is bound to - not the others on its lines: they go through the picture worker, or
// they would all share the one preview slot and push each other out (after a theme switch only the last would be
// drawn anew, Phase 4 notes). The binding follows every change, so its start is the object's start in the new model.
bool EditPopupHolds(const Image& im) {
    return SourcePopup() && im.mathKind && im.outerBeg != UINT32_MAX && im.outerBeg == pop.bind.outerBeg;
}

bool EditPreviewClaim(const Image& im, const std::wstring& key) {
    if (!EditPopupHolds(im)) return false;
    pop.previewSeq = ++g_previewSeq;
    // the popup's own last job, displaced before the worker began it, is dropped: its entry is forgotten, not pending
    if (PreviewRequest(pop.previewSeq, key, im, pop.good, pop.claimed)) {
        auto it = g.renders.find(pop.claimed);
        if (it != g.renders.end() && it->second.state == RS_PENDING) g.renders.erase(it);
    }
    pop.claimed = key;
    return true;
}

void EditPreviewKnown(const Image& im, const std::wstring& key, uint8_t state) {
    if (!EditPopupHolds(im) || key == pop.claimed || state == RS_PENDING) return;
    // The popup's text is a source the table knows (typed back, or broken the same way before): no job goes out, so
    // the error line comes from the table - and a result of an older job says nothing any more (Phase 4 notes)
    pop.claimed = key;
    pop.previewSeq = pop.previewDone = ++g_previewSeq;
    if (state == RS_OK) pop.view.error.clear();
    else pop.view.error = Tr(pop.view.kind == PK_DIAGRAM ? S_ED_ERR_DIAGRAM : S_ED_ERR_FORMULA);
    BarChanged();
}

void EditOnPreview(PreviewResult* p) {
    if (!p) return;
    // The popup's latest render says what its error line shows; an older one (a newer was asked for meanwhile, or the
    // last one of a popup closed since) still fills the table - a picture may be waiting for it
    if (SourcePopup() && p->seq == pop.previewSeq) {
        pop.previewDone = p->seq;
        if (!p->good.empty()) pop.good = std::move(p->good);
        pop.view.error = p->r.ok ? L"" : Tr(pop.view.kind == PK_DIAGRAM ? S_ED_ERR_DIAGRAM : S_ED_ERR_FORMULA);
    }
    auto* batch = new std::vector<RenderResult>();
    batch->emplace_back();  // (the picture worker's way of filling a batch: one instantiation for both)
    batch->back() = std::move(p->r);
    delete p;
    OnImagesLoaded(batch);  // the table's entry, every picture of that source, their blocks laid out anew
    BarChanged();
}

bool EditDropFiles(HANDLE h) {
    if (!g.editing) return false;
    HDROP drop = (HDROP)h;
    POINT pt{};
    DragQueryPoint(drop, &pt);
    std::vector<std::wstring> pics;
    std::wstring other;
    wchar_t f[MAX_PATH * 4];
    for (UINT i = 0, n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0); i < n; i++)
        if (DragQueryFileW(drop, i, f, (UINT)std::size(f))) {
            if (IsPicture(f)) pics.push_back(f);
            else if (other.empty()) other = f;
        }
    if (!pics.empty() && g.editModal == 0) {  // (UX-14) pictures go in where they were dropped
        EditSync();
        PopupClose(1);
        DocHit h;
        if (HitTestDocAt(pt.x / Scale(), pt.y / Scale(), &h) && h.block >= 0) MoveCaret(SnapStop(TextPos{h.pos, h.block, h.cell}, 0), false);
        InsertPictures(pics);
    } else if (!other.empty()) {
        OpenDocument(other, true, 0, true);  // another file: through the leave-document rules
    }
    return true;
}

bool EditBubble(float box[4], std::wstring* dest) {
    if (!g.editing || PopupOn() || PopoverOpen() || g.selecting || g.barSliding || s.st.anchor != s.st.focus || s.st.atom >= 0 ||
        GetTickCount() - g_typedAt < 950 || !g.doc.hasMap)
        return false;
    std::wstring label;
    bool autolink = false;
    TextPos a, b;
    if (!LinkOfCaret(Ctx(), s.st, dest, &label, &autolink, &a, &b) || (size_t)a.block >= g.cache.size() || !g.cache[a.block])
        return false;
    float x0, y0, h0, x1, y1, h1;
    if (!CaretGeomAt(a.t, a.block, a.cell, &x0, &y0, &h0, false) || !CaretGeomAt(b.t, b.block, b.cell, &x1, &y1, &h1, false))
        return false;
    box[0] = std::fabs(y0 - y1) < 1.f ? x0 : x1;  // under the link's last line, from where the link starts on it
    box[1] = y1 + h1 - g.scrollY;
    box[2] = box[0];
    box[3] = box[1];
    return true;
}

std::wstring EditPrivateSlice() {
    if (!g.editing) return L"";
    EditSync();
    return BalancedSlice(Ctx(), s.st);
}

void EditSync() {
    if (s.st.burstBeg == UINT32_MAX) return;
    if (g.hwnd) KillTimer(g.hwnd, TIMER_EDIT_REPARSE);
    uint32_t beg = s.st.burstBeg, len = s.st.focus >= beg ? s.st.focus - beg : 0;
    s.st.burstBeg = UINT32_MAX;
    s.dir = 1;
    EditReparse(beg, 0, len);
    UpdateCaretVisible();
}

// ------------------------------------------------------------------------------------------------ entering (§2.1)
namespace {
// the bar slides in or out in 150 ms, the scroll position absorbing it (§12.1)
void SetBarT(float t) {
    g.barT = std::clamp(t, 0.f, 1.f);
    if (!g.doc.blocks.empty() && g.Y.size() == g.doc.blocks.size()) RecomputeY();
    float comp = std::min(EditInset(), s.maxComp), d = comp - g.barComp;
    g.barComp = comp;
    // Every frame puts the scroll position on whole device pixels. The make-up goes on from where the last step left
    // it, not from that rounded value - else up to half a pixel per step adds up, and the page ends a few pixels away
    // from where it was (a scroll the reader made meanwhile is more than that, and is kept).
    float from = std::fabs(g.scrollY - s.slideY) * Scale() <= 0.51f ? s.slideY : g.scrollY;
    g.scrollY = s.slideY = std::clamp(from + d, 0.f, MaxScroll());
    g.targetY = std::clamp(g.targetY + d, 0.f, MaxScroll());
    BarChanged();
}

void SlideDone() {
    g.barSliding = false;
    FindRelayoutInput();  // the find box shows again, under the bar
    if (g.editing) RevealCaret();
    BarChanged();
    UiaChromeChanged();  // the bar's buttons came or went
}

void StartSlide(bool in, bool instant) {
    s.slideFrom = g.barT;
    s.slideTo = in ? 1.f : 0.f;
    s.slideT0 = Qpc();
    s.slideY = g.scrollY;
    s.maxComp = in ? std::min(44.f / g.cfg.zoom, g.scrollY) : g.barComp;
    BOOL anim = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
    if (instant || !g.cfg.smoothScroll || !anim) {
        SetBarT(s.slideTo);
        SlideDone();
        return;
    }
    g.barSliding = true;
    FindRelayoutInput();  // hidden while the bar moves (R18)
}

void ShowHint() {  // the first entry ever, per profile (§2.1)
    s.hintPending = false;
    RegSetDword(L"EditHintShown", 1);
    ShowToast(Tr(S_ED_HINT_FIRST), 4000);
}

bool ReadForEntry(DiskState& d, DiskRefusal* dr) {
    std::string bytes;
    DWORD e = 0;
    SaveState rs = ReadDisk(g.path.c_str(), bytes, &d, &e);
    if (rs != SS_SAVED) {
        ShowToast(Format(S_ED_NO_READ_FMT, WhyText(rs)), 3000);
        return false;
    }
    *dr = DecodeDisk(bytes, AnsiCodePage(), d);
    return true;
}

void ReleaseMutex_() {
    if (s.mutex) {
        CloseHandle(s.mutex);
        s.mutex = nullptr;
    }
}

// where the reading-mode caret is, by block and offset: the map parse has the same blocks (only code blocks' text can
// differ at their end, F4)
struct ReadingPos { int32_t block = -1, cell = -1; uint32_t off = 0; };
ReadingPos ReadingCaret() {
    ReadingPos r;
    if (g.doc.blocks.empty()) return r;
    uint32_t pos = g.selFocus;
    uint32_t b = BlockOfPos(pos);
    const Block& bl = g.doc.blocks[b];
    r.block = (int32_t)b;
    r.off = pos >= bl.textOff ? pos - bl.textOff : 0;
    if (bl.kind == BK_TABLE && bl.aux < g.doc.tables.size()) {
        const Table& tb = g.doc.tables[bl.aux];
        for (uint32_t c = 0; c < tb.rows * tb.cols; c++) {
            const Cell& cell = g.doc.cells[tb.cellOff + c];
            if (pos >= cell.textOff && pos <= cell.textOff + cell.textLen) {
                r.cell = (int32_t)c;
                r.off = pos - cell.textOff;
                break;
            }
        }
    }
    return r;
}
TextPos FromReading(const ReadingPos& r) {
    if (r.block < 0 || (size_t)r.block >= g.doc.blocks.size()) return DocFirst();
    const Block& bl = g.doc.blocks[r.block];
    if (r.cell >= 0 && CellCount(r.block) > r.cell) {
        const Cell& c = g.doc.cells[g.doc.tables[bl.aux].cellOff + r.cell];
        return TextPos{c.textOff + std::min(r.off, c.textLen), r.block, r.cell};
    }
    return TextPos{bl.textOff + std::min(r.off, bl.textLen), r.block, -1};
}

// a caret (or an object atom) at a text position
void PlaceAt(TextPos p, bool keepAnchor) {
    p = SnapStop(p, 1);
    if (p.block < 0) return;
    if (IsAtomBlock(g.doc, p.block) && !keepAnchor) {
        s.st.atom = AtomOfBlock(g.doc, p.block);
        p = AtomStop(p.block);
    } else {
        s.st.atom = -1;
    }
    uint32_t src = SrcOfText(g.doc, g.src, p, MAP_CARET);
    if (src == UINT32_MAX) return;
    s.st.focus = src;
    s.focus = p;
    s.trail = 0;
    if (!keepAnchor) {
        s.st.anchor = src;
        s.anchor = p;
    }
    Publish();
}

// the object atom under a point, if the press was on one: a picture or formula in a line (-1 = none)
int32_t InlineAtomAt(const DocHit& h) {
    if (!h.inside || h.block < 0 || h.under == UINT32_MAX || h.under >= g.doc.text.size() || g.doc.text[h.under] != 0xFFFC)
        return -1;
    const Block& b = g.doc.blocks[h.block];
    auto find = [&](uint32_t off, uint32_t n) -> int32_t {
        for (uint32_t k = 0; k < n; k++) {
            const Run& r = g.doc.runs[off + k];
            if ((r.flags & F_IMAGE) && r.start == h.under) return (int32_t)r.image;
        }
        return -1;
    };
    int32_t im = find(b.runOff, b.runCount);
    if (im < 0 && h.cell >= 0 && CellCount(h.block) > h.cell) {
        const Cell& c = g.doc.cells[g.doc.tables[b.aux].cellOff + h.cell];
        im = find(c.runOff, c.runCount);
    }
    return im;
}
void SelectInlineAtom(int32_t image, const DocHit& h) {
    TextPos p{h.under, h.block, h.cell};
    uint32_t src = SrcOfText(g.doc, g.src, p, MAP_OUTER_START);
    if (src == UINT32_MAX) return;
    s.st.focus = s.st.anchor = src;
    s.st.atom = image;
    s.focus = s.anchor = p;
    s.trail = 0;
    Publish();
}
}  // namespace

bool EditEnter(EnterHow how, float x, float y) {
    if (g.editing) return true;
    if (!g.HasDocument() || g.editModal > 0 || !g.ready || g.firstFrame || BenchActive()) return false;
    if (g.loadFailed) {
        ShowToast(Tr(S_ED_NO_LOAD), 3000);
        return false;
    }
    if (g.fullPending) {  // entered by itself once the full parse arrives (within 2 s)
        ShowToast(Tr(S_ED_LOADING), 3000);
        s.entryPending = true;
        s.entryAskedAt = GetTickCount();
        s.entryHow = how;
        s.entryX = x;
        s.entryY = y;
        return false;
    }
    s.entryPending = false;
    if (DataDir().empty()) {
        ShowToast(Tr(S_ED_NO_DATADIR), 3000);
        return false;
    }
    // An interrupted save of this file waits on the strip: the file may be torn, and a torn file is no baseline - the
    // edits would go on top of it, and a Restore after them would meet them as a conflict (§10.5). The reader decides
    // what to do with it first.
    if (!s.recovery.empty()) {
        ShowToast(Tr(S_ED_RECOVERY_FIRST), 3000);
        return false;
    }
    if (!g.untitled) {
        // §10.1, in this order: readable, not binary, not UTF-16 BE, UTF-16 of even length, not a stateful code page;
        // the text on screen (else it is read again, once); written back byte for byte
        DiskState d;
        DiskRefusal dr = DR_OK;
        for (int round = 0;; round++) {
            if (!ReadForEntry(d, &dr)) return false;
            StrId why = S_COUNT;
            switch (dr) {
            case DR_BINARY: why = S_ED_BINARY; break;
            case DR_UTF16BE: why = S_ED_UTF16BE; break;
            case DR_UTF16ODD: why = S_ED_UTF16ODD; break;
            case DR_STATEFUL: why = S_ED_LOSSY; break;
            default: break;
            }
            if (why != S_COUNT) {
                ShowToast(Tr(why), 3000);
                return false;
            }
            if (d.text == g.src) break;
            if (round) {  // changed again meanwhile
                ShowToast(Format(S_ED_NO_READ_FMT, Tr(S_ED_WHY_UNKNOWN)), 3000);
                return false;
            }
            ReloadDocument();  // the file is not what the window shows: read it again, and check it all once more
            if (g.loadFailed || g.fullPending) return EditEnter(how, x, y);
        }
        if (dr != DR_OK) {
            ShowToast(Tr(S_ED_LOSSY), 3000);
            return false;
        }
        // another FastMD window edits the same file (D18)
        HANDLE m = CreateMutexW(nullptr, FALSE, EditMutexName(d.volume, d.index).c_str());
        if (!m || GetLastError() == ERROR_ALREADY_EXISTS) {
            if (m) CloseHandle(m);
            StripShow(STRIP_OTHER_WINDOW);
            return false;
        }
        ReleaseMutex_();
        s.mutex = m;
        StripHide(STRIP_OTHER_WINDOW);
        d.valid = true;
        g.disk = std::move(d);
        g.eol = DiskEol(g.disk);
        // the write probe (D17): a read-only file enters and says so at once, and is never autosaved
        DWORD pe = 0;
        SaveState probe = WriteProbe(g.path.c_str(), &pe);
        s.saveState = probe == SS_READONLY || probe == SS_DENIED ? SS_READONLY : SS_SAVED;
    }
    uint32_t jv;
    uint64_t ji;
    JournalId(&jv, &ji);
    if (!g.untitled) PurgeRecovery(RecoveryDir(), 14, RecoveryPrefix(jv, ji));

    // the reading caret only while the reader can see it: not the one left far above by the last edit session (§2.1)
    float cx, cy, ch;
    bool haveCaret = (g.caretOn || HasSelection()) && CaretPoint(g.selFocus, &cx, &cy, &ch) && cy + ch > 0 && cy < ViewH();
    ReadingPos rp = ReadingCaret();
    s.entryReadPos = UINT32_MAX;
    uint32_t pos;
    if (how == ENTER_POINT && HitTestDoc(x, y, &pos, nullptr)) s.entryReadPos = pos;  // (a triple click's paragraph)
    TocFreeze(true);  // the outline neither docks nor undocks while editing (§12.7)
    g.editing = true;
    s.st = EditState();
    s.dir = 1;
    s.pendingHigh = 0;
    EditReparse();  // the map parse; every block that lays out the same keeps its layout
    // where the caret lands (§2.1)
    TextPos p = DocFirst();
    if (how == ENTER_POINT) {
        DocHit h;
        if (HitTestDocAt(x, y, &h) && h.block >= 0) {
            int32_t im = InlineAtomAt(h);
            if (im >= 0) {
                SelectInlineAtom(im, h);
                p.block = -2;  // placed
            } else {
                p = TextPos{h.pos, h.block, h.cell};
            }
        }
    } else if (haveCaret) {
        p = FromReading(rp);
    } else {  // the first text block whose top is visible below the bar
        float below = g.scrollY + std::min(44.f / g.cfg.zoom, g.scrollY) + 1.f;
        for (uint32_t i = FirstVisible(g.scrollY); i < g.doc.blocks.size() && g.Y[i] < g.scrollY + ViewH(); i++) {
            if (!HasStops((int32_t)i) || IsAtomBlock(g.doc, (int32_t)i)) continue;
            p = FirstStopOf((int32_t)i);
            if (g.Y[i] >= below) break;
        }
    }
    if (p.block != -2) PlaceAt(p, false);
    if (how == ENTER_POINT && s.st.atom < 0 && s.focus.block >= 0) {  // pressed right of a wrapped line: at its end
        s.st.lineAff = AffFor(s.focus, y + g.scrollY);
        Publish();
    }
    s.enteredAt = GetTickCount();
    s.enteredByDouble = how == ENTER_POINT && g.clickCount == 2;
    s.splicesSinceEntry = 0;
    g.caretOn = true;
    g.selecting = false;
    s.focused = GetFocus() == g.hwnd;
    if (s.focused && CreateCaret(g.hwnd, nullptr, 2, 16)) s.sysCaret = true;
    StartSlide(true, false);
    if (s.saveState == SS_READONLY) StripShow(STRIP_READONLY);
    CaretRestart();
    UpdateTitle(true);
    UiaDocumentChanged();
    StatusTick();
    // The first entry ever, per profile, says how to leave - once the double click that entered can no longer turn out
    // to be a triple click (which would take the entry back, UX-5)
    s.hintPending = !RegGetDword(L"EditHintShown", 0);
    if (s.hintPending && !s.enteredByDouble) ShowHint();
    else if (s.hintPending) SetTimer(g.hwnd, TIMER_EDIT_UI, GetDoubleClickTime() + 20, nullptr);
    if (how == ENTER_POINT && s.st.atom >= 0) OpenAtomPopup(false);  // a double click on an object: its source (§2.1)
    else if (!g.doc.images.empty())  // a document with formulas: TeX loaded ahead of the first one typed (R22)
        for (const Image& im : g.doc.images)
            if (im.mathKind == 1 || im.mathKind == 2) { PreviewWarm(1); break; }
    return true;
}

void EditExit(bool silent) {
    if (!g.editing) return;
    EditSync();
    PopupClose(1);  // (kept: what a popup holds is in the source before anything is saved or left, D20)
    PopoverClose();
    WaitJob();  // a save in flight lands now, while edit mode can still take its result - never after leaving
    for (UINT_PTR t : {TIMER_CARET, TIMER_EDIT_SAVE, TIMER_EDIT_RETRY, TIMER_EDIT_REPARSE, TIMER_EDIT_JOURNAL, TIMER_EDIT_IDLE})
        KillTimer(g.hwnd, t);
    s.saveArmed = s.retryArmed = s.journalArmed = false;
    s.hintPending = false;
    ReleaseMutex_();
    TocFreeze(false);
    // the caret by block and offset: the reading parse has the same blocks
    ReadingPos rp;
    rp.block = s.focus.block;
    rp.cell = s.focus.cell;
    uint32_t lo = 0, hi = 0;
    if (RangeOfPos(s.focus, &lo, &hi)) rp.off = s.focus.t - lo;
    if (g.sourceView) g.lowerText.clear();
    g.editing = false;
    g.sourceView = g.sourcePending = false;
    g.sourceLines.clear();
    g.sourceX = 0;
    s.st.atom = -1;
    s.st.burstBeg = UINT32_MAX;
    s.st.phantom = Phantom{};  // a phantom lives only in edit mode (§6.7)
    s.masks.clear();
    s.raw.clear();
    g.phantomBlock = -1;
    g.phantomCaret = false;
    g.phantomH = 0;
    g.selAtomBlock = g.selAtomImage = -1;
    g.caretVisible = false;
    g.caretBlock = g.caretCell = -1;
    g.caretTrail = 0;
    g.caretAff = 0;
    if (s.sysCaret) {
        DestroyCaret();
        s.sysCaret = false;
    }
    StripHideEditing();
    if (!Failing(s.saveState) || !EditDirty()) s.saveState = SS_SAVED;
    if (!silent) {
        EditReparse();  // the reading parse: copy as Markdown gets its map back, code blocks their usual ends
        TextPos p = FromReading(rp);
        g.selAnchor = g.selFocus = p.t;
        g.caretOn = true;  // the caret stays where it was, collapsed (§2.2)
        StartMeasure();
    }
    StartSlide(false, silent);
    UpdateTitle(true);
    UiaDocumentChanged();
    CrashPrivacy(EditDirty());
    BarChanged();
}

bool EditLeave() {
    if (!g.editing) return true;
    if (g.untitled) return CanLeaveDocument();
    PopupClose(1);  // first: an inline formula left empty goes with its $…$ - a change the flush below must see (Phase 4)
    SaveState st = Flush();
    if (st != SS_SAVED) {  // the edits stay, and the strip says why and what can be done (§2.2)
        s.leaveWhy = st;
        StripShow(STRIP_LEAVE);
        return false;
    }
    StripHide(STRIP_LEAVE);
    EditExit(false);
    return true;
}

void EditOnFullDoc() {
    if (!s.entryPending) return;
    if (g.editModal > 0) {  // inside a menu or a dialog nothing enters: once it is over (§10.10)
        s.fullDocPending = true;
        return;
    }
    s.entryPending = false;
    if (g.sourcePending) {
        g.sourcePending = false;
        SourceToggle();
    } else if (GetTickCount() - s.entryAskedAt <= 2000) EditEnter(s.entryHow, s.entryX, s.entryY);
}

void EditSlideStep() {
    if (!g.barSliding) return;
    float u = std::min(1.f, Micros(s.slideT0, Qpc()) / 150000.f);
    float e = 1.f - (1.f - u) * (1.f - u) * (1.f - u);  // cubic ease-out
    SetBarT(s.slideFrom + (s.slideTo - s.slideFrom) * e);
    if (u >= 1.f) SlideDone();
}

// ------------------------------------------------------------------------------------------------ leaving the document
namespace {
std::wstring SaveAsTarget() {
    s.lastPrompt = 4;
    s.prompts++;
    std::wstring preset = EnvStr(L"FASTMD_SAVE_AS");
    if (!preset.empty() || Answers().on) return preset;  // tests say where (an empty answer = cancelled)
    wchar_t file[MAX_PATH * 4] = L"";
    wcsncpy_s(file, DocumentName().c_str(), _TRUNCATE);
    std::wstring dir = DirOf(g.path);
    std::wstring filter = std::wstring(Tr(S_FILTER_MD)) + L'\0' + L"*.md;*.markdown;*.mdown;*.mkd;*.mdx;*.txt" + L'\0' +
                          Tr(S_FILTER_ALL) + L'\0' + L"*.*" + L'\0';
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = g.hwnd;
    of.lpstrFilter = filter.c_str();
    of.lpstrFile = file;
    of.nMaxFile = (DWORD)std::size(file);
    of.lpstrDefExt = L"md";
    of.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_NOREADONLYRETURN;
    ModalScope modal;
    return GetSaveFileNameW(&of) ? std::wstring(file) : std::wstring();
}

bool Relative(const std::wstring& ref) {
    if (ref.empty() || ref[0] == L'#' || ref[0] == L'/' || ref[0] == L'\\') return false;
    size_t colon = ref.find(L':'), slash = ref.find_first_of(L"/\\");
    return colon == std::wstring::npos || (slash != std::wstring::npos && slash < colon);
}
int RelativeRefs() {
    int n = 0;
    for (const std::wstring& l : g.doc.links) n += Relative(l);
    for (const Image& im : g.doc.images)
        if (!im.mathKind && im.url.empty() && im.srcBeg != UINT32_MAX && im.srcEnd <= g.src.size() && im.srcEnd > im.srcBeg)
            n += Relative(g.src.substr(im.srcBeg, im.srcEnd - im.srcBeg));
    return n;
}

// Save As (§10.7, D16): the whole text in the current encoding to a new file, moved over the target; then the document
// is that file - its path, folder, watcher, identity, mutex, title, recent list.
bool SaveAs() {
    if (g.fullPending || g.loadFailed) return false;
    EditSync();
    std::wstring target = SaveAsTarget();
    if (target.empty()) return false;
    wchar_t full[MAX_PATH * 4];
    if (GetFullPathNameW(target.c_str(), (DWORD)std::size(full), full, nullptr)) target = full;
    // another window edits the file at that path: writing over it would leave two editors on one file (D18)
    std::string had;
    DiskState od;
    DWORD oe = 0;
    if (ReadDisk(target.c_str(), had, &od, &oe) == SS_SAVED && (od.volume != g.disk.volume || od.index != g.disk.index)) {
        if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, EditMutexName(od.volume, od.index).c_str())) {
            CloseHandle(m);
            ShowToast(Tr(S_ED_OTHER_WINDOW), 3000);
            return false;
        }
    }
    bool otherFolder = CompareStringOrdinal(DirOf(target).c_str(), -1, DirOf(g.path).c_str(), -1, TRUE) != CSTR_EQUAL;
    if (otherFolder) {
        int n = RelativeRefs();
        if (n > 0 && Ask(3, Format(S_ED_ASK_RELLINKS_FMT, n), MB_YESNO) != IDYES) return false;
    }
    std::string bytes = g.disk.header, body;
    size_t bad;
    const char* why;
    if (!EncodeText(g.disk.cp, g.src.data(), g.src.size(), body, &bad, &why)) {
        bytes = "\xEF\xBB\xBF";  // not in the file's encoding: UTF-8 then
        EncodeText(CP_UTF8, g.src.data(), g.src.size(), body, &bad, &why);
    }
    bytes += body;
    DWORD e = 0;
    WaitJob();
    if (!WriteNewFile(target.c_str(), bytes, &e)) {
        ShowToast(Format(S_ED_NO_READ_FMT, WhyText(SS_FAILED)), 3000);
        return false;
    }
    std::string back;
    DiskState d;
    if (ReadDisk(target.c_str(), back, &d, &e) != SS_SAVED || DecodeDisk(back, AnsiCodePage(), d) != DR_OK) return false;
    DeleteJournal();
    s.pending = RecoveryInfo();
    StopWatcher();
    g.path = target;
    g.untitled = false;
    g.doc.baseDir = DirOf(target);
    d.valid = true;
    g.disk = std::move(d);
    g.eol = DiskEol(g.disk);
    g.fileTime = g.disk.mtime;
    g.fileSize = g.disk.size;
    if (g.editing) {
        ReleaseMutex_();
        s.mutex = CreateMutexW(nullptr, FALSE, EditMutexName(g.disk.volume, g.disk.index).c_str());
    }
    DWORD pe = 0;
    SaveState probe = WriteProbe(g.path.c_str(), &pe);
    s.saveState = probe == SS_READONLY || probe == SS_DENIED ? SS_READONLY : SS_SAVED;
    for (int k : {STRIP_READONLY, STRIP_MISSING, STRIP_CONFLICT, STRIP_ENCODING, STRIP_LEAVE}) StripHide(k);
    if (s.saveState == SS_READONLY && g.editing) StripShow(STRIP_READONLY);
    EditReparse();  // relative pictures resolve anew
    StartWatcher();
    SHAddToRecentDocs(SHARD_PATHW, g.path.c_str());
    UpdateTitle(true);
    StatusTick();
    EditAfterOpen();
    return true;
}

void Discard() {  // the edits go: the source is the disk's text again, and so is nothing left to save
    // A save in flight lands first: had the worker written the edits, reverting only the window would leave the file
    // with them and reading mode showing what it does not hold. If it did, there is nothing left to discard.
    WaitJob();
    DeleteJournal();
    if (EditDirty()) ReplaceAll(g.disk.text, EK_DISCARD);
    KillTimer(g.hwnd, TIMER_EDIT_SAVE);
    s.saveArmed = false;
    s.saveState = SS_SAVED;
    StatusTick();
}

// "Overwrite the file with my edits" (§10.7): the disk's version is kept aside, taken as the baseline (the reader
// consented), and the edits are saved over it at once.
SaveState OverwriteDisk() {
    WaitJob();
    std::string bytes;
    DiskState now;
    DWORD e = 0;
    SaveState rs = ReadDisk(g.path.c_str(), bytes, &now, &e);
    if (rs != SS_SAVED) return rs;
    std::wstring kept;
    if (WriteTheirs(RecoveryDir(), g.disk.volume, g.disk.index, bytes, &kept)) {
        if (!s.theirs.empty() && s.theirs != kept) DeleteFileW(s.theirs.c_str());
        s.theirs = kept;
    }
    UINT cp = g.disk.cp;
    std::string header = g.disk.header;
    DiskRefusal dr = DecodeDisk(bytes, g.disk.cp != CP_UTF8 && g.disk.cp != 1200 ? g.disk.cp : AnsiCodePage(), now);
    now.valid = true;
    bool whole = dr != DR_OK;  // bytes that cannot be spliced are written anew, in the file's own encoding
    if (whole) {
        now.cp = cp;
        now.header = header;
    }
    g.disk = std::move(now);
    g.fileTime = g.disk.mtime;
    g.fileSize = g.disk.size;
    s.saveState = SS_SAVED;
    StripHide(STRIP_CONFLICT);
    SaveState st = SaveWith(true, whole, 0, std::string());
    Saved(st);
    return st;
}

// "Save as UTF-8" (§10.4): the header becomes EF BB BF and the whole text is written as UTF-8, once
SaveState ConvertUtf8() {
    WaitJob();
    s.saveState = SS_SAVED;
    SaveState st = SaveWith(true, true, CP_UTF8, "\xEF\xBB\xBF");
    Saved(st);
    return st;
}
}  // namespace

bool CanLeaveDocument() {
    // Reading mode is never dirty: leaving edit mode saved or discarded (only the test hook splices without it)
    if (!g.editing) return true;
    if (g.editModal == 0) PopupClose(1);  // (as EditLeave: the popup's last change before the flush)
    const std::wstring name = DocumentName();
    auto saveAsOrDiscard = [&](int kind, const std::wstring& q) -> bool {  // false = stay
        int b = Ask(kind, q, MB_YESNOCANCEL);
        if (b == IDCANCEL) return false;
        if (b == IDYES) return SaveAs();
        Discard();
        return true;
    };
    SaveState st = SS_SAVED;
    if (g.untitled) {
        EditSync();
        if (EditDirty() && !saveAsOrDiscard(1, Format(S_DRAFT_SAVE_FMT, name.c_str()))) return false;
    } else {
        st = Flush();
    }
    if (st != SS_SAVED) {
        switch (st) {
        case SS_MISSING: case SS_DENIED: case SS_READONLY:
            if (!saveAsOrDiscard(1, Format(S_ED_ASK_SAVE_AS_FMT, name.c_str(), WhyText(st)))) return false;
            break;
        case SS_CONFLICT: {
            int a = Ask(1, Format(S_ED_ASK_CONFLICT_FMT, name.c_str()), MB_YESNOCANCEL);
            if (a == IDCANCEL) return false;
            if (a == IDYES) {
                if (OverwriteDisk() != SS_SAVED) return false;
            } else if (!saveAsOrDiscard(2, Tr(S_ED_ASK_CONFLICT2))) {
                return false;
            }
            break;
        }
        case SS_UNENCODABLE: {
            int a = Ask(1, Format(S_ED_ASK_UTF8_FMT, BadCharText().c_str(), CodePageName(g.disk.cp).c_str()), MB_YESNOCANCEL);
            if (a == IDCANCEL) return false;
            if (a == IDYES) {
                if (ConvertUtf8() != SS_SAVED) return false;
            } else if (!saveAsOrDiscard(2, Format(S_ED_ASK_SAVE_AS_FMT, name.c_str(), WhyText(st)))) {
                return false;
            }
            break;
        }
        default: {  // busy, unknown, failed: once more, then the Save As question
            int a = Ask(1, Format(S_ED_ASK_RETRY_FMT, name.c_str(), WhyText(st)), MB_YESNOCANCEL);
            if (a == IDCANCEL) return false;
            if (a == IDYES) {
                SaveState again = SaveNow(true);
                if (again != SS_SAVED && !saveAsOrDiscard(2, Format(S_ED_ASK_SAVE_AS_FMT, name.c_str(), WhyText(again))))
                    return false;
            } else {
                Discard();
            }
            break;
        }
        }
    }
    DeleteJournal();
    if (g.editing) EditExit(true);
    return true;
}

bool EditBeforeClose() {
    if (g.editModal > 0) {  // a close inside a menu or a dialog waits for it (§10.9)
        s.closePending = true;
        return false;
    }
    if (!CanLeaveDocument()) return false;
    DropTheirs();
    return true;
}

void EditQueryEndSession() {
    EditPopupCommit();
    if (!EditDirty()) return;
    EditSync();
    WriteJournalNow();  // first: whatever happens next, the edits are on disk somewhere
    if (g.untitled) return;
    std::wstring why = UiLanguage() == UL_RU ? L"FastMD сохраняет правки"
                     : UiLanguage() == UL_ZH ? L"FastMD 正在保存修改" : L"FastMD is saving edits";
    ShutdownBlockReasonCreate(g.hwnd, why.c_str());
    if (!s.job && g.src.size() >= kWorkerChars) StartJob(true);
    if (s.job) WaitJob(3000);  // the real save, waited for at most 3 s
    else Saved(EditSave(true));
    ShutdownBlockReasonDestroy(g.hwnd);
}

void EditEndSession() {
    EditPopupCommit();
    EditSync();
    WaitJob(3000);
    if (g.untitled) WriteJournalNow();
    else if (EditDirty() && !s.job) Saved(EditSave(true));
    DropTheirs();
}

// ------------------------------------------------------------------------------------------------ external changes (§10.7)
void EditOnFileChanged() {
    if (g.path.empty()) return;
    FILETIME t{};
    uint64_t size = 0;
    bool there = GetFileStamp(g.path.c_str(), &t, &size);
    const bool wasMissing = s.saveState == SS_MISSING, wasUnknown = s.saveState == SS_UNKNOWN;
    // 1. the stamp we know (the load's, or the one our own write left)
    if (there && !wasMissing && !wasUnknown && size == g.fileSize && CompareFileTime(&t, &g.fileTime) == 0) {
        s.rereadMs = 0;
        return;
    }
    // 2. gone: a missing file in a folder that is there, else the folder (a share) is away
    if (!there) {
        std::wstring dir = DirOf(g.path);
        DWORD a = dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(dir.c_str());
        bool folder = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
        s.saveState = folder ? SS_MISSING : SS_UNKNOWN;
        if (folder) StripShow(STRIP_MISSING);
        ArmJournal();
        StatusTick();
        return;
    }
    WaitJob();
    std::string bytes;
    DiskState now;
    DWORD e = 0;
    SaveState rs = ReadDisk(g.path.c_str(), bytes, &now, &e);
    if (rs != SS_SAVED) {  // 3. a read that failed says nothing about the text: again, later (D5)
        s.saveState = SS_UNKNOWN;
        s.rereadMs = s.rereadMs ? std::min<DWORD>(s.rereadMs * 2, 4000) : 250;
        SetTimer(g.hwnd, TIMER_RELOAD, s.rereadMs, nullptr);
        ArmJournal();
        StatusTick();
        return;
    }
    s.rereadMs = 0;
    if (wasMissing || wasUnknown) {
        s.saveState = SS_SAVED;
        StripHide(STRIP_MISSING);
    }
    UINT acp = g.disk.cp != CP_UTF8 && g.disk.cp != 1200 ? g.disk.cp : AnsiCodePage();
    DiskRefusal dr = DecodeDisk(bytes, acp, now);
    if (now.text == g.disk.text) {
        // 4. the same text: the stamp, and - bytes of another encoding - its code page, mark and line ends (D13)
        if (dr == DR_OK && (now.hash != g.disk.hash || now.length != g.disk.length)) {
            bool ascii = now.header.empty() && std::all_of(bytes.begin(), bytes.end(), [](char c) { return (uint8_t)c < 0x80; });
            UINT keep = g.disk.cp;
            now.valid = true;
            g.disk = std::move(now);
            if (ascii && keep != 1200) g.disk.cp = keep;
            g.eol = DiskEol(g.disk);
        } else {
            g.disk.mtime = now.mtime;
            g.disk.size = now.size;
            g.disk.volume = now.volume;
            g.disk.index = now.index;
            g.disk.attributes = now.attributes;
        }
        g.fileTime = now.mtime;
        g.fileSize = now.size;
        // the other program put back the text our edits were made against: nothing to decide any more - the strip goes
        // and autosave goes on (a later "Load the disk version" would have thrown the edits away for nothing, Phase 4)
        if (s.saveState == SS_CONFLICT) {
            s.saveState = SS_SAVED;
            StripHide(STRIP_CONFLICT);
            ArmAutosave();
        }
        // it is back: the edits go in now - by autosave's rule (with it off, Ctrl+S and leaving save, §2.12)
        if (EditDirty() && (wasMissing || wasUnknown) && g.cfg.autosave) Saved(SaveNow(false));
        PicturesMayHaveChanged();  // (a rebuilt report: its pictures written anew)
        StatusTick();
        return;
    }
    // An open popup's text goes into the source first, as its own step: then the question below counts it - adopting over
    // it would lose it, and the popup's binding would point into the other version's text (Phase 4 notes)
    PopupClose(1);
    if (!EditDirty()) {
        // 5. nothing unsaved: the new version is adopted as one ADOPT step, so Ctrl+Z shows what changed (UX-17)
        if (dr != DR_OK) {  // bytes that cannot be written back as they are: reading mode takes over
            EditExit(true);
            ReloadDocument();
            ShowToast(Tr(S_ED_ADOPTED), 3000);
            return;
        }
        now.valid = true;
        g.disk = std::move(now);
        g.eol = DiskEol(g.disk);
        g.fileTime = g.disk.mtime;
        g.fileSize = g.disk.size;
        ReplaceAll(g.disk.text, EK_ADOPT);
        s.saveState = SS_SAVED;
        RevealCaret();
        ShowToast(Tr(S_ED_ADOPTED), 3000);
        StatusTick();
        return;
    }
    // 6. edits of ours and another version on disk: the reader decides (the conflict strip)
    s.conflictDisk = bytes.size();
    s.conflictOurs = OurSize();
    s.saveState = SS_CONFLICT;
    StripShow(STRIP_CONFLICT);
    KillTimer(g.hwnd, TIMER_EDIT_SAVE);
    s.saveArmed = false;
    ArmJournal();
    StatusTick();
}

void EditActivated() {
    if (!g.editing || (s.saveState != SS_READONLY && s.saveState != SS_DENIED && s.saveState != SS_MISSING)) return;
    // Windows activates the window while a message box closes, still inside its modal scope: a save there would land
    // under the question being answered (a "discard" would find the edits written). Later, then (§10.10). A share that
    // went away can take its timeout to answer: not on every Alt+Tab, and not more than once in 2 s.
    if (g.editModal > 0) {
        s.activatePending = true;
        return;
    }
    if (g.disk.remote || GetTickCount() - s.activatedAt < 2000) return;
    s.activatedAt = GetTickCount();
    if (s.saveState == SS_MISSING) {
        EditOnFileChanged();
        return;
    }
    DWORD e = 0;
    if (WriteProbe(g.path.c_str(), &e) == SS_SAVED) {  // writable again
        s.saveState = SS_SAVED;
        StripHide(STRIP_READONLY);
        if (EditDirty() && g.cfg.autosave) Saved(SaveNow(false));  // by autosave's rule (§2.12)
        StatusTick();
    }
}

void EditPaletteChanged() {
    if (!g.editing) return;
    PopoverClose();
    EditPopupDismiss();
    if (SourcePopup()) PopupFieldsStyle(FieldsLook());  // the fields in the new colours, their scrollbars too
}

void EditThemeChanged() {
    if (!g.editing) return;
    if (g.editModal > 0) {  // (a theme broadcast arrives inside menus, dialogs and print jobs too) - once it is over
        s.themePending = true;
        return;
    }
    EditSync();
    EditReparse();  // formula contexts change and re-render; nothing is read from disk
}

// ------------------------------------------------------------------------------------------------ the other window (§10.11)
LRESULT EditOwnerMessage(WPARAM vol, LPARAM index) {
    if (!g.editing || g.disk.volume != (uint32_t)vol || g.disk.index != (uint64_t)index) return 0;
    if (IsIconic(g.hwnd)) ShowWindow(g.hwnd, SW_RESTORE);
    SetForegroundWindow(g.hwnd);
    return 1;
}

static void GoToOwner() {
    AllowSetForegroundWindow(ASFW_ANY);
    UINT msg = RegisterWindowMessageW(L"FastMD.EditOwner");
    for (HWND h = FindWindowExW(nullptr, nullptr, L"FastMD.Document", nullptr); h;
         h = FindWindowExW(nullptr, h, L"FastMD.Document", nullptr)) {
        if (h == g.hwnd) continue;
        DWORD_PTR r = 0;
        if (SendMessageTimeoutW(h, msg, g.disk.volume, (LPARAM)g.disk.index, SMTO_ABORTIFHUNG, 200, &r) && r == 1) break;
    }
}

// ------------------------------------------------------------------------------------------------ the modal queue (§10.10)
bool EditDeferred(UINT msg, WPARAM wp, LPARAM lp) {
    if (g.editModal <= 0) return false;
    s.deferred.push_back(Deferred{msg, wp, lp});
    return true;
}
void EditPresented() {
    if (!s.charAt) return;
    s.keyRing[s.keySamples++ % std::size(s.keyRing)] = Micros(s.charAt, Qpc());
    s.charAt = 0;
}

bool EditPendingReplay() {
    return !s.deferred.empty() || s.closePending || s.themePending || s.fullDocPending || s.activatePending || s.restartPending;
}
void EditRestartLater() { s.restartPending = true; }
void EditReplay() {
    std::vector<Deferred> q;
    q.swap(s.deferred);
    for (const Deferred& d : q) {
        if (d.msg == WM_APP_SAVED) EditOnSaved(d.wp);
        else if (d.msg == WM_APP_FILECHANGED) SetTimer(g.hwnd, TIMER_RELOAD, 120, nullptr);
        else if (d.msg == WM_APP_EDITINPUT) EditOnInput(d.wp, d.lp);
        else if (d.msg == WM_APP_PREVIEW) EditOnPreview((PreviewResult*)d.lp);
    }
    if (s.themePending) {
        s.themePending = false;
        EditThemeChanged();
    }
    if (s.fullDocPending) {
        s.fullDocPending = false;
        EditOnFullDoc();
    }
    if (s.activatePending) {
        s.activatePending = false;
        EditActivated();
    }
    if (s.restartPending) {  // (the close it makes is its own: a close asked for meanwhile is part of it)
        s.restartPending = s.closePending = false;
        UpdateRestart();
        return;
    }
    if (s.closePending) {
        s.closePending = false;
        PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
    }
}

void EditOnSaved(WPARAM serial) {
    if (s.job && s.job->serial == (uint32_t)serial) WaitJob();
}

// ------------------------------------------------------------------------------------------------ input (§2.7, §2.8)
namespace {
void MoveCaret(TextPos next, bool shift, int8_t aff, bool reveal) {
    if (next.block < 0) return;
    s.st.pendOn = s.st.pendOff = 0;  // any move of the caret clears a pending format (§8.2)
    s.st.atom = -1;
    s.st.lineAff = aff;
    s.st.phantom.in = 0;  // out of a phantom row, if the caret was in one (it lives on while the caret is in its block)
    if (!shift && IsAtomBlock(g.doc, next.block)) {  // arriving on an object block selects it (§6.2)
        s.st.atom = AtomOfBlock(g.doc, next.block);
        next = AtomStop(next.block);
    }
    uint32_t src = SrcOfText(g.doc, g.src, next, MAP_CARET);
    if (src == UINT32_MAX) return;
    s.st.focus = src;
    s.focus = next;
    s.trail = 0;
    if (!shift) {
        s.st.anchor = src;
        s.anchor = next;
    }
    Publish();
    UpdateCaretVisible();
    CaretMoved();
    if (reveal) RevealCaret();
}
void MoveCaretSrc(uint32_t src, bool shift) {  // along trailing blanks, in the source (§6.5)
    s.st.pendOn = s.st.pendOff = 0;
    s.st.focus = src;
    if (!shift) s.st.anchor = src;
    s.st.atom = -1;
    s.st.lineAff = 0;
    s.st.phantom.in = 0;
    s.dir = 1;
    ResolveCaret(false);
    UpdateCaretVisible();
    CaretMoved();
    RevealCaret();
}

// ---- the phantom row (§6.7): the caret goes into it from its block's edge, and out of it to the text around
void EnterPhantom() {
    s.st.pendOn = s.st.pendOff = 0;
    s.st.phantom.in = 1;
    s.st.focus = s.st.anchor = s.st.phantom.anchorSrc;
    s.st.atom = -1;
    s.st.wantX = -1;
    s.dir = 1;
    ResolveCaret(false);
    UpdateCaretVisible();
    CaretMoved();
    RevealCaret();
}
// a new phantom next to block b - at the document's top level, or (depth < 0) at b's own
void NewPhantomAt(int32_t b, bool before, int depth) {
    Apply(OpPhantom(Ctx(), s.st, b, before, depth));
}
bool PhantomMove(unsigned vk) {
    const Phantom& ph = s.st.phantom;
    int32_t ab = PhantomBlock(g.doc, g.src, ph);
    bool back = vk == VK_UP || vk == VK_LEFT || vk == VK_PRIOR, fwd = vk == VK_DOWN || vk == VK_RIGHT || vk == VK_NEXT;
    if (ab < 0 || (!back && !fwd)) return true;  // Home, End: it is one position
    int32_t to = ph.kind == PH_BEFORE ? (back ? NextStopBlock(ab, -1) : ab)
                                       : (back ? ab : NextStopBlock(g.phantomBlock >= 0 ? g.phantomBlock : ab, 1));
    if (to >= 0) MoveCaret(back ? LastStopOf(to) : FirstStopOf(to), false);
    return true;
}
bool InTrailingRun(uint32_t at, bool cell) {
    const std::wstring& t = g.src;
    if (at >= t.size() || (t[at] != L' ' && t[at] != L'\t')) return false;
    uint32_t p = at;
    while (p < t.size() && (t[p] == L' ' || t[p] == L'\t')) p++;
    // (in a cell the blank right before the pipe is its padding, not text: End and → stop before it, and what is typed
    // or pasted there goes into the cell - found by the paste tests of Phase 2b)
    if (cell && p < t.size() && t[p] == L'|') return p - at > 1;
    return p >= t.size() || t[p] == L'\n' || t[p] == L'\r';
}

void Move(unsigned vk, bool ctrl, bool shift) {
    EditSync();
    s.st.pendOn = s.st.pendOff = 0;
    TextPos cur = s.focus;
    if (cur.block < 0) return;
    if (InPhantom() && PhantomMove(vk)) return;
    const bool sel = s.st.anchor != s.st.focus;
    if (s.st.atom >= 0) {  // a selected atom: the arrows leave it (§6.2)
        int32_t atom = s.st.atom;
        s.st.atom = -1;
        if (!(atom & kAtomBlock)) {  // one in a line: → after it, ← before it
            TextPos p = cur;
            if (vk == VK_RIGHT || vk == VK_END) p.t = cur.t + 1;
            if (vk == VK_LEFT || vk == VK_RIGHT) { MoveCaret(SnapStop(p, vk == VK_RIGHT ? 1 : -1), false); return; }
        } else {
            int dir = vk == VK_LEFT || vk == VK_UP || vk == VK_PRIOR || vk == VK_HOME ? -1 : 1;
            const Phantom& ph = s.st.phantom;
            if (!shift && ph.kind != PH_NONE && PhantomBlock(g.doc, g.src, ph) == cur.block && (dir > 0) == (ph.kind != PH_BEFORE)) {
                EnterPhantom();  // the phantom row beside it comes first
                return;
            }
            int32_t b = NextStopBlock(cur.block, dir);
            if (b >= 0) { MoveCaret(dir > 0 ? FirstStopOf(b) : LastStopOf(b), shift); return; }
            s.st.atom = atom;  // nowhere to go but a new paragraph at the document's edge (§6.7)
            if (!shift && vk != VK_HOME && vk != VK_END) NewPhantomAt(cur.block, dir < 0, 0);
            return;
        }
    }
    TextPos next = cur;
    bool vertical = false;
    int8_t aff = 0;
    switch (vk) {
    case VK_LEFT:
        if (sel && !shift && !ctrl) { MoveCaret(Before(s.anchor, s.focus) ? s.anchor : s.focus, false); return; }
        if (!ctrl && s.trail && s.st.focus > 0) { MoveCaretSrc(s.st.focus - 1, shift); return; }
        next = ctrl ? WordStep(cur, -1) : CharStep(cur, -1);
        break;
    case VK_RIGHT:
        if (sel && !shift && !ctrl) { MoveCaret(Before(s.anchor, s.focus) ? s.focus : s.anchor, false); return; }
        if (!ctrl && InTrailingRun(s.st.focus, cur.cell >= 0) && !HardBreakAt(cur)) {
            MoveCaretSrc(s.st.focus + 1, shift);
            return;
        }
        next = ctrl ? WordStep(cur, 1) : CharStep(cur, 1);
        break;
    case VK_UP: case VK_DOWN: {
        int dir = vk == VK_DOWN ? 1 : -1;
        if (ctrl) {  // the start of the block (then of the one before), or of the next block
            TextPos first = FirstStopOf(cur.block);
            if (dir < 0 && (Before(first, cur))) next = first;
            else {
                int32_t b = NextStopBlock(cur.block, dir);
                next = b >= 0 ? FirstStopOf(b) : cur;
            }
        } else {
            next = LineStep(cur, dir, 0, &aff);
            vertical = true;
        }
        break;
    }
    case VK_PRIOR: case VK_NEXT: {
        int dir = vk == VK_NEXT ? 1 : -1;
        float page = std::max(40.f, ViewH() - 56.f - EditRevealTop());
        next = LineStep(cur, dir, page, &aff);
        UserScrollTo(g.scrollY + dir * page, false);
        vertical = true;
        break;
    }
    case VK_HOME: next = ctrl ? DocFirst() : LineEdge(cur, -1, &aff); break;
    case VK_END:
        next = ctrl ? DocLast() : LineEdge(cur, 1, &aff);
        // after the trailing blanks of its source line (§6.5) - not into a hard break's blanks, which are the break
        if (!ctrl && !IsAtomBlock(g.doc, next.block) && !HardBreakAt(next)) {
            uint32_t src = SrcOfText(g.doc, g.src, next, MAP_CARET);
            if (src != UINT32_MAX && InTrailingRun(src, next.cell >= 0)) {
                while (src < g.src.size() && (g.src[src] == L' ' || g.src[src] == L'\t')) src++;
                if (next.cell >= 0 && src < g.src.size() && g.src[src] == L'|') src--;  // (the cell's padding stays)
                if (!vertical) s.st.wantX = -1;
                MoveCaretSrc(src, shift);
                return;
            }
        }
        break;
    default: return;
    }
    // Out of a block's edge towards a phantom row beside it: into the row (§6.7). At the document's edge next to code,
    // a table or an object, where no text could be typed: a new paragraph there (§6.8).
    const bool fwd = vk == VK_DOWN || vk == VK_RIGHT, back = vk == VK_UP || vk == VK_LEFT;
    const bool out = next.block != cur.block || (next.t == cur.t && next.cell == cur.cell);
    const Phantom& ph = s.st.phantom;
    if (!shift && !ctrl && out && (fwd || back)) {
        if (ph.kind != PH_NONE && PhantomBlock(g.doc, g.src, ph) == cur.block && fwd == (ph.kind != PH_BEFORE)) {
            EnterPhantom();
            return;
        }
        int32_t edge = NextStopBlock(cur.block, fwd ? 1 : -1);
        const Block& cb = g.doc.blocks[cur.block];
        if (edge < 0 && (cb.kind == BK_CODE || cb.kind == BK_TABLE)) {
            NewPhantomAt(cur.block, back, 0);
            return;
        }
    }
    if (!vertical) s.st.wantX = -1;
    MoveCaret(next, shift, aff);
}

void SelectAllEdit() {
    EditSync();
    TextPos a = DocFirst(), b = DocLast();
    if (a.block < 0) return;
    uint32_t sa = SrcOfText(g.doc, g.src, a, MAP_CARET), sb = SrcOfText(g.doc, g.src, b, MAP_CARET);
    if (sa == UINT32_MAX || sb == UINT32_MAX) return;
    s.st.anchor = sa;
    s.st.focus = sb;
    s.st.atom = -1;
    s.st.pendOn = s.st.pendOff = 0;
    s.anchor = a;
    s.focus = b;
    s.trail = 0;
    Publish();
    UpdateCaretVisible();
    CaretMoved();
}

void EscChain() {
    if (g.findOpen) FindClose();
    else if (TocOverlayOpen()) TocSetOpen(false);
    else if (s.st.atom >= 0) {  // deselected, the caret after the atom
        int32_t atom = s.st.atom;
        s.st.atom = -1;
        TextPos p = s.focus;
        if (!(atom & kAtomBlock)) p.t++;
        else {
            int32_t b = NextStopBlock(p.block, 1);
            if (b >= 0) p = FirstStopOf(b);
            else if (p.block >= 0) {  // the last block: a new line after it - snapped back onto the object, it would be
                NewPhantomAt(p.block, false, -1);  // selected again, and Esc would never leave (Phase 4 notes)
                return;
            }
        }
        MoveCaret(SnapStop(p, 1), false);
    } else if (EditLeave()) {
        s.leftAt = GetTickCount();
    }
}
}  // namespace

bool EditEscGuard() { return s.leftAt && GetTickCount() - s.leftAt < 1000; }

bool EditKey(unsigned vk, bool ctrl, bool shift, bool alt) {
    if (!g.editing) return false;
    if (ctrl && alt) return false;  // AltGr text reaches WM_CHAR; Ctrl+Alt+←/→ stay the column's
    if (alt) return false;          // Alt+←/→ leave the document through CanLeaveDocument
    if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU) return false;
    if (PopupOn()) {  // keys the document gets while a popup is open: Esc cancels it, any other closes it (kept) first
        if (vk == VK_ESCAPE) {
            PopupClose(0);
            return true;
        }
        PopupClose(1);
    }
    if (PopoverOpen()) {  // its keys (§2.4); any other key closes it and does what it does
        if (!ctrl && PopoverKey(vk)) return true;
        PopoverClose();
    }
    // Enter on a selected object opens its source (§2.7; a rule has none: Enter makes a paragraph after it)
    AtomBinding bind;
    if (vk == VK_RETURN && !ctrl && !shift && s.st.atom >= 0 && BindAtom(g.doc, g.src, s.st.atom, &bind)) {
        OpenAtomPopup(false);
        return true;
    }
    if (unsigned cmd = EditChord(vk, ctrl, shift, alt)) {
        Command(cmd);
        return true;
    }
    switch (vk) {
    case VK_ESCAPE: EscChain(); return true;
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        Move(vk, ctrl, shift);
        return true;
    case VK_BACK: Backspace(ctrl); return true;
    case VK_DELETE: DeleteKey(ctrl); return true;
    case VK_RETURN: EnterKey(shift ? 1 : 0); return true;  // (Ctrl+Enter is a chord: CMD_NEW_PARAGRAPH)
    case VK_TAB: TabKey(shift); return true;                // never the link focus of reading mode
    case VK_SPACE:   // the blank arrives as WM_CHAR, and never pages
    case VK_INSERT:
        return true;
    }
    return false;  // Ctrl+F, P, W, O, the zoom, F3 … stay what they are in reading mode
}

void EditChar(wchar_t c) {
    if (!g.editing || c < 0x20 || c == 0x7F) return;  // the keys of those arrive as WM_KEYDOWN (§12.5)
    if (!s.charAt) s.charAt = Qpc();  // (the first character since the last frame: its cost runs to the next Present)
    PopoverClose();
    PopupClose(1);  // (typed into the document, not the popup: its text is kept first)
    if (c >= 0xD800 && c <= 0xDBFF) {  // the low half follows
        s.pendingHigh = c;
        return;
    }
    std::wstring text;
    if (c >= 0xDC00 && c <= 0xDFFF && s.pendingHigh) text = {s.pendingHigh, c};
    else text = std::wstring(1, c);  // a lone high one is dropped; a lone low one becomes U+FFFD (§7.1)
    s.pendingHigh = 0;
    Type(text);
}

void EditMouseDown(float x, float y, WPARAM keys, int clickCount) {
    if (!g.editing) return;
    EditSync();
    PopoverClose();
    s.st.pendOn = s.st.pendOff = 0;
    // the phantom row, or the room below the last block (more than 8 DIP under it): the caret in a new paragraph (UX-3)
    const float docY = y + g.scrollY;
    if (!(keys & MK_SHIFT) && g.phantomBlock >= 0 && docY >= g.phantomY - 4.f && docY < g.phantomY + g.phantomLine + 4.f) {
        EnterPhantom();
        return;
    }
    int32_t last = NextStopBlock((int32_t)g.doc.blocks.size(), -1);
    if (!(keys & MK_SHIFT) && last >= 0 && docY > g.Y[last] + g.H[last] + (g.phantomBlock == last ? g.phantomH : 0.f) + 8.f) {
        NewPhantomAt(last, false, 0);
        return;
    }
    DocHit h;
    if (!HitTestDocAt(x, y, &h) || h.block < 0) return;
    s.st.wantX = -1;
    // an object: a click selects it and opens its source popup (UX-2; a rule is only selected)
    if (IsAtomBlock(g.doc, h.block) && !h.above) {
        MoveCaret(AtomStop(h.block), false);
        if (!g_rightClick) OpenAtomPopup(false);
        return;
    }
    int32_t im = InlineAtomAt(h);
    if (im >= 0 && !(keys & MK_SHIFT)) {
        SelectInlineAtom(im, h);
        UpdateCaretVisible();
        CaretMoved();
        if (!g_rightClick) OpenAtomPopup(false);
        return;
    }
    TextPos p = SnapStop(TextPos{h.pos, h.block, h.cell}, 0);
    uint32_t lo, hi;
    if (clickCount == 2 && RangeOfPos(p, &lo, &hi)) {  // a word (§2.8)
        uint32_t a = p.t, b = p.t;
        WordRange(p.t, &a, &b);
        a = std::clamp(a, lo, hi);
        b = std::clamp(b, lo, hi);
        MoveCaret(SnapStop(TextPos{a, p.block, p.cell}, -1), false);
        MoveCaret(SnapStop(TextPos{b, p.block, p.cell}, 1), true);
        return;
    }
    if (clickCount == 3 && RangeOfPos(p, &lo, &hi)) {  // the block's text (a cell's in a table)
        MoveCaret(SnapStop(TextPos{lo, p.block, p.cell}, 1), false);
        MoveCaret(SnapStop(TextPos{hi, p.block, p.cell}, -1), true);
        return;
    }
    if (!(keys & MK_SHIFT) && HasSelection() && PosInSelection(p.t)) {  // a press in the selection may drag it out
        g.dragKind = DRAG_TEXT;
        g.dragPos = p.t;
        return;
    }
    MoveCaret(p, (keys & MK_SHIFT) != 0, AffFor(p, y + g.scrollY));  // (right of a wrapped line: at its end)
    g.selecting = true;
}

void EditMouseDrag(float x, float y) {
    if (!g.editing) return;
    DocHit h;
    if (!HitTestDocAt(x, y, &h) || h.block < 0) return;
    TextPos p = SnapStop(TextPos{h.pos, h.block, h.cell}, 0);
    if (IsAtomBlock(g.doc, p.block)) p = AtomStop(p.block);
    int8_t aff = AffFor(p, y + g.scrollY);
    if (p.block == s.focus.block && p.cell == s.focus.cell && p.t == s.focus.t && aff == s.st.lineAff) return;
    uint32_t src = SrcOfText(g.doc, g.src, p, MAP_CARET);
    if (src == UINT32_MAX) return;
    s.st.focus = src;
    s.st.atom = -1;
    s.st.pendOn = s.st.pendOff = 0;
    s.st.lineAff = aff;
    s.st.phantom.in = 0;
    s.focus = p;
    s.trail = 0;
    Publish();
    UpdateCaretVisible();
    CaretRestart();
    UiaLater(false);
    Invalidate();
}

bool EditContextPoint(float x, float y) {
    if (!g.editing) return false;
    EditSync();
    DocHit h;
    if (!HitTestDocAt(x, y, &h) || h.block < 0) return false;
    if (HasSelection() && PosInSelection(h.pos)) return false;
    g_rightClick = true;  // (an object is selected, and its menu offers its source: no popup)
    EditMouseDown(x, y, 0, 1);  // outside the selection: the caret goes there first (UX-18)
    g_rightClick = false;
    g.selecting = false;
    return true;
}

bool EditTripleClickCancels(float, float) {
    // A third press right after the double click that entered, before any splice: that was a triple click (UX-5). Its
    // paragraph is the one the double click was on - near the top the bar has slid the page down under the pointer since.
    if (!g.editing || g.clickCount != 3 || !s.enteredByDouble || s.splicesSinceEntry ||
        GetTickCount() - s.enteredAt > GetDoubleClickTime())
        return false;
    uint32_t pos = s.entryReadPos;
    EditExit(false);  // (the reading parse: the text positions are reading mode's again)
    if (pos != UINT32_MAX && pos <= g.doc.text.size()) SelectBlockAt(pos);
    g.caretOn = false;
    Invalidate();
    return true;
}

void EditTaskClick(uint32_t block) {
    if (!g.editing) return;
    EditSync();
    for (size_t k = 0; k < g.doc.tasks.size(); k++) {
        if (g.doc.tasks[k].block != block) continue;
        EditState keep = s.st;
        EditResult r = OpTaskToggle(Ctx(), s.st, (int)k);
        r.after = keep;  // the caret stays where it was
        Apply(std::move(r));
        return;
    }
}

bool EditOpenLinkOnClick(WPARAM keys) { return !g.editing || (keys & MK_CONTROL); }

// UI Automation selects a text range (§12.8): the caret and the selection go there through the editor - into the
// source, at caret stops, as a click and a Shift+click would put them - and the view moves as little as it must.
void EditSelectText(uint32_t from, uint32_t to) {
    if (!g.editing) return;
    EditSync();
    if (g.doc.blocks.empty()) return;
    auto at = [](uint32_t t, int dir) {  // (the end of a range belongs to the block it ends, not the next one)
        t = std::min<uint32_t>(t, (uint32_t)g.doc.text.size());
        return SnapStop(TextPos{t, (int32_t)BlockOfPos(dir < 0 && t ? t - 1 : t), -1}, dir);
    };
    MoveCaret(at(from, 1), false);
    if (to > from) MoveCaret(at(to, -1), true);
}

// ... and scrolls one into view: as little as for the caret, never centred
void EditRevealText(uint32_t pos) {
    float cx, dy, h;
    if (g.editing && CaretGeomAt(std::min<uint32_t>(pos, (uint32_t)g.doc.text.size()), -1, -1, &cx, &dy, &h, true))
        RevealBand(dy, h);
}

void EditFocus(bool on) {
    s.focused = on;
    if (!g.editing) return;
    if (on && !s.sysCaret && CreateCaret(g.hwnd, nullptr, 2, 16)) s.sysCaret = true;
    if (!on && s.sysCaret) {
        DestroyCaret();
        s.sysCaret = false;
    }
    if (on) CaretRestart();
    else {
        UpdateCaretVisible();
        PopoverClose();  // (§2.4: deactivation closes a popover)
    }
}

// copy as Markdown in edit mode: the balanced slice (§7.11), with the CRLF the clipboard wants
std::wstring EditSelectionSource() {
    if (!g.editing || !HasSelection()) return L"";
    std::wstring md = EditPrivateSlice(), out;
    for (size_t i = 0; i < md.size(); i++) {
        if (md[i] == L'\r' && i + 1 < md.size() && md[i + 1] == L'\n') continue;
        out += md[i] == L'\r' || md[i] == L'\n' ? L"\r\n" : std::wstring(1, md[i]);
    }
    return out;
}

void EditContextMenu(int sx, int sy, bool keyboard) {
    EditSync();
    POINT cp{sx, sy};
    ScreenToClient(g.hwnd, &cp);
    float x = cp.x / Scale(), y = cp.y / Scale();
    // on the bar or a strip the menu is the same, but the text hidden under them is no place for the caret (§12.4)
    bool onChrome = y < EditInset() + g.stripH;
    if (!keyboard && !onChrome) EditContextPoint(x, y);
    int link = keyboard || onChrome ? -1 : LinkAt(x, y);
    HMENU m = CreatePopupMenu();
    bool sel = HasSelection();
    AppendMenuW(m, MF_STRING | (EditCanUndo() ? 0 : MF_GRAYED), CMD_UNDO, Tr(S_ED_MENU_UNDO));
    AppendMenuW(m, MF_STRING | (EditCanRedo() ? 0 : MF_GRAYED), CMD_REDO, Tr(S_ED_MENU_REDO));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), CMD_CUT, Tr(S_ED_MENU_CUT));
    AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), CMD_COPY, Tr(S_MENU_COPY));
    AppendMenuW(m, MF_STRING | (sel ? 0 : MF_GRAYED), CMD_COPY_MD, Tr(S_MENU_COPY_MD));
    const bool paste = IsClipboardFormatAvailable(CF_UNICODETEXT) || IsClipboardFormatAvailable(CF_HDROP) ||
                       IsClipboardFormatAvailable(RegisterClipboardFormatW(L"FastMD Markdown")) ||
                       IsClipboardFormatAvailable(RegisterClipboardFormatW(L"HTML Format")) ||
                       IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(RegisterClipboardFormatW(L"PNG"));
    AppendMenuW(m, MF_STRING | (paste ? 0 : MF_GRAYED), CMD_PASTE, Tr(S_ED_MENU_PASTE));
    if (link >= 0) {  // on a link: its address, its removal, and opening it (§2.9)
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, CMD_LINK, Tr(S_ED_MENU_EDIT_LINK));
        AppendMenuW(m, MF_STRING | (EditCmdEnabled(CMD_LINK_REMOVE, nullptr) ? 0 : MF_GRAYED), CMD_LINK_REMOVE, Tr(S_ED_MENU_REMOVE_LINK));
        AppendMenuW(m, MF_STRING, CMD_LINK_OPEN, Tr(S_ED_MENU_OPEN_LINK));
    }
    if (EditCmdEnabled(CMD_ATOM_EDIT, nullptr)) {  // on an object: its source
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, CMD_ATOM_EDIT, Tr(S_ED_MENU_EDIT_SOURCE));
    }
    if (Context() == W_CELL) {  // in a table: its ten actions (§2.9)
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        for (UINT k = 0; k < 10; k++)
            AppendMenuW(m, MF_STRING | (EditCmdEnabled(CMD_TABLE_ROW_ABOVE + k, nullptr) ? 0 : MF_GRAYED), CMD_TABLE_ROW_ABOVE + k,
                        Tr((StrId)(S_ED_TBL_ROW_ABOVE + k)));
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_SELECT_ALL, Tr(S_MENU_SELECT_ALL));
    AppendMenuW(m, MF_STRING, CMD_FIND, Tr(S_MENU_FIND));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_SAVE, Tr(S_ED_MENU_SAVE));
    AppendMenuW(m, MF_STRING, CMD_SAVE_AS, Tr(S_ED_MENU_SAVE_AS));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_EDIT_EXIT, Tr(S_ED_MENU_EXIT));
    if (keyboard) {  // at the caret
        float cx, cy, ch;
        if (CaretPoint(g.selFocus, &cx, &cy, &ch)) {
            POINT p{(LONG)std::lround(cx * Scale()), (LONG)std::lround((cy + ch) * Scale())};
            ClientToScreen(g.hwnd, &p);
            sx = p.x;
            sy = p.y;
        }
    }
    g.ctxLink = link;
    UINT id;
    {
        ModalScope modal;
        id = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, 0, g.hwnd, nullptr);
    }
    DestroyMenu(m);
    if (id) Command(id);
    g.ctxLink = -1;
}

void EditSetContextPoint(float x, float y) {
    if (y >= 0 && y < g.stripH) x = y = -1.f;  // on a reading-mode strip: "Edit here" means at the caret, not under it
    s.ctxX = x;
    s.ctxY = y;
    s.ctxValid = true;
}

// Ctrl+± / Ctrl+0 while the bar or a strip is shown: they are sized in screen DIP (u = 1 / zoom), so their height in
// canvas units follows the zoom, and so does the scroll the bar's slide added (§12.1) - else a scrolled frame repairs
// the strip at its old size, a click below its middle goes to the text, and leaving shifts the page.
void EditZoomChanged(float from) {
    PopoverClose();
    EditPopupDismiss();
    float k = from / g.cfg.zoom;
    g.barComp *= k;
    s.maxComp *= k;
    StripRelayout();
}

// A <details> folded shut in edit mode: a caret inside it would stand in text nobody sees, and typing would go there.
// It goes to the summary line (its atom).
void EditDetailsToggled(uint32_t summary) {
    if (!g.editing || s.focus.block < 0 || (size_t)s.focus.block >= g.doc.blocks.size()) return;
    if (!BlockHidden(g.doc.blocks[s.focus.block]) && (s.st.anchor == s.st.focus || s.anchor.block < 0 ||
                                                        !BlockHidden(g.doc.blocks[s.anchor.block])))
        return;
    MoveCaret(SnapStop(TextPos{g.doc.blocks[summary].textOff, (int32_t)summary, -1}, -1), false);
}

// ------------------------------------------------------------------------------------------------ commands (§13.1)
bool EditCommand(UINT id, UINT arg) {
    switch (id) {
    case CMD_RECOVERY_OPEN: case CMD_RECOVERY_RESTORE: case CMD_RECOVERY_DELETE:
        RecoveryCommand(id);
        return true;
    case CMD_OTHER_WINDOW: GoToOwner(); return true;
    case CMD_STRIP_CLOSE: StripHide(STRIP_OTHER_WINDOW); return true;
    case CMD_EDIT_TOGGLE: {  // F2: on a selected object its source (§2.7; a rule has none: F2 leaves as without one)
        AtomBinding b;
        if (!g.editing) EditEnter(ENTER_CARET);
        else if (s.st.atom >= 0 && !PopupOn() && BindAtom(g.doc, g.src, s.st.atom, &b)) OpenAtomPopup(false);
        else if (EditLeave()) s.leftAt = GetTickCount();
        return true;
    }
    case CMD_EDIT_HERE:
        if (!g.editing) {
            if (s.ctxValid && s.ctxX >= 0) EditEnter(ENTER_POINT, s.ctxX, s.ctxY);
            else EditEnter(ENTER_CARET);  // a menu opened by a key: at the caret
        }
        s.ctxValid = false;
        return true;
    case CMD_EDIT_EXIT:
        if (g.editing) EditLeave();
        return true;
    }
    if (!g.editing) {
        if (g.untitled && (id == CMD_SAVE || id == CMD_SAVE_AS)) { SaveAs(); return true; }
        if (id == CMD_SAVE_AS && EditDirty()) { SaveAs(); return true; }
        return id >= CMD_EDIT_TOGGLE && id <= CMD_STRIP_CLOSE;  // edit mode's commands do nothing in reading mode
    }
    if (g.sourceView && SourceCommand(id)) return true;
    // A popup's own commands keep it; any other closes it first, keeping what it holds (§11: an undo too) - a command
    // may change the source around the object, and the popup's binding would point beside it. A theme or a zoom only
    // draws the page anew: a source popup stays (a popover closes by itself, §2.4)
    const PopupKind was = pop.view.kind;
    const bool look = id >= CMD_THEME_SYSTEM && id <= CMD_ZOOM_RESET;
    const bool own = id == CMD_POPUP_DONE || id == CMD_POPUP_CANCEL || id == CMD_SAVE || (id == CMD_INS_IMAGE && was == PK_IMAGE) ||
                     (id == CMD_LINK_REMOVE && was == PK_LINK) || look;
    if (PopupOn() && !own) PopupClose(SourcePopup() ? 1 : 0);
    else if (look) EditPopupCommit();  // (its text in the source before the page is drawn anew, D20)
    switch (id) {
    case CMD_POPUP_DONE:  // Ctrl+Enter, [Done]
        if (SourcePopup()) PopupClose(1);
        else if (PopupOn()) PopoverDone();
        return true;
    case CMD_POPUP_CANCEL: PopupClose(0); return true;  // Esc
    case CMD_ATOM_EDIT: OpenAtomPopup(false); return true;
    case CMD_LINK:  // Ctrl+K: the link popover (a second press closes it)
        if (EditCmdEnabled(id, nullptr) && was != PK_LINK) OpenLinkPopover();
        return true;
    case CMD_LINK_REMOVE:
        PopupClose(0);
        if (g.editModal == 0 && EditCmdEnabled(id, nullptr)) Apply(OpLinkRemove(Ctx(), s.st));
        BarChanged();
        return true;
    case CMD_CODE_LANG:
        if (was != PK_CODELANG) OpenLangPopover();
        return true;
    case CMD_INS_IMAGE:  // a picture from a file (§8.8) - or, in a picture's popup, its [Choose file…]
        if (pop.view.kind == PK_IMAGE) ChoosePictureFile();
        else if (EditCmdEnabled(id, nullptr)) InsertPictures(PickPictures());
        return true;
    case CMD_LINK_OPEN:  // the bubble's [Open]: the caret's link (the context menu's own goes on to reading mode's)
        if (g.ctxLink >= 0) return false;
        if (int li = LinkIndexAtCaret(); li >= 0) OpenLink(li);
        return true;
    case CMD_UNDO: UndoRedo(false); return true;
    case CMD_REDO: UndoRedo(true); return true;
    case CMD_SAVE: {
        // An untitled Ctrl+N document has no file to flush to: Ctrl+S is its first Save As. On success SaveAs()
        // gives it a real path and clears untitled, so later Ctrl+S takes the normal Flush() path below.
        if (g.untitled) { SaveAs(); return true; }
        SaveState st = Flush();
        if (st == SS_SAVED) StripHide(STRIP_LEAVE);
        return true;
    }
    case CMD_SAVE_AS: SaveAs(); return true;
    case CMD_SELECT_ALL: SelectAllEdit(); return true;
    case CMD_COPY_MD: {
        std::wstring md = EditSelectionSource();
        if (!md.empty()) {
            CopyToClipboard(md);
            ShowToast(Tr(S_COPIED_MD), 900);
        }
        return true;
    }
    case CMD_RELOAD:  // F5: the edits into the file first, then the file is read again (R14)
        if (g.untitled) return true;
        if (Flush() != SS_SAVED) { s.leaveWhy = s.saveState; StripShow(STRIP_LEAVE); return true; }
        EditExit(true);
        ReloadDocument();
        ShowToast(Tr(S_RELOADED), 700);
        return true;
    case CMD_EDIT:  // Ctrl+E: saved, left, then the external editor sees the edits (D19)
        if (g.untitled && !SaveAs()) return true;
        if (Flush() != SS_SAVED) { s.leaveWhy = s.saveState; StripShow(STRIP_LEAVE); return true; }
        EditExit(false);
        OpenInEditor();
        return true;
    case CMD_CONFLICT_LOAD: {  // the disk's version, as one ADOPT step (Ctrl+Z brings the edits back)
        WaitJob();
        std::string bytes;
        DiskState now;
        DWORD e = 0;
        if (ReadDisk(g.path.c_str(), bytes, &now, &e) != SS_SAVED) { ShowToast(Format(S_ED_NO_READ_FMT, WhyText(SS_UNKNOWN)), 3000); return true; }
        UINT acp = g.disk.cp != CP_UTF8 && g.disk.cp != 1200 ? g.disk.cp : AnsiCodePage();
        if (DecodeDisk(bytes, acp, now) != DR_OK) {
            // Not something edit mode can hold (another encoding, binary): reading mode shows it. No undo reaches
            // across that reload, so the edits go to the journal first - the reload's open offers them (§10.6). If
            // they cannot be kept there, the conflict stays: Save As and Overwrite are still there.
            s.journalFile.clear();
            const uint32_t vol = g.disk.volume;
            const uint64_t index = g.disk.index;
            g.disk.volume = now.volume;  // named for the file as it is now (an editor that saves by renaming makes a new one)
            g.disk.index = now.index;
            WriteJournalNow();
            if (s.journalFile.empty()) {
                g.disk.volume = vol;
                g.disk.index = index;
                ShowToast(Tr(S_ED_LOSSY), 3000);
                return true;
            }
            s.saveState = SS_SAVED;
            g.src = g.disk.text;
            EditExit(true);
            ReloadDocument();
            return true;
        }
        now.valid = true;
        g.disk = std::move(now);
        g.eol = DiskEol(g.disk);
        g.fileTime = g.disk.mtime;
        g.fileSize = g.disk.size;
        ReplaceAll(g.disk.text, EK_ADOPT);
        s.saveState = SS_SAVED;
        StripHide(STRIP_CONFLICT);
        DeleteJournal();
        RevealCaret();
        StatusTick();
        return true;
    }
    case CMD_CONFLICT_KEEP: OverwriteDisk(); return true;
    case CMD_SAVE_RETRY:
        if (Flush() == SS_SAVED) {
            StripHide(STRIP_LEAVE);
            EditExit(false);
        }
        return true;
    case CMD_DISCARD_EDITS:  // back to the disk's text as one undoable step, then out (§2.2)
        Discard();
        StripHide(STRIP_LEAVE);
        EditExit(false);
        return true;
    case CMD_ENC_UTF8: ConvertUtf8(); return true;
    case CMD_ENC_REMOVE_CHAR: {  // the characters the encoding cannot hold go, as one undo step
        EditSync();
        const std::wstring& a = g.disk.text;
        const std::wstring& b = g.src;
        size_t p = 0, n = std::min(a.size(), b.size());
        while (p < n && a[p] == b[p]) p++;
        size_t q = 0;
        while (q < n - p && a[a.size() - 1 - q] == b[b.size() - 1 - q]) q++;
        EditResult r;
        r.after = s.st;
        r.kind = EK_OTHER;
        std::vector<Splice> sp;
        for (size_t i = p; i < b.size() - q;) {
            size_t k = b[i] >= 0xD800 && b[i] <= 0xDBFF && i + 1 < b.size() ? 2 : 1;
            std::string out;
            size_t bad;
            const char* why;
            bool look = s.lastReason == "BOM_LOOKALIKE" && i == 0 && b[0] == 0xFEFF;
            if (look || (b[i] >= 0x80 && !EncodeText(g.disk.cp, b.data() + i, k, out, &bad, &why)))
                sp.push_back(Splice{(uint32_t)i, b.substr(i, k), L""});
            i += k;
        }
        if (s.lastReason == "BOM_LOOKALIKE" && sp.empty() && !b.empty())
            sp.push_back(Splice{0, b.substr(0, 1), L""});
        for (size_t k = sp.size(); k-- > 0;) r.splices.push_back(sp[k]);  // back to front: the offsets hold
        for (const Splice& x : sp)
            if (x.at < r.after.focus) r.after.focus = r.after.anchor = std::max<uint32_t>(x.at, r.after.focus - (uint32_t)x.removed.size());
        s.saveState = SS_SAVED;
        StripHide(STRIP_ENCODING);
        if (!r.splices.empty()) Apply(std::move(r));
        if (EditDirty()) Saved(SaveNow(false));
        else StatusTick();
        return true;
    }
    case CMD_CUT: Cut(); return true;
    case CMD_PASTE: Paste(); return true;
    case CMD_NEW_PARAGRAPH: EnterKey(2); return true;
    case CMD_BLOCK_MENU: case CMD_TABLE_MENU: case CMD_FORMULA_MENU: case CMD_DIAGRAM_MENU: case CMD_EDIT_MORE:  // §2.4
        EditSync();
        if (id == CMD_BLOCK_MENU && Context() == W_CODE) {  // in code the style button offers the code's language
            if (was != PK_CODELANG) OpenLangPopover();
            return true;
        }
        if (id == CMD_FORMULA_MENU) PreviewWarm(1);  // (R22: the library loads while the reader chooses)
        if (id == CMD_DIAGRAM_MENU) PreviewWarm(2);
        if (EditCmdEnabled(id, nullptr)) PopoverToggle(id);
        return true;
    }
    if (id >= CMD_FMT_BOLD && id <= CMD_TABLE_DEL) {  // §8
        FormatCommand(id, arg);
        return true;
    }
    return id >= CMD_EDIT_TOGGLE && id <= CMD_STRIP_CLOSE;
}

// ------------------------------------------------------------------------------------------------ test hooks (§13.5)
// FASTMD_TEST_HOOKS=1: WM_COPYDATA dwData 1 = a splice "at\tlen\ttext" through the splice primitive and the swap (reading
// mode too, nothing saved) → 1 done, 0 refused; dwData 2 = SaveSource now (a flush point) → 1 + the SaveState;
// dwData 3 = a modal loop of its own for "<ms>" milliseconds → 1 when it is over.
LRESULT EditCopyData(const COPYDATASTRUCT* cd) {
    if (!HooksOn() || !cd || !g.ready || g.firstFrame || !g.HasDocument()) return 0;
    SaveState st;
    if (cd->dwData == 1) {
        std::wstring m((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
        size_t t1 = m.find(L'\t'), t2 = t1 == std::wstring::npos ? t1 : m.find(L'\t', t1 + 1);
        if (t2 == std::wstring::npos) return 0;
        uint32_t at = (uint32_t)wcstoul(m.c_str(), nullptr, 10), len = (uint32_t)wcstoul(m.c_str() + t1 + 1, nullptr, 10);
        std::wstring text = m.substr(t2 + 1);
        EditSync();
        if (EditBaseline(&st) != BL_OK || !EditSplice(at, len, text)) return 0;
        if (g.editing) {  // the caret keeps its place by source offset
            auto shift = [&](uint32_t o) -> uint32_t {
                if (o <= at) return o;
                if (o >= at + len) return o - len + (uint32_t)text.size();
                return at + (uint32_t)text.size();
            };
            s.st.focus = shift(s.st.focus);
            s.st.anchor = shift(s.st.anchor);
        }
        EditReparse(at, len, (uint32_t)text.size());
        if (g.editing) {
            s.undo.BreakCoalescing();
            AfterChange();
        }
        return 1;
    }
    if (cd->dwData == 2) {
        if (EditBaseline(&st) != BL_OK) return 1 + SS_FAILED;
        EditSync();
        WaitJob();
        return 1 + EditSave(true);
    }
    if (cd->dwData == 3) {
        // a modal loop of its own for the given milliseconds, as a menu or a dialog runs one (§10.10): a test sees
        // what has to wait inside it - the reload, a splice - and that it happens once the loop is over
        std::wstring arg((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
        DWORD ms = std::min<DWORD>(10000, (DWORD)wcstoul(arg.c_str(), nullptr, 10));
        ModalScope modal;
        ULONGLONG end = GetTickCount64() + ms;
        MSG m;
        while (GetTickCount64() < end) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) {
                    PostQuitMessage((int)m.wParam);
                    return 1;
                }
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }
        return 1;
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------ timers (§13.3)
void EditTimer(UINT_PTR id) {
    // inside a menu, a dialog or a print job the model is not swapped and nothing is written: later (§10.10)
    if (g.editModal > 0 && (id == TIMER_EDIT_SAVE || id == TIMER_EDIT_RETRY || id == TIMER_EDIT_REPARSE ||
                            id == TIMER_EDIT_POPUP || id == TIMER_EDIT_IDLE)) {
        SetTimer(g.hwnd, id, 250, nullptr);
        return;
    }
    switch (id) {
    case TIMER_CARET:
        s.phaseOn = !s.phaseOn;
        s.toggles++;
        UpdateCaretVisible();
        break;
    case TIMER_EDIT_UI:
        KillTimer(g.hwnd, TIMER_EDIT_UI);
        if (s.uiaText) UiaDocumentChanged();
        if (s.uiaText || s.uiaSel) UiaSelectionChanged();
        s.uiaText = s.uiaSel = false;
        UiaChromeChanged();  // buttons came or went (a strip, the collapse level)
        BarChanged();  // the status slot's 300 ms have passed
        if (pop.view.hidden) {  // a popup's panel stopped moving: its fields come back where it is (R18)
            DWORD since = GetTickCount() - pop.movedAt;
            if (since < 110) SetTimer(g.hwnd, TIMER_EDIT_UI, 120 - since, nullptr);
            else {
                pop.view.hidden = false;
                PopupFieldsMove(pop.posted, true);
            }
        }
        if (s.hintPending && g.editing) {  // the first entry's hint, once no third click can take the entry back
            DWORD since = GetTickCount() - s.enteredAt, wait = GetDoubleClickTime();
            if (since > wait) ShowHint();
            else SetTimer(g.hwnd, TIMER_EDIT_UI, wait - since + 20, nullptr);
        }
        break;
    case TIMER_EDIT_SAVE:
        KillTimer(g.hwnd, TIMER_EDIT_SAVE);
        s.saveArmed = false;
        if (g.editing && g.cfg.autosave && !Paused(s.saveState)) {
            SaveState st = SaveNow(false);
            (void)st;
        }
        break;
    case TIMER_EDIT_RETRY:
        KillTimer(g.hwnd, TIMER_EDIT_RETRY);
        s.retryArmed = false;
        if (s.saveState == SS_MISSING) EditOnFileChanged();  // is it back?
        else if (EditDirty() && (g.cfg.autosave || !g.editing)) SaveNow(false);
        break;
    case TIMER_EDIT_JOURNAL:
        KillTimer(g.hwnd, TIMER_EDIT_JOURNAL);
        WriteJournalNow();
        break;
    case TIMER_EDIT_REPARSE: EditSync(); break;
    case TIMER_EDIT_POPUP: PopupApply(); break;  // the popup's text, 120 ms after the typing paused (§9.2)
    case TIMER_EDIT_IDLE:
        KillTimer(g.hwnd, TIMER_EDIT_IDLE);
        if (g.editing) {
            EditSync();
            StartMeasure();  // the guessed heights, nearest the view first (§5.4)
            BarChanged();  // (the link bubble shows again a second after the typing)
        }
        break;
    }
}

void EditAutosaveChanged() {
    if (!g.editing) return;
    if (g.cfg.autosave) ArmAutosave();
    else {
        KillTimer(g.hwnd, TIMER_EDIT_SAVE);
        s.saveArmed = false;
        ArmJournal();
    }
    StatusTick();
}

// ------------------------------------------------------------------------------------------------ queries (§13.2)
bool EditQuery(UINT q, LPARAM lp, LRESULT* out) {
    const bool doc = g.HasDocument() && !g.loadFailed;
    // the text the disk holds: the baseline once one was taken, else what was loaded (reading mode is never dirty)
    const std::wstring* disk = g.disk.valid ? &g.disk.text : doc ? &g.src : nullptr;
    switch (q) {
    case Q_EDITING: *out = g.editing; return true;
    case Q_EDIT_DIRTY: *out = EditDirty(); return true;
    case Q_EDIT_CARET_SRC: EditSync(); *out = g.editing ? (LRESULT)s.st.focus : -1; return true;
    case Q_EDIT_ANCHOR_SRC: EditSync(); *out = g.editing ? (LRESULT)s.st.anchor : -1; return true;
    case Q_EDIT_BAR: *out = std::lround(g.barT * 100); return true;
    case Q_RELOADS: *out = g.reloads; return true;
    case Q_SAVES: *out = g.saves; return true;
    case Q_SRC_HASH:
    case Q_SRC_LEN: {
        const std::wstring* t = lp == 0 ? (doc ? &g.src : nullptr) : disk;
        *out = !t ? -1 : q == Q_SRC_HASH ? (LRESULT)Fnv32(*t) : (LRESULT)t->size();
        return true;
    }
    case Q_EDIT_SAVE_STATE: *out = lp == 1 ? (LRESULT)s.failToasts : (LRESULT)EditSaveState(); return true;
    case Q_EDIT_CONFLICT: *out = s.saveState == SS_CONFLICT; return true;
    case Q_EDIT_ENC: *out = doc ? (LRESULT)(g.disk.cp | (UINT)g.disk.header.size() << 24) : -1; return true;
    case Q_EDIT_EOL: {
        if (!disk) { *out = -1; return true; }
        DiskState d;
        CountEols(*disk, d);  // before a baseline exists: the loaded text's
        const wchar_t* e = g.disk.valid ? g.eol.c_str() : DiskEol(d);
        *out = !wcscmp(e, L"\r\n") ? 1 : !wcscmp(e, L"\r") ? 2 : 0;
        return true;
    }
    case Q_UNDO_DEPTH: *out = (LRESULT)(lp ? s.undo.RedoDepth() : s.undo.Depth()); return true;
    case Q_EDIT_POPUP: *out = PopupOn() ? (LRESULT)PopupFieldHwnd((int)lp) : 0; return true;
    case Q_EDIT_POPUP_STATE:  // 0 none, 1 ok, 2 an error, 3 its text or its picture on the way
        *out = !PopupOn() ? 0 : !pop.view.error.empty() ? 2 : pop.previewSeq > pop.previewDone || PopupTextPending() ? 3 : 1;
        return true;
    case Q_EDIT_BUBBLE: {
        float box[4];
        std::wstring dest;
        *out = EditBubble(box, &dest);
        return true;
    }
    case Q_EDIT_RAW: *out = g.editing && (!s.masks.empty() || !s.raw.empty()); return true;
    case Q_EDIT_PHANTOM:  // lp 0 the block it stands next to (-1 none), 1 its kind, 2 its style (§13.2)
        EditSync();
        *out = lp == 0 ? g.phantomBlock : g.phantomBlock < 0 ? 0 : lp == 1 ? s.st.phantom.kind : s.st.phantom.style;
        return true;
    case Q_EDIT_ATOM: *out = g.editing ? s.st.atom : -1; return true;
    case Q_EDIT_COLLAPSE: *out = BarCollapse(); return true;
    case Q_EDIT_CARET_VISIBLE: *out = g.editing && g.caretOn && g.caretVisible; return true;
    case Q_EDIT_CARET_PHASE: *out = s.toggles; return true;
    case Q_LAST_PROMPT:  // (lp 2: the hash of the last toast's text, which one said why - Phase 2a notes)
        *out = lp == 1 ? (LRESULT)s.prompts : lp == 2 ? (LRESULT)Fnv32(g.toast) : (LRESULT)s.lastPrompt;
        return true;
    case Q_FRAME_STATS: {
        if (lp == 1) { *out = g.framesFull - s.framesFull; s.framesFull = g.framesFull; }
        else { *out = g.framesPartial - s.framesPartial; s.framesPartial = g.framesPartial; }
        return true;
    }
    case Q_EDIT_ACTIVE:  // what the caret stands in (§13.2)
        EditSync();
        *out = (LRESULT)ActiveBits();
        return true;
    case Q_MAP_SELFCHECK:
        if (lp != 1) return false;
        *out = s.selfcheckFailures;
        return true;
    case Q_EDIT_STATS: {
        uint32_t n = std::min<uint32_t>(s.samples, (uint32_t)std::size(s.ring));
        std::vector<uint32_t> all, part;
        for (uint32_t i = 0; i < n; i++) all.push_back(s.ring[i].parse + s.ring[i].carry + s.ring[i].install);
        switch (lp) {
        case 0: *out = Percentile(all, 50); break;
        case 1: *out = Percentile(all, 95); break;
        case 2: *out = Percentile(all, 100); break;
        case 3: *out = n; break;
        case 7: case 8: case 9: {  // WM_CHAR to the end of Present (§5.8 as written, Phase 4): median, p95, count
            const uint32_t k = std::min<uint32_t>(s.keySamples, (uint32_t)std::size(s.keyRing));
            std::vector<uint32_t> keys(s.keyRing, s.keyRing + k);
            *out = lp == 9 ? (LRESULT)k : Percentile(keys, lp == 7 ? 50 : 95);
            break;
        }
        default:
            for (uint32_t i = 0; i < n; i++) part.push_back(lp == 4 ? s.ring[i].parse : lp == 5 ? s.ring[i].carry : s.ring[i].install);
            *out = Percentile(part, 50);
        }
        return true;
    }
    case Q_EDIT_BUSY: {  // what is still on its way (§13.2): tests settle on 0
        LRESULT b = 0;
        if (s.st.burstBeg != UINT32_MAX) b |= 1;
        if (s.saveArmed) b |= 2;
        if (s.job) b |= 4;
        if (g.jobsPending > 0) b |= 8;
        for (const Image& im : g.doc.images)
            if (im.state == RS_PENDING) { b |= 32; break; }
        if (pop.previewSeq > pop.previewDone) b |= 16;
        if (g.barSliding) b |= 64;
        if (g.animating) b |= 128;
        if (PopupTextPending()) b |= 256;
        if (s.retryArmed) b |= 512;
        if (s.journalArmed) b |= 1024;
        if (!s.deferred.empty()) b |= 2048;
        *out = b;
        return true;
    }
    case Q_EDIT_STRIP: *out = StripKind(); return true;
    case Q_EDIT_TOOL: *out = BarToolCenter((UINT)(lp & 0xFFFF), (UINT)((lp >> 16) & 0xFFFF)); return true;
    case Q_RELAYOUT_ALL: {
        // The oracle for the swap (T7): every layout made anew from the model, every height exact as the background
        // measuring leaves it, the scroll position kept; a shot of this frame must equal one taken after an edit.
        EditSync();
        g.gen++;  // measure jobs in flight are dropped
        g.jobsPending = 0;
        ClearLayoutCache();
        UpdateColumns();
        InitGeometry();
        for (uint32_t i = 0; i < g.doc.blocks.size(); i++) {
            const Block& b = g.doc.blocks[i];
            if (BlockHidden(b) || (g.known[i] && b.kind != BK_IMAGE)) continue;  // as MeasureThread does
            BlockLayout* L = LayoutBlock(g.doc, g.typo, i, LayoutWidthFor(b, g.textW, g.wideW));
            g.H[i] = L->height;
            g.known[i] = 1;
            delete L;
        }
        RecomputeY();
        g.scrollY = g.targetY = std::clamp(g.scrollY, 0.f, MaxScroll());
        g.animating = false;
        if (g.editing && g.caretBlock >= 0 && (size_t)g.caretBlock < g.doc.blocks.size()) EnsureLayout((uint32_t)g.caretBlock);
        ForceFullRedraw();
        Invalidate();
        *out = 1;
        return true;
    }
    }
    return false;
}

// The raw view uses source offsets for navigation and the same splice, undo and save path as rendered edits.
namespace {
uint32_t SourceStep(uint32_t pos, int dir) {
    uint32_t next = GraphemeLite(g.src, pos, dir, nullptr);
    if (SpliceSplits(g.src, next, 0)) next = dir < 0 ? next - 1 : next + 1;
    return next;
}

uint32_t SourceWord(uint32_t pos, int dir) {
    if (dir < 0) {
        while (pos && iswspace(g.src[pos - 1])) pos = SourceStep(pos, dir);
        while (pos && !iswspace(g.src[pos - 1])) pos = SourceStep(pos, dir);
    } else {
        while (pos < g.src.size() && !iswspace(g.src[pos])) pos = SourceStep(pos, dir);
        while (pos < g.src.size() && iswspace(g.src[pos])) pos = SourceStep(pos, dir);
    }
    return pos;
}

void SourcePlace(uint32_t focus, uint32_t anchor) {
    s.st = EditState{};
    s.st.focus = focus;
    s.st.anchor = anchor;
    s.pendingHigh = 0;
    s.undo.BreakCoalescing();
    g.caretOn = true;
    ResolveCaret(false);
    CaretRestart();
    SourceRevealCaret();
    UiaLater(false);
    Invalidate();
}

void SourceReplace(uint32_t lo, uint32_t hi, std::wstring text, EditKind kind) {
    if (g.editModal || (lo == hi && text.empty())) return;
    EditResult r;
    r.after.focus = r.after.anchor = lo + (uint32_t)text.size();
    r.kind = kind;
    r.splices.push_back({lo, g.src.substr(lo, hi - lo), std::move(text)});
    Apply(std::move(r));
}

void SourceInsert(std::wstring text, EditKind kind) {
    SourceReplace(std::min(s.st.focus, s.st.anchor), std::max(s.st.focus, s.st.anchor), std::move(text), kind);
}
}  // namespace

void SourceToggle() {
    if (g.editModal || !g.HasDocument()) return;
    if (g.sourcePending) {
        g.sourcePending = false;
        s.entryPending = false;
        return;
    }
    if (!g.editing && !EditEnter(ENTER_CARET)) {
        g.sourcePending = g.fullPending && s.entryPending;
        return;
    }
    EditSync();
    PopupClose(1);
    PopoverClose();
    s.undo.BreakCoalescing();
    s.pendingHigh = 0;
    g.sourceX = 0;
    g.lowerText.clear();
    g.sourceView = !g.sourceView;
    if (g.sourceView) {
        SourceIndexLines();
        SourcePlace(s.st.focus, s.st.anchor);
    } else {
        g.sourceLines.clear();
        g.scrollY = g.targetY = std::clamp(g.scrollY, 0.f, MaxScroll());
        ResolveCaret(true);
        RevealCaret();
    }
    if (g.findOpen) FindRefresh(UINT32_MAX, 0, 0);
    ForceFullRedraw();
    Invalidate();
}

void SourceChar(wchar_t c) {
    if (c < 0x20 || c == 0x7F) return;
    if (c >= 0xD800 && c <= 0xDBFF) { s.pendingHigh = c; return; }
    std::wstring text;
    if (c >= 0xDC00 && c <= 0xDFFF && s.pendingHigh) text.push_back(s.pendingHigh);
    s.pendingHigh = 0;
    text.push_back(c);
    SourceInsert(std::move(text), EK_TYPE);
}

bool SourceCommand(UINT id) {
    const uint32_t lo = std::min(s.st.anchor, s.st.focus), hi = std::max(s.st.anchor, s.st.focus);
    switch (id) {
    case CMD_SELECT_ALL: SourcePlace((uint32_t)g.src.size(), 0); return true;
    case CMD_COPY: case CMD_COPY_MD: case CMD_CUT:
        if (hi > lo && CopyToClipboard(g.src.substr(lo, hi - lo)) && id == CMD_CUT)
            SourceReplace(lo, hi, {}, EK_CUT);
        return true;
    case CMD_PASTE: {
        std::wstring text = ClipboardText();
        if (!text.empty()) SourceInsert(std::move(text), EK_PASTE);
        return true;
    }
    }
    return false;
}

bool SourceKey(unsigned vk, bool ctrl, bool shift, bool alt) {
    if (alt || g.editModal) return false;
    const uint32_t c = s.st.focus, a = s.st.anchor, n = (uint32_t)g.src.size();
    uint32_t lo = std::min(c, a), hi = std::max(c, a), dest = c;
    const size_t row = SourceRow(c);
    if (ctrl) {
        switch (vk) {
        case 'A': return SourceCommand(CMD_SELECT_ALL);
        case 'C': return SourceCommand(CMD_COPY);
        case 'X': return SourceCommand(CMD_CUT);
        case 'V': return SourceCommand(CMD_PASTE);
        }
    }
    switch (vk) {
    case VK_LEFT: case VK_RIGHT: {
        int dir = vk == VK_LEFT ? -1 : 1;
        if (!shift && lo != hi) dest = dir < 0 ? lo : hi;
        else dest = ctrl ? SourceWord(c, dir) : SourceStep(c, dir);
        break;
    }
    case VK_HOME: dest = ctrl ? 0 : g.sourceLines[row]; break;
    case VK_END: dest = ctrl ? n : SourceLineEnd(row); break;
    case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: {
        float x, y, h;
        if (!SourceRect(&x, &y, &h)) return true;
        const float col = s.st.wantX < 0 ? x + g.sourceX - DocLeft() : s.st.wantX;
        int lines = vk == VK_NEXT || vk == VK_PRIOR ? std::max(1, (int)((ViewH() - EditRevealTop()) / h)) : 1;
        if (vk == VK_UP || vk == VK_PRIOR) lines = -lines;
        dest = SourceOffsetAt(col + DocLeft() - g.sourceX, y + (lines + 0.5f) * h);
        SourcePlace(dest, shift ? a : dest);
        s.st.wantX = col;
        return true;
    }
    case VK_BACK: case VK_DELETE: {
        if (lo == hi) {
            if (vk == VK_BACK) lo = ctrl ? SourceWord(c, -1) : SourceStep(c, -1);
            else hi = ctrl ? SourceWord(c, 1) : SourceStep(c, 1);
        }
        SourceReplace(lo, hi, {}, vk == VK_BACK ? EK_DEL_BACK : EK_DEL_FWD);
        return true;
    }
    case VK_RETURN: SourceInsert(LineEol(g.src, lo, g.eol.c_str()), EK_TYPE); return true;
    case VK_TAB: SourceInsert(L"\t", EK_TYPE); return true;
    default: return false;
    }
    SourcePlace(dest, shift ? a : dest);
    return true;
}

void SourceClick(float x, float y, bool extend) {
    uint32_t pos = SourceOffsetAt(x, y);
    SourcePlace(pos, extend ? s.st.anchor : pos);
}

void SourceDrag(float x, float y) {
    SourceClick(x, y, true);
}


// Back to the compiler's own inlining for the templates instantiated at the end of the file: the whole program shares
// them (see the end of editcore.cpp).
#pragma inline_depth()
