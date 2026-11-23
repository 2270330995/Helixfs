CC = gcc
CPPFLAGS += -D_FILE_OFFSET_BITS=64 $(shell pkg-config --cflags fuse3)
CFLAGS += -std=c11 -Wall -Wextra -O2 -g
LDLIBS += $(shell pkg-config --libs fuse3)

.PHONY: all clean test test-boundaries benchmark report
all: helixfs

helixfs: helixfs.o helixfs_store.o helix.o

helixfs.o: helixfs.c helixfs_store.h helix.h
helixfs_store.o: helixfs_store.c helixfs_store.h helix.h
helix.o: helix.c helix.h

crash_test: crash_test.c

store_crash_test: tests/store_crash_test.c helixfs_store.c helixfs_store.h helix.c helix.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -I. -o $@ tests/store_crash_test.c helixfs_store.c helix.c -Wl,--wrap=helix_write

test: helixfs crash_test
	./fuse_test.sh
	./crash_test -r 100 -s 7
	python3 tests/edge_test.py

test-boundaries: store_crash_test
	./store_crash_test

benchmark: helixfs
	python3 tests/benchmark.py > measurements.json

report:
	python3 scripts/build_design.py

clean:
	rm -f helixfs helixfs.o helixfs_store.o helix.o crash_test store_crash_test
