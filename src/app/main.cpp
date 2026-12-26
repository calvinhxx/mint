#include "application.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "cli/json_events.h"
#include "logging/log.h"

#include <exception>
#include <optional>
#include <string_view>
#include <utility>

namespace console = mint::console;
using mint::console::print;

namespace {

bool has_json_flag(int argc, const mint::CliChar* const argv[]) noexcept {
    // Detect JSONL mode before parsing so clients can read option errors before ready.
    // 解析前检测 JSONL 模式，让客户端在 ready 之前也能读取选项错误。
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
#ifdef _WIN32
        const std::wstring_view arg(argv[i]);
        if (arg == L"--") return false;
        if (arg == L"--json" || arg == L"--serve" || (i == 1 && arg == L"serve")) return true;
#else
        const std::string_view arg(argv[i]);
        if (arg == "--") return false;
        if (arg == "--json" || arg == "--serve" || (i == 1 && arg == "serve")) return true;
#endif
    }
    return false;
}

} // namespace（匿名命名空间）

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
#else
int main(int argc, char* argv[]) {
#endif
    // Keep the logging guard outside try so catch can flush error records before exit.
    // 将日志守卫放在 try 之外，确保 catch 块能够在退出前刷盘错误日志。
    const mint::logging::Guard log_guard(mint::logging::cli_options());
    bool json_mode = has_json_flag(argc, argv);
    try {
        console::initialize();
        auto cli = mint::parse_cli_options(argc, argv);
        json_mode = cli.json || cli.action == mint::CliAction::Serve;
        std::optional<console::TerminalOutput> terminal;
        if (!json_mode) terminal.emplace();
        return mint::app::run(std::move(cli));
    } catch (const std::exception& error) {
        MINT_LOG_ERROR(std::string("[cli] failed error=") + error.what());
        if (json_mode) mint::write_json_line(stdout, mint::format_json_error(error.what()));
        else print(stderr, std::string("mint: ") + error.what() + '\n');
        return 1;
    }
}
