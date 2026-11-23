#!/usr/bin/env python3
"""Regenerate the assignment report from measurements.json (requires reportlab)."""
import json
from pathlib import Path
from xml.sax.saxutils import escape
from reportlab.lib import colors
from reportlab.lib.enums import TA_LEFT
from reportlab.lib.styles import ParagraphStyle, getSampleStyleSheet
from reportlab.lib.units import inch
from reportlab.platypus import (SimpleDocTemplate, Paragraph, Spacer, Table,
                               TableStyle, PageBreak, Preformatted)

ROOT = Path(__file__).resolve().parents[1]
DATA = json.loads((ROOT / "measurements.json").read_text())
styles = getSampleStyleSheet()
styles.add(ParagraphStyle("BodyHFS", fontName="Helvetica", fontSize=9.5,
                          leading=13, spaceAfter=7, textColor=colors.HexColor("#243247")))
styles.add(ParagraphStyle("SmallHFS", parent=styles["BodyHFS"], fontSize=8.4,
                          leading=11, spaceAfter=5))
styles.add(ParagraphStyle("TitleHFS", fontName="Helvetica-Bold", fontSize=25,
                          leading=29, textColor=colors.HexColor("#17375e"), spaceAfter=12))
styles.add(ParagraphStyle("HeadHFS", fontName="Helvetica-Bold", fontSize=13,
                          leading=17, spaceBefore=11, spaceAfter=8,
                          textColor=colors.HexColor("#17375e")))
styles.add(ParagraphStyle("CodeHFS", fontName="Courier", fontSize=8.4,
                          leading=11, spaceAfter=10))
story = []

def p(text, small=False):
    story.append(Paragraph(text, styles["SmallHFS" if small else "BodyHFS"]))

def head(text):
    story.append(Paragraph(text, styles["HeadHFS"]))

def title(kicker, text):
    p(kicker.upper(), True)
    story.append(Paragraph(text, styles["TitleHFS"]))

def code(text):
    story.append(Preformatted(text, styles["CodeHFS"]))

def table(rows, widths):
    cells = [[Paragraph(escape(str(c)), styles["SmallHFS"]) for c in row] for row in rows]
    t = Table(cells, colWidths=widths, repeatRows=1, hAlign="LEFT")
    t.setStyle(TableStyle([
        ("BACKGROUND", (0, 0), (-1, 0), colors.HexColor("#e8eff7")),
        ("VALIGN", (0, 0), (-1, -1), "TOP"),
        ("LEFTPADDING", (0, 0), (-1, -1), 8),
        ("RIGHTPADDING", (0, 0), (-1, -1), 8),
        ("TOPPADDING", (0, 0), (-1, -1), 6),
        ("BOTTOMPADDING", (0, 0), (-1, -1), 5),
        ("LINEBELOW", (0, 0), (-1, 0), .6, colors.HexColor("#acbbcc")),
        ("LINEBELOW", (0, 1), (-1, -1), .3, colors.HexColor("#dce3ec")),
    ]))
    story.append(t)
    story.append(Spacer(1, 10))

def page():
    story.append(PageBreak())

# Page 1: actual persistent representation.
title("CS 537 / Project 5 / Design report", "HelixFS")
p("A FUSE 3 file system on an append-only HelixDrive. The design uses stable inode numbers, immutable radix-tree indexes, and one durable commit per mutating FUSE callback.")
head("1. Storage layout")
p("All persistent state is accessed through the unmodified helix.c / helix.h API. Every record has a 32-byte header: magic HELIXFS1 (8 bytes), version/type (8), previous committed record address (8), and payload length (8). The high 32 bits of version/type hold version 1; the low 32 bits hold the record type. Integers are explicitly encoded little-endian. UINT64_MAX denotes an absent address; offset zero is valid.")
table([
    ["Record", "Payload", "Contents"],
    ["DATA", "4,096 bytes", "One logical file/directory chunk. Entirely zero chunks are holes."],
    ["TREE", "40 bytes", "key, value, left child, right child, selected bit (five 64-bit fields)."],
    ["INODE", "104 bytes", "Inode number, mode, uid, gid, links, size, data-map root, and three sec/nsec timestamps."],
    ["COMMIT", "16 bytes", "Inode-map root address and next unused inode number."],
], [66, 83, 355])
p("The total record size includes the 32-byte header and is always below Helix's 65,536-byte payload limit. Helix supplies framing, CRC and ECC; HelixFS does not depend on their internal encoding.")
head("2. Two uses of the inode-table index")
code("COMMIT -> inode-map root\n            inode number -> INODE record\n                              data-map root\n                                chunk number -> DATA record")
p("Both maps are persistent compressed binary radix (Patricia) trees over 64-bit keys. A leaf has bit=64 and holds a key/value pair. A branch selects bit 0..63; selected bits strictly decrease along a path. Each lookup visits at most 64 branches and one leaf. Updating a key writes a new leaf and ancestor path, sharing untouched subtrees. Removing a key collapses empty branches. No full inode-table copy or log replay is needed.")
p("Directories use the same chunk mapping as files. Each directory entry is 272 bytes: inode number (8), name length (8), and a zero-padded 256-byte name area. Names may contain up to 255 bytes. The root is inode 1. Directory entries refer to stable inode numbers rather than changing inode-record addresses.")

# Page 2: operational details and memory state.
page()
title("Design / mutation paths", "Updates and indexes")
head("3. Transaction staging")
p("hfs_begin copies the committed inode-map root and next-inode counter into a transaction. New blocks can be appended immediately, but the live store keeps its old root. hfs_commit appends one COMMIT record and only then publishes the new root and counter in RAM. Callback-local inode and directory copies isolate unsuccessful operations. Open-handle snapshots are updated only after the commit succeeds.")
table([
    ["Operation", "New persistent state before the final COMMIT"],
    ["create / mkdir", "Allocate an inode number; write new inode; add parent directory entry; write parent snapshot and changed inode-map paths. mkdir also updates parent link count."],
    ["write / overwrite", "Read partially covered chunks, preserve unaffected bytes, append changed chunks and data-map paths, then append the updated inode and inode-map path."],
    ["truncate", "Shrink: remove chunk keys beyond EOF and zero the retained chunk's tail. Grow: update size without allocating zero data. Append inode and inode-map path."],
    ["unlink / rmdir", "Remove parent entry and inode-map key. rmdir rejects a nonempty directory. Append updated parent snapshot/map; old device blocks remain."],
    ["rename", "Update source and destination entries in one transaction; remove a replaced target inode; update directory link counts and moving inode ctime. Reject directory cycles and type mismatches."],
    ["utimens", "Interpret UTIME_NOW / UTIME_OMIT and append updated inode/map. Changes are committed before success is returned."],
], [97, 407])
head("4. File reads, holes and arbitrary offsets")
p("For each requested byte range, read resolves the logical 4 KiB chunk number through the inode's data tree. A missing chunk returns zeros. EOF returns zero bytes. Partial overwrite reads the old chunk before replacing only the requested range. Shrink clears bytes past the new EOF, so later growth cannot expose discarded content. A 64-bit chunk key supports sparse offsets far above 4 GiB without allocating the intervening space.")
head("5. In-memory state and FUSE")
p("The mount stores the device handle, committed root/address, next inode number, and open handles. Inodes and directories are loaded on demand. An open handle retains an inode snapshot after unlink or rename-overwrite; subsequent reads/writes still work until close. Deleted inodes are removed from the persistent map immediately, so crashes do not accumulate orphan entries in the mount index.")
p("FUSE runs single-threaded (-s is inserted internally), with direct I/O and zero attribute/entry cache timeouts. write and other mutations synchronously commit before returning. flush/fsync need no deferred work. Path traversal is iterative; directory depth has no format-imposed limit. Directory lookup is linear, and directory mutations rewrite a compact snapshot; these are deliberate simplicity/space tradeoffs.")

# Page 3: recovery argument.
page()
title("Design / durability", "Mount and crash recovery")
head("6. Mount starts at the last valid block")
code("last = helix_get_last_block_offset(device)\nread last record\n  if COMMIT: use its address\n  otherwise: follow its previous-commit address\nread that COMMIT -> recover inode-map root and next inode number\nlook up inode 1 -> validate the root directory\nserve FUSE requests; load other state on demand")
p("Every noncommit record points directly to the last complete commit, not to the immediately preceding device block. Thus an interrupted operation does not require searching past its data or metadata. The implementation never calls helix_get_prev_block_offset. If the image contains no blocks, or only an interrupted initial format with previous-commit=NONE, it creates and commits a fresh root.")
p("Mount reads the final record, the chosen commit, the current inode-map path for inode 1, and the root inode. This is at most 68 filesystem-level block reads, independent of overwritten/deleted history. The same COMMIT is read twice in the clean-mount case for simple validation. A root-plus-one-file image takes five reads. Helix's own device-open discovery is separate and remains the supplied emulator's responsibility.")
head("7. Why the commit is the atomic boundary")
table([
    ["Crash point", "Recovered state"],
    ["Before any new record", "The old commit still names the old complete state."],
    ["After some data / tree / inode records", "The newest record's header directly names the old commit. No incomplete state is published."],
    ["During a device block write", "Helix presents a valid whole block or no block. A partial failed frame is not a discoverable record."],
    ["During COMMIT", "If the COMMIT is not valid, recover the old state; if valid, all referenced new blocks were already written, so recover the complete new state."],
    ["After COMMIT, before reply", "The whole new state may survive even though the caller did not receive success; this is allowed for an interrupted operation."],
    ["After callback success", "The COMMIT already exists, so the operation survives process death and remount."],
], [149, 355])
p("No old block is modified. Every new pointer is written after its target exists. The final commit selects one complete reachable graph. A cross-directory rename puts both directory changes under the same inode-map root, preventing the file from appearing half-moved. SIGKILL does not need cleanup code for correctness.")
head("8. Write faults")
p("Only EIO from helix_write is retried. Each retry uses the same record bytes and receives its address from the device. EINVAL and allocation errors are returned rather than retried indefinitely. Failed writes waste physical space but cannot publish a partial record. This argument uses the provided API's guarantees and the required process-crash model; it does not claim tolerance of arbitrary hardware corruption or multiple simultaneous mounts.")

# Page 4: actual measured data.
page()
title("Evaluation / reproducible workload", "Space and mount time")
head("9. Method")
p("Measurements were collected inside the supplied cs537 Docker container (Ubuntu 22.04.5 LTS, x86_64, GCC 11.4.0, libfuse3 3.10.5). HELIX_FAULT_RATE=0.05 and HELIX_SEED=42. tests/benchmark.py writes a deterministic 1 MiB file, then repeatedly overwrites its first 4 KiB with the same contents. The live file remains 1 MiB with identical bytes; history grows from 10 to 1,000 to 5,000 overwrites. Modification times change as expected.")
p("At each checkpoint the image's physical byte size is measured after unmount. Space amplification is image bytes divided by cumulative application file bytes written (including the original 1 MiB). This denominator is not live file size. Mount is sampled five times: timer starts before process launch and stops after the mount point is visible and root stat succeeds; unmount is excluded. Timings include process startup, FUSE and polling overhead and use warm host caches. Full precision samples are in measurements.json.")
rows = [["4 KiB overwrites", "File bytes written", "Image bytes", "Amplification"]]
for r in DATA["results"]:
    rows.append([f'{r["overwrites"]:,}', f'{r["cumulative_file_bytes"]:,}',
                 f'{r["image_bytes"]:,}', f'{r["space_amplification"]:.3f}x'])
table(rows, [106, 140, 140, 118])
rows = [["Overwrites", "Min mount (ms)", "Median (ms)", "Mount reads"]]
for r in DATA["results"]:
    assert len(set(r["filesystem_mount_reads"])) == 1
    rows.append([f'{r["overwrites"]:,}', f'{r["mount_min_ms"]:.2f}',
                 f'{r["mount_median_ms"]:.2f}', r["filesystem_mount_reads"][0]])
table(rows, [106, 140, 140, 118])
head("10. Interpretation")
p("Image size grows because overwrite never frees old data. Amplification exceeds the device's roughly 2.56x expansion because HelixFS also writes headers, changed tree paths, inode versions, commit records and failed-attempt bytes. The repeated 4 KiB update rewrites one data chunk, its data-tree path and the inode-map path. Small writes and directory snapshots can amplify space more severely than this workload.")
p("Despite the much larger history, mount block reads remain exactly five and median times remain in the same range. Timing noise is larger than any observable monotonic trend here; this is consistent with the stronger structural result that mount never follows history. The supplied fuse_test.sh also passed its separate history workload: 4,000 overwrites plus 500 creates and 500 deletes, with mount measurements of 58 ms before and 60 ms after.")
head("11. Space cannot be reclaimed on this device")
p("Unlink removes live references; it cannot erase physical blocks. No segment cleaner can reclaim capacity on an append-only HelixDrive. Eventually the medium needs replacement or migration: copy only the live reachable state to a new device and switch to it. That migration is outside this assignment. RAM for temporary directories and closed handles is released normally; it does not retain device history.")

# Page 5: verification and reproduction.
page()
title("Validation / implementation map", "Build and verification")
head("12. Results")
table([
    ["Check", "Observed result"],
    ["Container build", "make succeeds with -std=c11 -Wall -Wextra; no compiler warnings."],
    ["Provided fuse_test.sh", "41 checks passed, 0 failed. Includes ordinary operations, remount, kill during copying, 40% write faults, and fast mount."],
    ["Provided crash_test", "100 rounds with seed 7 passed; 86 killed mid-workload; 6,917 operations completed before kills. One interrupted operation had committed and survived whole."],
    ["Additional FUSE edges", "Passed with 20% faults: open/unlink, rename-overwrite handles, truncate/regrow, a sparse write near 1 TiB, cycle/type errors, 255-byte names, nanosecond timestamps, and remount."],
    ["Every successful write boundary", "SIGKILL after each of 3 initial-format writes and 15 writes in a 12,000-byte overwrite. Every recovery yielded a complete state, with 20% injected write faults."],
    ["Memory / undefined behavior", "Boundary test compiled with AddressSanitizer and UndefinedBehaviorSanitizer; no diagnostics in the passing run."],
], [147, 357])
p("These results describe the supplied and additional tests, not a proof that every possible workload is covered. The crash argument in section 7 explains the invariant independently of test timing.")
head("13. Reproduce inside the course container")
code("make\n./fuse_test.sh\nmake crash_test\n./crash_test -r 100 -s 7\npython3 tests/edge_test.py\nmake test-boundaries\nmake benchmark\n# Report generation additionally requires python3-reportlab:\nmake report")
p("The container must expose /dev/fuse and have SYS_ADMIN plus the required AppArmor setting. libfuse3-dev, fuse3 and pkg-config are build/runtime dependencies. Test images are temporary files outside the repository and are deleted by the test harness. measurements.json is retained as the measured evidence; no image is submitted.")
head("14. Source responsibilities and tradeoffs")
p("helixfs.c handles FUSE, paths, directory snapshots, timestamps and open-file lifetime. helixfs_store.c implements record encoding, persistent maps, chunk I/O, transaction commit and mount recovery. helixfs_store.h declares their shared interface. helix.c and helix.h are unchanged. No sidecar state file is used.")
p("The design favors explicit correctness over throughput: every changing callback commits synchronously; a directory edit rewrites that directory's snapshot; there is no block cache or batched transaction. Permission enforcement, hard/symbolic links and extended attributes are outside the required scope. Regular files are bounded by POSIX signed 64-bit offsets and available resources, not by a fixed block-pointer array.")


def footer(canvas, doc):
    canvas.saveState()
    canvas.setStrokeColor(colors.HexColor("#dce3ec"))
    canvas.line(54, 42, 558, 42)
    canvas.setFont("Helvetica", 8)
    canvas.setFillColor(colors.HexColor("#62758b"))
    canvas.drawString(54, 29, "HelixFS | CS 537 Project 5")
    canvas.drawRightString(558, 29, str(doc.page))
    canvas.restoreState()


def main():
    doc = SimpleDocTemplate(str(ROOT / "design.pdf"), pagesize=(612, 792),
                            rightMargin=54, leftMargin=54, topMargin=45,
                            bottomMargin=55, title="HelixFS Design and Evaluation",
                            author="", subject="CS 537 Project 5")
    doc.build(story, onFirstPage=footer, onLaterPages=footer)
    print(ROOT / "design.pdf")


if __name__ == "__main__":
    main()
