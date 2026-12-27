/* Home+ native service: public metadata from Netflix, Prime Video and Stan pages. */
#ifndef HOMEPLUS_SVC_PROVIDER_DETAILS_H
#define HOMEPLUS_SVC_PROVIDER_DETAILS_H

#include <stdint.h>

#include "cJSON.h"
#include "loop.h"
#include "tmdb.h"
#include "work.h"

typedef struct ProviderDetails ProviderDetails;
typedef uint64_t ProviderDetailsReqId; /* 0 = completed synchronously / invalid */

/* Callback receives caller-owned metadata, or NULL when the page is not trusted or unavailable. */
typedef void (*ProviderDetailsCb)(cJSON *result, void *ctx);

typedef struct {
    Loop *loop;
    WorkPool *work;
    Tmdb *tmdb;
    TmdbTvRegionFn region; /* the TV store country, not a user-selected TMDB region */
    void *region_ctx;

    /* Optional TMDB hooks for recommendations tests. Production leaves these NULL. */
    TmdbReqId (*tmdb_lookup)(const char *title, const char *provider_title, int hint_year,
                             TmdbJsonCb cb, void *cb_ctx, void *hook_ctx);
    void (*tmdb_cancel)(TmdbReqId req_id, void *hook_ctx);
    void *tmdb_hook_ctx;
} ProviderDetailsOpts;

ProviderDetails *provider_details_new(const ProviderDetailsOpts *opts);
void provider_details_free(ProviderDetails *details);

/* Looks up metadata for one unmodified application card. The request is joined with
 * another lookup for the same card and its result is cached for 12 hours (misses for
 * 5 minutes). The returned ID can be cancelled without cancelling the shared lookup. */
ProviderDetailsReqId provider_details_find(ProviderDetails *details, const char *app_id,
                                           const cJSON *card, const char *app_title,
                                           ProviderDetailsCb cb, void *ctx);
void provider_details_cancel(ProviderDetails *details, ProviderDetailsReqId req_id);

#endif /* HOMEPLUS_SVC_PROVIDER_DETAILS_H */
