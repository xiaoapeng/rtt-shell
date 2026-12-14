"""Run a built rtt-shell in a PTY with an isolated substitute probe library."""

import argparse
from contextlib import contextmanager
import errno
import os
from pathlib import Path
import select
import shlex
import signal
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import unittest


COMPLETE = b"RTT test complete line"
PARTIAL = b"RTT test partial tail"
READ_ERROR = b"RTT read error"
READ_ERROR_TEXT = READ_ERROR + b": Connection may be lost, program will exit"
PREVIOUS = b"previous session\n"
CURSOR_QUERY = b"\x1b[6n"
CURSOR_REPLY = b"\x1b[1;1R"
BINARY = None
PLATFORM_SUPPORTED = sys.platform in ("darwin", "linux")


class Terminal:
    def __init__(self, argv, cwd, env, file_size_limit=None):
        import fcntl
        import pty
        import resource
        import termios

        self.output = bytearray()
        self.cursor_replies = 0
        self.status = None
        self.eof = False
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            try:
                os.chdir(cwd)
                window = struct.pack("HHHH", 24, 100, 0, 0)
                fcntl.ioctl(0, termios.TIOCSWINSZ, window)
                if file_size_limit is not None:
                    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                    resource.setrlimit(resource.RLIMIT_FSIZE, (file_size_limit, file_size_limit))
                os.execve(argv[0], argv, env)
            except Exception:
                traceback.print_exc()
                os._exit(126)

    def poll(self):
        if self.status is None:
            process, status = os.waitpid(self.pid, os.WNOHANG)
            if process:
                self.status = os.waitstatus_to_exitcode(status)
        return self.status

    def send(self, data):
        os.write(self.fd, data)

    def send_first_key(self, data):
        import termios

        def raw_input():
            return not (termios.tcgetattr(self.fd)[3] & termios.ICANON)

        self.until(raw_input, "rtt-shell did not enable raw keyboard input")
        self.send(data)

    def send_signal(self, signum):
        os.kill(self.pid, signum)

    def read(self, timeout):
        if self.eof or not select.select([self.fd], [], [], timeout)[0]:
            return
        try:
            data = os.read(self.fd, 8192)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            data = b""
        if not data:
            self.eof = True
            return
        self.output.extend(data)
        # cpp-terminal asks the terminal for its cursor position during startup.
        while self.output.count(CURSOR_QUERY) > self.cursor_replies:
            self.send(CURSOR_REPLY)
            self.cursor_replies += 1

    def until(self, check, description, timeout=8):
        deadline = time.monotonic() + timeout
        while True:
            exited = self.eof and self.poll() is not None
            if check():
                return
            remaining = deadline - time.monotonic()
            if remaining <= 0 or exited:
                raise AssertionError(f"{description}; status={self.poll()}, terminal={bytes(self.output)!r}")
            if self.eof:
                time.sleep(min(remaining, 0.02))
            else:
                self.read(min(remaining, 0.05))

    def require_output(self, text):
        self.until(lambda: text in self.output, f"Missing terminal output {text!r}")

    def wait_for_exit(self):
        self.until(lambda: self.eof and self.poll() is not None, "rtt-shell did not exit")
        return self.status

    def close(self):
        try:
            if self.poll() is None:
                try:
                    os.kill(self.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                _, status = os.waitpid(self.pid, 0)
                self.status = os.waitstatus_to_exitcode(status)
        finally:
            os.close(self.fd)


@unittest.skipUnless(PLATFORM_SUPPORTED, "requires a macOS or Linux PTY and library interposition")
class RttSessionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if BINARY is None:
            raise unittest.SkipTest("run this integration suite with --binary to use a built rtt-shell")
        workspace = tempfile.TemporaryDirectory(prefix="rtt test ")
        cls.addClassCleanup(workspace.cleanup)
        cls.root = Path(workspace.name).resolve()
        repo = Path(__file__).resolve().parents[1]
        source = Path(__file__).with_name("mock_jlink.c")
        cls.library = cls.root / ("libjlinkarm.dylib" if sys.platform == "darwin" else "libjlinkarm.so")
        cc = shlex.split(os.environ.get("CC", "cc"))
        build_flags = ["-dynamiclib"] if sys.platform == "darwin" else ["-shared", "-fPIC"]
        linker_flags = [] if sys.platform == "darwin" else ["-ldl"]
        subprocess.run([*cc, *build_flags, "-std=c11", "-Wall", "-Wextra",
                        "-I", str(repo / "src/inc"), str(source), "-o", str(cls.library),
                        *linker_flags], check=True, timeout=30)
        cls.env = {**os.environ, "TERM": "xterm-256color", "RTT_TEST_MOCK_LIBRARY": str(cls.library)}
        cls.env.pop("RTT_TEST_OPEN_FAILURE", None)
        path_key, preload_key = (("DYLD_LIBRARY_PATH", "DYLD_INSERT_LIBRARIES") if sys.platform == "darwin"
                                 else ("LD_LIBRARY_PATH", "LD_PRELOAD"))
        cls.env[path_key] = str(cls.root) + ":"
        cls.env[preload_key] = str(cls.library)

    def setUp(self):
        self.directory = self.root / self._testMethodName / "离线 directory"
        self.directory.mkdir(parents=True)
        self.log = self.directory / "session log.txt"
        self.log.write_bytes(PREVIOUS)

    @contextmanager
    def terminal(self, log=None, file_size_limit=None, probe_open_failure=False):
        argv = [str(BINARY), "--device", "RTT_TEST_NO_HARDWARE", "--if", "swd",
                "--addr", "0x20001000", "--out_log", (log or self.log).name]
        env = dict(self.env)
        if probe_open_failure:
            env["RTT_TEST_OPEN_FAILURE"] = "1"
        terminal = Terminal(argv, self.directory, env, file_size_limit)
        try:
            terminal.require_output(b"TEST: fake probe opened")
            if log is None and not probe_open_failure:
                terminal.require_output(b"TEST: SetRTTAddr 0x20001000")
                terminal.require_output(b"TEST: RTT channels ready")
            yield terminal
        finally:
            terminal.close()

    def start_record(self, terminal, complete, first=b"k"):
        if complete:
            terminal.send_first_key(first)
            message = COMPLETE if first == b"k" else READ_ERROR_TEXT
            terminal.require_output(message)
            terminal.until(lambda: message in self.log.read_bytes(), "Complete line was not logged live")
            terminal.send(b"p")
        else:
            terminal.send_first_key(b"p")
        terminal.require_output(PARTIAL)
        self.assertIsNone(terminal.poll())

    def assert_log_order(self, complete=None):
        logged = self.log.read_bytes()
        self.assertTrue(logged.startswith(PREVIOUS), logged)
        self.assertTrue(logged.endswith(PARTIAL + b"\n"), logged)
        self.assertEqual(logged.count(PARTIAL), 1, logged)
        if complete is not None:
            self.assertEqual(logged.count(complete), 1, logged)
            self.assertLess(logged.index(complete), logged.index(PARTIAL), logged)

    def test_ctrl_c_keeps_live_complete_and_partial_lines_and_sends_keyboard_input(self):
        with self.terminal() as terminal:
            self.start_record(terminal, complete=True)
            terminal.require_output(b"TEST: transmitted 6b")
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)
            terminal.require_output(b"TEST: transmitted 03")
        self.assert_log_order(COMPLETE)

    def test_ctrl_c_keeps_partial_when_no_line_has_ended(self):
        with self.terminal() as terminal:
            self.start_record(terminal, complete=False)
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)
        self.assert_log_order()

    def test_os_signals_keep_log_and_close_probe(self):
        for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            with self.subTest(signal=signum.name):
                self.log.write_bytes(PREVIOUS)
                with self.terminal() as terminal:
                    self.start_record(terminal, complete=True)
                    terminal.send_signal(signum)
                    exit_status = terminal.wait_for_exit()
                    logged = self.log.read_bytes()
                    self.assertEqual(
                        (exit_status, b"TEST: fake probe closed" in terminal.output, logged.endswith(PARTIAL + b"\n")),
                        (128 + signum, True, True),
                        f"log={logged!r}, terminal={bytes(terminal.output)!r}",
                    )
                self.assert_log_order(COMPLETE)

    def test_disconnect_keeps_complete_and_partial_lines_and_returns_failure(self):
        with self.terminal() as terminal:
            self.start_record(terminal, complete=True)
            terminal.send(b"f")
            self.assertEqual(terminal.wait_for_exit(), 1, terminal.output)
            terminal.require_output(b"TEST: injecting read failure")
            terminal.require_output(READ_ERROR)
        self.assert_log_order(COMPLETE)

    def test_disconnect_keeps_partial_when_no_line_has_ended(self):
        with self.terminal() as terminal:
            self.start_record(terminal, complete=False)
            terminal.send(b"f")
            self.assertEqual(terminal.wait_for_exit(), 1, terminal.output)
            terminal.require_output(READ_ERROR)
        self.assert_log_order()

    def test_disconnect_drains_last_chunk_without_waiting_for_rendering(self):
        with self.terminal() as terminal:
            terminal.send_first_key(b"q")
            self.assertEqual(terminal.wait_for_exit(), 1, terminal.output)
            terminal.require_output(PARTIAL)
            terminal.require_output(READ_ERROR)
        self.assert_log_order(COMPLETE)

    def test_target_text_equal_to_a_read_error_is_still_a_successful_session(self):
        with self.terminal() as terminal:
            self.start_record(terminal, complete=True, first=b"m")
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)
            self.assertNotIn(b"TEST: injecting read failure", terminal.output)
        self.assert_log_order(READ_ERROR_TEXT)

    def test_probe_open_failure_preserves_actual_error(self):
        with self.terminal(probe_open_failure=True) as terminal:
            self.assertEqual(terminal.wait_for_exit(), 1, terminal.output)
            terminal.require_output(b"TEST: simulated probe open failure")
            self.assertNotIn(b"TEST: RTT channels ready", terminal.output)
        self.assertEqual(self.log.read_bytes(), PREVIOUS)

    def test_cannot_open_log_directory_as_a_file(self):
        invalid = self.directory / "already a directory"
        invalid.mkdir()
        with self.terminal(log=invalid) as terminal:
            self.assertEqual(terminal.wait_for_exit(), 1, terminal.output)
            terminal.require_output(b"open log file")
        self.assertEqual(self.log.read_bytes(), PREVIOUS)

    @unittest.skipUnless(hasattr(signal, "SIGXFSZ"), "requires a file size limit without a fatal signal")
    def test_cannot_write_log_after_output_path_opens(self):
        with self.terminal(file_size_limit=len(PREVIOUS)) as terminal:
            terminal.send_first_key(b"k")
            self.assertEqual(terminal.wait_for_exit(), 1, terminal.output)
            terminal.require_output(b"RTT log write or flush failed")
        self.assertEqual(self.log.read_bytes(), PREVIOUS)


def main():
    global BINARY
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=os.environ.get("RTT_SHELL_TEST_BINARY"),
                        help="path to the built rtt-shell (or set RTT_SHELL_TEST_BINARY)")
    options = parser.parse_args()
    if PLATFORM_SUPPORTED:
        if options.binary is None or not options.binary.is_file():
            parser.error("--binary must point to a built rtt-shell")
        BINARY = options.binary.resolve()
    result = unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(RttSessionTests))
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
