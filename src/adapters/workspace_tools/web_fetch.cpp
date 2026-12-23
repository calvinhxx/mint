#include "web_fetch.h"
#include "core/text.h"
#include "transport/http.h"

#include <cctype>
#include <stdexcept>

namespace mint {
namespace {
bool starts_ci(std::string_view text, std::size_t pos, std::string_view prefix) noexcept {
    if (pos + prefix.size() > text.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[pos + i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) return false;
    }
    return true;
}

std::size_t find_ci(std::string_view text, std::size_t pos, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > text.size()) return text.npos;
    for (std::size_t i = pos; i + needle.size() <= text.size(); ++i) {
        if (starts_ci(text, i, needle)) return i;
    }
    return text.npos;
}

bool is_block_tag(std::string_view raw_tag) noexcept {
    if (raw_tag.empty()) return false;
    if (raw_tag.front() == '/') raw_tag.remove_prefix(1);
    std::size_t end = 0;
    while (end < raw_tag.size() && std::isalnum(static_cast<unsigned char>(raw_tag[end]))) ++end;
    const auto name = raw_tag.substr(0, end);
    auto eq = [name](std::string_view target) noexcept {
        return name.size() == target.size() && starts_ci(name, 0, target);
    };
    return eq("p") || eq("br") || eq("div") || eq("li") || eq("tr") ||
           eq("h1") || eq("h2") || eq("h3") || eq("h4") || eq("h5") || eq("h6") ||
           eq("section") || eq("article") || eq("header") || eq("footer") || eq("main");
}

std::string html_to_text(std::string_view html) {
    std::string out;
    out.reserve(html.size());
    std::size_t i = 0;
    while (i < html.size()) {
        if (starts_ci(html, i, "<!--")) {
            const auto end = html.find("-->", i + 4);
            i = end == html.npos ? html.size() : end + 3;
            continue;
        }
        bool skipped_block = false;
        for (const std::string_view tag : {"script", "style", "noscript"}) {
            if (starts_ci(html, i, "<") && starts_ci(html, i + 1, tag)) {
                const auto after = i + 1 + tag.size();
                if (after < html.size() &&
                    (html[after] == '>' || std::isspace(static_cast<unsigned char>(html[after])) || html[after] == '/')) {
                    const std::string close_tag = "</" + std::string(tag);
                    const auto close = find_ci(html, after, close_tag);
                    if (close == html.npos) {
                        i = html.size();
                    } else {
                        const auto gt = html.find('>', close + close_tag.size());
                        i = gt == html.npos ? html.size() : gt + 1;
                    }
                    skipped_block = true;
                    break;
                }
            }
        }
        if (skipped_block) continue;
        if (html[i] == '<') {
            const auto gt = html.find('>', i + 1);
            if (gt == html.npos) break;
            if (is_block_tag(html.substr(i + 1, gt - i - 1)) && !out.empty() && out.back() != '\n')
                out.push_back('\n');
            i = gt + 1;
            continue;
        }
        if (html[i] == '&') {
            const auto semi = html.find(';', i + 1);
            if (semi != html.npos && semi - i <= 8) {
                const auto entity = html.substr(i, semi - i + 1);
                if (entity == "&amp;") { out.push_back('&'); i = semi + 1; continue; }
                if (entity == "&lt;") { out.push_back('<'); i = semi + 1; continue; }
                if (entity == "&gt;") { out.push_back('>'); i = semi + 1; continue; }
                if (entity == "&quot;") { out.push_back('"'); i = semi + 1; continue; }
                if (entity == "&#39;" || entity == "&apos;") { out.push_back('\''); i = semi + 1; continue; }
                if (entity == "&nbsp;") { out.push_back(' '); i = semi + 1; continue; }
            }
        }
        out.push_back(html[i++]);
    }
    // Collapse excessive consecutive blank lines.
    // 合并多余的连续空行。
    std::string compact;
    compact.reserve(out.size());
    int newlines = 0;
    for (const char ch : out) {
        if (ch == '\r') continue;
        if (ch == '\n') {
            if (++newlines <= 2) compact.push_back('\n');
        } else {
            newlines = 0;
            compact.push_back(ch);
        }
    }
    const auto first = compact.find_first_not_of(" \n\t");
    if (first == compact.npos) return {};
    compact.resize(compact.find_last_not_of(" \n\t") + 1);
    compact.erase(0, first);
    return compact;
}

std::string github_readme_url(const std::string& url, const std::string& repo) {
    // Only a matching canonical root may be mapped to a raw README on the default branch.
    // 仅将匹配的规范仓库根网址映射到默认分支的 README 原文。
    constexpr std::string_view valid = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
    const std::string_view path(repo);
    const auto separator = path.find('/');
    if (separator == path.npos || !separator || path.substr(0, separator).find_first_not_of(valid) != path.npos)
        throw std::invalid_argument("Invalid GitHub repository owner.");
    const auto name = path.substr(separator + 1);
    if (name.find_first_not_of('.') == name.npos ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != name.npos ||
        url != "https://github.com/" + repo)
        throw std::invalid_argument("Invalid GitHub repository URL.");
    return "https://raw.githubusercontent.com/" + repo + "/HEAD/README.md";
}

} // namespace（匿名命名空间）

bool web_fetch_available() noexcept { return true; }

std::string web_read_target(const std::string& url, const std::string& github_repo, bool allow_loopback) {
    const auto target = github_repo.empty() ? url : github_readme_url(url, github_repo);
    HttpClient::validate_public_url(target, github_repo.empty() && allow_loopback);
    return target;
}

std::string fetch_web_context(const std::string& url, const std::string& github_repo,
                              const std::function<bool()>& cancelled, bool allow_loopback) {
    const bool github = !github_repo.empty();
    const auto target = github ? github_readme_url(url, github_repo) : url;
    const auto res = HttpClient::fetch_public_text(target, 1024 * 1024, cancelled, !github && allow_loopback);
    const std::string source = github ? "GitHub README for " + github_repo : "web_fetch";
    if (res.status < 200 || res.status >= 300)
        throw std::runtime_error(source + " returned HTTP " + std::to_string(res.status) + ".");
    auto body = (res.content_type == "text/html" || res.content_type == "application/xhtml+xml")
                    ? html_to_text(res.body)
                    : res.body;
    if (!is_text(body) || body.find_first_not_of(" \t\r\n") == body.npos)
        throw std::runtime_error(source + " returned no readable UTF-8 text.");
    body = truncate_utf8(clean_output(body), 16 * 1024, "\n[output truncated]");
    return (github ? source + "\n" : "") + "URL: " + target + "\nContent-Type: " +
           (res.content_type.empty() ? std::string("unknown") : res.content_type) + "\n\n" + body;
}

void add_web_fetch(ToolRegistry& tools, const WorkspaceApprovals& approvals) {
    tools.add_cancellable(
        {.name = "web_fetch",
         .description = "Read up to 16 KiB from a known public HTTPS page.",
         .parameters = {{"url", ParameterType::String, "Absolute HTTPS URL."}},
         .reusable = true, .parallel = !approvals.approve_web, .delegatable = false},
        [allow_loopback = approvals.web_allow_loopback, approve = approvals.approve_web](
                const auto& args, const auto& cancelled) {
            const auto& url = std::get<std::string>(args.at("url"));
            if (approve) {
                // Validate the exact URL before displaying it. No requests run while permission is pending.
                // 显示前先校验实际目标地址。等待批准时不发出请求。
                if (url.size() > 2048 || !is_text(url) || unsafe_display(url) || url.find('\\') != url.npos)
                    throw std::invalid_argument("Invalid web_fetch URL.");
                HttpClient::validate_public_url(url, allow_loopback);
                if (!approve(url))
                    throw std::runtime_error("Web access declined. Do not retry this link.");
            }
            return fetch_web_context(url, {}, cancelled, allow_loopback);
        });
}

} // namespace mint（命名空间结束）
