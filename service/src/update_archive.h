/* Restricted IPK reader and verified installed-payload backup. No extraction or package scripts. */
#ifndef HOMEPLUS_UPDATE_ARCHIVE_H
#define HOMEPLUS_UPDATE_ARCHIVE_H
#include "cJSON.h"
#include <stddef.h>
int update_archive_bytes(const char *file, size_t *bytes);
int update_archive_installed_bytes(const char *const dirs[3], size_t *bytes);
int update_archive_home(const char *file, const char *version, char **error);
int update_archive_hash(const char *file, char hash[65]);
cJSON *update_archive_inspect(const char *file, const char *version, char **error);
int update_archive_backup(const char *file, const char *const dirs[3], const char *version, char **error);
int update_archive_verify(const cJSON *inventory, const char *const dirs[3], char **error);
#endif
