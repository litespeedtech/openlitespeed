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
#ifndef GPATH_H
#define GPATH_H



#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct stat;
class GPath
{
    GPath() {};
    ~GPath() {};
public:
    static int getAbsolutePath(char *dest, size_t size,
                               const char *relativeRoot, const char *path);
    static int getAbsoluteFile(char *dest, size_t size,
                               const char *relativeRoot, const char *file);
    static int concat(char *dest, size_t size, const char *pRoot,
                      const char *pAppend);
    static int clean(char *path);
    static int clean(char *path, int len);
    static bool isValid(const char *path);
    static bool isWritable(const char *path);
    static bool hasSymLinks(char *path, char *pEnd, char *pStart);
    static int  checkSymLinks(char *path, char *pEnd, const char *pathBufEnd,
                              char *pStart, int getRealPath, int *hasLink = NULL);
    static bool isChanged(struct stat *stNew, struct stat *stOld);
    // Reads a regular file with a single link; a link at the name is not
    // followed.
    static int  readFile(char *pBuf, int bufLen, const char *pName,
                         const char *pBase = NULL);
    // Writes a temporary file next to pName, then renames it over pName.
    static int  writeFile(const char *pBuf, int bufLen, const char *pName,
                          int mode = 0644, const char *pBase = NULL);
    static int  createMissingPath(char *pBuf, int mode = 0755, int uid = -1,
                                  int gid = -1);

    // base is trusted. Open each relative component without following links.
    static int  openDir(const char *base, const char *relative, int createMode = -1);
    static int  openDir(const char *path, int createMode = -1);
    static int  prepareDir(const char *base, const char *relative, mode_t mode,
                           uid_t uid, gid_t gid);

    static int  initReadLinkCache();
    static void clearReadLinkCache();
    static int  safeCreateFile( const char *pFile, int mode);

    // True if fd is a regular file with exactly one link.
    static bool isSingleLinkRegular(int fd, struct stat *pSt = NULL);
    // Set owner and mode of a server-managed directory. Returns 0 when it is
    // (now) owned by uid, 1 for a pre-existing root-owned directory left
    // unchanged, and -1 with errno otherwise (EPERM: owned by another user).
    static int  adoptServerDir(const char *pDir, int uid, int gid, int mode,
                               int created);
    static int  adoptServerDir(int fd, int uid, int gid, int mode, int created);

    // ls_odc link rule for paths the server opens that a user may change:
    // follow a link only when its owner matches the target or is root, where
    // links can be checked; otherwise follow links as before.
    static uint32_t linkRule();

    // True if the text from pPath to pEnd has a ".." component.
    static bool hasDotDot(const char *pPath, const char *pEnd);

    // Opens the absolute directory pPath for reading, creating missing
    // components with mode. Links on the way are handled by sec (ls_odc
    // LS_ODC_SEC_* flags); below the deepest existing directory, components
    // are opened with openDirAt(), so a link sec does not allow is replaced.
    // *pCreated is set to 1 if the last component was created, else 0.
    // Returns the fd, or -1 with errno.
    static int  openServerDir(const char *pPath, int mode, uint32_t sec,
                              int *pCreated);

    // Opens the directory pName in parentFd, creating it with mode if
    // missing. A link at pName is followed when linkRule (an ls_odc
    // LS_ODC_LINK_* value) allows it: OWNER follows a link owned by root or
    // by the owner of its target directory, ROOT only one owned by root.
    // Any other link or non-directory entry is removed and replaced by a new
    // directory. A root-owned link whose target is missing is kept, and the
    // call fails with ENOENT. *pCreated is set to 1 when a directory was
    // made, *pReplaced when an entry was removed (each if not NULL).
    // Returns the fd, or -1 with errno.
    static int  openDirAt(int parentFd, const char *pName, int mode,
                          uint32_t linkRule, int *pCreated = NULL,
                          int *pReplaced = NULL);

    // Opens the directory pName in parentFd as openDirAt() with the OWNER
    // rule, owned by uid:gid with mode. Owner and mode are set through the
    // opened fd. When not running as root, the directory must already be
    // owned by the current user, and only its mode is set. Returns the fd,
    // or -1 with errno.
    static int  openOwnedDir(int parentFd, const char *pName, uid_t uid,
                             gid_t gid, mode_t mode, int *pReplaced = NULL);

};

#endif
