# HelixFS

HelixFS is a [FUSE 3](https://github.com/libfuse/libfuse) file system for a storage device that can only append data. Once it is mounted, `ls`, `cat`, `cp`, `mkdir`, `mv`, `rm` and `touch` work on it like on any other directory.

It was written for CS 537 (Fall 2026), Project 5.

## The problem

The target device is the fictional **Acme HelixDrive Model 1000**, which stores data in a synthetic DNA strand. The device manual is [HelixDrive.pdf](HelixDrive.pdf). It behaves differently from a normal disk:

- **Append-only.** Each `helix_write()` adds one block of 1 byte to 64 KiB at the end of the strand. Blocks can't be changed or erased.
- **Unpredictable addresses.** The device picks each block's offset. A block takes about 2.56x its data size on the strand, so you can't compute offsets.
- **Flaky writes.** About 1 write in 100 fails and must be retried. A failed attempt still uses up strand space.
- **No block listing.** You can find the newest block, and each block links to the one before it. Walking the whole chain is slow on a large strand, so mounting can't use it.

HelixFS has to give you a real POSIX file system anyway. Completed operations must survive an unmount and a `kill -9`. An interrupted operation must be either fully applied or not applied at all. Mount time must not grow with the amount of history on the strand.

Since no one owns a HelixDrive, [helix.c](helix.c) emulates it and keeps the strand in an ordinary image file. `helix.c` and `helix.h` are course-provided and are not modified.

## How it works

The full write-up is in [design.pdf](design.pdf). In short:

- **Copy-on-write records.** Everything is stored as small immutable records in four types: `DATA` (a 4 KiB chunk of a file or directory), `TREE` (a radix-tree node), `INODE`, and `COMMIT`. Each record carries a 32-byte header.
- **Two persistent radix trees.** One tree maps inode number to inode. Each inode points to a second tree that maps chunk number to data chunk. Updating a key writes a new leaf and the path above it, and shares everything else. A lookup touches at most 64 branches.
- **One commit per operation.** Each mutating FUSE callback appends its new records, then one `COMMIT` record holding the new inode-map root. The change is visible only once the `COMMIT` is on the strand. A crash mid-operation leaves the previous commit as the latest valid state.
- **Fast mount.** Every record also stores the address of the last complete commit. Mount reads the last block, follows that pointer to a `COMMIT`, then loads the root directory. This is about five block reads and never calls `helix_get_prev_block_offset()`. Deleted files and old versions add no mount cost.
- **Write faults.** Every `helix_write()` is retried until it succeeds, so a fault never fails or half-applies an operation.
- **Sparse files.** An all-zero chunk is stored as a hole, and file offsets are 64-bit.

## Repository layout

| File | Purpose |
| --- | --- |
| [helixfs.c](helixfs.c) | FUSE layer: callbacks, path lookup, directories, open-handle tracking. |
| [helixfs_store.c](helixfs_store.c), [helixfs_store.h](helixfs_store.h) | On-device format: records, radix trees, transactions, commit and mount recovery. |
| [helix.c](helix.c), [helix.h](helix.h), [crc32.c](crc32.c), [crc32.h](crc32.h) | HelixDrive emulator (provided, unmodified). |
| [fuse_test.sh](fuse_test.sh) | Shell tests through a real mount (provided). |
| [crash_test.c](crash_test.c) | Kills the file system at random moments and checks nothing was lost (provided). |
| [tests/edge_test.py](tests/edge_test.py) | Extra FUSE integration tests with a high fault rate. |
| [tests/store_crash_test.c](tests/store_crash_test.c) | Simulates a crash after every device-write boundary of the storage layer. |
| [tests/benchmark.py](tests/benchmark.py) | Measures space amplification and mount time. Results are in [measurements.json](measurements.json). |
| [helix_test.c](helix_test.c), [run_tests.sh](run_tests.sh) | Tests of the emulator itself, not of HelixFS. |
| [scripts/build_design.py](scripts/build_design.py) | Regenerates [design.pdf](design.pdf). |
| [p5-instructions.pdf](p5-instructions.pdf), [p5-rubric.pdf](p5-rubric.pdf) | The assignment handout and grading rubric. |

## Requirements

- Linux with libfuse3 (3.10 or later), a C11 compiler, `make` and `pkg-config`.
- Python 3 for the extra tests and the benchmark.
- `/dev/fuse` and permission to mount.

On Debian or Ubuntu:

```sh
sudo apt-get install -y libfuse3-dev fuse3 pkg-config
```

If you run inside Docker, start the container with `--device /dev/fuse --cap-add SYS_ADMIN --security-opt apparmor:unconfined`.

FUSE on macOS (macFUSE) is a different version of the library, and this code won't compile against it. Build and run on Linux or in the container.

## Build

```sh
make
```

This produces the `helixfs` binary. `make clean` removes the build output.

## Use

```sh
mkdir -p mnt
./helixfs disk.img mnt          # mount (runs in the background)
echo hello > mnt/hello.txt
mkdir mnt/docs && cp /etc/hostname mnt/docs/
ls -l mnt
fusermount3 -u mnt              # unmount
```

- `disk.img` is the image file. If it doesn't exist, it is created as an empty file system holding only the root directory. Mounting it again later restores everything.
- Add `-f` to stay in the foreground and `-d` to print every FUSE request. Open a second shell to use the mount. The program always runs single-threaded.
- Don't mount the same image twice at once.
- If you see "Transport endpoint is not connected", HelixFS died while mounted. Run `fusermount3 -u mnt` (add `-z` if it says the mount is busy).

### Environment variables

| Variable | Effect |
| --- | --- |
| `HELIX_FAULT_RATE` | Chance (0 to 1) that a device write fails. Default is 0.01. Set it to 0 while debugging. |
| `HELIX_SEED` | Seed for the emulator's random choices, so a run can be repeated. |
| `HELIXFS_STATS` | If set, prints the number of block reads done at mount. |

```sh
HELIX_FAULT_RATE=0.2 HELIX_SEED=42 ./helixfs disk.img mnt -f -s
```

## What is supported

- Regular files and directories, nested to any depth, with files larger than one block.
- `getattr`, `readdir`, `mkdir`, `rmdir`, `create`, `open`, `read`, `write`, `truncate`, `unlink`, `rename`, `utimens`, `flush` and `fsync`.
- Writes at any offset, including appends, in-place overwrites, and writes past the end of the file (the gap reads as zeros).
- The usual errors (`ENOENT`, `EEXIST`, `ENOTDIR`, `EISDIR`, `ENOTEMPTY`, ...). `rename` rejects directory cycles.
- A file you've unlinked stays readable and writable through descriptors that are still open.

**Not supported:** permission checks, `chmod`/`chown`, hard links, symlinks and extended attributes.

## Limitations

- **Space is never reclaimed.** The device is append-only, so deleted or overwritten data stays on the strand. With the benchmark workload, the image reaches about 3.3x the cumulative bytes written to the file. Most of that is the device's own 2.56x encoding.
- Directory lookup is linear, and each directory change rewrites that directory's entries.
- Every mutating call commits before it returns, which is safe but slow for many small writes.

## Testing

Run these inside the container, where FUSE works:

```sh
make test              # fuse_test.sh, crash_test (100 rounds, seed 7), tests/edge_test.py
make test-boundaries   # store_crash_test: crash after every device write
make benchmark         # writes measurements.json
./run_tests.sh         # emulator tests only
```

`make test` runs with write faults turned on.

## Measurements

[measurements.json](measurements.json) holds one run of [tests/benchmark.py](tests/benchmark.py). It used a 1 MiB file, repeated 4 KiB overwrites, a 5% fault rate and seed 42.

| Overwrites | Image size | Space amplification | Median mount time | Block reads at mount |
| ---: | ---: | ---: | ---: | ---: |
| 10 | 3.2 MB | 2.95x | 23.4 ms | 5 |
| 1,000 | 16.8 MB | 3.26x | 24.9 ms | 5 |
| 5,000 | 71.6 MB | 3.32x | 22.7 ms | 5 |

The image grows about 22x, while mount time and mount reads stay flat.
