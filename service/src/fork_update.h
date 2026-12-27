/* All file and network operations run on the service work pool. */
#ifndef HOMEPLUS_FORK_UPDATE_H
#define HOMEPLUS_FORK_UPDATE_H
#include <stddef.h>
#include "work.h"

typedef enum { FORK_UNCHECKED, FORK_UNKNOWN, FORK_UNAVAILABLE, FORK_CONFLICT,
               FORK_FAILED, FORK_READY } ForkStatus;

typedef struct {
    ForkStatus status;
    char version[64], url[512], sha256[65], installed[65], source[41], upstream[41];
    size_t size;
} ForkUpdate;

void fork_check(WorkTask *task, const char *app, const char *service,
                const char *current, const char *version, ForkUpdate *result);
int fork_install(WorkTask *task, const ForkUpdate *confirmed, const ForkUpdate *fresh,
                 const char *app, const char *service, const char *current, char **error);
#endif
