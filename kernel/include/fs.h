/* Spiral - filesystem and stream interfaces */
#ifndef SPIRAL_FS_H
#define SPIRAL_FS_H

#include "kernel.h"

#define FS_NAME_MAX 64

typedef enum { FS_FILE = 1, FS_DIR = 2 } fs_type;

typedef struct fs_node {
    char name[FS_NAME_MAX];
    fs_type type;
    uint8_t *data;
    size_t size;
    size_t capacity;
    struct fs_node *parent;
    struct fs_node *children;
    struct fs_node *next;
    uint32_t mode;
    uint32_t uid, gid;        /* owner; the initial ramfs is root-owned */
    uint32_t inode;
    bool     store_seen;      /* marked while a disk snapshot is applied */
} fs_node;

void     fs_init(void);
fs_node *fs_root(void);
fs_node *fs_alloc_root(void);          /* detached root for a snapshot restore */
void     fs_set_root(fs_node *root);
void     fs_free_tree(fs_node *node);
fs_node *fs_lookup(const char *path);
fs_node *fs_resolve(fs_node *cwd, const char *path);
fs_node *fs_child(fs_node *dir, const char *name);
int      fs_mkdir_p(const char *path);
int      fs_mkdir_at(fs_node *cwd, const char *path);
int      fs_create(const char *path, fs_node **out);
int      fs_create_at(fs_node *cwd, const char *path, fs_node **out);
int      fs_unlink(const char *path);
int      fs_unlink_at(fs_node *cwd, const char *path);
int      fs_rename(const char *from, const char *to);
int      fs_copy_file(const char *from, const char *to);
ssize_t  fs_read(fs_node *n, size_t off, void *buf, size_t len);
ssize_t  fs_write(fs_node *n, size_t off, const void *buf, size_t len);
int      fs_truncate(fs_node *n);
/* Permission check against a node's mode bits.  `want` is a mask of 4 read,
 * 2 write and 1 execute; root bypasses read/write but still needs one of the
 * execute bits set to execute a file. */
bool     fs_permitted(const fs_node *n, uint32_t uid, uint32_t gid, int want, bool root);
int      fs_chmod(fs_node *n, uint32_t mode);
int      fs_chown(fs_node *n, uint32_t uid, uint32_t gid);
int      fs_path(fs_node *n, char *buf, size_t cap);
void     fs_list(fs_node *dir, void (*cb)(fs_node *, void *), void *arg);
int      tar_unpack(fs_node *root, const void *data, size_t len);

/* Change counter used by the persistent store to decide when to sync, and
 * by anything that wants to know the tree moved. */
uint64_t fs_changes(void);
void     fs_changes_reset(void);

/* Streams are the shell's uniform I/O abstraction. */
typedef enum { STREAM_CONSOLE = 1, STREAM_FILE, STREAM_PIPE, STREAM_NULL, STREAM_WINDOW } stream_kind;

typedef struct pipe {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    size_t   rpos;
} pipe_t;

typedef struct stream {
    stream_kind kind;
    fs_node    *file;
    pipe_t     *pipe;
    size_t      off;      /* read offset for STREAM_FILE */
    void       *ctx;      /* STREAM_WINDOW: terminal that receives the text */
} stream_t;

pipe_t  *pipe_new(size_t cap);
void     pipe_free(pipe_t *p);
ssize_t  pipe_write(pipe_t *p, const void *buf, size_t len);
ssize_t  pipe_read(pipe_t *p, void *buf, size_t len);
size_t   pipe_len(pipe_t *p);

stream_t *stream_console(void);
stream_t *stream_null(void);
stream_t *stream_for_file(fs_node *file);
stream_t *stream_for_pipe(pipe_t *pipe);
stream_t *stream_for_window(void *ctx);
ssize_t   stream_write(stream_t *s, const void *buf, size_t len);
ssize_t   stream_read(stream_t *s, void *buf, size_t len);
int       stream_printf(stream_t *s, const char *fmt, ...);

#endif
