#include <main/workervault.h>
#include <http/serverprocessconfig.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <linux/capability.h>
#include <signal.h>
#include <unistd.h>
#include <util/autostr.h>

static int failures;
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno); \
    ++failures; } } while (0)

enum ScanFault { NO_FAULT, READDIR_ERROR, READLINK_ERROR, READLINK_TRUNCATED };
static ScanFault scanFault;

extern "C" struct dirent *__real_readdir(DIR *dir);
extern "C" struct dirent *__wrap_readdir(DIR *dir)
{
    if (scanFault == READDIR_ERROR)
    {
        errno = EIO;
        return NULL;
    }
    return __real_readdir(dir);
}

extern "C" ssize_t __real_readlink(const char *path, char *buf, size_t size);
extern "C" ssize_t __wrap_readlink(const char *path, char *buf, size_t size)
{
    if (scanFault == READLINK_ERROR)
    {
        errno = EIO;
        return -1;
    }
    if (scanFault == READLINK_TRUNCATED)
        return size;
    return __real_readlink(path, buf, size);
}


template <class... Parts>
static AutoStr2 join(const Parts &...parts)
{
    const AutoStr2 strings[] = {parts...};
    AutoStr2 result("");
    const AutoStr2 *end = strings + sizeof...(parts);
    for (const AutoStr2 *p = strings; p != end; ++p)
        result.append(p->c_str(), p->len());
    return result;
}

static void writeFile(const AutoStr2 &path, const char *text, mode_t mode = 0644)
{
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    CHECK(fd != -1);
    if (fd == -1) return;
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    CHECK(fchmod(fd, mode) == 0);
    close(fd);
}

static AutoStr2 readFile(const AutoStr2 &path)
{
    int fd = open(path.c_str(), O_RDONLY);
    if (fd == -1) return "";
    char text[100];
    ssize_t n = read(fd, text, sizeof(text));
    close(fd);
    return n < 0 ? AutoStr2("") : AutoStr2(text, n);
}

static void removeTree(const AutoStr2 &path)
{
    struct stat st;
    if (lstat(path.c_str(), &st) == -1) return;
    if (!S_ISDIR(st.st_mode)) { unlink(path.c_str()); return; }
    chmod(path.c_str(), 0700);
    DIR *dir = opendir(path.c_str());
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)))
    {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        removeTree(join(path, "/", entry->d_name));
    }
    closedir(dir);
    rmdir(path.c_str());
}

static void testWorkerHandoff(const AutoStr2 &base)
{
    AutoStr2 path = join(base, "/runtime");
    CHECK(mkdir(path.c_str(), 0700) == 0);
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY);
    CHECK(fd != -1);
    if (fd == -1)
        return;
    const char *names[] = {"app.sock.pid", ".rtreport.2.json.tmp", "other", "linked.pid"};
    for (const char **p = names; p != names + 4; ++p)
    {
        writeFile(join(path, "/", *p), "");
        CHECK(fchownat(fd, *p, 65534, 65534, 0) == 0);
    }
    CHECK(linkat(fd, "linked.pid", fd, "alias", 0) == 0);
    CHECK(symlinkat("other", fd, "link.pid") == 0);
    CHECK(fchown(fd, 65534, 65534) == 0);
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    proc.setWrkUid(65533);
    proc.setGid(65533);
    CHECK(proc.handoffWorkerDir(fd, true) == 0);
    struct stat st;
    for (const char **p = names; p != names + 4; ++p)
    {
        CHECK(fstatat(fd, *p, &st, 0) == 0);
        CHECK(st.st_uid == (p < names + 2 ? 65533u : 65534u));
    }
    CHECK(fstat(fd, &st) == 0 && st.st_uid == 65533);
    close(fd);
}

int main(int argc, char **argv)
{
    if (geteuid() != 0)
    {
        puts("SKIP: requires root for protected-path and namespace tests");
        return 77;
    }
    bool mounts = argc > 1 && !strcmp(argv[1], "--mount");
    char temp[] = "/tmp/ols-worker-ns-XXXXXX";
    CHECK(mkdtemp(temp) != NULL);
    AutoStr2 base(temp), target = join(base, "/view"), source = join(base, "/input");
    AutoStr2 policy = join(base, "/policy"), storage = join(base, "/storage");
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    proc.setUid(65533);
    CHECK(proc.configWorkerUser(NULL, true) != NULL);
    CHECK(proc.configWorkerUser("", true) != NULL);
    CHECK(proc.configWorkerUser("root", true) != NULL);
    CHECK(proc.configWorkerUser("nobody", true) == NULL);
    CHECK(proc.isDedicatedWorkerUid(65534));
    CHECK(proc.configWorkerUser(NULL, false) == NULL);
    CHECK(proc.getWrkUid() == proc.getUid());
    proc.setUid(65534);
    CHECK(proc.configWorkerUser("nobody", true) != NULL);
    testWorkerHandoff(base);
    CHECK(mkdir(target.c_str(), 0755) == 0);
    CHECK(mkdir(source.c_str(), 0755) == 0);
    writeFile(join(target, "/secret"), "host-secret");
    writeFile(join(source, "/data"), "snapshot-one");
    writeFile(join(source, "/helper"), "#!/bin/sh\nexit 0\n", 04755);
    CHECK(symlink((join(source, "/data")).c_str(), (join(source, "/link")).c_str()) == 0);
    CHECK(symlink("view", (join(base, "/alias")).c_str()) == 0);
    AutoStr2 good = join(target, " dir\n", base, "/alias dir\n", source, "/data ", target, "/data copy\n",
        source, "/link ", base, "/alias/link copy\n", source, "/helper ", target, "/helper copy\n", base,
        "/missing dir-try\n", source, "/missing ", target, "/missing copy-try\n");
    writeFile(policy, good.c_str());
    WorkerVault validated;
    CHECK(validated.prepare(policy.c_str(), storage.c_str(), true) == 0);
    CHECK(validated.rootCount() == 1);
    CHECK(access(storage.c_str(), F_OK) == -1 && errno == ENOENT);
    WorkerVault ns;
    CHECK(ns.prepare(policy.c_str(), storage.c_str(), false) == 0);
    if (*ns.error()) fprintf(stderr, "%s\n", ns.error());
    AutoStr2 generation(ns.generation());
    CHECK(generation.len() != 0);
    CHECK(ns.rootCount() == 1);
    CHECK(readFile(join(generation, target, "/data")) == "snapshot-one");
    CHECK(readFile(join(generation, target, "/link")) == "snapshot-one");
    CHECK(access((join(generation, target, "/secret")).c_str(), F_OK) == -1);
    struct stat a, b;
    CHECK(stat((join(source, "/data")).c_str(), &a) == 0);
    CHECK(lstat((join(generation, target, "/link")).c_str(), &b) == 0);
    CHECK(S_ISREG(b.st_mode) && a.st_ino != b.st_ino);
    CHECK(stat((join(generation, target, "/helper")).c_str(), &b) == 0);
    CHECK((b.st_mode & 07022) == 0 && (b.st_mode & 0111) == 0111);
    writeFile(join(source, "/data"), "snapshot-two");
    CHECK(readFile(join(generation, target, "/data")) == "snapshot-one");
    WorkerVault fresh;
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(generation == fresh.generation());
    CHECK(strstr(fresh.report(), "reuse prepared vault") != NULL);
    CHECK(readFile(join(fresh.generation(), target, "/data")) == "snapshot-one");
    // Unchanged starts do not even open copy sources.
    CHECK(rename(join(source, "/data").c_str(), join(source, "/away").c_str()) == 0);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(generation == fresh.generation());
    CHECK(rename(join(source, "/away").c_str(), join(source, "/data").c_str()) == 0);
    AutoStr2 stamp = join(policy, ".stamp");
    writeFile(stamp, "");
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(!(generation == fresh.generation()));
    CHECK(readFile(join(fresh.generation(), target, "/data")) == "snapshot-two");
    AutoStr2 cached(fresh.generation());
    // No live lease is needed for the matching cache to survive a cold start.
    {
        WorkerVault cold;
        CHECK(cold.prepare(policy.c_str(), storage.c_str(), false) == 0);
        CHECK(cached == cold.generation());
    }
    // A timestamp-only change forces refresh, with no sleep or clock resolution assumption.
    CHECK(stat(stamp.c_str(), &a) == 0);
    struct timespec times[2] = {a.st_atim, a.st_mtim};
    ++times[1].tv_sec;
    CHECK(utimensat(AT_FDCWD, stamp.c_str(), times, 0) == 0);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(!(cached == fresh.generation()));
    CHECK(access(cached.c_str(), F_OK) == -1 && errno == ENOENT);
    cached = fresh.generation();
    CHECK(unlink(stamp.c_str()) == 0);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(!(cached == fresh.generation()));
    // Touching the policy itself also forces a rebuild.
    cached = fresh.generation();
    CHECK(stat(policy.c_str(), &a) == 0);
    times[0] = a.st_atim;
    times[1] = a.st_mtim;
    ++times[1].tv_sec;
    CHECK(utimensat(AT_FDCWD, policy.c_str(), times, 0) == 0);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(!(cached == fresh.generation()));
    // Missing/invalid cache metadata cannot authorize reuse.
    cached = fresh.generation();
    writeFile(join(cached, "/.cache"), "incomplete", 0600);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(!(cached == fresh.generation()));
    cached = fresh.generation();
    CHECK(unlink(join(cached, "/.cache").c_str()) == 0);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(!(cached == fresh.generation()));
    writeFile(stamp, "", 0666);
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == -1);
    CHECK(unlink(stamp.c_str()) == 0);
    // All builders exit; a later instance must still reuse the generation.
    {
        WorkerVault cold;
        CHECK(cold.prepare(policy.c_str(), storage.c_str(), false) == 0);
        cached = cold.generation();
    }
    CHECK(fresh.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(cached == fresh.generation());

    const AutoStr2 invalid[] = {
        "", "# empty\n", "/ dir\n", "/usr dir\n", join(target, " tmpfs\n"),
        join(target, " dir unexpected\n"), join(target, " dir\n", source, "/data /elsewhere copy\n"),
        join(target, " dir\n", source, "/data ", target, "/../escape copy\n"),
        join(target, " dir\n", source, "/data ", target, " copy\n"),
        join(target, " dir\n", source, "/missing ", target, "/missing copy\n"),
        join(target, " dir\n", source, "/data ", target, "/data copy\n", source, "/data ", base,
        "/alias/data copy\n"),
        join(target, " dir\n", source, "/data ", target, "/a copy\n", source, "/data ", target,
        "/a/b copy\n"),
        join("\"", target, " dir\n"),
        join(base, "/missing dir-try\n")
    };
    for (const AutoStr2 *it = invalid, *end = invalid + sizeof(invalid) / sizeof(invalid[0]);
         it != end; ++it)
    {
        writeFile(policy, it->c_str());
        WorkerVault test;
        CHECK(test.prepare(policy.c_str(), storage.c_str(), true) == -1);
        CHECK(*test.error());
    }
    writeFile(policy, good.c_str(), 0666);
    WorkerVault unsafe;
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    writeFile(policy, good.c_str());
    CHECK(chown(policy.c_str(), 65534, 65534) == 0);
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chown(policy.c_str(), 0, 0) == 0);
    // A trusted admin may own policy, but not a copied executable/data source.
    CHECK(chown(policy.c_str(), 65534, 65534) == 0);
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true, 65534) == 0);
    CHECK(chown(policy.c_str(), 0, 0) == 0);
    CHECK(chmod((join(source, "/data")).c_str(), 0666) == 0);
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chmod((join(source, "/data")).c_str(), 0644) == 0);
    CHECK(mkfifo((join(source, "/fifo")).c_str(), 0644) == 0);
    writeFile(policy, (join(target, " dir\n", source, "/fifo ", target, "/fifo copy\n")).c_str());
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), false) == -1);
    CHECK(unlink((join(source, "/fifo")).c_str()) == 0);
    CHECK(mkdir((join(source, "/directory")).c_str(), 0755) == 0);
    writeFile(join(source, "/directory/file"), "directory-data");
    writeFile(policy, (join(target, " dir\n", source, "/directory ", target, "/nested copy\n")).c_str());
    WorkerVault directory;
    CHECK(directory.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(readFile(join(AutoStr2(directory.generation()), target, "/nested/file")) == "directory-data");
    CHECK(symlink("directory", (join(source, "/dirlink")).c_str()) == 0);
    writeFile(policy, (join(target, " dir\n", source, " ", target, "/all copy\n")).c_str());
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), false) == -1);
    writeFile(policy, good.c_str());
    // Storage aliases must not hide a generation beneath its own replacement.
    CHECK(unsafe.prepare(policy.c_str(), (join(base, "/alias/store")).c_str(), true) == -1);
    CHECK(unsafe.prepare(policy.c_str(), (join(base, "/alias/store")).c_str(), false) == -1);
    CHECK(access((join(target, "/store")).c_str(), F_OK) == -1 && errno == ENOENT);
    CHECK(chmod(storage.c_str(), 0777) == 0);
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chmod(storage.c_str(), 0700) == 0);
    CHECK(unsafe.prepare(policy.c_str(), (join(base, "/missing/store")).c_str(), true) == -1);
    CHECK(symlink("storage", (join(base, "/store-link")).c_str()) == 0);
    CHECK(unsafe.prepare(policy.c_str(), (join(base, "/store-link")).c_str(), true) == -1);
    CHECK(unsafe.prepare(policy.c_str(), "/", true) == -1);
    // Data-owner exceptions cover only declared prefixes, including ancestors.
    CHECK(mkdir((join(source, "/service")).c_str(), 0755) == 0);
    CHECK(chown((join(source, "/service")).c_str(), 65534, 65534) == 0);
    writeFile(join(source, "/service/resolver"), "nameserver 127.0.0.53\n");
    CHECK(chown((join(source, "/service/resolver")).c_str(), 65534, 65534) == 0);
    AutoStr2 service = join(source, "/service nobody data-owner\n", target, " dir\n", source,
        "/service/resolver ", target, "/resolver copy\n");
    writeFile(policy, service.c_str());
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(readFile(join(AutoStr2(unsafe.generation()), target, "/resolver"))
          == "nameserver 127.0.0.53\n");
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true, 0, 65534) == -1);
    CHECK(chmod((join(source, "/service/resolver")).c_str(), 0755) == 0);
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chmod((join(source, "/service/resolver")).c_str(), 0644) == 0);
    CHECK(chown((join(source, "/data")).c_str(), 65534, 65534) == 0);
    writeFile(policy, (join(service, source, "/data ", target, "/outside copy\n")).c_str());
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chown((join(source, "/data")).c_str(), 0, 0) == 0);
    CHECK(symlink((join(source, "/data")).c_str(), (join(source, "/service/escape")).c_str()) == 0);
    writeFile(policy, (join(service, source, "/service/escape ", target, "/escape copy\n")).c_str());
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chmod((join(source, "/service")).c_str(), 0777) == 0);
    writeFile(policy, service.c_str());
    CHECK(unsafe.prepare(policy.c_str(), storage.c_str(), true) == -1);
    CHECK(chmod((join(source, "/service")).c_str(), 0755) == 0);
    writeFile(policy, good.c_str());

    // A lease protects orphan helpers as well as the master's future respawns.
    AutoStr2 orphanGeneration;
    pid_t helper;
    int ready[2];
    CHECK(pipe(ready) == 0);
    {
        WorkerVault ephemeral;
        CHECK(ephemeral.prepare(policy.c_str(), storage.c_str(), false) == 0);
        orphanGeneration = ephemeral.generation();
        helper = fork();
        CHECK(helper >= 0);
        if (!helper)
        {
            close(ready[0]);
            if (mounts && ephemeral.enter()) _exit(1);
            CHECK(write(ready[1], "x", 1) == 1);
            close(ready[1]);
            if (mounts)
            {
                execl("/bin/sleep", "sleep", "60", (char *)NULL);
                _exit(1);
            }
            pause();
            _exit(0);
        }
    }
    close(ready[1]);
    char readyByte;
    CHECK(read(ready[0], &readyByte, 1) == 1);
    close(ready[0]);
    writeFile(stamp, "force a new generation while helper drains");
    WorkerVault collector;
    CHECK(collector.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(access(orphanGeneration.c_str(), F_OK) == 0);
    CHECK(access(generation.c_str(), F_OK) == 0);
    CHECK(kill(helper, SIGTERM) == 0);
    CHECK(waitpid(helper, NULL, 0) == helper);
    CHECK(mkdir((join(storage, "/generation-legacy")).c_str(), 0700) == 0);
    CHECK(collector.prepare(policy.c_str(), storage.c_str(), false) == 0);
    CHECK(access(orphanGeneration.c_str(), F_OK) == -1 && errno == ENOENT);
    CHECK(access((join(storage, "/generation-legacy")).c_str(), F_OK) == 0);
    CHECK(access(generation.c_str(), F_OK) == 0);

    pid_t unprivileged = fork();
    CHECK(unprivileged >= 0);
    if (!unprivileged)
    {
        if (setgid(65534) || setuid(65534)) _exit(1);
        WorkerVault test;
        _exit(test.prepare(policy.c_str(), storage.c_str(), true) == -1
              && strstr(test.error(), "requires root startup") ? 0 : 1);
    }
    int unprivilegedStatus = 0;
    CHECK(waitpid(unprivileged, &unprivilegedStatus, 0) == unprivileged);
    CHECK(WIFEXITED(unprivilegedStatus) && WEXITSTATUS(unprivilegedStatus) == 0);
    if (mounts && !failures)
    {
        CHECK(ns.probe() == 0);
        const ScanFault faults[] = {READDIR_ERROR, READLINK_ERROR, READLINK_TRUNCATED};
        for (ScanFault fault : faults)
        {
            // probe() enters in a child and returns its setup diagnostic.
            scanFault = fault;
            int result = ns.probe();
            scanFault = NO_FAULT;
            CHECK(result == -1);
            CHECK(strstr(ns.error(), fault == READDIR_ERROR ? "scan inherited descriptors"
                                                            : "resolve inherited descriptor"));
        }
        pid_t incapable = fork();
        CHECK(incapable >= 0);
        if (!incapable)
        {
            struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
            struct __user_cap_data_struct caps[2] = {};
            if (syscall(SYS_capset, &header, caps)) _exit(1);
            _exit(ns.probe() == -1 && strstr(ns.error(), "Operation not permitted") ? 0 : 1);
        }
        int incapableStatus;
        CHECK(waitpid(incapable, &incapableStatus, 0) == incapable);
        CHECK(WIFEXITED(incapableStatus) && WEXITSTATUS(incapableStatus) == 0);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child)
        {
            int stale = open(target.c_str(), O_RDONLY | O_DIRECTORY);
            int outside = open(source.c_str(), O_RDONLY | O_DIRECTORY);
            int pathHandle = open((join(source, "/data")).c_str(), O_PATH);
            CHECK(stale >= 0 && outside >= 0 && pathHandle >= 0);
            CHECK(chdir(target.c_str()) == 0);
            if (ns.enter()) { fprintf(stderr, "%s\n", ns.error()); _exit(1); }
            char cwd[PATH_MAX];
            CHECK(getcwd(cwd, sizeof(cwd)) && target == cwd);
            CHECK(readFile("data") == "snapshot-one");
            CHECK(readFile("secret").len() == 0);
            CHECK(fcntl(stale, F_GETFD) == -1 && errno == EBADF);
            CHECK(fcntl(outside, F_GETFD) == -1 && errno == EBADF);
            CHECK(fcntl(pathHandle, F_GETFD) == -1 && errno == EBADF);
            CHECK(openat(outside, "../view/secret", O_RDONLY) == -1 && errno == EBADF);
            CHECK(readFile(join(target, "/secret")).len() == 0);
            CHECK(readFile(join(target, "/data")) == "snapshot-one");
            CHECK(readFile(join(base, "/alias/link")) == "snapshot-one");
            int fd = open((join(target, "/new")).c_str(), O_CREAT | O_WRONLY, 0600);
            CHECK(fd == -1 && errno == EROFS);
            if (fd != -1) close(fd);
            CHECK(setgid(65534) == 0);
            CHECK(setuid(65534) == 0);
            CHECK(access(storage.c_str(), R_OK) == -1);
            _exit(failures ? 1 : 0);
        }
        int status = 0;
        CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(readFile(join(target, "/secret")) == "host-secret");
        pid_t keepCwd = fork();
        CHECK(keepCwd >= 0);
        if (!keepCwd)
        {
            if (chdir(source.c_str()) || ns.enter()) _exit(1);
            char cwd[PATH_MAX];
            _exit(getcwd(cwd, sizeof(cwd)) && source == cwd ? 0 : 1);
        }
        CHECK(waitpid(keepCwd, &status, 0) == keepCwd);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    removeTree(base);
    printf("worker vault: %u checks, %d failures%s\n", checks, failures,
           mounts ? " (including mount child)" : " (mount checks require --mount)");
    return failures ? 1 : 0;
}
