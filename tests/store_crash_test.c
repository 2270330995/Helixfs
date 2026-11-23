/* Deterministically kill after every successful device write boundary.
 * Link with -Wl,--wrap=helix_write; the production device is unchanged.
 * Tests only use the Helix API, never the image's internal bytes.
 */
#define _GNU_SOURCE
#include "helixfs_store.h"
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned stop_at, writes;
ssize_t __real_helix_write(helix_t *, const void *, size_t);
ssize_t __wrap_helix_write(helix_t *dev, const void *buf, size_t size)
{
    ssize_t result = __real_helix_write(dev, buf, size);
    if (result >= 0 && stop_at && ++writes == stop_at)
        kill(getpid(), SIGKILL);
    return result;
}
static struct hfs open_fs(const char *path)
{
    struct hfs fs = {0};
    fs.dev = helix_open(path);
    assert(fs.dev && hfs_load(&fs) == 0);
    return fs;
}
static void baseline(const char *path)
{
    struct hfs fs = open_fs(path);
    struct hfs_inode n;
    struct hfs_tx tx;
    unsigned char data[12000];
    memset(data, 'A', sizeof(data));
    hfs_begin(&fs, &tx);
    hfs_new_inode(&n, tx.next_ino++, S_IFREG | 0644, getuid(), getgid());
    assert(n.ino == 2);
    assert(hfs_pwrite(&tx, &n, data, sizeof(data), 0) == 0);
    assert(hfs_put_inode(&tx, &n, 1, NULL) == 0);
    assert(hfs_commit(&tx) == 0);
    helix_close(fs.dev);
}
static void overwrite(const char *path)
{
    struct hfs fs = open_fs(path);
    struct hfs_inode n;
    struct hfs_tx tx;
    unsigned char data[12000];
    memset(data, 'B', sizeof(data));
    writes = 0;
    assert(hfs_get_inode(&fs, 2, &n) == 0);
    hfs_begin(&fs, &tx);
    assert(hfs_pwrite(&tx, &n, data, sizeof(data), 0) == 0);
    assert(hfs_put_inode(&tx, &n, 1, NULL) == 0);
    assert(hfs_commit(&tx) == 0);
    helix_close(fs.dev);
}
int main(void)
{
    setenv("HELIX_FAULT_RATE", "0.2", 1);
    setenv("HELIX_SEED", "42", 1);
    unsigned format_boundaries = 0, write_boundaries = 0;
    for (int format = 1; format >= 0; --format) {
        for (unsigned k = 1; k < 100; ++k) {
            char path[] = "/tmp/helixfs_boundary_XXXXXX";
            int fd = mkstemp(path);
            assert(fd >= 0); close(fd);
            if (!format) baseline(path);
            pid_t child = fork();
            assert(child >= 0);
            if (!child) {
                stop_at = k; writes = 0;
                if (format) {
                    struct hfs fs = open_fs(path);
                    helix_close(fs.dev);
                } else overwrite(path);
                _exit(0);
            }
            int status;
            assert(waitpid(child, &status, 0) == child);
            assert((WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL) ||
                   (WIFEXITED(status) && WEXITSTATUS(status) == 0));
            struct hfs fs = open_fs(path);
            struct hfs_inode n;
            assert(hfs_get_inode(&fs, HFS_ROOT, &n) == 0 && S_ISDIR(n.mode));
            if (!format) {
                unsigned char data[12000];
                assert(hfs_get_inode(&fs, 2, &n) == 0);
                assert(hfs_pread(&fs, &n, data, sizeof(data), 0) == sizeof(data));
                assert(data[0] == 'A' || data[0] == 'B');
                for (size_t i = 0; i < sizeof(data); ++i) assert(data[i] == data[0]);
                if (WIFEXITED(status)) assert(data[0] == 'B');
            }
            helix_close(fs.dev);
            assert(unlink(path) == 0);
            if (WIFEXITED(status)) break;
            if (format) ++format_boundaries; else ++write_boundaries;
        }
    }
    printf("PASS: SIGKILL at all %u format and %u multi-block overwrite boundaries (20%% faults)\n",
           format_boundaries, write_boundaries);
    return 0;
}
