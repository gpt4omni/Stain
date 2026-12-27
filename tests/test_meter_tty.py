"""Exercise the synthetic frames test binary in a private Linux terminal."""
import errno
import os
import pty
import subprocess
import sys
import tempfile


def terminal(binary, mode="meter", redirect=None, background=False):
    with tempfile.TemporaryFile() as sink:
        pid, master = pty.fork()
        if pid == 0:
            if redirect:
                os.dup2(sink.fileno(), redirect)
            if background:
                job = os.fork()
                if job:
                    os._exit(os.waitstatus_to_exitcode(os.waitpid(job, 0)[1]))
                os.setpgid(0, 0)
            os.execv(binary, [binary, mode])
        data = bytearray()
        try:
            while chunk := os.read(master, 8192):
                data.extend(chunk)
        except OSError as error:
            if error.errno != errno.EIO:  # Linux signals PTY closure this way.
                raise
        finally:
            os.close(master)
        assert os.waitpid(pid, 0)[1] == 0, data
        assert not sink.tell()
        return data.decode("ascii")


if __name__ == "__main__":
    frames = sys.argv[1]
    text = terminal(frames)
    assert text.startswith("\rStain") and text.endswith("\r\n")
    assert "join joining\rStain" in text  # Progress updates reuse one line.
    lines = [" ".join(line.split()) for line in text.splitlines()]
    assert "Stain game waiting target 1280x720 join loaded" in lines
    assert "Stain menu waiting target 1119x720 join left" in lines
    assert any(" FPS target 1114x720 join left" in line for line in lines)
    assert not terminal(frames, "disabled")
    assert not terminal(frames, "smoke")
    assert not terminal(frames, redirect=1)
    assert not terminal(frames, redirect=2)
    assert not terminal(frames, background=True)
    piped = subprocess.run([frames, "meter"], capture_output=True, check=True)
    assert not piped.stdout and not piped.stderr
