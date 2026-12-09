/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2022  LiteSpeed Technologies, Inc.                 *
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
#include <util/gpath.h>
#include <lsdef.h>
#include <util/hashstringmap.h>

#include <lsr/ls_fileio.h>
#include <lsr/ls_odc.h>

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>

class ReadLinkInfo
{
public:
    AutoStr     m_path;
    AutoStr     m_res;
    int32_t     m_iRet;
    int32_t     m_iErrno;
};

class ReadLinkCache : public HashStringMap< ReadLinkInfo * >
{
public:
    ReadLinkCache(int initSize)
        : HashStringMap< ReadLinkInfo * >(initSize)
    {}
    ~ReadLinkCache()
    {}
    int readlink(const char *path, char *buf, size_t bufsiz)
    {
        int ret;
        iterator iter = find(path);
        if (iter)
        {
            ret = iter.second()->m_iRet;
            if (ret != -1)
                memccpy(buf, iter.second()->m_res.c_str(), 0, bufsiz);
            else
                errno = iter.second()->m_iErrno;
        }
        else
        {
            ret = ::readlink(path, buf, bufsiz);
            ReadLinkInfo *pInfo = new ReadLinkInfo();
            if (pInfo)
            {
                pInfo->m_path.setStr(path);
                pInfo->m_iRet = ret;
                pInfo->m_iErrno = errno;
                if (ret != -1)
                {
                    *(buf + ret) = 0;
                    pInfo->m_res.setStr(buf);
                }
                insert(pInfo->m_path.c_str(), pInfo);
            }
        }
        return ret;
    }

    void clear()
    {   release_objects();  }


    LS_NO_COPY_ASSIGN(ReadLinkCache);
};

static ReadLinkCache *s_readLinkCache = NULL;

int GPath::initReadLinkCache()
{
    s_readLinkCache = new ReadLinkCache(10000);
    return s_readLinkCache != NULL;
}

void GPath::clearReadLinkCache()
{
    if (s_readLinkCache)
        s_readLinkCache->clear();

}

bool GPath::isValid(const char *path)
{
    return (access(path, F_OK) == 0);
}

bool GPath::isWritable(const char *path)
{
    char buf[256];
    lstrncpy(buf, path, sizeof(buf));
    char *pEnd = strrchr(buf, '/');
    if (pEnd != NULL)
    {
        *pEnd = 0;
        return (access(buf, F_OK | W_OK) == 0);
    }
    return false;
}
int GPath::clean(char *path)
{
    clean(path, strlen(path));
    return 0;
}
int GPath::clean(char *path, int len)
{
    /**
        State:                        /      a
                           remove <------[3]---> [0]
                             |            ^   /
                             |            |  /
                             |           .| /
                        /    V    .       |/    /
                a[0] -----> [1] -------> [2] -------> remove './' ----> [1]
                    <------  ^\           |
                        a    | \/         |a
                             |  \        [0]
                             remove '/'
    */
    char ch;
    char *p0 = path;
    char *p1 = NULL;
    int state = (*p0 != '/');
    char *pEnd = p0 + len + 1;
    while ((ch = *p0++))
    {
        switch (state)
        {
        case 0:
            if (ch == '/')
                state = 1;
            break;
        case 1:
            if (ch == '.')
                state = 2;
            else if (ch == '/')
            {
                memmove(p0 - 1, p0, pEnd - p0);
                --p0;
                //if (( p0 > path ) && (p0[-1] != '/' ))
                //    state = 0;
                --pEnd;
            }
            else
                state = 0;
            break;
        case 2:
            if (ch == '.')
                state = 3;
            else if (ch == '/')
            {
                state = 1;
                memmove(p0 - 2, p0, pEnd - p0);
                p0 -= 2;
                pEnd -= 2;
            }
            else
                state = 0;
            break;
        case 3:
            if (ch == '/')
            {
                if (p0 - 4 == path)
                    return LS_FAIL;
                for (p1 = p0 - 5; p1 >= path; --p1)
                {
                    if (*p1 == '/')
                        break;
                }
                if (p1 >= path - 1)
                {
                    memmove(p1 + 1, p0, pEnd - p0);
                    pEnd -= p0 - (p1 + 1);
                    p0 = p1 + 1;
                }
                state = 1;
            }
            else
                state = 0;
            break;
        }
    }
    int cleanedLen = p0 - path - 1;
    if (state == 2)
    {
        path[--cleanedLen] = 0;
        return cleanedLen;
    }
    if (state == 3)
    {
        int parentEnd = cleanedLen - 3;
        if (parentEnd < 0 || (parentEnd == 0 && *path == '/'))
            return LS_FAIL;
        int parentSlash = parentEnd - 1;
        while (parentSlash >= 0 && path[parentSlash] != '/')
            --parentSlash;
        cleanedLen = parentSlash + 1;
        path[cleanedLen] = 0;
    }
    return cleanedLen;
}

int GPath::concat(char *dest, size_t size, const char *pRoot,
                  const char *pAppend)
{
    int len1 = strlen(pRoot);
    int len2 = strlen(pAppend);
    if (len1 + len2 + 2 >= (int)size)
        return LS_FAIL;
    lstrncpy(dest, pRoot, size);
    char *pEnd = dest + len1 - 1;
    if (*pEnd != '/')
    {
        *(++pEnd) = '/';
        *(++pEnd) = 0;
    }
    else
        ++pEnd;
    char *p2 = (char *)pAppend;
    if (*p2 == '/')
    {
        len2 --;
        p2 ++;
    }
    memmove(pEnd, p2, len2 + 1);

    return 0;
}

int GPath::getAbsolutePath(char *dest, size_t size,
                           const char *relativeRoot, const char *path)
{
    if (path == NULL)
        return LS_FAIL;
    int iLen;
    if ((relativeRoot) && (*relativeRoot) && (*path != '/'))
    {
        if (concat(dest, size, relativeRoot, path))
            return LS_FAIL;
        iLen = strlen(dest);
    }
    else
    {
        iLen = strlen(path);
        if (iLen + 1 >= (int)size)
            return LS_FAIL;

        lstrncpy(dest, path, size);
    }
    char *pEnd = dest + iLen - 1;
    if (*pEnd != '/')
    {
        *(++pEnd) = '/';
        *(++pEnd) = 0;
    }

    return clean(dest);
}

int GPath::getAbsoluteFile(char *dest, size_t size,
                           const char *relativeRoot, const char *file)
{
    if (file == NULL)
        return LS_FAIL;
    while (isspace(*file))
        ++file;
    if ((relativeRoot) && (*relativeRoot) && (*file != '/'))
    {
        if (concat(dest, size, relativeRoot, file))
            return LS_FAIL;
    }
    else
    {
        int iLen = strlen(file);
        if (iLen + 1 >= (int)size)
            return LS_FAIL;

        lstrncpy(dest, file, size);
    }
    return clean(dest);
}

bool GPath::hasSymLinks(char *path, char *pEnd, char *pStart)
{
    struct stat st;
    int ret;
    char *p;
    if (!pStart)
        pStart = path + 1;
    else if (pStart == path)
        ++pStart;
    while (pStart < pEnd)
    {
        p = (char *)memchr(pStart, '/', pEnd - pStart);
        if (p)
            *p = 0;
        ret = lstat(path, &st);
        if (p)
        {
            *p = '/';
            pStart = p + 1;
        }
        else
            pStart = pEnd;
        if (ret == -1)
            return false;
        if (S_ISLNK(st.st_mode))
            return true;
    }
    return false;
}

#define GPATH_PATH_MAX  4096
#define MAX_LINKS       8
int GPath::checkSymLinks(char *path, char *pEnd, const char *pathBufEnd,
                         char *pStart, int getRealPath, int *hasLink)
{
    struct stat st, stLink;
    int links = 0;
    int ret;
    int r;
    char *p;
    int skip = 0;
    int retrace = 0;
    char *pCur = pStart;
    char *pBuf;
    char *pBufEnd;
    char *pStoreEnd;
    char achBuf[GPATH_PATH_MAX];
    achBuf[0] = 0;
    if (hasLink)
        *hasLink = 0;
    if ((!path) || (!pEnd))
    {
        errno = EINVAL;
        return LS_FAIL;
    }
    if ((!*path) || (*path != '/'))
    {
        errno = ENOENT;
        return LS_FAIL;
    }
    if (!pStart)
        pStart = path;
    else if ((*pStart) && (*pStart != '/'))
    {
        /** Do not use *(-- to avoid trigger compiler bug */
        --pStart;
        if (*pStart != '/')
        {
            //errno = ENOENT;
            //return LS_FAIL;
            pStart = path;
        }
    }
    if (*pCur == '/')
        ++pCur;
    pStoreEnd = &achBuf[GPATH_PATH_MAX] - 1;
    while (1)
    {
        if (*pStart)
        {
            if (pCur >= pEnd)
                return pEnd - path;
            while (*(pCur + skip) == '/')
                ++skip;
            if (*(pCur + skip) == '.')
            {
                switch (*(pCur + skip + 1))
                {
                case 0:
                    ++skip;
                    continue;
                case '/':
                    skip += 2;
                    continue;
                case '.':
                    if ((*(pCur + skip + 2) == '/') || (*(pCur + skip + 2) == 0))
                    {
                        skip += 2 + *(pCur + skip + 2) ? 1 : 0;
                        if (pStart + retrace > path)
                        {
                            --retrace;
                            while ((pStart + retrace > path) && (pStart[ retrace ] != '/'))
                                --retrace;
                        }
                        continue;
                    }
                }
            }
            if (skip || retrace)
            {
                memmove(pStart + retrace + 1, pCur + skip, pEnd - pCur - skip + 1);
                pStart += retrace;
                pCur = pStart + 1;
                pEnd -= skip - retrace;
                skip = retrace = 0;
                if (pCur >= pEnd)
                    return pEnd - path;
            }
            p = (char *)strchr(pCur + 1, '/');
            if (p)
                *p = 0;
        }
        else
            p = NULL;
        pBuf = &achBuf[1];

        ret = ::readlink(path, pBuf, pStoreEnd - pBuf);
        if (ret == -1)
        {
            if (errno != EINVAL)
            {
                //fprintf( stderr, "readlink() errno: %d, != %d\n", errno, EINVAL );
                ret = pEnd - path;
                if ((errno == ENOENT) || (errno == ENOTDIR))
                {
                    if (p)
                    {
                        ret = p - path;
                        p = NULL;
                    }
                }
                assert(ret >= 0);
                break;
            }
        }
        else
        {
            if (hasLink)
                *hasLink = 1;
            if (!getRealPath)
            {
                errno = EACCES;
                ret = -1;
                break;
            }
            if (++links > MAX_LINKS)
            {
                errno = ELOOP;
                ret = -1;
                break;
            }
            if (getRealPath == 2)
                lstat(path, &stLink);
            pBufEnd = pBuf + ret;
            if (*(pBufEnd - 1) == '/')
            {
                while (*(pBufEnd - 2) == '/')
                    --pBufEnd;
            }
            (*pBufEnd) = 0;
            if (pBuf[0] == '/')
            {
                do
                {
                    ++pBuf;
                }
                while (*pBuf == '/');
                pStart = path;
                *pStart = '/';
                pCur = pStart + 1;

            }
            else
            {
                if (pBuf[0] == '.')
                {
                    if (pBuf[1] == '/')
                    {
                        pBuf += 2;
                        while (*pBuf == '/')
                            ++pBuf;
                    }
                }
            }
            if (p)
            {
                ret = pBufEnd - pBuf;
                while (*(p + 1) == '/')
                    ++p;
                if (*(pBufEnd - 1) == '/')
                    ++p;
                else
                    *p = '/';
                if (pCur + ret + (pEnd - p) >= pathBufEnd)
                {
                    errno = ENAMETOOLONG;
                    return LS_FAIL;
                }
                memmove(pCur + ret, p , pEnd - p + 1);
                pEnd = pCur + ret + (pEnd - p);
            }
            else
            {
                ret = pBufEnd - pBuf;
                *(pCur + ret) = 0;
                pEnd = pCur + ret;
                if (pEnd >= pathBufEnd)
                {
                    errno = ENAMETOOLONG;
                    return LS_FAIL;
                }
            }
            memmove(pCur, pBuf, ret);
            if ((getRealPath == 2)
                && (stLink.st_uid))      //link is not owned by root user
            {
                char ch = *(pCur + ret);
                *(pCur + ret) = 0;
                r = lstat(path, &st);
                *(pCur + ret) = ch;
                if (r == -1)
                {
                    ret = -1;
                    break;
                }
                if (st.st_uid != stLink.st_uid)
                {
                    errno = EACCES;
                    ret = -1;
                    break;
                }

            }

            continue;
        }

        if (p)
        {
            *p = '/';
            pStart = p;
            pCur = p + 1;
        }
        else
            return pEnd - path;
    }
    if (p)
        *p = '/';
    return ret;
}


bool GPath::isChanged(struct stat *stNew, struct stat *stOld)
{
    return ((stNew->st_size != stOld->st_size) ||
            (stNew->st_ino != stOld->st_ino) ||
            (stNew->st_mtime != stOld->st_mtime));
}


int  GPath::readFile(char *pBuf, int bufLen, const char *pName,
                     const char *pBase)
{
    char achFilePath[512];
    int fd;
    if (getAbsoluteFile(achFilePath, 512, pBase, pName) == -1)
        return LS_FAIL;
    fd = ls_fio_open(achFilePath, O_RDONLY | O_NONBLOCK | O_NOFOLLOW
                     | O_CLOEXEC, 0644);
    if (fd == -1)
        return LS_FAIL;
    int ret = LS_FAIL;
    if (isSingleLinkRegular(fd))
        ret = ls_fio_read(fd, pBuf, bufLen);
    else
        errno = EACCES;
    ls_fio_close(fd);
    return ret;
}

int  GPath::writeFile(const char *pBuf, int bufLen, const char *pName,
                      int mode, const char *pBase)
{
    char achFilePath[512];
    char achTmp[520];
    int fd;
    if (getAbsoluteFile(achFilePath, 512, pBase, pName) == -1)
        return LS_FAIL;
    snprintf(achTmp, sizeof(achTmp), "%s.XXXXXX", achFilePath);
    fd = mkstemp(achTmp);
    if (fd == -1)
        return LS_FAIL;
    fchmod(fd, mode);
    int total = 0;
    while (total < bufLen)
    {
        int ret = ls_fio_write(fd, pBuf + total, bufLen - total);
        if (ret > 0)
            total += ret;
        else
            break;
    }
    ls_fio_close(fd);
    if (total < bufLen || rename(achTmp, achFilePath) == -1)
    {
        unlink(achTmp);
        return LS_FAIL;
    }
    return total;
}

int GPath::createMissingPath(char *pBuf, int mode, int uid, int gid)
{
    struct stat st;
    if (!GPath::isValid(pBuf))
    {
        char *p = strchr(pBuf + 1, '/');
        while (p)
        {
            *p = 0;
            if (ls_fio_stat(pBuf, &st) == -1)
            {
                if (mkdir(pBuf, mode) == -1)
                    return LS_FAIL;
                if ((uid != -1) || (gid != -1))
                    chown(pBuf, uid, gid);
            }
            *p++ = '/';
            p = strchr(p, '/');
        }
    }
    return 0;

}


int GPath::openDir(const char *base, const char *relative, int createMode)
{
    char path[PATH_MAX];
    if (strlen(relative) >= sizeof(path))
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(path, relative);
    if (!*path || *path == '/')
    {
        errno = EINVAL;
        return -1;
    }
    int fd = open(base, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char *next;
    for (char *name = strtok_r(path, "/", &next); fd != -1 && name;
         name = strtok_r(NULL, "/", &next))
    {
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        {
            close(fd);
            errno = EINVAL;
            return -1;
        }
        int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int child = openat(fd, name, flags);
        if (child == -1 && errno == ENOENT && createMode >= 0
            && (mkdirat(fd, name, createMode) == 0 || errno == EEXIST))
            child = openat(fd, name, flags);
        int err = errno;
        close(fd);
        errno = err;
        fd = child;
    }
    return fd;
}


int GPath::openDir(const char *path, int createMode)
{
    // /tmp itself is a system symlink on some supported platforms.
    if (strncmp(path, "/tmp/", 5) == 0)
        return openDir("/tmp", path + 5, createMode);
    if (*path == '/')
        return openDir("/", path + 1, createMode);
    return openDir(".", path, createMode);
}


int GPath::prepareDir(const char *base, const char *relative, mode_t mode,
                      uid_t uid, gid_t gid)
{
    bool root = getuid() == 0;
    int fd = openDir(base, relative, mode);
    if (fd == -1)
        return -1;
    struct stat st;
    int ret = fstat(fd, &st);
    if (!ret && root && (st.st_uid != uid || st.st_gid != gid))
        ret = fchown(fd, uid, gid);
    if (!ret && root && (st.st_mode & 0777) != mode)
        ret = fchmod(fd, mode);
    int err = errno;
    close(fd);
    errno = err;
    return ret;
}


int GPath::safeCreateFile( const char *pFile, int mode)
{
    char achTmp[4096];
    int fd;
    int n = snprintf(achTmp, 4095, "%s.XXXXXX", pFile);
    if (n > 4095)
        return -1;
    fd = mkstemp(achTmp);
    if (fd != -1)
    {
        fcntl(fd, F_SETFD,  FD_CLOEXEC);
        if (rename(achTmp, pFile) == -1)
        {
            int err_save = errno;
            unlink(achTmp);
            close(fd);
            fd = -1;
            errno = err_save;
        }
        else
            fchmod(fd, mode);
    }
    return fd;
}


bool GPath::isSingleLinkRegular(int fd, struct stat *pSt)
{
    struct stat st;
    if (!pSt)
        pSt = &st;
    return fstat(fd, pSt) == 0 && S_ISREG(pSt->st_mode) && pSt->st_nlink == 1;
}


int GPath::adoptServerDir(const char *pDir, int uid, int gid, int mode,
                          int created)
{
    char achDir[4096];
    size_t len = strlen(pDir);
    while (len > 1 && pDir[len - 1] == '/')
        --len;
    if (len == 0 || len >= sizeof(achDir))
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(achDir, pDir, len);
    achDir[len] = 0;
    int fd = open(achDir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1)
        return -1;
    int ret = adoptServerDir(fd, uid, gid, mode, created);
    int err = errno;
    close(fd);
    errno = err;
    return ret;
}


int GPath::adoptServerDir(int fd, int uid, int gid, int mode, int created)
{
    struct stat st;
    if (fstat(fd, &st) == -1)
        return -1;
    if (st.st_uid == (uid_t)uid || (created && st.st_uid == geteuid()))
    {
        //Best effort, as before: a non-root server may not own the group.
        if ((st.st_uid != (uid_t)uid || st.st_gid != (gid_t)gid)
            && fchown(fd, uid, gid) == -1)
        {}
        if ((st.st_mode & 07777) != (mode_t)mode && fchmod(fd, mode) == -1)
        {}
        return 0;
    }
    if (st.st_uid == 0)
        return 1;
    errno = EPERM;
    return -1;
}


// Opens a link at pName to a directory and checks it against linkRule.
// Returns the fd, -1 to replace the link, or -2 to keep it (a root-owned
// link whose target is not available).
static int openLinkedDir(int parentFd, const char *pName, uint32_t linkRule)
{
    uint32_t rule = linkRule & LS_ODC_SEC_LINK_MASK;
    if (rule == LS_ODC_LINK_NEVER)
        return -1;
    int fd = openat(parentFd, pName, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct stat link, target;
    if (fstatat(parentFd, pName, &link, AT_SYMLINK_NOFOLLOW) == -1
        || !S_ISLNK(link.st_mode))
    {
        if (fd != -1)
            close(fd);
        return -1;
    }
    if (fd == -1)
        return (link.st_uid == 0) ? -2 : -1;
    if (fstat(fd, &target) == 0
        && (rule == LS_ODC_LINK_ALWAYS || link.st_uid == 0
            || (rule == LS_ODC_LINK_OWNER && link.st_uid == target.st_uid)))
        return fd;
    close(fd);
    return -1;
}


int GPath::openDirAt(int parentFd, const char *pName, int mode,
                     uint32_t linkRule, int *pCreated, int *pReplaced)
{
    if (pCreated)
        *pCreated = 0;
    if (pReplaced)
        *pReplaced = 0;
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        struct stat st;
        if (fstatat(parentFd, pName, &st, AT_SYMLINK_NOFOLLOW) == 0)
        {
            if (S_ISDIR(st.st_mode))
            {
                int fd = openat(parentFd, pName, O_RDONLY | O_DIRECTORY
                                | O_NOFOLLOW | O_CLOEXEC);
                if (fd != -1 || (errno != ELOOP && errno != ENOTDIR))
                    return fd;
                continue;
            }
            if (S_ISLNK(st.st_mode))
            {
                int fd = openLinkedDir(parentFd, pName, linkRule);
                if (fd >= 0)
                    return fd;
                if (fd == -2)
                {
                    errno = ENOENT;
                    return -1;
                }
            }
            if (unlinkat(parentFd, pName, 0) == -1 && errno != ENOENT)
                return -1;
            if (pReplaced)
                *pReplaced = 1;
        }
        else if (errno != ENOENT)
            return -1;
        if (mkdirat(parentFd, pName, mode) == -1)
        {
            if (errno == EEXIST)
                continue;
            return -1;
        }
        if (pCreated)
            *pCreated = 1;
        int fd = openat(parentFd, pName,
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd != -1 || (errno != ELOOP && errno != ENOTDIR))
            return fd;
    }
    errno = EAGAIN;
    return -1;
}


int GPath::openOwnedDir(int parentFd, const char *pName, uid_t uid,
                        gid_t gid, mode_t mode, int *pReplaced)
{
    int fd = openDirAt(parentFd, pName, mode, LS_ODC_LINK_OWNER, NULL,
                       pReplaced);
    if (fd == -1)
        return -1;
    struct stat st;
    int ret = fstat(fd, &st);
    if (ret == 0 && getuid() == 0)
    {
        if (st.st_uid != uid || st.st_gid != gid)
            ret = fchown(fd, uid, gid);
    }
    else if (ret == 0 && st.st_uid != getuid())
    {
        errno = EPERM;
        ret = -1;
    }
    if (ret == 0 && (st.st_mode & 07777) != mode)
        ret = fchmod(fd, mode);
    if (ret == -1)
    {
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    return fd;
}


uint32_t GPath::linkRule()
{
    return ls_odc_can_check_links() ? LS_ODC_LINK_OWNER : LS_ODC_LINK_ALWAYS;
}


bool GPath::hasDotDot(const char *pPath, const char *pEnd)
{
    const char *p = pPath;
    while (p < pEnd)
    {
        const char *pSlash = p;
        while (pSlash < pEnd && *pSlash != '/')
            ++pSlash;
        if (pSlash - p == 2 && p[0] == '.' && p[1] == '.')
            return true;
        p = pSlash + 1;
    }
    return false;
}


static size_t parentLength(const char *pPath, size_t len)
{
    const char *p = pPath + len;
    while (p > pPath && *--p != '/')
        ;
    return (p == pPath) ? 1 : p - pPath;
}


int GPath::openServerDir(const char *pPath, int mode, uint32_t sec,
                         int *pCreated)
{
    char achPath[4096];
    size_t len = strlen(pPath);
    while (len > 1 && pPath[len - 1] == '/')
        --len;
    *pCreated = 0;
    if (*pPath != '/' || len <= 1 || len >= sizeof(achPath))
    {
        errno = (len >= sizeof(achPath)) ? ENAMETOOLONG : EINVAL;
        return -1;
    }
    memcpy(achPath, pPath, len);
    achPath[len] = 0;

    size_t have = parentLength(achPath, len);
    int fd = ls_odc_open_dir(achPath, have, sec);
    while (fd == -1 && errno == ENOENT && have > 1)
    {
        have = parentLength(achPath, have);
        fd = ls_odc_open_dir(achPath, have, sec);
    }
    if (fd == -1)
        return -1;

    char *p = achPath + have;
    char *pEnd = achPath + len;
    while (p < pEnd)
    {
        if (*p == '/')
        {
            ++p;
            continue;
        }
        char *pName = p;
        while (p < pEnd && *p != '/')
            ++p;
        *p = 0;
        int made;
        int next = openDirAt(fd, pName, mode, sec, &made, NULL);
        int err = errno;
        close(fd);
        errno = err;
        if (next == -1)
            return -1;
        fd = next;
        *pCreated = made;
        if (p < pEnd)
            *p++ = '/';
    }
    return fd;
}




