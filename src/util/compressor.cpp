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
#include <util/compressor.h>
#include <util/vmembuf.h>
#include <util/gpath.h>

#include <lsr/ls_fileio.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>


#define DEFAULT_FLUSH_WINDOW    2048

Compressor::Compressor()
    : m_iLastFlush(0)
    , m_iFlushWindowSize(DEFAULT_FLUSH_WINDOW)
    , m_iType(0)
    , m_iStreamStarted(0)
    , m_pCompressCache(0)
{
}


Compressor::~Compressor()
{
}


int Compressor::processFile(int type, const char *pFileName,
                         const char *pCompressFileName)
{
    int fd = open(pFileName, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd == -1)
        return LS_FAIL;
    if (!GPath::isSingleLinkRegular(fd))
    {
        ::close(fd);
        errno = EACCES;
        return LS_FAIL;
    }
    int dst = GPath::safeCreateFile(pCompressFileName, 0600);
    int ret = (dst == -1) ? LS_FAIL : processFd(type, fd, dst);
    if (dst != -1)
        ::close(dst);
    ::close(fd);
    return ret;
}


int Compressor::processFd(int type, int srcFd, int dstFd)
{
    struct stat stSrc, stDst;
    if (fstat(srcFd, &stSrc) == -1 || fstat(dstFd, &stDst) == -1)
        return LS_FAIL;
    if (stSrc.st_dev == stDst.st_dev && stSrc.st_ino == stDst.st_ino)
    {
        errno = EINVAL;
        return LS_FAIL;
    }
    int fd = fcntl(dstFd, F_DUPFD_CLOEXEC, 0);
    if (fd == -1)
        return LS_FAIL;
    VMemBuf out;
    out.setFd(NULL, fd);
    setCompressCache(&out);
    int ret;
    if (((ret = init(type, 6)) == 0) && ((ret = beginStream()) == 0))
    {
        char achBuf[16384];
        int len;
        while ((len = ls_fio_read(srcFd, achBuf, sizeof(achBuf))) > 0)
        {
            if (this->write(achBuf, len) != len)
            {
                ret = LS_FAIL;
                break;
            }
        }
        if (len < 0)
            ret = LS_FAIL;
        if (!ret)
        {
            off_t size;
            ret = endStream();
            if (!ret)
                ret = out.exactSize(&size);
        }
    }
    m_iStreamStarted = 0;
    setCompressCache(NULL);
    out.close();
    return ret;
}



