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

#include "gzipbuftest.h"
#include <util/brotlibuf.h>
#include <util/gzipbuf.h>
#include <util/zstdbuf.h>
#include <util/vmembuf.h>
#include "unittest-cpp/UnitTest++.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>


TEST(GzipBufTest_testGzipFile)
{
    VMemBuf gzFile;
    gzFile.set("gzipbuftest.gz" , -1);
    //gzFile.set( VMBUF_ANON_MAP , -1 );
    GzipBuf gzBuf;
    CHECK(0 == gzBuf.init(GzipBuf::COMPRESSOR_COMPRESS, 6));

    char achBuf[8192];
    memset(achBuf, 'A', 4096);
    memset(achBuf + 4096, 'b', 4096);

    gzBuf.setCompressCache(&gzFile);
    CHECK(0 == gzBuf.beginStream());
    CHECK(8192 == gzBuf.write(achBuf, 8192));
    CHECK(0 == gzBuf.endStream());
    gzFile.exactSize();
    gzFile.close();

    gzBuf.reset();
    gzFile.deallocate();
    gzFile.set("gzipbuftest2.gz", -1);

    CHECK(0 == gzBuf.beginStream());
    for (int i = 1; i < 1024; ++i)
        CHECK(i == gzBuf.write(achBuf + 4096 - i / 2, i));
    CHECK(0 == gzBuf.endStream());
    gzFile.exactSize();
    gzFile.close();

    gzBuf.reset();
    gzFile.deallocate();
    gzFile.set("gzipbuftest3.gz", -1);

    CHECK(0 == gzBuf.beginStream());
    int num;
    for (int i = 1; i < 20000; ++i)
    {
        num = rand();
        CHECK(4 == gzBuf.write((char *)&num, 4));
    }
    //printf( "before end stream, filesize=%d\n", gzFile.getCurFileSize() );
    CHECK(0 == gzBuf.endStream());
    //printf( "after end stream, filesize=%d\n", gzFile.getCurFileSize() );
    gzFile.exactSize();
    gzFile.close();


}


static int tempFile(char *tmpl)
{
    int fd = mkstemp(tmpl);
    if (fd != -1)
        unlink(tmpl);
    return fd;
}


TEST(GzipBufTest_compressFdRoundTrip)
{
    char srcName[] = "gzfdsrc.XXXXXX", gzName[] = "gzfdgz.XXXXXX";
    char outName[] = "gzfdout.XXXXXX";
    int src = tempFile(srcName), gz = tempFile(gzName), out = tempFile(outName);
    CHECK(src != -1 && gz != -1 && out != -1);
    static char data[200000];
    for (size_t i = 0; i < sizeof(data); ++i)
        data[i] = 'a' + (i * 7 + i / 13) % 26;
    CHECK(write(src, "skip", 4) == 4);
    CHECK(write(src, data, sizeof(data)) == (ssize_t)sizeof(data));
    CHECK(lseek(src, 4, SEEK_SET) == 4);

    GzipBuf gzBuf;
    CHECK(gzBuf.compressFd(src, gz) == 0);
    CHECK(fcntl(src, F_GETFD) != -1 && fcntl(gz, F_GETFD) != -1);
    struct stat st;
    CHECK(fstat(gz, &st) == 0 && st.st_size > 0
          && st.st_size < (off_t)sizeof(data));

    GzipBuf unzip;
    CHECK(lseek(gz, 0, SEEK_SET) == 0);
    CHECK(unzip.decompressFd(gz, out) == 0);
    CHECK(fstat(out, &st) == 0 && st.st_size == (off_t)sizeof(data));
    static char back[sizeof(data)];
    CHECK(pread(out, back, sizeof(back), 0) == (ssize_t)sizeof(back));
    CHECK(memcmp(back, data, sizeof(data)) == 0);

    //A read error must not produce a short archive that looks complete.
    char badName[] = "gzfdbad.XXXXXX";
    int bad = tempFile(badName);
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    GzipBuf gzErr;
    CHECK(dir != -1 && gzErr.compressFd(dir, bad) != 0);
    CHECK(!gzErr.isStreamStarted());
    close(dir);

    //Source and destination must be different files.
    struct stat before, after;
    int same = dup(src);
    CHECK(fstat(src, &before) == 0 && lseek(src, 0, SEEK_SET) == 0);
    CHECK(gzErr.compressFd(src, src) != 0 && errno == EINVAL);
    CHECK(gzErr.compressFd(src, same) != 0 && errno == EINVAL);
    CHECK(fstat(src, &after) == 0 && after.st_size == before.st_size);
    close(same);
    close(bad);
    close(out);
    close(gz);
    close(src);
}


//The output file cannot grow: it is read-only, or it reaches RLIMIT_FSIZE
//after a few blocks. The call must fail rather than spin or crash.
static void checkOutputFailure(Compressor &codec)
{
    static char data[262144];
    unsigned int x = 12345;
    for (char *p = data, *pEnd = data + sizeof(data); p < pEnd; ++p)
    {
        x = x * 1103515245 + 12345;
        *p = x >> 16;
    }
    char srcName[] = "cfsrc.XXXXXX", dstName[] = "cfdst.XXXXXX";
    char roName[] = "cfro.XXXXXX";
    int src = tempFile(srcName), dst = tempFile(dstName);
    int rw = mkstemp(roName);
    int ro = (rw == -1) ? -1 : open(roName, O_RDONLY);
    if (rw != -1)
    {
        unlink(roName);
        close(rw);
    }
    CHECK(src != -1 && dst != -1 && ro != -1);
    CHECK(write(src, data, sizeof(data)) == (ssize_t)sizeof(data));

    CHECK(lseek(src, 0, SEEK_SET) == 0);
    CHECK(codec.compressFd(src, ro) != 0);

    struct rlimit saved, limit;
    CHECK(getrlimit(RLIMIT_FSIZE, &saved) == 0);
    limit = saved;
    limit.rlim_cur = 40000;
    void (*oldHandler)(int) = signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    CHECK(lseek(src, 0, SEEK_SET) == 0);
    CHECK(codec.compressFd(src, dst) != 0);
    CHECK(setrlimit(RLIMIT_FSIZE, &saved) == 0);
    signal(SIGXFSZ, oldHandler);
    close(ro);
    close(dst);
    close(src);
}


//One object can be initialized again, in either mode, and still give the
//same output.
static void checkReuse(Compressor &codec)
{
    static char data[100000];
    for (size_t i = 0; i < sizeof(data); ++i)
        data[i] = 'a' + (i * 7 + i / 13) % 26;
    char srcName[] = "crsrc.XXXXXX", aName[] = "cra.XXXXXX";
    char bName[] = "crb.XXXXXX";
    int src = tempFile(srcName), a = tempFile(aName), b = tempFile(bName);
    CHECK(src != -1 && a != -1 && b != -1);
    CHECK(write(src, data, sizeof(data)) == (ssize_t)sizeof(data));

    CHECK(lseek(src, 0, SEEK_SET) == 0 && codec.compressFd(src, a) == 0);
    CHECK(codec.init(Compressor::COMPRESSOR_DECOMPRESS, 0) == 0);
    CHECK(lseek(src, 0, SEEK_SET) == 0 && codec.compressFd(src, b) == 0);

    struct stat stA, stB;
    CHECK(fstat(a, &stA) == 0 && fstat(b, &stB) == 0);
    CHECK(stA.st_size > 0 && stA.st_size == stB.st_size);
    static char outA[sizeof(data)], outB[sizeof(data)];
    if (stA.st_size > 0 && stA.st_size == stB.st_size
        && stA.st_size <= (off_t)sizeof(outA))
    {
        CHECK(pread(a, outA, stA.st_size, 0) == stA.st_size);
        CHECK(pread(b, outB, stB.st_size, 0) == stB.st_size);
        CHECK(memcmp(outA, outB, stA.st_size) == 0);
    }
    close(b);
    close(a);
    close(src);
}


TEST(GzipBufTest_compressFdOutputFailure)
{
    GzipBuf gzip;
    checkOutputFailure(gzip);
#ifdef USE_BROTLI
    BrotliBuf brotli;
    checkOutputFailure(brotli);
#endif
#ifdef USE_ZSTD
    ZstdBuf zstd;
    checkOutputFailure(zstd);
#endif
}


TEST(GzipBufTest_compressFdReuse)
{
    GzipBuf gzip;
    checkReuse(gzip);
#ifdef USE_BROTLI
    BrotliBuf brotli;
    checkReuse(brotli);
#endif
#ifdef USE_ZSTD
    ZstdBuf zstd;
    checkReuse(zstd);
#endif
}

#endif
