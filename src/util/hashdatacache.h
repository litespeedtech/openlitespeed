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
#ifndef HASHDATACACHE_H
#define HASHDATACACHE_H



#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <util/hashstringmap.h>

class KeyData;

class HashDataCache : public HashStringMap< KeyData *>
{
    int     m_iCacheExpire;
    int     m_iMaxCacheSize;
    time_t  m_tmLastPurge;

    HashDataCache(const HashDataCache &);
    HashDataCache &operator=(const HashDataCache &);
public:
    HashDataCache(int expire, int cacheSize)
        : m_iCacheExpire(expire)
        , m_iMaxCacheSize(cacheSize)
        , m_tmLastPurge(0)
    {}

    HashDataCache()
        : m_iCacheExpire(10)
        , m_iMaxCacheSize(1024)
        , m_tmLastPurge(0)
    {}
    ~HashDataCache();
    void setExpire(int expire)    {   m_iCacheExpire = expire;     }
    int  getExpire() const          {   return m_iCacheExpire;       }
    void setMaxSize(int size)     {   m_iMaxCacheSize = size;      }
    int  getMaxSize() const         {   return m_iMaxCacheSize;      }
    void setLastPurge(time_t t)   {   m_tmLastPurge = t;           }
    time_t getLastPurge() const     {   return m_tmLastPurge;        }

    const KeyData *getData(const char *pKey);
};

class DataStore
{
    char   *m_pDataStoreUri;
    // Bumped whenever the store is seen to change; data read from the store
    // is current only while its generation matches.
    int     m_iGeneration;

protected:
    void newGeneration()                  {   ++m_iGeneration;          }

public:
    DataStore()
        : m_pDataStoreUri(NULL)
        , m_iGeneration(0)
    {}
    virtual ~DataStore();
    void setDataStoreURI(const char *pURI);
    const char *getDataStoreURI() const   {   return m_pDataStoreUri;  }
    int getGeneration() const             {   return m_iGeneration;    }

    virtual KeyData *getDataFromStore(const char *pKey, int len) = 0;
    // Returns non-zero if the store changed since generation gen.
    virtual int       isStoreChanged(int gen) = 0;
    virtual KeyData *newEmptyData(const char *pKey, int len) = 0;
    virtual KeyData *getNext()     {   return NULL;    }
};

class FileStore : public DataStore
{
    struct stat   m_st;
    int           m_iHaveStat;
    time_t        m_lastCheckTime;

    FILE         *m_pFile;

    void updateIdentity(const struct stat *pSt);

protected:
    KeyData *getDataFromStore(const char *pKey, int keyLen);
    virtual KeyData *parseLine(char *pLine, char *pLineEnd) = 0;
    virtual KeyData *parseLine(const char *pKey, int keyLen,
                               char *pLine, char *pLineEnd) = 0;

public:
    FileStore()
        : m_iHaveStat(0)
        , m_lastCheckTime(0)
        , m_pFile(NULL)
    {}
    virtual ~FileStore() {}
    virtual int isStoreChanged(int gen);
    virtual KeyData *getNext();
    int open();
    void close();
};

#endif
