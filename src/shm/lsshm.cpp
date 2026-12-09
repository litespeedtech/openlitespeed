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
#include <shm/lsshm.h>

#include <log4cxx/logger.h>
#include <lsr/ls_memcheck.h>
#include <lsr/ls_odc.h>
#include <shm/lsshmpool.h>
#include <shm/lsshmhash.h>
#include <util/gpath.h>

#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>


extern "C" {

/*
 *   ls_expandfile - expanding current file
 *   return 0 if file expanded
 *   otherwise return -1
 *
 *   if incrsize < 0 the file will be reduced.
 */
int ls_expandfile(int fd, LsShmOffset_t fromsize, LsShmXSize_t incrsize)
{
    errno = posix_fallocate(fd, (off_t)fromsize, incrsize);
    if (errno == 0)
        return 0;
    if (errno != EINVAL && errno != EOPNOTSUPP)
        return LS_FAIL;
    LsShmOffset_t fromloc;
    int pagesize = getpagesize();
    LsShmOffset_t newsize = fromsize + incrsize;

    if (ftruncate(fd, (off_t)newsize) < 0)
        return LS_FAIL;

    if (newsize <= fromsize)
        return 0;

    fromloc = fromsize++;
    do
    {
        if (pwrite(fd, "", 1, fromsize) != 1)
        {
            ftruncate(fd, (off_t)fromloc);
            return LS_FAIL;
        }
        fromsize += pagesize;
    }
    while (fromsize < newsize);
    return 0;
}

};


static LsShmSize_t getShmPageSize()
{
    long pagesize = sysconf(_SC_PAGESIZE);
    if (pagesize < LSSHM_PAGESIZE)
        return LSSHM_PAGESIZE;
    return (LsShmSize_t)pagesize;
}


typedef union
{
    struct
    {
        uint8_t     m_iMajor;
        uint8_t     m_iMinor;
        uint8_t     m_iRel;
        uint8_t     m_iType;
    } x;
    uint32_t    m_iVer;
} LsShmVersion;


struct ls_shmmap_s
{
    uint32_t          x_iMagic;
    LsShmVersion      x_version;
    uint64_t          x_id;
    LsShmOffset_t     x_iLockOffset;
    LsShmOffset_t     x_globalHashOff;
    LsShmMapStat      x_stat;               // map statistics
};



LsShmVersion s_version =
{
    { LSSHM_VER_MAJOR, LSSHM_VER_MINOR, LSSHM_VER_REL, LSSHM_VER_TYPE }
};
LsShmSize_t LsShm::s_iPageSize = getShmPageSize();
LsShmSize_t LsShm::s_iShmHdrSize = ((sizeof(LsShmMap) + 0xf) &
                                    ~0xf); // align 16
const char *LsShm::s_pDirBase[] = {NULL, NULL, NULL, NULL, NULL};
int LsShm::s_iNumBaseDir = 0;
LsShmStatus_t LsShm::s_errStat = LSSHM_OK;
int LsShm::s_iErrNo = 0;
char LsShm::s_aErrMsg[LSSHM_MAXERRMSG] = { 0 };


//
//  house keeping stuff
//
// LsShm *LsShm::s_pBase = NULL;
static HashStringMap< LsShm * > *s_pBase = NULL;


static inline HashStringMap< LsShm * > *getBase()
{
    if (s_pBase == NULL)
        s_pBase = new HashStringMap< LsShm * >();
    return s_pBase;
}


//
//  @brief setErrMsg - set the global static error message
//
LsShmStatus_t LsShm::setErrMsg(LsShmStatus_t stat, const char *fmt, ...)
{
    int ret;
    va_list va;

    s_errStat = stat;
    s_iErrNo = errno;
    va_start(va, fmt);
    ret = vsnprintf(s_aErrMsg, LSSHM_MAXERRMSG, fmt, va);
    va_end(va);
    if (ret >= LSSHM_MAXERRMSG)
        strcpy(&s_aErrMsg[LSSHM_MAXERRMSG - 4], "...");
    return LSSHM_OK;
}


void LsShm::logError(const char * pMsg)
{
    const char *pErrStr = getErrMsg();
    LOG4CXX_NS::Logger::getRootLogger()->error("[SHM] %s: %s",
                                               pMsg?pMsg:"", pErrStr);
    clrErrMsg();
}


LsShm::LsShm(const char *pMapName)
    : m_locks()
    , m_iMagic(LSSHM_MAGIC)
    , m_iMaxShmSize(0)
    , m_status(LSSHM_NOTREADY)
    , m_pFileName(NULL)
    , m_iFd(-1)
    , m_iDirFd(-1)
    , m_ownerUid(0)
    , m_pRegKey(NULL)
    , m_pShmLock(NULL)
    , x_pShmMap(NULL)
    , m_iMaxSizeO(0)
    , x_pStats(NULL)
    , m_pGPool(NULL)
    , m_pGHash(NULL)
    , m_iRef(0)
{
    obj.m_pName = strdup(pMapName);
}


LsShm::~LsShm()
{
    if (m_pFileName != NULL)
    {
#ifdef DEBUG_RUN
        SHM_NOTICE("LsShm::~LsShm remove %s <%p>", m_pFileName, s_pBase);
#endif
        getBase()->remove(m_pRegKey ? m_pRegKey : m_pFileName);
    }
    cleanup();
    if (m_pGPool)
        delete m_pGPool;
}


static void (*s_fatalErrorCb)() = NULL;

void LsShm::setFatalErrorHandler( void (*cb)() )
{
    s_fatalErrorCb = cb;
}


void LsShm::tryRecoverBadOffset(LsShmOffset_t offset)
{
    LsShmSize_t curMaxSize = getMapFileSize();
    if (curMaxSize > offset)
    {
        remap();
        return;
    }
    deleteFile();
    if (s_fatalErrorCb)
        (*s_fatalErrorCb)();
    if ( offset < curMaxSize)
    {
        assert(offset < curMaxSize);
    }
}


void LsShm::tryRecoverCorruption()
{
    deleteFile();
    if (s_fatalErrorCb)
        (*s_fatalErrorCb)();
}


int LsShm::isOffsetValid(LsShmOffset_t offset)
{
    LsShmSize_t curMaxSize = getMapFileSize();
    return (offset <= curMaxSize);
}


LsShmOffset_t LsShm::getMapStatOffset() const
{
    return (LsShmOffset_t)(long) & ((LsShmMap *)0)->x_stat;
}


static int lockFile(int fd, short lockType = F_WRLCK)
{
    int ret;
    struct flock lock;
    lock.l_type = lockType;
    lock.l_start = 0;
    lock.l_whence = SEEK_SET;
    lock.l_len = 0;
    while (1)
    {
        ret = fcntl(fd, F_SETLKW, &lock);
        if ((ret == -1) && (errno == EINTR))
            continue;
        return ret;
    }
}


const char *LsShm::detectDefaultRamdisk()
{
#if defined(linux) || defined(__linux) || defined(__linux__) || defined(__gnu_linux__)
    return "/dev/shm";
#else
    return NULL;
#endif
}


LsShmStatus_t LsShm::checkDirSpace(const char *dirName)
{
    struct statvfs st;
    off_t iDirBlocks, iMinBlocks;
    if (statvfs(dirName, &st) != 0)
        return LSSHM_BADPARAM;
    iMinBlocks = LSSHM_MINDIRSPACE / st.f_bsize;
    iDirBlocks = st.f_bfree;
    if (iDirBlocks < iMinBlocks)
        return LSSHM_BADPARAM;
    return LSSHM_OK;
}


LsShmStatus_t LsShm::addBaseDir(const char *dirName)
{
    if (s_iNumBaseDir >= (int)(sizeof(s_pDirBase)/sizeof(s_pDirBase[0])))
        return LSSHM_BADPARAM;
    if ((s_pDirBase[s_iNumBaseDir] = strdup(dirName)) == NULL)
        return LSSHM_SYSERROR;
    ++s_iNumBaseDir;
    return LSSHM_OK;
}


LsShm *LsShm::getExisting(const char *dirName)
{
    LsShm *pObj;
    GHash::iterator itor;
    itor = getBase()->find(dirName);
    if (itor == NULL)
        return NULL;
    pObj = (LsShm *)itor->second();
    ++pObj->m_iRef;
    return pObj;
}


LsShm *LsShm::open(const char *mapName, LsShmXSize_t initsize,
                   const char *pBaseDir, int mode,
                   LsShmXSize_t addrMapSize)
{
    return openImpl(mapName, initsize, pBaseDir, mode, addrMapSize, -1, 0);
}


LsShm *LsShm::openAt(int dirfd, const char *pDirPath, const char *mapName,
                     LsShmXSize_t initsize, uid_t owner, int mode,
                     LsShmXSize_t addrMapSize)
{
    if (dirfd < 0 || pDirPath == NULL || *pDirPath == 0)
    {
        setErrMsg(LSSHM_BADPARAM, "Invalid SHM directory.");
        return NULL;
    }
    size_t len = mapName ? strlen(mapName) : 0;
    if (len == 0 || strchr(mapName, '/') || !strcmp(mapName, ".")
        || !strcmp(mapName, "..")
        || len + sizeof("." LSSHM_SYSLOCK_FILE_EXT ".bad") > NAME_MAX + 1)
    {
        setErrMsg(LSSHM_BADPARAM, "Invalid SHM map name.");
        return NULL;
    }
    return openImpl(mapName, initsize, pDirPath, mode, addrMapSize, dirfd,
                    owner);
}


LsShm *LsShm::openImpl(const char *mapName, LsShmXSize_t initsize,
                       const char *pBaseDir, int mode,
                       LsShmXSize_t addrMapSize, int dirfd, uid_t owner)
{
    int i;
    LsShm *pObj;
    char buf[0x1000] = "";

    if (mapName == NULL)
        return NULL;

    char regKey[NAME_MAX + 64] = "";
    if (dirfd >= 0)
    {
        struct stat st;
        if (fstat(dirfd, &st) != 0)
        {
            setErrMsg(LSSHM_SYSERROR, "Unable to stat SHM directory [%s], %s.",
                      pBaseDir, strerror(errno));
            return NULL;
        }
        snprintf(regKey, sizeof(regKey), "@%llx:%llx/%s.%s",
                 (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
                 mapName, LSSHM_SYSSHM_FILE_EXT);
        if ((pObj = getExisting(regKey)) != NULL)
        {
            if (ownerOk(pObj->m_iFd, owner)
                && ownerOk(pObj->m_locks.getfd(), owner))
                return pObj;
            pObj->close();
            setErrMsg(LSSHM_BADMAPFILE, "SHM map [%s/%s] has another owner.",
                      pBaseDir, mapName);
            return NULL;
        }
    }
    else if (pBaseDir != NULL)
    {
        int len = strlen(pBaseDir);
        if (pBaseDir[len - 1] == '/')
            --len;
        if (snprintf(buf, sizeof(buf), "%.*s/%s.%s", len, pBaseDir, mapName,
                     LSSHM_SYSSHM_FILE_EXT) >= (int)sizeof(buf))
        {
            setErrMsg(LSSHM_BADPARAM, "SHM path too long [%s].", pBaseDir);
            return NULL;
        }
        if ((pObj = getExisting(buf)) != NULL)
            return pObj;
    }
    else
    {
        for (i = 0; i < getBaseDirCount(); ++i)
        {
            snprintf(buf, sizeof(buf), "%s%s.%s", s_pDirBase[i], mapName,
                     LSSHM_SYSSHM_FILE_EXT);
            if ((pObj = getExisting(buf)) != NULL)
                return pObj;
        }
    }

    LsShmStatus_t stat = LSSHM_SYSERROR;
    // A map whose lock file was missing or not usable is removed and created
    // again once.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        pObj = new LsShm(mapName);
        if (pObj == NULL)
        {
            stat = LSSHM_SYSERROR;
            break;
        }
        if (dirfd >= 0)
        {
            pObj->m_ownerUid = owner;
            pObj->m_pRegKey = strdup(regKey);
            pObj->m_iDirFd = fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
            if (pObj->m_iDirFd < 0 || pObj->m_pRegKey == NULL)
            {
                setErrMsg(LSSHM_SYSERROR, "Unable to use SHM directory [%s], %s.",
                          pBaseDir, strerror(errno));
                delete pObj;
                return NULL;
            }
        }
        if (addrMapSize > 0)
            pObj->reserveAddrSpace(addrMapSize);
        stat = pObj->initShm(mapName, initsize, pBaseDir, mode);
        if (pObj->m_iFd != -1)
            lockFile(pObj->m_iFd, F_UNLCK);
        if (stat == LSSHM_OK)
            return pObj;

        if (stat == LSSHM_BADVERSION)
            pObj->deleteFile();
        delete pObj;
        if (stat != LSSHM_BADVERSION)
            break;
        clrErrMsg();
    }
    if (*getErrMsg() == '\0')       // if no error message, set generic one
        setErrMsg(stat, "Unable to setup SHM MapFile [%s].", buf);

    return NULL;
}


LsShmStatus_t LsShm::checkMagic(LsShmMap *mp, const char *mName) const
{
    return ((mp->x_iMagic != m_iMagic)
            || (mp->x_version.m_iVer != s_version.m_iVer)) ?
           LSSHM_BADMAPFILE : LSSHM_OK;
}


void LsShm::deleteFile()
{
    if (m_pFileName != NULL)
        unlinkFile(m_pFileName, LSSHM_SYSSHM_FILE_EXT);
}


void LsShm::backupBrokenFile()
{
    if (m_pFileName == NULL)
        return;
    renameToBad(m_pFileName, LSSHM_SYSSHM_FILE_EXT);
    char lock[0x1000];
    if (lockPath(lock, sizeof(lock)) == 0)
        renameToBad(lock, LSSHM_SYSLOCK_FILE_EXT);
    if (s_fatalErrorCb)
        (*s_fatalErrorCb)();    
}


int LsShm::deleteFile(const char *pName, const char *pBaseDir)
{
    char buf[0x1000];
    struct stat st;
    if (pBaseDir != NULL)
    {
        snprintf(buf, sizeof(buf), "%s/%s.%s", pBaseDir, pName,
                 LSSHM_SYSSHM_FILE_EXT);
        if (stat(buf, &st) == 0)
        {
            unlink(buf);
            return 1;
        }
    }
    for (int i = 0; i < getBaseDirCount(); ++i)
    {
        snprintf(buf, sizeof(buf), "%s/%s.%s", s_pDirBase[i], pName,
                    LSSHM_SYSSHM_FILE_EXT);
        if (stat(buf, &st) == 0)
        {
            unlink(buf);
            return 1;
        }
    }
    return 0;
}


int LsShm::chperm(int uid, int gid, int mask)
{
    int ret = 0;
    if (mask > 0)
    {
        ret = fchmod(m_iFd, mask);
        fchmod( m_locks.getfd(), mask);
    }
    if (ret != -1 && uid > 0)
    {
        ret = fchown(m_iFd, uid, gid);
        fchown( m_locks.getfd(), uid, gid);
    }
    return ret;
}



void LsShm::close()
{
    if (--m_iRef == 0)
    {
        if (m_pGHash)
            delete m_pGHash;
        delete this;
    }
}


void LsShm::cleanup()
{
    MEMCHK_UNPOISON(&(x_pShmMap->x_iMagic), 8);
    unmap();
    if (m_iFd != -1)
    {
        ::close(m_iFd);
        m_iFd = -1;
    }
    if (m_iDirFd != -1)
    {
        ::close(m_iDirFd);
        m_iDirFd = -1;
    }
    if (m_pFileName != NULL)
    {
        free(m_pFileName);
        m_pFileName = NULL;
    }
    if (m_pRegKey != NULL)
    {
        free(m_pRegKey);
        m_pRegKey = NULL;
    }
    if (obj.m_pName != NULL)
    {
        free(obj.m_pName);
        obj.m_pName = NULL;
    }
}


//
// expand the file to a particular size
//
LsShmStatus_t LsShm::expandFile(LsShmOffset_t from, LsShmXSize_t incrSize)
{
    if (m_iMaxShmSize && ((from + incrSize) > m_iMaxShmSize))
        return LSSHM_BADMAXSPACE;

    if ((from + incrSize) < from)   // wrapped
    {
        setErrMsg(LSSHM_BADMAXSPACE,
                  "Unable to expand [%s], Exceeded internal data size [%lld].",
                  m_pFileName, (uint64_t)from + (uint64_t)incrSize);
        return LSSHM_BADMAXSPACE;
    }

    if (ls_expandfile(m_iFd, from, incrSize) < 0)
    {
        setErrMsg(LSSHM_BADNOSPACE, "Unable to expand [%s], incr=%lu, %s.",
                  m_pFileName, (unsigned long)incrSize, strerror(errno));
        return LSSHM_BADNOSPACE;
    }
    return LSSHM_OK;
}


// True if the entry at pName in dirFd cannot be a map or lock file: a link,
// a non-regular file, a file with other links, or, when checkOwner is set,
// a file owned by neither owner nor root.
static bool isBadEntry(int dirFd, const char *pName, int checkOwner,
                       uid_t owner)
{
    struct stat st;
    if (fstatat(dirFd, pName, &st, AT_SYMLINK_NOFOLLOW) == -1)
        return false;
    return !S_ISREG(st.st_mode) || st.st_nlink != 1
           || (checkOwner && st.st_uid != 0 && st.st_uid != owner);
}


// When a create-open fails on a bad entry, removes it so that the next
// attempt creates the file. Returns 1 if removed; otherwise restores errno.
static int removeBadEntry(int dirFd, const char *pName, int flags,
                          int checkOwner, uid_t owner)
{
    int err = errno;
    if ((flags & O_CREAT) && isBadEntry(dirFd, pName, checkOwner, owner)
        && unlinkat(dirFd, pName, 0) == 0)
        return 1;
    errno = err;
    return 0;
}


static int openMapFile(const char *pName, int flags)
{
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        int fd = ::open(pName, flags | O_NOFOLLOW | O_CLOEXEC, 0640);
        struct stat st;
        if (fd != -1 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)
            && st.st_nlink == 1)
            return fd;
        if (fd != -1)
        {
            ::close(fd);
            errno = EACCES;
        }
        if (attempt > 0 || !removeBadEntry(AT_FDCWD, pName, flags, 0, 0))
            break;
    }
    return -1;
}


int LsShm::fdName(char *pBuf, size_t size, const char *pExt,
                  const char *pSuffix) const
{
    int n = snprintf(pBuf, size, "%s.%s%s", obj.m_pName, pExt, pSuffix);
    return (n > 0 && (size_t)n < size) ? 0 : -1;
}


int LsShm::lockPath(char *pBuf, size_t size) const
{
    size_t len = strlen(m_pFileName);
    size_t ext = sizeof(LSSHM_SYSSHM_FILE_EXT);
    if (len <= ext || m_pFileName[len - ext] != '.'
        || strcmp(m_pFileName + len - ext + 1, LSSHM_SYSSHM_FILE_EXT) != 0)
        return -1;
    int n = snprintf(pBuf, size, "%.*s.%s", (int)(len - ext), m_pFileName,
                     LSSHM_SYSLOCK_FILE_EXT);
    return (n > 0 && (size_t)n < size) ? 0 : -1;
}


int LsShm::ownerOk(int fd, uid_t owner)
{
    struct stat st;
    return fd != -1 && fstat(fd, &st) == 0
           && (st.st_uid == 0 || st.st_uid == owner);
}


int LsShm::openFile(const char *pPath, const char *pExt, int flags)
{
    if (m_iDirFd == -1)
        return openMapFile(pPath, flags);
    char name[NAME_MAX + 1];
    if (fdName(name, sizeof(name), pExt, "") != 0)
    {
        errno = ENAMETOOLONG;
        return -1;
    }
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        int fd = ls_odc_openat(m_iDirFd, name, flags, 0640, 0, NULL);
        if (fd != -1 && ownerOk(fd, m_ownerUid))
            return fd;
        if (fd != -1)
        {
            ::close(fd);
            errno = EACCES;
        }
        if (attempt > 0
            || !removeBadEntry(m_iDirFd, name, flags, 1, m_ownerUid))
            break;
    }
    return -1;
}


int LsShm::unlinkFile(const char *pPath, const char *pExt)
{
    if (m_iDirFd == -1)
        return unlink(pPath);
    char name[NAME_MAX + 1];
    if (fdName(name, sizeof(name), pExt, "") != 0)
        return -1;
    return unlinkat(m_iDirFd, name, 0);
}


int LsShm::renameToBad(const char *pPath, const char *pExt)
{
    if (m_iDirFd == -1)
    {
        char to[0x1000 + 8];
        int n = snprintf(to, sizeof(to), "%s.bad", pPath);
        if (n < 0 || (size_t)n >= sizeof(to))
            return -1;
        return rename(pPath, to);
    }
    char from[NAME_MAX + 1], to[NAME_MAX + 1];
    if (fdName(from, sizeof(from), pExt, "") != 0
        || fdName(to, sizeof(to), pExt, ".bad") != 0)
        return -1;
    return renameat(m_iDirFd, from, m_iDirFd, to);
}


LsShmStatus_t LsShm::openShmFile()
{
    m_iFd = openFile(m_pFileName, LSSHM_SYSSHM_FILE_EXT, O_RDWR | O_CREAT | O_EXCL);
    if (m_iFd >= 0)
        return LSSHM_OK;
    if (errno == EEXIST)
    {
        m_iFd = openFile(m_pFileName, LSSHM_SYSSHM_FILE_EXT, O_RDWR | O_CREAT);
        if (m_iFd >= 0)
            return LSSHM_OK;
    }
    if (m_iDirFd != -1)
    {
        setErrMsg(LSSHM_SYSERROR, "Unable to open/create [%s], %s.",
                m_pFileName, strerror(errno));
        return LSSHM_BADMAPFILE;
    }
    if (GPath::createMissingPath(m_pFileName, 0755) < 0)
    {
        setErrMsg(LSSHM_SYSERROR, "Unable to create directory path for [%s], %s.",
                m_pFileName, strerror(errno));
        return LSSHM_BADMAPFILE;
    }
    m_iFd = openMapFile(m_pFileName, O_RDWR | O_CREAT | O_EXCL);
    if (m_iFd >= 0)
        return LSSHM_OK;
    if (errno == EEXIST)
    {
        m_iFd = openMapFile(m_pFileName, O_RDWR | O_CREAT);
        if (m_iFd >= 0)
            return LSSHM_OK;
    }
    setErrMsg(LSSHM_SYSERROR, "Unable to open/create [%s], %s.",
            m_pFileName, strerror(errno));
    return LSSHM_BADMAPFILE;

}


LsShmStatus_t LsShm::openLockShmFile(int mode)
{
    if (mode & LSSHM_OPEN_NEW)
        unlinkFile(m_pFileName, LSSHM_SYSSHM_FILE_EXT);
    LsShmStatus_t ret = openShmFile();
    if (ret != LSSHM_OK)
        return ret;
    ::fcntl(m_iFd, F_SETFD, FD_CLOEXEC);
    if (lockFile(m_iFd) == -1)
    {
        setErrMsg(LSSHM_SYSERROR, "Unable to lock [%s], %s.",
                  m_pFileName, strerror(errno));
        ::close(m_iFd);
        m_iFd = -1;
        return LSSHM_BADMAPFILE;
    }
    return LSSHM_OK;
}


LsShmStatus_t LsShm::newShmMap(LsShmSize_t size, uint64_t id)
{
    if (size < s_iPageSize)
        size = s_iPageSize;
    if ((expandFile(0, roundToPageSize(size)) != LSSHM_OK)
        || (mapAddrMap(size) != LSSHM_OK))
        return LSSHM_ERROR;
    x_pShmMap->x_id     = id;
    x_pShmMap->x_globalHashOff = 0;
    ls_atomic_set(&x_pShmMap->x_stat.m_iFileSize, size);               // x_iMaxSize
    ls_atomic_set(&x_pShmMap->x_stat.m_iUsedSize, LSSHM_SHM_UNITSIZE); // x_iCurSize

    if (((x_pShmMap->x_iLockOffset = allocLock()) == 0)
        || (m_pShmLock = offset2pLock(x_pShmMap->x_iLockOffset)) == NULL
        || (setupLocks() != LSSHM_OK))
        return LSSHM_ERROR;

    MEMCHK_UNPOISON(&(x_pShmMap->x_iMagic), 8);
    x_pShmMap->x_version.m_iVer = s_version.m_iVer;
    x_pShmMap->x_iMagic = m_iMagic;
    MEMCHK_POISON(&(x_pShmMap->x_iMagic), 8);

    return LSSHM_OK;
}


LsShmStatus_t LsShm::initShm(const char *mapName, LsShmXSize_t size,
                             const char *pBaseDir, int mode)
{
    int i = 0;
    struct stat     mystat;
    char            buf[0x1000];
    struct timeval  tv;
    uint64_t        id = 0;

    // m_status = LSSHM_NOTREADY;

    if (pBaseDir != NULL)
    {
        int len = strlen(pBaseDir);
        if (pBaseDir[len - 1] == '/')
            --len;
        if (snprintf(buf, sizeof(buf), "%.*s/%s.%s", len, pBaseDir, mapName,
                     LSSHM_SYSSHM_FILE_EXT) >= (int)sizeof(buf)
            && m_iDirFd == -1)
        {
            setErrMsg(LSSHM_BADPARAM, "SHM path too long [%s].", pBaseDir);
            return LSSHM_BADPARAM;
        }
        m_pFileName = buf;
        if (openLockShmFile(mode) != LSSHM_OK)
        {
            m_pFileName = NULL;
            return LSSHM_BADMAPFILE;
        }
    }
    else
    {
        for (i = 0; i < getBaseDirCount(); ++i)
        {
            int len = strlen(s_pDirBase[i]);
            if (s_pDirBase[i][len - 1] == '/')
                --len;
            if (snprintf(buf, sizeof(buf), "%.*s/%s.%s", len, s_pDirBase[i],
                         mapName, LSSHM_SYSSHM_FILE_EXT) >= (int)sizeof(buf))
                continue;
            m_pFileName = buf;
            if (openLockShmFile(mode) == LSSHM_OK)
                break;
        }
        if (i == getBaseDirCount())
        {
            m_pFileName = NULL;
            return LSSHM_BADMAPFILE;
        }
    }

    if ((m_pFileName = strdup(buf)) == NULL)
    {
        m_status = LSSHM_ERROR;
        return m_status;
    }

    size = ((size + s_iPageSize - 1) / s_iPageSize) * s_iPageSize;

    if (fstat(m_iFd, &mystat) < 0)
    {
        setErrMsg(LSSHM_SYSERROR, "Unable to stat [%s], %s.",
                  m_pFileName, strerror(errno));
        return LSSHM_BADMAPFILE;
    }

    if (snprintf(buf, sizeof(buf), "%s/%s.%s",
                 (pBaseDir != NULL) ? pBaseDir : s_pDirBase[i],
                 mapName, LSSHM_SYSLOCK_FILE_EXT) >= (int)sizeof(buf)
        && m_iDirFd == -1)
    {
        setErrMsg(LSSHM_BADPARAM, "SHM lock path too long [%s].", m_pFileName);
        return LSSHM_BADPARAM;
    }

    if (mystat.st_size == 0)
    {
        gettimeofday(&tv, NULL);
        id = tv.tv_sec * 1000000 + tv.tv_usec;
        unlinkFile(buf, LSSHM_SYSLOCK_FILE_EXT);
    }

    int fdLock = openFile(buf, LSSHM_SYSLOCK_FILE_EXT, O_RDWR | O_CREAT);
    if (fdLock == -1)
    {
        //Report the failure: m_status alone may still say OK here.
        setErrMsg(LSSHM_SYSERROR, "Unable to open SHM LockFile [%s], %s.",
                  buf, strerror(errno));
        m_status = LSSHM_BADMAPFILE;
        return m_status;
    }
    if ((m_status = m_locks.init(buf, fdLock, LSSHM_MINLOCK, id)) != LSSHM_OK)
    {
        if (*getErrMsg() == '\0')       // if no error message, set generic one
            setErrMsg(LSSHM_BADMAPFILE, "Unable to set SHM LockFile for [%s].", buf);
        return m_status;
    }
    ::fcntl(fdLock, F_SETFD, FD_CLOEXEC);

    if (mystat.st_size == 0)
    {
        LsShmStatus_t ret = newShmMap(size, id);
        if (ret != LSSHM_OK)
            return ret;
    }
    else
    {
        // Old File
        if (mystat.st_size < s_iShmHdrSize)
        {
            setErrMsg(LSSHM_BADMAPFILE, "Bad SHM file format [%s], size=%lld.",
                      m_pFileName, (uint64_t)mystat.st_size);
            return LSSHM_BADMAPFILE;
        }

        // only map the header size to ensure the file is good.
        LsShmMap * pShmMap = (LsShmMap *)mmap(0, (size_t)s_iShmHdrSize, 
                                              PROT_READ | PROT_WRITE, 
                                              MAP_SHARED, m_iFd, 0);
        if (pShmMap == MAP_FAILED)
        {
            setErrMsg(LSSHM_SYSERROR, "Unable to mmap [%s], size=%lu, %s.",
                    m_pFileName, (unsigned long)size, strerror(errno));
            return LSSHM_SYSERROR;
        }

        if (checkMagic(pShmMap, obj.m_pName) != LSSHM_OK)
        {
            setErrMsg(LSSHM_BADVERSION,
                      "Bad SHM file format [%s], size=%lld, magic=%08X(%08X).",
                      m_pFileName, (uint64_t)mystat.st_size,
                      pShmMap->x_iMagic, m_iMagic);
            return LSSHM_BADVERSION;
        }

        i = pShmMap->x_iMagic;
        
        if (pShmMap->x_id != m_locks.getId())
        {
            setErrMsg(LSSHM_BADVERSION,
                      "SHM file [%s] ID=%lld, LOCK file ID=%lld.",
                      m_pFileName, pShmMap->x_id, m_locks.getId());
            return LSSHM_BADVERSION;
        }
        LsShmXSize_t fileSize = ls_atomic_value(&pShmMap->x_stat.m_iFileSize);
        if (fileSize != mystat.st_size)
        {
            if (fstat(m_iFd, &mystat) < 0)
            {
                setErrMsg(LSSHM_SYSERROR, "Unable to stat [%s], %s.",
                          m_pFileName, strerror(errno));
                return LSSHM_BADMAPFILE;
            }
            SHM_WARN("SHM file [%s] size: %lld, does not match x_stat.m_iFileSize: %ld, correct it",
                     m_pFileName, (long long)mystat.st_size, (long)fileSize);
            if (fileSize != (LsShmXSize_t)mystat.st_size)
                ls_atomic_set(&pShmMap->x_stat.m_iFileSize, mystat.st_size);
            fileSize = mystat.st_size;
        }
        
        // expand the file if needed... won't shrink
        if (size > fileSize)
        {
            if (expandFile((LsShmOffset_t)fileSize,
                           (LsShmXSize_t)(size - fileSize)) != LSSHM_OK)
                return LSSHM_ERROR;
            fstat(m_iFd, &mystat);
            ls_atomic_set(&pShmMap->x_stat.m_iFileSize, mystat.st_size);
        }
        else
            size = mystat.st_size;
        munmap(pShmMap, (size_t)s_iShmHdrSize);

        if (mapAddrMap(size) != LSSHM_OK)
            return LSSHM_ERROR;

        if (x_pShmMap->x_iLockOffset == 0)
            x_pShmMap->x_iLockOffset = allocLock();
        if (x_pShmMap->x_iLockOffset != 36)
        {
            SHM_WARN("SHM file [%s] bad lock offset: %lld, it should be always 36, correct it",
                     m_pFileName, (long long)x_pShmMap->x_iLockOffset);
            x_pShmMap->x_iLockOffset = 36;
        }
        
        m_pShmLock = offset2pLock(x_pShmMap->x_iLockOffset);
    }

    if (getGlobalPool() == NULL)
        return LSSHM_BADVERSION;
    m_status = LSSHM_READY;
    m_iRef = 1;
    getBase()->insert(m_pRegKey ? m_pRegKey : m_pFileName, this);

    return LSSHM_OK;
}


// will not shrink at the current moment
LsShmStatus_t LsShm::expand(LsShmXSize_t incrSize)
{
    LsShmXSize_t xsize = getMapFileSize();
    struct stat st;
    if (expandFile((LsShmOffset_t)xsize, incrSize) != LSSHM_OK)
        return LSSHM_ERROR;

    //unmap();
    xsize += incrSize;
    fstat(m_iFd, &st);
    if (st.st_size != xsize)
    {
        SHM_WARN("LsShm::expand() [%s], after exapnd, expected size: %d, actual size: %lld",
                    m_pFileName, xsize, st.st_size);
        xsize = st.st_size;
    }
    ls_atomic_set(&x_pShmMap->x_stat.m_iFileSize, xsize);
    
    if (mapAddrMap(xsize) != LSSHM_OK)
    {
        return LSSHM_ERROR;
    }

    return LSSHM_OK;
}


LsShmStatus_t LsShm::mapAddrMap(LsShmXSize_t size)
{
    if (m_addrMap.remap(m_iFd, m_iMaxSizeO, size, s_iPageSize) == LS_FAIL)
    {
        setErrMsg(LSSHM_SYSERROR, "Unable to mmap [%s], old map size = %lu, size=%lu, %s.",
                  m_pFileName, (unsigned long)m_iMaxSizeO, (unsigned long)size, strerror(errno));
        return LSSHM_SYSERROR;
        
    }
    if (m_iMaxSizeO == 0)
    {
        x_pShmMap = (LsShmMap *)m_addrMap.offset2ptr(0);
        x_pStats = &x_pShmMap->x_stat;
        MEMCHK_POISON(&(x_pShmMap->x_iMagic), 8);
    }
    m_iMaxSizeO = size;
    return LSSHM_OK;
}


LsShmStatus_t LsShm::remap()
{
#ifdef DEBUG_RUN
    SHM_NOTICE("LsShm::remap %6d %X %X %X",
               getpid(), x_pShmMap, x_pShmMap->x_stat.m_iFileSize, m_iMaxSizeO);
#endif
    struct stat mystat;
    if (fstat(m_iFd, &mystat) < 0)
        return LSSHM_BADMAPFILE;

    LsShmXSize_t xsize = getMapFileSize();
    if (mystat.st_size != xsize)
    {
        setErrMsg(LSSHM_SYSERROR, "%s: real file size: %lu, SHM stats file size: %lu.",
                  m_pFileName, (unsigned long)mystat.st_size, 
                  (unsigned long)xsize);
        if ( xsize - mystat.st_size > 100 * 1024 * 1024)
        {
#ifndef NDEBUG
            LsShmMap mapCopy = *x_pShmMap;
#endif
            deleteFile();
            if (s_fatalErrorCb)
                (*s_fatalErrorCb)();
            
            assert(mapCopy.x_stat.m_iFileSize > 0 && !"bad file size.");
        }
        xsize = mystat.st_size;
        ls_atomic_set(&x_pStats->m_iFileSize, xsize);
    }
    //unmap();
    return mapAddrMap(xsize);
}


void LsShm::unmap()
{
    if (x_pShmMap != NULL)
    {
        m_addrMap.unmap();
        x_pShmMap = NULL;
        x_pStats = NULL;
        m_iMaxSizeO = 0;
    }
}


LsShmOffset_t LsShm::allocPage(LsShmSize_t pagesize)
{
    LsShmOffset_t offset;
    LsShmSize_t availSize;

    //
    //  MUTEX SHOULD BE HERE for multi process/thread environment
    // Only use lock when m_status is Ready.
    if (m_status == LSSHM_READY)
        if (lock() > 0)
            return 0; // no lock acquired...

    LsShmXSize_t needSize = 0;
    LsShmXSize_t targetSize = 0;
    // Allocate from heap space
    LsShmXSize_t used_size = getUsedSize();
    availSize = avail();
    LsShmSize_t availAddrSize = m_addrMap.getAvailAddrSpace(
        used_size, pagesize);
    if (pagesize > availSize || pagesize > availAddrSize)
    {
        // min 16 unit at a time

        LS_DBG("[SHM] [PID:%d] To alloc page: %d bytes at offset: %ld, availAddr: %d\n",
                getpid(), pagesize, (long)used_size, availAddrSize);
        if (pagesize > availAddrSize)
            needSize = availAddrSize;
        if (pagesize + needSize > availSize)
            needSize += (pagesize + needSize - availSize);

        if (needSize > 0)
        {
            LsShmXSize_t xsize = getMapFileSize();
            targetSize = xsize + needSize;
            targetSize = (targetSize + (16 * LSSHM_SHM_UNITSIZE - 1)) &
                            ~(16 * LSSHM_SHM_UNITSIZE - 1);

            if (expand(targetSize - xsize) != LSSHM_OK)
            {
                offset = 0;
                goto out;
            }
        }
        used_size = getUsedSize();
        availAddrSize = m_addrMap.getAvailAddrSpace(used_size, pagesize);
        if (pagesize > availAddrSize)
        {
            m_pGPool->addLeftOverPages(used_size, availAddrSize);
            used(availAddrSize);
        }
    }
    offset = x_pShmMap->x_stat.m_iUsedSize;
    assert(offset + pagesize <= m_iMaxSizeO);
    used(pagesize);
out:
    if (m_status == LSSHM_READY)
        unlock();
    return offset;
}


int LsShm::recoverOrphanShm()
{
    if ((getGlobalPool() == NULL) || (m_pGHash == NULL))
        return 0;

    LsShmHashAutoLock lock(m_pGHash);
    LsShmSize_t size = m_pGHash->size();
    m_pGHash->for_each2(m_pGHash->begin(), m_pGHash->end(), chkReg, this);
    size -= m_pGHash->size();
    return (int)size;
}


int LsShm::chkReg(LsShmHIterOff iterOff, void *pUData)
{
    LsShmReg *pReg =
        (LsShmReg *)((LsShm *)pUData)->m_pGHash->offset2iteratorData(iterOff);
    if (pReg->x_iFlag & LSSHM_REGFLAG_PID)
    {
        LsShmPoolMem *pPool =
            (LsShmPoolMem *)((LsShm *)pUData)->offset2ptr(pReg->x_iValue);
        LsShmPool *pGPool = ((LsShm *)pUData)->m_pGPool;
        if (pGPool->mergeDeadPool(pPool))
            ((LsShm *)pUData)->m_pGHash->eraseIterator(iterOff);
    }
    return 0;
}


LsShmPool *LsShm::getGlobalPool()
{
    if ((m_pGPool != NULL) && (m_pGPool->getMagic() == LSSHM_POOL_MAGIC))
        return m_pGPool;

    const char *name = LSSHM_SYSPOOL;
    m_pGPool = new LsShmPool();
    if (m_pGPool != NULL)
    {
        if (m_pGPool->init(this, name, NULL) == LS_OK
            && m_pGPool->getRef() != 0)
            return m_pGPool;

        delete m_pGPool;
        m_pGPool = NULL;
    }
    if (*getErrMsg() == '\0')       // if no error message, set generic one
    {
        setErrMsg(LSSHM_ERROR, "Unable to get Global Pool, MapFile [%s].",
                  m_pFileName);
    }
    return NULL;
}


LsShmPool *LsShm::getNamedPool(const char *name)
{
    LsShmPool *pObj;
    GHash::iterator iter;

    if (name == NULL)
        return getGlobalPool();

#ifdef DEBUG_RUN
    SHM_NOTICE("LsShm::getNamedPool find %s <%p>",
               name, &getObjBase());
#endif
    iter = getObjBase().find(name);
    if (iter != NULL)
    {
#ifdef DEBUG_RUN
        SHM_NOTICE("LsShm::getNamedPool %s <%p> return %p ",
                   name, &getObjBase(), iter);
#endif
        pObj = (LsShmPool *)(ls_shmpool_t *)iter->second();
        if (pObj->getMagic() != LSSHM_POOL_MAGIC)
            return NULL;
        pObj->upRef();
        return pObj;
    }
    LsShmPool *gpool;
    if ((gpool = getGlobalPool()) == NULL)
        return NULL;
    pObj = new LsShmPool();
    if (pObj != NULL)
    {
        if (pObj->init(this, name, gpool) == LS_OK
            && pObj->getRef() != 0)
            return pObj;
        delete pObj;
    }
    if (*getErrMsg() == '\0')       // if no error message, set generic one
    {
        setErrMsg(LSSHM_ERROR, "Unable to get SHM Pool [%s], MapFile [%s].",
                  name, m_pFileName);
    }
    return NULL;
}


LsShmHash *LsShm::getGlobalHash(int initSize)
{
    if (m_pGHash)
        return m_pGHash;
    LsShmPool *gpool = getGlobalPool();
    if (gpool == NULL)
        return NULL;

    // Called from getNamedHash(), which already holds this lock: the guard
    // takes nothing then, where this used to clear m_iAutoLock and use the
    // cleared flag as the "the caller has it" marker.
    LsShmPoolLock lock(gpool, true);

    if (!x_pShmMap->x_globalHashOff)
    {
        x_pShmMap->x_globalHashOff = gpool->allocateNewHash(initSize, 1,
                                                            LSSHM_FLAG_NONE);
        if (!x_pShmMap->x_globalHashOff)
            m_pGHash = NULL;
    }
    if ((!m_pGHash) && x_pShmMap->x_globalHashOff)
        m_pGHash = gpool->newHashByOffset(x_pShmMap->x_globalHashOff, "_G",
                                          LsShmHash::hashXXH32, memcmp,
                                          LSSHM_FLAG_NONE);

    return m_pGHash;
}


#define LSSHM_REG_DEFAULT_SIZE 10

LsShmOffset_t LsShm::findRegOff(const char *name)
{
    if ((name == NULL) || (*name == '\0'))
        return 0;

    LsShmHash * pGlobal = getGlobalHash(LSSHM_REG_DEFAULT_SIZE);
    if (!pGlobal)
        return 0;
    int valLen;
    LsShmOffset_t offset = pGlobal->find(name, strlen(name), &valLen);
    if (offset == 0 || valLen != sizeof(LsShmReg))
        return 0;
    return offset;
}


LsShmReg *LsShm::findReg(const char *name)
{
    LsShmOffset_t offset = findRegOff(name);
    if (offset == 0 )
        return NULL;
    return (LsShmReg *)offset2ptr(offset);
}


//
// @brief - addReg add the given name into Registry.
// @brief   return the offset of the registry
//
LsShmOffset_t LsShm::addRegOff(const char *name)
{
    if ((name == NULL) || (*name == '\0'))
        return 0;

    LsShmHash * pGlobal = getGlobalHash(LSSHM_REG_DEFAULT_SIZE);
    if (!pGlobal)
        return 0;
    int valLen = sizeof(LsShmReg);
    int flag = LSSHM_VAL_INIT;
    return pGlobal->get(name, strlen(name), &valLen, &flag);
}


//
// @brief - addReg add the given name into Registry.
// @brief   return the ptr of the registry
//
LsShmReg *LsShm::addReg(const char *name)
{
    LsShmOffset_t offset = addRegOff( name );
    if (offset != 0)
        return (LsShmReg *)offset2ptr(offset);
    return NULL;
}


//
// @brief - delReg delete the given name from Registry.
//
void LsShm::delReg(const char *name)
{
    LsShmHash * pGlobal;
    if ((name != NULL) && (*name != '\0')
        && ((pGlobal = getGlobalHash(LSSHM_REG_DEFAULT_SIZE)) != NULL))
    {
        pGlobal->remove(name, strlen(name));
    }
    return;
}
