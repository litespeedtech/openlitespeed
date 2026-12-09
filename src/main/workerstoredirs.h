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
#ifndef WORKERSTOREDIRS_H
#define WORKERSTOREDIRS_H

#include <stddef.h>

// A storage directory for data written by workers, such as a cache store or
// the compressed static file cache, holds the store itself when workers run
// as the server user, or a w<uid> store directory when they run under a
// separate workerUser account. Stores left by a previous account are moved
// into a trash directory and removed in the background.
class WorkerStoreDirs
{
    WorkerStoreDirs();
    ~WorkerStoreDirs();
public:
    // Store directory name for the current worker account, "" when the
    // store is the storage directory itself.
    static void getStoreName(char *pBuf, size_t size);

    // Opens the store root in the storage directory dirFd, which it takes
    // over, and appends the store directory, if any, to pPath, which must
    // end with '/'. A store directory gets mode. Returns the fd, or -1 with
    // errno.
    static int  openStore(int dirFd, char *pPath, size_t size, int mode);

    // Marks a store in use for as long as a process of this server instance
    // keeps fd open. Stale stores are moved only under an exclusive lock.
    static void lockStore(int fd);

    // Records the storage directory for the background cleanup if it holds
    // entries that the current store does not use.
    static void noteStorageDir(int dirFd, const char *pPath);

    // Starts the background cleanup of the recorded storage directories.
    // Called once in the main process after configuration. The cleanup
    // process copies pTitle into the process title buffer pProcTitle when
    // both are given. Returns the number of directories handed to the
    // cleanup.
    static int  startCleanup(char *pProcTitle, const char *pTitle);

    static bool isStaleEntry(const char *pName, const char *pCurrent);

    // Moves the stale entries of dirFd into a new trash directory in it,
    // skipping stores that are still locked. Returns the number skipped,
    // or -1 on error.
    static int  moveStaleEntries(int dirFd, const char *pCurrent);

    // Removes the trash directories this account made in dirFd. Returns -1
    // if it stopped because stopFd reported the server instance gone.
    static int  removeTrash(int dirFd, int stopFd);
};

#endif // WORKERSTOREDIRS_H
