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
#ifndef WORKERVAULT_H
#define WORKERVAULT_H

#include <sys/types.h>

// Prepared in the master; only enter() changes the calling process's namespace.
class WorkerVault
{
    struct Impl;
    Impl *m_impl;
    WorkerVault(const WorkerVault &);
    WorkerVault &operator=(const WorkerVault &);
public:
    WorkerVault();
    ~WorkerVault();
    // Reuse a matching generation; policy changes or policy + ".stamp" force rebuild.
    int prepare(const char *policy, const char *storage, bool validateOnly,
                uid_t configOwner = 0, uid_t workerUid = (uid_t)-1);
    int enter();
    int probe();
    const char *error() const;
    const char *report() const;
    const char *generation() const;
    unsigned rootCount() const;
};

#endif
