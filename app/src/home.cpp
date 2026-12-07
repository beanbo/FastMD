// Start screen (FastMD started without a file): the last documents from positions.bin, filtered by name as you type.
// Up / Down + Enter or a click opens one; the list comes from the doc thread, so it is in the first frame.
#include "app.h"

namespace {
const float kColW = 600.f, kItemH = 54.f, kFilterH = 38.f;
const size_t kShown = 10;
float g_left = 0, g_listTop = 0, g_colW = kColW;  // geometry of the last frame (hit-testing)

void Geometry(float* left, float* titleY, float* filterY, float* listTop, float* colW) {
    *colW = std::min(kColW, ViewW() - 48.f);
    *left = std::floor((ViewW() - *colW) * 0.5f);
    *titleY = std::max(28.f, std::floor(ViewH() * 0.1f));
    *filterY = *titleY + 52.f;
    *listTop = *filterY + kFilterH + 14.f;
}

void Centered(IDWriteTextLayout* L, float y, uint8_t pal) {
    if (!L) return;
    L->SetMaxWidth(ViewW());
    L->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    g.canvas->Text(L, 0, y, pal);
    L->Release();
}

// Width of a single text run in the bottom-hint font, with wrapping off so a narrow max width never folds it.
static float HintWidth(const std::wstring& s, float* outH) {
    IDWriteTextLayout* L = UiLayout(s, 100000.f);
    if (!L) { if (outH) *outH = 16.f; return 0.f; }
    L->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TEXT_METRICS m{};
    L->GetMetrics(&m);
    float w = m.widthIncludingTrailingWhitespace;
    L->Release();
    if (outH) *outH = m.height;
    return w;
}

// Two left-aligned hint rows. Column 1 starts at the recent-file list's left edge (left + 14), the same x as
// the list item names; column 2 uses one shared x so both rows' right-hand shortcuts line up. The gap is derived
// from the current font (L"汉" x 3), never a hardcoded pixel value. `top` is the first row's top; the second sits
// 0.7 line-heights below. `boxLeft`/`colW` are the search box's edges: the panel behind the hints is exactly as
// wide and uses the selected recent file's colour (P_CURRENT), so the four shortcuts read as one band.
void DrawHints(float boxLeft, float colW, float top) {
    const std::wstring l1 = Tr(S_EMPTY_HINT), r1 = Tr(S_EMPTY_HINT_NEW);
    const std::wstring l2 = Tr(S_EMPTY_HINT_SRC), r2 = Tr(S_EMPTY_HINT_SIDE);
    float lineH = 16.f, hanW = 0.f, probeH = 0.f;
    hanW = HintWidth(L"\u6c49", &probeH);  // 汉
    if (probeH > 0.f) lineH = probeH;
    float gap = hanW * 3.0f;

    // Same pill style as beanbo's edit-mode toasts (DrawPill in view.cpp): an 8px rounded outline with a
    // P_OVERLAY_BG fill, not a solid band. Still spans the search box's full width.
    const float pad = 8.f;
    const float bottom = top + lineH * 2.5f + pad;
    g.canvas->FillRoundRect(boxLeft, top - pad, boxLeft + colW, bottom, 8.f, P_OVERLAY_BG);
    g.canvas->StrokeRoundRect(boxLeft, top - pad, boxLeft + colW, bottom, 8.f, 1.f, P_OVERLAY_BORDER);
    float left = boxLeft + 14.f;

    float w1l = HintWidth(l1, nullptr), w2l = HintWidth(l2, nullptr);
    // One shared x for the second column: the widest left run + the 3-Han gap. Both "Ctrl+N" and "Ctrl+\"
    // therefore start at the same x, and both rows start at `left` (the recent-file list's text left edge).
    float col2 = left + std::max(w1l, w2l) + gap;
    auto row = [&](const std::wstring& lt, const std::wstring& rt, float y) {
        if (IDWriteTextLayout* a = UiLayout(lt, 100000.f)) {
            a->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g.canvas->Text(a, left, y, P_OVERLAY_TEXT);
            a->Release();
        }
        if (IDWriteTextLayout* b = UiLayout(rt, 100000.f)) {
            b->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            g.canvas->Text(b, col2, y, P_OVERLAY_TEXT);
            b->Release();
        }
    };
    row(l1, r1, top);
    row(l2, r2, top + lineH * 1.5f);  // 0.5 line-height of white space between rows
}

void DrawEmpty() {
    float cy = ViewH() * 0.42f;
    Centered(UiLayout(Tr(S_EMPTY_TITLE), ViewW(), g.typo.fmt[R_H2]), cy - 40.f, P_TEXT);
    float left, titleY, filterY, listTop, colW;
    Geometry(&left, &titleY, &filterY, &listTop, &colW);
    DrawHints(left, colW, cy + 4.f);
}

IDWriteTextLayout* Trimmed(const std::wstring& s, float maxW, IDWriteTextFormat* fmt) {
    IDWriteTextLayout* L = UiLayout(s, maxW, fmt);
    if (!L) return nullptr;
    L->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    IDWriteInlineObject* ell = nullptr;
    if (SUCCEEDED(g.dwf->CreateEllipsisTrimmingSign(L, &ell))) {
        L->SetTrimming(&tr, ell);
        ell->Release();
    }
    return L;
}
}  // namespace

void HomeRebuild() {
    g.recentShown.clear();
    std::wstring f = ToLower(g.recentFilter);
    for (size_t i = 0; i < g.recentAll.size() && g.recentShown.size() < kShown; i++) {
        if (!f.empty() && ToLower(FileNameOf(g.recentAll[i].path)).find(f) == std::wstring::npos) continue;
        g.recentShown.push_back((int)i);
    }
    g.recentSel = std::clamp(g.recentSel, 0, std::max(0, (int)g.recentShown.size() - 1));
    g.recentHover = -1;
}

void DrawHome() {
    if (g.recentAll.empty()) { DrawEmpty(); return; }
    float left, titleY, filterY, listTop, colW;
    Geometry(&left, &titleY, &filterY, &listTop, &colW);
    g_left = left;
    g_listTop = listTop;
    g_colW = colW;
    if (IDWriteTextLayout* t = UiLayout(Tr(S_RECENT_TITLE), colW, g.typo.fmt[R_H3])) {
        g.canvas->Text(t, left, titleY, P_TEXT);
        t->Release();
    }
    // filter box (typing goes here: the start screen has no other text input)
    g.canvas->FillRoundRect(left, filterY, left + colW, filterY + kFilterH, 6.f, P_BG);
    g.canvas->StrokeRoundRect(left, filterY, left + colW, filterY + kFilterH, 6.f, 1.5f, P_ACCENT);
    static const wchar_t kSearch = 0xE721;  // Segoe Fluent Icons: Search
    IDWriteTextLayout* icon = nullptr;
    if (SUCCEEDED(g.dwf->CreateTextLayout(&kSearch, 1, g.typo.uiIcon, 32.f, kFilterH, &icon))) {
        icon->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        icon->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        g.canvas->Text(icon, left + 4.f, filterY, P_MUTED);
        icon->Release();
    }
    bool empty = g.recentFilter.empty();
    if (IDWriteTextLayout* ft = UiLayout(empty ? std::wstring(Tr(S_RECENT_FILTER)) : g.recentFilter, colW - 60.f)) {
        ft->SetFontSize(14.f, DWRITE_TEXT_RANGE{0, 1000});
        DWRITE_TEXT_METRICS m{};
        ft->GetMetrics(&m);
        float tx = left + 38.f, ty = filterY + (kFilterH - m.height) * 0.5f;
        g.canvas->Text(ft, tx, ty, empty ? P_MUTED : P_TEXT);
        float cx = empty ? tx : tx + m.widthIncludingTrailingWhitespace + 1.f;
        g.canvas->FillRect(cx, ty + 2.f, cx + 1.2f, ty + m.height - 2.f, P_TEXT);
        ft->Release();
    }
    // list
    float y = listTop;
    if (g.recentShown.empty()) {
        if (IDWriteTextLayout* nt = UiLayout(Tr(S_RECENT_NONE), colW)) {
            g.canvas->Text(nt, left + 14.f, y + 12.f, P_MUTED);
            nt->Release();
        }
        y += kItemH;
    }
    for (size_t k = 0; k < g.recentShown.size(); k++, y += kItemH) {
        const PosEntry& e = g.recentAll[g.recentShown[k]];
        if ((int)k == g.recentSel) g.canvas->FillRoundRect(left, y, left + colW, y + kItemH - 4.f, 6.f, P_CURRENT);
        else if ((int)k == g.recentHover) g.canvas->FillRoundRect(left, y, left + colW, y + kItemH - 4.f, 6.f, P_HOVER);
        if (IDWriteTextLayout* nl = Trimmed(FileNameOf(e.path), colW - 28.f, g.typo.fmt[R_BODY])) {
            g.canvas->Text(nl, left + 14.f, y + 4.f, P_TEXT);
            nl->Release();
        }
        std::wstring dir = DirOf(e.path);
        if (dir.size() > 1 && dir.back() == L'\\') dir.pop_back();
        if (IDWriteTextLayout* dl = Trimmed(dir, colW - 28.f, nullptr)) {
            g.canvas->Text(dl, left + 14.f, y + 28.f, P_MUTED);
            dl->Release();
        }
    }
    DrawHints(left, colW, y + 14.f);
}

int HomeItemAt(float x, float y) {
    if (!g.path.empty() || g.recentShown.empty() || x < g_left || x > g_left + g_colW || y < g_listTop) return -1;
    int k = (int)std::floor((y - g_listTop) / kItemH);
    return k >= 0 && k < (int)g.recentShown.size() && y - g_listTop - k * kItemH < kItemH - 4.f ? k : -1;
}

void OpenRecentFile(size_t index) {
    if (index >= g.recentAll.size()) return;
    std::wstring path = g.recentAll[index].path;
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        DWORD error = GetLastError();
        ShowToast(Tr(S_FILE_NOT_FOUND) + FileNameOf(path), 2500);
        if (attrs != INVALID_FILE_ATTRIBUTES || error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            PositionsRemove(path);
            g.recentAll.erase(g.recentAll.begin() + index);
            HomeRebuild();
        }
        Invalidate();
        return;
    }
    if (TocOverlayOpen()) TocSetOpen(false);
    OpenDocument(path, !g.path.empty(), 0, true);
}

void HomeOpen(int k) {
    if (k >= 0 && (size_t)k < g.recentShown.size()) OpenRecentFile(g.recentShown[k]);
}

bool HomeKey(WPARAM vk) {
    if (!g.path.empty() || g.recentAll.empty()) return false;
    int n = (int)g.recentShown.size();
    switch (vk) {
    case VK_DOWN: if (n) g.recentSel = (g.recentSel + 1) % n; break;
    case VK_UP: if (n) g.recentSel = (g.recentSel - 1 + n) % n; break;
    case VK_HOME: g.recentSel = 0; break;
    case VK_END: g.recentSel = std::max(0, n - 1); break;
    case VK_RETURN: HomeOpen(g.recentSel); return true;
    case VK_BACK:
        if (g.recentFilter.empty()) return true;
        g.recentFilter.pop_back();
        HomeRebuild();
        break;
    case VK_ESCAPE:
        if (g.recentFilter.empty()) return false;  // → close the window
        g.recentFilter.clear();
        HomeRebuild();
        break;
    default: return false;
    }
    Invalidate();
    return true;
}

bool HomeChar(wchar_t c) {
    if (!g.path.empty() || g.recentAll.empty() || c < 32 || c == 127) return false;
    g.recentFilter.push_back(c);
    g.recentSel = 0;
    HomeRebuild();
    Invalidate();
    return true;
}
