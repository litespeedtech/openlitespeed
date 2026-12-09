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
#include <log4cxx/fileappender.h>
#include <lsr/ls_odc.h>
#include <util/gfactory.h>

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>



BEGIN_LOG4CXX_NS

int FileAppender::init()
{
    return s_pFactory->registerType(new FileAppender("appender.ps"));
}

Duplicable *FileAppender::dup(const char *pName)
{
    FileAppender *pAppender = new FileAppender(pName);
    if (m_stream.isAsync())
        pAppender->setAsync(1);
    if (strcasecmp(pName, "stdout") == 0)
    {
        pAppender->m_stream.setfd(::dup(1));
        pAppender->setFlag(Appender::FLAG_PIPE);
    }
    else if (strcasecmp(pName, "stderr") == 0)
    {
        pAppender->m_stream.setfd(::dup(2));
        pAppender->setFlag(Appender::FLAG_PIPE);
    }
    else
        return pAppender;
    fcntl(pAppender->getfd(), F_SETFD, FD_CLOEXEC);
    return pAppender;
}


int FileAppender::reopenExist()
{
    struct stat st;
    if (getFlag(Appender::FLAG_PIPE))
        return 0;
    const char *pName = getName();
    if (stat(pName, &st) == -1)
        return 0;
    if (m_ino != st.st_ino)
    {
        MutexLocker lock(m_stream.get_mutex());
        if (getfd() != -1)
            m_stream.close();
        return open2();
    }
    return 0;
}


int FileAppender::reopenIfNeed()
{
    if (getFlag(Appender::FLAG_PIPE))
        return 0;
    const char *pName = getName();
    struct stat st;
    if (stat(pName, &st) == -1 || m_ino != st.st_ino)
    {
        MutexLocker lock(m_stream.get_mutex());
        if (getfd() != -1)
            m_stream.close();
        return open2();
    }
    return 0;
}


int FileAppender::open()
{
    if (getFlag(Appender::FLAG_PIPE))
        return 0;
    MutexLocker lock(m_stream.get_mutex());
    return open2();
}

static int openLogFile(int dirfd, const char *pName, int append,
                       struct stat *pSt)
{
    int flag = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        int fd = ls_odc_openat(dirfd, pName, flag, 0644, LS_ODC_SEC_SPECIAL,
                               pSt);
        if (fd != -1)
            return fd;
        if ((errno != ELOOP && errno != EMLINK)
            || unlinkat(dirfd, pName, 0) == -1)
            return LS_FAIL;
    }
    errno = EACCES;
    return LS_FAIL;
}


int FileAppender::open2()
{
    if (getFlag(Appender::FLAG_PIPE))
        return 0;
    struct stat st;
    if (getfd() != -1)
        return 0;
    const char *pName = getName();
    if (!pName)
    {
        errno = EINVAL;
        return LS_FAIL;
    }
    int dirfd = openDir();
    if (dirfd == -1)
        return LS_FAIL;
    int fd = openLogFile(dirfd, fileName(pName), getAppendMode(), &st);
    int err = errno;
    ::close(dirfd);
    errno = err;
    if (fd == -1)
        return LS_FAIL;
    m_stream.setfd(fd);
    m_stream.setFlock(getFlock());
    m_ino = st.st_ino;
    return 0;
}

int FileAppender::close()
{
    if (getFlag(Appender::FLAG_PIPE | Appender::FLAG_NOCLOSE))
        return 0;
    MutexLocker lock(m_stream.get_mutex());
    if (getfd() != -1)
        return m_stream.close();
    return 0;
}

int FileAppender::append(const char *pBuf, int len)
{
    MutexLocker lock(m_stream.get_mutex());

    if (getfd() == -1)
        if (open2() == -1)
            return LS_FAIL;
    return m_stream.append(pBuf, len);
}


END_LOG4CXX_NS


