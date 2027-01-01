# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# This source code is licensed under the MIT license found in the
# LICENSE file in the root directory of this source tree.

import contextlib
import io
import os
import shlex
import shutil
import signal
import sys
import tempfile
import time
import unittest
from typing import List
from unittest import mock

from pywatchman import watchman_make


# Records its pid, then keeps running until it is signalled.
CHILD = """
import os, signal, sys, time
if "ignore-term" in sys.argv:
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
with open(sys.argv[1], "a") as f:
    f.write("%d\\n" % os.getpid())
if "exit" not in sys.argv:
    while True:
        time.sleep(1)
"""


def is_running(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


@unittest.skipIf(os.name == "nt", "exercises POSIX process groups")
class RestartTargetTest(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.dir)
        self.pid_file = os.path.join(self.dir, "pids")
        script = os.path.join(self.dir, "child.py")
        with open(script, "w") as f:
            f.write(CHILD)
        self.child = " ".join(
            shlex.quote(arg) for arg in (sys.executable, script, self.pid_file)
        )

    def make_target(self, cmd: str) -> watchman_make.RestartTarget:
        target = watchman_make.RestartTarget("restart", cmd, ["**/*.py"])
        self.addCleanup(self.stop, target)
        return target

    def execute(self, target: watchman_make.RestartTarget) -> None:
        with contextlib.redirect_stderr(io.StringIO()):
            target.execute()

    def stop(self, target: watchman_make.RestartTarget) -> str:
        with contextlib.redirect_stderr(io.StringIO()) as err:
            target.stop()
        return err.getvalue()

    def wait_for_pids(self, count: int) -> List[int]:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if os.path.exists(self.pid_file):
                with open(self.pid_file) as f:
                    pids = [int(line) for line in f.read().split()]
                if len(pids) >= count:
                    return pids
            time.sleep(0.02)
        self.fail("the command did not start %d time(s)" % count)

    def test_starts_without_a_change(self) -> None:
        target = self.make_target(self.child)
        self.execute(target)
        (pid,) = self.wait_for_pids(1)
        self.assertTrue(is_running(pid))

        # Nothing changed, so the command is left alone.
        self.execute(target)
        self.assertTrue(is_running(pid))
        self.assertEqual(self.wait_for_pids(1), [pid])

        self.assertEqual(self.stop(target), "")
        self.assertFalse(is_running(pid))

    def test_change_replaces_the_command(self) -> None:
        target = self.make_target(self.child)
        self.execute(target)
        (first,) = self.wait_for_pids(1)

        target.triggered = True
        self.execute(target)
        _, second = self.wait_for_pids(2)
        self.assertFalse(is_running(first))
        self.assertTrue(is_running(second))

    def test_stops_every_process_in_the_group(self) -> None:
        # The shell stays around as the parent of both processes.
        target = self.make_target("%s & %s & wait" % (self.child, self.child))
        self.execute(target)
        pids = self.wait_for_pids(2)

        self.assertEqual(self.stop(target), "")
        self.assertEqual([is_running(pid) for pid in pids], [False, False])

    def test_stops_a_process_that_outlived_the_shell(self) -> None:
        target = self.make_target("%s &" % self.child)
        self.execute(target)
        (pid,) = self.wait_for_pids(1)
        target.proc.wait()

        self.assertEqual(self.stop(target), "")
        self.assertFalse(is_running(pid))

    def test_kills_a_command_that_ignores_sigterm(self) -> None:
        target = self.make_target(self.child + " ignore-term")
        self.execute(target)
        (pid,) = self.wait_for_pids(1)

        with mock.patch.object(target, "STOP_TIMEOUT", 0.2):
            self.assertEqual(self.stop(target), "")
        self.assertFalse(is_running(pid))

    def test_interrupted_stop_kills_the_command(self) -> None:
        target = self.make_target(self.child + " ignore-term")
        self.execute(target)
        self.wait_for_pids(1)
        proc = target.proc

        interrupt = mock.patch.object(
            watchman_make.time, "sleep", side_effect=KeyboardInterrupt
        )
        with interrupt, self.assertRaises(KeyboardInterrupt):
            self.stop(target)
        self.assertEqual(proc.wait(30), -signal.SIGKILL)
        self.assertIsNone(target.proc)

    def test_command_that_exited_is_started_again(self) -> None:
        target = self.make_target(self.child + " exit")
        self.execute(target)
        self.wait_for_pids(1)
        target.proc.wait()

        target.triggered = True
        self.execute(target)
        self.assertEqual(len(self.wait_for_pids(2)), 2)


class RestartArgumentsTest(unittest.TestCase):
    def assert_usage_error(self, args: List[str], message: str) -> None:
        err = io.StringIO()
        with mock.patch.object(sys, "argv", ["watchman-make"] + args):
            with contextlib.redirect_stderr(err):
                with self.assertRaises(SystemExit) as ctx:
                    watchman_make.main()
        self.assertEqual(ctx.exception.code, 2)
        self.assertIn(message, err.getvalue())

    def test_restart_cannot_be_combined(self) -> None:
        for other in (["--run", "true"], ["-t", "all"]):
            with self.subTest(other=other):
                self.assert_usage_error(
                    ["-p", "*.c"] + other + ["-p", "*.c", "--restart", "true"],
                    "--restart cannot be combined with --target or --run",
                )

    def test_restart_requires_patterns(self) -> None:
        self.assert_usage_error(
            ["--restart", "true"], "no patterns were specified for --restart"
        )


if __name__ == "__main__":
    unittest.main()
