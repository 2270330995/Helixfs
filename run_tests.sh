#!/bin/sh
# run_tests.sh - build the HelixDrive emulator tests and run them verbosely.
#
# Usage:  ./run_tests.sh            run every test
#         ./run_tests.sh faults     run only tests whose names contain "faults"
#
# Run it from the directory holding helix.c, helix.h, and helix_test.c.
# Exits with 0 only if the build succeeds and every test passes.
#
# These tests check the emulator, not your file system. For your file system,
# see fuse_test.sh and crash_test.c (the note printed at the end says how).

set -e
cd "$(dirname "$0")"

gcc -Wall -Wextra -g -o helix_test helix_test.c helix.c
./helix_test -v "$@"

cat <<'EOF'

To test your file system (inside the container, after building helixfs):
  ./fuse_test.sh                  everyday commands, remount, kill -9, faults, fast mount
  gcc -Wall -Wextra -O2 -o crash_test crash_test.c && ./crash_test
                                  kill -9 at random moments, then check nothing was lost
EOF
