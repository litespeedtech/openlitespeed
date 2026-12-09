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

#include <edio/evtcbque.h>
#include <lsr/ls_evtcb.h>

#include "unittest-cpp/UnitTest++.h"

#include <string.h>

namespace
{

struct CallbackLog
{
    long params[8];
    int  count;
};

CallbackLog s_log;

int recordCb(evtcbhead_t *, const long lParam, void *)
{
    if (s_log.count < (int)(sizeof(s_log.params) / sizeof(s_log.params[0])))
        s_log.params[s_log.count] = lParam;
    ++s_log.count;
    return 0;
}

int recordAndClearSessionCb(evtcbhead_t *session, const long lParam, void *)
{
    recordCb(session, lParam, NULL);
    EvtcbQue::getInstance().removeSessionCb(session);
    return 0;
}

}

TEST(EvtcbQueTest_scheduleAppendsBehindQueuedCallback)
{
    evtcbhead_t session;
    evtcbhead_reset(&session);
    memset(&s_log, 0, sizeof(s_log));
    EvtcbQue &que = EvtcbQue::getInstance();

    CHECK(que.schedule(recordCb, &session, 1, NULL) != NULL);
    CHECK(que.schedule(recordCb, &session, 2, NULL) != NULL);
    que.run(&session);

    CHECK_EQUAL(2, s_log.count);
    CHECK_EQUAL(1, s_log.params[0]);
    CHECK_EQUAL(2, s_log.params[1]);
    CHECK(!evtcbhead_is_queued(&session));
}

TEST(EvtcbQueTest_scheduleOnceSkipsQueuedSession)
{
    evtcbhead_t session;
    evtcbhead_reset(&session);
    memset(&s_log, 0, sizeof(s_log));
    EvtcbQue &que = EvtcbQue::getInstance();

    CHECK(que.schedule(recordCb, &session, 1, NULL) != NULL);
    CHECK(que.schedule_once(recordCb, &session, 2, NULL) == NULL);
    que.run(&session);

    CHECK_EQUAL(1, s_log.count);
    CHECK_EQUAL(1, s_log.params[0]);
}

TEST(EvtcbQueTest_removeSessionCbCancelsRemainingCallbacks)
{
    evtcbhead_t session;
    evtcbhead_reset(&session);
    memset(&s_log, 0, sizeof(s_log));
    EvtcbQue &que = EvtcbQue::getInstance();

    CHECK(que.schedule(recordAndClearSessionCb, &session, 1, NULL) != NULL);
    CHECK(que.schedule(recordAndClearSessionCb, &session, 2, NULL) != NULL);
    que.run(&session);

    CHECK_EQUAL(1, s_log.count);
    CHECK_EQUAL(1, s_log.params[0]);
    CHECK(!evtcbhead_is_queued(&session));
}

#endif
