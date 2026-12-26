// Minimal, bounded reader for the WIM XML image list. Only the fields the GUI shows are
// extracted; anything malformed simply yields fewer or unnamed images (the engine re-checks
// index range against the WIM header before any write).
#include <cwchar>
#include <cwctype>
#include <initializer_list>
#include <string>
#include <vector>
#include "system.h"

namespace jy {
namespace {

std::wstring tag_text(const std::wstring& xml, size_t from, size_t to, const std::wstring& tag) {
    const auto open = L"<" + tag + L">", close = L"</" + tag + L">";
    const auto a = xml.find(open, from);
    if (a == std::wstring::npos || a >= to) return {};
    const auto b = xml.find(close, a + open.size());
    if (b == std::wstring::npos || b > to) return {};
    return xml.substr(a + open.size(), b - a - open.size());
}

unsigned long long to_number(const std::wstring& s) {
    if (s.empty() || s.size() > 19) return 0;
    unsigned long long n = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return 0;
        n = n * 10 + static_cast<unsigned>(c - L'0');
    }
    return n;
}

std::wstring unescape(std::wstring s) {
    const std::pair<const wchar_t*, wchar_t> entities[] = {{L"&lt;", L'<'}, {L"&gt;", L'>'}, {L"&quot;", L'"'}, {L"&apos;", L'\''}, {L"&amp;", L'&'}};
    for (const auto& [from, to] : entities) {
        for (auto p = s.find(from); p != std::wstring::npos; p = s.find(from, p + 1)) s.replace(p, wcslen(from), 1, to);
    }
    return s;
}

// "Windows 11 Pro N for Workstations" -> "Windows 11"; empty unless every word after the product is
// one Microsoft uses for its editions (names collected from Windows 7 to 11 and Server media).
std::wstring stock_product(const std::wstring& name) {
    std::vector<std::wstring> words;
    std::wstring word;
    for (wchar_t c : name + L" ") {
        if (c != L' ') { word += static_cast<wchar_t>(c < 128 ? towlower(c) : c); continue; }
        if (!word.empty()) words.push_back(word);
        word.clear();
    }
    if (words.size() < 2 || words[0] != L"windows") return {};
    auto is = [](const std::wstring& w, std::initializer_list<const wchar_t*> set) {
        for (const auto* s : set) if (w == s) return true;
        return false;
    };
    auto year = [](const std::wstring& w) { return w.size() == 4 && w[0] == L'2' && w[1] == L'0' && iswdigit(w[2]) && iswdigit(w[3]); };
    std::wstring product;
    size_t i = 2;
    if (is(words[1], {L"7", L"8", L"8.1", L"10", L"11"})) product = L"Windows " + words[1];
    else if (words[1] == L"server" && words.size() > 2 && year(words[2])) {
        product = L"Windows Server " + words[2];
        i = 3;
        if (words.size() > 3 && words[3] == L"r2") { product += L" R2"; i = 4; }
    } else return {};
    for (; i < words.size(); ++i) {
        if (year(words[i]) && is(words[i - 1], {L"ltsc", L"ltsb"})) continue;   // Enterprise LTSC 2021
        if (!is(words[i], {L"home", L"basic", L"premium", L"homebasic", L"homepremium", L"starter", L"ultimate", L"professional", L"pro",
                           L"single", L"language", L"china", L"country", L"specific", L"education", L"enterprise", L"for", L"workstations",
                           L"n", L"kn", L"ltsc", L"ltsb", L"iot", L"subscription", L"evaluation", L"multi-session", L"se",
                           L"standard", L"datacenter", L"essentials", L"serverstandard", L"serverdatacenter", L"serverstandardcore",
                           L"serverdatacentercore", L"(desktop", L"experience)",
                           L"家庭版", L"家庭中文版", L"家庭单语言版", L"家庭普通版", L"家庭高级版", L"简易版", L"旗舰版", L"专业版", L"专业教育版",
                           L"专业工作站版", L"教育版", L"企业版", L"企业评估版", L"中文版"}))
            return {};
    }
    return product;
}

}  // namespace

std::wstring default_menu_name(const WimImage& image) {
    const auto product = stock_product(image.name);
    if (product.empty()) return image.name.empty() ? image.display_name : image.name;
    // Some customised images only change the name that Windows Setup displays.
    if (!image.display_name.empty() && stock_product(image.display_name).empty()) return image.display_name;
    return product;
}

std::vector<WimImage> parse_wim_xml(const std::wstring& xml) {
    std::vector<WimImage> images;
    const std::wstring marker = L"<IMAGE INDEX=\"";
    for (auto pos = xml.find(marker); pos != std::wstring::npos && images.size() < 256; pos = xml.find(marker, pos + 1)) {
        const auto quote = xml.find(L'"', pos + marker.size());
        const auto end = xml.find(L"</IMAGE>", pos);
        if (quote == std::wstring::npos || end == std::wstring::npos) break;
        WimImage img;
        img.index = static_cast<unsigned>(to_number(xml.substr(pos + marker.size(), quote - pos - marker.size())));
        if (img.index == 0) continue;
        img.name = unescape(tag_text(xml, pos, end, L"NAME"));
        img.display_name = unescape(tag_text(xml, pos, end, L"DISPLAYNAME"));
        img.edition = unescape(tag_text(xml, pos, end, L"EDITIONID"));
        img.language = tag_text(xml, pos, end, L"DEFAULT");   // <LANGUAGES><DEFAULT>zh-CN</DEFAULT>
        img.total_bytes = to_number(tag_text(xml, pos, end, L"TOTALBYTES"));
        const auto arch = tag_text(xml, pos, end, L"ARCH");
        img.architecture = arch == L"0" ? "x86" : arch == L"9" ? "x64" : arch == L"12" ? "arm64" : "unknown";
        images.push_back(img);
    }
    return images;
}

}  // namespace jy
