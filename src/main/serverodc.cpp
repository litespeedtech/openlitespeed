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
#include <main/serverodc.h>

#include <stddef.h>

//The master touches log and cache directories only occasionally, so a small
//set of retained fds that close after a minute without use is enough.
#define MASTER_FD_CAP           64
#define MASTER_IDLE_SECONDS     60
#define TIMER_CLOSE_BUDGET      8

static ls_odc_t *s_pMaster = NULL;


ls_odc_t *ServerOdc::master()
{
    if (!s_pMaster)
        s_pMaster = ls_odc_new(MASTER_FD_CAP, MASTER_IDLE_SECONDS);
    return s_pMaster;
}


void ServerOdc::onTimer()
{
    if (s_pMaster)
        ls_odc_on_timer(s_pMaster, TIMER_CLOSE_BUDGET);
}


void ServerOdc::onServingStart()
{
    ls_odc_close_fds(s_pMaster);
}
