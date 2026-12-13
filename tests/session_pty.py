#!/usr/bin/env python3
"""Exercise the executable with a synthetic SSH peer behind a real PTY."""
from contextlib import contextmanager
import fcntl
import os
import pathlib
import pty
import select
import signal
import socket
import struct
import sys
import tempfile
import termios
import time
import tty


def write_all(fd, data):
    view = memoryview(data)
    while view:
        view = view[os.write(fd, view):]


def ssh_peer():
    tty.setraw(0)
    control = socket.socket(fileno=int(os.environ["SSHF_TEST_PEER_FD"]))
    control.sendall(b"ready")
    while True:
        readable, _, _ = select.select([0, control], [], [])
        if control in readable:
            output = control.recv(4096)
            if not output:
                return
            write_all(1, output)
        if 0 in readable:
            control.sendall(os.read(0, 113))


def expect_input(peer, expected):
    received = bytearray()
    while len(received) < len(expected):
        chunk = peer.recv(len(expected) - len(received))
        if not chunk:
            raise RuntimeError("premature SSH exit")
        received.extend(chunk)
    assert received == expected, "input bytes changed or arrived out of order"


def expect_no_input(peer, message):
    assert not select.select([peer], [], [], 0.12)[0], message


def expect_paint(display, fragment, timeout=4):
    deadline = time.monotonic() + timeout
    painted = bytearray()
    while fragment not in painted:
        ready, _, _ = select.select([display], [], [], max(0, deadline - time.monotonic()))
        if not ready:
            raise RuntimeError(f"missing paint {fragment!r} in {painted[-500:]!r}")
        painted.extend(os.read(display, 65536))
    return painted


@contextmanager
def start_session(binary, directory, native=False, size=None, expect_cancelled_enter=False):
    fake_ssh = pathlib.Path(directory, "ssh")
    if not fake_ssh.exists():
        fake_ssh.symlink_to(pathlib.Path(__file__).resolve())
    peer, child_end = socket.socketpair()
    child_end.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8192)
    child_end.set_inheritable(True)
    # Allocator/sanitizer diagnostics on stderr are outside the terminal stream.
    diagnostics = tempfile.TemporaryFile()
    pid, display = pty.fork()
    if pid == 0:
        if size is not None:
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", *size, 0, 0))
        os.dup2(diagnostics.fileno(), 2)
        os.environ["PATH"] = directory + os.pathsep + os.environ["PATH"]
        os.environ["SSHF_TEST_PEER_FD"] = str(child_end.fileno())
        arguments = ["--native"] if native else []
        os.execl(binary, binary, *arguments, "synthetic")
    child_end.close()
    peer.settimeout(4)
    try:
        expect_input(peer, b"ready")
        yield peer, display
        peer.shutdown(socket.SHUT_WR)
        _, status = os.waitpid(pid, 0)
        pid = 0
        if expect_cancelled_enter:
            assert peer.recv(1) == b"", "held Enter reached a disconnected peer"
            diagnostics.seek(0)
            assert b"held Enter was cancelled" in diagnostics.read(), "missing disconnect feedback"
        assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, "unclean session exit"
    except Exception:
        diagnostics.seek(0)
        print(diagnostics.read().decode(errors="replace"), file=sys.stderr)
        if select.select([display], [], [], 0.2)[0]:
            print("terminal output:", os.read(display, 32768), file=sys.stderr)
        raise
    finally:
        diagnostics.close()
        peer.close()
        os.close(display)
        if pid:
            os.kill(pid, signal.SIGTERM)
            os.waitpid(pid, 0)


def exercise_fragmented_paste(binary, directory):
    with start_session(binary, directory) as (peer, display):
        peer.sendall(b"\x1b[?2004hPASTE-READY")
        expect_paint(display, b"PASTE-READY")
        opener = b"\x1b[200~"
        for split in range(2, len(opener)):
            write_all(display, opener[:split])
            expect_no_input(peer, "partial paste opener reached SSH")
            write_all(display, opener[split:] + b"abc\x7fdef\x1b[201~!")
            expect_input(peer, b"!")

        write_all(display, b"\x1b[20")
        expect_no_input(peer, "partial paste opener reached SSH")
        write_all(display, b"0~text\x1b[201~!")
        expect_input(peer, b"\x1b[200~text\x1b[201~!")

        write_all(display, b"\x1b")
        expect_input(peer, b"\x1b")
        write_all(display, b"\x1b[20")
        expect_no_input(peer, "partial paste opener timed out")
        write_all(display, b"x")
        expect_input(peer, b"\x1b[20x")

        write_all(display, b"\x1b[20")
        expect_no_input(peer, "partial paste opener reached SSH before Ctrl+C")
        write_all(display, b"\x03!")
        expect_input(peer, b"\x03!")

        write_all(display, b"\x1b[20")
        expect_no_input(peer, "partial paste opener reached SSH before mode change")
        peer.sendall(b"\x1b[?2004lPASTE-OFF")
        expect_paint(display, b"PASTE-OFF")
        write_all(display, b"0~text\x1b[201~!")
        expect_input(peer, b"!")


def exercise(binary, directory, native=False):
    with start_session(binary, directory, native, expect_cancelled_enter=not native) as (peer, display):
        if native:
            peer.sendall(b"native-ready")
            expect_paint(display, b"native-ready")
            # Cross both PTYs and both transport queues with every possible byte.
            for index in range(128):
                block = bytes((index + n) % 256 for n in range(1024))
                peer.sendall(block[::-1])
                write_all(display, block)
                expect_input(peer, block)
                received = bytearray()
                while len(received) < len(block):
                    assert select.select([display], [], [], 4)[0], "incoming output stalled"
                    received.extend(os.read(display, len(block) - len(received)))
                if received != block[::-1]:
                    offset = next(i for i, value in enumerate(received) if value != block[::-1][i])
                    raise AssertionError(f"incoming block {index}, byte {offset}: {received[offset:offset+80]!r}")
        else:
            expect_paint(display, b"Keystroke")  # ANSI cursor moves may span the spaces in the readout.
            peer.sendall(b"\x1b]2;first-title\x07")
            expect_paint(display, b"first-title")
            peer.sendall(b"\x1b]2;last-title\x07")
            expect_paint(display, b"last-title")  # Final update must paint while the peer is idle.
            peer.sendall(b"\x1b[?2004hUAT$ ")
            expect_paint(display, b"UAT$")
            write_all(display, b"p")
            expect_input(peer, b"p")
            assert not select.select([display], [], [], 0.12)[0], "unverified input changed the display"
            peer.sendall(b"p")
            expect_paint(display, b"\x1b[1;6Hp")
            write_all(display, b"w\r")
            expect_input(peer, b"w")
            expect_paint(display, b"\x1b[1;7H\x1b[0;4mw")  # The peer has sent no echo for w.
            expect_no_input(peer, "Enter escaped before the predicted edit was confirmed")
            peer.sendall(b"w")
            expect_paint(display, b"\x1b[1;7Hw")
            expect_input(peer, b"\r")
            peer.sendall(b"\r\nPassword: ")
            expect_paint(display, b"Password:")
            write_all(display, b"secret\r")
            expect_input(peer, b"secret\r")
            assert not select.select([display], [], [], 0.12)[0], "input with echo off changed the display"
            peer.sendall(b"\x1b[H\x1b[2J\x1b[?2004hDEV$ \x1b]133;B;sshf=1\a\x1b[K")
            expect_paint(display, b"DEV")
            write_all(display, b"p")
            expect_input(peer, b"p")
            expect_paint(display, b"\x1b[1;6H\x1b[0;4mp")  # The peer has sent no echo.
            write_all(display, b"wd\r")
            expect_input(peer, b"wd")
            peer.sendall(b"pw")
            assert not select.select([peer], [], [], 0.12)[0], "Enter escaped before complete echo"
            peer.sendall(b"d")
            expect_input(peer, b"\r")
            peer.sendall(b"\r\nCANCEL$ \x1b]133;B;sshf=1\a")
            expect_paint(display, b"CANCEL$")
            write_all(display, b"a\r")
            expect_input(peer, b"a")
            expect_paint(display, b"Ctrl+C")
            write_all(display, b"\x03")
            expect_input(peer, b"\x03")
            peer.sendall(b"a")
            expect_no_input(peer, "late echo released a cancelled Enter")
            peer.sendall(b"\r\n/test\r\nNEXT$ \x1b]133;B;sshf=1\a")
            expect_paint(display, b"NEXT$")
            write_all(display, b"x\r")
            expect_input(peer, b"x")
            expect_paint(display, b"Ctrl+C")
            peer.sendall(b"z")
            expect_paint(display, b"z")
            write_all(display, b"\r")
            expect_no_input(peer, "repeated Enter released Enter after a mismatch")
            write_all(display, b"\x03")
            expect_input(peer, b"\x03")
            expect_no_input(peer, "cancelled Enter reached SSH")
            peer.sendall(b"\r\nTIMEOUT$ \x1b]133;B;sshf=1\a")
            expect_paint(display, b"TIMEOUT$")
            write_all(display, b"q\r")
            expect_input(peer, b"q")
            expect_paint(display, b"Ctrl+C")
            assert not select.select([peer], [], [], 3.2)[0], "Enter escaped during timeout"
            write_all(display, b"\r")
            expect_no_input(peer, "repeated Enter released Enter after timeout")
            write_all(display, b"\x03")
            expect_input(peer, b"\x03")
            expect_no_input(peer, "cancelled Enter reached SSH")

            peer.sendall(b"\r\n\x1b[?2004lPASTE-OFF")
            expect_paint(display, b"PASTE-OFF")
            multiline = b"\x1b[200~first\nsecond\nthird\x1b[201~"
            write_all(display, multiline + b"!")
            expect_input(peer, b"!")
            expect_no_input(peer, "paste reached SSH while remote bracketed paste was disabled")

            peer.sendall(b"\x1b[24;1H\x1b[?2004hPASTE-ON")
            expect_paint(display, b"PASTE-ON")
            write_all(display, multiline[:6])
            # Unchanged cells can split a status label across ANSI writes.
            notice = expect_paint(display, b"[Cap")
            assert b"\x1b[23;" in notice, "paste notice did not move away from the command row"
            assert b"\x1b[24;1H" not in notice, "paste notice overwrote the command row"
            write_all(display, multiline[6:] + b"?")
            expect_input(peer, multiline + b"?")
            peer.sendall(b"\x1b[24;9HREMOTE-PASTE-ECHO")
            # Readline's echoed text takes over before the notice timeout.
            expect_paint(display, b"REMOTE-PASTE-ECHO", timeout=1)
            peer.sendall(b"\x1b[7;1H")

            # More chunks than the outgoing ring, followed immediately by another key.
            payload = b"0123456789abcdef" * 20000
            framed = b"\x1b[200~" + payload + b"\x1b[201~"
            write_all(display, framed[:6])
            expect_paint(display, b"[Cap")
            expect_no_input(peer, "paste opening marker reached SSH before capture finished")
            write_all(display, framed[6:] + b"!")
            expect_paint(display, b"Writing paste")
            expect_input(peer, framed + b"!")
            expect_paint(display, b"Written to Terminal")
            write_all(display, b"\x1b[200~bad\x03byte\x1b[201~.")
            expect_input(peer, b".")

            write_all(display, b"\x1b[200~" + b"a" * (4 * 1024 * 1024 + 1))
            expect_paint(display, b"[Paste exceeds")
            expect_no_input(peer, "oversized paste sent bytes before its closing marker")
            write_all(display, b"\x1b[201~+")
            expect_input(peer, b"+")
            peer.sendall(b"\r\nFINAL$ \x1b]133;B;sshf=1\a")
            expect_paint(display, b"FINAL$")
            write_all(display, b"exit\r")
            expect_input(peer, b"exit")
            # Disconnect before echo: the held Enter must be discarded.



if __name__ == "__main__":
    if pathlib.Path(sys.argv[0]).name == "ssh":
        ssh_peer()
    else:
        with tempfile.TemporaryDirectory() as temp:
            exercise_fragmented_paste(sys.argv[1], temp)
            exercise(sys.argv[1], temp)
            exercise(sys.argv[1], temp, native=True)
