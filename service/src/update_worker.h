/* Independent installer. start() runs on a work thread; copies the downloaded IPK before returning. */
#ifndef HOMEPLUS_UPDATE_WORKER_H
#define HOMEPLUS_UPDATE_WORKER_H
#include <stdbool.h>
#include "cJSON.h"
int update_worker_start(const char *ipk, const char *sha256, const char *version, const char *url, char **error);
bool update_worker_busy(void);
cJSON *update_worker_status(void);
/* Tests supply platform operations while using real files, journals, locks and archive verification. */
typedef struct {
    int (*generation)(char out[65]);
    int (*foreground)(void);
    int (*home)(const cJSON *state, int restore);
    int (*install)(const cJSON *state, int backup); /* 0 completed, -1 refused, -2 uncertain */
    int (*health)(const cJSON *state, int backup);
    void (*wait_ms)(int ms);
} UpdateWorkerOps;
int update_worker_run(const char *file, const UpdateWorkerOps *ops);
/* Persist emergency configuration separately; record only Home/link metadata in state. */
int update_worker_preserve(cJSON *state, const char *config, const char *backup, const char *guard,
                           const char *startup, char **error);
int update_worker_main(int argc, char **argv);
int update_worker_reply(const cJSON *reply, bool local); /* 1 final, -1 refused, 0 pending */
#endif
