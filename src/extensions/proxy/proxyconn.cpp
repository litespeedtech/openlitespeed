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
#include "proxyconn.h"
#include "proxyworker.h"
#include "proxyconfig.h"

#include <edio/multiplexer.h>
#include <edio/multiplexerfactory.h>
#include <extensions/extworker.h>
#include <http/chunkinputstream.h>
#include <http/chunkoutputstream.h>
#include <http/httpdefs.h>
#include <http/httpextconnector.h>
#include <http/httpreq.h>
#include <http/httpresourcemanager.h>
#include <http/httpserverconfig.h>
#include <http/httpsession.h>
#include <http/httpstatuscode.h>
#include <log4cxx/logger.h>
#include <sslpp/sslcontext.h>
#include <sslpp/sslerror.h>

#include <stdint.h>
#include <arpa/inet.h>
#include <sys/socket.h>


static char s_achForwardHttps[] = "X-Forwarded-Proto: https\r\n";
static char s_achForwardHttp[] = "X-Forwarded-Proto: http\r\n";
static char s_achForwardHost[] = "X-Forwarded-Host: ";
static char s_achChunkedEncoding[] = "Transfer-Encoding: chunked\r\n";

ProxyConn::ProxyConn()
    : m_flag(0)
    , m_ssl(NULL)
{
    lstrncpy(m_extraHeader, "Accept-Encoding: gzip\r\n",
             sizeof(m_extraHeader));
    LS_ZERO_FILL(m_iTotalPending, m_pChunkOS);
}


ProxyConn::~ProxyConn()
{
    if (m_pChunkIS)
        HttpResourceManager::getInstance().recycle(m_pChunkIS);
    if (m_pChunkOS)
        HttpResourceManager::getInstance().recycle(m_pChunkOS);
    if (m_ssl)
        delete m_ssl;
}


void ProxyConn::init(int fd, Multiplexer *pMplx)
{
    EdStream::init(fd, pMplx, POLLIN | POLLOUT | POLLHUP | POLLERR);
    reset();
    int iSsl = ((ProxyWorker *)getWorker())->getConfig().getSsl();
    if (iSsl)
    {
        if(m_ssl)
        {
            if (m_ssl->getSSL())
                m_ssl->release();
        }
        else
            m_ssl = new SslConnection();
        m_ssl->setClientSessCache(((ProxyWorker *)getWorker())->getSslSessCache());
    }
    m_lReqBeginTime = time(NULL);

    //Increase the number of successful request to avoid max connections reduction.
    incReqProcessed();
}


static SSL *getSslConn(SslContext **ctx)
{
    static SslContext *s_pProxyCtx = NULL;
    if (ctx)
        *ctx = NULL;
    if (!s_pProxyCtx)
    {
        s_pProxyCtx = new SslContext();
        if (s_pProxyCtx)
        {
            s_pProxyCtx->enableClientSessionReuse();
            s_pProxyCtx->setRenegProtect(0);
            //NOTE: Turn off TLSv13 for now, 0-RTT handshake is broken
            s_pProxyCtx->setProtocol(14);
            //s_pProxyCtx->setCipherList();
        }
        else
            return NULL;
    }
    if (ctx)
        *ctx = s_pProxyCtx;
    return s_pProxyCtx->newSSL();
}


void ProxyConn::setSSLAgain()
{
    if (m_ssl->wantRead())
        MultiplexerFactory::getMultiplexer()->switchWriteToRead(this);
    if (m_ssl->wantWrite())
        MultiplexerFactory::getMultiplexer()->switchReadToWrite(this);
}


int ProxyConn::connectSSL()
{
    if (!m_ssl->getSSL())
    {
        SslContext *ctx = NULL;
        SSL *ssl = getSslConn(&ctx);
        m_ssl->setSSL(ssl);
        if (!m_ssl->getSSL())
            return LS_FAIL;
        m_ssl->setfd(getfd());
        HttpReq *pReq = getConnector()->getHttpSession()->getReq();
        char *pHostName;
        int authorityLen = pReq->getNewHostLen();
        int hostLen;
        if (authorityLen > 0)
        {
            hostLen = pReq->getNewHostNameLen();
            if (hostLen <= 0)
                return LS_FAIL;
            pHostName = (char *)pReq->getNewHost();
        }
        else
        {
            pHostName = (char *)pReq->getHostStr();
            hostLen = pReq->getHostStrLen();
        }
        if (pHostName && hostLen > 0)
        {
            char ch = *(pHostName + hostLen);
            *(pHostName + hostLen) = 0;
            struct in_addr ipv4;
            bool isIpLiteral = *pHostName == '['
                               || inet_pton(AF_INET, pHostName, &ipv4) == 1;
            if (!isIpLiteral)
            {
                if (m_ssl->setTlsExtHostName(pHostName) != 1)
                {
                    *(pHostName + hostLen) = ch;
                    return LS_FAIL;
                }
                m_ssl->tryReuseCachedSession(pHostName, hostLen);
            }
            *(pHostName + hostLen) = ch;
        }
    }
    int ret = m_ssl->connect();
    switch (ret)
    {
    case 0:
        setSSLAgain();
        break;
    case 1:
        LS_DBG_L(this, "[SSL] connected, session reuse: %d.\n",
                 m_ssl->isSessionReused());
        break;
    default:
        if (errno == EIO)
            LS_DBG_L(this, "SSL_connect() failed!: %s ", SslError().what());
        break;
    }

    return ret;
}


int ProxyConn::doWrite()
{
    int ret;
    if (m_ssl && !m_ssl->isConnected())
    {
        ret = connectSSL();
        if (ret != 1)
            return ret;
    }
    if (getConnector())
    {
        int state = getConnector()->getState();
        if ((!state) || (state & (HEC_FWD_REQ_HEADER | HEC_FWD_REQ_BODY)))
        {
            int ret = getConnector()->extOutputReady();
            if (getState() == ABORT)
            {
                if (getConnector())
                {
                    incReqProcessed();
                    getConnector()->endResponse(0, 0);
                }
            }
            return ret;
        }
    }
    if (m_iTotalPending > 0)
        return flush();
    else
        suspendWrite();
    return 0;
}


int ProxyConn::addForwardedFor()
{
    HttpSession *pSession = getConnector()->getHttpSession();
    HttpReq *pReq = pSession->getReq();
    int headerLen = 17;
    char *pExtraHeader = &m_extraHeader[23];
    const char *pForward = pReq->getHeader(HttpHeader::H_X_FORWARDED_FOR);
    int len;
    const char *psAddr = NULL;
    int psAddrLen = 0;

    memmove(pExtraHeader, "X-Forwarded-For: ", 17);
    if (*pForward != '\0')
    {
        len = pReq->getHeaderLen(HttpHeader::H_X_FORWARDED_FOR);
        if (len > 160)
            len = 160;
        memmove(&pExtraHeader[headerLen], pForward, len);
        headerLen += len;
        pExtraHeader[headerLen++] = ',';
    }
    psAddr = pSession->getPeerAddrString();
    psAddrLen = pSession->getPeerAddrStrLen();
    //add "X-Forwarded-For" header
    memmove(&pExtraHeader[headerLen], psAddr, psAddrLen);
    headerLen += psAddrLen;
    pExtraHeader[headerLen++] = '\r';
    pExtraHeader[headerLen++] = '\n';
    if (*pForward)
        pReq->dropReqHeader(HttpHeader::H_X_FORWARDED_FOR);
    return headerLen;
}


int ProxyConn::sendReqHeader()
{
    m_iovec.clear();
    HttpSession *pSession = getConnector()->getHttpSession();
    HttpReq *pReq = pSession->getReq();
    if (!pReq->getContextState(LSCACHE_FRONTEND))
    {
        pReq->dropUnknownReqHeader("X-LSCACHE", 9);
        pReq->dropUnknownReqHeader("X-LITEMAGE", 10);
    }
    if (pReq->dropConnectionHeaders() == LS_FAIL)
        return LS_FAIL;
    pReq->dropUnknownReqHeader("X-Forwarded-Host", 16);
    pReq->dropUnknownReqHeader("X-Forwarded-Proto", 17);
    pReq->dropUnknownReqHeader("X-Forwarded-Scheme", 18);
    pReq->dropReqHeader(HttpHeader::H_KEEP_ALIVE);
    pReq->dropReqHeader(HttpHeader::H_TE);
    pReq->dropReqHeader(HttpHeader::H_TRAILER);
    pReq->dropReqHeader(HttpHeader::H_UPGRADE);
    pReq->dropReqHeader(HttpHeader::H_PROXY_AUTH);
    pReq->dropUnknownReqHeader("Keep-Alive", 10);
    pReq->dropUnknownReqHeader("TE", 2);
    pReq->dropUnknownReqHeader("Trailer", 7);
    pReq->dropUnknownReqHeader("Upgrade", 7);
    pReq->dropUnknownReqHeader("Proxy-Authorization", 19);
    pReq->dropUnknownReqHeader("Proxy-Connection", 16);
    pReq->dropUnknownReqHeader("Accept-Encoding", 15);
    const char *pBegin = pReq->getOrgReqLine();
    m_iTotalPending = pReq->getHttpHeaderLen();
    int newReqLineLen = 0;
    int headerLen = 0;
    char *pExtraHeader = &m_extraHeader[23];

    //remove the trailing "\r\n" before adding our headers
    if (*(pBegin + --m_iTotalPending - 1) == '\r')
        --m_iTotalPending;

    if (pSession->shouldIncludePeerAddr())
    {
        pReq->dropUnknownReqHeader("X-Forwarded-For", 15);
        headerLen = addForwardedFor();
    }
    if (pReq->isHeaderSet(HttpHeader::H_TRANSFER_ENCODING))
        pReq->dropReqHeader(HttpHeader::H_TRANSFER_ENCODING);

    //Only offer the backend encodings the response path can handle: gzip,
    //which OLS can decompress for clients or modules that need it, and br
    //when the client accepts it and no module needs a decompressed body,
    //since br is passed through as-is. Anything else the client listed,
    //e.g. "zstd" or "*", must not reach the backend. The header is
    //rewritten in place; a value too short for "gzip" is blanked, which
    //asks for identity.
    //If the client sent none, add "gzip" so the backend<->OLS leg can
    //still be compressed (see HttpSession::setupGzipFilter).
    char *pAE = (char *)pReq->getHeader(HttpHeader::H_ACC_ENCODING);
    if (*pAE)
    {
        int len = pReq->getHeaderLen(HttpHeader::H_ACC_ENCODING);
        int offerBr = (pReq->brAcceptable() & REQ_BR_ACCEPT)
            && ((pSession->getSessionHooks()->getFlag(LSI_HKPT_RECV_RESP_BODY)
                 | pSession->getSessionHooks()->getFlag(LSI_HKPT_SEND_RESP_BODY))
                & LSI_FLAG_DECOMPRESS_REQUIRED) == 0;
        const char *pOffer = "";
        int offerLen = 0;
        if (offerBr && len >= 7)
        {
            pOffer = "gzip,br";
            offerLen = 7;
        }
        else if (offerBr && len >= 2)
        {
            pOffer = "br";
            offerLen = 2;
        }
        else if (len >= 4)
        {
            pOffer = "gzip";
            offerLen = 4;
        }
        memmove(pAE, pOffer, offerLen);
        memset(pAE + offerLen, ' ', len - offerLen);
    }
    else
    {
        pExtraHeader = m_extraHeader;
        headerLen += 23;
    }

    //Reconstruct rewritten targets and strip absolute-form authority before
    //forwarding to an origin backend.
    const char *pReqLine = pReq->encodeProxyReqLine(newReqLineLen);
    if (newReqLineLen == LS_FAIL)
        return LS_FAIL;
    if (newReqLineLen > 0)
    {
        m_iovec.append(pReqLine, newReqLineLen);
        pBegin += pReq->getOrgReqLineLen() - 9;
        m_iTotalPending -= pReq->getOrgReqLineLen() - 9;
    }

    int newHostLen = pReq->getNewHostLen();
    if (newHostLen > 0 && !pReq->isNewHostValid())
    {
        LS_WARN(this, "Refusing invalid proxy Host authority.");
        return LS_FAIL;
    }
    char *pHost = (char *)pReq->getHeader(HttpHeader::H_HOST);
    int hostLen = pReq->getHeaderLen(HttpHeader::H_HOST);
    if (newHostLen > 0)
    {
        if (*pHost)
        {
            m_iovec.append(pBegin, pHost - pBegin);
            m_iovec.append(pReq->getNewHost(), newHostLen);
            m_iovec.append(pHost + hostLen,
                           pBegin + m_iTotalPending - pHost - hostLen);
            m_iTotalPending += (newHostLen - hostLen);
        }
        else
        {
            m_iovec.append(pBegin, m_iTotalPending);
            m_iovec.append("Host: ", 6);
            m_iovec.append(pReq->getNewHost(), newHostLen);
            m_iovec.append("\r\n", 2);
            m_iTotalPending += newHostLen + 8;
        }
    }
    else
        m_iovec.append(pBegin, m_iTotalPending);
    m_iTotalPending += newReqLineLen;

    if (hostLen)
    {
        m_iovec.append(s_achForwardHost, sizeof(s_achForwardHost) - 1);
        m_iovec.append(pHost, hostLen);
        m_iovec.append("\r\n", 2);
        m_iTotalPending += hostLen + sizeof(s_achForwardHost) + 1 ;
    }

    if (pSession->isHttps())
    {
        m_iovec.append(s_achForwardHttps, sizeof(s_achForwardHttps) - 1);
        m_iTotalPending += sizeof(s_achForwardHttps) - 1;
    }
    else
    {
        m_iovec.append(s_achForwardHttp, sizeof(s_achForwardHttp) - 1);
        m_iTotalPending += sizeof(s_achForwardHttp) - 1;
    }

    if (pReq->getContentLength() < 0)
    {
        LS_DBG_L(this, "Unfinished request body has unknown size, use chunked encoding." );
        if (!pReq->isHeaderSet(HttpHeader::H_TRANSFER_ENCODING))
        {
            LS_DBG_L(this, "Add request header 'Transfer-encoding: chunked'" );
            m_iovec.append(s_achChunkedEncoding, sizeof(s_achChunkedEncoding) - 1);
            m_iTotalPending += sizeof(s_achChunkedEncoding) - 1;
        }
        setupChunkOS();
    }
    //if ( headerLen > 0 )
    {
        pExtraHeader[headerLen++] = '\r';
        pExtraHeader[headerLen++] = '\n';
        m_iovec.append(pExtraHeader, headerLen);
        m_iTotalPending += headerLen;
    }
    m_iReqHeaderSize = m_iTotalPending;
    m_iReqBodySize = pReq->getContentLength();
    setInProcess(1);
    if (LOG4CXX_NS::Level::isEnabled(LOG4CXX_NS::Level::DBG_HIGH))
    {
        LS_DBG_L(this, "Proxy Request Headers:" );
        log4cxx::Logger *pLogger = getLogger();
        if (!pLogger)
            pLogger = log4cxx::Logger::getDefault();
        pLogger->lograw(m_iovec.begin(), m_iovec.len());
    }
    return 1;
}


int  ProxyConn::sendReqBody(const char *pBuf, int size)
{
    int ret;
    if (m_pChunkOS)
    {
        if (m_iTotalPending > 0)
        {
            ret = flush();
            if (ret)
                return ret;
        }
        LS_DBG_L(this, "send chunk encoded request body, size: %d.", size);
        ret = m_pChunkOS->write(pBuf, size);
        if (ret > 0)
            m_pChunkOS->flush();
    }
    else if (m_iTotalPending > 0)
    {
        m_iovec.append(pBuf, size);
        int total = m_iTotalPending + size;
        ret = writev(m_iovec.get(), m_iovec.len());
        m_iovec.pop_back(1);
        if (ret > 0)
        {
            m_iReqTotalSent += ret;
            if (ret >= total)
            {
                m_iTotalPending = 0;
                m_iovec.clear();
                return size;
            }
            if (ret >= m_iTotalPending)
            {
                ret -= m_iTotalPending;
                m_iovec.clear();
                m_iTotalPending = 0;
                return ret;
            }
            else
            {
                m_iovec.finish(ret);
                m_iTotalPending -= ret;
                return 0;
            }
        }
    }
    else
    {
        ret = write(pBuf, size);
        if (ret > 0)
            m_iReqTotalSent += ret;
    }
    return ret;
}


void ProxyConn::abort()
{
    setState(ABORT);
    //::shutdown( getfd(), SHUT_RDWR );
}


int ProxyConn::close()
{
    if (m_ssl && m_ssl->getSSL())
    {
        LS_DBG_L(this, "Shutdown Proxy SSL ...");
        m_ssl->release();
    }
    return ExtConn::close();
}


void ProxyConn::reset()
{
    m_iovec.clear();
    if (m_pChunkIS)
        HttpResourceManager::getInstance().recycle(m_pChunkIS);
    if (m_pChunkOS)
        HttpResourceManager::getInstance().recycle(m_pChunkOS);
    memset(&m_iTotalPending, 0,
           ((char *)(&m_pChunkOS + 1)) - (char *)&m_iTotalPending);
}


int  ProxyConn::begin()
{
    return 1;
}


int  ProxyConn::beginReqBody()
{
    return 1;
}


int ProxyConn::read(char *pBuf , int size)
{
    int len = m_pBufEnd - m_pBufBegin;
    if (len > 0)
    {
        if (len > size)
            len = size;
        memmove(pBuf, m_pBufBegin, len);
        m_pBufBegin += len;
        if (len >= size)
            return len;
        pBuf += len;
        size -= len;
    }
    int ret;
    if (m_ssl)
        ret = m_ssl->read(pBuf, size);
    else
        ret = ExtConn::read(pBuf, size);
    LS_DBG_L(this, "Read Response %d bytes", ret);
    if (m_ssl && ret < 0)
        errno = ECONNRESET;
    if (ret > 0)
    {
        markRespStarted();  //TLS reads bypass ExtConn::read()
        m_iRespRecv += ret;
        //::write( 1, pBuf, ret );
        len += ret;
        return len;
    }
    else if (len)
        return len;
    return ret;
}


int ProxyConn::readvSsl(const struct iovec *vector,
                        const struct iovec *pEnd)
{
    int total = 0;
    int ret;
    while (vector < pEnd)
    {
        ret = m_ssl->read((char *)vector->iov_base, vector->iov_len);
        if (ret > 0)
            total += ret;
        if (ret < 0)
            return LS_FAIL;
        if (ret < (int)vector->iov_len)
            break;
        ++vector;
    }
    return total;
}


int ProxyConn::readv(struct iovec *vector, int count)
{
    int len;
    int total = 0;
    const struct iovec *pEnd = vector + count;
    while ((len = m_pBufEnd - m_pBufBegin) > 0)
    {
        if (vector == pEnd)
            return total;
        if (len > (int)vector->iov_len)
            len = vector->iov_len;
        memmove(vector->iov_base, m_pBufBegin, len);
        m_pBufBegin += len;
        total += len;
        if (len == (int)vector->iov_len)
            ++vector;
        else
        {
            vector->iov_base = (char *)vector->iov_base + len;
            vector->iov_len -= len;
            break;
        }
    }
    int ret;
    if (m_ssl)
        ret = readvSsl(vector, pEnd);
    else
        ret = ExtConn::readv(vector, pEnd - vector);
    LS_DBG_L(this, "Read Response %d bytes", ret);
    if (ret > 0)
    {
//        int left = ret;
//        const struct iovec* pVec = vector;
//        while( left > 0 )
//        {
//            int writeLen = pVec->iov_len;
//            if ( writeLen > left )
//                writeLen = left;
//            ::write( 1, pVec->iov_base, writeLen );
//            ++pVec;
//            left -= writeLen;
//        }
        markRespStarted();  //TLS reads bypass ExtConn::readv()
        m_iRespRecv += ret;
        total += ret;
        return total;
    }
    else if (total)
        return total;
    return ret;
}


int ProxyConn::write(const char *pBuf, int size)
{
    int ret;
    if (m_ssl)
        ret = m_ssl->write(pBuf, size);
    else
        ret = EdStream::write(pBuf, size);
    return ret;
}


int ProxyConn::writev(const struct iovec *vector, int count)
{
    int ret;
    if (m_ssl)
        ret = m_ssl->writev(vector, count, NULL);
    else
        ret = EdStream::writev(vector, count);
    return ret;
}


int ProxyConn::doRead()
{
    int ret;
    LS_DBG_L(this, "ProxyConn::doRead()");
    if (m_ssl && !m_ssl->isConnected())
    {
        ret = connectSSL();
        if (ret != 1)
            return ret;
        return doWrite();
    }
    m_flag |= PCF_IN_DO_READ;
    ret = processResp();
    m_flag &= ~PCF_IN_DO_READ;
    if (getState() == ABORT)
    {
        HttpExtConnector *pHEC = getConnector();
        if (pHEC)
        {
            incReqProcessed();
            pHEC->endResponse(0, 0);
            return 0;
        }
    }
    return ret;
}



#define RESP_HEADER_BUF_SIZE 1460
int ProxyConn::processResp()
{
    HttpExtConnector *pHEC = getConnector();
    if (!pHEC)
    {
        errno = ECONNRESET;
        return LS_FAIL;
    }
    int len = 0;
    int ret = 0;
    int &respState = pHEC->getRespState();
    while(!(respState & 0xff))
    {
        char *p = HttpResourceManager::getGlobalBuf();
        const char *pBuf = p;
        if (m_ssl)
            len = m_ssl->read(p, RESP_HEADER_BUF_SIZE);
        else
            len = ExtConn::read(p, RESP_HEADER_BUF_SIZE);
        if (len <= 0)
            return len;
        markRespStarted();  //TLS reads bypass ExtConn::read()

        m_iRespHeaderRecv += len;
        m_iRespRecv += len;
        LS_DBG_L(this, "Read Response %d bytes", len);
        //debug code
        //::write( 1, pBuf, len );

        ret = pHEC->parseHeader(pBuf, len, 1);
        switch (ret)
        {
        case -2:
            LS_WARN(this, "Invalid Http response header, retry!");
            //debug code
            //::write( 1, pBuf, len );
            errno = ECONNRESET;
            //fall through
        case -1:
            return LS_FAIL;
        }
        if (respState & 0xff)
        {
            //debug code
            //::write(1, HttpResourceManager::getGlobalBuf(),
            //        pBuf - HttpResourceManager::getGlobalBuf() );
            if (respState & HEC_RESP_CONN_CLOSE)
                keepAliveOff();
            HttpReq *pReq = pHEC->getHttpSession()->getReq();
            if (pReq->noRespBody())
            {
                if (len == 0 && !isToClose()
                    && !(respState & HEC_RESP_CONN_CLOSE)
                    && hasPendingResponseData())
                    keepAliveOff();
                incReqProcessed();
                if (len > 0)
                    abort();
                else if (respState & HEC_RESP_CONN_CLOSE)
                    setState(CLOSING);
                else if (getState() == ABORT)
                    setState(PROCESSING);

                setInProcess(0);

                // RFC9110: HEAD requests MAY send Content-Length
                // This allows Docker registries to work behind litespeed proxy
                HttpResp *pResp = pHEC->getHttpSession()->getResp();
                if (pReq->getMethod() == HttpMethod::HTTP_HEAD &&
                    pReq->getStatusCode() == SC_200) {
                    pResp->appendContentLenHeader();
                }

                pHEC->endResponse(0, 0);
                return 0;
            }

            m_iRespBodySize = pHEC->getRespContentLen();
            LS_DBG_L(this, "Response body size of proxy reply is %lld",
                     (long long)m_iRespBodySize);
            if (m_iRespBodySize == LSI_BODY_SIZE_CHUNK)
                setupChunkIS();
            else if (!(respState & HEC_RESP_CONT_LEN))
                m_iRespBodySize = INT64_MAX;

            m_pBufBegin = pBuf;
            m_pBufEnd = pBuf + len;
            LS_DBG_M(this, "Process Response body %d bytes", len);
            break;
        }
    }
    return readRespBody();
}


int ProxyConn::readRespBody()
{
    HttpExtConnector *pHEC = getConnector();
    int ret = 0;
    size_t bufLen;
    if (!pHEC)
        return LS_FAIL;
    if (m_pChunkIS)
    {
        while (getState() != ABORT && !m_pChunkIS->eos())
        {
            char *pBuf = pHEC->getRespBuf(bufLen);
            if (!pBuf)
                return LS_FAIL;
            ret = m_pChunkIS->read(pBuf, bufLen);
            if (ret >= 0)
            {
                if (ret > 0)
                {
                    m_lLastRespRecvTime = time(NULL);
                    m_iRespBodyRecv += ret;
                    int ret1 = pHEC->processRespBodyData(pBuf, ret);
                    if (ret1 == -1)
                        ret = LS_FAIL;
                    if (ret > 1024 || (ret < (int)bufLen))
                        pHEC->flushResp();
                }
                if (!m_pChunkIS || m_pChunkIS->eos())
                {
                    ret = 0;
                    break;
                }
                else if (ret == 0 || !m_ssl)
                {
                    pHEC->flushResp();
                    return 0;
                }
            }
            else
            {
                if ((errno == ECONNRESET) && (getConnector()))
                {
                     pHEC->setAbort();
                     break;
                }
                return LS_FAIL;
            }
        }
    }
    else
    {
        while ((getState() != ABORT) && (m_iRespBodySize - m_iRespBodyRecv > 0))
        {
            char *pBuf = pHEC->getRespBuf(bufLen);
            if (!pBuf)
                return LS_FAIL;
            int64_t toRead = m_iRespBodySize - m_iRespBodyRecv;
            if (toRead > (int64_t)bufLen)
                toRead = bufLen ;
            ret = read(pBuf, toRead);
            if (ret > 0)
            {
                m_iRespBodyRecv += ret;
                pHEC->processRespBodyData(pBuf, ret);
                if (ret > 1024)
                    pHEC->flushResp();
                //if ( ret1 )
                //    return ret1;
                if (m_iRespBodySize - m_iRespBodyRecv <= 0)
                    break;
                if (ret < (int)toRead)
                {
                    pHEC->flushResp();
                    return 0;
                }
            }
            else
            {
                if (ret)
                {
                    if ((errno == ECONNRESET) && (getConnector()))
                    {
                        pHEC->setAbort();
                        break;
                    }
                }
                return ret;
            }
        }
    }
    if (!isToClose() && !(pHEC->getRespState() & HEC_RESP_CONN_CLOSE)
        && hasPendingResponseData())
    {
        LS_DBG_L(this, "Backend has pending data or a closed socket after "
                 "the response body; close the connection.");
        keepAliveOff();
    }
    incReqProcessed();
    if (pHEC->getRespState() & HEC_RESP_CONN_CLOSE)
        setState(CLOSING);

    setInProcess(0);
    pHEC->endResponse(0, 0);
    return ret;

}


bool ProxyConn::hasPendingResponseData()
{
    if ((m_pBufBegin && m_pBufEnd && m_pBufEnd > m_pBufBegin)
        || (m_pChunkIS && m_pChunkIS->getBufSize() > 0))
        return true;
    if (m_ssl && (!m_ssl->getSSL() || m_ssl->hasPendingIn()))
        return true;

    // TLS can have unread records on the socket as well as buffered input.
    // Conservatively close even if those records contain only TLS controls.
    char byte;
    int ret;
    do
    {
        ret = ::recv(getfd(), &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    }
    while (ret < 0 && errno == EINTR);
    return ret >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
}


void ProxyConn::setupChunkIS()
{
    assert(m_pChunkIS == NULL);
    m_pChunkIS = HttpResourceManager::getInstance().getChunkInputStream();
    m_pChunkIS->setStream(this);
    m_pChunkIS->open();
}


void ProxyConn::setupChunkOS()
{
    assert(m_pChunkOS == NULL);
    m_pChunkOS = HttpResourceManager::getInstance().getChunkOutputStream();
    m_pChunkOS->setStream(this);
    m_pChunkOS->open();
}


int ProxyConn::doError(int err)
{
    LS_DBG_L(this, "ProxyConn::doError()");
    if (getConnector())
    {
        int state = getConnector()->getState();
        if (!(state & (HEC_FWD_RESP_BODY | HEC_ABORT_REQUEST
                       | HEC_ERROR | HEC_COMPLETE)))
        {
            LS_DBG_L(this, "Proxy Peer closed connection, "
                     "try another connection!");
            connError(err);
            return 0;
        }
        if (!(state & HEC_COMPLETE))
            getConnector()->endResponse(SC_500, -1);
    }
    return 0;
}


int ProxyConn::addRequest(ExtRequest *pReq)
{
    assert(pReq);
    // Covers both pooled checkout and direct handoff to a queued request.
    // Check before reset() discards buffers and before sending request bytes.
    if (getState() == PROCESSING && hasPendingResponseData())
        close();
    setConnector((HttpExtConnector *)pReq);
    reset();
    m_lReqBeginTime = time(NULL);
    return 0;
}


ExtRequest *ProxyConn::getReq() const
{
    return getConnector();
}


int ProxyConn::removeRequest(ExtRequest *pReq)
{
    if (getConnector())
    {
        getConnector()->setProcessor(NULL);
        setConnector(NULL);
    }
    return 0;
}


int  ProxyConn::endOfReqBody()
{
    m_lReqSentTime = time(NULL);
    if (m_iTotalPending)
    {
        int ret = flush();
        if (ret)
            return ret;
    }
    if (m_pChunkOS)
    {
        LS_DBG_L(this, "endOfReqBody close Chunk OS");
        m_pChunkOS->close();
        int ret = m_pChunkOS->flush();
        if (ret)
            return ret;
    }
    suspendWrite();
    return 0;
}


int  ProxyConn::flush()
{
    if (m_iTotalPending)
    {
        int ret;
        ret = writev(m_iovec.get(), m_iovec.len());
        if (ret >= m_iTotalPending)
        {
            ret -= m_iTotalPending;
            m_iTotalPending = 0;
            m_iovec.clear();
        }
        else
        {
            if (ret > 0)
            {
                m_iTotalPending -= ret;
                m_iovec.finish(ret);
                return 1;
            }
            return LS_FAIL;
        }
    }
    return 0;
}


void ProxyConn::finishRecvBuf()
{
    //doRead();
}


void ProxyConn::cleanUp()
{
    setConnector(NULL);
    if (!m_lReqSentTime)
    {
        LS_DBG_L(this, "Request body was not completed, close.");
        close();
    }
    else if (!getWorker()->getConfigPointer()->isPersistConn())
    {
        LS_DBG_L(this, "Non-Persistent connection, close.");
        close();
    }

    reset();
    recycle();
}


int ProxyConn::onTimer()
{
//    if (!( getEvents() & POLLIN ))
//    {
//        LS_WARN( this, "Oops! POLLIN is turned off for this proxy connection,"
//                 " turn it on, this should never happen!!!!");
//        continueRead();
//    }
//    if (( m_iTotalPending > 0 )&& !( getEvents() & POLLOUT ))
//    {
//        LS_WARN( this, "Oops! POLLOUT is turned off while there is pending data,"
//                    " turn it on, this should never happen!!!!");
//        continueWrite();
//    }
    if (m_lLastRespRecvTime)
    {
        long tm = time(NULL);
        long delta = tm - m_lLastRespRecvTime;
        if ((delta > getWorker()->getTimeout()) && (m_iRespBodyRecv))
        {
            if (m_pChunkIS)
            {
                LS_INFO(this, "Timeout, partial chunk encoded body received,"
                        " received: %lld, chunk len: %d, remain: %d!",
                        (long long)m_iRespBodyRecv, m_pChunkIS->getChunkLen(),
                        m_pChunkIS->getChunkRemain());
            }
            else
                LS_INFO(this, "Timeout, partial response body received,"
                        " body len: %lld, received: %lld!",
                        (long long)m_iRespBodySize, (long long)m_iRespBodyRecv);
            setState(ABORT);
            getConnector()->endResponse(0, 0);
            return 0;
        }
        else if ((m_pChunkIS) && (!m_pChunkIS->getChunkLen()) && (delta > 1))
        {
            if ((getConnector()))
            {
                LS_DBG_L(this, "Missing trailing CRLF in Chunked Encoding,"
                         " remain: %d!", m_pChunkIS->getChunkRemain());
//                const char * p = m_pChunkIS->getLastBytes();
//                LS_INFO(this,
//                        "Last 8 bytes are: %#x %#x %#x %#x %#x %#x %#x %#x",
//                        p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
//                HttpReq * pReq = getConnector()->getHttpSession()->getReq();
//                pReq->dumpHeader();

                setState(CLOSING);
                getConnector()->endResponse(0, 0);
                return 0;
            }
        }
    }

    return ExtConn::onTimer();
}


bool ProxyConn::wantRead()
{
    return false;
}


bool ProxyConn::wantWrite()
{
    return false;
}


int  ProxyConn::readResp(char *pBuf, int size)
{
    return 0;
}


void ProxyConn::dump()
{
    LS_INFO(this,
            "Proxy connection state: %d, watching event: %d, "
            "Request header:%d, body:%lld, sent:%lld, "
            "Response header: %d, total: %d bytes received in %ld seconds,"
            "Total processing time: %ld.",
            getState(), getEvents(), m_iReqHeaderSize,
            (long long)m_iReqBodySize, (long long)m_iReqTotalSent,
            m_iRespHeaderRecv, m_iRespRecv,
            (m_lReqSentTime) ? time(NULL) - m_lReqSentTime : 0,
            time(NULL) - m_lReqBeginTime);
}


void ProxyConn::continueRead()
{
    LS_DBG_L(getLogger(), "[%s] ProxyConn::continueRead(), fd: %d", getLogId(), getfd());
    EdStream::continueRead();
    if (m_ssl && m_ssl->isConnected() && m_ssl->hasPendingIn())
    {
        if (!isInDoRead())
            doRead();
    }
}
