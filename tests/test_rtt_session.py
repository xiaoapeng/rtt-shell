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
    def terminal(self, log=None, file_size_limit=None, probe_open_failure=False, shared=False):
        argv = [str(BINARY), "--device", "RTT_TEST_NO_HARDWARE", "--if", "swd",
                "--addr", "0x20001000", "--out_log", (log or self.log).name]
        env = dict(self.env)
        if probe_open_failure:
            env["RTT_TEST_OPEN_FAILURE"] = "1"
        if shared:
            env["RTT_TEST_SHARED"] = "1"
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

    def test_run_uses_existing_probe_and_returns_to_keyboard(self):
        script = self.directory / "pipe client.py"
        script.write_text("""
import sys
assert sys.argv[1:] == ['with spaces', '$HOME']
sys.stdout.write('k')
sys.stdout.flush()
assert sys.stdin.buffer.readline() == b'RTT test complete line\\n'
print('child received data', file=sys.stderr)
""")
        with self.terminal() as terminal:
            terminal.send_first_key(b"\035")
            terminal.require_output(b"rtt> ")
            terminal.send(f'run "{sys.executable}" "pipe client.py" "with spaces" $HOME\r'.encode())
            terminal.require_output(b"child received data")
            terminal.require_output(b"run exited 0")
            terminal.send(b"p")
            terminal.require_output(PARTIAL)
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)
            self.assertEqual(terminal.output.count(b"TEST: fake probe opened"), 1)

    def test_shared_client_waits_for_the_keyboard_and_reattaches(self):
        with self.terminal(shared=True) as terminal:
            terminal.send_first_key(b"manual")
            terminal.require_output(b"TEST: typed 6c")
            client = subprocess.Popen([str(BINARY), "--connect", str(terminal.pid)],
                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE, env=self.env)
            events = bytearray()

            def expect_event(event):
                deadline = time.monotonic() + 5
                while event not in events.splitlines(keepends=True):
                    timeout = max(0, deadline - time.monotonic())
                    self.assertTrue(select.select([client.stdout], [], [], timeout)[0], events)
                    data = os.read(client.stdout.fileno(), 8192)
                    self.assertTrue(data, events)
                    events.extend(data)

            try:
                expect_event(b"ready\n")
                client.stdin.write(b"line script-command\n")
                client.stdin.flush()
                self.assertFalse(select.select([client.stdout], [], [], 0.2)[0],
                                 "IPC command entered an unfinished keyboard line")
                terminal.send(b"\r")
                expect_event(b"sent\n")
                expect_event(b"rx " + b"executed: script-command\n".hex().encode() + b"\n")
                terminal.require_output(b"executed: manual")
                terminal.require_output(b"executed: script-command")
                self.assertLess(terminal.output.index(b"executed: manual"),
                                terminal.output.index(b"executed: script-command"))

                terminal.send(b"discardz")
                terminal.require_output(b"TEST: typed 7a")
                client.stdin.write(b"switch 0x20002000 reset\n")
                client.stdin.flush()
                self.assertFalse(select.select([client.stdout], [], [], 0.1)[0], events)
                terminal.send(b"\003")
                expect_event(b"attached\n")
                expect_event(b"rx " + b"new RTT address\n".hex().encode() + b"\n")
                terminal.require_output(b"new RTT address")
                terminal.require_output(b"^C")
                terminal.send(b"after-reset\r")
                terminal.require_output(b"executed: after-reset")
                self.assertEqual(terminal.output.count(b"TEST: fake probe opened"), 1)
            finally:
                client.terminate()
                client.communicate(timeout=5)

    def test_run_drains_final_partial_write_and_recovers_from_launch_failure(self):
        with self.terminal() as terminal:
            terminal.send_first_key(b"\035")
            terminal.require_output(b"rtt> ")
            terminal.send(b"run ./missing-program\r")
            terminal.require_output(b"Cannot launch ./missing-program")
            terminal.send(b"\035")
            terminal.until(lambda: terminal.output.count(b"rtt> ") == 2, "local prompt did not reopen")
            terminal.send(f"""run "{sys.executable}" -c "print('!p')"\r""".encode())
            terminal.require_output(b"TEST: transmitted 21")
            terminal.require_output(b"TEST: transmitted 70")
            terminal.require_output(b"run exited 0")
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)

    def test_run_handles_closed_stdin_and_nonzero_exit(self):
        script = self.directory / "close.py"
        script.write_text("""
import os, time
os.close(0)
os.write(1, b'k')
time.sleep(0.1)
raise SystemExit(7)
""")
        with self.terminal() as terminal:
            terminal.send_first_key(b"\035")
            terminal.require_output(b"rtt> ")
            terminal.send(f'run "{sys.executable}" close.py\r'.encode())
            terminal.require_output(b"TEST: transmitted 6b")
            terminal.require_output(b"run exited 7")
            terminal.send(b"p")
            terminal.require_output(PARTIAL)
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)

    def test_run_cancel_does_not_send_ctrl_c_or_interactive_input(self):
        script = self.directory / "sleep.py"
        script.write_text("import sys,time; print('sleeping', file=sys.stderr); time.sleep(60)")
        with self.terminal() as terminal:
            terminal.send_first_key(b"\035")
            terminal.require_output(b"rtt> ")
            terminal.send(f'run "{sys.executable}" sleep.py\r'.encode())
            terminal.require_output(b"sleeping")
            terminal.send(b"p")
            terminal.send(b"\003")
            terminal.require_output(b"run cancelled")
            self.assertNotIn(b"TEST: transmitted", terminal.output)
            terminal.send(b"k")
            terminal.require_output(COMPLETE)
            terminal.send(b"\003")
            self.assertEqual(terminal.wait_for_exit(), 0, terminal.output)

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
