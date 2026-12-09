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
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "unittest-cpp/UnitTest++.h"

static bool isSingleRegular(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1;
}


TEST(PidFile_replaces_links)
{
    char dir[] = "/tmp/ols-pidfile-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char target[256], candidate[256];
    snprintf(target, sizeof(target), "%s/target", dir);
    snprintf(candidate, sizeof(candidate), "%s/lshttpd.pid", dir);
    int fd = open(target, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    if (fd >= 0)
    {
        CHECK_EQUAL(4, (int)write(fd, "keep", 4));
        close(fd);
    }

    //A link or a hard link at the name is replaced by a new file; the
    //target keeps its content.
    PidFile pid;
    CHECK_EQUAL(0, symlink(target, candidate));
    CHECK(pid.writePidFile(candidate, 123) == 0);
    CHECK(isSingleRegular(candidate));
    unlink(candidate);

    CHECK_EQUAL(0, link(target, candidate));
    CHECK(pid.writePidFile(candidate, 123) == 0);
    CHECK(isSingleRegular(candidate) && isSingleRegular(target));
    unlink(candidate);

    struct stat st;
    CHECK(stat(target, &st) == 0 && st.st_size == 4);

    CHECK(pid.openPidFile(candidate) >= 0);
    pid.closePidFile();
    unlink(candidate);
    unlink(target);
    rmdir(dir);
}

#endif
