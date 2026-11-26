/*****************************************************************************
*    Open LiteSpeed is an open source web server.                            *
*    Copyright (C) 2013-2026 LiteSpeed Technologies, Inc.                    *
*                                                                            *
*    This program is free software: you can redistribute it and/or modify    *
*    it under the terms of the GNU General Public License as published by    *
*    the Free Software Foundation, either version 3 of the License, or       *
*    (at your option) any later version.                                     *
*****************************************************************************/
#ifdef RUN_TEST

#include <quic/quicengine.h>

#include "unittest-cpp/UnitTest++.h"

TEST(QuicEngineTest_tolerateRejectedStreamCallbacks)
{
    QuicEngine::onStreamRead(NULL, NULL);
    QuicEngine::onStreamWrite(NULL, NULL);
    QuicEngine::onStreamClose(NULL, NULL);
}

#endif
