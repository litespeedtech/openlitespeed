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
#include "hashdatacache.h"

#include <lsr/ls_fileio.h>
#include <util/datetime.h>
#include <util/ni_fio.h>
#include <util/keydata.h>
#include <util/pool.h>

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>


HashDataCache::~HashDataCache()
{
}


const KeyData *HashDataCache::getData(const char *pKey)
{
    const_iterator iter;
    iter = find(pKey);
    if (iter != end())
        return iter.second();
    return NULL;
}


DataStore::~DataStore()
{
    if (m_pDataStoreUri)
        Pool::deallocate2(m_pDataStoreUri);
}


void DataStore::setDataStoreURI(const char *pURI)
{
    if (m_pDataStoreUri)
        Pool::deallocate2(m_pDataStoreUri);
    m_pDataStoreUri = Pool::dupstr(pURI);
}


#if defined(__APPLE__)
#define ST_MTIME_NSEC(st)   ((st)->st_mtimespec.tv_nsec)
#define ST_CTIME_NSEC(st)   ((st)->st_ctimespec.tv_nsec)
#else
#define ST_MTIME_NSEC(st)   ((st)->st_mtim.tv_nsec)
#define ST_CTIME_NSEC(st)   ((st)->st_ctim.tv_nsec)
#endif


/*
 * Tells one version of the file from another: a replacing rename changes
 * the inode, ctime catches an mtime restored by touch or cp -p, and
 * sub-second times catch rewrites within the same second.
 */
static int isSameFile(const struct stat *p1, const struct stat *p2)
{
    return p1->st_ino == p2->st_ino && p1->st_dev == p2->st_dev
           && p1->st_size == p2->st_size
           && p1->st_mtime == p2->st_mtime
           && ST_MTIME_NSEC(p1) == ST_MTIME_NSEC(p2)
           && p1->st_ctime == p2->st_ctime
           && ST_CTIME_NSEC(p1) == ST_CTIME_NSEC(p2);
}


/*
 * Records what stat() saw, NULL if the file could not be stat()ed. Any
 * difference from the last observation, including the file going missing
 * or coming back, starts a new generation.
 */
void FileStore::updateIdentity(const struct stat *pSt)
{
    if (pSt)
    {
        if (m_iHaveStat && isSameFile(&m_st, pSt))
            return;
        m_st = *pSt;
        m_iHaveStat = 1;
    }
    else
    {
        if (!m_iHaveStat)
            return;
        m_iHaveStat = 0;
    }
    newGeneration();
}


int FileStore::isStoreChanged(int gen)
{
    // stat() at most once per second of server time.
    if (DateTime::s_curTime != m_lastCheckTime)
    {
        struct stat st;
        m_lastCheckTime = DateTime::s_curTime;
        updateIdentity(ls_fio_stat(getDataStoreURI(), &st) == 0 ? &st : NULL);
    }
    return gen != getGeneration();
}


int FileStore::open()
{
    if (m_pFile == NULL)
    {
        // The identity is taken before reading, so the data read is never
        // older than the generation it is tagged with.
        struct stat st;
        if (ls_fio_stat(getDataStoreURI(), &st) == -1)
        {
            int err = errno;
            updateIdentity(NULL);
            return err;
        }
        updateIdentity(&st);
        if (S_ISDIR(st.st_mode) || S_ISFIFO(st.st_mode))
        {
            updateIdentity(NULL);
            return EINVAL;
        }
        m_pFile = nio_fopen_for_read(getDataStoreURI());
        if (m_pFile == NULL)
        {
            int err = errno;
            // A failed open must not leave negative cache entries tied to
            // this identity forever. The next stat/open will revalidate it.
            updateIdentity(NULL);
            return err;
        }
    }
    return 0;
}


void FileStore::close()
{
    if (m_pFile)
    {
        fclose(m_pFile);
        m_pFile = NULL;
    }
}


#define TEMP_BUF_LEN 4096


KeyData *FileStore::getNext()
{
    char pBuf[TEMP_BUF_LEN + 1];
    if (!m_pFile)
        return NULL;
    while (fgets(pBuf, TEMP_BUF_LEN, m_pFile))
    {
        KeyData *pData = parseLine(pBuf, &pBuf[strlen(pBuf)]);
        if (pData)
            return pData;
    }
    return NULL;
}


KeyData *FileStore::getDataFromStore(const char *pKey, int keyLen)
{

    char *pPos;
    char pBuf[TEMP_BUF_LEN + 1];
    KeyData *pData = NULL;
    if (open())
        return NULL;
    fseeko(m_pFile, 0, SEEK_SET);
    while (fgets(pBuf, TEMP_BUF_LEN, m_pFile))
    {
        if (strncmp(pBuf, pKey, keyLen) != 0)
            continue;
        char ch;
        pPos = pBuf + keyLen;
        while (((ch = *pPos) == ' ') || (ch == '\t'))
            ++pPos;
        if (*pPos++ == ':')
        {
            char *pLineEnd = strlen(pPos) + pPos;
            while (((ch = pLineEnd[-1]) == '\n') || (ch == '\r'))
                * (--pLineEnd) = 0;
            pData = parseLine(pKey, keyLen, pPos, pLineEnd);
            if (pData)
                break;
        }
    }
    close();
    return pData;
}



