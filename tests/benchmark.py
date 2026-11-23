#!/usr/bin/env python3
"""Measure physical image bytes / cumulative file bytes and mount history cost.

No image is kept in the repository. Results are JSON on stdout.
Run: python3 tests/benchmark.py > measurements.json
"""
import json
import os
import re
import statistics
from edge_test import MountedFS


def main():
    fs = MountedFS(fault_rate="0.05")
    rows = []
    try:
        fs.mount()
        payload = bytes(range(256)) * 4096  # 1 MiB, deterministic byte pattern.
        file = fs.mountpoint / "data"
        file.write_bytes(payload)
        total = len(payload)
        done = 0
        for history in (10, 1000, 5000):
            fd = os.open(file, os.O_RDWR)
            try:
                for _ in range(history - done):
                    assert os.pwrite(fd, payload[:4096], 0) == 4096
                    total += 4096
            finally:
                os.close(fd)
            done = history
            fs.unmount()
            physical = fs.image.stat().st_size
            timings, reads = [], []
            for _ in range(5):
                timings.append(fs.mount())
                assert file.stat().st_size == len(payload)
                text = (fs.temp / "helixfs.log").read_text()
                reads.append(int(re.findall(r"mount_reads=(\d+)", text)[-1]))
                fs.unmount()
            rows.append(dict(overwrites=history, cumulative_file_bytes=total,
                             live_file_bytes=len(payload), image_bytes=physical,
                             space_amplification=physical / total,
                             mount_ms=timings, mount_min_ms=min(timings),
                             mount_median_ms=statistics.median(timings),
                             filesystem_mount_reads=reads))
            if history != 5000:
                fs.mount()
        print(json.dumps(dict(fault_rate=.05, helix_seed=42,
                              workload="1 MiB file; repeated same-content 4 KiB pwrite at offset 0",
                              mount_samples=5, results=rows), indent=2))
    finally:
        fs.close()


if __name__ == "__main__":
    main()
