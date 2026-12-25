#include "input/input_editor.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "support/check.h"

namespace {
using namespace mint;
using Key = TerminalInput::Key;
using Action = InputEditor::Action;

using mint::test::check;

void completion() {
    const auto [verb, argument] = split_command(" \t/jobs  \trun   printf 'two  spaces'   ");
    check(verb == "/jobs" && argument == "run   printf 'two  spaces'");
    check(split_command(argument).argument == "printf 'two  spaces'");
    check(split_command(" \t ").verb.empty() && split_command("/help \t").argument.empty());
    const InputHistory history;
    InputEditor editor(history);
    const auto help = cli_help();
    for (const auto& item : slash_commands()) {
        check(help.find(item.name) != help.npos);
        check(find_command(item.name) == &item);
        editor.handle({Key::Clear});
        editor.handle({Key::Text, std::string(item.name)});
        check(editor.handle({Key::Enter}) == Action::Submit);
    }
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/ex"});
    check(editor.suggestions().size() == 2 && editor.suggestions()[0].name == "/exit");
    check(editor.handle({Key::Tab}) == Action::Edit && editor.text() == "/exit");
    check(editor.handle({Key::Enter}) == Action::Submit);
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/exp"});
    check(editor.handle({Key::Tab}) == Action::Edit && editor.text() == "/export ");
    editor.handle({Key::Clear});
    editor.handle({Key::Text, " /mo"});
    check(editor.suggestions().size() == 2 && editor.suggestions()[0].name == "/model");
    editor.handle({Key::Up});
    check(editor.selected() == 1);
    check(editor.handle({Key::Tab}) == Action::Edit && editor.text() == " /models");
    editor.handle({Key::Text, " re"});
    check(editor.handle({Key::Enter}) == Action::Edit && editor.text() == " /models refresh");
    check(editor.handle({Key::Enter}) == Action::Submit);
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/res"});
    editor.handle({Key::Tab});
    check(editor.text() == "/resume " && editor.suggestions().empty());
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/ins"});
    editor.handle({Key::Tab});
    check(editor.text() == "/instructions");
    editor.handle({Key::Text, " of"});
    editor.handle({Key::Tab});
    check(editor.text() == "/instructions off");
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/instructions sc"});
    editor.handle({Key::Tab});
    check(editor.text() == "/instructions scope " && editor.suggestions().empty());
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/context k"});
    editor.handle({Key::Tab});
    check(editor.text() == "/context keep " && editor.suggestions().empty());
    check(help.find("/context keep N") != help.npos);
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/context mode "});
    check(editor.suggestions().size() == 2);
    editor.handle({Key::Text, "s"});
    check(editor.handle({Key::Tab}) == Action::Edit && editor.text() == "/context mode semantic");
    check(editor.handle({Key::Enter}) == Action::Submit);
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/context mode lo"});
    editor.handle({Key::Tab});
    check(editor.text() == "/context mode local");
    check(help.find("--summary MODE") != help.npos && help.find("MINT_SUMMARY_USD") != help.npos);
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/tr"});
    editor.handle({Key::Escape});
    check(editor.suggestions().empty() && editor.text() == "/tr");
    editor.handle({Key::Tab});
    check(editor.text() == "/trace");
    editor.handle({Key::Tab});
    check(editor.text() == "/trace " && editor.suggestions().size() == 2);
    editor.handle({Key::Down});
    editor.handle({Key::Tab});
    editor.handle({Key::Tab});
    check(editor.text() == "/trace clear");
    editor.handle({Key::Newline});
    editor.handle({Key::Text, "/mo"});
    check(editor.suggestions().empty());

    // Verify @file fuzzy completion triggers and replaces only the active token.
    // 验证 @file 模糊补全触发并仅替换当前正在输入的词。
    InputEditor path_editor(history, [](std::string_view query, std::size_t) {
        if (query == "ed") return std::vector<std::string>{"src/edit.cpp", "src/editor.h"};
        if (query == "Mak") return std::vector<std::string>{"Makefile"};
        return std::vector<std::string>{};
    });
    path_editor.handle({Key::Text, "check @ed"});
    check(path_editor.suggestions().size() == 2 && path_editor.suggestions()[0].name == "@src/edit.cpp");
    path_editor.handle({Key::Down});
    path_editor.handle({Key::Tab});
    check(path_editor.text() == "check @src/editor.h " && path_editor.suggestions().empty());
    path_editor.handle({Key::Text, "@Mak"});
    path_editor.handle({Key::Tab});
    check(path_editor.text() == "check @src/editor.h @./Makefile ");
}

void history() {
    InputHistory inputs;
    inputs.remember(" \n ");
    inputs.remember("old\ntext");
    inputs.remember("/usage");
    inputs.remember("/usage");
    check(inputs.size() == 2);
    InputEditor editor(inputs);
    editor.handle({Key::Text, "草稿!"});
    editor.handle({Key::Left});
    editor.handle({Key::Up});
    check(editor.text() == "/usage" && editor.suggestions().empty());
    editor.handle({Key::Backspace});
    editor.handle({Key::Up});
    check(editor.text() == "/usag" && editor.suggestions().size() == 1);
    editor.handle({Key::HistoryPrev});
    check(editor.text() == "old\ntext");
    editor.handle({Key::HistoryNext});
    check(editor.text() == "/usage");
    editor.handle({Key::Down});
    check(editor.text() == "草稿!" && editor.cursor() == editor.text().size() - 1);
    check(editor.handle({Key::Interrupt}) == Action::Discard);
    for (int i = 0; i < 505; ++i) inputs.remember(std::to_string(i));
    check(inputs.size() == 500 && inputs[0] == "5");
    const auto saved = inputs.snapshot();
    InputHistory reloaded;
    reloaded.load(saved);
    check(reloaded.size() == 500 && reloaded[0] == "5" && reloaded[499] == "504");
    inputs.remember(std::string(console::max_input, 'x'));
    inputs.remember(std::string(console::max_input, 'y'));
    check(inputs.size() == 2);
    inputs.clear();
    check(inputs.size() == 0);
}

void multiline() {
    InputHistory history;
    InputEditor editor(history);
    check(editor.handle({Key::Eof}) == Action::Exit);
    editor.handle({Key::Text, "两行\\"});
    check(editor.handle({Key::Enter}) == Action::Edit);
    editor.handle({Key::Text, "🙂留"});
    editor.handle({Key::Left});
    editor.handle({Key::Up});
    editor.handle({Key::Delete});
    editor.handle({Key::Down});
    editor.handle({Key::Backspace});
    check(editor.text() == "两\n留");
    editor.handle({Key::Backspace});
    check(editor.text() == "两留");
    editor.handle({Key::Eof});
    check(editor.text() == "两");
    editor.handle({Key::Paste, "\n\tcode;\n/usage"});
    check(editor.suggestions().empty() && editor.text() == "两\n\tcode;\n/usage");
    editor.handle({Key::Home});
    editor.handle({Key::KillEnd});
    editor.handle({Key::DeleteWord});
    check(editor.text() == "两\n\t");
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "keep"});
    editor.handle({Key::Paste, std::string(console::max_input, 'a')});
    check(editor.too_long() && editor.text() == "keep");
    editor.handle({Key::Paste, "\x1b[2J"});
    check(editor.text() == "keep");
    editor.handle({Key::Clear});
    editor.handle({Key::Text, "/mo"});
    check(!editor.suggestions().empty());
    check(editor.handle({Key::ExternalEditor}) == Action::ExternalEditor);
    editor.handle({Key::Paste, std::string(console::max_input, 'a')});
    check(editor.too_long());
    editor.set_text("updated\nprompt");
    check(editor.text() == "updated\nprompt" && editor.cursor() == editor.text().size() &&
          editor.suggestions().empty() && !editor.too_long());
}
} // namespace（匿名命名空间）

int main() {
    completion();
    history();
    multiline();
}
