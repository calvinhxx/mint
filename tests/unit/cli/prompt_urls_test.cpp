#include "cli/prompt_urls.h"
#include "support/check.h"

#include <stdexcept>
#include <string>

namespace {
using mint::prompt_urls;
using mint::test::check;

void reject(std::string_view text) {
    try {
        prompt_urls(text);
    } catch (const std::invalid_argument&) {
        return;
    }
    check(false, "Expected invalid URL input");
}
} // namespace（匿名命名空间）

int main() {
    check(prompt_urls("Search for a URL in README.md and https_client.cpp").empty());
    check(prompt_urls("prefixhttps://example.org or ftp://example.org").empty());
    check(prompt_urls("Use `https://example.org`\n```cpp\n// https://example.org/code\n```").empty());
    check(prompt_urls("~~~\nhttps://example.org\n~~~").empty());

    const auto repo = prompt_urls("https://github.com/calvinhxx/Fluent-Qt这是一个什么项目？");
    check(repo.size() == 1 && repo[0].github_repo == "calvinhxx/Fluent-Qt");
    check(repo[0].url == "https://github.com/calvinhxx/Fluent-Qt");
    const auto same = prompt_urls("见 [仓库](HTTPS://WWW.GITHUB.COM/Owner/Repo_1.2.git/?tab=readme#intro)，"
                                  "还有 <https://github.com/Owner/Repo_1.2/>。https://github.com/Owner/Repo_1.2/是什么？");
    check(same.size() == 1 && same[0].url == "https://github.com/Owner/Repo_1.2");
    check(same[0].github_repo == "Owner/Repo_1.2");
    for (const auto url : {"https://github.com.example.org/a/b", "https://notgithub.com/a/b",
                           "https://github.com/a/b/issues/3", "https://github.com/a/b/blob/main/中文.md",
                           "https://github.com/a/café", "https://github.com/a/b中文/blob/main/README.md",
                           "https://github.com:8443/a/b", "http://github.com/a/b"}) {
        const auto ordinary = prompt_urls(url);
        check(ordinary.size() == 1 && ordinary[0].url == url && ordinary[0].github_repo.empty());
    }

    const auto links = prompt_urls("参考[文档](https://EXAMPLE.org/wiki/A_(B)?x=1#top)，"
                                   "https://example.org/文档。http://127.0.0.1:8080/page,https://example.org/文档");
    check(links.size() == 3);
    check(links[0].url == "https://example.org/wiki/A_(B)?x=1");
    check(links[1].url == "https://example.org/文档");
    check(links[2].url == "http://127.0.0.1:8080/page");

    for (const auto invalid : {"https://user:password@example.org", "https://github.com@example.org/a/b",
                               "https:///missing", "https://bad..host/", "https://example.org:65536/path",
                               "https://example.org/\x1b[31m", "https://example.org/\u202e", "https://bad\\host/"})
        reject(invalid);
    const std::string four = "https://a.test https://b.test https://c.test https://d.test";
    check(prompt_urls(four + " https://a.test").size() == 4);
    reject(four + " https://e.test");
    const std::string full = std::string("https://a.test/").append(2048 - 15, 'x');
    check(prompt_urls(full)[0].url.size() == 2048);
    reject(full + "x");
}
