#include "cli/prompt_urls.h"
#include "core/text.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using namespace std::string_view_literals;

char lower(char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool alnum(char c) {
    return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'z');
}

std::size_t scheme_size(std::string_view text) {
    if (text.empty() || lower(text.front()) != 'h') return 0;
    for (const auto scheme : {"https://"sv, "http://"sv})
        if (std::ranges::equal(text.substr(0, scheme.size()), scheme, {}, lower)) return scheme.size();
    return 0;
}

// Match Markdown delimiters without losing parentheses inside a path.
// 识别 Markdown 边界，同时保留路径内部配对的圆括号。
std::size_t link_end(std::string_view text) {
    std::size_t i = 0, parentheses = 0, brackets = 0;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (" \t\r\n<>\"'`{}"sv.find(c) != text.npos) break;
        if (c == '(') ++parentheses;
        if (c == ')' && !parentheses) break;
        if (c == ')') --parentheses;
        if (c == '[') ++brackets;
        if (c == ']' && !brackets) break;
        if (c == ']') --brackets;
        if ((c == ',' || c == ';') && scheme_size(text.substr(i + 1))) break;
        if (static_cast<unsigned char>(c) < 0x80) continue;
        for (const auto mark : {"，", "。", "；", "！", "？", "：", "、", "（", "）", "【", "】", "《", "》",
                                "“", "”", "‘", "’", "　", "…"})
            if (text.substr(i).starts_with(mark)) return i;
    }
    return i;
}

bool valid_authority(std::string_view authority) {
    const auto port = authority.rfind(':');
    if (port != authority.npos && !authority.ends_with(']')) {
        unsigned number = 0;
        const auto end = authority.data() + authority.size();
        const auto [ptr, ec] = std::from_chars(authority.data() + port + 1, end, number);
        if (ec != std::errc{} || ptr != end || !number || number > 65535) return false;
        authority = authority.substr(0, port);
    }
    if (authority.starts_with('[') && authority.ends_with(']')) {
        const auto ip = authority.substr(1, authority.size() - 2);
        return ip.find(':') != ip.npos && ip.find_first_not_of("0123456789abcdefABCDEF:.") == ip.npos;
    }
    if (authority.empty() || authority.size() > 253 || authority.ends_with('.')) return false;
    while (!authority.empty()) {
        const auto label = authority.substr(0, authority.find('.'));
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (const char c : label) if (!alnum(c) && c != '-') return false;
        if (label == authority) break;
        authority.remove_prefix(label.size() + 1);
    }
    return true;
}

std::string_view repository(std::string_view path) {
    if (!path.starts_with('/')) return {};
    path.remove_prefix(1);
    path = path.substr(0, path.find('?'));
    // Chinese prose can immediately follow an ASCII repository name. Preserve deeper file URLs.
    // 中文问题可能紧接在 ASCII 仓库名后面。保留指向具体文件的深层链接。
    const auto first = path.find('/');
    if (!first || first == path.npos || path.front() == '-' || path[first - 1] == '-') return {};
    for (const char c : path.substr(0, first)) if (!alnum(c) && c != '-') return {};
    std::size_t end = first + 1;
    while (end < path.size() && (alnum(path[end]) || "-_."sv.find(path[end]) != path.npos)) ++end;
    auto suffix = path.substr(end);
    if (suffix.starts_with('/')) suffix.remove_prefix(1);
    if (!suffix.empty()) {
        // The basic CJK ideograph range uses three UTF-8 bytes per character.
        // 基本中日韩统一表意文字区的每个字符均占三个 UTF-8 字节。
        const auto lead = suffix.substr(0, 3);
        if (suffix.find('/') != suffix.npos || lead < "\u4e00" || lead > "\u9fff") return {};
    }
    path = path.substr(0, end);
    if (path.ends_with(".git")) path.remove_suffix(4);
    if (path.size() <= first + 1 || path.substr(first + 1).find_first_not_of('.') == path.npos) return {};
    return path;
}

PromptUrl parse_link(std::string_view token, std::size_t scheme) {
    while (token.size() > scheme && ".,;!?*"sv.find(token.back()) != token.npos) token.remove_suffix(1);
    if (token.size() > 2048) throw std::invalid_argument("URL exceeds 2048 bytes.");
    if (!is_text(token) || unsafe_display(token) || token.find('\\') != token.npos)
        throw std::invalid_argument("Invalid characters in URL.");
    token = token.substr(0, token.find('#'));
    const auto rest = token.substr(scheme);
    const auto authority = rest.substr(0, rest.find_first_of("/?"));
    if (authority.find('@') != authority.npos) throw std::invalid_argument("Credentials in URLs are not supported.");
    if (!valid_authority(authority)) throw std::invalid_argument("Invalid URL host or port.");
    const auto prefix = token.substr(0, scheme + authority.size());
    PromptUrl result{std::string(prefix), {}};
    std::ranges::transform(result.url, result.url.begin(), lower);
    const auto path = token.substr(prefix.size());
    if (result.url == "https://github.com" || result.url == "https://www.github.com")
        result.github_repo = repository(path);
    if (result.github_repo.empty()) result.url += path;
    else result.url = "https://github.com/" + result.github_repo;
    return result;
}

} // namespace（匿名命名空间）

std::vector<PromptUrl> prompt_urls(std::string_view text) {
    std::vector<PromptUrl> links;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '`' || text.substr(i).starts_with("~~~")) {
            const auto start = i;
            while (i < text.size() && text[i] == text[start]) ++i;
            const auto marker = text.substr(start, i - start);
            const auto end = text.find(marker, i);
            if (end == text.npos) break;
            i = end + marker.size();
            continue;
        }
        const auto scheme = scheme_size(text.substr(i));
        if (!scheme || (i && (alnum(text[i - 1]) || "_+-.@/"sv.find(text[i - 1]) != text.npos))) {
            ++i;
            continue;
        }
        const auto size = link_end(text.substr(i));
        auto link = parse_link(text.substr(i, size), scheme);
        i += size;
        if (std::ranges::find(links, link.url, &PromptUrl::url) != links.end()) continue;
        if (links.size() == 4) throw std::invalid_argument("Too many URLs in prompt (maximum 4).");
        links.push_back(std::move(link));
    }
    return links;
}

} // namespace mint（命名空间结束）
