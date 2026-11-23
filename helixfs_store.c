#define _GNU_SOURCE
#include "helixfs_store.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Every record is self describing and points directly to the last commit.
 * Even a successful DATA write interrupted before COMMIT is recoverable in
 * constant history-independent work. All integers on the device are LE64.
 */
#define MAGIC UINT64_C(0x31534658494c4548) //Marker for helix records
#define HEADER 32 //header size
#define VERSION 1 //format version
#define MAX_PAYLOAD (HELIX_MAX_BLOCK_SIZE - HEADER) //maximum space available for record content after subtracting 32-byte header
enum { REC_DATA = 1, REC_TREE, REC_INODE, REC_COMMIT };

//convert 8 bytes to a uint64_t integer using little-endian byte order, used to read saved fields such as inode numbers, sizes and block addresses
uint64_t hfs_decode(const unsigned char *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
//takes an integer and write its 8 bytes in little-endian order
void hfs_encode(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) { p[i] = (unsigned char)v; v >>= 8; }
}

//adds one new Helix block containing one HelixFS record
static int append(struct hfs *fs, unsigned type, const void *payload,
                   size_t size, uint64_t *address)
{
    if (size > MAX_PAYLOAD) return -EFBIG;
    unsigned char *buf = calloc(1, HEADER + size);
    if (!buf) return -ENOMEM;
    hfs_encode(buf, MAGIC);
    hfs_encode(buf + 8, ((uint64_t)VERSION << 32) | type);
    hfs_encode(buf + 16, fs->commit);
    hfs_encode(buf + 24, size);
    if (size) memcpy(buf + HEADER, payload, size);
    ssize_t off;
    do { off = helix_write(fs->dev, buf, HEADER + size); }
    while (off < 0 && errno == EIO);
    int result = off < 0 ? -errno : 0;
    free(buf);
    if (!result) *address = (uint64_t)off;
    return result;
}

static int record(struct hfs *fs, uint64_t address, unsigned *type,
                   uint64_t *previous, void *payload, size_t capacity,
                   size_t *length)
{
    unsigned char buf[HELIX_MAX_BLOCK_SIZE];
    ++fs->reads;
    ssize_t n = helix_read(fs->dev, buf, address, sizeof(buf));
    if (n < 0) return -errno;
    if (n < HEADER || hfs_decode(buf) != MAGIC ||
        (hfs_decode(buf + 8) >> 32) != VERSION) return -EIO;
    uint64_t len = hfs_decode(buf + 24);
    if (len != (uint64_t)n - HEADER || len > capacity) return -EIO;
    *type = (unsigned)hfs_decode(buf + 8);
    if (previous) *previous = hfs_decode(buf + 16);
    if (length) *length = (size_t)len;
    if (len && payload) memcpy(payload, buf + HEADER, (size_t)len);
    return 0;
}

static int read_exact(struct hfs *fs, uint64_t off, unsigned expected,
                       void *payload, size_t size)
{
    unsigned type;
    size_t len;
    int e = record(fs, off, &type, NULL, payload, size, &len);
    if (e) return e;
    return type == expected && len == size ? 0 : -EIO;
}

/* Persistent compressed binary radix tree (Patricia tree).
 * Leaves hold key/value; branches select a key bit, decreasing down paths.
 * At most 64 branches per lookup; old immutable subtrees are shared.
 */
struct node { uint64_t key, value, left, right, bit; };
static int node_read(struct hfs *fs, uint64_t off, struct node *n)
{
    unsigned char b[40];
    int e = read_exact(fs, off, REC_TREE, b, sizeof(b));
    if (e) return e;
    n->key = hfs_decode(b); n->value = hfs_decode(b + 8);
    n->left = hfs_decode(b + 16); n->right = hfs_decode(b + 24);
    n->bit = hfs_decode(b + 32);
    if (n->bit > 64 || (n->bit < 64 &&
        (n->left == HFS_NONE || n->right == HFS_NONE))) return -EIO;
    return 0;
}
static int node_write(struct hfs *fs, const struct node *n, uint64_t *off)
{
    unsigned char b[40];
    hfs_encode(b, n->key); hfs_encode(b + 8, n->value);
    hfs_encode(b + 16, n->left); hfs_encode(b + 24, n->right);
    hfs_encode(b + 32, n->bit);
    return append(fs, REC_TREE, b, sizeof(b), off);
}
static int tree_get(struct hfs *fs, uint64_t root, uint64_t key, uint64_t *value)
{
    for (int depth = 0; root != HFS_NONE && depth <= 64; ++depth) {
        struct node n;
        int e = node_read(fs, root, &n);
        if (e) return e;
        if (n.bit == 64) {
            if (n.key != key) return -ENOENT;
            *value = n.value; return 0;
        }
        root = (key >> n.bit) & 1 ? n.right : n.left;
    }
    return root == HFS_NONE ? -ENOENT : -EIO;
}
static int tree_insert(struct hfs *fs, uint64_t root, uint64_t key,
                        uint64_t value, int differing_bit, uint64_t *out)
{
    struct node n;
    int e = node_read(fs, root, &n);
    if (e) return e;
    if (differing_bit >= 0 && (n.bit == 64 || (int)n.bit < differing_bit)) {
        struct node leaf = {key, value, HFS_NONE, HFS_NONE, 64};
        uint64_t off;
        e = node_write(fs, &leaf, &off);
        if (e) return e;
        struct node branch = {0, 0, root, off, (uint64_t)differing_bit};
        if (!((key >> differing_bit) & 1)) {
            branch.left = off; branch.right = root;
        }
        return node_write(fs, &branch, out);
    }
    if (n.bit == 64) { n.value = value; return node_write(fs, &n, out); }
    uint64_t *child = (key >> n.bit) & 1 ? &n.right : &n.left;
    e = tree_insert(fs, *child, key, value, differing_bit, child);
    return e ? e : node_write(fs, &n, out);
}
static int tree_put(struct hfs *fs, uint64_t root, uint64_t key,
                     uint64_t value, uint64_t *out)
{
    if (root == HFS_NONE) {
        struct node leaf = {key, value, HFS_NONE, HFS_NONE, 64};
        return node_write(fs, &leaf, out);
    }
    uint64_t cursor = root;
    struct node n;
    int e;
    for (int depth = 0; ; ++depth) {
        if (depth > 64) return -EIO;
        e = node_read(fs, cursor, &n);
        if (e) return e;
        if (n.bit == 64) break;
        cursor = (key >> n.bit) & 1 ? n.right : n.left;
    }
    uint64_t diff = key ^ n.key;
    int bit = diff ? 63 - __builtin_clzll(diff) : -1;
    return tree_insert(fs, root, key, value, bit, out);
}
static int tree_remove(struct hfs *fs, uint64_t root, uint64_t key,
                        uint64_t *out)
{
    if (root == HFS_NONE) { *out = root; return 0; }
    struct node n;
    int e = node_read(fs, root, &n);
    if (e) return e;
    if (n.bit == 64) { *out = n.key == key ? HFS_NONE : root; return 0; }
    uint64_t *child = (key >> n.bit) & 1 ? &n.right : &n.left;
    uint64_t old = *child;
    e = tree_remove(fs, old, key, child);
    if (e) return e;
    if (old == *child) { *out = root; return 0; }
    if (n.left == HFS_NONE || n.right == HFS_NONE) {
        *out = n.left == HFS_NONE ? n.right : n.left; return 0;
    }
    return node_write(fs, &n, out);
}

/* Keep only chunk keys below limit, sharing unchanged subtrees. */
static int tree_trim(struct hfs *fs, uint64_t root, uint64_t limit, uint64_t *out)
{
    if (root == HFS_NONE) { *out = root; return 0; }
    struct node n;
    int e = node_read(fs, root, &n);
    if (e) return e;
    if (n.bit == 64) { *out = n.key < limit ? root : HFS_NONE; return 0; }
    uint64_t left = n.left, right = n.right;
    e = tree_trim(fs, n.left, limit, &n.left);
    if (!e) e = tree_trim(fs, n.right, limit, &n.right);
    if (e) return e;
    if (n.left == left && n.right == right) { *out = root; return 0; }
    if (n.left == HFS_NONE || n.right == HFS_NONE) {
        *out = n.left == HFS_NONE ? n.right : n.left; return 0;
    }
    return node_write(fs, &n, out);
}

void hfs_new_inode(struct hfs_inode *n, uint64_t ino, mode_t mode,
                   uid_t uid, gid_t gid)
{
    memset(n, 0, sizeof(*n));
    n->ino = ino; n->mode = mode; n->uid = uid; n->gid = gid;
    n->links = S_ISDIR(mode) ? 2 : 1; n->data = HFS_NONE;
    clock_gettime(CLOCK_REALTIME, &n->mtime);
    n->atime = n->ctime = n->mtime;
}
int hfs_read_inode(struct hfs *fs, uint64_t off, struct hfs_inode *n)
{
    unsigned char b[104];
    int e = read_exact(fs, off, REC_INODE, b, sizeof(b));
    if (e) return e;
    n->ino = hfs_decode(b); n->mode = hfs_decode(b + 8);
    n->uid = hfs_decode(b + 16); n->gid = hfs_decode(b + 24);
    n->links = hfs_decode(b + 32); n->size = hfs_decode(b + 40);
    n->data = hfs_decode(b + 48);
    n->atime.tv_sec = (int64_t)hfs_decode(b + 56);
    n->atime.tv_nsec = hfs_decode(b + 64);
    n->mtime.tv_sec = (int64_t)hfs_decode(b + 72);
    n->mtime.tv_nsec = hfs_decode(b + 80);
    n->ctime.tv_sec = (int64_t)hfs_decode(b + 88);
    n->ctime.tv_nsec = hfs_decode(b + 96);
    if ((!S_ISDIR(n->mode) && !S_ISREG(n->mode)) || n->size > INT64_MAX ||
        n->atime.tv_nsec >= 1000000000 || n->mtime.tv_nsec >= 1000000000 ||
        n->ctime.tv_nsec >= 1000000000) return -EIO;
    return 0;
}
int hfs_get_inode(struct hfs *fs, uint64_t ino, struct hfs_inode *n)
{
    uint64_t off;
    int e = tree_get(fs, fs->inodes, ino, &off);
    if (!e) e = hfs_read_inode(fs, off, n);
    if (!e && n->ino != ino) e = -EIO;
    return e;
}
int hfs_put_inode(struct hfs_tx *tx, const struct hfs_inode *n,
                  int linked, uint64_t *address)
{
    unsigned char b[104];
    hfs_encode(b, n->ino); hfs_encode(b + 8, n->mode);
    hfs_encode(b + 16, n->uid); hfs_encode(b + 24, n->gid);
    hfs_encode(b + 32, n->links); hfs_encode(b + 40, n->size);
    hfs_encode(b + 48, n->data);
    hfs_encode(b + 56, (uint64_t)n->atime.tv_sec);
    hfs_encode(b + 64, n->atime.tv_nsec);
    hfs_encode(b + 72, (uint64_t)n->mtime.tv_sec);
    hfs_encode(b + 80, n->mtime.tv_nsec);
    hfs_encode(b + 88, (uint64_t)n->ctime.tv_sec);
    hfs_encode(b + 96, n->ctime.tv_nsec);
    uint64_t off;
    int e = append(tx->fs, REC_INODE, b, sizeof(b), &off);
    if (!e && linked) e = tree_put(tx->fs, tx->inodes, n->ino, off, &tx->inodes);
    if (!e && address) *address = off;
    return e;
}
int hfs_drop_inode(struct hfs_tx *tx, uint64_t ino)
{
    return tree_remove(tx->fs, tx->inodes, ino, &tx->inodes);
}

static int read_chunk(struct hfs *fs, uint64_t root, uint64_t index,
                       unsigned char *buf)
{
    uint64_t off;
    int e = tree_get(fs, root, index, &off);
    if (e == -ENOENT) { memset(buf, 0, HFS_CHUNK); return 0; }
    return e ? e : read_exact(fs, off, REC_DATA, buf, HFS_CHUNK);
}
static int write_chunk(struct hfs_tx *tx, struct hfs_inode *n, uint64_t index,
                        const unsigned char *buf)
{
    /* Zero chunks are holes, so enormous sparse files need no zero blocks. */
    size_t i;
    for (i = 0; i < HFS_CHUNK && buf[i] == 0; ++i) {}
    if (i == HFS_CHUNK)
        return tree_remove(tx->fs, n->data, index, &n->data);
    uint64_t off;
    int e = append(tx->fs, REC_DATA, buf, HFS_CHUNK, &off);
    return e ? e : tree_put(tx->fs, n->data, index, off, &n->data);
}
int hfs_pread(struct hfs *fs, const struct hfs_inode *n, void *buf,
              size_t size, uint64_t offset)
{
    if (offset >= n->size) return 0;
    if (size > n->size - offset) size = (size_t)(n->size - offset);
    if (size > INT_MAX) size = INT_MAX;
    size_t done = 0;
    unsigned char chunk[HFS_CHUNK];
    while (done < size) {
        size_t within = (size_t)((offset + done) % HFS_CHUNK);
        size_t count = HFS_CHUNK - within;
        if (count > size - done) count = size - done;
        int e = read_chunk(fs, n->data, (offset + done) / HFS_CHUNK, chunk);
        if (e) return e;
        memcpy((unsigned char *)buf + done, chunk + within, count);
        done += count;
    }
    return (int)done;
}
int hfs_pwrite(struct hfs_tx *tx, struct hfs_inode *n, const void *buf,
               size_t size, uint64_t offset)
{
    if (offset > INT64_MAX || size > (uint64_t)INT64_MAX - offset) return -EFBIG;
    size_t done = 0;
    unsigned char chunk[HFS_CHUNK];
    while (done < size) {
        size_t within = (size_t)((offset + done) % HFS_CHUNK);
        size_t count = HFS_CHUNK - within;
        if (count > size - done) count = size - done;
        uint64_t index = (offset + done) / HFS_CHUNK;
        int e = 0;
        if (within || count < HFS_CHUNK) e = read_chunk(tx->fs, n->data, index, chunk);
        if (e) return e;
        memcpy(chunk + within, (const unsigned char *)buf + done, count);
        e = write_chunk(tx, n, index, chunk);
        if (e) return e;
        done += count;
    }
    if (size && offset + size > n->size) n->size = offset + size;
    return 0;
}
int hfs_resize(struct hfs_tx *tx, struct hfs_inode *n, uint64_t size)
{
    if (size > INT64_MAX) return -EFBIG;
    if (size < n->size) {
        uint64_t limit = size / HFS_CHUNK + (size % HFS_CHUNK != 0);
        int e = tree_trim(tx->fs, n->data, limit, &n->data);
        if (e) return e;
        if (size % HFS_CHUNK) {
            unsigned char chunk[HFS_CHUNK];
            e = read_chunk(tx->fs, n->data, size / HFS_CHUNK, chunk);
            if (e) return e;
            memset(chunk + size % HFS_CHUNK, 0, HFS_CHUNK - size % HFS_CHUNK);
            e = write_chunk(tx, n, size / HFS_CHUNK, chunk);
            if (e) return e;
        }
    }
    n->size = size;
    return 0;
}
void hfs_begin(struct hfs *fs, struct hfs_tx *tx)
{
    tx->fs = fs; tx->inodes = fs->inodes; tx->next_ino = fs->next_ino;
}
int hfs_commit(struct hfs_tx *tx)
{
    unsigned char b[16];
    uint64_t off;
    hfs_encode(b, tx->inodes); hfs_encode(b + 8, tx->next_ino);
    int e = append(tx->fs, REC_COMMIT, b, sizeof(b), &off);
    if (!e) {
        tx->fs->commit = off; tx->fs->inodes = tx->inodes;
        tx->fs->next_ino = tx->next_ino;
    }
    return e;
}
int hfs_load(struct hfs *fs)
{
    fs->commit = fs->inodes = HFS_NONE; fs->next_ino = 2;
    ssize_t last = helix_get_last_block_offset(fs->dev);
    if (last < 0 && errno != ENOENT) return -errno;
    if (last >= 0) {
        unsigned type;
        uint64_t previous;
        unsigned char payload[MAX_PAYLOAD];
        size_t len;
        int e = record(fs, (uint64_t)last, &type, &previous,
                       payload, sizeof(payload), &len);
        if (e) return e;
        uint64_t committed = type == REC_COMMIT ? (uint64_t)last : previous;
        if (committed != HFS_NONE) {
            unsigned char b[16];
            e = read_exact(fs, committed, REC_COMMIT, b, sizeof(b));
            if (e) return e;
            fs->commit = committed; fs->inodes = hfs_decode(b);
            fs->next_ino = hfs_decode(b + 8);
            struct hfs_inode root;
            e = hfs_get_inode(fs, HFS_ROOT, &root);
            if (!e && (!S_ISDIR(root.mode) || fs->next_ino < 2)) e = -EIO;
            return e;
        }
        /* Interrupted very first format: no committed user operation exists. */
    }
    struct hfs_tx tx;
    struct hfs_inode root;
    hfs_begin(fs, &tx);
    hfs_new_inode(&root, HFS_ROOT, S_IFDIR | 0755, getuid(), getgid());
    int e = hfs_put_inode(&tx, &root, 1, NULL);
    return e ? e : hfs_commit(&tx);
}
