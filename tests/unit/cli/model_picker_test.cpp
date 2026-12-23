#include "input/model_picker.h"
#include "inference/model_catalog.h"
#include "support/check.h"

#if __has_include("providers/model_registry.h") || __has_include("session/session_store.h") || \
    __has_include("workspace/workspace.h") || __has_include("transport/http.h")
#error "The CLI exposed concrete adapters to its consumers"
#endif

namespace {
using namespace mint;
using mint::test::check;

ModelPicker::Entries entries(const std::vector<CatalogEntry>& models) {
    ModelPicker::Entries result;
    for (const auto& item : models) result.push_back(&item);
    return result;
}

void versions() {
    const std::vector<CatalogEntry> models{
        {"test-20260101", {}, {}}, {"test-mini", {}, {}}, {"test-2026-02-16", {}, {}},
        {"test", {}, {}}, {"test-pro", {}, {}}, {"test-2026-02-30", {}, {}},
        {"test-2026-03-01-extra", {}, {}}, {"test-mini-2024-02-29", {}, {}}};
    ModelPicker picker(entries(models), "test");
    check(picker.rows().size() == 5 && picker.selected() == &models[3] && picker.rows()[0].extra == 2);
    picker.expand(true);
    check(picker.rows().size() == 7 && picker.rows()[0].expanded);
    picker.move(1);
    check(picker.selected() == &models[2] && picker.rows()[1].child);
    picker.move(1);
    check(picker.selected() == &models[0]);
    picker.expand(false);
    check(picker.rows().size() == 5 && picker.selected() == &models[3]);
    picker.move(-1);
    check(picker.selected() == &models[6]);
    picker.move(1);
    picker.move(10);
    check(picker.cursor() == 4);
    picker.home();
    check(picker.cursor() == 0);
    picker.end();
    check(picker.cursor() == 4);
    picker.move(-10);
    check(picker.cursor() == 0);

    // A collapsed family must not switch the user off their pinned snapshot.
    // 折叠分组时不能让用户意外切离当前固定的快照。
    ModelPicker pinned(entries(models), "test-20260101");
    check(pinned.selected() == &models[0]);
    pinned.expand(true);
    check(pinned.selected() == &models[0] && pinned.cursor() == 2);
    pinned.expand(false);
    check(pinned.selected() == &models[0] && pinned.cursor() == 0);
    pinned.append("test");
    check(pinned.selected() == &models[3]);

    // A family without an alias still resolves to an ID supplied by the provider.
    // 没有无日期别名的分组仍指向服务商实际返回的 ID。
    ModelPicker dated({&models[0], &models[2]}, "other");
    check(dated.rows().size() == 1 && dated.selected() == &models[2]);
    dated.expand(true);
    dated.move(1);
    check(dated.selected() == &models[0]);
}

void search() {
    const std::vector<CatalogEntry> models{
        {"gpt-5.4-mini", {}, {}}, {"gpt-5.4-mini-2026-03-17", {}, {}},
        {"gpt-5.4", {}, {}}, {"小模型", {}, {}}};
    ModelPicker picker(entries(models), "gpt-5.4");
    check(picker.selected() == &models[2]);
    picker.append("5.4 MiNi");
    check(picker.rows().size() == 1 && picker.selected() == &models[0]);
    picker.append(" 03-17");
    check(picker.selected() == &models[1]);
    picker.append("X");
    picker.move(1);
    picker.expand(true);
    check(!picker.selected());
    picker.backspace();
    check(picker.selected() == &models[1]);
    picker.clear();
    check(picker.selected() == &models[2]);
    picker.append("gPt54Mini");
    check(picker.rows().size() == 1 && picker.selected() == &models[0]);
    picker.append(" 20260317");
    check(picker.selected() == &models[1]);
    picker.clear();
    picker.append("小模");
    picker.backspace();
    check(picker.query() == "小" && picker.selected() == &models[3]);
    for (const auto* invalid : {"\x1b[2J", "bad\n", "\xff", "\xe2\x80\xae"}) picker.append(invalid);
    picker.append(std::string(256, 'a'));
    check(picker.query() == "小");
    picker.clear();
    picker.append("gpt-5.4");
    check(picker.selected() == &models[2]);
}
} // namespace（匿名命名空间）

int main() {
    versions();
    search();
    const std::vector<std::string> providers{"openai", "google  Gemini", "anthropic  Messages"};
    SearchPicker picker(providers, 2);
    check(picker.cursor() == 2);
    picker.append("gEM");
    check(picker.rows().size() == 1 && picker.rows().front().group == 1);
    picker.clear();
    check(picker.cursor() == 2 && picker.label(picker.rows()[2]) == providers[2]);
}
