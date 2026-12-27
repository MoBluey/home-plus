#include "default_home_guard.h"
#include "js.h"
#include "service.h"
#include "update_archive.h"
#include "update_worker.h"
#include "util.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char root[4096], app[4096], svc[4096], pkg[4096], journal[4096], target[4096], backup[4096];
static const char *dirs[3] = { app, svc, pkg };
static int installed, rolled_back, restored, result, bad_health, boot, front = 1;
static void write_at(const char *dir, const char *name, const char *text)
{
    char file[4096];
    snprintf(file, sizeof file, "%s/%s", dir, name);
    assert(!write_file_durable(file, text, strlen(text), 0644));
}
static void fixture(const char *version)
{
    char json[1024];
    snprintf(json, sizeof json, "{\"id\":\"%s\",\"version\":\"%s\",\"main\":\"homeplus\",\"type\":\"native\"}",
        NATIVE_ID, version);
    write_at(app, "appinfo.json", json);
    write_at(app, "homeplus", version);
    write_at(svc, "services.json",
        "{\"id\":\"" DEFAULT_SVC_ID "\",\"engine\":\"native\",\"executable\":\"homeplus-service\"}");
    write_at(svc, "homeplus-service", version);
    snprintf(json, sizeof json, "{\"id\":\"%s\",\"app\":\"%s\",\"version\":\"%s\",\"services\":[\"%s\"]}", NATIVE_ID,
        NATIVE_ID, version, DEFAULT_SVC_ID);
    write_at(pkg, "packageinfo.json", json);
}
static cJSON *read_state(void)
{
    char *data = read_file_all(journal, 1024 * 1024, NULL);
    assert(data);
    cJSON *s = cJSON_Parse(data);
    free(data);
    assert(s);
    return s;
}
static void prepare(void)
{
    char *error = NULL, hash[65];
    fixture("2.0.0");
    assert(!update_archive_backup(target, dirs, "2.0.0", &error));
    cJSON *ti = update_archive_inspect(target, "2.0.0", &error);
    assert(ti);
    fixture("1.0.0");
    assert(!update_archive_backup(backup, dirs, "1.0.0", &error));
    cJSON *bi = update_archive_inspect(backup, "1.0.0", &error);
    assert(bi);
    cJSON *s = cJSON_CreateObject();
    cJSON_AddNumberToObject(s, "schemaVersion", 1);
    cJSON_AddTrueToObject(s, "active");
    cJSON_AddStringToObject(s, "id", "0123456789abcdef01234567");
    cJSON_AddStringToObject(s, "phase", "prepared");
    cJSON_AddStringToObject(s, "preparedBoot", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    cJSON_AddStringToObject(s, "appDir", app);
    cJSON_AddStringToObject(s, "serviceDir", svc);
    cJSON_AddStringToObject(s, "packageDir", pkg);
    cJSON_AddStringToObject(s, "target", target);
    cJSON_AddStringToObject(s, "backup", backup);
    cJSON_AddStringToObject(s, "version", "2.0.0");
    cJSON_AddStringToObject(s, "previousVersion", "1.0.0");
    assert(!update_archive_hash(target, hash));
    cJSON_AddStringToObject(s, "sha256", hash);
    assert(!update_archive_hash(backup, hash));
    cJSON_AddStringToObject(s, "backupHash", hash);
    cJSON_AddItemToObject(s, "targetInventory", ti);
    cJSON_AddItemToObject(s, "backupInventory", bi);
    assert(!dhg_atomic(journal, s));
    cJSON_Delete(s);
    installed = rolled_back = restored = result = bad_health = boot = 0;
    front = 1;
}
static int gen(char out[65])
{
    memset(out, boot ? 'b' : 'a', 64);
    out[64] = 0;
    return 0;
}
static int foreground(void)
{
    return front;
}
static int home(const cJSON *s, int restore)
{
    if (restore)
        restored++;
    return 0;
}
static int install(const cJSON *s, int old)
{
    if (old) {
        rolled_back++;
        fixture("1.0.0");
        return 0;
    }
    installed++;
    if (!result)
        fixture("2.0.0");
    return result;
}
static int health(const cJSON *s, int old)
{
    return !old && bad_health ? -1 : 0;
}
static void wait_ms(int ms) { }
static UpdateWorkerOps ops = { gen, foreground, home, install, health, wait_ms };
static void expect(const char *phase, int active)
{
    cJSON *s = read_state();
    assert(!strcmp(js_str(s, "phase"), phase));
    assert(cJSON_IsTrue(js_get(s, "active")) == active);
    cJSON_Delete(s);
}
int main(void)
{
    openssl_start();
    char tmp[] = "/tmp/homeplus-update-test-XXXXXX";
    assert(mkdtemp(tmp));
    assert(realpath(tmp, root));
    snprintf(app, sizeof app, "%s/app", root);
    snprintf(svc, sizeof svc, "%s/service", root);
    snprintf(pkg, sizeof pkg, "%s/package", root);
    assert(!mkdir(app, 0700));
    assert(!mkdir(svc, 0700));
    assert(!mkdir(pkg, 0700));
    snprintf(journal, sizeof journal, "%s/transaction.json", root);
    snprintf(target, sizeof target, "%s/target.ipk", root);
    snprintf(backup, sizeof backup, "%s/backup.ipk", root);
    prepare();
    assert(!update_worker_run(journal, &ops));
    expect("completed", 0);
    assert(installed == 1 && !rolled_back && restored == 1);
    prepare();
    result = -1;
    assert(!update_worker_run(journal, &ops));
    expect("failed", 0);
    assert(installed == 1 && rolled_back == 1 && restored == 1);
    prepare();
    bad_health = 1;
    assert(!update_worker_run(journal, &ops));
    expect("failed", 0);
    assert(rolled_back == 1);
    prepare();
    result = -2;
    assert(update_worker_run(journal, &ops));
    expect("uncertain", 1);
    assert(installed == 1 && !rolled_back);
    assert(update_worker_run(journal, &ops));
    expect("uncertain", 1);
    assert(installed == 1 && !rolled_back);
    boot = 1;
    assert(!update_worker_run(journal, &ops));
    expect("failed", 0);
    assert(rolled_back == 1);
    prepare();
    write_at(root, "backup.ipk", "corrupt");
    result = -1;
    assert(update_worker_run(journal, &ops));
    expect("error", 0);
    assert(!installed && !rolled_back);
    prepare();
    boot = 1;
    assert(update_worker_run(journal, &ops));
    expect("error", 0);
    assert(!installed);
    prepare();
    front = 0;
    assert(update_worker_run(journal, &ops));
    expect("error", 0);
    assert(!installed && !rolled_back);
    prepare();
    cJSON *state = read_state();
    cJSON *inventory = cJSON_Duplicate(js_get(state, "backupInventory"), 1);
    cJSON_Delete(state);
    char *error = NULL;
    write_at(app, "api-token", "private");
    write_at(app, "language", "en");
    assert(!update_archive_verify(inventory, dirs, &error));
    write_at(app, "unexpected", "bad");
    assert(update_archive_verify(inventory, dirs, &error));
    free(error);
    error = NULL;
    char path[4096];
    snprintf(path, sizeof path, "%s/unexpected", app);
    assert(!unlink(path));
    snprintf(path, sizeof path, "%s/qml-safe", app);
    assert(!symlink("qml", path));
    assert(!update_archive_verify(inventory, dirs, &error));
    assert(!unlink(path));
    snprintf(path, sizeof path, "%s/escape", app);
    assert(!symlink("/etc/passwd", path));
    assert(update_archive_verify(inventory, dirs, &error));
    assert(!unlink(path));
    free(error);
    error = NULL;
    assert(!update_archive_inspect(backup, "9.0.0", &error));
    free(error);
    error = NULL;
    cJSON_Delete(inventory);
    cJSON *reply = cJSON_Parse("{\"returnValue\":true,\"finished\":false}");
    assert(!update_worker_reply(reply, false));
    cJSON_Delete(reply);
    reply = cJSON_Parse("{\"returnValue\":true,\"finished\":true}");
    assert(update_worker_reply(reply, false) == 1);
    cJSON_Delete(reply);
    reply = cJSON_Parse("{\"statusValue\":30,\"details\":{\"packageId\":\"wrong\"}}");
    assert(!update_worker_reply(reply, true));
    cJSON_Delete(reply);
    reply = cJSON_Parse("{\"returnValue\":false,\"finished\":true}");
    assert(update_worker_reply(reply, false) == -1);
    cJSON_Delete(reply);
    /* Recovery prerequisites: no credentials in journal, confirmed guard, supported startup link. */
    char config[4096], private_backup[4096], guard_path[4096], startup[4096], link_target[4096];
    snprintf(config, sizeof config, "%s/config.json", root);
    snprintf(private_backup, sizeof private_backup, "%s/private-config.json", root);
    snprintf(guard_path, sizeof guard_path, "%s/guard.json", root);
    snprintf(startup, sizeof startup, "%s/50-homeplus", root);
    snprintf(link_target, sizeof link_target, "%s/init.d/50-homeplus", app);
    cJSON *preserve = cJSON_CreateObject();
    cJSON_AddStringToObject(preserve, "appDir", app);
    cJSON_AddStringToObject(preserve, "target", target);
    cJSON_AddStringToObject(preserve, "version", "1.0.0");
    write_at(root, "config.json", "{\"authSecret\":\"keep-private\",\"defaultHomeEnabled\":false}");
    assert(!update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    struct stat private_stat;
    assert(!stat(private_backup, &private_stat));
    assert((private_stat.st_mode & 0777) == 0600);
    char *journal_text = cJSON_PrintUnformatted(preserve);
    assert(!strstr(journal_text, "keep-private"));
    free(journal_text);
    char *original = read_file_all(config, 4096, NULL), *saved = read_file_all(private_backup, 4096, NULL);
    assert(original && saved && !strcmp(original, saved));
    free(original);
    free(saved);
    write_at(root, "50-homeplus", "unsupported regular hook");
    assert(update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    free(error);
    error = NULL;
    assert(!unlink(startup));
    assert(!symlink("/wrong", startup));
    assert(update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    free(error);
    error = NULL;
    assert(!unlink(startup));
    assert(!symlink(link_target, startup));
    assert(!update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    assert(!strcmp(js_str(preserve, "startupTarget"), link_target));
    write_at(root, "config.json", "{\"authSecret\":\"new-value\",\"defaultHomeEnabled\":true}");
    assert(update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    free(error);
    error = NULL;
    cJSON *guard = cJSON_CreateObject();
    cJSON_AddNumberToObject(guard, "version", 1);
    cJSON_AddTrueToObject(guard, "active");
    cJSON_AddNullToObject(guard, "deadline");
    cJSON_AddStringToObject(guard, "stockHome", LG_HOME_ID);
    cJSON_AddObjectToObject(guard, "before");
    cJSON_AddObjectToObject(guard, "previous");
    cJSON_AddStringToObject(guard, "applicationDir", app);
    cJSON_AddStringToObject(guard, "configPath", config);
    assert(!dhg_atomic(guard_path, guard));
    assert(!update_archive_backup(target, dirs, "1.0.0", &error));
    assert(update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    free(error);
    error = NULL;
    snprintf(path, sizeof path, "%s/appinfo.json", app);
    char *appraw = read_file_all(path, 4096, NULL);
    cJSON *appinfo = cJSON_Parse(appraw);
    free(appraw);
    assert(appinfo);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(appinfo, "appCategory"), cJSON_CreateString("home"));
    assert(!dhg_atomic(path, appinfo));
    cJSON_Delete(appinfo);
    assert(!update_archive_backup(target, dirs, "1.0.0", &error));
    assert(!update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    js_set(guard, "deadline", cJSON_CreateNumber(123));
    assert(!dhg_atomic(guard_path, guard));
    assert(update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    free(error);
    error = NULL;
    js_set(guard, "deadline", cJSON_CreateNull());
    js_set(guard, "active", cJSON_CreateFalse());
    assert(!dhg_atomic(guard_path, guard));
    assert(update_worker_preserve(preserve, config, private_backup, guard_path, startup, &error));
    free(error);
    error = NULL;
    cJSON_Delete(guard);
    cJSON_Delete(preserve);
    const char *ipk = getenv("HOMEPLUS_TEST_IPK");
    if (ipk && *ipk) {
        cJSON *actual = update_archive_inspect(ipk, HOMEPLUS_VERSION, &error);
        if (!actual)
            fprintf(stderr, "actual package rejected: %s\n", error ? error : "unknown");
        assert(actual);
        cJSON_Delete(actual);
        size_t expanded = 0;
        assert(!update_archive_bytes(ipk, &expanded) && expanded > 0);
        printf("verified actual native IPK: %s (%zu expanded bytes)\n", ipk, expanded);
    }
    assert(!rm_rf(root));
    puts("worker and verified backup scenarios passed");
    return 0;
}
