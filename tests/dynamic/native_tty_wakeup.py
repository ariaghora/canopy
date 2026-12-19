import codecs
import fcntl
import os
import pty
import select
import shutil
import signal
import struct
import termios

# 1. os.get_terminal_size via real PTY + TIOCSWINSZ
mfd, sfd = pty.openpty()
try:
    fcntl.ioctl(sfd, termios.TIOCSWINSZ, struct.pack("HHHH", 37, 119, 0, 0))
    sz = os.get_terminal_size(sfd)
    assert isinstance(sz, os.terminal_size)
    assert (sz.columns, sz.lines) == (119, 37)
    assert tuple(sz) == (119, 37)

    fcntl.ioctl(sfd, termios.TIOCSWINSZ, struct.pack("HHHH", 42, 132, 0, 0))
    sz2 = os.get_terminal_size(sfd)
    assert (sz2.columns, sz2.lines) == (132, 42)
finally:
    os.close(mfd)
    os.close(sfd)

# Non-tty fd must raise OSError
pr, pw = os.pipe()
try:
    try:
        os.get_terminal_size(pr)
        assert False, "expected OSError on pipe fd"
    except OSError:
        pass
finally:
    os.close(pr)
    os.close(pw)

# shutil.get_terminal_size returns a valid terminal_size
ssz = shutil.get_terminal_size(fallback=(91, 29))
assert isinstance(ssz, os.terminal_size) and ssz.columns > 0 and ssz.lines > 0
print("1. get_terminal_size OK:", (sz.columns, sz.lines), (sz2.columns, sz2.lines))

# 2. signal.Handlers enum + signal.set_wakeup_fd async-signal-safe pipe write
assert hasattr(signal, "Handlers")
assert signal.Handlers.SIG_DFL == signal.SIG_DFL
assert signal.Handlers.SIG_IGN == signal.SIG_IGN

# Blocking fd must raise ValueError
br, bw = os.pipe()
try:
    try:
        signal.set_wakeup_fd(bw)
        assert False, "expected ValueError for blocking fd"
    except ValueError:
        pass
finally:
    os.close(br)
    os.close(bw)

rfd, wfd = os.pipe()
os.set_blocking(rfd, False)
os.set_blocking(wfd, False)
old_handler = signal.signal(signal.SIGUSR1, lambda signum, frame: None)
prev_fd = signal.set_wakeup_fd(wfd, warn_on_full_buffer=False)
try:
    os.kill(os.getpid(), signal.SIGUSR1)
    rr, _, _ = select.select([rfd], [], [], 2.0)
    assert rr == [rfd], "wakeup pipe did not become readable"
    data = os.read(rfd, 16)
    assert data == bytes([signal.SIGUSR1]), f"unexpected wakeup bytes: {data!r}"
finally:
    restored = signal.set_wakeup_fd(prev_fd)
    signal.signal(signal.SIGUSR1, old_handler)
    os.close(rfd)
    os.close(wfd)
assert restored == wfd
print("2. signal.set_wakeup_fd OK:", len(data), data[0] == signal.SIGUSR1)

# 3. codecs.getincrementaldecoder("utf-8") split multi-byte sequence
dec = codecs.getincrementaldecoder("utf-8")()
raw = "héllo🚀".encode("utf-8")
parts = []
for i in range(len(raw)):
    parts.append(dec.decode(raw[i:i + 1], final=False))
parts.append(dec.decode(b"", final=True))
assert "".join(parts) == "héllo🚀"
print("3. codecs incremental UTF-8 OK:", "".join(parts))
