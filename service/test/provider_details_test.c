/* Unit tests for the provider-page metadata fallback. */
#include "provider_details.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "http_server.h"
#include "loop.h"
#include "util.h"
#include "work.h"

static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { failures++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

typedef struct {
    int calls;
    int wrong_path;
    int mode;
} ServerState;

static TmdbRegionDoneCb deferred_region_done;
static void *deferred_region_ctx;

static void deferred_region(TmdbRegionDoneCb done, void *ctx, void *unused)
{
    (void)unused;
    deferred_region_done = done;
    deferred_region_ctx = ctx;
}

static TmdbJsonCb deferred_tmdb_done;
static void *deferred_tmdb_ctx;
static int deferred_tmdb_cancelled;

static TmdbReqId deferred_tmdb(const char *title, const char *provider, int hint,
                               TmdbJsonCb cb, void *ctx, void *hook_ctx)
{
    (void)title;
    (void)provider;
    (void)hint;
    (void)hook_ctx;
    deferred_tmdb_done = cb;
    deferred_tmdb_ctx = ctx;
    return 77;
}

static void cancel_deferred_tmdb(TmdbReqId id, void *hook_ctx)
{
    (void)id;
    (void)hook_ctx;
    deferred_tmdb_cancelled++;
    deferred_tmdb_done = NULL;
    deferred_tmdb_ctx = NULL;
}

static void server_handler(HttpReq *req, void *ctx)
{
    ServerState *s = ctx;
    s->calls++;
    const char *path = http_req_path(req);
    if (strstr(path, "/detail/") == path) {
        if (s->mode == 1) {
            http_reply_text(req, 500, "text/html", "offline");
        } else {
            http_reply_text(req, 200, "text/html",
                "<title>Prime Video: Ben Azelart - Season 1</title>"
                "<meta name=\"description\" content=\"Ben takes on extreme challenges &amp; builds.\">");
        }
        return;
    }
    if (strstr(path, "/au/title/83100557") == path) {
        http_reply_text(req, 200, "text/html",
            "<script type=\"application/ld+json\">"
            "{\"@type\":\"TVSeries\",\"name\":\"Spike\","
            "\"url\":\"https://www.netflix.com/au/title/83100557\","
            "\"startDate\":\"2024-1-1\",\"genre\":\"Kids\","
            "\"description\":\"Friends learn together.\"}</script>");
        return;
    }
    if (strstr(path, "/watch/the-rainmaker/season-1") == path) {
        http_reply_text(req, 200, "text/html",
            "<title>Watch The Rainmaker Season 1 Online | Stan</title>"
            "<img src=\"/000/157/286/157286-Cast.jpg\">"
            "Season 1 • Premiered 2025");
        return;
    }
    s->wrong_path++;
    http_reply_empty(req, 404);
}

static void region(TmdbRegionDoneCb done, void *ctx, void *unused)
{
    (void)unused;
    done("AU", ctx);
}

typedef struct {
    int done;
    cJSON *value;
} Result;

static void result_done(cJSON *value, void *ctx)
{
    Result *r = ctx;
    r->done = 1;
    r->value = value;
}

typedef struct {
    ProviderDetails *pd;
    ProviderDetailsReqId cancel_id;
    int calls;
} CancelOther;

static void cancel_other_done(cJSON *value, void *ctx)
{
    CancelOther *c = ctx;
    c->calls++;
    cJSON_Delete(value);
    provider_details_cancel(c->pd, c->cancel_id);
}

typedef struct {
    ProviderDetails *pd;
    int calls;
} DestroyResolver;

static void destroy_resolver_done(cJSON *value, void *ctx)
{
    DestroyResolver *d = ctx;
    d->calls++;
    cJSON_Delete(value);
    provider_details_free(d->pd);
}

static cJSON *find_sync(Loop *loop, ProviderDetails *pd, const char *app,
                        cJSON *card, const char *title)
{
    Result r = { 0 };
    provider_details_find(pd, app, card, title, result_done, &r);
    int64_t end = monotonic_ms() + 5000;
    while (!r.done && monotonic_ms() < end) loop_step(loop, 20);
    CHECK(r.done, "%s completed", app);
    return r.value;
}

static cJSON *card(const char *title, const char *content_id)
{
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "titleText", title);
    cJSON *click = cJSON_CreateObject();
    cJSON_AddStringToObject(click, "contentId", content_id);
    cJSON_AddItemToObject(c, "onClick", click);
    return c;
}

static void add_season(cJSON *c)
{
    cJSON *catalog = cJSON_CreateObject();
    cJSON_AddNumberToObject(catalog, "season_number", 1);
    cJSON_AddItemToObject(c, "catalog", catalog);
}

static TmdbReqId stan_tmdb(const char *title, const char *provider, int hint,
                           TmdbJsonCb cb, void *ctx, void *hook_ctx)
{
    (void)provider; (void)hint; (void)hook_ctx;
    CHECK(strcmp(title, "The Rainmaker (2025)") == 0, "Stan TMDB title includes premiere year");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "series");
    cJSON_AddNumberToObject(o, "year", 2025);
    cJSON_AddStringToObject(o, "overview", "Rudy starts a new case.");
    cb(o, ctx);
    return 0;
}

int main(void)
{
    Loop *loop = loop_new();
    WorkPool *work = work_pool_new(loop, 2);
    ServerState server_state = { 0 };
    HttpServer *server = http_server_start(loop, "127.0.0.1", 0, server_handler, &server_state);
    CHECK(loop && work && server, "test services started");
    char preview[64];
    snprintf(preview, sizeof preview, "http://127.0.0.1:%d", http_server_port(server));
    setenv("HOMEPLUS_PREVIEW_HTTPS", preview, 1);

    ProviderDetails *pd = provider_details_new(&(ProviderDetailsOpts){
        .loop = loop, .work = work, .region = region,
    });
    const char *gti = "amzn1.dv.gti.01234567-89ab-cdef-0123-456789abcdef";
    cJSON *prime = card("Ben Azelart - Season 1", "detail?gti=amzn1.dv.gti.01234567-89ab-cdef-0123-456789abcdef&ref=unused");
    add_season(prime);
    cJSON *v = find_sync(loop, pd, "amazon", prime, "Prime Video");
    CHECK(v && strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(v, "type")), "series") == 0,
          "Prime page identifies series");
    CHECK(v && strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(v, "overview")),
                     "Ben takes on extreme challenges & builds.") == 0, "Prime description decoded");
    cJSON_Delete(v);
    int calls = server_state.calls;
    v = find_sync(loop, pd, "amazon", prime, "Prime Video");
    CHECK(v != NULL && server_state.calls == calls, "Prime success is cached");
    cJSON_Delete(v);
    cJSON *netflix = card("Spike", "action%3Dmdp%26movieId%3D83100557%26trackId%3D1");
    cJSON *rainmaker = card("The Rainmaker", "157286");

    /* A waiter can cancel a later waiter while results are being delivered. */
    ProviderDetails *multi = provider_details_new(&(ProviderDetailsOpts){ .loop = loop, .work = work });
    Result later = { 0 };
    ProviderDetailsReqId later_id = provider_details_find(multi, "amazon", prime, "Prime Video",
                                                          result_done, &later);
    CancelOther cancel_other = { .pd = multi, .cancel_id = later_id };
    provider_details_find(multi, "amazon", prime, "Prime Video", cancel_other_done, &cancel_other);
    int64_t multi_end = monotonic_ms() + 5000;
    while (!cancel_other.calls && monotonic_ms() < multi_end) loop_step(loop, 20);
    CHECK(cancel_other.calls == 1 && !later.done, "cancelled waiter is not delivered inline");
    cJSON_Delete(later.value);
    provider_details_free(multi);

    /* Destroying the resolver from one callback stops the remaining waiters. */
    ProviderDetails *destroyed = provider_details_new(&(ProviderDetailsOpts){ .loop = loop, .work = work });
    Result skipped = { 0 };
    provider_details_find(destroyed, "amazon", prime, "Prime Video", result_done, &skipped);
    DestroyResolver destroy_resolver = { .pd = destroyed };
    provider_details_find(destroyed, "amazon", prime, "Prime Video", destroy_resolver_done, &destroy_resolver);
    int64_t destroy_end = monotonic_ms() + 5000;
    while (!destroy_resolver.calls && monotonic_ms() < destroy_end) loop_step(loop, 20);
    CHECK(destroy_resolver.calls == 1 && !skipped.done, "destroyed resolver stops remaining waiters");

    /* An outstanding region lookup must release its job when it eventually answers. */
    ProviderDetails *deferred = provider_details_new(&(ProviderDetailsOpts){
        .loop = loop, .work = work, .region = deferred_region,
    });
    Result deferred_result = { 0 };
    provider_details_find(deferred, "netflix", netflix, "Netflix", result_done, &deferred_result);
    CHECK(deferred_region_done != NULL, "region lookup was deferred");
    provider_details_free(deferred);
    deferred_region_done("AU", deferred_region_ctx);
    CHECK(!deferred_result.done, "cancelled region lookup has no result");
    cJSON_Delete(deferred_result.value);

    /* TMDB cancellation suppresses the callback and releases the Stan job. */
    deferred_tmdb_done = NULL;
    deferred_tmdb_ctx = NULL;
    deferred_tmdb_cancelled = 0;
    ProviderDetails *stan_cancel = provider_details_new(&(ProviderDetailsOpts){
        .loop = loop, .work = work, .tmdb_lookup = deferred_tmdb,
        .tmdb_cancel = cancel_deferred_tmdb,
    });
    Result stan_cancel_result = { 0 };
    provider_details_find(stan_cancel, "stan.webos2", rainmaker, "Stan.", result_done, &stan_cancel_result);
    int64_t tmdb_end = monotonic_ms() + 5000;
    while (!deferred_tmdb_done && monotonic_ms() < tmdb_end) loop_step(loop, 20);
    CHECK(deferred_tmdb_done != NULL, "Stan TMDB lookup was deferred");
    provider_details_free(stan_cancel);
    CHECK(deferred_tmdb_cancelled == 1 && !stan_cancel_result.done,
          "cancelled Stan TMDB lookup has no result");
    cJSON_Delete(stan_cancel_result.value);

    v = find_sync(loop, pd, "netflix", netflix, "Netflix");
    CHECK(v && strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(v, "genre")), "Kids") == 0,
          "Netflix JSON-LD metadata accepted");
    cJSON_Delete(v);

    ProviderDetails *stan = provider_details_new(&(ProviderDetailsOpts){
        .loop = loop, .work = work, .tmdb_lookup = stan_tmdb,
    });
    server_state.mode = 0;
    v = find_sync(loop, stan, "stan.webos2", rainmaker, "Stan.");
    CHECK(v && strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(v, "overview")),
                     "Rudy starts a new case.") == 0, "Stan page identity is followed by matching TMDB");
    cJSON_Delete(v);

    cJSON_Delete(prime);
    cJSON_Delete(netflix);
    cJSON_Delete(rainmaker);
    provider_details_free(stan);
    provider_details_free(pd);
    unsetenv("HOMEPLUS_PREVIEW_HTTPS");
    http_server_stop(server);
    work_pool_free(work);
    loop_free(loop);
    if (failures) return 1;
    printf("provider_details_test: ALL CASES PASSED\n");
    (void)gti;
    return 0;
}
