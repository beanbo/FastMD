// Win32 window: input routing, keyboard shortcuts, commands, context menu, settings application, window placement,
// automation queries, entry point.
#include "app.h"
#include "editcore.h"
#include <dwmapi.h>
#include <imm.h>
#include <msctf.h>
#include <shellapi.h>
#include <shlobj.h>

#define GET_X(lp) ((int)(short)LOWORD(lp))
#define GET_Y(lp) ((int)(short)HIWORD(lp))

static const wchar_t kClass[] = L"FastMD.Document";
static const float kZoomSteps[] = {0.5f, 0.67f, 0.75f, 0.8f, 0.9f, 1.f, 1.1f, 1.25f, 1.5f, 1.75f, 2.f, 2.5f, 3.f};
static UINT g_msgSettings = 0;      // registered "settings changed" message between FastMD windows
static UINT g_msgEditOwner = 0;     // registered "are you editing this file?" (EDIT-MODE.md §10.11)
static bool g_findHadFocus = false;  // the find box had the keyboard when the window was deactivated

void Invalidate() {
    if (g.hwnd) InvalidateRect(g.hwnd, nullptr, FALSE);
}

// ------------------------------------------------------------------------------------------------ modal depth
static std::vector<std::vector<RenderResult>*> g_deferredImages;  // picture batches that arrived inside a modal loop

ModalScope::~ModalScope() {
    if (--g.editModal == 0 && g.hwnd && (!g_deferredImages.empty() || EditPendingReplay()))
        PostMessageW(g.hwnd, WM_APP_REPLAY, 0, 0);
}

// ------------------------------------------------------------------------------------------------ window placement
// Placement of the last closed window (HKCU\Software\FastMD\Window, one binary value = one registry read).
struct SavedWindow {
    uint32_t version;     // 1
    RECT normal;          // restored (non-maximized) rect, workspace coordinates (GetWindowPlacement)
    int32_t clientW, clientH;  // client size at close (px) — the doc thread lays out for it before the window exists
    uint32_t dpi;         // DPI of the window at close
    uint32_t maximized;
};
static SavedWindow g_saved{};
static bool g_haveSaved = false;
static bool g_sizeFromArgs = false;  // --size=WxH (tests): ignore the saved placement

static void LoadPlacement() {
    g_haveSaved = RegReadBinary(L"Window", &g_saved, sizeof(g_saved)) && g_saved.version == 1 &&
                  g_saved.normal.right - g_saved.normal.left >= 200 && g_saved.normal.bottom - g_saved.normal.top >= 150 &&
                  g_saved.dpi >= 48 && g_saved.dpi <= 960;
}

static void SavePlacement() {
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!g.hwnd || !GetWindowPlacement(g.hwnd, &wp)) return;
    SavedWindow s{};
    s.version = 1;
    s.normal = wp.rcNormalPosition;
    s.dpi = GetDpiForWindow(g.hwnd);
    s.maximized = wp.showCmd == SW_SHOWMAXIMIZED || (wp.showCmd == SW_SHOWMINIMIZED && (wp.flags & WPF_RESTORETOMAXIMIZED));
    if (wp.showCmd == SW_SHOWMINIMIZED && !s.maximized) {  // minimized: derive the client size from the normal rect
        RECT fr{0, 0, 0, 0};
        AdjustWindowRectExForDpi(&fr, WS_OVERLAPPEDWINDOW, FALSE, 0, s.dpi);
        s.clientW = (s.normal.right - s.normal.left) - (fr.right - fr.left);
        s.clientH = (s.normal.bottom - s.normal.top) - (fr.bottom - fr.top);
    } else {
        RECT rc;
        GetClientRect(g.hwnd, &rc);
        s.clientW = rc.right;
        s.clientH = rc.bottom;
    }
    RegWriteBinary(L"Window", &s, sizeof(s));
}

// Everything that must happen before the window may go away (close, restart after an update): edits into the file,
// or the reader chose what becomes of them (EDIT-MODE.md §10.9). false = stay open; inside a modal loop the close
// waits for its end.
bool PrepareToClose() { return EditBeforeClose(); }

static void SaveAll() {  // window closes / session ends
    EditLeaveDocument();    // a flush point: the file's bytes on disk for good, the recovery file that stood by goes
    if (BenchActive()) return;
    g.cfg.tocOpen = g.tocOpen;
    SaveConfig(g.cfg, g.findQuery);
    SavePlacement();
    SaveReadingPosition();
}

// Where to create the window: the saved normal rect (workspace → screen coordinates), shifted diagonally while another
// FastMD window already sits exactly there (several documents opened at once cascade instead of stacking).
// Returns false when there is no usable saved placement (first run, or its monitor is gone).
static bool RestoredRect(RECT* out) {
    if (!g_haveSaved || g_sizeFromArgs) return false;
    RECT r = g_saved.normal;
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
    if (!mon) return false;
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(mon, &mi)) return false;
    OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);  // workspace → screen
    int step = MulDiv(28, (int)g_saved.dpi, 96);
    for (int k = 0; k < 12; k++) {
        bool taken = false;
        for (HWND h = FindWindowExW(nullptr, nullptr, kClass, nullptr); h && !taken; h = FindWindowExW(nullptr, h, kClass, nullptr)) {
            RECT o;
            taken = GetWindowRect(h, &o) && o.left == r.left && o.top == r.top;
        }
        if (!taken) break;
        OffsetRect(&r, step, step);
        if (r.right > mi.rcWork.right || r.bottom > mi.rcWork.bottom) {  // wrapped past the work area: back to its corner
            OffsetRect(&r, mi.rcWork.left - r.left + step * (k % 4), mi.rcWork.top - r.top + step * (k % 4));
        }
    }
    *out = r;
    return true;
}

// ------------------------------------------------------------------------------------------------ theme / settings
static void ApplyWindowChrome(HWND h) {
    BOOL dark = PaletteIsDark();
    DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    int backdrop = 2;  // DWMSBT_MAINWINDOW: Mica in the caption (the document keeps a solid background)
    DwmSetWindowAttribute(h, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdrop, sizeof(backdrop));
}

void ApplyTheme() {
    // Light↔Ele and Dark↔Nor keep the same dark flag: compare the effective theme, not just the flag.
    static uint8_t s_applied = 255;
    uint8_t effective = g.cfg.theme == TM_SYSTEM ? (SystemPrefersDark() ? TM_DARK : TM_LIGHT) : (uint8_t)g.cfg.theme;
    if (effective == s_applied && PaletteIsHighContrast() == SystemHighContrast() && !SystemHighContrast()) return;
    s_applied = effective;
    SetTheme(g.cfg.theme);
    ForceFullRedraw();  // cached frames are keyed by the dark flag alone; Light↔Ele / Dark↔Nor keep that flag
    if (g.hwnd) {
        ApplyWindowChrome(g.hwnd);
        // (the brush it replaces goes: one GDI object leaked on every theme switch until Phase 4)
        HBRUSH old = (HBRUSH)SetClassLongPtrW(
            g.hwnd, GCLP_HBRBACKGROUND, (LONG_PTR)CreateSolidBrush(RGB(g_pal[P_BG] >> 16, (g_pal[P_BG] >> 8) & 255, g_pal[P_BG] & 255)));
        if (old) DeleteObject(old);
    }
    FindRelayoutInput();
    SettingsRefresh();
    EditPaletteChanged();
    // a <picture> chose its source by the old theme: read the document again to pick the other one - or, in edit mode,
    // parse the source again (the file on disk may be behind the edits)
    if (g.doc.themed && !g.path.empty() && g.ready && !g.firstFrame) {
        if (g.editing) EditThemeChanged();
        else ReloadDocument();
    }
    Invalidate();
}

static UiLang ResolveLanguage() {
    if (g.cfg.language == LANG_RU) return UL_RU;
    if (g.cfg.language == LANG_EN) return UL_EN;
    if (g.cfg.language == LANG_ZH) return UL_ZH;
    return SystemUiLanguage();
}

static void TypographyOptions(Typography& t) {
    t.fontSet = g.cfg.font;
    t.textScale = g.cfg.fontSize / 16.f;
    t.wrapCode = g.cfg.wrapCode;
}

// Only measure jobs follow the layout generation; image decoding and a big file's full parse keep running (they use
// the document generation). While the full parse is pending the prefix is not measured: OnFullDoc measures the whole.
void Relayout() {
    ClearLayoutCache();
    WithAnchor([] {
        UpdateColumns();
        InitGeometry();
        RecomputeY();
    });
    g.gen++;
    g.jobsPending = 0;
    if (!g.fullPending) StartMeasure();
    Invalidate();
}

static void RebuildTypography() {
    g.typo.Release();
    TypographyOptions(g.typo);
    g.typo.Init(g.dwf);
    for (auto& kv : g.numLayouts) SafeRelease(kv.second);
    g.numLayouts.clear();
    Relayout();
}

static void BroadcastSettings() {
    if (!g_msgSettings) g_msgSettings = RegisterWindowMessageW(L"FastMD.SettingsChanged");
    for (HWND h = FindWindowExW(nullptr, nullptr, kClass, nullptr); h; h = FindWindowExW(nullptr, h, kClass, nullptr))
        if (h != g.hwnd) PostMessageW(h, g_msgSettings, 0, 0);
}

void ApplySettings(uint32_t changed, bool persist) {
    if (changed & (SC_THEME | SC_TYPE | SC_LANGUAGE | SC_COLUMN)) PopoverClose();  // (edit mode's popover, §2.4)
    if (changed & SC_LANGUAGE) {
        SetUiLanguage(ResolveLanguage());
        // alert titles are baked into the parsed document: re-parse so they take the new language too
        if (!g.path.empty() && g.ready && !g.firstFrame) {
            if (g.editing) EditThemeChanged();
            else ReloadDocument();
        }
    }
    if (changed & SC_THEME) ApplyTheme();
    if (g.ready) {
        if (changed & SC_TYPE) RebuildTypography();
        else if (changed & SC_COLUMN) Relayout();
    }
    if (persist && !BenchActive()) {
        SaveConfig(g.cfg, g.findQuery);
        BroadcastSettings();
    }
    FindRelayoutInput();
    SettingsRefresh();
    Invalidate();
}

static void OnSettingsBroadcast() {  // another window changed the settings: take the shared ones (not zoom / outline)
    Config c = g.cfg;
    LoadConfig(c, nullptr);
    uint32_t changed = 0;  // redo only what changed: a theme click elsewhere must not re-lay out this document
    if (c.theme != g.cfg.theme) changed |= SC_THEME;
    if (c.font != g.cfg.font || c.fontSize != g.cfg.fontSize || c.wrapCode != g.cfg.wrapCode) changed |= SC_TYPE;
    if (c.column != g.cfg.column) changed |= SC_COLUMN;
    if (c.language != g.cfg.language) changed |= SC_LANGUAGE;
    if (c.smoothScroll != g.cfg.smoothScroll || c.editor != g.cfg.editor || c.remoteImages != g.cfg.remoteImages ||
        c.updateCheck != g.cfg.updateCheck || c.autosave != g.cfg.autosave)
        changed |= SC_OTHER;
    bool autosave = c.autosave != g.cfg.autosave;
    g.cfg.autosave = c.autosave;
    g.cfg.theme = c.theme;
    g.cfg.column = c.column;
    g.cfg.wrapCode = c.wrapCode;
    g.cfg.font = c.font;
    g.cfg.fontSize = c.fontSize;
    g.cfg.smoothScroll = c.smoothScroll;
    g.cfg.language = c.language;
    g.cfg.editor = c.editor;
    g.cfg.remoteImages = c.remoteImages;  // otherwise this window's SaveAll at close would put the old values back
    g.cfg.updateCheck = c.updateCheck;
    if (changed) ApplySettings(changed, false);
    if (autosave) EditAutosaveChanged();
}

// ------------------------------------------------------------------------------------------------ scrolling / zoom / column
void ScrollTo(float y, bool animate) {
    g.targetY = std::clamp(y, 0.f, MaxScroll());
    if (!animate || !g.cfg.smoothScroll) { g.scrollY = g.targetY; g.animating = false; Invalidate(); }
    else g.animating = true;
}

void UserScrollTo(float y, bool animate) {
    g.userMoved = true;
    g.restoreBlock = -1;
    ScrollTo(y, animate);
}

static void SetZoom(float z) {
    z = std::clamp(z, kZoomSteps[0], kZoomSteps[std::size(kZoomSteps) - 1]);
    if (std::fabs(z - g.cfg.zoom) < 0.001f) return;
    float from = g.cfg.zoom;
    g.cfg.zoom = z;
    g.canvas->SetScale(Scale());
    Relayout();
    EditZoomChanged(from);  // edit mode's bar and strip are sized in screen DIP: their canvas size follows
    FindRelayoutInput();
    ShowToast(std::to_wstring((int)std::lround(z * 100)) + L" %", 900);
}

static void ZoomStep(int dir) {
    float z = g.cfg.zoom;
    if (dir > 0) { for (float s : kZoomSteps) if (s > z + 0.001f) { SetZoom(s); return; } }
    else { for (int i = (int)std::size(kZoomSteps) - 1; i >= 0; i--) if (kZoomSteps[i] < z - 0.001f) { SetZoom(kZoomSteps[i]); return; } }
}

static void SetColumn(int preset, bool toast) {
    preset = std::clamp(preset, (int)COL_NARROW, (int)COL_FULL);
    static const StrId names[] = {S_COL_NARROW, S_COL_NORMAL, S_COL_WIDE, S_COL_FULL};
    if (toast) ShowToast(std::wstring(Tr(S_COLUMN_TOAST)) + Tr(names[preset]), 1000);
    if (preset == g.cfg.column) return;
    g.cfg.column = (uint8_t)preset;
    ApplySettings(SC_COLUMN, true);
}

// ------------------------------------------------------------------------------------------------ commands
static void CopySelection() {  // text, and the same with its formatting for Word / Outlook / the web
    if (SelectionText().empty()) return;
    CopySelectionRich();
    ShowToast(Tr(S_COPIED), 900);
}

static void CopySelectionMarkdown() {
    std::wstring md = SelectionMarkdown();
    if (md.empty()) return;
    CopyToClipboard(md);
    ShowToast(Tr(S_COPIED_MD), 900);
}

static int FirstVisibleImage() {  // automation: the image commands without a context menu target
    size_t n = g.doc.blocks.size();
    for (uint32_t i = FirstVisible(g.scrollY); i < n && g.Y[i] < g.scrollY + ViewH(); i++)
        if (g.doc.blocks[i].kind == BK_IMAGE) return (int)i;
    return -1;
}

void Command(UINT id, UINT arg) {
    if (EditCommand(id, arg)) return;  // edit mode's own, and what edit mode does differently (select all, F5, Ctrl+E)
    int li = g.ctxLink >= 0 ? g.ctxLink : g.focusLink;
    switch (id) {
    case CMD_COPY: CopySelection(); break;
    case CMD_COPY_MD: CopySelectionMarkdown(); break;
    case CMD_PRINT: PrintDocument(); break;
    case CMD_EXPORT_PDF: ExportPdf(); break;
    case CMD_UPDATE: UpdateInstall(true); break;
    case CMD_SELECT_ALL: SelectAll(); Invalidate(); break;
    case CMD_OPEN: OpenDialog(); break;
    case CMD_RELOAD: ReloadDocument(); ShowToast(Tr(S_RELOADED), 700); break;
    case CMD_EDIT: OpenInEditor(); break;
    case CMD_FOLDER: ShowInFolder(); break;
    case CMD_FIND: FindOpen(); break;
    case CMD_THEME_SYSTEM: case CMD_THEME_LIGHT: case CMD_THEME_DARK:
        g.cfg.theme = (ThemeMode)(id - CMD_THEME_SYSTEM);
        ApplySettings(SC_THEME, true);
        break;
    case CMD_ZOOM_IN: ZoomStep(1); break;
    case CMD_ZOOM_OUT: ZoomStep(-1); break;
    case CMD_ZOOM_RESET: SetZoom(1.f); break;
    case CMD_BACK: NavigateBack(); break;
    case CMD_FORWARD: NavigateForward(); break;
    case CMD_LINK_OPEN: OpenLink(li); break;
    case CMD_LINK_COPY:
        if (li >= 0 && (size_t)li < g.doc.links.size()) {
            CopyToClipboard(g.doc.links[li]);
            ShowToast(Tr(S_LINK_COPIED), 900);
        }
        break;
    case CMD_IMG_COPY: {
        int bi = g.ctxImage >= 0 ? g.ctxImage : FirstVisibleImage();
        if (bi >= 0 && CopyImageToClipboard((uint32_t)bi)) ShowToast(Tr(S_IMG_COPIED), 900);
        break;
    }
    case CMD_IMG_OPEN: {
        int bi = g.ctxImage >= 0 ? g.ctxImage : FirstVisibleImage();
        if (bi >= 0) OpenImageFile((uint32_t)bi);
        break;
    }
    case CMD_ASSOCIATE:
        if (RegisterAssociation(true)) ShowToast(Tr(S_ASSOC_OK), 5000);
        else ShowToast(Tr(S_ASSOC_FAIL), 3000);
        break;
    case CMD_TOC: if (TocAvailable()) { if (!g.tocOpen) SidebarSetTab(0); TocSetOpen(!g.tocOpen); } break;
    case CMD_COL_NARROW: case CMD_COL_NORMAL: case CMD_COL_WIDE: case CMD_COL_FULL: SetColumn(id - CMD_COL_NARROW, false); break;
    case CMD_COL_NARROWER: SetColumn(g.cfg.column - 1, true); break;
    case CMD_COL_WIDER: SetColumn(g.cfg.column + 1, true); break;
    case CMD_WRAP:
        g.cfg.wrapCode = !g.cfg.wrapCode;
        ApplySettings(SC_TYPE, true);
        ShowToast(Tr(g.cfg.wrapCode ? S_WRAP_ON : S_WRAP_OFF), 1000);
        break;
    case CMD_SETTINGS: SettingsOpen(); break;
    case CMD_LOAD_REMOTE: LoadRemoteImages(); break;
    case CMD_FIND_CASE: if (!g.findOpen) FindOpen(); FindToggleCase(); break;
    case CMD_FIND_WORD: if (!g.findOpen) FindOpen(); FindToggleWord(); break;
    case CMD_FIND_NEXT: FindStep(1); break;
    case CMD_FIND_PREV: FindStep(-1); break;
    case CMD_FIND_CLOSE: FindClose(); break;
    case CMD_LINK_NEXT: FocusLinkStep(1); break;
    case CMD_LINK_PREV: FocusLinkStep(-1); break;
    }
}

static void ContextMenu(int sx, int sy, bool keyboard) {
    if (g.editing) {  // edit mode has a menu of its own (§2.9)
        EditContextMenu(sx, sy, keyboard);
        return;
    }
    POINT cp{sx, sy};
    ScreenToClient(g.hwnd, &cp);
    float x = cp.x / Scale(), y = cp.y / Scale();
    g.ctxLink = keyboard ? g.focusLink : LinkAt(x, y);
    g.ctxImage = keyboard ? -1 : ImageAt(x, y);
    HMENU m = CreatePopupMenu(), theme = CreatePopupMenu(), zoom = CreatePopupMenu(), column = CreatePopupMenu();
    UINT hasDoc = g.path.empty() ? MF_GRAYED : 0;
    if (!g.path.empty() && !g.loadFailed) {  // edit mode, entered where the menu was opened (a key: at the caret)
        EditSetContextPoint(keyboard ? -1.f : x, keyboard ? -1.f : y);
        AppendMenuW(m, MF_STRING, CMD_EDIT_HERE, Tr(S_MENU_EDIT_HERE));
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    if (g.ctxLink >= 0) {
        AppendMenuW(m, MF_STRING, CMD_LINK_OPEN, Tr(S_LINK_OPEN));
        AppendMenuW(m, MF_STRING, CMD_LINK_COPY, Tr(S_LINK_COPY));
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    if (g.ctxImage >= 0) {
        const Image& im = g.doc.images[g.doc.blocks[g.ctxImage].aux];
        AppendMenuW(m, MF_STRING | (im.state == RS_OK ? 0 : MF_GRAYED), CMD_IMG_COPY, Tr(S_IMG_COPY));
        AppendMenuW(m, MF_STRING | (im.path.empty() ? MF_GRAYED : 0), CMD_IMG_OPEN, Tr(S_IMG_OPEN));
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING | (HasSelection() ? 0 : MF_GRAYED), CMD_COPY, Tr(S_MENU_COPY));
    AppendMenuW(m, MF_STRING | (HasSelection() ? 0 : MF_GRAYED), CMD_COPY_MD, Tr(S_MENU_COPY_MD));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_SELECT_ALL, Tr(S_MENU_SELECT_ALL));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_FIND, Tr(S_MENU_FIND));
    AppendMenuW(m, MF_STRING | (TocAvailable() ? 0 : MF_GRAYED) | (g.tocOpen ? MF_CHECKED : 0), CMD_TOC, Tr(S_MENU_TOC));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g.back.empty() ? MF_GRAYED : 0), CMD_BACK, Tr(S_MENU_BACK));
    AppendMenuW(m, MF_STRING | (g.fwd.empty() ? MF_GRAYED : 0), CMD_FORWARD, Tr(S_MENU_FORWARD));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_OPEN, Tr(S_MENU_OPEN));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_RELOAD, Tr(S_MENU_RELOAD));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_EDIT, Tr(S_MENU_EDIT));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_FOLDER, Tr(S_MENU_FOLDER));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_PRINT, Tr(S_MENU_PRINT));
    AppendMenuW(m, MF_STRING | hasDoc, CMD_EXPORT_PDF, Tr(S_MENU_PDF));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(theme, MF_STRING | (g.cfg.theme == TM_SYSTEM ? MF_CHECKED : 0), CMD_THEME_SYSTEM, Tr(S_THEME_SYSTEM));
    AppendMenuW(theme, MF_STRING | (g.cfg.theme == TM_LIGHT ? MF_CHECKED : 0), CMD_THEME_LIGHT, Tr(S_THEME_LIGHT));
    AppendMenuW(theme, MF_STRING | (g.cfg.theme == TM_DARK ? MF_CHECKED : 0), CMD_THEME_DARK, Tr(S_THEME_DARK));
    AppendMenuW(m, MF_POPUP, (UINT_PTR)theme, Tr(S_MENU_THEME));
    AppendMenuW(zoom, MF_STRING, CMD_ZOOM_IN, Tr(S_ZOOM_IN));
    AppendMenuW(zoom, MF_STRING, CMD_ZOOM_OUT, Tr(S_ZOOM_OUT));
    AppendMenuW(zoom, MF_STRING, CMD_ZOOM_RESET, Tr(S_ZOOM_RESET));
    wchar_t zl[64];
    swprintf_s(zl, Tr(S_MENU_ZOOM_FMT), (int)std::lround(g.cfg.zoom * 100));
    AppendMenuW(m, MF_POPUP, (UINT_PTR)zoom, zl);
    static const StrId cols[] = {S_COL_NARROW, S_COL_NORMAL, S_COL_WIDE, S_COL_FULL};
    for (int k = 0; k < 4; k++)
        AppendMenuW(column, MF_STRING | (g.cfg.column == k ? MF_CHECKED : 0), CMD_COL_NARROW + k, Tr(cols[k]));
    AppendMenuW(m, MF_POPUP, (UINT_PTR)column, Tr(S_MENU_COLUMN));
    AppendMenuW(m, MF_STRING | (g.cfg.wrapCode ? MF_CHECKED : 0), CMD_WRAP, Tr(S_MENU_WRAP));
    if (DocHasRemoteImages() && !RemoteImagesAllowed())  // the privacy setting says ask / never
        AppendMenuW(m, MF_STRING, CMD_LOAD_REMOTE, Tr(S_MENU_LOAD_REMOTE));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (UpdateAvailable()) AppendMenuW(m, MF_STRING, CMD_UPDATE, Tr(S_MENU_UPDATE));
    AppendMenuW(m, MF_STRING, CMD_SETTINGS, Tr(S_MENU_SETTINGS));
    AppendMenuW(m, MF_STRING, CMD_ASSOCIATE, Tr(S_MENU_ASSOCIATE));
    UINT id;
    {
        ModalScope modal;
        id = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, 0, g.hwnd, nullptr);
    }
    DestroyMenu(m);  // destroys the submenus too
    if (id) Command(id);
    g.ctxLink = g.ctxImage = -1;
}

// ------------------------------------------------------------------------------------------------ paint
static void WaitReady() {
    if (g.ready) return;
    if (g.docThread) {
        WaitForSingleObject(g.docThread, INFINITE);
        CloseHandle(g.docThread);
        g.docThread = nullptr;
    }
    // the doc thread laid out for a guessed size / DPI; fix it if the real window differs
    UINT wdpi = GetDpiForWindow(g.hwnd);
    RECT rc;
    GetClientRect(g.hwnd, &rc);
    if (rc.right != g.pxW || rc.bottom != g.pxH || (float)wdpi != g.dpi) {
        g.dpi = (float)wdpi;
        g.pxW = rc.right;
        g.pxH = rc.bottom;
        g.canvas->SetScale(Scale());
        g.canvas->Resize(g.pxW, g.pxH);
        g.offscreenValid = false;
        float tw = g.textW, ww = g.wideW;
        UpdateColumns();
        if (std::fabs(tw - g.textW) > 0.1f || std::fabs(ww - g.wideW) > 0.1f) {
            ClearLayoutCache();
            InitGeometry();
            RecomputeY();
        }
    }
    g.ready = true;
}

static void Present(HDC hdc) {
    if (!g.offscreenValid) Render();
    ScheduleImageScaling();  // a picture was drawn at a size we have no display-size copy of
    g.offscreenValid = false;
    HDC dst = hdc ? hdc : GetDC(g.hwnd);
    BitBlt(dst, 0, 0, g.pxW, g.pxH, g.canvas->DC(), 0, g.canvas->ViewportTop(), SRCCOPY);
    if (!hdc) ReleaseDC(g.hwnd, dst);
    if (g.editing) EditPresented();  // (a keystroke's cost ends here, §5.8)
}

static void ScrollTest() {  // steady-state cost of a scrolling frame, logged to %TEMP%\fastmd-scroll.txt
    for (DWORD start = GetTickCount(); GetTickCount() - start < 1200;) {  // let the background work settle first:
        MSG msg;                                                          // heights measured, images decoded and scaled
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        Sleep(1);
    }
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    std::vector<double> ms;
    for (int i = 0; i < g.cfg.scrollTest; i++) {
        g.scrollY += 13.f;
        if (g.scrollY > MaxScroll()) g.scrollY = 0;
        QueryPerformanceCounter(&t0);
        Present(nullptr);
        QueryPerformanceCounter(&t1);
        DwmFlush();
        ms.push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
    }
    std::sort(ms.begin(), ms.end());
    wchar_t p[MAX_PATH];
    GetTempPathW(MAX_PATH, p);
    wcscat_s(p, L"fastmd-scroll.txt");
    FILE* fo = nullptr;
    if (!_wfopen_s(&fo, p, L"ab") && fo && !ms.empty()) {
        fprintf(fo, "%dx%d px blocks=%u render+blit p50=%.2f p95=%.2f max=%.2f ms\n", g.pxW, g.pxH,
                (unsigned)g.doc.blocks.size(), ms[ms.size() / 2], ms[ms.size() * 95 / 100], ms.back());
        fclose(fo);
    }
    PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
}

// The language hotkey of Windows' settings (Ctrl+Shift or Alt+Shift) reaches a thread only through TSF, and
// ImmDisableIME(0) keeps TSF out of this thread: the hotkey did nothing over the page, and edit mode typed on in the
// same layout (Win+Space, the shell's own switcher, did work). A thread manager of our own brings the hotkey back
// even under ImmDisableIME (measured: ≈5 ms). It starts from a timer after the first frame, so start-up still pays
// nothing. No document is ever given to it: IME composition stays in the EDITs of the input thread (find, popups).
static bool g_tsf = false;  // Q_TSF
static void StartTextServices() {
    ITfThreadMgr* tm = nullptr;
    if (FAILED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_ITfThreadMgr, (void**)&tm))) return;
    TfClientId id;
    g_tsf = SUCCEEDED(tm->Activate(&id));
    if (!g_tsf) tm->Release();  // (an active one is kept for the life of the thread)
}

static void AfterFirstFrame() {
    g.firstFrame = false;
    Invalidate();  // the icon buttons (settings, outline, its close icon) were left out of the first frame
    // COM has to outlive the workers. The scaling threads CoInitialize around their WIC work and CoUninitialize when
    // they are done (loader.cpp; the picture worker keeps its apartment); with no other apartment in the process, the
    // last of those calls tears COM down for the whole process while SHAddToRecentDocs below is still inside urlmon
    // and Windows.Storage,
    // and the shell call goes on with state that has just been freed. So this thread takes an apartment before any
    // worker starts and never releases it; after the first frame, so start-up pays nothing.
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (g.cfg.noIme) SetTimer(g.hwnd, TIMER_TSF, USER_TIMER_MINIMUM, nullptr);  // (fires after the icons' paint)
    StartBackgroundWork();
    DragAcceptFiles(g.hwnd, TRUE);
    if (!g.path.empty()) SHAddToRecentDocs(SHARD_PATHW, g.path.c_str());
    if (!g_msgSettings) g_msgSettings = RegisterWindowMessageW(L"FastMD.SettingsChanged");
    if (!g_msgEditOwner) g_msgEditOwner = RegisterWindowMessageW(L"FastMD.EditOwner");
    LoadPositionsAsync();  // reading position of this document; marks it as recently opened
    CrashReportIfAny();    // the previous run left a minidump: offer the folder, once
    UpdateCheckAsync();    // once a day, one request, and only if it is switched on
    DebugFlush();
    if (g.cfg.scrollTest) ScrollTest();
}

static void OnPaint() {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(g.hwnd, &ps);
    BenchWindowShown();
    WaitReady();
    Present(hdc);
    EndPaint(g.hwnd, &ps);
    if (g.firstFrame) {
        Mark("first_present");
        char notes[96];
        sprintf_s(notes, "dwrite-gdi blocks=%u laid_out=%u", (unsigned)g.doc.blocks.size(), g.cachedCount);
        if (BenchContentPresented(notes)) {  // bench mode: t_content written, exit
            g.closing = true;
            PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
            return;
        }
        AfterFirstFrame();
    }
}

static void Frame() {  // animation frame outside WM_PAINT, paced by DWM
    Present(nullptr);
    ValidateRect(g.hwnd, nullptr);
    DwmFlush();
}

// ------------------------------------------------------------------------------------------------ mouse
static bool InScrollbar(float x) { return !g.path.empty() && g.docH > ViewH() + 1 && x >= ViewW() - 14; }
static float ThumbTop(float* th) {  // the track starts under edit mode's bar and a strip
    float top = ScrollTrackTop(), trackH = ViewH() - 2 - top;
    *th = std::max(32.f, trackH * ViewH() / g.docH);
    return top + (trackH - *th) * (MaxScroll() > 0 ? g.scrollY / MaxScroll() : 0);
}

// where a drag selection counts as having left the text at the top: the window's edge, or in edit mode the bottom of the
// bar and a strip (the text under them is hidden, and dragging there scrolls instead)
static float SelectTop() { return g.editing ? EditInset() + g.stripH : 0.f; }

static void UpdateSelectionTo(float x, float y) {
    if (g.sourceView && g.editing) {  // source view: extend by row/column
        SourceDrag(x, y);
        return;
    }
    if (g.editing) {  // edit mode's selection lives in the source
        EditMouseDrag(x, y);
        return;
    }
    uint32_t pos;
    if (HitTestDoc(x, y, &pos, nullptr) && pos != g.selFocus) {
        g.selFocus = pos;
        Invalidate();
    }
}

static const wchar_t* FindTip(int part) {
    switch (part) {
    case FP_CASE: return Tr(S_FIND_CASE_TIP);
    case FP_WORD: return Tr(S_FIND_WORD_TIP);
    case FP_PREV: return Tr(S_FIND_PREV_TIP);
    case FP_NEXT: return Tr(S_FIND_NEXT_TIP);
    case FP_CLOSE: return Tr(S_FIND_CLOSE_TIP);
    default: return L"";
    }
}

static void OnMouseMove(int mx, int my) {
    float x = mx / Scale(), y = my / Scale();
    if (g.dragTableBlock >= 0) {  // capture guarantees the matching button-up ends it
        int b = g.dragTableBlock;
        if (b >= 0 && (size_t)b < g.doc.blocks.size() && g.doc.blocks[b].kind == BK_TABLE &&
            g.doc.blocks[b].aux < g.doc.tables.size() &&
            g.tcolStartWidths.size() == g.doc.tables[g.doc.blocks[b].aux].cols &&
            g.dragTableCol < g.tcolStartWidths.size()) {
            const uint32_t cols = (uint32_t)g.tcolStartWidths.size();
            std::vector<float> w = g.tcolStartWidths;  // first move froze every column at its current width
            float wanted = g.dragTableStartW + (x - g.dragTableStartX);
            if (g.dragTableCol + 1 < cols) {
                // A line between two columns only trades width between those two neighbours. The table's total
                // width stays put; every other column is left alone. Text in the narrowed cell re-wraps in
                // LayoutTable (SetMaxWidth + the body format's emergency wrapping).
                float pair = w[g.dragTableCol] + w[g.dragTableCol + 1];
                float minW = std::min(24.f, std::max(1.f, pair * 0.5f - 1.f));
                w[g.dragTableCol] = std::clamp(wanted, minW, pair - minW);
                w[g.dragTableCol + 1] = pair - w[g.dragTableCol];
            } else {
                // The right border of the last column is the only handle that may widen the whole table.
                w[g.dragTableCol] = std::clamp(wanted, 24.f, 6000.f);
            }
            TableWidthSet(g, g.doc, g.doc.tables[g.doc.blocks[b].aux], w);
            TableWidthChanged();
            g.hoverTableBlock = b;
            g.hoverTableCol = g.dragTableCol;
        }
        return;
    }
    if (g.dragKind >= 0 && GetKeyState(VK_LBUTTON) < 0) {  // the press under the mouse starts moving: drag it out
        int dx = std::abs(mx - g.downX), dy = std::abs(my - g.downY);
        if (dx > GetSystemMetrics(SM_CXDRAG) || dy > GetSystemMetrics(SM_CYDRAG)) {
            int kind = g.dragKind, arg = g.dragArg;
            g.dragKind = -1;
            g.selecting = false;
            g.downOnLink = false;
            ReleaseCapture();
            KillTimer(g.hwnd, TIMER_AUTOSCROLL);
            StartDrag(kind, arg);
            return;
        }
    }
    if (g.draggingThumb) {
        float th;
        ThumbTop(&th);
        float top = ScrollTrackTop(), trackH = ViewH() - 2 - top - th;
        UserScrollTo(trackH > 0 ? (y - g.dragGrab - top) / trackH * MaxScroll() : 0, false);
        return;
    }
    if (g.dragHBlock >= 0) {
        float l, t, r, b, tl, tr, vx, vw, cw;
        if (HScrollBarRect(g.dragHBlock, &l, &t, &r, &b, &tl, &tr) && HScrollInfo(g.dragHBlock, &vx, &vw, &cw)) {
            float track = (r - l) - (tr - tl);
            HScrollSet(g.dragHBlock, track > 0 ? (x - g.dragHGrab - l) / track * (cw - vw) : 0.f);
        }
        return;
    }
    if (g.selecting) {
        float top = SelectTop();  // edit mode's bar and strip cover the text above this line
        bool outside = y < top || y > ViewH();
        float vx, vw, cw;
        int hb = (int)BlockOfPos(g.selFocus);
        if (!outside && HScrollInfo(hb, &vx, &vw, &cw)) outside = x < vx || x > vx + vw;
        if (outside) SetTimer(g.hwnd, TIMER_AUTOSCROLL, 16, nullptr);
        else KillTimer(g.hwnd, TIMER_AUTOSCROLL);
        UpdateSelectionTo(x, std::clamp(y, top, ViewH()));
        return;
    }
    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, g.hwnd, 0};
    TrackMouseEvent(&tme);
    // overlays first: find bar, the outline drawer (it lies over everything), a strip, edit mode's bar, the outline
    // panel, the outline button, the pencil, the settings button (EDIT-MODE.md §12.4)
    int fpart = FindPartAt(x, y);
    int tocItem = -1;
    bool drawer = fpart == FP_NONE && TocOverlayOpen() && TocHit(x, y, &tocItem);
    // edit mode's popup panel and popover lie over the strip, the link bubble over the text
    bool onPop = fpart == FP_NONE && !drawer && (PopupMouse(x, y, false) || PopoverMouse(x, y, false));
    bool onStrip = fpart == FP_NONE && !drawer && !onPop && StripMouse(x, y, false);
    onPop |= fpart == FP_NONE && !drawer && !onStrip && BubbleMouse(x, y, false);
    bool onBar = fpart == FP_NONE && !drawer && !onPop && !onStrip && BarMouse(x, y, false);
    if (!onBar) BarMouse(-1.f, -1.f, false);  // leaves the bar's hover
    if (onPop || onStrip || onBar) {
        std::wstring tip = onStrip ? StripTipAt(x, y) : std::wstring();  // a strip's text it had to cut short, whole
        if (g.hoverLink >= 0 || g.hoverTask >= 0 || g.hoverHeading >= 0 || g.hoverCode >= 0 || tip != g.tip) {
            g.hoverLink = g.hoverTask = g.hoverHeading = g.hoverCode = -1;
            g.tip = tip;
            Invalidate();
        }
        return;
    }
    bool inToc = drawer || (fpart == FP_NONE && TocHit(x, y, &tocItem));
    bool tocBtn = fpart == FP_NONE && !inToc && TocButtonHit(x, y);
    bool pencil = fpart == FP_NONE && !inToc && !tocBtn && PencilMouse(x, y, false);
    bool gear = fpart == FP_NONE && !inToc && !tocBtn && !pencil && SettingsButtonHit(x, y);
    bool overlay = fpart != FP_NONE || inToc || tocBtn || gear || pencil;
    int home = g.path.empty() ? HomeItemAt(x, y) : -1;
    bool hot = !overlay && InScrollbar(x);
    bool onHBar = false, onBtn = false;
    int hblock = (overlay || hot) ? -1 : HScrollBlockAt(x, y, &onHBar);
    int link = (overlay || hot) ? -1 : LinkAt(x, y);
    int code = (overlay || hot) ? -1 : CodeBlockAt(x, y, &onBtn);
    int task = (overlay || hot) ? -1 : TaskAt(x, y);
    bool onAnchor = false;
    int heading = (overlay || hot || link >= 0 || task >= 0) ? -1 : HeadingAt(x, y, &onAnchor);
    bool onSummary = !overlay && !hot && link < 0 && SummaryAt(x, y) >= 0;
    int tcolBlock = -1;
    uint32_t tcolCol = 0;
    if (g.editing && !g.sourceView && !overlay && !hot && !onHBar && link < 0 && code < 0 && task < 0 &&
        heading < 0 && !onSummary)
        tcolBlock = TableDividerAt(x, y, &tcolCol);
    std::wstring tip = tocBtn ? std::wstring(Tr(S_TOC_BUTTON_TIP))
                     : pencil ? std::wstring(Tr(S_ED_PENCIL_TIP))
                     : gear   ? (UpdateAvailable() ? Tr(S_SETTINGS_BUTTON_UPDATE_TIP) + UpdateVersion()
                                                   : std::wstring(Tr(S_SETTINGS_BUTTON_TIP)))
                              : std::wstring(FindTip(fpart));
    if (fpart != g.findHot || tocItem != g.tocHover || tocBtn != g.tocBtnHot || gear != g.settingsBtnHot ||
        hot != g.hotScroll || link != g.hoverLink || code != g.hoverCode || onBtn != g.hoverCopyBtn ||
        hblock != g.hoverHBlock || onHBar != g.hotHBar || home != g.recentHover || heading != g.hoverHeading ||
        task != g.hoverTask || tcolBlock != g.hoverTableBlock || tcolCol != g.hoverTableCol || tip != g.tip) {
        g.hoverHeading = heading;
        g.hoverTask = task;
        g.findHot = fpart;
        g.tocHover = tocItem;
        g.tocBtnHot = tocBtn;
        g.settingsBtnHot = gear;
        g.hotScroll = hot;
        g.hoverLink = link;
        g.hoverCode = code;
        g.hoverCopyBtn = onBtn;
        g.hoverHBlock = hblock;
        g.hotHBar = onHBar;
        g.recentHover = home;
        g.hoverTableBlock = tcolBlock;
        g.hoverTableCol = tcolCol;
        g.tip = tip;
        Invalidate();
    }
    LPCWSTR cur = IDC_ARROW;
    bool linkHand = link >= 0 && (!g.editing || GetKeyState(VK_CONTROL) < 0);  // edit mode: a click edits the link text
    if (linkHand || onBtn || tocBtn || gear || pencil || onAnchor || onSummary || task >= 0 || tocItem >= 0 ||
        tocItem <= -2 || home >= 0 || (fpart != FP_NONE && fpart != FP_BAR && fpart != FP_FIELD && fpart != FP_COUNT))
        cur = IDC_HAND;
    else if (fpart == FP_FIELD) cur = IDC_IBEAM;
    else if (tcolBlock >= 0 || g.dragTableBlock >= 0) cur = IDC_SIZEWE;
    else if (g.editing && !overlay && !hot && !onHBar) {  // the whole document column takes text; objects are clicked
        cur = x >= DocLeft() && ImageAt(x, y) < 0 ? IDC_IBEAM : IDC_ARROW;
    } else if (!overlay && !hot && !onHBar && !g.path.empty()) {
        uint32_t pos;
        bool inside = false;
        if (HitTestDoc(x, y, &pos, &inside) && inside) cur = IDC_IBEAM;
    }
    SetCursor(LoadCursorW(nullptr, cur));
}

static void OnLButtonDown(int mx, int my, WPARAM keys) {
    float x = mx / Scale(), y = my / Scale();
    g.downX = mx;
    g.downY = my;
    g.dragKind = -1;  // set below if this press could drag something out of the window
    g.downTask = -1;  // a press whose button-up never came (capture lost) must not tick a box later
    int fpart = FindPartAt(x, y);
    if (fpart != FP_NONE) { FindClick(fpart); return; }
    int item;
    if (TocOverlayOpen() && TocHit(x, y, &item)) { TocClick(item); return; }  // the drawer lies over the bar
    if (PopupMouse(x, y, true)) return;    // edit mode's popup panel (a click beside it keeps a source popup's text)
    if (PopoverMouse(x, y, true)) return;  // edit mode's popover: a row runs; a click outside closes it
    if (StripMouse(x, y, true)) return;  // a strip's button, or the strip itself over the document
    if (BubbleMouse(x, y, true)) return;  // the link bubble's buttons
    if (BarMouse(x, y, true)) return;    // edit mode's toolbar
    if (TocHit(x, y, &item)) { TocClick(item); return; }
    if (TocButtonHit(x, y)) { SidebarSetTab(0); TocSetOpen(true); return; }
    if (PencilMouse(x, y, true)) return;  // into edit mode
    if (SettingsButtonHit(x, y)) { SettingsOpen(); return; }
    if (TocOverlayOpen()) { TocSetOpen(false); return; }  // a click beside the drawer closes it
    if (g.path.empty()) {
        int k = HomeItemAt(x, y);
        if (k >= 0) HomeOpen(k);
        return;
    }
    SetCapture(g.hwnd);
    if (FindInputFocused()) SetFocus(g.hwnd);  // the document takes the keyboard back (Ctrl+C copies its selection)
    if (g.focusLink >= 0) { g.focusLink = -1; Invalidate(); }
    // Source view: place the plain-text caret by row/column and start a selection drag.
    if (g.sourceView && g.editing) {
        SourceClick(x, y, (keys & MK_SHIFT) != 0);
        g.selecting = true;
        g.downOnLink = false;
        return;
    }
    // Edit mode's table column divider: grab it before the text/caret path. The press already has capture.
    if (g.editing && !g.sourceView) {
        uint32_t tcol = 0;
        int tb = TableDividerAt(x, y, &tcol);
        if (tb >= 0 && (size_t)tb < g.cache.size() && g.cache[tb] && g.cache[tb]->table &&
            g.doc.blocks[tb].aux < g.doc.tables.size()) {
            const Table& t = g.doc.tables[g.doc.blocks[tb].aux];
            g.dragTableBlock = tb;
            g.dragTableCol = tcol;
            g.dragTableStartX = x;
            g.tcolStartWidths = g.cache[tb]->table->colW;  // freeze all columns from what is on screen now
            if (g.tcolStartWidths.size() != t.cols || tcol >= t.cols) {
                g.dragTableBlock = -1;
                g.tcolStartWidths.clear();
            } else {
                g.dragTableStartW = g.tcolStartWidths[tcol];
                g.tcolBlockKey = TableWidthFullKey(g, g.doc, t);
                g.selecting = false;
                g.downOnLink = false;
                Invalidate();
                return;
            }
        }
    }
    if (InScrollbar(x)) {
        float th, tt = ThumbTop(&th);
        if (y >= tt && y < tt + th) { g.draggingThumb = true; g.dragGrab = y - tt; }
        else UserScrollTo(g.targetY + (y < tt ? -1 : 1) * (ViewH() - 48), true);
        g.userMoved = true;
        Invalidate();
        return;
    }
    bool onHBar = false;
    int hb = HScrollBlockAt(x, y, &onHBar);
    if (hb >= 0 && onHBar) {
        float l, t, r, b, tl, tr, vx, vw, cw;
        if (HScrollBarRect(hb, &l, &t, &r, &b, &tl, &tr) && HScrollInfo(hb, &vx, &vw, &cw)) {
            if (x >= tl && x <= tr) { g.dragHBlock = hb; g.dragHGrab = x - tl; }
            else HScrollSet(hb, HScrollOf(hb) + (x < tl ? -1.f : 1.f) * vw * 0.8f);
        }
        Invalidate();
        return;
    }
    bool onBtn = false;
    int code = CodeBlockAt(x, y, &onBtn);
    if (onBtn && code >= 0) {
        CopyToClipboard(BlockPlainText((uint32_t)code));
        ShowToast(Tr(S_CODE_COPIED), 900);
        return;
    }
    int task = TaskAt(x, y);  // a task box works like a button: it is ticked when the button comes up on it
    if (task >= 0) {
        g.downTask = task;
        return;
    }
    int summary = SummaryAt(x, y);  // <details>: the summary line folds it open or shut
    if (summary >= 0) {
        ToggleDetails((uint32_t)summary);
        EditDetailsToggled((uint32_t)summary);  // (edit mode: the caret leaves what was folded away)
        return;
    }
    bool onAnchor = false;  // the link icon beside a heading: its own address, copied and jumped to
    int heading = HeadingAt(x, y, &onAnchor);
    if (onAnchor && heading >= 0) {
        std::wstring slug = SlugOfBlock((uint32_t)heading);
        if (!slug.empty()) {
            CopyToClipboard(FileNameOf(g.path) + L"#" + slug);
            ScrollToBlock((uint32_t)heading, true);
            ShowToast(Tr(S_LINK_COPIED), 900);
            g.lastClickTime = 0;  // the view moved: the next press starts a click of its own, never a double click
            return;
        }
    }
    // in edit mode a click on a link puts the caret in its text; Ctrl+click opens it (Ctrl from the message, T5)
    g.downOnLink = LinkAt(x, y) >= 0 && EditOpenLinkOnClick(keys);
    DWORD now = GetMessageTime();
    bool isNear = std::abs(mx - g.lastClickPt.x) <= GetSystemMetrics(SM_CXDOUBLECLK) &&
                  std::abs(my - g.lastClickPt.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
    g.clickCount = (isNear && now - g.lastClickTime <= GetDoubleClickTime()) ? g.clickCount % 3 + 1 : 1;
    g.lastClickTime = now;
    g.lastClickPt = POINT{mx, my};
    if (g.editing) {
        // a third press right after the double click that entered was a triple click: reading mode's paragraph
        if (!EditTripleClickCancels(x, y) && !g.downOnLink) EditMouseDown(x, y, keys, g.clickCount);
        Invalidate();
        return;
    }
    uint32_t pos;
    if (!HitTestDoc(x, y, &pos, nullptr)) return;
    // a double click enters edit mode at its second press (§2.1) - not on a link, whose first click opened it
    if (g.clickCount == 2 && !(keys & MK_SHIFT) && LinkAt(x, y) < 0 && EditEnter(ENTER_POINT, x, y)) {
        g.selecting = false;
        g.downOnLink = false;
        Invalidate();
        return;
    }
    g.caretOn = false;  // the mouse takes the selection over: no caret until the keyboard asks for one again
    g.caretWantX = -1.f;
    // What this press could drag out of the window if it starts moving (plan 3.5): a link, a picture, or the
    // selection it landed inside. Until it moves, nothing happens - and inside a selection the selection stays,
    // because a click that does not move collapses it only on the way up.
    g.dragPos = pos;
    int img = ImageAt(x, y);
    if (g.clickCount == 1 && g.downOnLink) { g.dragKind = DRAG_LINK; g.dragArg = LinkAt(x, y); }
    else if (img >= 0) { g.dragKind = DRAG_IMAGE; g.dragArg = img; }
    if (g.clickCount == 2) SelectWordAt(pos);
    else if (g.clickCount == 3) SelectBlockAt(pos);
    else if (g.dragKind == -1 && !(keys & MK_SHIFT) && PosInSelection(pos)) {
        g.dragKind = DRAG_TEXT;
    } else {
        if (!(keys & MK_SHIFT)) g.selAnchor = pos;
        g.selFocus = pos;
        g.selecting = !g.downOnLink || (keys & MK_SHIFT);
    }
    Invalidate();
}

static void OnLButtonUp(int mx, int my) {
    ReleaseCapture();
    KillTimer(g.hwnd, TIMER_AUTOSCROLL);
    if (g.draggingThumb) { g.draggingThumb = false; Invalidate(); return; }
    if (g.dragHBlock >= 0) { g.dragHBlock = -1; Invalidate(); return; }
    if (g.dragTableBlock >= 0) { g.dragTableBlock = -1; g.tcolStartWidths.clear(); Invalidate(); return; }
    if (g.downTask >= 0) {  // pressed on a task box: released on the same box ticks it, anywhere else lets it be
        int task = g.downTask;
        g.downTask = -1;
        if (TaskAt(mx / Scale(), my / Scale()) == task) {
            if (g.editing) EditTaskClick((uint32_t)task);  // an undoable splice, saved by autosave (§8.10)
            else ToggleTask((uint32_t)task);
        }
        return;
    }
    g.selecting = false;
    int dx = mx - g.downX, dy = my - g.downY;
    if (g.dragKind == DRAG_TEXT) {  // a press inside a selection that never moved was a click after all
        g.selAnchor = g.selFocus = g.dragPos;
        if (g.editing) {
            EditMouseDown(mx / Scale(), my / Scale(), 0, 1);
            g.selecting = false;
        }
    }
    g.dragKind = -1;
    if (g.downOnLink && dx * dx + dy * dy < 16 && g.clickCount == 1) {
        int li = LinkAt(mx / Scale(), my / Scale());
        g.selAnchor = g.selFocus;  // a click is not a selection
        g.downOnLink = false;
        if (li >= 0) {
            OpenLink(li);
            // It went somewhere - another document, or a jump in this one: a second press right after is a click on
            // what is there now, never the double click that enters edit mode where the link was (§2.1)
            g.lastClickTime = 0;
            g.clickCount = 0;
        }
        Invalidate();
        return;
    }
    g.downOnLink = false;
    Invalidate();
}

static float WheelStep() {
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    return lines == WHEEL_PAGESCROLL ? ViewH() - 56 : 38.f * std::max(1u, lines);
}

static void OnWheel(int delta, WORD keys, int sx, int sy, bool horizontal) {
    POINT p{sx, sy};
    ScreenToClient(g.hwnd, &p);
    float x = p.x / Scale(), y = p.y / Scale(), notches = (float)delta / WHEEL_DELTA;
    PopoverClose();  // the wheel closes edit mode's popover (§2.4)
    EditPopupDismiss();
    if (!horizontal && (keys & MK_CONTROL)) { ZoomStep(delta > 0 ? 1 : -1); return; }
    int item;
    if (!horizontal && TocHit(x, y, &item)) { TocWheel(-notches * 84.f); return; }
    if (horizontal || (keys & MK_SHIFT)) {
        bool bar;
        int hb = HScrollBlockAt(x, y, &bar);
        if (hb >= 0) {
            HScrollSet((uint32_t)hb, HScrollOf((uint32_t)hb) + (horizontal ? notches : -notches) * WheelStep());
            return;
        }
        if (horizontal) return;
    }
    if (g.path.empty()) return;
    UserScrollTo(g.targetY - notches * WheelStep(), true);
}

// ------------------------------------------------------------------------------------------------ keyboard
bool KeyCommand(WPARAM vk, bool ctrl, bool shift, bool alt) {
    float vh = ViewH();
    if (ctrl && alt) {
        if (vk == VK_LEFT) { Command(CMD_COL_NARROWER); return true; }
        if (vk == VK_RIGHT) { Command(CMD_COL_WIDER); return true; }
        return false;
    }
    if (alt) {
        if (vk == VK_LEFT) { NavigateBack(); return true; }
        if (vk == VK_RIGHT) { NavigateForward(); return true; }
        return false;
    }
    if (ctrl) {
        switch (vk) {
        case 'C': case VK_INSERT:
            if (shift) CopySelectionMarkdown();
            else CopySelection();
            return true;
        case 'A': if (!g.findOpen) { SelectAll(); Invalidate(); } return true;
        case 'F': FindOpen(); return true;
        case 'O': Command(shift ? CMD_TOC : CMD_OPEN); return true;
        case 'E': OpenInEditor(); return true;
        case 'R': Command(CMD_RELOAD); return true;
        case 'P': Command(shift ? CMD_EXPORT_PDF : CMD_PRINT); return true;
        case 'W': PostMessageW(g.hwnd, WM_CLOSE, 0, 0); return true;
        case VK_OEM_PLUS: case VK_ADD: ZoomStep(1); return true;
        case VK_OEM_MINUS: case VK_SUBTRACT: ZoomStep(-1); return true;
        case '0': case VK_NUMPAD0: SetZoom(1.f); return true;
        case VK_OEM_COMMA: SettingsOpen(); return true;
        case VK_HOME: UserScrollTo(0, true); return true;
        case VK_END: UserScrollTo(MaxScroll(), true); return true;
        }
        return false;
    }
    if (g.path.empty()) return vk == VK_F5;
    switch (vk) {
    case VK_DOWN: UserScrollTo(g.targetY + 56, true); return true;
    case VK_UP: UserScrollTo(g.targetY - 56, true); return true;
    case VK_NEXT: UserScrollTo(g.targetY + vh - 56, true); return true;
    case VK_PRIOR: UserScrollTo(g.targetY - vh + 56, true); return true;
    case VK_SPACE: UserScrollTo(g.targetY + (shift ? -1 : 1) * (vh - 56), true); return true;
    case VK_HOME: UserScrollTo(0, true); return true;
    case VK_END: UserScrollTo(MaxScroll(), true); return true;
    case VK_F3:
        if (!g.findOpen) FindOpen();
        else FindStep(shift ? -1 : 1);
        return true;
    case VK_F5: Command(CMD_RELOAD); return true;
    }
    return false;
}

static bool OnKeyDown(WPARAM vk, bool ctrl, bool shift, bool alt) {
    if (g.path.empty() && !ctrl && !alt && HomeKey(vk)) return true;
    // Ctrl+\ opens the sidebar. Handle it before the source/edit key routers so a plain-text caret, an open popup
    // or edit mode can never swallow it. VK_OEM_102 covers layouts where the backslash key is not VK_OEM_5.
    if (ctrl && !alt && (vk == VK_OEM_5 || vk == VK_OEM_102)) {
        SidebarToggle();
        return true;
    }
    // Source view has a plain-text caret: route navigation/editing keys to it before WYSIWYG edit mode.
    if (g.sourceView && g.editing && SourceKey((unsigned)vk, ctrl, shift, alt)) return true;
    if (g.editing && EditKey((unsigned)vk, ctrl, shift, alt)) return true;  // edit mode first (EDIT-MODE.md §12.5)
    if (ctrl && !shift && !alt && vk == VK_OEM_2) {  // Ctrl+/ : toggle source view
        g.sourceView = !g.sourceView;
        // Keep the caret's place across the toggle instead of jumping to the top: reveal it in the
        // destination view's own coordinates (source = raw lines, md = rendered blocks).
        g.offscreenValid = false;
        // Source view edits the raw text through edit mode's engine, so enter edit mode on the way in.
        // If the full parse is still pending, EditEnter defers: retry on a timer until it is ready.
        if (g.sourceView && !g.editing && !g.path.empty()) {
            EditEnter(ENTER_CARET);
            if (!g.editing) SetTimer(g.hwnd, TIMER_SOURCE_ENTER, 60, nullptr);
        }
        if (g.sourceView && g.editing) {
            SourceSync();
            g.srcCaretOn = true;
        } else {
            g.srcCaretOn = false;
        }
        SourceToggleReveal(g.sourceView);  // keep the caret's place in the destination view
        ForceFullRedraw();
        Invalidate();
        return true;
    }
    if (!g.editing && shift && !alt && KeySelect((unsigned)vk, ctrl, shift)) return true;  // Shift+arrows select (3.3)
    if (!ctrl && !alt) {
        switch (vk) {
        case VK_ESCAPE:
            if (g.findOpen) FindClose();
            else if (TocOverlayOpen()) TocSetOpen(false);
            else if (g.focusLink >= 0) { g.focusLink = -1; Invalidate(); }
            else if (HasSelection() || g.caretOn) { g.selAnchor = g.selFocus; g.caretOn = false; Invalidate(); }
            else if (!EditEscGuard()) PostMessageW(g.hwnd, WM_CLOSE, 0, 0);  // not right after the Esc that left editing
            return true;
        case VK_F2:  // into edit mode at the caret (or the top of the view)
            if (!g.path.empty() && !shift) Command(CMD_EDIT_TOGGLE);
            return true;
        case VK_TAB:
            if (!g.path.empty()) FocusLinkStep(shift ? -1 : 1);
            return true;
        case VK_RETURN:
            if (g.focusLink >= 0) { OpenLink(g.focusLink); return true; }
            if (g.findOpen) { FindStep(shift ? -1 : 1); return true; }
            return false;
        case VK_BACK:
            if (!g.findOpen) NavigateBack();  // with the find bar open, Backspace edits the query (WM_CHAR)
            return true;
        case VK_SPACE:
            if (g.findOpen) return true;  // typed into the find box (WM_CHAR), must not page down
            break;
        }
    }
    return KeyCommand(vk, ctrl, shift, alt);
}

// ------------------------------------------------------------------------------------------------ automation queries
static LRESULT Query(WPARAM q, LPARAM lp) {
    float s = Scale();
    if (q == Q_CARET || q == Q_SEL_ANCHOR || q == Q_SEL_FOCUS || q == Q_MAP_SELFCHECK) EditSync();  // geometry: not stale
    size_t n = g.doc.blocks.size();
    LRESULT edit = 0;
    if (EditQuery((UINT)q, lp, &edit)) return edit;
    switch (q) {
    case Q_SCROLLY: return std::lround(g.scrollY);
    case Q_TARGETY: return std::lround(g.targetY);
    case Q_DOCH: return std::lround(g.docH);
    case Q_TOC_OPEN: return g.tocOpen;
    case Q_TOC_DOCKED: return TocDocked();
    case Q_TOC_COUNT: TocSync(); return (LRESULT)g.toc.size();
    case Q_TOC_CURRENT: return TocCurrent();
    case Q_TOC_ITEM_Y: return std::lround(TocItemY((int)lp) * s);
    case Q_HSCROLL_BLOCK:
        for (uint32_t i = 0; i < n; i++) {
            float vx, vw, cw;
            if (HScrollInfo(i, &vx, &vw, &cw)) return i;
        }
        return -1;
    case Q_HSCROLL_X: return (lp >= 0 && (size_t)lp < n) ? std::lround(HScrollOf((uint32_t)lp)) : -1;
    case Q_FOCUS_LINK: return g.focusLink;
    case Q_MATCHES: return (LRESULT)g.matches.size();
    case Q_CUR_MATCH: return g.curMatch;
    case Q_TEXT_LEFT: return std::lround(TextLeft() * s);
    case Q_TEXT_W: return std::lround(g.textW * s);
    case Q_RECENT_COUNT: return (LRESULT)g.recentShown.size();
    case Q_FIND_EDIT: return (LRESULT)FindEditHwnd();
    case Q_SETTINGS_HWND: return (LRESULT)SettingsHwnd();
    case Q_FIND_OPEN: return g.findOpen;
    case Q_SOURCE_VIEW: return g.sourceView;
    case Q_TABLE_COL_W: {
        uint32_t b = (uint32_t)lp >> 16, c = (uint32_t)lp & 0xFFFF;
        if (!g.editing || b >= g.cache.size() || !g.cache[b] || !g.cache[b]->table ||
            b >= g.doc.blocks.size() || g.doc.blocks[b].kind != BK_TABLE ||
            g.doc.blocks[b].aux >= g.doc.tables.size() || c >= g.doc.tables[g.doc.blocks[b].aux].cols)
            return -1;
        return std::lround(g.cache[b]->table->colW[c] * 100.f);
    }
    case Q_TABLE_DIVIDER: {
        uint32_t c = 0;
        int b = TableDividerAt(LOWORD(lp) / s, HIWORD(lp) / s, &c);
        return b < 0 ? -1 : (LRESULT)MAKELONG(b, c);
    }
    case Q_COLUMN: return g.cfg.column;
    case Q_FONT_SIZE: return g.cfg.fontSize;
    case Q_WRAP: return g.cfg.wrapCode;
    case Q_LANG: return UiLanguage();
    case Q_FIND_PART_X: {
        float l, t, r, b;
        FindPartRect((int)lp, &l, &t, &r, &b);
        return MAKELONG(std::lround((l + r) * 0.5f * s), std::lround((t + b) * 0.5f * s));
    }
    case Q_BLOCK_Y: return (lp >= 0 && (size_t)lp < n) ? std::lround((g.Y[lp] - g.scrollY) * s) : INT_MIN;
    case Q_RESTORED: return g.restored;
    case Q_THEME_DARK: return PaletteIsDark();
    case Q_SETTINGS_HIT: return SettingsHitCenter((int)lp);
    case Q_FONT_FAMILY_SITKA: return wcsncmp(g.typo.family[R_BODY], L"Sitka", 5) == 0;
    case Q_SETTINGS_BTN: {
        float l, t, r, b;
        if (!SettingsButtonRect(&l, &t, &r, &b)) return -1;
        return MAKELONG(std::lround((l + r) * 0.5f * s), std::lround((t + b) * 0.5f * s));
    }
    case Q_IMG_SCALED:
        for (const Image& im : g.doc.images)
            if (im.sc && !im.sc->px.empty()) return im.sc->w;
        return 0;
    case Q_FULL_REDRAW:
        ForceFullRedraw();
        Invalidate();
        return 1;
    case Q_SEL_ANCHOR: return g.selAnchor;
    case Q_SEL_FOCUS: return g.selFocus;
    case Q_MATH: {  // formulas and diagrams: how many there are, how many are drawn, how many could not be, and how
                    // many show a picture that is not their current source's (stale or failed, EDIT-MODE.md §13.2)
        LRESULT n = 0;
        for (const Image& im : g.doc.images) {
            if (!im.mathKind) continue;
            if (lp == 0 || (lp == 1 && im.state == RS_OK) || (lp == 2 && im.state == RS_FAILED) ||
                (lp == 3 && im.state == RS_OK && (im.renderFailed || im.pxFor != ImageRenderKey(im))))
                n++;
        }
        return n;
    }
    case Q_UPDATE:
        if (lp == 1) { UpdateFetchForTest(); return 1; }
        if (lp == 3) return UpdateGetStatus();
        if (lp == 4) { UpdateCheckNow(); return 1; }
        return lp == 2 ? UpdateFetched() : UpdateAvailable();
    case Q_DRAG: {  // 0xFFFF as the picture's block means "the one on screen", as the image menu items do
        int kind = (int)(lp >> 16), arg = (int)(lp & 0xFFFF);
        if (kind == DRAG_IMAGE && arg == 0xFFFF) arg = g.ctxImage >= 0 ? g.ctxImage : FirstVisibleImage();
        return (LRESULT)DragFormats(kind, arg);
    }
    case Q_CARET: {
        float cx, cy, ch;
        // Source view paints its caret from g.srcCaret, not the rendered selection focus.
        if (g.sourceView && g.editing) {
            if (!SourceRect(&cx, &cy, &ch)) return -1;
            return MAKELONG(std::lround(cx * s), std::lround((cy + ch * 0.5f) * s));
        }
        if (!g.caretOn || !CaretPoint(g.selFocus, &cx, &cy, &ch)) return -1;
        return MAKELONG(std::lround(cx * s), std::lround((cy + ch * 0.5f) * s));
    }
    case Q_TASK:
        if (lp < 0 || (size_t)lp >= g.doc.tasks.size()) return -1;
        return g.doc.blocks[g.doc.tasks[lp].block].marker == MK_TASK_DONE;
    case Q_TASK_BOX: {
        float l, t, r, b;
        if (lp < 0 || (size_t)lp >= g.doc.tasks.size() || !TaskBoxRect(g.doc.tasks[lp].block, &l, &t, &r, &b)) return -1;
        return MAKELONG(std::lround((l + r) * 0.5f * s), std::lround((t + b) * 0.5f * s));
    }
    case Q_DOC_SERIAL: return g.docSerial;
    case Q_TSF: return g_tsf;
    case Q_BLOCK_COUNT: return (LRESULT)n;
    case Q_RENDERS: return (LRESULT)g.rendersStarted.load();
    case Q_MAP_SELFCHECK: {  // edit mode's map (EDIT-MODE.md §4.5), on a map parse of the whole source made just for this
        if (g.path.empty() || g.loadFailed) return -1;  // (lp 1, the failures after swaps, is edit.cpp's)
        Doc m;
        m.baseDir = g.doc.baseDir;
        ParseOptions opt;
        opt.wantMap = true;
        ParseMarkdown(m, g.src.data(), g.src.size(), &opt);  // g.src is only read here, as the full parse does
        std::string why;
        if (MapSelfCheck(m, g.src, &why)) return 1;
        DebugLog("map self-check failed: %s", why.c_str());
        return 0;
    }
    }
    // the rest of edit mode's queries answer once their features exist (§13: ids first, behaviour later)
    if (q >= Q_EDIT_DIRTY && q <= Q_EDIT_COLLAPSE) return -1;
    return 0;
}

// IME: the document is a self-drawn window, so without this the candidate list sits at the client origin. Put it at
// the edit caret (CaretPoint is in client DIP; the IME wants client pixels). EditChar does the UTF-16 -> document
// conversion, including surrogate pairs, so the result string only needs to be handed to it one WCHAR at a time.
static void PositionImeWindow(HWND hwnd) {
    if (!g.editing) return;
    float x, y, h;
    if (g.sourceView) {
        if (!SourceRect(&x, &y, &h)) return;  // raw view: put the candidate list at the source caret
    } else if (!CaretPoint(g.selFocus, &x, &y, &h)) return;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    float sc = Scale();
    cf.ptCurrentPos.x = (int)std::lround(x * sc);
    cf.ptCurrentPos.y = (int)std::lround((y + h) * sc);
    ImmSetCompositionWindow(himc, &cf);
    ImmReleaseContext(hwnd, himc);
}

// ------------------------------------------------------------------------------------------------ window procedure
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_msgSettings && msg == g_msgSettings) {
        if (g.ready && !g.firstFrame) OnSettingsBroadcast();
        return 0;
    }
    if (g_msgEditOwner && msg == g_msgEditOwner) return EditOwnerMessage(wp, lp);  // another window asks (§10.11)
    switch (msg) {
    case WM_GETOBJECT: {  // a screen reader asking for the document (plan 6.1)
        LRESULT r = UiaHandleGetObject(wp, lp);
        if (r) return r;
        break;
    }
    case WM_ERASEBKGND:
        if (!g.ready) { BenchWindowShown(); return DefWindowProcW(hwnd, msg, wp, lp); }  // theme-coloured class brush
        return 1;
    case WM_PAINT: OnPaint(); return 0;
    case WM_SIZE: {
        int w = LOWORD(lp), h = HIWORD(lp);
        if (!g.ready || (w == g.pxW && h == g.pxH) || w == 0 || h == 0) return 0;
        g.pxW = w;
        g.pxH = h;
        PopoverClose();  // (edit mode's popover: anchored to a button that may have moved)
        EditPopupDismiss();
        g.canvas->Resize(w, h);
        g.offscreenValid = false;
        float tw = g.textW, ww = g.wideW;
        UpdateColumns();
        if (std::fabs(tw - g.textW) > 0.1f || std::fabs(ww - g.wideW) > 0.1f) Relayout();
        g.scrollY = std::clamp(g.scrollY, 0.f, MaxScroll());
        g.targetY = std::clamp(g.targetY, 0.f, MaxScroll());
        FindRelayoutInput();
        Invalidate();
        return 0;
    }
    case WM_DPICHANGED: {
        g.dpi = (float)HIWORD(wp);
        if (g.canvas) g.canvas->SetScale(Scale());
        RECT* r = (RECT*)lp;
        g.pxW = 0;  // force the WM_SIZE path (widths in DIP may change with rounding)
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_GETMINMAXINFO: ((MINMAXINFO*)lp)->ptMinTrackSize = POINT{360, 240}; return 0;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        if (!g.ready || g.firstFrame) return 0;
        OnWheel(GET_WHEEL_DELTA_WPARAM(wp), GET_KEYSTATE_WPARAM(wp), GET_X(lp), GET_Y(lp), msg == WM_MOUSEHWHEEL);
        return msg == WM_MOUSEHWHEEL ? TRUE : 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
        // edit mode: over a link the hand means "Ctrl+click opens it", so it comes and goes with Ctrl (§2.8)
        if (wp == VK_CONTROL && g.editing && g.hoverLink >= 0)
            SetCursor(LoadCursorW(nullptr, msg == WM_KEYDOWN ? IDC_HAND : IDC_IBEAM));
        if (msg == WM_KEYUP) break;
        if (!g.ready || g.firstFrame) return 0;
        if (OnKeyDown(wp, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0, GetKeyState(VK_MENU) < 0)) return 0;
        break;
    case WM_SYSKEYDOWN: {
        if (!g.ready || g.firstFrame) break;
        bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        if (g.findOpen && !ctrl && wp == 'C') { FindToggleCase(); return 0; }
        if (g.findOpen && !ctrl && wp == 'W') { FindToggleWord(); return 0; }
        if (KeyCommand(wp, ctrl, shift, true)) return 0;
        break;
    }
    case WM_SYSCHAR:
        if (g.findOpen && (towlower((wint_t)wp) == L'c' || towlower((wint_t)wp) == L'w')) return 0;  // no menu beep
        break;
    case WM_IME_SETCONTEXT:
        // Let DefWindowProcW create/show the composition window. Never dissociate the context here: that would kill
        // IME for the whole document window.
        break;
    case WM_IME_STARTCOMPOSITION:
        PositionImeWindow(hwnd);
        break;  // DefWindowProcW shows the candidate list at the position just set
    case WM_IME_COMPOSITION: {
        PositionImeWindow(hwnd);
        if (g.editing && (lp & GCS_RESULTSTR)) {
            HIMC himc = ImmGetContext(hwnd);
            if (himc) {
                LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
                if (bytes > 0) {
                    std::wstring s((size_t)bytes / sizeof(wchar_t), L'\0');
                    ImmGetCompositionStringW(himc, GCS_RESULTSTR, s.data(), (DWORD)bytes);
                    // In the raw source view the composed text must go through the same literal path as WM_CHAR;
                    // EditChar would apply WYSIWYG Markdown transforms to it.
                    for (wchar_t c : s) {
                        if (g.sourceView) SourceChar(c);
                        else EditChar(c);
                    }
                }
                ImmReleaseContext(hwnd, himc);
            }
            return 0;  // consumed: DefWindowProcW must not also send the same text as WM_CHAR
        }
        break;  // composition updates: DefWindowProcW keeps the candidate list in sync
    }
    case WM_CHAR:  // typing goes to the document whenever it has the keyboard, even with the find bar open (§12.5)
        if (g.path.empty()) HomeChar((wchar_t)wp);
        else if (FindInputFocused()) FindTypeChar((wchar_t)wp);
        else if (g.sourceView && g.editing) SourceChar((wchar_t)wp);
        else if (g.editing) EditChar((wchar_t)wp);
        else if (g.findOpen) FindTypeChar((wchar_t)wp);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) {
            g_findHadFocus = FindInputFocused();
            EditPopupDismiss();  // (deactivation closes a popover, §2.4)
        } else {
            // back from another program: a picture that could not be read is tried again if its file changed; a file
            // edit mode could not write to is looked at again
            if (g.ready && !g.firstFrame) {
                RetryChangedPictures();
                EditActivated();
            }
            if (g.findOpen && g_findHadFocus) { FindFocusInput(); return 0; }
        }
        break;
    case WM_SETFOCUS:  // the edit caret blinks only while the document has the keyboard
    case WM_KILLFOCUS:
        EditFocus(msg == WM_SETFOCUS);
        break;
    case WM_LBUTTONDOWN:
        if (!g.ready || g.firstFrame) return 0;
        OnLButtonDown(GET_X(lp), GET_Y(lp), wp);
        return 0;
    case WM_MOUSEMOVE:
        if (!g.ready || g.firstFrame) return 0;
        OnMouseMove(GET_X(lp), GET_Y(lp));
        return 0;
    case WM_MOUSELEAVE:
        // A posted WM_MOUSEMOVE is followed at once by a leave (the real cursor is elsewhere): under the test hooks
        // the hover stays until the next move, so a test can look at a hovered button and its tooltip.
        if (EditTestHooks()) return 0;
        BarMouseLeave();  // edit mode's bar, strip buttons and the pencil
        if (g.hotScroll || g.hoverLink >= 0 || g.hoverCode >= 0 || g.hoverHBlock >= 0 || g.findHot != -1 ||
            g.tocHover != -1 || g.tocBtnHot || g.settingsBtnHot || g.recentHover >= 0 || g.hoverHeading >= 0 ||
            g.hoverTask >= 0 || !g.tip.empty()) {
            g.hotScroll = g.tocBtnHot = g.settingsBtnHot = g.hotHBar = false;
            g.hoverLink = g.hoverCode = g.hoverHBlock = g.recentHover = g.hoverHeading = g.hoverTask = -1;
            g.findHot = g.tocHover = -1;
            g.hoverCopyBtn = false;
            g.tip.clear();
            Invalidate();
        }
        return 0;
    case WM_LBUTTONUP:
        if (!g.ready || g.firstFrame) return 0;
        OnLButtonUp(GET_X(lp), GET_Y(lp));
        return 0;
    case WM_XBUTTONUP:  // through the leave-document rules, like Alt+←/→ (T20)
        if (!g.ready || g.firstFrame) return TRUE;
        if (GET_XBUTTON_WPARAM(wp) == XBUTTON1) NavigateBack();
        else NavigateForward();
        return TRUE;
    case WM_CONTEXTMENU: {
        if (!g.ready || g.firstFrame) return 0;
        int sx = GET_X(lp), sy = GET_Y(lp);
        bool keyboard = sx == -1 && sy == -1;
        if (keyboard) { POINT p{20, 20}; ClientToScreen(hwnd, &p); sx = p.x; sy = p.y; }
        ContextMenu(sx, sy, keyboard);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && (HWND)wp == hwnd) return TRUE;  // set in WM_MOUSEMOVE (children: their own)
        break;
    case WM_DROPFILES: {  // edit mode: pictures go in where they were dropped (§2.8); a document is opened
        wchar_t file[MAX_PATH * 4];
        if (!EditDropFiles((HDROP)wp) && DragQueryFileW((HDROP)wp, 0, file, (UINT)std::size(file))) OpenDocument(file, true, 0, true);
        DragFinish((HDROP)wp);
        SetForegroundWindow(hwnd);
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_TOAST) { KillTimer(hwnd, TIMER_TOAST); Invalidate(); }
        else if (wp == TIMER_HBAR) { KillTimer(hwnd, TIMER_HBAR); Invalidate(); }
        else if (wp == TIMER_RELOAD) {  // never inside a modal loop: a reload would swap the model under it
            KillTimer(hwnd, TIMER_RELOAD);
            if (g.editModal > 0) SetTimer(hwnd, TIMER_RELOAD, 250, nullptr);
            else OnFileChanged();
        }
        else if (wp == TIMER_UPDATE) UpdateCheckAsync();  // hourly: asks GitHub only once a day has passed
        else if (wp == TIMER_TSF) { KillTimer(hwnd, TIMER_TSF); StartTextServices(); }
        else if (wp == TIMER_SOURCE_ENTER) {
            // The full parse was still running when Ctrl+/ asked for edit mode. Retry until it enters.
            if (!g.editing && g.fullPending) break;
            KillTimer(hwnd, TIMER_SOURCE_ENTER);
            if (g.sourceView && !g.editing) EditEnter(ENTER_CARET);
            if (g.sourceView && g.editing) { SourceSync(); g.srcCaretOn = true; SourceRevealCaret(); ForceFullRedraw(); Invalidate(); }
        }
        else if (wp >= TIMER_CARET && wp <= TIMER_EDIT_UI) EditTimer(wp);
        else if (wp == TIMER_AUTOSCROLL && g.selecting) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            float x = p.x / Scale(), y = p.y / Scale(), top = SelectTop();
            float d = y < top ? y - top : y > ViewH() ? y - ViewH() : 0;
            if (d != 0) ScrollTo(g.scrollY + std::clamp(d * 0.5f, -60.f, 60.f), false);
            uint32_t hb = BlockOfPos(g.selFocus);  // selecting inside a wide block: scroll it sideways
            float vx, vw, cw;
            if (HScrollInfo(hb, &vx, &vw, &cw)) {
                float dx = x < vx ? x - vx : x > vx + vw ? x - (vx + vw) : 0;
                if (dx != 0) HScrollSet(hb, HScrollOf(hb) + std::clamp(dx * 0.5f, -40.f, 40.f));
            }
            UpdateSelectionTo(x, std::clamp(y, top, ViewH()));
        }
        return 0;
    case WM_SETTINGCHANGE:
        // theme switched, or high contrast turned on or off (plan 6.2): the palette is rebuilt either way
        if ((lp && lstrcmpiW((LPCWSTR)lp, L"ImmersiveColorSet") == 0) || wp == SPI_SETHIGHCONTRAST) ApplyTheme();
        return 0;
    case WM_SYSCOLORCHANGE:
    case WM_THEMECHANGED:
        ApplyTheme();
        return 0;
    case WM_COMMAND:  // menu ids; also lets tests and automation drive the viewer (tests/ui_smoke.py)
        if (g.ready && !g.firstFrame) Command(LOWORD(wp), HIWORD(wp));
        return 0;
    case WM_APP_QUERY: return (g.ready && !g.firstFrame) ? Query(wp, lp) : 0;
    case WM_APP_MEASURED: OnMeasured((MeasureJob*)lp); return 0;
    case WM_APP_FULLDOC: if (!g.firstFrame) OnFullDoc(); return 0;
    case WM_APP_IMAGES:  // inside a modal loop the pictures wait: whoever opened it may be walking the pages
        if (g.editModal > 0) g_deferredImages.push_back((std::vector<RenderResult>*)lp);
        else OnImagesLoaded((std::vector<RenderResult>*)lp);
        return 0;
    case WM_APP_REPLAY:  // the last modal scope closed: what waited is put in place, in order
        if (g.editModal == 0) {
            std::vector<std::vector<RenderResult>*> q;
            q.swap(g_deferredImages);
            for (auto* batch : q) OnImagesLoaded(batch);
            EditReplay();  // a save's result, and a close that was asked for meanwhile
        }
        return 0;
    case WM_APP_SAVED:  // the save worker is done (inside a modal loop: later)
        if (!EditDeferred(msg, wp, lp)) EditOnSaved(wp);
        return 0;
    case WM_APP_EDITINPUT:  // a popup's field (the input thread): its text, a key, its focus (inside a modal loop: later)
        if (!EditDeferred(msg, wp, lp)) EditOnInput(wp, lp);
        return 0;
    case WM_APP_PREVIEW:  // the preview worker's picture of the formula or diagram a popup edits
        if (!EditDeferred(msg, wp, lp)) EditOnPreview((PreviewResult*)lp);
        return 0;
    case WM_APP_UPDATE: OnUpdateMessage(wp, lp); return 0;
    case WM_APP_SCALED: OnScaledImages((std::vector<ScaledImage>*)lp); return 0;
    case WM_APP_FILECHANGED: SetTimer(hwnd, TIMER_RELOAD, 120, nullptr); return 0;  // debounce editor save bursts
    case WM_APP_POSITIONS: OnPositionsLoaded((std::vector<PosEntry>*)lp); return 0;
    case WM_APP_FINDINPUT: if (g.ready) FindOnInput(wp, lp); return 0;
    case WM_COPYDATA: return EditCopyData((const COPYDATASTRUCT*)lp);  // FASTMD_TEST_HOOKS only
    case WM_APP_TESTKEY:  // FASTMD_TEST_HOOKS: a key with the modifiers it names, whatever the keyboard's state (T5)
        if (EditTestHooks() && g.ready && !g.firstFrame) OnKeyDown(wp, (lp & 1) != 0, (lp & 2) != 0, (lp & 4) != 0);
        return 0;
    case WM_CLOSE:
        if (g.ready && !g.firstFrame && !PrepareToClose()) return 0;  // unsaved edits the reader chose to stay with
        g.closing = true;
        if (HWND s = SettingsHwnd()) DestroyWindow(s);
        SaveAll();
        DestroyWindow(hwnd);
        return 0;
    case WM_QUERYENDSESSION:  // the journal first, then the save; no UI, and the session may end (§10.9)
        if (g.ready && !g.firstFrame) EditQueryEndSession();
        return TRUE;
    case WM_ENDSESSION:  // logoff / shutdown / restart: no WM_CLOSE is sent
        if (wp) {
            if (g.ready && !g.firstFrame) EditEndSession();
            SaveAll();
        }
        return 0;
    case WM_DESTROY:
        UiaShutdown();  // let go of the screen-reader provider before the window is gone
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------------------------------------ entry
static std::vector<std::wstring> SplitArgs(const wchar_t* cl) {  // CommandLineToArgvW without loading shell32
    std::vector<std::wstring> out;
    const wchar_t* p = cl;
    while (*p) {
        while (*p == L' ' || *p == L'\t') p++;
        if (!*p) break;
        std::wstring a;
        bool q = false;
        while (*p && (q || (*p != L' ' && *p != L'\t'))) {
            if (*p == L'\\') {
                size_t bs = 0;
                while (*p == L'\\') { bs++; p++; }
                if (*p == L'"') { a.append(bs / 2, L'\\'); if (bs % 2) { a.push_back(L'"'); p++; } }
                else a.append(bs, L'\\');
                continue;
            }
            if (*p == L'"') { q = !q; p++; continue; }
            a.push_back(*p++);
        }
        out.push_back(a);
    }
    return out;
}

// "150", "137.5": a number of the command line, by hand - _wtof and swscanf bring the CRT's whole scanf and
// floating-point parser into the exe (~25 KB)
static float ArgNumber(const wchar_t* s, const wchar_t** end) {
    float v = 0, scale = 0;
    for (; (*s >= L'0' && *s <= L'9') || (*s == L'.' && !scale); s++) {
        if (*s == L'.') scale = 1;
        else if (scale) v += (*s - L'0') * (scale *= 0.1f);
        else v = v * 10 + (*s - L'0');
    }
    if (end) *end = s;
    return v;
}

static int MessageLoop() {
    MSG msg;
    for (;;) {
        if (g.animating || g.barSliding) {  // a scroll glide, edit mode's bar sliding in or out: one frame per refresh
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) goto done;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if ((!g.animating && !g.barSliding) || g.closing) continue;
            if (g.barSliding) EditSlideStep();
            if (g.animating) {
                // the frame is drawn on whole device pixels (Render snaps the scroll), so a step below half a pixel
                // would land on the same row again and the glide would never end: from there go straight to the target
                float d = g.targetY - g.scrollY, px = 1.f / std::max(0.01f, Scale());
                if (std::fabs(d) < 2.f * px) { g.scrollY = g.targetY; g.animating = false; }
                else g.scrollY += d * 0.3f;
            }
            Frame();
        } else {
            BOOL r = GetMessageW(&msg, nullptr, 0, 0);
            if (r <= 0) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
done:
    g.closing = true;
    StopWatcher();
    ExitProcess(0);  // workers may still run (measure / images): no orderly teardown needed for a viewer
}

// The preview handler registers itself: the exe only loads the DLL beside it and calls the entry point. Everything
// it writes is under HKCU, so no administrator is involved (plan 5.2). Registering the .md association does this
// too, so the pane and the thumbnails come with the association rather than needing a separate step.
bool PreviewRegister(bool on) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    std::wstring dll(path, n);
    size_t slash = dll.find_last_of(L'\\');
    dll = (slash == std::wstring::npos ? L"" : dll.substr(0, slash + 1)) + L"fastmd-preview.dll";
    HMODULE h = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!h) return false;
    auto fn = (HRESULT(__stdcall*)())GetProcAddress(h, on ? "DllRegisterServer" : "DllUnregisterServer");
    HRESULT hr = fn ? fn() : E_FAIL;
    FreeLibrary(h);
    return SUCCEEDED(hr);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    BenchInit();
    CrashHandlerInstall();  // one call, no library behind it: a crash leaves a minidump instead of silence
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g.inst = inst;

    std::wstring path;
    auto args = SplitArgs(GetCommandLineW());
    bool bench = BenchActive();
    if (!bench) {
        LoadConfig(g.cfg, &g.findQuery);
        LoadPlacement();
    }
    SetUiLanguage(ResolveLanguage());
    for (size_t i = 1; i < args.size(); i++) {
        const std::wstring& a = args[i];
        if (a == L"--register") return RegisterAssociation(true) ? 0 : 1;
        if (a == L"--register-preview" || a == L"--unregister-preview")  // Explorer's preview pane (plan 5.2)
            return PreviewRegister(a == L"--register-preview") ? 0 : 1;
        if (a == L"--register-quiet") return RegisterAssociation(false) ? 0 : 1;  // the installer, without dialogs
        if (a == L"--unregister") { UnregisterAssociation(); return 0; }
        if (a.rfind(L"--id=", 0) == 0) wcsncpy_s(g.cfg.id, a.c_str() + 5, _TRUNCATE);
        else if (a == L"--light") g.cfg.theme = TM_LIGHT;
        else if (a == L"--dark") g.cfg.theme = TM_DARK;
        else if (a == L"--ime") g.cfg.noIme = false;     // kept: idempotent (IME is on by default now)
        else if (a == L"--no-ime") g.cfg.noIme = true;   // read-only speed: disable IME on the UI thread
        else if (a == L"--anim") g.cfg.noAnim = false;
        else if (a.rfind(L"--zoom=", 0) == 0) g.cfg.zoom = std::clamp(ArgNumber(a.c_str() + 7, nullptr) / 100.f, 0.5f, 3.f);
        else if (a.rfind(L"--size=", 0) == 0) {
            const wchar_t* p = a.c_str() + 7;
            float w = ArgNumber(p, &p), h = *p == L'x' ? ArgNumber(p + 1, nullptr) : 0.f;
            if (w > 0 && h > 0) { g.cfg.sizeW = (int)w; g.cfg.sizeH = (int)h; }
            g_sizeFromArgs = true;
        }
        else if (a.rfind(L"--scroll-test=", 0) == 0) g.cfg.scrollTest = _wtoi(a.c_str() + 14);
        else if (a.rfind(L"--", 0) != 0) path = a;
    }
    if (bench) { g.cfg.sizeW = 1000; g.cfg.sizeH = 800; }  // PROTOCOL.md §5: 1000×800 DIP
    SetTheme(g.cfg.theme);
    TypographyOptions(g.typo);

    // geometry guess (the doc thread lays out for it before the window exists): the last closed window's client size
    bool restore = g_haveSaved && !g_sizeFromArgs && !bench;
    if (restore) {
        g.dpi = (float)g_saved.dpi;
        g.pxW = g_saved.clientW;
        g.pxH = g_saved.clientH;
    } else {
        g.dpi = (float)GetDpiForSystem();
        g.pxW = MulDiv(g.cfg.sizeW, (int)g.dpi, 96);
        g.pxH = MulDiv(g.cfg.sizeH, (int)g.dpi, 96);
    }
    g.tocOpen = g.cfg.tocOpen && TocWideEnough();  // the outline re-opens docked only (never as a drawer over the text)
    if (!path.empty()) {
        wchar_t full[MAX_PATH * 4];
        g.path = GetFullPathNameW(path.c_str(), MAX_PATH * 4, full, nullptr) ? full : path;
    }
    g.docThread = CreateThread(nullptr, 0, StartupDocThread, nullptr, 0, nullptr);

    if (g.cfg.noIme) ImmDisableIME(0);  // UI thread only: the find box runs on its own thread with IME
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    uint32_t bg = g_pal[P_BG];
    wc.hbrBackground = CreateSolidBrush(RGB(bg >> 16, (bg >> 8) & 255, bg & 255));
    wc.lpszClassName = kClass;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);

    // position / size: the last closed window's placement (cascaded if another FastMD window sits there), created
    // directly at its final rect — no extra move/resize before the first frame
    RECT wr;
    bool placed = restore && RestoredRect(&wr);
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w, h;
    if (placed) {
        x = wr.left;
        y = wr.top;
        w = wr.right - wr.left;
        h = wr.bottom - wr.top;
    } else {
        UINT sdpi = GetDpiForSystem();
        int cw = restore ? MulDiv(g_saved.clientW, (int)sdpi, (int)g_saved.dpi) : MulDiv(g.cfg.sizeW, (int)sdpi, 96);
        int ch = restore ? MulDiv(g_saved.clientH, (int)sdpi, (int)g_saved.dpi) : MulDiv(g.cfg.sizeH, (int)sdpi, 96);
        RECT r{0, 0, cw, ch};
        AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, sdpi);
        w = r.right - r.left;
        h = r.bottom - r.top;
    }
    std::wstring title = WindowTitle();
    g.hwnd = CreateWindowExW(0, kClass, title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr, nullptr,
                             inst, nullptr);
    Mark("window_created");
    if (g.cfg.noAnim) {
        BOOL on = TRUE;  // content appears at full opacity immediately instead of the ~200 ms open animation
        DwmSetWindowAttribute(g.hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &on, sizeof(on));
    }
    ApplyWindowChrome(g.hwnd);
    int cmd = show;
    bool plainShow = show == SW_SHOWNORMAL || show == SW_SHOWDEFAULT || show == SW_SHOW;
    if (placed && g_saved.maximized && plainShow) cmd = SW_SHOWMAXIMIZED;
    ShowWindow(g.hwnd, cmd);
    Mark("shown");
    UpdateWindow(g.hwnd);
    return MessageLoop();
}
