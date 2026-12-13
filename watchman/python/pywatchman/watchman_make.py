# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# This source code is licensed under the MIT license found in the
# LICENSE file in the root directory of this source tree.

import argparse
import atexit
import os
import signal
import subprocess
import sys
import time

import pywatchman


STRING_TYPES = (str, bytes)


def patterns_to_terms(pats):
    # convert a list of globs into the equivalent watchman expression term
    if pats is None or len(pats) == 0:
        return ["true"]
    terms = ["anyof"]
    for p in pats:
        terms.append(["match", p, "wholename", {"includedotfiles": True}])
    return terms


class Target:
    """Base Class for a Target

    We track the patterns that we consider to be the dependencies for
    this target and establish a subscription for them.

    When we receive notifications for that subscription, we know that
    we should execute the command.
    """

    verb = "execute"

    def __init__(self, name, patterns, cmd):
        self.name = name
        self.patterns = patterns
        self.cmd = cmd
        self.triggered = False

    def start(self, client, root):
        query = {"expression": patterns_to_terms(self.patterns), "fields": ["name"]}
        watch = client.query("watch-project", root)
        if "warning" in watch:
            print("WARNING: ", watch["warning"], file=sys.stderr)
        root_dir = watch["watch"]
        if "relative_path" in watch:
            query["relative_root"] = watch["relative_path"]

        # get the initial clock value so that we only get updates
        query["since"] = client.query("clock", root_dir)["clock"]

        print(
            "# Changes to files matching %s will %s `%s`"
            % (" ".join(self.patterns), self.verb, self.cmd),
            file=sys.stderr,
        )
        client.query("subscribe", root_dir, self.name, query)

    def consumeEvents(self, client):
        data = client.getSubscription(self.name)
        if data is None:
            return
        for item in data:
            # We only want to trigger if files matched;
            # updates without a files list are metadata
            # such as state-enter/leave notices so we skip them
            if "files" in item:
                self.triggered = True
            if "canceled" in item:
                raise RuntimeError("Watch was cancelled")

    def execute(self):
        if not self.triggered:
            return
        self.triggered = False
        print("# Execute: `%s`" % self.cmd, file=sys.stderr)
        subprocess.call(self.cmd, shell=True)


class MakefileTarget(Target):
    """Represents a Makefile target that we'd like to build."""

    def __init__(self, name, make, targets, patterns):
        self.make = make
        self.targets = targets
        cmd = "%s %s" % (self.make, " ".join(self.targets))
        super(MakefileTarget, self).__init__(name, patterns, cmd)

    def __repr__(self):
        return "{make=%r targets=%r pat=%r}" % (self.make, self.targets, self.patterns)


class RunTarget(Target):
    """Represents a script that we'd like to run."""

    def __init__(self, name, runfile, patterns):
        self.runfile = runfile
        super(RunTarget, self).__init__(name, patterns, self.runfile)

    def __repr__(self):
        return "{runfile=%r pat=%r}" % (self.runfile, self.patterns)


class RestartTarget(Target):
    """Represents a long-running command that we keep running.

    The command is started right away, and is stopped and started again
    when we receive notifications for its subscription.
    """

    verb = "restart"

    # Seconds to wait for the command to exit after SIGTERM, and again after
    # SIGKILL.
    STOP_TIMEOUT = 5

    def __init__(self, name, cmd, patterns):
        super(RestartTarget, self).__init__(name, patterns, cmd)
        self.proc = None
        # Start the command without waiting for the first change.
        self.triggered = True

    def __repr__(self):
        return "{restart=%r pat=%r}" % (self.cmd, self.patterns)

    def execute(self):
        if not self.triggered:
            return
        self.triggered = False
        self.stop()
        print("# Start: `%s`" % self.cmd, file=sys.stderr)
        # A session of its own lets us signal every process the shell started.
        self.proc = subprocess.Popen(self.cmd, shell=True, start_new_session=True)

    def stop(self):
        if self.proc is None:
            return
        try:
            stopped = self.stop_tree() if os.name == "nt" else self.stop_group()
        finally:
            self.proc = None
        if not stopped:
            print("# Could not stop `%s`" % self.cmd, file=sys.stderr)

    def stop_tree(self):
        if self.proc.poll() is None:
            # /T also ends the processes that the shell started.
            subprocess.call(
                ["taskkill", "/F", "/T", "/PID", str(self.proc.pid)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                self.proc.wait(self.STOP_TIMEOUT)
            except subprocess.TimeoutExpired:
                return False
        return True

    def stop_group(self):
        # The shell leads the session, so its pid is also the process group id.
        pgid = self.proc.pid
        try:
            return self.group_exited(pgid, signal.SIGTERM) or self.group_exited(
                pgid, signal.SIGKILL
            )
        except (KeyboardInterrupt, SystemExit):
            # Do not leave the command behind when the wait is interrupted.
            try:
                os.killpg(pgid, signal.SIGKILL)
            except OSError:
                pass
            raise

    def group_exited(self, pgid, sig):
        """Signal the process group, then wait for all of its members to exit."""
        deadline = time.monotonic() + self.STOP_TIMEOUT
        while True:
            try:
                os.killpg(pgid, sig)
            except ProcessLookupError:
                return True
            except PermissionError:
                # macOS reports a group that only has zombies left this way.
                pass
            # Reap the shell so that it stops counting as a member of the group.
            self.proc.poll()
            if time.monotonic() > deadline:
                return False
            # From here on, only check whether the group still has members.
            sig = 0
            time.sleep(0.05)


def exit_on_signal(signum, frame):
    sys.exit(128 + signum)


class DefineTarget(argparse.Action):
    """argument parser helper to manage defining MakefileTarget instances."""

    def __init__(self, option_strings, dest, **kwargs):
        super(DefineTarget, self).__init__(option_strings, dest, **kwargs)

    def __call__(self, parser, namespace, values, option_string=None):
        targets = getattr(namespace, self.dest)
        if targets is None:
            targets = []
            setattr(namespace, self.dest, targets)

        if isinstance(values, STRING_TYPES):
            values = [values]

        if namespace.pattern is None or len(namespace.pattern) == 0:
            print("no patterns were specified for target %s" % values, file=sys.stderr)
            sys.exit(1)

        target = MakefileTarget(
            "target_%d" % len(targets), namespace.make, values, namespace.pattern
        )
        targets.append(target)

        # Clear out patterns between targets
        namespace.pattern = None


def check_root(desired_root):
    try:
        root = os.path.abspath(desired_root)
        os.chdir(root)
        return root
    except Exception as ex:
        print(
            "--root=%s: specified path is invalid: %s" % (desired_root, ex),
            file=sys.stderr,
        )
        sys.exit(1)


def main() -> None:
    parser = argparse.ArgumentParser(
        formatter_class=argparse.RawDescriptionHelpFormatter,
        description="""
watchman-make waits for changes to files and then invokes a build tool
(by default, `make`) or provided script to process those changes.
It uses the watchman service to efficiently watch the appropriate files.

Events are consolidated and settled before they are dispatched to your build
tool, so that it won't start executing until after the files have stopped
changing.

You can tell watchman-make about one or more build targets and dependencies
for those targets or provide a script to run.
watchman-make will then trigger the build for the given targets or
run the provided script as changes are detected.

For a command that keeps running, such as a development server, use --restart:
watchman-make starts it at startup and restarts it as changes are detected.

""",
    )
    parser.add_argument(
        "-t",
        "--target",
        nargs="+",
        type=str,
        action=DefineTarget,
        help="""
Specify a list of target(s) to pass to the make tool.  The --make and
--pattern options that precede --target are used to define the trigger
condition.
""",
    )
    parser.add_argument(
        "-s",
        "--settle",
        type=float,
        default=0.2,
        help="How long to wait to allow changes to settle before invoking targets",
    )
    parser.add_argument(
        "--make",
        type=str,
        default="make",
        help="""
The name of the make tool to use for the next --target.  The default is `make`.
You may include additional arguments; you are not limited to just the
path to a tool or script.
""",
    )
    parser.add_argument(
        "-p",
        "--pattern",
        type=str,
        nargs="+",
        help="""
Define filename matching patterns that will be used to trigger the next
--target definition, or the --run or --restart command.

The pattern syntax is wildmatch style; globbing with recursive matching
via '**'.

--pattern is reset to empty after each --target argument.
""",
    )
    parser.add_argument(
        "--root",
        type=str,
        default=".",
        help="""
Define the root of the project.  The default is to use the PWD.
All patterns are considered to be relative to this root, and the build
tool is executed with this location set as its PWD.
""",
    )
    parser.add_argument(
        "-r",
        "--run",
        type=str,
        help="""
The script that should be run when changes are detected
""",
    )
    parser.add_argument(
        "--restart",
        type=str,
        help="""
A long-running command, such as a development server, to keep running.  It is
started right away, and is stopped and started again when changes are detected.
Cannot be combined with --target or --run.
""",
    )
    parser.add_argument(
        "--connect-timeout",
        type=float,
        default=600,
        help="""
Initial watchman client connection timeout. It should be sufficiently large to
prevent timeouts when watchman is busy (eg. performing a crawl). The default
value is 600 seconds.
""",
    )
    args = parser.parse_args()

    if args.restart is not None:
        if args.target is not None or args.run is not None:
            parser.error("--restart cannot be combined with --target or --run")
        if not args.pattern:
            parser.error("no patterns were specified for --restart")

    if args.target is None and args.run is None and args.restart is None:
        print(
            "# No run script or targets were specified, nothing to do.", file=sys.stderr
        )
        sys.exit(1)

    if args.target is None:
        args.target = []
        if args.run is not None:
            args.target.append(RunTarget("RunTarget", args.run, args.pattern))
        if args.restart is not None:
            restart = RestartTarget("RestartTarget", args.restart, args.pattern)
            args.target.append(restart)
            # The command is outside our session, so stop it however we exit.
            atexit.register(restart.stop)
            for name in ("SIGTERM", "SIGHUP"):
                sig = getattr(signal, name, None)
                # Leave an ignored signal alone, as nohup relies on that.
                if sig is not None and signal.getsignal(sig) != signal.SIG_IGN:
                    signal.signal(sig, exit_on_signal)

    targets = {}
    client = pywatchman.client(timeout=args.connect_timeout)
    try:
        client.capabilityCheck(required=["cmd-watch-project", "wildmatch"])
        root = check_root(args.root)
        print("# Relative to %s" % root, file=sys.stderr)
        for t in args.target:
            t.start(client, root)
            targets[t.name] = t

    except pywatchman.CommandError as ex:
        print("watchman:", str(ex), file=sys.stderr)
        sys.exit(1)

    # Only a restart target is triggered this early.
    for t in targets.values():
        t.execute()

    print("# waiting for changes", file=sys.stderr)
    while True:
        try:
            # Wait for changes to start to occur.  We're happy to wait
            # quite some time for this
            client.setTimeout(600)

            client.receive()
            for _, t in targets.items():
                t.consumeEvents(client)

            # Now we wait for events to settle
            client.setTimeout(args.settle)
            settled = False
            while not settled:
                try:
                    client.receive()
                    for _, t in targets.items():
                        t.consumeEvents(client)
                except pywatchman.SocketTimeout:
                    # Our short settle timeout hit, so we're now settled
                    settled = True
                    break

            # Now we can work on executing the targets
            for _, t in targets.items():
                t.execute()

            # Print this at the bottom of the loop rather than the top
            # because we may timeout every so often and it looks weird
            # to keep printing 'waiting for changes' each time we do.
            print("# waiting for changes", file=sys.stderr)

        except pywatchman.SocketTimeout:
            # Let's check to see if we're still functional
            try:
                client.query("version")
            except Exception as ex:
                print("watchman:", str(ex), file=sys.stderr)
                sys.exit(1)

        except pywatchman.WatchmanError as ex:
            print("watchman:", str(ex), file=sys.stderr)
            sys.exit(1)

        except KeyboardInterrupt:
            # suppress ugly stack trace when they Ctrl-C
            break


if __name__ == "__main__":
    main()
