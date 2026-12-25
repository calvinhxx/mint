#include "cli/console.h"
#include "cli/conversation.h"
#include "commands/model_controller.h"
#include "cli/json_events.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "protocol/request.h"
#include "runtime/agent_runtime.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace mint {
namespace {

using protocol::Request;

// Wrap responses in a JSON-RPC 2.0 envelope only when requested, preserving flat JSONL v1.
// 仅在请求启用 JSON-RPC 2.0 时封装响应信封，保留扁平 JSONL v1 兼容性。
std::string wrap_result(const Request& req, std::string_view payload) {
    return req.jsonrpc ? format_jsonrpc_result(req.id, payload) : std::string(payload);
}

std::string wrap_error(const Request& req, std::string_view message, int code = -32603) {
    return req.jsonrpc ? format_jsonrpc_error(req.id, code, message) : format_json_error(message, req.id);
}

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    static constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char ch : text) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20 || ch == 0x7f) {
                out += "\\u00";
                out.push_back(hex[(ch >> 4) & 0x0f]);
                out.push_back(hex[ch & 0x0f]);
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

// Serialize discovered agent metadata without file paths, instructions body, or secrets.
// 序列化已发现的代理元信息，不包含文件路径、指令正文或敏感信息。
std::string format_agents_json(const std::vector<AgentProfile>& profiles, std::string_view request_id) {
    std::string out = "{\"schema_version\":" + std::to_string(protocol::schema_version);
    if (!request_id.empty()) out += ",\"request_id\":" + json_escape(request_id);
    out += ",\"type\":\"agents\",\"agents\":[";
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        if (i) out.push_back(',');
        out += "{\"name\":" + json_escape(clean_output(profiles[i].name));
        out += ",\"source\":" + json_escape(clean_output(profiles[i].source));
        out += ",\"description\":" + json_escape(clean_output(profiles[i].description));
        out.push_back('}');
    }
    out += "]}";
    return out;
}

std::string_view approval_kind_name(console::Approval kind) noexcept {
    switch (kind) {
    case console::Approval::Edit: return "edit";
    case console::Approval::LocalCommand:
    case console::Approval::Command: return "command";
    case console::Approval::Job: return "job";
    case console::Approval::Undo: return "undo";
    case console::Approval::Web: return "web";
    case console::Approval::Search: return "search";
    }
    return "edit";
}

struct Snapshot {
    std::string model;
    std::string session;
    std::size_t exchanges;
    std::string effort;
    bool thinking;
    PermissionSnapshot permissions;

    std::string status(std::string_view id, std::optional<ServerActivity> activity = {}) const {
        return format_json_status(model, session, exchanges, effort, thinking, id, activity, permissions);
    }
};

// Only the worker touches the conversation. The reader sees the last completed snapshot.
// 仅工作线程访问会话，读取线程只能查看最近一次完成的快照。
class Inbox {
public:
    explicit Inbox(Snapshot state, std::function<std::vector<AgentProfile>()> discover_agents = {})
        : state_(std::move(state)), discover_agents_(std::move(discover_agents)) {}

    void submit(Request req) {
        if (req.method == "agents/list") {
            // Serve read-only agent discovery outside the worker queue so it responds before and during active turns.
            // 在工作队列外响应只读代理发现请求，确保会话空闲和执行期间均能即时返回。
            {
                const std::lock_guard lock(mutex_);
                if (negotiation_ == Negotiation::Incompatible) {
                    write_json_line(stdout, wrap_error(req, "Initialize with a compatible schema version first.", -32600));
                    return;
                }
                negotiation_ = Negotiation::Running;
            }
            try {
                const auto profiles = discover_agents_ ? discover_agents_() : std::vector<AgentProfile>{};
                write_json_line(stdout, wrap_result(req, format_agents_json(profiles, req.id)));
            } catch (const std::exception& error) {
                write_json_line(stdout, wrap_error(req, error.what(), -32603));
            }
            return;
        }
        const std::lock_guard lock(mutex_);
        if (req.method == "initialize") {
            if (negotiation_ == Negotiation::Running) {
                write_json_line(stdout, wrap_error(req, "Initialize before sending other requests.", -32600));
                return;
            }
            if (std::ranges::find(req.versions, protocol::schema_version) == req.versions.end()) {
                negotiation_ = Negotiation::Incompatible;
                write_json_line(stdout, wrap_error(req, "No common schema version. Use versions [1].", -32600));
                return;
            }
            negotiation_ = Negotiation::Running;
            write_json_line(stdout, wrap_result(req, format_json_initialized(req.id, state_.permissions)));
            return;
        }
        if (negotiation_ == Negotiation::Incompatible) {
            write_json_line(stdout, wrap_error(req, "Initialize with a compatible schema version first.", -32600));
            return;
        }
        negotiation_ = Negotiation::Running;
        if (req.method == "status" && req.live) {
            write_json_line(stdout, wrap_result(req, state_.status(req.id, ServerActivity{
                active_.has_value(), active_ ? std::string_view(*active_) : std::string_view{},
                pending_.size(), cancelled_.load(),
                pending_approval_ ? std::string_view(pending_approval_->id) : std::string_view{}})));
            return;
        }
        if (req.method == "cancel") {
            cancel(req);
            return;
        }
        if (req.method == "approve") {
            resolve_approval(req);
            return;
        }
        if (pending_.size() >= protocol::max_pending) {
            write_json_line(stdout, wrap_error(req, "Request queue full. Wait for a result.", -32603));
            return;
        }
        if (req.method == "ask" && !req.id.empty() && (active_ == req.id || find_ask(req.id) != pending_.end())) {
            write_json_line(stdout, wrap_error(req, "Duplicate pending ask ID.", -32600));
            return;
        }
        pending_.push_back(std::move(req));
        ready_.notify_one();
    }

    console::ApprovalDecision request_approval(console::Approval kind, std::string_view target,
                                               std::string_view preview) {
        std::unique_lock lock(mutex_);
        if (cancelled_.load() || closed_) throw Cancelled{};
        const auto id = "appr-" + std::to_string(++next_approval_id_);
        pending_approval_ = PendingApproval{id, kind};
        // Emit while holding mutex_ so live status and approve RPCs never observe an unannounced ID.
        // 持有 mutex_ 期间发送请求，避免实时状态或审批应答早于请求输出。
        write_json_line(stdout, format_json_approval_request(
            id, approval_kind_name(kind), preview,
            active_ ? std::string_view(*active_) : std::string_view{}, target));
        approval_ready_.wait(lock, [&] {
            return closed_ || cancelled_.load() || !pending_approval_ || pending_approval_->resolved;
        });
        const bool aborted = closed_ || cancelled_.load() || !pending_approval_ || !pending_approval_->resolved;
        auto decision = aborted ? console::ApprovalDecision{} : std::move(pending_approval_->decision);
        pending_approval_.reset();
        if (aborted) throw Cancelled{};
        return decision;
    }

    std::optional<Request> next(Snapshot state) {
        std::unique_lock lock(mutex_);
        state_ = std::move(state);
        active_.reset();
        pending_approval_.reset();
        cancelled_.store(false);
        ready_.wait(lock, [&] { return closed_ || !pending_.empty(); });
        if (pending_.empty()) return {};
        auto req = std::move(pending_.front());
        pending_.pop_front();
        if (req.method == "ask") active_ = req.id;
        return req;
    }

    bool cancelled() const noexcept { return cancelled_.load(); }

    void close() {
        const std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_one();
        approval_ready_.notify_all();
    }

private:
    enum class Negotiation { Optional, Incompatible, Running };
    Negotiation negotiation_ = Negotiation::Optional;
    struct PendingApproval {
        std::string id;
        console::Approval kind = console::Approval::Edit;
        bool resolved = false;
        console::ApprovalDecision decision{};
    };

    std::deque<Request>::iterator find_ask(std::string_view id) {
        return std::ranges::find_if(pending_, [&](const Request& req) {
            return req.method == "ask" && req.id == id;
        });
    }

    void resolve_approval(const Request& req) {
        if (req.approval_id.empty() || !pending_approval_ || pending_approval_->resolved ||
            pending_approval_->id != req.approval_id) {
            write_json_line(stdout, wrap_error(req, "No matching pending approval.", -32600));
            return;
        }
        using Choice = console::ApprovalDecision::Choice;
        console::ApprovalDecision decision;
        const auto kind = pending_approval_->kind;
        if (req.decision == "allow_once" || req.decision == "allow") {
            decision.choice = Choice::AllowOnce;
        } else if (req.decision == "allow_file") {
            if (kind != console::Approval::Edit) {
                write_json_line(stdout, wrap_error(req, "allow_file is only valid for edit approvals.", -32600));
                return;
            }
            decision.choice = Choice::AllowFile;
        } else if (req.decision == "allow_turn") {
            if (kind != console::Approval::Edit && kind != console::Approval::Command) {
                write_json_line(stdout, wrap_error(req, "allow_turn is not valid for this approval kind.", -32600));
                return;
            }
            decision.choice = Choice::AllowTurn;
        } else if (req.decision == "allow_session") {
            decision.choice = Choice::AllowSession;
        } else if (req.decision == "deny") {
            decision.choice = Choice::Deny;
            if (!req.reason.empty()) decision.reason = truncate_utf8(clean_output(req.reason), 256);
        } else {
            write_json_line(stdout, wrap_error(
                req, "Expected decision allow_once, allow_file, allow_turn, allow_session or deny.", -32600));
            return;
        }
        pending_approval_->decision = std::move(decision);
        pending_approval_->resolved = true;
        approval_ready_.notify_all();
        write_json_line(stdout, wrap_result(req, format_json_ok("approve", {}, {}, req.id)));
    }

    void cancel(const Request& req) {
        if (req.target_id.empty()) {
            write_json_line(stdout, wrap_error(req, "cancel requires a non-empty 'target_id'.", -32600));
            return;
        }
        if (active_ == req.target_id) {
            cancelled_.store(true);
            approval_ready_.notify_all();
        } else {
            const auto queued = find_ask(req.target_id);
            if (queued == pending_.end()) {
                write_json_line(stdout, wrap_error(req, "No active or queued ask with that ID.", -32600));
                return;
            }
            const auto cancelled_req = *queued;
            pending_.erase(queued);
            write_json_line(stdout, wrap_error(cancelled_req, "Cancelled before start.", -32603));
        }
        write_json_line(stdout, wrap_result(req, format_json_ok("cancel", {}, {}, req.id)));
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::condition_variable approval_ready_;
    std::deque<Request> pending_;
    Snapshot state_;
    const std::function<std::vector<AgentProfile>()> discover_agents_;
    std::optional<std::string> active_;
    std::uint64_t next_approval_id_ = 0;
    std::optional<PendingApproval> pending_approval_;
    std::atomic<bool> cancelled_{false};
    bool closed_ = false;
};

// Consume the rest of an oversized line without retaining it, including embedded nulls.
// 继续读取超长行的剩余内容但不保存，内嵌空字节也不会截断输入。
bool read_line(std::string& line) {
    line.clear();
    for (;;) {
        const int ch = std::fgetc(stdin);
        if (ch == EOF) {
            if (!std::ferror(stdin)) return !line.empty();
            if (errno != EINTR) throw std::runtime_error("Cannot read JSON requests.");
            std::clearerr(stdin);
            continue;
        }
        if (ch == '\n') return true;
        if (line.size() <= protocol::max_line_bytes) line.push_back(static_cast<char>(ch));
    }
}

std::optional<Request> receive(Inbox& inbox) {
    std::string line;
    while (read_line(line)) {
        if (line.size() <= protocol::max_line_bytes && line.find_first_not_of(" \t\r") == line.npos) continue;
        try {
            auto req = protocol::parse_request(line);
            if (req.schema && *req.schema != protocol::schema_version) {
                write_json_line(stdout, wrap_error(req, "Unsupported schema_version. Supported version is 1.", -32600));
                continue;
            }
            if (req.method == "shutdown") return req;
            inbox.submit(std::move(req));
        } catch (const protocol::RpcRequestError& error) {
            write_json_line(stdout, format_jsonrpc_error(error.id, error.code, error.what()));
        } catch (const std::exception& error) {
            write_json_line(stdout, format_json_error(error.what()));
        }
    }
    return {};
}

} // namespace（匿名命名空间）

int Conversation::serve() {
    const auto snapshot = [this] {
        return Snapshot{runtime_.models().primary().model, runtime_.state().name,
                        runtime_.state().session.history().size() / 2,
                        std::string(reasoning_effort_name(models_->effort())), show_thinking_, permissions()};
    };
    auto initial = snapshot();
    write_json_line(stdout, format_json_ready(initial.model, initial.session, initial.exchanges, initial.permissions));
    Inbox inbox(std::move(initial), host_.extensions.discover_agent_profiles);
    const auto execute = [&](Request& req) {
        if (req.method == "ask") {
            if (!req.prompt || req.prompt->find_first_not_of(" \t\r\n") == req.prompt->npos) {
                write_json_line(stdout, wrap_error(req, "ask requires a non-empty 'prompt' string.", -32600));
                return;
            }
            std::vector<Attachment> loaded;
            for (const auto& path : req.attachments) {
                if (!host_.workspace.load_attachment) throw std::runtime_error("Attachments are unavailable.");
                loaded.push_back(host_.workspace.load_attachment(path));
            }
            draft_.attachments = std::move(loaded);
            run_turn(std::move(*req.prompt), req.stream, req.expand_mentions,
                     req.jsonrpc ? Output::JsonRpc : Output::Json, planning() ? TaskMode::Plan : TaskMode::Run,
                     req.id, [&inbox] { return inbox.cancelled(); });
        } else if (req.method == "rewind") {
            const auto count = req.count.value_or(1);
            const auto remaining = runtime_.rewind(count);
            write_json_line(stdout, wrap_result(req, format_json_ok("rewind", remaining, count, req.id)));
        } else if (req.method == "reset") {
            runtime_.clear();
            reset_session_views();
            write_json_line(stdout, wrap_result(req, format_json_ok("reset", 0, std::nullopt, req.id)));
        } else if (req.method == "status") {
            write_json_line(stdout, wrap_result(req, snapshot().status(req.id)));
        } else {
            write_json_line(stdout, wrap_error(req, "Unknown method: " + req.method, -32600));
        }
    };

    std::optional<Request> shutdown;
    {
        // Clear the prompter only after the worker thread exits so &inbox stays valid.
        // 仅在工作线程退出后清除审批回调，确保 &inbox 引用始终有效。
        struct ClearPrompter {
            WorkspaceHost& host;
            ~ClearPrompter() {
                if (host.permissions.set_approval_prompter) host.permissions.set_approval_prompter({});
            }
        } clear_prompter{host_};
        if (host_.permissions.set_approval_prompter) {
            host_.permissions.set_approval_prompter([&inbox](console::Approval kind, std::string_view target,
                                                             std::string_view preview, const std::function<bool()>&) {
                return inbox.request_approval(kind, target, preview);
            });
        }
        std::thread worker([&] {
            while (auto req = inbox.next(snapshot())) {
                try {
                    execute(*req);
                } catch (const std::exception& error) {
                    write_json_line(stdout, wrap_error(*req, error.what(), -32603));
                } catch (...) {
                    write_json_line(stdout, wrap_error(*req, "Unknown request failure.", -32603));
                }
                draft_.attachments.clear();
            }
        });
        // Shutdown and EOF drain accepted work. No background thread ever blocks on the client's input.
        // 关闭和输入结束时处理完已接受的请求，后台线程不会阻塞在客户端输入上。
        struct Drain {
            Inbox& inbox;
            std::thread& worker;
            ~Drain() {
                inbox.close();
                worker.join();
            }
        } drain{inbox, worker};
        shutdown = receive(inbox);
    }
    if (shutdown) write_json_line(stdout, wrap_result(*shutdown, format_json_ok("shutdown", {}, {}, shutdown->id)));
    return 0;
}

} // namespace mint（命名空间结束）
