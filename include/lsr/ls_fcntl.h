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
#ifndef LS_FCNTL_H
#define LS_FCNTL_H

/**
 * @file
 * <fcntl.h> plus Linux open and *at() flags that older C library headers
 * (glibc before 2.14) do not define. The values are the kernel ABI, so a
 * binary built against old headers uses the same flags as a current one.
 * This only supplies the names: the running kernel still needs to support
 * them (O_PATH and AT_EMPTY_PATH: Linux 2.6.39; fstat() on an O_PATH
 * descriptor: Linux 3.6).
 */

#include <fcntl.h>

#if defined(__linux__)

#ifndef O_PATH
#if defined(__alpha__) || defined(__hppa__) || defined(__sparc__)
#error "O_PATH is not defined and this architecture uses a non-generic value"
#endif
#define O_PATH          010000000
#endif

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH   0x1000
#endif

#endif

#endif
