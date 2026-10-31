#!/bin/bash
# fuse_test.sh - test your helixfs through a real FUSE mount, with ordinary
#                commands.                    CS 537 Fall 2026, Project 5
#
# Usage:  ./fuse_test.sh                 test ./helixfs
#         ./fuse_test.sh path/to/helixfs
#
# This checks the kinds of things the TA checks for the "Runs" point:
#   1. everyday commands: echo, cat, cp, dd, truncate, touch, mv, rm, mkdir, rmdir
#   2. everything is still there after unmounting and mounting again
#   3. kill -9 of helixfs while files are being copied: every copy that had
#      finished must survive
#   4. a high write-fault rate
#   5. fast mount: mounting must not get much slower as the strand's history grows
# Write faults are on for the whole test (HELIX_FAULT_RATE=0.05).
#
# Run it inside the course container (it needs /dev/fuse and fusermount3; see
# "Setting Up FUSE" in the handout). It prints one line per failed check and
# exits 0 only if every check passed. Passing it does not mean your file
# system is correct, only that these checks didn't find a problem. Also run
# crash_test, and write tests of your own.

HELIXFS=$(realpath "${1:-./helixfs}" 2>/dev/null)
if [ ! -x "$HELIXFS" ]; then
    echo "fuse_test.sh: ${1:-./helixfs} is not an executable program"
    echo "usage: $0 [path/to/helixfs]"
    exit 2
fi
if [ ! -c /dev/fuse ]; then
    echo "fuse_test.sh: there is no /dev/fuse: start the container with FUSE access (see the handout)"
    exit 2
fi

DIR=$(mktemp -d /tmp/fuse_test.XXXXXX)
IMG=$DIR/disk.img
MNT=$DIR/mnt
mkdir -p "$MNT"
export HELIX_FAULT_RATE=0.05
pass=0
fail=0
PID=

check() {   # check "description" command...: run the command; it must succeed
    local what=$1; shift
    if "$@" >/dev/null 2>&1; then
        pass=$((pass + 1))
    else
        fail=$((fail + 1))
        echo "  FAILED: $what"
    fi
}

mount_fs() {   # mount in the foreground (-f), in the background, so we know helixfs's PID
    "$HELIXFS" "$IMG" "$MNT" -f >>"$DIR/helixfs.log" 2>&1 &
    PID=$!
    for _ in $(seq 100); do
        mountpoint -q "$MNT" && return 0
        kill -0 "$PID" 2>/dev/null || break
        sleep 0.05
    done
    echo "  FAILED: helixfs did not mount $IMG. The end of its output:"
    tail -5 "$DIR/helixfs.log" | sed 's/^/    /'
    exit 1
}

unmount_fs() {
    fusermount3 -u "$MNT" 2>/dev/null || fusermount3 -u -z "$MNT" 2>/dev/null
    wait "$PID" 2>/dev/null
}

snapshot() {   # every directory, every file with its size and checksum
    (cd "$MNT" && find . -type d | sort && find . -type f -printf '%s %p\n' | sort &&
     find . -type f -print0 | sort -z | xargs -0 -r md5sum)
}

trap 'fusermount3 -u -z "$MNT" 2>/dev/null; kill -9 $PID 2>/dev/null; rm -rf "$DIR"' EXIT

echo "== 1. everyday commands"
mount_fs
check "echo > file"            sh -c "echo hello > $MNT/a.txt"
check "cat"                    sh -c "[ \"\$(cat $MNT/a.txt)\" = hello ]"
check "append >>"              sh -c "echo world >> $MNT/a.txt && [ \"\$(cat $MNT/a.txt)\" = \"\$(printf 'hello\nworld')\" ]"
check "ls -l shows a regular file" sh -c "ls -l $MNT/a.txt | grep -q '^-'"
check "mkdir -p"               mkdir -p "$MNT/x/y/z"
check "ls nested directory"    ls "$MNT/x/y/z"
head -c 3000000 /dev/urandom > "$DIR/random.bin"
check "cp a 3 MB file"         cp "$DIR/random.bin" "$MNT/x/y/random.bin"
check "copy matches"           cmp "$DIR/random.bin" "$MNT/x/y/random.bin"
check "stat size"              sh -c "[ \$(stat -c %s $MNT/x/y/random.bin) = 3000000 ]"
printf 'PATCHED' | dd of="$DIR/random.bin" bs=1 seek=1234567 conv=notrunc 2>/dev/null
check "overwrite middle (dd)"  sh -c "printf PATCHED | dd of=$MNT/x/y/random.bin bs=1 seek=1234567 conv=notrunc 2>/dev/null"
check "overwrite matches"      cmp "$DIR/random.bin" "$MNT/x/y/random.bin"
check "write past end of file" sh -c "printf END | dd of=$MNT/sparse bs=1 seek=200000 2>/dev/null"
check "gap reads as zeros"     sh -c "[ \$(stat -c %s $MNT/sparse) = 200003 ] && [ \"\$(head -c 200000 $MNT/sparse | tr -d '\\0' | wc -c)\" = 0 ]"
check "truncate -s shrink"     truncate -s 1000 "$MNT/x/y/random.bin"
check "truncate -s grow"       truncate -s 5000 "$MNT/x/y/random.bin"
check "truncated contents"     sh -c "cmp -n 1000 $DIR/random.bin $MNT/x/y/random.bin && [ \"\$(tail -c 4000 $MNT/x/y/random.bin | tr -d '\\0' | wc -c)\" = 0 ]"
check "touch creates a file"   touch "$MNT/t"
check "touch -d sets mtime"    sh -c "touch -d '2001-02-03 04:05:06' $MNT/t && [ \"\$(date -r $MNT/t +%Y)\" = 2001 ]"
check "mv rename"              mv "$MNT/a.txt" "$MNT/b.txt"
check "old name is gone"       sh -c "[ ! -e $MNT/a.txt ]"
check "mv into another dir"    mv "$MNT/b.txt" "$MNT/x/y/z/b.txt"
check "mv replaces a file"     sh -c "echo new > $MNT/c && mv $MNT/c $MNT/x/y/z/b.txt && [ \"\$(cat $MNT/x/y/z/b.txt)\" = new ]"
check "mv a directory"         mv "$MNT/x/y" "$MNT/y"
check "moved dir's contents"   sh -c "[ \"\$(cat $MNT/y/z/b.txt)\" = new ]"
check "rmdir non-empty fails"  sh -c "! rmdir $MNT/y 2>/dev/null"
check "rm a file"              rm "$MNT/sparse"
check "rm missing file fails"  sh -c "! rm $MNT/nope 2>/dev/null"
check "mkdir existing fails"   sh -c "! mkdir $MNT/y 2>/dev/null"
check "cat a directory fails"  sh -c "! cat $MNT/y 2>/dev/null"
check "rmdir an empty dir"     sh -c "mkdir $MNT/empty && rmdir $MNT/empty && [ ! -e $MNT/empty ]"
check "rm -r a tree"           sh -c "mkdir -p $MNT/tree/a/b && touch $MNT/tree/a/b/f $MNT/tree/g && rm -r $MNT/tree && [ ! -e $MNT/tree ]"
for i in $(seq 1 300); do echo "file $i" > "$MNT/x/many$i"; done
check "300 files in one dir"   sh -c "[ \$(ls $MNT/x | wc -l) = 300 ]"
check "their contents"         sh -c "[ \"\$(cat $MNT/x/many150)\" = 'file 150' ]"
snapshot > "$DIR/before.txt"
unmount_fs

echo "== 2. unmount and mount again"
mount_fs
snapshot > "$DIR/after.txt"
check "same files and contents after remounting" cmp "$DIR/before.txt" "$DIR/after.txt"
if ! cmp -s "$DIR/before.txt" "$DIR/after.txt"; then
    echo "    differences (< before, > after):"
    diff "$DIR/before.txt" "$DIR/after.txt" | head -10 | sed 's/^/    /'
fi
unmount_fs

echo "== 3. kill -9 while copying files"
mount_fs
: > "$DIR/done.list"
(
    for i in $(seq 1 2000); do
        head -c $((RANDOM * 7)) /dev/urandom > "$DIR/src$i"
        cp "$DIR/src$i" "$MNT/k$i" 2>/dev/null || break
        echo "$i" >> "$DIR/done.list"          # cp returned, so k$i must survive
    done
) &
WRITER=$!
sleep 1.5
kill -9 "$PID"
wait "$WRITER" 2>/dev/null
fusermount3 -u -z "$MNT" 2>/dev/null
wait "$PID" 2>/dev/null
completed=$(wc -l < "$DIR/done.list")
echo "  killed helixfs after $completed copies had finished"
mount_fs
ok=1
for i in $(cat "$DIR/done.list"); do
    cmp -s "$DIR/src$i" "$MNT/k$i" || { ok=0; echo "    k$i is missing or wrong"; }
done
check "every finished copy survived kill -9" test $ok = 1
check "older files are still intact"         cmp -n 1000 "$DIR/random.bin" "$MNT/y/random.bin"
if [ "$completed" -ge 2000 ]; then
    echo "  (note: all 2000 copies finished before the kill, so this didn't test a crash mid-copy)"
fi
unmount_fs

echo "== 4. heavy write faults (40%)"
HELIX_FAULT_RATE=0.4 mount_fs
check "cp with 40% write faults"   cp "$DIR/random.bin" "$MNT/faulty.bin"
check "copy matches"               cmp "$DIR/random.bin" "$MNT/faulty.bin"
check "mkdir, mv, rm, rmdir with faults" sh -c "mkdir $MNT/fd && mv $MNT/faulty.bin $MNT/fd/ && rm $MNT/fd/faulty.bin && rmdir $MNT/fd"
unmount_fs

echo "== 5. fast mount: history must not slow mounting down"
# A small file system on a fresh image; time mounting it (mount + first ls).
# Then give it a long history (thousands of overwrites, files created and
# deleted) without changing what's in it much, and time mounting again.
IMG=$DIR/history.img
time_mount() {   # prints the fastest of 3 mounts, in milliseconds
    local best=999999
    for _ in 1 2 3; do
        local t0=$(date +%s%N)
        mount_fs
        ls "$MNT" >/dev/null
        local t1=$(date +%s%N)
        unmount_fs
        local ms=$(( (t1 - t0) / 1000000 ))
        [ $ms -lt $best ] && best=$ms
    done
    echo $best
}
mount_fs
mkdir "$MNT/d"
for i in $(seq 1 20); do echo "small $i" > "$MNT/d/s$i"; done
unmount_fs
before_ms=$(time_mount)
mount_fs
for i in $(seq 1 4000); do echo "version $i" > "$MNT/d/s1"; done
for i in $(seq 1 500); do echo x > "$MNT/gone$i"; done
for i in $(seq 1 500); do rm "$MNT/gone$i"; done
unmount_fs
after_ms=$(time_mount)
echo "  mount took $before_ms ms, then $after_ms ms after 5,000 more operations of history"
check "mounting did not get much slower (at most 3x, plus 50 ms)" \
      test "$after_ms" -le $((3 * before_ms + 50))
mount_fs
check "the newest version survived" sh -c "[ \"\$(cat $MNT/d/s1)\" = 'version 4000' ]"
unmount_fs

echo
echo "$pass checks passed, $fail failed"
[ "$fail" = 0 ]
