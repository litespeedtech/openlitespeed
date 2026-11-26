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
#include "authuser.h"

#include <lsr/ls_base64.h>

#include <openssl/crypto.h>
#include <string.h>

#define CACHED_GOOD_PASSWD  1
#define CACHED_BAD_PASSWD   2

AuthUser::AuthUser()
    : m_pGroups(NULL)
    , m_cachedPasswd(0)
{
}


AuthUser::~AuthUser()
{
    if (m_pGroups)
        delete m_pGroups;
}


int AuthUser::setGroups(const char *pGroups, const char *pEnd)
{
    if (!pGroups)
    {
        if (m_pGroups)
        {
            delete m_pGroups;
            m_pGroups = NULL;
        }
        return 0;
    }
    else
    {
        if (m_pGroups)
            m_pGroups->release_objects();
        else
        {
            m_pGroups = new StringList();
            if (!m_pGroups)
                return LS_FAIL;
        }
    }
    int size;
    if ((size = m_pGroups->split(pGroups, pEnd, ",")) == 0)
    {
        delete m_pGroups;
        m_pGroups = NULL;
        return 0;
    }
    m_pGroups->sort();
    return size;
}


int AuthUser::addGroup(const char *pGroup)
{
    if (!m_pGroups)
    {
        m_pGroups = new StringList();
        if (!m_pGroups)
            return LS_FAIL;
    }
    m_pGroups->add(pGroup);
    m_pGroups->sort();
    return 0;

}


/*
 * Modular Crypt Format, "$<id>$...": $1$ (MD5-crypt), $5$ and $6$
 * (SHA-crypt), $y$ (yescrypt) and others. These are checked with crypt().
 */
static int isModularCrypt(const char *pass)
{
    const char *p = pass + 1;
    char ch;
    if (*pass != '$')
        return 0;
    while (((ch = *p) >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')
           || ch == '-')
        ++p;
    return (p > pass + 1 && *p == '$');
}


/*
 * Traditional DES crypt(): exactly 13 characters from the salt alphabet
 * [./0-9A-Za-z], e.g. "HZ.U8kgjnMOHo".
 */
static int isDesCrypt(const char *pass)
{
    const char *p = pass;
    const char *pEnd = pass + 13;
    char ch;
    while (p < pEnd
           && (((ch = *p) >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
               || (ch >= '0' && ch <= '9') || ch == '.' || ch == '/'))
        ++p;
    return (p == pEnd && *p == '\0');
}


void AuthUser::updatePasswdEncMethod()
{
    const char *pass = m_passwd.c_str();
    if (strncmp(pass, "$apr1$", 6) == 0)
        setEncMethod(ENCRYPT_APMD5);
    else if (strncasecmp(pass, "{sha}", 5) == 0)
    {
        char buf[128];
        const char *p = pass + 5;
        int len = ls_base64_decode(p, strlen(p), buf, sizeof(buf));
        if (len == 20)
        {
            setPasswd(buf, len);
            setEncMethod(ENCRYPT_SHA);
        }
    }
    else if (pass[0] == '$' && pass[1] == '2' && pass[3] == '$'
             && (pass[2] == 'y' || pass[2] == 'a' || pass[2] == 'b'))
        setEncMethod(ENCRYPT_BCRYPT);
    else if (isModularCrypt(pass) || isDesCrypt(pass))
        setEncMethod(ENCRYPT_CRYPT);

}


int AuthUser::getCachedPasswdResult(const unsigned char *pDigest) const
{
    if ((m_cachedPasswd & CACHED_GOOD_PASSWD)
        && CRYPTO_memcmp(pDigest, m_achGoodPasswd, AUTH_PASSWD_DIGEST_LEN) == 0)
        return PASSWD_MATCH;
    if ((m_cachedPasswd & CACHED_BAD_PASSWD)
        && CRYPTO_memcmp(pDigest, m_achBadPasswd, AUTH_PASSWD_DIGEST_LEN) == 0)
        return PASSWD_MISMATCH;
    return PASSWD_UNKNOWN;
}


void AuthUser::setCachedPasswdResult(const unsigned char *pDigest,
                                     int match) const
{
    if (match)
    {
        memcpy(m_achGoodPasswd, pDigest, AUTH_PASSWD_DIGEST_LEN);
        m_cachedPasswd |= CACHED_GOOD_PASSWD;
    }
    else
    {
        memcpy(m_achBadPasswd, pDigest, AUTH_PASSWD_DIGEST_LEN);
        m_cachedPasswd |= CACHED_BAD_PASSWD;
    }
}


int AuthGroup::add(const char *pUser)
{
    if (StringList::add(pUser))
    {
        sort();
        return 0;
    }
    return LS_FAIL;
}
