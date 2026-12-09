/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2026  LiteSpeed Technologies, Inc.                 *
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

#include <extensions/lsapi/lsapireq.h>
#include <http/handlertype.h>
#include <http/httpcontext.h>
#include <http/htauth.h>
#include <http/httpreq.h>
#include <http/httprange.h>
#include <http/httprespheaders.h>
#include <http/httpserverconfig.h>
#include <http/httpsession.h>
#include <http/httpvhost.h>
#include <http/staticfilehandler.h>
#include <lsiapi/modulemanager.h>
#include <lsr/ls_xpool.h>
#include <util/iovec.h>
#include <util/accessdef.h>
#include <util/vmembuf.h>

#include "unittest-cpp/UnitTest++.h"

#include <errno.h>
#include <string.h>

class RangeHeadTestStream : public HioStream
{
public:
    int headersSent;
    int bodyWrites;
    int statusCode;
    send_hdr_flag headerFlags;

    RangeHeadTestStream()
        : headersSent(0), bodyWrites(0), statusCode(0), headerFlags(SHF_NONE)
    { setProtocol(HIOS_PROTO_HTTP2); }

    int read(char *, int) { return 0; }
    int write(const char *, int size) { ++bodyWrites; return size; }
    int writev(const struct iovec *, int) { ++bodyWrites; return 0; }
    int flush() { return 0; }
    int close() { return 0; }
    void suspendRead() {}
    void continueRead() {}
    void suspendWrite() {}
    void continueWrite() {}
    void switchWriteToRead() {}
    int sendRespHeaders(HttpRespHeaders *headers, send_hdr_flag flags)
    {
        ++headersSent;
        statusCode = headers->getHttpCode();
        headerFlags = flags;
        return LS_OK;
    }

protected:
    const char *buildLogId() { return "range-head-test"; }
};

TEST(HttpSessionTest_headMultipartRangeDoesNotSendBody)
{
    RangeHeadTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    HttpReq *req = session.getReq();
    req->setILog(&session);
    const char request[] =
        "HEAD /file.txt HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Range: bytes=0-0,1-1\r\n"
        "\r\n";
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());
    CHECK(req->noRespBody());
    req->setStatusCode(SC_206);

    ls_xpool_t *pool = req->getPool();
    void *slot = ls_xpool_alloc(pool, sizeof(HttpRange));
    CHECK(slot != NULL);
    if (!slot)
        return;
    HttpRange *range = new(slot) HttpRange(2);
    CHECK_EQUAL(0, range->parse("bytes=0-0,1-1", pool));
    CHECK_EQUAL(2, range->count());
    req->setRange(range);

    StaticFileHandler handler;
    CHECK_EQUAL(0, handler.onWrite(&session));
    CHECK(session.getFlag(HSF_HANDLER_DONE));
    CHECK_EQUAL(1, stream.headersSent);
    CHECK_EQUAL(SC_206, stream.statusCode);
    CHECK_EQUAL(0, stream.bodyWrites);
    CHECK_EQUAL(SHF_EOS, stream.headerFlags);
}

TEST(LsapiReqTest_rejectUnknownBodyLength)
{
    HttpSession session;
    IOVec iov;
    LsapiReq req(&iov);
    int totalLen = 123;
    const off_t unknownLengths[] =
    {
        LSI_BODY_SIZE_CHUNK,
        LSI_BODY_SIZE_UNKNOWN
    };

    for (unsigned int i = 0;
         i < sizeof(unknownLengths) / sizeof(unknownLengths[0]); ++i)
    {
        session.getReq()->setContentLength(unknownLengths[i]);
        errno = 0;
        CHECK_EQUAL(LS_FAIL, req.buildReq(&session, &totalLen));
        CHECK_EQUAL(EINVAL, errno);
        CHECK_EQUAL(123, totalLen);
        CHECK(iov.empty());
    }
}


class TestReqBodyStream : public HioStream
{
    const char *m_pCur;
    const char *m_pEnd;
    int m_headerResult;

public:
    TestReqBodyStream(const char *body, int len, bool peerShutdown = true,
                      int headerResult = 0)
        : m_pCur(body)
        , m_pEnd(body + len)
        , m_headerResult(headerResult)
    {
        setProtocol(HIOS_PROTO_HTTP2);
        setState(HIOS_CONNECTED);
        setFlag(HIO_FLAG_PEER_SHUTDOWN, peerShutdown);
    }

    int read(char *buf, int size)
    {
        int len = m_pEnd - m_pCur;
        if (len == 0)
            return -1;
        if (len > size)
            len = size;
        memcpy(buf, m_pCur, len);
        m_pCur += len;
        if (m_pCur == m_pEnd)
            setFlag(SS_FLAG_READ_EOS, 1);
        return len;
    }
    int write(const char *, int size)             {   return size;   }
    int writev(const struct iovec *, int)          {   return 0;   }
    int flush()                                    {   return 0;   }
    int close()                                    {   return 0;   }
    void suspendRead()                             {}
    void continueRead()                            {}
    void suspendWrite()                            {}
    void continueWrite()                           {}
    int sendRespHeaders(HttpRespHeaders *, send_hdr_flag)
    {   return m_headerResult;   }
    void switchWriteToRead()                       {}

private:
    const char *buildLogId()
    {
        appendLogId("request-body-test", true);
        return "request-body-test";
    }
};

TEST(HttpSessionTest_responseBufferSetupFailureIsNotConsumed)
{
    VMemBuf::setTempFileTemplate("/dev/null/swap-XXXXXX");

    TestReqBodyStream stream("", 0);
    HttpSession session;
    session.attachStream(&stream);
    session.getResp()->setContentLen(2 * 1024 * 1024);
    int ret = session.appendDynBody("data", 4);

    VMemBuf::setTempFileTemplate("/tmp/tmp-XXXXXX");
    CHECK_EQUAL(LS_FAIL, ret);
    CHECK(session.getRespBodyBuf() == NULL);
}


TEST(HttpSessionTest_responseHeaderSendFailureClosesStream)
{
    TestReqBodyStream stream("", 0, false, LS_FAIL);
    HttpSession session;
    session.attachStream(&stream);
    session.getReq()->setMethod(HttpMethod::HTTP_HEAD);
    session.getReq()->setNoRespBody();
    session.getReq()->setStatusCode(SC_200);

    CHECK_EQUAL(LS_FAIL, session.sendRespHeaders());
    CHECK_EQUAL(HSS_IO_ERROR, session.getState());
    CHECK_EQUAL(HIOS_CLOSING, stream.getState());
    CHECK(!session.isRespHeaderSent());
}

TEST(HttpSessionTest_authenticateConfiguredWebSocketContext)
{
    HttpVHost vhost("websocket-auth-test");
    HttpContext *context = vhost.addContext(
                               "/socket/", HandlerType::HT_NULL,
                               "/srv/socket/", NULL, 1);
    CHECK(context != NULL);
    context->setWebSockAddr("127.0.0.1:9000", NULL, false);

    HttpSession session;
    HttpReq *req = session.getReq();
    req->setILog(&session);
    req->setVHost((HttpVHost *)1);
    const char request[] =
        "GET /socket/chat HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "\r\n";
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());
    req->setVHost(&vhost);

    CHECK_EQUAL(0, session.testProcessContextMap());
    CHECK_EQUAL(context, req->getContext());
    CHECK_EQUAL(HSPS_CHECK_AUTH_ACCESS, session.testGetProcessState());
}


TEST(HttpSessionTest_deferRewrittenWebSocketUntilAuthentication)
{
    HttpSession session;
    const char target[] = "ws://127.0.0.1:9000/socket";

    CHECK(session.testGetWebSocketBackend() == NULL);
    CHECK_EQUAL(0, session.testGetDeferredWebSocket().len());
    CHECK_EQUAL(0, session.testDeferWebSocketUpgrade(
                       target, sizeof(target) - 1));
    CHECK_EQUAL((int)sizeof(target) - 1,
                session.testGetDeferredWebSocket().len());
    CHECK_EQUAL(target, session.testGetDeferredWebSocket().c_str());
    CHECK_EQUAL(SC_500, session.testDeferWebSocketUpgrade(target, 0));
    session.testClearDeferredWebSocket();
    CHECK_EQUAL(0, session.testGetDeferredWebSocket().len());
    CHECK(session.testGetWebSocketBackend() == NULL);
}


TEST(HttpSessionTest_authWebSocketUpgradeSkipsRequestMapping)
{
    HttpVHost vhost("websocket-direct-auth-test");
    HttpContext *context = vhost.addContext(
                               "/socket/", HandlerType::HT_NULL,
                               "/srv/socket/", NULL, 1);
    CHECK(context != NULL);

    HttpSession session;
    HttpReq *req = session.getReq();
    req->orContextState(CONTEXT_AUTH_CHECKED);
    CHECK_EQUAL(0, session.testAuthWebSocketUpgrade(context));
    CHECK_EQUAL(context, req->getContext());
    CHECK_EQUAL(0, req->getContextState(CONTEXT_AUTH_CHECKED));
    CHECK(session.getFlag(HSF_URI_PROCESSED));
    CHECK_EQUAL(HSPS_CHECK_AUTH_ACCESS, session.testGetProcessState());

    //same context keeps the authentication state of the current request
    req->orContextState(CONTEXT_AUTH_CHECKED);
    CHECK_EQUAL(0, session.testAuthWebSocketUpgrade(context));
    CHECK(req->getContextState(CONTEXT_AUTH_CHECKED));
}


TEST(HttpSessionTest_webSocketAuthHonorsRegexContext)
{
    HttpVHost vhost("websocket-regex-auth-test");
    HttpContext *backend = vhost.addContext(
                               "/socket/", HandlerType::HT_NULL,
                               "/srv/socket/", NULL, 1);
    CHECK(backend != NULL);
    backend->setWebSockAddr("127.0.0.1:9000", NULL, false);
    HttpContext *protectedContext = vhost.addContext(
                                        1, "^/socket/.*", HandlerType::HT_NULL,
                                        "/srv/socket/", NULL, 1);
    CHECK(protectedContext != NULL);
    protectedContext->setHTAuth(new HTAuth());
    protectedContext->setAuthRequired("valid-user");
    ModuleConfig moduleConfig;
    protectedContext->setModuleConfig(&moduleConfig, 0);

    HttpSession session;
    HttpReq *req = session.getReq();
    req->setILog(&session);
    req->setVHost((HttpVHost *)1);
    const char request[] =
        "GET /socket/chat HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "\r\n";
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());
    req->setVHost(&vhost);

    CHECK_EQUAL(0, session.testMapAndAuthWebSocketUpgrade(backend));
    CHECK_EQUAL(protectedContext, req->getContext());
    CHECK_EQUAL(backend, session.testGetWebSocketBackend());
    CHECK_EQUAL(&moduleConfig, session.getModuleConfig());
    CHECK_EQUAL(SC_401, session.testProcessContextAuth());
}


TEST(HttpSessionTest_rewrittenWebSocketIgnoresContextRedirect)
{
    HttpVHost vhost("websocket-redirect-test");
    HttpContext *backend = vhost.addContext(
                               "/ws/", HandlerType::HT_NULL,
                               "/srv/ws/", NULL, 1);
    CHECK(backend != NULL);

    HttpSession session;
    HttpReq *req = session.getReq();
    req->setILog(&session);
    req->setVHost((HttpVHost *)1);
    const char request[] =
        "GET /ws HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "\r\n";
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());
    req->setVHost(&vhost);
    const char target[] = "ws://127.0.0.1:9000/ws";
    CHECK_EQUAL(0, session.testDeferWebSocketUpgrade(
                       target, sizeof(target) - 1));

    //auth checked by an earlier pass before an internal redirect restart
    req->orContextState(CONTEXT_AUTH_CHECKED);

    CHECK_EQUAL(0, session.testMapAndAuthWebSocketUpgrade(backend));
    CHECK_EQUAL(backend, req->getContext());
    CHECK(req->getLocation() == NULL);
    CHECK_EQUAL(0, req->getContextState(CONTEXT_AUTH_CHECKED));
    CHECK_EQUAL(HSPS_CHECK_AUTH_ACCESS, session.testGetProcessState());
}


TEST(HttpSessionTest_httpErrorCancelsDeferredWebSocketUpgrade)
{
    HttpVHost vhost("websocket-error-test");
    HttpContext *backend = vhost.addContext(
                               "/ws/", HandlerType::HT_NULL,
                               "/srv/ws/", NULL, 1);
    CHECK(backend != NULL);

    HttpSession session;
    HttpReq *req = session.getReq();
    req->setILog(&session);
    req->setVHost((HttpVHost *)1);
    const char request[] =
        "GET /ws/ HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "\r\n";
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());
    req->setVHost(&vhost);

    const char target[] = "ws://127.0.0.1:9000/ws/";
    CHECK_EQUAL(0, session.testDeferWebSocketUpgrade(
                       target, sizeof(target) - 1));
    CHECK_EQUAL(0, session.testMapAndAuthWebSocketUpgrade(backend));
    CHECK(session.testGetDeferredWebSocket().len() > 0);
    CHECK_EQUAL(backend, session.testGetWebSocketBackend());

    //Avoid rendering a response so the real error path needs no network stream.
    session.setFlag(HSF_NO_ERROR_PAGE);
    CHECK_EQUAL(0, session.httpError(SC_401));

    CHECK_EQUAL(0, session.testGetDeferredWebSocket().len());
    CHECK(session.testGetWebSocketBackend() == NULL);
}


TEST(HttpSessionTest_errorPageDoesNotOpenWebSocket)
{
    HttpVHost vhost("websocket-error-page-test");
    HttpContext *app = vhost.addContext(
                           "/app/", HandlerType::HT_NULL,
                           "/srv/app/", NULL, 1);
    CHECK(app != NULL);
    app->setWebSockAddr("127.0.0.1:9000", NULL, false);
    HttpContext *protectedContext = vhost.addContext(
                                        "/app/private/", HandlerType::HT_NULL,
                                        "/srv/app/private/", NULL, 1);
    CHECK(protectedContext != NULL);
    protectedContext->setHTAuth(new HTAuth());
    protectedContext->setAuthRequired("valid-user");

    HttpSession session;
    HttpReq *req = session.getReq();
    req->setILog(&session);
    req->setVHost((HttpVHost *)1);
    const char request[] =
        "GET /app/private/ws HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "\r\n";
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());
    req->setVHost(&vhost);

    //the protected context has no WebSocket backend and rejects the request
    CHECK_EQUAL(0, session.testProcessContextMap());
    CHECK_EQUAL(protectedContext, req->getContext());
    CHECK_EQUAL(HSPS_CONTEXT_REWRITE, session.testGetProcessState());
    CHECK_EQUAL(SC_401, session.testProcessContextAuth());
    CHECK(session.testShouldUpgradeWebSocket(app));

    //sendHttpError() redirects to a custom page under the WebSocket context
    req->setErrorPage();
    const char errorPage[] = "/app/401.html";
    CHECK_EQUAL(0, req->redirect(errorPage, sizeof(errorPage) - 1, 1));
    req->setContext(NULL);

    CHECK_EQUAL(0, session.testProcessContextMap());
    CHECK_EQUAL(app, req->getContext());
    CHECK_EQUAL(HSPS_CONTEXT_REWRITE, session.testGetProcessState());
    CHECK(!session.testShouldUpgradeWebSocket(req->getContext()));
}


TEST(HttpSessionTest_rejectShortRequestBody)
{
    const char body[] = "data";
    TestReqBodyStream stream(body, sizeof(body) - 1);
    HttpSession session;
    session.attachStream(&stream);
    session.getReq()->setContentLength(sizeof(body));
    CHECK_EQUAL(0, session.getReq()->prepareReqBodyBuf());

    CHECK_EQUAL(SC_400, session.testReadReqBody());
    CHECK_EQUAL((off_t)sizeof(body) - 1,
                session.getReq()->getContentFinished());
}


TEST(HttpSessionTest_boundUnknownLengthRequestBody)
{
    char body[4097];
    memset(body, 'x', sizeof(body));
    HttpServerConfig &config = HttpServerConfig::getInstance();
    int64_t oldLimit = config.getMaxReqBodyLen();
    config.setMaxReqBodyLen(4096);

    TestReqBodyStream stream(body, sizeof(body));
    HttpSession session;
    session.attachStream(&stream);
    session.getReq()->setContentLength(LSI_BODY_SIZE_UNKNOWN);
    CHECK_EQUAL(0, session.getReq()->prepareReqBodyBuf());
    int result = session.testReadReqBody();

    config.setMaxReqBodyLen(oldLimit);
    CHECK_EQUAL(SC_413, result);
    CHECK_EQUAL((off_t)sizeof(body),
                session.getReq()->getContentFinished());
    CHECK(!session.getReq()->isKeepAlive());
}


TEST(HttpSessionTest_preserveExplicitZeroContentLength)
{
    const char request[] =
        "POST / HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Length: 0\r\n"
        "\r\n";
    TestReqBodyStream stream("", 0, false);
    HttpSession session;
    session.attachStream(&stream);
    HttpReq *req = session.getReq();
    req->setILog(&session);
    req->setVHost((HttpVHost *)1);
    // processUnpackedHeaders() starts H2/H3 requests at unknown length.
    req->setContentLength(LSI_BODY_SIZE_UNKNOWN);
    req->getHeaderBuf().append(request, sizeof(request) - 1);
    CHECK_EQUAL(0, req->processHeader());

    CHECK_EQUAL(0, session.testAdjustUnpackedReqBodyLength());
    CHECK_EQUAL((off_t)0, req->getContentLength());

    const char noLengthRequest[] =
        "POST / HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "\r\n";
    TestReqBodyStream noLengthStream("", 0, false);
    HttpSession noLengthSession;
    noLengthSession.attachStream(&noLengthStream);
    req = noLengthSession.getReq();
    req->setILog(&noLengthSession);
    req->setVHost((HttpVHost *)1);
    req->setContentLength(LSI_BODY_SIZE_UNKNOWN);
    req->getHeaderBuf().append(noLengthRequest,
                               sizeof(noLengthRequest) - 1);
    CHECK_EQUAL(0, req->processHeader());

    CHECK_EQUAL(0, noLengthSession.testAdjustUnpackedReqBodyLength());
    CHECK_EQUAL((off_t)LSI_BODY_SIZE_UNKNOWN, req->getContentLength());

    // Methods that do not expect a body are bodiless without the header.
    const char getRequest[] =
        "GET / HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "\r\n";
    TestReqBodyStream getStream("", 0, false);
    HttpSession getSession;
    getSession.attachStream(&getStream);
    req = getSession.getReq();
    req->setILog(&getSession);
    req->setVHost((HttpVHost *)1);
    req->setContentLength(LSI_BODY_SIZE_UNKNOWN);
    req->getHeaderBuf().append(getRequest, sizeof(getRequest) - 1);
    CHECK_EQUAL(0, req->processHeader());

    CHECK_EQUAL(0, getSession.testAdjustUnpackedReqBodyLength());
    CHECK_EQUAL((off_t)0, req->getContentLength());
}

TEST(HttpSessionTest_trustForwardedSchemeFromTrustedPeers)
{
    // useProxyHeader: 0 off, 1 any peer, 2/3 trusted peers, 4 any peer.
    for (int mode = 0; mode <= 4; ++mode)
    {
        bool anyPeer = (mode == 1 || mode == 4);
        CHECK(HttpSession::isForwardedSchemeTrusted(mode, AC_TRUST));
        CHECK_EQUAL(anyPeer,
                    HttpSession::isForwardedSchemeTrusted(mode, AC_ALLOW));
        CHECK_EQUAL(anyPeer,
                    HttpSession::isForwardedSchemeTrusted(mode, AC_DENY));

        // Client IP replacement still follows the configured mode.
        CHECK_EQUAL(mode != 0,
                    HttpSession::isProxyHeaderTrusted(mode, AC_TRUST));
        CHECK_EQUAL(anyPeer,
                    HttpSession::isProxyHeaderTrusted(mode, AC_ALLOW));
    }
}

class ReadInterestTestStream : public RangeHeadTestStream
{
public:
    int suspendReads;

    ReadInterestTestStream() : suspendReads(0) {}
    void suspendRead() { ++suspendReads; }
};

TEST(HttpSessionTest_completeStateDropsReadInterest)
{
    ReadInterestTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    stream.setFlag(HIO_FLAG_WANT_READ, 1);
    session.setState(HSS_COMPLETE);

    CHECK_EQUAL(0, session.onReadEx());
    CHECK_EQUAL(0u, stream.getFlag(HIO_FLAG_WANT_READ));
    CHECK_EQUAL(1, stream.suspendReads);
    CHECK_EQUAL(HSS_COMPLETE, session.getState());
}

#endif
