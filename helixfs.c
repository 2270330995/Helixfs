/* HelixFS: immutable blocks, persistent inode map, per-callback commits.
 * All persistent I/O is in helixfs_store.c and uses only the Helix API.
 */
#define _GNU_SOURCE
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "helixfs_store.h"

#define NAME_MAX_HFS 255 //Maximum filename length 
#define DIRENT_BYTES 272 //Size of one serialized directory entry 
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

/* Open handles also keep unlinked files usable until their last close.
 * They never keep dead inodes in the persistent inode map.
 */
struct handle { //Each handle represents an open file. 
    struct hfs_inode inode; //An in-memory copy of the file's inode 
    int unlinked; //whether the file has been removed from the persistent file system 
    struct handle *next; //Pointer to the next open handle in our linked list 
};
//Holds the overall inumber state of one mounted file system. 
struct helixfs {
    struct hfs store; //Storage state 
    struct handle *handles; //Head of the linked list of currently open file handlers 
};
//One entry maps a file name to an inode number. 
struct entry { uint64_t ino; char name[NAME_MAX_HFS + 1]; };
//A directory holds the number of entries and a pointer to an allocated array of those entries. 
struct directory { size_t count; struct entry *entries; };

//Retrieves the pointer to our mounted file system's in-memory state, which is also a pointer to a helixfs struct. 
static struct helixfs *current_fs(void)
{
    return fuse_get_context()->private_data;
}
//Marks that the file's content or directory entries changed. Updates the modification time and status change time. 
static void changed(struct hfs_inode *n)
{
    clock_gettime(CLOCK_REALTIME, &n->ctime);
    n->mtime = n->ctime;
}
/* Receives one updated inode, then scans the entire handle list. 
 * Every handle with that inode number gets a new copy.
 * One inode can have multiple open handles. */
static void update_handles(struct helixfs *fs, const struct hfs_inode *n,
                            int unlinked)
{
    for (struct handle *h = fs->handles; h; h = h->next) {
        if (h->inode.ino == n->ino) {
            h->inode = *n;
            if (unlinked) { h->unlinked = 1; h->inode.links = 0; }
        }
    }
}
static int dir_load(struct hfs *fs, const struct hfs_inode *n,
                     struct directory *d)
{
    memset(d, 0, sizeof(*d));
    if (!S_ISDIR(n->mode)) return -ENOTDIR;
    if (n->size % DIRENT_BYTES || n->size / DIRENT_BYTES > SIZE_MAX / sizeof(struct entry))
        return -EIO;
    d->count = n->size / DIRENT_BYTES;
    if (!d->count) return 0;
    d->entries = calloc(d->count, sizeof(*d->entries));
    if (!d->entries) return -ENOMEM;
    for (size_t i = 0; i < d->count; ++i) {
        unsigned char b[DIRENT_BYTES];
        int e = hfs_pread(fs, n, b, sizeof(b), i * DIRENT_BYTES);
        uint64_t len = e < 0 ? 0 : hfs_decode(b + 8);
        if (e != DIRENT_BYTES || !len || len > NAME_MAX_HFS ||
            memchr(b + 16, '/', (size_t)len) || memchr(b + 16, 0, (size_t)len)) {
            free(d->entries); memset(d, 0, sizeof(*d));
            return e < 0 ? e : -EIO;
        }
        d->entries[i].ino = hfs_decode(b);
        memcpy(d->entries[i].name, b + 16, (size_t)len);
    }
    return 0;
}
static ssize_t dir_find(const struct directory *d, const char *name)
{
    for (size_t i = 0; i < d->count; ++i)
        if (!strcmp(d->entries[i].name, name)) return (ssize_t)i;
    return -1;
}
static int dir_add(struct directory *d, const char *name, uint64_t ino)
{
    if (dir_find(d, name) >= 0) return -EEXIST;
    if (strlen(name) > NAME_MAX_HFS) return -ENAMETOOLONG;
    if (d->count >= SIZE_MAX / sizeof(struct entry) - 1) return -ENOMEM;
    struct entry *p = realloc(d->entries, (d->count + 1) * sizeof(*p));
    if (!p) return -ENOMEM;
    d->entries = p;
    struct entry *ent = &d->entries[d->count++];
    memset(ent, 0, sizeof(*ent));
    ent->ino = ino; strcpy(ent->name, name);
    return 0;
}
static void dir_remove(struct directory *d, size_t index)
{
    memmove(d->entries + index, d->entries + index + 1,
            (d->count - index - 1) * sizeof(*d->entries));
    --d->count;
}
static int dir_save(struct hfs_tx *tx, struct hfs_inode *n,
                     const struct directory *d)
{
    if (d->count > (uint64_t)INT64_MAX / DIRENT_BYTES) return -EFBIG;
    size_t bytes = d->count * DIRENT_BYTES;
    unsigned char *buf = bytes ? calloc(1, bytes) : NULL;
    if (bytes && !buf) return -ENOMEM;
    for (size_t i = 0; i < d->count; ++i) {
        unsigned char *b = buf + i * DIRENT_BYTES;
        hfs_encode(b, d->entries[i].ino);
        hfs_encode(b + 8, strlen(d->entries[i].name));
        memcpy(b + 16, d->entries[i].name, strlen(d->entries[i].name));
    }
    /* Directories are compact snapshots; file data uses incremental COW. */
    n->data = HFS_NONE; n->size = 0;
    int e = hfs_pwrite(tx, n, buf, bytes, 0);
    free(buf);
    changed(n);
    return e ? e : hfs_put_inode(tx, n, 1, NULL);
}

/* Walk path components without recursion or a fixed directory-depth limit. */
static int resolve(struct hfs *fs, const char *path, struct hfs_inode *out)
{
    if (!path || path[0] != '/') return -EINVAL;
    size_t len = strlen(path);
    char *copy = strdup(path);
    uint64_t *parents = calloc(len + 1, sizeof(*parents));
    if (!copy || !parents) { free(copy); free(parents); return -ENOMEM; }
    int e = hfs_get_inode(fs, HFS_ROOT, out);
    size_t depth = 0;
    char *save = NULL;
    for (char *part = strtok_r(copy, "/", &save); !e && part;
         part = strtok_r(NULL, "/", &save)) {
        if (!S_ISDIR(out->mode)) { e = -ENOTDIR; break; }
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, "..")) {
            e = hfs_get_inode(fs, depth ? parents[--depth] : HFS_ROOT, out);
            continue;
        }
        if (strlen(part) > NAME_MAX_HFS) { e = -ENAMETOOLONG; break; }
        struct directory d;
        e = dir_load(fs, out, &d);
        if (e) break;
        ssize_t at = dir_find(&d, part);
        if (at < 0) e = -ENOENT;
        else {
            parents[depth++] = out->ino;
            e = hfs_get_inode(fs, d.entries[at].ino, out);
        }
        free(d.entries);
    }
    if (!e && len > 1 && path[len - 1] == '/' && !S_ISDIR(out->mode)) e = -ENOTDIR;
    free(copy); free(parents);
    return e;
}
static int parent_of(struct hfs *fs, const char *path, struct hfs_inode *parent,
                      char name[NAME_MAX_HFS + 1])
{
    if (!path || path[0] != '/') return -EINVAL;
    char *copy = strdup(path);
    if (!copy) return -ENOMEM;
    size_t len = strlen(copy);
    while (len > 1 && copy[len - 1] == '/') copy[--len] = 0;
    char *last = strrchr(copy, '/');
    int e = 0;
    if (!last[1]) e = -EBUSY;
    else if (strlen(last + 1) > NAME_MAX_HFS) e = -ENAMETOOLONG;
    else if (!strcmp(last + 1, ".") || !strcmp(last + 1, "..")) e = -EINVAL;
    else {
        strcpy(name, last + 1);
        if (last == copy) last[1] = 0; else *last = 0;
        e = resolve(fs, copy, parent);
        if (!e && !S_ISDIR(parent->mode)) e = -ENOTDIR;
    }
    free(copy);
    return e;
}
static int target(struct helixfs *fs, const char *path,
                   struct fuse_file_info *fi, struct hfs_inode *n)
{
    if (fi && fi->fh) {
        struct handle *h = (struct handle *)(uintptr_t)fi->fh;
        *n = h->inode; return 0;
    }
    return resolve(&fs->store, path, n);
}
static int is_linked(struct fuse_file_info *fi)
{
    return !(fi && fi->fh && ((struct handle *)(uintptr_t)fi->fh)->unlinked);
}
static struct handle *new_handle(struct helixfs *fs, const struct hfs_inode *n,
                                 struct fuse_file_info *fi)
{
    struct handle *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->inode = *n; h->next = fs->handles; fs->handles = h;
    fi->fh = (uint64_t)(uintptr_t)h;
    return h;
}
static void stat_inode(const struct hfs_inode *n, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_ino = n->ino; st->st_mode = (mode_t)n->mode;
    st->st_nlink = n->links; st->st_uid = n->uid; st->st_gid = n->gid;
    st->st_size = (off_t)n->size; st->st_blksize = HFS_CHUNK;
    st->st_blocks = (blkcnt_t)((n->size + 511) / 512);
    st->st_atim = n->atime; st->st_mtim = n->mtime; st->st_ctim = n->ctime;
}
static void *fs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->use_ino = 1;
    cfg->entry_timeout = cfg->attr_timeout = cfg->negative_timeout = 0;
    /* Route writes directly to callbacks; commit before reporting success. */
    cfg->direct_io = 1;
    return current_fs();
}
static int fs_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    struct hfs_inode n;
    int e = target(current_fs(), path, fi, &n);
    if (!e) stat_inode(&n, st);
    return e;
}
static int fs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                      off_t offset, struct fuse_file_info *fi,
                      enum fuse_readdir_flags flags)
{
    (void)fi; (void)flags;
    if (offset < 0) return -EINVAL;
    struct hfs_inode n;
    struct directory d;
    struct hfs *fs = &current_fs()->store;
    int e = resolve(fs, path, &n);
    if (e) return e;
    e = dir_load(fs, &n, &d);
    if (e) return e;
    for (size_t i = (size_t)offset; i < d.count + 2; ++i) {
        const char *name = i == 0 ? "." : i == 1 ? ".." : d.entries[i - 2].name;
        if (filler(buf, name, NULL, (off_t)(i + 1), 0)) break;
    }
    free(d.entries);
    return 0;
}
static int make_node(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    struct helixfs *fs = current_fs();
    struct hfs_inode parent, n;
    char name[NAME_MAX_HFS + 1];
    int e = parent_of(&fs->store, path, &parent, name);
    if (e) return e == -EBUSY ? -EEXIST : e;
    struct directory d;
    e = dir_load(&fs->store, &parent, &d);
    if (e) return e;
    if (dir_find(&d, name) >= 0) { free(d.entries); return -EEXIST; }
    if (fs->store.next_ino == UINT64_MAX) { free(d.entries); return -ENOSPC; }
    struct hfs_tx tx;
    hfs_begin(&fs->store, &tx);
    hfs_new_inode(&n, tx.next_ino++, mode, fuse_get_context()->uid,
                   fuse_get_context()->gid);
    /* Allocate handle before committing: ENOMEM must not follow success. */
    struct handle *h = fi ? calloc(1, sizeof(*h)) : NULL;
    if (fi && !h) { free(d.entries); return -ENOMEM; }
    e = dir_add(&d, name, n.ino);
    if (!e) e = hfs_put_inode(&tx, &n, 1, NULL);
    if (S_ISDIR(mode)) ++parent.links;
    if (!e) e = dir_save(&tx, &parent, &d);
    if (!e) e = hfs_commit(&tx);
    free(d.entries);
    if (e) { free(h); return e; }
    update_handles(fs, &parent, 0);
    if (h) {
        h->inode = n; h->next = fs->handles; fs->handles = h;
        fi->fh = (uint64_t)(uintptr_t)h;
    }
    return 0;
}
static int fs_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    return make_node(path, S_IFREG | (mode & 07777), fi);
}
static int fs_mkdir(const char *path, mode_t mode)
{
    return make_node(path, S_IFDIR | (mode & 07777), NULL);
}
static int fs_open(const char *path, struct fuse_file_info *fi)
{
    struct helixfs *fs = current_fs();
    struct hfs_inode n;
    int e = resolve(&fs->store, path, &n);
    if (e) return e;
    if (S_ISDIR(n.mode)) return -EISDIR;
    return new_handle(fs, &n, fi) ? 0 : -ENOMEM;
}
static int fs_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    struct handle *h = (struct handle *)(uintptr_t)fi->fh;
    struct handle **p = &current_fs()->handles;
    while (*p && *p != h) p = &(*p)->next;
    if (*p) { *p = h->next; free(h); }
    fi->fh = 0;
    return 0;
}
static int fs_read(const char *path, char *buf, size_t size, off_t offset,
                   struct fuse_file_info *fi)
{
    if (offset < 0) return -EINVAL;
    struct helixfs *fs = current_fs();
    struct hfs_inode n;
    int e = target(fs, path, fi, &n);
    if (e) return e;
    if (S_ISDIR(n.mode)) return -EISDIR;
    return hfs_pread(&fs->store, &n, buf, size, (uint64_t)offset);
}
static int fs_write(const char *path, const char *buf, size_t size, off_t offset,
                    struct fuse_file_info *fi)
{
    if (offset < 0) return -EINVAL;
    if (size > INT_MAX) return -EFBIG;
    struct helixfs *fs = current_fs();
    struct hfs_inode n;
    int e = target(fs, path, fi, &n);
    if (e) return e;
    if (S_ISDIR(n.mode)) return -EISDIR;
    if (!size) return 0;
    struct hfs_tx tx;
    hfs_begin(&fs->store, &tx);
    e = hfs_pwrite(&tx, &n, buf, size, (uint64_t)offset);
    changed(&n);
    if (!e) e = hfs_put_inode(&tx, &n, is_linked(fi), NULL);
    if (!e) e = hfs_commit(&tx);
    if (!e) update_handles(fs, &n, 0);
    return e ? e : (int)size;
}
static int fs_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    if (size < 0) return -EINVAL;
    struct helixfs *fs = current_fs();
    struct hfs_inode n;
    int e = target(fs, path, fi, &n);
    if (e) return e;
    if (S_ISDIR(n.mode)) return -EISDIR;
    struct hfs_tx tx;
    hfs_begin(&fs->store, &tx);
    e = hfs_resize(&tx, &n, (uint64_t)size);
    changed(&n);
    if (!e) e = hfs_put_inode(&tx, &n, is_linked(fi), NULL);
    if (!e) e = hfs_commit(&tx);
    if (!e) update_handles(fs, &n, 0);
    return e;
}
static int remove_node(const char *path, int directory)
{
    struct helixfs *fs = current_fs();
    struct hfs_inode parent, n;
    char name[NAME_MAX_HFS + 1];
    int e = parent_of(&fs->store, path, &parent, name);
    if (e) return e;
    struct directory d;
    e = dir_load(&fs->store, &parent, &d);
    if (e) return e;
    ssize_t at = dir_find(&d, name);
    if (at < 0) e = -ENOENT;
    else e = hfs_get_inode(&fs->store, d.entries[at].ino, &n);
    if (!e && directory && !S_ISDIR(n.mode)) e = -ENOTDIR;
    if (!e && !directory && S_ISDIR(n.mode)) e = -EISDIR;
    if (!e && directory && n.size) e = -ENOTEMPTY;
    if (!e) {
        struct hfs_tx tx;
        hfs_begin(&fs->store, &tx);
        dir_remove(&d, (size_t)at);
        if (directory) --parent.links;
        e = hfs_drop_inode(&tx, n.ino);
        if (!e) e = dir_save(&tx, &parent, &d);
        if (!e) e = hfs_commit(&tx);
        if (!e) {
            update_handles(fs, &parent, 0);
            n.links = 0; clock_gettime(CLOCK_REALTIME, &n.ctime);
            update_handles(fs, &n, 1);
        }
    }
    free(d.entries);
    return e;
}
static int fs_unlink(const char *path) { return remove_node(path, 0); }
static int fs_rmdir(const char *path) { return remove_node(path, 1); }

/* Reject moving a directory into itself/descendants using inode identities,
 * rather than string prefixes (which can confuse /a and /ab).
 */
static int ancestor_check(struct hfs *fs, const char *to, uint64_t moving)
{
    char *p = strdup(to);
    if (!p) return -ENOMEM;
    int e = 0;
    for (;;) {
        struct hfs_inode n;
        e = resolve(fs, p, &n);
        if (!e && n.ino == moving) { e = -EINVAL; break; }
        if (e && e != -ENOENT) break;
        e = 0;
        char *slash = strrchr(p, '/');
        if (!slash || slash == p) break;
        *slash = 0;
    }
    free(p);
    return e;
}
static int fs_rename(const char *from, const char *to, unsigned int flags)
{
    if (flags & ~RENAME_NOREPLACE) return -EINVAL;
    struct helixfs *fs = current_fs();
    struct hfs_inode a, b, moving, victim;
    char oldname[NAME_MAX_HFS + 1], newname[NAME_MAX_HFS + 1];
    int e = parent_of(&fs->store, from, &a, oldname);
    if (!e) e = parent_of(&fs->store, to, &b, newname);
    if (e) return e;
    struct directory src, dst = {0};
    e = dir_load(&fs->store, &a, &src);
    if (e) return e;
    int same = a.ino == b.ino;
    struct directory *dest = same ? &src : &dst;
    if (!same) e = dir_load(&fs->store, &b, &dst);
    ssize_t si = dir_find(&src, oldname), di = -1;
    int replaced = 0;
    if (!e && si < 0) e = -ENOENT;
    if (!e) e = hfs_get_inode(&fs->store, src.entries[si].ino, &moving);
    if (!e) di = dir_find(dest, newname);
    if (!e && di >= 0 && (flags & RENAME_NOREPLACE)) e = -EEXIST;
    if (!e && same && si == di) goto out;
    if (!e && S_ISDIR(moving.mode)) e = ancestor_check(&fs->store, to, moving.ino);
    if (!e && di >= 0) {
        e = hfs_get_inode(&fs->store, dest->entries[di].ino, &victim);
        if (!e && S_ISDIR(moving.mode) && !S_ISDIR(victim.mode)) e = -ENOTDIR;
        if (!e && !S_ISDIR(moving.mode) && S_ISDIR(victim.mode)) e = -EISDIR;
        if (!e && S_ISDIR(victim.mode) && victim.size) e = -ENOTEMPTY;
        if (!e) { dir_remove(dest, (size_t)di); replaced = 1; }
    }
    if (!e) {
        /* Destination removal may have shifted the source in the same dir. */
        si = dir_find(&src, oldname);
        dir_remove(&src, (size_t)si);
        e = dir_add(dest, newname, moving.ino);
    }
    if (!e) {
        struct hfs_tx tx;
        hfs_begin(&fs->store, &tx);
        if (replaced) e = hfs_drop_inode(&tx, victim.ino);
        if (same) {
            if (replaced && S_ISDIR(victim.mode)) --a.links;
        } else {
            if (S_ISDIR(moving.mode)) { --a.links; ++b.links; }
            if (replaced && S_ISDIR(victim.mode)) --b.links;
        }
        clock_gettime(CLOCK_REALTIME, &moving.ctime);
        if (!e) e = hfs_put_inode(&tx, &moving, 1, NULL);
        if (!e) e = dir_save(&tx, &a, &src);
        if (!e && !same) e = dir_save(&tx, &b, &dst);
        if (!e) e = hfs_commit(&tx);
        if (!e) {
            update_handles(fs, &a, 0);
            if (!same) update_handles(fs, &b, 0);
            update_handles(fs, &moving, 0);
            if (replaced) update_handles(fs, &victim, 1);
        }
    }
out:
    free(src.entries); free(dst.entries);
    return e;
}
static int fs_utimens(const char *path, const struct timespec tv[2],
                      struct fuse_file_info *fi)
{
    struct helixfs *fs = current_fs();
    struct hfs_inode n;
    int e = target(fs, path, fi, &n);
    if (e) return e;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct timespec *dest[2] = {&n.atime, &n.mtime};
    for (int i = 0; i < 2; ++i) {
        if (!tv || tv[i].tv_nsec == UTIME_NOW) *dest[i] = now;
        else if (tv[i].tv_nsec != UTIME_OMIT) {
            if (tv[i].tv_nsec < 0 || tv[i].tv_nsec >= 1000000000) return -EINVAL;
            *dest[i] = tv[i];
        }
    }
    if (tv && tv[0].tv_nsec == UTIME_OMIT && tv[1].tv_nsec == UTIME_OMIT) return 0;
    n.ctime = now;
    struct hfs_tx tx;
    hfs_begin(&fs->store, &tx);
    e = hfs_put_inode(&tx, &n, is_linked(fi), NULL);
    if (!e) e = hfs_commit(&tx);
    if (!e) update_handles(fs, &n, 0);
    return e;
}
static int fs_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path; (void)fi;
    /* All modifications are synchronously durable before their callbacks return. */
    return 0;
}
static int fs_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)datasync;
    return fs_flush(path, fi);
}
static const struct fuse_operations operations = {
    .init = fs_init, .getattr = fs_getattr, .readdir = fs_readdir,
    .mkdir = fs_mkdir, .rmdir = fs_rmdir, .create = fs_create,
    .open = fs_open, .release = fs_release, .read = fs_read,
    .write = fs_write, .truncate = fs_truncate, .unlink = fs_unlink,
    .rename = fs_rename, .utimens = fs_utimens,
    .flush = fs_flush, .fsync = fs_fsync,
};
int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <image-file> <mountpoint> [FUSE options]\n", argv[0]);
        return EXIT_FAILURE;
    }
    struct helixfs fs = {0};
    //opens helix device
    fs.store.dev = helix_open(argv[1]);
    if (!fs.store.dev) { perror("helix_open"); return EXIT_FAILURE; }
    //load/initialize file system
    int result = hfs_load(&fs.store);
    if (result < 0) {
        fprintf(stderr, "helixfs: initialization failed: %s\n", strerror(-result));
        helix_close(fs.store.dev); return EXIT_FAILURE;
    }
    if (getenv("HELIXFS_STATS"))
        fprintf(stderr, "helixfs: mount_reads=%llu\n",
                (unsigned long long)fs.store.reads);
    char **args = calloc((size_t)argc + 1, sizeof(*args));
    if (!args) { perror("calloc"); helix_close(fs.store.dev); return EXIT_FAILURE; }
    //prepare fuse arguements
    int count = 0;
    args[count++] = argv[0]; args[count++] = "-s";
    for (int i = 2; i < argc; ++i) args[count++] = argv[i];
    //calls fuse_main() with the callback table and the filesystem state
    result = fuse_main(count, args, &operations, &fs);
    //clean up
    while (fs.handles) {
        struct handle *next = fs.handles->next;
        free(fs.handles); fs.handles = next;
    }
    free(args); helix_close(fs.store.dev);
    return result;
}
