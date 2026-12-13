/*
 * hmos-sync-tokens: sync native token definitions from nativetoken.json into access_token.db.
 *
 * When upgrading /data from HarmonyOS 5.1 to HarmonyOS 7.0 (or updating system services),
 * /data/service/el0/access_token/nativetoken.json gets the new system's native services and
 * permissions (334 entries on HMOS 7 vs 263 on HMOS 5.1), while the existing
 * /data/service/el1/public/access_token/access_token.db keeps only the old native_token_info_table
 * rows. New services (like fusion_connectivity_manager_ext for Bluetooth) and newly added
 * permissions fail VerifyAccessToken.
 *
 * Runs synchronously before accesstoken_service starts, updates native_token_info_table and
 * permission_state_table for native tokens while preserving all HAP app tokens and grants,
 * and restores file ownership / SELinux labels like hmos-oobedone.
 * License: Apache-2.0
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "sqlite3.h"

#define JSON_PATH "/data/service/el0/access_token/nativetoken.json"
#define DB_PATH "/data/service/el1/public/access_token/access_token.db"

static void klog(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n = snprintf(buf, sizeof(buf), "<6>hmos-sync-tokens: ");
	va_start(ap, fmt);
	n += vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
	va_end(ap);
	buf[n++] = '\n';
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (write(fd, buf, n) < 0) {
		}
		close(fd);
	}
}

static void fix_owner(const char *path, const struct stat *ref, const char *label)
{
	struct stat st;
	if (stat(path, &st) != 0)
		return;
	if (chown(path, ref->st_uid, ref->st_gid) != 0) {
	}
	chmod(path, ref->st_mode & 07777);
	if (label[0])
		setxattr(path, "security.selinux", label, strlen(label) + 1, 0);
}

struct StrList {
	char **items;
	size_t count;
	size_t cap;
};

struct NativeEntry {
	char *process_name;
	int64_t token_id;
	int apl;
	int version;
	int token_attr;
	struct StrList dcaps;
	struct StrList perms;
	struct StrList acls;
};

static void strlist_push(struct StrList *l, char *s)
{
	if (l->count == l->cap) {
		size_t ncap = l->cap ? l->cap * 2 : 8;
		l->items = realloc(l->items, ncap * sizeof(char *));
		l->cap = ncap;
	}
	l->items[l->count++] = s;
}

static void strlist_free(struct StrList *l)
{
	for (size_t i = 0; i < l->count; i++)
		free(l->items[i]);
	free(l->items);
}

static char *strlist_join(const struct StrList *l)
{
	size_t total = 1;
	for (size_t i = 0; i < l->count; i++)
		total += strlen(l->items[i]) + 1;
	char *out = malloc(total);
	out[0] = 0;
	for (size_t i = 0; i < l->count; i++) {
		if (i > 0)
			strcat(out, ",");
		strcat(out, l->items[i]);
	}
	return out;
}

static const char *skip_ws(const char *p)
{
	while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
		p++;
	return p;
}

static const char *parse_str(const char *p, char **out)
{
	p = skip_ws(p);
	if (*p != '"')
		return NULL;
	p++;
	const char *start = p;
	size_t len = 0;
	while (p[len] && p[len] != '"') {
		if (p[len] == '\\' && p[len + 1])
			len += 2;
		else
			len++;
	}
	if (p[len] != '"')
		return NULL;
	char *s = malloc(len + 1);
	size_t w = 0;
	for (size_t i = 0; i < len; i++) {
		if (start[i] == '\\' && i + 1 < len)
			i++;
		s[w++] = start[i];
	}
	s[w] = 0;
	*out = s;
	return p + len + 1;
}

static const char *parse_int(const char *p, int64_t *out)
{
	p = skip_ws(p);
	char *end = NULL;
	*out = strtoll(p, &end, 10);
	return (end && end != p) ? end : NULL;
}

static const char *skip_val(const char *p)
{
	p = skip_ws(p);
	if (*p == '"') {
		char *tmp = NULL;
		p = parse_str(p, &tmp);
		free(tmp);
		return p;
	}
	if (*p == '{' || *p == '[') {
		char open = *p, close = (*p == '{') ? '}' : ']';
		int depth = 0;
		while (*p) {
			if (*p == '"') {
				char *tmp = NULL;
				p = parse_str(p, &tmp);
				free(tmp);
				if (!p)
					return NULL;
				continue;
			}
			if (*p == open)
				depth++;
			else if (*p == close && --depth == 0)
				return p + 1;
			p++;
		}
		return NULL;
	}
	while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p))
		p++;
	return p;
}

static const char *parse_str_array(const char *p, struct StrList *list)
{
	p = skip_ws(p);
	if (*p != '[')
		return NULL;
	p = skip_ws(p + 1);
	while (*p && *p != ']') {
		char *s = NULL;
		p = parse_str(p, &s);
		if (!p)
			return NULL;
		strlist_push(list, s);
		p = skip_ws(p);
		if (*p == ',')
			p = skip_ws(p + 1);
	}
	return (*p == ']') ? p + 1 : NULL;
}

static struct NativeEntry *parse_nativetoken(const char *json, size_t *out_count)
{
	const char *p = skip_ws(json);
	if (*p != '[')
		return NULL;
	p = skip_ws(p + 1);

	struct NativeEntry *arr = NULL;
	size_t count = 0, cap = 0;

	while (*p && *p != ']') {
		if (*p != '{')
			break;
		p = skip_ws(p + 1);
		struct NativeEntry e = {0};
		e.version = 1;
		while (*p && *p != '}') {
			char *key = NULL;
			p = parse_str(p, &key);
			if (!p)
				goto fail;
			p = skip_ws(p);
			if (*p != ':') {
				free(key);
				goto fail;
			}
			p = skip_ws(p + 1);
			if (strcmp(key, "processName") == 0) {
				p = parse_str(p, &e.process_name);
			} else if (strcmp(key, "tokenId") == 0) {
				p = parse_int(p, &e.token_id);
			} else if (strcmp(key, "APL") == 0) {
				int64_t v = 0;
				p = parse_int(p, &v);
				e.apl = (int)v;
			} else if (strcmp(key, "version") == 0) {
				int64_t v = 0;
				p = parse_int(p, &v);
				e.version = (int)v;
			} else if (strcmp(key, "tokenAttr") == 0) {
				int64_t v = 0;
				p = parse_int(p, &v);
				e.token_attr = (int)v;
			} else if (strcmp(key, "dcaps") == 0) {
				p = parse_str_array(p, &e.dcaps);
			} else if (strcmp(key, "permissions") == 0) {
				p = parse_str_array(p, &e.perms);
			} else if (strcmp(key, "nativeAcls") == 0) {
				p = parse_str_array(p, &e.acls);
			} else {
				p = skip_val(p);
			}
			free(key);
			if (!p)
				goto fail;
			p = skip_ws(p);
			if (*p == ',')
				p = skip_ws(p + 1);
		}
		if (*p != '}')
			goto fail;
		p = skip_ws(p + 1);
		if (e.process_name && e.token_id > 0) {
			if (count == cap) {
				cap = cap ? cap * 2 : 256;
				arr = realloc(arr, cap * sizeof(*arr));
			}
			arr[count++] = e;
		} else {
			free(e.process_name);
			strlist_free(&e.dcaps);
			strlist_free(&e.perms);
			strlist_free(&e.acls);
		}
		if (*p == ',')
			p = skip_ws(p + 1);
	}
	*out_count = count;
	return arr;

fail:
	for (size_t i = 0; i < count; i++) {
		free(arr[i].process_name);
		strlist_free(&arr[i].dcaps);
		strlist_free(&arr[i].perms);
		strlist_free(&arr[i].acls);
	}
	free(arr);
	return NULL;
}

static char *read_file_all(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	if (sz <= 0 || sz > 16 * 1024 * 1024) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	char *buf = malloc((size_t)sz + 1);
	if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		free(buf);
		fclose(f);
		return NULL;
	}
	buf[sz] = 0;
	fclose(f);
	return buf;
}

int main(int argc, char **argv)
{
	const char *json_path = (argc > 1) ? argv[1] : JSON_PATH;
	const char *db_path = (argc > 2) ? argv[2] : DB_PATH;

	char *json = read_file_all(json_path);
	if (!json)
		return 0;

	struct stat ref;
	if (stat(db_path, &ref) != 0) {
		free(json);
		return 0; /* fresh boot: accesstoken_service will create the DB */
	}

	size_t n_entries = 0;
	struct NativeEntry *entries = parse_nativetoken(json, &n_entries);
	free(json);
	if (!entries || n_entries == 0) {
		klog("failed to parse %s", json_path);
		free(entries);
		return 0;
	}

	char label[256] = "";
	ssize_t ln = getxattr(db_path, "security.selinux", label, sizeof(label) - 1);
	label[ln > 0 ? ln : 0] = 0;

	sqlite3 *db = NULL;
	if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
		klog("open %s failed: %s", db_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		goto cleanup_entries;
	}
	sqlite3_busy_timeout(db, 3000);

	sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);

	/* Drop only stale native permissions (those belonging to existing native_token_info_table rows
	 * whose token_id or process_name no longer matches nativetoken.json), preserving all HAP tokens. */
	sqlite3_exec(db,
		     "CREATE TEMP TABLE cur_native(token_id INTEGER PRIMARY KEY, process_name TEXT)",
		     NULL, NULL, NULL);

	sqlite3_stmt *ins_cur = NULL;
	if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO cur_native(token_id, process_name) VALUES(?1, ?2)",
			       -1, &ins_cur, NULL) == SQLITE_OK) {
		for (size_t i = 0; i < n_entries; i++) {
			sqlite3_bind_int64(ins_cur, 1, entries[i].token_id);
			sqlite3_bind_text(ins_cur, 2, entries[i].process_name, -1, SQLITE_STATIC);
			sqlite3_step(ins_cur);
			sqlite3_reset(ins_cur);
		}
		sqlite3_finalize(ins_cur);
	}

	sqlite3_exec(db,
		     "DELETE FROM permission_state_table WHERE token_id IN ("
		     "  SELECT n.token_id FROM native_token_info_table n "
		     "  LEFT JOIN cur_native c ON n.token_id = c.token_id "
		     "  WHERE c.token_id IS NULL OR c.process_name != n.process_name"
		     ")",
		     NULL, NULL, NULL);
	sqlite3_exec(db, "DELETE FROM native_token_info_table", NULL, NULL, NULL);

	sqlite3_stmt *ins_nat = NULL, *ins_perm = NULL;
	sqlite3_prepare_v2(db,
			   "INSERT OR REPLACE INTO native_token_info_table"
			   "(token_id, process_name, token_version, token_attr, dcap, native_acls, apl)"
			   " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7)",
			   -1, &ins_nat, NULL);
	sqlite3_prepare_v2(db,
			   "INSERT OR IGNORE INTO permission_state_table"
			   "(token_id, permission_name, device_id, is_general, grant_state, grant_flag, timestamp)"
			   " VALUES(?1, ?2, '0', 1, 0, 4, ?3)",
			   -1, &ins_perm, NULL);

	int64_t now_ms = (int64_t)time(NULL) * 1000LL;
	int perm_added = 0;

	if (ins_nat && ins_perm) {
		for (size_t i = 0; i < n_entries; i++) {
			char *dcap = strlist_join(&entries[i].dcaps);
			char *acls = strlist_join(&entries[i].acls);
			sqlite3_bind_int64(ins_nat, 1, entries[i].token_id);
			sqlite3_bind_text(ins_nat, 2, entries[i].process_name, -1, SQLITE_STATIC);
			sqlite3_bind_int(ins_nat, 3, entries[i].version);
			sqlite3_bind_int(ins_nat, 4, entries[i].token_attr);
			sqlite3_bind_text(ins_nat, 5, dcap, -1, SQLITE_TRANSIENT);
			sqlite3_bind_text(ins_nat, 6, acls, -1, SQLITE_TRANSIENT);
			sqlite3_bind_int(ins_nat, 7, entries[i].apl);
			sqlite3_step(ins_nat);
			sqlite3_reset(ins_nat);
			free(dcap);
			free(acls);

			for (size_t j = 0; j < entries[i].perms.count; j++) {
				sqlite3_bind_int64(ins_perm, 1, entries[i].token_id);
				sqlite3_bind_text(ins_perm, 2, entries[i].perms.items[j], -1, SQLITE_STATIC);
				sqlite3_bind_int64(ins_perm, 3, now_ms);
				if (sqlite3_step(ins_perm) == SQLITE_DONE)
					perm_added += sqlite3_changes(db);
				sqlite3_reset(ins_perm);
			}
			for (size_t j = 0; j < entries[i].acls.count; j++) {
				sqlite3_bind_int64(ins_perm, 1, entries[i].token_id);
				sqlite3_bind_text(ins_perm, 2, entries[i].acls.items[j], -1, SQLITE_STATIC);
				sqlite3_bind_int64(ins_perm, 3, now_ms);
				if (sqlite3_step(ins_perm) == SQLITE_DONE)
					perm_added += sqlite3_changes(db);
				sqlite3_reset(ins_perm);
			}
		}
	}
	if (ins_nat)
		sqlite3_finalize(ins_nat);
	if (ins_perm)
		sqlite3_finalize(ins_perm);

	sqlite3_exec(db, "DROP TABLE IF EXISTS cur_native", NULL, NULL, NULL);
	sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
	sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, NULL);
	sqlite3_close(db);

	char side[600];
	fix_owner(db_path, &ref, label);
	snprintf(side, sizeof(side), "%s-wal", db_path);
	fix_owner(side, &ref, label);
	snprintf(side, sizeof(side), "%s-shm", db_path);
	fix_owner(side, &ref, label);
	snprintf(side, sizeof(side), "%s-journal", db_path);
	fix_owner(side, &ref, label);

	klog("synced %zu native tokens (+%d permission grants)", n_entries, perm_added);

cleanup_entries:
	for (size_t i = 0; i < n_entries; i++) {
		free(entries[i].process_name);
		strlist_free(&entries[i].dcaps);
		strlist_free(&entries[i].perms);
		strlist_free(&entries[i].acls);
	}
	free(entries);
	return 0;
}
