#include "update_archive.h"
#include "lang.h"
#include "service.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define LIMIT (256u * 1024u * 1024u)
static const char *roots[]
    = { "usr/palm/applications/" NATIVE_ID, "usr/palm/services/" DEFAULT_SVC_ID, "usr/palm/packages/" NATIVE_ID };
static int fail(char **error, const char *s)
{
    if (error && !*error)
        *error = strdup(s);
    return -1;
}
static const char *str(const cJSON *o, const char *k)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, k));
    return s ? s : "";
}
static int digest(const void *data, size_t n, char hash[65])
{
    unsigned char out[32];
    unsigned int len = 0;
    if (!EVP_Digest(data, n, out, &len, EVP_sha256(), NULL) || len != 32)
        return -1;
    hex_encode(out, 32, hash);
    return 0;
}
int update_archive_hash(const char *file, char hash[65])
{
    size_t n;
    char *data = read_file_all(file, LIMIT, &n);
    if (!data)
        return -1;
    int rc = digest(data, n, hash);
    free(data);
    return rc;
}
static int safe(const char *s)
{
    if (!*s || *s == '/')
        return 0;
    const char *start = s;
    for (;; s++) {
        unsigned char c = *s;
        if (c && (c < 32 || c == 127 || c == '\\'))
            return 0;
        if (c == '/' || !c) {
            size_t n = (size_t)(s - start);
            if (!n || (n == 1 && *start == '.') || (n == 2 && start[0] == '.' && start[1] == '.'))
                return 0;
            start = s + 1;
        }
        if (!c)
            return 1;
    }
}
static int under(const char *path, const char *base)
{
    size_t n = strlen(base);
    return !strncmp(path, base, n) && (path[n] == '/' || !path[n]);
}
static int number(const char *s, size_t n, unsigned base, size_t *value)
{
    *value = 0;
    int ended = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned c = (unsigned char)s[i];
        if (!c || c == ' ') {
            if (*value || !c)
                ended = 1;
            continue;
        }
        if (ended || c < '0' || c >= '0' + base || *value > (LIMIT - (c - '0')) / base)
            return -1;
        *value = *value * base + c - '0';
    }
    return 0;
}
static int gzip_data(const void *data, size_t n, StrBuf *out, int compress)
{
    z_stream z = { 0 };
    int rc = compress ? deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY)
                      : inflateInit2(&z, 31);
    if (rc != Z_OK)
        return -1;
    z.next_in = (unsigned char *)data;
    z.avail_in = (uInt)n;
    do {
        unsigned char buf[32768];
        z.next_out = buf;
        z.avail_out = sizeof buf;
        rc = compress ? deflate(&z, Z_FINISH) : inflate(&z, Z_NO_FLUSH);
        size_t got = sizeof buf - z.avail_out;
        if (out->len > LIMIT - got || sb_append(out, buf, got) < 0) {
            rc = Z_MEM_ERROR;
            break;
        }
    } while (rc == Z_OK);
    int ok = rc == Z_STREAM_END && !z.avail_in;
    if (compress)
        deflateEnd(&z);
    else
        inflateEnd(&z);
    return ok ? 0 : -1;
}
/* A validated package's expanded footprint, including headers, conservatively budgets disk space. */
int update_archive_bytes(const char *file, size_t *bytes)
{
    size_t n;
    char *data = read_file_all(file, LIMIT, &n);
    int rc = -1;
    if (!data || n < 8 || memcmp(data, "!<arch>\n", 8))
        goto end;
    for (size_t at = 8; at + 60 <= n;) {
        size_t size;
        if (number(data + at + 48, 10, 10, &size) || size > n - at - 60)
            break;
        if (!memcmp(data + at, "data.tar.gz", 11)) {
            StrBuf tar = { 0 };
            if (!gzip_data(data + at + 60, size, &tar, 0)) {
                *bytes = tar.len;
                rc = 0;
            }
            sb_free(&tar);
            break;
        }
        at += 60 + size + size % 2;
    }
end:
    free(data);
    return rc;
}
static int tar_add(StrBuf *tar, const char *path, const void *data, size_t n, mode_t mode)
{
    unsigned char h[512] = { 0 }, zeros[512] = { 0 };
    size_t len = strlen(path);
    if (!safe(path) || n > LIMIT - 1024 || tar->len > LIMIT - n - 1024)
        return -1;
    if (len <= 100)
        memcpy(h, path, len);
    else {
        const char *slash = strrchr(path, '/');
        if (!slash || slash - path > 155 || strlen(slash + 1) > 100)
            return -1;
        memcpy(h, slash + 1, strlen(slash + 1));
        memcpy(h + 345, path, (size_t)(slash - path));
    }
    snprintf((char *)h + 100, 8, "%07o", mode & 0777);
    snprintf((char *)h + 108, 8, "%07o", 0);
    snprintf((char *)h + 116, 8, "%07o", 0);
    snprintf((char *)h + 124, 12, "%011lo", (unsigned long)n);
    snprintf((char *)h + 136, 12, "%011o", 0);
    memset(h + 148, ' ', 8);
    h[156] = '0';
    memcpy(h + 257,
        "ustar\0"
        "00",
        8);
    unsigned sum = 0;
    for (size_t i = 0; i < 512; i++)
        sum += h[i];
    snprintf((char *)h + 148, 7, "%06o", sum);
    h[155] = ' ';
    return sb_append(tar, h, 512) || sb_append(tar, data, n) || sb_append(tar, zeros, (512 - n % 512) % 512) ? -1 : 0;
}
static int tar_end(StrBuf *tar)
{
    unsigned char z[1024] = { 0 };
    return sb_append(tar, z, sizeof z);
}
static int skipped(int root, const char *rel, const char *path, const struct stat *st)
{
    if (root != 0)
        return 0;
    if (!strcmp(rel, "api-token") || !strcmp(rel, "language") || !strcmp(rel, ".config/pulse/cookie"))
        return S_ISREG(st->st_mode) ? 1 : -1;
    if (S_ISLNK(st->st_mode) && !strncmp(rel, "qml-", 4) && !strchr(rel, '/')) {
        char to[16];
        ssize_t n = readlink(path, to, sizeof to);
        int suffix = rel[4] != 0;
        for (const char *p = rel + 4; *p; p++)
            if (!(*p >= 'a' && *p <= 'z') && !(*p >= '0' && *p <= '9'))
                suffix = 0;
        if (suffix && n == 3 && !memcmp(to, "qml", 3))
            return 1;
    }
    return 0;
}
static int walk(const char *dir, const char *rel, int root, StrBuf *tar, cJSON *inventory, size_t *total)
{
    char path[4096], name[4096];
    struct stat st;
    if (snprintf(path, sizeof path, "%s%s%s", dir, *rel ? "/" : "", rel) >= (int)sizeof path || lstat(path, &st))
        return -1;
    int skip = skipped(root, rel, path, &st);
    if (skip)
        return skip > 0 ? 0 : -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d)
            return -1;
        struct dirent *e;
        int rc = 0;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            char child[4096];
            if (snprintf(child, sizeof child, "%s%s%s", rel, *rel ? "/" : "", e->d_name) >= (int)sizeof child
                || walk(dir, child, root, tar, inventory, total)) {
                rc = -1;
                break;
            }
        }
        closedir(d);
        return rc;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || (unsigned long long)st.st_size > LIMIT - *total
        || (st.st_mode & 07000))
        return -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat opened, after;
    if (fd < 0)
        return -1;
    if (fstat(fd, &opened) || !S_ISREG(opened.st_mode) || opened.st_dev != st.st_dev || opened.st_ino != st.st_ino
        || opened.st_size != st.st_size) {
        close(fd);
        return -1;
    }
    size_t n = (size_t)st.st_size, at = 0;
    char *data = malloc(n + 1);
    if (!data) {
        close(fd);
        return -1;
    }
    while (at < n) {
        ssize_t got = read(fd, data + at, n - at);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0) {
            free(data);
            close(fd);
            return -1;
        }
        at += (size_t)got;
    }
    int changed = fstat(fd, &after) || after.st_size != st.st_size || after.st_mtime != st.st_mtime
        || after.st_ctime != st.st_ctime;
    close(fd);
    if (changed) {
        free(data);
        return -1;
    }
    data[n] = 0;
    *total += n;
    int rc = snprintf(name, sizeof name, "%s/%s", roots[root], rel) >= (int)sizeof name ? -1 : 0;
    char hash[65];
    if (!rc && (digest(data, n, hash) || (tar && tar_add(tar, name, data, n, st.st_mode))))
        rc = -1;
    if (!rc && !cJSON_AddStringToObject(inventory, name, hash))
        rc = -1;
    free(data);
    return rc;
}
int update_archive_installed_bytes(const char *const dirs[3], size_t *bytes)
{
    cJSON *inventory = cJSON_CreateObject();
    *bytes = 0;
    int rc = 0;
    for (int i = 0; i < 3; i++)
        if (!inventory || walk(dirs[i], "", i, NULL, inventory, bytes)) {
            rc = -1;
            break;
        }
    cJSON_Delete(inventory);
    return rc;
}
static cJSON *snapshot(const char *const dirs[3], StrBuf *tar)
{
    cJSON *o = cJSON_CreateObject();
    size_t total = 0;
    for (int i = 0; i < 3; i++)
        if (!o || walk(dirs[i], "", i, tar, o, &total)) {
            cJSON_Delete(o);
            return NULL;
        }
    return o;
}
int update_archive_verify(const cJSON *inventory, const char *const dirs[3], char **error)
{
    cJSON *now = snapshot(dirs, NULL);
    int ok = now && cJSON_Compare(now, inventory, 1);
    cJSON_Delete(now);
    return ok ? 0 : fail(error, tn("Installed payload does not match its verified package"));
}
static int ar_add(StrBuf *ar, const char *name, const StrBuf *data)
{
    char h[61];
    int n = snprintf(
        h, sizeof h, "%-16s%-12s%-6s%-6s%-8s%-10lu`\n", name, "0", "0", "0", "100644", (unsigned long)data->len);
    if (n != 60 || sb_append(ar, h, 60) || sb_append(ar, data->data, data->len))
        return -1;
    return data->len % 2 ? sb_putc(ar, '\n') : 0;
}
int update_archive_backup(const char *file, const char *const dirs[3], const char *version, char **error)
{
    StrBuf tar = { 0 }, ctrl = { 0 }, gz = { 0 }, cgz = { 0 }, ar = { 0 }, text = { 0 };
    int rc = -1;
    cJSON *inv = snapshot(dirs, &tar);
    if (!inv || tar_end(&tar) || gzip_data(tar.data, tar.len, &gz, 1))
        goto end;
    if (sb_printf(
            &text, "Package: " NATIVE_ID "\nVersion: %s\nArchitecture: all\nwebOS-Package-Format-Version: 2\n", version)
        || tar_add(&ctrl, "control", text.data, text.len, 0644) || tar_end(&ctrl)
        || gzip_data(ctrl.data, ctrl.len, &cgz, 1))
        goto end;
    StrBuf deb = { .data = "2.0\n", .len = 4 };
    if (sb_puts(&ar, "!<arch>\n") || ar_add(&ar, "debian-binary", &deb) || ar_add(&ar, "control.tar.gz", &cgz)
        || ar_add(&ar, "data.tar.gz", &gz) || write_file_durable(file, ar.data, ar.len, 0600))
        goto end;
    cJSON *checked = update_archive_inspect(file, version, error);
    if (checked && cJSON_Compare(checked, inv, 1) && !update_archive_verify(checked, dirs, error))
        rc = 0;
    cJSON_Delete(checked);
end:
    cJSON_Delete(inv);
    sb_free(&tar);
    sb_free(&ctrl);
    sb_free(&gz);
    sb_free(&cgz);
    sb_free(&ar);
    sb_free(&text);
    return rc ? fail(error, tn("Cannot create and verify the recovery package")) : 0;
}
/* Values point into the inflated tar for inspection; no paths are ever extracted. */
static cJSON *tar_read(StrBuf *tar, int control, cJSON **identities)
{
    cJSON *inv = cJSON_CreateObject(), *seen = cJSON_CreateObject();
    size_t at = 0;
    int ended = 0;
    while (at + 512 <= tar->len) {
        unsigned char *h = (unsigned char *)tar->data + at;
        at += 512;
        unsigned sum = 0;
        for (size_t i = 0; i < 512; i++)
            sum += h[i];
        if (!sum) {
            ended = 1;
            break;
        }
        size_t checksum, n, mode;
        if (number((char *)h + 148, 8, 8, &checksum) || number((char *)h + 124, 12, 8, &n)
            || number((char *)h + 100, 8, 8, &mode))
            goto bad;
        sum = 0;
        for (size_t i = 0; i < 512; i++)
            sum += i >= 148 && i < 156 ? ' ' : h[i];
        int dir = h[156] == '5';
        if (sum != checksum || (h[156] && h[156] != '0' && !dir) || mode & 07000 || n > tar->len - at || (dir && n))
            goto bad;
        char name[257], base[101], prefix[156];
        memcpy(base, h, 100);
        base[100] = 0;
        memcpy(prefix, h + 345, 155);
        prefix[155] = 0;
        snprintf(name, sizeof name, "%s%s%s", prefix, *prefix ? "/" : "", base);
        if (!strncmp(name, "./", 2))
            memmove(name, name + 2, strlen(name + 2) + 1);
        size_t len = strlen(name);
        if (len && name[len - 1] == '/')
            name[--len] = 0;
        if ((!*name || !strcmp(name, ".")) && dir)
            continue;
        if (!safe(name) || cJSON_HasObjectItem(seen, name))
            goto bad;
        for (const cJSON *entry = seen->child; entry; entry = entry->next) {
            if ((under(name, entry->string) && !cJSON_IsTrue(entry)) || (!dir && under(entry->string, name)))
                goto bad;
        }
        cJSON_AddBoolToObject(seen, name, dir);
        int allowed = control ? !strcmp(name, "control") : 0;
        for (int i = 0; !control && i < 3; i++)
            if (under(name, roots[i]) || (dir && under(roots[i], name)))
                allowed = 1;
        if (!allowed)
            goto bad;
        if (!dir) {
            char hash[65];
            if (digest(tar->data + at, n, hash) || !cJSON_AddStringToObject(inv, name, hash))
                goto bad;
            if (control || ends_with(name, "/appinfo.json") || ends_with(name, "/services.json")
                || ends_with(name, "/packageinfo.json")) {
                char *copy = strndup(tar->data + at, n);
                if (!copy)
                    goto bad;
                if (strlen(copy) != n) {
                    free(copy);
                    goto bad;
                }
                cJSON *value = control ? cJSON_CreateString(copy) : cJSON_ParseWithOpts(copy, NULL, 1);
                free(copy);
                if (!value)
                    goto bad;
                cJSON_AddItemToObject(*identities, name, value);
            }
        }
        at += ((n + 511) / 512) * 512;
        if (at > tar->len)
            goto bad;
    }
    if (!ended)
        goto bad;
    for (; at < tar->len; at++)
        if (tar->data[at])
            goto bad;
    cJSON_Delete(seen);
    return inv;
bad:
    cJSON_Delete(inv);
    cJSON_Delete(seen);
    return NULL;
}
static cJSON *inspect(const char *file, const char *version, int require_home, char **error)
{
    size_t n;
    char *data = read_file_all(file, LIMIT, &n);
    StrBuf ctrl = { 0 }, tar = { 0 };
    cJSON *ids = cJSON_CreateObject(), *ci = NULL, *inv = NULL;
    unsigned seen = 0;
    if (!data || n < 8 || memcmp(data, "!<arch>\n", 8))
        goto bad;
    for (size_t at = 8; at < n;) {
        if (n - at < 60 || memcmp(data + at + 58, "`\n", 2))
            goto bad;
        char name[17];
        memcpy(name, data + at, 16);
        name[16] = 0;
        size_t len = strlen(name);
        while (len && (name[len - 1] == ' ' || name[len - 1] == '/'))
            name[--len] = 0;
        size_t size;
        if (number(data + at + 48, 10, 10, &size))
            goto bad;
        at += 60;
        if (size > n - at)
            goto bad;
        unsigned bit = !strcmp(name, "debian-binary") ? 1
            : !strcmp(name, "control.tar.gz")         ? 2
            : !strcmp(name, "data.tar.gz")            ? 4
                                                      : 0;
        if (!bit || (seen & bit))
            goto bad;
        seen |= bit;
        if (bit == 1 ? (size != 4 || memcmp(data + at, "2.0\n", 4))
                     : gzip_data(data + at, size, bit == 2 ? &ctrl : &tar, 0))
            goto bad;
        at += size + size % 2;
        if (at > n)
            goto bad;
    }
    if (seen != 7 || !(ci = tar_read(&ctrl, 1, &ids)))
        goto bad;
    const char *control = str(ids, "control");
    cJSON *fields = cJSON_CreateObject();
    char *lines = strdup(control), *save = NULL;
    if (!lines || !fields) {
        free(lines);
        cJSON_Delete(fields);
        goto bad;
    }
    for (char *line = strtok_r(lines, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *colon = strchr(line, ':');
        if (!colon) {
            free(lines);
            cJSON_Delete(fields);
            goto bad;
        }
        *colon++ = 0;
        while (*colon == ' ')
            colon++;
        if (cJSON_HasObjectItem(fields, line)) {
            free(lines);
            cJSON_Delete(fields);
            goto bad;
        }
        cJSON_AddStringToObject(fields, line, colon);
    }
    int valid = !strcmp(str(fields, "Package"), NATIVE_ID) && !strcmp(str(fields, "Version"), version)
        && !strcmp(str(fields, "Architecture"), "all");
    free(lines);
    cJSON_Delete(fields);
    if (!valid || !(inv = tar_read(&tar, 0, &ids)))
        goto bad;
    const cJSON *app = cJSON_GetObjectItemCaseSensitive(ids, "usr/palm/applications/" NATIVE_ID "/appinfo.json");
    const cJSON *svc = cJSON_GetObjectItemCaseSensitive(ids, "usr/palm/services/" DEFAULT_SVC_ID "/services.json");
    const cJSON *pkg = cJSON_GetObjectItemCaseSensitive(ids, "usr/palm/packages/" NATIVE_ID "/packageinfo.json");
    const cJSON *services = cJSON_GetObjectItemCaseSensitive(pkg, "services");
    if (strcmp(str(app, "id"), NATIVE_ID) || strcmp(str(app, "version"), version)
        || strcmp(str(app, "main"), "homeplus") || strcmp(str(app, "type"), "native")
        || strcmp(str(svc, "id"), DEFAULT_SVC_ID) || strcmp(str(svc, "engine"), "native")
        || strcmp(str(svc, "executable"), "homeplus-service") || strcmp(str(pkg, "id"), NATIVE_ID)
        || strcmp(str(pkg, "app"), NATIVE_ID) || strcmp(str(pkg, "version"), version)
        || cJSON_GetArraySize(services) != 1 || !cJSON_IsString(cJSON_GetArrayItem(services, 0))
        || strcmp(cJSON_GetArrayItem(services, 0)->valuestring, DEFAULT_SVC_ID)
        || !cJSON_HasObjectItem(inv, "usr/palm/applications/" NATIVE_ID "/homeplus")
        || !cJSON_HasObjectItem(inv, "usr/palm/services/" DEFAULT_SVC_ID "/homeplus-service"))
        goto bad;
    if (require_home) {
        const cJSON *category = cJSON_GetObjectItemCaseSensitive(app, "appCategory");
        int home = 0;
        for (const cJSON *v = cJSON_IsArray(category) ? category->child : NULL; v; v = v->next)
            if (cJSON_IsString(v) && !strcmp(v->valuestring, "home"))
                home = 1;
        if (!home) {
            fail(error, tn("This package cannot preserve the requested default Home app"));
            goto bad;
        }
    }
    goto end;
bad:
    cJSON_Delete(inv);
    inv = NULL;
    fail(error, tn("Package is not a supported native Home+ IPK"));
end:
    free(data);
    cJSON_Delete(ids);
    cJSON_Delete(ci);
    sb_free(&ctrl);
    sb_free(&tar);
    return inv;
}

cJSON *update_archive_inspect(const char *file, const char *version, char **error)
{
    return inspect(file, version, 0, error);
}
int update_archive_home(const char *file, const char *version, char **error)
{
    cJSON *inventory = inspect(file, version, 1, error);
    int ok = inventory != NULL;
    cJSON_Delete(inventory);
    return ok ? 0 : -1;
}
