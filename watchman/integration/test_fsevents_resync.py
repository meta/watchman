# vim:ts=4:sw=4:et:
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# This source code is licensed under the MIT license found in the
# LICENSE file in the root directory of this source tree.

# pyre-unsafe


import json
import re
import os
import os.path
import sys
import time

from watchman.integration.lib import WatchmanTestCase


@WatchmanTestCase.expand_matrix
class TestFSEventsResync(WatchmanTestCase.WatchmanTestCase):
    def checkOSApplicability(self) -> None:
        if sys.platform != "darwin":
            self.skipTest("N/A unless macOS")

    def test_resync(self) -> None:
        root = self.mkdtemp()
        with open(os.path.join(root, ".watchmanconfig"), "w") as f:
            f.write(json.dumps({"fsevents_try_resync": True}))

        watch = self.watchmanCommand("watch", root)

        # On macOS, we may not always use fsevents
        if watch["watcher"] != "fsevents":
            return

        self.touchRelative(root, "111")
        self.assertFileList(root, [".watchmanconfig", "111"])

        res = self.watchmanCommand("query", root, {"fields": ["name"]})
        self.assertTrue(res["is_fresh_instance"])
        clock = res["clock"]

        dropinfo = self.watchmanCommand("debug-fsevents-inject-drop", root)
        self.assertTrue("last_good" in dropinfo, dropinfo)

        # We expect to see the results of these two filesystem operations
        # on our next query, and not see evidence of a recrawl
        os.unlink(os.path.join(root, "111"))
        self.touchRelative(root, "222")

        time.sleep(1)

        res = self.watchmanCommand(
            "query",
            root,
            {"since": clock, "expression": ["exists"], "fields": ["name"]},
        )
        self.assertFalse(res["is_fresh_instance"], res)
        self.assertTrue("warning" not in res, res)
        self.assertEqual(res["files"], ["222"])

    def _make_resync_root(self) -> str:
        root = self.mkdtemp()
        with open(os.path.join(root, ".watchmanconfig"), "w") as f:
            f.write(json.dumps({"fsevents_try_resync": True}))
        return root

    def _root_log_lines(self, root: str, needle: str) -> list:
        real = os.path.realpath(root)
        return [
            line
            for line in self.getServerLogContents()
            if real in line and needle in line
        ]

    def _resyncs_from_zero(self, root: str) -> list:
        pattern = re.compile(r"resync from last_good event 0(\s|$)")
        return [
            line
            for line in self._root_log_lines(root, "Lost sync")
            if pattern.search(line)
        ]

    def test_drop_before_any_event_recrawls(self) -> None:
        # A stream that has not delivered an event has no journal position to
        # resume from. Resyncing from event 0 makes fseventsd replay its entire
        # journal, which can take minutes, so watchman must recrawl instead.
        root = self._make_resync_root()
        watch = self.watchmanCommand("watch", root)
        if watch["watcher"] != "fsevents":
            return

        dropinfo = self.watchmanCommand("debug-fsevents-inject-drop", root)
        if dropinfo["last_good"] != 0:
            self.skipTest("the stream delivered an event before the drop")

        self.touchRelative(root, "111")
        self.assertWaitFor(
            lambda: self._root_log_lines(root, "falling back to a regular recrawl"),
            message="the drop falls back to a recrawl",
        )
        self.assertEqual([], self._resyncs_from_zero(root))

        # The stream keeps delivering events after the recrawl.
        self.touchRelative(root, "222")
        self.assertFileList(root, [".watchmanconfig", "111", "222"])

    def test_repeated_drops_keep_position_then_recrawl(self) -> None:
        # Each replay of the journal can itself lose sync. Every retry must
        # resume from the last good event, never from event 0, and after
        # three replays in a row that do not catch up watchman recrawls.
        root = self._make_resync_root()
        watch = self.watchmanCommand("watch", root)
        if watch["watcher"] != "fsevents":
            return

        self.touchRelative(root, "111")
        self.assertFileList(root, [".watchmanconfig", "111"])

        dropinfo = self.watchmanCommand("debug-fsevents-inject-drop", root, 4)
        last_good = dropinfo["last_good"]
        self.assertNotEqual(0, last_good)

        self.touchRelative(root, "222")
        self.assertWaitFor(
            lambda: self._root_log_lines(
                root, "during 3 journal replays in a row, falling back"
            ),
            message="the fourth drop falls back to a recrawl",
        )
        resyncs = self._root_log_lines(root, "Lost sync, so resync from")
        self.assertEqual(3, len(resyncs), resyncs)
        self.assertEqual([], self._resyncs_from_zero(root))

        # The stream keeps delivering events after the recrawl.
        self.touchRelative(root, "333")
        self.assertFileList(root, [".watchmanconfig", "111", "222", "333"])
