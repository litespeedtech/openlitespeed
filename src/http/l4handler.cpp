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

#include "l4handler.h"
#include <log4cxx/logger.h>
#include <socket/gsockaddr.h>

L4Handler::L4Handler()
{
    m_pL4conn = new Ssl4conn(this);
    m_buf = new LoopBuf(MAX_OUTGOING_BUF_ZISE);
}


L4Handler::~L4Handler()
{
    if (m_buf)
        delete m_buf;
    if (m_pL4conn)
        delete m_pL4conn;
}


void L4Handler::recycle()
{
    delete this;
}


int L4Handler::onReadEx()
{
    bool empty = m_pL4conn->getBuf()->empty();
    int space;

    while (true)
    {
        space = m_pL4conn->getBuf()->contiguous();
        if (space <= 0)
        {
            if (m_pL4conn->doWrite() == LS_FAIL)
                goto ERROR;
            if (!m_pL4conn->getBuf()->empty() && empty)
                m_pL4conn->continueWrite();

            if ((space = m_pL4conn->getBuf()->available()) <= 0)
            {
                suspendRead();
                LS_DBG_L(getLogSession(), "L4Handler: suspendRead");
                return 0;
            }
        }

        int n = getStream()->read(m_pL4conn->getBuf()->end(), space);
        LS_DBG_L(getLogSession(), "L4Handler: read [%d]", n);

        if (n > 0)
            m_pL4conn->getBuf()->used(n);
        else if (n == 0)
            break;
        else // if (n < 0)
            goto ERROR;
    }

    if (!m_pL4conn->getBuf()->empty())
    {
        if (m_pL4conn->doWrite() == LS_FAIL)
            goto ERROR;
        if (!m_pL4conn->getBuf()->empty() && empty)
            m_pL4conn->continueWrite();

        if (m_pL4conn->getBuf()->available() <= 0)
        {
            suspendRead();
            LS_DBG_L(getLogSession(), "L4Handler: suspendRead");
        }
    }

    return 0;
ERROR:
    closeBothConnection();
    return LS_FAIL;
}


int L4Handler::onWriteEx()
{
    bool full = ((getBuf()->available() == 0) ? true : false);
    int length;

    while ((length = getBuf()->blockSize()) > 0)
    {
        int n = getStream()->write(getBuf()->begin(), length);
        LS_DBG_L(getLogSession(), "L4Handler: write [%d of %d]", n,
                 length);

        if (n > 0)
            getBuf()->pop_front(n);
        else if (n == 0)
            break;
        else // if (n < 0)
        {
            closeBothConnection();
            return -1;
        }
    }
    getStream()->flush();

    if (getBuf()->available() != 0)
    {
        if (full)
            m_pL4conn->continueRead();

        if (getBuf()->empty())
        {
            suspendWrite();
            LS_DBG_L(getLogSession(), "[L4conn] m_pL4conn->continueRead");
        }
    }

    return 0;
}


int L4Handler::buildWsReq(HttpReq &req, const char *pIP, int iIpLen,
                          const char *url, int url_len)
{
    int hasSlashR = 1; //"\r\n"" or "\n"
    LoopBuf *pBuff = m_pL4conn->getBuf();
    const char *pHeaders = req.getOrgReqLine();
    int headersLen = req.getHttpHeaderLen();
    int methodLen = 0;
    if (url != NULL)
    {
        methodLen = HttpMethod::getLen(req.getMethod());
        pHeaders += req.getOrgReqLineLen();
        headersLen -= req.getOrgReqLineLen();
    }

    // Drop the empty line that ends the header block; it is re-added
    // after the forwarded headers.
    if (headersLen < 2 || pHeaders[headersLen - 1] != '\n')
        return LS_FAIL;
    if (pHeaders[headersLen - 2] == '\n')
        hasSlashR = 0;
    else if (headersLen < 3 || pHeaders[headersLen - 2] != '\r')
        return LS_FAIL;
    headersLen -= hasSlashR + 1;

    int total = headersLen + 17 + iIpLen + (hasSlashR ? 4 : 2);
    if (url != NULL)
        total += methodLen + 1 + url_len + 9;
    if (req.isHttps())
        total += 26;
    if (pBuff->guarantee(total) == -1)
        return LS_FAIL;

    if (url != NULL)
    {
        pBuff->append(HttpMethod::get(req.getMethod()), methodLen);
        pBuff->append(' ');
        pBuff->append(url, url_len);
        pBuff->append(" HTTP/1.1", 9);
    }
    pBuff->append(pHeaders, headersLen);
    if (req.isHttps())
        pBuff->append("X-Forwarded-Proto: https\r\n", 26);
    pBuff->append("X-Forwarded-For: ", 17);
    pBuff->append(pIP, iIpLen);
    if (hasSlashR)
        pBuff->append("\r\n\r\n", 4);
    else
        pBuff->append("\n\n", 2);

    LS_DBG_L(getLogSession(),
             "L4Handler: init WebSocket, reqheader [%.*s]",
             req.getHttpHeaderLen(), req.getOrgReqLine() );
    return LS_OK;
}


int L4Handler::init(HttpReq &req, const char *pAddrStr,
                    const char *pIP, int iIpLen, bool ssl,
                    const char *url, int url_len)
{
    if (buildWsReq(req, pIP, iIpLen, url, url_len) != LS_OK)
    {
        LS_ERROR(getLogSession(), "L4Handler: failed to build WebSocket "
                 "request header.");
        closeBothConnection();
        return LS_FAIL;
    }

    int ret = m_pL4conn->init(pAddrStr, ssl);
    if (ret != 0)
        return ret;

    return 0;
}


int L4Handler::init(HttpReq &req, const GSockAddr *pGSockAddr,
                    const char *pIP, int iIpLen, bool ssl,
                    const char *url, int url_len)
{
    if (buildWsReq(req, pIP, iIpLen, url, url_len) != LS_OK)
    {
        LS_ERROR(getLogSession(), "L4Handler: failed to build WebSocket "
                 "request header.");
        closeBothConnection();
        return LS_FAIL;
    }

    int ret = m_pL4conn->init(pGSockAddr, ssl);
    if (ret != 0)
        return ret;

    return 0;
}


int L4Handler::doWrite()
{
    return onWriteEx();
}


void L4Handler::closeBothConnection()
{
    if (m_buf)
    {
        delete m_buf;
        m_buf = NULL;
        if (m_pL4conn)
            m_pL4conn->close();
        if (getStream())
            getStream()->close();
    }
}


int L4Handler::onCloseEx()
{
    if (m_pL4conn)
        m_pL4conn->close();
    //getStream()->handlerReadyToRelease();
    return 0;
}

