/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2026  LiteSpeed Technologies, Inc.                       *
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
*    along with this program. If not, see <https://www.gnu.org/licenses/>.     *
*****************************************************************************/
#ifdef RUN_TEST

#include <extensions/proxy/proxyconn.h>
#include <extensions/extworker.h>
#include <http/chunkinputstream.h>
#include <http/handlertype.h>
#include <http/httpextconnector.h>
#include <http/httpmethod.h>
#include <http/hiostream.h>
#include <http/httpsession.h>
#include <openssl/ssl.h>
#include "unittest-cpp/UnitTest++.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>


class ProxyTestStream : public HioStream
{
public:
    int read(char *, int) { return 0; }
    int write(const char *, int size) { return size; }
    int writev(const struct iovec *, int) { return 0; }
    int flush() { return 0; }
    int close() { return 0; }
    void suspendRead() {}
    void continueRead() {}
    void suspendWrite() {}
    void continueWrite() {}
    int sendRespHeaders(HttpRespHeaders *, send_hdr_flag) { return 0; }
    void switchWriteToRead() {}
protected:
    const char *buildLogId() { return "proxy-test"; }
};


class ProxyTestRequest : public HttpExtConnector
{
public:
    int completed;
    bool suspended;
    ProxyTestRequest() : completed(0), suspended(false) {}
    int endResponse(int, int) { ++completed; return 0; }
    void suspend() { suspended = true; }
    int isAlive() { return 1; }
};


class ProxyTestWorker : public ExtWorker
{
public:
    ProxyTestWorker() : ExtWorker(HandlerType::HT_PROXY)
    {
        setConfigPointer(new ExtWorkerConfig("proxy-test"));
        setMaxConns(1);
        setState(ST_GOOD);
    }
protected:
    ExtConn *newConn() { return NULL; }
};


class ProxyConnTest : public ProxyConn
{
public:
    int connects;
    int writes;
    ProxyConnTest() : connects(0), writes(0) {}

    bool pendingData() { return hasPendingResponseData(); }
    int processResponse() { return processResp(); }
    void bufferedData(const char *data)
    {
        m_pBufBegin = data;
        m_pBufEnd = data + strlen(data);
    }
    int bufferChunkedData(const char *data)
    {
        bufferedData(data);
        setupChunkIS();
        char byte;
        return m_pChunkIS->read(&byte, 1);
    }
    bool enableTls()
    {
        SslConnection::initConnIdx();
        SSL_CTX *ctx = SSL_CTX_new(TLS_method());
        if (!ctx)
            return false;
        SSL *ssl = SSL_new(ctx);
        SSL_CTX_free(ctx);
        if (!ssl)
            return false;
        m_ssl = new SslConnection();
        m_ssl->setSSL(ssl);
        m_ssl->setfd(getfd());
        return true;
    }
    int bufferTlsInput() { return m_ssl->bufferInput(); }

protected:
    // Observe assignment/reconnection without sending a real request or
    // opening a network connection. Parsing and socket checks remain real.
    int doWrite() { ++writes; return 0; }
    int connect(Multiplexer *)
    {
        ++connects;
        setState(PROCESSING);
        return 0;
    }
};


class ProxySocketPair
{
public:
    int server;
    ProxySocketPair(ProxyConnTest &connection) : server(-1)
    {
        int sockets[2];
        int ret = socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
        CHECK_EQUAL(0, ret);
        if (ret == 0)
        {
            connection.setfd(sockets[0]);
            connection.setState(ExtConn::PROCESSING);
            server = sockets[1];
        }
    }
    ~ProxySocketPair()
    {
        if (server != -1)
            ::close(server);
    }
    void send(const char *data)
    {
        CHECK_EQUAL((ssize_t)strlen(data),
                    ::write(server, data, strlen(data)));
    }
};


TEST(ProxyConnTest_reuseCleanBodylessResponses)
{
    const char *responses[] =
    {
        "HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\n",
        "HTTP/1.1 204 No Content\r\n\r\n",
        "HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 304 Not Modified\r\nContent-Length: 12\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"
    };
    for (unsigned i = 0; i < sizeof(responses) / sizeof(responses[0]); ++i)
    {
        ProxyTestStream stream;
        HttpSession session;
        session.attachStream(&stream);
        session.setFlag(HSF_RESP_HEADER_DONE);
        session.getReq()->setMethod(i == 0 ? HttpMethod::HTTP_HEAD
                                           : HttpMethod::HTTP_GET);
        if (i == 0)
            session.getReq()->setNoRespBody();
        ProxyTestRequest request;
        request.setHttpSession(&session);
        ProxyTestWorker worker;
        ProxyConnTest connection;
        connection.setWorker(&worker);
        ProxySocketPair sockets(connection);
        if (sockets.server < 0)
            return;
        int fd = connection.getfd();
        CHECK_EQUAL(0, connection.assignReq(&request));
        sockets.send(responses[i]);
        CHECK_EQUAL(0, connection.processResponse());
        CHECK_EQUAL(1, request.completed);
        CHECK(!connection.isToClose());
        CHECK_EQUAL(ExtConn::PROCESSING, connection.getState());
        CHECK_EQUAL(0, connection.removeRequest(&request));
        ProxyTestRequest next;
        CHECK_EQUAL(0, connection.assignReq(&next));
        CHECK_EQUAL(fd, connection.getfd());
        CHECK_EQUAL(0, connection.connects);
        CHECK_EQUAL(2, connection.writes);
        CHECK_EQUAL(0, connection.removeRequest(&next));
    }
}


TEST(ProxyConnTest_closeBodylessResponseWithTrailingBytes)
{
    ProxyTestStream stream;
    HttpSession session;
    session.attachStream(&stream);
    session.setFlag(HSF_RESP_HEADER_DONE);
    session.getReq()->setMethod(HttpMethod::HTTP_GET);
    ProxyTestRequest request;
    request.setHttpSession(&session);
    ProxyTestWorker worker;
    ProxyConnTest connection;
    connection.setWorker(&worker);
    ProxySocketPair sockets(connection);
    if (sockets.server < 0)
        return;
    CHECK_EQUAL(0, connection.assignReq(&request));
    sockets.send("HTTP/1.1 304 Not Modified\r\n\r\njunk");
    CHECK_EQUAL(0, connection.processResponse());
    CHECK_EQUAL(1, request.completed);
    CHECK(connection.getState() == ExtConn::ABORT
          || connection.getState() == ExtConn::CLOSING);
    CHECK_EQUAL(0, connection.removeRequest(&request));
}


TEST(ProxyConnTest_checkPooledAndQueuedAssignments)
{
    for (int queued = 0; queued < 2; ++queued)
    {
        for (int dirty = 0; dirty < 2; ++dirty)
        {
            ProxyTestStream stream;
            HttpSession session;
            session.attachStream(&stream);
            session.getReq()->setMethod(HttpMethod::HTTP_POST);
            ProxyTestRequest request;
            request.setHttpSession(&session);
            ProxyTestWorker worker;
            ProxyConnTest *connection = new ProxyConnTest();
            connection->setWorker(&worker);
            CHECK_EQUAL(0, worker.getConnPool().regConn(connection));
            ProxySocketPair sockets(*connection);
            if (sockets.server < 0)
                return;
            // Completion was clean; bytes can arrive later while pooled or
            // before an immediate handoff to a waiting request.
            CHECK(!connection->pendingData());
            if (dirty)
                sockets.send("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
            if (queued)
            {
                worker.processRequest(&request);
                CHECK(request.suspended);
                CHECK_EQUAL(1, worker.getQueuedReqs());
                worker.recycleConn(connection);
                CHECK_EQUAL(0, worker.getQueuedReqs());
            }
            else
            {
                worker.recycleConn(connection);
                CHECK_EQUAL(1, worker.getConnPool().getFreeConns());
                worker.processRequest(&request);
                CHECK(!request.suspended);
            }
            CHECK_EQUAL(dirty, connection->connects);
            CHECK_EQUAL(!dirty, connection->writes);
            CHECK_EQUAL(0, request.getAttempts());
            CHECK_EQUAL(HEC_BEGIN_REQUEST, request.getState());
            CHECK_EQUAL(0, connection->removeRequest(&request));
        }
    }
}


TEST(ProxyConnTest_rejectEofAndBufferedInputBeforeAssignment)
{
    for (int mode = 0; mode < 3; ++mode)
    {
        ProxyTestRequest request;
        ProxyTestWorker worker;
        ProxyConnTest connection;
        connection.setWorker(&worker);
        ProxySocketPair sockets(connection);
        if (sockets.server < 0)
            return;
        if (mode == 0)
            CHECK_EQUAL(0, ::shutdown(sockets.server, SHUT_WR));
        else if (mode == 1)
            connection.bufferedData("trailing response");
        else
            CHECK_EQUAL(0, connection.bufferChunkedData(
                                "0\r\n\r\ntrailing response"));
        CHECK_EQUAL(0, connection.assignReq(&request));
        CHECK_EQUAL(1, connection.connects);
        CHECK_EQUAL(0, connection.writes);
        CHECK_EQUAL(0, connection.removeRequest(&request));
    }
}


TEST(ProxyConnTest_checkTlsSocketAndBufferedInput)
{
    for (int buffered = 0; buffered < 2; ++buffered)
    {
        ProxyTestRequest request;
        ProxyTestWorker worker;
        ProxyConnTest connection;
        connection.setWorker(&worker);
        ProxySocketPair sockets(connection);
        if (sockets.server < 0)
            return;
        CHECK(connection.enableTls());
        CHECK(!connection.pendingData());
        sockets.send("unread TLS record bytes");
        if (buffered)
        {
            CHECK(connection.bufferTlsInput() > 0);
            char byte;
            CHECK_EQUAL(-1, ::recv(connection.getfd(), &byte, 1,
                                   MSG_PEEK | MSG_DONTWAIT));
            CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
        }
        CHECK_EQUAL(0, connection.assignReq(&request));
        CHECK_EQUAL(1, connection.connects);
        CHECK_EQUAL(0, connection.writes);
        CHECK_EQUAL(0, connection.removeRequest(&request));
    }
}

#endif
