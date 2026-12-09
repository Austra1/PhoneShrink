/* Non-Root Android helper. Write only through an already verified descriptor. */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct intent {
    uint64_t magic, device, inode;
    int64_t full, shorter, atime, anano, mtime, mnano;
    char original[65], output[65];
};
static const uint64_t signature = UINT64_C(0x41565a4e52303031);
static int is_perm_err(int err) { return err == EACCES || err == EPERM || err == EROFS; }
static int io_exit_code(int err) {
    if (err == ENOSPC || err == EDQUOT) return 44;
    if (is_perm_err(err)) return 13;
    return 40;
}
static int fail_errno(const char *op, int err) {
    errno = err ? err : EIO;
    perror(op);
    return io_exit_code(err);
}
static int fail(const char *op) { return fail_errno(op, errno); }
static int fail_post_commit(const char *op) {
    if (!errno) errno = EIO;
    perror(op);
    return 40;
}
static void heartbeat_init(uint64_t *accum, time_t *last_sec) {
    *accum = 0;
    struct timespec ts;
    *last_sec = clock_gettime(CLOCK_MONOTONIC, &ts) == 0 ? ts.tv_sec : 0;
}
static void heartbeat_tick(uint64_t *accum, uint64_t delta, time_t *last_sec) {
    *accum += delta;
    struct timespec ts;
    time_t now = clock_gettime(CLOCK_MONOTONIC, &ts) == 0 ? ts.tv_sec : 0;
    if (*accum >= (UINT64_C(32) * 1024u * 1024u) || (now && *last_sec && now - *last_sec >= 2)) {
        int saved = errno;
        ssize_t ignored = write(STDERR_FILENO, ".\n", 2);
        (void)ignored;
        errno = saved;
        *accum = 0;
        if (now) *last_sec = now;
    }
}
static int hex64(const char *x) {
    if (strlen(x) != 64) return 0;
    for (; *x; ++x) if (!((*x >= '0' && *x <= '9') || (*x >= 'a' && *x <= 'f'))) return 0;
    return 1;
}
static int64_t bytes(const char *x) {
    if (!*x || strspn(x, "0123456789") != strlen(x)) return -1;
    errno = 0; int64_t n = strtoll(x, 0, 10); return errno ? -1 : n;
}
static int exact(int fd, void *buf, size_t size, int writing) {
    unsigned char *p = buf;
    while (size) {
        ssize_t n = writing ? write(fd, p, size) : read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return 0;
        if (n == 0) { errno = writing ? ENOSPC : EIO; return 0; }
        p += n; size -= (size_t)n;
    }
    return 1;
}
static int copy_bytes(int in, int out, int64_t left) {
    unsigned char buf[256 * 1024];
    uint64_t hb_bytes; time_t hb_sec;
    heartbeat_init(&hb_bytes, &hb_sec);
    for (; left;) {
        size_t blk = left > (int64_t)sizeof(buf) ? sizeof(buf) : (size_t)left;
        if (!exact(in, buf, blk, 0) || !exact(out, buf, blk, 1)) return 0;
        left -= (int64_t)blk;
        heartbeat_tick(&hb_bytes, (uint64_t)blk, &hb_sec);
    }
    return 1;
}
static int sync_parent_dir(int dir_fd) {
    int fd = dir_fd < 0 ? open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return 0;
    int ok = fsync(fd) == 0; close(fd); return ok;
}

/* Self-contained FIPS 180-4 SHA-256 (no external /system/bin/toybox dependency). */
static const uint32_t sha256_k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static inline uint32_t rotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static void sha256_block(uint32_t h[8], const unsigned char b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = ((uint32_t)b[4*i] << 24) | ((uint32_t)b[4*i+1] << 16) | ((uint32_t)b[4*i+2] << 8) | b[4*i+3];
    for (int i = 16; i < 64; ++i)
        w[i] = w[i-16] + (rotr32(w[i-15], 7) ^ rotr32(w[i-15], 18) ^ (w[i-15] >> 3)) +
               w[i-7] + (rotr32(w[i-2], 17) ^ rotr32(w[i-2], 19) ^ (w[i-2] >> 10));
    uint32_t a=h[0], bb=h[1], c=h[2], d=h[3], e=h[4], f=h[5], g=h[6], hh=h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = hh + (rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25)) + ((e & f) ^ ((~e) & g)) + sha256_k[i] + w[i];
        uint32_t t2 = (rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
    }
    h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}
static int hash(int fd, char out[65]) {
    if (lseek(fd, 0, SEEK_SET) < 0) return 0;
    uint32_t h[8] = {0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};
    unsigned char buf[64 * 1024], tail[64];
    size_t tlen = 0; uint64_t total = 0, hb_bytes; time_t hb_sec;
    heartbeat_init(&hb_bytes, &hb_sec);
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return 0;
        if (n == 0) break;
        total += (uint64_t)n;
        heartbeat_tick(&hb_bytes, (uint64_t)n, &hb_sec);
        const unsigned char *p = buf; size_t left = (size_t)n;
        if (tlen) {
            size_t take = 64 - tlen; if (take > left) take = left;
            memcpy(tail + tlen, p, take); tlen += take; p += take; left -= take;
            if (tlen == 64) { sha256_block(h, tail); tlen = 0; }
        }
        while (left >= 64) { sha256_block(h, p); p += 64; left -= 64; }
        if (left) { memcpy(tail, p, left); tlen = left; }
    }
    tail[tlen++] = 0x80u;
    if (tlen > 56) { memset(tail + tlen, 0, 64 - tlen); sha256_block(h, tail); tlen = 0; }
    memset(tail + tlen, 0, 56 - tlen);
    uint64_t bits = total * 8u;
    for (int i = 0; i < 8; ++i) tail[56 + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_block(h, tail);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; ++i) for (int j = 0; j < 8; ++j) out[i * 8 + j] = hex[(h[i] >> (28 - 4 * j)) & 0xfu];
    out[64] = 0; return 1;
}

static int ascii_eq_ci(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
    }
    return 1;
}
static int str_eq_ci(const char *a, const char *b) { size_t na = strlen(a); return na == strlen(b) && ascii_eq_ci(a, b, na); }
static int is_hex_chars(const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) { unsigned char c = (unsigned char)s[i]; if (!isxdigit(c)) return 0; }
    return 1;
}
static const char *public_storage_relative(const char *path) {
    if (!strncmp(path, "/storage/emulated/", 18)) {
        const char *u = path + 18, *slash = strchr(u, '/');
        if (!slash || slash == u || (size_t)(slash - u) > 10) return NULL;
        for (const char *c = u; c < slash; ++c) if (*c < '0' || *c > '9') return NULL;
        return slash[1] ? slash + 1 : NULL;
    }
    if (!strncmp(path, "/storage/self/primary/", 22)) return path[22] ? path + 22 : NULL;
    if (!strncmp(path, "/storage/", 9)) {
        const char *vol = path + 9, *slash = strchr(vol, '/');
        if (!slash || !slash[1]) return NULL;
        size_t len = (size_t)(slash - vol);
        if (len == 9 && vol[4] == '-' && is_hex_chars(vol, 4) && is_hex_chars(vol + 5, 4)) return slash + 1;
        if (len == 36 && vol[8] == '-' && vol[13] == '-' && vol[18] == '-' && vol[23] == '-' &&
            is_hex_chars(vol, 8) && is_hex_chars(vol + 9, 4) && is_hex_chars(vol + 14, 4) &&
            is_hex_chars(vol + 19, 4) && is_hex_chars(vol + 24, 12)) return slash + 1;
    }
    return NULL;
}
static int is_private_android_subtree(const char *rel) {
    if (strlen(rel) < 8 || !ascii_eq_ci(rel, "Android/", 8)) return 0;
    const char *sub = rel + 8;
    static const char *const blocked[] = {"data", "obb", "sandbox"};
    for (size_t i = 0; i < 3; ++i) {
        size_t len = strlen(blocked[i]);
        if (strlen(sub) >= len && ascii_eq_ci(sub, blocked[i], len) && (sub[len] == '/' || !sub[len])) return 1;
    }
    return 0;
}
static int is_dot_component(const char *name, size_t n) { return (n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.'); }
static int valid_leaf_name(const char *name) {
    size_t n = strlen(name);
    if (!n || n > NAME_MAX || is_dot_component(name, n)) return 0;
    for (size_t i = 0; i < n; ++i) if (name[i] == '/' || name[i] == '\r' || name[i] == '\n') return 0;
    return 1;
}
static int parent(const char *path, char leaf[NAME_MAX + 1]) {
    const char *rel = public_storage_relative(path);
    if (!rel || is_private_android_subtree(rel) || strlen(path) >= PATH_MAX) { errno = EINVAL; return -1; }
    int fd = open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
    for (const char *p = path + 1; fd >= 0;) {
        const char *slash = strchr(p, '/');
        size_t n = slash ? (size_t)(slash - p) : strlen(p);
        if (!n || n > NAME_MAX || is_dot_component(p, n)) { close(fd); errno = EINVAL; return -1; }
        memcpy(leaf, p, n); leaf[n] = 0;
        if (!slash) return fd;
        int next = openat(fd, leaf, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd); fd = next; p = slash + 1;
    }
    return -1;
}
static int regular(const struct stat *s) { return S_ISREG(s->st_mode); }
static int same(const struct stat *a, const struct stat *b) { return a->st_dev == b->st_dev && a->st_ino == b->st_ino; }
static int named(int dir, const char *leaf, const struct stat *openfile) {
    struct stat now;
    return fstatat(dir, leaf, &now, AT_SYMLINK_NOFOLLOW) == 0 && regular(&now) && same(&now, openfile);
}
static int has_ci_collision(int dir_fd, const char *name) {
    int list_fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (list_fd < 0) return -1;
    DIR *d = fdopendir(list_fd);
    if (!d) { close(list_fd); return -1; }
    int hit = 0;
    for (struct dirent *ent; (ent = readdir(d)) != 0;) if (str_eq_ci(ent->d_name, name)) { hit = 1; break; }
    closedir(d); return hit;
}
static int open_verified_stage(uid_t uid, int64_t newsize, const char *expected_hash) {
    errno = 0;
    int fd = open("upload", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st; char cur[65];
    errno = 0;
    if (fstat(fd, &st) < 0 || !regular(&st) || st.st_uid != uid || st.st_size != newsize ||
        !hash(fd, cur) || strcmp(cur, expected_hash) || lseek(fd, 0, SEEK_SET) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}
static int read_intent(const char *name, struct intent *j) {
    int fd = open(name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    struct stat s;
    int ok = fstat(fd, &s) == 0 && regular(&s) && s.st_uid == getuid() && s.st_size == sizeof(*j) &&
        exact(fd, j, sizeof(*j), 0) && j->magic == signature;
    close(fd); return ok ? 1 : -1;
}
static int clean_orphan_tmp(void) {
    struct stat st;
    if (lstat("intent.tmp", &st) < 0) return errno == ENOENT ? 1 : 0;
    return regular(&st) && st.st_uid == getuid() && unlink("intent.tmp") == 0;
}
static int write_intent(struct intent *j) {
    struct stat existing;
    if (lstat("intent", &existing) == 0 || errno != ENOENT || !clean_orphan_tmp()) return 0;
    int fd = open("intent.tmp", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    int ok = exact(fd, j, sizeof(*j), 1) && fsync(fd) == 0;
    if (close(fd) < 0) ok = 0;
    if (!ok || rename("intent.tmp", "intent") < 0) { unlink("intent.tmp"); return 0; }
    return sync_parent_dir(-1);
}
static int do_copy(int parent_fd, const struct stat *orig, int64_t newsize, const char *output_hash, const char *new_leaf) {
    if (!valid_leaf_name(new_leaf)) return 2;
    int input = open_verified_stage(getuid(), newsize, output_hash);
    if (input < 0) return fail("verified stage");
    int col = has_ci_collision(parent_fd, new_leaf);
    if (col < 0) { int e = errno; close(input); return fail_errno("scan parent", e); }
    if (col > 0) { close(input); return 46; }
    int dest = openat(parent_fd, new_leaf, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (dest < 0) { int e = errno; close(input); return e == EEXIST ? 46 : fail_errno("create copy", e); }
    struct stat created, after; char current[65];
    if (fstat(dest, &created) < 0) { int e = errno; close(dest); close(input); return fail_errno("stat created", e); }
    if (!copy_bytes(input, dest, newsize)) {
        int e = errno;
        if (named(parent_fd, new_leaf, &created)) unlinkat(parent_fd, new_leaf, 0);
        close(dest); close(input);
        return fail_errno("write copy", e);
    }
    close(input);
    const struct timespec times[2] = {{orig->st_atim.tv_sec, orig->st_atim.tv_nsec}, {orig->st_mtim.tv_sec, orig->st_mtim.tv_nsec}};
    (void)futimens(dest, times);
    errno = 0;
    if (fsync(dest) < 0 || fstat(dest, &after) < 0) {
        int e = errno;
        if (named(parent_fd, new_leaf, &created)) unlinkat(parent_fd, new_leaf, 0);
        close(dest);
        return fail_errno("verify copy", e);
    }
    errno = 0;
    if (after.st_size != newsize || !hash(dest, current) || strcmp(current, output_hash) || !named(parent_fd, new_leaf, &after)) {
        int e = errno;
        if (named(parent_fd, new_leaf, &created)) unlinkat(parent_fd, new_leaf, 0);
        close(dest);
        if (e) return fail_errno("verify copy", e);
        fputs("verify copy: content or identity mismatch\n", stderr);
        return 40;
    }
    close(dest); (void)sync_parent_dir(parent_fd);
    printf("COPIED %" PRIu64 ":%" PRIu64 "\n", (uint64_t)after.st_dev, (uint64_t)after.st_ino);
    return 0;
}
static int do_retire(int parent_fd, const char *old_leaf, int64_t oldsize, const char *old_hash,
                     const char *new_leaf, int64_t newsize, const char *new_hash, const char *new_id) {
    if (!valid_leaf_name(new_leaf) || str_eq_ci(old_leaf, new_leaf)) return 2;
    int nfd = openat(parent_fd, new_leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (nfd < 0) return is_perm_err(errno) ? 13 : 48;
    struct stat ns, os, gone; char nhash[65], ohash[65], nid[64];
    if (fstat(nfd, &ns) < 0 || !regular(&ns) || ns.st_size != newsize || !hash(nfd, nhash) ||
        strcmp(nhash, new_hash) || !named(parent_fd, new_leaf, &ns)) { close(nfd); return 48; }
    snprintf(nid, sizeof(nid), "%" PRIu64 ":%" PRIu64, (uint64_t)ns.st_dev, (uint64_t)ns.st_ino);
    if (new_id && new_id[0] && strcmp(new_id, "-") != 0 && new_id[0] != '~' && strcmp(nid, new_id)) { close(nfd); return 48; }
    int ofd = openat(parent_fd, old_leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (ofd < 0) {
        int e = errno;
        if (e == ENOENT && named(parent_fd, new_leaf, &ns)) { close(nfd); puts("RETIRED"); return 0; }
        close(nfd); return is_perm_err(e) ? 13 : 47;
    }
    int old_ok = fstat(ofd, &os) == 0 && regular(&os) && os.st_size == oldsize &&
                 hash(ofd, ohash) && !strcmp(ohash, old_hash) && named(parent_fd, old_leaf, &os);
    close(ofd);
    if (!old_ok) { close(nfd); return 47; }
    if (unlinkat(parent_fd, old_leaf, 0) < 0 && errno != ENOENT) { int e = errno; close(nfd); return is_perm_err(e) ? 13 : 42; }
    (void)sync_parent_dir(parent_fd);
    int retired = named(parent_fd, new_leaf, &ns) && fstatat(parent_fd, old_leaf, &gone, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT;
    close(nfd);
    if (!retired) return 47;
    puts("RETIRED"); return 0;
}
int main(int argc, char **argv) {
    (void)signal(SIGPIPE, SIG_IGN);
    const uid_t uid = getuid();
    if ((argc < 7 || argc > 9) || (uid != 2000 && uid != 0)) return 2;
    const int is_copy = !strcmp(argv[1], "copy"), is_retire = !strcmp(argv[1], "retire");
    const int mutate = !strcmp(argv[1], "write"), cleaning = !strcmp(argv[1], "clean");
    if (!is_copy && !is_retire && !mutate && !cleaning && strcmp(argv[1], "inspect")) return 2;
    if (!hex64(argv[3]) || !hex64(argv[5]) || (!is_copy && !is_retire && argc == 8 && !hex64(argv[7]))) return 2;
    if ((is_copy && argc != 8) || (is_retire && argc != 9) || (!is_copy && !is_retire && argc == 9)) return 2;
    int64_t oldsize = bytes(argv[4]), newsize = bytes(argv[6]);
    if ((is_copy || is_retire) ? (oldsize <= 0 || newsize <= 0) : (oldsize <= newsize || newsize <= 0 || !strcmp(argv[3], argv[5]))) return 2;
    struct stat dir;
    if (stat(".", &dir) < 0 || !S_ISDIR(dir.st_mode) || dir.st_uid != uid || (dir.st_mode & 0022) != 0) return 3;
    int lock = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0) return fail("task lock");
    if (!clean_orphan_tmp()) return fail("clean orphan intent");
    errno = 0;
    char leaf[NAME_MAX + 1]; int p = parent(argv[2], leaf);
    if (p < 0) return fail("source parent");
    if (is_retire) return do_retire(p, leaf, oldsize, argv[3], argv[7], newsize, argv[5], argv[8]);
    errno = 0;
    int target = openat(p, leaf, (mutate ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (target < 0) {
        if (is_perm_err(errno)) return 13;
        return fail("source check");
    }
    struct stat s, after; char present[65], current[65];
    errno = 0;
    if (fstat(target, &s) < 0 || !regular(&s) || !hash(target, present) ||
        fstat(target, &after) < 0 || !named(p, leaf, &s) || s.st_size != after.st_size ||
        s.st_mtim.tv_sec != after.st_mtim.tv_sec || s.st_mtim.tv_nsec != after.st_mtim.tv_nsec) return fail("source check");
    if (is_copy) return (s.st_size != oldsize || strcmp(present, argv[3])) ? 47 : do_copy(p, &s, newsize, argv[5], argv[7]);
    struct intent j = {0}; int have = read_intent("intent", &j);
    if (have < 0 || (have && (j.full != oldsize || j.shorter != newsize || j.original[64] || j.output[64] ||
        !hex64(j.original) || !hex64(j.output) || strcmp(j.original, argv[3]) || strcmp(j.output, argv[5])))) return 4;
    int orig = s.st_size == oldsize && !strcmp(present, argv[3]), newfile = s.st_size == newsize && !strcmp(present, argv[5]);
    if (cleaning) { if (!newfile || (have && unlink("intent") < 0)) return 5; puts("CLEAN"); return 0; }
    if (!mutate) {
        if (orig) puts("OLD");
        else if (newfile && have) printf("NEW %s\n", present);
        else if (have && s.st_size == oldsize) printf("PARTIAL %s\n", present);
        else puts("CHANGED");
        return 0;
    }
    if (newfile && have) {
        const struct timespec times[2] = {{j.atime, j.anano}, {j.mtime, j.mnano}};
        errno = 0;
        if (!named(p, leaf, &s)) return fail_post_commit("finish existing output");
        (void)futimens(target, times);
        errno = 0;
        if (fsync(target) < 0) return fail_post_commit("finish existing output");
        puts("DONE"); return 0;
    }
    if (!orig && (!have || argc != 8 || strcmp(present, argv[7]) || s.st_size != oldsize)) return 6;
    int input = open_verified_stage(uid, newsize, argv[5]);
    if (input < 0) return fail("verified stage");
    if (!have) {
        j.magic = signature; j.device = (uint64_t)s.st_dev; j.inode = (uint64_t)s.st_ino;
        j.full = oldsize; j.shorter = newsize;
        j.atime = s.st_atim.tv_sec; j.anano = s.st_atim.tv_nsec; j.mtime = s.st_mtim.tv_sec; j.mnano = s.st_mtim.tv_nsec;
        memcpy(j.original, argv[3], 65); memcpy(j.output, argv[5], 65);
        if (!write_intent(&j)) return fail("write intent");
    }
    if (!named(p, leaf, &s) || lseek(target, 0, SEEK_SET) < 0) return 7;
    errno = 0;
    if (!copy_bytes(input, target, newsize)) return fail_post_commit("copy on-device");
    if (!named(p, leaf, &s)) { fputs("truncate after full copy: target identity changed\n", stderr); return 40; }
    errno = 0;
    if (fsync(target) < 0 || ftruncate(target, newsize) < 0) return fail_post_commit("truncate after full copy");
    const struct timespec times[2] = {{j.atime, j.anano}, {j.mtime, j.mnano}};
    (void)futimens(target, times);
    errno = 0;
    if (fsync(target) < 0 || fstat(target, &after) < 0) return fail_post_commit("final readback");
    if (after.st_size != newsize || !hash(target, current) || strcmp(current, argv[5]) || !named(p, leaf, &s)) {
        fputs("final readback: content or identity mismatch\n", stderr);
        return 40;
    }
    puts("DONE"); return 0;
}
