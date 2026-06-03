# mycord

A small, self-contained TCP chat system: a C terminal client and a Python
reference server that talk over a simple packed binary protocol. It
demonstrates low-level networking, concurrency, signal handling, and protocol
design on Linux and Unix systems.

Everything you need to run it is in this repository — there is no external or
classroom server required.

## Overview

The client connects to the server over TCP IPv4, logs in using the local
system username, and lets you send and receive real-time chat messages. It
implements the full mycord message protocol, handles concurrent input and
output using threads, and exits cleanly on errors, signals, or EOF.

An optional text UI (`--tui`) pins the input to the bottom of the screen,
keeps a scrollable message history, and shows a live **members sidebar** of
everyone currently connected.

## Features

- TCP IPv4 socket client and multi-threaded Python server
- Packed binary message protocol (fixed 1064-byte frames)
- Concurrent send and receive using pthreads
- Graceful handling of SIGINT, SIGTERM, and EOF
- Live connected-users list (members sidebar in the TUI, `!list` anywhere)
- Username mention highlighting with optional quiet mode
- Per-user colors, message history, and scrollback in the TUI
- Robust input validation and rate limiting to keep the server healthy

## Files

- `client.c` — the C terminal client.
- `server.py` — the Python chat server.
- `messages.log` — message history, created automatically by the server.

## Building

Compile the client with pthread support:

```bash
gcc client.c -o client -pthread
```

## Running

### 1. Start the server

```bash
python3 server.py            # listens on 0.0.0.0:8080 by default
python3 server.py --port 9000
```

Server options:

- `--port PORT` — port to listen on (default: 8080)
- `--host HOST` — address to bind to (default: 0.0.0.0)
- `--log FILE`  — message history file (default: messages.log)

### 2. Connect with the client

```bash
./client --port 8080            # plain line-based mode
./client --port 8080 --tui      # full text UI with members sidebar
```

Client options:

- `--help` — show usage information and exit.
- `--port PORT` — server port (default: 8080).
- `--ip IP` — IPv4 address to connect to (default: 127.0.0.1).
- `--domain DOMAIN` — domain name to connect to (if set, `--ip` must not be).
- `--quiet` — disable mention alerts and highlighting.
- `--tui` — enable the text UI (input pinned to bottom, scroll with arrows,
  members sidebar on the right).

### Examples

```bash
./client --port 8080 --tui
./client --ip 127.0.0.1 --port 9000
./client --domain example.com --tui
```

## TUI controls

- Type and press **Enter** to send.
- **↑ / ↓** to scroll the message history.
- **Ctrl+D** to quit.

The top bar shows your username, the server address, and how many users are
online. The right-hand **MEMBERS** panel updates automatically as people join
and leave; your own name is tagged `(you)`.

## Chat commands

Send these as ordinary messages:

- `!help` — list available commands.
- `!list` — show how many users are connected and their names.
- `!disconnect` — disconnect yourself from the server.

## Message protocol

All messages are fixed-size (1064 bytes) and sent as packed structures:

- 4 bytes: message type
- 4 bytes: UNIX timestamp
- 32 bytes: username
- 1024 bytes: message body

Message types:

| Type | Value | Direction       | Meaning                                  |
|------|-------|-----------------|------------------------------------------|
| LOGIN        | 0  | client → server | log in with a username              |
| LOGOUT       | 1  | client → server | log out cleanly                     |
| MESSAGE_SEND | 2  | client → server | send a chat message                 |
| MESSAGE_RECV | 10 | server → client | a chat message to display           |
| DISCONNECT   | 12 | server → client | the server is dropping the client   |
| SYSTEM       | 13 | server → client | a system notice (joins, leaves, …)  |
| USERLIST     | 14 | server → client | comma-separated list of online users |

The server broadcasts a `USERLIST` message whenever someone joins or leaves;
the client uses it to keep the members sidebar in sync.

## Output format (non-TUI)

User messages:
```
[HH:MM] username: message
```

System messages:
```
[SYSTEM] message
```

Disconnect messages:
```
[DISCONNECT] reason
```

Mentions of the current user are highlighted unless quiet mode is enabled.

## Notes

- Input is validated before being sent to the server, avoiding disconnects
  caused by invalid user input.
- The server rate-limits clients and times out idle connections.
- All resources are cleaned up on exit.
</content>
</invoke>
