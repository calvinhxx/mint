#include "cli/conversation.h"
#include "core/text.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "cli/diagnostics.h"
#include "cli/display.h"
#include "cli/invocation.h"
#include "model_controller.h"
#include "cli/web.h"
#include "runtime/agent_runtime.h"
#include "slash_commands.h"

#include <charconv>
#include <stdexcept>

namespace mint {
using console::print;

Conversation::CommandEffect Conversation::dispatch_command(std::string_view command, bool& stream) {
    const auto [verb, argument] = split_command(command);
    const auto* entry = find_command(command);
    if (!entry) {
        if (verb.size() > 1 && verb.front() == '/' && host_.extensions.expand_custom_command) {
            if (auto expanded = host_.extensions.expand_custom_command(verb.substr(1), argument)) {
                ask(std::move(*expanded), stream);
                return CommandEffect::Next;
            }
        }
        if (verb == "/jobs") print(stderr, "Background jobs are unavailable in this build.\n");
        else print(stderr, "Unknown command. Type /help for usage.\n");
        return CommandEffect::Next;
    }
    if (planning() && entry->requires_execution)
        throw std::runtime_error("Plan mode is read-only. Review the proposal or use /plan off.");
    const auto no_args = [&] {
        if (!argument.empty()) throw std::runtime_error("This command takes no arguments.");
    };
    switch (entry->id) {
    case CommandId::Model:
    case CommandId::Models: {
        const bool was_planning = planning();
        const auto switched = entry->id == CommandId::Model ? models_->model_command(argument)
                                                            : models_->models_command(argument);
        if (switched == ModelController::SwitchResult::Unchanged) return CommandEffect::Next;
        plan_only_ = was_planning;
        if (switched == ModelController::SwitchResult::KeptChat) {
            reset_session_views();
            if (durable_) {
                runtime_.save(automatic_session_name());
                print(stderr, "Durable session  " + runtime_.state().name + "\n");
            } else {
                print(stderr, "Autosave off. Use /save NAME to persist this chat.\n");
            }
            return CommandEffect::Next;
        }
        if (durable_) open(automatic_session_name(), true);
        else {
            reset_session_views();
            print(stderr, "Autosave off.\n");
        }
        return CommandEffect::ClearHistory;
    }
    case CommandId::Connect:
    case CommandId::Providers: models_->providers_command(argument, entry->id == CommandId::Connect); break;
    case CommandId::Disconnect: {
        const auto [provider, action] = split_command(argument);
        if (provider.empty() || action != "keychain")
            throw std::runtime_error("Use /disconnect PROVIDER keychain.");
        if (provider != "openai" && provider != "anthropic" && provider != "google")
            throw std::runtime_error("Keychain requires an official openai, anthropic or google provider.");
        if (!host_.preferences.delete_provider_key || !host_.preferences.change_model_preference)
            throw std::runtime_error("System credential store is unavailable on this host.");
        const auto store = host_.preferences.keychain_name.empty()
                               ? std::string("system credential store")
                               : host_.preferences.keychain_name;
        host_.preferences.delete_provider_key(provider);
        models_->set_keychain_provider(provider, false);
        host_.preferences.change_model_preference("unkeychain", provider, {});
        print(stderr, "Removed " + std::string(provider) + " API key from " + store + ".\n");
        break;
    }
    case CommandId::Doctor: models_->doctor_command(argument); break;
    case CommandId::Config:
    case CommandId::Permissions: settings_command(verb, argument); break;
    case CommandId::Instructions: instructions_command(argument); break;
    case CommandId::Context: context_command(argument); break;
    case CommandId::Trace: trace_command(argument); break;
    case CommandId::Continue: continue_command(argument, stream); break;
    case CommandId::Plan: plan_command(argument, stream); break;
    case CommandId::Checks:
        no_args();
        if (host_.workspace.verification_commands) print(stderr, format_checks(host_.workspace.verification_commands()));
        break;
    case CommandId::Review: review_command(argument, stream); break;
    case CommandId::Changes: changes_command(argument); break;
    case CommandId::Timeline: return timeline_command(argument);
    case CommandId::Preview: preview_command(argument); break;
    case CommandId::View: display_.view(argument); break;
    case CommandId::Skill: skill_command(argument); break;
    case CommandId::Agent: agent_command(argument); break;
    case CommandId::Attach: attach_command(argument); break;
    case CommandId::Paste: no_args(); paste_command(); break;
    case CommandId::EditPrompt: edit_prompt_command(argument); break;
    case CommandId::Mcp:
        no_args();
        print(stderr, host_.extensions.list_mcp ? host_.extensions.list_mcp() : "No MCP servers connected.\n");
        break;
    case CommandId::Lsp:
        no_args();
        print(stderr, host_.extensions.list_lsp ? host_.extensions.list_lsp() : "No LSP servers connected.\n");
        break;
    case CommandId::Jobs: jobs_command(argument); break;
    case CommandId::Checkpoints:
    case CommandId::Diff:
    case CommandId::Undo: checkpoint_command(verb, argument); break;
    case CommandId::Sessions:
    case CommandId::Save:
    case CommandId::Fork:
    case CommandId::Export: session_command(verb, argument); break;
    case CommandId::Resume: return resume_command(argument);
    case CommandId::Stream: {
        if (argument == "on" && !console::is_terminal(stdout))
            throw std::runtime_error("Streaming requires a terminal on stdout.");
        if (argument == "on" || argument == "off") stream = argument == "on";
        else if (!argument.empty()) throw std::runtime_error("Use /stream, /stream on or /stream off.");
        print(stderr, stream ? "Streaming on.\n" : "Streaming off.\n");
        break;
    }
    case CommandId::Reasoning: models_->reasoning_command(argument); break;
    case CommandId::Thinking: {
        if (argument == "on" || argument == "off") show_thinking_ = argument == "on";
        else if (!argument.empty()) throw std::runtime_error("Use /thinking, /thinking on or /thinking off.");
        print(stderr, show_thinking_ ? "Thinking display on.\n" : "Thinking display off.\n");
        break;
    }
    case CommandId::Skills: {
        if (!argument.empty()) throw std::runtime_error("Use /skills without arguments.");
        print(stderr, host_.extensions.list_skills ? host_.extensions.list_skills(active_skills_) : "No skills available.\n");
        break;
    }
    case CommandId::Agents: {
        if (!argument.empty()) throw std::runtime_error("Use /agents without arguments.");
        print(stderr, host_.extensions.list_agents ? host_.extensions.list_agents(active_agent_) : "No custom agents discovered.\n");
        break;
    }
    case CommandId::Commands: {
        no_args();
        print(stderr, host_.extensions.list_custom_commands
                          ? host_.extensions.list_custom_commands()
                          : "No custom commands discovered.\n");
        break;
    }
    case CommandId::Init: {
        if (!planning() && host_.permissions.capability_enabled && !host_.permissions.capability_enabled("edit")) {
            print(stderr, "Note: file edits are currently off. Draft will be printed; use /permissions edit on to write AGENTS.md.\n");
        }
        std::string prompt =
            "Inspect this repository's structure, build system, test suite, and coding conventions, "
            "then create or update a concise root AGENTS.md tailored to this codebase.\n"
            "Include: project overview, directory layout, exact build and test commands, key coding "
            "conventions, and important guardrails. Keep it factual, concise, and verified against "
            "existing files. Do not invent commands or paths you did not observe.\n";
        if (host_.workspace.verification_commands) {
            const auto checks = host_.workspace.verification_commands();
            if (!checks.empty()) {
                prompt += "\nDetected project verification checks:\n";
                for (const auto& check : checks) prompt += "- " + check + "\n";
            }
        }
        if (!argument.empty()) {
            prompt += "\nAdditional user notes: " + std::string(argument) + "\n";
        }
        ask(std::move(prompt), stream);
        break;
    }
    case CommandId::Clear:
        no_args();
        runtime_.clear();
        if (durable_) open(automatic_session_name(), true);
        else {
            reset_session_views();
            print(stderr, "History cleared. Autosave off.\n");
        }
        return CommandEffect::ClearHistory;
    case CommandId::Rewind:
        rewind_command(argument);
        break;
    case CommandId::History: no_args(); history(); break;
    case CommandId::Help: {
        no_args();
        const auto text = cli_help();
        if (!display_.screen().page("Mint help", text)) print(stdout, text);
        break;
    }
    case CommandId::Version: no_args(); print(stdout, version_banner()); break;
    case CommandId::Status: no_args(); show_status(true); break;
    case CommandId::Usage: no_args(); usage(true); break;
    case CommandId::Budget:
        no_args();
        print(stderr, format_budget(runtime_.run_usage(), runtime_.models().limits(), runtime_.max_steps()));
        if (host_.permissions.web) print(stderr, host_.permissions.web->search_usage());
        break;
    case CommandId::Exit: no_args(); return CommandEffect::Exit;
    case CommandId::Recall: break;
    }
    return CommandEffect::Next;
}

void Conversation::trace_command(std::string_view argument) {
    if (argument == "clear") {
        traces_.clear();
        print(stderr, "Traces cleared.\n");
    } else if (argument.empty()) {
        const auto* latest = traces_.latest();
        print(stderr, latest ? format_trace(*latest) : "No traces.\n");
    } else if (argument == "list") {
        if (!traces_.latest()) print(stderr, "No traces.\n");
        for (const auto& trace : traces_.turns()) print(stderr, format_trace(trace, true));
    } else {
        std::uint64_t id = 0;
        const auto end = argument.data() + argument.size();
        const auto [ptr, error] = std::from_chars(argument.data(), end, id);
        if (error != std::errc{} || ptr != end || !id) {
            print(stderr, "Use /trace, /trace ID, /trace list or /trace clear.\n");
            return;
        }
        const auto* selected = traces_.find(id);
        print(stderr, selected ? format_trace(*selected) : "Trace unavailable. Use /trace list.\n");
    }
}

} // namespace mint（命名空间结束）
