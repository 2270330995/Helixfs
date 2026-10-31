/*
 * crash_test.c - kill -9 your file system at random moments and check that
 *                nothing is lost and nothing is half done.
 *
 * CS 537 Fall 2026, Project 5
 *
 * Each round, this program:
 *   1. mounts your file system:  <helixfs> <image> <mountpoint> -f
 *   2. runs random operations on it, using ordinary system calls (open,
 *      pwrite, truncate, rename, unlink, mkdir, rmdir) on the mount point;
 *   3. kills helixfs with SIGKILL (kill -9) at a random moment, usually in
 *      the middle of those operations;
 *   4. mounts the same image again and compares every file and directory with
 *      what the operations should have produced.
 *
 * What counts as correct: every operation that had finished (its system call
 * returned success) before the kill must be there. The one operation that was
 * in progress at the kill must be either completely there or completely
 * absent. Anything else (a lost operation, a half-written file, a file in two
 * directories at once) is a failure.
 *
 * The rounds all use one image, so the file system must survive crash after
 * crash. Write faults are on (HELIX_FAULT_RATE, default 0.05 here).
 *
 * It works with any design: it never looks inside the image, only at what you
 * can see through the mount point.
 *
 * Build and run (inside the course container, with helixfs built):
 *
 *     gcc -Wall -Wextra -O2 -o crash_test crash_test.c
 *     ./crash_test                      # 30 rounds with ./helixfs
 *     ./crash_test -r 100 -s 7          # 100 rounds, random seed 7
 *     ./crash_test -p ../helixfs        # your helixfs is somewhere else
 *
 * Options:
 *     -p PATH   your helixfs program (default ./helixfs)
 *     -r N      number of rounds (default 30)
 *     -s SEED   random seed: the same seed gives the same operations and kill
 *               delays (the kill still lands at a slightly different point,
 *               because timing varies from run to run)
 *     -f RATE   HELIX_FAULT_RATE for helixfs (default 0.05)
 *     -v        print what happens in each round
 *
 * On a failure it prints what differs, keeps the image (and helixfs's output)
 * in /tmp for you to examine, and exits with status 1.
 *
 * One write() can reach your file system as more than one FUSE write: the
 * kernel sends a write that starts partway into a 4 KB page as two requests,
 * the rest of that first page and then everything after it (and it splits
 * anything bigger than max_write, 128 KB by default). A crash between those
 * requests is legitimate, so for an interrupted write the test also accepts
 * "only the first partial page was written". Writes here are at most 60 KB,
 * so no other split happens with the default max_write.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---------- settings ---------- */

static const char *helixfs = "./helixfs";
static int rounds = 30;
static const char *fault_rate = "0.05";
static int verbose;
static char workdir[256], image[300], mnt[300], logfile[300];
static int round_no;            /* current round, for messages */

/* ---------- random numbers (our own, so runs repeat with -s) ---------- */

static uint64_t rng = 88172645463325252ULL;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 32); }

static void fill_pattern(unsigned char *buf, size_t n, uint32_t seed)
{
    uint64_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; i++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        buf[i] = (unsigned char)(x >> 56);
    }
}

/* ---------- the model: what the file system should contain ----------
 *
 * Directories /d0, /d1, /d2, and files f0..f5 that can live in "/" or in any
 * of those directories. loc 0 means "/", loc 1..3 mean /d0../d2.
 */
enum { NDIR = 3, NLOC = NDIR + 1, NFILE = 6, MAXFILE = 200000, MAXWRITE = 60000 };

struct model {
    int dir[NDIR];
    int exists[NLOC][NFILE];
    size_t len[NLOC][NFILE];
    unsigned char data[NLOC][NFILE][MAXFILE];
};

enum op_type { OP_CREATE, OP_WRITE, OP_TRUNCATE, OP_UNLINK, OP_RENAME, OP_MKDIR, OP_RMDIR, OP_RENAME_DIR };
static const char *op_name[] = { "create", "write", "truncate", "unlink", "rename", "mkdir", "rmdir", "rename dir" };

struct op {
    enum op_type type;
    int loc, idx, loc2, idx2;
    size_t off, len;
    uint32_t seed;
};

static void file_path(char *p, size_t n, const char *root, int loc, int idx)
{
    if (loc == 0) snprintf(p, n, "%s/f%d", root, idx);
    else snprintf(p, n, "%s/d%d/f%d", root, loc - 1, idx);
}

static void dir_path(char *p, size_t n, const char *root, int d)
{
    snprintf(p, n, "%s/d%d", root, d);
}

static int loc_ok(const struct model *m, int loc) { return loc == 0 || m->dir[loc - 1]; }

static int dir_empty(const struct model *m, int d)
{
    for (int f = 0; f < NFILE; f++) if (m->exists[d + 1][f]) return 0;
    return 1;
}

/* Pick a random operation that should succeed in model state m. */
static struct op gen_op(const struct model *m)
{
    struct op o = { .seed = rnd() };
    for (;;) {
        uint32_t r = rnd() % 100;
        o.loc = (int)(rnd() % NLOC);
        o.idx = (int)(rnd() % NFILE);
        if (!loc_ok(m, o.loc)) continue;
        int ex = m->exists[o.loc][o.idx];
        if (r < 40) {
            if (!ex) { o.type = OP_CREATE; return o; }
            o.type = OP_WRITE;
            o.len = 1 + rnd() % (rnd() % 3 == 0 ? MAXWRITE : 2000);
            o.off = rnd() % (m->len[o.loc][o.idx] + 30000);
            if (o.off + o.len > MAXFILE) o.off = MAXFILE - o.len;
            return o;
        } else if (r < 50 && ex) {
            o.type = OP_TRUNCATE;
            o.len = rnd() % MAXFILE;
            return o;
        } else if (r < 60 && ex) {
            o.type = OP_UNLINK;
            return o;
        } else if (r < 75 && ex) {
            o.loc2 = (int)(rnd() % NLOC);
            o.idx2 = (int)(rnd() % NFILE);
            if (!loc_ok(m, o.loc2) || (o.loc2 == o.loc && o.idx2 == o.idx)) continue;
            o.type = OP_RENAME;
            return o;
        } else if (r < 83) {
            o.loc = (int)(rnd() % NDIR);
            if (m->dir[o.loc]) continue;
            o.type = OP_MKDIR;
            return o;
        } else if (r < 90) {
            o.loc = (int)(rnd() % NDIR);
            if (!m->dir[o.loc] || !dir_empty(m, o.loc)) continue;
            o.type = OP_RMDIR;
            return o;
        } else if (r < 97) {
            o.loc = (int)(rnd() % NDIR);
            o.loc2 = (int)(rnd() % NDIR);
            if (!m->dir[o.loc] || m->dir[o.loc2]) continue;
            o.type = OP_RENAME_DIR;
            return o;
        }
    }
}

static void model_apply(struct model *m, const struct op *o)
{
    static unsigned char tmp[MAXWRITE];
    switch (o->type) {
    case OP_CREATE:
        m->exists[o->loc][o->idx] = 1;
        m->len[o->loc][o->idx] = 0;
        break;
    case OP_WRITE: {
        size_t *len = &m->len[o->loc][o->idx];
        unsigned char *d = m->data[o->loc][o->idx];
        if (o->off > *len) memset(d + *len, 0, o->off - *len);    /* the gap is zeros */
        fill_pattern(tmp, o->len, o->seed);
        memcpy(d + o->off, tmp, o->len);
        if (o->off + o->len > *len) *len = o->off + o->len;
        break;
    }
    case OP_TRUNCATE: {
        size_t *len = &m->len[o->loc][o->idx];
        if (o->len > *len) memset(m->data[o->loc][o->idx] + *len, 0, o->len - *len);
        *len = o->len;
        break;
    }
    case OP_UNLINK:
        m->exists[o->loc][o->idx] = 0;
        break;
    case OP_RENAME:
        memcpy(m->data[o->loc2][o->idx2], m->data[o->loc][o->idx], m->len[o->loc][o->idx]);
        m->len[o->loc2][o->idx2] = m->len[o->loc][o->idx];
        m->exists[o->loc2][o->idx2] = 1;
        m->exists[o->loc][o->idx] = 0;
        break;
    case OP_MKDIR: m->dir[o->loc] = 1; break;
    case OP_RMDIR: m->dir[o->loc] = 0; break;
    case OP_RENAME_DIR: {
        int a = o->loc + 1, b = o->loc2 + 1;
        for (int f = 0; f < NFILE; f++) {
            memcpy(m->data[b][f], m->data[a][f], m->len[a][f]);
            m->len[b][f] = m->len[a][f];
            m->exists[b][f] = m->exists[a][f];
            m->exists[a][f] = 0;
        }
        m->dir[o->loc2] = 1;
        m->dir[o->loc] = 0;
        break;
    }
    }
}

static void describe(const struct op *o, char *s, size_t n)
{
    char p[64], q[64];
    file_path(p, sizeof p, "", o->loc, o->idx);
    switch (o->type) {
    case OP_WRITE: snprintf(s, n, "write %zu bytes at offset %zu of %s", o->len, o->off, p); break;
    case OP_TRUNCATE: snprintf(s, n, "truncate %s to %zu bytes", p, o->len); break;
    case OP_RENAME: file_path(q, sizeof q, "", o->loc2, o->idx2); snprintf(s, n, "rename %s to %s", p, q); break;
    case OP_MKDIR: case OP_RMDIR: snprintf(s, n, "%s /d%d", op_name[o->type], o->loc); break;
    case OP_RENAME_DIR: snprintf(s, n, "rename /d%d to /d%d", o->loc, o->loc2); break;
    default: snprintf(s, n, "%s %s", op_name[o->type], p); break;
    }
}

/* ---------- doing an operation for real, through the mount ---------- */

/* Returns 0 if every system call succeeded. */
static int do_op(const struct op *o)
{
    static unsigned char tmp[MAXWRITE];
    char p[400], q[400];
    file_path(p, sizeof p, mnt, o->loc, o->idx);
    switch (o->type) {
    case OP_CREATE: {
        int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0) return -1;
        return close(fd);
    }
    case OP_WRITE: {
        fill_pattern(tmp, o->len, o->seed);
        int fd = open(p, O_WRONLY);
        if (fd < 0) return -1;
        ssize_t n = pwrite(fd, tmp, o->len, (off_t)o->off);
        int rc = close(fd);
        return (n == (ssize_t)o->len && rc == 0) ? 0 : -1;
    }
    case OP_TRUNCATE: return truncate(p, (off_t)o->len);
    case OP_UNLINK: return unlink(p);
    case OP_RENAME:
        file_path(q, sizeof q, mnt, o->loc2, o->idx2);
        return rename(p, q);
    case OP_MKDIR: dir_path(p, sizeof p, mnt, o->loc); return mkdir(p, 0755);
    case OP_RMDIR: dir_path(p, sizeof p, mnt, o->loc); return rmdir(p);
    case OP_RENAME_DIR:
        dir_path(p, sizeof p, mnt, o->loc);
        dir_path(q, sizeof q, mnt, o->loc2);
        return rename(p, q);
    }
    return -1;
}

/* ---------- comparing the file system with the model ---------- */

static int count_entries(const char *path)
{
    DIR *d = opendir(path);
    if (d == NULL) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) n++;
    closedir(d);
    return n;
}

/* Read a whole file; returns its length, or -1. */
static ssize_t read_file(const char *path, unsigned char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t done = 0;
    for (;;) {
        ssize_t n = read(fd, buf + done, cap - done);
        if (n < 0) { close(fd); return -1; }
        if (n == 0) break;
        done += (size_t)n;
        if (done == cap) break;
    }
    close(fd);
    return (ssize_t)done;
}

/*
 * Does the mounted file system match model m? If report is set, print each
 * difference (at most a dozen).
 */
static int matches(const struct model *m, int report)
{
    static unsigned char buf[MAXFILE + 1];
    char p[400];
    struct stat st;
    int ok = 1, shown = 0, root_entries = 0;
#define DIFF(...) do { ok = 0; if (report && shown++ < 12) { printf("      "); printf(__VA_ARGS__); printf("\n"); } } while (0)

    for (int d = 0; d < NDIR; d++) {
        dir_path(p, sizeof p, mnt, d);
        int rc = stat(p, &st);
        if (m->dir[d]) {
            root_entries++;
            if (rc != 0 || !S_ISDIR(st.st_mode)) { DIFF("/d%d should be a directory, but %s", d, rc ? "it is missing" : "it is not a directory"); continue; }
            int want = 0;
            for (int f = 0; f < NFILE; f++) want += m->exists[d + 1][f];
            int got = count_entries(p);
            if (got != want) DIFF("/d%d should hold %d entries, but holds %d", d, want, got);
        } else if (rc == 0) {
            DIFF("/d%d should not exist, but it does", d);
        }
    }
    for (int l = 0; l < NLOC; l++) {
        if (!loc_ok(m, l)) continue;
        for (int f = 0; f < NFILE; f++) {
            char shown_path[64];
            file_path(p, sizeof p, mnt, l, f);
            file_path(shown_path, sizeof shown_path, "", l, f);
            if (l == 0) root_entries += m->exists[l][f];
            int rc = stat(p, &st);
            if (!m->exists[l][f]) {
                if (rc == 0) DIFF("%s should not exist, but it does", shown_path);
                continue;
            }
            if (rc != 0) { DIFF("%s should exist, but it is missing", shown_path); continue; }
            if (!S_ISREG(st.st_mode)) { DIFF("%s should be a regular file", shown_path); continue; }
            size_t want = m->len[l][f];
            if ((size_t)st.st_size != want) DIFF("%s: stat says %lld bytes, should be %zu", shown_path, (long long)st.st_size, want);
            ssize_t n = read_file(p, buf, sizeof buf);
            if (n != (ssize_t)want) { DIFF("%s: read %zd bytes, should be %zu", shown_path, n, want); continue; }
            for (size_t i = 0; i < want; i++)
                if (buf[i] != m->data[l][f][i]) {
                    DIFF("%s: contents differ, first at byte %zu", shown_path, i);
                    break;
                }
        }
    }
    int got = count_entries(mnt);
    if (got != root_entries) DIFF("/ should hold %d entries, but holds %d", root_entries, got);
    return ok;
#undef DIFF
}

/* ---------- mounting and killing helixfs ---------- */

static int is_mounted(void)
{
    struct stat a, b;
    char parent[400];
    snprintf(parent, sizeof parent, "%s/..", mnt);
    return stat(mnt, &a) == 0 && stat(parent, &b) == 0 && a.st_dev != b.st_dev;
}

static void force_unmount(void)
{
    char cmd[400];
    snprintf(cmd, sizeof cmd, "fusermount3 -u -z %s 2>/dev/null", mnt);
    if (system(cmd) != 0) { /* not mounted: fine */ }
}

/* Start helixfs in the foreground (-f) and wait until it is mounted. */
static pid_t start_fs(void)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(2); }
    if (pid == 0) {
        int fd = open(logfile, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        setenv("HELIX_FAULT_RATE", fault_rate, 1);
        execl(helixfs, helixfs, image, mnt, "-f", (char *)NULL);
        fprintf(stderr, "crash_test: cannot run %s: %s\n", helixfs, strerror(errno));
        _exit(127);
    }
    for (int i = 0; i < 100; i++) {           /* up to 5 seconds */
        if (is_mounted()) return pid;
        int status;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            if (round_no > 0)
                printf("FAIL round %d: after the kill -9, helixfs could not mount the image.\n", round_no);
            else
                printf("FAIL: helixfs exited without mounting a new, empty image.\n");
            printf("  The end of its output (all of it is in %s):\n", logfile);
            char cmd[400];
            snprintf(cmd, sizeof cmd, "tail -5 %s | sed 's/^/    /'", logfile);
            fflush(stdout);
            if (system(cmd) != 0) { /* ignore */ }
            printf("  The image is %s\n", image);
            exit(1);
        }
        usleep(50000);
    }
    printf("FAIL round %d: helixfs did not mount %s within 5 seconds\n", round_no, mnt);
    kill(pid, SIGKILL);
    exit(1);
}

/* Unmount normally and wait for helixfs to exit. */
static void stop_fs(pid_t pid)
{
    char cmd[400];
    snprintf(cmd, sizeof cmd, "fusermount3 -u %s", mnt);
    if (system(cmd) != 0) force_unmount();
    int status;
    waitpid(pid, &status, 0);
}

/* ---------- main ---------- */

static void usage(const char *prog)
{
    fprintf(stderr, "usage: %s [-p helixfs] [-r rounds] [-s seed] [-f fault-rate] [-v]\n", prog);
    exit(2);
}

int main(int argc, char *argv[])
{
    uint64_t seed = (uint64_t)time(NULL) ^ (uint64_t)getpid();
    int opt;
    while ((opt = getopt(argc, argv, "p:r:s:f:v")) != -1) {
        switch (opt) {
        case 'p': helixfs = optarg; break;
        case 'r': rounds = atoi(optarg); break;
        case 's': seed = strtoull(optarg, NULL, 0); break;
        case 'f': fault_rate = optarg; break;
        case 'v': verbose = 1; break;
        default: usage(argv[0]);
        }
    }
    if (access(helixfs, X_OK) != 0) {
        fprintf(stderr, "crash_test: %s is not an executable program (use -p)\n", helixfs);
        return 2;
    }
    rng = seed * 0x9E3779B97F4A7C15ULL + 1;
    if (rng == 0) rng = 1;

    snprintf(workdir, sizeof workdir, "/tmp/crash_test.%d", (int)getpid());
    snprintf(image, sizeof image, "%s/disk.img", workdir);
    snprintf(mnt, sizeof mnt, "%s/mnt", workdir);
    snprintf(logfile, sizeof logfile, "%s/helixfs.log", workdir);
    mkdir(workdir, 0755);
    mkdir(mnt, 0755);
    printf("crash_test: %d rounds, seed %llu, HELIX_FAULT_RATE=%s, %s\n", rounds,
           (unsigned long long)seed, fault_rate, helixfs);

    /* The model of the file system as it should be now, and scratch models. */
    struct model *now = calloc(1, sizeof *now);
    struct model *before = calloc(1, sizeof *before), *after = calloc(1, sizeof *after);
    struct model *partial = calloc(1, sizeof *partial);
    enum { MAXOPS = 400 };
    struct op ops[MAXOPS];
    int total_ops = 0, in_flight_kept = 0, mid_run = 0;

    for (int round = 1; round <= rounds; round++) {
        round_no = round;
        /* Plan this round's operations, starting from the current state. */
        int nops = 20 + (int)(rnd() % (MAXOPS - 20));
        memcpy(after, now, sizeof *now);
        for (int i = 0; i < nops; i++) {
            ops[i] = gen_op(after);
            model_apply(after, &ops[i]);
        }
        unsigned delay_us = 1000 + rnd() % 150000;      /* when to kill: 1 to 150 ms */

        round_no = round - 1;            /* this mount follows the previous round */
        pid_t fs = start_fs();
        round_no = round;
        if (!matches(now, 0)) {
            printf("FAIL round %d: right after mounting, the file system doesn't match what it held before\n", round);
            matches(now, 1);
            goto fail_mounted;
        }

        /* The killer: a child that sleeps, then kill -9s helixfs. */
        fflush(stdout);
        pid_t killer = fork();
        if (killer == 0) {
            usleep(delay_us);
            kill(fs, SIGKILL);
            _exit(0);
        }

        /* Run operations until one fails (helixfs is dead) or all are done. */
        int done = 0;
        while (done < nops && do_op(&ops[done]) == 0)
            done++;
        waitpid(killer, NULL, 0);                       /* make sure it was killed */
        int status;
        waitpid(fs, &status, 0);
        force_unmount();

        /* The models it may now match: all finished ops, or one more. */
        memcpy(before, now, sizeof *now);
        for (int i = 0; i < done; i++) model_apply(before, &ops[i]);
        int have_next = done < nops;
        if (have_next) {
            memcpy(after, before, sizeof *now);
            model_apply(after, &ops[done]);
        }
        total_ops += done;
        mid_run += have_next;

        /* An interrupted write that starts mid-page may have reached the file
         * system as two requests; the first (the rest of that page) may be in. */
        int have_partial = 0;
        if (have_next && ops[done].type == OP_WRITE && ops[done].off % 4096 != 0) {
            struct op first = ops[done];
            first.len = 4096 - first.off % 4096;
            if (first.len < ops[done].len) {
                memcpy(partial, before, sizeof *now);
                model_apply(partial, &first);   /* same seed: the same first bytes */
                have_partial = 1;
            }
        }

        fs = start_fs();
        int ok_before = matches(before, 0);
        int ok_after = have_next && !ok_before && matches(after, 0);
        int ok_partial = have_partial && !ok_before && !ok_after && matches(partial, 0);
        char what[200] = "";
        if (have_next) describe(&ops[done], what, sizeof what);

        if (verbose || (!ok_before && !ok_after && !ok_partial)) {
            printf("round %d: %d of %d operations finished before kill -9 at %u ms", round, done, nops, delay_us / 1000);
            if (have_next) printf("; in progress: %s", what);
            printf("\n");
        }
        if (!ok_before && !ok_after && !ok_partial) {
            printf("FAIL round %d: after remounting, the file system matches neither the state\n"
                   "  after the %d finished operations, nor that plus the one in progress%s.\n", round, done,
                   have_partial ? " (or its first partial page)" : "");
            printf("  Differences from the state after the finished operations:\n");
            matches(before, 1);
            if (have_next) {
                printf("  Differences from that state plus \"%s\":\n", what);
                matches(after, 1);
            }
            goto fail_mounted;
        }
        if (ok_after) in_flight_kept++;
        if (verbose)
            printf("  recovered: %s\n", ok_after ? "with the in-progress operation (it had committed)"
                                     : ok_partial ? "with the first of the two requests the kernel split that write into"
                                                  : "without the in-progress operation (or none was in progress)");
        memcpy(now, ok_after ? after : ok_partial ? partial : before, sizeof *now);
        stop_fs(fs);
    }

    printf("PASS: %d rounds (%d killed in the middle of the operations), %d operations finished\n"
           "      before a kill -9, and every round recovered correctly. %d interrupted operations\n"
           "      had already committed and survived whole.\n", rounds, mid_run, total_ops, in_flight_kept);
    force_unmount();
    char cmd[400];
    snprintf(cmd, sizeof cmd, "rm -rf %s", workdir);
    if (system(cmd) != 0) { /* ignore */ }
    return 0;

fail_mounted:
    force_unmount();
    printf("  To look at it yourself:  %s %s %s   (helixfs output is in %s)\n", helixfs, image, mnt, logfile);
    printf("  To rerun with the same operations:  %s -s %llu -r %d -p %s\n", argv[0], (unsigned long long)seed, rounds, helixfs);
    return 1;
}
