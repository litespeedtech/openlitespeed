/*****************************************************************************
*    Open LiteSpeed is an open source HTTP server.                           *
*    Copyright (C) 2013 - 2022  LiteSpeed Technologies, Inc.                 *
*                                                                            *
*    This program is free software: you can redistribute it and/or modify    *
*    it under the terms of the GNU General Public License as published by the *
*    Free Software Foundation, either version 3 of the License, or (at your  *
*    option) any later version.                                              *
*****************************************************************************/
#ifdef RUN_TEST

#include <util/pidfile.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "unittest-cpp/UnitTest++.h"

TEST(PidFile_rejects_links)
{
    char dir[] = "/tmp/ols-pidfile-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char target[256], candidate[256];
    snprintf(target, sizeof(target), "%s/target", dir);
    snprintf(candidate, sizeof(candidate), "%s/lshttpd.pid", dir);
    int fd = open(target, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    if (fd >= 0)
        close(fd);

    PidFile pid;
    CHECK_EQUAL(0, symlink(target, candidate));
    CHECK_EQUAL(-1, pid.openPidFile(candidate));
    unlink(candidate);

    CHECK_EQUAL(0, link(target, candidate));
    CHECK_EQUAL(-1, pid.openPidFile(candidate));
    unlink(candidate);

    CHECK(pid.openPidFile(candidate) >= 0);
    pid.closePidFile();
    unlink(candidate);
    unlink(target);
    rmdir(dir);
}

#endif
