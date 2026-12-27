#include "update_worker.h"
#include "default_home_guard.h"
#include "http_client.h"
#include "js.h"
#include "lang.h"
#include "service.h"
#include "state.h"
#include "update_archive.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#define HBC "luna://org.webosbrew.hbchannel.service/"
#define MANAGER "luna://com.webos.applicationManager/"
#define ELEVATE "/media/developer/apps/usr/palm/services/org.webosbrew.hbchannel.service/elevate-service"
#define LIMIT (256u * 1024u * 1024u)
static int fail(char **e, const char *s)
{
    if (e && !*e)
        *e = strdup(s);
    return -1;
}
static const char *str(const cJSON *o, const char *k)
{
    return js_str(o, k);
}
static void put(cJSON *o, const char *k, const char *s)
{
    js_set(o, k, cJSON_CreateString(s));
}
static int private_dir(const char *dir)
{
    struct stat st;
    char actual[4096];
    return mkdir_p(dir, 0700) || lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)
            || !realpath(dir, actual) || strcmp(dir, actual)
        ? -1
        : 0;
}
static void paths(char dir[4096], char file[4096])
{
    snprintf(dir, 4096, "%s/update", config_dir_path());
    snprintf(file, 4096, "%s/transaction.json", dir);
}
static int hex_id(const char *s, size_t len)
{
    if (strlen(s) != len)
        return 0;
    for (size_t i = 0; i < len; i++)
        if (hex_digit(s[i]) < 0)
            return 0;
    return 1;
}
static cJSON *load(const char *file)
{
    char *raw = read_file_all(file, 4 * 1024 * 1024, NULL);
    cJSON *s = raw ? cJSON_ParseWithOpts(raw, NULL, 1) : NULL;
    free(raw);
    if (!cJSON_IsObject(s) || js_int(s, "schemaVersion") != 1 || !cJSON_IsBool(js_get(s, "active"))
        || !hex_id(str(s, "id"), 24)) {
        cJSON_Delete(s);
        return NULL;
    }
    return s;
}
cJSON *update_worker_status(void)
{
    char dir[4096], file[4096];
    paths(dir, file);
    cJSON *s = load(file), *out = cJSON_CreateObject();
    int unreadable = !s && access(file, F_OK) == 0;
    cJSON_AddBoolToObject(out, "active", unreadable || (s && cJSON_IsTrue(js_get(s, "active"))));
    cJSON_AddStringToObject(out, "phase", s ? str(s, "phase") : unreadable ? "error" : "idle");
    cJSON_AddStringToObject(out, "message",
        s ? tr(str(s, "message"))
            : unreadable ? tr("Update recovery state cannot be read")
                         : "");
    cJSON_Delete(s);
    return out;
}
bool update_worker_busy(void)
{
    cJSON *s = update_worker_status();
    bool b = cJSON_IsTrue(js_get(s, "active"));
    cJSON_Delete(s);
    return b;
}
static int lock_dir(const char *dir)
{
    char file[4096];
    snprintf(file, sizeof file, "%s/worker.lock", dir);
    int fd = open(file, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat st;
    if (fd >= 0
        && (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)
            || flock(fd, LOCK_EX | LOCK_NB))) {
        close(fd);
        fd = -1;
    }
    return fd; /* Never unlink a lock inode while another contender may hold it. */
}
static int phase(const char *file, cJSON *s, const char *p, const char *message)
{
    put(s, "phase", p);
    put(s, "message", message);
    return dhg_atomic(file, s);
}
static int generation(char out[65])
{
#ifdef __linux__
    const char *dir = "/dev/homeplus-update-boot", *file = "/dev/homeplus-update-boot/generation";
    char *mounts = read_file_all("/proc/self/mountinfo", 1024 * 1024, NULL);
    int mounted = 0;
    if (!mounts)
        return -1;
    char *save = NULL;
    for (char *l = strtok_r(mounts, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char root[512], target[512], *sep = strstr(l, " - ");
        if (sscanf(l, "%*s %*s %*s %511s %511s", root, target) == 2 && !strcmp(root, "/") && !strcmp(target, "/dev")
            && sep && (!strncmp(sep + 3, "tmpfs ", 6) || !strncmp(sep + 3, "devtmpfs ", 9)))
            mounted = 1;
    }
    free(mounts);
    if (!mounted)
        return -1;
    struct stat st;
    char canonical[4096];
    if (lstat("/dev", &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 022) || !realpath("/dev", canonical)
        || strcmp(canonical, "/dev"))
        return -1;
    if (!mkdir(dir, 0700)) {
        char id[65];
        if (random_hex(id, 32) || write_file_durable(file, id, 64, 0600))
            return -1;
    } else if (errno != EEXIST)
        return -1;
    if (private_dir(dir) || lstat(file, &st) || !S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 077)
        || st.st_size != 64)
        return -1;
    char *id = read_file_all(file, 64, NULL);
    if (!id)
        return -1;
    for (int i = 0; i < 64; i++)
        if (hex_digit(id[i]) < 0) {
            free(id);
            return -1;
        }
    memcpy(out, id, 65);
    free(id);
    return 0;
#else
    return -1;
#endif
}
static int accepted(const char *uri, const cJSON *params, cJSON **answer)
{
    char error[256];
    cJSON *r = dhg_luna_exec(uri, params, error, sizeof error);
    int ok = r && cJSON_IsTrue(js_get(r, "returnValue"));
    if (answer)
        *answer = r;
    else
        cJSON_Delete(r);
    return ok ? 0 : -1;
}
static int foreground(void)
{
    cJSON *p = cJSON_CreateObject(), *r = NULL;
    int rc = accepted(MANAGER "getForegroundAppInfo", p, &r);
    const char *id = str(r, "appId");
    if (!*id)
        id = str(cJSON_GetArrayItem(js_get(r, "foregroundAppInfo"), 0), "appId");
    int own = !rc && !strcmp(id, NATIVE_ID);
    cJSON_Delete(p);
    cJSON_Delete(r);
    return own;
}
static cJSON *request(const cJSON *s, const char *route, const cJSON *body)
{
    char url[256], tokenfile[4096];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/api/%s", (int)js_int(s, "port"), route);
    snprintf(tokenfile, sizeof tokenfile, "%s/api-token", str(s, "appDir"));
    char *token = body ? read_file_all(tokenfile, 256, NULL) : NULL;
    if (body && !token)
        return NULL;
    if (token)
        token[strcspn(token, "\r\n")] = 0;
    HttpClientHeader header = { "X-Homeplus-Token", token };
    char *json = body ? cJSON_PrintUnformatted(body) : NULL;
    HttpJsonResp r;
    int rc = http_request_json(body ? "POST" : "GET", url, body ? &header : NULL, body ? 1 : 0, json,
        json ? strlen(json) : 0, body ? 15000 : 2000, NULL, &r);
    cJSON *out
        = !rc && r.status == 200 && !cJSON_IsFalse(js_get(r.json, "returnValue")) ? cJSON_Duplicate(r.json, 1) : NULL;
    free(json);
    free(token);
    http_json_resp_free(&r);
    return out;
}
static int home(const cJSON *s, int restore)
{
    if (cJSON_IsTrue(js_get(s, "homeChooser")))
        return 0;
    /* The owner may have changed Home while the installer ran. Preserve that newer choice. */
    if (restore) {
        cJSON *status = request(s, "status", NULL);
        if (!status)
            return -1;
        int changed = strcmp(str(status, "homeMode"), "off") != 0;
        cJSON_Delete(status);
        if (changed)
            return 0;
    }
    const cJSON *saved = js_get(s, "home");
    cJSON *p = cJSON_CreateObject();
    if (restore && cJSON_IsTrue(js_get(saved, "defaultHomeEnabled")))
        cJSON_AddTrueToObject(p, "defaultHome");
    else {
        const char *mode = restore && !cJSON_IsFalse(js_get(saved, "homeOverride")) ? str(saved, "homeMode") : "off";
        if (!*mode)
            mode = "watch";
        cJSON_AddStringToObject(p, "mode", mode);
    }

    cJSON *r = request(s, "home", p);
    int ok = r
        && (cJSON_IsTrue(js_get(p, "defaultHome")) ? cJSON_IsTrue(js_get(r, "defaultHomeEnabled"))
                                                   : !strcmp(str(r, "mode"), str(p, "mode")));
    cJSON_Delete(p);
    cJSON_Delete(r);
    return ok ? 0 : -1;
}
int update_worker_reply(const cJSON *r, bool local)
{
    if (!cJSON_IsObject(r))
        return 0;
    const cJSON *details = js_get(r, "details");
    if (cJSON_IsFalse(js_get(r, "returnValue")) || js_get(details, "errorCode"))
        return -1;
    return local ? js_int(r, "statusValue") == 30 && !strcmp(str(details, "packageId"), NATIVE_ID)
                 : cJSON_IsTrue(js_get(r, "finished"));
}
static void quote(StrBuf *s, const char *v)
{
    sb_putc(s, '\'');
    for (; *v; v++) {
        if (*v == '\'')
            sb_puts(s, "'\"'\"'");
        else
            sb_putc(s, *v);
    }
    sb_putc(s, '\'');
}
/* -2 means the installer may still be writing. Never rollback during this quarantine. */
static int install(const cJSON *s, int backup)
{
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "id", NATIVE_ID);
    cJSON_AddTrueToObject(p, "subscribe");
    cJSON_AddStringToObject(p, "ipkUrl", str(s, backup ? "backup" : "url"));
    if (!backup)
        cJSON_AddStringToObject(p, "ipkHash", str(s, "sha256"));
    char *json = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    if (!json)
        return -1;
    StrBuf command = { 0 };
    sb_puts(&command, "exec /usr/bin/luna-send -i ");
    quote(&command, backup ? "luna://com.webos.appInstallService/dev/install" : HBC "install");
    sb_putc(&command, ' ');
    quote(&command, json);
    free(json);
    int pipes[2];
    if (pipe(pipes)) {
        sb_free(&command);
        return -1;
    }
    pid_t pid = fork();
    if (!pid) {
        setsid();
        child_signals();
        dup2(pipes[1], 1);
        dup2(pipes[1], 2);
        int fd = open("/dev/null", O_RDONLY);
        if (fd >= 0)
            dup2(fd, 0);
        close(pipes[0]);
        close(pipes[1]);
        execlp("script", "script", "-q", "-c", command.data, "/dev/null", (char *)NULL);
        _exit(127);
    }
    close(pipes[1]);
    sb_free(&command);
    if (pid < 0) {
        close(pipes[0]);
        return -1;
    }
    int rc = -2;
    size_t total = 0;
    StrBuf lines = { 0 };
    int64_t end = monotonic_ms() + 180000;
    while (monotonic_ms() < end) {
        struct pollfd fd = { pipes[0], POLLIN, 0 };
        int ready = poll(&fd, 1, 250);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (!ready)
            continue;
        char buf[4096];
        ssize_t n = read(pipes[0], buf, sizeof buf);
        if (n <= 0)
            break;
        total += (size_t)n;
        if (total > 1024 * 1024 || sb_append(&lines, buf, (size_t)n))
            break;
        char *newline;
        while ((newline = memchr(lines.data, '\n', lines.len))) {
            *newline = 0;
            char *first = strchr(lines.data, '{');
            cJSON *r = first ? cJSON_Parse(first) : NULL;
            int result = update_worker_reply(r, backup);
            cJSON_Delete(r);
            size_t used = (size_t)(newline - lines.data) + 1;
            memmove(lines.data, lines.data + used, lines.len - used);
            lines.len -= used;
            lines.data[lines.len] = 0;
            if (result) {
                rc = result > 0 ? 0 : -1;
                goto done;
            }
        }
    }
done:
    kill(-pid, SIGTERM);
    kill(pid, SIGTERM);
    close(pipes[0]);
    sb_free(&lines);
    for (int i = 0; i < 20; i++) {
        if (waitpid(pid, NULL, WNOHANG) == pid)
            return rc;
        usleep(50000);
    }
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) { }
    return rc;
}
static int stop_service(const cJSON *s)
{
#ifdef __linux__
    char target[4096];
    snprintf(target, sizeof target, "%s/homeplus-service", str(s, "serviceDir"));
    DIR *d = opendir("/proc");
    if (!d)
        return -1;
    struct dirent *entry;
    int rc = 0;
    while ((entry = readdir(d))) {
        char *end;
        long pid = strtol(entry->d_name, &end, 10);
        if (*end || pid <= 1 || pid == getpid())
            continue;
        char path[4096], exe[4096];
        snprintf(path, sizeof path, "/proc/%ld/exe", pid);
        ssize_t n = readlink(path, exe, sizeof exe - 1);
        if (n < 0)
            continue;
        exe[n] = 0;
        if (ends_with(exe, " (deleted)"))
            exe[n - 10] = 0;
        if (strcmp(exe, target))
            continue;
        if (kill((pid_t)pid, SIGTERM) && errno != ESRCH)
            rc = -1;
    }
    closedir(d);
    return rc;
#else
    return -1;
#endif
}
static int health(const cJSON *s, int backup)
{
    char *argv[] = { ELEVATE, DEFAULT_SVC_ID, NULL };
    int code;
    if (run_exec_capture(argv[0], argv, 15000, NULL, &code) || code || stop_service(s))
        return -1;
    int64_t end = monotonic_ms() + 30000;
    while (monotonic_ms() < end) {
        cJSON *p = cJSON_CreateObject();
        accepted("luna://" DEFAULT_SVC_ID "/ping", p, NULL);
        cJSON_Delete(p);
        cJSON *r = request(s, "status", NULL);
        int ok = r && !strcmp(str(r, "id"), DEFAULT_SVC_ID)
            && !strcmp(str(r, "version"), str(s, backup ? "previousVersion" : "version"))
            && cJSON_IsTrue(js_get(r, "elevated"));
        cJSON_Delete(r);
        if (ok)
            return 0;
        usleep(500000);
    }
    return -1;
}
static void wait_ms(int ms)
{
    usleep((useconds_t)ms * 1000);
}
static const UpdateWorkerOps production = { generation, foreground, home, install, health, wait_ms };
static void remove_hook(const cJSON *s)
{
    char target[4096];
    ssize_t n = readlink(str(s, "hook"), target, sizeof target - 1);
    if (n >= 0) {
        target[n] = 0;
        if (!strcmp(target, str(s, "boot"))) {
            unlink(str(s, "hook"));
            dhg_sync_dir(str(s, "initDir"));
        }
    }
}
static int finish(const char *file, cJSON *s, int backup, const UpdateWorkerOps *ops)
{
    if (phase(file, s, "awaiting-entry", tn("Open Home+ to finish checking the installation.")))
        return -1;
    for (int stable = 0; stable < 10;) {
        stable = ops->foreground() ? stable + 1 : 0;
        ops->wait_ms(500);
    }
    if (phase(file, s, "restoring-home", tn("Restoring Home settings")) || ops->home(s, 1))
        return -1;
    js_set(s, "active", cJSON_CreateFalse());
    if (phase(file, s, backup ? "failed" : "completed",
            backup ? tn("Update failed. The previous Home+ build was restored.") : tn("Home+ updated successfully")))
        return -1;
    remove_hook(s);
    return 0;
}
static int confirmed_guard(const char *path, const char *app, const char *config);
int update_worker_run(const char *file, const UpdateWorkerOps *ops)
{
    if (!ops)
        ops = &production;
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", file);
    char *slash = strrchr(dir, '/');
    if (!slash)
        return 1;
    *slash = 0;
    if (private_dir(dir))
        return 1;
    int lock = lock_dir(dir);
    if (lock < 0)
        return 1;
    cJSON *s = load(file);
    char boot[65], hash[65], *error = NULL;
    int rc = 1;
    if (!s || !cJSON_IsTrue(js_get(s, "active")) || ops->generation(boot))
        goto end;
    const char *dirs[] = { str(s, "appDir"), str(s, "serviceDir"), str(s, "packageDir") };
    if (cJSON_IsTrue(js_get(s, "installerPending"))
        && (!hex_id(str(s, "installBoot"), 64) || !strcmp(str(s, "installBoot"), boot))) {
        if (!hex_id(str(s, "installBoot"), 64))
            put(s, "installBoot", boot);
        phase(file, s, "uncertain",
            tn("Installer completion is unknown. Fully restart webOS to recover; standby is not enough."));
        goto end;
    }
    char ready[4096];
    snprintf(ready, sizeof ready, "%s.ready", file);
    if (dhg_atomic(ready, s))
        goto end;
    int backup = cJSON_IsTrue(js_get(s, "recovered"));
    if (cJSON_IsTrue(js_get(s, "cancelled")))
        goto cancel;
    if (!strcmp(str(s, "phase"), "prepared")) {
        /* A prepared transaction has never replaced anything. After a reboot it is cancelled,
         * never treated as permission to start a previously unstarted installation. */
        if (strcmp(str(s, "preparedBoot"), boot) || !ops->foreground())
            goto cancel;
        if (update_archive_hash(str(s, "target"), hash) || strcmp(hash, str(s, "sha256"))
            || update_archive_hash(str(s, "backup"), hash) || strcmp(hash, str(s, "backupHash"))
            || update_archive_verify(js_get(s, "backupInventory"), dirs, &error))
            goto cancel;
        if (cJSON_IsTrue(js_get(js_get(s, "home"), "defaultHomeEnabled"))
            && confirmed_guard(str(s, "homeGuard"), str(s, "appDir"), str(s, "configPath")))
            goto cancel;
        js_set(s, "homeSuspended", cJSON_CreateTrue());
        if (dhg_atomic(file, s) || ops->home(s, 0))
            goto cancel;
        if (!ops->foreground())
            goto cancel;
        put(s, "installBoot", boot);
        js_set(s, "installerPending", cJSON_CreateTrue());
        if (phase(file, s, "installing", tn("Installing Home+. Independent recovery is ready.")))
            goto end;
        int result = ops->install(s, 0);
        if (result == -2) {
            phase(file, s, "uncertain",
                tn("Installer completion is unknown. Fully restart webOS to recover; standby is not enough."));
            goto end;
        }
        js_set(s, "installerPending", cJSON_CreateFalse());
        if (phase(file, s, "verifying", tn("Checking the installed package and service")))
            goto end;
        if (result)
            goto recover;
    } else if (strcmp(str(s, "phase"), "awaiting-entry") && strcmp(str(s, "phase"), "restoring-home"))
        goto recover;
    if (update_archive_verify(js_get(s, backup ? "backupInventory" : "targetInventory"), dirs, &error)
        || ops->health(s, backup) || finish(file, s, backup, ops))
        goto recover;
    rc = 0;
    goto end;
recover:
    if (phase(file, s, "recovering", tn("Restoring the verified previous Home+ package")))
        goto end;
    if (update_archive_hash(str(s, "backup"), hash) || strcmp(hash, str(s, "backupHash")))
        goto retained;
    cJSON *checked = update_archive_inspect(str(s, "backup"), str(s, "previousVersion"), &error);
    if (!checked)
        goto retained;
    cJSON_Delete(checked);
    put(s, "installBoot", boot);
    js_set(s, "installerPending", cJSON_CreateTrue());
    if (dhg_atomic(file, s))
        goto end;
    int result = ops->install(s, 1);
    if (result == -2) {
        phase(file, s, "uncertain",
            tn("Recovery installer completion is unknown. Fully restart webOS; the verified backup is retained."));
        goto end;
    }
    js_set(s, "installerPending", cJSON_CreateFalse());
    if (dhg_atomic(file, s))
        goto end;
    if (result || update_archive_verify(js_get(s, "backupInventory"), dirs, &error) || ops->health(s, 1))
        goto retained;
    js_set(s, "recovered", cJSON_CreateTrue());
    if (!finish(file, s, 1, ops)) {
        rc = 0;
        goto end;
    }
    goto retained;
cancel:
    js_set(s, "cancelled", cJSON_CreateTrue());
    if (phase(file, s, "restoring-home", tn("Update stopped before replacement; restoring Home settings.")))
        goto end;
    if (!cJSON_IsTrue(js_get(s, "homeSuspended")) || !ops->home(s, 1)) {
        js_set(s, "active", cJSON_CreateFalse());
        if (!phase(file, s, "error", tn("Update cancelled before installation")))
            remove_hook(s);
    }
    goto end;
retained:
    phase(file, s, "recovering",
        tn("Recovery needs attention. The verified backup and boot recovery hook are retained."));
end:
    free(error);
    cJSON_Delete(s);
    close(lock);
    return rc;
}
static pid_t spawn_worker(const char *binary, const char *file)
{
    char log[4096];
    snprintf(log, sizeof log, "%s.log", file);
    int fd = open(log, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0)
        limit = 65536;
    pid_t pid = fork();
    if (!pid) {
        setsid();
        child_signals();
        int in = open("/dev/null", O_RDONLY);
        if (in >= 0)
            dup2(in, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        for (int i = 3; i < limit; i++)
            close(i);
        execl(binary, binary, "--update-worker", "--run", file, (char *)NULL);
        _exit(127);
    }
    close(fd);
    return pid;
}
int update_worker_main(int argc, char **argv)
{
    if (argc != 4 || geteuid())
        return 1;
    openssl_start();
    signal(SIGPIPE, SIG_IGN);
    if (!strcmp(argv[2], "--run"))
        return update_worker_run(argv[3], NULL);
    if (!strcmp(argv[2], "--start"))
        return spawn_worker(argv[0], argv[3]) < 0 ? 1 : 0;
    return 1;
}
static int confirmed_guard(const char *path, const char *app, const char *config)
{
    int why;
    cJSON *guard = dhg_load(path, &why);
    int ok = guard && cJSON_IsTrue(js_get(guard, "active")) && cJSON_IsNull(js_get(guard, "deadline"))
        && !strcmp(str(guard, "applicationDir"), app) && !strcmp(str(guard, "configPath"), config);
    cJSON_Delete(guard);
    return ok ? 0 : -1;
}
int update_worker_preserve(
    cJSON *state, const char *config, const char *backup, const char *guard, const char *startup, char **error)
{
    size_t len;
    char *raw = read_file_all(config, 4 * 1024 * 1024, &len);
    cJSON *cfg = raw ? cJSON_ParseWithOpts(raw, NULL, 1) : NULL;
    int rc = -1;
    if (!cJSON_IsObject(cfg)) {
        fail(error, tn("Cannot preserve Home+ settings for recovery"));
        goto end;
    }
    if (cJSON_IsTrue(js_get(cfg, "defaultHomeEnabled"))
        && (confirmed_guard(guard, str(state, "appDir"), config)
            || update_archive_home(str(state, "target"), str(state, "version"), error))) {
        fail(error, tn("Default Home recovery is not ready"));
        goto end;
    }
    struct stat st;
    if (!lstat(startup, &st)) {
        char link[4096], expected[4096];
        ssize_t n = readlink(startup, link, sizeof link - 1);
        snprintf(expected, sizeof expected, "%s/init.d/50-homeplus", str(state, "appDir"));
        if (!S_ISLNK(st.st_mode) || n < 0) {
            fail(error, tn("Home+ startup hook must use the supported package link before updating"));
            goto end;
        }
        link[n] = 0;
        if (strcmp(link, expected)) {
            fail(error, tn("Home+ startup hook must use the supported package link before updating"));
            goto end;
        }
        put(state, "startupTarget", link);
    } else if (errno != ENOENT)
        goto end;
    else
        js_set(state, "startupTarget", cJSON_CreateNull());
    /* The only complete copy of the configuration is this private file. Never replay it automatically. */
    if (write_file_durable(backup, raw, len, 0600))
        goto end;
    put(state, "configBackup", backup);
    put(state, "configPath", config);
    put(state, "homeGuard", guard);
    put(state, "startupPath", startup);
    rc = 0;
end:
    free(raw);
    cJSON_Delete(cfg);
    return rc ? fail(error, tn("Cannot safely preserve update recovery settings")) : 0;
}
int update_worker_start(const char *ipk, const char *sha256, const char *version, const char *url, char **error)
{
    char dir[4096], file[4096], bootid[65], hash[65];
    paths(dir, file);
    int lock = -1, rc = -1;
    cJSON *s = NULL, *inv = NULL, *previous = NULL, *cfg = NULL;
    if (geteuid() || generation(bootid))
        return fail(error, tn("Updating requires elevated webOS with verified boot recovery"));
    if (!ipk || !sha256 || strlen(sha256) != 64 || !version || !url || strncmp(url, "https://", 8))
        return fail(error, tn("Invalid update artifact"));
    if (private_dir(dir) || (lock = lock_dir(dir)) < 0)
        return fail(error, tn("Update recovery directory is unavailable or busy"));
    previous = load(file);
    if ((!previous && access(file, F_OK) == 0) || (previous && cJSON_IsTrue(js_get(previous, "active")))) {
        fail(error, tn("An update is already active"));
        goto end;
    }
    if (update_archive_hash(ipk, hash) || strcmp(hash, sha256) || !(inv = update_archive_inspect(ipk, version, error)))
        goto end;
    cfg = config_read();
    if (config_unread(cfg))
        goto end;
    char app[4096], svc[4096], package[4096], parent[4096];
    if (!realpath(S.app_dir, app) || !realpath(S.service_dir, svc))
        goto end;
    snprintf(parent, sizeof parent, "%s/../../packages/" NATIVE_ID, app);
    if (!realpath(env_str("HOMEPLUS_PACKAGE_DIR", parent), package))
        goto end;
    const char *dirs[] = { app, svc, package };
    for (int i = 0; i < 3; i++)
        if (!strncmp(config_file_path(), dirs[i], strlen(dirs[i]))) {
            fail(error, tn("Settings must be outside the installed package"));
            goto end;
        }
    size_t installed_bytes, target_bytes;
    struct statvfs space;
    if (update_archive_installed_bytes(dirs, &installed_bytes) || update_archive_bytes(ipk, &target_bytes))
        goto end;
    unsigned long long required = 3ULL * installed_bytes + 3ULL * target_bytes + 32 * 1024 * 1024;
    if (statvfs(dir, &space) || (unsigned long long)space.f_bavail * space.f_frsize < required || statvfs(app, &space)
        || (unsigned long long)space.f_bavail * space.f_frsize < required) {
        fail(error, tn("Not enough free space for safe update recovery"));
        goto end;
    }
    cJSON *p = cJSON_CreateObject(), *hbc = NULL;
    int available = !accepted(HBC "getConfiguration", p, &hbc) && cJSON_IsTrue(js_get(hbc, "root"));
    cJSON_Delete(p);
    cJSON_Delete(hbc);
    if (!available || access(ELEVATE, X_OK) || access("/usr/bin/luna-send", X_OK)) {
        fail(error, tn("Homebrew Channel installation tools are unavailable"));
        goto end;
    }
    char *terminal = NULL;
    int terminal_code = 0;
    char *terminal_args[] = { "script", "-q", "-c", "printf homeplus-update-terminal", "/dev/null", NULL };
    int terminal_failed = run_exec_capture("script", terminal_args, 15000, &terminal, &terminal_code);
    int terminal_ok = !terminal_failed && !terminal_code && terminal && strstr(terminal, "homeplus-update-terminal");
    free(terminal);
    if (!terminal_ok) {
        fail(error, tn("Installer terminal is unavailable"));
        goto end;
    }
    char id[25], target[4096], backup[4096], helper[4096], boot[4096], hook[4096];
    if (random_hex(id, 12))
        goto end;
    snprintf(target, sizeof target, "%s/%s-target.ipk", dir, id);
    snprintf(backup, sizeof backup, "%s/%s-previous.ipk", dir, id);
    snprintf(helper, sizeof helper, "%s/worker", dir);
    snprintf(boot, sizeof boot, "%s/boot.sh", dir);
    const char *init = env_str("HOMEPLUS_INITD_DIR", "/var/lib/webosbrew/init.d");
    snprintf(hook, sizeof hook, "%s/01-homeplus-update", init);
    struct stat st;
    if (!lstat(hook, &st)) {
        char old[4096];
        ssize_t n = readlink(hook, old, sizeof old - 1);
        if (n < 0)
            goto end;
        old[n] = 0;
        if (strcmp(old, boot))
            goto end;
    } else if (errno != ENOENT)
        goto end;
    size_t bytes;
    char *data = read_file_all(ipk, LIMIT, &bytes);
    if (!data)
        goto end;
    int copied = write_file_durable(target, data, bytes, 0600);
    free(data);
    if (copied || update_archive_hash(target, hash) || strcmp(hash, sha256)
        || update_archive_backup(backup, dirs, HOMEPLUS_VERSION, error))
        goto end;
    cJSON *backup_inv = update_archive_inspect(backup, HOMEPLUS_VERSION, error);
    if (!backup_inv)
        goto end;
    s = cJSON_CreateObject();
    cJSON_AddNumberToObject(s, "schemaVersion", 1);
    cJSON_AddBoolToObject(s, "active", true);
    put(s, "id", id);
    put(s, "version", version);
    put(s, "previousVersion", HOMEPLUS_VERSION);
    put(s, "sha256", sha256);
    put(s, "url", url);
    put(s, "appDir", app);
    put(s, "serviceDir", svc);
    put(s, "packageDir", package);
    put(s, "backup", backup);
    put(s, "target", target);
    put(s, "hook", hook);
    put(s, "boot", boot);
    put(s, "initDir", init);
    cJSON_AddNumberToObject(s, "port", S.port > 0 ? S.port : DEFAULT_HTTP_PORT);
    cJSON_AddItemToObject(s, "targetInventory", inv);
    inv = NULL;
    cJSON_AddItemToObject(s, "backupInventory", backup_inv);
    cJSON *home_cfg = cJSON_CreateObject();
    const char *home_keys[] = { "homeMode", "homeOverride", "defaultHomeEnabled", "startupEnabled" };
    for (size_t i = 0; i < sizeof home_keys / sizeof *home_keys; i++) {
        const cJSON *v = js_get(cfg, home_keys[i]);
        if (v)
            cJSON_AddItemToObject(home_cfg, home_keys[i], cJSON_Duplicate(v, 1));
    }
    cJSON *live = request(s, "status", NULL);
    if (!live || cJSON_IsTrue(js_get(live, "homeSetupBusy")) || strcmp(str(live, "id"), DEFAULT_SVC_ID)
        || strcmp(str(live, "version"), HOMEPLUS_VERSION)) {
        cJSON_Delete(live);
        cJSON_Delete(home_cfg);
        goto end;
    }
    cJSON_AddBoolToObject(s, "homeChooser", !strcmp(str(live, "homeMode"), "chooser"));
    if (!strcmp(str(live, "homeMode"), "off"))
        js_set(home_cfg, "homeOverride", cJSON_CreateFalse());
    cJSON_Delete(live);
    cJSON_AddItemToObject(s, "home", home_cfg);
    char config_backup[4096], guard[4096], startup[4096];
    snprintf(config_backup, sizeof config_backup, "%s/%s-config.json", dir, id);
    snprintf(guard, sizeof guard, "%s/state.json",
        env_str("HOMEPLUS_DEFAULT_HOME_DIR", "/var/lib/webosbrew/homeplus-default-home"));
    snprintf(startup, sizeof startup, "%s/50-homeplus", init);
    if (update_worker_preserve(s, config_file_path(), config_backup, guard, startup, error))
        goto end;
    put(s, "preparedBoot", bootid);
    if (update_archive_hash(backup, hash))
        goto end;
    put(s, "backupHash", hash);
    StrBuf script = { 0 };
    sb_puts(&script, "#!/bin/sh\n");
    quote(&script, helper);
    sb_puts(&script, " --update-worker --start ");
    quote(&script, file);
    sb_putc(&script, '\n');
    int prepared = dhg_copy_self_durable(helper) || write_file_durable(boot, script.data, script.len, 0700);
    sb_free(&script);
    if (prepared)
        goto end;
    if (phase(file, s, "prepared", tn("Preparing independent installation")))
        goto end;
    if (symlink(boot, hook) && errno != EEXIST)
        goto end;
    if (dhg_sync_dir(init))
        goto end;
    StrBuf cmd = { 0 };
    quote(&cmd, helper);
    sb_puts(&cmd, " --update-worker --start ");
    quote(&cmd, file);
    p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "command", cmd.data);
    sb_free(&cmd);
    close(lock);
    lock = -1;
    int started = !accepted(HBC "exec", p, NULL);
    cJSON_Delete(p);
    if (!started) {
        fail(error, tn("Independent installer did not start; recovery remains armed"));
        goto end;
    }
    char ready[4096];
    snprintf(ready, sizeof ready, "%s.ready", file);
    int64_t until = monotonic_ms() + 5000;
    while (monotonic_ms() < until) {
        cJSON *r = load(ready);
        int same = r && !strcmp(str(r, "id"), id);
        cJSON_Delete(r);
        if (same) {
            rc = 0;
            break;
        }
        usleep(50000);
    }
end:
    if (rc && s) {
        int own = lock >= 0 ? lock : lock_dir(dir);
        if (own >= 0) {
            cJSON *current = load(file);
            if (current && !strcmp(str(current, "id"), str(s, "id")) && !strcmp(str(current, "phase"), "prepared")) {
                js_set(current, "active", cJSON_CreateFalse());
                if (!phase(file, current, "error", tn("Independent installer did not start; update cancelled")))
                    remove_hook(current);
            }
            cJSON_Delete(current);
            if (own != lock)
                close(own);
        }
    }
    cJSON_Delete(previous);
    cJSON_Delete(cfg);
    cJSON_Delete(inv);
    cJSON_Delete(s);
    if (lock >= 0)
        close(lock);
    return rc ? fail(error, tn("Cannot safely prepare the independent update worker")) : 0;
}
