/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2015  LiteSpeed Technologies, Inc.                 *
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
#include "logrotate.h"
#include <log4cxx/appender.h>
#include <log4cxx/logger.h>

#include <lsr/ls_odc.h>
#include <util/gzipbuf.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>


static int removeSimilarFilesAt(int dirfd, const char *pName, long tm)
{
    int fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd == -1)
        return LS_FAIL;
    DIR *pDir = fdopendir(fd);
    if (!pDir)
    {
        close(fd);
        return LS_FAIL;
    }
    size_t len = strlen(pName);
    struct dirent *ent;
    while ((ent = readdir(pDir)) != NULL)
    {
        const char *pFileName = ent->d_name;
        if (strncmp(pFileName, pName, len) != 0 || pFileName[len] != '.')
            continue;
        struct stat st;
        if (tm != 0 && fstatat(dirfd, pFileName, &st, AT_SYMLINK_NOFOLLOW) == 0
            && st.st_mtime >= tm)
            continue;
        unlinkat(dirfd, pFileName, 0);
    }
    closedir(pDir);
    return 0;
}


int removeSimiliarFiles(const char *pPath, long tm)
{
    if (!strchr(pPath, '/'))
        return LS_FAIL;
    int dirfd = LOG4CXX_NS::Appender::openDir(pPath, LS_ODC_LINK_ALWAYS);
    if (dirfd == -1)
        return LS_FAIL;
    int ret = removeSimilarFilesAt(dirfd,
                                   LOG4CXX_NS::Appender::fileName(pPath), tm);
    close(dirfd);
    return ret;
}


static int isSingleLinkRegular(int fd, struct stat *pSt)
{
    return fstat(fd, pSt) == 0 && S_ISREG(pSt->st_mode) && pSt->st_nlink == 1;
}


static int compressArchive(int dirfd, const char *pSrc, const char *pDest,
                           uid_t uid, gid_t gid)
{
    int src = ls_odc_openat(dirfd, pSrc, O_RDONLY, 0, 0, NULL);
    if (src == -1)
        return LS_FAIL;
    int ret = LS_FAIL;
    int dst = ls_odc_openat(dirfd, pDest, O_RDWR | O_CREAT | O_EXCL, 0600, 0,
                            NULL);
    if (dst != -1)
    {
        GzipBuf gzBuf;
        if (gzBuf.compressFd(src, dst) == 0)
        {
            if (fchown(dst, uid, gid) == -1)
            {}
            fchmod(dst, 0644);
            unlinkat(dirfd, pSrc, 0);
            ret = 0;
        }
        else
            unlinkat(dirfd, pDest, 0);
        close(dst);
    }
    close(src);
    return ret;
}


static int archiveFileAt(int dirfd, const char *pFileName, const char *pSuffix,
                         int compress, uid_t uid, gid_t gid)
{
    char *pMoreSuffix;
    int max = 1024;
    int n = 0;
    time_t lNow = time(NULL);
    struct tm tmTmp;
    int suffix = 1;
    char achBuf[1024];
    char achName[1024];
    ::localtime_r(&lNow, &tmTmp);
    n = lsnprintf(achBuf, max, "%s.%04d_%02d_%02d",
                 pFileName, tmTmp.tm_year + 1900,
                 tmTmp.tm_mon + 1, tmTmp.tm_mday);
    max -= n;
    pMoreSuffix = achBuf + n;
    struct stat st;
    int l = 0;
    while (1)
    {
        if (fstatat(dirfd, achBuf, &st, AT_SYMLINK_NOFOLLOW) == -1)
        {
            strcat(pMoreSuffix, ".gz");
            if (fstatat(dirfd, achBuf, &st, AT_SYMLINK_NOFOLLOW) == -1)
            {
                pMoreSuffix[l] = 0;
                break;
            }
        }
        l = lsnprintf(pMoreSuffix, max, ".%02d", suffix++);
    }
    if (pSuffix && *pSuffix)
    {
        lstrncat2(achName, 1024, pFileName, pSuffix);
        pFileName = achName;
    }
    if (renameat(dirfd, pFileName, dirfd, achBuf) == -1)
        return LS_FAIL;
    if (!compress
        || fstatat(dirfd, achBuf, &st, AT_SYMLINK_NOFOLLOW) == -1
        || st.st_size < 300)
        return 0;

    int pid = fork();
    if (pid)
        return (pid == -1) ? pid : 0;
    setpriority(PRIO_PROCESS, 0, getpriority(PRIO_PROCESS, 0) + 4);
    lsnprintf(achName, 1024, "%s.gz", achBuf);
    compressArchive(dirfd, achBuf, achName, uid, gid);
    exit(0);
}


int archiveFile(const char *pFileName, const char *pSuffix,
                int compress, uid_t uid, gid_t gid)
{
    int dirfd = LOG4CXX_NS::Appender::openDir(pFileName, LS_ODC_LINK_ALWAYS);
    if (dirfd == -1)
        return LS_FAIL;
    int ret = archiveFileAt(dirfd, LOG4CXX_NS::Appender::fileName(pFileName),
                            pSuffix, compress, uid, gid);
    close(dirfd);
    return ret;
}


BEGIN_LOG4CXX_NS


// The log's directory fd, opened on first use for one rotation step. A
// failure is logged once until the directory opens again.
class RotateDir
{
public:
    explicit RotateDir(Appender *pAppender)
        : m_pAppender(pAppender)
        , m_fd(-1)
        , m_iOpened(0)
    {}
    ~RotateDir()
    {
        if (m_fd != -1)
            close(m_fd);
    }
    int fd()
    {
        if (!m_iOpened)
        {
            m_iOpened = 1;
            m_fd = m_pAppender->openDir();
            report(m_fd == -1 ? errno : 0);
        }
        return m_fd;
    }

private:
    void report(int err)
    {
        int reported = m_pAppender->getFlag(Appender::FLAG_DIR_REPORTED);
        m_pAppender->setFlag(Appender::FLAG_DIR_REPORTED, err != 0);
        if (!err || reported)
            return;
        if (err == EACCES)
            Logger::getRootLogger()->error("Cannot open the directory of log "
                "file %s: a symbolic link on its path is not allowed.",
                m_pAppender->getName());
        else
            Logger::getRootLogger()->error("Cannot open the directory of log "
                "file %s: %s.", m_pAppender->getName(), strerror(err));
    }

    Appender   *m_pAppender;
    int         m_fd;
    int         m_iOpened;

    LS_NO_COPY_ASSIGN(RotateDir);
};


LogRotate::LogRotate()
{
}
LogRotate::~LogRotate()
{
}


static void fixOwnerAndMode(int fd, uid_t uid, gid_t gid)
{
    struct stat st;
    if (fd == -1 || !isSingleLinkRegular(fd, &st))
        return;
    if (((st.st_uid != uid) || (st.st_gid != gid))
        && fchown(fd, uid, gid) == -1)
    {}
    if (st.st_mode & 0111)
        fchmod(fd, st.st_mode & 07666);
}


static int reopen(Appender *pAppender, uid_t uid, gid_t gid, RotateDir &dir)
{
    if (dir.fd() == -1)
        return LS_FAIL;
    pAppender->close();
    if (pAppender->open() == -1)
        return LS_FAIL;
    fixOwnerAndMode(pAppender->getfd(), uid, gid);
    return 0;
}


static int needRolling(Appender *pAppender, off_t rollingSize,
                       uid_t uid, gid_t gid, RotateDir &dir)
{
    if (pAppender->getFlag(Appender::FLAG_PIPE | Appender::FLAG_NOROTATE))
        return 0;
    const char *pName = pAppender->getName();
    struct stat st;
    if (lstat(pName, &st) == -1 || S_ISLNK(st.st_mode))
    {
        if (*pName == '/')
            reopen(pAppender, uid, gid, dir);
        return 0;
    }
    if ((st.st_uid != uid) || (st.st_gid != gid) || (st.st_mode & 0111))
    {
        struct stat cur;
        int fd = pAppender->getfd();
        if (fd != -1 && fstat(fd, &cur) == 0 && cur.st_dev == st.st_dev
            && cur.st_ino == st.st_ino)
            fixOwnerAndMode(fd, uid, gid);
    }
    if (rollingSize <= 0)
        return 0;
    return (st.st_size > rollingSize);
}


static int postRotateIn(Appender *pAppender, uid_t uid, gid_t gid,
                        RotateDir &dir)
{
    if (reopen(pAppender, uid, gid, dir) == -1)
        return LS_FAIL;
    if (pAppender->getKeepDays() > 0)
    {
        time_t tm = time(NULL) - 3600L * 24 * pAppender->getKeepDays();
        return removeSimilarFilesAt(dir.fd(),
                                    Appender::fileName(pAppender->getName()),
                                    tm);
    }
    return 0;
}


static int rollIn(Appender *pAppender, uid_t uid, gid_t gid,
                  off_t rollingSize, RotateDir &dir)
{
    if (!needRolling(pAppender, rollingSize, uid, gid, dir))
        return 0;
    int dirfd = dir.fd();
    if (dirfd == -1)
        return LS_FAIL;
    const char *pName = Appender::fileName(pAppender->getName());
    struct stat st;
    if (fstatat(dirfd, pName, &st, AT_SYMLINK_NOFOLLOW) == -1
        || !S_ISREG(st.st_mode) || st.st_size <= rollingSize)
        return 0;
    archiveFileAt(dirfd, pName, NULL, pAppender->getCompress(), uid, gid);
    return postRotateIn(pAppender, uid, gid, dir);
}


int LogRotate::roll(Appender *pAppender, uid_t uid, gid_t gid,
                    off_t rollingSize)
{
    RotateDir dir(pAppender);
    return rollIn(pAppender, uid, gid, rollingSize, dir);
}


int LogRotate::testRolling(Appender *pAppender, off_t rollingSize,
                           uid_t uid, gid_t gid)
{
    RotateDir dir(pAppender);
    return needRolling(pAppender, rollingSize, uid, gid, dir);
}


int LogRotate::postRotate(Appender *pAppender, uid_t uid, gid_t gid)
{
    RotateDir dir(pAppender);
    return postRotateIn(pAppender, uid, gid, dir);
}


int LogRotate::testAndRoll(Appender *pAppender, uid_t uid, gid_t gid)
{
    RotateDir dir(pAppender);
    return rollIn(pAppender, uid, gid, pAppender->getRollingSize(), dir);
}


int LogRotate::testRolling(Appender *pAppender, uid_t uid, gid_t gid)
{
    return testRolling(pAppender, pAppender->getRollingSize(), uid, gid);
}


END_LOG4CXX_NS
