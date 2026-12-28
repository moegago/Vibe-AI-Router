"""SSH sessions for the web terminal (POSIX pty; pywinpty or pipes on Windows)."""
import os
import secrets
import shutil
import signal
import subprocess
import threading
import time

WINDOWS = os.name == "nt"
if not WINDOWS:
    import fcntl
    import pty
    import struct
    import termios

MAX_SESSIONS = 8
MAX_BUFFER = 512 * 1024
ABANDONED_AFTER = 45  # seconds without a poll from the browser


class Session:
    def __init__(self, argv, cols, rows):
        self.id = secrets.token_urlsafe(24)
        self.buffer = bytearray()
        self.closed = False
        self.last_poll = time.monotonic()
        self.cond = threading.Condition()
        self._fd = self._pid = self._proc = self._winpty = None
        if not WINDOWS:
            pid, fd = pty.fork()
            if pid == 0:  # child: only exec
                try:
                    os.execvpe(argv[0], argv, dict(os.environ, TERM="xterm-256color"))
                finally:
                    os._exit(127)
            self._pid, self._fd = pid, fd
            self.resize(cols, rows)
        else:
            try:
                from winpty import PtyProcess  # optional: pip install pywinpty
                self._winpty = PtyProcess.spawn(argv, dimensions=(rows, cols))
            except ImportError:
                # Without a pseudo console only key based logins work.
                self._proc = subprocess.Popen(
                    [argv[0], "-tt", "-o", "BatchMode=yes", *argv[1:]],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
        threading.Thread(target=self._pump, daemon=True).start()

    def _read(self):
        if self._winpty:
            return self._winpty.read(4096).encode("utf-8", "replace")
        if self._proc:
            return self._proc.stdout.read(4096)
        return os.read(self._fd, 4096)

    def _pump(self):
        try:
            while True:
                data = self._read()
                if not data:
                    break
                with self.cond:
                    self.buffer += data
                    del self.buffer[:-MAX_BUFFER]
                    self.cond.notify_all()
        except (OSError, EOFError, ValueError):
            pass
        if self._pid:
            try:
                os.waitpid(self._pid, 0)
            except OSError:
                pass
        with self.cond:
            self._pid = None
            self.closed = True
            self.cond.notify_all()

    def poll(self, wait=15.0):
        self.last_poll = time.monotonic()
        with self.cond:
            self.cond.wait_for(lambda: self.buffer or self.closed, timeout=wait)
            data = bytes(self.buffer)
            self.buffer.clear()
        self.last_poll = time.monotonic()
        return data, self.closed

    def write(self, text):
        if self.closed:
            return
        if self._winpty:
            self._winpty.write(text)
        elif self._proc:
            self._proc.stdin.write(text.replace("\r", "\n").encode())
        else:
            data = text.encode()
            while data:
                data = data[os.write(self._fd, data):]

    def resize(self, cols, rows):
        if self._winpty:
            self._winpty.setwinsize(rows, cols)
        elif self._fd is not None and not self.closed:
            fcntl.ioctl(self._fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def kill(self):
        try:
            if self._winpty:
                self._winpty.terminate(force=True)
            elif self._proc:
                self._proc.kill()
            elif self._pid:
                os.kill(self._pid, signal.SIGKILL)
        except OSError:
            pass


class Manager:
    def __init__(self):
        self.sessions = {}
        self.lock = threading.Lock()
        threading.Thread(target=self._reap, daemon=True).start()

    def open(self, host, user, port, cols, rows):
        ssh = shutil.which("ssh")
        if not ssh:
            raise RuntimeError("no OpenSSH client found on the web UI host")
        with self.lock:
            if len(self.sessions) >= MAX_SESSIONS:
                raise RuntimeError("too many open terminals")
            argv = [ssh, "-o", "StrictHostKeyChecking=accept-new", "-o", "ConnectTimeout=10",
                    "-p", str(port), "-l", user, "--", host]
            session = Session(argv, cols, rows)
            self.sessions[session.id] = session
            return session

    def get(self, sid):
        with self.lock:
            return self.sessions.get(sid)

    def close(self, sid):
        with self.lock:
            session = self.sessions.pop(sid, None)
        if session:
            session.kill()

    def _reap(self):
        while True:
            time.sleep(10)
            with self.lock:
                stale = [s for s, v in self.sessions.items() if time.monotonic() - v.last_poll > ABANDONED_AFTER]
            for sid in stale:
                self.close(sid)
