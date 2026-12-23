#include "cli/diagnostics.h"
#include "build_info.h"
#include "terminal/terminal_input.h"

#include <string_view>

namespace mint {

std::string version_banner() {
    std::string result = "Mint ";
    result += build::version;
    if constexpr (build::revision[0]) result += std::string(" +") + build::revision;
    const auto* system = std::string_view(build::system) == "Darwin" ? "macOS" : build::system;
    return result + " (" + system + " " + build::architecture + ")\n";
}

std::string cli_diagnostics() {
    auto report = version_banner();
    report += "Build  ";
    if constexpr (sizeof(MINT_BUILD_CONFIG) > 1) report += MINT_BUILD_CONFIG "  ";
    report += build::compiler;
    report += "\nCompiled tools  edit=";
    report += build::edit ? "yes" : "no";
    report += "  shell=";
    report += build::shell ? "yes" : "no";
    return report + "\n" + TerminalInput::diagnostics() + "\n";
}

} // namespace mint（命名空间结束）
