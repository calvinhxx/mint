#include "editing/worker_merge.h"
#include "checkpoints/checkpoint_archive.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <algorithm>
#include <string>
#include <vector>

namespace {
using namespace mint;
using test::check;

void merges(std::string_view base, std::vector<std::string> drafts, std::string_view expected) {
    std::ranges::sort(drafts);
    do {
        check(merge_worker_text(base, drafts) == expected);
    } while (std::next_permutation(drafts.begin(), drafts.end()));
}

void conflicts(std::string_view base, std::vector<std::string> drafts) {
    for (int i = 0; i < 2; ++i) {
        const auto message = test::expect_error([&] { merge_worker_text(base, drafts); });
        check(message.find("conflict") != message.npos);
        std::ranges::reverse(drafts);
    }
}

void independent_edits() {
    merges("old", {}, "old");
    merges("old", {"old", "", ""}, "");
    merges("", {"new\n", "new\n"}, "new\n");
    merges("a\nb\nc\n", {"A\nb\nc\n", "a\nB\nc\n", "a\nb\nC\n"}, "A\nB\nC\n");
    merges("甲\r\n乙\r\n丙", {"甲\r\n乙\r\n新", "一\r\n二\r\n丙"}, "一\r\n二\r\n新");
    merges("a\nb\nc\nd\ne\n", {"A\nb\nc\nd\nE\n", "a\nb\nC\nd\ne\n", "A\nb\nc\nd\ne\n"},
           "A\nb\nC\nd\nE\n");
    merges("a\nb\nc\nd\n", {"a\nc\nd\n", "top\na\nb\nc\nd\nbottom", "a\nb\nc\nD\n"},
           "top\na\nc\nD\nbottom");
    merges("a\nb\nc\n", {"a\nx\nb\nC\n", "a\nx\nb\nc\n", "A\nb\nc\n"}, "A\nx\nb\nC\n");
    merges("a\nb\nc\n", {"a\nc\n", "a\nB\nb\nc\n"}, "a\nB\nc\n");
    merges("a\nx\nx\nb\n", {"a\nx\nb\n", "a\nx\nb\n"}, "a\nx\nb\n");
}

void conflicting_edits() {
    conflicts("", {"new\n", "other\n"});
    conflicts("a\nb\nc\n", {"a\nB\nc\n", "a\nother\nc\n"});
    conflicts("a\nb\nc\n", {"a\nB\nC\n", "a\nb\nother\n"});
    conflicts("a\nb\nc\n", {"a\nc\n", "a\nother\nc\n"});
    conflicts("a\nb\nc\n", {"a\nx\nb\nc\n", "a\ny\nb\nc\n"});
    conflicts("a\nb\n", {"a\nx\nb\n", "a\nx\nB\n"});
    conflicts("a\nb\n", {"a\nx\nb\n", "A\nx\nb\n"});
    conflicts("a\nb\nc\nd\n", {"a\nd\n", "a\nb\nx\nc\nd\n"});
    conflicts("a\nb\n", {"a\nb", "a\nb\nc\n"});
    conflicts("a\nx\nx\nb\n", {"a\nx\nb\n", "a\nx\nY\nb\n"});
    conflicts("a\nx\nb\n", {"a\nx\nx\nb\n", "a\nY\nb\n"});
}

void limits() {
    std::string base, draft;
    for (std::size_t i = 0; i <= CheckpointArchive::max_hunks; ++i) {
        base += "a\nb\n";
        draft += "A\nb\n";
    }
    conflicts(base, {draft, "top\n" + base});
    const auto large = std::string(CheckpointArchive::max_file / 2, 'x') + "\n";
    conflicts("a\nb\n", {large + "b\n", "a\n" + large});
    conflicts("a\n", {large + large});
    unsigned polls = 0;
    try {
        merge_worker_text("a\nb\n", {"A\nb\n", "a\nB\n"}, [&] { return ++polls > 1; });
        check(false);
    } catch (const Cancelled&) {}
    check(polls > 1);
}

} // namespace（匿名命名空间）

int main() {
    independent_edits();
    conflicting_edits();
    limits();
}
