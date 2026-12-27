/* Public metadata from provider pages. The content ID is used only to build a
 * fixed provider URL; the page is never allowed to choose an address or title. */
#include "provider_details.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "http_client.h"
#include "js.h"
#include "util.h"

#define PROVIDER_CACHE_MS (12LL * 3600LL * 1000LL)
#define PROVIDER_RETRY_MS (5LL * 60LL * 1000LL)
#define PROVIDER_TIMEOUT_MS 4000
#define PROVIDER_MAX_PAGE (3u * 1024u * 1024u)
#define PROVIDER_CACHE_MAX 256

typedef struct ProviderCache {
    char *key;
    int64_t at;
    cJSON *value; /* NULL is a cached miss */
    struct ProviderCache *next;
} ProviderCache;

typedef struct ProviderWaiter {
    ProviderDetailsReqId id;
    ProviderDetailsCb cb;
    void *ctx;
    int cancelled;
    struct ProviderWaiter *next;
} ProviderWaiter;

typedef struct ProviderJob {
    ProviderDetails *owner;
    char *key;
    char *app_id;
    char *app_title;
    char *title;
    char *id;
    cJSON *card;
    int stan_year;
    WorkId active_work;
    TmdbReqId tmdb_req;
    int tmdb_call_active;
    int tmdb_called;
    cJSON *tmdb_pending;
    ProviderWaiter *waiters;
    struct ProviderJob *next;
} ProviderJob;

struct ProviderDetails {
    Loop *loop;
    WorkPool *work;
    Tmdb *tmdb;
    TmdbTvRegionFn region;
    void *region_ctx;
    TmdbReqId (*tmdb_lookup)(const char *, const char *, int, TmdbJsonCb, void *, void *);
    void (*tmdb_cancel)(TmdbReqId, void *);
    void *tmdb_hook_ctx;

    ProviderCache *cache;
    size_t cache_size;
    ProviderJob *jobs;
    ProviderDetailsReqId next_id;
    int refs;
    int destroyed;
};

static const char *find_ci(const char *s, const char *needle)
{
    if (!s || !needle || !needle[0]) return s;
    size_t n = strlen(needle);
    for (; *s; s++) if (strncasecmp(s, needle, n) == 0) return s;
    return NULL;
}

static char *normalised(const char *s)
{
    StrBuf out;
    sb_init(&out);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) {
            char c = (char)*p;
            if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
            sb_putc(&out, c);
        }
    }
    return sb_take(&out);
}

static int append_codepoint(StrBuf *out, unsigned long cp)
{
    if (cp == 0 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return -1;
    if (cp < 0x80) return sb_putc(out, (char)cp);
    if (cp < 0x800) {
        return sb_putc(out, (char)(0xc0 | (cp >> 6))) || sb_putc(out, (char)(0x80 | (cp & 0x3f))) ? -1 : 0;
    }
    if (cp < 0x10000) {
        return sb_putc(out, (char)(0xe0 | (cp >> 12))) ||
               sb_putc(out, (char)(0x80 | ((cp >> 6) & 0x3f))) ||
               sb_putc(out, (char)(0x80 | (cp & 0x3f))) ? -1 : 0;
    }
    return sb_putc(out, (char)(0xf0 | (cp >> 18))) ||
           sb_putc(out, (char)(0x80 | ((cp >> 12) & 0x3f))) ||
           sb_putc(out, (char)(0x80 | ((cp >> 6) & 0x3f))) ||
           sb_putc(out, (char)(0x80 | (cp & 0x3f))) ? -1 : 0;
}

static int hex_entity(const char *s, size_t len, unsigned long *cp)
{
    if (len < 2 || s[0] != '#') return -1;
    int base = 10;
    size_t i = 1;
    if (i < len && (s[i] == 'x' || s[i] == 'X')) base = 16, i++;
    if (i == len) return -1;
    unsigned long n = 0;
    for (; i < len; i++) {
        int d = base == 16 ? hex_digit(s[i]) : (s[i] >= '0' && s[i] <= '9' ? s[i] - '0' : -1);
        if (d < 0 || n > (0x10fffful - (unsigned)d) / (unsigned)base) return -1;
        n = n * (unsigned)base + (unsigned)d;
    }
    *cp = n;
    return 0;
}

static char *decode_html(const char *s)
{
    StrBuf out;
    sb_init(&out);
    for (size_t i = 0; s && s[i]; i++) {
        if (s[i] != '&') {
            if (sb_putc(&out, s[i]) < 0) goto oom;
            continue;
        }
        const char *semi = strchr(s + i + 1, ';');
        size_t len = semi ? (size_t)(semi - (s + i + 1)) : 0;
        const char *named = NULL;
        if (semi && len <= 16) {
            if (len == 3 && strncasecmp(s + i + 1, "amp", 3) == 0) named = "&";
            else if (len == 4 && strncasecmp(s + i + 1, "quot", 4) == 0) named = "\"";
            else if (len == 4 && strncasecmp(s + i + 1, "apos", 4) == 0) named = "'";
            else if (len == 2 && strncasecmp(s + i + 1, "lt", 2) == 0) named = "<";
            else if (len == 2 && strncasecmp(s + i + 1, "gt", 2) == 0) named = ">";
            if (named) {
                if (sb_puts(&out, named) < 0) goto oom;
                i = (size_t)(semi - s);
                continue;
            }
            if (s[i + 1] == '#') {
                unsigned long cp;
                if (hex_entity(s + i + 1, len, &cp) == 0 && append_codepoint(&out, cp) == 0) {
                    i = (size_t)(semi - s);
                    continue;
                }
            }
        }
        if (sb_putc(&out, '&') < 0) goto oom;
    }
    return sb_take(&out);
oom:
    sb_free(&out);
    return NULL;
}

/* JS's clean(): collapse whitespace, trim, and cap at 1000 UTF-8 bytes. */
static char *clean_text(const char *s)
{
    char *decoded = decode_html(s ? s : "");
    if (!decoded) return NULL;
    StrBuf out;
    sb_init(&out);
    int space = 0;
    for (size_t i = 0; decoded[i]; ) {
        size_t w = js_space(decoded + i);
        if (!w && isspace((unsigned char)decoded[i])) w = 1;
        if (w) {
            space = out.len != 0;
            i += w;
            continue;
        }
        if (space) {
            if (sb_putc(&out, ' ') < 0) goto oom;
            space = 0;
        }
        size_t wch = 1;
        unsigned char c = (unsigned char)decoded[i];
        if (c >= 0xc0) wch = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (i + wch > strlen(decoded)) wch = 1;
        if (out.len + wch > 1000) break;
        if (sb_append(&out, decoded + i, wch) < 0) goto oom;
        i += wch;
    }
    free(decoded);
    return sb_take(&out);
oom:
    free(decoded);
    sb_free(&out);
    return NULL;
}

static char *tag_text(const char *html, const char *tag)
{
    char open[32];
    snprintf(open, sizeof open, "<%s", tag);
    const char *p = find_ci(html, open);
    if (!p || (isalnum((unsigned char)p[strlen(open)]) || p[strlen(open)] == '_')) return strdup("");
    const char *gt = strchr(p, '>');
    if (!gt) return strdup("");
    char close[32];
    snprintf(close, sizeof close, "</%s", tag);
    const char *end = find_ci(gt + 1, close);
    if (!end) return strdup("");
    const char *close_gt = strchr(end, '>');
    if (!close_gt) return strdup("");
    size_t n = (size_t)(end - (gt + 1));
    char *raw = malloc(n + 1);
    if (!raw) return NULL;
    memcpy(raw, gt + 1, n);
    raw[n] = '\0';
    char *out = clean_text(raw);
    free(raw);
    return out ? out : strdup("");
}

static char *attr_value(const char *start, const char *end, const char *name)
{
    size_t nl = strlen(name);
    for (const char *p = start; p + nl < end; p++) {
        if ((p == start || !isalnum((unsigned char)p[-1])) && strncasecmp(p, name, nl) == 0) {
            const char *q = p + nl;
            while (q < end && isspace((unsigned char)*q)) q++;
            if (q >= end || *q != '=') continue;
            q++;
            while (q < end && isspace((unsigned char)*q)) q++;
            if (q >= end || (*q != '\'' && *q != '"')) continue;
            char quote = *q++;
            const char *v = q;
            while (q < end && *q != quote) q++;
            if (q >= end) return NULL;
            size_t n = (size_t)(q - v);
            char *out = malloc(n + 1);
            if (!out) return NULL;
            memcpy(out, v, n);
            out[n] = '\0';
            return out;
        }
    }
    return NULL;
}

static char *meta_description(const char *html)
{
    for (const char *p = html; (p = find_ci(p, "<meta")) != NULL; p++) {
        const char *gt = strchr(p, '>');
        if (!gt) break;
        char *name = attr_value(p + 5, gt, "name");
        if (name && strcasecmp(name, "description") == 0) {
            free(name);
            char *content = attr_value(p + 5, gt, "content");
            char *out = clean_text(content ? content : "");
            free(content);
            return out ? out : strdup("");
        }
        free(name);
    }
    return strdup("");
}

static cJSON *json_ld(const char *html)
{
    for (const char *p = html; (p = find_ci(p, "<script")) != NULL; p++) {
        const char *gt = strchr(p, '>');
        if (!gt) break;
        char *type = attr_value(p + 7, gt, "type");
        int wanted = type && strcasecmp(type, "application/ld+json") == 0;
        free(type);
        if (!wanted) continue;
        const char *end = find_ci(gt + 1, "</script");
        if (!end) return NULL;
        size_t n = (size_t)(end - (gt + 1));
        char *json = strndup(gt + 1, n);
        if (!json) return NULL;
        cJSON *out = js_parse(json, n);
        free(json);
        return out;
    }
    return NULL;
}

static int valid_hex(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) if (hex_digit(s[i]) < 0) return 0;
    return 1;
}

static char *prime_id(const char *link)
{
    const char *p = link;
    while ((p = find_ci(p, "gti=")) != NULL) {
        if ((p == link || p[-1] == '?' || p[-1] == '&') && strncasecmp(p, "gti=", 4) == 0) {
            const char *v = p + 4;
            const char *pre = "amzn1.dv.gti.";
            size_t pl = strlen(pre);
            if (strncasecmp(v, pre, pl) != 0) return NULL;
            if (!valid_hex(v + pl, 8) || v[pl + 8] != '-') return NULL;
            if (!valid_hex(v + pl + 9, 4) || v[pl + 13] != '-') return NULL;
            if (!valid_hex(v + pl + 14, 4) || v[pl + 18] != '-') return NULL;
            if (!valid_hex(v + pl + 19, 4) || v[pl + 23] != '-') return NULL;
            if (!valid_hex(v + pl + 24, 12) || (v[pl + 36] && v[pl + 36] != '&')) return NULL;
            return strndup(v, pl + 36);
        }
        p += 4;
    }
    return NULL;
}

static char *netflix_id(const char *link)
{
    char *decoded = url_decode(link ? link : "", 0);
    if (!decoded) return NULL;
    const char *p = decoded;
    while (*p) {
        if ((p == decoded || p[-1] == '?' || p[-1] == '&') && strncmp(p, "movieId=", 8) == 0) {
            const char *v = p + 8;
            size_t n = strspn(v, "0123456789");
            if (n >= 7 && n <= 9 && (!v[n] || v[n] == '&')) {
                char *out = strndup(v, n);
                free(decoded);
                return out;
            }
        }
        p++;
    }
    free(decoded);
    return NULL;
}

static char *stan_id(const char *link)
{
    if (!link || strlen(link) < 3 || strlen(link) > 9) return NULL;
    for (const unsigned char *p = (const unsigned char *)link; *p; p++) if (!isdigit(*p)) return NULL;
    return strdup(link);
}

static char *card_id(const char *app_id, const cJSON *card)
{
    const cJSON *onclick = cJSON_IsObject(card) ? cJSON_GetObjectItemCaseSensitive(card, "onClick") : NULL;
    const char *link = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(onclick, "contentId"));
    if (!link) return NULL;
    if (strcmp(app_id, "amazon") == 0) return prime_id(link);
    if (strcmp(app_id, "netflix") == 0) return netflix_id(link);
    if (strcmp(app_id, "stan.webos2") == 0) return stan_id(link);
    return NULL;
}

static int year_from_json(const cJSON *v)
{
    char text[64];
    if (cJSON_IsNumber(v)) snprintf(text, sizeof text, "%.15g", v->valuedouble);
    else snprintf(text, sizeof text, "%s", cJSON_GetStringValue(v) ? cJSON_GetStringValue(v) : "");
    if (strlen(text) < 4 || !isdigit((unsigned char)text[0]) || !isdigit((unsigned char)text[1]) ||
        !isdigit((unsigned char)text[2]) || !isdigit((unsigned char)text[3])) return 0;
    int y = (text[0] - '0') * 1000 + (text[1] - '0') * 100 + (text[2] - '0') * 10 + text[3] - '0';
    return y >= 1900 && y <= 2100 ? y : 0;
}

static int has_word_ci(const char *s, const char *word)
{
    size_t n = strlen(word);
    for (const char *p = s; (p = find_ci(p, word)) != NULL; p++) {
        unsigned char before = p == s ? 0 : (unsigned char)p[-1];
        unsigned char after = (unsigned char)p[n];
        if ((!before || !isalnum(before)) && (!after || !isalnum(after))) return 1;
    }
    return 0;
}

static char *stan_slug(const char *title)
{
    StrBuf out;
    sb_init(&out);
    int dash = 0;
    for (const unsigned char *p = (const unsigned char *)(title ? title : ""); *p; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9')) {
            if (dash && out.len) sb_putc(&out, '-');
            dash = 0;
            char c = (char)*p;
            if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
            sb_putc(&out, c);
        } else if (out.len) {
            dash = 1;
        }
    }
    return sb_take(&out);
}

static int region_ok(const char *s)
{
    return s && isalpha((unsigned char)s[0]) && isalpha((unsigned char)s[1]) && !s[2];
}

static int content_type_html(const char *s)
{
    if (!s || strncasecmp(s, "text/html", 9) != 0) return 0;
    return s[9] == '\0' || isspace((unsigned char)s[9]) || s[9] == ';';
}

static void provider_unlink(ProviderDetails *pd, ProviderJob *job)
{
    ProviderJob **pp = &pd->jobs;
    while (*pp) {
        if (*pp == job) {
            *pp = job->next;
            job->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

static int provider_linked(ProviderDetails *pd, ProviderJob *job)
{
    for (ProviderJob *p = pd ? pd->jobs : NULL; p; p = p->next) {
        if (p == job) return 1;
    }
    return 0;
}

static void provider_release(ProviderDetails *pd)
{
    if (!pd || --pd->refs > 0) return;
    ProviderCache *c = pd->cache;
    while (c) {
        ProviderCache *next = c->next;
        free(c->key);
        cJSON_Delete(c->value);
        free(c);
        c = next;
    }
    free(pd);
}

static void waiter_free(ProviderWaiter *w)
{
    while (w) {
        ProviderWaiter *next = w->next;
        free(w);
        w = next;
    }
}

static void job_free(ProviderJob *job)
{
    if (!job) return;
    waiter_free(job->waiters);
    free(job->key);
    free(job->app_id);
    free(job->app_title);
    free(job->title);
    free(job->id);
    cJSON_Delete(job->card);
    cJSON_Delete(job->tmdb_pending);
    free(job);
}

static void cache_put(ProviderDetails *pd, const char *key, cJSON *value)
{
    ProviderCache *c = pd->cache;
    while (c && strcmp(c->key, key) != 0) c = c->next;
    if (!c) {
        c = calloc(1, sizeof *c);
        if (!c) return;
        c->key = strdup(key);
        if (!c->key) { free(c); return; }
        c->next = pd->cache;
        pd->cache = c;
        pd->cache_size++;
    }
    cJSON_Delete(c->value);
    c->value = value ? cJSON_Duplicate(value, 1) : NULL;
    c->at = clock_now_ms();
    while (pd->cache_size > PROVIDER_CACHE_MAX) {
        ProviderCache *prev = NULL, *last = pd->cache;
        while (last && last->next) { prev = last; last = last->next; }
        if (prev) prev->next = NULL;
        else pd->cache = NULL;
        if (!last) break;
        free(last->key);
        cJSON_Delete(last->value);
        free(last);
        pd->cache_size--;
    }
}

static cJSON *cache_get(ProviderDetails *pd, const char *key)
{
    ProviderCache *c = pd->cache;
    while (c && strcmp(c->key, key) != 0) c = c->next;
    if (!c) return NULL;
    int64_t ttl = c->value ? PROVIDER_CACHE_MS : PROVIDER_RETRY_MS;
    if (clock_now_ms() - c->at >= ttl) return NULL;
    return c->value ? cJSON_Duplicate(c->value, 1) : cJSON_CreateNull();
}

static int is_cache_hit_null(cJSON *v)
{
    if (!v) return 0;
    if (cJSON_IsNull(v)) { cJSON_Delete(v); return 1; }
    return 0;
}

static void job_finish(ProviderJob *job, cJSON *value)
{
    ProviderDetails *pd = job->owner;
    job->active_work = 0;
    job->tmdb_req = 0;
    if (pd->destroyed) {
        cJSON_Delete(value);
        provider_unlink(pd, job);
        job_free(job);
        provider_release(pd);
        return;
    }

    cache_put(pd, job->key, value);
    pd->refs++; /* callbacks may destroy the resolver */
    while (job->waiters) {
        ProviderWaiter *w = job->waiters;
        job->waiters = w->next;
        if (!pd->destroyed && !w->cancelled && w->cb) {
            cJSON *copy = value ? cJSON_Duplicate(value, 1) : NULL;
            w->cb(copy, w->ctx);
        }
        free(w);
        if (pd->destroyed) {
            waiter_free(job->waiters);
            job->waiters = NULL;
            break;
        }
    }
    cJSON_Delete(value);
    provider_unlink(pd, job);
    job_free(job);
    provider_release(pd); /* callback hold */
    provider_release(pd); /* job hold */
}

static void on_stan_tmdb(cJSON *value, void *ctx)
{
    ProviderJob *job = ctx;
    ProviderDetails *pd = job->owner;
    job->tmdb_called = 1;
    job->tmdb_req = 0;
    if (pd->destroyed) {
        cJSON_Delete(value);
        if (!job->tmdb_call_active) {
            job_finish(job, NULL);
        }
        return;
    }
    const char *type = value ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(value, "type")) : NULL;
    int year = value ? year_from_json(cJSON_GetObjectItemCaseSensitive(value, "year")) : 0;
    if (!value || !cJSON_IsObject(value) || strcmp(type ? type : "", "series") != 0 || year != job->stan_year) {
        cJSON_Delete(value);
        value = NULL;
    }
    if (job->tmdb_call_active) {
        job->tmdb_pending = value;
        return;
    }
    job_finish(job, value);
}

static void start_stan_tmdb(ProviderJob *job)
{
    ProviderDetails *pd = job->owner;
    char query[1200];
    snprintf(query, sizeof query, "%s (%d)", job->title, job->stan_year);
    job->tmdb_call_active = 1;
    job->tmdb_called = 0;
    job->tmdb_pending = NULL;
    TmdbReqId id = pd->tmdb_lookup
        ? pd->tmdb_lookup(query, job->app_title, 0, on_stan_tmdb, job, pd->tmdb_hook_ctx)
        : pd->tmdb ? tmdb_details_by_title(pd->tmdb, query, job->app_title, 0, on_stan_tmdb, job) : 0;
    int done = job->tmdb_called;
    cJSON *pending = job->tmdb_pending;
    job->tmdb_pending = NULL;
    job->tmdb_call_active = 0;
    /* The test hook and cache-backed TMDB implementation may invoke the
     * callback inline.  Finish only after the callback has returned. */
    if (done) {
        job_finish(job, pending);
        return;
    }
    if (!id) { job_finish(job, NULL); return; }
    job->tmdb_req = id;
}

static cJSON *prime_details(ProviderJob *job, const char *html)
{
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(job->card, "titleText"));
    char *title = tag_text(html, "title");
    char *overview = meta_description(html);
    char *npage = normalised(title);
    char *ncard = normalised(name);
    int ok = title && overview && npage && ncard && npage[0] && strstr(npage, ncard) != NULL && overview[0];
    free(title);
    free(npage);
    free(ncard);
    if (!ok) { free(overview); return NULL; }
    const cJSON *catalog = cJSON_GetObjectItemCaseSensitive(job->card, "catalog");
    cJSON *out = cJSON_CreateObject();
    if (!out) { free(overview); return NULL; }
    cJSON_AddStringToObject(out, "type", js_yes(cJSON_GetObjectItemCaseSensitive(catalog, "season_number")) ? "series" : "");
    int sport = has_word_ci(name, "vs") && has_word_ci(overview, "live");
    cJSON_AddStringToObject(out, "genre", sport ? "Live sport" : "");
    cJSON_AddNumberToObject(out, "year", year_from_json(cJSON_GetObjectItemCaseSensitive(catalog, "release_year")));
    cJSON_AddNumberToObject(out, "rating", 0);
    cJSON_AddStringToObject(out, "overview", overview);
    free(overview);
    return out;
}

static cJSON *netflix_details(ProviderJob *job, const char *html)
{
    cJSON *item = json_ld(html);
    if (!cJSON_IsObject(item)) { cJSON_Delete(item); return NULL; }
    const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name"));
    const char *url = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "url"));
    char *nname = normalised(name), *ncard = normalised(job->title);
    char expected[128];
    snprintf(expected, sizeof expected, "/title/%s", job->id);
    const char *url_id = url ? strstr(url, expected) : NULL;
    int origin = url && strncmp(url, "https://www.netflix.com/", 24) == 0 && url_id &&
                 (!url_id[strlen(expected)] || strchr("?#&", url_id[strlen(expected)]) != NULL);
    const char *kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "@type"));
    const char *overview_raw = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "description"));
    char *overview = clean_text(overview_raw ? overview_raw : "");
    int ok = nname && ncard && strcmp(nname, ncard) == 0 && origin && overview && overview[0] &&
             ((!strcmp(kind ? kind : "", "TVSeries")) || (!strcmp(kind ? kind : "", "Movie")));
    if (!ok) {
        free(nname); free(ncard); free(overview); cJSON_Delete(item); return NULL;
    }
    cJSON *out = cJSON_CreateObject();
    if (!out) { free(nname); free(ncard); free(overview); cJSON_Delete(item); return NULL; }
    cJSON_AddStringToObject(out, "type", strcmp(kind, "TVSeries") == 0 ? "series" : "movie");
    const cJSON *genre = cJSON_GetObjectItemCaseSensitive(item, "genre");
    if (cJSON_IsArray(genre)) genre = cJSON_GetArrayItem(genre, 0);
    char *g = clean_text(cJSON_GetStringValue(genre));
    cJSON_AddStringToObject(out, "genre", g ? g : "");
    cJSON_AddNumberToObject(out, "year", year_from_json(cJSON_GetObjectItemCaseSensitive(item, "startDate")) ?
                            year_from_json(cJSON_GetObjectItemCaseSensitive(item, "startDate")) :
                            year_from_json(cJSON_GetObjectItemCaseSensitive(item, "datePublished")));
    cJSON_AddNumberToObject(out, "rating", 0);
    cJSON_AddStringToObject(out, "overview", overview);
    free(g); free(nname); free(ncard); free(overview); cJSON_Delete(item);
    return out;
}

static cJSON *stan_page(ProviderJob *job, const char *html)
{
    char *title = tag_text(html, "title");
    char *npage = normalised(title), *ncard = normalised(job->title);
    char needle[64];
    snprintf(needle, sizeof needle, "/%s-", job->id);
    const char *prem = find_ci(html, "Premiered");
    int year = 0;
    if (prem) {
        prem += strlen("Premiered");
        while (*prem && isspace((unsigned char)*prem)) prem++;
        const char *q = prem;
        if (isdigit((unsigned char)q[0]) && isdigit((unsigned char)q[1]) &&
            isdigit((unsigned char)q[2]) && isdigit((unsigned char)q[3])) {
            year = (q[0]-'0')*1000 + (q[1]-'0')*100 + (q[2]-'0')*10 + q[3]-'0';
            if (year < 1900 || year > 2100) year = 0;
        }
    }
    int ok = npage && ncard && npage[0] && strstr(npage, ncard) != NULL && strstr(html, needle) != NULL && year;
    free(title); free(npage); free(ncard);
    if (!ok) return NULL;
    job->stan_year = year;
    return NULL; /* TMDB supplies the details after this identity check. */
}

static void on_page(Loop *loop, HttpClientResp *resp, void *ctx)
{
    (void)loop;
    ProviderJob *job = ctx;
    ProviderDetails *pd = job->owner;
    job->active_work = 0;
    if (pd->destroyed) { http_client_resp_free(resp); job_finish(job, NULL); return; }
    if (resp->err != HTTP_OK || resp->status != 200 ||
        !content_type_html(http_resp_header(resp, "content-type"))) {
        if (resp->err != HTTP_OK) log_msg("provider details: %s request failed", job->app_id);
        http_client_resp_free(resp);
        job_finish(job, NULL);
        return;
    }
    const char *html = resp->body ? resp->body : "";
    cJSON *value = NULL;
    if (strcmp(job->app_id, "amazon") == 0) value = prime_details(job, html);
    else if (strcmp(job->app_id, "netflix") == 0) value = netflix_details(job, html);
    else if (strcmp(job->app_id, "stan.webos2") == 0) {
        cJSON *checked = stan_page(job, html);
        cJSON_Delete(checked);
        if (job->stan_year) start_stan_tmdb(job);
        else {
            http_client_resp_free(resp);
            job_finish(job, NULL);
            return;
        }
        http_client_resp_free(resp);
        return;
    }
    http_client_resp_free(resp);
    job_finish(job, value);
}

static void on_region(const char *region, void *ctx)
{
    ProviderJob *job = ctx;
    ProviderDetails *pd = job->owner;
    if (pd->destroyed) { job_finish(job, NULL); return; }
    if (!region_ok(region)) { job_finish(job, NULL); return; }
    char country[3] = { (char)tolower((unsigned char)region[0]), (char)tolower((unsigned char)region[1]), '\0' };
    char url[256];
    snprintf(url, sizeof url, "https://www.netflix.com/%s/title/%s", country, job->id);
    const HttpClientHeader headers[] = {
        { "Accept", "text/html" }, { "User-Agent", "HomePlus (webOS)" }, { "Accept-Encoding", "identity" }
    };
    HttpClientReq req = { .method = "GET", .url = url, .headers = headers, .nheaders = 3,
                          .timeout_ms = PROVIDER_TIMEOUT_MS, .deadline_ms = PROVIDER_TIMEOUT_MS,
                          .max_body_bytes = PROVIDER_MAX_PAGE, .block_local = 1 };
    job->active_work = http_fetch_async(pd->work, pd->loop, &req, on_page, job);
    if (!job->active_work) job_finish(job, NULL);
}

static void start_page(ProviderJob *job)
{
    ProviderDetails *pd = job->owner;
    char url[512];
    if (strcmp(job->app_id, "amazon") == 0) {
        snprintf(url, sizeof url, "https://www.primevideo.com/detail/%s", job->id);
    } else if (strcmp(job->app_id, "stan.webos2") == 0) {
        char *slug = stan_slug(job->title);
        if (!slug || !slug[0]) { free(slug); job_finish(job, NULL); return; }
        snprintf(url, sizeof url, "https://www.stan.com.au/watch/%s/season-1", slug);
        free(slug);
    } else {
        job_finish(job, NULL);
        return;
    }
    const HttpClientHeader headers[] = {
        { "Accept", "text/html" }, { "User-Agent", "HomePlus (webOS)" }, { "Accept-Encoding", "identity" }
    };
    HttpClientReq req = { .method = "GET", .url = url, .headers = headers, .nheaders = 3,
                          .timeout_ms = PROVIDER_TIMEOUT_MS, .deadline_ms = PROVIDER_TIMEOUT_MS,
                          .max_body_bytes = PROVIDER_MAX_PAGE, .block_local = 1 };
    job->active_work = http_fetch_async(pd->work, pd->loop, &req, on_page, job);
    if (!job->active_work) job_finish(job, NULL);
}

static void job_start(ProviderJob *job)
{
    ProviderDetails *pd = job->owner;
    if (strcmp(job->app_id, "netflix") == 0) {
        if (!pd->region) { job_finish(job, NULL); return; }
        pd->region(on_region, job, pd->region_ctx);
    } else {
        start_page(job);
    }
}

ProviderDetails *provider_details_new(const ProviderDetailsOpts *opts)
{
    if (!opts || !opts->loop || !opts->work) return NULL;
    ProviderDetails *pd = calloc(1, sizeof *pd);
    if (!pd) return NULL;
    pd->loop = opts->loop;
    pd->work = opts->work;
    pd->tmdb = opts->tmdb;
    pd->region = opts->region;
    pd->region_ctx = opts->region_ctx;
    pd->tmdb_lookup = opts->tmdb_lookup;
    pd->tmdb_cancel = opts->tmdb_cancel;
    pd->tmdb_hook_ctx = opts->tmdb_hook_ctx;
    pd->next_id = 1;
    pd->refs = 1;
    return pd;
}

void provider_details_free(ProviderDetails *pd)
{
    if (!pd || pd->destroyed) return;
    pd->destroyed = 1;
    for (ProviderJob *job = pd->jobs; job; ) {
        ProviderJob *next = job->next;
        if (job->active_work) { work_cancel(pd->work, job->active_work); job->active_work = 0; }
        if (job->tmdb_req) {
            TmdbReqId req = job->tmdb_req;
            job->tmdb_req = 0;
            if (pd->tmdb_cancel) pd->tmdb_cancel(req, pd->tmdb_hook_ctx);
            else if (pd->tmdb) tmdb_cancel(pd->tmdb, req);
            /* TMDB cancellation suppresses the caller callback.  Release the
             * job here rather than leaving its resolver reference stranded. */
            if (provider_linked(pd, job)) {
                provider_unlink(pd, job);
                job_free(job);
                provider_release(pd);
            }
        }
        job = next;
    }
    provider_release(pd);
}

ProviderDetailsReqId provider_details_find(ProviderDetails *pd, const char *app_id,
                                           const cJSON *card, const char *app_title,
                                           ProviderDetailsCb cb, void *ctx)
{
    if (!cb) return 0;
    if (!pd || pd->destroyed || !app_id ||
        (strcmp(app_id, "amazon") && strcmp(app_id, "netflix") && strcmp(app_id, "stan.webos2")) ||
        !cJSON_IsObject(card)) { cb(NULL, ctx); return 0; }
    const char *title = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(card, "titleText"));
    char *norm = normalised(title);
    char *id = card_id(app_id, card);
    if (!norm || !norm[0] || !id) {
        free(norm); free(id); cb(NULL, ctx); return 0;
    }
    StrBuf key;
    sb_init(&key);
    sb_printf(&key, "%s:%s:%s", app_id, id, norm);
    free(norm);
    cJSON *hit = cache_get(pd, key.data ? key.data : "");
    if (hit) {
        int miss = is_cache_hit_null(hit);
        free(id);
        sb_free(&key);
        cb(miss ? NULL : hit, ctx);
        return 0;
    }

    ProviderDetailsReqId idnum = pd->next_id++;
    if (!idnum) idnum = pd->next_id++;
    ProviderWaiter *waiter = calloc(1, sizeof *waiter);
    if (!waiter) { sb_free(&key); free(id); cb(NULL, ctx); return 0; }
    waiter->id = idnum; waiter->cb = cb; waiter->ctx = ctx;
    for (ProviderJob *j = pd->jobs; j; j = j->next) {
        if (strcmp(j->key, key.data) == 0) {
            waiter->next = j->waiters;
            j->waiters = waiter;
            sb_free(&key); free(id);
            return idnum;
        }
    }
    ProviderJob *job = calloc(1, sizeof *job);
    if (!job) { free(waiter); sb_free(&key); free(id); cb(NULL, ctx); return 0; }
    job->owner = pd;
    job->key = sb_take(&key);
    job->app_id = strdup(app_id);
    job->app_title = strdup(app_title ? app_title : "");
    job->title = strdup(title ? title : "");
    job->id = id;
    job->card = cJSON_Duplicate(card, 1);
    job->waiters = waiter;
    if (!job->key || !job->app_id || !job->app_title || !job->title || !job->card) {
        job_free(job); cb(NULL, ctx); return 0;
    }
    job->next = pd->jobs;
    pd->jobs = job;
    pd->refs++; /* one ref until job_finish */
    job_start(job);
    return idnum;
}

void provider_details_cancel(ProviderDetails *pd, ProviderDetailsReqId req_id)
{
    if (!pd || !req_id) return;
    for (ProviderJob *j = pd->jobs; j; j = j->next) {
        for (ProviderWaiter *w = j->waiters; w; w = w->next) {
            if (w->id == req_id) { w->cancelled = 1; w->cb = NULL; w->ctx = NULL; return; }
        }
    }
}
