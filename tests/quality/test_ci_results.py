"""Verify that an incomplete job cannot satisfy the CI matrix.
验证缺少实际测试的任务无法通过 CI 矩阵检查。
"""

import unittest
import xml.etree.ElementTree as ET

from tools.ci.check_test_results import errors, expected


def report(profile, platform, omit=None):
    suite = ET.Element("testsuite")
    for name in sorted(expected(profile, platform) - {omit}):
        ET.SubElement(suite, "testcase", name=name, status="run")
    return suite


class CoverageTest(unittest.TestCase):
    def test_required_cases(self):
        for platform, profile, required in (
            ("darwin", "desktop", "system_curl"),
            ("darwin", "core", "pipe"),
            ("linux", "desktop", "stdio_process"),
            ("win32", "desktop", "logging_host"),
            ("darwin", "desktop", "usage_display"),
            ("linux", "no-shell", "http"),
            ("linux", "desktop", "shell_cli"),
            ("win32", "desktop", "windows_console"),
            ("win32", "desktop", "provider_cli"),
            ("linux", "desktop", "worker_profiles"),
            ("win32", "desktop", "jsonrpc"),
            ("linux", "no-shell", "worker_plan"),
            ("linux", "no-shell", "editor"),
            ("linux", "core", "embedded_runtime"),
            ("linux", "core", "build_options"),
            ("win32", "core", "keychain"),
            ("linux", "core", "agents"),
            ("win32", "no-shell", "desktop"),
            ("win32", "no-shell", "mcp_client"),
            ("win32", "desktop", "session_sync"),
            ("win32", "desktop", "turn_journal"),
            ("win32", "no-shell", "undo_journal"),
        ):
            with self.subTest(platform=platform, profile=profile, required=required):
                self.assertFalse(list(errors(report(profile, platform), profile, platform)))
                self.assertIn("Missing tests: " + required, errors(report(profile, platform, required), profile, platform))

    def test_wrong_variant(self):
        suite = report("desktop", "linux")
        self.assertIn("shell_cli", " ".join(errors(suite, "no-shell", "linux")))
        self.assertIn("doctor", " ".join(errors(suite, "core", "linux")))
        self.assertNotIn("shell_cli", expected("desktop", "win32"))
        self.assertNotIn("windows_console", expected("desktop", "darwin"))
        extra = report("core", "linux")
        ET.SubElement(extra, "testcase", name="unregistered_new_test", status="run")
        self.assertIn("Unexpected tests: unregistered_new_test", errors(extra, "core", "linux"))

    def test_skips_failures_and_duplicates(self):
        for status in ("skipped", "failure", "error", "notrun", "duplicate"):
            with self.subTest(status=status):
                suite = report("desktop", "linux")
                case = suite.find("testcase[@name='doctor']")
                if status == "notrun":
                    case.set("status", "notrun")
                elif status == "duplicate":
                    suite.append(case)
                else:
                    ET.SubElement(case, status)
                self.assertIn("doctor", " ".join(errors(suite, "desktop", "linux")))
