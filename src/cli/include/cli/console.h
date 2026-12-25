#pragma once

#include <cstddef>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint::console {

inline constexpr std::size_t max_input = 1024 * 1024;

// Install the Ctrl+C handler for one active question and restore it before the next prompt.
// 仅在处理当前问题时安装 Ctrl+C 处理函数，下次显示提示符前恢复原来的处理函数。
class TurnInterrupt {
public:
    TurnInterrupt();
    ~TurnInterrupt();
    TurnInterrupt(const TurnInterrupt&) = delete;
    TurnInterrupt& operator=(const TurnInterrupt&) = delete;
    static bool cancelled() noexcept;

private:
#ifdef _WIN32
    bool registered_ = false;
#else
    void (*previous_)(int);
#endif
};

void initialize();
// Scope terminal output changes to the interactive CLI, including exceptions and early exits.
// 将终端输出模式的变更限制在交互式 CLI 内，异常和提前退出时也会还原。
class TerminalOutput {
public:
    TerminalOutput();
    ~TerminalOutput();
    TerminalOutput(const TerminalOutput&) = delete;
    TerminalOutput& operator=(const TerminalOutput&) = delete;

private:
#ifdef _WIN32
    struct SavedMode {
        void* handle{};
        unsigned long flags{};
    };
    SavedMode modes_[2]{};
#endif
};

bool is_terminal(FILE* stream = stdin);
void enable_approvals();
bool read_secret(std::string_view prompt, const std::function<void(std::string_view)>& consume);
enum class Approval { Edit, Command, Job, Undo, Web, Search, LocalCommand };
struct ApprovalDecision {
    enum class Choice { Deny, AllowOnce, AllowFile, AllowTurn, AllowSession };
    Choice choice = Choice::Deny;
    std::string reason;
};
using ApprovalPrompter = std::function<ApprovalDecision(
    Approval kind, std::string_view target, std::string_view preview,
    const std::function<bool()>& cancelled)>;
ApprovalDecision confirm_decision(Approval kind, std::string_view preview,
                                  const std::function<bool()>& cancelled);
bool confirm(Approval kind, std::string_view preview, const std::function<bool()>& cancelled);

inline auto approver(Approval kind) {
    return [kind](std::string_view preview) { return confirm(kind, preview, TurnInterrupt::cancelled); };
}

#ifdef _WIN32
std::string argument(const wchar_t* value);
#else
std::string argument(const char* value);
#endif

enum class Style { Plain, Bold, Dim, Red, Green, Yellow, Cyan, BoldCyan };

// Read one interactive line or a complete piped prompt, both in UTF-8.
// 交互时读取一行，使用管道时读取完整提示词，统一采用 UTF-8。
bool read_input(std::string& text);
bool can_queue_input();
std::optional<std::string> pending_line();
// Returns a zero-based index. Empty input, 0 or cancellation in line mode leaves no selection.
// 返回从零开始的下标；行输入为空、0 或取消时不选择任何条目。
std::optional<std::size_t> choose_menu(std::string_view title, const std::vector<std::string>& labels,
                                       std::size_t initial = 0, std::string_view hint = {});
bool supports_color(FILE* stream) noexcept;
void print(FILE* stream, std::string_view text);
void print_styled(FILE* stream, Style style, std::string_view text);
void print_diff(FILE* stream, std::string_view diff);
void draw_status(std::string_view text);
void clear_status();

} // namespace mint::console（命名空间结束）

namespace mint {

// An opt-in alternate screen. The terminal remains in line mode between input dialogs.
// 可选的备用屏幕。输入交互之间仍使用终端的行模式。
class ChatScreen {
public:
    explicit ChatScreen(bool enabled);
    ~ChatScreen();
    ChatScreen(const ChatScreen&) = delete;
    ChatScreen& operator=(const ChatScreen&) = delete;
    bool active() const noexcept { return active_; }
    void frame(std::string_view title, std::string_view status);
    void activity(std::string_view text);
    void refresh_input(std::size_t queued, bool paused, bool steering);
    bool page(std::string_view title, std::string_view text, bool diff = false) const;

private:
    void draw_activity();
    bool active_ = false;
    std::size_t rows_ = 0;
    std::string status_;
    std::string activity_;
    std::string input_;
    std::string controls_;
};

} // namespace mint（命名空间结束）
