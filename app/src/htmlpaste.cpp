// Convert the selected part of a Windows HTML clipboard into Markdown for rendered editing.
#include "html.h"
#include "editcore.h"
#include <charconv>
#include <string_view>

namespace {
constexpr size_t kMaxOutput = 12u << 20;
constexpr size_t kMaxNesting = 32;

// CF_HTML offsets count UTF-8 bytes from the start of the clipboard, including the header.
size_t Offset(std::string_view digits) {
    size_t i = digits.find_first_not_of(" \t");
    if (i == digits.npos) return digits.npos;
    size_t value = 0;
    auto [p, ec] = std::from_chars(digits.data() + i, digits.data() + digits.size(), value);
    return ec == std::errc{} && digits.find_first_not_of(" \t", p - digits.data()) == digits.npos ? value : digits.npos;
}

std::string_view Fragment(std::string_view bytes) {
    size_t headerEnd = 0, first = bytes.npos, last = bytes.npos;
    while (headerEnd < bytes.size() && headerEnd < first) {
        size_t nl = bytes.find_first_of("\r\n", headerEnd);
        if (nl == bytes.npos) break;
        auto line = bytes.substr(headerEnd, nl - headerEnd);
        size_t colon = line.find(':');
        if (colon == line.npos) break;
        auto key = line.substr(0, colon);
        if (key == "StartFragment") first = Offset(line.substr(colon + 1));
        else if (key == "EndFragment") last = Offset(line.substr(colon + 1));
        else if (key != "Version" && key != "StartHTML" && key != "EndHTML" && key != "StartSelection" &&
                 key != "EndSelection" && key != "SourceURL") break;
        headerEnd = nl + 1;
        if (bytes[nl] == '\r' && headerEnd < bytes.size() && bytes[headerEnd] == '\n') ++headerEnd;
    }
    if (headerEnd <= first && first <= last && last <= bytes.size()) return bytes.substr(first, last - first);

    constexpr std::string_view open = "<!--StartFragment-->", close = "<!--EndFragment-->";
    size_t a = bytes.find(open, headerEnd);
    if (a != bytes.npos) {
        a += open.size();
        size_t b = bytes.find(close, a);
        if (b != bytes.npos) return bytes.substr(a, b - a);
    }
    // Some applications supply raw HTML. Otherwise let the caller use CF_UNICODETEXT.
    size_t html = bytes.find_first_not_of(" \t\r\n");
    return !headerEnd && html != bytes.npos && bytes[html] == '<' ? bytes.substr(html) : std::string_view{};
}

void Paragraph(std::wstring& out) {
    if (out.empty()) return;
    if (out.back() != L'\n') out += L'\n';
    if (out.size() < 2 || out[out.size() - 2] != L'\n') out += L'\n';
}

void TrimBreaks(std::wstring& out, size_t start = 0) {
    while (out.size() > start && (out.back() == L'\n' || out.back() == L'\r')) out.pop_back();
}

void FinishQuote(std::wstring& out, size_t start) {
    TrimBreaks(out, start);
    if (out.size() == start) return;
    std::wstring body = out.substr(start);
    out.resize(start);
    for (size_t p = 0; p < body.size();) {
        size_t nl = body.find(L'\n', p);
        size_t end = nl == body.npos ? body.size() : nl;
        out += end == p ? L">" : L"> ";
        out.append(body, p, end - p);
        if (nl == body.npos) break;
        out += L'\n';
        p = nl + 1;
    }
    Paragraph(out);
}

struct List { bool ordered; int next; };

std::wstring Convert(std::wstring_view html) {
    std::wstring out, code, codeTag, skipTag, href;
    std::vector<size_t> quotes;
    std::vector<List> lists;
    bool link = false;
    auto finishCode = [&] {
        bool block = codeTag == L"pre";
        if (block) Paragraph(out);
        out += MarkdownCode(code, block);
        if (block) Paragraph(out);
        codeTag.clear();
        code.clear();
    };
    for (size_t i = 0; i < html.size();) {
        if (out.size() > kMaxOutput || code.size() > kMaxOutput) return {};
        if (html[i] != L'<') {
            size_t end = html.find(L'<', i);
            if (end == html.npos) end = html.size();
            if (skipTag.empty()) AppendHtmlText(codeTag.empty() ? out : code, html.data() + i, end - i);
            i = end;
            continue;
        }
        HtmlTag t;
        size_t used = ParseHtmlTag(html.data() + i, html.size() - i, t);
        if (!used) {
            if (skipTag.empty()) (codeTag.empty() ? out : code) += L'<';
            ++i;
            continue;
        }
        i += used;
        if (t.name.empty()) continue;
        if (!skipTag.empty()) {
            if (t.closing && t.name == skipTag) skipTag.clear();
        } else if (t.name == L"script" || t.name == L"style" || t.name == L"head") {
            if (!t.closing && !t.selfClose) skipTag = t.name;
        } else if (!codeTag.empty()) {
            if (t.closing && t.name == codeTag) finishCode();
            else if (!t.closing && t.name == L"br") code += L'\n';
        } else if (t.name == L"pre" || t.name == L"code") {
            if (!t.closing && !t.selfClose) codeTag = t.name;
        } else if (t.name == L"blockquote") {
            if (t.closing && !quotes.empty()) {
                FinishQuote(out, quotes.back());
                quotes.pop_back();
            } else if (!t.closing && !t.selfClose) {
                if (quotes.size() == kMaxNesting) return {};
                Paragraph(out);
                quotes.push_back(out.size());
            }
        } else if (t.name == L"p" || t.name == L"div" || t.name == L"section" || t.name == L"article") {
            Paragraph(out);
        } else if (t.name == L"br") {
            if (!t.closing) out += L'\n';
        } else if (t.name.size() == 2 && t.name[0] == L'h' && t.name[1] >= L'1' && t.name[1] <= L'6') {
            Paragraph(out);
            if (!t.closing) { out.append(t.name[1] - L'0', L'#'); out += L' '; }
        } else if (t.name == L"strong" || t.name == L"b") {
            out += L"**";
        } else if (t.name == L"em" || t.name == L"i" || t.name == L"cite") {
            out += L'*';
        } else if (t.name == L"del" || t.name == L"s" || t.name == L"strike") {
            out += L"~~";
        } else if (t.name == L"a") {
            if (t.closing && link) {
                out += L"](" + MarkdownDestination(href, false) + L")";
                link = false;
            } else if (!t.closing && !t.selfClose) {
                if (const auto* url = t.Attr(L"href")) {
                    href = *url;
                    out += L'[';
                    link = true;
                }
            }
        } else if (t.name == L"img" && !t.closing) {
            if (const auto* url = t.Attr(L"src")) {
                out += L"![";
                if (const auto* alt = t.Attr(L"alt")) {
                    for (wchar_t ch : *alt) {
                        if (ch == L'[' || ch == L']' || ch == L'\\') out += L'\\';
                        out += ch;
                    }
                }
                out += L"](" + MarkdownDestination(*url, true) + L")";
            }
        } else if (t.name == L"ul" || t.name == L"ol") {
            if (t.closing) {
                if (!lists.empty()) lists.pop_back();
                if (lists.empty()) Paragraph(out);
            } else if (!t.selfClose) {
                if (lists.size() == kMaxNesting) return {};
                if (lists.empty()) Paragraph(out);
                lists.push_back({t.name == L"ol", t.AttrInt(L"start", 1)});
            }
        } else if (t.name == L"li" && !t.closing) {
            if (!out.empty() && out.back() != L'\n') out += L'\n';
            if (!lists.empty()) out.append((lists.size() - 1) * 2, L' ');
            if (!lists.empty() && lists.back().ordered) {
                out += std::to_wstring(lists.back().next) + L". ";
                if (lists.back().next < INT_MAX) ++lists.back().next;
            } else out += L"- ";
        } else if (t.name == L"hr" && !t.closing) {
            Paragraph(out);
            out += L"---";
            Paragraph(out);
        }
    }
    if (!codeTag.empty()) finishCode();
    while (!quotes.empty()) {
        FinishQuote(out, quotes.back());
        quotes.pop_back();
        if (out.size() > kMaxOutput) return {};
    }
    TrimBreaks(out);
    if (out.size() > kMaxOutput) return {};
    return out;
}
}  // namespace

std::wstring HtmlClipboardToMarkdown(const char* data, size_t size) {
    if (!data || size > kMaxClipboardHtml) return {};
    std::string_view bytes(data, size);
    bytes = bytes.substr(0, bytes.find('\0'));  // HGLOBAL includes the terminator and allocator padding
    auto fragment = Fragment(bytes);
    if (fragment.empty()) return {};
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, fragment.data(), (int)fragment.size(), nullptr, 0);
    if (!chars) return {};
    std::wstring html(chars, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, fragment.data(), (int)fragment.size(), html.data(), chars)) return {};
    return Convert(html);
}
