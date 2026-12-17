#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

/* Tier-2 Filesystem Path Sandbox (Linux 4.9 - 5.12 fallback when Landlock LSM
 * is unavailable, plus defense-in-depth alongside Landlock on Linux >= 5.13).
 *
 * Blocks Android app access to sensitive Sailfish OS user directories
 * (~/.ssh, ~/.gnupg, ~/.local/share/system, ~/.config/jolla, ~/.mozilla)
 * and other Android applications' private data directories.
 * Exempts org.saildroid.manager and supports SAILDROID_DISABLE_PATH_SANDBOX=1. */

static pthread_mutex_t g_sandbox_lock = PTHREAD_MUTEX_INITIALIZER;

#define SD_SANDBOX_ALLOW 1
#define SD_SANDBOX_DENY_EACCES 0
#define SD_SANDBOX_DENY_ENOENT (-1)
#define SD_SANDBOX_MAX_SENSITIVE 24

static inline int sd_sandbox_deny_errno(int verdict) {
    return (verdict == SD_SANDBOX_DENY_ENOENT) ? ENOENT : EACCES;
}

static inline int sd_mode_is_privileged_binary(const struct stat *sb) {
    return S_ISREG(sb->st_mode) &&
           ((sb->st_mode & S_ISUID) != 0 ||
            ((sb->st_mode & S_ISGID) != 0 && (sb->st_mode & 0111) != 0));
}

typedef struct {
    int enabled;
    char package[256];
    size_t package_len;
    char sensitive[SD_SANDBOX_MAX_SENSITIVE][PATH_MAX];
    size_t sensitive_len[SD_SANDBOX_MAX_SENSITIVE];
    size_t sensitive_count;
    char apps_roots[3][PATH_MAX];
    size_t apps_root_len[3];
    size_t apps_root_count;
    char xdg_sessions[2][PATH_MAX];
    size_t xdg_sessions_len[2];
    size_t xdg_sessions_count;
    char xdg_roots[2][PATH_MAX];
    size_t xdg_roots_len[2];
    size_t xdg_roots_count;
    char android_roots[2][PATH_MAX];
    size_t android_root_len[2];
    size_t android_root_count;
} SdSandboxState;

static _Atomic(const SdSandboxState *) g_sandbox_state = NULL;
static _Atomic(bool (*)(char **)) g_font_override_fn = NULL;

/* Lock-free 2-way set-associative seqlock parent-directory realpath() cache.
 * 256 sets x 2 ways = 512 slots covers apps with 256+ hash subdirectories
 * (e.g. AssetBundle 00..ff trees) without conflict thrashing, eliminating
 * 10-24 repeated lstat() walks per open/stat/access while keeping full leaf
 * lstat() + symlink realpath() checking and instant invalidation on any
 * directory or symlink mutation (symlink/rmdir/dir-or-symlink unlink/rename). */
#define SD_DIR_CACHE_SETS 256U
#define SD_DIR_CACHE_WAYS 2U
#define SD_DIR_CACHE_PATH_MAX 512U

typedef struct {
    _Atomic uint32_t seq; /* odd while writer updates, even when stable */
    uint32_t gen;
    uint64_t hash;
    uint16_t raw_len;
    uint16_t res_len;
    uint8_t same_as_raw;
    char raw[SD_DIR_CACHE_PATH_MAX];
    char resolved[SD_DIR_CACHE_PATH_MAX];
} SdDirCacheSlot;

static SdDirCacheSlot g_dir_cache[SD_DIR_CACHE_SETS][SD_DIR_CACHE_WAYS];
static _Atomic uint8_t g_dir_cache_victim[SD_DIR_CACHE_SETS];
static _Atomic uint32_t g_dir_cache_gen = 1;

static inline void sd_dir_cache_invalidate(void) {
    __atomic_fetch_add(&g_dir_cache_gen, 1U, __ATOMIC_RELEASE);
}

static inline uint64_t sd_hash_bytes(const char *s, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int sd_dir_cache_lookup(const char *dir, size_t dir_len,
                               char *resolved_out, size_t *res_len_out,
                               int *same_out) {
    if (dir_len == 0 || dir_len >= SD_DIR_CACHE_PATH_MAX) return 0;
    uint32_t gen = __atomic_load_n(&g_dir_cache_gen, __ATOMIC_ACQUIRE);
    uint64_t h = sd_hash_bytes(dir, dir_len);
    size_t set_idx = (size_t)(h & (SD_DIR_CACHE_SETS - 1U));
    for (size_t way = 0; way < SD_DIR_CACHE_WAYS; ++way) {
        SdDirCacheSlot *slot = &g_dir_cache[set_idx][way];
        for (int tries = 0; tries < 2; ++tries) {
            uint32_t s1 = __atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE);
            if (s1 & 1U) continue;
            if (slot->gen != gen || slot->hash != h || slot->raw_len != (uint16_t)dir_len) {
                break;
            }
            uint16_t rlen = slot->res_len;
            if (rlen == 0 || rlen >= SD_DIR_CACHE_PATH_MAX) break;
            if (memcmp(slot->raw, dir, dir_len) != 0) break;
            uint8_t same = slot->same_as_raw;
            if (!same) {
                memcpy(resolved_out, slot->resolved, rlen);
                resolved_out[rlen] = '\0';
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            uint32_t s2 = __atomic_load_n(&slot->seq, __ATOMIC_RELAXED);
            if (s1 == s2) {
                *res_len_out = rlen;
                *same_out = (int)same;
                return 1;
            }
        }
    }
    return 0;
}

static void sd_dir_cache_store(const char *dir, size_t dir_len,
                               const char *resolved, size_t res_len) {
    if (dir_len == 0 || dir_len >= SD_DIR_CACHE_PATH_MAX ||
        res_len == 0 || res_len >= SD_DIR_CACHE_PATH_MAX) {
        return;
    }
    uint32_t gen = __atomic_load_n(&g_dir_cache_gen, __ATOMIC_ACQUIRE);
    uint64_t h = sd_hash_bytes(dir, dir_len);
    size_t set_idx = (size_t)(h & (SD_DIR_CACHE_SETS - 1U));

    /* Prefer an existing matching way, or an empty/stale way; otherwise alternate ways. */
    size_t pick = SD_DIR_CACHE_WAYS;
    for (size_t way = 0; way < SD_DIR_CACHE_WAYS; ++way) {
        SdDirCacheSlot *cand = &g_dir_cache[set_idx][way];
        uint32_t s = __atomic_load_n(&cand->seq, __ATOMIC_RELAXED);
        if (s & 1U) continue;
        if (cand->gen != gen || cand->raw_len == 0 ||
            (cand->hash == h && cand->raw_len == (uint16_t)dir_len)) {
            pick = way;
            break;
        }
    }
    if (pick >= SD_DIR_CACHE_WAYS) {
        pick = (size_t)(__atomic_fetch_add(&g_dir_cache_victim[set_idx], 1U, __ATOMIC_RELAXED) &
                        (SD_DIR_CACHE_WAYS - 1U));
    }

    SdDirCacheSlot *slot = &g_dir_cache[set_idx][pick];
    uint32_t s = __atomic_load_n(&slot->seq, __ATOMIC_RELAXED);
    if (s & 1U) return; /* writer active: skip without blocking */
    if (!__atomic_compare_exchange_n(&slot->seq, &s, s + 1U, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    slot->gen = gen;
    slot->hash = h;
    slot->raw_len = (uint16_t)dir_len;
    slot->res_len = (uint16_t)res_len;
    slot->same_as_raw = (dir_len == res_len && memcmp(dir, resolved, dir_len) == 0) ? 1U : 0U;
    memcpy(slot->raw, dir, dir_len);
    slot->raw[dir_len] = '\0';
    if (!slot->same_as_raw) {
        memcpy(slot->resolved, resolved, res_len);
        slot->resolved[res_len] = '\0';
    }
    __atomic_store_n(&slot->seq, s + 2U, __ATOMIC_RELEASE);
}

void sd_path_sandbox_set_font_override(bool (*fn)(char **)) {
    __atomic_store_n(&g_font_override_fn, fn, __ATOMIC_RELEASE);
}

static void strip_trailing_slashes(char *buf) {
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') {
        buf[--n] = '\0';
    }
}

static void resolve_real_copy(const char *src, char *dst, size_t cap) {
    dst[0] = '\0';
    if (!src || src[0] != '/') return;
    char tmp[PATH_MAX];
    if (realpath(src, tmp) != NULL) {
        snprintf(dst, cap, "%s", tmp);
        strip_trailing_slashes(dst);
    }
}

static void derive_apps_root(const char *data_dir, const char *pkg, char *out, size_t cap) {
    out[0] = '\0';
    if (!data_dir || data_dir[0] != '/' || !pkg || !pkg[0]) {
        snprintf(out, cap, "/home/art/apps");
        return;
    }
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s", data_dir);
    strip_trailing_slashes(copy);
    /* Expected layout: <apps_root>/<pkg>/data */
    char *last = strrchr(copy, '/');
    if (last && last != copy) {
        *last = '\0';
        char *pkg_slash = strrchr(copy, '/');
        if (pkg_slash && strcmp(pkg_slash + 1, pkg) == 0 && pkg_slash != copy) {
            *pkg_slash = '\0';
            snprintf(out, cap, "%s", copy);
            return;
        }
    }
    snprintf(out, cap, "/home/art/apps");
}

static void add_unique_prefix(char arr[][PATH_MAX], size_t lens[], size_t *count,
                              size_t max_count, const char *val) {
    if (!val || val[0] != '/' || *count >= max_count) return;
    size_t len = strlen(val);
    if (len == 0 || len >= PATH_MAX) return;
    for (size_t i = 0; i < *count; ++i) {
        if (lens[i] == len && memcmp(arr[i], val, len) == 0) return;
    }
    memcpy(arr[*count], val, len + 1);
    lens[*count] = len;
    (*count)++;
}

static SdSandboxState *build_sandbox_state(const char *package_name, const char *app_data_dir) {
    SdSandboxState *st = (SdSandboxState *)calloc(1, sizeof(SdSandboxState));
    if (!st) return NULL;
    const char *disabled = getenv("SAILDROID_DISABLE_PATH_SANDBOX");
    if ((disabled && disabled[0] == '1') || !package_name || !package_name[0] ||
        strcmp(package_name, "org.saildroid.manager") == 0) {
        st->enabled = 0;
        return st;
    }

    st->enabled = 1;
    snprintf(st->package, sizeof(st->package), "%s", package_name);
    st->package_len = strlen(st->package);

    char apps_root[PATH_MAX], apps_root_real[PATH_MAX];
    char home[PATH_MAX], home_real[PATH_MAX];
    char xdg[PATH_MAX], xdg_real[PATH_MAX];
    apps_root[0] = apps_root_real[0] = home[0] = home_real[0] = xdg[0] = xdg_real[0] = '\0';

    derive_apps_root(app_data_dir, package_name, apps_root, sizeof(apps_root));
    resolve_real_copy(apps_root, apps_root_real, sizeof(apps_root_real));

    const char *home_env = getenv("HOME");
    if (home_env && home_env[0] == '/') {
        snprintf(home, sizeof(home), "%s", home_env);
        strip_trailing_slashes(home);
        resolve_real_copy(home, home_real, sizeof(home_real));
    }

    const char *xdg_env = getenv("XDG_RUNTIME_DIR");
    if (xdg_env && xdg_env[0] == '/') {
        snprintf(xdg, sizeof(xdg), "%s", xdg_env);
        strip_trailing_slashes(xdg);
        resolve_real_copy(xdg, xdg_real, sizeof(xdg_real));
    }

    static const char *const kSensitiveSubs[] = {
        "/.ssh",
        "/.gnupg",
        "/.local/share/system",
        "/.local/share/commhistory",
        "/.config/jolla",
        "/.mozilla",
    };
    const char *homes[3] = {home, home_real, "/home/defaultuser"};
    for (int h = 0; h < 3; ++h) {
        if (!homes[h] || homes[h][0] != '/') continue;
        for (size_t i = 0; i < sizeof(kSensitiveSubs) / sizeof(kSensitiveSubs[0]); ++i) {
            char blocked[PATH_MAX];
            int n = snprintf(blocked, sizeof(blocked), "%s%s", homes[h], kSensitiveSubs[i]);
            if (n > 0 && (size_t)n < sizeof(blocked)) {
                add_unique_prefix(st->sensitive, st->sensitive_len, &st->sensitive_count,
                                  SD_SANDBOX_MAX_SENSITIVE, blocked);
            }
        }
    }

    const char *android_root_env = getenv("ANDROID_ROOT");
    if (android_root_env && android_root_env[0] == '/') {
        char aroot[PATH_MAX], aroot_real[PATH_MAX];
        snprintf(aroot, sizeof(aroot), "%s", android_root_env);
        strip_trailing_slashes(aroot);
        resolve_real_copy(aroot, aroot_real, sizeof(aroot_real));
        add_unique_prefix(st->android_roots, st->android_root_len, &st->android_root_count, 2, aroot);
        add_unique_prefix(st->android_roots, st->android_root_len, &st->android_root_count, 2, aroot_real);
    }

    add_unique_prefix(st->apps_roots, st->apps_root_len, &st->apps_root_count, 3, apps_root);
    add_unique_prefix(st->apps_roots, st->apps_root_len, &st->apps_root_count, 3, apps_root_real);
    add_unique_prefix(st->apps_roots, st->apps_root_len, &st->apps_root_count, 3, "/home/art/apps");

    const char *xdgs[2] = {xdg, xdg_real};
    for (int x = 0; x < 2; ++x) {
        if (!xdgs[x] || xdgs[x][0] != '/') continue;
        char sess[PATH_MAX], rt_root[PATH_MAX];
        int n = snprintf(sess, sizeof(sess), "%s/saildroid/sessions", xdgs[x]);
        if (n > 0 && (size_t)n < sizeof(sess)) {
            add_unique_prefix(st->xdg_sessions, st->xdg_sessions_len, &st->xdg_sessions_count, 2, sess);
        }
        n = snprintf(rt_root, sizeof(rt_root), "%s/saildroid", xdgs[x]);
        if (n > 0 && (size_t)n < sizeof(rt_root)) {
            add_unique_prefix(st->xdg_roots, st->xdg_roots_len, &st->xdg_roots_count, 2, rt_root);
        }
    }
    return st;
}

static const SdSandboxState *get_sandbox_state(void) {
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(st != NULL, 1)) return st;

    pthread_mutex_lock(&g_sandbox_lock);
    st = __atomic_load_n(&g_sandbox_state, __ATOMIC_RELAXED);
    if (!st) {
        const char *pkg = getenv("SAILDROID_SANDBOX_PACKAGE");
        if (!pkg || !pkg[0]) pkg = getenv("SAILDROID_PACKAGE");
        const char *data_dir = getenv("SAILDROID_SANDBOX_DATA");
        if (!data_dir || !data_dir[0]) data_dir = getenv("SAILDROID_DATA_DIR");
        st = build_sandbox_state(pkg, data_dir);
        if (st) __atomic_store_n(&g_sandbox_state, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_sandbox_lock);
    return st;
}

void sd_path_sandbox_configure(const char *package_name, const char *app_data_dir) {
    pthread_mutex_lock(&g_sandbox_lock);
    SdSandboxState *st = build_sandbox_state(package_name, app_data_dir);
    if (st) {
        /* Intentionally retain any superseded state to keep lock-free readers UAF-free
         * across rare reconfigurations (at most once or twice per process lifetime). */
        __atomic_store_n(&g_sandbox_state, st, __ATOMIC_RELEASE);
    }
    sd_dir_cache_invalidate();
    pthread_mutex_unlock(&g_sandbox_lock);
}

static inline int path_is_prefix_len(const char *path, size_t path_len,
                                     const char *prefix, size_t plen) {
    if (path_len < plen) return 0;
    if (memcmp(path, prefix, plen) != 0) return 0;
    return path_len == plen || path[plen] == '/';
}

/* Check whether an absolute path is already lexically canonical (no //, /./, /../,
 * or trailing slash). Returns its length if clean, or 0 if full normalization is needed. */
static inline size_t fast_canonical_len(const char *input) {
    if (!input || input[0] != '/') return 0;
    size_t i = 0;
    while (input[i] != '\0') {
        if (input[i] == '/') {
            char next = input[i + 1];
            if (next == '/') return 0;
            if (next == '\0') return (i == 0) ? 1 : 0; /* trailing slash except "/" */
            if (next == '.') {
                char n2 = input[i + 2];
                if (n2 == '\0' || n2 == '/') return 0; /* /./ or trailing /. */
                if (n2 == '.' && (input[i + 3] == '\0' || input[i + 3] == '/')) return 0; /* /../ */
            }
        }
        ++i;
    }
    return (i < PATH_MAX) ? i : 0;
}

/* Lexically collapse //, /./, and /../ into a canonical absolute path.
 * Stack-only and async-signal-safe (no malloc, no stdio/snprintf). Fail-closed on overflow. */
static size_t normalize_lexical(const char *input, char *out, size_t cap) {
    if (!input || !input[0] || cap < 2) return 0;
    char combined[PATH_MAX * 2];
    size_t in_len = strlen(input);
    if (input[0] == '/') {
        if (in_len >= sizeof(combined)) return 0;
        memcpy(combined, input, in_len + 1);
    } else {
        char cwd[PATH_MAX];
        long cwd_n = syscall(SYS_getcwd, cwd, sizeof(cwd));
        if (cwd_n <= 1 || (size_t)cwd_n >= sizeof(cwd) || cwd[0] != '/') return 0;
        size_t cwd_len = (size_t)(cwd_n - 1);
        if (cwd_len + 1 + in_len >= sizeof(combined)) return 0;
        memcpy(combined, cwd, cwd_len);
        combined[cwd_len] = '/';
        memcpy(combined + cwd_len + 1, input, in_len + 1);
    }

    const char *parts[256];
    size_t lens[256];
    size_t depth = 0;
    const char *p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (depth > 0) depth--;
            continue;
        }
        if (depth >= 256) return 0;
        parts[depth] = start;
        lens[depth] = len;
        depth++;
    }

    if (depth == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 1;
    }
    size_t pos = 0;
    for (size_t i = 0; i < depth; ++i) {
        if (pos + 1 + lens[i] + 1 >= cap) return 0;
        out[pos++] = '/';
        memcpy(out + pos, parts[i], lens[i]);
        pos += lens[i];
    }
    out[pos] = '\0';
    return pos;
}

static int sd_is_privileged_bootstrap_helper(const SdSandboxState *st,
                                             const char *norm, size_t norm_len) {
    static const char kSuffix[] = "/libexec/saildroid-app";
    const size_t slen = sizeof(kSuffix) - 1;
    if (norm_len <= slen || memcmp(norm + norm_len - slen, kSuffix, slen) != 0) {
        return 0;
    }
    if (path_is_prefix_len(norm, norm_len, "/opt/saildroid", 14) ||
        path_is_prefix_len(norm, norm_len, "/home/art", 9)) {
        return 1;
    }
    for (size_t i = 0; i < st->android_root_count; ++i) {
        if (path_is_prefix_len(norm, norm_len, st->android_roots[i], st->android_root_len[i])) {
            return 1;
        }
    }
    return 0;
}

/* Returns 0 if allowed, EACCES if denied, or ENOENT if hidden privileged helper. */
static int check_blocked_normalized(const SdSandboxState *st, const char *norm,
                                    size_t norm_len, int is_write) {
    if (sd_is_privileged_bootstrap_helper(st, norm, norm_len)) {
        return ENOENT;
    }
    for (size_t i = 0; i < st->sensitive_count; ++i) {
        if (path_is_prefix_len(norm, norm_len, st->sensitive[i], st->sensitive_len[i])) {
            return EACCES;
        }
    }

    /* Block foreign Android app private data directories:
     * <apps_root>/<other_pkg>/data or <apps_root>/<other_pkg>/device-protected. */
    for (size_t r = 0; r < st->apps_root_count; ++r) {
        size_t rlen = st->apps_root_len[r];
        if (norm_len > rlen + 1 && norm[rlen] == '/' &&
            memcmp(norm, st->apps_roots[r], rlen) == 0) {
            const char *rest = norm + rlen + 1;
            const char *slash = strchr(rest, '/');
            if (slash) {
                size_t other_len = (size_t)(slash - rest);
                if (other_len > 0 &&
                    (other_len != st->package_len || memcmp(rest, st->package, other_len) != 0)) {
                    const char *sub = slash + 1;
                    size_t sub_len = norm_len - (size_t)(sub - norm);
                    if (path_is_prefix_len(sub, sub_len, "data", 4) ||
                        path_is_prefix_len(sub, sub_len, "device-protected", 16)) {
                        return EACCES;
                    }
                }
            }
        }
    }

    if (is_write) {
        /* Block untrusted writes to shared intent registry (P0-3). */
        if (path_is_prefix_len(norm, norm_len, "/home/art/data/shared-registry", 30)) return EACCES;
        /* Block untrusted writes to manager-owned session registry (P0-1). */
        for (size_t x = 0; x < st->xdg_sessions_count; ++x) {
            if (path_is_prefix_len(norm, norm_len, st->xdg_sessions[x], st->xdg_sessions_len[x])) {
                return EACCES;
            }
        }
        /* Also block writing session json directly at root of $XDG_RUNTIME_DIR/saildroid */
        for (size_t x = 0; x < st->xdg_roots_count; ++x) {
            size_t rlen = st->xdg_roots_len[x];
            if (norm_len > rlen + 1 && norm[rlen] == '/' &&
                memcmp(norm, st->xdg_roots[x], rlen) == 0) {
                if (strchr(norm + rlen + 1, '/') == NULL) {
                    return EACCES;
                }
            }
        }
    }
    return 0;
}

static inline int sd_blocked_to_verdict(int blocked_errno) {
    return (blocked_errno == ENOENT) ? SD_SANDBOX_DENY_ENOENT : SD_SANDBOX_DENY_EACCES;
}

static int sd_path_sandbox_allowed_ex(const char *path, int is_write,
                                      int *leaf_may_affect_dirs_out) {
    if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 1;
    if (!path || !path[0]) return 1;

    const SdSandboxState *st = get_sandbox_state();
    if (!st || !st->enabled) return 1;

    if (strcmp(path, "/dev/ashmem") == 0 || strcmp(path, "/dev/binder") == 0) {
        if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 0;
        return 1;
    }

    char norm_buf[PATH_MAX];
    const char *norm = path;
    size_t norm_len = fast_canonical_len(path);
    if (__builtin_expect(norm_len == 0, 0)) {
        norm_len = normalize_lexical(path, norm_buf, sizeof(norm_buf));
        if (norm_len == 0) {
            /* Fail-closed on un-normalizable or overly long paths. */
            return 0;
        }
        norm = norm_buf;
    }

    int blocked = check_blocked_normalized(st, norm, norm_len, is_write);
    if (__builtin_expect(blocked != 0, 0)) {
        return sd_blocked_to_verdict(blocked);
    }

    /* Fast path: verify parent directory via seqlock realpath() cache, then
     * check only the leaf with a single lstat(). Only invoke full realpath()
     * when the leaf is a symlink or parent cannot be cached/resolved. */
    const char *slash = (const char *)memrchr(norm, '/', norm_len);
    if (slash && slash > norm) {
        size_t parent_len = (size_t)(slash - norm);
        const char *leaf = slash + 1;
        size_t leaf_len = norm_len - parent_len - 1;
        char res_parent[SD_DIR_CACHE_PATH_MAX];
        size_t res_parent_len = 0;
        int same_as_raw = 0;
        int have_parent = sd_dir_cache_lookup(norm, parent_len, res_parent,
                                              &res_parent_len, &same_as_raw);
        if (!have_parent && parent_len < SD_DIR_CACHE_PATH_MAX) {
            char parent_buf[SD_DIR_CACHE_PATH_MAX];
            memcpy(parent_buf, norm, parent_len);
            parent_buf[parent_len] = '\0';
            char rp_tmp[PATH_MAX];
            if (realpath(parent_buf, rp_tmp) != NULL) {
                size_t rp_len = strlen(rp_tmp);
                if (rp_len < SD_DIR_CACHE_PATH_MAX) {
                    sd_dir_cache_store(parent_buf, parent_len, rp_tmp, rp_len);
                    same_as_raw = (rp_len == parent_len && memcmp(parent_buf, rp_tmp, parent_len) == 0);
                    if (!same_as_raw) {
                        memcpy(res_parent, rp_tmp, rp_len + 1);
                    }
                    res_parent_len = rp_len;
                    have_parent = 1;
                }
            }
        }
        if (have_parent) {
            if (!same_as_raw) {
                char full[PATH_MAX];
                if (res_parent_len + 1 + leaf_len >= sizeof(full)) return 0;
                memcpy(full, res_parent, res_parent_len);
                full[res_parent_len] = '/';
                memcpy(full + res_parent_len + 1, leaf, leaf_len + 1);
                int pblocked = check_blocked_normalized(st, full, res_parent_len + 1 + leaf_len, is_write);
                if (pblocked != 0) {
                    return sd_blocked_to_verdict(pblocked);
                }
            }
            struct stat lsb;
            int lrc = lstat(norm, &lsb);
            if (lrc != 0) {
                if (leaf_may_affect_dirs_out && errno == ENOENT) {
                    *leaf_may_affect_dirs_out = 0;
                }
                return SD_SANDBOX_ALLOW;
            }
            if (!S_ISLNK(lsb.st_mode)) {
                if (leaf_may_affect_dirs_out && S_ISREG(lsb.st_mode)) {
                    *leaf_may_affect_dirs_out = 0;
                }
                if (sd_mode_is_privileged_binary(&lsb)) {
                    return SD_SANDBOX_DENY_ENOENT;
                }
                return SD_SANDBOX_ALLOW;
            }
            /* Leaf is a symlink: resolve its final target and check. */
            char resolved[PATH_MAX];
            if (realpath(norm, resolved) != NULL) {
                int rblocked = check_blocked_normalized(st, resolved, strlen(resolved), is_write);
                if (rblocked != 0) {
                    return sd_blocked_to_verdict(rblocked);
                }
                struct stat rsb;
                if (stat(resolved, &rsb) == 0 && sd_mode_is_privileged_binary(&rsb)) {
                    return SD_SANDBOX_DENY_ENOENT;
                }
            }
            return SD_SANDBOX_ALLOW;
        }
    }

    /* Fallback for "/", very long paths, or deep non-existent parents. */
    char resolved[PATH_MAX];
    if (realpath(path, resolved) != NULL) {
        int rblocked = check_blocked_normalized(st, resolved, strlen(resolved), is_write);
        if (rblocked != 0) {
            return sd_blocked_to_verdict(rblocked);
        }
        struct stat rsb;
        if (stat(resolved, &rsb) == 0 && sd_mode_is_privileged_binary(&rsb)) {
            return SD_SANDBOX_DENY_ENOENT;
        }
    } else if (norm[0] == '/' && slash && slash > norm) {
        char parent[PATH_MAX];
        size_t parent_len = (size_t)(slash - norm);
        if (parent_len < sizeof(parent)) {
            memcpy(parent, norm, parent_len);
            parent[parent_len] = '\0';
            if (realpath(parent, resolved) != NULL) {
                char full[PATH_MAX];
                int n = snprintf(full, sizeof(full), "%s/%s", resolved, slash + 1);
                if (n <= 0 || (size_t)n >= sizeof(full)) return SD_SANDBOX_DENY_EACCES;
                int pblocked = check_blocked_normalized(st, full, (size_t)n, is_write);
                if (pblocked != 0) {
                    return sd_blocked_to_verdict(pblocked);
                }
            }
        }
    }
    return SD_SANDBOX_ALLOW;
}

static inline int sd_path_sandbox_allowed_impl(const char *path, int is_write) {
    return sd_path_sandbox_allowed_ex(path, is_write, NULL);
}

int sd_path_sandbox_check(const char *path, int is_write) {
    return sd_path_sandbox_allowed_ex(path, is_write ? 1 : 0, NULL);
}

int sd_path_sandbox_allowed(const char *path) {
    return sd_path_sandbox_allowed_ex(path, 0, NULL) > 0 ? 1 : 0;
}

int sd_path_sandbox_allowed_write(const char *path) {
    return sd_path_sandbox_allowed_ex(path, 1, NULL) > 0 ? 1 : 0;
}

/* Strictly async-signal-safe and vfork-safe execve check: uses only stack
 * buffers, an atomic load of the configured state, and POSIX async-signal-safe
 * syscalls (no malloc, no pthread_mutex_lock, no realpath, no snprintf).
 * Returns 0 if allowed, or -EACCES / -ENOENT if denied. */
int sd_path_sandbox_exec_allowed(const char *path) {
    if (!path || !path[0]) return 0;
    const SdSandboxState *st = __atomic_load_n(&g_sandbox_state, __ATOMIC_ACQUIRE);
    if (!st || !st->enabled) return 0;

    char norm[PATH_MAX];
    size_t norm_len = normalize_lexical(path, norm, sizeof(norm));
    if (norm_len == 0) return -EACCES;

    int blocked = check_blocked_normalized(st, norm, norm_len, 0);
    if (blocked != 0) return -blocked;

    const char *check_path = norm;
    char realbuf[PATH_MAX];
    struct stat sb;
    int have_stat = 0;

#ifdef O_PATH
    int pfd = (int)syscall(SYS_openat, AT_FDCWD, norm, O_PATH | O_CLOEXEC, 0);
    if (pfd >= 0) {
        char fdlink[64];
        static const char kPrefix[] = "/proc/self/fd/";
        memcpy(fdlink, kPrefix, sizeof(kPrefix) - 1);
        char digits[24];
        size_t dlen = 0;
        unsigned int v = (unsigned int)pfd;
        do {
            digits[dlen++] = (char)('0' + (v % 10U));
            v /= 10U;
        } while (v > 0 && dlen < sizeof(digits));
        size_t pos = sizeof(kPrefix) - 1;
        while (dlen > 0) fdlink[pos++] = digits[--dlen];
        fdlink[pos] = '\0';

        ssize_t rlen = readlink(fdlink, realbuf, sizeof(realbuf) - 1);
        if (fstat(pfd, &sb) == 0) {
            have_stat = 1;
        }
        (void)close(pfd);

        if (rlen > 0 && (size_t)rlen < sizeof(realbuf)) {
            realbuf[rlen] = '\0';
            blocked = check_blocked_normalized(st, realbuf, (size_t)rlen, 0);
            if (blocked != 0) return -blocked;
            check_path = realbuf;
        }
    }
#endif
    if (!have_stat && stat(check_path, &sb) == 0) {
        have_stat = 1;
    }
    if (have_stat && sd_mode_is_privileged_binary(&sb)) {
        return -ENOENT;
    }
#ifdef SYS_getxattr
    if (have_stat && S_ISREG(sb.st_mode)) {
        if (syscall(SYS_getxattr, check_path, "security.capability", NULL, 0) > 0) {
            return -ENOENT;
        }
    }
#endif
    return 0;
}

static int flags_imply_write(int flags) {
    int acc = flags & O_ACCMODE;
    if (acc == O_WRONLY || acc == O_RDWR) return 1;
    if (flags & (O_CREAT | O_TRUNC | O_APPEND)) return 1;
    return 0;
}

static int fopen_mode_implies_write(const char *mode) {
    if (!mode) return 0;
    for (const char *p = mode; *p; ++p) {
        if (*p == 'w' || *p == 'a' || *p == '+') return 1;
    }
    return 0;
}

static int sd_openat_check_ex(int dirfd, const char *pathname, int is_write,
                              int *leaf_may_affect_dirs_out) {
    if (leaf_may_affect_dirs_out) *leaf_may_affect_dirs_out = 1;
    if (!pathname || !pathname[0]) return 1;
    if (pathname[0] == '/' || dirfd == AT_FDCWD) {
        return sd_path_sandbox_allowed_ex(pathname, is_write, leaf_may_affect_dirs_out);
    }
    char fdlink[64];
    char dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n <= 0 || (size_t)n >= sizeof(dirbuf)) {
        /* Fail-closed when dirfd cannot be resolved under an active sandbox. */
        const SdSandboxState *st = get_sandbox_state();
        return (st && st->enabled) ? 0 : 1;
    }
    dirbuf[n] = '\0';
    char combined[PATH_MAX];
    int len = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, pathname);
    if (len <= 0 || (size_t)len >= sizeof(combined)) {
        return 0;
    }
    return sd_path_sandbox_allowed_ex(combined, is_write, leaf_may_affect_dirs_out);
}

static inline int sd_openat_check_mode(int dirfd, const char *pathname, int is_write) {
    return sd_openat_check_ex(dirfd, pathname, is_write, NULL);
}

int sd_path_sandbox_check_at(int dirfd, const char *pathname, int is_write) {
    return sd_openat_check_ex(dirfd, pathname, is_write ? 1 : 0, NULL);
}

static bool apply_font_override(char **path) {
    bool (*fn)(char **) = __atomic_load_n(&g_font_override_fn, __ATOMIC_ACQUIRE);
    if (fn) return fn(path);
    return false;
}

extern int sd_ashmem_open_fallback(int flags);
extern void sd_ashmem_fixup_stat(int fd, struct stat *buf);

static int maybe_ashmem_fallback(const char *target, int flags, int fd) {
    if (fd < 0 && target && strcmp(target, "/dev/ashmem") == 0 &&
        (errno == EACCES || errno == EPERM || errno == ENOENT || errno == ENODEV)) {
        return sd_ashmem_open_fallback(flags);
    }
    return fd;
}

#ifndef SD_HOST_BINDER_PATH
#define SD_HOST_BINDER_PATH "/dev/binder"
#endif

#ifndef SD_PRIVATE_BINDER_PATH
#define SD_PRIVATE_BINDER_PATH "/home/art/runtime/binder/binder"
#endif

#ifndef SD_HOST_SYSTEM_DIR
#define SD_HOST_SYSTEM_DIR "/system"
#endif

#ifndef SD_HOST_SDCARD_DIR
#define SD_HOST_SDCARD_DIR "/sdcard"
#endif

#ifndef SD_HOST_STORAGE_EMULATED_DIR
#define SD_HOST_STORAGE_EMULATED_DIR "/storage/emulated/0"
#endif

/* On non-hybris binderfs hosts (e.g. Redmi Note 12 Turbo), /dev/binder may be
 * absent or a 0-byte regular placeholder file while SailDroid's real kernel
 * binderfs character device lives at /home/art/runtime/binder/binder. Route
 * guest /dev/binder probes/opens to the real private binderfs char device when
 * /dev/binder is not an accessible character device. */
const char *sd_compat_remap_binder_path(const char *path) {
    if (!path || strcmp(path, SD_HOST_BINDER_PATH) != 0) {
        return path;
    }
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        struct stat st, bst;
        int dev_ok = (stat(SD_HOST_BINDER_PATH, &st) == 0 && S_ISCHR(st.st_mode) &&
                      access(SD_HOST_BINDER_PATH, R_OK | W_OK) == 0);
        int priv_ok = (stat(SD_PRIVATE_BINDER_PATH, &bst) == 0 && S_ISCHR(bst.st_mode) &&
                       access(SD_PRIVATE_BINDER_PATH, R_OK | W_OK) == 0);
        v = (!dev_ok && priv_ok) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v ? SD_PRIVATE_BINDER_PATH : path;
}

static int sd_host_has_system_dir(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        struct stat st;
        v = (stat(SD_HOST_SYSTEM_DIR, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_host_has_sdcard_dir(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        v = (access(SD_HOST_SDCARD_DIR, F_OK) == 0) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_host_has_storage_emulated_dir(void) {
    static _Atomic int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v < 0, 0)) {
        v = (access(SD_HOST_STORAGE_EMULATED_DIR, F_OK) == 0) ? 1 : 0;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

static int sd_path_has_dotdot(const char *p) {
    if (!p) return 0;
    const char *s = p;
    while (*s) {
        if (s[0] == '.' && s[1] == '.' && (s[2] == '/' || s[2] == '\0')) {
            if (s == p || s[-1] == '/') return 1;
        }
        ++s;
    }
    return 0;
}

/* On non-Halium Linux hosts (e.g. Redmi Note 12 Turbo), top-level Android
 * directories (/system, /sdcard, /storage/emulated/0) do not exist on the host
 * rootfs. Transparently map standard Android paths into $ANDROID_ROOT and
 * $EXTERNAL_STORAGE while leaving Halium/libhybris hosts untouched. */
const char *sd_compat_remap_android_path(const char *path, char *buf, size_t buf_sz) {
    if (!path || path[0] != '/') {
        return path;
    }
    const char *remapped = sd_compat_remap_binder_path(path);
    if (remapped != path) {
        return remapped;
    }
    if (!buf || buf_sz < 64 || sd_path_has_dotdot(path)) {
        return path;
    }

    if (strncmp(path, "/system", 7) == 0 && (path[7] == '\0' || path[7] == '/')) {
        const char *root = getenv("ANDROID_ROOT");
        const char *rest = path + 7;
        if (strcmp(rest, "/build.prop") == 0 && root && root[0] == '/') {
            int n = snprintf(buf, buf_sz, "%s/build.prop", root);
            if (n > 0 && (size_t)n < buf_sz &&
                (!sd_host_has_system_dir() || access(buf, R_OK) == 0)) {
                return buf;
            }
        }
        if (sd_host_has_system_dir()) {
            return path;
        }
        if (!root || root[0] != '/') {
            return path;
        }
        if (rest[0] == '\0' || (rest[0] == '/' && rest[1] == '\0')) {
            int n = snprintf(buf, buf_sz, "%s/system", root);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strcmp(rest, "/build.prop") == 0) {
            int n = snprintf(buf, buf_sz, "%s/build.prop", root);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strncmp(rest, "/etc", 4) == 0 && (rest[4] == '\0' || rest[4] == '/')) {
            int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if ((strncmp(rest, "/fonts", 6) == 0 && (rest[6] == '\0' || rest[6] == '/')) ||
            (strncmp(rest, "/framework", 10) == 0 && (rest[10] == '\0' || rest[10] == '/')) ||
            (strncmp(rest, "/usr", 4) == 0 && (rest[4] == '\0' || rest[4] == '/'))) {
            int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strncmp(rest, "/bin", 4) == 0 && (rest[4] == '\0' || rest[4] == '/')) {
            const char *sub = rest + 4;
            if (sub[0] == '\0' || (sub[0] == '/' && sub[1] == '\0')) {
                int n = snprintf(buf, buf_sz, "%s/bin", root);
                return (n > 0 && (size_t)n < buf_sz) ? buf : path;
            }
            int n = snprintf(buf, buf_sz, "%s/bin%s", root, sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "/usr/bin%s", sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "/bin%s", sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "%s/bin%s", root, sub);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        if (strncmp(rest, "/lib64", 6) == 0 && (rest[6] == '\0' || rest[6] == '/')) {
            const char *sub = rest + 6;
            if (sub[0] == '\0' || (sub[0] == '/' && sub[1] == '\0')) {
                int n = snprintf(buf, buf_sz, "%s/android-libs", root);
                return (n > 0 && (size_t)n < buf_sz) ? buf : path;
            }
            int n = snprintf(buf, buf_sz, "%s/android-libs%s", root, sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "%s/lib%s", root, sub);
            if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
                return buf;
            }
            n = snprintf(buf, buf_sz, "%s/android-libs%s", root, sub);
            return (n > 0 && (size_t)n < buf_sz) ? buf : path;
        }
        int n = snprintf(buf, buf_sz, "%s/system%s", root, rest);
        if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
            return buf;
        }
        n = snprintf(buf, buf_sz, "%s%s", root, rest);
        if (n > 0 && (size_t)n < buf_sz && access(buf, F_OK) == 0) {
            return buf;
        }
        return path;
    }

    if (strncmp(path, "/sdcard", 7) == 0 && (path[7] == '\0' || path[7] == '/')) {
        if (sd_host_has_sdcard_dir()) {
            return path;
        }
        const char *ext = getenv("EXTERNAL_STORAGE");
        if (!ext || ext[0] != '/') {
            return path;
        }
        int n = snprintf(buf, buf_sz, "%s%s", ext, path + 7);
        return (n > 0 && (size_t)n < buf_sz) ? buf : path;
    }

    if (strncmp(path, "/storage/emulated/0", 19) == 0 &&
        (path[19] == '\0' || path[19] == '/')) {
        if (sd_host_has_storage_emulated_dir()) {
            return path;
        }
        const char *ext = getenv("EXTERNAL_STORAGE");
        if (!ext || ext[0] != '/') {
            return path;
        }
        int n = snprintf(buf, buf_sz, "%s%s", ext, path + 19);
        return (n > 0 && (size_t)n < buf_sz) ? buf : path;
    }

    return path;
}

/* Synthesize a read-only memfd for guest /system/build.prop reads so
 * /system/build.prop stays coherent with live SailDroid SystemProperties
 * rather than exposing stale static defaults or host Halium /system/build.prop. */
int sd_maybe_open_runtime_build_prop(const char *orig_path, int flags) {
    if (!orig_path || strcmp(orig_path, "/system/build.prop") != 0) {
        return -1;
    }
    if (flags_imply_write(flags)) {
        return -1;
    }
    const char *root = getenv("ANDROID_ROOT");
    if (!root || root[0] != '/') {
        return -1;
    }
    char base_path[PATH_MAX];
    int bn = snprintf(base_path, sizeof(base_path), "%s/build.prop", root);
    if (bn <= 0 || (size_t)bn >= sizeof(base_path)) {
        return -1;
    }
    FILE *fp = fopen(base_path, "r");
    if (!fp) {
        return -1;
    }

    typedef int (*prop_get_fn)(const char *, char *);
    static _Atomic(void *) cached_get = NULL;
    void *fn_raw = __atomic_load_n(&cached_get, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!fn_raw, 0)) {
        void *resolved = dlsym(RTLD_DEFAULT, "bionic___system_property_get");
        fn_raw = resolved ? resolved : (void *)(uintptr_t)1;
        __atomic_store_n(&cached_get, fn_raw, __ATOMIC_RELEASE);
    }
    prop_get_fn prop_get = (fn_raw == (void *)(uintptr_t)1) ? NULL : (prop_get_fn)fn_raw;

    static const char *const kExtraKeys[] = {
        "ro.product.board",
        "ro.board.platform",
        "ro.build.product",
        "ro.build.flavor",
        "ro.build.date.utc",
        "ro.build.display.id",
        "ro.build.description",
        "ro.build.characteristics",
        "ro.boot.hardware",
        "ro.product.locale",
        "ro.product.vendor.manufacturer",
        "ro.product.vendor.brand",
        "ro.product.vendor.model",
        "ro.product.vendor.name",
        "ro.product.vendor.device",
        "ro.adb.secure",
        "ro.secure",
    };
    const size_t extra_count = sizeof(kExtraKeys) / sizeof(kExtraKeys[0]);
    unsigned char extra_seen[32] = {0};

    size_t cap = 4096;
    size_t used = 0;
    char *out = (char *)malloc(cap);
    if (!out) {
        fclose(fp);
        return -1;
    }

    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        char *eq = strchr(line, '=');
        char rendered[512];
        const char *emit = line;
        size_t emit_len = strlen(line);
        if (eq && line[0] != '#' && line[0] != '\n' && line[0] != '\r') {
            size_t klen = (size_t)(eq - line);
            if (klen > 0 && klen < 128) {
                char key[128];
                memcpy(key, line, klen);
                key[klen] = '\0';
                for (size_t i = 0; i < extra_count; ++i) {
                    if (strcmp(key, kExtraKeys[i]) == 0) {
                        extra_seen[i] = 1;
                    }
                }
                if (prop_get) {
                    char live[128] = {0};
                    if (prop_get(key, live) > 0) {
                        int rn = snprintf(rendered, sizeof(rendered), "%s=%s\n", key, live);
                        if (rn > 0 && (size_t)rn < sizeof(rendered)) {
                            emit = rendered;
                            emit_len = (size_t)rn;
                        }
                    }
                }
            }
        }
        if (used + emit_len + 1 > cap) {
            size_t ncap = cap * 2;
            while (ncap < used + emit_len + 1) ncap *= 2;
            char *next = (char *)realloc(out, ncap);
            if (!next) {
                free(out);
                fclose(fp);
                return -1;
            }
            out = next;
            cap = ncap;
        }
        memcpy(out + used, emit, emit_len);
        used += emit_len;
    }
    fclose(fp);

    if (prop_get) {
        for (size_t i = 0; i < extra_count; ++i) {
            if (extra_seen[i]) continue;
            char live[128] = {0};
            if (prop_get(kExtraKeys[i], live) > 0) {
                char rendered[256];
                int rn = snprintf(rendered, sizeof(rendered), "%s=%s\n", kExtraKeys[i], live);
                if (rn > 0 && (size_t)rn < sizeof(rendered)) {
                    if (used + (size_t)rn + 1 > cap) {
                        size_t ncap = cap * 2;
                        while (ncap < used + (size_t)rn + 1) ncap *= 2;
                        char *next = (char *)realloc(out, ncap);
                        if (!next) {
                            free(out);
                            return -1;
                        }
                        out = next;
                        cap = ncap;
                    }
                    memcpy(out + used, rendered, (size_t)rn);
                    used += (size_t)rn;
                }
            }
        }
    }

    unsigned int mfd_flags = (flags & O_CLOEXEC) ? 1U : 0U; /* MFD_CLOEXEC = 1 */
    int mfd = (int)syscall(SYS_memfd_create, "sd-build-prop", mfd_flags);
    if (mfd < 0) {
        free(out);
        return -1;
    }
    size_t written = 0;
    while (written < used) {
        ssize_t w = write(mfd, out + written, used - written);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            close(mfd);
            free(out);
            return -1;
        }
        written += (size_t)w;
    }
    free(out);
    if (lseek(mfd, 0, SEEK_SET) != 0) {
        close(mfd);
        return -1;
    }
    return mfd;
}

/* Hide host-private GPU/driver mappings from guest reads of /proc/<self|pid>/maps
 * and /proc/<self|pid>/smaps:
 *  - On libhybris hosts (e.g. Pixel 3a XL): /usr/libexec/droid-hybris/... maps
 *    host private Bionic libdl.so/libc.so whose PLTGOT traps with SIGTRAP if an
 *    Android anti-cheat/APM library invokes their exports directly.
 *  - On Mesa/Zink/Turnip hosts (e.g. Redmi Note 12 Turbo): host GPU stack lives
 *    under /marble-gpu/ (libgallium, libvulkan_freedreno, libgbm, mesa caches),
 *    which are host graphics internals never meant for guest Android DSO scans. */
static char g_custom_gpu_prefix[PATH_MAX];
static size_t g_custom_gpu_prefix_len = 0;
static pthread_once_t g_maps_filter_once = PTHREAD_ONCE_INIT;
static int g_maps_filter_mode = 0;

static void sd_init_maps_filter_mode(void) {
    int mode = 0;
    if (access("/usr/libexec/droid-hybris", F_OK) == 0) {
        mode |= 1;
    }
    const char *dri_path = getenv("LIBGL_DRIVERS_PATH");
    const char *mesa_ovr = getenv("MESA_LOADER_DRIVER_OVERRIDE");
    const char *vk_icd = getenv("VK_ICD_FILENAMES");
    const char *host_egl_dir = getenv("SAILDROID_HOST_EGL_DIR");
    if ((host_egl_dir && host_egl_dir[0] == '/') ||
        (dri_path && dri_path[0]) ||
        (mesa_ovr && mesa_ovr[0]) ||
        (vk_icd && vk_icd[0])) {
        mode |= 2;
    }
    const char *prefix_src = (dri_path && dri_path[0] == '/') ? dri_path
                           : (host_egl_dir && host_egl_dir[0] == '/') ? host_egl_dir : NULL;
    if (prefix_src) {
        /* e.g. "/custom-gpu/lib/dri" -> "/custom-gpu/" */
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s", prefix_src);
        char *colon = strchr(tmp, ':');
        if (colon) *colon = '\0';
        size_t n = strlen(tmp);
        while (n > 1 && tmp[n - 1] == '/') tmp[--n] = '\0';
        if (n > 4 && strcmp(tmp + n - 4, "/dri") == 0) {
            tmp[n - 4] = '\0';
            n -= 4;
        }
        if (n > 4 && strcmp(tmp + n - 4, "/lib") == 0) {
            tmp[n - 4] = '\0';
            n -= 4;
        } else if (n > 6 && strcmp(tmp + n - 6, "/lib64") == 0) {
            tmp[n - 6] = '\0';
            n -= 6;
        }
        if (n > 1 &&
            strcmp(tmp, "/usr") != 0 &&
            strncmp(tmp, "/usr/lib", 8) != 0 &&
            strncmp(tmp, "/lib", 4) != 0 &&
            strncmp(tmp, "/opt/saildroid", 14) != 0 &&
            strncmp(tmp, "/home/art", 9) != 0 &&
            n + 2 < sizeof(g_custom_gpu_prefix)) {
            memcpy(g_custom_gpu_prefix, tmp, n);
            g_custom_gpu_prefix[n] = '/';
            g_custom_gpu_prefix[n + 1] = '\0';
            g_custom_gpu_prefix_len = n + 1;
        }
    }
    g_maps_filter_mode = mode;
}

static int sd_host_maps_filter_mode(void) {
    pthread_once(&g_maps_filter_once, sd_init_maps_filter_mode);
    return g_maps_filter_mode;
}

static int sd_line_has_path_prefix(const char *line, size_t line_len,
                                   const char *prefix, size_t prefix_len) {
    const char *p = line;
    size_t rem = line_len;
    while (rem >= prefix_len) {
        const char *hit = (const char *)memmem(p, rem, prefix, prefix_len);
        if (!hit) return 0;
        if (hit > line && (hit[-1] == ' ' || hit[-1] == '\t')) return 1;
        size_t step = (size_t)(hit - p) + 1;
        p += step;
        rem -= step;
    }
    return 0;
}

static int sd_proc_maps_line_is_host_private(const char *line, size_t line_len, int mode) {
    if (mode & 1) {
        if (memmem(line, line_len, "/usr/libexec/droid-hybris/", 26) != NULL) {
            return 1;
        }
        /* Hide host glibc shared libraries (/usr/lib64, /usr/lib) from guest
         * Android /proc/maps scans so guest PLT/GOT hookers cannot concurrently
         * mprotect(..., PROT_READ) a host library's PT_GNU_RELRO page (e.g.
         * libhybris eglplatform_wayland.so / libgralloc.so) while glibc ld-linux
         * is still relocating PLTGOT under _dl_load_lock. */
        if (sd_line_has_path_prefix(line, line_len, "/usr/lib64/", 11) ||
            sd_line_has_path_prefix(line, line_len, "/usr/lib/", 9)) {
            return 1;
        }
    }
    if (mode & 2) {
        if (g_custom_gpu_prefix_len > 0 &&
            memmem(line, line_len, g_custom_gpu_prefix, g_custom_gpu_prefix_len) != NULL) {
            return 1;
        }
        if (memmem(line, line_len, "libgallium-", 11) != NULL) return 1;
        if (memmem(line, line_len, "libvulkan_freedreno", 19) != NULL ||
            memmem(line, line_len, "libvulkan_panfrost", 18) != NULL ||
            memmem(line, line_len, "libvulkan_lvp", 13) != NULL ||
            memmem(line, line_len, "libvulkan_broadcom", 18) != NULL) return 1;
        if (memmem(line, line_len, "libgbm.so", 9) != NULL) return 1;
        if (memmem(line, line_len, "mesa_shader_cache", 17) != NULL) return 1;
        if (memmem(line, line_len, "/memfd:mesa-shared", 18) != NULL) return 1;
    }
    return 0;
}

static int sd_is_all_digits(const char *s, size_t len) {
    if (len == 0) return 0;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

static int sd_classify_proc_maps_abs(const char *path) {
    if (!path || strncmp(path, "/proc/", 6) != 0) return 0;
    size_t len = strlen(path);
    int kind = 0;
    size_t suffix_len = 0;
    if (len > 11 && strcmp(path + len - 5, "/maps") == 0) {
        kind = 1;
        suffix_len = 5;
    } else if (len > 12 && strcmp(path + len - 6, "/smaps") == 0) {
        kind = 2;
        suffix_len = 6;
    } else {
        return 0;
    }
    const char *mid = path + 6;
    size_t mid_len = len - 6 - suffix_len;
    if (mid_len == 0) return 0;
    if ((mid_len == 4 && memcmp(mid, "self", 4) == 0) ||
        (mid_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
        sd_is_all_digits(mid, mid_len)) {
        return kind;
    }
    const char *task = strstr(mid, "/task/");
    if (task && task < mid + mid_len) {
        size_t head_len = (size_t)(task - mid);
        const char *tid = task + 6;
        size_t tid_len = (size_t)((mid + mid_len) - tid);
        int head_ok = (head_len == 4 && memcmp(mid, "self", 4) == 0) ||
                      (head_len == 11 && memcmp(mid, "thread-self", 11) == 0) ||
                      sd_is_all_digits(mid, head_len);
        if (head_ok && sd_is_all_digits(tid, tid_len)) {
            return kind;
        }
    }
    return 0;
}

static int sd_classify_proc_maps_openat(int dirfd, const char *path) {
    if (!path || !path[0]) return 0;
    if (path[0] == '/') {
        return sd_classify_proc_maps_abs(path);
    }
    if (dirfd == AT_FDCWD) return 0;
    if (strcmp(path, "maps") != 0 && strcmp(path, "smaps") != 0) return 0;
    char fdlink[64];
    char dirbuf[PATH_MAX];
    snprintf(fdlink, sizeof(fdlink), "/proc/self/fd/%d", dirfd);
    ssize_t n = readlink(fdlink, dirbuf, sizeof(dirbuf) - 1);
    if (n <= 0 || (size_t)n >= sizeof(dirbuf)) return 0;
    dirbuf[n] = '\0';
    char combined[PATH_MAX];
    int clen = snprintf(combined, sizeof(combined), "%s/%s", dirbuf, path);
    if (clen <= 0 || (size_t)clen >= sizeof(combined)) return 0;
    return sd_classify_proc_maps_abs(combined);
}

static int sd_is_smaps_header_line(const char *line, size_t len) {
    /* Mapping header: "<hex>-<hex> <perms> ..."; key-value lines start with uppercase + ':' */
    size_t i = 0;
    while (i < len && ((line[i] >= '0' && line[i] <= '9') ||
                       (line[i] >= 'a' && line[i] <= 'f'))) {
        ++i;
    }
    return (i > 0 && i < len && line[i] == '-');
}

int sd_maybe_filter_proc_maps_openat(int dirfd, const char *path, int flags, int orig_fd) {
    if (orig_fd < 0 || flags_imply_write(flags)) return orig_fd;
    int mode = sd_host_maps_filter_mode();
    if (mode == 0) return orig_fd;
    int kind = sd_classify_proc_maps_openat(dirfd, path);
    if (kind == 0) return orig_fd;

    const size_t max_bytes = 16U * 1024U * 1024U;
    size_t cap = 256U * 1024U;
    size_t len = 0;
    char *raw = (char *)malloc(cap);
    if (!raw) return orig_fd;

    for (;;) {
        if (len == cap) {
            if (cap >= max_bytes) {
                free(raw);
                (void)lseek(orig_fd, 0, SEEK_SET);
                return orig_fd;
            }
            size_t next_cap = cap * 2U;
            if (next_cap > max_bytes) next_cap = max_bytes;
            char *grown = (char *)realloc(raw, next_cap);
            if (!grown) {
                free(raw);
                (void)lseek(orig_fd, 0, SEEK_SET);
                return orig_fd;
            }
            raw = grown;
            cap = next_cap;
        }
        ssize_t n = read(orig_fd, raw + len, cap - len);
        if (n > 0) {
            len += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(raw);
            (void)lseek(orig_fd, 0, SEEK_SET);
            return orig_fd;
        }
    }

    if (len == 0) {
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    char *out = (char *)malloc(len);
    if (!out) {
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    size_t out_len = 0;
    size_t dropped_lines = 0;
    int skip_smaps_block = 0;
    size_t pos = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(raw + pos, '\n', len - pos);
        size_t line_len = nl ? (size_t)(nl - (raw + pos) + 1) : (len - pos);
        const char *line = raw + pos;
        int is_private = sd_proc_maps_line_is_host_private(line, line_len, mode);
        int drop = 0;
        if (kind == 1) {
            drop = is_private;
        } else {
            if (sd_is_smaps_header_line(line, line_len)) {
                skip_smaps_block = is_private;
            }
            drop = skip_smaps_block;
        }
        if (drop) {
            dropped_lines++;
        } else {
            memcpy(out + out_len, line, line_len);
            out_len += line_len;
        }
        pos += line_len;
    }

    if (dropped_lines == 0) {
        free(out);
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    int mfd = (int)syscall(SYS_memfd_create, "sd_maps",
                           (flags & O_CLOEXEC) ? MFD_CLOEXEC : 0U);
    if (mfd < 0) {
        free(out);
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    size_t written = 0;
    while (written < out_len) {
        ssize_t w = write(mfd, out + written, out_len - written);
        if (w > 0) {
            written += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            close(mfd);
            free(out);
            free(raw);
            (void)lseek(orig_fd, 0, SEEK_SET);
            return orig_fd;
        }
    }

    if (lseek(mfd, 0, SEEK_SET) != 0) {
        close(mfd);
        free(out);
        free(raw);
        (void)lseek(orig_fd, 0, SEEK_SET);
        return orig_fd;
    }

    static _Atomic int logged = 0;
    if (__atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
        fprintf(stderr, "SDCOMPAT=proc_maps_filtered|hidden=%s|dropped_lines=%zu\n",
                (mode & 1) ? "/usr/libexec/droid-hybris/" : "host-gpu-mesa", dropped_lines);
    }

    close(orig_fd);
    free(out);
    free(raw);
    return mfd;
}

int bionic_open(char *pathname, int flags, ...) {
    char *target = pathname;
    char remap_buf[PATH_MAX];
    bool free_path = apply_font_override(&target);
    if (!free_path) {
        int bfd = sd_maybe_open_runtime_build_prop(target, flags);
        if (bfd >= 0) return bfd;
        target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
    }
    int verdict = sd_path_sandbox_allowed_impl(target, flags_imply_write(flags));
    if (verdict <= 0) {
        if (free_path) free(target);
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = open(target, flags, mode);
    } else {
        fd = open(target, flags);
    }
    fd = maybe_ashmem_fallback(target, flags, fd);
    fd = sd_maybe_filter_proc_maps_openat(AT_FDCWD, target, flags, fd);
    if (free_path) free(target);
    return fd;
}

int bionic_open64(char *pathname, int flags, ...) {
    char *target = pathname;
    char remap_buf[PATH_MAX];
    bool free_path = apply_font_override(&target);
    if (!free_path) {
        int bfd = sd_maybe_open_runtime_build_prop(target, flags);
        if (bfd >= 0) return bfd;
        target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
    }
    int verdict = sd_path_sandbox_allowed_impl(target, flags_imply_write(flags));
    if (verdict <= 0) {
        if (free_path) free(target);
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = open(target, flags, mode);
    } else {
        fd = open(target, flags);
    }
    fd = maybe_ashmem_fallback(target, flags, fd);
    fd = sd_maybe_filter_proc_maps_openat(AT_FDCWD, target, flags, fd);
    if (free_path) free(target);
    return fd;
}

int bionic___open_2(char *pathname, int flags) {
    return bionic_open(pathname, flags);
}

int bionic_openat(int dirfd, const char *pathname, int flags, ...) {
    char *target = (char *)pathname;
    char remap_buf[PATH_MAX];
    bool free_path = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/')) && apply_font_override(&target);
    if (!free_path && (dirfd == AT_FDCWD || (target && target[0] == '/'))) {
        int bfd = sd_maybe_open_runtime_build_prop(target, flags);
        if (bfd >= 0) return bfd;
        target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
    }
    int verdict = sd_openat_check_mode(dirfd, target, flags_imply_write(flags));
    if (verdict <= 0) {
        if (free_path) free(target);
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = openat(dirfd, target, flags, mode);
    } else {
        fd = openat(dirfd, target, flags);
    }
    if (dirfd == AT_FDCWD || (target && target[0] == '/')) {
        fd = maybe_ashmem_fallback(target, flags, fd);
    }
    fd = sd_maybe_filter_proc_maps_openat(dirfd, target, flags, fd);
    if (free_path) free(target);
    return fd;
}

int bionic_openat64(int dirfd, const char *pathname, int flags, ...) {
    char *target = (char *)pathname;
    char remap_buf[PATH_MAX];
    bool free_path = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/')) && apply_font_override(&target);
    if (!free_path && (dirfd == AT_FDCWD || (target && target[0] == '/'))) {
        int bfd = sd_maybe_open_runtime_build_prop(target, flags);
        if (bfd >= 0) return bfd;
        target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
    }
    int verdict = sd_openat_check_mode(dirfd, target, flags_imply_write(flags));
    if (verdict <= 0) {
        if (free_path) free(target);
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int fd;
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE) {
        va_list ap;
        va_start(ap, flags);
        mode_t mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        fd = openat(dirfd, target, flags, mode);
    } else {
        fd = openat(dirfd, target, flags);
    }
    if (dirfd == AT_FDCWD || (target && target[0] == '/')) {
        fd = maybe_ashmem_fallback(target, flags, fd);
    }
    fd = sd_maybe_filter_proc_maps_openat(dirfd, target, flags, fd);
    if (free_path) free(target);
    return fd;
}

int bionic___openat_2(int dirfd, const char *pathname, int flags) {
    return bionic_openat(dirfd, pathname, flags);
}

FILE *bionic_fopen(char *pathname, const char *mode) {
    char *target = pathname;
    char remap_buf[PATH_MAX];
    bool free_path = apply_font_override(&target);
    int is_write = fopen_mode_implies_write(mode);
    if (!free_path && !is_write) {
        int oflags = O_RDONLY | ((mode && strchr(mode, 'e')) ? O_CLOEXEC : 0);
        int bfd = sd_maybe_open_runtime_build_prop(target, oflags);
        if (bfd >= 0) {
            FILE *bf = fdopen(bfd, mode ? mode : "r");
            if (bf) return bf;
            int saved = errno;
            close(bfd);
            errno = saved;
            return NULL;
        }
    }
    if (!free_path) target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
    int verdict = sd_path_sandbox_allowed_impl(target, is_write);
    if (verdict <= 0) {
        if (free_path) free(target);
        errno = sd_sandbox_deny_errno(verdict);
        return NULL;
    }
    FILE *f = NULL;
    if (!is_write && sd_host_maps_filter_mode() != 0 &&
        sd_classify_proc_maps_abs(target) != 0) {
        int oflags = O_RDONLY | ((mode && strchr(mode, 'e')) ? O_CLOEXEC : 0);
        int fd = open(target, oflags);
        if (fd >= 0) {
            fd = sd_maybe_filter_proc_maps_openat(AT_FDCWD, target, oflags, fd);
            f = fdopen(fd, mode ? mode : "r");
            if (!f) {
                int saved = errno;
                close(fd);
                errno = saved;
            }
        }
    } else {
        f = fopen(target, mode);
    }
    if (free_path) free(target);
    return f;
}

FILE *bionic_fopen64(char *pathname, const char *mode) {
    return bionic_fopen(pathname, mode);
}

FILE *bionic_freopen(const char *pathname, const char *mode, FILE *stream) {
    if (pathname) {
        char *target = (char *)pathname;
        char remap_buf[PATH_MAX];
        bool free_path = apply_font_override(&target);
        if (!free_path) target = (char *)sd_compat_remap_android_path(target, remap_buf, sizeof(remap_buf));
        int verdict = sd_path_sandbox_allowed_impl(target, fopen_mode_implies_write(mode));
        if (verdict <= 0) {
            if (free_path) free(target);
            errno = sd_sandbox_deny_errno(verdict);
            return NULL;
        }
        FILE *f = freopen(target, mode, stream);
        if (free_path) free(target);
        return f;
    }
    return freopen(pathname, mode, stream);
}

FILE *bionic_freopen64(const char *pathname, const char *mode, FILE *stream) {
    return bionic_freopen(pathname, mode, stream);
}

DIR *bionic_opendir(const char *name) {
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(name, remap_buf, sizeof(remap_buf));
    int verdict = sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return NULL;
    }
    return opendir(target);
}

int bionic_scandir(const char *dir, struct dirent ***namelist,
                   int (*selector)(const struct dirent *),
                   int (*cmp)(const struct dirent **, const struct dirent **)) {
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(dir, remap_buf, sizeof(remap_buf));
    int verdict = sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    return scandir(target, namelist, selector, cmp);
}

int bionic_scandir64(const char *dir, struct dirent ***namelist,
                     int (*selector)(const struct dirent *),
                     int (*cmp)(const struct dirent **, const struct dirent **)) {
    return bionic_scandir(dir, namelist, selector, cmp);
}

int bionic_unlink(const char *pathname) {
    int may_affect = 1;
    int verdict = sd_path_sandbox_allowed_ex(pathname, 1, &may_affect);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = unlink(pathname);
    if (rc == 0 && may_affect) sd_dir_cache_invalidate();
    return rc;
}

int bionic_unlinkat(int dirfd, const char *pathname, int flags) {
    int may_affect = 1;
    int verdict = sd_openat_check_ex(dirfd, pathname, 1, &may_affect);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = unlinkat(dirfd, pathname, flags);
    if (rc == 0 && (may_affect || (flags & AT_REMOVEDIR))) sd_dir_cache_invalidate();
    return rc;
}

int bionic_rename(const char *oldpath, const char *newpath) {
    int old_may_affect = 1, new_may_affect = 1;
    int v1 = sd_path_sandbox_allowed_ex(oldpath, 1, &old_may_affect);
    if (v1 <= 0) {
        errno = sd_sandbox_deny_errno(v1);
        return -1;
    }
    int v2 = sd_path_sandbox_allowed_ex(newpath, 1, &new_may_affect);
    if (v2 <= 0) {
        errno = sd_sandbox_deny_errno(v2);
        return -1;
    }
    int rc = rename(oldpath, newpath);
    if (rc == 0 && (old_may_affect || new_may_affect)) sd_dir_cache_invalidate();
    return rc;
}

int bionic_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    int old_may_affect = 1, new_may_affect = 1;
    int v1 = sd_openat_check_ex(olddirfd, oldpath, 1, &old_may_affect);
    if (v1 <= 0) {
        errno = sd_sandbox_deny_errno(v1);
        return -1;
    }
    int v2 = sd_openat_check_ex(newdirfd, newpath, 1, &new_may_affect);
    if (v2 <= 0) {
        errno = sd_sandbox_deny_errno(v2);
        return -1;
    }
    int rc = renameat(olddirfd, oldpath, newdirfd, newpath);
    if (rc == 0 && (old_may_affect || new_may_affect)) sd_dir_cache_invalidate();
    return rc;
}

int bionic_symlink(const char *target, const char *linkpath) {
    int verdict = sd_path_sandbox_check(linkpath, 1);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = symlink(target, linkpath);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_symlinkat(const char *target, int newdirfd, const char *linkpath) {
    int verdict = sd_openat_check_mode(newdirfd, linkpath, 1);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = symlinkat(target, newdirfd, linkpath);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_mkdir(const char *pathname, mode_t mode) {
    int verdict = sd_path_sandbox_check(pathname, 1);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = mkdir(pathname, mode);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_mkdirat(int dirfd, const char *pathname, mode_t mode) {
    int verdict = sd_openat_check_mode(dirfd, pathname, 1);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = mkdirat(dirfd, pathname, mode);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_rmdir(const char *pathname) {
    int verdict = sd_path_sandbox_check(pathname, 1);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    int rc = rmdir(pathname);
    if (rc == 0) sd_dir_cache_invalidate();
    return rc;
}

int bionic_access(const char *pathname, int mode) {
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf));
    int is_write = (mode & W_OK) != 0;
    int verdict = sd_path_sandbox_allowed_impl(target, is_write);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    return access(target, mode);
}

int bionic_faccessat(int dirfd, const char *pathname, int mode, int flags) {
    char remap_buf[PATH_MAX];
    const char *target = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/'))
        ? sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf)) : pathname;
    int is_write = (mode & W_OK) != 0;
    int verdict = sd_openat_check_mode(dirfd, target, is_write);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    return faccessat(dirfd, target, mode, flags);
}

static void *sd_resolve_next_cached(_Atomic(void *) *slot, const char *sym) {
    void *p = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (__builtin_expect(p != NULL, 1)) {
        return (p == (void *)(uintptr_t)1) ? NULL : p;
    }
    void *found = dlsym(RTLD_NEXT, sym);
    __atomic_store_n(slot, found ? found : (void *)(uintptr_t)1, __ATOMIC_RELEASE);
    return found;
}

int bionic_stat(const char *pathname, void *buf) {
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf));
    int verdict = sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_stat");
    return next ? next(target, buf) : stat(target, (struct stat *)buf);
}

int bionic_stat64(const char *pathname, void *buf) {
    return bionic_stat(pathname, buf);
}

int bionic_lstat(const char *pathname, void *buf) {
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf));
    int verdict = sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(const char *, void *);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_lstat");
    return next ? next(target, buf) : lstat(target, (struct stat *)buf);
}

int bionic_lstat64(const char *pathname, void *buf) {
    return bionic_lstat(pathname, buf);
}

int bionic_fstatat(int dirfd, const char *pathname, void *buf, int flags) {
    char remap_buf[PATH_MAX];
    const char *target = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/'))
        ? sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf)) : pathname;
    int verdict = sd_openat_check_mode(dirfd, target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    static _Atomic(void *) next_slot = NULL;
    typedef int (*next_fn)(int, const char *, void *, int);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_fstatat");
    int rc = next ? next(dirfd, target, buf, flags) : fstatat(dirfd, target, (struct stat *)buf, flags);
    if (rc == 0 && (flags & AT_EMPTY_PATH) && (!pathname || !pathname[0])) {
        sd_ashmem_fixup_stat(dirfd, (struct stat *)buf);
    }
    return rc;
}

int bionic_fstatat64(int dirfd, const char *pathname, void *buf, int flags) {
    return bionic_fstatat(dirfd, pathname, buf, flags);
}

ssize_t bionic_readlink(const char *pathname, char *buf, size_t bufsiz) {
    char remap_buf[PATH_MAX];
    const char *target = sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf));
    int verdict = sd_path_sandbox_check(target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    static _Atomic(void *) next_slot = NULL;
    typedef ssize_t (*next_fn)(const char *, char *, size_t);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_readlink");
    return next ? next(target, buf, bufsiz) : readlink(target, buf, bufsiz);
}

ssize_t bionic_readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    char remap_buf[PATH_MAX];
    const char *target = (dirfd == AT_FDCWD || (pathname && pathname[0] == '/'))
        ? sd_compat_remap_android_path(pathname, remap_buf, sizeof(remap_buf)) : pathname;
    int verdict = sd_openat_check_mode(dirfd, target, 0);
    if (verdict <= 0) {
        errno = sd_sandbox_deny_errno(verdict);
        return -1;
    }
    static _Atomic(void *) next_slot = NULL;
    typedef ssize_t (*next_fn)(int, const char *, char *, size_t);
    next_fn next = (next_fn)sd_resolve_next_cached(&next_slot, "bionic_readlinkat");
    return next ? next(dirfd, target, buf, bufsiz) : readlinkat(dirfd, target, buf, bufsiz);
}

bool sd_bionic_path_override(char **path) {
    if (!path || !*path) return false;
    bool replaced = apply_font_override(path);
    if (!sd_path_sandbox_allowed(*path)) {
        /* Redirect blocked path in bionic_open/bionic_fopen to a guaranteed
         * non-traversable path so open() always fails safely. */
        char *denied = strdup("/dev/null/saildroid-sandbox-denied");
        if (denied) {
            if (replaced) free(*path);
            *path = denied;
            return true;
        }
    }
    return replaced;
}

__attribute__((constructor)) static void sd_register_bionic_path_sandbox(void) {
    typedef void (*set_override_fn)(bool (*)(char **));
    set_override_fn setter =
        (set_override_fn)dlsym(RTLD_DEFAULT, "libc_bio_set_apply_path_overrides_func");
    if (setter) {
        setter(sd_bionic_path_override);
    }
}
