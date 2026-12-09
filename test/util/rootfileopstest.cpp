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

/* Link, hard-link and FIFO handling in log, rotation, SHM and cache-directory
 * file operations. */

#include <log4cxx/appender.h>
#include <log4cxx/logger.h>
#include <log4cxx/logrotate.h>
#include <lsr/ls_odc.h>
#include <shm/lsshm.h>
#include <util/gpath.h>
#include <util/gzipbuf.h>
#include "unittest-cpp/UnitTest++.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{

struct TempDir
{
    char path[PATH_MAX];
    TempDir()
    {
        snprintf(path, sizeof(path), "rootfileops.XXXXXX");
        if (!mkdtemp(path))
            path[0] = 0;
        else
        {
            char abs[PATH_MAX];
            if (realpath(path, abs))
                snprintf(path, sizeof(path), "%s", abs);
        }
    }
    ~TempDir()
    {
        if (path[0])
        {
            char cmd[PATH_MAX + 16];
            snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
            if (system(cmd)) {}
        }
    }
    const char *at(char *buf, const char *name) const
    {
        snprintf(buf, PATH_MAX, "%s/%s", path, name);
        return buf;
    }
};

void writeFile(const char *path, const char *text, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd != -1)
    {
        if (write(fd, text, strlen(text))) {}
        fchmod(fd, mode);
        close(fd);
    }
}

off_t fileSize(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_size : -1;
}

mode_t fileMode(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (st.st_mode & 07777) : (mode_t)-1;
}

nlink_t linkCount(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 ? st.st_nlink : 0;
}

bool isRegular(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode);
}

LOG4CXX_NS::Appender *appender(const char *path, int append)
{
    LOG4CXX_NS::Logger::init();
    LOG4CXX_NS::Appender *p = LOG4CXX_NS::Appender::getAppender(path,
                              "appender.ps");
    if (p)
        p->setAppendMode(append);
    return p;
}

}


TEST(RootFileOps_isSingleLinkRegular)
{
    TempDir dir;
    char file[PATH_MAX], other[PATH_MAX];
    writeFile(dir.at(file, "file"), "x", 0644);
    int fd = open(file, O_RDONLY);
    CHECK(fd != -1 && GPath::isSingleLinkRegular(fd));
    CHECK(link(file, dir.at(other, "other")) == 0);
    CHECK(!GPath::isSingleLinkRegular(fd));
    close(fd);
    fd = open(dir.path, O_RDONLY | O_DIRECTORY);
    CHECK(fd != -1 && !GPath::isSingleLinkRegular(fd));
    close(fd);
}


TEST(RootFileOps_adoptServerDir)
{
    TempDir dir;
    char own[PATH_MAX], other[PATH_MAX], sym[PATH_MAX], symSlash[PATH_MAX];
    CHECK(mkdir(dir.at(own, "own"), 0700) == 0);
    CHECK(GPath::adoptServerDir(own, getuid(), getgid(), 0750, 1) == 0);
    CHECK(fileMode(own) == 0750);
    CHECK(GPath::adoptServerDir(own, getuid(), getgid(), 0770, 0) == 0);
    CHECK(fileMode(own) == 0770);

    //A link at the name, with or without a trailing slash, is never followed.
    CHECK(mkdir(dir.at(other, "other"), 0755) == 0);
    CHECK(symlink(other, dir.at(sym, "link")) == 0);
    snprintf(symSlash, sizeof(symSlash), "%s/", sym);
    CHECK(GPath::adoptServerDir(sym, getuid(), getgid(), 0700, 1) == -1);
    CHECK(GPath::adoptServerDir(symSlash, getuid(), getgid(), 0700, 1) == -1);
    CHECK(fileMode(other) == 0755);

    //A pre-existing directory of another user is refused; root's is left alone.
    if (geteuid() != 0)
    {
        CHECK(GPath::adoptServerDir(other, getuid() + 1, getgid(), 0700, 0) == -1);
        CHECK(errno == EPERM);
        CHECK(fileMode(other) == 0755);
    }
    mode_t rootMode = fileMode("/");
    CHECK(GPath::adoptServerDir("/", 65534, 65534, 0700, 0) == 1);
    CHECK(fileMode("/") == rootMode);
}


TEST(RootFileOps_safeCreateFileModeByFd)
{
    TempDir dir;
    char file[PATH_MAX];
    int fd = GPath::safeCreateFile(dir.at(file, "out"), 0640);
    CHECK(fd != -1);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0640);
    close(fd);
}


TEST(RootFileOps_compressorRefusesLinkedSource)
{
    TempDir dir;
    char other[PATH_MAX], sym[PATH_MAX], hard[PATH_MAX], out[PATH_MAX];
    char text[400];
    memset(text, 'a', sizeof(text) - 1);
    text[sizeof(text) - 1] = 0;
    writeFile(dir.at(other, "other"), text, 0600);
    CHECK(symlink(other, dir.at(sym, "log.1")) == 0);
    GzipBuf gz;
    CHECK(gz.compressFile(sym, dir.at(out, "log.1.gz")) != 0);
    CHECK(access(out, F_OK) != 0);

    CHECK(link(other, dir.at(hard, "log.2")) == 0);
    GzipBuf gz2;
    CHECK(gz2.compressFile(hard, dir.at(out, "log.2.gz")) != 0);
    CHECK(access(out, F_OK) != 0);

    CHECK(unlink(hard) == 0);
    GzipBuf gz3;
    CHECK(gz3.compressFile(other, dir.at(out, "other.gz")) == 0);
    CHECK(fileSize(out) > 0);
}


TEST(RootFileOps_appenderSymlinkReplaced)
{
    TempDir dir;
    char other[PATH_MAX], log[PATH_MAX];
    writeFile(dir.at(other, "other"), "other", 0644);
    CHECK(symlink(other, dir.at(log, "access.log")) == 0);
    LOG4CXX_NS::Appender *a = appender(log, 0);
    CHECK(a != NULL && a->open() == 0);
    CHECK(isRegular(log));
    CHECK(fileSize(other) == 5);
    a->close();
}


TEST(RootFileOps_appenderHardLinkReplaced)
{
    TempDir dir;
    char other[PATH_MAX], log[PATH_MAX];
    writeFile(dir.at(other, "other"), "other", 0644);
    CHECK(link(other, dir.at(log, "error.log")) == 0);
    LOG4CXX_NS::Appender *a = appender(log, 0);
    CHECK(a != NULL && a->open() == 0);
    CHECK(fileSize(other) == 5);
    CHECK(linkCount(other) == 1 && linkCount(log) == 1);
    struct stat st, sv;
    CHECK(fstat(a->getfd(), &st) == 0 && stat(other, &sv) == 0);
    CHECK(st.st_ino != sv.st_ino);
    a->close();
}


TEST(RootFileOps_appenderRefusesForeignFifoAcceptsDevNull)
{
    TempDir dir;
    char fifo[PATH_MAX];
    CHECK(mkfifo(dir.at(fifo, "fifo.log"), 0644) == 0);
    LOG4CXX_NS::Appender *a = appender(fifo, 1);
    //A FIFO not owned by root is refused without blocking.
    if (geteuid() != 0)
    {
        CHECK(a != NULL && a->open() != 0);
        struct stat st;
        CHECK(lstat(fifo, &st) == 0 && S_ISFIFO(st.st_mode));
    }

    //An administrator may point a log at a root-owned device.
    LOG4CXX_NS::Appender *n = appender("/dev/null", 1);
    CHECK(n != NULL && n->open() == 0);
    n->close();
    struct stat st;
    CHECK(lstat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode));
}


TEST(RootFileOps_testRollingChmodByFdOnly)
{
    TempDir dir;
    char log[PATH_MAX], other[PATH_MAX];
    writeFile(dir.at(log, "rolling.log"), "log", 0755);
    LOG4CXX_NS::Appender *a = appender(log, 1);
    CHECK(a != NULL && a->open() == 0);
    CHECK(fchmod(a->getfd(), 0755) == 0);
    LOG4CXX_NS::LogRotate::testRolling(a, 0, getuid(), getgid());
    CHECK(fileMode(log) == 0644);

    //Only the appender's own file is changed.
    writeFile(dir.at(other, "other"), "other", 0755);
    CHECK(unlink(log) == 0 && link(other, log) == 0);
    LOG4CXX_NS::LogRotate::testRolling(a, 0, getuid(), getgid());
    CHECK(fileMode(other) == 0755);
    a->close();
}


int countArchives(const char *dir, int *gz)
{
    int n = 0;
    *gz = 0;
    DIR *pDir = opendir(dir);
    if (!pDir)
        return -1;
    struct dirent *ent;
    while ((ent = readdir(pDir)) != NULL)
    {
        if (strncmp(ent->d_name, "error.log.", 10) != 0)
            continue;
        size_t len = strlen(ent->d_name);
        if (len > 3 && strcmp(ent->d_name + len - 3, ".gz") == 0)
        {
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
            *gz += (fileMode(path) == 0644);
        }
        else
            ++n;
    }
    closedir(pDir);
    return n;
}


TEST(RootFileOps_rotationFollowsLinkPolicy)
{
    TempDir dir;
    char real[PATH_MAX], link[PATH_MAX], log[PATH_MAX], file[PATH_MAX];
    CHECK(mkdir(dir.at(real, "real"), 0755) == 0);
    CHECK(symlink("real", dir.at(link, "logs")) == 0);
    char text[400];
    memset(text, 'x', sizeof(text) - 1);
    text[sizeof(text) - 1] = 0;
    writeFile(dir.at(file, "real/error.log"), text, 0644);
    writeFile(dir.at(file, "real/error.logs"), "keep", 0644);
    writeFile(dir.at(file, "real/error.log.old"), "old", 0644);
    struct timeval old[2] = { { time(NULL) - 3 * 86400, 0 },
                              { time(NULL) - 3 * 86400, 0 } };
    CHECK(utimes(file, old) == 0);

    LOG4CXX_NS::Appender *a = appender(dir.at(log, "logs/error.log"), 1);
    CHECK(a != NULL);
    if (!a)
        return;
    a->setCompress(1);
    a->setKeepDays(1);
    a->setRollingSize(100);

    a->setSecFlags(LS_ODC_LINK_NEVER);
    CHECK(LOG4CXX_NS::LogRotate::testAndRoll(a, getuid(), getgid()) == -1);
    CHECK(fileSize(dir.at(file, "real/error.log")) == 399);
    a->close();
    CHECK(a->open() == -1);

    a->setSecFlags(LS_ODC_LINK_OWNER);
    CHECK(a->open() == 0);
    fflush(NULL);
    CHECK(LOG4CXX_NS::LogRotate::testAndRoll(a, getuid(), getgid()) == 0);
    int status;
    while (wait(&status) > 0)
        {}
    CHECK(fileSize(dir.at(file, "real/error.log")) == 0);
    CHECK(fileSize(dir.at(file, "real/error.log.old")) == -1);
    CHECK(fileSize(dir.at(file, "real/error.logs")) == 4);
    int gz;
    CHECK_EQUAL(0, countArchives(real, &gz));
    CHECK_EQUAL(1, gz);

    //As root, a link owned by another user that points to a root-owned
    //directory is not followed.
    if (geteuid() == 0)
    {
        CHECK(lchown(link, 1, 1) == 0);
        a->close();
        CHECK(a->open() == -1 && errno == EACCES);
    }
    a->close();
    a->setSecFlags(LOG4CXX_NS::Appender::SEC_DEFAULT);
}


TEST(RootFileOps_openServerDir)
{
    TempDir dir;
    char path[PATH_MAX], link[PATH_MAX], probe[PATH_MAX];
    int created = -1;

    int fd = GPath::openServerDir(dir.at(path, "a/b/store/"), 0770,
                                  LS_ODC_LINK_OWNER, &created);
    CHECK(fd != -1 && created == 1);
    struct stat st, want;
    CHECK(fd != -1 && fstat(fd, &st) == 0 && stat(path, &want) == 0
          && st.st_ino == want.st_ino);
    if (fd != -1)
        close(fd);
    fd = GPath::openServerDir(path, 0770, LS_ODC_LINK_OWNER, &created);
    CHECK(fd != -1 && created == 0);
    if (fd != -1)
        close(fd);

    CHECK(symlink("a", dir.at(link, "via")) == 0);
    fd = GPath::openServerDir(dir.at(path, "via/b/store"), 0770,
                              LS_ODC_LINK_OWNER, &created);
    CHECK(fd != -1 && created == 0);
    if (fd != -1)
        close(fd);
    CHECK(GPath::openServerDir(dir.at(path, "via/b/new"), 0770,
                               LS_ODC_LINK_NEVER, &created) == -1
          && errno == EACCES);
    CHECK(access(dir.at(probe, "a/b/new"), F_OK) != 0);

    //A last-component link to a directory of the same owner is followed;
    //with the NEVER rule it is replaced by a new directory.
    CHECK(symlink("b", dir.at(link, "a/last")) == 0);
    fd = GPath::openServerDir(dir.at(path, "a/last"), 0770,
                              LS_ODC_LINK_OWNER, &created);
    CHECK(fd != -1 && created == 0);
    if (fd != -1)
        close(fd);
    fd = GPath::openServerDir(path, 0770, LS_ODC_LINK_NEVER, &created);
    CHECK(fd != -1 && created == 1);
    CHECK(lstat(path, &st) == 0 && S_ISDIR(st.st_mode));
    if (fd != -1)
        close(fd);

    //As root, a link owned by another user to a root-owned directory is
    //neither followed nor created through.
    if (geteuid() == 0)
    {
        CHECK(lchown(dir.at(link, "via"), 1, 1) == 0);
        CHECK(GPath::openServerDir(dir.at(path, "via/b/other"), 0770,
                                   LS_ODC_LINK_OWNER, &created) == -1
              && errno == EACCES);
        CHECK(access(dir.at(probe, "a/b/other"), F_OK) != 0);
    }
}


TEST(RootFileOps_openOwnedDir)
{
    TempDir dir;
    char path[PATH_MAX], other[PATH_MAX];
    int parent = open(dir.path, O_RDONLY | O_DIRECTORY);
    CHECK(parent != -1);
    int replaced = -1;

    int fd = GPath::openOwnedDir(parent, "new", getuid(), getgid(), 0710,
                                 &replaced);
    CHECK(fd != -1 && replaced == 0);
    CHECK(fileMode(dir.at(path, "new")) == 0710);
    if (fd != -1)
        close(fd);

    //A link with the same owner as its target directory is followed.
    struct stat st, want;
    CHECK(mkdir(dir.at(other, "other"), 0755) == 0);
    CHECK(symlink(other, dir.at(path, "same")) == 0);
    fd = GPath::openOwnedDir(parent, "same", getuid(), getgid(), 0750,
                             &replaced);
    CHECK(fd != -1 && replaced == 0 && fstat(fd, &st) == 0
          && stat(other, &want) == 0 && st.st_ino == want.st_ino);
    CHECK(fileMode(other) == 0750);
    if (fd != -1)
        close(fd);
    chmod(other, 0755);

    //Any other link is replaced by a directory; its target is unchanged.
    char foreign[PATH_MAX];
    CHECK(mkdir(dir.at(foreign, "foreign"), 0755) == 0);
    const char *target = "/";
    if (geteuid() == 0)
    {
        CHECK(chown(foreign, 2, 2) == 0);
        target = foreign;
    }
    CHECK(symlink(target, dir.at(path, "link")) == 0);
    if (geteuid() == 0)
        CHECK(lchown(path, 1, 1) == 0);
    fd = GPath::openOwnedDir(parent, "link", getuid(), getgid(), 0700,
                             &replaced);
    CHECK(fd != -1 && replaced == 1);
    CHECK(lstat(path, &st) == 0 && S_ISDIR(st.st_mode)
          && (st.st_mode & 07777) == 0700);
    CHECK(fileMode(foreign) == 0755);
    if (fd != -1)
        close(fd);

    //So is a dangling link of another user; a root-owned one is kept.
    char missing[PATH_MAX];
    CHECK(symlink(dir.at(missing, "missing"), dir.at(path, "gone")) == 0);
    if (geteuid() == 0)
        CHECK(lchown(path, 1, 1) == 0);
    fd = GPath::openOwnedDir(parent, "gone", getuid(), getgid(), 0700,
                             &replaced);
    CHECK(fd != -1 && replaced == 1);
    if (fd != -1)
        close(fd);
    if (geteuid() == 0)
    {
        CHECK(symlink(missing, dir.at(path, "admin")) == 0);
        CHECK(GPath::openOwnedDir(parent, "admin", 0, 0, 0700, &replaced)
              == -1 && errno == ENOENT);
        CHECK(lstat(path, &st) == 0 && S_ISLNK(st.st_mode));
    }

    //So is a regular file.
    writeFile(dir.at(path, "file"), "x", 0644);
    fd = GPath::openOwnedDir(parent, "file", getuid(), getgid(), 0700,
                             &replaced);
    CHECK(fd != -1 && replaced == 1);
    CHECK(lstat(path, &st) == 0 && S_ISDIR(st.st_mode));
    if (fd != -1)
        close(fd);

    if (geteuid() == 0)
    {
        CHECK(chown(other, 0, 0) == 0);
        fd = GPath::openOwnedDir(parent, "other", 1, 1, 0700, &replaced);
        CHECK(fd != -1 && stat(other, &st) == 0 && st.st_uid == 1
              && st.st_gid == 1);
        if (fd != -1)
            close(fd);
    }
    close(parent);
}


TEST(RootFileOps_readWriteFileNoFollow)
{
    TempDir dir;
    char other[PATH_MAX], path[PATH_MAX], buf[64];
    writeFile(dir.at(other, "other"), "secret", 0600);

    CHECK(symlink(other, dir.at(path, "sym")) == 0);
    CHECK(GPath::readFile(buf, sizeof(buf), "sym", dir.path) == -1);
    CHECK(link(other, dir.at(path, "hard")) == 0);
    CHECK(GPath::readFile(buf, sizeof(buf), "hard", dir.path) == -1);
    unlink(path);

    writeFile(dir.at(path, "plain"), "abc", 0644);
    CHECK(GPath::readFile(buf, sizeof(buf), "plain", dir.path) == 3
          && memcmp(buf, "abc", 3) == 0);

    //Writing over a link replaces the link; its target keeps its content.
    CHECK(GPath::writeFile("new", 3, "sym", 0644, dir.path) == 3);
    CHECK(isRegular(dir.at(path, "sym")) && fileMode(path) == 0644);
    CHECK(fileSize(other) == 6);
    CHECK(GPath::readFile(buf, sizeof(buf), "sym", dir.path) == 3
          && memcmp(buf, "new", 3) == 0);
}


TEST(RootFileOps_shmReplacesLinks)
{
    TempDir dir;
    char shm[PATH_MAX], lock[PATH_MAX], other[PATH_MAX];
    writeFile(dir.at(other, "other"), "", 0644);

    //A link at the map name is replaced by a new map; its target is unchanged.
    CHECK(symlink(other, dir.at(shm, "linkedshm.shm")) == 0);
    LsShm *pShm = LsShm::open("linkedshm", 0, dir.path);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();
    CHECK(isRegular(shm) && linkCount(shm) == 1);
    CHECK(fileSize(other) == 0);

    //A valid map whose lock file is later replaced by a link.
    pShm = LsShm::open("lockshm", 0, dir.path);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();
    dir.at(lock, "lockshm.lock");
    CHECK(unlink(lock) == 0 && symlink(other, lock) == 0);
    pShm = LsShm::open("lockshm", 0, dir.path);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();
    CHECK(isRegular(lock));
    CHECK(fileSize(other) == 0);
}

TEST(RootFileOps_shmOpenAtChecksFilesAndOwner)
{
    TempDir dir;
    char shm[PATH_MAX], lock[PATH_MAX], other[PATH_MAX], moved[PATH_MAX];
    int dirfd = open(dir.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dirfd >= 0);
    uid_t me = geteuid();

    LsShm *pShm = LsShm::openAt(dirfd, dir.path, "atmap", 0, me);
    CHECK(pShm != NULL);
    CHECK(isRegular(dir.at(shm, "atmap.shm")));
    CHECK(isRegular(dir.at(lock, "atmap.lock")));
    if (pShm)
        pShm->close();
    pShm = LsShm::openAt(dirfd, dir.path, "atmap", 0, me);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();

    //Owned by neither the given owner nor root.
    if (me != 0)
        CHECK(LsShm::openAt(dirfd, dir.path, "atmap", 0, me + 1) == NULL);
    else
    {
        //Root-owned files are accepted for any owner.
        pShm = LsShm::openAt(dirfd, dir.path, "atmap", 0, 65534);
        CHECK(pShm != NULL);
        if (pShm)
            pShm->close();
        //Files of another owner are replaced by root-owned ones.
        CHECK(chown(shm, 65534, 65534) == 0 && chown(lock, 65534, 65534) == 0);
        pShm = LsShm::openAt(dirfd, dir.path, "atmap", 0, 12345);
        CHECK(pShm != NULL);
        if (pShm)
            pShm->close();
        struct stat st;
        CHECK(lstat(shm, &st) == 0 && st.st_uid == 0);
        CHECK(lstat(lock, &st) == 0 && st.st_uid == 0);
    }

    //Links at the map and lock names are replaced; targets are unchanged.
    writeFile(dir.at(other, "other"), "", 0644);
    CHECK(symlink(other, dir.at(shm, "linked.shm")) == 0);
    pShm = LsShm::openAt(dirfd, dir.path, "linked", 0, me);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();
    CHECK(isRegular(shm));
    CHECK(fileSize(other) == 0);
    pShm = LsShm::openAt(dirfd, dir.path, "locked", 0, me);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();
    CHECK(unlink(dir.at(lock, "locked.lock")) == 0 && symlink(other, lock) == 0);
    pShm = LsShm::openAt(dirfd, dir.path, "locked", 0, me);
    CHECK(pShm != NULL);
    if (pShm)
        pShm->close();
    CHECK(isRegular(lock));
    CHECK(fileSize(other) == 0);

    //File operations follow the directory fd, not the path.
    pShm = LsShm::openAt(dirfd, dir.path, "moving", 0, me);
    CHECK(pShm != NULL);
    snprintf(moved, sizeof(moved), "%s.moved", dir.path);
    CHECK(rename(dir.path, moved) == 0);
    if (pShm)
    {
        pShm->deleteFile();
        pShm->close();
    }
    char gone[PATH_MAX];
    snprintf(gone, sizeof(gone), "%s/moving.shm", moved);
    CHECK(access(gone, F_OK) != 0);
    CHECK(rename(moved, dir.path) == 0);

    CHECK(LsShm::openAt(-1, dir.path, "atmap", 0, me) == NULL);
    close(dirfd);
}

TEST(RootFileOps_shmOpenAtRegistryNamesAndBackup)
{
    TempDir dir, dir2;
    char path[PATH_MAX];
    int dirfd = open(dir.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int dirfd2 = open(dir2.path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(dirfd >= 0 && dirfd2 >= 0);
    uid_t me = geteuid();

    //Reuse is keyed by the directory, not by the label.
    LsShm *a = LsShm::openAt(dirfd, dir.path, "rmap", 0, me);
    CHECK(a != NULL);
    LsShm *b = LsShm::openAt(dirfd, dir.path, "rmap", 0, me);
    CHECK(b == a);
    LsShm *c = LsShm::openAt(dirfd2, dir.path, "rmap", 0, me);
    CHECK(c != NULL && c != a);
    CHECK(isRegular(dir2.at(path, "rmap.shm")));
    if (me != 0)
        CHECK(LsShm::openAt(dirfd, dir.path, "rmap", 0, me + 1) == NULL);

    //A map opened by path is never handed to openAt().
    LsShm *legacy = LsShm::open("lmap", 0, dir.path);
    CHECK(legacy != NULL);
    LsShm *viaFd = LsShm::openAt(dirfd, dir.path, "lmap", 0, me);
    CHECK(viaFd != NULL && viaFd != legacy);

    CHECK(LsShm::openAt(dirfd, dir.path, "a/b", 0, me) == NULL);
    CHECK(LsShm::openAt(dirfd, dir.path, "..", 0, me) == NULL);
    char longName[NAME_MAX + 1];
    memset(longName, 'n', NAME_MAX);
    longName[NAME_MAX] = 0;
    CHECK(LsShm::openAt(dirfd, dir.path, longName, 0, me) == NULL);

    //The label only names the map; the files come from the map name.
    static char label[6000];
    memset(label, 'x', sizeof(label) - 1);
    label[0] = '/';
    LsShm *labeled = LsShm::openAt(dirfd, label, "longlabel", 0, me);
    CHECK(labeled != NULL);
    CHECK(isRegular(dir.at(path, "longlabel.shm")));
    CHECK(isRegular(dir.at(path, "longlabel.lock")));

    LsShm *broken = LsShm::openAt(dirfd, dir.path, "bmap", 0, me);
    CHECK(broken != NULL);
    if (broken)
    {
        broken->backupBrokenFile();
        broken->close();
    }
    CHECK(isRegular(dir.at(path, "bmap.shm.bad")));
    CHECK(isRegular(dir.at(path, "bmap.lock.bad")));
    LsShm *brokenPath = LsShm::open("pmap", 0, dir.path);
    CHECK(brokenPath != NULL);
    if (brokenPath)
    {
        brokenPath->backupBrokenFile();
        brokenPath->close();
    }
    CHECK(isRegular(dir.at(path, "pmap.shm.bad")));
    CHECK(isRegular(dir.at(path, "pmap.lock.bad")));

    LsShm *maps[] = {labeled, viaFd, legacy, c, b, a};
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); ++i)
        if (maps[i])
            maps[i]->close();
    close(dirfd2);
    close(dirfd);
}

#endif
