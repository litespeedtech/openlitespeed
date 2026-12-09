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

#include <main/serverodc.h>
#include <modules/cache/dirhashcachestore.h>
#include <modules/cache/shmcachemanager.h>
#include "unittest-cpp/UnitTest++.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{

int openFds()
{
    int n = 0;
    for (int fd = 0; fd < 1024; ++fd)
        n += (fcntl(fd, F_GETFD) != -1);
    return n;
}

int openDot(int dirfd, void *)
{
    return openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

bool useAnchor(ls_odc_anchor_t *pAnchor)
{
    int fd = ls_odc_with_anchor(pAnchor, openDot, NULL);
    if (fd == -1)
        return false;
    close(fd);
    return true;
}

}


TEST(ServerOdc_masterCacheFdsCloseForServing)
{
    ls_odc_t *pMaster = ServerOdc::master();
    CHECK(pMaster != NULL);
    CHECK(ServerOdc::master() == pMaster);
    if (!pMaster)
        return;

    char dir[] = "serverodc.XXXXXX";
    char abs[PATH_MAX];
    CHECK(mkdtemp(dir) != NULL && realpath(dir, abs) != NULL);
    int before = openFds();
    ls_odc_anchor_t *pAnchor = ls_odc_anchor_new(pMaster, abs,
                                                 LS_ODC_TRUST_ANCHOR);
    CHECK(pAnchor != NULL);
    CHECK(openFds() == before);

    CHECK(useAnchor(pAnchor));
    CHECK(openFds() == before + 1);
    ServerOdc::onTimer();
    CHECK(openFds() == before + 1);

    ServerOdc::onServingStart();
    CHECK(openFds() == before);
    CHECK(useAnchor(pAnchor));
    CHECK(openFds() == before + 1);

    ls_odc_anchor_delete(pAnchor);
    CHECK(openFds() == before);
    rmdir(dir);
}

//The cache manager's SHM files go into the directory fd it is given, not
//the directory its path text names.
TEST(ServerOdc_cacheManagerUsesStorageFd)
{
    char base[] = "serverodccache.XXXXXX";
    CHECK(mkdtemp(base) != NULL);
    char real[PATH_MAX], named[PATH_MAX], file[PATH_MAX];
    snprintf(real, sizeof(real), "%s/real", base);
    snprintf(named, sizeof(named), "%s/named/", base);
    CHECK(mkdir(real, 0770) == 0 && mkdir(named, 0770) == 0);
    int fd = open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd != -1);

    ShmCacheManager *pManager = new ShmCacheManager();
    CHECK(pManager->init(named, fd, getuid()) == 0);
    snprintf(file, sizeof(file), "%s/.cacheman.shm", real);
    CHECK(access(file, F_OK) == 0);
    snprintf(file, sizeof(file), "%s.cacheman.shm", named);
    CHECK(access(file, F_OK) != 0);
    delete pManager;
    close(fd);

    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (system(cmd)) {}
}

//With a root fd, store file operations resolve entry paths below that fd,
//whatever directory the root path text names.
TEST(ServerOdc_cacheStoreFileOpsUseRootFd)
{
    char base[] = "serverodcstore.XXXXXX";
    CHECK(mkdtemp(base) != NULL);
    char real[PATH_MAX], named[PATH_MAX], path[PATH_MAX], to[PATH_MAX];
    snprintf(real, sizeof(real), "%s/real", base);
    snprintf(named, sizeof(named), "%s/named/", base);
    CHECK(mkdir(real, 0770) == 0 && mkdir(named, 0770) == 0);

    DirHashCacheStore store;
    store.setStorageRoot(named);
    store.setRootFd(open(real, O_RDONLY | O_DIRECTORY | O_CLOEXEC));

    snprintf(path, sizeof(path), "%sa", named);
    CHECK(store.makeDir(path, 0770) == 0);
    snprintf(path, sizeof(path), "%sa/entry.tmp", named);
    int fd = store.openFile(path, O_RDWR | O_CREAT | O_EXCL, 0660);
    CHECK(fd != -1);
    if (fd != -1)
        close(fd);
    snprintf(to, sizeof(to), "%sa/entry", named);
    CHECK(store.renameFile(path, to) == 0);
    struct stat st;
    CHECK(store.statFile(to, &st) == 0 && S_ISREG(st.st_mode));
    snprintf(path, sizeof(path), "%s/a/entry", real);
    CHECK(access(path, F_OK) == 0);
    snprintf(path, sizeof(path), "%sa", named);
    CHECK(access(path, F_OK) != 0);

    //A link at an entry name is removed, not followed.
    char link[PATH_MAX], outside[PATH_MAX];
    snprintf(link, sizeof(link), "%s/a/link", real);
    CHECK(symlink("entry", link) == 0);
    snprintf(path, sizeof(path), "%sa/link", named);
    CHECK(store.openFile(path, O_RDONLY) == -1 && errno == ENOENT);
    CHECK(access(link, F_OK) != 0 && errno == ENOENT);

    //Creating through a link at the entry name, exclusive or not, removes
    //the link and creates the file in its place; stat removes it too.
    char target[PATH_MAX];
    snprintf(target, sizeof(target), "%s/a/target", real);
    static const int createFlags[] = { O_RDWR | O_CREAT | O_EXCL,
                                       O_RDWR | O_CREAT | O_TRUNC };
    for (size_t i = 0; i < sizeof(createFlags) / sizeof(createFlags[0]); ++i)
    {
        CHECK(symlink("target", link) == 0);
        fd = store.openFile(path, createFlags[i], 0660);
        CHECK(fd != -1);
        if (fd != -1)
            close(fd);
        CHECK(lstat(link, &st) == 0 && S_ISREG(st.st_mode));
        CHECK(access(target, F_OK) != 0);
        CHECK(store.unlinkFile(path) == 0);
    }
    CHECK(symlink("target", link) == 0);
    CHECK(store.statFile(path, &st) == -1 && errno == ENOENT);
    CHECK(lstat(link, &st) == -1);

    //A link in place of a store directory is removed; creating makes the
    //directory again inside the root.
    snprintf(outside, sizeof(outside), "%s/outside", base);
    CHECK(mkdir(outside, 0770) == 0);
    snprintf(link, sizeof(link), "%s/b", real);
    CHECK(symlink("../outside", link) == 0);
    snprintf(path, sizeof(path), "%sb/c", named);
    CHECK(store.statFile(path, &st) == -1 && errno == ENOENT);
    CHECK(lstat(link, &st) == -1);
    CHECK(symlink("../outside", link) == 0);
    snprintf(path, sizeof(path), "%sb/entry", named);
    fd = store.openFile(path, O_RDWR | O_CREAT | O_EXCL, 0660);
    CHECK(fd != -1);
    if (fd != -1)
        close(fd);
    CHECK(lstat(link, &st) == 0 && S_ISDIR(st.st_mode));
    snprintf(path, sizeof(path), "%s/outside/entry", base);
    CHECK(access(path, F_OK) != 0);
    snprintf(path, sizeof(path), "%sb/entry", named);
    CHECK(store.unlinkFile(path) == 0);
    snprintf(path, sizeof(path), "%sb", named);
    CHECK(store.removeDir(path) == 0);

    DirHashCacheStore noRoot;
    noRoot.setStorageRoot(named);
    CHECK(noRoot.statFile(to, &st) == -1 && errno == EBADF);

    CHECK(store.statFile("/etc/passwd", &st) == -1 && errno == EINVAL);
    CHECK(store.unlinkFile(to) == 0);
    snprintf(path, sizeof(path), "%sa", named);
    CHECK(store.removeDir(path) == 0);
    snprintf(path, sizeof(path), "%s/a", real);
    CHECK(access(path, F_OK) != 0);

    char cmd[PATH_MAX + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", base);
    if (system(cmd)) {}
}

#endif
