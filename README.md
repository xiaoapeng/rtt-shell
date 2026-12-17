# rtt-shell

Use `rtt-shell --help` to select a device and RTT channels. In an interactive
session, keyboard input normally goes directly to the device.

## Share an interactive session with another program

A session with a transmit channel prints `RTT session: NAME`. By default, the
name is the process ID. Use `--session NAME` to choose one. A program can run
`rtt-shell --connect NAME` with stdin and stdout piped. The client connects to
the existing session over a per-user Unix socket or Windows named pipe.
Leave its stdin open until it has received the desired events.

Send one request at a time and allow the server to finish writing a line before
sending the next. The server emits these newline-delimited events:

| Request or event | Meaning |
| --- | --- |
| `ready` | A client has connected. |
| `line COMMAND` | Queue one complete device shell command. Use a single line with no control characters. |
| `sent` | The probe accepted the complete line, including its terminator. Start any device reply timeout here. |
| `rx HEX` | Raw bytes from the device, encoded as hexadecimal. The terminal and log also receive the bytes. |
| `switch 0xADDRESS COMMAND` | Send a complete command, then restart RTT at the new control block address. |
| `attached` | The new RTT buffers are available. Subsequent `rx` events come from that attachment. |
| `error TEXT` | The server could not accept or complete the request. |

The device keeps control of echo and line editing. The script waits while the
user edits a line and the keyboard waits while an IPC line is being written.
An interactive session supports one connected script client. If a previous
terminal left input in the device editor, clear that draft from the current
window before starting automation. Stop a script from its own terminal.

## Run a local client on the open RTT connection

Press **Ctrl+]** to open the local `rtt> ` prompt. Type a command and press
Enter. For example, a local Python program can use a file with spaces in its
name.

```text
rtt> run python3 client.py "input file.bin"
```

The first argument after `run` is an executable. Single and double quotes group
arguments. Backslashes are literal. There is no shell expansion, redirection,
or pipeline. The program uses the current working directory.

While the program runs, it owns the current RTT byte stream. Its stdin receives
device bytes, its stdout goes to the device, and its stderr stays on the local
terminal. Flush stdout before waiting for a reply. Device traffic during this
time bypasses the interactive display and session log. Pending device input
is limited to 64 KiB. A stalled client exceeding this limit is cancelled.

Press **Ctrl+C** to cancel the local client or dismiss the prompt. When the
client exits, the same probe session resumes interactive input. An empty
command also dismisses the prompt. Outside local mode, Ctrl+C keeps its
usual device behavior. Run foreground clients that close their pipes on exit.

## Local regression on macOS or Linux

```sh
cmake -S . -B build/local -DCPPTERMINAL_BUILD_EXAMPLES=OFF -DCPPTERMINAL_ENABLE_TESTING=OFF -DCPPTERMINAL_ENABLE_DOCS=OFF -DBUILD_SHARED_LIBS=OFF
cmake --build build/local
python3 tests/test_rtt_session.py --binary build/local/rtt-shell
```

The suite runs a pseudo-terminal with a mock probe library.
