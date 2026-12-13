#!/usr/bin/env python3
"""Measure PTY paint latency with a real local sshd and delayed server output."""
import argparse
import errno
import getpass
import os
from pathlib import Path
import pty
import select
import shlex
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time


def relay(config, log, delay):
    with subprocess.Popen(
        ["/usr/sbin/sshd", "-i", "-f", config, "-E", log],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    ) as sshd:
        def forward_client():
            try:
                for data in iter(lambda: os.read(0, 65536), b""):
                    sshd.stdin.write(data)
                    sshd.stdin.flush()
                sshd.stdin.close()
            except BrokenPipeError:
                pass

        threading.Thread(target=forward_client, daemon=True).start()
        for data in iter(lambda: sshd.stdout.read1(65536), b""):
            time.sleep(delay)
            sys.stdout.buffer.write(data)
            sys.stdout.buffer.flush()


def read_until(terminal, fragment, timeout=9):
    captured = b""
    deadline = time.monotonic() + timeout
    while fragment not in captured:
        if not select.select([terminal], [], [], max(0, deadline - time.monotonic()))[0]:
            raise RuntimeError(f"missing {fragment!r} in terminal output {captured[-300:]!r}")
        try:
            data = os.read(terminal, 65536)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            data = b""
        if not data:
            raise RuntimeError(f"terminal closed before {fragment!r}; output {captured[-300:]!r}")
        captured += data


def measure(binary, directory, delay, native):
    proxy_args = [sys.executable, str(Path(__file__).resolve()), "--proxy",
                  str(directory / "sshd_config"), str(directory / "sshd.log"), str(delay)]
    proxy_command = " ".join(map(shlex.quote, proxy_args))
    shell_command = (
        "env 'PS1=AUDIT> ' "
        "BASH_SILENCE_DEPRECATION_WARNING=1 bash --noprofile --norc -i"
    )
    arguments = [binary]
    if native:
        arguments.append("--native")
    arguments += [
        "-F", "/dev/null", "-tt",
        "-o", f"ProxyCommand={proxy_command}",
        "-o", f"UserKnownHostsFile={directory / 'known_hosts'}",
        "-o", "GlobalKnownHostsFile=/dev/null",
        "-o", "StrictHostKeyChecking=yes",
        "-o", "BatchMode=yes",
        "-o", "IdentitiesOnly=yes",
        "-i", str(directory / "client"),
        "-l", getpass.getuser(), "sshf-test", shell_command,
    ]
    pid, terminal = pty.fork()
    if pid == 0:
        os.execv(binary, arguments)
    try:
        read_until(terminal, b"AUDIT>")
        os.write(terminal, b"z")
        read_until(terminal, b"z")  # Verify the first echo at the unmarked prompt.
        timings = []
        for letter in b"xqvkb":
            # Let the previous echo reach the client before sending a new edit.
            time.sleep(delay + 0.1)
            started = time.monotonic()
            character = bytes([letter])
            os.write(terminal, character)
            read_until(terminal, character)
            timings.append((time.monotonic() - started) * 1000)

        os.write(terminal, b"\x03")
        read_until(terminal, b"AUDIT>")
        os.write(terminal, b"exit 0\r")
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            reaped, status = os.waitpid(pid, os.WNOHANG)
            if reaped:
                pid = None
                if status:
                    raise RuntimeError(f"sshf exited with wait status {status}")
                return timings
            time.sleep(0.05)
        raise RuntimeError("sshf did not exit after the final command")
    finally:
        if pid is not None:
            os.kill(pid, signal.SIGTERM)
            os.waitpid(pid, 0)
        os.close(terminal)


def run(binary, delay):
    with tempfile.TemporaryDirectory(prefix="sshf-delay-") as temporary:
        directory = Path(temporary)
        for key_name in ("host", "client"):
            subprocess.run(
                ["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(directory / key_name)],
                check=True,
            )
        (directory / "known_hosts").write_text("sshf-test " + (directory / "host.pub").read_text())
        (directory / "sshd_config").write_text(
            f"HostKey {directory / 'host'}\n"
            f"AuthorizedKeysFile {directory / 'client.pub'}\n"
            "StrictModes no\nPasswordAuthentication no\nKbdInteractiveAuthentication no\n"
            "UsePAM no\nDisableForwarding yes\nPermitTTY yes\n"
        )
        try:
            native = measure(binary, directory, delay, native=True)
            optimistic = measure(binary, directory, delay, native=False)
        except Exception:
            log = directory / "sshd.log"
            if log.exists():
                print(log.read_text()[-1500:], file=sys.stderr)
            raise
        for name, samples in (("native", native), ("optimistic", optimistic)):
            print(f"{name}: {', '.join(f'{value:.2f}' for value in samples)} ms "
                  f"(median {statistics.median(samples):.2f} ms)")
        delay_ms = delay * 1000
        if min(native) < delay_ms * 0.85 or max(optimistic) >= delay_ms * 0.8:
            raise RuntimeError("observed timings did not separate local paint from delayed remote echo")


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--proxy":
        relay(sys.argv[2], sys.argv[3], float(sys.argv[4]))
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("sshf", type=Path)
        parser.add_argument("--delay-ms", type=int, default=250)
        options = parser.parse_args()
        if options.delay_ms < 100:
            parser.error("--delay-ms must be at least 100")
        run(str(options.sshf.resolve()), options.delay_ms / 1000)
