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

//for ZSTD_getFrameHeader(); libzstd is linked statically
#define ZSTD_STATIC_LINKING_ONLY
#include <util/zstdbuf.h>
#include <util/vmembuf.h>
#include "unittest-cpp/UnitTest++.h"
#include <string.h>


TEST(ZstdBufTest_testZstdFile)
{
    VMemBuf zstdFile;
    zstdFile.set("zstdbuftest.zst" , -1);
    ZstdBuf zstdBuf;
    CHECK(0 == zstdBuf.init(ZstdBuf::COMPRESSOR_COMPRESS, 6));

    char achBuf[8192];
    memset(achBuf, 'A', 4096);
    memset(achBuf + 4096, 'b', 4096);

    zstdBuf.setCompressCache(&zstdFile);
    CHECK(0 == zstdBuf.beginStream());
    CHECK(8192 == zstdBuf.write(achBuf, 8192));
    CHECK(0 == zstdBuf.endStream());
    zstdFile.exactSize();
    zstdFile.close();

    zstdBuf.reset();
    zstdFile.deallocate();
    zstdFile.set("zstdbuftest2.zst", -1);

    CHECK(0 == zstdBuf.beginStream());
    for (int i = 1; i < 1024; ++i)
        CHECK(i == zstdBuf.write(achBuf + 4096 - i / 2, i));
    CHECK(0 == zstdBuf.endStream());
    zstdFile.exactSize();
    zstdFile.close();

    zstdBuf.reset();
    zstdFile.deallocate();
    zstdFile.set("zstdbuftest3.zst", -1);

    CHECK(0 == zstdBuf.beginStream());
    int num;
    for (int i = 1; i < 20000; ++i)
    {
        num = rand();
        CHECK(4 == zstdBuf.write((char *)&num, 4));
    }
    CHECK(0 == zstdBuf.endStream());
    zstdFile.exactSize();
    zstdFile.close();
}


TEST(ZstdBufTest_httpWindowLimit)
{
    char achBuf[8192];
    memset(achBuf, 'x', sizeof(achBuf));
    for (int level = 19; level <= 22; ++level)
    {
        VMemBuf buf;
        CHECK(0 == buf.set(VMBUF_MALLOC, 8192));
        ZstdBuf zstdBuf;
        CHECK(0 == zstdBuf.init(ZstdBuf::COMPRESSOR_COMPRESS, level));
        zstdBuf.setCompressCache(&buf);
        //cover the window setting on both the init and reset paths
        for (int pass = 0; pass < 2; ++pass)
        {
            if (pass)
            {
                buf.rewindReadBuf();
                buf.rewindWriteBuf();
                CHECK(0 == zstdBuf.reset());
            }
            CHECK(0 == zstdBuf.beginStream());
            CHECK((int)sizeof(achBuf) == zstdBuf.write(achBuf, sizeof(achBuf)));
            CHECK(0 == zstdBuf.endStream());

            size_t size;
            const char *pFrame = buf.getReadBuffer(size);
            ZSTD_frameHeader header;
            CHECK(0 == ZSTD_getFrameHeader(&header, pFrame, size));
            //RFC 9659 section 3
            CHECK(header.windowSize <= (1ULL << 23));

            char achOut[sizeof(achBuf)];
            CHECK(sizeof(achOut) == ZSTD_decompress(achOut, sizeof(achOut),
                                                    pFrame, size));
            CHECK(memcmp(achOut, achBuf, sizeof(achBuf)) == 0);
        }
    }
}

#endif
#endif
