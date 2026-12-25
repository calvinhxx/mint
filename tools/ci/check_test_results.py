"""Verify the actual CTest results for the selected CI build.
按 CI 构建类型核对 CTest 的实际执行结果。
"""

import argparse
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


# These sets are independent of CMake's feature probes so missing tools cannot silently reduce coverage.
# 这些集合独立于 CMake 的能力探测，避免缺少工具时静默减少测试覆盖。
BASE = set("""
    build_options compatibility_boundaries quality_rules embedded_backend embedded_core embedded_runtime
    session summary undo_progress tool_registry agent backend plan scheduler parallel_cancel parallel_subagent task_board task_cancellation
    budget_unit context_policy provider runtime backend_routing event_bus execution_trace runtime_events
    parallel_events event_stream paths keychain desktop workspace skills agents workspace_tools edit checkpoint checkpoint_diff hunk_merge worker_merge worker_batch project_instructions
""".split())
CLI = set("""
    serve_cli jsonrpc worker_controls prompt_urls web_input web_search search_results mcp_http_cli headless_edit
    stdio_command http logging_host provider_usage gemini_usage input_reservation usage_display
    logging log_bridge logging_cli cli_options json_events json_cli output_schema output_schema_cli mcp_client lsp_client skills_cli mentions_cli user_config user_config_cli checkpoint_args input_editor model_picker trace_display tool_json model_capabilities
    model_pricing models_dev_cache models_dev_pricing model_registry session_store checkpoint_codec turn_journal undo_journal session_sync help
    cli build_info doctor discovery registry sessions budget context long_context semantic_summary project_context scoped_instructions plan_cli task_progress checks parallel_cli
    delegate_cli delegate_budget parallel_delegation durable_task worker_profiles worker_plan delegate_edit provider_cli provider_budget compatible chat_completions
    anthropic_cli anthropic_mixed parallel_mixed gemini_cli tls
""".split())
PTY = {"edit_cli", "checkpoint_cli", "checkpoint_resume", "checkpoint_crash", "undo_resume",
       "selective_undo", "cross_checkpoint_undo", "hunk_undo", "scoped_edit", "interactive", "editor", "web_permissions",
       "web_search_permissions",
       "instructions", "summary_controls", "context_compact", "session_lifecycle",
       "model", "picker", "reasoning", "trace", "anthropic_stream", "chat_stream", "gemini_stream", "markdown_stream", "run_budget"}


def expected(profile, platform):
    names = BASE.copy()
    if profile != "no-shell":
        names.update({"process", "pipe"})
        if profile != "core":
            names.update({"stdio_process", "mcp_cli", "lsp_cli"})
            names.update({"windows_shell"} if platform == "win32" else {
                "shell_cli", "verification_cli", "task_execution", "review_cli", "spill_jobs_cli", "hooks_cli"})
    if profile != "core":
        names.update(CLI)
        names.update({"windows_console", "windows_turn_input", "windows_tui"} if platform == "win32" else PTY)
        if platform == "darwin":
            names.add("system_curl")
    return names


def errors(report, profile, platform):
    required = expected(profile, platform)
    seen, failed = set(), set()
    for case in report.iter("testcase"):
        name = case.attrib["name"]
        if name in seen:
            yield f"Duplicate test name: {name}"
        seen.add(name)
        if case.get("status") != "run" or any(case.find(key) is not None for key in ("failure", "error", "skipped")):
            failed.add(name)
    for label, names in (("Missing", required - seen), ("Unexpected", seen - required),
                         ("Failed or skipped", failed)):
        if names:
            yield label + " tests: " + ", ".join(sorted(names))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=("desktop", "core", "no-shell"))
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    report = ET.parse(args.report).getroot()
    problems = list(errors(report, args.profile, sys.platform))
    if problems:
        sys.exit("\n".join(problems))
    print(f"Verified {len(list(report.iter('testcase')))} tests on {sys.platform} ({args.profile}).")


if __name__ == "__main__":
    main()
