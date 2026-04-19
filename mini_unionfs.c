#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <limits.h>
#include <libgen.h>

/* ─────────────────────────────────────────────
 * Global State
 * ───────────────────────────────────────────── */

struct mini_unionfs_state {
    char *lower_dir;
    char *upper_dir;
};

#define UNIONFS_DATA \
    ((struct mini_unionfs_state *)fuse_get_context()->private_data)

/* ─────────────────────────────────────────────
 * Path Helpers
 * ───────────────────────────────────────────── */

/* Build an absolute path into a pre-allocated buffer (size PATH_MAX).
   Returns 0 on success, -ENAMETOOLONG on overflow. */
static int build_path(char *buf, const char *base, const char *rel)
{
    int n = snprintf(buf, PATH_MAX, "%s%s", base, rel);
    if (n < 0 || n >= PATH_MAX)
        return -ENAMETOOLONG;
    return 0;
}

/* Given a relative FUSE path (e.g. "/foo/bar.txt"), produce the
 * corresponding whiteout path: upper_dir + dirname(path) + "/.wh." + basename(path)
 * e.g.  /upper/foo/.wh.bar.txt
 */
static int whiteout_path(char *buf, const char *upper, const char *path)
{
    /* Work on copies because dirname/basename may modify the string */
    char path_copy_d[PATH_MAX], path_copy_b[PATH_MAX];
    strncpy(path_copy_d, path, PATH_MAX - 1); path_copy_d[PATH_MAX-1] = '\0';
    strncpy(path_copy_b, path, PATH_MAX - 1); path_copy_b[PATH_MAX-1] = '\0';

    char *dir  = dirname(path_copy_d);
    char *base = basename(path_copy_b);

    int n;
    if (strcmp(dir, "/") == 0 || strcmp(dir, ".") == 0)
        n = snprintf(buf, PATH_MAX, "%s/.wh.%s", upper, base);
    else
        n = snprintf(buf, PATH_MAX, "%s%s/.wh.%s", upper, dir, base);

    if (n < 0 || n >= PATH_MAX)
        return -ENAMETOOLONG;
    return 0;
}

/* Resolve a FUSE path to a real filesystem path.
 *
 * Resolution order:
 *  1. If upper/.wh.<name> exists  → whiteout → return -ENOENT
 *  2. If upper/<path> exists       → return upper path
 *  3. If lower/<path> exists       → return lower path
 *  4. Otherwise                    → return -ENOENT
 *
 * resolved_path must point to a buffer of at least PATH_MAX bytes.
 * Returns 0 on success, negative errno on failure.
 */
static int resolve_path(const char *path, char *resolved_path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char wh_path[PATH_MAX];
    char upper_path[PATH_MAX];
    char lower_path[PATH_MAX];

    if (whiteout_path(wh_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    if (build_path(lower_path, state->lower_dir, path) < 0)
        return -ENAMETOOLONG;

    /* Step 1: whiteout check */
    if (access(wh_path, F_OK) == 0)
        return -ENOENT;

    /* Step 2: upper layer */
    if (access(upper_path, F_OK) == 0) {
        strncpy(resolved_path, upper_path, PATH_MAX - 1);
        resolved_path[PATH_MAX-1] = '\0';
        return 0;
    }

    /* Step 3: lower layer */
    if (access(lower_path, F_OK) == 0) {
        strncpy(resolved_path, lower_path, PATH_MAX - 1);
        resolved_path[PATH_MAX-1] = '\0';
        return 0;
    }

    return -ENOENT;
}

/* ─────────────────────────────────────────────
 * Copy-on-Write Helper
 * ───────────────────────────────────────────── */

/* Ensure all parent directories of upper_path exist. */
static int ensure_upper_parents(const char *upper_path)
{
    char tmp[PATH_MAX];
    strncpy(tmp, upper_path, PATH_MAX - 1);
    tmp[PATH_MAX-1] = '\0';

    char *p = tmp + 1; /* skip leading '/' */
    while ((p = strchr(p, '/')) != NULL) {
        *p = '\0';
        if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
            return -errno;
        *p = '/';
        p++;
    }
    return 0;
}

/* Copy a file from src to dst, preserving permissions. */
static int copy_file(const char *src, const char *dst)
{
    /* Ensure parent dirs exist */
    char dst_copy[PATH_MAX];
    strncpy(dst_copy, dst, PATH_MAX - 1);
    dst_copy[PATH_MAX-1] = '\0';
    char *dir = dirname(dst_copy);

    char mkpath[PATH_MAX];
    strncpy(mkpath, dir, PATH_MAX - 1);

    char *p = mkpath + 1;
    while ((p = strchr(p, '/')) != NULL) {
        *p = '\0';
        if (mkdir(mkpath, 0755) < 0 && errno != EEXIST)
            return -errno;
        *p = '/';
        p++;
    }
    if (mkdir(mkpath, 0755) < 0 && errno != EEXIST)
        return -errno;

    struct stat st;
    if (stat(src, &st) < 0)
        return -errno;

    int src_fd = open(src, O_RDONLY);
    if (src_fd < 0) return -errno;

    int dst_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (dst_fd < 0) { close(src_fd); return -errno; }

    char buf[65536];
    ssize_t n;
    while ((n = read(src_fd, buf, sizeof(buf))) > 0) {
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = write(dst_fd, buf + written, n - written);
            if (w < 0) {
                int saved = errno;
                close(src_fd); close(dst_fd);
                return -saved;
            }
            written += w;
        }
    }

    close(src_fd);
    close(dst_fd);
    return 0;
}

/* Trigger CoW: copy path from lower → upper if it only exists in lower.
 * Returns 0 if already in upper or after successful copy.
 * Returns negative errno on error.
 */
static int cow_to_upper(const char *path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX], lower_path[PATH_MAX];

    if (build_path(upper_path, state->upper_dir, path) < 0) return -ENAMETOOLONG;
    if (build_path(lower_path, state->lower_dir, path) < 0) return -ENAMETOOLONG;

    /* Already in upper — nothing to do */
    if (access(upper_path, F_OK) == 0)
        return 0;

    /* File must exist in lower */
    if (access(lower_path, F_OK) != 0)
        return -ENOENT;

    return copy_file(lower_path, upper_path);
}

/* ─────────────────────────────────────────────
 * FUSE Operations
 * ───────────────────────────────────────────── */

static int unionfs_getattr(const char *path, struct stat *stbuf,
                           struct fuse_file_info *fi)
{
    (void)fi;
    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0) return res;

    if (lstat(resolved, stbuf) < 0)
        return -errno;
    return 0;
}

static int unionfs_readdir(const char *path, void *buf,
                           fuse_fill_dir_t filler, off_t offset,
                           struct fuse_file_info *fi,
                           enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi; (void)flags;

    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX], lower_path[PATH_MAX];

    if (build_path(upper_path, state->upper_dir, path) < 0) return -ENAMETOOLONG;
    if (build_path(lower_path, state->lower_dir, path) < 0) return -ENAMETOOLONG;

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    /* We collect seen names in a simple linked list to avoid duplicates */
    struct seen_node { char name[NAME_MAX+1]; struct seen_node *next; };
    struct seen_node *seen_head = NULL;

    /* Helper: check if name already seen */
    #define NAME_SEEN(n) ({ \
        int _found = 0; \
        struct seen_node *_s = seen_head; \
        while (_s) { if (strcmp(_s->name, (n)) == 0) { _found = 1; break; } _s = _s->next; } \
        _found; \
    })
    #define MARK_SEEN(n) ({ \
        struct seen_node *_ns = malloc(sizeof(struct seen_node)); \
        if (_ns) { strncpy(_ns->name, (n), NAME_MAX); _ns->name[NAME_MAX]='\0'; _ns->next = seen_head; seen_head = _ns; } \
    })

    /* Read upper dir first (higher priority) */
    DIR *dp = opendir(upper_path);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            /* Skip whiteout files themselves */
            if (strncmp(de->d_name, ".wh.", 4) == 0)
                continue;
            if (!NAME_SEEN(de->d_name)) {
                filler(buf, de->d_name, NULL, 0, 0);
                MARK_SEEN(de->d_name);
            }
        }
        closedir(dp);
    }

    /* Read lower dir, honouring whiteouts */
    dp = opendir(lower_path);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            if (NAME_SEEN(de->d_name))
                continue;

            /* Check for whiteout in upper */
            char wh[PATH_MAX];
            snprintf(wh, PATH_MAX, "%s%s/.wh.%s",
                     state->upper_dir,
                     (strcmp(path, "/") == 0 ? "" : path),
                     de->d_name);
            if (access(wh, F_OK) == 0)
                continue; /* whiteout'd */

            filler(buf, de->d_name, NULL, 0, 0);
            MARK_SEEN(de->d_name);
        }
        closedir(dp);
    }

    /* Free seen list */
    while (seen_head) {
        struct seen_node *tmp = seen_head->next;
        free(seen_head);
        seen_head = tmp;
    }

    return 0;
}

static int unionfs_open(const char *path, struct fuse_file_info *fi)
{
    /* If opening for write, trigger CoW */
    if (fi->flags & (O_WRONLY | O_RDWR | O_APPEND)) {
        int res = cow_to_upper(path);
        if (res < 0 && res != -ENOENT)
            return res;
    }

    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0) return res;

    int fd = open(resolved, fi->flags);
    if (fd < 0) return -errno;
    close(fd);
    return 0;
}

static int unionfs_read(const char *path, char *buf, size_t size,
                        off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0) return res;

    int fd = open(resolved, O_RDONLY);
    if (fd < 0) return -errno;

    ssize_t n = pread(fd, buf, size, offset);
    close(fd);
    if (n < 0) return -errno;
    return (int)n;
}

static int unionfs_write(const char *path, const char *buf, size_t size,
                         off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    /* Ensure CoW before writing */
    int res = cow_to_upper(path);
    if (res < 0 && res != -ENOENT)
        return res;

    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    int fd = open(upper_path, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return -errno;

    ssize_t n = pwrite(fd, buf, size, offset);
    close(fd);
    if (n < 0) return -errno;
    return (int)n;
}

static int unionfs_create(const char *path, mode_t mode,
                          struct fuse_file_info *fi)
{
    (void)fi;
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    /* Remove any whiteout that may have been left from a previous delete */
    char wh[PATH_MAX];
    if (whiteout_path(wh, state->upper_dir, path) == 0)
        unlink(wh);

    int fd = open(upper_path, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd < 0) return -errno;
    close(fd);
    return 0;
}

static int unionfs_unlink(const char *path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX], lower_path[PATH_MAX], wh_path[PATH_MAX];

    if (build_path(upper_path, state->upper_dir, path) < 0) return -ENAMETOOLONG;
    if (build_path(lower_path, state->lower_dir, path) < 0) return -ENAMETOOLONG;
    if (whiteout_path(wh_path, state->upper_dir, path) < 0) return -ENAMETOOLONG;

    int in_upper = (access(upper_path, F_OK) == 0);
    int in_lower = (access(lower_path, F_OK) == 0);

    if (!in_upper && !in_lower)
        return -ENOENT;

    /* Remove from upper if present */
    if (in_upper) {
        if (unlink(upper_path) < 0)
            return -errno;
    }

    /* If file also exists in lower, create whiteout */
    if (in_lower) {
        int fd = open(wh_path, O_CREAT | O_WRONLY | O_TRUNC, 0000);
        if (fd < 0) return -errno;
        close(fd);
    }

    return 0;
}

static int unionfs_mkdir(const char *path, mode_t mode)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    if (mkdir(upper_path, mode) < 0)
        return -errno;
    return 0;
}

static int unionfs_rmdir(const char *path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    /* Only remove from upper; lower is read-only */
    if (rmdir(upper_path) < 0)
        return -errno;
    return 0;
}

static int unionfs_truncate(const char *path, off_t size,
                            struct fuse_file_info *fi)
{
    (void)fi;
    /* CoW before truncating */
    int res = cow_to_upper(path);
    if (res < 0 && res != -ENOENT)
        return res;

    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    if (truncate(upper_path, size) < 0)
        return -errno;
    return 0;
}

static int unionfs_chmod(const char *path, mode_t mode,
                         struct fuse_file_info *fi)
{
    (void)fi;
    int res = cow_to_upper(path);
    if (res < 0 && res != -ENOENT) return res;

    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX];
    if (build_path(upper_path, state->upper_dir, path) < 0)
        return -ENAMETOOLONG;

    if (chmod(upper_path, mode) < 0)
        return -errno;
    return 0;
}

static int unionfs_utimens(const char *path,
                           const struct timespec tv[2],
                           struct fuse_file_info *fi)
{
    (void)fi;
    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0) return res;

    if (utimensat(0, resolved, tv, AT_SYMLINK_NOFOLLOW) < 0)
        return -errno;
    return 0;
}

/* ─────────────────────────────────────────────
 * Operations Table
 * ───────────────────────────────────────────── */

static const struct fuse_operations unionfs_oper = {
    .getattr  = unionfs_getattr,
    .readdir  = unionfs_readdir,
    .open     = unionfs_open,
    .read     = unionfs_read,
    .write    = unionfs_write,
    .create   = unionfs_create,
    .unlink   = unionfs_unlink,
    .mkdir    = unionfs_mkdir,
    .rmdir    = unionfs_rmdir,
    .truncate = unionfs_truncate,
    .chmod    = unionfs_chmod,
    .utimens  = unionfs_utimens,
};

/* ─────────────────────────────────────────────
 * Entry Point
 * ───────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr,
            "Usage: %s <lower_dir> <upper_dir> <mount_point> [fuse_options]\n",
            argv[0]);
        return 1;
    }

    struct mini_unionfs_state *state = calloc(1, sizeof(*state));
    if (!state) { perror("calloc"); return 1; }

    /* Resolve to absolute paths */
    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    if (!state->lower_dir || !state->upper_dir) {
        fprintf(stderr, "Error: lower_dir or upper_dir does not exist.\n");
        free(state->lower_dir); free(state->upper_dir); free(state);
        return 1;
    }

    /* Remove trailing slashes */
    size_t n;
    n = strlen(state->lower_dir);
    while (n > 1 && state->lower_dir[n-1] == '/') state->lower_dir[--n] = '\0';
    n = strlen(state->upper_dir);
    while (n > 1 && state->upper_dir[n-1] == '/') state->upper_dir[--n] = '\0';

    /* Re-pack argv for fuse_main: drop lower_dir and upper_dir args */
    int fuse_argc = argc - 2;
    char **fuse_argv = malloc(fuse_argc * sizeof(char *));
    if (!fuse_argv) { perror("malloc"); return 1; }

    fuse_argv[0] = argv[0];              /* program name */
    fuse_argv[1] = argv[3];              /* mount point  */
    for (int i = 2; i < fuse_argc; i++)  /* any extra fuse options */
        fuse_argv[i] = argv[i + 2];

    printf("Mini-UnionFS starting:\n");
    printf("  lower : %s\n", state->lower_dir);
    printf("  upper : %s\n", state->upper_dir);
    printf("  mount : %s\n", argv[3]);

    int ret = fuse_main(fuse_argc, fuse_argv, &unionfs_oper, state);

    free(state->lower_dir);
    free(state->upper_dir);
    free(state);
    free(fuse_argv);
    return ret;
}
