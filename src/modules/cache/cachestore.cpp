/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2018  LiteSpeed Technologies, Inc.                 *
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
#include <ls.h>

#include "cachestore.h"
#include "cachehash.h"
#include "cacheentry.h"
#include <log4cxx/logger.h>
#include <util/datetime.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "shmcachemanager.h"


CacheStore::CacheStore()
    : HashStringMap<CacheEntry * >(29,
                                   CacheHash::to_ghash_key,
                                   CacheHash::compare)
    , m_iTotalEntries(0)
    , m_iTotalHit(0)
    , m_iTotalMiss(0)
    , m_lastError(0)
    , m_pManager(NULL)
    , m_iRootFd(-1)
{
}


CacheStore::~CacheStore()
{
    release_objects();
    m_dirtyList.release_objects();
    if (m_pManager)
        delete m_pManager;
    if (m_iRootFd != -1)
        close(m_iRootFd);
}


void CacheStore::setStorageRoot(const char *pRoot)
{
    if ((m_sRoot.c_str() != NULL)
        && (strcmp(pRoot, m_sRoot.c_str()) == 0))
        return;
    m_sRoot.setStr(pRoot);

}

void CacheStore::setRootFd(int fd)
{
    if (m_iRootFd != -1)
        close(m_iRootFd);
    m_iRootFd = fd;
}


const char *CacheStore::relPath(const char *pPath) const
{
    if (m_iRootFd == -1)
    {
        errno = EBADF;
        return NULL;
    }
    int len = m_sRoot.len();
    if (!m_sRoot.c_str() || strncmp(pPath, m_sRoot.c_str(), len) != 0)
    {
        errno = EINVAL;
        return NULL;
    }
    return pPath[len] ? pPath + len : ".";
}


#define STORE_DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

//Opens a directory of the store tree. Only the server writes this tree, so
//a link found where a directory belongs is removed, and with create a
//missing directory is made.
static int openStoreDir(int dirfd, const char *pName, int create)
{
    int fd = openat(dirfd, pName, STORE_DIR_FLAGS);
    if (fd != -1 || (errno != ENOENT && errno != ELOOP && errno != ENOTDIR))
        return fd;
    if (errno != ENOENT)
    {
        struct stat st;
        if (fstatat(dirfd, pName, &st, AT_SYMLINK_NOFOLLOW) != 0
            || !S_ISLNK(st.st_mode))
        {
            errno = ENOTDIR;
            return -1;
        }
        if (unlinkat(dirfd, pName, 0) != 0)
            return -1;
    }
    if (!create)
    {
        errno = ENOENT;
        return -1;
    }
    if (mkdirat(dirfd, pName, 0770) != 0 && errno != EEXIST)
        return -1;
    return openat(dirfd, pName, STORE_DIR_FLAGS);
}


//The directory holding the last component of a path relative to the store
//root, opened one component at a time.
class StoreEntryDir
{
public:
    StoreEntryDir(int rootFd, const char *pRel, int create)
        : m_iRootFd(rootFd)
        , m_fd(-1)
        , m_pName(NULL)
    {
        size_t len = strlen(pRel);
        if (len >= sizeof(m_achPath))
        {
            errno = ENAMETOOLONG;
            return;
        }
        memcpy(m_achPath, pRel, len + 1);
        char *pLast = strrchr(m_achPath, '/');
        if (!pLast)
        {
            m_pName = m_achPath;
            m_fd = rootFd;
            return;
        }
        *pLast = 0;
        int fd = rootFd;
        char *p = m_achPath;
        while (p < pLast)
        {
            char *pEnd = p;
            while (pEnd < pLast && *pEnd != '/')
                ++pEnd;
            *pEnd = 0;
            int next = (pEnd > p) ? openStoreDir(fd, p, create) : fd;
            if (next != fd && fd != rootFd)
                close(fd);
            if (next == -1)
                return;
            fd = next;
            p = pEnd + 1;
        }
        m_pName = pLast + 1;
        m_fd = fd;
    }
    ~StoreEntryDir()
    {
        if (m_fd != -1 && m_fd != m_iRootFd)
            close(m_fd);
    }
    int fd() const              {   return m_fd;    }
    const char *name() const    {   return m_pName; }

private:
    int         m_iRootFd;
    int         m_fd;
    const char *m_pName;
    char        m_achPath[4096];

    LS_NO_COPY_ASSIGN(StoreEntryDir);
};


//Removes a link at pName in dirfd. Returns 1 if one was removed.
static int removeLink(int dirfd, const char *pName)
{
    struct stat st;
    return fstatat(dirfd, pName, &st, AT_SYMLINK_NOFOLLOW) == 0
           && S_ISLNK(st.st_mode) && unlinkat(dirfd, pName, 0) == 0;
}


int CacheStore::statFile(const char *pPath, struct stat *pSt)
{
    const char *pRel = relPath(pPath);
    if (!pRel)
        return -1;
    StoreEntryDir dir(m_iRootFd, pRel, 0);
    if (dir.fd() == -1)
        return -1;
    if (fstatat(dir.fd(), dir.name(), pSt, AT_SYMLINK_NOFOLLOW) == -1)
        return -1;
    if (S_ISLNK(pSt->st_mode))
    {
        unlinkat(dir.fd(), dir.name(), 0);
        errno = ENOENT;
        return -1;
    }
    return 0;
}


int CacheStore::openFile(const char *pPath, int flags, mode_t mode)
{
    flags |= O_NOFOLLOW | O_CLOEXEC;
    const char *pRel = relPath(pPath);
    if (!pRel)
        return -1;
    StoreEntryDir dir(m_iRootFd, pRel, flags & O_CREAT);
    if (dir.fd() == -1)
        return -1;
    int fd = openat(dir.fd(), dir.name(), flags, mode);
    if (fd == -1 && (errno == ELOOP || errno == EEXIST)
        && removeLink(dir.fd(), dir.name()))
    {
        if (!(flags & O_CREAT))
        {
            errno = ENOENT;
            return -1;
        }
        fd = openat(dir.fd(), dir.name(), flags, mode);
    }
    return fd;
}


int CacheStore::unlinkFile(const char *pPath)
{
    const char *pRel = relPath(pPath);
    if (!pRel)
        return -1;
    StoreEntryDir dir(m_iRootFd, pRel, 0);
    return dir.fd() == -1 ? -1 : unlinkat(dir.fd(), dir.name(), 0);
}


int CacheStore::makeDir(const char *pPath, mode_t mode)
{
    const char *pRel = relPath(pPath);
    if (!pRel)
        return -1;
    StoreEntryDir dir(m_iRootFd, pRel, 1);
    return dir.fd() == -1 ? -1 : mkdirat(dir.fd(), dir.name(), mode);
}


int CacheStore::removeDir(const char *pPath)
{
    const char *pRel = relPath(pPath);
    if (!pRel)
        return -1;
    StoreEntryDir dir(m_iRootFd, pRel, 0);
    return dir.fd() == -1 ? -1 : unlinkat(dir.fd(), dir.name(), AT_REMOVEDIR);
}


int CacheStore::renameFile(const char *pFrom, const char *pTo)
{
    const char *pRelFrom = relPath(pFrom);
    const char *pRelTo = relPath(pTo);
    if (!pRelFrom || !pRelTo)
        return -1;
    StoreEntryDir from(m_iRootFd, pRelFrom, 0);
    StoreEntryDir to(m_iRootFd, pRelTo, 0);
    if (from.fd() == -1 || to.fd() == -1)
        return -1;
    return renameat(from.fd(), from.name(), to.fd(), to.name());
}


int CacheStore::addToHash(CacheEntry *pEntry)
{
    assert(pEntry->isDirty() == 0);
#ifndef NDEBUG
    iterator iter =
#endif
                    insert((char *)pEntry->getHashKey().getKey(), pEntry);
    assert(iter != end());
    return 0;
}


void CacheStore::addToDirtyList(CacheEntry *pEntry, const char *reason)
{
    if (pEntry->isDirty())
    {
        LS_DBG("[CACHE] addTodirtyList(): %p [%s], %s, ref: %d, flag: %hx, "
               "already in dirty list, no need to add.",
               pEntry, pEntry->getHashKey().to_str(NULL), reason, pEntry->getRef(),
               pEntry->getHeader().m_flag);
        return;
    }
    LS_DBG("[CACHE] addTodirtyList(): %p [%s], %s, ref: %d, flag: %hx",
           pEntry, pEntry->getHashKey().to_str(NULL), reason, pEntry->getRef(),
           pEntry->getHeader().m_flag);

    pEntry->setDirty();
    pEntry->incRef();
    m_dirtyList.push_back(pEntry);
}


int CacheStore::initManager(int dirfd, uid_t owner)
{
    if (!m_sRoot.c_str())
        return LS_FAIL;
    if (m_pManager)
        return LS_OK;
    m_pManager = new ShmCacheManager();
    if (m_pManager->init(m_sRoot.c_str(), dirfd, owner) == -1)
    {
        delete m_pManager;
        m_pManager = NULL;
        return LS_FAIL;
    }
    return LS_OK;
}




int CacheStore::stale(CacheEntry *pEntry)
{
    pEntry->setStale(1);
    if (renameDiskEntry(pEntry, NULL, 0, NULL, ".S", 1) == -1)
    {
        iterator iter = find(pEntry->getHashKey().getKey());
        if (iter != end())
            dispose(iter, 0);
    }
    return 0;
}


int CacheStore::dispose(CacheStore::iterator iter, int isRemovePermEntry)
{
    CacheEntry *pEntry = iter.second();
    erase(iter);
    if (isRemovePermEntry)
        removePermEntry(pEntry);
    if (pEntry->getRef() <= 0 && pEntry->isNoWaiting())
        delete pEntry;
    else
        addToDirtyList(pEntry, "dispose");
    return 0;
}

int CacheStore::purge(CacheEntry  *pEntry)
{
    iterator iter = find(pEntry->getHashKey().getKey());
    if (iter != end())
    {
        dispose(iter, 1);
        return 1;
    }
    return 0;
}

int CacheStore::refresh(CacheEntry  *pEntry)
{
    return stale(pEntry);
    /*
    iterator iter = find( pEntry->getHashKey().getKey() );
    if ( iter != end() )
    {
        iter.second()->setStale( 1 );
        return 1;
    }
    return 0;
    */
}


void CacheStore::houseKeeping()
{
    CacheEntry *pEntry;
    iterator iterEnd = end();
    iterator iterNext;
    for (iterator iter = begin(); iter != iterEnd; iter = iterNext)
    {
        pEntry = (CacheEntry *)iter.second();
        iterNext = GHash::next(iter);
        if (pEntry->getRef() == 0 && !pEntry->isUnderConstruct() && !pEntry->isBuilding())
        {
            if (DateTime::s_curTime > pEntry->getExpireTime() + pEntry->getMaxStale())
            {
                dispose(iter, 1);
                continue;
            }
            else
            {
                int idle = DateTime::s_curTime - pEntry->getLastAccess();
                if (idle > 120)
                {
                    erase(iter);
                    delete pEntry;
                    continue;
                }
                if (idle > 10)
                    pEntry->releaseTmpResource();
            }
        }
        //else if (DateTime::s_curTime - pEntry->getLastAccess() > 300 )
        //{
        //    LS_INFO( "Idle Cache, fd: %d, ref: %d, force release.",
        //                pEntry->getFdStore(), pEntry->getRef() ));
        //    erase( iter );
        //    delete pEntry;
        //}
    }
    for (TPointerList< CacheEntry >::iterator it = m_dirtyList.begin();
         it != m_dirtyList.end();)
    {
        if ((*it)->getRef() == 0 && (*it)->isNoWaiting())
        {
            delete *it;
            it = m_dirtyList.erase(it);
        }
        //else if (DateTime::s_curTime - (*it)->getLastAccess() > 300 )
        //{
        //    LS_INFO( "Unreleased Cache in dirty list, fd: %d, ref: %d, force release.",
        //                (*it)->getFdStore(), (*it)->getRef() ));
        //    delete *it;
        //    it = m_dirtyList.erase( it );
        //}
        else
            ++it;
    }
}

int CacheStore::getCacheDirPath(char *pBuf, int len,
        const unsigned char *pHashKey, int isPrivate)
{
    return snprintf(pBuf, len, "%s%s%x/%x/%x/", getRoot().c_str(),
                    isPrivate ? "priv/" : "",
                    (pHashKey[0]) >> 4, pHashKey[0] & 0xf, (pHashKey[1]) >> 4);
}


void CacheStore::debug_dump(CacheEntry *pEntry, const char *msg)
{
    g_api->log(NULL, LSI_LOG_DEBUG, "[CACHE] %s: %p [%s], ref: %d, flag: 0x%02x, expire: %ld, stale: %d, cur_time: %ld\n",
           msg, pEntry, pEntry->getHashKey().to_str(NULL), pEntry->getRef(),
           pEntry->getHeader().m_flag, pEntry->getExpireTime(),
           pEntry->getMaxStale(), DateTime::s_curTime);
}

#include <shm/lsshmhash.h>
int CacheStore::cleanByTrackingCb(void * pIter, void *pParam)
{
    LsShmHash::iterator iter = (LsShmHash::iterator)pIter;
    shm_objtrack_t *pData = (shm_objtrack_t *)iter->getVal();

    if (pData->x_tmExpire < DateTime::s_curTime)
    {
        CacheStore *pThis = (CacheStore *)pParam;
        pThis->getManager()->updateStatsExpireByTracking(pData);
        pThis->removeEntryByHash(iter->getKey(), pData->x_flag & CM_TRACK_PRIVATE);
        return 1;
    }
    return 0;
}


int CacheStore::cleanByTracking(int public_max, int private_max)
{
    if (getManager())
    {
        getManager()->trimExpiredByTracking(0, public_max, CacheStore::cleanByTrackingCb, this);
        getManager()->trimExpiredByTracking(1, private_max, CacheStore::cleanByTrackingCb, this);
    }
    return 0;
}

