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
#ifndef CACHESTORE_H
#define CACHESTORE_H


#include <lsdef.h>
#include <util/hashstringmap.h>
#include <util/gpointerlist.h>
#include <util/autostr.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "cachemanager.h"

#define MAX_STALE_AGE 600

class CacheEntry;
class CacheHash;
struct CacheKey;
class CacheManager;

class CacheStore : public HashStringMap<CacheEntry *>
{
public:
    CacheStore();

    virtual ~CacheStore();

    int reset();

    int initManager(int dirfd = -1, uid_t owner = 0);

    virtual int clearStrage() = 0;

    virtual CacheEntry *getCacheEntry(CacheHash &hash,
                                      CacheKey *pKey, bool is_private,
                                      int maxStale,
                                      int32_t lastCacheFlush) = 0;

    virtual CacheEntry *createCacheEntry(const CacheHash &hash,
                                         CacheKey *pKey,
                                         bool is_private) = 0;

//    virtual CacheEntry * getCacheEntry( const char * pKey, int keyLen ) = 0;

//    virtual CacheEntry * getWriteEntry( const char * pKey, int keyLen,
//                        const char * pHash ) = 0;

    virtual int saveEntry(CacheEntry *pEntry) = 0;

    virtual void cancelEntry(CacheEntry *pEntry, int remove) = 0;

    //virtual int dirty( const char * pKey, int keyLen ) = 0;
    virtual int publish(CacheEntry *pEntry) = 0;

    //virtual int isDirty( CacheEntry * pEntry, long tmCur ) = 0;


    virtual void removePermEntry(CacheEntry *pEntry) = 0;

    virtual int stale(CacheEntry *pEntry);

    virtual int dispose(CacheStore::iterator iter, int isRemovePermEntry);

    int     purge(CacheEntry  *pEntry);
    int     refresh(CacheEntry  *pEntry);

    void houseKeeping();

    void setStorageRoot(const char *pRoot);
    const AutoStr2 &getRoot() const
    {
        return m_sRoot;
    }

    // Takes ownership of fd, the opened storage root. The file operations
    // below work relative to it and fail with EBADF without it.
    void setRootFd(int fd);

    // File operations on a full path built from the storage root, such as
    // one from getCacheDirPath(), done one directory at a time below the
    // root fd. A link found in place of a store directory is removed (and
    // the directory made again when creating). A link at the last name is
    // not followed: statFile() and openFile() remove it, and openFile()
    // then creates the file when asked to.
    int statFile(const char *pPath, struct stat *pSt);
    int openFile(const char *pPath, int flags, mode_t mode = 0);
    int unlinkFile(const char *pPath);
    int makeDir(const char *pPath, mode_t mode);
    int removeDir(const char *pPath);
    int renameFile(const char *pFrom, const char *pTo);


    int addToHash(CacheEntry *pEntry);
    void addToDirtyList(CacheEntry *pEntry, const char *reason);

    CacheManager *getManager()   {   return m_pManager;    }


    const AutoStr2 *getName() const {   return &m_sName;     }

//     void setMaxObjSize(long objSize)
//     {
//         m_iMaxObjSize = objSize;
//     }
//     long getMaxObjSize()
//     {
//         return m_iMaxObjSize;
//     }

    int getCacheDirPath(char *pBuf, int len,
        const unsigned char *pHashKey, int isPrivate);
    void debug_dump(CacheEntry *pEntry, const char *msg);

    int cleanByTracking(int public_max, int private_max);
    int getLastError() const    {   return m_lastError; }
    void setLastError(int err)  {   m_lastError = err;  }

    static int cleanByTrackingCb(void *, void *);

    virtual void removeEntryByHash(const unsigned char * pKey, int keyLen) = 0;

protected:
    const char *relPath(const char *pPath) const;

    virtual int renameDiskEntry(CacheEntry *pEntry, char *pFrom, size_t maxFrom,
                                const char *pFromSuffix, const char *pToSuffix, int validate) = 0;

private:
    int m_iTotalEntries;
    int m_iTotalHit;
    int m_iTotalMiss;
    int m_lastError;

    TPointerList< CacheEntry >       m_dirtyList;
    CacheManager                    *m_pManager;
    int                              m_iRootFd;


    AutoStr2  m_sRoot;
    AutoStr2  m_sName;
};

#endif
