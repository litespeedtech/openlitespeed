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
#ifdef RUN_TEST

#include "httpreqtest.h"

#include <http/denieddir.h>
#include <http/httpdefs.h>
#include <http/handlertype.h>
#include <http/httphandler.h>
#include <http/httpreq.h>
#include <http/httpmethod.h>
#include <http/httpmime.h>
#include <http/httpserverconfig.h>
#include <http/serverprocessconfig.h>
#include <http/httpvhost.h>
#include <http/staticfilecachedata.h>
#include <h2/unpackedheaders.h>
#include <lshpack/lshpack.h>
#include <ssi/ssiscript.h>
#include <log4cxx/logsession.h>
#include <stdio.h>
#include "unittest-cpp/UnitTest++.h"

#include <http/httpstatuscode.h>

#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/syscall.h>
#endif

class HttpReqTst : public HttpReq, public LogSession
{
public:
    HttpReqTst()
        : HttpReq()
    {  getLogId();  }
    const char *getLogId()     {   return LogSession::getLogId();  }
    virtual const char *buildLogId() {
        appendLogId("HttpReqTest", true);
        return m_logId.ptr;
    }

    int append(const char *pBuf, int size)
    {   return HttpReq::appendTestHeaderData(pBuf, size); }
};


TEST(HttpReqTest_reservedCgiUid)
{
    ServerProcessConfig &proc = ServerProcessConfig::getInstance();
    uid_t saved = proc.getWrkUid();
    proc.setWrkUid(65533);
    HttpReqTst req;
    req.reset(0);
    req.getFileStat().st_mode = 0644;
    req.getFileStat().st_uid = 65533;
    req.getFileStat().st_gid = 65534;
    uid_t uid;
    gid_t gid;
    const AutoStr2 *chroot;
    CHECK_EQUAL(SC_403, req.getUGidChroot(&uid, &gid, &chroot));
    req.getFileStat().st_uid = 65534;
    CHECK_EQUAL(0, req.getUGidChroot(&uid, &gid, &chroot));
    proc.setWrkUid(saved);
}


class ProxyContextTestHandler : public HttpHandler
{
public:
    ProxyContextTestHandler()
        : HttpHandler(HandlerType::HT_PROXY)
    {}

    const char *getName() const   {   return "proxy-context-test";   }
};


static lsxpack_err_code addUnpackedReqHeader(UpkdHdrBuilder &builder,
        const char *name, unsigned nameLen, const char *value,
        unsigned valueLen, int hpackIndex = LSHPACK_HDR_UNKNOWN)
{
    lsxpack_header *header = builder.prepareDecode(NULL,
                              nameLen + valueLen + 4);
    if (header == NULL)
        return LSXPACK_ERR_NOMEM;
    char *buf = header->buf;
    unsigned offset = header->name_offset;
    memcpy(buf + offset, name, nameLen);
    memcpy(buf + offset + nameLen, ": ", 2);
    memcpy(buf + offset + nameLen + 2, value, valueLen);
    memcpy(buf + offset + nameLen + 2 + valueLen, "\r\n", 2);
    lsxpack_header_set_offset2(header, buf, offset, nameLen,
                               offset + nameLen + 2, valueLen);
    header->hpack_index = hpackIndex;
    return builder.process(header);
}


static int processStaticPathFd(HttpVHost &vhost, const char *uri, int *fd)
{
    HttpReqTst req;
    req.appendLogId("processStaticPath");
    req.reset(0);
    req.setILog(&req);
    req.setVHost(&vhost);
    int ret = req.setCurrentURL(uri, strlen(uri), 1);
    if (ret)
        return ret;
    ret = req.processContext();
    if (ret)
        return ret;
    ret = req.processContextPath();
    if (ret == 0 && fd)
        *fd = req.transferReqFileFd();
    return ret;
}


static int processStaticPath(HttpVHost &vhost, const char *uri)
{
    return processStaticPathFd(vhost, uri, NULL);
}


TEST(HttpReqTest_redirectContextStatus)
{
    HttpVHost vhost("redirect-context-test");
    HttpContext *context = vhost.addContext("/old/", HandlerType::HT_REDIRECT,
                                           "https://example.com/new/", NULL, 1);
    CHECK(context != NULL);
    if (!context)
        return;
    const int codes[] = { 301, 302, 307, 308, 403, 404, 410, 503 };
    for (const int *p = codes; p < codes + sizeof(codes) / sizeof(codes[0]); ++p)
    {
        int code = HttpStatusCode::getInstance().codeToIndex(*p);
        context->redirectCode(code);
        HttpReqTst req;
        req.reset(0);
        req.setILog(&req);
        req.setVHost(&vhost);
        CHECK_EQUAL(0, req.setCurrentURL("/old/file", 9, 1));
        CHECK_EQUAL(0, req.processContext());
        CHECK_EQUAL(code, req.processContextPath());
        if (*p < 400)
        {
            CHECK(req.getLocation() != NULL);
            if (req.getLocation())
                CHECK_EQUAL("https://example.com/new/file", req.getLocation());
        }
    }
    context->redirectCode(-1);
    CHECK_EQUAL(SC_302, processStaticPath(vhost, "/old/file"));
}


static int writeTestFile(const char *path, const char *contents)
{
    FILE *fp = fopen(path, "w");
    if (!fp)
        return -1;
    int ret = fputs(contents, fp);
    if (fclose(fp) != 0)
        return -1;
    return ret < 0 ? -1 : 0;
}


class TestHttpMimeScope
{
    HttpMime m_mime;
    HttpMime *m_oldMime;

public:
    TestHttpMimeScope()
        : m_oldMime(HttpMime::getMime())
    {
        if (!m_oldMime)
            HttpMime::setMime(&m_mime);
        HttpMime::initBlank();
        if (!HttpMime::getMime()->getDefault())
            HttpMime::getMime()->initDefault();
    }

    ~TestHttpMimeScope()
    {
        if (!m_oldMime)
            HttpMime::setMime(NULL);
    }
};


SUITE(HttpReqTest)
{
    TEST(HttpReqTest_testFragment)
    {
        const char pFrag1[] =
            "POST /serv_admin/wizControl.php HTTP/1.1\r\n"
            "Host: 192.168.0.10:8083\r\n"
            "User-Agent: Mozilla/5.0 (X11; U; Linux i686; en-US; rv:1.0.1) Gecko/20020830\r\n"
            "Accept: text/xml,application/xml,application/xhtml+xml,text/html;q=0.9,text/plain;q=0.8,video/x-mng,image/png,image/jpeg,image/gif;q=0.2,text/css,*/*;q=0.1\r\n"
            "Accept-Language: en-us, en;q=0.50\r\n"
            "Accept-Encoding: gzip, deflate, compress;q=0.9\r\n"
            "Accept-Charset: ISO-8859-1, utf-8;q=0.66, *;q=0.66\r\n"
            "Keep-Alive: 300\r\n"
            "Connection: keep-alive\r\n"
            "Referer: http://192.168.0.10:8083/serv_admin/servGeneral.php?id=1\r\n"
            "Cookie: PHPSESSID=386791a581cda4e5f5c6b4f960f19c33\r\n";

        const char pFrag2[] =
            "Content-Type: application/x-www-form-urlencoded\r\n"
            "Content-Length: 104\r\n"
            "\r\n"
            "parentWin=YB_conf&objName=ESgeneral&objId=&finishPage=servGeneral.php%3Fid%3D1&nextPage=servGeneral1.php\r\n";
        HttpReqTst req;
        req.appendLogId("testFragment");
        req.reset(0);
        req.setVHost((HttpVHost *)
                     1);    //just skip vhost lookup while parsing header
        CHECK(1 == req.append(pFrag1, strlen(pFrag1)));
        CHECK(0 == req.append(pFrag2, strlen(pFrag2)));
        CHECK(req.getOrgReqURLLen() == 26);
    }

    TEST(HttpReqTest_testParseHeader)
    {

        const char *pSample[] =
        {
            "host", "www.example.com:3080",
            "user-agent", "Mozilla/5.0 (X11; U; Linux i686; en-US; rv:0.9.2.1) Gecko/20010901",
            "accept", "text/xml, application/xml, application/xhtml+xml, text/html;q=0.9, image/png, image/jpeg, image/gif;q=0.2, text/plain;q=0.8, text/css",
            "accept-language", "en-us",
            "accept-encoding", "deflate,gzip,compress,identity",
            "accept-charset", "ISO-8859-1, utf-8;q=0.66, *;q=0.66",
            "content-type", "text/html",
            "keep-alive", "300",
            "connection", "keep-alive",
            "range", "bytes=10-20"
        };
        const char *pURI = "/path/path1/path3 path4";
        const char *pArg = "a=b%20c";
        const char *pInput =
            "GET http://WWW.eXample.cOm:3080///path//./path1/path2//..////path3%20path4?a=b%20c HTTP/1.0\r\n"
            "Host: www.example.com:3080\r\n"
            "User-Agent: Mozilla/5.0 (X11; U; Linux i686; en-US; rv:0.9.2.1) Gecko/20010901\r\n"
            "Accept: text/xml, application/xml, application/xhtml+xml, text/html;q=0.9, image/png, image/jpeg, image/gif;q=0.2, text/plain;q=0.8, text/css\r\n"
            "Accept-Language: en-us\r\n"
            "Accept-Encoding: deflate,gzip,compress,identity\r\n"
            "Accept-Charset: ISO-8859-1, utf-8;q=0.66, *;q=0.66\r\n"
            "Content-Type: text/html\t \r\n"
            "Keep-Alive: 300 \r\n"
            "Connection: keep-alive\r\n"
            "Range: bytes=10-20\r\n"
            "Non-Standard-Header: header1\r\n"
            "Non-Standard-Header2: line2\r\n"
            "Non-Standard-Header3: line3\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("testParseHeader");
        req.reset(0);
        req.setVHost((HttpVHost *)
                     1);    //just skip vhost look while parsing header

        int len = strlen(pInput);
        int i;
        for (i = 0; i < len; ++i)
        {
            int ret = req.append(pInput + i, 1);
            if ((ret != 1) && (ret != 0))
                printf("test error: ret=%d, i=%d, bufleft=%s\n", ret, i, pInput + i);
            CHECK((ret == 1) || (ret == 0));
        }
        int status = req.getStatus();
        CHECK(HttpReq::HEADER_OK == status);
        CHECK(HttpMethod::HTTP_GET == req.getMethod());
        CHECK(strcmp(req.getURI(), pURI) == 0);
        CHECK(strncmp(req.getQueryString(), pArg, strlen(pArg)) == 0);
        CHECK(req.getOrgReqURLLen() == 51);
        for (int i = 0; i < (int)(sizeof(pSample) / sizeof(char *)); i += 2)
        {
            int index = HttpHeader::getIndex(pSample[i], strlen(pSample[i]));
            const char *pHeader = req.getHeader(index);

            if (!*pHeader)
                printf("i=%d\n", i);
            CHECK(*pHeader);
            CHECK(0 ==
                  strncmp(pHeader,
                          pSample[i + 1],
                          strlen(pSample[i + 1])));
        }

        const char *pHost = "www.example.com";
        int hl = req.getHostStrLen();
        CHECK(hl == (int)strlen(pHost));

        CHECK(strncmp(req.getHostStr(), pHost, strlen(pHost)) == 0);
        req.setVHost(NULL);
        CHECK(req.gzipAcceptable());
        CHECK(req.isKeepAlive());
        const char *pNSHKey = "non-standard-header";
        const char *pNSHValue = "header1";
        const char *pParsed = req.getHeader(pNSHKey, 19, len);
        CHECK(NULL != pParsed);
        CHECK(0 ==
              strncmp(pParsed,
                      pNSHValue,
                      strlen(pNSHValue)));
    }

    TEST(HttpReqTest_testParseHeader1)
    {

        const char *pSample[] =
        {
            "host", "www.example.com:3080",
            "user-agent", "Mozilla/5.0 (X11; U; Linux i686; en-US; rv:0.9.2.1) Gecko/20010901",
            "accept", "text/xml, application/xml, application/xhtml+xml, text/html;q=0.9, image/png, image/jpeg, image/gif;q=0.2, text/plain;q=0.8, text/css",
            "accept-language", "en-us",
            "accept-encoding", "deflate,compress,identity",
            "accept-charset", "ISO-8859-1, utf-8;q=0.66, *;q=0.66",
            "content-type", "text/html",
            "content-length", "1234",
            "keep-alive", "300",
            "connection", "close"
        };

        //const char * pURI = "/path/path1/path3 path4";
        const char *pInput =
            "POST ///path//path1////path3%20path4/../../../ HTTP/1.1\r\n"
            "Host: www.example.com:3080\r\n"
            "User-Agent: Mozilla/5.0 (X11; U; Linux i686; en-US; rv:0.9.2.1) Gecko/20010901\r\n"
            "Accept: text/xml, application/xml, application/xhtml+xml, text/html;q=0.9, image/png, image/jpeg, image/gif;q=0.2, text/plain;q=0.8, text/css\r\n"
            "Accept-Language: en-us\r\n"
            "Accept-Encoding: deflate,compress,identity\r\n"
            "Accept-Charset: ISO-8859-1, utf-8;q=0.66, *;q=0.66\r\n"
            "Content-Type: text/html\t \r\n"
            "Content-length: 1234 \r\n"
            "Keep-Alive: 300 \r\n"
            "Connection: close\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("testParseHeader1");
        req.reset(0);
        req.setVHost((HttpVHost *)
                     1);    //just skip vhost look while parsing header

        int len = strlen(pInput);
        int i;
        for (i = 0; i < len; ++i)
        {
            int ret = req.append(pInput + i, 1);
            if ((ret != 1) && (ret != 0))
                printf("test error: ret=%d, i=%d, bufleft=%s\n", ret, i, pInput + i);
            CHECK((ret == 1) || (ret == 0));
        }
        int status = req.getStatus();
        CHECK(HttpReq::HEADER_OK == status);
        CHECK(HttpMethod::HTTP_POST == req.getMethod());
        CHECK(strcmp(req.getURI(), "/") == 0);
        CHECK(req.getQueryStringLen() == 0);
        CHECK(req.getOrgReqURLLen() == 41);
        for (int i = 0; i < (int)(sizeof(pSample) / sizeof(char *)); i += 2)
        {
            int index = HttpHeader::getIndex(pSample[i], strlen(pSample[i]));
            const char *pHeader = req.getHeader(index);

            if (!*pHeader)
                printf("i=%d\n", i);
            CHECK(*pHeader);
            int cmp = strncmp(pHeader,
                              pSample[i + 1],
                              strlen(pSample[i + 1]));
            if (cmp)
                printf("i=%d\n", i);
            CHECK(0 == cmp);
        }

        const char *pHost = "www.example.com";
        int hl = req.getHostStrLen();
        CHECK(hl == (int)strlen(pHost));
        CHECK(strncmp(req.getHostStr(), pHost, strlen(pHost)) == 0);
        req.setVHost(NULL);
        CHECK(req.getContentLength() == 1234);
        CHECK(!req.gzipAcceptable());
        CHECK(!req.isKeepAlive());
        //const char * pNSHKey = "non-standard-header";
        //const char * pNSHValue = "header1    line2  \t \tline3";
        //const char * pParsed = req.getHeader( pNSHKey );
        //CHECK( NULL != pParsed );
        //printf( "%s\n" ,  pParsed );
        //CHECK( 0 ==
        //        strncmp( pParsed,
        //                pNSHValue,
        //                strlen( pNSHValue ) ) );
    }

    TEST(HttpReqTest_parseAcceptEncodingTokens)
    {
        struct TestCase
        {
            const char *value;
            bool gzip;
            bool br;
        };
        const TestCase cases[] =
        {
            { "gzip, br", true, true },
            { "xgzip, bravo", false, false },
            { "x-gzip, bravo", true, false },
            { "gzip;q=0, br; q=0.000", false, false },
            { "gzip;q=0.5, br;q=1", true, true },
            { "gzip;q=0.25, br;q=0.875", true, true },
            { "gzip;q=0.8000, br;q=1.0000", true, true },
            { "gzip;q=0.0000, br;q=1.0001", false, false },
            { "*;q=0.5", true, true },
            { "gzip;q=0, *;q=1", false, true },
            { "gzip;q=bogus, *;q=1", false, true },
            { "gzip;q=1.001, br;q=1.000", false, true },
            { "gzip\r\nAccept-Encoding: gzip;q=0, *;q=1", false, true }
        };
        for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        {
            char request[512];
            int len = snprintf(request, sizeof(request),
                "GET / HTTP/1.1\r\nHost: example.test\r\n"
                "Accept-Encoding: %s\r\n\r\n", cases[i].value);
            HttpReqTst req;
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(request, len));
            CHECK_EQUAL(cases[i].gzip,
                        !!(req.gzipAcceptable() & REQ_GZIP_ACCEPT));
            CHECK_EQUAL(cases[i].br,
                        !!(req.brAcceptable() & REQ_BR_ACCEPT));
        }
    }

    TEST(HttpReqTest_combineUnpackedAcceptEncodingFields)
    {
        HttpReqTst req;
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(builder, ":method", 7,
                                                     "GET", 3));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(builder, ":scheme", 7,
                                                     "https", 5));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(builder, ":authority", 10,
                                                     "example.test", 12));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(builder, ":path", 5,
                                                     "/", 1));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(builder,
            "accept-encoding", 15, "gzip", 4,
            LSHPACK_HDR_ACCEPT_ENCODING));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(builder,
            "accept-encoding", 15, "gzip;q=0, *;q=1", 15,
            LSHPACK_HDR_ACCEPT_ENCODING));
        CHECK_EQUAL(LSXPACK_OK, builder.end());

        CHECK_EQUAL(0, req.processUnpackedHeaders(builder.retrieveHeaders()));
        CHECK(!(req.gzipAcceptable() & REQ_GZIP_ACCEPT));
        CHECK(req.brAcceptable() & REQ_BR_ACCEPT);
    }

    TEST(HttpReqTest_testParseHeader2)
    {
        const char pInput[] =
        {
            "GET / HTTP/1.1\r\n"
            "Host: www.epochtimes.com\r\n"
            "User-Agent: productfinderbot\r\n"
            "From: \r\nReferer: \r\nAccept-Encoding: \r\n"
            "Customize: Customized\r\n"
            "Connection: close\r\n\r\n"
        };
        HttpReqTst req;
        req.appendLogId("testParseHeader1");
        req.reset(0);
        req.setVHost((HttpVHost *)
                     1);    //just skip vhost look while parsing header

        int len = strlen(pInput);
        int i;
        for (i = 0; i < len; ++i)
        {
            int ret = req.append(pInput + i, 1);
            if ((ret != 1) && (ret != 0))
                printf("test error: ret=%d, i=%d, bufleft=%s\n", ret, i, pInput + i);
            CHECK((ret == 1) || (ret == 0));
        }
        int status = req.getStatus();
        CHECK(HttpReq::HEADER_OK == status);
        CHECK(HttpMethod::HTTP_GET == req.getMethod());
        int index = HttpHeader::getIndex("Referer", strlen("Referer"));
        const char *pHeader = req.getHeader(index);
        CHECK(*pHeader);
        CHECK(req.getHeaderLen(index) == 0);
        CHECK(req.getOrgReqURLLen() == 1);
        index = HttpHeader::getIndex("Accept-Encoding", strlen("Accept-Encoding"));
        pHeader = req.getHeader(index);
        CHECK(*pHeader);
        CHECK(req.getHeaderLen(index) == 0);
        int unknown = req.getUnknownHeaderCount();
        CHECK(unknown == 2);
        const char *pKey;
        const char *pVal;
        int keyLen;
        int valLen;
        pKey = req.getUnknownHeaderByIndex(0, keyLen, pVal, valLen);
        CHECK(keyLen == 4);
        CHECK(valLen == 0);
        CHECK(strncasecmp(pKey, "from", 4) == 0);
        CHECK(pVal > req.getHeaderBuf().begin());
        CHECK(pVal < req.getHeaderBuf().end());

        pKey = req.getUnknownHeaderByIndex(1, keyLen, pVal, valLen);
        CHECK(keyLen == 9);
        CHECK(valLen == 10);
        CHECK(strncasecmp(pKey, "customize", 9) == 0);
        CHECK(strncmp(pVal, "Customized", 9) == 0);
        CHECK(pVal > req.getHeaderBuf().begin());
        CHECK(pVal < req.getHeaderBuf().end());

    }

    TEST(HttpReqTest_rejectWhitespaceBeforeHeaderColon)
    {
        const char pInput[] =
        {
            "GET / HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "X-Bad : value\r\n"
            "\r\n"
        };
        HttpReqTst req;
        req.appendLogId("rejectWhitespaceBeforeHeaderColon");
        req.reset(0);
        req.setVHost((HttpVHost *)1);

        int len = strlen(pInput);
        int ret = 1;
        for (int i = 0; i < len; ++i)
        {
            ret = req.append(pInput + i, 1);
            if (ret == SC_400)
                break;
        }
        CHECK(ret == SC_400);
    }

    TEST(HttpReqTest_rejectNulByteInURI)
    {
        const char pInput[] =
        {
            "GET /a\0b HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "\r\n"
        };
        HttpReqTst req;
        req.appendLogId("rejectNulByteInURI");
        req.reset(0);
        req.setVHost((HttpVHost *)1);

        int len = sizeof(pInput) - 1;
        int ret = 1;
        for (int i = 0; i < len; ++i)
        {
            ret = req.append(pInput + i, 1);
            if (ret == SC_400)
                break;
        }
        CHECK(ret == SC_400);
    }

    TEST(HttpReqTest_rejectBareLfLineEndings)
    {
        const char *pInputs[] =
        {
            "GET / HTTP/1.1\nHost: www.example.com\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: www.example.com\n\r\n",
            "GET / HTTP/1.1\r\nHost: www.example.com\r\n\n"
        };

        for (unsigned int i = 0; i < sizeof(pInputs) / sizeof(pInputs[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectBareLfLineEndings");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK(SC_400 == req.append(pInputs[i], strlen(pInputs[i])));
        }
    }

    TEST(HttpReqTest_rejectPercentEncodedNulByteInURI)
    {
        const char *pInput =
            "GET /a%00b HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("rejectPercentEncodedNulByteInURI");
        req.reset(0);
        req.setVHost((HttpVHost *)1);

        int len = strlen(pInput);
        int ret = 1;
        for (int i = 0; i < len; ++i)
        {
            ret = req.append(pInput + i, 1);
            if (ret == SC_400)
                break;
        }
        CHECK(ret == SC_400);
    }

    TEST(HttpReqTest_testParseWhitespaceCookie)
    {
        const char pInput[] =
        {
            "GET / HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "Cookie: empty=   ; good=value\r\n"
            "Connection: close\r\n\r\n"
        };
        HttpReqTst req;
        req.appendLogId("testParseWhitespaceCookie");
        req.reset(0);
        req.setVHost((HttpVHost *)1);

        CHECK(0 == req.append(pInput, strlen(pInput)));
        CHECK(HttpReq::HEADER_OK == req.getStatus());

        cookieval_t *pCookie = req.getCookie("empty", 5);
        CHECK(pCookie != NULL);
        if (pCookie)
            CHECK(pCookie->valLen == 0);

        pCookie = req.getCookie("good", 4);
        CHECK(pCookie != NULL);
        if (pCookie)
        {
            CHECK(pCookie->valLen == 5);
            CHECK(strncmp(req.getHeaderBuf().getp(pCookie->valOff),
                          "value", 5) == 0);
        }
    }

    //returns REQ_GZIP_ACCEPT | REQ_BR_ACCEPT << 2 | REQ_ZSTD_ACCEPT << 4
    static int parseAcceptEncoding(const char *pValue)
    {
        char achReq[256];
        snprintf(achReq, sizeof(achReq), "GET / HTTP/1.1\r\n"
                 "Host: www.example.com\r\n"
                 "Accept-Encoding: %s\r\n\r\n", pValue);
        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK(0 == req.append(achReq, strlen(achReq)));
        CHECK(HttpReq::HEADER_OK == req.getStatus());
        return (req.gzipAcceptable() & REQ_GZIP_ACCEPT)
               | (req.brAcceptable() & REQ_BR_ACCEPT) << 2
               | (req.zstdAcceptable() & REQ_ZSTD_ACCEPT) << 4;
    }

    TEST(HttpReqTest_testAcceptEncodingWeights)
    {
        const int gz = REQ_GZIP_ACCEPT;
        const int br = REQ_BR_ACCEPT << 2;
        const int zs = REQ_ZSTD_ACCEPT << 4;
        CHECK_EQUAL(gz | br | zs, parseAcceptEncoding("gzip, deflate, br, zstd"));
        CHECK_EQUAL(gz, parseAcceptEncoding("gzip, br;q=0, zstd;q=0"));
        CHECK_EQUAL(gz, parseAcceptEncoding("gzip;q=1.0, br; q=0.000, zstd;Q=0."));
        CHECK_EQUAL(gz | br, parseAcceptEncoding("GZIP;q=0.5,BR;q=0.001"));
        CHECK_EQUAL(br, parseAcceptEncoding("gzip;q=0;foo=1, br"));
        CHECK_EQUAL(gz, parseAcceptEncoding("x-gzip"));
        //tokens are matched whole, not as substrings
        CHECK_EQUAL(0, parseAcceptEncoding("brotli, gzipx, zstd2, identity"));
        //"*" accepts every coding that is not listed, including zstd
        CHECK_EQUAL(gz | br | zs, parseAcceptEncoding("*"));
        CHECK_EQUAL(gz | br, parseAcceptEncoding("zstd;q=0, *"));
        CHECK_EQUAL(zs, parseAcceptEncoding("zstd, *;q=0"));
    }

    static void checkMergedCookies(HttpReqTst &req, const char *pExpected,
                                   const char *pBody)
    {
        int expectedLen = strlen(pExpected);
        CHECK(HttpReq::HEADER_OK == req.getStatus());
        CHECK(req.getHeaderLen(HttpHeader::H_COOKIE) == expectedLen);
        CHECK(strncmp(req.getHeader(HttpHeader::H_COOKIE), pExpected,
                      expectedLen) == 0);

        int keyLen, valLen;
        const char *pVal;
        for (int i = 0; i < req.getUnknownHeaderCount(); ++i)
        {
            const char *pKey = req.getUnknownHeaderByIndex(i, keyLen, pVal,
                                                           valLen);
            CHECK(!(keyLen == 6 && strncasecmp(pKey, "Cookie", 6) == 0));
        }

        // The merged line ends the header block; buffered body bytes follow.
        const char *pHeaderEnd = req.getHeaderBuf().getp(
                                     req.getHttpHeaderEnd());
        CHECK(strncmp(pHeaderEnd - expectedLen - 4, pExpected,
                      expectedLen) == 0);
        CHECK(memcmp(pHeaderEnd - 4, "\r\n\r\n", 4) == 0);
        int bodyLen = strlen(pBody);
        CHECK(req.pendingHeaderDataLen() == bodyLen);
        CHECK(memcmp(pHeaderEnd, pBody, bodyLen) == 0);
    }

    TEST(HttpReqTest_testMergeDuplicateCookie)
    {
        const char pInput[] =
        {
            "POST / HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "Cookie: a=1\r\n"
            "Accept: */*\r\n"
            "cookie: b=2; c=3\r\n"
            "Cookie: \r\n"
            "Cookie: litespeed_role=x\r\n"
            "Content-Length: 4\r\n"
            "\r\n"
            "body"
        };
        const char *pExpected = "a=1; b=2; c=3; litespeed_role=x";

        HttpReqTst req;
        req.appendLogId("testMergeDuplicateCookie");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK(0 == req.append(pInput, strlen(pInput)));
        checkMergedCookies(req, pExpected, "body");

        CHECK(req.getCookie("a", 1) != NULL);
        CHECK(req.getCookie("c", 1) != NULL);
        cookieval_t *pCookie = req.getCookie("litespeed_role", 14);
        CHECK(pCookie != NULL);
        if (pCookie)
            CHECK(pCookie->valLen == 1);

        HttpReqTst req2;
        req2.appendLogId("testMergeDuplicateCookieByByte");
        req2.reset(0);
        req2.setVHost((HttpVHost *)1);
        int ret = 1;
        for (const char *p = pInput, *pEnd = pInput + strlen(pInput);
             p < pEnd && ret == 1; ++p)
            ret = req2.append(p, 1);
        CHECK(0 == ret);
        // Byte-wise feeding stops at the header end, before the body.
        checkMergedCookies(req2, pExpected, "");
    }

    TEST(HttpReqTest_testMergeDuplicateCookieEmptyFirst)
    {
        const char pInput[] =
        {
            "GET / HTTP/1.1\r\n"
            "Cookie:\r\n"
            "Host: www.example.com\r\n"
            "Cookie: a=1\r\n"
            "\r\n"
        };
        HttpReqTst req;
        req.appendLogId("testMergeDuplicateCookieEmptyFirst");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK(0 == req.append(pInput, strlen(pInput)));
        checkMergedCookies(req, "a=1", "");
        CHECK(req.getCookie("a", 1) != NULL);
    }

    TEST(HttpReqTest_cookieValueLengthBoundaries)
    {
        const std::string prefix = "GET / HTTP/1.1\r\nHost: example.com\r\n";
        for (int length = 65535; length <= 65536; ++length)
        {
            const std::string value = "a=" + std::string(length - 2, 'x');
            const std::string requests[] =
            {
                prefix + "Cookie: " + value + "\r\n\r\n",
                prefix + "Cookie: " + value + "\r\nCookie: b=2\r\n\r\n",
                prefix + "Cookie: b=2\r\nCookie: " + value + "\r\n\r\n"
            };
            for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
            {
                HttpReqTst req;
                req.setVHost((HttpVHost *)1);
                CHECK_EQUAL(length == 65535 && i == 0 ? 0 : SC_400,
                            req.append(requests[i].data(), requests[i].size()));
            }

            const std::string first = "a=" + std::string(30000, 'x');
            const std::string second = "b="
                + std::string(length - first.size() - 4, 'y');
            const std::string request = prefix + "Cookie: " + first
                + "\r\nCookie: " + second + "\r\n\r\n";
            HttpReqTst req;
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(length == 65535 ? 0 : SC_400,
                        req.append(request.data(), request.size()));
            if (length == 65535)
                checkMergedCookies(req, (first + "; " + second).c_str(), "");
        }
    }

    TEST(HttpReqTest_compactCookieHeadersAndPreserveOffsets)
    {
        const char *requestLines[] =
        {
            "POST /upload?q=1 HTTP/1.1\r\n",
            "POST http://example.com/upload?q=1 HTTP/1.1\r\n"
        };
        const std::string first = "a=" + std::string(6000, 'x');
        const std::string second = "b=" + std::string(6000, 'y');
        const std::string merged = first + "; " + second;
        const std::string middle = "Host: example.com\r\nAccept: */*\r\n"
                                   "X-Before: one\r\n";
        const std::string last = "X-Real-IP: 192.0.2.1\r\n"
                                 "Content-Length: 4\r\nX-After: two\r\n";
        const std::string next = "GET /next HTTP/1.1\r\nHost: next.example\r\n"
                                 "Cookie: c=3\r\n\r\n";
        for (unsigned i = 0; i < sizeof(requestLines) / sizeof(requestLines[0]); ++i)
        {
            const std::string input = std::string(requestLines[i]) + "Cookie:\t"
                + first + " \t\r\n" + middle + "cookie: " + second
                + "\r\nCookie:\t \r\n" + last + "\r\nbody" + next;
            const std::string expected = std::string(requestLines[i]) + middle
                + last + "Cookie: " + merged + "\r\n\r\n";
            HttpReqTst req;
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(input.data(), input.size()));
            checkMergedCookies(req, merged.c_str(), ("body" + next).c_str());
            CHECK_EQUAL(expected, std::string(req.getOrgReqLine(),
                                              req.getHttpHeaderLen()));
            CHECK_EQUAL("example.com", std::string(req.getHostStr(),
                                                   req.getHostStrLen()));
            CHECK_EQUAL("*/*", std::string(req.getHeader(HttpHeader::H_ACCEPT),
                                           req.getHeaderLen(HttpHeader::H_ACCEPT)));
            CHECK_EQUAL(4, req.getContentLength());
            int len = 0;
            const char *value = req.getHeader("X-Before", 8, len);
            CHECK(value != NULL);
            if (value)
                CHECK_EQUAL("one", std::string(value, len));
            value = req.getHeader("X-After", 7, len);
            CHECK(value != NULL);
            if (value)
                CHECK_EQUAL("two", std::string(value, len));
            char name[20];
            value = req.getCfRealIpHeader(name, len);
            CHECK(value != NULL);
            if (value)
            {
                CHECK_EQUAL("X-Real-IP", name);
                CHECK_EQUAL("192.0.2.1", std::string(value, len));
            }

            HttpReqTst reparsed;
            reparsed.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, reparsed.append(req.getOrgReqLine(),
                                           req.getHttpHeaderLen()));
            checkMergedCookies(reparsed, merged.c_str(), "");
            req.pendingDataProcessed(4);
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.processHeader());
            CHECK_EQUAL("c=3", std::string(req.getHeader(HttpHeader::H_COOKIE),
                                           req.getHeaderLen(HttpHeader::H_COOKIE)));
            CHECK_EQUAL(0, req.pendingHeaderDataLen());
        }
    }

    TEST(HttpReqTest_compactEmptyCookiesAndUpgrade)
    {
        const char input[] =
            "GET / HTTP/1.1\r\nCookie:\r\nUpgrade: h2c\r\n"
            "Cookie: \t\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\n"
            "HTTP2-Settings: AAMAAABk\r\n\r\n";
        HttpReqTst req;
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(input, sizeof(input) - 1));
        checkMergedCookies(req, "", "");
        CHECK(req.isHttp2Upgrade());
        int len = 0;
        const char *settings = req.getHttp2Settings(len);
        CHECK(settings != NULL);
        if (settings)
            CHECK_EQUAL("AAMAAABk", std::string(settings, len));
        CHECK(req.getHttpHeaderLen() < (int)sizeof(input) - 1);
    }

    TEST(HttpReqTest_testParseHeader3)
    {
        const char pInput[] =
        {
            "GET /asf/../../../ HTTP/1.1\r\n"
            "Host: www.epochtimes.com\r\n"
            "User-Agent: productfinderbot\r\n"
            "From: \r\nReferer: \r\nAccept-Encoding: \r\n"
            "Customize : \r\n"
            "   Customized\r\n"
            "Connection: close\r\n\r\n"
        };
        HttpReqTst req;
        req.appendLogId("testParseHeader1");
        req.reset(0);
        req.setVHost((HttpVHost *)
                     1);    //just skip vhost look while parsing header

        int len = strlen(pInput);
        int i;
        int ret;
        for (i = 0; i < len; ++i)
        {
            ret = req.append(pInput + i, 1);
            if (ret == SC_400)
                break;
            if ((ret != 1) && (ret != 0))
                printf("test error: ret=%d, i=%d, bufleft=%s\n", ret, i, pInput + i);
            CHECK((ret == 1) || (ret == 0));
        }
        CHECK(ret == SC_400);

    }

    TEST(HttpReqTest_setRewriteURITruncatesLong)
    {
        const int longLen = MAX_URL_LEN + 64;
        char *pURI = new char[longLen + 1];
        memset(pURI, 'a', longLen);
        pURI[0] = '/';
        pURI[longLen] = 0;

        HttpReqTst req;
        req.reset(0);
        CHECK(0 == req.setRewriteURI(pURI, longLen));
        CHECK(MAX_URL_LEN == req.getURILen());
        CHECK('/' == req.getURI()[0]);
        CHECK(0 == req.getURI()[MAX_URL_LEN]);

        delete []pURI;
    }

    TEST(HttpReqTest_setRewriteLocationTruncatesLongNoEscape)
    {
        const int longLen = MAX_URL_LEN + 64;
        char *pURI = new char[longLen + 1];
        memset(pURI, 'a', longLen);
        pURI[0] = '/';
        pURI[longLen] = 0;

        HttpReqTst req;
        req.reset(0);
        CHECK(0 == req.setRewriteLocation(pURI, longLen, "a=b", 3, 0));
        CHECK(req.getLocationLen() <= MAX_URL_LEN + 2);
        CHECK('/' == req.getLocation()[0]);
        CHECK(0 == req.getLocation()[req.getLocationLen()]);

        delete []pURI;
    }

    static int countHeaderName(HttpReq &req, const char *pName, int nameLen)
    {
        const char *p = req.getOrgReqLine();
        const char *pEnd = p + req.getHttpHeaderLen();
        int count = 0;
        while ((p = (const char *)memchr(p, '\n', pEnd - p)) != NULL)
        {
            ++p;
            if (pEnd - p > nameLen && *(p + nameLen) == ':'
                && strncasecmp(p, pName, nameLen) == 0)
                ++count;
        }
        return count;
    }

    TEST(HttpReqTest_setUnsetUnknownReqHeader)
    {
        const char *pInput =
            "GET /api/ HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "Origin: https://client.example\r\n"
            "Connection: close\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("setUnsetUnknownReqHeader");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK(0 == req.append(pInput, strlen(pInput)));
        CHECK(1 == countHeaderName(req, "Origin", 6));

        HttpHeaderOps ops;
        const char *pVal = "https://proxy.example";
        HeaderOp *pSet = ops.append(HttpHeader::getIndex("Origin", 6),
                                    "Origin", 6, pVal, strlen(pVal),
                                    LSI_HEADER_SET, 1);
        req.applyOp(NULL, pSet);
        //"set" must replace the client's header, not add a second one
        CHECK(1 == countHeaderName(req, "Origin", 6));
        req.applyOp(NULL, pSet);
        CHECK(1 == countHeaderName(req, "Origin", 6));
        int valLen = 0;
        const char *pParsed = req.getHeader("origin", 6, valLen);
        CHECK(NULL != pParsed);
        CHECK(valLen == (int)strlen(pVal));
        CHECK(0 == strncmp(pParsed, pVal, valLen));

        HeaderOp *pUnset = ops.append(HttpHeader::getIndex("Origin", 6),
                                      "Origin", 6, "", 0,
                                      LSI_HEADER_UNSET, 1);
        req.applyOp(NULL, pUnset);
        CHECK(0 == countHeaderName(req, "Origin", 6));
        CHECK(NULL == req.getHeader("origin", 6, valLen));
    }

    TEST(HttpReqTest_rejectTransferEncodingWithContentLengthInEitherOrder)
    {
        const char *requests[] =
        {
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "Content-Length: 0\r\nTransfer-Encoding: chunked\r\n\r\n",
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "Transfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectAmbiguousRequestFraming");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(requests[i], strlen(requests[i])));
        }
    }

    TEST(HttpReqTest_rejectDuplicateTransferEncoding)
    {
        const char request[] =
            "POST / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("rejectDuplicateTransferEncoding");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(SC_400, req.append(request, sizeof(request) - 1));
    }

    TEST(HttpReqTest_rejectDuplicateHost)
    {
        const char *requests[] =
        {
            "GET / HTTP/1.1\r\nHost: first.example\r\n"
            "Host: second.example\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: same.example\r\n"
            "Host: same.example\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectDuplicateHost");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(requests[i], strlen(requests[i])));
        }
    }

    TEST(HttpReqTest_requireHostForHttp11)
    {
        const char *invalid[] =
        {
            "GET / HTTP/1.1\r\n\r\n",
            "GET http://example.com/path HTTP/1.1\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("requireHostForHttp11");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(invalid[i], strlen(invalid[i])));
        }

        const char valid[] = "GET / HTTP/1.0\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("allowMissingHostForHttp10");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, sizeof(valid) - 1));
    }

    TEST(HttpReqTest_rejectHostMismatchWithAbsoluteTarget)
    {
        const char *requests[] =
        {
            "GET http://target.example:8080/path HTTP/1.1\r\n"
            "Host: other.example:8080\r\n\r\n",
            "GET http://target.example:8080/path HTTP/1.1\r\n"
            "Host: target.example:8081\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectHostMismatchWithAbsoluteTarget");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(requests[i], strlen(requests[i])));
        }
    }

    TEST(HttpReqTest_encodeOriginFormForProxyBackend)
    {
        const char absolute[] =
            "GET http://example.com/a%2Fb?q=%23 HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("encodeOriginFormForProxyBackend");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(absolute, sizeof(absolute) - 1));

        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] = "GET /a%2Fb?q=%23";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));

        const char origin[] =
            "GET /a%2Fb?q=%23 HTTP/1.1\r\nHost: example.com\r\n\r\n";
        HttpReqTst originReq;
        originReq.appendLogId("leaveOriginFormForProxyBackend");
        originReq.reset(0);
        originReq.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, originReq.append(origin, sizeof(origin) - 1));
        CHECK(originReq.encodeProxyReqLine(len) == NULL);
        CHECK_EQUAL(0, len);
    }

    TEST(HttpReqTest_escapeDecodedRewritePathForProxyBackend)
    {
        const char request[] =
            "GET /start?next=%2F HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("escapeDecodedRewritePathForProxyBackend");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char rewritten[] = "/base/%2e%2e/a b?c#d";
        CHECK_EQUAL(0, req.internalRedirectURI(rewritten,
                                                sizeof(rewritten) - 1));
        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] =
            "GET /base/%252e%252e/a%20b%3Fc%23d?next=%2F";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));
    }

    TEST(HttpReqTest_escapeNormalProxyRewritePathOnce)
    {
        const char request[] =
            "GET /start HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("escapeNormalProxyRewritePathOnce");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char rewritten[] = "/a b/%value/caf\xc3\xa9?name";
        CHECK_EQUAL(0, req.internalRedirectURI(rewritten,
                                                sizeof(rewritten) - 1,
                                                0, 0));
        CHECK_EQUAL(rewritten, req.getURI());

        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] =
            "GET /a%20b/%25value/caf%C3%A9%3Fname";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));
    }

    TEST(HttpReqTest_keepNoEscapeProxyRewriteEscapes)
    {
        const char request[] =
            "GET /start HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("keepNoEscapeProxyRewriteEscapes");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        //[P,NE] passes an encoded target; only unsafe bytes get escaped
        const char rewritten[] = "/a%20b/g%2Fp/%zz/%4 x%41";
        CHECK_EQUAL(0, req.internalRedirectURI(rewritten,
                                                sizeof(rewritten) - 1,
                                                0, 1));
        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] = "GET /a%20b/g%2Fp/%25zz/%254%20x%41";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));

        //a later decoded rewrite escapes '%' again
        const char decoded[] = "/a%20b";
        CHECK_EQUAL(0, req.setRewriteURI(decoded, sizeof(decoded) - 1));
        line = req.encodeProxyReqLine(len);
        const char expected2[] = "GET /a%2520b";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected2) - 1, len);
        CHECK_EQUAL(0, memcmp(expected2, line, len));
    }

    TEST(HttpReqTest_keepPathSubDelimsForProxyBackend)
    {
        const char request[] =
            "GET /start HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("keepPathSubDelimsForProxyBackend");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char rewritten[] = "/@user/a+b,c;d=e&f:g!$'()*~-._ x";
        CHECK_EQUAL(0, req.internalRedirectURI(rewritten,
                                                sizeof(rewritten) - 1,
                                                0));
        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] = "GET /@user/a+b,c;d=e&f:g!$'()*~-._%20x";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));
    }

    TEST(HttpReqTest_encodeLongMethodRewriteLine)
    {
        const char request[] =
            "BASELINE-CONTROL /start HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("encodeLongMethodRewriteLine");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char rewritten[] = "/a ";
        CHECK_EQUAL(0, req.internalRedirectURI(rewritten,
                                                sizeof(rewritten) - 1,
                                                0));
        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] = "BASELINE-CONTROL /a%20";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));
    }

    TEST(HttpReqTest_escapeUnsafeRewriteQueryForProxyBackend)
    {
        const char request[] =
            "GET /start HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("escapeUnsafeRewriteQueryForProxyBackend");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char rewritten[] = "/backend";
        CHECK_EQUAL(0, req.internalRedirectURI(rewritten,
                                                sizeof(rewritten) - 1));
        const char query[] =
            "a=one two\tthree\r\nX-Test: yes#frag&ok=%2F+z?x";
        CHECK_EQUAL(0, req.setRewriteQueryString(query,
                                                 sizeof(query) - 1));

        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] =
            "GET /backend?a=one%20two%09three%0D%0AX-Test:%20yes%23frag"
            "&ok=%2F+z?x";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));
    }

    TEST(HttpReqTest_parseRedirectLoopTargetsWithinBounds)
    {
        const char request[] =
            "GET /same?key=value HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("parseRedirectLoopTargetsWithinBounds");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        CHECK_EQUAL(0, req.detectLoopRedirect("http", 4, NULL, 0, 0));
        CHECK_EQUAL(0, req.detectLoopRedirect("httpexample.com/same", 20,
                                              "key=value", 9, 0));
        CHECK_EQUAL(0, req.detectLoopRedirect("http://example.com", 18,
                                              "key=value", 9, 0));
        CHECK_EQUAL(1, req.detectLoopRedirect("http://example.com/same", 23,
                                              "key=value", 9, 0));
    }

    TEST(HttpReqTest_compareSubrequestLoopTargetsByCandidateLength)
    {
        const char request[] =
            "GET /same HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("compareSubrequestLoopTargetsByCandidateLength");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        CHECK_EQUAL(0, req.detectLoopRedirect(1, "/same-extra", 11,
                                              NULL, 0));
        CHECK_EQUAL(SC_500,
                    req.detectLoopRedirect(1, "/same", 5, NULL, 0));
    }

    TEST(HttpReqTest_parseAbsoluteTargetPathAfterShortAuthority)
    {
        const char request[] =
            "GET http://a.co/private/path HTTP/1.1\r\n"
            "Host: a.co\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("parseAbsoluteTargetPathAfterShortAuthority");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        CHECK_EQUAL(13, req.getURILen());
        CHECK_EQUAL(0, memcmp("/private/path", req.getURI(), 13));

        int len = 0;
        const char *line = req.encodeProxyReqLine(len);
        const char expected[] = "GET /private/path";
        CHECK(line != NULL);
        CHECK_EQUAL((int)sizeof(expected) - 1, len);
        CHECK_EQUAL(0, memcmp(expected, line, len));
    }

    TEST(HttpReqTest_validateAbsoluteTargetScheme)
    {
        const char *invalid[] =
        {
            "GET 1http://example.com/path HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n",
            "GET ht_tp://example.com/path HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("validateAbsoluteTargetScheme");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(invalid[i], strlen(invalid[i])));
        }
    }

    TEST(HttpReqTest_validateRequestAuthority)
    {
        const char *invalid[] =
        {
            "Host: user@example.com",
            "Host: example.com:80:90",
            "Host: example.com:http",
            "Host: example.com:65536",
            "Host: example.com:",
            "Host: bad example.com",
            "Host: example.com/path",
            "Host: example.com,other.example",
            "Host: example.com]"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            char request[256];
            int len = snprintf(request, sizeof(request),
                               "GET / HTTP/1.1\r\n%s\r\n\r\n", invalid[i]);
            HttpReqTst req;
            req.appendLogId("validateRequestAuthority");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(request, len));
        }

        const char valid[] =
            "GET / HTTP/1.1\r\nHost: [2001:db8::1]:8443\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("validateRequestAuthority");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, sizeof(valid) - 1));
        CHECK_EQUAL(13, req.getHostStrLen());
        CHECK_EQUAL(0, memcmp("[2001:db8::1]", req.getHostStr(), 13));
    }

    TEST(HttpReqTest_validateRewrittenProxyAuthority)
    {
        HttpReqTst req;
        req.appendLogId("validateRewrittenProxyAuthority");
        req.reset(0);

        const char *invalid[] =
        {
            "bad host.example", "user@example.com", "example.com/path",
            "example.com,other.example", "example.com\r\nX-Test: injected"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            req.setNewHost(invalid[i], strlen(invalid[i]));
            CHECK(!req.isNewHostValid());
        }

        const char valid[] = "[2001:db8::1]:8443";
        req.setNewHost(valid, sizeof(valid) - 1);
        CHECK(req.isNewHostValid());
        CHECK_EQUAL(13, req.getNewHostNameLen());

        const char dnsWithPort[] = "example.com:8443";
        req.setNewHost(dnsWithPort, sizeof(dnsWithPort) - 1);
        CHECK(req.isNewHostValid());
        CHECK_EQUAL(11, req.getNewHostNameLen());
    }

    TEST(HttpReqTest_validateUnpackedRequestAuthority)
    {
        HttpReqTst req;
        req.appendLogId("validateUnpackedRequestAuthority");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":method", 7,
                                                 "GET", 3));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":scheme", 7,
                                                 "https", 5));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":authority", 10,
                                                 "user@example.com", 16));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":path", 5,
                                                 "/", 1));
        CHECK(LSXPACK_OK == builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(SC_400, req.processUnpackedHeaders(headers));
        delete headers;
    }

    TEST(HttpReqTest_acceptUnpackedOptionsAsteriskForm)
    {
        HttpReqTst req;
        req.appendLogId("acceptUnpackedOptionsAsteriskForm");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":method", 7,
                                                 "OPTIONS", 7));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":scheme", 7,
                                                 "https", 5));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":authority", 10,
                                                 "example.com", 11));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":path", 5,
                                                 "*", 1));
        CHECK(LSXPACK_OK == builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(0, req.processUnpackedHeaders(headers));
        CHECK_EQUAL("*", req.getURI());
        CHECK(req.isOptionsAsterisk());
    }

    TEST(HttpReqTest_acceptHttp1OptionsAsteriskForm)
    {
        const char request[] =
            "OPTIONS * HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("acceptHttp1OptionsAsteriskForm");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        CHECK_EQUAL("*", req.getURI());
        CHECK(req.isOptionsAsterisk());
    }

    TEST(HttpReqTest_rejectInvalidHttp1AsteriskForm)
    {
        const char *invalid[] =
        {
            "GET * HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "OPTIONS *x HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "OPTIONS *?a HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "OPTIONS */ HTTP/1.1\r\nHost: example.com\r\n\r\n",
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectInvalidHttp1AsteriskForm");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(invalid[i], strlen(invalid[i])));
        }
    }

    TEST(HttpReqTest_recheckAuthAfterPhysicalRewriteContextChange)
    {
        HttpVHost vhost("rewrite-auth-context-test");
        HttpContext *target = vhost.addContext(
                                  "/protected/", HandlerType::HT_NULL,
                                  "/srv/protected/", NULL, 1);
        CHECK(target != NULL);

        HttpReqTst req;
        req.appendLogId("recheckAuthAfterPhysicalRewriteContextChange");
        req.reset(0);
        req.setVHost(&vhost);
        req.setContext(&vhost.getRootContext());
        req.orContextState(CONTEXT_AUTH_CHECKED);

        const char rewritten[] = "/srv/protected/resource";
        CHECK_EQUAL(0, req.postRewriteProcess(rewritten,
                                              sizeof(rewritten) - 1));
        CHECK_EQUAL(target, req.getContext());
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));
    }

    TEST(HttpReqTest_recheckAuthAfterUriRewriteContextChange)
    {
        HttpVHost vhost("rewrite-uri-auth-context-test");
        HttpContext *source = vhost.addContext(
                                  "/adir/", HandlerType::HT_NULL,
                                  "/srv/adir/", NULL, 1);
        HttpContext *target = vhost.addContext(
                                  "/protected/", HandlerType::HT_NULL,
                                  "/srv/protected/", NULL, 1);
        CHECK(source != NULL);
        CHECK(target != NULL);

        HttpReqTst req;
        req.appendLogId("recheckAuthAfterUriRewriteContextChange");
        req.reset(0);
        req.setVHost(&vhost);
        req.setContext(source);
        req.orContextState(CONTEXT_AUTH_CHECKED);

        const char sameContext[] = "/adir/resource";
        CHECK_EQUAL(0, req.postRewriteProcess(sameContext,
                                              sizeof(sameContext) - 1));
        CHECK_EQUAL(source, req.getContext());
        CHECK(req.getContextState(CONTEXT_AUTH_CHECKED));

        const char rewritten[] = "/protected/resource";
        CHECK_EQUAL(1, req.postRewriteProcess(rewritten,
                                              sizeof(rewritten) - 1));
        CHECK_EQUAL(target, req.getContext());
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));
    }

    TEST(HttpReqTest_recheckAuthAfterFilesMatchContextChange)
    {
        HttpVHost vhost("files-match-auth-context-test");
        HttpContext *fileContext = new HttpContext();
        CHECK(fileContext != NULL);
        CHECK_EQUAL(0, fileContext->setFilesMatch("secret.txt", 0));
        CHECK_EQUAL(0, vhost.getRootContext().addFilesMatchContext(
                           fileContext));

        HttpReqTst req;
        req.appendLogId("recheckAuthAfterFilesMatchContextChange");
        req.reset(0);
        req.setContext(&vhost.getRootContext());
        req.orContextState(CONTEXT_AUTH_CHECKED);

        const char path[] = "/secret.txt";
        CHECK_EQUAL(0, req.testFilesMatch(path + sizeof(path) - 1));
        CHECK_EQUAL(fileContext, req.getFMContext());
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));

        req.orContextState(CONTEXT_AUTH_CHECKED);
        const char rewritten[] = "/public.txt";
        CHECK_EQUAL(0, req.setCurrentURL(rewritten,
                                        sizeof(rewritten) - 1, 1));
        CHECK(req.getFMContext() == NULL);
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));
    }

    TEST(HttpReqTest_dropFilesMatchContextOnContextChange)
    {
        ProxyContextTestHandler proxyHandler;
        HttpVHost vhost("files-match-context-change-test");
        HttpContext *source = vhost.addContext(
                                  "/adir/longname/", HandlerType::HT_NULL,
                                  "/srv/adir/longname/", NULL, 1);
        HttpContext *target = vhost.addContext(
                                  "/b/", HandlerType::HT_NULL,
                                  "/srv/b/", NULL, 1);
        CHECK(source != NULL);
        CHECK(target != NULL);
        target->setHandler(&proxyHandler);
        HttpContext *fileContext = new HttpContext();
        CHECK(fileContext != NULL);
        CHECK_EQUAL(0, fileContext->setFilesMatch("secret.txt", 0));
        CHECK_EQUAL(0, source->addFilesMatchContext(fileContext));

        HttpReqTst req;
        req.appendLogId("dropFilesMatchContextOnContextChange");
        req.reset(0);
        req.setVHost(&vhost);
        req.setContext(source);

        //A rewrite outside the current context matches files against the
        //old context before the new context is selected.
        const char rewritten[] = "/b/secret.txt";
        CHECK_EQUAL(1, req.postRewriteProcess(rewritten,
                                              sizeof(rewritten) - 1));
        CHECK_EQUAL(source, req.getContext());
        CHECK_EQUAL(fileContext, req.getFMContext());

        req.orContextState(CONTEXT_AUTH_CHECKED);
        CHECK_EQUAL(-2, req.processContext());
        CHECK_EQUAL(target, req.getContext());
        CHECK(req.getFMContext() == NULL);
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));

        const char path[] = "/secret.txt";
        req.setContext(source);
        CHECK_EQUAL(0, req.testFilesMatch(path + sizeof(path) - 1));
        CHECK_EQUAL(fileContext, req.getFMContext());
        req.setContext(source);
        CHECK_EQUAL(fileContext, req.getFMContext());
        req.setContext(target);
        CHECK(req.getFMContext() == NULL);
    }

    TEST(HttpReqTest_recheckAuthAfterSetContextChange)
    {
        HttpVHost vhost("set-context-auth-test");
        HttpContext *parent = vhost.addContext(
                                  "/adir/", HandlerType::HT_NULL,
                                  "/srv/adir/", NULL, 1);
        HttpContext *child = vhost.addContext(
                                 "/adir/sub/", HandlerType::HT_NULL,
                                 "/srv/adir/sub/", NULL, 1);
        CHECK(parent != NULL);
        CHECK(child != NULL);

        HttpReqTst req;
        req.appendLogId("recheckAuthAfterSetContextChange");
        req.reset(0);
        req.setVHost(&vhost);
        req.setContext(child);
        req.orContextState(CONTEXT_AUTH_CHECKED);

        req.setContext(child);
        CHECK(req.getContextState(CONTEXT_AUTH_CHECKED));

        //A [P] rule inherited from an ancestor switches to that context, and
        //its AAA must be checked even if the child was already authorized.
        req.setContext(parent);
        CHECK_EQUAL(parent, req.getContext());
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));
    }

    TEST(HttpReqTest_dropFilesMatchContextOnFilePathRewrite)
    {
        HttpVHost vhost("files-match-file-path-rewrite-test");
        HttpContext *source = vhost.addContext(
                                  "/adir/", HandlerType::HT_NULL,
                                  "/srv/adir/", NULL, 1);
        CHECK(source != NULL);
        HttpContext *fileContext = new HttpContext();
        CHECK(fileContext != NULL);
        CHECK_EQUAL(0, fileContext->setFilesMatch("public.txt", 0));
        CHECK_EQUAL(0, source->addFilesMatchContext(fileContext));

        HttpReqTst req;
        req.appendLogId("dropFilesMatchContextOnFilePathRewrite");
        req.reset(0);
        req.setVHost(&vhost);
        req.setContext(source);

        const char path[] = "/adir/public.txt";
        CHECK_EQUAL(0, req.testFilesMatch(path + sizeof(path) - 1));
        CHECK_EQUAL(fileContext, req.getFMContext());
        req.orContextState(CONTEXT_AUTH_CHECKED);

        //Same context, different file: the FilesMatch rules no longer apply.
        const char rewritten[] = "/srv/adir/secret.txt";
        CHECK_EQUAL(0, req.postRewriteProcess(rewritten,
                                              sizeof(rewritten) - 1));
        CHECK_EQUAL(source, req.getContext());
        CHECK(req.getFMContext() == NULL);
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));
    }

    TEST(HttpReqTest_recheckAuthBeforeProxyContextReturn)
    {
        ProxyContextTestHandler proxyHandler;
        HttpVHost vhost("rewrite-proxy-auth-test");
        HttpContext *target = vhost.addContext(
                                  "/proxy/", HandlerType::HT_NULL,
                                  "/srv/proxy/", NULL, 1);
        CHECK(target != NULL);
        target->setHandler(&proxyHandler);

        HttpReqTst req;
        req.appendLogId("recheckAuthBeforeProxyContextReturn");
        req.reset(0);
        req.setVHost(&vhost);
        req.setContext(&vhost.getRootContext());
        req.orContextState(CONTEXT_AUTH_CHECKED);
        CHECK_EQUAL(0, req.setRewriteURI("/proxy/resource", 15));

        CHECK_EQUAL(-2, req.processContext());
        CHECK_EQUAL(target, req.getContext());
        CHECK_EQUAL(0, req.getContextState(CONTEXT_AUTH_CHECKED));
    }

    TEST(HttpReqTest_rejectDuplicateAuthorization)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Authorization: Basic YWxpY2U6cGFzcw==\r\n"
            "Authorization: Bearer attacker\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("rejectDuplicateAuthorization");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(SC_400, req.append(request, sizeof(request) - 1));
    }

    TEST(HttpReqTest_rejectDuplicateUnpackedAuthorization)
    {
        const char first[] = "Basic YWxpY2U6cGFzcw==";
        const char second[] = "Bearer attacker";
        HttpReqTst req;
        req.appendLogId("rejectDuplicateUnpackedAuthorization");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":method", 7,
                                                 "GET", 3));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":scheme", 7,
                                                 "https", 5));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":authority", 10,
                                                 "example.com", 11));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":path", 5,
                                                 "/", 1));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(
                            builder, "authorization", 13,
                            first, sizeof(first) - 1,
                            LSHPACK_HDR_AUTHORIZATION));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(
                            builder, "authorization", 13,
                            second, sizeof(second) - 1,
                            LSHPACK_HDR_AUTHORIZATION));
        CHECK(LSXPACK_OK == builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(SC_400, req.processUnpackedHeaders(headers));
        delete headers;
    }

    TEST(HttpReqTest_trustCacheFrontendHeadersOnlyFromProxy)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.test\r\n"
            "X-LSCACHE: 1\r\n"
            "\r\n";
        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        int valueLen;
        CHECK_EQUAL(0, req.getContextState(LSCACHE_FRONTEND));
        CHECK(req.getEnv("LSCACHE_FRONTEND", 16, valueLen) == NULL);

        req.processCacheFrontendHeader(false);
        CHECK_EQUAL(0, req.getContextState(LSCACHE_FRONTEND));
        CHECK(req.getEnv("LSCACHE_FRONTEND", 16, valueLen) == NULL);

        req.processCacheFrontendHeader(true);
        CHECK(req.getContextState(LSCACHE_FRONTEND));
        const char *value = req.getEnv("LSCACHE_FRONTEND", 16, valueLen);
        CHECK(value != NULL);
        CHECK_EQUAL(1, valueLen);
        CHECK_EQUAL('1', *value);
    }

    TEST(HttpReqTest_dropRepeatedUnknownHeadersInOnePass)
    {
        std::string request = "GET / HTTP/1.1\r\nHost: example.test\r\n";
        for (int i = 0; i < 256; ++i)
        {
            request.append("X-LSCACHE: 1\r\n");
            request.append("X-Keep: value\r\n");
        }
        request.append("X-Real-IP: 192.0.2.1\r\n\r\n");

        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request.data(), request.size()));

        req.dropUnknownReqHeader("X-LSCACHE", 9);
        int valueLen = 0;
        CHECK(req.getHeader("X-LSCACHE", 9, valueLen) == NULL);
        CHECK(req.getHeader("X-Keep", 6, valueLen) != NULL);
        CHECK(req.getHeader("X-Real-IP", 9, valueLen) != NULL);
        char realIpName[20];
        const char *realIp = req.getCfRealIpHeader(realIpName, valueLen);
        CHECK(realIp != NULL);
        CHECK_EQUAL("X-Real-IP", realIpName);
        CHECK_EQUAL("192.0.2.1", std::string(realIp, valueLen));
        CHECK_EQUAL(0, countHeaderName(req, "X-LSCACHE", 9));
        CHECK_EQUAL(256, countHeaderName(req, "X-Keep", 6));
    }

    TEST(HttpReqTest_rejectRequestTargetControls)
    {
        const unsigned char invalid[] = { 1, 0x0b, 0x0c, 0x1f, 0x7f };
        for (unsigned i = 0; i < sizeof(invalid); ++i)
        {
            char input[] =
                "GET /a?b HTTP/1.1\r\n"
                "Host: example.com\r\n"
                "\r\n";
            *strchr(input, '?') = invalid[i];
            HttpReqTst req;
            req.appendLogId("rejectRequestTargetControls");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(input, sizeof(input) - 1));
        }
    }

    TEST(HttpReqTest_allowRawHashInRequestPath)
    {
        const char input[] =
            "GET /public#private HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("allowRawHashInRequestPath");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(input, sizeof(input) - 1));
        CHECK_EQUAL("/public#private", req.getURI());
    }

    TEST(HttpReqTest_preserveRawHashInProxyQuery)
    {
        const char *requests[] =
        {
            "GET /upload.php?ID=ExampleUser&PASSWORD=abc#123&temp=12.3 HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n",
            "GET http://example.com/upload.php?ID=ExampleUser&PASSWORD=abc#123&temp=12.3 HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("preserveRawHashInProxyQuery");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(requests[i], strlen(requests[i])));
            CHECK_EQUAL("/upload.php", req.getURI());
            CHECK_EQUAL("ID=ExampleUser&PASSWORD=abc#123&temp=12.3",
                        req.getQueryString());

            int len = 0;
            const char *line = req.encodeProxyReqLine(len);
            if (i == 0)
            {
                CHECK(line == NULL);
                CHECK_EQUAL(0, len);
                line = req.getOrgReqLine();
                len = req.getOrgReqLineLen() - 9;
            }
            const char expected[] =
                "GET /upload.php?ID=ExampleUser&PASSWORD=abc#123&temp=12.3";
            CHECK_EQUAL(std::string(expected), std::string(line, len));
        }
    }

    TEST(HttpReqTest_rejectBackslashInRequestPath)
    {
        const char invalid[] =
            "GET /safe\\../admin HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "\r\n";
        HttpReqTst invalidReq;
        invalidReq.appendLogId("rejectBackslashInRequestPath");
        invalidReq.reset(0);
        invalidReq.setVHost((HttpVHost *)1);
        CHECK_EQUAL(SC_400,
                    invalidReq.append(invalid, sizeof(invalid) - 1));

        const char valid[] =
            "GET /path?value=a\\b HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "\r\n";
        HttpReqTst validReq;
        validReq.appendLogId("allowBackslashInRequestQuery");
        validReq.reset(0);
        validReq.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, validReq.append(valid, sizeof(valid) - 1));
    }

    TEST(HttpReqTest_rejectEncodedInvalidPathBytes)
    {
        const char *invalid[] =
        {
            "GET /safe%5c../admin HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /safe%0dpath HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /safe%1fpath HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /safe%7fpath HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /safe% HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /safe%2 HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /safe%GG HTTP/1.1\r\nHost: example.com\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectEncodedInvalidPathBytes");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(invalid[i], strlen(invalid[i])));
        }
    }

    TEST(HttpReqTest_rejectEncodedInvalidUnpackedPathBytes)
    {
        const char *invalid[] =
        {
            "/safe%5c../admin", "/safe%0dpath", "/safe%7fpath",
            "/safe%", "/safe%2", "/safe%GG"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectEncodedInvalidUnpackedPathBytes");
            req.reset(0);
            UnpackedHeaders *headers = new UnpackedHeaders();
            UpkdHdrBuilder builder(headers, false);
            CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                            builder, ":method", 7, "GET", 3));
            CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                            builder, ":scheme", 7, "https", 5));
            CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                            builder, ":authority", 10, "example.com", 11));
            CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                            builder, ":path", 5, invalid[i],
                            strlen(invalid[i])));
            CHECK_EQUAL(LSXPACK_OK, builder.end());
            headers = builder.retrieveHeaders();

            CHECK_EQUAL(SC_400, req.processUnpackedHeaders(headers));
            delete headers;
        }
    }

    TEST(HttpReqTest_limitUnpackedRequestPathLength)
    {
        int maxReqLineLen =
            HttpServerConfig::getInstance().getMaxURLLen();
        int pathLen = maxReqLineLen - 3 - 12 + 1;
        char *path = new char[pathLen];
        memset(path, 'a', pathLen);
        path[0] = '/';

        HttpReqTst req;
        req.appendLogId("limitUnpackedRequestPathLength");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                        builder, ":method", 7, "GET", 3));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                        builder, ":scheme", 7, "https", 5));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                        builder, ":authority", 10, "example.com", 11));
        CHECK_EQUAL(LSXPACK_OK, addUnpackedReqHeader(
                        builder, ":path", 5, path, pathLen));
        CHECK_EQUAL(LSXPACK_OK, builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(SC_414, req.processUnpackedHeaders(headers));
        delete headers;
        delete [] path;
    }

    TEST(HttpReqTest_sanitizeGeneralInternalRedirect)
    {
        HttpReqTst req;
        req.appendLogId("sanitizeGeneralInternalRedirect");
        req.reset(0);

        const char valid[] = "/safe/../target?next=../admin&raw=%GG";
        CHECK_EQUAL((int)sizeof(valid) - 1,
                    req.setLocation(valid, sizeof(valid) - 1));
        const char *pLocation = req.getLocation();
        int locationLen = req.getLocationLen();
        CHECK_EQUAL(0, req.setCurrentURL(pLocation, locationLen));
        CHECK_EQUAL("/target", req.getURI());
        CHECK_EQUAL("next=../admin&raw=%GG", req.getQueryString());

        const char hash[] = "/safe#fragment";
        CHECK_EQUAL(0, req.setCurrentURL(hash, sizeof(hash) - 1, 1));
        CHECK_EQUAL(hash, req.getURI());

        const char *invalid[] =
        {
            "/../../secret",
            "/safe/%2e%2e/%2e%2e/secret",
            "/safe%5c../secret",
            "/safe%0dpath",
            "/safe/%GG"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
            CHECK_EQUAL(SC_400,
                        req.setCurrentURL(invalid[i], strlen(invalid[i]), 1));
    }

    TEST(HttpReqTest_sanitizeRewritePaths)
    {
        HttpReqTst req;
        req.appendLogId("sanitizeRewritePaths");
        req.reset(0);

        const char valid[] = "/public/a/../file";
        CHECK_EQUAL(0, req.setRewriteURI(valid, sizeof(valid) - 1));
        CHECK_EQUAL("/public/file", req.getURI());

        const char *invalid[] =
        {
            "relative/path", "/../../secret", "/safe\\../secret",
            "/safe\rpath"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
            CHECK_EQUAL(LS_FAIL,
                        req.setRewriteURI(invalid[i], strlen(invalid[i])));

        HttpVHost vhost("rewrite-path-test");
        req.reset(0);
        req.setVHost(&vhost);
        CHECK_EQUAL(0, req.postRewriteProcess(valid, sizeof(valid) - 1));
        CHECK_EQUAL("/public/file", req.getURI());
        CHECK_EQUAL(LS_FAIL,
                    req.postRewriteProcess("/../../secret", 13));
    }

    TEST(HttpReqTest_cleanTrailingRequestDotSegments)
    {
        const char *invalid[] =
        {
            "GET /.. HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /%2e%2e HTTP/1.1\r\nHost: example.com\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectTrailingRootTraversal");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(invalid[i], strlen(invalid[i])));
        }

        const char valid[] =
            "GET /safe/.. HTTP/1.1\r\nHost: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("cleanTrailingParentSegment");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, sizeof(valid) - 1));
        CHECK_EQUAL("/", req.getURI());
    }

    TEST(HttpReqTest_requireCanonicalRequestLineDelimiters)
    {
        const char *invalid[] =
        {
            "GET\t/ HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET  / HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /\tHTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET /  HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "GET / http/1.1\r\nHost: example.com\r\n\r\n",
            " GET / HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "\tGET / HTTP/1.1\r\nHost: example.com\r\n\r\n",
            "\vGET / HTTP/1.1\r\nHost: example.com\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("requireCanonicalRequestLineDelimiters");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(invalid[i], strlen(invalid[i])));
        }
    }

    TEST(HttpReqTest_sanitizeInternalResponseLocation)
    {
        HttpVHost vhost("internal-location-test");
        CHECK(vhost.addContext("/errors/", HandlerType::HT_NULL,
                               "/custom_error/", NULL, 1) != NULL);
        HttpReqTst req;
        req.appendLogId("sanitizeInternalResponseLocation");
        req.reset(0);
        req.setVHost(&vhost);

        const char plain[] = "/custom_error/plain/file.html?name=value";
        CHECK_EQUAL(0, req.locationToUrl(plain, sizeof(plain) - 1));
        CHECK_EQUAL("/errors/plain/file.html?name=value", req.getLocation());

        const char safe[] =
            "/custom_error/a/./b//not%20found.html?next=../admin&bad=%GG";
        CHECK_EQUAL(0, req.locationToUrl(safe, sizeof(safe) - 1));
        CHECK_EQUAL("/errors/a/b/not%20found.html?next=../admin&bad=%GG",
                    req.getLocation());

        const char encodedQuestion[] =
            "/custom_error/name%3Fpart?name=unchanged%2";
        CHECK_EQUAL(0, req.locationToUrl(encodedQuestion,
                                         sizeof(encodedQuestion) - 1));
        CHECK_EQUAL("/errors/name%3Fpart?name=unchanged%2",
                    req.getLocation());

        const char *invalid[] =
        {
            "/custom_error/../../../home/shared_app/html/../../url",
            "/custom_error/%2e%2e/secret",
            "/custom_error/%2E%2E%2fsecret",
            "/custom_error/%5c..%5csecret",
            "/custom_error/%00secret",
            "/custom_error/%2",
            "/custom_error/%GG"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            req.clearLocation();
            CHECK_EQUAL(LS_FAIL,
                        req.locationToUrl(invalid[i], strlen(invalid[i])));
            CHECK(req.getLocation() == NULL);
        }

        const char doubleEncoded[] = "/custom_error/%252e%252e/secret";
        CHECK_EQUAL(0, req.locationToUrl(doubleEncoded,
                                         sizeof(doubleEncoded) - 1));
        CHECK_EQUAL("/errors/%252e%252e/secret", req.getLocation());
    }

    TEST(HttpReqTest_dropIndexedHopByHopHeaders)
    {
        const char *pInput =
            "GET / HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "Connection: keep-alive\r\n"
            "Keep-Alive: timeout=5\r\n"
            "TE: trailers\r\n"
            "Trailer: Digest\r\n"
            "Upgrade: other\r\n"
            "\r\n";
        const int headers[] =
        {
            HttpHeader::H_CONNECTION,
            HttpHeader::H_KEEP_ALIVE
        };
        const char *unknownHeaders[] = { "TE", "Trailer", "Upgrade" };
        HttpReqTst req;
        req.appendLogId("dropIndexedHopByHopHeaders");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK(0 == req.append(pInput, strlen(pInput)));

        for (unsigned int i = 0; i < sizeof(headers) / sizeof(headers[0]); ++i)
        {
            CHECK(req.isHeaderSet(headers[i]));
            req.dropReqHeader(headers[i]);
            CHECK(!req.isHeaderSet(headers[i]));
            CHECK_EQUAL(0, req.getHeaderLen(headers[i]));
        }
        for (unsigned int i = 0;
             i < sizeof(unknownHeaders) / sizeof(unknownHeaders[0]); ++i)
        {
            int len;
            CHECK(req.getHeader(unknownHeaders[i], strlen(unknownHeaders[i]),
                                len) != NULL);
            req.dropUnknownReqHeader(unknownHeaders[i],
                                     strlen(unknownHeaders[i]));
            CHECK(req.getHeader(unknownHeaders[i], strlen(unknownHeaders[i]),
                                len) == NULL);
        }
    }

    TEST(HttpReqTest_dropConnectionNominatedHeaders)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: www.example.com\r\n"
            "Connection: Authorization\r\n"
            "Connection: X-Hop\r\n"
            "Authorization: secret\r\n"
            "X-Hop: private\r\n"
            "X-End-To-End: public\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("dropConnectionNominatedHeaders");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        CHECK_EQUAL(0, req.dropConnectionHeaders());
        CHECK(!req.isHeaderSet(HttpHeader::H_CONNECTION));
        CHECK(!req.isHeaderSet(HttpHeader::H_AUTHORIZATION));
        int len;
        CHECK(NULL == req.getHeader("Connection", 10, len));
        CHECK(NULL == req.getHeader("X-Hop", 5, len));
        CHECK(NULL != req.getHeader("X-End-To-End", 12, len));
    }

    TEST(HttpReqTest_dropFirstUnknownHeaderKeepsRequestLine)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "TE: deflate,gzip;q=0.3\r\n"
            "Connection: TE, close\r\n"
            "Host: www.example.com\r\n"
            "User-Agent: Verotel\r\n"
            "\r\n";
        const char expected[] =
            "GET / HTTP/1.1\r\n"
            "xx:                   \r\n"
            "xxxxxxxxxx: TE, close\r\n"
            "Host: www.example.com\r\n"
            "User-Agent: Verotel\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("dropFirstUnknownHeaderKeepsRequestLine");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        CHECK_EQUAL(0, req.dropConnectionHeaders());
        int len;
        CHECK(NULL == req.getHeader("TE", 2, len));
        CHECK_EQUAL(std::string(expected),
                    std::string(req.getOrgReqLine(), req.getHttpHeaderLen()));
    }

    TEST(HttpReqTest_dropConnectionNominatedUnpackedIndexedHeader)
    {
        HttpReqTst req;
        req.appendLogId("dropConnectionNominatedUnpackedIndexedHeader");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":method", 7,
                                                 "GET", 3));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":scheme", 7,
                                                 "https", 5));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":authority", 10,
                                                 "example.com", 11));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":path", 5,
                                                 "/", 1));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, "expires", 7,
                                                 "tomorrow", 8,
                                                 LSHPACK_HDR_EXPIRES));
        CHECK(LSXPACK_OK == builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(0, req.processUnpackedHeaders(headers));
        CHECK(req.isHeaderSet(HttpHeader::H_EXPIRES));

        HttpHeaderOps ops;
        HeaderOp *pSet = ops.append(HttpHeader::H_CONNECTION,
                                    "Connection", 10, "Expires", 7,
                                    LSI_HEADER_SET, 1);
        CHECK(pSet != NULL);
        req.applyOp(NULL, pSet);
        CHECK_EQUAL(0, req.dropConnectionHeaders());
        CHECK(!req.isHeaderSet(HttpHeader::H_EXPIRES));
        CHECK(!req.isHeaderSet(HttpHeader::H_CONNECTION));
    }

    TEST(HttpReqTest_rejectUnsafeConnectionOptions)
    {
        const char *requests[] =
        {
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Host\r\n\r\n",
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Content-Length\r\nContent-Length: 0\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: bad option\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectUnsafeConnectionOptions");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(requests[i], strlen(requests[i])));
        }
    }

    TEST(HttpReqTest_dropRepeatedForwardedForFields)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.test\r\n"
            "X-Forwarded-For: 192.0.2.1\r\n"
            "X-Forwarded-For: 198.51.100.2\r\n"
            "\r\n";
        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        int valueLen;
        CHECK(req.getHeader("X-Forwarded-For", 15, valueLen) != NULL);
        req.dropUnknownReqHeader("X-Forwarded-For", 15);
        CHECK(req.getHeader("X-Forwarded-For", 15, valueLen) == NULL);
        CHECK_EQUAL(9, req.getHeaderLen(HttpHeader::H_X_FORWARDED_FOR));
        CHECK_EQUAL(0, memcmp(req.getHeader(HttpHeader::H_X_FORWARDED_FOR),
                              "192.0.2.1", 9));
    }

    TEST(HttpReqTest_dropRepeatedAcceptEncodingFields)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.test\r\n"
            "Accept-Encoding: gzip\r\n"
            "Accept-Encoding: br\r\n"
            "\r\n";
        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        int valueLen;
        CHECK(req.getHeader("Accept-Encoding", 15, valueLen) != NULL);
        req.dropUnknownReqHeader("Accept-Encoding", 15);
        CHECK(req.getHeader("Accept-Encoding", 15, valueLen) == NULL);
        CHECK_EQUAL(4, req.getHeaderLen(HttpHeader::H_ACC_ENCODING));
        CHECK_EQUAL(0, memcmp(req.getHeader(HttpHeader::H_ACC_ENCODING),
                              "gzip", 4));
    }

    TEST(HttpReqTest_dropAllProxyAuthorizationFields)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.test\r\n"
            "Proxy-Authorization: Basic b25lOnR3bw==\r\n"
            "Proxy-Authorization: Basic dHdvOnR3bw==\r\n"
            "\r\n";
        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        int valueLen;
        CHECK(NULL != req.getHeader("Proxy-Authorization", 19, valueLen));

        req.dropReqHeader(HttpHeader::H_PROXY_AUTH);
        req.dropUnknownReqHeader("Proxy-Authorization", 19);

        CHECK(!req.isHeaderSet(HttpHeader::H_PROXY_AUTH));
        CHECK(NULL == req.getHeader("Proxy-Authorization", 19, valueLen));
    }

    TEST(HttpReqTest_dropAllKeepAliveFields)
    {
        const char request[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.test\r\n"
            "Keep-Alive: timeout=5\r\n"
            "Keep-Alive: max=100\r\n"
            "\r\n";
        HttpReqTst req;
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        int valueLen;
        CHECK(req.isHeaderSet(HttpHeader::H_KEEP_ALIVE));
        CHECK(NULL != req.getHeader("Keep-Alive", 10, valueLen));

        req.dropReqHeader(HttpHeader::H_KEEP_ALIVE);
        req.dropUnknownReqHeader("Keep-Alive", 10);

        CHECK(!req.isHeaderSet(HttpHeader::H_KEEP_ALIVE));
        CHECK(NULL == req.getHeader("Keep-Alive", 10, valueLen));
    }

    TEST(HttpReqTest_rejectHttp1HeaderValueControls)
    {
        const unsigned char invalid[] = { 0, 1, '\r', 0x0b, 0x0c, 0x7f };
        for (unsigned i = 0; i < sizeof(invalid); ++i)
        {
            char input[] =
                "GET / HTTP/1.1\r\n"
                "Host: example.com\r\n"
                "X-Test: a?b\r\n"
                "\r\n";
            char *marker = strchr(input, '?');
            *marker = invalid[i];
            HttpReqTst req;
            req.appendLogId("rejectHttp1HeaderValueControls");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(input, sizeof(input) - 1));
        }

        const char allowed[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "X-Test: a\tb\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("allowHttp1HeaderValueTab");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(allowed, sizeof(allowed) - 1));

        const char *bareCrAtEdge[] =
        {
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "X-Test: \rvalue\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "X-Test: value\r\r\n\r\n"
        };
        for (unsigned i = 0;
             i < sizeof(bareCrAtEdge) / sizeof(bareCrAtEdge[0]); ++i)
        {
            HttpReqTst edgeReq;
            edgeReq.appendLogId("rejectHttp1HeaderEdgeCr");
            edgeReq.reset(0);
            edgeReq.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, edgeReq.append(bareCrAtEdge[i],
                                               strlen(bareCrAtEdge[i])));
        }
    }

    TEST(HttpReqTest_rejectFoldedRequestHeaders)
    {
        const char *requests[] =
        {
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "X-Test: one\r\n two\r\n\r\n",
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "X-Test: one\r\n\tContent-Length: 4\r\n\r\ntest"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("rejectFoldedRequestHeaders");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(requests[i], strlen(requests[i])));
        }
    }

    TEST(HttpReqTest_requireConnectionTokenForUpgrade)
    {
        const char *invalid[] =
        {
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Upgrade: websocket\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: keep-alive\r\nUpgrade: websocket\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Upgrade: h2c\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("requireConnectionTokenForUpgrade");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(invalid[i], strlen(invalid[i])));
            CHECK(!req.isWebsocket());
            CHECK(!req.isHttp2Upgrade());
            int valueLen;
            CHECK(req.getHeader("Upgrade", 7, valueLen) == NULL);
        }

        const char valid[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Connection: keep-alive, Upgrade\r\n"
            "Upgrade: websocket\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("acceptConnectionUpgradeToken");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, sizeof(valid) - 1));
        CHECK(req.isWebsocket());
    }

    TEST(HttpReqTest_declineIncompleteH2cUpgradeHeaders)
    {
        const char *invalid[] =
        {
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade\r\nUpgrade: h2c\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade\r\nUpgrade: h2c\r\n"
            "HTTP2-Settings: AAMAAABk\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
            "HTTP2-Settings: AAMAAABk\r\n"
            "HTTP2-Settings: AAQAAQAA\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("declineIncompleteH2cUpgradeHeaders");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(invalid[i], strlen(invalid[i])));
            CHECK(!req.isHttp2Upgrade());
            int settingsLen;
            CHECK(req.getHttp2Settings(settingsLen) == NULL);
            int upgradeLen;
            CHECK(req.getHeader("Upgrade", 7, upgradeLen) == NULL);
        }

        const char valid[] =
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\n"
            "Upgrade: h2c\r\nHTTP2-Settings: AAMAAABk\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("acceptCompleteH2cUpgradeHeaders");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, sizeof(valid) - 1));
        CHECK(req.isHttp2Upgrade());
        int settingsLen;
        const char *settings = req.getHttp2Settings(settingsLen);
        CHECK(settings != NULL);
        CHECK_EQUAL(8, settingsLen);
        CHECK_EQUAL(0, memcmp(settings, "AAMAAABk", settingsLen));
    }

    TEST(HttpReqTest_declineMalformedH2cSettings)
    {
        // Invalid alphabet, standard base64, truncated payload, ENABLE_PUSH=2.
        const char *values[] = { "AAMAAAB!", "AAMAAAB+", "AAMA", "AAIAAAAC" };
        for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i)
        {
            char request[256];
            int len = snprintf(request, sizeof(request),
                "GET / HTTP/1.1\r\nHost: example.com\r\n"
                "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
                "HTTP2-Settings: %s\r\n\r\n", values[i]);
            HttpReqTst req;
            req.appendLogId("declineMalformedH2cSettings");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(request, len));
            CHECK(!req.isHttp2Upgrade());
            int settingsLen;
            CHECK(req.getHttp2Settings(settingsLen) == NULL);
        }
    }

    TEST(HttpReqTest_requireExactH2cUpgradeProtocol)
    {
        const char *requests[] =
        {
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\n"
            "Upgrade: h2c-evil\r\nHTTP2-Settings: AAMAAABk\r\n\r\n",
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\n"
            "Upgrade: unsupported\r\nUpgrade: h2c-extra\r\n"
            "HTTP2-Settings: AAMAAABk\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("requireExactH2cUpgradeProtocol");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(requests[i], strlen(requests[i])));
            CHECK(!req.isHttp2Upgrade());
        }
    }

    TEST(HttpReqTest_declineH2cUpgradeWithRequestBody)
    {
        const char *requests[] =
        {
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
            "HTTP2-Settings: AAMAAABk\r\nContent-Length: 1\r\n\r\n",
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
            "HTTP2-Settings: AAMAAABk\r\n"
            "Transfer-Encoding: chunked\r\n\r\n"
        };
        for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i)
        {
            HttpReqTst req;
            req.appendLogId("declineH2cUpgradeWithRequestBody");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(0, req.append(requests[i], strlen(requests[i])));
            CHECK(!req.isHttp2Upgrade());
        }
    }

    TEST(HttpReqTest_parseConnectionTokens)
    {
        const char http11Close[] =
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: keep-alive, close\r\n\r\n";
        HttpReqTst closeReq;
        closeReq.appendLogId("parseHttp11CloseToken");
        closeReq.reset(0);
        closeReq.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, closeReq.append(http11Close, sizeof(http11Close) - 1));
        CHECK(!closeReq.isKeepAlive());

        const char http11Similar[] =
            "GET / HTTP/1.1\r\nHost: example.com\r\n"
            "Connection: close-enough\r\n\r\n";
        HttpReqTst similarReq;
        similarReq.appendLogId("parseHttp11SimilarToken");
        similarReq.reset(0);
        similarReq.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, similarReq.append(http11Similar,
                                        sizeof(http11Similar) - 1));
        CHECK(similarReq.isKeepAlive());

        const char http10KeepAlive[] =
            "GET / HTTP/1.0\r\nHost: example.com\r\n"
            "Connection: other, keep-alive\r\n\r\n";
        HttpReqTst keepReq;
        keepReq.appendLogId("parseHttp10KeepAliveToken");
        keepReq.reset(0);
        keepReq.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, keepReq.append(http10KeepAlive,
                                     sizeof(http10KeepAlive) - 1));
        CHECK(keepReq.isKeepAlive());
    }

    TEST(HttpReqTest_validateAsciiHeaderNameTokens)
    {
        const unsigned char invalid[] = { 0x80, 0xff };
        for (unsigned i = 0; i < sizeof(invalid); ++i)
        {
            char input[] =
                "GET / HTTP/1.1\r\n"
                "Host: example.com\r\n"
                "?: value\r\n"
                "\r\n";
            *strchr(input, '?') = invalid[i];
            HttpReqTst req;
            req.appendLogId("rejectNonAsciiHeaderName");
            req.reset(0);
            req.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_400, req.append(input, sizeof(input) - 1));
        }

        const char valid[] =
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "!#$%&'*+-.^_`|~: value\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("acceptAsciiHeaderNameTokens");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, sizeof(valid) - 1));
    }

    TEST(HttpReqTest_dropDuplicateUnpackedIndexedHeaders)
    {
        HttpReqTst req;
        req.appendLogId("dropDuplicateUnpackedIndexedHeaders");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":method", 7,
                                                 "GET", 3));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":scheme", 7,
                                                 "https", 5));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":authority", 10,
                                                 "example.com", 11));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":path", 5,
                                                 "/", 1));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, "max-forwards", 12,
                                                 "one", 3,
                                                 LSHPACK_HDR_MAX_FORWARDS));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, "max-forwards", 12,
                                                 "two", 3,
                                                 LSHPACK_HDR_MAX_FORWARDS));
        CHECK(LSXPACK_OK == builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(0, req.processUnpackedHeaders(headers));
        req.dropReqHeader(HttpHeader::H_MAX_FORWARDS);

        int deleted = 0;
        const lsxpack_header *header = headers->req_hdr_begin();
        for (; header < headers->end(); ++header)
            if (header->buf == LSXPACK_DEL)
                ++deleted;
        CHECK_EQUAL(2, deleted);
    }

    TEST(HttpReqTest_requireExactLocalAbsoluteUrlHost)
    {
        const char request[] =
            "GET /base/page HTTP/1.1\r\n"
            "Host: example.com:9443\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("requireExactLocalAbsoluteUrlHost");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        char output[64];
        const char local[] = "https://example.com:8443/assets/app.js";
        CHECK_EQUAL(14, req.toLocalAbsUrl(local, sizeof(local) - 1,
                                          output, sizeof(output)));
        CHECK_EQUAL("/assets/app.js", output);

        const char prefixHost[] = "http://example/private";
        CHECK_EQUAL(-1, req.toLocalAbsUrl(prefixHost,
                                          sizeof(prefixHost) - 1,
                                          output, sizeof(output)));
        const char userInfo[] = "http://example.com@attacker.test/private";
        CHECK_EQUAL(-1, req.toLocalAbsUrl(userInfo, sizeof(userInfo) - 1,
                                          output, sizeof(output)));
    }

    TEST(HttpReqTest_consumeAndValidateExpectHeader)
    {
        const char *valid =
            "POST / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Content-Length: 1\r\n"
            "Expect: 100-continue\r\n"
            "Expect: 100-Continue\r\n"
            "\r\n";
        HttpReqTst req;
        req.appendLogId("consumeAndValidateExpectHeader");
        req.reset(0);
        req.setVHost((HttpVHost *)1);
        CHECK_EQUAL(0, req.append(valid, strlen(valid)));
        CHECK(req.getContextState(EXPECT_100));
        CHECK(!req.isHeaderSet(HttpHeader::H_EXPECT));
        int len;
        CHECK(req.getHeader("Expect", 6, len) == NULL);

        const char *invalidValues[] = { "100", "100-continue, other", "x" };
        for (unsigned i = 0;
             i < sizeof(invalidValues) / sizeof(invalidValues[0]); ++i)
        {
            char input[256];
            int inputLen = snprintf(input, sizeof(input),
                "POST / HTTP/1.1\r\nHost: example.com\r\n"
                "Content-Length: 1\r\nExpect: %s\r\n\r\n",
                invalidValues[i]);
            HttpReqTst invalidReq;
            invalidReq.appendLogId("rejectInvalidExpectHeader");
            invalidReq.reset(0);
            invalidReq.setVHost((HttpVHost *)1);
            CHECK_EQUAL(SC_417, invalidReq.append(input, inputLen));
        }
    }

    TEST(HttpReqTest_ignoreEmptyExpectHeader)
    {
        const char request[] =
            "POST / HTTP/1.1\r\nHost: example.com\r\n"
            "Content-Length: 0\r\nExpect: \t\r\n\r\n";
        HttpReqTst req;
        req.reset(0);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        CHECK(!req.getContextState(EXPECT_100));
        CHECK(!req.isHeaderSet(HttpHeader::H_EXPECT));
    }

    TEST(HttpReqTest_consumeUnpackedExpectHeader)
    {
        HttpReqTst req;
        req.appendLogId("consumeUnpackedExpectHeader");
        req.reset(0);
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":method", 7,
                                                 "POST", 4));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":scheme", 7,
                                                 "https", 5));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":authority", 10,
                                                 "example.com", 11));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, ":path", 5,
                                                 "/", 1));
        CHECK(LSXPACK_OK == addUnpackedReqHeader(builder, "expect", 6,
                                                 "100-continue", 12,
                                                 LSHPACK_HDR_EXPECT));
        CHECK(LSXPACK_OK == builder.end());
        headers = builder.retrieveHeaders();

        CHECK_EQUAL(0, req.processUnpackedHeaders(headers));
        CHECK(req.getContextState(EXPECT_100));
        CHECK(!req.isHeaderSet(HttpHeader::H_EXPECT));
        int deleted = 0;
        const lsxpack_header *header = headers->req_hdr_begin();
        for (; header < headers->end(); ++header)
            if (header->buf == LSXPACK_DEL)
                ++deleted;
        CHECK_EQUAL(1, deleted);
    }

    TEST(HttpReqTest_dropUrlStaticFileCacheOnRedirect)
    {
        //Declared before the vhost, which drops its reference on destruction.
        StaticFileCacheData data;
        HttpVHost vhost("url-static-cache-redirect-test");
        const char url[] = "/acl-test/secret.txt";
        struct stat st;
        memset(&st, 0, sizeof(st));
        vhost.addUrlStaticFileMatch(&data, url, sizeof(url) - 1, st);

        const char request[] =
            "GET /acl-test/secret.txt HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("dropUrlStaticFileCacheOnRedirect");
        req.reset(0);
        req.setVHost(&vhost);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        req.checkUrlStaicFileCache();
        CHECK(req.getUrlStaticFileData() != NULL);
        req.setRealPath("/tmp/secret.txt", 15);
        CHECK(req.getRealPath() != NULL);

        //e.g. a custom 403 page after access control denied the request
        const char errorPage[] = "/error403.html";
        CHECK_EQUAL(0, req.internalRedirectURI(errorPage,
                                                sizeof(errorPage) - 1));
        CHECK(req.getUrlStaticFileData() == NULL);
        CHECK(req.getRealPath() == NULL);
        CHECK_EQUAL(errorPage, req.getUrlStaticFileCacheKey());
        CHECK_EQUAL((int)sizeof(errorPage) - 1,
                    req.getUrlStaticFileCacheKeyLen());
        req.checkUrlStaicFileCache();
        CHECK(req.getUrlStaticFileData() == NULL);
    }

    TEST(HttpReqTest_urlStaticFileCacheHitRestoresFileStat)
    {
        //Declared before the vhost, which drops its reference on destruction.
        StaticFileCacheData data;
        HttpVHost vhost("url-static-cache-stat-test");
        HttpContext *root = vhost.addContext("/", HandlerType::HT_NULL,
                                             "/srv/www/", NULL, 1);
        CHECK(root != NULL);
        const char url[] = "/page.html";
        struct stat cached;
        memset(&cached, 0, sizeof(cached));
        cached.st_mode = S_IFREG | 0644;
        cached.st_size = 123;
        vhost.addUrlStaticFileMatch(&data, url, sizeof(url) - 1, cached);

        const char request[] =
            "GET /page.html HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("urlStaticFileCacheHitRestoresFileStat");
        req.reset(0);
        CHECK_EQUAL(0, (int)req.getFileStat().st_mode);
        req.setVHost(&vhost);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));
        req.setContext(root);
        req.checkUrlStaicFileCache();
        CHECK(req.getUrlStaticFileData() != NULL);

        //Left over from a directory request served earlier.
        req.getFileStat().st_mode = S_IFDIR | 0755;
        req.getFileStat().st_size = 4096;
        CHECK_EQUAL(0, req.processContextPath());
        CHECK_EQUAL((int)(S_IFREG | 0644), (int)req.getFileStat().st_mode);
        CHECK_EQUAL(123, (int)req.getFileStat().st_size);
    }

    TEST(HttpReqTest_railsPathInfoUsesDecodedUriLength)
    {
        HttpVHost vhost("rails-path-info-test");
        HttpContext *app = vhost.addContext("/app/", HandlerType::HT_NULL,
                                            "/srv/app/public/", NULL, 1);
        HttpContext *dispatch = vhost.addContext("/app/dispatch.lsapi",
                                HandlerType::HT_NULL, NULL, NULL, 1);
        CHECK(app != NULL);
        CHECK(dispatch != NULL);
        dispatch->setRailsContext();
        dispatch->setParent(app);

        const char request[] =
            "GET /app/a%20b/%41%42%43?x=%20 HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("railsPathInfoUsesDecodedUriLength");
        req.reset(0);
        req.setVHost(&vhost);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char dispatchUri[] = "/app/dispatch.lsapi";
        CHECK_EQUAL(0, req.internalRedirectURI(dispatchUri,
                                                sizeof(dispatchUri) - 1));
        req.setContext(dispatch);
        req.fixRailsPathInfo();

        const char expected[] = "/a b/ABC";
        CHECK_EQUAL(4, req.getScriptNameLen());
        CHECK_EQUAL((int)sizeof(expected) - 1, req.getPathInfoLen());
        CHECK(memcmp(expected, req.getPathInfo(), sizeof(expected) - 1) == 0);
    }

    TEST(HttpReqTest_railsPathInfoShortOriginalUri)
    {
        HttpVHost vhost("rails-path-info-short-test");
        HttpContext *app = vhost.addContext("/application/",
                                            HandlerType::HT_NULL,
                                            "/srv/app/public/", NULL, 1);
        HttpContext *dispatch = vhost.addContext(
                                    "/application/dispatch.lsapi",
                                    HandlerType::HT_NULL, NULL, NULL, 1);
        CHECK(app != NULL);
        CHECK(dispatch != NULL);
        dispatch->setRailsContext();
        dispatch->setParent(app);

        const char request[] =
            "GET /x HTTP/1.1\r\n"
            "Host: example.com\r\n\r\n";
        HttpReqTst req;
        req.appendLogId("railsPathInfoShortOriginalUri");
        req.reset(0);
        req.setVHost(&vhost);
        CHECK_EQUAL(0, req.append(request, sizeof(request) - 1));

        const char dispatchUri[] = "/application/dispatch.lsapi";
        CHECK_EQUAL(0, req.internalRedirectURI(dispatchUri,
                                                sizeof(dispatchUri) - 1));
        req.setContext(dispatch);
        req.fixRailsPathInfo();

        CHECK_EQUAL(0, req.getPathInfoLen());
    }

#ifdef __linux__
    TEST(HttpReqTest_ssiInChrootWithoutProcfs)
    {
        char jail[] = "/tmp/ols-ssi-jail-XXXXXX";
        if (!mkdtemp(jail))
        {
            CHECK(false);
            return;
        }
        char page[PATH_MAX];
        snprintf(page, sizeof(page), "%s/page.shtml", jail);
        const char contents[] = "hello <!--#echo var=\"DOCUMENT_NAME\" -->\n";
        CHECK_EQUAL(0, writeTestFile(page, contents));

        //The parent keeps its filesystem namespace and server configuration.
        pid_t pid = fork();
        if (pid == 0)
        {
            if (chroot(jail) != 0)
                _exit(errno == EPERM ? 77 : 1);
            if (chdir("/") != 0 || symlink("/page.shtml", "/current.shtml") != 0)
                _exit(2);
            TestHttpMimeScope mimeScope;
            HttpVHost vh("ssi-jail");
            vh.setDocRoot("/");
            vh.getRootContext().initMIME();
            if (!vh.addContext("/", HandlerType::HT_SSI, "/", NULL, 1))
                _exit(3);
            vh.contextInherit();
            vh.followSymLink(LS_ALWAYS_FOLLOW);
            HttpServerConfig &conf = HttpServerConfig::getInstance();
            conf.checkDeniedSymLink(1);
            if (conf.getDeniedDir()->addDir("/private/*"))
                _exit(4);
            for (int restrained = 0; restrained <= 1; ++restrained)
            {
                vh.restrained(restrained);
                const char *pages[] = { "/page.shtml", "/current.shtml" };
                for (const char *uri : pages)
                {
                    int fd = -1;
                    if (processStaticPathFd(vh, uri, &fd) || fd == -1)
                        _exit(5);
                    SsiScript script;
                    int ret = script.parse(NULL, fd, uri);
                    close(fd);
                    if (ret != (int)sizeof(contents) - 1)
                        _exit(6);
                }
            }
            if (conf.getDeniedDir()->addDir("/*")
                || processStaticPath(vh, "/page.shtml") != SC_403)
                _exit(7);
            _exit(0);
        }
        int status = 0;
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status));
        if (WIFEXITED(status) && WEXITSTATUS(status) != 77)
            CHECK_EQUAL(0, WEXITSTATUS(status));
        unlink(page);
        snprintf(page, sizeof(page), "%s/current.shtml", jail);
        unlink(page);
        rmdir(jail);
    }
#endif

    TEST(HttpReqTest_checkSymlinksHiddenByAutoContext)
    {
        char base[] = "/tmp/ols-auto-context-XXXXXX";
        if (!mkdtemp(base))
        {
            CHECK(false);
            return;
        }

        //base/vh is the vhost root and base/vh/root the document root;
        //base/outside and base/vh-escape are beyond the vhost root.
        char vhDir[PATH_MAX];
        char root[PATH_MAX];
        char trustedRoot[PATH_MAX];
        char outside[PATH_MAX];
        char vhPrivate[PATH_MAX];
        char prefixOutside[PATH_MAX];
        char staticDir[PATH_MAX];
        char imageDir[PATH_MAX];
        char path[PATH_MAX];
        snprintf(vhDir, sizeof(vhDir), "%s/vh", base);
        snprintf(root, sizeof(root), "%s/root", vhDir);
        snprintf(trustedRoot, sizeof(trustedRoot), "%s/trusted", vhDir);
        snprintf(outside, sizeof(outside), "%s/outside", base);
        snprintf(vhPrivate, sizeof(vhPrivate), "%s/vh-private", vhDir);
        snprintf(prefixOutside, sizeof(prefixOutside), "%s/vh-escape", base);
        snprintf(staticDir, sizeof(staticDir), "%s/static", root);
        snprintf(imageDir, sizeof(imageDir), "%s/img", root);
        CHECK_EQUAL(0, mkdir(vhDir, 0700));
        CHECK_EQUAL(0, mkdir(root, 0700));
        CHECK_EQUAL(0, mkdir(outside, 0700));
        CHECK_EQUAL(0, mkdir(vhPrivate, 0700));
        CHECK_EQUAL(0, mkdir(prefixOutside, 0700));
        CHECK_EQUAL(0, mkdir(staticDir, 0700));
        CHECK_EQUAL(0, mkdir(imageDir, 0700));
        CHECK_EQUAL(0, symlink("root", trustedRoot));

        snprintf(path, sizeof(path), "%s/marker", outside);
        CHECK_EQUAL(0, writeTestFile(path, "outside\n"));
        snprintf(path, sizeof(path), "%s/regular", root);
        CHECK_EQUAL(0, writeTestFile(path, "regular\n"));
        snprintf(path, sizeof(path), "%s/link", root);
        CHECK_EQUAL(0, symlink(outside, path));
        snprintf(path, sizeof(path), "%s/direct", root);
        char target[PATH_MAX];
        snprintf(target, sizeof(target), "%s/marker", outside);
        CHECK_EQUAL(0, symlink(target, path));
        snprintf(path, sizeof(path), "%s/marker", vhPrivate);
        CHECK_EQUAL(0, writeTestFile(path, "vhost private\n"));
        snprintf(path, sizeof(path), "%s/vh-link", root);
        CHECK_EQUAL(0, symlink(vhPrivate, path));
        snprintf(path, sizeof(path), "%s/vh-relative", root);
        CHECK_EQUAL(0, symlink("../vh-private", path));
        snprintf(path, sizeof(path), "%s/escape-relative", root);
        CHECK_EQUAL(0, symlink("../../vh-escape", path));
        snprintf(path, sizeof(path), "%s/marker", prefixOutside);
        CHECK_EQUAL(0, writeTestFile(path, "prefix outside\n"));
        snprintf(path, sizeof(path), "%s/prefix-link", root);
        CHECK_EQUAL(0, symlink(prefixOutside, path));

        snprintf(path, sizeof(path), "%s/swap", root);
        CHECK_EQUAL(0, mkdir(path, 0700));
        snprintf(path, sizeof(path), "%s/swap/marker", root);
        CHECK_EQUAL(0, writeTestFile(path, "inside\n"));

        snprintf(path, sizeof(path), "%s/inside", root);
        CHECK_EQUAL(0, mkdir(path, 0700));
        snprintf(path, sizeof(path), "%s/inside/marker", root);
        CHECK_EQUAL(0, writeTestFile(path, "inside\n"));
        snprintf(path, sizeof(path), "%s/inside-link", root);
        CHECK_EQUAL(0, symlink("inside", path));
        snprintf(path, sizeof(path), "%s/inside-absolute", root);
        char insideTarget[PATH_MAX];
        snprintf(insideTarget, sizeof(insideTarget), "%s/inside", root);
        CHECK_EQUAL(0, symlink(insideTarget, path));
        snprintf(path, sizeof(path), "%s/marker", imageDir);
        CHECK_EQUAL(0, writeTestFile(path, "image\n"));
        snprintf(path, sizeof(path), "%s/to-img", staticDir);
        CHECK_EQUAL(0, symlink("../img", path));

        char docRoot[PATH_MAX];
        char vhRoot[PATH_MAX];
        snprintf(docRoot, sizeof(docRoot), "%s/", trustedRoot);
        snprintf(vhRoot, sizeof(vhRoot), "%s/", vhDir);
        TestHttpMimeScope mimeScope;
        HttpVHost vhost("auto-context-symlink-test");
        CHECK_EQUAL(0, vhost.setDocRoot(docRoot));
        vhost.setVhRoot(vhRoot);
        CHECK_EQUAL(0, vhost.getRootContext().initMIME());
        CHECK(vhost.addContext("/", HandlerType::HT_NULL,
                               docRoot, NULL, 1) != NULL);
        char staticRoot[PATH_MAX];
        snprintf(staticRoot, sizeof(staticRoot), "%sstatic/", docRoot);
        CHECK(vhost.addContext("/static/", HandlerType::HT_NULL,
                               staticRoot, NULL, 1) != NULL);
        vhost.contextInherit();
        vhost.followSymLink(LS_NEVER_FOLLOW);
        vhost.restrained(1);

        //The configured document root is trusted even when it is a symlink.
        CHECK_EQUAL(0, processStaticPath(vhost, "/regular"));
        //A directory link is checked on both its first and cached requests.
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/link/marker"));
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/link/marker"));
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/direct"));

        CHECK_EQUAL(0, processStaticPath(vhost, "/swap/marker"));
        snprintf(path, sizeof(path), "%s/swap/marker", root);
        CHECK_EQUAL(0, unlink(path));
        snprintf(path, sizeof(path), "%s/swap", root);
        CHECK_EQUAL(0, rmdir(path));
        CHECK_EQUAL(0, symlink(outside, path));
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/swap/marker"));

        vhost.followSymLink(LS_ALWAYS_FOLLOW);
        //A restrained vhost may link anywhere under its vhost root, but not
        //beyond it, including to a sibling whose name has it as a prefix.
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/link/marker"));
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/direct"));
        CHECK_EQUAL(0, processStaticPath(vhost, "/vh-link/marker"));
        CHECK_EQUAL(0, processStaticPath(vhost, "/vh-link/marker"));
        CHECK_EQUAL(0, processStaticPath(vhost, "/vh-relative/marker"));
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/escape-relative/marker"));
        CHECK_EQUAL(SC_403, processStaticPath(vhost, "/prefix-link/marker"));
        CHECK_EQUAL(0, processStaticPath(vhost, "/inside-link/marker"));
        CHECK_EQUAL(0, processStaticPath(vhost, "/inside-absolute/marker"));

        vhost.followSymLink(LS_FOLLOW_OWNER);
        //Absolute links beneath the document root require the checked-open
        //fallback because RESOLVE_BENEATH reports EXDEV for them.
        CHECK_EQUAL(0, processStaticPath(vhost, "/inside-absolute/marker"));
        //An explicit context is not a narrower trust boundary than the
        //document root used by the pathname check.
        CHECK_EQUAL(0, processStaticPath(vhost, "/static/to-img/marker"));

        snprintf(path, sizeof(path), "%s/to-img", staticDir);
        unlink(path);
        snprintf(path, sizeof(path), "%s/marker", imageDir);
        unlink(path);
        snprintf(path, sizeof(path), "%s/inside-absolute", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/inside-link", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/inside/marker", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/inside", root);
        rmdir(path);
        snprintf(path, sizeof(path), "%s/swap", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/direct", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/link", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/vh-link", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/vh-relative", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/escape-relative", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/prefix-link", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/regular", root);
        unlink(path);
        snprintf(path, sizeof(path), "%s/marker", outside);
        unlink(path);
        snprintf(path, sizeof(path), "%s/marker", vhPrivate);
        unlink(path);
        snprintf(path, sizeof(path), "%s/marker", prefixOutside);
        unlink(path);
        unlink(trustedRoot);
        rmdir(vhPrivate);
        rmdir(prefixOutside);
        rmdir(staticDir);
        rmdir(imageDir);
        rmdir(outside);
        rmdir(root);
        rmdir(vhDir);
        rmdir(base);
    }


    TEST(HttpReqTest_directoryIndexOpenIsBoundToCheckedFile)
    {
        char base[] = "/tmp/ols-dirindex-open-XXXXXX";
        if (!mkdtemp(base))
        {
            CHECK(false);
            return;
        }

        char root[PATH_MAX];
        char requestDir[PATH_MAX];
        char pivot[PATH_MAX];
        char pivotLink[PATH_MAX];
        char outside[PATH_MAX];
        char path[PATH_MAX];
        snprintf(root, sizeof(root), "%s/root", base);
        snprintf(requestDir, sizeof(requestDir), "%s/request", root);
        snprintf(pivot, sizeof(pivot), "%s/pivot", requestDir);
        snprintf(pivotLink, sizeof(pivotLink), "%s/pivot-link", requestDir);
        snprintf(outside, sizeof(outside), "%s/outside", base);
        CHECK_EQUAL(0, mkdir(root, 0700));
        CHECK_EQUAL(0, mkdir(requestDir, 0700));
        CHECK_EQUAL(0, mkdir(pivot, 0700));
        CHECK_EQUAL(0, mkdir(outside, 0700));

        snprintf(path, sizeof(path), "%s/marker", pivot);
        CHECK_EQUAL(0, writeTestFile(path, "inside\n"));
        snprintf(path, sizeof(path), "%s/marker", outside);
        CHECK_EQUAL(0, writeTestFile(path, "outside\n"));
        CHECK_EQUAL(0, symlink(outside, pivotLink));

        char docRoot[PATH_MAX];
        snprintf(docRoot, sizeof(docRoot), "%s/", root);
        TestHttpMimeScope mimeScope;
        HttpVHost vhost("directory-index-open-test");
        CHECK_EQUAL(0, vhost.setDocRoot(docRoot));
        vhost.setVhRoot(docRoot);
        CHECK_EQUAL(0, vhost.getRootContext().initMIME());
        HttpContext *context = vhost.addContext("/", HandlerType::HT_NULL,
                                                docRoot, NULL, 1);
        CHECK(context != NULL);
        if (context)
            context->addDirIndexes("pivot/marker");
        vhost.contextInherit();
        vhost.followSymLink(LS_ALWAYS_FOLLOW);
        vhost.restrained(1);

        int fd = -1;
        CHECK_EQUAL(0, processStaticPathFd(vhost, "/request/", &fd));
        CHECK(fd != -1);
        if (fd != -1)
        {
            char data[16];
            int len = read(fd, data, sizeof(data));
            CHECK_EQUAL(7, len);
            CHECK(memcmp(data, "inside\n", 7) == 0);
            close(fd);
        }

#if defined(__linux__) && defined(SYS_renameat2)
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif
        pid_t child = fork();
        CHECK(child != -1);
        if (child == 0)
        {
            for (;;)
                syscall(SYS_renameat2, AT_FDCWD, pivot, AT_FDCWD, pivotLink,
                        RENAME_EXCHANGE);
        }
        if (child > 0)
        {
            int badFile = 0;
            int opened = 0;
            for (int i = 0; i < 100; ++i)
            {
                fd = -1;
                int ret = processStaticPathFd(vhost, "/request/", &fd);
                if (ret == 0)
                {
                    ++opened;
                    char data[16];
                    int len = fd == -1 ? -1 : read(fd, data, sizeof(data));
                    if (len != 7 || memcmp(data, "inside\n", 7) != 0)
                        badFile = 1;
                    if (fd != -1)
                        close(fd);
                }
                else
                    CHECK(ret == SC_403 || ret == SC_404);
            }
            kill(child, SIGTERM);
            waitpid(child, NULL, 0);
            CHECK(opened > 0);
            CHECK_EQUAL(0, badFile);
        }
#endif

        struct stat st;
        const char *safeDir;
        const char *linkPath;
        CHECK_EQUAL(0, lstat(pivot, &st));
        if (S_ISDIR(st.st_mode))
        {
            safeDir = pivot;
            linkPath = pivotLink;
        }
        else
        {
            safeDir = pivotLink;
            linkPath = pivot;
        }
        snprintf(path, sizeof(path), "%s/marker", safeDir);
        unlink(path);
        rmdir(safeDir);
        unlink(linkPath);
        snprintf(path, sizeof(path), "%s/marker", outside);
        unlink(path);
        rmdir(outside);
        rmdir(requestDir);
        rmdir(root);
        rmdir(base);
    }
}


#endif
