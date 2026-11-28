"""These tests run a file inside a live Python process that does not have an
agent of its own."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
import pyattach

# A process with a busy main thread and state in __main__, as a service written
# before the tooling looks. The process lets this test's gdb trace it; for any
# other process, --via with CAP_SYS_PTRACE gives that permission.
TARGET = r"""
import ctypes, sys, time
if sys.argv[1] == 'traceable':
    ctypes.CDLL(None).prctl(0x59616d61, ctypes.c_ulong(-1), 0, 0, 0)
counter = 0
print('ready', flush=True)
while True:
    counter += 1
    time.sleep(.02)
"""

PROBE = r"""
import json, sys, threading
main = sys.modules['__main__']
with open(attach_args['out'], 'w') as out:
    json.dump({'thread': threading.current_thread() is threading.main_thread(),
               'counter': main.counter, 'name': __name__}, out)
"""


@unittest.skipUnless(shutil.which("gdb"), "gdb is required")
class PyAttach(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="pyattach-test-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        (self.root / "target.py").write_text(TARGET)
        (self.root / "probe.py").write_text(PROBE)
        (self.root / "fails.py").write_text("raise RuntimeError('fails on purpose')\n")

    def start(self, mode):
        log = (self.root / f"{mode}.log").open("w+")
        self.addCleanup(log.close)
        process = subprocess.Popen([sys.executable, "-u", str(self.root / "target.py"), mode],
                                   stdout=log, stderr=subprocess.STDOUT)
        self.addCleanup(lambda: (process.kill(), process.wait()))
        deadline = time.monotonic() + 10
        while "ready" not in (self.root / f"{mode}.log").read_text():
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.02)
        return process, log

    def wait_for(self, path):
        deadline = time.monotonic() + 10
        while not path.exists():
            self.assertLess(time.monotonic(), deadline, f"{path} did not appear")
            time.sleep(.02)
        return json.loads(path.read_text())

    def test_the_file_runs_in_the_main_thread_with_the_process_state(self):
        process, _ = self.start("traceable")
        out = self.root / "probe.json"
        result = pyattach.attach(process.pid, self.root / "probe.py", {"out": str(out)})
        self.assertTrue(result["scheduled"])
        seen = self.wait_for(out)
        self.assertEqual(seen["thread"], True)
        self.assertEqual(seen["name"], "__pyattach__")
        self.assertGreater(seen["counter"], 0)
        self.assertIsNone(process.poll())

    def test_a_failing_file_leaves_the_process_running(self):
        process, log = self.start("traceable")
        pyattach.attach(process.pid, self.root / "fails.py")
        deadline = time.monotonic() + 10
        while "fails on purpose" not in (self.root / "traceable.log").read_text():
            self.assertLess(time.monotonic(), deadline, "the failure was not reported")
            time.sleep(.02)
        time.sleep(.3)
        self.assertIsNone(process.poll())
        out = self.root / "after.json"
        pyattach.attach(process.pid, self.root / "probe.py", {"out": str(out)})
        self.assertTrue(self.wait_for(out)["thread"])

    def test_a_refused_attach_says_what_would_allow_it(self):
        scope = int(Path("/proc/sys/kernel/yama/ptrace_scope").read_text())
        if scope != 1 or os.geteuid() == 0:
            self.skipTest("needs kernel.yama.ptrace_scope 1 and a process without CAP_SYS_PTRACE")
        process, _ = self.start("private")
        with self.assertRaisesRegex(RuntimeError, "PR_SET_PTRACER.*--via"):
            pyattach.attach(process.pid, self.root / "probe.py", {"out": str(self.root / "never.json")})
        self.assertIsNone(process.poll())
        self.assertFalse((self.root / "never.json").exists())

    def test_the_bootstrap_fits_one_page(self):
        with self.assertRaisesRegex(ValueError, "--args"):
            pyattach.bootstrap(self.root / "probe.py", {"blob": "x" * pyattach.PAGE})


if __name__ == "__main__":
    unittest.main()
