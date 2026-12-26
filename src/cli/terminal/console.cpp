#include "console_backend.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <cerrno>
#include <stdexcept>

namespace mint::console {

bool confirm(Approval kind, std::string_view preview, const std::function<bool()>& cancelled) {
    return confirm_decision(kind, preview, cancelled).choice != ApprovalDecision::Choice::Deny;
}

namespace detail {

std::string_view approval_heading(Approval kind) {
    switch (kind) {
    case Approval::Edit: return "\n\n--- Mint change preview ---\n";
    case Approval::Undo: return "\n\n--- Mint undo preview ---\n";
    case Approval::Command:
    case Approval::LocalCommand:
    case Approval::Job: return "\n\n--- Mint command preview ---\n";
    case Approval::Web:
    case Approval::Search: return "\n--- Mint web access ---\n";
    }
    return {};
}

std::string_view approval_prompt(Approval kind) {
    switch (kind) {
    case Approval::Edit:
        return "f = this file for this session, t = all edits this turn, a = all edits this session"
               " · n REASON = decline with feedback\nApply this change? [y/N] ";
    case Approval::Command:
        return "t = this exact command for this turn, a = this exact command for this session"
               " · n REASON = decline with feedback\nRun this command? [run/N] ";
    case Approval::LocalCommand:
        return "run or t = once, a = this exact local ! command for this session"
               "\nRun this command? [run/N] ";
    case Approval::Job:
        return "a = this exact background command for this session"
               " · n REASON = decline with feedback\nRun this command? [run/N] ";
    case Approval::Undo: return "Undo this checkpoint? [undo/N] ";
    case Approval::Web: return "Fetch these links? [y/a/N] ";
    case Approval::Search: return "Search the web? [y/a/N] ";
    }
    return {};
}

ApprovalDecision approval_decision(Approval kind, std::string_view reply) {
    using Choice = ApprovalDecision::Choice;
    if (kind == Approval::Undo) return {reply == "undo" ? Choice::AllowOnce : Choice::Deny, {}};
    if (kind == Approval::Web || kind == Approval::Search) {
        if (reply == "y" || reply == "yes") return {Choice::AllowOnce, {}};
        if (reply == "a") return {Choice::AllowSession, {}};
        return {};
    }
    if (kind == Approval::Edit ? (reply == "y" || reply == "yes") : reply == "run")
        return {Choice::AllowOnce, {}};
    if (reply == "a" || reply == "always") return {Choice::AllowSession, {}};
    if (reply == "f" && kind == Approval::Edit) return {Choice::AllowFile, {}};
    if (reply == "t" && kind == Approval::LocalCommand) return {Choice::AllowOnce, {}};
    if (reply == "t" && kind != Approval::Job) return {Choice::AllowTurn, {}};
    // Accept "n <reason>" or "no <reason>" to pass concise rejection guidance back to the model.
    // 支持输入 "n <理由>" 或 "no <理由>"，将拒绝反馈传回给模型。
    std::string_view reason;
    if (reply.starts_with("n ")) reason = reply.substr(2);
    else if (reply.starts_with("no ")) reason = reply.substr(3);
    while (!reason.empty() && (reason.front() == ' ' || reason.front() == '\t')) reason.remove_prefix(1);
    while (!reason.empty() && (reason.back() == ' ' || reason.back() == '\t')) reason.remove_suffix(1);
    return {Choice::Deny, reason.empty() ? std::string{} : truncate_utf8(clean_output(reason), 256)};
}

std::mutex& stderr_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

const char* sgr_code(Style style) noexcept {
    switch (style) {
    case Style::Plain: return "";
    case Style::Bold: return "\x1b[1m";
    case Style::Dim: return "\x1b[2m";
    case Style::Red: return "\x1b[31m";
    case Style::Green: return "\x1b[32m";
    case Style::Yellow: return "\x1b[33m";
    case Style::Cyan: return "\x1b[36m";
    case Style::BoldCyan: return "\x1b[1;36m";
    }
    return "";
}

Style diff_style(std::string_view line) {
    if (line.starts_with("+++ ") || line.starts_with("--- ")) return Style::Bold;
    if (line.starts_with("@@ ")) return Style::Cyan;
    if (line.starts_with('+')) return Style::Green;
    if (line.starts_with('-')) return Style::Red;
    return Style::Plain;
}

std::string render(FILE* stream, std::string_view text, Style style, bool diff) {
    auto safe = clean_output(text, BareCarriageReturn::Placeholder);
    if (safe.empty() || (!diff && style == Style::Plain) || !supports_color(stream)) return safe;
    // Reset on every line, including output split across multiple streaming events.
    // 每行都重置样式，流式输出分多次到达时也不会污染下一行。
    std::string result;
    result.reserve(safe.size());
    std::string_view rest(safe);
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        const auto line = rest.substr(0, nl);
        const auto color = line.empty() ? Style::Plain : diff ? diff_style(line) : style;
        if (color != Style::Plain) result += sgr_code(color);
        result += line;
        if (color != Style::Plain) result += "\x1b[0m";
        if (nl == rest.npos) break;
        result += '\n';
        rest.remove_prefix(nl + 1);
    }
    return result;
}

bool write_bytes(FILE* stream, std::string_view bytes) {
    return std::fwrite(bytes.data(), 1, bytes.size(), stream) == bytes.size() && std::fflush(stream) == 0;
}

// Keep the end of a draft visible without cutting a UTF-8 code point.
// 显示输入草稿的末尾，不截断 UTF-8 码点。
std::string_view tail(std::string_view text, std::size_t columns) {
    std::size_t start = text.size();
    while (start) {
        auto index = start - 1;
        while (index && (text[index] & 0xc0) == 0x80) --index;
        const auto cells = start - index > 1 ? 2u : 1u;
        if (cells > columns) break;
        columns -= cells;
        start = index;
    }
    return text.substr(start);
}

bool write_frame(std::string_view bytes) {
    const std::lock_guard lock(stderr_mutex());
    return is_terminal(stderr) && write_terminal_unlocked(stderr, bytes);
}

void emit(FILE* stream, std::string_view text, Style style, bool diff) {
    const auto bytes = render(stream, text, style, diff);
    if (bytes.empty()) return;
    if (!is_terminal(stream)) {
        write_bytes(stream, bytes);
        return;
    }
    const std::lock_guard lock(stderr_mutex());
    write_terminal_unlocked(stream, bytes);
}

bool read_bytes(std::string& text, bool one_line) {
    text.clear();
    std::size_t size = 0;
    for (int ch; (ch = std::fgetc(stdin)) != EOF;) {
        if (++size > max_input) throw std::runtime_error("Input exceeds 1 MiB");
        if (ch == '\n') {
            if (text.ends_with('\r')) text.pop_back();
            if (one_line) return true;
        }
        text += static_cast<char>(ch);
    }
    if (std::ferror(stdin)) {
        const int err = errno;
        std::clearerr(stdin);
        if (err == EINTR) {
            check_cancelled(TurnInterrupt::cancelled);
            return false;
        }
        throw std::runtime_error("Cannot read stdin");
    }
    return !text.empty();
}

} // namespace detail（命名空间结束）

void print(FILE* stream, std::string_view text) { detail::emit(stream, text, Style::Plain, false); }

void print_styled(FILE* stream, Style style, std::string_view text) { detail::emit(stream, text, style, false); }

void print_diff(FILE* stream, std::string_view diff) { detail::emit(stream, diff, Style::Plain, true); }

void draw_status(std::string_view text) {
    if (supports_color(stderr)) detail::write_frame("\r\x1b[K" + detail::render(stderr, text, Style::Dim));
}

void clear_status() {
    if (supports_color(stderr)) detail::write_frame("\r\x1b[K");
}

} // namespace mint::console（命名空间结束）
