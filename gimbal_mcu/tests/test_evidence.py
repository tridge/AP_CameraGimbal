"""Negative controls for the evidence runner and the resource checker."""
import contextlib
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from gimbal_mcu.boards.check_resources import ResourceError, assess, worst_stack
from gimbal_mcu.tests import evidence

BOARD = {"provenance": "test", "flash": {"length": 1100, "reserved": 100}, "ram": {"length": 600, "reserved": 100},
         "stack": {"thread_limit": 200, "interrupt_reserve": 50}, "timing": {"period_us": 1000, "reserved_us": 400}}


class ResultTest(unittest.TestCase):
    def outcome(self, body, required=("A",)):
        with tempfile.TemporaryDirectory() as root, mock.patch.dict(os.environ, {"GIMBAL_RUN_ID": "self-test"}), \
                mock.patch.object(evidence, "ROOT", Path(root)), \
                mock.patch.object(evidence, "source_state", return_value={}), \
                contextlib.redirect_stdout(io.StringIO()):
            code = evidence.run_task("x", required, body)
            return code, json.loads((Path(root) / "build/gimbal_mcu/self-test/x/report.json").read_text())

    def test_pass(self):
        code, report = self.outcome(lambda e: e.check("A", "ok", True))
        self.assertEqual((code, report["result"], report["first_failure"]), (0, "pass", None))

    def test_zero_checks(self):
        for required in (("A",), ()):
            code, report = self.outcome(lambda e: None, required)
            self.assertEqual((code, report["result"]), (1, "fail"))

    def test_missing_requirement(self):
        code, report = self.outcome(lambda e: e.check("A", "ok", True), ("A", "B"))
        self.assertEqual((code, report["result"]), (1, "fail"))
        self.assertIn("B", report["error"])

    def test_missing_tool(self):
        code, report = self.outcome(lambda e: e.tool("no-such-compiler"))
        self.assertEqual((code, report["result"]), (1, "blocked"))

    def test_failed_check(self):
        code, report = self.outcome(lambda e: [e.check("A", "ok", True), e.check("A", "bad", False, 1, 2)])
        self.assertEqual((code, report["result"]), (1, "fail"))
        self.assertEqual(report["first_failure"], {"id": "A", "test": "bad", "expected": 1, "observed": 2})

    def test_crash(self):
        code, report = self.outcome(lambda e: [e.check("A", "ok", True), e.run(["false"])])
        self.assertEqual((code, report["result"]), (1, "fail"))


class BudgetTest(unittest.TestCase):
    def status(self, flash=0, ram=0, stack=0, tick=0):
        return {row["name"]: row["status"] for row in assess(BOARD, {"flash": flash, "ram": ram}, stack, tick)}

    def test_equality_passes(self):
        # 250 static + 200 stack + 50 interrupt = 500 usable bytes.
        self.assertEqual(set(self.status(1000, 250, 200, 600).values()), {"pass"})

    def test_one_over_fails(self):
        self.assertEqual(self.status(1001, 250, 200, 600)["flash"], "fail")
        self.assertEqual(self.status(1000, 251, 200, 600)["ram"], "fail")
        self.assertEqual(self.status(1000, 250, 201, 600)["thread_stack"], "fail")
        self.assertEqual(self.status(1000, 250, 200, 601)["maximum_tick"], "fail")

    def test_missing_is_unverified(self):
        self.assertEqual(self.status(stack=None, tick=None),
                         {"flash": "pass", "ram": "unverified", "thread_stack": "unverified", "maximum_tick": "unverified"})

    def graph(self, text):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "x.ci"
            path.write_text(text)
            return worst_stack([path], "a", {"memcpy": 8})

    def test_stack_paths(self):
        nodes = "".join(f'node: {{ title: "{n}" label: "{n}\\nx.c:1\\n{s} bytes (static)" }}\n'
                        for n, s in (("a", 10), ("b", 20), ("c", 30)))
        edge = 'edge: {{ sourcename: "{}" targetname: "{}" }}\n'.format
        self.assertEqual(self.graph(nodes + edge("a", "b") + edge("a", "c")), 40)
        self.assertEqual(self.graph(nodes + edge("a", "b") + edge("b", "memcpy")), 38)
        for bad in (edge("a", "a"), edge("a", "unknown"), edge("a", "__indirect_call")):
            with self.assertRaises(ResourceError):
                self.graph(nodes + bad)
