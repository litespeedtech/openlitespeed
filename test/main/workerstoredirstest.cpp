/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2026  LiteSpeed Technologies, Inc.                 *
*                                                                            *
*    This program is free software: you can redistribute it and/or modify    *
*    it under the terms of the GNU General Public License as published by    *
*    the Free Software Foundation, either version 3 of the License, or       *
*    (at your option) any later version.                                     *
*                                                                            *
*    This program is distributed in the hope that it will be useful,         *
*    but WITHOUT ANY WARRANTY; without even the implied warranty of          *
*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the            *
*    GNU General Public License for more details.                            *
*                                                                            *
*    You should have received a copy of the GNU General Public License       *
*    along with this program. If not, see http://www.gnu.org/licenses/.      *
*****************************************************************************/
#ifdef RUN_TEST

#include <http/serverprocessconfig.h>
#include <main/workerstoredirs.h>
#include "unittest-cpp/UnitTest++.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{

struct TempDir
{
    char path[64];
    int  fd;
    TempDir()
    {
        strcpy(path, "workerstoredirs.XXXXXX");
        fd = mkdtemp(path) ? open(path, O_RDONLY | O_DIRECTORY) : -1;
    }
    ~TempDir()
    {
        if (fd != -1)
            close(fd);
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", path);
        if (system(cmd) == -1)
        {}
    }
};

bool exists(int dirFd, const char *pName)
{
    struct stat st;
    return fstatat(dirFd, pName, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

void makeDir(int dirFd, const char *pName)
{
    mkdirat(dirFd, pName, 0770);
}

void makeFile(int dirFd, const char *pName)
{
    int fd = openat(dirFd, pName, O_WRONLY | O_CREAT, 0660);
    if (fd != -1)
        close(fd);
}

int countTrash(int dirFd)
{
    int fd = openat(dirFd, ".", O_RDONLY | O_DIRECTORY);
    DIR *dir = fdopendir(fd);
    int n = 0;
    struct dirent *pEnt;
    while ((pEnt = readdir(dir)) != NULL)
        n += (strncmp(pEnt->d_name, ".cachetrash.", 12) == 0);
    closedir(dir);
    return n;
}

}


TEST(WorkerStoreDirs_staleEntries)
{
    CHECK(!WorkerStoreDirs::isStaleEntry("a", ""));
    CHECK(!WorkerStoreDirs::isStaleEntry("priv", ""));
    CHECK(!WorkerStoreDirs::isStaleEntry(".cacheman.shm", ""));
    CHECK(WorkerStoreDirs::isStaleEntry("w1001", ""));
    CHECK(WorkerStoreDirs::isStaleEntry(".cachetrash.1.0", ""));

    CHECK(WorkerStoreDirs::isStaleEntry("0", "w1001"));
    CHECK(WorkerStoreDirs::isStaleEntry("f", "w1001"));
    CHECK(WorkerStoreDirs::isStaleEntry("priv", "w1001"));
    CHECK(WorkerStoreDirs::isStaleEntry(".cacheman.lock", "w1001"));
    CHECK(WorkerStoreDirs::isStaleEntry("w1002", "w1001"));
    CHECK(!WorkerStoreDirs::isStaleEntry("w1001", "w1001"));

    CHECK(!WorkerStoreDirs::isStaleEntry("g", "w1001"));
    CHECK(!WorkerStoreDirs::isStaleEntry("w", "w1001"));
    CHECK(!WorkerStoreDirs::isStaleEntry("w12x", "w1001"));
    CHECK(!WorkerStoreDirs::isStaleEntry("example.com", "w1001"));
    CHECK(!WorkerStoreDirs::isStaleEntry("ab", "w1001"));
}


TEST(WorkerStoreDirs_moveAndRemoveRootStore)
{
    TempDir d;
    CHECK(d.fd != -1);
    makeDir(d.fd, "a");
    makeDir(d.fd, "a/b");
    makeFile(d.fd, "a/b/entry");
    makeDir(d.fd, "priv");
    makeFile(d.fd, ".cacheman.shm");
    makeDir(d.fd, "w1001");
    makeDir(d.fd, "w1002");
    makeDir(d.fd, "vhost");

    CHECK_EQUAL(0, WorkerStoreDirs::moveStaleEntries(d.fd, "w1001"));
    CHECK(!exists(d.fd, "a"));
    CHECK(!exists(d.fd, "priv"));
    CHECK(!exists(d.fd, ".cacheman.shm"));
    CHECK(!exists(d.fd, "w1002"));
    CHECK(exists(d.fd, "w1001"));
    CHECK(exists(d.fd, "vhost"));
    CHECK_EQUAL(1, countTrash(d.fd));

    CHECK_EQUAL(0, WorkerStoreDirs::removeTrash(d.fd, -1));
    CHECK_EQUAL(0, countTrash(d.fd));
    CHECK(exists(d.fd, "w1001"));
    CHECK(exists(d.fd, "vhost"));
}


TEST(WorkerStoreDirs_lockedStoreStays)
{
    TempDir d;
    CHECK(d.fd != -1);
    makeDir(d.fd, "w1002");
    makeDir(d.fd, "a");

    int live = openat(d.fd, "w1002", O_RDONLY | O_DIRECTORY);
    CHECK(flock(live, LOCK_SH) == 0);
    int root = open(d.path, O_RDONLY | O_DIRECTORY);
    CHECK(flock(root, LOCK_SH) == 0);

    CHECK_EQUAL(2, WorkerStoreDirs::moveStaleEntries(d.fd, "w1001"));
    CHECK(exists(d.fd, "w1002"));
    CHECK(exists(d.fd, "a"));

    close(live);
    close(root);
    CHECK_EQUAL(0, WorkerStoreDirs::moveStaleEntries(d.fd, "w1001"));
    CHECK(!exists(d.fd, "w1002"));
    CHECK(!exists(d.fd, "a"));
    WorkerStoreDirs::removeTrash(d.fd, -1);
}


TEST(WorkerStoreDirs_removeDoesNotFollowLinks)
{
    TempDir d;
    TempDir outside;
    CHECK(d.fd != -1 && outside.fd != -1);
    makeFile(outside.fd, "keep");
    char target[PATH_MAX];
    CHECK(realpath(outside.path, target) != NULL);

    makeDir(d.fd, "w1002");
    CHECK(symlinkat(target, d.fd, "w1002/link") == 0);
    CHECK(symlinkat(target, d.fd, "w1003") == 0);

    CHECK_EQUAL(0, WorkerStoreDirs::moveStaleEntries(d.fd, ""));
    CHECK_EQUAL(0, WorkerStoreDirs::removeTrash(d.fd, -1));
    CHECK(!exists(d.fd, "w1002"));
    CHECK(exists(d.fd, "w1003"));
    CHECK(exists(outside.fd, "keep"));
}


TEST(WorkerStoreDirs_openStore)
{
    TempDir d;
    CHECK(d.fd != -1);
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    uid_t saved = proc.getWrkUid();
    char path[256];

    proc.setWrkUid(proc.getUid());
    snprintf(path, sizeof(path), "%s/", d.path);
    int fd = dup(d.fd);
    CHECK_EQUAL(fd, WorkerStoreDirs::openStore(fd, path, sizeof(path), 0700));
    close(fd);

    proc.setWrkUid(proc.getUid() + 1);
    char name[16];
    WorkerStoreDirs::getStoreName(name, sizeof(name));
    fd = WorkerStoreDirs::openStore(dup(d.fd), path, sizeof(path), 0700);
    CHECK(fd != -1);
    CHECK(exists(d.fd, name));
    struct stat st;
    CHECK(fstatat(d.fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0
          && (st.st_mode & 07777) == 0700);
    char expect[256];
    snprintf(expect, sizeof(expect), "%s/%s/", d.path, name);
    CHECK_EQUAL(expect, path);
    if (fd != -1)
        close(fd);
    proc.setWrkUid(saved);
}

#endif
