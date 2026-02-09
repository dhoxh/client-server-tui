# mycord Client

A minimal C client implementation for the mycord TCP chat service.
This project demonstrates low-level networking, concurrency, signal handling, and protocol design on Linux and Unix systems.

## Overview

The client connects to a mycord server over TCP IPv4, logs in using the local system username, and allows users to send and receive real-time chat messages. It implements the full mycord message protocol, handles concurrent input and output using threads, and exits cleanly on errors, signals, or EOF.

## Features

- TCP IPv4 socket client
- Packed binary message protocol
- Concurrent send and receive using pthreads
- Graceful handling of SIGINT, SIGTERM, and EOF
- Username mention highlighting with optional quiet mode
- Robust input validation to prevent server disconnects
- Clean, formatted terminal output

## Files

- client.c  
  Main client implementation. This is the only file modified for the assignment.

- server.py  
  Reference Python server for local testing.

- messages.log  
  Server-generated message history used for testing.

## Building

Compile the client with pthread support:

```bash
gcc client.c -o client -pthread
```

## Usage

```bash
./client [--port PORT] [--ip IP] [--domain DOMAIN] [--quiet]
```

### Options

- --help  
  Display usage information and exit.

- --port PORT  
  Server port (default: 8080).

- --ip IP  
  IPv4 address to connect to (default: 127.0.0.1).

- --domain DOMAIN  
  Domain name to connect to. If specified, --ip must not be used.

- --quiet  
  Disable mention alerts and highlighting.

## Examples

```bash
./client --port 1738
./client --domain example.com
./client --domain mycord.devic.dev
```

## Message Protocol

All messages are fixed-size (1064 bytes) and sent as packed structures:

- 4 bytes: message type
- 4 bytes: UNIX timestamp
- 32 bytes: username
- 1024 bytes: message body

The client supports login, logout, sending messages, receiving chat messages, system notifications, and server disconnects.

## Output Format

User messages:
```
[YYYY-MM-DD HH:MM:SS] username: message
```

System messages are shown in gray:
```
[SYSTEM] message
```

Disconnect messages are shown in red:
```
[DISCONNECT] reason
```

Mentions of the current user are highlighted unless quiet mode is enabled.

## Testing

### Local Server

```bash
python3 server.py
./client --port <server_port>
```

### Classroom Server

```bash
./client --domain mycord.devic.dev
```

Recommended tests include invalid input handling, concurrent clients, signal termination, and mention highlighting.

## Notes

- Input is validated before being sent to the server.
- The client avoids server disconnects caused by invalid user input.
- All resources are cleaned up on exit.

This project was completed as part of a systems programming assignment focused on networking, concurrency, and reliability.
