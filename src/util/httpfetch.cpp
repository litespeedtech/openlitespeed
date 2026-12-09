/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013  LiteSpeed Technologies, Inc.                        *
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
#include "httpfetch.h"
#include <adns/adns.h>
#include <log4cxx/logger.h>
#include <socket/coresocket.h>
#include <socket/gsockaddr.h>
#include <sslpp/sslcontext.h>
#include <sslpp/sslerror.h>
#include <sslpp/sslutil.h>
#include <util/autobuf.h>
#include <util/vmembuf.h>
#include <util/ni_fio.h>
#include <util/ssnprintf.h>
#include "stringtool.h"

#include <assert.h>
#if __cplusplus <= 199711L && !defined(static_assert)
#define static_assert(a, b) _Static_assert(a, b)
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/time.h>

static int HttpFetchCounter = 0;

static const char *s_error_str[] =
{
    "DNS Failure",
    "Connection Failure",
    "Connection Timedout",
    "Socket Error",
    "SSL handshake failure",
    "SSL certificate verification failure",
    "SSL Domain mismatch",
    "HTTP send request header failure",
    "HTTP send request body failure",
    "HTTP protocol error ",
    "HTTP receive response failure",
    "Fetch is cancelled",
};


const char *HttpFetch::getErrorStr(int error_code)
{
    if (error_code == 0)
        return "Succeed";
    if (error_code < ERROR_DNS_FAILURE || error_code > ERROR_CANCELED)
        return "Unknown";
    return s_error_str[error_code - ERROR_DNS_FAILURE];
}


HttpFetch::HttpFetch()
    : m_pBuf(NULL)
    , m_fdHttp(-1)
    , m_statusCode(0)
    , m_pReqBuf(NULL)
    , m_reqBufLen(0)
    , m_reqSent(0)
    , m_pExtraReqHdrs(NULL)
    , m_reqHeaderLen(0)
    , m_connTimeout(10)
    , m_iHostLen(0)
    , m_iAuthorityLen(0)
    , m_pollEvents(0)
    , m_reqState(STATE_NOT_INUSE)
    , m_nonblocking(MODE_BLOCKING)
    , m_enableDriver(0)
    , m_iEnableDebug(0)
    , m_iSsl(0)
    , m_iVerifyCert(1)
    , m_iHostOffset(0)
    , m_family(PF_INET)
    , m_pReqBody(NULL)
    , m_reqBodyLen(0)
    , m_respBodyLen(-1)
    , m_pRespContentType(NULL)
    , m_respBodyRcvd(0)
    , m_psProxyServerAddr(NULL)
    , m_pServerAddr(NULL)
    , m_pAdnsReq(NULL)
    , m_callback(NULL)
    , m_callbackArg(NULL)
    , m_pHttpFetchDriver(NULL)
    , m_iTimeoutSec(-1)
    , m_iReqInited(0)
{
    m_tmStart.tv_sec = 0;
    m_tmStart.tv_usec = 0;
    m_nslookup_time = -1;
    m_conn_time = -1;
    m_req_time = -1;

    m_pLogger = log4cxx::Logger::getRootLogger();
    m_iLoggerId = HttpFetchCounter ++;
    //m_pLogger->info( "HttpFetch[%d]::HttpFetch()", getLoggerId() );
}


HttpFetch::~HttpFetch()
{
    closeConnection();
    if (m_pBuf)
        delete m_pBuf;
    if (m_pReqBuf)
        free(m_pReqBuf);
    if (m_pExtraReqHdrs)
        free(m_pExtraReqHdrs);
    if (m_pRespContentType)
        free(m_pRespContentType);

    if (m_pAdnsReq)
    {
        setAdnsReq(NULL);
    }
    if (m_psProxyServerAddr)
        free(m_psProxyServerAddr);
    if (m_pServerAddr)
        delete m_pServerAddr;
    if (m_pHttpFetchDriver)
        delete m_pHttpFetchDriver;
    m_respHeaders.release_objects();
    if (m_ssl.getSSL())
        m_ssl.release();
}


void HttpFetch::writeLog(const char *s)
{   m_pLogger->info("HttpFetch[%d]: %s", getLoggerId(), s); }


void HttpFetch::setAdnsReq(AdnsReq *req)
{
    if (m_pAdnsReq == req)
        return;
    if (m_pAdnsReq)
    {
        m_pAdnsReq->setCallback(NULL);
        Adns::release(m_pAdnsReq);
    }
    if (req)
        req->incRefCount();
    m_pAdnsReq = req;
}


void HttpFetch::releaseResult()
{
    if (m_pBuf)
    {
        m_pBuf->close();
        delete m_pBuf;
        m_pBuf = NULL;
    }
    if (m_pRespContentType)
    {
        free(m_pRespContentType);
        m_pRespContentType = NULL;
    }
    m_respBodyLen = -1;
    m_respHeaders.release_objects();

}


void HttpFetch::reset()
{
    closeConnection();
    if (m_pReqBuf)
    {
        free(m_pReqBuf);
        m_pReqBuf = NULL;
    }
    if (m_pExtraReqHdrs)
    {
        free(m_pExtraReqHdrs);
        m_pExtraReqHdrs = NULL;
    }
    if (m_pAdnsReq)
    {
        setAdnsReq(NULL);
    }
    releaseResult();
    m_reqState      = STATE_NOT_INUSE;
    m_statusCode    = 0;
    m_reqBufLen     = 0;
    m_reqSent       = 0;
    m_reqHeaderLen  = 0;
    m_iHostLen      = 0;
    m_iAuthorityLen = 0;
    m_iHostOffset   = 0;
    m_reqBodyLen    = 0;
    m_iReqInited    = 0;
    m_tmStart.tv_sec = 0;
    m_tmStart.tv_usec = 0;
    m_nslookup_time = -1;
    m_conn_time = -1;
    m_req_time = -1;
    if (m_pServerAddr)
    {
        delete m_pServerAddr;
        m_pServerAddr = NULL;
    }
    if (m_ssl.getSSL())
        m_ssl.release();
}


int HttpFetch::allocateBuf(const char *pSaveFile)
{
    int ret;
    if (m_pBuf != NULL)
        delete m_pBuf;
    m_pBuf = new VMemBuf();
    if (!m_pBuf)
        return -1;
    if (pSaveFile)
    {
        ret = m_pBuf->set(pSaveFile, 8192);
        if (ret == 0)
        {
            if (m_iEnableDebug)
                m_pLogger->info("HttpFetch[%d]::allocateBuf File %s created.",
                                 getLoggerId(), pSaveFile);
        }
        else
            m_pLogger->error("HttpFetch[%d]::failed to create file %s: %s.",
                             getLoggerId(), pSaveFile, strerror(errno));
    }
    else
        ret = m_pBuf->set(VMBUF_ANON_MAP, 8192);
    return ret;

}


int HttpFetch::initReq(const char *pURL, const char *pBody, int bodyLen,
                       const char *pSaveFile, const char *pContentType)
{
    if (m_iReqInited)
        return 0;
    m_iReqInited = 1;

    if (m_fdHttp != -1)
        return -1;

    m_pReqBody = pBody;
    if (m_pReqBody && bodyLen > 0)
    {
        m_reqBodyLen = bodyLen;
        if (buildReq("POST", pURL, pContentType) == -1)
            return -1;
    }
    else
    {
        m_reqBodyLen = 0;
        if (buildReq("GET", pURL) == -1)
            return -1;
    }

    if (allocateBuf(pSaveFile) == -1)
        return -1;
    if (m_iEnableDebug)
        m_pLogger->info("HttpFetch[%d]::intiReq url=%s", getLoggerId(), pURL);
    return 0;
}


int HttpFetch::asyncDnsLookupCb(void *arg, const long lParam, void *pParam)
{
    //fprintf(stderr, "asyncDnsLookupCb for %p\n", arg);
    HttpFetch *pFetch = (HttpFetch *)arg;
    if (!pFetch)
        return 0;
    //NOTE: pFetch->m_pAdnsReq could be NULL if callback is invoked within
    //  Adns::getHostByName() -> checkDnsEvents()
    //  m_pAdnsReq was not set yet as it is set when getHostByName() return

    Adns::setResult(pFetch->m_pServerAddr->get(), pParam, lParam);
    LS_DBG(pFetch->m_pLogger, "[HttpFetch] [%d]: asyncDnsLookupCb '%s', "
            "reqState: %d, %p, %ld",
            pFetch->getLoggerId(), pFetch->m_pAdnsReq->getName(),
            pFetch->m_reqState, pParam, lParam);
    pFetch->setAdnsReq(NULL);

    if (lParam > 0)
    {
        pFetch->startProcess();
    }
    else
        pFetch->endReq(ERROR_DNS_FAILURE);

    return 0;
}


int HttpFetch::startDnsLookup(const char *addrServer)
{
    m_reqState = STATE_DNS;
    if (m_pServerAddr)
        delete m_pServerAddr;
    m_pServerAddr = new GSockAddr();
    int flag = NO_ANY;
    int ret;
    gettimeofday(&m_tmStart, NULL);
    if (!m_nonblocking || m_nonblocking == MODE_NON_BLOCKING_SYNC_DNS)
    {
        flag |= DO_NSLOOKUP_DIRECT;
        ret = m_pServerAddr->set(m_family, addrServer, flag);
    }
    else
    {
        AdnsReq *req = NULL;
        ret = m_pServerAddr->asyncSet(m_family, addrServer, flag,
                                      asyncDnsLookupCb, this, &req);
        LS_DBG(m_pLogger, "[HttpFetch] [%d]: Async DNS lookup '%s' with flag:%d return %d",
               getLoggerId(), addrServer, flag, ret);
        if (req)
        {
            if (m_reqState != STATE_DNS)
            {
                LS_DBG(m_pLogger, "[HttpFetch] [%d]: Async DNS lookup '%s', "
                       "reqState: %d, asyncDnsLookupCb called, release AdnsReq %p",
                        getLoggerId(), addrServer, m_reqState, m_pAdnsReq);
                return 0;
            }
            setAdnsReq(req);
            //fprintf(stderr, "create AdnsReq %p for HttpFetch: %p\n",
            //        m_pAdnsReq, this);
        }
    }
    if (ret == 0)
        return startProcess();
    else if (ret == -1)
        endReq(ERROR_DNS_FAILURE);

    return ret;
}


enum fetch_ca_status
{
    FETCH_CA_UNINITIALIZED,
    FETCH_CA_READY,
    FETCH_CA_NOT_FOUND,
    FETCH_CA_LOAD_FAILED,
};


static SSL *getSslContext(int *pCaStatus)
{
    static SslContext *s_pFetchCtx = NULL;
    static int s_iCaStatus = FETCH_CA_UNINITIALIZED;
    if (!s_pFetchCtx)
    {
        s_pFetchCtx = new SslContext();
        if (s_pFetchCtx)
        {
            s_pFetchCtx->enableClientSessionReuse();
            s_pFetchCtx->setRenegProtect(0);
            //NOTE: Turn off TLSv13 for now, need to figure out 0-RTT
            s_pFetchCtx->setProtocol(14);
            //s_pFetchCtx->setCipherList();

            const char *pCAFile = SslUtil::getVerifyCAFile();
            const char *pCAPath = SslUtil::getVerifyCAPath();
            if (!pCAFile && !pCAPath)
                s_iCaStatus = FETCH_CA_NOT_FOUND;
            else if (SSL_CTX_load_verify_locations(s_pFetchCtx->get(),
                                                   pCAFile, pCAPath) == 1)
                s_iCaStatus = FETCH_CA_READY;
            else
            {
                s_iCaStatus = FETCH_CA_LOAD_FAILED;
                ERR_clear_error();
            }
        }
        else
            return NULL;
    }
    *pCaStatus = s_iCaStatus;
    return s_pFetchCtx->newSSL();
}


void HttpFetch::setSSLAgain()
{
    if (m_ssl.wantRead())
    {
        m_pollEvents = POLLIN;
        if (m_pHttpFetchDriver)
            m_pHttpFetchDriver->switchWriteToRead();
    }
    if (m_ssl.wantWrite())
    {
        m_pollEvents = POLLOUT;
        if (m_pHttpFetchDriver)
            m_pHttpFetchDriver->switchReadToWrite();
    }
}


X509 *HttpFetch::getSslCert() const
{
    if (m_ssl.getSSL())
        return SSL_get_peer_certificate(m_ssl.getSSL());
    return NULL;
}


int HttpFetch::verifyDomain()
{
    X509 *pCert = SSL_get_peer_certificate(m_ssl.getSSL());
    if (!pCert)
        return -1;

    char *pHost = m_achHost + m_iHostOffset;
    char ch = pHost[m_iHostLen];
    unsigned char ip[sizeof(struct in6_addr)];
    int ret;

    pHost[m_iHostLen] = 0;
    if (inet_pton(AF_INET, pHost, ip) == 1)
        ret = X509_check_ip(pCert, ip, sizeof(struct in_addr), 0);
    else if (inet_pton(AF_INET6, pHost, ip) == 1)
        ret = X509_check_ip(pCert, ip, sizeof(struct in6_addr), 0);
    else
        ret = X509_check_host(pCert, pHost, m_iHostLen,
                              X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS, NULL);
    pHost[m_iHostLen] = ch;
    X509_free(pCert);
    return ret == 1 ? 0 : -1;
}


int HttpFetch::connectSSL()
{
    int ret;
    if (!m_ssl.getSSL())
    {
        int caStatus;
        m_ssl.setSSL(getSslContext(&caStatus));
        if (!m_ssl.getSSL())
            return LS_FAIL;
        m_ssl.setfd(m_fdHttp);
        if (m_iVerifyCert)
        {
            if (caStatus != FETCH_CA_READY)
            {
                if (caStatus == FETCH_CA_NOT_FOUND)
                    LS_ERROR(m_pLogger, "HttpFetch[%d]:: [SSL] No supported "
                             "system CA store was found.", getLoggerId());
                else
                    LS_ERROR(m_pLogger, "HttpFetch[%d]:: [SSL] Failed to "
                             "load system CA file '%s' and path '%s'.",
                             getLoggerId(),
                             SslUtil::getVerifyCAFile()
                                 ? SslUtil::getVerifyCAFile() : "(none)",
                             SslUtil::getVerifyCAPath()
                                 ? SslUtil::getVerifyCAPath() : "(none)");
                endReq(ERROR_SSL_CERT_VERIFY);
                return ERROR_SSL_CERT_VERIFY;
            }
            SSL_set_verify(m_ssl.getSSL(),
                           SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
        }
        char *pHost = m_achHost + m_iHostOffset;
        char ch = pHost[m_iHostLen];
        pHost[m_iHostLen] = 0;
        m_ssl.setTlsExtHostName(pHost);
        pHost[m_iHostLen] = ch;
        m_ssl.tryReuseCachedSession(m_achHost, m_iAuthorityLen);
    }
    if ((ret = pollEvent(m_pollEvents, m_connTimeout)) != 1)
    {
        closeConnection();
        m_reqState = STATE_ERROR;
        m_statusCode = ERROR_CONN_TIMEOUT;
        endReq(ERROR_CONN_TIMEOUT);
        return ERROR_CONN_TIMEOUT;
    }
    ret = m_ssl.connect();
    int verifyOk;
    switch (ret)
    {
    case 0:
        setSSLAgain();
        break;
    case 1:
        if (m_iVerifyCert
            && (!(verifyOk = m_ssl.isVerifyOk()) || (verifyDomain() == -1)))
        {
            if (!verifyOk)
                ret = ERROR_SSL_CERT_VERIFY;
            else
                ret = ERROR_SSL_UNMATCH_DOMAIN;
            LS_ERROR(m_pLogger, "HttpFetch[%d]:: [SSL] Verify failed.",
                getLoggerId());
            endReq(ret);
            break;
        }
        LS_DBG_M(m_pLogger, "HttpFetch[%d]:: [SSL] connected, session reuse: %d",
                 getLoggerId(), m_ssl.isSessionReused());
        m_pollEvents = POLLOUT;
        break;
    default:
        if (m_iVerifyCert && !m_ssl.isVerifyOk())
        {
            ret = ERROR_SSL_CERT_VERIFY;
            LS_ERROR(m_pLogger, "HttpFetch[%d]:: SSL Verify failed.",
                     getLoggerId());
            endReq(ret);
        }
        else if (errno == EIO || errno == ECONNRESET)
        {
            LS_ERROR(m_pLogger, "HttpFetch[%d]:: SSL_connect() failed!: errno: %d,  %s",
                    getLoggerId(), errno, SslError().what());
            ret = ERROR_SOCKET_ERROR;
            endReq(ERROR_SOCKET_ERROR);
        }
        break;
    }

    return ret;
}


int HttpFetch::startReq(const char *pURL, int nonblock, int enableDriver,
                        const char *pBody, int bodyLen, const char *pSaveFile,
                        const char *pContentType, const char *addrServer)
{
    if (initReq(pURL, pBody, bodyLen, pSaveFile, pContentType) != 0)
        return -1;
    m_nonblocking = (enum mode)nonblock;
    m_enableDriver = (enableDriver || nonblock);

    if (m_pServerAddr)
        return startReq(pURL, nonblock, enableDriver, pBody, bodyLen, pSaveFile,
                        pContentType, *m_pServerAddr);
    if (m_iEnableDebug)
        m_pLogger->info("HttpFetch[%d]:: Host is [%s]", getLoggerId(), m_achHost);

    if (addrServer == NULL)
        addrServer = m_achHost;
    return startDnsLookup(addrServer);
}


int HttpFetch::startReq(const char *pURL, int nonblock, int enableDriver,
                        const char *pBody, int bodyLen, const char *pSaveFile,
                        const char *pContentType, const GSockAddr &sockAddr)
{
    if (initReq(pURL, pBody, bodyLen, pSaveFile, pContentType) != 0)
        return -1;
    m_nonblocking = (enum mode)nonblock;
    m_enableDriver = (enableDriver || nonblock);

    if(m_pServerAddr != &sockAddr )
    {
        if (m_pServerAddr)
            delete m_pServerAddr;
        m_pServerAddr = new GSockAddr(sockAddr);
    }
    return startProcess();
}


int HttpFetch::startProcess()
{
    if (m_enableDriver && NULL == m_pHttpFetchDriver)
        m_pHttpFetchDriver = new HttpFetchDriver(this);
    if (m_iTimeoutSec <= 0)
        m_iTimeoutSec = 60;
    if (m_tmStart.tv_sec != 0)
    {
        timeval tv;
        gettimeofday(&tv, NULL);
        uint64_t us = (tv.tv_sec - m_tmStart.tv_sec) * 1000000 +
                      (tv.tv_usec - m_tmStart.tv_usec);
        m_nslookup_time = us / 100;   //in unit of 1/10 of millisecond.
        memcpy(&m_tmStart, &tv, sizeof(tv));
     }
    else
    {
        gettimeofday(&m_tmStart, NULL);
    }
    m_conn_time = -1;
    return startProcessReq(*m_pServerAddr);

}


int HttpFetch::buildReq(const char *pMethod, const char *pURL,
                        const char  *pContentType)
{
    int len = strlen(pURL) + 200 + m_reqHeaderLen;
    int extraLen = m_reqHeaderLen;
    char *pReqBuf;
    const char *pURI;
    if ((strncasecmp(pURL, "http://", 7) != 0) &&
        (strncasecmp(pURL, "https://", 8) != 0))
        return -1;
    if (pContentType == NULL)
        pContentType = "application/x-www-form-urlencoded";
    const char *p = pURL + 7;
    m_iSsl = (*(pURL + 4) != ':');
    if (m_iSsl)
    {
        ++p;
    }
    pURI = strchr(p, '/');
    if (!pURI)
        return -1;
    if (pURI - p > 250)
        return -1;
    int authorityLen = pURI - p;
    m_iAuthorityLen = authorityLen;
    memcpy(m_achHost, p, authorityLen);
    m_achHost[authorityLen] = 0;
    if (authorityLen == 0)
        return -1;

    const char *pPort = NULL;
    m_iHostOffset = 0;
    m_iHostLen = authorityLen;
    if (m_achHost[0] == '[')
    {
        const char *pClose = (const char *)memchr(m_achHost, ']', authorityLen);
        if (!pClose || pClose == m_achHost + 1
            || (pClose[1] && pClose[1] != ':'))
            return -1;
        m_iHostOffset = 1;
        m_iHostLen = pClose - m_achHost - 1;
        if (pClose[1] == ':')
            pPort = pClose + 1;
    }
    else
    {
        pPort = (const char *)memchr(m_achHost, ':', authorityLen);
        if (pPort)
        {
            if (memchr(pPort + 1, ':',
                       authorityLen - (pPort - m_achHost) - 1))
                return -1;
            m_iHostLen = pPort - m_achHost;
        }
    }
    if (m_iHostLen == 0)
        return -1;
    if (m_reqBufLen < len)
    {
        pReqBuf = (char *)realloc(m_pReqBuf, len);
        if (pReqBuf == NULL)
            return -1;
        m_reqBufLen = len;
        m_pReqBuf = pReqBuf;
    }
    int uri_len = strlen(pURI);
    if (uri_len > 7 && strncasecmp(pURI + uri_len - 7, "#[IPv6]", 7) == 0)
    {
        m_family = PF_INET6;
        uri_len -= 7;
    }
    m_reqHeaderLen = lsnprintf(m_pReqBuf, len,
                                   "%s %.*s HTTP/1.0\r\n"
                                   "Host: %s\r\n"
                                   "Connection: Close\r\n",
                                   pMethod, uri_len, pURI, m_achHost
                                  );
    if (m_pExtraReqHdrs != NULL)
    {
        int trim = 0;
        if (extraLen >= 2
                && *(m_pExtraReqHdrs + extraLen - 2) == '\r'
                && *(m_pExtraReqHdrs + extraLen - 1) == '\n')
            trim = 2;

        m_reqHeaderLen += lsnprintf(m_pReqBuf + m_reqHeaderLen,
                                    len - m_reqHeaderLen,
                                    "%.*s\r\n",
                                    extraLen - trim, m_pExtraReqHdrs);
    }
    if (m_reqBodyLen > 0)
    {
        m_reqHeaderLen += lsnprintf(m_pReqBuf + m_reqHeaderLen,
                                        len - m_reqHeaderLen,
                                        "Content-Type: %s\r\n"
                                        "Content-Length: %lld\r\n",
                                        pContentType,
                                        (long long)m_reqBodyLen);
    }
    strcpy(m_pReqBuf + m_reqHeaderLen, "\r\n");
    if (!pPort)
        lstrncat(m_achHost, (m_iSsl ? ":443" : ":80"), sizeof(m_achHost));
    m_reqHeaderLen += 2;
    m_reqSent = 0;
    if (m_iEnableDebug)
        m_pLogger->info("HttpFetch[%d]::buildReq Host=%s [0]", getLoggerId(),
                        m_achHost);
    return 0;

}


int HttpFetch::pollEvent(int evt, int timeoutSecs)
{
    struct pollfd  pfd;
    pfd.events = evt;
    pfd.fd = m_fdHttp;
    pfd.revents = 0;

    return poll(&pfd, 1, timeoutSecs * 1000);

}


void HttpFetch::updateConnectTime()
{
    timeval tv;
    gettimeofday(&tv, NULL);
    unsigned long us = (tv.tv_sec - m_tmStart.tv_sec) * 1000000 +
                    (tv.tv_usec - m_tmStart.tv_usec);
    m_conn_time = us / 10;   //in unit of 1/100 of millisecond.
}


int HttpFetch::startProcessReq(const GSockAddr &sockAddr)
{
    m_reqState = STATE_CONNECTING;
    m_pollEvents = POLLIN | POLLOUT;
    if (m_iEnableDebug)
        m_pLogger->info("HttpFetch[%d]::startProcessReq sockAddr=%s",
                         getLoggerId(), sockAddr.toString());
    int ret = CoreSocket::connect(sockAddr, O_NONBLOCK, &m_fdHttp);
    if (m_fdHttp == -1)
        return -1;
    ::fcntl(m_fdHttp, F_SETFD, FD_CLOEXEC);
    startDriver();

    if (!m_nonblocking)
    {
        if ((ret = pollEvent(m_pollEvents, m_connTimeout)) != 1)
        {
            closeConnection();
            m_reqState = STATE_ERROR;
            m_statusCode = ERROR_CONN_TIMEOUT;
            return ERROR_CONN_TIMEOUT;
        }
        else
        {
            int error;
            socklen_t len = sizeof(int);
            ret = getsockopt(m_fdHttp, SOL_SOCKET, SO_ERROR, &error, &len);
            if ((ret == -1) || (error != 0))
            {
                if (ret != -1)
                    errno = error;
                endReq(ERROR_CONN_FAILURE);
                return -1;
            }
        }
//         int val = fcntl(m_fdHttp, F_GETFL, 0);
//         fcntl(m_fdHttp, F_SETFL, val & (~O_NONBLOCK));
    }
    if (ret == 0)
    {
        updateConnectTime();
        m_reqState = STATE_CONNECTED; //connected, sending request header
        if (m_nonblocking == MODE_TEST_CONNECT)
        {
            closeConnection();
            return -1;
        }
        ret = sendReq();
    }
    else
    {
        m_reqState = STATE_CONNECTING; //connecting
        ret = 0;
    }
    if (m_iEnableDebug)
        m_pLogger->info("HttpFetch[%d]::startProcessReq ret=%d state=%d",
                         getLoggerId(), ret, m_reqState);
    return ret;
}


short HttpFetch::getPollEvent() const
{
    if (m_reqState <= STATE_SENT_REQ_HEADER)
        return POLLOUT;
    else
        return POLLIN;
}


int HttpFetch::sendReq()
{
    int error;
    int ret = 0;
    switch (m_reqState)
    {
    case STATE_CONNECTING: //connecting
        {
            if ((ret = pollEvent(m_pollEvents, m_connTimeout)) != 1)
            {
                closeConnection();
                m_reqState = STATE_ERROR;
                m_statusCode = ERROR_CONN_TIMEOUT;
                return ERROR_CONN_TIMEOUT;
            }
            socklen_t len = sizeof(int);
            ret = getsockopt(m_fdHttp, SOL_SOCKET, SO_ERROR, &error, &len);
        }
        if ((ret == -1) || (error != 0))
        {
            if (ret != -1)
                errno = error;
            endReq(ERROR_CONN_FAILURE);
            return -1;
        }
        updateConnectTime();
        m_reqState = STATE_CONNECTED;
        if (m_nonblocking == MODE_TEST_CONNECT)
        {
            closeConnection();
            return -1;
        }

    //fall through
    case STATE_CONNECTED:
        if ((m_iSsl) && (!m_ssl.isConnected()))
        {
            ret = connectSSL();
            if (ret != 1)
                return ret;
        }
        if (m_iSsl)
            ret = m_ssl.write(m_pReqBuf + m_reqSent,
                            m_reqHeaderLen - m_reqSent);
        else
            ret = ::nio_write(m_fdHttp, m_pReqBuf + m_reqSent,
                            m_reqHeaderLen - m_reqSent);
        //write( 1, m_pReqBuf + m_reqSent, m_reqHeaderLen - m_reqSent );
        if (m_iEnableDebug)
            m_pLogger->info("HttpFetch[%d]::sendReq::nio_write fd=%d len=%d [%d - %d] ret=%d",
                             getLoggerId(), m_fdHttp,
                             m_reqHeaderLen - m_reqSent, m_reqHeaderLen, m_reqSent, ret);
        if (ret > 0)
            m_reqSent += ret;
        else if (ret == -1)
        {
            if (errno != EAGAIN)
            {
                endReq(ERROR_HTTP_SEND_REQ_HEADER_FAILURE);
                return -1;
            }
        }
        if (m_reqSent >= m_reqHeaderLen)
        {
            m_reqState = STATE_SENT_REQ_HEADER;
            m_pollEvents = POLLOUT;
            m_reqSent = 0;
        }
        else
            break;
    //fall through

    case STATE_RCVD_STATUS:
    case STATE_RCVD_RESP_HEADER:
    case STATE_RCVD_RESP_BODY:
        //NOTE: if server send response before request body finishs, the state could be
        //     updated to process response, it is not optimum, but without bigger change
        //     we can try continue to finish request body.

        // fall through
    case STATE_SENT_REQ_HEADER: //send request body
        if (m_reqBodyLen)
        {
            if (m_reqSent < m_reqBodyLen)
            {
                if (m_iSsl)
                    ret = m_ssl.write(m_pReqBody + m_reqSent,
                                  m_reqBodyLen - m_reqSent);
                else
                    ret = ::nio_write(m_fdHttp, m_pReqBody + m_reqSent,
                                  m_reqBodyLen - m_reqSent);
                //write( 1, m_pReqBody + m_reqSent, m_reqBodyLen - m_reqSent );
                if (ret == -1)
                {
                    if (errno != EAGAIN)
                    {
                        endReq(ERROR_HTTP_SEND_REQ_BODY_FAILURE);
                    }
                    return -1;
                }
                if (ret > 0)
                    m_reqSent += ret;
                if (m_reqSent < m_reqBodyLen)
                    break;
            }
        }
        m_resHeaderBuf.clear();
        if (m_reqState == STATE_SENT_REQ_HEADER)
            m_reqState = STATE_SENT_REQ_BODY;
        m_pollEvents = POLLIN;
        if (m_pHttpFetchDriver)
            m_pHttpFetchDriver->switchWriteToRead();
        break;
    default:
        if (m_iEnableDebug)
            m_pLogger->info("HttpFetch[%d]::sendReq() in unhandled state: %d",
                            getLoggerId(), m_reqState);
        break;
    }
    if ((ret == -1) && (errno != EAGAIN))
        return -1;
    return 0;
}


int HttpFetch::getLine(char *&p, char *pEnd,
                       char *&pLineBegin, char *&pLineEnd)
{
    int ret = 0;
    pLineBegin = NULL;
    pLineEnd = (char *)memchr(p, '\n', pEnd - p);
    if (!pLineEnd)
    {
        if (pEnd - p + m_resHeaderBuf.size() < 8192)
        {
            m_resHeaderBuf.append(p, pEnd - p);
        }
        else
            ret = -1;
        p = pEnd;
    }
    else
    {
        if (m_resHeaderBuf.size() == 0)
        {
            pLineBegin = p;
            p = pLineEnd + 1;
            if (m_iEnableDebug)
                m_pLogger->info("HttpFetch[%d] pLineBegin: %p, pLineEnd: %p",
                                getLoggerId(), pLineBegin, pLineEnd);

        }
        else
        {
            if (pLineEnd - p + m_resHeaderBuf.size() < 8192)
            {
                m_resHeaderBuf.append(p, pLineEnd - p + 1);
                p = pLineEnd + 1;
                pLineBegin = m_resHeaderBuf.begin();
                pLineEnd = m_resHeaderBuf.end() - 1;
                m_resHeaderBuf.clear();
                if (m_iEnableDebug)
                    m_pLogger->info("HttpFetch[%d] Combined pLineBegin: %p, pLineEnd: %p",
                                    getLoggerId(), pLineBegin, pLineEnd);
            }
            else
            {
                if (m_iEnableDebug)
                    m_pLogger->info("HttpFetch[%d] line too long, fail request.",
                                    getLoggerId());
                ret = -1;
                p = pEnd;
            }
        }
        if (pLineBegin)
        {
            if (pLineEnd > pLineBegin && *(pLineEnd - 1) == '\r')
                --pLineEnd;
            *pLineEnd = 0;
        }
    }
    return ret;
}


void HttpFetch::addRespHeader(char *pLineBegin, char *pLineEnd)
{
    char *p = (char *)memchr(pLineBegin, ':', pLineEnd - pLineBegin);
    if (!p)
        return;
    char *pVal = p + 1;
    while(p > pLineBegin && isspace(*(p - 1)))
        --p;
    *p = 0;

    while(pVal < pLineEnd && isspace(*pVal))
        ++pVal;

    if (pVal == pLineEnd)
        return;
    int n = p - pLineBegin;
    StringTool::strnlower(pLineBegin, pLineBegin, n);
    m_respHeaders.insert_update(pLineBegin, pVal);
}


const char *HttpFetch::getRespHeader(const char *pName) const
{
    StrStrHashMap::iterator iter = m_respHeaders.find(pName);
    if (iter != m_respHeaders.end())
        return iter.second()->str2.c_str();
    return NULL;
}


int HttpFetch::saveRespBody(const char *buf, size_t len)
{
    int ret;
    if (m_pBuf->getfd() != -1)
        ret = write(m_pBuf->getfd(), buf, len);
    else
        ret = m_pBuf->write(buf, len);
    if (ret < (int)len)
    {
        if (m_iEnableDebug)
            m_pLogger->info("HttpFetch[%d]::failed to save response body %zd "
                            "byes, fd=%d, ret=%d, errno=%d", getLoggerId(), len,
                            m_pBuf->getfd(), ret, errno);
    }
    return ret;
}


int HttpFetch::recvResp()
{
    int ret = 0;
    int len;
    int save_errno;
    char *p;
    char *pEnd;
    char *pLineBegin;
    char *pLineEnd;
    AutoBuf buf(8192);
    if ((m_iSsl) && (!m_ssl.isConnected()))
    {
        ret = connectSSL();
        if (ret != 1)
            return ret;
        m_pollEvents |= POLLOUT;
        if (m_pHttpFetchDriver)
            m_pHttpFetchDriver->continueWrite();
        return 0;
    }
    while (m_statusCode >= 0)
    {
        if (m_nonblocking)
        {
            ret = pollEvent(m_pollEvents, 0);
            if (ret == 0)
                break;
        }
        else
            ret = pollEvent(m_pollEvents, m_connTimeout);
        if (ret != 1)
        {
            endReq(ERROR_CONN_TIMEOUT);
            return -1;
        }
        if (m_iSsl)
            ret = m_ssl.read(buf.begin(), 8192);
        else
            ret = ::nio_read(m_fdHttp, buf.begin(), 8192);
        save_errno = errno;
        if (m_iEnableDebug)
            m_pLogger->info("HttpFetch[%d]::recvResp fd=%d ret=%d",
                            getLoggerId(), m_fdHttp, ret);
        if (ret == 0)
        {
            if (save_errno == EAGAIN)
                break;
            if (m_respBodyLen == -1)
                return endReq(0);
            else
            {
                endReq(ERROR_HTTP_RECV_RESP_FAILURE);
                return -1;
            }
        }
        else if (ret < 0)
        {
            if ((m_respBodyLen == -1)
                && ((m_iSsl && (save_errno == ECONNRESET)) || !m_nonblocking))
                return endReq(0);
            else if (save_errno != EAGAIN)
            {
                endReq(ERROR_HTTP_RECV_RESP_FAILURE);
                return -1;
            }
            break;
        }
        p = buf.begin();
        pEnd = p + ret;
        while (p < pEnd)
        {
            switch (m_reqState)
            {
            case STATE_SENT_REQ_HEADER:
                //NOTE: after sent request header, server could start to send reply,
                //      even finish the reply, so we need to start receiving response
                //      otherwise, it could causes a infinity loop.

                // fall through
            case STATE_WAIT_RESP: //waiting response status line
                if (getLine(p, pEnd, pLineBegin, pLineEnd))
                {
                    endReq(ERROR_HTTP_PROTOL_ERROR);
                    return -1;
                }
                if (pLineBegin)
                {
                    if (pLineEnd - pLineBegin < 12
                        || memcmp(pLineBegin, "HTTP/1.", 7) != 0)
                    {
                        endReq(ERROR_HTTP_PROTOL_ERROR);
                        return -1;
                    }
                    pLineBegin += 9;
                    if (!isdigit(*pLineBegin) || !isdigit(*(pLineBegin + 1)) ||
                        !isdigit(*(pLineBegin + 2)))
                    {
                        endReq(ERROR_HTTP_PROTOL_ERROR);
                        return -1;
                    }
                    m_statusCode = (*pLineBegin     - '0') * 100 +
                                   (*(pLineBegin + 1) - '0') * 10 +
                                   *(pLineBegin + 2) - '0';
                    m_reqState = STATE_RCVD_STATUS;
                }
                else
                    break;
            //fall through
            case STATE_RCVD_STATUS: //waiting response header
                if (getLine(p, pEnd, pLineBegin, pLineEnd))
                {
                    endReq(ERROR_HTTP_PROTOL_ERROR);
                    return -1;
                }
                if (pLineBegin)
                {
                    if (strncasecmp(pLineBegin, "Content-Length:", 15) == 0)
                        m_respBodyLen = strtol(pLineBegin + 15, (char **)NULL, 10);
                    else if (strncasecmp(pLineBegin, "Content-Type:", 13) == 0)
                    {
                        pLineBegin += 13;
                        while ((pLineBegin < pLineEnd) && isspace(*pLineBegin))
                            ++pLineBegin;
                        if (pLineBegin < pLineEnd)
                        {
                            if (m_pRespContentType)
                                free(m_pRespContentType);
                            m_pRespContentType = strdup(pLineBegin);
                        }
                    }
                    else if (pLineBegin == pLineEnd)
                    {
                        m_reqState = STATE_RCVD_RESP_HEADER;
                        m_respBodyRcvd = 0;
                        if ((m_respBodyLen == 0) || (m_respBodyLen < -1))
                            return endReq(0);

                    }
                    else
                    {
                        addRespHeader(pLineBegin, pLineEnd);
                    }

                }
                break;
            case STATE_RCVD_RESP_HEADER: //waiting response body
                if ((len = saveRespBody(p, pEnd - p)) < pEnd - p)
                {
                    endReq(ERROR_HTTP_RECV_RESP_FAILURE);
                    return -1;
                }
                m_respBodyRcvd += len;
                if ((m_respBodyLen > 0) && (m_respBodyRcvd >= m_respBodyLen))
                    return endReq(0);
                p += len;
                break;
            default:
                assert("We hit a infinity loop case" == NULL);
                // to avoid the hard infinity loop. still could cause a tight event loop.
                return 0;
            }
        }
    }
    if ((ret == -1) && (errno != EAGAIN) && (errno != ETIMEDOUT))
        return -1;
    return 0;
}


int HttpFetch::endReq(int res)
{
    if (m_pBuf)
    {
        if (res == 0)
        {
            m_reqState = STATE_RCVD_RESP_BODY;
            if (m_pBuf->getfd() != -1)
            {
                m_pBuf->seekWriteEof();
                timeval tv;
                gettimeofday(&tv, NULL);
                unsigned long us = (tv.tv_sec - m_tmStart.tv_sec) * 1000000 +
                                (tv.tv_usec - m_tmStart.tv_usec);
                m_req_time = us / 100;   //in unit of 1/10 of millisecond.
            }
        }
//        m_pBuf->close();
    }
    if (res != 0)
    {
        m_reqState = STATE_ERROR;
        m_statusCode = res;
    }
    if (m_fdHttp != -1)
        closeConnection();
    if (m_callback != NULL)
    {
        m_reqState = STATE_RUN_CALLBACK;
        (*m_callback)(m_callbackArg, this);
    }
    m_reqState = STATE_FINISH;
    return 0;
}


int HttpFetch::cancel()
{
    return endReq(ERROR_CANCELED);
}


int HttpFetch::processEvents(short revent)
{
    if (revent & POLLOUT)
        if (sendReq() < 0)
            return -1;
    if ((m_fdHttp != -1) && (revent & POLLIN))
        if (recvResp() < 0)
            return -1;
    if (revent & POLLERR)
        endReq(ERROR_SOCKET_ERROR);
    return 0;
}


int HttpFetch::process()
{
    m_pollEvents = POLLOUT;
    while (m_fdHttp != -1
        && (m_reqState < STATE_SENT_REQ_BODY || m_reqSent < m_reqBodyLen))
        sendReq();
    m_pollEvents = POLLIN;
    while ((m_fdHttp != -1) && (m_reqState < STATE_RCVD_RESP_BODY)
        && m_tmStart.tv_sec + m_iTimeoutSec > time(NULL))
        recvResp();
    // req may be complete at this point if fetch is blocking and recvResp read returned -1.
    // This will return -1 in that case because upon completion, the fetch fd is set to -1 and reqState is 0.
    return (m_reqState == STATE_RCVD_RESP_BODY
            || m_reqState == STATE_FINISH) ? 0 : -1;
}


int HttpFetch::setProxyServerAddr(const char *pAddr)
{
    GSockAddr addr;
    if (addr.set(pAddr, NO_ANY | DO_NSLOOKUP) == -1)
    {
        m_pLogger->error("HttpFetch[%d] invalid proxy server address '%s', "
                         "ignore.", getLoggerId(), pAddr);
        return LS_FAIL;
    }
    return setProxyServerAddr(addr.get(), pAddr);
}


int HttpFetch::setProxyServerAddr(const struct sockaddr *pAddr,
                                  const char *addr_str)
{
    if (!pAddr)
        return LS_FAIL;

    if (!m_pServerAddr)
    {
        m_pServerAddr = new GSockAddr();
        if (!m_pServerAddr)
            return LS_FAIL;
    }
    m_pServerAddr->set(pAddr);

    if (m_psProxyServerAddr)
    {
        free(m_psProxyServerAddr);
        m_psProxyServerAddr = NULL;
    }
    if (!addr_str)
        addr_str = m_pServerAddr->toString();
    if (addr_str)
    {
        m_psProxyServerAddr = strdup(addr_str);
        if (m_iEnableDebug)
            m_pLogger->info("HttpFetch[%d]::setProxyServerAddr %s",
                            getLoggerId(), m_psProxyServerAddr);
    }
    return LS_OK;
}


void HttpFetch::closeConnection()
{
    if (m_fdHttp != -1)
    {
        if (m_iSsl && m_ssl.getSSL())
        {
            LS_DBG_L("Shutdown HttpFetch SSL ...");
            m_ssl.shutdown(0);
            m_ssl.setfd(-1);
        }

        if (m_iEnableDebug)
            m_pLogger->info("HttpFetch[%d]::closeConnection fd=%d ", getLoggerId(), m_fdHttp);
        stopDriver();
        close(m_fdHttp);
        m_fdHttp = -1;
    }
}


void HttpFetch::startDriver()
{
    if (m_pHttpFetchDriver)
    {
        m_pHttpFetchDriver->setfd(m_fdHttp);
        m_pHttpFetchDriver->start();
    }
}


void HttpFetch::stopDriver()
{
    if (m_pHttpFetchDriver)
    {
        m_pHttpFetchDriver->stop();
        m_pHttpFetchDriver->setfd(-1);
    }
}


int HttpFetch::setExtraHeaders(const char* pHdrs, int len)
{
    if (m_pExtraReqHdrs)
        free(m_pExtraReqHdrs);
    m_pExtraReqHdrs = strndup(pHdrs, len);
    if (m_pExtraReqHdrs == NULL)
        return -1;
    m_reqHeaderLen = len;
    return 0;
}


int HttpFetch::appendExtraHeaders(const char* pHdrs, int len)
{
    m_pExtraReqHdrs = (char *)realloc(m_pExtraReqHdrs, m_reqHeaderLen + len);
    if (m_pExtraReqHdrs == NULL)
    {
        m_reqHeaderLen = 0;
        return -1;
    }
    memmove(m_pExtraReqHdrs + m_reqHeaderLen, pHdrs, len);
    m_reqHeaderLen += len;
    return 0;
}


int HttpFetch::syncFetch(const char *pURL, char *pRespBuf, int respBufLen, int timeout,
                    const char *pReqBody, int reqBodyLen, const char *pContentType)
{
    int ret;
    // isSsl is set by buildReq if the URL starts with https.
    // Extra headers are also not added.
    setTimeout(timeout);
    ret = startReq(pURL, 0, 1, pReqBody, reqBodyLen, NULL, pContentType);
    if (ret != 0)
        return ret;
    ret = process();
    if (ret != 0 && m_statusCode <= 0)
    {
        LS_DBG_L("syncFetch process returned %d, status code %d. Do not continue.",
                 ret, m_statusCode);
        return -1;
    }

    if (0 == respBufLen)
        return 0; // ok, did not want body.

    ret = m_pBuf->copyToBuf(pRespBuf, 0, respBufLen);
    if (ret <= 0)
        return ret;
    m_pBuf->readUsed(ret);
    return ret;
}
