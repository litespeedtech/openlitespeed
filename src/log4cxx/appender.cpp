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
#include <log4cxx/appender.h>
#include <log4cxx/layout.h>
#include <log4cxx/loggingevent.h>
#include <lsr/ls_odc.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <util/gfactory.h>


BEGIN_LOG4CXX_NS

uint32_t Appender::s_iDefaultSecFlags = LS_ODC_LINK_ALWAYS;


int Appender::openDir(const char *pPath, uint32_t sec)
{
    const char *pSlash = strrchr(pPath, '/');
    if (!pSlash)
        return ls_odc_open_dir(".", 1, sec);
    return ls_odc_open_dir(pPath, (pSlash == pPath) ? 1 : pSlash - pPath, sec);
}


const char *Appender::fileName(const char *pPath)
{
    const char *pSlash = strrchr(pPath, '/');
    return pSlash ? pSlash + 1 : pPath;
}


Appender *Appender::getAppender(const char *pName)
{
    return getAppender(pName, "appender.ps");
}

Appender *Appender::getAppender(const char *pName, const char *pType)
{
    return (Appender *)s_pFactory->getObj(pName, pType);
}

int Appender::append(LoggingEvent *pEvent)
{
    char achBuf[9000];
    char *pMessage = achBuf;
    int len;
    if (!pEvent)
        return LS_FAIL;
    Layout *pLayout;
    if (pEvent->m_pLayout)
        pLayout = pEvent->m_pLayout;
    else
        pLayout = m_pLayout;
    if (pLayout)
        len = pLayout->format(pEvent, pMessage, sizeof(achBuf));
    else
    {
        pMessage = (char *)pEvent->m_pMessageBuf;
        len = pEvent->m_iMessageLen;
    }
    return append(pMessage, len);
}

END_LOG4CXX_NS


