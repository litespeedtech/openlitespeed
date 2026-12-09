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
#ifndef SERVERODC_H
#define SERVERODC_H

#include <lsr/ls_odc.h>

// Open directory caches owned by the server process. An ls_odc cache serves
// one credential set, so the master keeps its own for the file operations it
// does itself, such as log rotation and cache storage setup.
class ServerOdc
{
public:
    // Created on first use; NULL if it cannot be allocated. Anchors are
    // registered at configuration and opened only when the master uses them.
    static ls_odc_t *master();

    // Closes idle retained fds; called once a second.
    static void onTimer();

    // Called by a process about to serve requests (a forked worker, or the
    // single process without the crash guard) before it changes credentials.
    // Closes the fds the master cache opened; its anchors reopen on next use
    // with the process's own credentials.
    static void onServingStart();

private:
    ServerOdc();
};

#endif
