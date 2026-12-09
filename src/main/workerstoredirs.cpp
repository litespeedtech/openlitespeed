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
#include "workerstoredirs.h"

#include <http/serverprocessconfig.h>
#include <lsr/ls_odc.h>
#include <util/gpath.h>
#include <util/pcutil.h>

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
#include <sys/wait.h>
#include <unistd.h>

#define TRASH_PREFIX        ".cachetrash."
#define TRASH_PREFIX_LEN    (sizeof(TRASH_PREFIX) - 1)
#define BUSY_RETRY_MS       30000
#define MAX_TREE_DEPTH      8

enum
{
    ENTRY_OTHER,
    ENTRY_ROOT_STORE,
    ENTRY_WORKER_STORE,
    ENTRY_TRASH,
};

struct StorageDir
{
    char   *pPath;
    dev_t   dev;
    ino_t   ino;
};

static StorageDir  *s_pDirs = NULL;
static int          s_iDirs = 0;
static int          s_iDirCap = 0;
static bool         s_bStarted = false;


void WorkerStoreDirs::getStoreName(char *pBuf, size_t size)
{
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    if (proc.getWrkUid() == proc.getUid())
        *pBuf = 0;
    else
        snprintf(pBuf, size, "w%u", (unsigned)proc.getWrkUid());
}


int WorkerStoreDirs::openStore(int dirFd, char *pPath, size_t size,
                               int mode)
{
    char achName[16];
    getStoreName(achName, sizeof(achName));
    if (!*achName)
        return dirFd;
    size_t len = strlen(pPath);
    int fd = -1;
    if (len + strlen(achName) + 2 > size)
        errno = ENAMETOOLONG;
    else
        fd = GPath::openDirAt(dirFd, achName, mode & 0777, LS_ODC_LINK_NEVER);
    int err = errno;
    close(dirFd);
    errno = err;
    if (fd == -1)
        return -1;
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    if (getuid() == 0
        && (fchown(fd, proc.getWrkUid(), proc.getGid()) == -1
            || fchmod(fd, mode) == -1))
    {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    snprintf(pPath + len, size - len, "%s/", achName);
    return fd;
}


void WorkerStoreDirs::lockStore(int fd)
{
    for (int i = 0; i < 100; ++i)
    {
        if (flock(fd, LOCK_SH | LOCK_NB) == 0 || errno != EWOULDBLOCK)
            return;
        usleep(10000);
    }
}


static bool isDigits(const char *p)
{
    if (!*p)
        return false;
    while (*p >= '0' && *p <= '9')
        ++p;
    return *p == 0;
}


static int entryKind(const char *pName)
{
    if (pName[0] == 'w' && isDigits(pName + 1))
        return ENTRY_WORKER_STORE;
    if (!pName[1] && ((pName[0] >= '0' && pName[0] <= '9')
                      || (pName[0] >= 'a' && pName[0] <= 'f')))
        return ENTRY_ROOT_STORE;
    if (strcmp(pName, "priv") == 0 || strncmp(pName, ".cacheman.", 10) == 0)
        return ENTRY_ROOT_STORE;
    if (strncmp(pName, TRASH_PREFIX, TRASH_PREFIX_LEN) == 0)
        return ENTRY_TRASH;
    return ENTRY_OTHER;
}


bool WorkerStoreDirs::isStaleEntry(const char *pName, const char *pCurrent)
{
    switch (entryKind(pName))
    {
    case ENTRY_ROOT_STORE:
        return *pCurrent != 0;
    case ENTRY_WORKER_STORE:
        return strcmp(pName, pCurrent) != 0;
    case ENTRY_TRASH:
        return true;
    default:
        return false;
    }
}


static DIR *openScan(int dirFd)
{
    int fd = openat(dirFd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd == -1)
        return NULL;
    DIR *dir = fdopendir(fd);
    if (!dir)
        close(fd);
    return dir;
}


static bool hasStaleEntry(int dirFd, const char *pCurrent)
{
    DIR *dir = openScan(dirFd);
    if (!dir)
        return false;
    bool found = false;
    struct dirent *pEnt;
    while (!found && (pEnt = readdir(dir)) != NULL)
        found = WorkerStoreDirs::isStaleEntry(pEnt->d_name, pCurrent);
    closedir(dir);
    return found;
}


void WorkerStoreDirs::noteStorageDir(int dirFd, const char *pPath)
{
    char achCurrent[16];
    struct stat st;
    getStoreName(achCurrent, sizeof(achCurrent));
    if (s_bStarted || fstat(dirFd, &st) == -1
        || !hasStaleEntry(dirFd, achCurrent))
        return;
    for (StorageDir *p = s_pDirs; p < s_pDirs + s_iDirs; ++p)
        if (p->dev == st.st_dev && p->ino == st.st_ino)
            return;
    if (s_iDirs == s_iDirCap)
    {
        int cap = s_iDirCap ? s_iDirCap * 2 : 16;
        StorageDir *pNew = (StorageDir *)realloc(s_pDirs,
                                                 cap * sizeof(StorageDir));
        if (!pNew)
            return;
        s_pDirs = pNew;
        s_iDirCap = cap;
    }
    char *pCopy = strdup(pPath);
    if (!pCopy)
        return;
    StorageDir *p = &s_pDirs[s_iDirs++];
    p->pPath = pCopy;
    p->dev = st.st_dev;
    p->ino = st.st_ino;
}


// Makes a trash directory owned by this account that others cannot enter.
static int makeTrash(int dirFd)
{
    char achName[64];
    for (int i = 0; i < 10; ++i)
    {
        snprintf(achName, sizeof(achName), TRASH_PREFIX "%d.%d",
                 (int)getpid(), i);
        if (mkdirat(dirFd, achName, 0700) == -1)
        {
            if (errno == EEXIST)
                continue;
            return -1;
        }
        int fd = openat(dirFd, achName,
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (fd != -1 && fstat(fd, &st) == 0 && st.st_uid == geteuid()
            && (st.st_mode & 07777) == 0700)
            return fd;
        if (fd != -1)
            close(fd);
    }
    return -1;
}


static int moveToTrash(int dirFd, const char *pName, int *pTrashFd)
{
    if (*pTrashFd == -1)
        *pTrashFd = makeTrash(dirFd);
    if (*pTrashFd == -1)
        return -1;
    return renameat(dirFd, pName, *pTrashFd, pName);
}


int WorkerStoreDirs::moveStaleEntries(int dirFd, const char *pCurrent)
{
    DIR *dir = openScan(dirFd);
    if (!dir)
        return -1;
    int trashFd = -1;
    int rootLock = 0;
    int busy = 0;
    int ret = 0;
    struct dirent *pEnt;
    while (ret == 0 && (pEnt = readdir(dir)) != NULL)
    {
        const char *pName = pEnt->d_name;
        int kind = entryKind(pName);
        if (kind == ENTRY_TRASH || !isStaleEntry(pName, pCurrent))
            continue;
        if (kind == ENTRY_ROOT_STORE)
        {
            // The storage directory is the root of the store it holds.
            if (rootLock == 0)
                rootLock = (flock(dirFd, LOCK_EX | LOCK_NB) == 0) ? 1 : -1;
            if (rootLock == 1)
                ret = moveToTrash(dirFd, pName, &trashFd);
            continue;
        }
        int fd = openat(dirFd, pName,
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd == -1)
            continue;
        if (flock(fd, LOCK_EX | LOCK_NB) == 0)
            ret = moveToTrash(dirFd, pName, &trashFd);
        else
            ++busy;
        close(fd);
    }
    if (rootLock == 1)
        flock(dirFd, LOCK_UN);
    else if (rootLock == -1)
        ++busy;
    closedir(dir);
    if (trashFd != -1)
        close(trashFd);
    return (ret == -1) ? -1 : busy;
}


// True once every process of the server instance has exited and closed
// the write end of stopFd; nothing is ever written to it.
static bool instanceGone(int stopFd, int ms)
{
    struct pollfd pfd;
    pfd.fd = stopFd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int ret;
    while ((ret = poll(&pfd, 1, ms)) == -1 && errno == EINTR)
        ;
    return ret > 0;
}


// Removes everything below fd without following links or leaving its file
// system. Returns -1 if stopped early.
static int removeTree(int fd, dev_t dev, int depth, int stopFd, int *pCount)
{
    DIR *dir = openScan(fd);
    if (!dir)
        return 0;
    int ret = 0;
    struct dirent *pEnt;
    while ((pEnt = readdir(dir)) != NULL)
    {
        const char *pName = pEnt->d_name;
        if (pName[0] == '.'
            && (!pName[1] || (pName[1] == '.' && !pName[2])))
            continue;
        if (++*pCount % 1000 == 0 && instanceGone(stopFd, 0))
        {
            ret = -1;
            break;
        }
        struct stat st;
        if (fstatat(fd, pName, &st, AT_SYMLINK_NOFOLLOW) == -1)
            continue;
        if (!S_ISDIR(st.st_mode))
        {
            unlinkat(fd, pName, 0);
            continue;
        }
        if (st.st_dev != dev || depth >= MAX_TREE_DEPTH)
            continue;
        int child = openat(fd, pName,
                           O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child == -1)
            continue;
        ret = removeTree(child, dev, depth + 1, stopFd, pCount);
        close(child);
        if (ret == -1)
            break;
        unlinkat(fd, pName, AT_REMOVEDIR);
    }
    closedir(dir);
    return ret;
}


int WorkerStoreDirs::removeTrash(int dirFd, int stopFd)
{
    DIR *dir = openScan(dirFd);
    if (!dir)
        return 0;
    int count = 0;
    int ret = 0;
    struct dirent *pEnt;
    while (ret == 0 && (pEnt = readdir(dir)) != NULL)
    {
        const char *pName = pEnt->d_name;
        if (entryKind(pName) != ENTRY_TRASH)
            continue;
        int fd = openat(dirFd, pName,
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (fd == -1)
            continue;
        if (fstat(fd, &st) == 0 && st.st_uid == geteuid())
        {
            ret = removeTree(fd, st.st_dev, 0, stopFd, &count);
            if (ret == 0)
                unlinkat(dirFd, pName, AT_REMOVEDIR);
        }
        close(fd);
    }
    closedir(dir);
    return ret;
}


static void freeDirs()
{
    for (StorageDir *p = s_pDirs; p < s_pDirs + s_iDirs; ++p)
        free(p->pPath);
    free(s_pDirs);
    s_pDirs = NULL;
    s_iDirs = s_iDirCap = 0;
}


static void runCleanup(int stopFd)
{
    char achCurrent[16];
    WorkerStoreDirs::getStoreName(achCurrent, sizeof(achCurrent));
    int *pFds = (int *)malloc(s_iDirs * sizeof(int));
    if (!pFds)
        return;
    for (int i = 0; i < s_iDirs; ++i)
    {
        struct stat st;
        pFds[i] = open(s_pDirs[i].pPath, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (pFds[i] != -1 && (fstat(pFds[i], &st) == -1
                              || st.st_dev != s_pDirs[i].dev
                              || st.st_ino != s_pDirs[i].ino))
        {
            close(pFds[i]);
            pFds[i] = -1;
        }
    }
    do
    {
        int busy = 0;
        for (int i = 0; i < s_iDirs; ++i)
        {
            if (pFds[i] == -1)
                continue;
            int n = WorkerStoreDirs::moveStaleEntries(pFds[i], achCurrent);
            if (n > 0)
                busy += n;
            if (WorkerStoreDirs::removeTrash(pFds[i], stopFd) == -1)
                return;
        }
        if (!busy)
            return;
    }
    while (!instanceGone(stopFd, BUSY_RETRY_MS));
}


static void cleanupProcess(int stopFd, int writeFd, char *pProcTitle,
                           const char *pTitle)
{
    if (pProcTitle && pTitle)
        strcpy(pProcTitle, pTitle);
    static const int s_sigs[] =
    {   SIGCHLD, SIGTERM, SIGINT, SIGHUP, SIGALRM, SIGUSR1, SIGUSR2, SIGPIPE };
    for (const int *p = s_sigs; p < s_sigs + sizeof(s_sigs) / sizeof(int);
         ++p)
        signal(*p, SIG_DFL);
    sigset_t mask;
    sigemptyset(&mask);
    sigprocmask(SIG_SETMASK, &mask, NULL);

    close(writeFd);
    if (stopFd != 3 && dup2(stopFd, 3) == -1)
        _exit(1);
    PCUtil::closeFdsFrom(4);
    if (nice(19) == -1)
    {}
    runCleanup(3);
    _exit(0);
}


int WorkerStoreDirs::startCleanup(char *pProcTitle, const char *pTitle)
{
    s_bStarted = true;
    int count = s_iDirs;
    if (!count)
        return 0;
    int fds[2];
    if (pipe(fds) == -1)
    {
        freeDirs();
        return 0;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid == 0)
    {
        if (fork() == 0)
            cleanupProcess(fds[0], fds[1], pProcTitle, pTitle);
        _exit(0);
    }
    close(fds[0]);
    if (pid == -1)
    {
        close(fds[1]);
        count = 0;
    }
    else
    {
        // The write end stays open in this instance's processes; the
        // cleanup stops once all of them have exited.
        while (waitpid(pid, NULL, 0) == -1 && errno == EINTR)
            ;
    }
    freeDirs();
    return count;
}
