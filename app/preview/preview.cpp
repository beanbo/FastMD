// Explorer's preview pane, on the same engine as the reader (plan 5.2).
//
// An in-process COM server: Explorer hosts it in prevhost.exe, hands it a file and a window, and we draw the document
// into that window with exactly the code the reader uses - the same parser, the same layout, the same CPU canvas.
// Read-only and offline: no network (pictures from the web are not fetched here), no editing, no settings written.
//
// Registration is per-user, in HKCU, and is done by the reader itself (FastMD.exe --register-preview / --unregister-
// preview), so there is no regsvr32 and no administrator anywhere in the story.
#include "app.h"

#include "formulas.h"
#include "svg.h"

#include <shlobj.h>
#include <wincodec.h>
#include <thumbcache.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <new>

// {6F1A2C34-9B84-4B0E-9F6D-1C2E0A7B5D41} - FastMD preview handler
extern "C" const CLSID CLSID_FastMdPreview = {
    0x6f1a2c34, 0x9b84, 0x4b0e, {0x9f, 0x6d, 0x1c, 0x2e, 0x0a, 0x7b, 0x5d, 0x41}};
// {6F1A2C35-...} - FastMD thumbnail provider (plan 5.3): a class of its own, because the shell loads thumbnails
// somewhere else than preview panes
extern "C" const CLSID CLSID_FastMdThumb = {
    0x6f1a2c35, 0x9b84, 0x4b0e, {0x9f, 0x6d, 0x1c, 0x2e, 0x0a, 0x7b, 0x5d, 0x41}};

namespace {
HMODULE g_module = nullptr;
LONG g_objects = 0, g_locks = 0;
const wchar_t* kWndClass = L"FastMDPreviewView";

// ---------------------------------------------------------------------------------------- the drawing window
// The engine keeps one document in the global App state, which is exactly what a preview needs: one file at a time.
// Everything here runs on the thread Explorer calls us on.
struct View {
    HWND hwnd = nullptr;
    std::wstring path;
    bool loaded = false;
};
View* g_view = nullptr;

bool LocalAbsolutePath(const std::wstring& path) {
    const size_t drive = path.starts_with(L"\\\\?\\") ? 4 : 0;
    return path.size() > drive + 2 && path[drive + 1] == L':' &&
           (path[drive + 2] == L'\\' || path[drive + 2] == L'/') && !IsNetworkPath(path);
}

HRESULT ReadMarkdownStream(IStream& stream, std::wstring& text, std::wstring& path) {
    constexpr size_t limit = 1u << 30;  // the file reader accepts the same size
    LARGE_INTEGER start{};
    HRESULT hr = stream.Seek(start, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    try {
        std::vector<char> bytes;
        STATSTG stat{};
        if (SUCCEEDED(stream.Stat(&stat, STATFLAG_DEFAULT))) {
            std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(stat.pwcsName, CoTaskMemFree);
            if (stat.cbSize.QuadPart > limit) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
            if (name && LocalAbsolutePath(name.get())) path = name.get();
        }
        char chunk[64 * 1024];
        do {
            ULONG got = 0;
            hr = stream.Read(chunk, sizeof(chunk), &got);
            if (FAILED(hr)) return hr;
            if (got > sizeof(chunk)) return STG_E_READFAULT;
            if (got > limit - bytes.size()) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
            bytes.insert(bytes.end(), chunk, chunk + got);
            if (!got) break;
        } while (hr == S_OK);
        DecodeText(bytes.data(), (int)bytes.size(), text, nullptr);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

struct DocumentInput {
    std::wstring file;
    Microsoft::WRL::ComPtr<IStream> stream;

    bool Ready() const { return stream || !file.empty(); }
    HRESULT SetFile(LPCWSTR path) {
        if (!path || !*path) return E_INVALIDARG;
        if (stream) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        file = path;
        return S_OK;
    }
    HRESULT SetStream(IStream* data) {
        if (!data) return E_INVALIDARG;
        if (Ready()) return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        stream = data;
        return S_OK;
    }
    void Clear() {
        stream.Reset();
        file.clear();
    }
};

void Redraw() {
    if (!g_view || !g_view->hwnd) return;
    InvalidateRect(g_view->hwnd, nullptr, FALSE);
}

void LayoutForSize(int w, int h) {
    if (w <= 0 || h <= 0) return;
    g.pxW = w;
    g.pxH = h;
    if (!g.canvas) {
        g.canvas = CreateGdiCanvas(g.dwf, w, h, Scale());
    } else {
        g.canvas->SetScale(Scale());  // a thumbnail draws the same layout at a much smaller scale than a pane
        g.canvas->Resize(w, h);
    }
    UpdateColumns();
    InitGeometry();
    RecomputeY();
}

// Pictures, formulas and diagrams, right here on the calling thread. The window does this on worker threads after
// its first frame; a preview pane has no threads of its own and no frame to protect, so it simply does the work
// before laying the document out - and stays offline: nothing is fetched from the network.
void LoadImagesSync(bool streamInput) {
    auto& imgs = g.doc.images;
    if (imgs.empty()) return;
    const float fontPx = (float)g.cfg.fontSize;
    const uint32_t color = g_pal[P_TEXT];
    const bool dark = PaletteIsDark();
    IWICImagingFactory* wic = nullptr;
    for (size_t i = 0; i < imgs.size(); i++) {
        Image& im = imgs[i];
        im.state = RS_FAILED;  // until it has pixels
        // the same source twice is drawn once: a later entry shares the first one's pixels, and its size
        size_t c = i;
        for (size_t k = 0; k < i && c == i; k++)
            if (imgs[k].mathKind == im.mathKind && (im.mathKind ? imgs[k].math == im.math : imgs[k].path == im.path))
                c = k;
        if (c != i) {
            const Image& o = imgs[c];
            im.state = o.state;
            im.pix = o.pix;
            if (im.mathKind || im.w <= 0) { im.w = o.w; im.h = o.h; }
            im.ascent = o.ascent;
            continue;
        }
        if (!im.mathKind && im.path.empty()) continue;  // from the network: the pane does not go there
        if (!im.mathKind && streamInput && !LocalAbsolutePath(im.path)) continue;
        auto pix = std::make_shared<Pixels>();
        std::vector<uint8_t> svg;
        float mw = 0, mh = 0, asc = 0;
        if (im.mathKind) {  // a formula or a diagram
            bool ok = im.mathKind == 3 ? MermaidSvg(im.math, dark, svg)
                                       : TexSvg(im.math, im.mathKind == 2, fontPx, color, svg, &mw, &mh, &asc);
            if (!ok) continue;
        } else {
            if (!ReadFileBytes(im.path.c_str(), svg, 16u << 20)) continue;
            if (!IsSvgData(svg.data(), svg.size())) {  // an ordinary picture: WIC, if COM is up in this host
                if (!wic) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
                IWICBitmapDecoder* dec = nullptr;
                IWICBitmapFrameDecode* fr = nullptr;
                IWICFormatConverter* conv = nullptr;
                UINT w = 0, h = 0;
                bool ok = wic &&
                          SUCCEEDED(wic->CreateDecoderFromFilename(im.path.c_str(), nullptr, GENERIC_READ,
                                                                   WICDecodeMetadataCacheOnDemand, &dec)) &&
                          SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                          SUCCEEDED(conv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                                     nullptr, 0, WICBitmapPaletteTypeCustom)) &&
                          SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0;
                if (ok) {
                    pix->px.resize((size_t)w * h);
                    ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)(pix->px.size() * 4), (BYTE*)pix->px.data()));
                    if (ok) {
                        pix->pxW = (int)w;
                        pix->pxH = (int)h;
                        pix->serial = NewPixelSerial();
                        im.pix = std::move(pix);
                        im.state = RS_OK;
                        if (im.w <= 0) { im.w = (int)w; im.h = (int)h; }
                    }
                }
                SafeRelease(conv);
                SafeRelease(fr);
                SafeRelease(dec);
                continue;
            }
        }
        // vector art, from a file or from a formula
        if ((mw <= 0 || mh <= 0) && !SvgMeasure(svg.data(), svg.size(), &mw, &mh)) continue;
        int w = std::clamp((int)std::lround(mw), 1, 4096), h = std::clamp((int)std::lround(mh), 1, 4096);
        if (!SvgRender(svg.data(), svg.size(), w, h, pix->px)) continue;
        pix->pxW = w;
        pix->pxH = h;
        pix->svg.swap(svg);
        pix->serial = NewPixelSerial();
        im.pix = std::move(pix);
        im.state = RS_OK;
        if (im.mathKind || im.w <= 0) { im.w = w; im.h = h; }
        im.ascent = asc > 0 ? asc : (float)h;
    }
    SafeRelease(wic);
}

HRESULT LoadDocument(const DocumentInput& input, int w, int h) {
    std::wstring path = input.file, text;
    g.fileTime = {};
    if (input.stream) {
        HRESULT hr = ReadMarkdownStream(*input.stream.Get(), text, path);
        if (FAILED(hr)) return hr;
    } else {
        uint64_t ticks = 0;
        if (!ReadFileUtf16(path.c_str(), text, &ticks, &g.fileTime)) text.clear();
    }
    g.fitWide = true;  // the pane has no scrolling of its own: a wide diagram shrinks to the pane instead
    g.path = path.empty() ? L"Preview.md" : path;
    g.doc = Doc();
    g.doc.baseDir = DirOf(path);
    g.src = std::move(text);
    ParseMarkdown(g.doc, g.src.data(), g.src.size());
    g.docSerial++;
    if (!g.dwf) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory3), (IUnknown**)&g.dwf);
        g.typo.Init(g.dwf);
    }
    g.scrollY = g.targetY = 0;
    LoadImagesSync(input.stream != nullptr);  // lay out once, with the real image sizes
    LayoutForSize(w, h);
    InitialLayout();
    g.ready = true;
    g.firstFrame = false;
    return S_OK;
}

LRESULT CALLBACK ViewProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (g.canvas && g.ready) {
            Render();
            BitBlt(hdc, 0, 0, g.pxW, g.pxH, g.canvas->DC(), 0, g.canvas->ViewportTop(), SRCCOPY);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (g.ready) {
            LayoutForSize(LOWORD(lp), HIWORD(lp));
            g.offscreenValid = false;
            ForceFullRedraw();
            Redraw();
        }
        return 0;
    case WM_MOUSEWHEEL: {
        float step = 3.f * 40.f * GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
        g.scrollY = std::clamp(g.scrollY - step, 0.f, MaxScroll());
        g.targetY = g.scrollY;
        Redraw();
        return 0;
    }
    case WM_KEYDOWN: {
        float page = ViewH() - 56.f;
        float d = wp == VK_NEXT ? page : wp == VK_PRIOR ? -page : wp == VK_DOWN ? 56.f : wp == VK_UP ? -56.f : 0.f;
        if (wp == VK_HOME) g.scrollY = 0;
        else if (wp == VK_END) g.scrollY = MaxScroll();
        else if (d != 0) g.scrollY = std::clamp(g.scrollY + d, 0.f, MaxScroll());
        else return 0;
        g.targetY = g.scrollY;
        Redraw();
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RegisterViewClass() {
    static bool done = false;
    if (done) return;
    done = true;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = ViewProc;
    wc.hInstance = g_module;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);
}

// ---------------------------------------------------------------------------------------- the handler object
struct Handler final : IPreviewHandler, IInitializeWithFile, IInitializeWithStream, IObjectWithSite, IOleWindow, IPreviewHandlerVisuals {
    LONG ref = 1;
    HWND parent = nullptr;
    RECT rect{};
    IUnknown* site = nullptr;
    DocumentInput input;
    View view;

    Handler() { InterlockedIncrement(&g_objects); }
    ~Handler() {
        Unload();
        if (site) site->Release();
        InterlockedDecrement(&g_objects);
    }

    // ---- IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPreviewHandler) *ppv = static_cast<IPreviewHandler*>(this);
        else if (riid == IID_IInitializeWithFile) *ppv = static_cast<IInitializeWithFile*>(this);
        else if (riid == __uuidof(IInitializeWithStream)) *ppv = static_cast<IInitializeWithStream*>(this);
        else if (riid == IID_IObjectWithSite) *ppv = static_cast<IObjectWithSite*>(this);
        else if (riid == IID_IOleWindow) *ppv = static_cast<IOleWindow*>(this);
        else if (riid == IID_IPreviewHandlerVisuals) *ppv = static_cast<IPreviewHandlerVisuals*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref);
        if (!r) delete this;
        return r;
    }

    // Both initialization interfaces defer reading until DoPreview.
    HRESULT STDMETHODCALLTYPE Initialize(LPCWSTR path, DWORD) override {
        return input.SetFile(path);
    }
    HRESULT STDMETHODCALLTYPE Initialize(IStream* data, DWORD) override {
        return input.SetStream(data);
    }

    // ---- IPreviewHandler
    HRESULT STDMETHODCALLTYPE SetWindow(HWND hwnd, const RECT* r) override {
        parent = hwnd;
        if (r) rect = *r;
        if (view.hwnd) {
            SetParent(view.hwnd, parent);
            MoveWindow(view.hwnd, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, TRUE);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetRect(const RECT* r) override {
        if (!r) return E_INVALIDARG;
        rect = *r;
        if (view.hwnd)
            MoveWindow(view.hwnd, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, TRUE);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DoPreview() override {
        if (!input.Ready() || !parent) return E_FAIL;
        RegisterViewClass();
        int w = rect.right - rect.left, h = rect.bottom - rect.top;
        if (w <= 0 || h <= 0) { w = 600; h = 800; }
        if (!view.hwnd) {
            view.hwnd = CreateWindowExW(0, kWndClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, rect.left,
                                        rect.top, w, h, parent, nullptr, g_module, nullptr);
            if (!view.hwnd) return E_FAIL;
        }
        g_view = &view;
        g.hwnd = nullptr;  // the engine must not post to a window of its own here
        g.dpi = (float)GetDpiForWindow(view.hwnd);
        if (g.dpi < 72.f) g.dpi = 96.f;
        SetDarkPalette(SystemPrefersDark());
        HRESULT hr = LoadDocument(input, w, h);
        if (FAILED(hr)) {
            Unload();
            return hr;
        }
        view.loaded = true;
        InvalidateRect(view.hwnd, nullptr, TRUE);
        UpdateWindow(view.hwnd);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Unload() override {
        if (view.hwnd) {
            DestroyWindow(view.hwnd);
            view.hwnd = nullptr;
        }
        if (g_view == &view) g_view = nullptr;
        ClearLayoutCache();
        g.doc = Doc();
        g.src.clear();
        g.ready = false;
        input.Clear();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFocus() override {
        if (view.hwnd) ::SetFocus(view.hwnd);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryFocus(HWND* out) override {
        if (!out) return E_INVALIDARG;
        *out = GetFocus();
        return *out ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
    HRESULT STDMETHODCALLTYPE TranslateAccelerator(MSG* msg) override {
        IPreviewHandlerFrame* frame = nullptr;
        HRESULT hr = S_FALSE;
        if (site && SUCCEEDED(site->QueryInterface(IID_PPV_ARGS(&frame)))) {
            hr = frame->TranslateAccelerator(msg);
            frame->Release();
        }
        return hr;
    }

    // ---- IObjectWithSite
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* s) override {
        if (site) site->Release();
        site = s;
        if (site) site->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppv) override {
        if (!site) { *ppv = nullptr; return E_FAIL; }
        return site->QueryInterface(riid, ppv);
    }

    // ---- IOleWindow
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* out) override {
        if (!out) return E_INVALIDARG;
        *out = view.hwnd;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }

    // ---- IPreviewHandlerVisuals: the pane's own colours are ignored on purpose - the document keeps the GitHub
    // palette it has in the reader, light or dark according to the system theme.
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(COLORREF) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetFont(const LOGFONTW*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetTextColor(COLORREF) override { return S_OK; }
};

// ------------------------------------------------------------------------------------ thumbnails (plan 5.3)
// The shell asks for a picture whose larger side is cx; a page is portrait, so it comes back cx tall and narrower
// than that. The document is laid out at the width the reader uses and drawn at the scale that makes it fit, which
// keeps the proportions of a real page instead of shrinking a screenshot.
struct Thumb final : IThumbnailProvider, IInitializeWithFile, IInitializeWithStream {
    LONG ref = 1;
    DocumentInput input;

    Thumb() { InterlockedIncrement(&g_objects); }
    ~Thumb() { InterlockedDecrement(&g_objects); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IThumbnailProvider) *ppv = static_cast<IThumbnailProvider*>(this);
        else if (riid == IID_IInitializeWithFile) *ppv = static_cast<IInitializeWithFile*>(this);
        else if (riid == __uuidof(IInitializeWithStream)) *ppv = static_cast<IInitializeWithStream*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref);
        if (!r) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Initialize(LPCWSTR path, DWORD) override {
        return input.SetFile(path);
    }
    HRESULT STDMETHODCALLTYPE Initialize(IStream* data, DWORD) override {
        return input.SetStream(data);
    }
    HRESULT STDMETHODCALLTYPE GetThumbnail(UINT cx, HBITMAP* out, WTS_ALPHATYPE* alpha) override {
        if (!out || !alpha || !input.Ready()) return E_INVALIDARG;
        *out = nullptr;
        *alpha = WTSAT_RGB;
        int h = (int)std::clamp<UINT>(cx, 32, 1024), w = std::max(32, (int)std::lround(h / 1.414));
        const float kPageDip = 700.f;  // the document is laid out for this width, then drawn to fit the picture
        g.hwnd = nullptr;
        g.dpi = 96.f * w / kPageDip;
        g.cfg.zoom = 1.f;
        SetDarkPalette(false);  // a thumbnail is a sheet of paper: light, whatever the theme is
        HRESULT hr = LoadDocument(input, w, h);
        if (FAILED(hr)) return hr;
        if (!g.canvas) return E_FAIL;
        Render();
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) return E_OUTOFMEMORY;
        HDC mem = CreateCompatibleDC(nullptr);
        HGDIOBJ old = SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, h, g.canvas->DC(), 0, g.canvas->ViewportTop(), SRCCOPY);
        SelectObject(mem, old);
        DeleteDC(mem);
        GdiFlush();
        for (int i = 0; i < w * h; i++) ((uint32_t*)bits)[i] |= 0xff000000;  // opaque: the shell reads the alpha
        ClearLayoutCache();
        g.doc = Doc();
        g.src.clear();
        g.ready = false;
        *out = bmp;
        return S_OK;
    }
};

struct Factory final : IClassFactory {
    const CLSID* clsid = &CLSID_FastMdPreview;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }   // a static object: it outlives every caller
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        IUnknown* obj = nullptr;
        if (*clsid == CLSID_FastMdThumb) obj = static_cast<IThumbnailProvider*>(new (std::nothrow) Thumb());
        else obj = static_cast<IPreviewHandler*>(new (std::nothrow) Handler());
        if (!obj) return E_OUTOFMEMORY;
        HRESULT hr = obj->QueryInterface(riid, ppv);
        obj->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_locks);
        else InterlockedDecrement(&g_locks);
        return S_OK;
    }
};
Factory g_factory;
Factory g_thumbFactory;

struct HandlerRegistration {
    const wchar_t* iid;
    const wchar_t* clsid;
    const wchar_t* name;
    bool preview;
};

constexpr HandlerRegistration kHandlers[] = {
    {L"{8895b1c6-b41f-4c1c-a562-0d564250836f}", L"{6F1A2C34-9B84-4B0E-9F6D-1C2E0A7B5D41}",
     L"FastMD Preview Handler", true},
    {L"{e357fccd-a995-4576-b01f-234630154e96}", L"{6F1A2C35-9B84-4B0E-9F6D-1C2E0A7B5D41}",
     L"FastMD Thumbnail Provider", false},
};
constexpr const wchar_t* kExtensions[] = {L".md", L".markdown", L".mdown", L".mkd", L".mdx"};
constexpr const wchar_t* kClasses = L"Software\\Classes\\";
constexpr const wchar_t* kPreviewHandlers = L"Software\\Microsoft\\Windows\\CurrentVersion\\PreviewHandlers";
constexpr DWORD kUnexpandedString = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;

bool Missing(LSTATUS status) {
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

bool SameText(const wchar_t* a, const wchar_t* b) {
    return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

bool SetKey(const wchar_t* path, const wchar_t* name, const wchar_t* value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, path, name, REG_SZ, value,
                          (DWORD)((wcslen(value) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

enum class Slot { Vacant, FastMD, Occupied, Unreadable };

Slot ReadSlot(HKEY root, const wchar_t* path, const wchar_t* clsid) {
    wchar_t current[39]{};
    DWORD size = sizeof(current);
    LSTATUS status = RegGetValueW(root, path, nullptr, kUnexpandedString, nullptr, current, &size);
    if (Missing(status) || (status == ERROR_SUCCESS && size <= sizeof(wchar_t) && !current[0]))
        return Slot::Vacant;
    if (status == ERROR_SUCCESS && SameText(current, clsid)) return Slot::FastMD;
    if (status == ERROR_SUCCESS || status == ERROR_MORE_DATA || status == ERROR_UNSUPPORTED_TYPE)
        return Slot::Occupied;
    return Slot::Unreadable;
}

std::wstring SlotPath(const wchar_t* ext, const HandlerRegistration& handler) {
    return std::wstring(kClasses) + ext + L"\\shellex\\" + handler.iid;
}

bool OtherShellHandler(const wchar_t* ext, const HandlerRegistration& handler) {
    // Ask the shell about the effective association, including the user's choice of editor.
    wchar_t current[39]{};
    DWORD size = (DWORD)std::size(current);
    HRESULT hr = AssocQueryStringW(ASSOCF_NOTRUNCATE, ASSOCSTR_SHELLEXTENSION, ext, handler.iid, current, &size);
    if (hr == E_POINTER || (hr == S_OK && current[0] && !SameText(current, handler.clsid))) return true;

    // A configured handler can be present without a usable COM server. Preserve the underlying entries as well.
    const std::wstring suffix = std::wstring(L"\\shellex\\") + handler.iid;
    auto other = [&](const std::wstring& key) {
        Slot owner = ReadSlot(HKEY_CLASSES_ROOT, (key + suffix).c_str(), handler.clsid);
        return owner == Slot::Occupied || owner == Slot::Unreadable;
    };
    if (other(std::wstring(L"SystemFileAssociations\\") + ext)) return true;
    wchar_t progid[256]{};
    size = sizeof(progid);
    LSTATUS status = RegGetValueW(HKEY_CLASSES_ROOT, ext, nullptr, kUnexpandedString, nullptr, progid, &size);
    return status == ERROR_SUCCESS && progid[0] && other(progid);
}

bool RegisterSlot(const wchar_t* ext, const HandlerRegistration& handler) {
    const std::wstring path = SlotPath(ext, handler);
    Slot user = ReadSlot(HKEY_CURRENT_USER, path.c_str(), handler.clsid);
    if (user != Slot::Vacant) return user != Slot::Unreadable;
    Slot machine = ReadSlot(HKEY_LOCAL_MACHINE, path.c_str(), handler.clsid);
    if (machine == Slot::Unreadable) return false;
    if (machine == Slot::Occupied || OtherShellHandler(ext, handler)) return true;

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    user = ReadSlot(key, nullptr, handler.clsid);
    bool ok = user != Slot::Unreadable;
    if (user == Slot::Vacant)
        ok = RegSetValueExW(key, nullptr, 0, REG_SZ, (const BYTE*)handler.clsid,
                            (DWORD)((wcslen(handler.clsid) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

bool UnregisterSlot(const wchar_t* ext, const HandlerRegistration& handler) {
    const std::wstring path = SlotPath(ext, handler);
    Slot user = ReadSlot(HKEY_CURRENT_USER, path.c_str(), handler.clsid);
    if (user != Slot::FastMD) return user != Slot::Unreadable;

    HKEY key = nullptr;
    LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
    if (status != ERROR_SUCCESS) return Missing(status);
    // Delete just our default value. Other values and children can belong to another application.
    user = ReadSlot(key, nullptr, handler.clsid);
    if (user == Slot::FastMD) status = RegDeleteValueW(key, nullptr);
    RegCloseKey(key);
    return user != Slot::Unreadable && (status == ERROR_SUCCESS || Missing(status));
}

std::wstring ClassPath(const HandlerRegistration& handler) {
    return std::wstring(kClasses) + L"CLSID\\" + handler.clsid;
}

bool RegisterHandler(const HandlerRegistration& handler, const wchar_t* dll) {
    const std::wstring clsid = ClassPath(handler), server = clsid + L"\\InprocServer32";
    bool ok = SetKey(clsid.c_str(), nullptr, handler.name);
    ok &= SetKey(server.c_str(), nullptr, dll);
    ok &= SetKey(server.c_str(), L"ThreadingModel", L"Apartment");
    if (handler.preview) {
        ok &= SetKey(clsid.c_str(), L"AppID", L"{534A1E02-D58F-44f0-B58B-36CBED287C7C}");
        ok &= SetKey(kPreviewHandlers, handler.clsid, handler.name);
    }
    if (!ok) return false;
    for (const wchar_t* ext : kExtensions) ok &= RegisterSlot(ext, handler);
    return ok;
}

bool UnregisterHandler(const HandlerRegistration& handler, const wchar_t* dll) {
    const std::wstring clsid = ClassPath(handler), server = clsid + L"\\InprocServer32";
    wchar_t registered[MAX_PATH]{};
    DWORD size = sizeof(registered);
    LSTATUS status = RegGetValueW(HKEY_CURRENT_USER, server.c_str(), nullptr, kUnexpandedString, nullptr,
                                  registered, &size);
    // A /noassoc install may coexist with a registered portable copy. Its DLL owns that registration.
    if (Missing(status) || status == ERROR_MORE_DATA || status == ERROR_UNSUPPORTED_TYPE) return true;
    if (status != ERROR_SUCCESS) return false;
    if (!SameText(registered, dll)) return true;

    bool ok = true;
    for (const wchar_t* ext : kExtensions) ok &= UnregisterSlot(ext, handler);
    if (!ok) return false;
    if (handler.preview) {
        status = RegDeleteKeyValueW(HKEY_CURRENT_USER, kPreviewHandlers, handler.clsid);
        if (status != ERROR_SUCCESS && !Missing(status)) return false;
    }
    status = RegDeleteTreeW(HKEY_CURRENT_USER, clsid.c_str());
    return status == ERROR_SUCCESS || Missing(status);
}
}  // namespace

// ------------------------------------------------------------------------------------------ COM entry points
extern "C" BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    if (clsid == CLSID_FastMdPreview) return g_factory.QueryInterface(riid, ppv);
    if (clsid == CLSID_FastMdThumb) {
        g_thumbFactory.clsid = &CLSID_FastMdThumb;
        return g_thumbFactory.QueryInterface(riid, ppv);
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE;
}

extern "C" HRESULT __stdcall DllRegisterServer() {
    wchar_t dll[MAX_PATH];
    DWORD length = GetModuleFileNameW(g_module, dll, MAX_PATH);
    if (!length || length >= MAX_PATH) return E_FAIL;
    bool ok = true;
    for (const auto& handler : kHandlers) ok &= RegisterHandler(handler, dll);
    return ok ? S_OK : E_FAIL;
}

extern "C" HRESULT __stdcall DllUnregisterServer() {
    wchar_t dll[MAX_PATH];
    DWORD length = GetModuleFileNameW(g_module, dll, MAX_PATH);
    if (!length || length >= MAX_PATH) return E_FAIL;
    bool ok = true;
    for (const auto& handler : kHandlers) ok &= UnregisterHandler(handler, dll);
    return ok ? S_OK : E_FAIL;
}
