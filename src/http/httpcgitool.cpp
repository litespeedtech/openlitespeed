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
#include "httpcgitool.h"
#include "ls.h"

#include <http/httpdefs.h>
#include <http/httpextconnector.h>
#include <http/httpmethod.h>
#include <http/httpmime.h>
#include <http/httpreq.h>
#include <http/httpresp.h>
#include <http/httpserverversion.h>
#include <http/httpsession.h>
#include <http/httpstatuscode.h>
#include <http/httpver.h>
#include <http/ip2geo.h>
#include <http/iptoloc.h>
#include <http/clientinfo.h>
#include <http/httpserverconfig.h>
#include <http/requestvars.h>
#include <lsiapi/lsiapi_const.h>
#include <log4cxx/logger.h>
#include <lsr/ls_hash.h>
#include <lsr/ls_str.h>
#include <lsr/ls_strtool.h>
#include <sslpp/hiocrypto.h>
#include <sslpp/sslcert.h>
#include <sslpp/sslutil.h>
#include <util/autostr.h>
#include <util/datetime.h>
#include <util/ienv.h>
#include <util/radixtree.h>
#include <util/stringtool.h>

#include <extensions/fcgi/fcgienv.h>
#include <openssl/x509.h>
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <config.h>

static int parseRespContentLength(const char *pValue, int valLen,
                                  off_t &contentLen)
{
    if (valLen <= 0)
        return LS_FAIL;

    off_t value = 0;
    const char *pEnd = pValue + valLen;
    while (pValue < pEnd)
    {
        if (!isdigit((unsigned char)*pValue))
            return LS_FAIL;
        int digit = *pValue++ - '0';
        if (value > (INT64_MAX - digit) / 10)
            return LS_FAIL;
        value = value * 10 + digit;
    }
    contentLen = value;
    return LS_OK;
}


static bool isRespHeaderNameValid(const char *pName, int nameLen)
{
    if (nameLen <= 0)
        return false;
    const unsigned char *p = (const unsigned char *)pName;
    const unsigned char *pEnd = p + nameLen;
    for (; p < pEnd; ++p)
    {
        if ((*p >= '0' && *p <= '9')
            || (*p >= 'A' && *p <= 'Z')
            || (*p >= 'a' && *p <= 'z'))
            continue;
        switch (*p)
        {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '*': case '+': case '-': case '.': case '^': case '_':
        case '`': case '|': case '~':
            continue;
        default:
            return false;
        }
    }
    return true;
}


static bool isRespHeaderValueValid(const char *pValue, int valLen)
{
    const unsigned char *p = (const unsigned char *)pValue;
    const unsigned char *pEnd = p + valLen;
    for (; p < pEnd; ++p)
    {
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f)
            return false;
    }
    return true;
}


static inline bool isHeaderOws(char ch)
{
    return ch == ' ' || ch == '\t';
}


static bool isProxyAuthenticationField(const char *name, int len)
{
    return (len == 18 && strncasecmp(name, "Proxy-Authenticate", 18) == 0)
           || (len == 25
               && strncasecmp(name, "Proxy-Authentication-Info", 25) == 0);
}


static bool hasRespConnectionToken(const char *value, int valueLen,
                                   const char *token, int tokenLen)
{
    const char *end = value + valueLen;
    while (value < end)
    {
        const char *itemEnd = (const char *)memchr(value, ',', end - value);
        if (itemEnd == NULL)
            itemEnd = end;
        while (value < itemEnd && (*value == ' ' || *value == '\t'))
            ++value;
        const char *trimmedEnd = itemEnd;
        while (trimmedEnd > value
               && (trimmedEnd[-1] == ' ' || trimmedEnd[-1] == '\t'))
            --trimmedEnd;
        if (trimmedEnd - value == tokenLen
            && strncasecmp(value, token, tokenLen) == 0)
            return true;
        value = itemEnd + (itemEnd < end);
    }
    return false;
}


static int processRespConnectionTokens(HttpExtConnector *connector,
                                       const char *value, int valueLen)
{
    const char *end = value + valueLen;
    while (value < end)
    {
        const char *itemEnd = (const char *)memchr(value, ',', end - value);
        if (itemEnd == NULL)
            itemEnd = end;
        while (value < itemEnd && (*value == ' ' || *value == '\t'))
            ++value;
        const char *trimmedEnd = itemEnd;
        while (trimmedEnd > value
               && (trimmedEnd[-1] == ' ' || trimmedEnd[-1] == '\t'))
            --trimmedEnd;
        int tokenLen = trimmedEnd - value;
        if (tokenLen > 0)
        {
            if (!isRespHeaderNameValid(value, tokenLen)
                || connector->addRespConnectionToken(value, tokenLen)
                                                        == LS_FAIL)
                return LS_FAIL;
            HttpRespHeaders &headers = connector->getHttpSession()->getResp()
                                                ->getRespHeaders();
            HttpRespHeaders::INDEX index = HttpRespHeaders::getIndex(
                                                value, tokenLen);
            const char *existing;
            int existingLen;
            if (index != HttpRespHeaders::H_HEADER_END)
                headers.del(index);
            else if (headers.getHeader(value, tokenLen, &existing,
                                       existingLen) == 0)
                headers.del(value, tokenLen);
        }
        value = itemEnd + (itemEnd < end);
    }
    return LS_OK;
}


static int checkRespHeaderSize(HttpExtConnector *pExtConn, int nameLen,
                               int valLen)
{
    uint32_t limit =
        HttpServerConfig::getInstance().getMaxDynRespHeaderLen();
    if (limit > HRH_MAX_LEN)
        limit = HRH_MAX_LEN;

    uint64_t fieldSize = (nameLen >= 0 && valLen >= 0)
                       ? (uint64_t)nameLen + valLen + 4
                       : UINT64_MAX;
    if (nameLen >= 0 && valLen >= 0 && fieldSize <= limit)
        return LS_OK;

    LS_ERROR(pExtConn, "Dynamic response header field size %llu exceeds the "
             "per-header limit %u; aborting request.",
             (unsigned long long)fieldSize, limit);
    pExtConn->abortReq();
    pExtConn->errResponse(SC_500, NULL);
    return HttpCgiTool::RESP_HEADER_ERR_SET;
}


static int processInvalidRespHeader(HttpExtConnector *pExtConn,
                                    const char *pName, int nameLen, int valLen)
{
    int ret = checkRespHeaderSize(pExtConn, nameLen, valLen);
    if (ret != LS_OK)
        return ret;
    if (pExtConn->getRespState() & HEC_RESP_PROXY)
        return LS_FAIL;

    // Do not hide invalid framing fields even for application backends.
    HttpRespHeaders::INDEX index = HttpRespHeaders::getIndex(pName, nameLen);
    if (index == HttpRespHeaders::H_CONTENT_LENGTH
        || index == HttpRespHeaders::H_TRANSFER_ENCODING)
        return LS_FAIL;

    // Do not copy untrusted names or values containing controls into the log.
    LS_WARN(pExtConn, "Ignoring malformed application response header "
            "(name length: %d, value length: %d).", nameLen, valLen);
    return LS_OK;
}


int HttpCgiTool::processContentType(HttpSession *pSession,
                                    const char *pValue, int valLen)
{
    HttpResp *pResp = pSession->getResp();
    HttpReq *pReq = pSession->getReq();
    const char *p;
    const AutoStr2 *pCharset = NULL;
    if (pReq->getStatusCode() == SC_304)
        return 0;

    if (HttpMime::needCharset(pValue, valLen))
    {
        pCharset = pReq->getDefaultCharset();
        if (pCharset && (p = (char *)memchr(pValue, ';', valLen)) != NULL)
        {
            const char *pEnd = pValue + valLen;
            ++p;
            while (p < pEnd && isHeaderOws(*p))
                ++p;
            if (pEnd - p >= 8 && strncmp(p, "charset=", 8) == 0)
            {
                pCharset = NULL;
            }
        }
    }
    return pResp->setContentTypeHeader(pValue, valLen, pCharset);
}


//Classifies a Content-Encoding value holding a single coding. A list of
//codings, e.g. "br, zstd", is OTHER: OLS can only undo or label one.
int HttpCgiTool::parseContentEncoding(const char *pValue, int valLen)
{
    if (!pValue || valLen <= 0)
        return UPSTREAM_ENCODING_OTHER;
    const char *pEnd = pValue + valLen;
    while (pValue < pEnd && (*pValue == ' ' || *pValue == '\t'))
        ++pValue;
    while (pEnd > pValue && (pEnd[-1] == ' ' || pEnd[-1] == '\t'))
        --pEnd;
    valLen = pEnd - pValue;
    switch (valLen)
    {
    case 2:
        if (strncasecmp(pValue, "br", 2) == 0)
            return UPSTREAM_ENCODING_BR;
        break;
    case 4:
        if (strncasecmp(pValue, "gzip", 4) == 0)
            return UPSTREAM_ENCODING_GZIP;
        if (strncasecmp(pValue, "none", 4) == 0)
            return UPSTREAM_ENCODING_NONE;
        break;
    case 6:
        if (strncasecmp(pValue, "x-gzip", 6) == 0)
            return UPSTREAM_ENCODING_GZIP;
        break;
    case 7:
        if (strncasecmp(pValue, "deflate", 7) == 0)
            return UPSTREAM_ENCODING_DEFLATE;
        break;
    case 8:
        if (strncasecmp(pValue, "identity", 8) == 0)
            return UPSTREAM_ENCODING_NONE;
        break;
    }
    return UPSTREAM_ENCODING_OTHER;
}


//Classifies all Content-Encoding fields of a response. Repeated fields form
//one coding list, e.g. "gzip" then "zstd", so more than one is OTHER.
int HttpCgiTool::getContentEncoding(HttpRespHeaders &headers)
{
    struct iovec iov[2];
    int count = headers.getHeader(HttpRespHeaders::H_CONTENT_ENCODING, iov, 2);
    if (count <= 0)
        return UPSTREAM_ENCODING_NONE;
    if (count > 1)
        return UPSTREAM_ENCODING_OTHER;
    return parseContentEncoding((const char *)iov[0].iov_base, iov[0].iov_len);
}


int HttpCgiTool::processHeaderLine(HttpExtConnector *pExtConn,
                                   const char *pName, int nameLen,
                                   const char *pValue, int valLen)
{
    HttpRespHeaders::INDEX index;

    if (!isRespHeaderNameValid(pName, nameLen)
        || !isRespHeaderValueValid(pValue, valLen))
        return processInvalidRespHeader(pExtConn, pName, nameLen, valLen);
    index = HttpRespHeaders::getIndex(pName, nameLen);
    if ((pExtConn->getRespState() & HEC_RESP_PROXY)
        && index != HttpRespHeaders::H_CONTENT_LENGTH
        && index != HttpRespHeaders::H_TRANSFER_ENCODING
        && pExtConn->isRespConnectionToken(pName, nameLen))
        return 0;
    if ((pExtConn->getRespState() & HEC_RESP_PROXY)
        && ((nameLen == 2 && strncasecmp(pName, "TE", 2) == 0)
            || (nameLen == 7 && strncasecmp(pName, "Trailer", 7) == 0)))
        return 0;
    if ((pExtConn->getRespState() & HEC_RESP_PROXY)
        && isProxyAuthenticationField(pName, nameLen))
        return 0;
    if (index < HttpRespHeaders::H_HEADER_END)
        return processHeaderLine(pExtConn, index, pName, nameLen, pValue,
                                 valLen);

    int ret = checkRespHeaderSize(pExtConn, nameLen, valLen);
    if (ret != LS_OK)
        return ret;
    return pExtConn->getHttpSession()->getResp()->appendHeader(
               pName, nameLen, pValue, valLen);
}


int HttpCgiTool::processHeaderLine(HttpExtConnector *pExtConn,
                                   const char  *pLineBegin,
                                   const char *pLineEnd)
{
    HttpRespHeaders::INDEX index;
    //int tmpIndex;
    const char *pKeyEnd = NULL;
    const char *pValue = pLineBegin;
    int &status = pExtConn->getRespState();
    int nameLen = 0;

    pKeyEnd = (char *)memchr(pLineBegin, ':', pLineEnd - pLineBegin);
    if (pKeyEnd != NULL)
    {
        pValue = pKeyEnd + 1;
        while (pValue < pLineEnd && isHeaderOws(*pValue))
            ++pValue;
        while (pKeyEnd > pLineBegin && isHeaderOws(pKeyEnd[-1]))
            --pKeyEnd;
        nameLen = pKeyEnd - pLineBegin;
        if (nameLen <= 0)
            return processInvalidRespHeader(pExtConn, pLineBegin, nameLen,
                                            pLineEnd - pValue);
        index = HttpRespHeaders::getIndex(pLineBegin, nameLen);
    }
    else
    {
        return processInvalidRespHeader(pExtConn, pLineBegin, 0,
                                        pLineEnd - pLineBegin);
    }
    if (pKeyEnd != NULL
        && (!isRespHeaderNameValid(pLineBegin, nameLen)
            || !isRespHeaderValueValid(pValue, pLineEnd - pValue)))
        return processInvalidRespHeader(pExtConn, pLineBegin, nameLen,
                                        pLineEnd - pValue);
    // Interim fields must not modify the final response or connection tokens.
    if (status & HEC_RESP_INFORMATIONAL)
        return 0;
    if (index == HttpRespHeaders::H_HEADER_END
        && (status & HEC_RESP_AUTHORIZED))
    {
        int ret = checkRespHeaderSize(pExtConn, nameLen,
                                      pLineEnd - pValue);
        if (ret != LS_OK)
            return ret;
        if (pKeyEnd != NULL && pKeyEnd > pLineBegin + 9
            && strncasecmp(pLineBegin, "Variable-", 9) == 0)
        {
            pExtConn->getHttpSession()->getReq()->addEnv(
                pLineBegin + 9, pKeyEnd - pLineBegin - 9,
                pValue, pLineEnd - pValue);
        }
        return 0;
    }
    HttpReq *pReq = pExtConn->getHttpSession()->getReq();
    if (pExtConn->getHttpSession()->getState() == HSS_REDIRECT
        && pReq->getRedirHdrs() )
    {
        int ret = checkRespHeaderSize(pExtConn, nameLen,
                                      pLineEnd - pValue);
        if (ret != LS_OK)
            return ret;
        pReq->appendRedirHdr(pLineBegin, pLineEnd - pLineBegin);
        return 0;
    }
    return processHeaderLine(pExtConn, index, pLineBegin, nameLen, pValue,
                             pLineEnd - pValue);
}


int HttpCgiTool::processHeaderLine2(HttpExtConnector *pExtConn,
                                   int index, const char *pName, int nameLen,
                                   const char *pValue, int valLen)
{
    HttpResp *pResp = pExtConn->getHttpSession()->getResp();
    HttpReq *pReq = pExtConn->getHttpSession()->getReq();
    int &status = pExtConn->getRespState();
    int tmpIndex;
    int tmpLen;

    if ((status & HEC_RESP_PROXY)
        && index != HttpRespHeaders::H_CONTENT_LENGTH
        && index != HttpRespHeaders::H_TRANSFER_ENCODING
        && pExtConn->isRespConnectionToken(pName, nameLen))
        return 0;

    if ((status & HEC_RESP_PROXY)
        && (index == HttpRespHeaders::H_UPGRADE
            || (nameLen == 2 && strncasecmp(pName, "TE", 2) == 0)
            || (nameLen == 7 && strncasecmp(pName, "Trailer", 7) == 0)))
        return 0;

    switch (index)
    {
    case HttpRespHeaders::H_CONTENT_TYPE:
        if (pReq->getStatusCode() == SC_304)
            return 0;
        //HttpCgiTool::processExpires(pReq, pResp, pValue);
        return processContentType(pExtConn->getHttpSession(), pValue, valLen);
    case HttpRespHeaders::H_CONTENT_ENCODING:
        if (pReq->getStatusCode() == SC_304)
            return 0;
        tmpIndex = parseContentEncoding(pValue, valLen);
        if (tmpIndex == UPSTREAM_ENCODING_NONE)
            return 0;
        //A repeated field appends to the coding list, e.g. "gzip" then
        //"zstd", so the combined value is a stack OLS cannot decode.
        if (pResp->getRespHeaders().getHeader(
                HttpRespHeaders::H_CONTENT_ENCODING, &tmpLen) != NULL)
            tmpIndex = UPSTREAM_ENCODING_OTHER;
        switch (tmpIndex)
        {
        case UPSTREAM_ENCODING_GZIP:
            pReq->orGzip(UPSTREAM_GZIP);
            break;
        case UPSTREAM_ENCODING_DEFLATE:
            pReq->orGzip(UPSTREAM_DEFLATE);
            break;
        case UPSTREAM_ENCODING_BR:
            pReq->orBr(UPSTREAM_BR);
            break;
        default:
            //An encoding OLS cannot decode, e.g. "zstd". Compressing it
            //again would stack a second encoding on it, so pass it through.
            //Also drop upstream bits an earlier field set.
            pReq->andGzip(~(GZIP_ENABLED | UPSTREAM_GZIP | UPSTREAM_DEFLATE));
            pReq->andBr(~(BR_ENABLED | UPSTREAM_BR));
            break;
        }
        break;
    case HttpRespHeaders::H_CONTENT_DISPOSITION:
        pReq->appendRedirHdr(pName, pValue + valLen - pName);
        break;
    case HttpRespHeaders::H_LOCATION:
        if ((status & HEC_RESP_PROXY) || (pReq->getStatusCode() != SC_200))
            break;
        //fall through
    case HttpRespHeaders::H_LITESPEED_LOCATION:
        //proxy Location never falls through; drop the internal redirect
        //control from proxy backends instead of forwarding it to the client.
        if (status & HEC_RESP_PROXY)
            return 0;
        if (valLen <= 0 || *pValue != '/')
        {
            //set status code to 307
            pReq->setStatusCode(SC_302);
        }
        else
        {
            if ((pReq->getStatusCode() == SC_404) ||
                (index == HttpRespHeaders::H_LITESPEED_LOCATION))
                pReq->setStatusCode(SC_200);
            if (index == HttpRespHeaders::H_LITESPEED_LOCATION)
            {
                if (pReq->locationToUrl(pValue, valLen) == LS_FAIL)
                    return LS_FAIL;
            }
            else
                pReq->setLocation(pValue, valLen);
            pExtConn->getHttpSession()->changeHandler();
            //status |= HEC_RESP_LOC_SET;
            return 0;
        }
        break;
    case HttpRespHeaders::H_CGI_STATUS:
        if (status & HEC_RESP_PROXY)
            return 0;
        tmpIndex = (valLen >= 3)
                   ? HttpStatusCode::getInstance().codeToIndex(pValue)
                   : -1;
        if (tmpIndex != -1)
        {
            pReq->updateNoRespBodyByStatus(tmpIndex);
            if ((tmpIndex >= SC_300) && (tmpIndex < SC_400))
            {
                if (pReq->getLocation() != NULL)
                {
                    pResp->appendHeader("location: ", 10,
                                        pReq->getLocation(), pReq->getLocationLen());
                    pReq->clearLocation();
                }
            }
            if ((status & HEC_RESP_AUTHORIZER) && (tmpIndex == SC_200))
                status |= HEC_RESP_AUTHORIZED;
            if (tmpIndex == SC_444)
            {
                pExtConn->getHttpSession()->process444(
                    (valLen > 4) ? pValue + 4 : "", (valLen > 4) ? valLen - 4 : 0);
                return -1;
            }
        }
        return 0;
    case HttpRespHeaders::H_TRANSFER_ENCODING:
        if ((status & HEC_RESP_PROXY) && pReq->noRespBody()
            && pReq->getMethod() != HttpMethod::HTTP_HEAD
            && pReq->getStatusCode() != SC_304)
            return LS_FAIL;
        if (valLen == 7 && strncasecmp(pValue, "chunked", 7) == 0)
        {
            if ((status & HEC_RESP_PROXY)
                && pExtConn->getRespContentLen() != LSI_BODY_SIZE_UNKNOWN)
            {
                //A repeated chunked coding is ambiguous.
                if (!(status & HEC_RESP_CONT_LEN))
                    return LS_FAIL;
                //RFC 9112 6.3: Transfer-Encoding overrides Content-Length.
                LS_DBG_L(pExtConn->getHttpSession()->getLogSession(),
                         "Drop backend Content-Length sent with chunked "
                         "Transfer-Encoding.");
                status &= ~HEC_RESP_CONT_LEN;
                pReq->clearContextState(RESP_CONT_LEN_SET);
            }
            pResp->setContentLen(LSI_BODY_SIZE_CHUNK);
            pExtConn->setRespContentLen(LSI_BODY_SIZE_CHUNK);
        }
        else
        {
            LS_DBG_H(pExtConn->getHttpSession()->getLogSession(),
                    "bad encoding value, `%.*s: %.*s`", nameLen, pName,
                    valLen, pValue);
            // Only a proxied body is framed by this field.  Other backend
            // protocols frame the body themselves, so the field is dropped.
            if (status & HEC_RESP_PROXY)
                return LS_FAIL;
        }
        return 0;
    case HttpRespHeaders::H_SET_COOKIE:
        //pReq->getRespCacheCtrl().setHasCookie();
        pReq->processSetCookieHeader(pValue, valLen);
        break;

    case HttpRespHeaders::H_PROXY_CONNECTION:
    case HttpRespHeaders::H_CONNECTION:
        if ((status & HEC_RESP_PROXY)
            && processRespConnectionTokens(pExtConn, pValue, valLen)
                                                            == LS_FAIL)
            return LS_FAIL;
        if (hasRespConnectionToken(pValue, valLen, "close", 5))
            status |= HEC_RESP_CONN_CLOSE;
        return 0;
    case HttpRespHeaders::H_CONTENT_LENGTH:
        off_t lContentLen;
        //RFC 9112 6.3: Transfer-Encoding overrides Content-Length.
        if ((status & HEC_RESP_PROXY)
            && pExtConn->getRespContentLen() == LSI_BODY_SIZE_CHUNK)
            return 0;
        if (parseRespContentLength(pValue, valLen, lContentLen) == LS_FAIL)
            return LS_FAIL;
        if ((status & HEC_RESP_PROXY) && pReq->noRespBody()
            && pReq->getMethod() != HttpMethod::HTTP_HEAD
            && pReq->getStatusCode() != SC_304)
        {
            if (lContentLen != 0)
                return LS_FAIL;
            if (pReq->getStatusCode() == SC_204)
                return 0;
        }
        if (status & HEC_RESP_CONT_LEN)
        {
            if (lContentLen != pExtConn->getRespContentLen())
            {
                LS_WARN(pExtConn->getHttpSession()->getLogSession(),
                        "Conflicting backend response Content-Length: %lld.",
                        (long long)lContentLen);
                return LS_FAIL;
            }
            return 0;
        }
        if (pResp->getContentLen() == LSI_BODY_SIZE_UNKNOWN)
        {
            if (lContentLen >= 0)
            {
                if (lContentLen > HttpServerConfig::getInstance().getMaxDynRespLen())
                {
                    LS_WARN(pExtConn->getHttpSession()->getLogSession(),
                            "Response content-length: %lld is over the limit "
                            "%lld, abort the request.", (long long)lContentLen,
                            (long long)HttpServerConfig::getInstance()
                                                        .getMaxDynRespLen());
                    //NOTE: do not end the response from here, the response
                    //header is still being parsed. Ending it would recycle
                    //this connector and the ext connection while the parser
                    //and the ext connection read loop are still using them.
                    //Just flag the error, the request is finished by the
                    //event loop after the read loop unwinds.
                    pExtConn->abortReq();
                    pExtConn->errResponse(SC_413, NULL);
                    return RESP_HEADER_ERR_SET;
                }
                else
                {
                    pExtConn->setRespContentLen(lContentLen);
                    pResp->setContentLen(lContentLen);
                }
                status |= HEC_RESP_CONT_LEN;
                pReq->orContextState(RESP_CONT_LEN_SET);
            }
        }
    //fall through
    case HttpRespHeaders::H_KEEP_ALIVE:
    case HttpRespHeaders::H_SERVER:
    case HttpRespHeaders::H_DATE:
        return 0;
    default:
        //"script-control: no-abort" is not supported

        if (11 == nameLen && 0 == strncasecmp(pName, "Lsrecaptcha", 11)
            && 1 == valLen && '1' == *pValue)
        {
            if (status & HEC_RESP_PROXY)
                return 0;
            pExtConn->getHttpSession()->checkSuccessfulRecaptcha();
            return 0;
        }
        break;
    }
    return 1;
}


void HttpCgiTool::processStatusCode(HttpExtConnector *connector, int code)
{
    connector->getHttpSession()->getReq()->updateNoRespBodyByStatus(code);
}


int HttpCgiTool::processHeaderLine(HttpExtConnector *pExtConn,
                                   int index, const char *pName, int nameLen,
                                   const char *pValue, int valLen)
{
    int ret = checkRespHeaderSize(pExtConn, nameLen, valLen);
    if (ret != LS_OK)
        return ret;

    if ((pExtConn->getRespState() & HEC_RESP_PROXY)
        && isProxyAuthenticationField(pName, nameLen))
        return 0;
    ret = processHeaderLine2(pExtConn, index, pName, nameLen,
                             pValue, valLen);
    if (ret == 1)
    {
        LS_DBG_H(pExtConn->getHttpSession()->getLogSession(),
                "append response header: %.*s: %.*s", nameLen, pName,
                valLen, pValue);
        return pExtConn->getHttpSession()->getResp()->appendHeader(
                    index, pName, nameLen, pValue, valLen);
    }
    return ret;
}


int HttpCgiTool::parseRespHeader(HttpExtConnector *pExtConn,
                                 const char *pBuf, int size)
{
    int &status = pExtConn->getRespState();
    const char *pEnd = pBuf + size;
    const char *pLineEnd;
    const char *pLineBegin;
    const char *pCur = pBuf;
    const char *pValue;
    while (pCur < pEnd)
    {
        pLineBegin = pCur;
        pLineEnd = (const char *)memchr(pCur, '\n', pEnd - pCur);
        if (pLineEnd == NULL)
            break;
        pCur = pLineEnd + 1;
        if (status & HEC_RESP_PROXY)
        {
            if (pLineEnd > pLineBegin && pLineEnd[-1] == '\r')
                --pLineEnd;
            else
                status |= HEC_RESP_CONN_CLOSE;
            // Accept LF delimiters, but never hide an extra carriage return.
            if (pLineEnd > pLineBegin && pLineEnd[-1] == '\r')
                return LS_FAIL;
        }
        else
        {
            while ((pLineEnd > pLineBegin) && (*(pLineEnd - 1) == '\r'))
                --pLineEnd;
        }
        if (pLineEnd == pLineBegin)
        {
            if ((status & HEC_RESP_PROXY) && !(status & HEC_RESP_NPH2))
                return LS_FAIL;
            if (status & HEC_RESP_INFORMATIONAL)
            {
                status &= ~(HEC_RESP_INFORMATIONAL | HEC_RESP_NPH2);
                continue;
            }
            //empty line detected
            status |= HttpReq::HEADER_OK;
            break;
        }
        if ((status & HEC_RESP_PROXY)
            && (*pLineBegin == ' ' || *pLineBegin == '\t'))
            return LS_FAIL;
        pValue = pLineBegin;
        while (pLineEnd > pValue && isHeaderOws(pLineEnd[-1]))
            --pLineEnd;
        if (pValue == pLineEnd)
            continue;
        int index;
        if (pLineEnd - pValue >= 5 && memcmp(pValue, "HTTP/", 5) == 0)
        {
            if ((status & HEC_RESP_NPH2) || pLineEnd - pValue < 12
                || memcmp(pValue, "HTTP/1.", 7) != 0
                || (pValue[7] != '0' && pValue[7] != '1')
                || pValue[8] != ' '
                || (pLineEnd - pValue > 12
                    && pValue[12] != ' ' && pValue[12] != '\t')
                || !isRespHeaderValueValid(pValue + 12,
                                            pLineEnd - pValue - 12))
                return LS_FAIL;
            if (pValue[7] == '0')
                status |= HEC_RESP_HTTP_10 | HEC_RESP_CONN_CLOSE;
            pValue += 9;
            index = HttpStatusCode::getInstance().codeToIndex(pValue);
            if (index == -1)
                return LS_FAIL;
            if ((status & HEC_RESP_PROXY) && index < SC_200)
            {
                if (index == SC_101)
                    return LS_FAIL;
                status |= HEC_RESP_INFORMATIONAL | HEC_RESP_NPH2;
                continue;
            }
            pExtConn->getHttpSession()->getReq()->updateNoRespBodyByStatus(index);
            status |= HEC_RESP_NPH2;
            if ((status & HEC_RESP_AUTHORIZER) && (index == SC_200))
                status |= HEC_RESP_AUTHORIZED;
            if (index == SC_444)
            {
                if (status & HEC_RESP_PROXY)
                    return LS_FAIL;
                int optionLen = pLineEnd - pValue;
                pExtConn->getHttpSession()->process444(
                    (optionLen > 4) ? pValue + 4 : "",
                    (optionLen > 4) ? optionLen - 4 : 0);
                return -1;
            }
            continue;
        }
        if ((status & HEC_RESP_PROXY) && !(status & HEC_RESP_NPH2))
            return LS_FAIL;
        int ret = processHeaderLine(pExtConn, pValue,  pLineEnd);
        if (ret < 0)
            return ret;
    }
    if ((status & (HEC_RESP_PROXY | HttpReq::HEADER_OK))
        == (HEC_RESP_PROXY | HttpReq::HEADER_OK))
    {
        HttpReq *pReq = pExtConn->getHttpSession()->getReq();
        if (!pReq->noRespBody()
            && pExtConn->getRespContentLen() == LSI_BODY_SIZE_UNKNOWN)
            status |= HEC_RESP_CONN_CLOSE;
    }
    return pCur - pBuf;
}


static char DEFAULT_PATH[] =
    "/bin:/usr/bin:/usr/ucb:/usr/bsd:/usr/local/bin";
static int DEFAULT_PATHLEN = sizeof(DEFAULT_PATH) - 1;
#define CGI_FWD_HEADERS 12
int HttpCgiTool::buildEnv(IEnv *pEnv, HttpSession *pSession)
{
    HttpReq *pReq = pSession->getReq();
    int n;
    pEnv->add("GATEWAY_INTERFACE", 17, "CGI/1.1", 7);
    if (getenv("PATH") == NULL)
        pEnv->add("PATH", 4, DEFAULT_PATH, DEFAULT_PATHLEN);
    n = pReq->getVersion();
    pEnv->add("SERVER_PROTOCOL", 15,
              HttpVer::getVersionString(n),
              HttpVer::getVersionStringLen(n));
    const char *pServerStr;
    pServerStr = HttpServerVersion::getVersion();
    n = HttpServerVersion::getVersionLen();
    pEnv->add("SERVER_SOFTWARE", 15, pServerStr, n);
    n = pReq->getMethod();
    pEnv->add("REQUEST_METHOD", 14, HttpMethod::get(n),
              HttpMethod::getLen(n));



//    //TODO: do nslookup
//
//    tmp = dnslookup(r->cn->peer.sin_addr, r->c->dns);
//    if (tmp) {
//            ADD_ENV(pEnv, "REMOTE_HOST", tmp);
//            free(tmp);
//    }
//
//    //ADD_ENV(pEnv, "REMOTE_HOST", achTemp );

    addSpecialEnv(pEnv, pReq);
    buildCommonEnv(pEnv, pSession);
    addHttpHeaderEnv(pEnv, pReq);
    pEnv->add(0, 0, 0, 0);
    return 0;
}


static char GISS_ENV[128];

static int GISS_ENV_LEN;
void HttpCgiTool::buildServerEnv()
{
    GISS_ENV_LEN = ls_snprintf(GISS_ENV, sizeof(GISS_ENV) - 1,
                               "\021\007GATEWAY_INTERFACECGI/1.1"
                               "\017%cSERVER_SOFTWARE",
                               HttpServerVersion::getVersionLen());
    memmove(&GISS_ENV[GISS_ENV_LEN], HttpServerVersion::getVersion(),
            HttpServerVersion::getVersionLen());
    GISS_ENV_LEN += HttpServerVersion::getVersionLen();
}


int HttpCgiTool::buildFcgiEnv(FcgiEnv *pEnv, HttpSession *pSession)
{
    static const char *SP_ENVs[] =
    {
        "\017\010SERVER_PROTOCOLHTTP/1.1",
        "\017\010SERVER_PROTOCOLHTTP/1.0",
        "\017\010SERVER_PROTOCOLHTTP/0.9"
    };
    static const char *RM_ENVs[10] =
    {
        "\016\007REQUEST_METHODUNKNOWN",
        "\016\007REQUEST_METHODOPTIONS",
        "\016\003REQUEST_METHODGET",
        "\016\004REQUEST_METHODHEAD",
        "\016\004REQUEST_METHODPOST",
        "\016\003REQUEST_METHODPUT",
        "\016\006REQUEST_METHODDELETE",
        "\016\005REQUEST_METHODTRACE",
        "\016\007REQUEST_METHODCONNECT",
        "\016\004REQUEST_METHODMOVE"

    };

    static int RM_ENV_LEN[10] =
    {   23, 23, 19, 20, 20, 19, 22, 21, 23, 20 };


    HttpReq *pReq = pSession->getReq();
    int n;

    pEnv->add(GISS_ENV, GISS_ENV_LEN);
    n = pReq->getVersion();
    pEnv->add(SP_ENVs[n], 25);
    n = pReq->getMethod();
    if (n < 10)
        pEnv->add(RM_ENVs[n], RM_ENV_LEN[n]);
    else
        pEnv->add("REQUEST_METHOD", 016, HttpMethod::get(n),
                  HttpMethod::getLen(n));

    addSpecialEnv(pEnv, pReq);
    buildCommonEnv(pEnv, pSession);
    addHttpHeaderEnv(pEnv, pReq);
    return 0;
}


int HttpCgiTool::addSpecialEnv(IEnv *pEnv, HttpReq *pReq)
{
    const AutoStr2 *psTemp = pReq->getRealPath();
    if (psTemp)
        pEnv->add("SCRIPT_FILENAME", 15, psTemp->c_str(), psTemp->len());
    pEnv->add("QUERY_STRING", 12, pReq->getQueryString(),
              pReq->getQueryStringLen());
    //const char * pTemp = pReq->getOrgURI();
    const char *pTemp = pReq->getURI();
    pEnv->add("SCRIPT_NAME", 11, pTemp, pReq->getScriptNameLen());
    return 0;
}


static int addEnv(void *pObj, void *pUData, const char *pKey, int iKeyLen)
{
    IEnv *pEnv = (IEnv *)pUData;
    ls_strpair_t *pPair = (ls_strpair_t *)pObj;
    pEnv->add(ls_str_cstr(&pPair->key), ls_str_len(&pPair->key),
              ls_str_cstr(&pPair->val), ls_str_len(&pPair->val));
    return 0;
}


int HttpCgiTool::buildCommonEnv(IEnv *pEnv, HttpSession *pSession)
{
    int count = 0;
    HttpReq *pReq = pSession->getReq();
    int isPython = pReq->isPythonContext();
    const char *pTemp;
    int n;
    char buf[128];
    RadixNode *pNode;

    int set_ns = 0, set_bwrap = 0;
    const HttpVHost *pVHost = pReq->getVHost();

    LS_DBG("httpcgitool:  Check bwrap, pVHost: %p\n", pVHost);

    if ((pVHost && pVHost->enableBwrap()) ||
        (!pVHost && HttpServerConfig::getInstance().getBwrap() == HttpServerConfig::BWRAP_ON))
    {
        int from_vhost = pVHost && pVHost->enableBwrap();
        set_bwrap = 1;
        LS_DBG("Enabling bwrap from %s\n", from_vhost ? "VHost" : "ServerConfig");
    }
    else
        LS_DBG("pVHost enableBwrap: %d, procConfig.getBwrap: %d\n",
               pVHost && pVHost->enableBwrap(), HttpServerConfig::getInstance().getBwrap());
    if (set_bwrap)
    {
        const char *enable_title = (char *)"LS_BWRAP";
        pEnv->add(enable_title, "1");
        ++count;
        if (HttpServerConfig::getInstance().getBwrapCmdLine())
        {
            const char *cmdline_title = (char *)"LS_BWRAP_CMDLINE";
            LS_DBG("Rebuild add env: %s\n", HttpServerConfig::getInstance().getBwrapCmdLine());
            pEnv->add(cmdline_title, HttpServerConfig::getInstance().getBwrapCmdLine());
            ++count;
        }
    }
    else if ((pVHost && pVHost->enableNS()) ||
             (!pVHost && HttpServerConfig::getInstance().getNS() == HttpServerConfig::NS_ON))
    {
        int from_vhost = pVHost && pVHost->enableNS();
        set_ns = 1;
        LS_DBG("Enabling namespace from %s\n", from_vhost ? "VHost" : "ServerConfig");
    }
    else
        LS_DBG("pVHost enableNS: %d, procConfig.getNS: %d\n",
               pVHost && pVHost->enableNS(), HttpServerConfig::getInstance().getNS());
    if (set_ns)
    {
        const char *enable_title = (char *)"LS_NS";
        pEnv->add(enable_title, "1");
        ++count;
        if (HttpServerConfig::getInstance().getNSConf())
        {
            const char *cmdline_title = (char *)"LS_NS_CONF";
            LS_DBG("Rebuild add env: %s\n", HttpServerConfig::getInstance().getNSConf());
            pEnv->add(cmdline_title, HttpServerConfig::getInstance().getNSConf());
            ++count;
        }
        if (pVHost && pVHost->enableNS())
        {
            const char *cmdline_title = (char *)"LS_NS_VHOST";
            LS_DBG("Rebuild add env: %s\n", pVHost->getName());
            pEnv->add(cmdline_title, pVHost->getName());
            ++count;
            if (pVHost->getNSConf2())
            {
                const char *cmdline_title = (char *)"LS_NS_CONF2";
                LS_DBG("Rebuild add env: %s\n", pVHost->getNSConf2());
                pEnv->add(cmdline_title, pVHost->getNSConf2());
                ++count;
            }
        }
    }

    pTemp = pReq->getAuthUser();
    if (pTemp && *pTemp)
    {
        //NOTE: only Basic is support now
        pEnv->add("AUTH_TYPE", 9, "Basic", 5);
        pEnv->add("REMOTE_USER", 11, pTemp, strlen(pTemp));
        count += 2;
    }
    //ADD_ENV("REMOTE_IDENT", "" )        //TODO: not supported yet
    //extensions of CGI/1.1
    const AutoStr2 *pStr = pReq->getDocRoot();
    if (!isPython)
        pEnv->add("DOCUMENT_ROOT", 13,
                  pStr->c_str(), pStr->len() - 1);


    pEnv->add("REMOTE_ADDR", 11, pSession->getPeerAddrString(),
              pSession->getPeerAddrStrLen());

    n = ls_snprintf(buf, 10, "%hu", pSession->getRemotePort());
    pEnv->add("REMOTE_PORT", 11, buf, n);

    n = pSession->getServerAddrStr(buf, 128);

    pEnv->add("SERVER_ADDR", 11, buf, n);

    pEnv->add("SERVER_NAME", 11, pReq->getHostStr(),  pReq->getHostStrLen());
    count += 5 - isPython;

    pStr = pReq->getVHost()->getAdminEmails();
    if (pStr->c_str())
    {
        pEnv->add("SERVER_ADMIN", 12, pStr->c_str(), pStr->len());
        ++count;
    }


    char *pBuf = buf;
    n = RequestVars::getReqVar(pSession, REF_SERVER_PORT, pBuf, 128);
    pEnv->add("SERVER_PORT", 11, pBuf, n);

    pEnv->add("REQUEST_URI", 11, pReq->getOrgReqURL(),
              pReq->getOrgReqURLLen());
    count += 2;

    n = pReq->getPathInfoLen();
    if (n > 0)
    {
        pEnv->add("PATH_INFO", 9, pReq->getPathInfo(), n);
        ++count;
        if (!isPython)
        {
            int m;
            char achTranslated[10240];
            m =  pReq->translatePath(pReq->getPathInfo(), n,
                                    achTranslated, sizeof(achTranslated));
            if (m != -1)
            {
                pEnv->add("PATH_TRANSLATED", 15, achTranslated, m);
                ++count;
            }

            if (pReq->getRedirects() > 0)
            {
                pEnv->add("ORIG_PATH_INFO", 14, pReq->getPathInfo(), n);
                ++count;
            }
        }
    }

    if (!isPython)
    {
        if (pReq->getStatusCode() && (pReq->getStatusCode() != SC_200))
        {
            pTemp = HttpStatusCode::getInstance().getCodeString(pReq->getStatusCode());
            if (pTemp)
            {
                pEnv->add("REDIRECT_STATUS", 15, pTemp, 3);
                ++count;
            }
        }

        if (pReq->getRedirects() > 0)
        {
            pTemp = pReq->getRedirectURL(n);
            if (pTemp && (n > 0))
            {
                pEnv->add("REDIRECT_URL", 12, pTemp, n);
                ++count;
            }
            pTemp = pReq->getRedirectQS(n);
            if (pTemp && (n > 0))
            {
                pEnv->add("REDIRECT_QUERY_STRING", 21, pTemp, n);
                ++count;
            }
        }
    }

    //add geo IP env here
    if (pReq->isGeoIpOn())
    {
        GeoInfo *pInfo = pSession->getClientInfo()->getGeoInfo();
        if (pInfo)
        {
            pEnv->add("GEOIP_ADDR", 10, pSession->getPeerAddrString(),
                      pSession->getPeerAddrStrLen());
            count += pInfo->addGeoEnv(pEnv) + 1;
        }
    }
#ifdef USE_IP2LOCATION
    //add IP2Location env here
    if (pReq->isIpToLocOn())
    {
        LocInfo *pInfo = pSession->getClientInfo()->getLocInfo();
        if (pInfo)
        {
            pEnv->add("IP2LOCATION_ADDR", 16, pSession->getPeerAddrString(),
                      pSession->getPeerAddrStrLen());
            count += pInfo->addLocEnv(pEnv) + 1;
        }
    }
#endif
    n = pReq->getEnvCount();
    count += n;
    if ((pNode = (RadixNode *)pReq->getEnvNode()) != NULL)
        pNode->for_each2(addEnv, pEnv);


    if (pSession->getStream()->isSpdy())
    {
        const ls_str_t *pProto = HioStream::getProtocolName((HiosProtocol)
                             pSession->getStream()->getProtocol());
        pEnv->add("X_SPDY", 6, pProto->ptr, pProto->len);
        ++count;
    }

    HioCrypto *pCrypto = pSession->getCrypto();
    if (pCrypto)
    {
        pBuf = buf;
        n = pCrypto->getEnv(HioCrypto::CRYPTO_VERSION, pBuf, 128);
        pEnv->add("SSL_PROTOCOL", 12, pBuf, n);
        ++count ;

        pBuf = buf;
        n = pCrypto->getEnv(HioCrypto::SESSION_ID, pBuf, 128);
        if (n > 0)
        {
            pEnv->add("SSL_SESSION_ID", 14, pBuf, n);
            ++count;
        }


        pBuf = buf;
        n = pCrypto->getEnv(HioCrypto::CIPHER, pBuf, 128);
        pEnv->add("SSL_CIPHER", 10, pBuf, n);

        pBuf = buf;
        n = pCrypto->getEnv(HioCrypto::CIPHER_USEKEYSIZE, pBuf, 128);
        pEnv->add("SSL_CIPHER_USEKEYSIZE", 21, pBuf, n);

        pBuf = buf;
        n = pCrypto->getEnv(HioCrypto::CIPHER_ALGKEYSIZE, pBuf, 128);
        pEnv->add("SSL_CIPHER_ALGKEYSIZE", 21, pBuf, n);
        count += 3;

#ifdef HIOS_PROTO_QUIC
        char proto = pSession->getStream()->getProtocol();
        if (proto == HIOS_PROTO_QUIC && pCrypto)
        {
            pBuf = buf;
            n = pCrypto->getEnv(HioCrypto::TRANS_PROTOCOL_VERSION, pBuf, 128);
            pEnv->add("QUIC", 4, pBuf, n);
            ++count;
        }
#endif
        int i = pCrypto->getVerifyMode();
        if (i != 0)
        {
            char achBuf[4096];
            X509 *pClientCert = pCrypto->getPeerCertificate();
            if (pCrypto->isVerifyOk())
            {
                if (pClientCert)
                {
                    //IMPROVE: too many deep copy here.
                    //n = SslCert::PEMWriteCert( pClientCert, achBuf, 4096 );
                    //if ((n>0)&&( n <= 4096 ))
                    //{
                    //    pEnv->add( "SSL_CLIENT_CERT", 15, achBuf, n );
                    //    ++count;
                    //}
                    n = snprintf(achBuf, sizeof(achBuf), "%lu",
                                 X509_get_version(pClientCert) + 1);
                    pEnv->add("SSL_CLIENT_M_VERSION", 20, achBuf, n);
                    ++count;
                    n = SslUtil::lookupCertSerial(pClientCert, achBuf, 4096);
                    if (n != -1)
                    {
                        pEnv->add("SSL_CLIENT_M_SERIAL", 19, achBuf, n);
                        ++count;
                    }
                    X509_NAME_oneline(X509_get_subject_name(pClientCert), achBuf, 4096);
                    pEnv->add("SSL_CLIENT_S_DN", 15, achBuf, strlen(achBuf));
                    ++count;
                    X509_NAME_oneline(X509_get_issuer_name(pClientCert), achBuf, 4096);
                    pEnv->add("SSL_CLIENT_I_DN", 15, achBuf, strlen(achBuf));
                    ++count;
                    if (i == SSL_VERIFY_PEER)
                    {
                        lstrncpy(achBuf, "GENEROUS", sizeof(achBuf));
                        n = 8;
                    }
                    else
                    {
                        lstrncpy(achBuf, "SUCCESS", sizeof(achBuf));
                        n = 7;
                    }
                }
                else
                {
                    lstrncpy(achBuf, "NONE", sizeof(achBuf));
                    n = 4;
                }
            }
            else
                n = pCrypto->buildVerifyErrorString(achBuf, sizeof(achBuf));
            if (pClientCert)
                X509_free(pClientCert);
            pEnv->add("SSL_CLIENT_VERIFY", 17, achBuf, n);
            ++count;
        }
    }

    char sVer[40];
    n = snprintf(sVer, 40, "Openlitespeed %s", PACKAGE_VERSION);
    pEnv->add("LSWS_EDITION", 12, sVer, n);
    pEnv->add("X-LSCACHE", 9, "on,crawler", 10);
    count += 2;

    return count;
}


int HttpCgiTool::addHttpHeaderEnv(IEnv *pEnv, HttpReq *pReq)
{
    int i, n;
    const char *pTemp;
    LsiApiConst lsiApiConst;
    int headers = lsiApiConst.get_cgi_header_count();
    for (i = 0; i < headers; ++i)
    {
        pTemp = pReq->getHeader(i);
        if (*pTemp)
        {
            //Note: web server does not send authorization info to cgi for
            // security reason
            //pass AUTHORIZATION header only when server does not check it.
            if ((i == HttpHeader::H_AUTHORIZATION)
                && (pReq->getAuthUser()))
                continue;
            pEnv->add(lsiApiConst.get_cgi_header(i),
                      lsiApiConst.get_cgi_header_len(i),
                      pTemp, pReq->getHeaderLen(i));
        }
    }

    n = pReq->getUnknownHeaderCount();
    for (i = 0; i < n; ++i)
    {
        const char *pKey;
        const char *pVal;
        int keyLen;
        int valLen;
        pKey = pReq->getUnknownHeaderByIndex(i, keyLen, pVal, valLen);
        if (pKey)
        {
            char *p;
            const char *pKeyEnd;
            char achHeaderName[256];
            memcpy(achHeaderName, "HTTP_", 5);
            p = &achHeaderName[5];
            if (keyLen > 250)
                keyLen = 250;
            pKeyEnd = pKey + keyLen;
            while (pKey < pKeyEnd)
            {
                char ch = *pKey++;
                if (ch == '-')
                    *p++ = '_';
                else
                    *p++ = toupper(ch);
            }
            keyLen += 5;
            pEnv->add(achHeaderName, keyLen, pVal, valLen);
        }
    }
    return 0;
}

int HttpCgiTool::processExpires(HttpReq *pReq, HttpResp *pResp, const char *pValue)
{
    HttpContext *pContext = &(pReq->getVHost()->getRootContext());
    const MimeSetting *pMIMESetting = pContext->lookupMimeSetting((char *)pValue);
    int enbale = pContext->getExpires().isEnabled();
    if (enbale)
    {
        ExpiresCtrl *pExpireDefault = NULL;//&pContext->getExpires();
        if (pMIMESetting)
            pExpireDefault = (ExpiresCtrl *)pMIMESetting->getExpires();

        if (pExpireDefault == NULL)
            pExpireDefault = &pContext->getExpires();

        if (pExpireDefault->getBase())
            pResp->addExpiresHeader(DateTime::s_curTime, pExpireDefault);
    }

    return 0;
}
