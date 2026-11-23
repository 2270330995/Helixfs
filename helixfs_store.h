#ifndef HELIXFS_STORE_H
#define HELIXFS_STORE_H
#include "helix.h"
#include <stdint.h>
#include <sys/stat.h>
#include <time.h>

#define HFS_NONE UINT64_MAX //marker meaning "no block address"
#define HFS_CHUNK 4096 //chosen 4KiB data chunck size
#define HFS_ROOT 1 //root directory's inode number
/* ino: stable ino number identifying this file or directory 
 * mode: File type(regular file or directory) and permission bits (such as 0644)
 * uid: owner's user id
 * gid: owner's group id
 * links: number of hard links. Regular files normally have 1; directories start at 2
 * size: logical size in bytes
 * data: Block address of the data-map tree's root
 * atime: last access time
 * mtime: Last modification time of file contents or directory entries
 * ctime: last inode metadata change time
 */
struct hfs_inode {
    uint64_t ino, mode, uid, gid, links, size, data;
    struct timespec atime, mtime, ctime;
};
/* dev: handle to the opened HelixDrive device
 * commit: Block address of the latest complete commit
 * inodes: Root block address of the current inode-map tree.
 * next_ino: Next unused inode number
 */
struct hfs {
    helix_t *dev;
    uint64_t commit, inodes, next_ino;
    uint64_t reads; /* Diagnostic count of filesystem-level helix_read calls. */
};
/* transaction object, holds a proposed state for one operation before that 
 * operation commits
 * fs: pointer to the mounted filesystem's storage state
 * inodes: inode-map root for proposed state
 * next_ino: Next inode number within that proposed state
 */
struct hfs_tx {
    struct hfs *fs;
    uint64_t inodes, next_ino;
};

int hfs_load(struct hfs *fs);
void hfs_begin(struct hfs *fs, struct hfs_tx *tx);
int hfs_commit(struct hfs_tx *tx);
int hfs_get_inode(struct hfs *fs, uint64_t ino, struct hfs_inode *out);
int hfs_read_inode(struct hfs *fs, uint64_t address, struct hfs_inode *out);
int hfs_put_inode(struct hfs_tx *tx, const struct hfs_inode *inode,
                  int linked, uint64_t *address);
int hfs_drop_inode(struct hfs_tx *tx, uint64_t ino);
int hfs_pread(struct hfs *fs, const struct hfs_inode *inode,
              void *buf, size_t size, uint64_t offset);
int hfs_pwrite(struct hfs_tx *tx, struct hfs_inode *inode,
               const void *buf, size_t size, uint64_t offset);
int hfs_resize(struct hfs_tx *tx, struct hfs_inode *inode, uint64_t size);
void hfs_new_inode(struct hfs_inode *inode, uint64_t ino, mode_t mode,
                   uid_t uid, gid_t gid);
/* Stable, explicit little-endian encoding for directory records as well. */
uint64_t hfs_decode(const unsigned char *p);
void hfs_encode(unsigned char *p, uint64_t value);
#endif
