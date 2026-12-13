#!/usr/bin/env python3
"""End-to-end smoke test for the FTP server.

Starts the server in a temporary directory, then drives it with Python's
standard ftplib client in active mode over IPv4 (PORT) and IPv6 (EPRT).

Usage: python3 tests/smoke_test.py ./ftp-server
"""

import ftplib
import hashlib
import os
import socket
import subprocess
import sys
import tempfile
import time

USER, PASSWORD = "tester", "s3cret"
FAILURES = []


def check(name, condition, detail=""):
    status = "PASS" if condition else "FAIL"
    print(f"  [{status}] {name}" + (f"  ({detail})" if detail and not condition else ""))
    if not condition:
        FAILURES.append(name)


def expect_error(name, code, action):
    try:
        action()
    except ftplib.Error as exc:
        check(name, str(exc).startswith(code), str(exc))
        return
    check(name, False, "no error raised")


def free_port():
    with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as s:
        s.bind(("::", 0))
        return s.getsockname()[1]


def wait_for_server(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.1)
    return False


def session(host, port, files):
    family = "IPv6 / EPRT" if ":" in host else "IPv4 / PORT"
    print(f"\n{family} via {host}")
    ftp = ftplib.FTP()
    ftp.set_pasv(False)  # active mode: the server connects back to us
    welcome = ftp.connect(host, port, timeout=10)
    check("greeting is 220", welcome.startswith("220"), welcome)

    expect_error("LIST before login is refused", "530", lambda: ftp.retrlines("LIST", lambda _: None))
    expect_error("wrong password is rejected", "530", lambda: ftp.login(USER, "wrong"))
    check("login succeeds", ftp.login(USER, PASSWORD).startswith("230"))

    listing = []
    ftp.retrlines("LIST", listing.append)
    names = " ".join(listing)
    check("LIST shows every file", all(name in names for name in files), names)

    ftp.voidcmd("TYPE I")
    received = bytearray()
    ftp.retrbinary("RETR photo.bin", received.extend)
    check("binary RETR is byte-exact",
          hashlib.sha256(received).hexdigest() == files["photo.bin"],
          f"{len(received)} bytes")

    ftp.voidcmd("TYPE A")
    lines = []
    ftp.retrlines("RETR notes.txt", lines.append)
    check("ASCII RETR returns every line", lines == ["first line", "second line", "third line"], repr(lines))

    expect_error("missing file gives 550", "550", lambda: ftp.retrbinary("RETR missing.bin", lambda _: None))
    expect_error("path traversal gives 550", "550", lambda: ftp.retrbinary("RETR ../secret.txt", lambda _: None))
    expect_error("unsupported command gives 502", "502", lambda: ftp.sendcmd("FEAT"))
    check("QUIT closes the session", ftp.quit().startswith("221"))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    server = os.path.abspath(sys.argv[1])

    with tempfile.TemporaryDirectory() as root:
        workdir = os.path.join(root, "share")
        os.mkdir(workdir)
        with open(os.path.join(root, "secret.txt"), "w") as f:
            f.write("outside the served directory\n")

        payload = os.urandom(256 * 1024) + b"\r\n\n\r\x00\xff" * 100
        with open(os.path.join(workdir, "photo.bin"), "wb") as f:
            f.write(payload)
        with open(os.path.join(workdir, "notes.txt"), "w") as f:
            f.write("first line\nsecond line\nthird line\n")
        files = {"photo.bin": hashlib.sha256(payload).hexdigest(), "notes.txt": None}

        port = free_port()
        env = dict(os.environ, FTP_USER=USER, FTP_PASS=PASSWORD)
        log_path = os.path.join(root, "server.log")
        with open(log_path, "w") as log:
            proc = subprocess.Popen([server, str(port)], cwd=workdir, env=env,
                                    stdout=log, stderr=subprocess.STDOUT)
            try:
                if not wait_for_server(port):
                    sys.exit("server did not start")
                session("127.0.0.1", port, files)
                session("::1", port, files)
                print("\nReconnect after previous sessions")
                ftp = ftplib.FTP()
                check("server accepts a new client", ftp.connect("::1", port, timeout=10).startswith("220"))
                ftp.close()
            finally:
                proc.terminate()
                proc.wait(timeout=5)

        if os.environ.get("FTP_SMOKE_LOG"):
            with open(log_path) as src, open(os.environ["FTP_SMOKE_LOG"], "w") as dst:
                dst.write(src.read())

    print(f"\n{'All checks passed' if not FAILURES else f'{len(FAILURES)} check(s) failed'}")
    sys.exit(1 if FAILURES else 0)


if __name__ == "__main__":
    main()
