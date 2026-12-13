# IPv6 FTP Server

![C++11](https://img.shields.io/badge/C%2B%2B-11-00599C?logo=cplusplus&logoColor=white)
![Platforms](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-lightgrey)
![Protocol](https://img.shields.io/badge/RFC-959%20%2B%202428-blue)

An active-mode FTP server written from scratch in a single C++ file, using only the operating system's socket API. It runs on Windows, macOS and Linux. A dual-stack listener lets one IPv6 socket serve both IPv6 and IPv4 clients.

## Highlights

- **IPv6 first, IPv4 compatible.** The server listens on a single IPv6 socket with `IPV6_V6ONLY` disabled, so IPv4 clients are accepted as IPv4-mapped addresses (`::ffff:127.0.0.1`). All address handling goes through `getaddrinfo` and `sockaddr_storage`, so no code path is tied to IPv4.
- **RFC 959 + RFC 2428.** Supports classic `PORT` data connections and the extended `EPRT` command, which carries IPv6 addresses (`EPRT |2|::1|52414|`).
- **One codebase, three platforms.** Differences between Winsock 2 and BSD sockets live in small helpers: socket setup and teardown, send and receive, error text, and directory listing. The command loop itself is identical on every OS.
- **Correct transfers.** `TYPE I` streams bytes untouched, so images and binaries arrive byte-identical. `TYPE A` converts line endings to CRLF, as the protocol requires.
- **Defensive by default.**
  - `LIST` and `RETR` are refused until the client logs in.
  - File names containing `/`, `\` or `..` are rejected, so clients cannot escape the served directory.
  - Unknown or unimplemented commands get a `502` reply instead of crashing the server.
  - `sendAll` handles partial sends.
  - When a client drops, the server cleans up and goes back to listening.
- **Readable protocol trace.** Every control message and data-connection step is printed, which makes the server handy for learning how FTP works on the wire.

## Supported Commands

| Command | Behaviour |
| --- | --- |
| `USER`, `PASS` | Authentication (`331` → `230`, or `530` on failure) |
| `TYPE A`, `TYPE I` | ASCII or binary (image) transfer mode |
| `PORT` | Active mode, IPv4 data address |
| `EPRT` | Active mode, IPv4 or IPv6 data address (RFC 2428) |
| `LIST` | Directory listing in `ls -l` style |
| `RETR <file>` | Download a file from the served directory |
| `QUIT` | Close the session |

Anything else, such as `PASV`, `FEAT`, `STOR` or `CWD`, is answered with `502`.

## Getting Started

### Build

```bash
make            # macOS / Linux: produces ./ftp-server
```

On Windows with MinGW-w64, `make` produces `ftp-server.exe` and links `ws2_32`. You can also build it by hand:

```bash
g++ -std=c++11 -O2 server.cpp -o ftp-server.exe -lws2_32
```

### Run

```bash
cd /path/to/folder/to/share
/path/to/ftp-server            # listens on port 9000
/path/to/ftp-server 2121       # or pick any port in 1024–65535
```

The server shares the directory it is started from. The default login is `demo` / `demo`; set `FTP_USER` and `FTP_PASS` to change it:

```bash
FTP_USER=alice FTP_PASS='correct horse' ./ftp-server
```

### Connect

Any active-mode client works: the Windows built-in `ftp` client, `curl`, or Python's `ftplib`.

```bash
curl --ftp-port - "ftp://demo:demo@[::1]:9000/"                              # list files
curl --ftp-port - -O "ftp://demo:demo@[::1]:9000/photo.jpg"                  # download
```

## Example Session

Server output while a client lists the directory and downloads a file over IPv6:

```text
connected to [CLIENT ::1:52413]
[CONTROL SEND] 220 FTP Server ready
[CONTROL RECV] USER demo
[CONTROL SEND] 331 Password required
[CONTROL RECV] PASS demo
[CONTROL SEND] 230 User logged in okay
[CONTROL RECV] EPRT |2|::1|52414|
[DATA] EPRT endpoint set to ::1:52414
[CONTROL SEND] 200 EPRT Command okay
[CONTROL RECV] LIST
[DATA] Connecting to client data port ::1:52414
[DATA] Data connection established
[CONTROL SEND] 150 Data connection opened for file transfer
[DATA] Transferring directory listing
[CONTROL SEND] 226 Transfer successful, closing data connection
[CONTROL RECV] TYPE I
[CONTROL SEND] 200 command ok
[CONTROL RECV] EPRT |2|::1|52416|
[DATA] EPRT endpoint set to ::1:52416
[CONTROL SEND] 200 EPRT Command okay
[CONTROL RECV] RETR photo.jpg
[DATA] Connecting to client data port ::1:52416
[DATA] Data connection established
[CONTROL SEND] 150 Data connection opened for file transfer
[DATA] Transferring file photo.jpg
[CONTROL SEND] 226 Transfer successful, closing data connection
[CONTROL RECV] QUIT
[CONTROL SEND] 221 Service closing control connection
DISCONNECTED from client
```

## Tests

`make test` runs an end-to-end smoke test ([`tests/smoke_test.py`](tests/smoke_test.py), Python standard library only).
- It starts the server in a temporary directory, then drives it with `ftplib` in active mode, once over IPv4 (`PORT`) and once over IPv6 (`EPRT`).
- It checks authentication and login gating, the directory listing, byte-exact binary download, ASCII download, missing files, path traversal, unsupported commands, and reconnecting after a session ends.

```text
IPv6 / EPRT via ::1
  [PASS] greeting is 220
  [PASS] LIST before login is refused
  [PASS] wrong password is rejected
  [PASS] login succeeds
  [PASS] LIST shows every file
  [PASS] binary RETR is byte-exact
  ...
All checks passed
```

## Limitations

This is a compact protocol implementation, not a production file server:

- **One client at a time.** Sessions are handled sequentially in a single thread.
- **Active mode only.** There is no `PASV`/`EPSV`, so clients behind NAT need a direct route back to their data port.
- **Read-only, single directory.** There is no upload (`STOR`) or directory navigation (`CWD`).
- **No encryption.** FTP sends credentials and data in plain text. Use it only on trusted networks.
- **Unrestricted data address.** The server does not check that the `PORT`/`EPRT` address belongs to the connected client. A hardened server would, to prevent FTP bounce attacks.
