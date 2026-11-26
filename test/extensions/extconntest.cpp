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
*    along with this program. If not, see <https://www.gnu.org/licenses/>.   *
*****************************************************************************/
#ifdef RUN_TEST

#include <extensions/extconn.h>
#include <extensions/extworker.h>
#include <http/handlertype.h>
#include <http/httpextconnector.h>
#include <http/httpmethod.h>
#include <http/httpsession.h>
#include <util/datetime.h>
#include "unittest-cpp/UnitTest++.h"

#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>


class TimerTestWorker : public ExtWorker
{
public:
    int starts;

    TimerTestWorker() : ExtWorker(HandlerType::HT_LSAPI), starts(0)
    {
        setConfigPointer(new ExtWorkerConfig("timer-test"));
        getConfigPointer()->setTimeout(30);
    }

    int addNewProcess() { ++starts; return 0; }

protected:
    ExtConn *newConn() { return NULL; }
};


class TimerTestConn : public ExtConn
{
    ExtRequest *m_request;

public:
    bool writesFirst;

    explicit TimerTestConn(ExtRequest *request)
        : m_request(request), writesFirst(false) {}
    void init(int, Multiplexer *) {}
    ExtRequest *getReq() const { return m_request; }
    int removeRequest(ExtRequest *) { m_request = NULL; return 0; }
    const char *getLogId() { return "timer-test"; }
    log4cxx::Logger *getLogger() const { return NULL; }

protected:
    int doRead() { return 0; }
    int doWrite() { return 0; }
    int doError(int) { return 0; }
    int addRequest(ExtRequest *request) { m_request = request; return 0; }
    bool writesBeforeRunning() const { return writesFirst; }
};


TEST(ExtConnTest_startWorkerForPendingNonIdempotentRequest)
{
    const int methods[] = { HttpMethod::HTTP_POST, HttpMethod::HTTP_PATCH };
    for (unsigned i = 0; i < sizeof(methods) / sizeof(methods[0]); ++i)
    {
        HttpSession session;
        session.getReq()->setMethod(methods[i]);
        HttpExtConnector request;
        request.setHttpSession(&session);
        CHECK(request.isRecoverable());
        request.extProcessorReady();
        CHECK(request.isResponsePending());
        CHECK(!request.isRecoverable());
        request.setState(HEC_FWD_RESP_HEADER);
        CHECK(!request.isRecoverable());
        TimerTestWorker worker;
        TimerTestConn connection(&request);
        connection.setWorker(&worker);
        connection.setState(ExtConn::PROCESSING);
        connection.access(DateTime::s_curTime - 9);
        connection.onSecTimer();
        CHECK_EQUAL(0, worker.starts);
        connection.access(DateTime::s_curTime - 10);
        connection.onSecTimer();
        CHECK_EQUAL(1, worker.starts);
        //Starting a worker never replays the request itself.
        CHECK_EQUAL(0, request.getAttempts());
        CHECK_EQUAL(HEC_FWD_RESP_HEADER, request.getState());
        CHECK(!request.isRecoverable());

        connection.setCPState(1);
        connection.onSecTimer();
        CHECK_EQUAL(1, worker.starts);
        connection.setCPState(0);
        connection.setReqProcessed(1);
        connection.onSecTimer();
        CHECK_EQUAL(1, worker.starts);
    }
}


TEST(ExtConnTest_detectPooledConnectionClosedBeforeResponse)
{
    HttpExtConnector request;
    TimerTestWorker worker;
    TimerTestConn connection(&request);
    connection.setWorker(&worker);

    //A connection still connecting is fresh, not pooled.
    connection.setState(ExtConn::CONNECTING);
    CHECK_EQUAL(0, connection.assignReq(&request));
    CHECK(!connection.isClosedBeforeResponse(ECONNRESET));

    //A pooled connection closed before any response byte.
    connection.setState(ExtConn::PROCESSING);
    CHECK_EQUAL(0, connection.assignReq(&request));
    CHECK(connection.isClosedBeforeResponse(ECONNRESET));
    CHECK(connection.isClosedBeforeResponse(EPIPE));
    CHECK(!connection.isClosedBeforeResponse(ETIMEDOUT));

    //Once a backend byte is read, the request may have run.
    int fds[2];
    CHECK_EQUAL(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    connection.setfd(fds[0]);
    CHECK_EQUAL(1, (int)::write(fds[1], "x", 1));
    char ch;
    CHECK_EQUAL(1, connection.read(&ch, 1));
    CHECK(!connection.isClosedBeforeResponse(ECONNRESET));

    //The next request on the same pooled connection starts clean.
    CHECK_EQUAL(0, connection.assignReq(&request));
    CHECK(connection.isClosedBeforeResponse(ECONNRESET));
    connection.setfd(-1);
    ::close(fds[0]);
    ::close(fds[1]);

    //A backend that always writes first proves a silent fresh connection
    //never ran the request.
    connection.writesFirst = true;
    connection.setState(ExtConn::CONNECTING);
    CHECK_EQUAL(0, connection.assignReq(&request));
    CHECK(connection.isClosedBeforeResponse(EPIPE));
    CHECK(!connection.isClosedBeforeResponse(ETIMEDOUT));
}


TEST(ExtConnTest_doNotStartWorkerForFinishedRequest)
{
    HttpExtConnector request;
    TimerTestWorker worker;
    TimerTestConn connection(&request);
    connection.setWorker(&worker);
    connection.setState(ExtConn::PROCESSING);
    connection.access(DateTime::s_curTime - 10);
    const int states[] = { HEC_ABORT_REQUEST, HEC_ERROR, HEC_FWD_RESP_BODY,
                           HEC_COMPLETE, HEC_REDIRECT };
    for (unsigned i = 0; i < sizeof(states) / sizeof(states[0]); ++i)
    {
        request.setState(states[i]);
        connection.onSecTimer();
        CHECK_EQUAL(0, worker.starts);
        CHECK(!request.isRecoverable());
    }
}

#endif
