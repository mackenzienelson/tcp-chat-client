# TCP Chat Client

A multithreaded terminal chat client in C for **mycord**, a simple Discord-style chat service. It connects to the server over TCP, speaks a fixed-size binary protocol, and shows live and past messages with timestamps. When someone @mentions you, it plays a terminal bell and highlights the mention in red.

```
[2026-11-28 23:39:32] alice: hello everyone
[2026-11-28 23:39:32] alice: hey @bob check this      <- "@bob" shown in red, with a bell
[SYSTEM] bob logged in
```

## Features

- **Two threads.** The main thread reads and sends what you type, while a receiver thread prints incoming messages, so new messages show up even while you're typing.
- **Binary protocol.** Every message is a 1064-byte packed struct with its integers in network byte order. Reads and writes loop until the whole struct is transferred, since TCP can split data across multiple calls.
- **Input checks.** Messages that are empty, longer than 1023 characters, or contain non-printable characters are rejected before they're sent.
- **Clean shutdown.** Ctrl-D, Ctrl-C, or `SIGTERM` sends a `LOGOUT` and exits. If the server disconnects you, the receiver thread wakes up the input thread with a signal, so the client exits right away instead of waiting for Enter, and it doesn't send anything to the closed socket.
- **IP or domain name.** Connect with `--ip` or `--domain`. Domain names are looked up with `getaddrinfo`.

## Protocol

| Field | Size | Notes |
|---|---|---|
| `type` | 4 bytes | Unsigned, network byte order |
| `timestamp` | 4 bytes | UNIX time, network byte order |
| `username` | 32 bytes | Null-terminated |
| `message` | 1024 bytes | Null-terminated |

| Type | Direction | Meaning |
|---|---|---|
| 0 `LOGIN` | Client → Server | Log in with `$USER` |
| 1 `LOGOUT` | Client → Server | Leave the chat |
| 2 `MESSAGE_SEND` | Client → Server | Send a chat message |
| 10 `MESSAGE_RECV` | Server → Client | A chat message, including history on login |
| 12 `DISCONNECT` | Server → Client | Kicked by the server (e.g. username already in use) |
| 13 `SYSTEM` | Server → Client | Join/leave notices and other server messages |

## Building and Running

```bash
make

# Terminal 1: start the test server (Python 3)
python3 server.py 5555

# Terminals 2 and 3: connect as two different users
USER=alice ./client --port 5555
USER=bob   ./client --port 5555
```

### Options

```
--port PORT       port to connect to (default: 8080)
--ip IP           server IP (default: 127.0.0.1)
--domain DOMAIN   server domain name (cannot be used with --ip)
--quiet           turn off the mention bell and highlighting
-h, --help        show help and exit
```

## Key Files

| File | Description |
|---|---|
| `client.c` | The chat client (this project) |
| `server.py` | Test server provided by the course, used for running the client locally |

## Acknowledgments

Built for CMPSC 311 (Systems Programming) at Penn State. The protocol spec and `server.py` were provided by the course.
