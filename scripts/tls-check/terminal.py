"""usage: terminal.py SECONDS COMMAND...

Runs COMMAND on a terminal of its own, where nobody types anything, and ends it when its time is up. A TLS library that wants the password of a key asks for it there."""
import os
import pty
import select
import signal
import sys
import time

child, terminal = pty.fork()
if child == 0:
    os.execvp(sys.argv[2], sys.argv[2:])
end = time.monotonic() + float(sys.argv[1])
late = False
while not late:
    late = time.monotonic() > end
    if select.select([terminal], [], [], 0.2)[0]:
        try:
            said = os.read(terminal, 65536)
        except OSError:  # how Linux reports that the last user of the terminal is gone
            break
        if not said:
            break
        sys.stdout.buffer.write(said.replace(b"\r\n", b"\n"))
        sys.stdout.flush()
if late:
    os.kill(child, signal.SIGKILL)
    print(f"\nterminal.py: still running after {sys.argv[1]} s")
status = os.waitstatus_to_exitcode(os.waitpid(child, 0)[1])
if status < 0:
    print(f"terminal.py: ended by {signal.Signals(-status).name}")
sys.exit(status if status >= 0 else 128 - status)
