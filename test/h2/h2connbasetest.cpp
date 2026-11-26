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

#include <h2/h2connbase.h>

#include "unittest-cpp/UnitTest++.h"


class H2ConnBaseTest : public H2ConnBase
{
public:
    H2ConnBaseTest()
        : m_decodeCalls(0)
        , m_decodedLength(-1)
    {}

    int finishHeaderBlock(const char *data, int len)
    {
        m_bufInflate.append(data, len);
        m_iCurrentFrameRemain = 0;
        m_padLen = 0;
        return processHeaderIn(1, H2_FLAG_END_HEADERS);
    }

    int getDecodeCalls() const    {   return m_decodeCalls;     }
    int getDecodedLength() const  {   return m_decodedLength;  }
    int getInflateSize() const    {   return m_bufInflate.size();  }

    int countUnknownControlFrames(int count)
    {
        H2FrameHeader header(0, H2_FRAME_GREASE0, 0, 0);
        int ret = LS_OK;
        while (count-- > 0 && ret == LS_OK)
            ret = processFrame(&header);
        return ret;
    }

    int enforceControlFrameRate() {   return checkControlFrameRate();  }

    LogSession *getLogSession() const              {   return NULL;    }
    void suspendRead()                             {}
    InputStream *getInStream()                     {   return NULL;    }
    int flush()                                    {   return 0;       }
    int onCloseEx()                                {   return 0;       }
    void recycle()                                 {}
    void continueWrite()                           {}
    bool isPauseWrite() const                      {   return false;   }
    int assignStreamHandler(H2StreamBase *)         {   return 0;       }
    int onWriteEx2()                               {   return 0;       }
    int doGoAway(H2ErrorCode)                      {   return 0;       }
    int appendSendfileOutput(int, off_t, int)       {   return 0;       }
    void recycleStream(H2StreamBase *)              {}

    int decodeHeaders(uint32_t, unsigned char *, int length,
                      unsigned char)
    {
        ++m_decodeCalls;
        m_decodedLength = length;
        return 37;
    }

private:
    int m_decodeCalls;
    int m_decodedLength;
};


TEST(H2ConnBaseTest_emptyFinalContinuationDecodesAccumulatedBlock)
{
    H2ConnBaseTest connection;
    CHECK_EQUAL(37, connection.finishHeaderBlock("abc", 3));
    CHECK_EQUAL(1, connection.getDecodeCalls());
    CHECK_EQUAL(3, connection.getDecodedLength());
    CHECK_EQUAL(0, connection.getInflateSize());
}


TEST(H2ConnBaseTest_controlFrameRateCheckedAfterBatch)
{
    H2ConnBaseTest connection;
    CHECK_EQUAL(LS_OK, connection.countUnknownControlFrames(1001));
    CHECK_EQUAL(LS_FAIL, connection.enforceControlFrameRate());
}

#endif
