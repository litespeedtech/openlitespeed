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

#ifndef LSCGID_ROOTCHECK_H_
#define LSCGID_ROOTCHECK_H_

#include "lscgid.h"

#ifdef __cplusplus
extern "C"
{
#endif

typedef void (*rootcheck_error_cb)(char *operation, char *path);

/* Commands allowed to run as root besides the built-in panel loggers,
 * relative to the server root.  One rule per line:
 *   <absolute executable path>[<blanks><argument regex>]
 * The regex is a POSIX extended regular expression that must match the
 * whole argument list (argv[1..] joined by single spaces); a command whose
 * arguments are empty or contain blanks or control characters does not
 * match a rule with a regex.  A rule without a regex allows any arguments.
 * Interpreters and command launchers (sh, python, php, env, sudo, ...) are
 * refused; list a root-owned wrapper script instead.  Blank lines and lines
 * starting with '#' are ignored.  The file and its directories must be
 * owned by root and not writable by group or others. */
#define ROOTCHECK_ROOT_EXEC_CONF "admin/cgid/conf/root_exec_allow.conf"

void rootcheck_set_error_callback(rootcheck_error_cb callback);
int rootcheck_set_account_groups(uid_t uid, gid_t gid);
int rootcheck_env_is_dangerous(const char *env);
int check_root_executable(char *path);
/* Replace the configured root executables with those listed in path.  A
 * missing file leaves only the built-in list.  Returns 0, or an HTTP-style
 * status (403, 500) when the file cannot be used; the built-in list then
 * still applies. */
int rootcheck_load_root_exec_list(char *path);
/* With use_allow_list, a uid 0 request may run only a built-in or
 * configured command, whose executable must also pass the root ownership
 * checks and must not be an interpreter. */
int check_root_exec_path(lscgid_t *cgi, int use_allow_list);
int check_root_protected_file(char *path);
int check_root_copy_source(char *path);
int check_root_copy_source_fd(char *path, int fd);
int check_root_protected_directory(char *path);

#ifdef __cplusplus
}
#endif

#endif
