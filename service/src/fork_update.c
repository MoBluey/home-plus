/* A release is fixed by the two repositories, the installed inventory and the
 * confirmed version. No request from the launcher supplies a URL or digest. */
#include "fork_update.h"
#include "http_client.h"
#include "js.h"
#include "service.h"
#include "update_archive.h"
#include "update_worker.h"
#include "util.h"
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define UPSTREAM "pbalazaar/home-plus"
#define FORK "MoBluey/home-plus"
#define RELEASE "https://github.com/" FORK "/releases/download/upstream-v"
#define API "https://api.github.com/repos/"
#define MAX_MANIFEST (1024 * 1024)
#define MAX_PACKAGE (128 * 1024 * 1024)

static int hex(const char *s, size_t n)
{
    return strlen(s) == n && strspn(s, "0123456789" "abcdef") == n;
}

static int identity(const cJSON *info, const char *version)
{
    const cJSON *schema = js_get(info, "schemaVersion");
    const cJSON *src = js_get(info, "source"), *up = js_get(info, "upstream");
    const cJSON *bases = js_get(src, "bases");
    if (bases) {
        const char *prev = "";
        if (!cJSON_IsArray(bases) || !bases->child) return 0;
        const cJSON *base;
        cJSON_ArrayForEach(base, bases) {
            if (!cJSON_IsString(base) || !hex(base->valuestring, 40) || strcmp(prev, base->valuestring) >= 0) return 0;
            prev = base->valuestring;
        }
    }
    const char *tag = js_str(up, "tag");
    return cJSON_IsNumber(schema) && schema->valuedouble == 1 &&
           !strcmp(js_str(src, "repository"), FORK) && hex(js_str(src, "commit"), 40) &&
           hex(js_str(src, "base"), 40) && !strcmp(js_str(up, "repository"), UPSTREAM) &&
           !strcmp(js_str(up, "version"), version) && tag[0] == 'v' && !strcmp(tag + 1, version) &&
           hex(js_str(up, "commit"), 40) && cJSON_IsArray(js_get(info, "customisations"));
}

/* Translate build inventory to the same package paths used by rollback. */
static int installed(const char *app, const char *service, const char *version,
                     char digest[65], char source[41])
{
    char file[1200], pkg[1200];
    snprintf(file, sizeof file, "%s/update-info.json", app);
    snprintf(pkg, sizeof pkg, "%s/../../packages/" NATIVE_ID, app);
    const char *dirs[] = {app, service, env_str("HOMEPLUS_PACKAGE_DIR", pkg)};
    size_t len;
    char *data = read_file_all(file, MAX_MANIFEST, &len);
    if (!data) return 0;
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int n;
    if (!EVP_Digest(data, len, hash, &n, EVP_sha256(), NULL) || n != 32) {
        free(data);
        return 0;
    }
    hex_encode(hash, n, digest);
    cJSON *info = js_parse(data, len), *expected = cJSON_CreateObject();
    free(data);
    const cJSON *files = js_get(info, "fileHashes"), *item;
    int ok = 0;
    if (!expected || !identity(info, version) || !cJSON_IsTrue(js_get(info, "customised")) ||
        !cJSON_IsTrue(js_get(info, "updater")) || !cJSON_IsObject(files) ||
        !cJSON_AddStringToObject(expected, "usr/palm/applications/" NATIVE_ID "/update-info.json", digest)) goto done;
    cJSON_ArrayForEach(item, files) {
        const char *key = item->string, *root;
        if (!key || !cJSON_IsString(item) || !hex(item->valuestring, 64)) goto done;
        if (!strncmp(key, "application/", 12)) root = "usr/palm/applications/" NATIVE_ID;
        else if (!strncmp(key, "service/", 8)) root = "usr/palm/services/" DEFAULT_SVC_ID;
        else if (!strncmp(key, "package/", 8)) root = "usr/palm/packages/" NATIVE_ID;
        else goto done;
        char name[1024];
        if (snprintf(name, sizeof name, "%s%s", root, strchr(key, '/')) >= (int)sizeof name ||
            js_get(expected, name) || !cJSON_AddStringToObject(expected, name, item->valuestring)) goto done;
    }
    if (!js_get(files, "application/homeplus") || !js_get(files, "service/homeplus-service") ||
        !js_get(files, "package/packageinfo.json") || update_archive_verify(expected, dirs, NULL)) goto done;
    strcpy(source, js_str(js_get(info, "source"), "commit"));
    ok = 1;
done:
    cJSON_Delete(info);
    cJSON_Delete(expected);
    return ok;
}

typedef struct { FILE *file; int writing; size_t bytes; } Download;

static int headers(int status, const HttpRespHeader *h, size_t n, int64_t len, void *ctx)
{
    (void)h; (void)n; (void)len;
    ((Download *)ctx)->writing = status == 200;
    return 0;
}

static int chunk(const void *data, size_t n, void *ctx)
{
    Download *d = ctx;
    if (!d->writing) return 0;
    d->bytes += n;
    return fwrite(data, 1, n, d->file) != n;
}

static int fetch(WorkTask *task, const char *url, size_t cap, Download *d, cJSON **json)
{
    char next[URL_MAX];
    for (int i = 0; i < 4 && !work_is_cancelled(task); i++) {
        ParsedUrl p;
        if (url_parse(url, &p) || strcmp(p.scheme, "https") || p.userinfo[0] ||
            url_effective_port(&p) != 443 ||
            (strcmp(p.host, "github.com") && strcmp(p.host, "api.github.com") &&
             strcmp(p.host, "release-assets.githubusercontent.com") && strcmp(p.host, "objects.githubusercontent.com"))) break;
        HttpClientReq req = { .url = url, .block_local = 1, .timeout_ms = 10000,
            .deadline_ms = d ? 120000 : 15000, .max_body_bytes = cap,
            .on_headers = d ? headers : NULL, .on_chunk = d ? chunk : NULL, .stream_ctx = d };
        HttpClientResp resp;
        int rc = http_fetch(&req, task, &resp);
        int status = resp.status;
        const char *location = http_resp_header(&resp, "location");
        if (!rc && status == 200) {
            if (json && resp.body) *json = js_parse(resp.body, resp.body_len);
            http_client_resp_free(&resp);
            return 0;
        }
        int follow = !rc && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)
                     && location && strlen(location) < sizeof next;
        if (follow) strcpy(next, location);
        http_client_resp_free(&resp);
        if (!follow) break;
        url = next;
    }
    return -1;
}

static int upstream_tag(WorkTask *task, const char *version, const char *commit)
{
    char url[256];
    snprintf(url, sizeof url, API UPSTREAM "/git/ref/tags/v%s", version);
    for (int i = 0; i < 4; i++) {
        cJSON *ref = NULL;
        fetch(task, url, MAX_MANIFEST, NULL, &ref);
        const cJSON *object = js_get(ref, "object");
        const char *type = js_str(object, "type"), *sha = js_str(object, "sha");
        int ok = !strcmp(type, "commit") && !strcmp(sha, commit);
        int tag = !strcmp(type, "tag") && hex(sha, 40);
        if (tag) snprintf(url, sizeof url, API UPSTREAM "/git/tags/%s", sha);
        cJSON_Delete(ref);
        if (!tag) return ok;
    }
    return 0;
}

/* Only a newer build of the same fork revision or a descendant qualifies. */
static int includes_source(WorkTask *task, const char *old, const char *candidate)
{
    if (!strcmp(old, candidate)) return 1;
    char url[256];
    snprintf(url, sizeof url, API FORK "/compare/%s...%s?per_page=1", old, candidate);
    cJSON *info = NULL;
    fetch(task, url, MAX_MANIFEST, NULL, &info);
    int ok = !strcmp(js_str(info, "status"), "ahead") &&
             !strcmp(js_str(js_get(info, "merge_base_commit"), "sha"), old);
    cJSON_Delete(info);
    return ok;
}

void fork_check(WorkTask *task, const char *app, const char *service,
                const char *current, const char *version, ForkUpdate *r)
{
    char old[41], url[512];
    r->status = FORK_UNKNOWN;
    if (!installed(app, service, current, r->installed, old)) return;
    r->status = FORK_UNAVAILABLE;
    snprintf(url, sizeof url, RELEASE "%s/" NATIVE_ID ".update.json", version);
    cJSON *info = NULL;
    fetch(task, url, MAX_MANIFEST, NULL, &info);
    const cJSON *artifact = js_get(info, "artifact"), *size = js_get(artifact, "size");
    const char *status = js_str(info, "status"), *sha = js_str(artifact, "sha256");
    const char *source = js_str(js_get(info, "source"), "commit");
    const char *upstream = js_str(js_get(info, "upstream"), "commit");
    if (!identity(info, version) || !cJSON_IsArray(js_get(info, "conflicts")) ||
        !upstream_tag(task, version, upstream)) goto done;
    if (!strcmp(status, "conflict")) r->status = FORK_CONFLICT;
    if (!strcmp(status, "failed")) r->status = FORK_FAILED;
    if (strcmp(status, "ready") || cJSON_GetArraySize(js_get(info, "conflicts")) || !hex(sha, 64) || strcmp(js_str(artifact, "version"), version) ||
        !cJSON_IsNumber(size) || !(size->valuedouble >= 1 && size->valuedouble <= MAX_PACKAGE) ||
        size->valuedouble != (size_t)size->valuedouble) goto done;
    snprintf(url, sizeof url, RELEASE "%s/" NATIVE_ID "_%s_%.12s_%.12s_all.ipk", version, version, source, sha);
    if (strcmp(js_str(artifact, "url"), url) || !includes_source(task, old, source)) goto done;
    snprintf(r->version, sizeof r->version, "%s", version);
    strcpy(r->url, url);
    strcpy(r->sha256, sha);
    strcpy(r->source, source);
    strcpy(r->upstream, upstream);
    r->size = (size_t)size->valuedouble;
    r->status = FORK_READY;
done:
    cJSON_Delete(info);
}

int fork_install(WorkTask *task, const ForkUpdate *a, const ForkUpdate *b,
                 const char *app, const char *service, const char *current, char **error)
{
    if (a->status != FORK_READY || b->status != FORK_READY || a->size != b->size ||
        strcmp(a->url, b->url) || strcmp(a->sha256, b->sha256) || strcmp(a->version, b->version) ||
        strcmp(a->installed, b->installed) || strcmp(a->source, b->source) || strcmp(a->upstream, b->upstream)) return -1;
    char tmp[4096], hash[65];
    if (snprintf(tmp, sizeof tmp, "%s/update-XXXXXX", config_dir_path()) >= (int)sizeof tmp) return -1;
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    FILE *file = fdopen(fd, "wb");
    int rc = -1;
    if (file) {
        Download d = { .file = file };
        int result = fetch(task, b->url, b->size, &d, NULL);
        char local[65], source[41];
        if (!fclose(file) && !result && d.bytes == b->size && !update_archive_hash(tmp, hash) &&
            !strcmp(hash, b->sha256) && installed(app, service, current, local, source) &&
            !strcmp(local, b->installed) && !work_is_cancelled(task))
            rc = update_worker_start(tmp, hash, b->version, b->url, error);
    } else close(fd);
    unlink(tmp);
    return rc;
}
