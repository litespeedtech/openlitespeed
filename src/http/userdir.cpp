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
#include "userdir.h"

#include <http/htpasswd.h>
#include <http/httpstatuscode.h>
#include <util/datetime.h>
#include <util/pool.h>
#include <log4cxx/logger.h>

#if !defined( __FreeBSD__ ) && \
    !defined(macintosh) && !defined(__APPLE__) && !defined(__APPLE_CC__)

#include <crypt.h>
#else
#include <unistd.h>
#endif
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/md5.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <string.h>
#include <bcrypt.h>


int UserDir::s_iMaxBcryptCost = 12;


// Return the cost of a "$2?$NN$..." hash, or -1 if the cost field is malformed.
static int getBcryptCost(const char *hash)
{
    if (hash[4] < '0' || hash[4] > '9' || hash[5] < '0' || hash[5] > '9'
        || hash[6] != '$')
        return -1;
    return (hash[4] - '0') * 10 + hash[5] - '0';
}


UserDir::~UserDir()
{
    if (m_pCacheUser)
    {
        m_pCacheUser->release_objects();
        delete m_pCacheUser;
    }
    if (m_pCacheGroup)
    {
        m_pCacheGroup->release_objects();
        delete m_pCacheGroup;
    }
    if (m_pName)
        Pool::deallocate2(m_pName);
}


void UserDir::setName(const char *pName)
{
    if (m_pName)
        Pool::deallocate2(m_pName);
    m_pName = Pool::dupstr(pName);
}


const AuthUser *UserDir::getUserIfMatchGroup(HttpSession *pSession,
        const char *pUser,
        int userLen, const StringList *pReqGroups, int *ready)
{
    if (!pReqGroups)
        return NULL;
    AuthUser *pData = (AuthUser *)getUser(pSession, pUser, userLen, ready);
    if (pData && pData->getGroups())
    {
        StringList::const_iterator iter = pReqGroups->begin();
        while (iter != pReqGroups->end())
        {
            if (pData->getGroups()->bfind((*iter)->c_str()))
                return pData;
            ++iter;
        }
    }
    if (m_pCacheGroup)
    {
        const StringList *pGroup;
        StringList::const_iterator iter = pReqGroups->begin();
        while (iter != pReqGroups->end())
        {
            pGroup = (const AuthGroup *)(getGroup(pSession,
                                                  (*iter)->c_str(), (*iter)->len(), ready));
            if (pGroup)
            {
                if (pGroup->bfind(pUser))
                    return pData;
            }
            ++iter;
        }
    }
    return NULL;
}


void UserDir::setUserCache(HashDataCache *pCache)
{
    if (m_pCacheUser)
    {
        if (pCache != m_pCacheUser)
            delete m_pCacheUser;
    }
    m_pCacheUser = pCache;

}


void UserDir::setGroupCache(HashDataCache *pCache)
{
    if (m_pCacheGroup)
    {
        if (pCache != m_pCacheGroup)
            delete m_pCacheGroup;
    }
    m_pCacheGroup = pCache;
}


const AuthUser *UserDir::getRequiredUser(HttpSession *pSession,
        const char  *pUser, int userLen,
        const AuthRequired *pRequired, int *ready)
{
    int type = AuthRequired::REQ_DEFAULT;
    if (pRequired)
        type = pRequired->getType();

    switch (type)
    {
    case AuthRequired::REQ_USER:
        if (pRequired->find(pUser) == NULL)
            return NULL;
    //fall through
    case AuthRequired::REQ_DEFAULT:
        return getUser(pSession, pUser, userLen, ready);
    case AuthRequired::REQ_GROUP:
        return getUserIfMatchGroup(pSession, pUser, userLen,
                                   pRequired->getList(), ready);

    case AuthRequired::REQ_FILE_OWNER:
    case AuthRequired::REQ_FILE_GROUP:
    default:
        break;
    }
    return NULL;
}


/*
 * Entries for names that exist are bounded by the DB, but every unknown
 * name looked up would add one. Once the cache reaches maxCacheSize, drop
 * expired unknown entries and entries from an older store generation, at
 * most once per cache timeout, and stop caching new unknown names while it
 * is still full.
 */
static int canCacheUnknown(HashDataCache *pCache, int gen)
{
    if ((int)pCache->size() < pCache->getMaxSize())
        return 1;
    int expire = pCache->getExpire();
    if (DateTime::s_curTime - pCache->getLastPurge()
        >= (expire > 0 ? expire : 1))
    {
        pCache->setLastPurge(DateTime::s_curTime);
        HashDataCache::iterator iter = pCache->begin();
        while (iter != pCache->end())
        {
            AuthData *pData = (AuthData *)iter.second();
            HashDataCache::iterator iterCur = iter;
            iter = pCache->next(iter);
            if (pData->getStoreGen() != gen
                || (!pData->isExist()
                    && pData->getTimestamp() + expire <= DateTime::s_curTime))
            {
                pCache->erase(iterCur);
                delete pData;
            }
        }
    }
    return (int)pCache->size() < pCache->getMaxSize();
}


const AuthUser *UserDir::getUser(HttpSession *pSession,
                                 HashDataCache *pCache,
                                 const char *pKey, int len, int *ready)
{
    AuthUser *pUser;
    HashDataCache::const_iterator iter;
    iter = pCache->find(pKey);
    if (iter != pCache->end())
    {
        pUser = (AuthUser *)iter.second();
        if (pUser)
        {
            // An entry loaded before a detected change is stale even if it
            // has not expired; an expired one rechecks the store.
            if (pUser->getStoreGen() == getUserStoreGen())
            {
                if (pUser->getTimestamp() + pCache->getExpire()
                    > DateTime::s_curTime)
                    return pUser;
                if (!isUserStoreChanged(pUser->getStoreGen()))
                {
                    pUser->setTimestamp(DateTime::s_curTime);
                    return pUser;
                }
            }
            pCache->erase(iter);
            delete pUser;
        }
    }
    pUser = getUserFromStore(pSession, pCache, pKey, len, ready);
    if (*ready == -1)
        return NULL;
    if (*ready > 0)
        return NULL;
    if (!pUser)
    {
        if (!canCacheUnknown(pCache, getUserStoreGen()))
            return NULL;
        pUser = new AuthUser();
        if (!pUser)
            return NULL;
        pUser->setKey(pKey, len);
        pUser->setExist(0);
    }
    else
    {
        if (pUser->getEncMethod() == ENCRYPT_PLAIN)
            pUser->updatePasswdEncMethod();
        if (pUser->getEncMethod() == ENCRYPT_PLAIN)
            LS_WARN("[UserDir] %s: user '%.*s' has no supported password "
                    "hash and cannot log in; plain-text passwords are no "
                    "longer accepted, store a bcrypt hash (htpasswd -B).",
                    getUserStoreURI(), len, pKey);
        else if (pUser->getEncMethod() == ENCRYPT_BCRYPT
                 && getBcryptCost(pUser->getPasswd()) > s_iMaxBcryptCost)
            LS_WARN("[UserDir] %s: user '%.*s' has bcrypt cost %d above "
                    "maxBcryptCost %d and cannot log in; rehash it with a "
                    "lower cost.", getUserStoreURI(), len, pKey,
                    getBcryptCost(pUser->getPasswd()), s_iMaxBcryptCost);
    }
    pUser->setTimestamp(DateTime::s_curTime);
    pUser->setStoreGen(getUserStoreGen());
    if (pCache->insert(pUser->getKey(), pUser) == pCache->end())
    {
        delete pUser;
        pUser = NULL;
    }
    return pUser;

}


const StringList *UserDir::getGroup(HttpSession *pSession,
                                    HashDataCache *pCache, const char *pKey,
                                    int len, int *ready)
{
    AuthGroup *pGroup;
    HashDataCache::const_iterator iter;
    iter = pCache->find(pKey);
    if (iter != pCache->end())
    {
        pGroup = (AuthGroup *)iter.second();
        if (pGroup)
        {
            // Same staleness rules as getUser().
            if (pGroup->getStoreGen() == getGroupStoreGen())
            {
                if (pGroup->getTimestamp() + pCache->getExpire()
                    > DateTime::s_curTime)
                    return pGroup;
                if (!isGroupStoreChanged(pGroup->getStoreGen()))
                {
                    pGroup->setTimestamp(DateTime::s_curTime);
                    return pGroup;
                }
            }
            pCache->erase(iter);
            delete pGroup;
        }
    }
    pGroup = getGroupFromStore(pSession, pCache, pKey, len, ready);
    if (*ready == -1)
        return NULL;
    if (*ready > 0)
        return NULL;
    if (!pGroup)
    {
        if (!canCacheUnknown(pCache, getGroupStoreGen()))
            return NULL;
        pGroup = new AuthGroup();
        if (!pGroup)
            return NULL;
        pGroup->setKey(pKey, len);
        pGroup->setExist(0);
    }
    pGroup->setTimestamp(DateTime::s_curTime);
    pGroup->setStoreGen(getGroupStoreGen());
    if (pCache->insert(pGroup->getKey(), pGroup) == pCache->end())
    {
        delete pGroup;
        pGroup = NULL;
    }
    return pGroup;

}


static int verifyMD5(const char *pStored, const char *pPasswd, int seeded)
{
    unsigned char achHash[MD5_DIGEST_LENGTH];
    MD5_CTX ctx;

    MD5_Init(&ctx);
    MD5_Update(&ctx, pPasswd, strlen(pPasswd));
    if (seeded)
        MD5_Update(&ctx, pStored + MD5_DIGEST_LENGTH, 4);
    MD5_Final(achHash, &ctx);
    return memcmp(achHash, pStored, MD5_DIGEST_LENGTH);
}


static int verifySHA(const char *pStored, const char *pPasswd, int seeded)
{
    SHA_CTX c;
    unsigned char m[SHA_DIGEST_LENGTH];

    SHA1_Init(&c);
    SHA1_Update(&c, pPasswd, strlen(pPasswd));
    if (seeded)
        SHA1_Update(&c, pStored + SHA_DIGEST_LENGTH, 4);
    SHA1_Final(m, &c);
    return memcmp(m, pStored, SHA_DIGEST_LENGTH);
}


void ApTo64(char *s, unsigned long v, int n)
{
    static unsigned char itoa64[] =         /* 0 ... 63 => ASCII - 64 */
        "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

    while (--n >= 0)
    {
        *s++ = itoa64[v & 0x3f];
        v >>= 6;
    }
}


void ApMD5Encode(const unsigned char *pw,
                 const unsigned char *sp, int sl,
                 char *result)
{

    char *p;
    unsigned char final[16];
    int i;
    int pl;
    unsigned int pwlen;
    MD5_CTX ctx, ctx1;
    unsigned long l;

    MD5_Init(&ctx);

    pwlen = strlen((char *)pw);
    MD5_Update(&ctx, pw, pwlen);
    MD5_Update(&ctx, sp, sl);

    MD5_Init(&ctx1);
    MD5_Update(&ctx1, pw, pwlen);
    MD5_Update(&ctx1, sp + 6, sl - 6);
    MD5_Update(&ctx1, pw, pwlen);
    MD5_Final(final, &ctx1);
    for (pl = pwlen; pl > 0; pl -= 16)
        MD5_Update(&ctx, final, (pl > 16) ? 16 : (unsigned int) pl);

    /*
     * Don't leave anything around in vm they could use.
     */
    memset(final, 0, sizeof(final));

    /*
     * Then something really weird...
     */
    for (i = pwlen; i != 0; i >>= 1)
    {
        if (i & 1)
            MD5_Update(&ctx, final, 1);
        else
            MD5_Update(&ctx, pw, 1);
    }

    MD5_Final(final, &ctx);

    for (i = 0; i < 1000; i++)
    {
        MD5_Init(&ctx1);
        if (i & 1)
            MD5_Update(&ctx1, pw, pwlen);
        else
            MD5_Update(&ctx1, final, 16);
        if (i % 3)
            MD5_Update(&ctx1, sp + 6, sl - 6);

        if (i % 7)
            MD5_Update(&ctx1, pw, pwlen);

        if (i & 1)
            MD5_Update(&ctx1, final, 16);
        else
            MD5_Update(&ctx1, pw, pwlen);
        MD5_Final(final, &ctx1);
    }

    p = result;

    l = (final[ 0] << 16) | (final[ 6] << 8) | final[12];
    ApTo64(p, l, 4);
    p += 4;
    l = (final[ 1] << 16) | (final[ 7] << 8) | final[13];
    ApTo64(p, l, 4);
    p += 4;
    l = (final[ 2] << 16) | (final[ 8] << 8) | final[14];
    ApTo64(p, l, 4);
    p += 4;
    l = (final[ 3] << 16) | (final[ 9] << 8) | final[15];
    ApTo64(p, l, 4);
    p += 4;
    l = (final[ 4] << 16) | (final[10] << 8) | final[ 5];
    ApTo64(p, l, 4);
    p += 4;
    l =                    final[11]                ;
    ApTo64(p, l, 2);
    p += 2;
    *p = '\0';

    /*
     * Don't leave anything around in vm they could use.
     */
    memset(final, 0, sizeof(final));

}


static int verifyApMD5(const char *pStored, const char *pPasswd)
{
    char result[120];
    const char *pSaltEnd = strchr(pStored + 6, '$');
    if (!pSaltEnd)
        return 1;
        //pSaltEnd = pStored + 14;

    ApMD5Encode((const unsigned char *)pPasswd,
                (const unsigned char *)pStored, pSaltEnd - pStored,
                result);

    return memcmp(result, pSaltEnd + 1, 22);
}


/*
 * This is a best effort implementation. Nothing prevents a compiler from
 * optimizing this function and making it vulnerable to timing attacks, but
 * this method is commonly used in crypto libraries like NaCl.
 *
 * Return value is zero if both strings are equal and nonzero otherwise.
*/
static int timing_safe_strcmp(const char *str1, const char *str2)
{
        const unsigned char *u1;
        const unsigned char *u2;
        int ret;
        int i;

        int len1 = strlen(str1);
        int len2 = strlen(str2);

        /* In our context both strings should always have the same length
         * because they will be hashed passwords. */
        if (len1 != len2)
                return 1;

        /* Force unsigned for bitwise operations. */
        u1 = (const unsigned char *)str1;
        u2 = (const unsigned char *)str2;

        ret = 0;
        for (i = 0; i < len1; ++i)
                ret |= (u1[i] ^ u2[i]);

        return ret;
}

extern "C" char *_crypt_blowfish_rn(const char *key, const char *setting,
        char *output, int size);

static int verifyBcrypt(const char *hash, const char *passwd)
{
    char outhash[BCRYPT_HASHSIZE];

    char *aux;
    aux = _crypt_blowfish_rn(passwd, hash, outhash, BCRYPT_HASHSIZE);
    if (aux == NULL)
        return -1;

    return timing_safe_strcmp(hash, outhash);
}


static int verifyPasswd(const AuthUser *pUser, const char *pStored,
                        const char *pPasswd)
{
    const char *pCrypted;
    switch (pUser->getEncMethod())
    {
    case ENCRYPT_UNKNOWN:
    case ENCRYPT_PLAIN:
        // Not a supported hash. Plain-text passwords are rejected;
        // UserDir::getUser() logs a warning when such a user is loaded.
        break;
    case ENCRYPT_CRYPT:
        // crypt() may return NULL for a setting it does not support.
        pCrypted = crypt(pPasswd, pStored);
        if (pCrypted && strcmp(pStored, pCrypted) == 0)
            return 0;
        // A wrong password is routine; at error level any client could
        // flood the log.
        LS_DBG("[UserDir::authenticate] Failed in ENCRYPT_CRYPT type.");
        break;
    case ENCRYPT_MD5:
        if (verifyMD5(pStored, pPasswd, 0) == 0)
            return 0;
        break;
    case ENCRYPT_APMD5:
        if (verifyApMD5(pStored, pPasswd) == 0)
            return 0;
        break;
    case ENCRYPT_SHA:
        if (verifySHA(pStored, pPasswd, 0) == 0)
            return 0;
        break;
    case ENCRYPT_SMD5:
        if (verifyMD5(pStored, pPasswd, 1) == 0)
            return 0;
        break;
    case ENCRYPT_SSHA:
        if (verifySHA(pStored, pPasswd, 1) == 0)
            return 0;
        break;
    case ENCRYPT_BCRYPT:
        // bcrypt blocks the event loop and each cost step doubles the work;
        // refuse hashes above the limit. UserDir::getUser() logs a warning
        // when such a user is loaded.
        if (getBcryptCost(pStored) > UserDir::getMaxBcryptCost())
            break;
        if (verifyBcrypt(pStored, pPasswd) == 0)
            return 0;
        break;

    }
    return SC_401;
}


/*
 * Password check results are cached as HMAC-SHA256 digests under a random
 * per-process key: a repeated request costs one HMAC instead of a bcrypt or
 * crypt() run, and plain passwords are never kept in memory. The digest is
 * truncated to 128 bits to keep the per-user cache entry small; without the
 * key, matching it still takes about 2^128 online guesses.
 */
static int digestPasswd(const char *pPasswd, unsigned char *pDigest)
{
    static unsigned char s_achKey[32];
    static int s_iKeyReady = 0;
    unsigned char achMac[EVP_MAX_MD_SIZE];
    unsigned int len;

    if (!s_iKeyReady)
    {
        if (RAND_bytes(s_achKey, sizeof(s_achKey)) != 1)
            return LS_FAIL;
        s_iKeyReady = 1;
    }
    if (!HMAC(EVP_sha256(), s_achKey, sizeof(s_achKey),
              (const unsigned char *)pPasswd, strlen(pPasswd), achMac, &len))
        return LS_FAIL;
    memcpy(pDigest, achMac, AUTH_PASSWD_DIGEST_LEN);
    return 0;
}


int UserDir::authenticate(HttpSession *pSession, const char *pUserName,
                          int len,
                          const char *pPasswd, int encryptMethod,
                          const AuthRequired *pRequired)
{
    int ready = 0;
    const AuthUser *pUser = getRequiredUser(pSession, pUserName, len,
                                            pRequired, &ready);
    if (ready != 0)
        return ready;
    if (!pUser || !pUser->isExist())
        return SC_401;
    const char *pStored = pUser->getPasswd();
//    if (( encryptMethod == m_encryptMethod )||
//        ( m_encryptMethod == AuthUser::ENCRYPT_UNKNOWN ))

    //LS_DBG("[UserDir::authenticate] EncMethod %d, pStored %s, passwd %s.",
    //       pUser->getEncMethod(), pStored, pPasswd);
    if (!pStored)
        return SC_401;

    // The cache lives in the AuthUser, which is replaced when the user DB
    // changes, so a cached result never outlives the stored hash it checked.
    unsigned char achDigest[AUTH_PASSWD_DIGEST_LEN];
    int cacheable = (digestPasswd(pPasswd, achDigest) == 0);
    if (cacheable)
    {
        switch (pUser->getCachedPasswdResult(achDigest))
        {
        case AuthUser::PASSWD_MATCH:
            return 0;
        case AuthUser::PASSWD_MISMATCH:
            return SC_401;
        }
    }
    int ret = verifyPasswd(pUser, pStored, pPasswd);
    if (cacheable)
        pUser->setCachedPasswdResult(achDigest, ret == 0);
    return ret;
}


void UserDir::onTimer()
{
    //TODO: to be done
}


AuthRequired::AuthRequired()
    : m_iRequiredType(REQ_VALID_USER)
    , m_pRequired(NULL)
{}


AuthRequired::~AuthRequired()
{
    if (m_pRequired)
        delete m_pRequired;
}


int AuthRequired::parse(const char *pRequired)
{
    static const char *keywords[5] = { "valid-user", "user", "group", "file-owner", "file-group" };
    static int          keywordLen[5] = { 10, 4, 5, 10, 10 };
    while ((*pRequired == ' ') || (*pRequired == '\t'))
        ++pRequired;
    const char *pEnd = pRequired + strlen(pRequired);
    if (m_pRequired)
    {
        delete m_pRequired;
        m_pRequired = NULL;
    }
    m_iRequiredType = REQ_DEFAULT;
    for (int i = 0; i < 5; ++i)
    {
        if (strncasecmp(pRequired, keywords[i], keywordLen[i]) == 0)
        {
            char ch;
            pRequired += keywordLen[i];
            if (((ch = *pRequired++) == ' ') || (!ch) || (ch == '\t'))
            {
                m_iRequiredType = i;
                break;
            }
            else
                return LS_FAIL;
        }
    }
    if ((m_iRequiredType == REQ_USER) || (m_iRequiredType == REQ_GROUP))
    {
        m_pRequired = new StringList();
        int size = m_pRequired->split(pRequired, pEnd, " ,");
        if (m_pRequired->size() > 1 && size > 0)
            m_pRequired->sort();
    }
    return 0;
}


const AutoStr2 *AuthRequired::find(const char *p) const
{
    if (m_pRequired)
        return m_pRequired->bfind(p);
    return NULL;
}


PlainFileUserDir::PlainFileUserDir()
    : m_pUserStore(NULL)
    , m_pGroupStore(NULL)
{
}


PlainFileUserDir::~PlainFileUserDir()
{
    if (m_pUserStore)
        delete m_pUserStore;
    if (m_pGroupStore)
        delete m_pGroupStore;
}


int PlainFileUserDir::setDataStore(const char *pFile, const char *pGroup)
{
    m_pUserStore = new PasswdFile();
    HashDataCache *pCache = new HashDataCache();
    setUserCache(pCache);
    if (!m_pUserStore || !pCache)
        return LS_FAIL;
    m_pUserStore->setDataStoreURI(pFile);
    if (pGroup)
    {
        pCache = new HashDataCache();
        setGroupCache(pCache);
        m_pGroupStore = new GroupFile();
        if (!m_pGroupStore || !pCache)
            return LS_FAIL;
        m_pGroupStore->setDataStoreURI(pGroup);
    }
    return 0;
}

