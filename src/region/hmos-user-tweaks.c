/*
 * hmos-user-tweaks.c - Static boot-time helper for HarmonyOS user data tweaks:
 *   --region     Purge cached non-CN CCCS/GRS DBs & routers and rewrite cached "IT"
 *                account/analytics country tags to "CN" once per version.
 *   --rm-bloat   Remove stale userdata remnants of removed SkyTone/BETA HAPs once.
 *   --celia-en   Default Celia Keyboard (com.huawei.hmos.inputmethod) to en_US.
 *   --theme-dirs Ensure ThemeManagerService & wallpaper_service dirs exist with
 *                wallpaper:wallpaper (3817:3817) ownership and seed defaults.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define FLAG_DIR       "/data/vendor/hmos"
#define WALLPAPER_UID  ((uid_t)3817)
#define WALLPAPER_GID  ((gid_t)3817)
#define MAX_XML_SIZE   (512 * 1024)

struct xml_entry {
    const char *tag;
    const char *key;
    const char *val;
};

static int exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static int apply_perms(const char *path, mode_t mode, uid_t uid, gid_t gid) {
    if (chmod(path, mode) != 0) return -1;
    if (uid != (uid_t)-1 && chown(path, uid, gid) != 0) return -1;
    return 0;
}

/* Create directory hierarchy, applying mode/uid/gid cleanly. */
static int mkdir_p(const char *path, mode_t mode, uid_t uid, gid_t gid) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) == 0) {
                (void)apply_perms(tmp, mode, uid, gid);
            } else if (errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    (void)apply_perms(tmp, mode, uid, gid);
    return 0;
}

static void touch_sentinel(const char *name) {
    char path[PATH_MAX];
    if (mkdir_p(FLAG_DIR, 0755, (uid_t)-1, (gid_t)-1) != 0) return;
    snprintf(path, sizeof(path), "%s/%s", FLAG_DIR, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
}

static int sentinel_exists(const char *name) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", FLAG_DIR, name);
    return exists(path);
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *ent;
        char child[PATH_MAX];
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) < (int)sizeof(child)) {
                rm_rf(child);
            }
        }
        closedir(d);
    }
    rmdir(path);
}

static char *read_file_alloc(const char *path, struct stat *st_out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size >= MAX_XML_SIZE) {
        close(fd);
        return NULL;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    ssize_t n = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (n <= 0) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    if (st_out) *st_out = st;
    return buf;
}

static int write_file_atomic(const char *path, const char *buf, mode_t mode, uid_t uid, gid_t gid) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) return -1;

    size_t total = strlen(buf);
    size_t off = 0;
    int ok = 1;
    while (off < total) {
        ssize_t w = write(out, buf + off, total - off);
        if (w <= 0) { ok = 0; break; }
        off += (size_t)w;
    }
    if (fsync(out) != 0) ok = 0;
    close(out);

    if (ok && apply_perms(tmp, mode, uid, gid) == 0 && rename(tmp, path) == 0) return 0;
    unlink(tmp);
    return -1;
}

static void copy_if_absent(const char *src, const char *dst, mode_t mode, uid_t uid, gid_t gid) {
    if (exists(dst)) return;
    int in = open(src, O_RDONLY);
    if (in < 0) return;

    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) {
        close(in);
        return;
    }

    char buf[8192];
    ssize_t n;
    int ok = 1;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { ok = 0; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (n < 0) ok = 0;
    close(in);
    if (fsync(out) != 0) ok = 0;
    close(out);

    if (ok && apply_perms(tmp, mode, uid, gid) == 0) {
        if (rename(tmp, dst) != 0) unlink(tmp);
    } else {
        unlink(tmp);
    }
}

/*
 * Replace inner text of `<tag key="K">...</tag>`, optionally appending if absent.
 * Handles OHOS Preferences format (`<string key="k">v</string>` and `<object key="k">v</object>`).
 */
static char *xml_set_text_tag(char *buf, const char *tag, const char *key,
                              const char *val, int insert_if_missing, int *changed) {
    char pat[192];
    snprintf(pat, sizeof(pat), "<%s key=\"%s\">", tag, key);
    char *open_tag = strstr(buf, pat);
    if (open_tag) {
        char *inner = open_tag + strlen(pat);
        char close_pat[64];
        snprintf(close_pat, sizeof(close_pat), "</%s>", tag);
        char *close_tag = strstr(inner, close_pat);
        if (close_tag) {
            size_t cur_len = (size_t)(close_tag - inner);
            size_t new_len = strlen(val);
            if (cur_len == new_len && memcmp(inner, val, new_len) == 0) return buf;
            size_t pre = (size_t)(inner - buf);
            size_t suf = strlen(close_tag);
            char *out = malloc(pre + new_len + suf + 1);
            if (!out) return buf;
            memcpy(out, buf, pre);
            memcpy(out + pre, val, new_len);
            memcpy(out + pre + new_len, close_tag, suf + 1);
            free(buf);
            if (changed) *changed = 1;
            return out;
        }
    }

    if (!insert_if_missing) return buf;

    size_t entry_cap = strlen(tag) * 2 + strlen(key) + strlen(val) + 32;
    char *entry = malloc(entry_cap);
    if (!entry) return buf;
    int elen = snprintf(entry, entry_cap, "<%s key=\"%s\">%s</%s>", tag, key, val, tag);
    if (elen <= 0) {
        free(entry);
        return buf;
    }

    char *end_root = strstr(buf, "</preferences>");
    size_t blen = strlen(buf);
    char *out = malloc(blen + (size_t)elen + 2);
    if (!out) {
        free(entry);
        return buf;
    }
    if (end_root) {
        size_t head = (size_t)(end_root - buf);
        memcpy(out, buf, head);
        memcpy(out + head, entry, (size_t)elen);
        memcpy(out + head + (size_t)elen, end_root, blen - head + 1);
    } else {
        memcpy(out, buf, blen);
        memcpy(out + blen, entry, (size_t)elen + 1);
    }
    free(entry);
    free(buf);
    if (changed) *changed = 1;
    return out;
}

/* Strip any exact substring occurrence cleanly (e.g., v1 malformed attribute lines). */
static void strip_substring(char *buf, const char *needle) {
    size_t nlen = strlen(needle);
    char *p;
    while ((p = strstr(buf, needle)) != NULL) {
        memmove(p, p + nlen, strlen(p + nlen) + 1);
    }
}

static void purge_matching_names(const char *dir, int depth, int maxdepth,
                                 const char *const *targets, size_t ntargets) {
    if (depth > maxdepth) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    char child[PATH_MAX];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (snprintf(child, sizeof(child), "%s/%s", dir, ent->d_name) >= (int)sizeof(child)) continue;

        int matched = 0;
        for (size_t i = 0; i < ntargets; i++) {
            if (strcmp(ent->d_name, targets[i]) == 0) {
                matched = 1;
                break;
            }
        }
        if (matched) {
            rm_rf(child);
            continue;
        }
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            purge_matching_names(child, depth + 1, maxdepth, targets, ntargets);
        }
    }
    closedir(d);
}

static void rewrite_pref_country_file(const char *path) {
    struct stat st;
    char *buf = read_file_alloc(path, &st);
    if (!buf) return;

    static const struct xml_entry updates[] = {
        {"string", "countryCode", "CN"},
        {"string", "serviceCountryCode", "CN"},
        {"string", "HACTY", "CN"},
    };
    int changed = 0;
    for (size_t i = 0; i < sizeof(updates) / sizeof(updates[0]); i++) {
        buf = xml_set_text_tag(buf, updates[i].tag, updates[i].key, updates[i].val, 0, &changed);
    }
    if (changed) {
        (void)write_file_atomic(path, buf, (mode_t)(st.st_mode & 0777), st.st_uid, st.st_gid);
    }
    free(buf);
}

static void rewrite_pref_countries(const char *dir, int depth, int maxdepth) {
    if (depth > maxdepth) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    char child[PATH_MAX];
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (snprintf(child, sizeof(child), "%s/%s", dir, ent->d_name) >= (int)sizeof(child)) continue;

        struct stat st;
        if (lstat(child, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (strcmp(ent->d_name, "preferences") == 0) {
                static const char *const files[] = {"accountInfo", "t_config", "mystore"};
                char fpath[PATH_MAX];
                for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
                    snprintf(fpath, sizeof(fpath), "%s/%s", child, files[i]);
                    if (exists(fpath)) rewrite_pref_country_file(fpath);
                }
            } else {
                rewrite_pref_countries(child, depth + 1, maxdepth);
            }
        }
    }
    closedir(d);
}

static int do_region(void) {
    if (sentinel_exists(".cn_bypass_v2")) return 0;

    static const char *const db_paths[] = {
        "/data/service/el1/public/client_cloud_cache_service/cccs_service.db",
        "/data/service/el1/public/client_cloud_cache_service/cccs_service.db-wal",
        "/data/service/el1/public/client_cloud_cache_service/cccs_service.db-shm",
        "/data/service/el1/public/client_cloud_cache_service/cccs_service.db-journal",
        "/data/service/el1/public/client_cloud_cache_service/cccs_service.db-dwr",
        "/data/service/el1/public/client_cloud_cache_service/cccs_service.db-compare",
        "/data/service/el1/public/client_cloud_cache_service/grs_files",
        "/data/service/el1/public/huaweiid/files/cccs_grs",
        "/data/service/el1/public/client_cloud_accelerate/cccs_grs",
        "/data/service/el1/public/cloud_develop_proxy/cccs_grs",
        "/data/service/el1/public/caas_service/hrtsa/nk-grs",
    };
    for (size_t i = 0; i < sizeof(db_paths) / sizeof(db_paths[0]); i++) {
        rm_rf(db_paths[i]);
    }

    static const char *const app_roots[] = {
        "/data/app/el1/100/base",
        "/data/app/el2/100/base",
        "/data/app/el1/0/base",
    };
    static const char *const grs_targets[] = {
        "grs_files",
        "grs_cache",
        "grs_config",
        "cccs_cache",
        "cccs_grs",
        "nk-grs",
    };
    for (size_t i = 0; i < sizeof(app_roots) / sizeof(app_roots[0]); i++) {
        purge_matching_names(app_roots[i], 0, 6, grs_targets,
                             sizeof(grs_targets) / sizeof(grs_targets[0]));
        rewrite_pref_countries(app_roots[i], 0, 5);
    }

    touch_sentinel(".cn_bypass_v2");
    return 0;
}

static int do_rm_bloat(void) {
    if (sentinel_exists(".rm_skytone_beta_v1")) return 0;

    static const char *const roots[] = {
        "/data/app/el1/100/base",
        "/data/app/el1/100/database",
        "/data/app/el2/100/base",
        "/data/app/el2/100/database",
        "/data/app/el1/0/base",
        "/data/app/el1/0/database",
        "/data/app/el2/0/base",
        "/data/app/el2/0/database",
    };
    static const char *const pkgs[] = {
        "com.huawei.hmos.skytone",
        "com.huawei.hmos.hiskytone",
        "com.huawei.hmos.fut",
    };

    char path[PATH_MAX];
    for (size_t r = 0; r < sizeof(roots) / sizeof(roots[0]); r++) {
        for (size_t p = 0; p < sizeof(pkgs) / sizeof(pkgs[0]); p++) {
            snprintf(path, sizeof(path), "%s/%s", roots[r], pkgs[p]);
            rm_rf(path);
        }
    }

    touch_sentinel(".rm_skytone_beta_v1");
    return 0;
}

static int do_celia_en(void) {
    if (sentinel_exists(".celia_en_v2")) return 0;

    static const char *const app_dir = "/data/app/el1/100/base/com.huawei.hmos.inputmethod";
    struct stat st;
    if (stat(app_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return 0;
    }

    char pref_dir[PATH_MAX];
    char xml_path[PATH_MAX];
    snprintf(pref_dir, sizeof(pref_dir), "%s/preferences", app_dir);
    snprintf(xml_path, sizeof(xml_path), "%s/setting.xml", pref_dir);

    if (mkdir_p(pref_dir, 0771, st.st_uid, st.st_gid) != 0) return 0;

    char *buf = read_file_alloc(xml_path, NULL);
    if (!buf) {
        buf = strdup("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<preferences version=\"1.0\"></preferences>\n");
        if (!buf) return 0;
    } else {
        /* Remove malformed self-closing tags emitted by .celia_en_v1 if upgrading in-place. */
        strip_substring(buf, "    <string key=\"AppStorageManager_currentLocale\" value=\"en_US\" />\n");
        strip_substring(buf, "    <string key=\"pref_hard_keyboard_current_subtype\" value=\"InputEnUsService\" />\n");
        strip_substring(buf, "    <string key=\"imeBeforNormalOrUrlSwitchOut\" value=\"InputEnUsService\" />\n");
    }

    static const struct xml_entry pairs[] = {
        {"string", "AppStorageManager_currentLocale", "en_US"},
        {"string", "pref_hard_keyboard_current_subtype", "InputEnUsService"},
        {
            "object",
            "imeBeforNormalOrUrlSwitchOut",
            "{&quot;locale&quot;:&quot;en_US&quot;,&quot;languageName&quot;:&quot;English (US)&quot;,"
            "&quot;layout&quot;:&quot;qwerty&quot;,&quot;layoutName&quot;:&quot;26 keys&quot;,"
            "&quot;shadowLocale&quot;:&quot;en_US&quot;,&quot;subtypeId&quot;:&quot;InputEnUsService&quot;}"
        },
    };
    int changed = 0;
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        buf = xml_set_text_tag(buf, pairs[i].tag, pairs[i].key, pairs[i].val, 1, &changed);
    }

    if (write_file_atomic(xml_path, buf, 0660, st.st_uid, st.st_gid) == 0) {
        touch_sentinel(".celia_en_v2");
    }
    free(buf);
    return 0;
}

static int do_theme_dirs(void) {
    static const char *const theme_dirs[] = {
        "/data/service/el1/public/themes",
        "/data/service/el1/public/themes/container",
        "/data/service/el1/public/themes/container/fonts",
        "/data/service/el1/public/themes/0",
        "/data/service/el1/public/themes/0/a",
        "/data/service/el1/public/themes/0/a/app",
        "/data/service/el1/public/themes/0/a/app/fonts",
        "/data/service/el1/public/themes/0/b",
        "/data/service/el1/public/themes/0/b/app",
        "/data/service/el1/public/themes/0/b/app/fonts",
        "/data/service/el1/public/themes/100",
        "/data/service/el1/public/themes/100/a",
        "/data/service/el1/public/themes/100/a/app",
        "/data/service/el1/public/themes/100/a/app/fonts",
        "/data/service/el1/public/themes/100/b",
        "/data/service/el1/public/themes/100/b/app",
        "/data/service/el1/public/themes/100/b/app/fonts",
    };
    for (size_t i = 0; i < sizeof(theme_dirs) / sizeof(theme_dirs[0]); i++) {
        mkdir_p(theme_dirs[i], 0775, WALLPAPER_UID, WALLPAPER_GID);
    }

    static const char *const wp_dirs[] = {
        "/data/service/el1/public/wallpaper",
        "/data/service/el1/public/wallpaper/0",
        "/data/service/el1/public/wallpaper/0/system",
        "/data/service/el1/public/wallpaper/0/lock",
        "/data/service/el1/public/wallpaper/0/lockscreen",
        "/data/service/el1/public/wallpaper/100",
        "/data/service/el1/public/wallpaper/100/system",
        "/data/service/el1/public/wallpaper/100/lock",
        "/data/service/el1/public/wallpaper/100/lockscreen",
    };
    for (size_t i = 0; i < sizeof(wp_dirs) / sizeof(wp_dirs[0]); i++) {
        mkdir_p(wp_dirs[i], 0770, WALLPAPER_UID, WALLPAPER_GID);
    }

    static const char *const wp_seeds[][2] = {
        {"/system/etc/wallpaperdefault.jpeg", "/data/service/el1/public/wallpaper/0/system/wallpaper_home"},
        {"/system/etc/wallpaperdefault.jpeg", "/data/service/el1/public/wallpaper/100/system/wallpaper_home"},
        {"/system/etc/wallpaperlockdefault.jpeg", "/data/service/el1/public/wallpaper/0/lock/wallpaper_lock"},
        {"/system/etc/wallpaperlockdefault.jpeg", "/data/service/el1/public/wallpaper/100/lock/wallpaper_lock"},
        {"/system/etc/wallpaperlockdefault.jpeg", "/data/service/el1/public/wallpaper/0/lockscreen/wallpaper_lock"},
        {"/system/etc/wallpaperlockdefault.jpeg", "/data/service/el1/public/wallpaper/100/lockscreen/wallpaper_lock"},
    };
    for (size_t i = 0; i < sizeof(wp_seeds) / sizeof(wp_seeds[0]); i++) {
        copy_if_absent(wp_seeds[i][0], wp_seeds[i][1], 0660, WALLPAPER_UID, WALLPAPER_GID);
    }
    return 0;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--region") == 0) do_region();
        else if (strcmp(argv[i], "--rm-bloat") == 0) do_rm_bloat();
        else if (strcmp(argv[i], "--celia-en") == 0) do_celia_en();
        else if (strcmp(argv[i], "--theme-dirs") == 0) do_theme_dirs();
    }
    return 0;
}
