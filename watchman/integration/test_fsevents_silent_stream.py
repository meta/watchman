# vim:ts=4:sw=4:et:
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# This source code is licensed under the MIT license found in the
# LICENSE file in the root directory of this source tree.

# pyre-unsafe


import os
import sys

import pywatchman
from watchman.integration.lib import WatchmanTestCase

COOKIE_TIMEOUT = "timed out waiting for cookie file"


@WatchmanTestCase.expand_matrix
class TestFSEventsSilentStream(WatchmanTestCase.WatchmanTestCase):
    def checkOSApplicability(self) -> None:
        if sys.platform != "darwin":
            self.skipTest("N/A unless macOS")

    def _names(self, root: str, sync_timeout_ms: int):
        res = self.watchmanCommand(
            "query", root, {"fields": ["name"], "sync_timeout": sync_timeout_ms}
        )
        return sorted(res["files"])

    def _names_or_none_on_cookie_timeout(self, root: str, sync_timeout_ms: int):
        try:
            return self._names(root, sync_timeout_ms)
        except pywatchman.CommandError as e:
            if COOKIE_TIMEOUT in str(e):
                return None
            raise

    def test_sync_recovers_after_stream_goes_silent(self) -> None:
        # When fseventsd exits and launchd restarts it, streams opened before
        # then deliver no more events and report no error. Every cookie sync on
        # such a root times out until watchman replaces the stream.
        root = self.mkdtemp()
        watch = self.watchmanCommand("watch", root)
        if watch["watcher"] != "fsevents":
            self.skipTest("requires the fsevents watcher")

        self.touchRelative(root, "111")
        self.assertFileList(root, ["111"])

        self.watchmanCommand("debug-fsevents-silence-stream", root)
        self.touchRelative(root, "222")

        # The silent stream cannot report a sync's cookie file. A short sync
        # timeout is not taken as proof that the stream is dead, so the stream
        # stays in place and the next sync times out too.
        for _ in range(2):
            self.assertIsNone(self._names_or_none_on_cookie_timeout(root, 1000))

        # A sync that waits 6 seconds without any event replaces the stream.
        self.assertIsNone(self._names_or_none_on_cookie_timeout(root, 6000))

        recovered, names = self.waitFor(
            lambda: self._names_or_none_on_cookie_timeout(root, 2000), timeout=30
        )
        self.assertTrue(
            recovered, "syncs still time out 30 seconds after the stream went silent"
        )
        self.assertEqual(["111", "222"], names)

        real = os.path.realpath(root)
        self.assertTrue(
            [
                line
                for line in self.getServerLogContents()
                if real in line and "so it was replaced" in line
            ],
            "the server log records that the stream was replaced",
        )

        # The replacement stream reports later changes.
        self.touchRelative(root, "333")
        self.assertFileList(root, ["111", "222", "333"])
