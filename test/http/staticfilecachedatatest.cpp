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
#ifdef RUN_TEST
#ifdef USE_ZSTD

#include <http/staticfilecachedata.h>
#include <http/sendfileinfo.h>
#include <util/datetime.h>
#include "unittest-cpp/UnitTest++.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>


//Finds (and optionally removes) the compressed copy with the given suffix
//under the two-level hash directories of the compressed file cache.
static int findCompressed(const char *pDir, const char *pSuffix, int remove)
{
    int found = 0;
    char achPath[1024];
    for (int i = 0; i < 16; ++i)
        for (int j = 0; j < 16; ++j)
        {
            snprintf(achPath, sizeof(achPath), "%s/%x/%x", pDir, i, j);
            DIR *pSub = opendir(achPath);
            if (!pSub)
                continue;
            struct dirent *pEnt;
            while ((pEnt = readdir(pSub)) != NULL)
            {
                int len = strlen(pEnt->d_name);
                if (len > 4 && strcmp(pEnt->d_name + len - 4, pSuffix) == 0)
                {
                    ++found;
                    if (remove)
                    {
                        char achFile[1280];
                        snprintf(achFile, sizeof(achFile), "%s/%s", achPath,
                                 pEnt->d_name);
                        unlink(achFile);
                    }
                }
            }
            closedir(pSub);
        }
    return found;
}


static void cleanDir(const char *pDir)
{
    char achCmd[1100];
    snprintf(achCmd, sizeof(achCmd), "rm -rf '%s'", pDir);
    if (system(achCmd) != 0)
        printf("failed to remove %s\n", pDir);
}


//Runs the checks once; returns 1 if every step ran in the same second.
static int runSameSecond(const char *pDir)
{
    char achFile[1024];
    snprintf(achFile, sizeof(achFile), "%s/static.html", pDir);
    int fd = open(achFile, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd != -1);
    char achBuf[8192];
    memset(achBuf, 'x', sizeof(achBuf));
    CHECK((ssize_t)sizeof(achBuf) == write(fd, achBuf, sizeof(achBuf)));
    struct utimbuf times = { time(NULL) - 10, time(NULL) - 10 };
    CHECK(0 == utime(achFile, &times));
    struct stat st;
    CHECK(0 == fstat(fd, &st));

    DateTime::s_curTime = time(NULL);
    time_t start = time(NULL);
    StaticFileCacheData data;
    CHECK(0 == data.build(fd, achFile, strlen(achFile), st));

    const char all = SFCD_MODE_GZIP | SFCD_MODE_BROTLI | SFCD_MODE_ZSTD;
    FileCacheDataEx *pData = NULL;
    CHECK(0 == data.readyCompressed(all, &pData));
    CHECK(pData != NULL && pData == data.getZstd());
    CHECK(1 == findCompressed(pDir, ".lzs", 1));

    //a repeated request in the same second reuses the checked zstd copy
    //without another stat, so the removed file is not noticed or rebuilt
    pData = NULL;
    CHECK(0 == data.readyCompressed(all, &pData));
    CHECK(pData != NULL && pData == data.getZstd());
    CHECK(0 == findCompressed(pDir, ".lzs", 0));

    //an encoding not checked yet in this second still gets its copy
    pData = NULL;
    CHECK(0 == data.readyCompressed(SFCD_MODE_GZIP | SFCD_MODE_BROTLI, &pData));
    CHECK(pData != NULL && pData == data.getBrotli());
    CHECK(1 == findCompressed(pDir, ".lsb", 0));

    pData = NULL;
    CHECK(0 == data.readyCompressed(SFCD_MODE_GZIP, &pData));
    CHECK(pData != NULL && pData == data.getGzip());

    //data owns fd
    data.release();
    return start == time(NULL);
}


TEST(StaticFileCacheDataTest_openedSmallFileIsCachedInMemory)
{
    char achFile[] = "/tmp/ols-small-static-cache-XXXXXX";
    int writeFd = mkstemp(achFile);
    CHECK(writeFd != -1);
    if (writeFd == -1)
        return;

    const char content[] = "small static file\n";
    CHECK_EQUAL((ssize_t)sizeof(content) - 1,
                write(writeFd, content, sizeof(content) - 1));
    close(writeFd);

    int fd = open(achFile, O_RDONLY);
    CHECK(fd != -1);
    struct stat st;
    int statRet = fd == -1 ? -1 : fstat(fd, &st);
    CHECK_EQUAL(0, statRet);
    if (statRet == -1)
    {
        if (fd != -1)
            close(fd);
        unlink(achFile);
        return;
    }

    StaticFileCacheData data;
    CHECK_EQUAL(0, data.build(fd, achFile, strlen(achFile), st));
    CHECK_EQUAL(fd, data.getFileData()->getfd());
    CHECK_EQUAL(0, data.getFileData()->isCached());

    SendFileInfo sendInfo;
    sendInfo.setFileData(&data);
    CHECK_EQUAL(0, sendInfo.readyCacheData(0));
    CHECK(data.getFileData()->isCached());
    CHECK_EQUAL(-1, data.getFileData()->getfd());

    sendInfo.release();
    data.release();
    unlink(achFile);
}


TEST(StaticFileCacheDataTest_compressedChecksPerSecond)
{
    StaticFileCacheData::setUpdateStaticGzipFile(1, 6, 300, 1000000);
    StaticFileCacheData::setStaticBrOptions(6);
    StaticFileCacheData::setStaticZstdOptions(1, 3);
    //retry if a step crossed into the next second
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        char achDir[] = "sfcdtest-XXXXXX";
        CHECK(mkdtemp(achDir) != NULL);
        char achAbs[1024];
        CHECK(realpath(achDir, achAbs) != NULL);
        StaticFileCacheData::setCompressCachePath(achAbs);
        int sameSecond = runSameSecond(achAbs);
        cleanDir(achAbs);
        if (sameSecond)
            break;
    }
}

#endif
#endif
