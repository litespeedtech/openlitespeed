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

#include "xmlnodetest.h"
#include <util/ni_fio.h>
#include <util/xmlnode.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include "unittest-cpp/UnitTest++.h"

extern const char *get_server_root(char *achServerRoot, ssize_t sz);

TEST(XmlNodeTest_test)
{
    char achError[1024];
    char achBuf[256];
    char *p = achBuf;
    lstrncpy(p, get_server_root(achError, sizeof(achBuf)), sizeof(achBuf) );
    CHECK(p != NULL);
    strcat(achBuf, "/conf/myconfig.xml");

    XmlTreeBuilder builder;
    XmlNode *pRoot = builder.parse(achBuf, achError, 1024);
    CHECK(pRoot != NULL);
//     pRoot->xmlOutput(stdout, 0);
    delete pRoot;
}

TEST(XmlNodeTest_fifoReadDoesNotBlock)
{
    char testDir[] = "/tmp/ols-xml-fifo-XXXXXX";
    if (mkdtemp(testDir) == NULL)
    {
        CHECK(false);
        return;
    }

    char fifoPath[256];
    snprintf(fifoPath, sizeof(fifoPath), "%s/config.xml", testDir);
    if (mkfifo(fifoPath, 0600) != 0)
    {
        CHECK(false);
        rmdir(testDir);
        return;
    }

    FILE *fp = nio_fopen_for_read(fifoPath);
    CHECK(fp != NULL);
    if (fp != NULL)
    {
        int flags = fcntl(fileno(fp), F_GETFL, 0);
        CHECK(flags != -1);
        CHECK((flags & O_NONBLOCK) != 0);
        fclose(fp);
    }

    char error[256];
    XmlTreeBuilder builder;
    XmlNode *pRoot = builder.parse(fifoPath, error, sizeof(error));
    CHECK(pRoot == NULL);
    delete pRoot;

    unlink(fifoPath);
    rmdir(testDir);
}

#endif
