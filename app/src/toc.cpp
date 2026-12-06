// Outline / sidebar panel: two tabs (recent files, document headings). The current section is highlighted while
// scrolling and a click jumps to the heading; a recent file is opened with a click. Docked beside the column when the
// window is wide enough (the column moves right), an overlay drawer otherwise. Items are built from Doc::headings and
// positions.bin when the panel is shown; their text layouts are created lazily for the visible rows only.
#include "app.h"

namespace {
const float kPanelW = 264.f, kHeaderH = 46.f, kItemH = 28.f, kMinDocW = 600.f, kBtn = 30.f, kBtnX = 8.f, kBtnY = 8.f;
const float kFileItemH = 48.f, kTabW = 100.f, kTabX = 8.f, kTabGap = 4.f;
const size_t kMaxRecent = 10;
int g_minLevel = 1;
int g_lastCur = -2;

bool Visible() { return g.tocOpen && (!g.path.empty() || g.sideTab == 1); }

void CloseRect(float* l, float* t, float* r, float* b) {
    *l = kPanelW - 8.f - 28.f;
    *t = 9.f;
    *r = *l + 28.f;
    *b = *t + 28.f;
}

void TabRect(int tab, float* l, float* t, float* r, float* b) {
    *l = kTabX + tab * (kTabW + kTabGap);
    *t = 8.f;
    *r = *l + kTabW;
    *b = kHeaderH - 6.f;
}

float ListH() { return std::max(0.f, ViewH() - kHeaderH - 6.f); }
float MaxListScroll() { return std::max(0.f, g.toc.size() * kItemH - ListH()); }
float MaxFileScroll() {
    size_t n = std::min(kMaxRecent, g.recentAll.size());
    return std::max(0.f, n * kFileItemH - ListH());
}

void DrawButton() {
    bool hot = g.tocBtnHot;
    if (hot) g.canvas->FillRoundRect(kBtnX, kBtnY, kBtnX + kBtn, kBtnY + kBtn, 6.f, P_HOVER);
    DrawIcon(0xE8FD, kBtnX, kBtnY, kBtn, 15.f, hot ? P_TEXT : P_MUTED);  // Segoe Fluent Icons: BulletedList
}

IDWriteTextLayout* Trimmed(const std::wstring& s, float w, IDWriteTextFormat* fmt, float size) {
    IDWriteTextLayout* L = UiLayout(s, w, fmt);
    if (!L) return nullptr;
    L->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    IDWriteInlineObject* ell = nullptr;
    if (SUCCEEDED(g.dwf->CreateEllipsisTrimmingSign(L, &ell))) {
        L->SetTrimming(&tr, ell);
        ell->Release();
    }
    L->SetFontSize(size, DWRITE_TEXT_RANGE{0, (UINT32)s.size()});
    return L;
}

void DrawTabs() {
    const StrId ids[2] = {S_SIDEBAR_FILES, S_SIDEBAR_OUTLINE};
    for (int i = 0; i < 2; i++) {
        float l, t, r, b;
        TabRect(i, &l, &t, &r, &b);
        bool active = g.sideTab == (i == 0 ? 1 : 0), hot = g.tocHover == (i == 0 ? -3 : -4);
        if (active) g.canvas->FillRoundRect(l, t, r, b, 6.f, P_CURRENT);
        else if (hot) g.canvas->FillRoundRect(l, t, r, b, 6.f, P_HOVER);
        if (active) g.canvas->FillRect(l + 16.f, b - 3.f, r - 16.f, b - 1.f, P_ACCENT);
        if (IDWriteTextLayout* L = UiLayout(Tr(ids[i]), r - l - 8.f)) {
            L->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            DWRITE_TEXT_RANGE all{0, 1000};
            L->SetFontWeight(active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, all);
            L->SetFontSize(13.f, all);
            DWRITE_TEXT_METRICS m{};
            L->GetMetrics(&m);
            g.canvas->Text(L, l + 4.f, t + ((b - t) - m.height) * 0.5f, active ? P_TEXT : P_MUTED);
            L->Release();
        }
    }
}

void DrawFiles() {
    size_t n = std::min(kMaxRecent, g.recentAll.size());
    g.sideFilesScroll = std::clamp(g.sideFilesScroll, 0.f, MaxFileScroll());
    if (n == 0) {
        if (IDWriteTextLayout* L = UiLayout(Tr(S_SIDEBAR_NO_RECENT), kPanelW - 36.f)) {
            g.canvas->Text(L, 18.f, kHeaderH + 16.f, P_MUTED);
            L->Release();
        }
        return;
    }
    g.canvas->PushClip(0, kHeaderH, kPanelW - 1.f, ViewH());
    size_t first = (size_t)std::max(0.f, std::floor(g.sideFilesScroll / kFileItemH));
    for (size_t k = first; k < n; k++) {
        float y = kHeaderH + k * kFileItemH - g.sideFilesScroll;
        if (y > ViewH()) break;
        const PosEntry& e = g.recentAll[k];
        if ((int)k == g.tocHover) g.canvas->FillRoundRect(6.f, y + 2.f, kPanelW - 8.f, y + kFileItemH - 2.f, 5.f, P_HOVER);
        else if (e.path == g.path) g.canvas->FillRoundRect(6.f, y + 2.f, kPanelW - 8.f, y + kFileItemH - 2.f, 5.f, P_CURRENT);
        if (IDWriteTextLayout* L = Trimmed(FileNameOf(e.path), kPanelW - 34.f, nullptr, 13.f)) {
            g.canvas->Text(L, 14.f, y + 5.f, P_TEXT);
            L->Release();
        }
        std::wstring dir = DirOf(e.path);
        if (dir.size() > 1 && dir.back() == L'\\') dir.pop_back();
        if (IDWriteTextLayout* L = Trimmed(dir, kPanelW - 34.f, nullptr, 11.f)) {
            g.canvas->Text(L, 14.f, y + 26.f, P_MUTED);
            L->Release();
        }
    }
    g.canvas->PopClip();
}

void OpenRecent(size_t k) {
    if (k >= g.recentAll.size()) return;
    std::wstring path = g.recentAll[k].path;
    DWORD a = GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) {
        ShowToast(Tr(S_FILE_NOT_FOUND) + FileNameOf(path), 2500);
        PositionsRemove(path);
        g.recentAll.erase(g.recentAll.begin() + (std::ptrdiff_t)k);
        HomeRebuild();
        Invalidate();
        return;
    }
    if (!TocDocked()) TocSetOpen(false);
    OpenDocument(path, false, 0, true);
}
}  // namespace

static int g_frozen = -1;  // while editing: whether the document had headings at entry (-1 = not frozen)

bool TocAvailable() { return g_frozen >= 0 ? g_frozen != 0 : !g.path.empty() && !g.doc.headings.empty(); }
// An edit that adds or removes the only heading must not dock or undock the panel under the reader: the column would
// move and every layout go (§12.7, R21). Leaving lets it follow the headings again (EditExit's re-parse re-lays out).
void TocFreeze(bool on) {
    g_frozen = -1;
    if (on) g_frozen = TocAvailable() ? 1 : 0;
}
bool TocWideEnough() { return ViewW() >= kPanelW + kMinDocW + 2 * Metrics::kPadX; }
bool TocDocked() { return Visible() && !g.path.empty() && TocWideEnough(); }
// on screen over the text; "open" alone is not enough: with no headings (start screen, a document without them) the
// panel is not drawn and must not swallow clicks or Esc
bool TocOverlayOpen() { return Visible() && !TocDocked(); }
float TocPanelW() { return kPanelW; }

// an item's text as the list shows it: the heading's text on one line
static bool SameText(const std::wstring& item, const Block& b) {
    if (item.size() != b.textLen) return false;
    for (uint32_t k = 0; k < b.textLen; k++) {
        wchar_t c = g.doc.text[b.textOff + k];
        if (item[k] != (c == L'\n' || c == L'\t' ? L' ' : c)) return false;
    }
    return true;
}

// Every edit swaps the model, and most leave the headings as they were: then the items, their layouts and the list's
// scroll stay exactly as they are. When the headings did change, an item that kept its level and text keeps its layout,
// and while editing the list is not centred on the current heading again - it would jump under the reader's typing
// (§12.7, R21).
void TocSync() {
    if (g.tocSerial == g.docSerial) return;
    g.tocSerial = g.docSerial;
    const auto& hs = g.doc.headings;
    size_t n = 0;
    bool same = true;
    for (const Heading& h : hs) {
        if (h.block >= g.doc.blocks.size()) continue;
        const TocItem* it = n < g.toc.size() ? &g.toc[n] : nullptr;
        same = same && it && it->block == h.block && it->level == h.level && SameText(it->text, g.doc.blocks[h.block]);
        n++;
    }
    if (same && n == g.toc.size()) return;
    std::vector<TocItem> old = std::move(g.toc);
    g.toc.clear();
    int minLevel = 6;
    for (const Heading& h : hs) {
        if (h.block >= g.doc.blocks.size()) continue;
        const Block& b = g.doc.blocks[h.block];
        std::wstring t(g.doc.text, b.textOff, b.textLen);
        for (auto& c : t) if (c == L'\n' || c == L'\t') c = L' ';
        g.toc.push_back(TocItem{h.block, h.level, std::move(t), nullptr});
        minLevel = std::min<int>(minLevel, h.level);
    }
    // a layout depends on the item's text, its level and the smallest level (indent and weight)
    if (minLevel == g_minLevel)
        for (size_t k = 0; k < g.toc.size() && k < old.size(); k++)
            if (old[k].level == g.toc[k].level && old[k].text == g.toc[k].text) std::swap(old[k].layout, g.toc[k].layout);
    for (auto& it : old) SafeRelease(it.layout);
    g_minLevel = minLevel;
    g.tocScroll = std::clamp(g.tocScroll, 0.f, MaxListScroll());
    if (!g.editing) g_lastCur = -2;
}

void SidebarSetTab(int tab) {
    if (tab != 0 && tab != 1) return;
    if (g.sideTab != tab) ForceFullRedraw();
    g.sideTab = tab;
    g.tocScroll = 0.f;
    g.sideFilesScroll = 0.f;
    g.tocHover = -1;
    if (tab == 1) PositionsLoad(g.recentAll);  // pick up files opened in other windows
    Invalidate();
}

void SidebarToggle() {
    if (!g.tocOpen) SidebarSetTab(1);  // Ctrl+\ opens the files tab, like ColaMD's file panel
    TocSetOpen(!g.tocOpen);
}

void TocSetOpen(bool open) {
    if (g.tocOpen == open) return;
    float tw = g.textW, ww = g.wideW;
    g.tocOpen = open;
    g.cfg.tocOpen = open;
    g.tocHover = -1;
    g.tocBtnHot = false;
    if (open) {
        if (g.sideTab == 1) PositionsLoad(g.recentAll);
        else TocSync();
    }
    UpdateColumns();
    if (std::fabs(tw - g.textW) > 0.1f || std::fabs(ww - g.wideW) > 0.1f) Relayout();  // docking narrowed the column
    g_lastCur = -2;  // re-centre the current item
    ForceFullRedraw();
    Invalidate();
}

int TocCurrent() {
    auto& hs = g.doc.headings;
    if (hs.empty() || g.Y.size() != g.doc.blocks.size()) return -1;
    float line = g.scrollY + std::max(48.f, g.editing ? EditRevealTop() + 4.f : 0.f);  // (under edit mode's bar, §12.1)
    bool atEnd = g.scrollY >= MaxScroll() - 1.f && MaxScroll() > 0;
    if (atEnd) line = g.scrollY + ViewH() * 0.5f;  // the last sections never reach the top
    int cur = 0;
    for (size_t k = 0; k < hs.size(); k++) {
        if (hs[k].block >= g.Y.size() || g.Y[hs[k].block] > line) break;
        cur = (int)k;
    }
    return cur;
}

void DrawToc() {
    // icons (Segoe Fluent Icons) stay out of the first frame: the font is loaded right after it (AfterFirstFrame repaints)
    if (!Visible()) {  // edit mode's bar has its own outline button; a reading-mode strip leaves this corner free
        if (TocAvailable() && !g.firstFrame && g.barT <= 0) DrawButton();
        return;
    }
    float w = kPanelW, h = ViewH();
    g.canvas->FillRect(0, 0, w - 1.f, h, P_PANEL);
    g.canvas->FillRect(w - 1.f, 0, w, h, P_BORDER);
    DrawTabs();
    float cl, ct, cr, cb;
    CloseRect(&cl, &ct, &cr, &cb);
    if (g.tocHover == -2) g.canvas->FillRoundRect(cl, ct, cr, cb, 6.f, P_HOVER);
    if (!g.firstFrame) DrawIcon(0xE711, cl, ct, 28.f, 11.f, g.tocHover == -2 ? P_TEXT : P_MUTED);  // Cancel
    if (g.sideTab == 1) { DrawFiles(); return; }
    TocSync();
    // items
    int cur = TocCurrent();
    float listTop = kHeaderH, listH = ListH();
    g.tocScroll = std::clamp(g.tocScroll, 0.f, MaxListScroll());
    if (cur != g_lastCur && cur >= 0) {  // follow the reading position
        float iy = cur * kItemH;
        if (g_lastCur == -2) g.tocScroll = std::clamp(iy - listH * 0.4f, 0.f, MaxListScroll());
        else if (iy < g.tocScroll) g.tocScroll = iy;
        else if (iy + kItemH > g.tocScroll + listH) g.tocScroll = iy + kItemH - listH;
        g_lastCur = cur;
    }
    g.canvas->PushClip(0, listTop, w - 1.f, h);
    size_t first = (size_t)std::max(0.f, std::floor(g.tocScroll / kItemH));
    for (size_t k = first; k < g.toc.size(); k++) {
        float y = listTop + k * kItemH - g.tocScroll;
        if (y > h) break;
        TocItem& it = g.toc[k];
        float indent = 14.f + (it.level - g_minLevel) * 14.f;
        if ((int)k == cur) {
            g.canvas->FillRoundRect(6.f, y + 2.f, w - 8.f, y + kItemH - 2.f, 5.f, P_CURRENT);
            g.canvas->FillRoundRect(6.f, y + 7.f, 9.f, y + kItemH - 7.f, 1.5f, P_ACCENT);
        } else if ((int)k == g.tocHover) {
            g.canvas->FillRoundRect(6.f, y + 2.f, w - 8.f, y + kItemH - 2.f, 5.f, P_HOVER);
        }
        if (!it.layout) {
            it.layout = UiLayout(it.text, std::max(40.f, w - indent - 18.f));
            if (it.layout) {
                DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                IDWriteInlineObject* ell = nullptr;
                if (SUCCEEDED(g.dwf->CreateEllipsisTrimmingSign(it.layout, &ell))) {
                    it.layout->SetTrimming(&tr, ell);
                    ell->Release();
                }
                DWRITE_TEXT_RANGE all{0, (UINT32)it.text.size()};
                it.layout->SetFontSize(13.5f, all);
                if (it.level == g_minLevel) it.layout->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, all);
            }
        }
        if (it.layout) {
            DWRITE_TEXT_METRICS m{};
            it.layout->GetMetrics(&m);
            bool strong = (int)k == cur || it.level <= g_minLevel + 1;
            g.canvas->Text(it.layout, indent, y + (kItemH - m.height) * 0.5f, strong ? P_TEXT : P_MUTED);
        }
    }
    g.canvas->PopClip();
}

bool TocHit(float x, float y, int* item) {
    *item = -1;
    if (!Visible() || x >= kPanelW) return false;
    float cl, ct, cr, cb;
    CloseRect(&cl, &ct, &cr, &cb);
    if (x >= cl && x < cr && y >= ct && y < cb) { *item = -2; return true; }
    for (int i = 0; i < 2; i++) {
        float l, t, r, b;
        TabRect(i, &l, &t, &r, &b);
        if (x >= l && x < r && y >= t && y < b) { *item = i == 0 ? -3 : -4; return true; }
    }
    if (y >= kHeaderH) {
        if (g.sideTab == 1) {
            size_t n = std::min(kMaxRecent, g.recentAll.size());
            int k = (int)std::floor((y - kHeaderH + g.sideFilesScroll) / kFileItemH);
            if (k >= 0 && (size_t)k < n) *item = k;
        } else {
            TocSync();
            int k = (int)std::floor((y - kHeaderH + g.tocScroll) / kItemH);
            if (k >= 0 && k < (int)g.toc.size()) *item = k;
        }
    }
    return true;
}

bool TocButtonRect(float* l, float* t, float* r, float* b) {
    if (Visible() || !TocAvailable() || g.firstFrame || g.barT > 0) return false;
    *l = kBtnX;
    *t = kBtnY;
    *r = kBtnX + kBtn;
    *b = kBtnY + kBtn;
    return true;
}

bool TocButtonHit(float x, float y) {
    return !Visible() && TocAvailable() && g.barT <= 0 && x >= kBtnX && x < kBtnX + kBtn && y >= kBtnY && y < kBtnY + kBtn;
}

void TocClick(int item) {
    if (item == -2) { TocSetOpen(false); return; }
    if (item == -3 || item == -4) { SidebarSetTab(item == -3 ? 1 : 0); return; }
    if (g.sideTab == 1) {
        if (item >= 0) OpenRecent((size_t)item);
        return;
    }
    TocSync();
    if (item < 0 || item >= (int)g.toc.size()) return;
    g.userMoved = true;
    ScrollToBlock(g.toc[item].block, true);
    if (!TocDocked()) TocSetOpen(false);  // overlay drawer: out of the way once you jumped
}

void TocWheel(float dy) {
    if (g.sideTab == 1) {
        float s = std::clamp(g.sideFilesScroll + dy, 0.f, MaxFileScroll());
        if (s != g.sideFilesScroll) { g.sideFilesScroll = s; ForceFullRedraw(); Invalidate(); }
        return;
    }
    float s = std::clamp(g.tocScroll + dy, 0.f, MaxListScroll());
    if (s != g.tocScroll) { g.tocScroll = s; Invalidate(); }
}

float TocItemY(int item) { return kHeaderH + item * kItemH - g.tocScroll + kItemH * 0.5f; }
