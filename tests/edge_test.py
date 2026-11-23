#!/usr/bin/env python3
"""Real FUSE integration tests; run inside the course container after make."""
import errno
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


class MountedFS:
    def __init__(self, executable=None, fault_rate="0.2"):
        self.executable = str(Path(executable or Path(__file__).resolve().parents[1] / "helixfs").resolve())
        self.temp = Path(tempfile.mkdtemp(prefix="helixfs_edge_"))
        self.image = self.temp / "disk.img"
        self.mountpoint = self.temp / "mnt"
        self.mountpoint.mkdir()
        self.process = None
        self.log = None
        self.env = dict(os.environ, HELIX_FAULT_RATE=fault_rate,
                        HELIX_SEED="42", HELIXFS_STATS="1")

    def mount(self):
        self.log = open(self.temp / "helixfs.log", "ab", buffering=0)
        start = time.monotonic()
        self.process = subprocess.Popen(
            [self.executable, str(self.image), str(self.mountpoint), "-f"],
            env=self.env, stdout=self.log, stderr=self.log)
        while time.monotonic() - start < 10:
            if subprocess.run(["mountpoint", "-q", str(self.mountpoint)]).returncode == 0:
                os.stat(self.mountpoint)
                return (time.monotonic() - start) * 1000
            if self.process.poll() is not None:
                break
            time.sleep(.002)
        raise RuntimeError((self.temp / "helixfs.log").read_text())

    def unmount(self):
        if self.process is None:
            return
        subprocess.run(["fusermount3", "-u", str(self.mountpoint)], check=True)
        if self.process.wait(timeout=10) != 0:
            raise RuntimeError((self.temp / "helixfs.log").read_text())
        self.log.close()
        self.process = None

    def close(self):
        try:
            self.unmount()
        finally:
            if self.process is not None:
                self.process.kill()
                self.process.wait()
                subprocess.run(["fusermount3", "-uz", str(self.mountpoint)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                self.log.close()
            shutil.rmtree(self.temp)


def expect_errno(code, action):
    try:
        action()
    except OSError as exc:
        assert exc.errno == code, (exc, code)
    else:
        raise AssertionError("operation unexpectedly succeeded")


def main():
    fs = MountedFS()
    try:
        fs.mount()
        p = fs.mountpoint
        # A removed open inode remains usable, without resurrecting its name.
        fd = os.open(p / "open", os.O_RDWR | os.O_CREAT, 0o644)
        os.write(fd, b"old")
        fd2 = os.open(p / "open", os.O_RDWR)
        os.unlink(p / "open")
        assert os.fstat(fd).st_nlink == 0
        os.pwrite(fd, b"new", 0)
        assert os.pread(fd2, 3, 0) == b"new"
        os.ftruncate(fd2, 1)
        assert os.pread(fd, 10, 0) == b"n"
        assert not (p / "open").exists()
        os.close(fd2)
        os.close(fd)
        # Rename must preserve open handles for both source and replaced target.
        (p / "source").write_bytes(b"source")
        (p / "dest").write_bytes(b"victim")
        source = os.open(p / "source", os.O_RDWR)
        dest = os.open(p / "dest", os.O_RDWR)
        os.rename(p / "source", p / "dest")
        os.pwrite(source, b"S", 0)
        assert (p / "dest").read_bytes() == b"Source"
        assert os.pread(dest, 10, 0) == b"victim"
        assert os.fstat(dest).st_nlink == 0
        os.close(source)
        os.close(dest)
        # Shrinking and later growth must never expose discarded bytes.
        data = bytes(range(256)) * 40
        (p / "truncate").write_bytes(data)
        os.truncate(p / "truncate", 4099)
        os.truncate(p / "truncate", 20000)
        expected = data[:4099] + bytes(20000 - 4099)
        assert (p / "truncate").read_bytes() == expected
        # Sparse mapping is keyed by a full 64-bit chunk index.
        fd = os.open(p / "huge", os.O_CREAT | os.O_RDWR, 0o644)
        far = (1 << 40) + 17
        os.pwrite(fd, b"END", far)
        assert os.fstat(fd).st_size == far + 3
        assert os.pread(fd, 23, far - 20) == bytes(20) + b"END"
        os.close(fd)
        # Cross-directory moves, replacement, cycles, type and name errors.
        (p / "a").mkdir()
        (p / "b").mkdir()
        (p / "a/sub").mkdir()
        (p / "a/sub/file").write_bytes(b"nested")
        os.rename(p / "a/sub", p / "b/sub")
        assert (p / "b/sub/file").read_bytes() == b"nested"
        expect_errno(errno.EINVAL, lambda: os.rename(p / "b", p / "b/sub/loop"))
        expect_errno(errno.ENOTEMPTY, lambda: os.rmdir(p / "b"))
        expect_errno(errno.EISDIR, lambda: os.unlink(p / "b"))
        expect_errno(errno.ENOTDIR, lambda: os.rmdir(p / "dest"))
        expect_errno(errno.EEXIST, lambda: os.mkdir(p / "a"))
        expect_errno(errno.ENOTDIR, lambda: os.stat(p / "dest/child"))
        longname = "x" * 255
        (p / longname).write_bytes(b"long")
        os.utime(p / "dest", ns=(123456789012345678, 987654321012345678))
        assert os.stat(p / "dest").st_mtime_ns == 987654321012345678
        fs.unmount()
        fs.mount()
        assert (p / "truncate").read_bytes() == expected
        assert (p / "dest").read_bytes() == b"Source"
        assert (p / "b/sub/file").read_bytes() == b"nested"
        assert (p / longname).read_bytes() == b"long"
        assert os.stat(p / "huge").st_size == far + 3
        assert not (p / "open").exists()
        assert not (p / "source").exists()
        assert os.stat(p / "dest").st_mtime_ns == 987654321012345678
        print("PASS: open/unlink, rename handles, truncate/regrow, 1 TB sparse file,")
        print("      directory moves, POSIX errors, long names, timestamps, remount (20% faults)")
    finally:
        fs.close()


if __name__ == "__main__":
    main()
