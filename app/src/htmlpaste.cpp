// CF_HTML → Markdown for pastes from browsers and chat pages. The plain-text flavour of a web copy drops
// <pre>/<code>/headings, so pasting a command block into FastMD used to produce a flat paragraph. We read the
// fragment the clipboard marks and turn the few tags pages actually emit into Markdown source; OpPaste then
// inserts it like any other source text. No DOM, no script: unknown tags are dropped and their text is kept.
#include "html.h"
#include <cctype>
#include <cstdlib>
#include <cwchar>

namespace {

constexpr size_t kMaxHtml = 8u << 20;   // ignore absurd clipboard payloads
constexpr size_t kMaxOut = 12u << 20;   // and cap what we generate
constexpr int kMaxDepth = 32;

bool Fits(size_t n, size_t cap, size_t add) { return n <= cap && add <= cap - n; }

// Header fields are ASCII digits with a fixed width ("StartFragment:0000000233"). Missing / malformed offsets
// mean "use the whole payload" - browsers all write them, but a hand-made CF_HTML may not.
size_t HeaderOffset(const std::string& head, const char* name) {
    std::string key(name);
    size_t at = head.find(key);
    if (at == std::string::npos) return std::string::npos;
    at += key.size();
    while (at < head.size() && (head[at] == ' ' || head[at] == '\t')) at++;
    size_t b = at;
    while (b < head.size() && head[b] >= '0' && head[b] <= '9') b++;
    if (b == at) return std::string::npos;
    return (size_t)strtoull(head.substr(at, b - at).c_str(), nullptr, 10);
}

std::wstring FromUtf8(const char* p, size_t n) {
    std::wstring out;
    if (!p || !n) return out;
    int w = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, (int)n, nullptr, 0);
    if (w <= 0) {  // not UTF-8: try the ANSI code page rather than dropping the paste
        UINT cp = CP_ACP;
        w = MultiByteToWideChar(cp, 0, p, (int)n, nullptr, 0);
        if (w <= 0) return out;
        out.resize(w);
        out.resize(MultiByteToWideChar(cp, 0, p, (int)n, out.data(), w));
        return out;
    }
    out.resize(w);
    out.resize(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, (int)n, out.data(), w));
    return out;
}

std::wstring TrimEnd(const std::wstring& s) {
    size_t n = s.size();
    while (n && (s[n - 1] == L' ' || s[n - 1] == L'\t' || s[n - 1] == L'\r' || s[n - 1] == L'\n')) n--;
    return s.substr(0, n);
}

void Line(std::wstring& out, const wchar_t* s = L"") {
    if (!out.empty() && out.back() != L'\n') out += L'\n';
    out += s;
}

void Blank(std::wstring& out) {
    if (out.empty()) return;
    while (!out.empty() && out.back() == L'\n') out.pop_back();
    out += L"\n\n";
}

struct State {
    std::wstring out;
    int depth = 0;              // nesting of tags we track
    int listDepth = 0;          // <ul>/<ol>
    int listIndex = 0;          // current <ol> item
    bool ordered[8] = {};
    bool skip = false;          // inside script/style - drop the text too
    int skipDepth = 0;
    std::wstring pre;           // text of the current <pre>
    bool inPre = false;

    void Put(const wchar_t* s, size_t n) {
        if (!s || !n || !Fits(out.size(), kMaxOut, n)) return;
        out.append(s, n);
    }
    void Lit(const wchar_t* s) { Put(s, wcslen(s)); }
};

// One tag opens or closes emphasis. The closing side is matched by name, so <strong><em>…</em></strong> works
// and stray closing tags do not corrupt the source.
void Mark(State& st, const HtmlTag& t, const wchar_t* open, const wchar_t* close) {
    if (t.closing) st.Lit(close); else st.Lit(open);
}

void Convert(const std::wstring& html, State& st) {
    size_t i = 0, n = html.size();
    while (i < n && st.out.size() < kMaxOut) {
        if (html[i] != L'<') {
            size_t j = i;
            while (j < n && html[j] != L'<') j++;
            if (st.inPre) {
                if (Fits(st.pre.size(), kMaxOut, j - i)) {
                    AppendHtmlText(st.pre, html.data() + i, j - i);  // entities inside code are still decoded
                }
            } else if (!st.skip) {
                if (Fits(st.out.size(), kMaxOut, (j - i) * 3))  // entities may expand a little
                    AppendHtmlText(st.out, html.data() + i, j - i);
            }
            i = j;
            continue;
        }
        HtmlTag t;
        size_t used = ParseHtmlTag(html.data() + i, n - i, t);
        if (!used) { st.Lit(L"<"); i++; continue; }  // a literal '<'
        i += used;
        if (t.name.empty()) continue;  // comment

        if (t.name == L"script" || t.name == L"style") {
            if (t.closing) { if (st.skipDepth > 0) st.skipDepth--; st.skip = st.skipDepth > 0; }
            else { st.skipDepth++; st.skip = true; }
            continue;
        }
        if (st.skip) continue;

        if (t.name == L"pre") {
            if (t.closing) {
                if (st.inPre) {
                    st.inPre = false;
                    std::wstring code = TrimEnd(st.pre);
                    st.pre.clear();
                    Blank(st.out);
                    st.Lit(L"```\n");
                    st.Put(code.data(), code.size());
                    if (!code.empty() && code.back() != L'\n') st.Lit(L"\n");
                    st.Lit(L"```");
                    Blank(st.out);
                }
            } else {
                st.inPre = true;
                st.pre.clear();
                st.depth++;
            }
            continue;
        }
        if (st.inPre) continue;  // <code> and spans inside <pre> are just text

        if (t.name == L"p" || t.name == L"div" || t.name == L"section" || t.name == L"article" || t.name == L"br") {
            if (t.name == L"br") st.Lit(L"\n");
            else if (t.closing) Blank(st.out);
            else { Blank(st.out); st.depth++; }
        } else if (t.name == L"h1" || t.name == L"h2" || t.name == L"h3" || t.name == L"h4" || t.name == L"h5" || t.name == L"h6") {
            if (t.closing) { TrimEnd(st.out); st.out = TrimEnd(st.out); Blank(st.out); }
            else {
                Blank(st.out);
                int level = t.name[1] - L'0';
                std::wstring marks(level, L'#');
                marks += L" ";
                st.Put(marks.data(), marks.size());
                st.depth++;
            }
        } else if (t.name == L"strong" || t.name == L"b") {
            Mark(st, t, L"**", L"**");
        } else if (t.name == L"em" || t.name == L"i" || t.name == L"cite") {
            Mark(st, t, L"*", L"*");
        } else if (t.name == L"del" || t.name == L"s" || t.name == L"strike") {
            Mark(st, t, L"~~", L"~~");
        } else if (t.name == L"code") {
            Mark(st, t, L"`", L"`");
        } else if (t.name == L"a") {
            if (t.closing) {
                const std::wstring* href = t.Attr(L"href");
                st.Lit(L"](");
                st.Put(href ? href->data() : L"", href ? href->size() : 0);
                st.Lit(L")");
            } else {
                st.Lit(L"[");
                if (st.depth < kMaxDepth) st.depth++;
            }
        } else if (t.name == L"img") {
            const std::wstring* alt = t.Attr(L"alt");
            const std::wstring* src = t.Attr(L"src");
            st.Lit(L"![");
            st.Put(alt ? alt->data() : L"", alt ? alt->size() : 0);
            st.Lit(L"](");
            st.Put(src ? src->data() : L"", src ? src->size() : 0);
            st.Lit(L")");
        } else if (t.name == L"ul" || t.name == L"ol") {
            bool ordered = t.name == L"ol";
            if (t.closing) {
                if (st.listDepth > 0) st.listDepth--;
                Blank(st.out);
            } else {
                if (st.listDepth < 8) {
                    st.ordered[st.listDepth] = ordered;
                    if (ordered) st.listIndex = 0;
                }
                st.listDepth++;
                Blank(st.out);
            }
        } else if (t.name == L"li") {
            if (t.closing) { st.Lit(L"\n"); continue; }
            Line(st.out);
            int d = st.listDepth > 0 ? st.listDepth - 1 : 0;
            for (int k = 0; k < d && k < 8; k++) st.Lit(L"  ");
            bool ord = d < 8 && st.ordered[d];
            if (ord) {
                wchar_t num[16];
                swprintf_s(num, L"%d. ", ++st.listIndex);
                st.Lit(num);
            } else st.Lit(L"- ");
        } else if (t.name == L"blockquote") {
            if (t.closing) Blank(st.out);
            else { Blank(st.out); st.Lit(L"> "); st.depth++; }
        } else if (t.name == L"hr") {
            Blank(st.out);
            st.Lit(L"---");
            Blank(st.out);
        }
        // everything else: drop the tag, keep the text
    }
    if (st.inPre && !st.pre.empty()) {  // unterminated <pre>: still emit what we got
        Blank(st.out);
        st.Lit(L"```\n");
        std::wstring code = TrimEnd(st.pre);
        st.Put(code.data(), code.size());
        st.Lit(L"\n```");
        Blank(st.out);
    }
}

// Collapse 3+ line breaks (pages emit plenty) and trailing spaces. A fenced block's internal breaks are kept.
std::wstring Tidy(std::wstring s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        wchar_t c = s[i];
        if (c != L'\n') { out += c; continue; }
        size_t j = i;
        while (j < s.size() && (s[j] == L'\n' || s[j] == L'\r')) j++;
        int breaks = 0;
        for (size_t k = i; k < j; k++) if (s[k] == L'\n') breaks++;
        for (int k = 0; k < std::min(breaks, 2); k++) out += L'\n';
        i = j - 1;
    }
    return TrimEnd(out);
}

}  // namespace

std::wstring HtmlClipboardToMarkdown(const char* data, size_t size) {
    if (!data || !size) return std::wstring();
    if (size > kMaxHtml) size = kMaxHtml;
    std::string bytes(data, size);
    size_t headEnd = bytes.find("<html", 7);  // after the header block
    if (headEnd == std::string::npos) headEnd = std::min<size_t>(bytes.size(), 4096);
    std::string head = bytes.substr(0, headEnd);
    size_t from = HeaderOffset(head, "StartFragment:");
    size_t to = HeaderOffset(head, "EndFragment:");
    if (from == std::string::npos || to == std::string::npos || from >= to || to > bytes.size() ||
        from + 64 > to) {
        from = 0;
        to = bytes.size();
    }
    std::wstring html = FromUtf8(bytes.data() + from, to - from);
    if (html.empty()) return std::wstring();
    State st;
    Convert(html, st);
    return Tidy(std::move(st.out));
}
