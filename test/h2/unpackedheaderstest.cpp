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
#ifdef RUN_TEST

#include <h2/unpackedheaders.h>
#include "unittest-cpp/UnitTest++.h"

#include <string.h>


static lsxpack_err_code processHeader(UpkdHdrBuilder &builder,
                                      const char *name, unsigned name_len,
                                      const char *val, unsigned val_len)
{
    lsxpack_header *hdr = builder.prepareDecode(NULL,
                                                name_len + val_len + 4);
    CHECK(hdr != NULL);
    if (hdr == NULL)
        return LSXPACK_ERR_NOMEM;

    char *buf = hdr->buf;
    unsigned off = hdr->name_offset;
    memcpy(buf + off, name, name_len);
    memcpy(buf + off + name_len, ": ", 2);
    memcpy(buf + off + name_len + 2, val, val_len);
    memcpy(buf + off + name_len + 2 + val_len, "\r\n", 2);

    lsxpack_header_set_offset2(hdr, buf, off, name_len,
                               off + name_len + 2, val_len);
    return builder.process(hdr);
}


static void addRequiredPseudoHeaders(UpkdHdrBuilder &builder)
{
    CHECK(LSXPACK_OK == processHeader(builder, ":method", 7, "GET", 3));
    CHECK(LSXPACK_OK == processHeader(builder, ":scheme", 7, "https", 5));
    CHECK(LSXPACK_OK == processHeader(builder, ":authority", 10,
                                      "example.com", 11));
    CHECK(LSXPACK_OK == processHeader(builder, ":path", 5, "/", 1));
}


static lsxpack_err_code processRealHeader(const char *name, unsigned name_len,
                                          const char *val, unsigned val_len)
{
    UnpackedHeaders *headers = new UnpackedHeaders();
    UpkdHdrBuilder builder(headers, false);

    addRequiredPseudoHeaders(builder);
    return processHeader(builder, name, name_len, val, val_len);
}


TEST(UnpackedHeadersTest_validFieldNameAndValue)
{
    static const char value[] = { 'a', 'l', 'p', 'h', 'a', '\t',
                                 (char)0x80, };

    CHECK(LSXPACK_OK == processRealHeader("x-test", 6, value,
                                          sizeof(value)));
}


TEST(UnpackedHeadersTest_invalidFieldValues)
{
    static const char method_cr[] = { 'G', 'E', '\r', 'T', };
    static const char path_lf[] = { '/', '\n', 'x', };
    static const char authority_nul[] = { 'e', 'x', '\0', 'a', };
    static const char value_cr[] = { 'a', '\r', 'b', };
    static const char value_lf[] = { 'a', '\n', 'b', };
    static const char value_nul[] = { 'a', '\0', 'b', };
    static const char cookie_lf[] = { 'a', '=', '\n', };
    static const char leading_space[] = { ' ', 'a', };
    static const char trailing_tab[] = { 'a', '\t', };

    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
              processHeader(builder, ":method", 7, method_cr,
                            sizeof(method_cr)));
    }

    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
              processHeader(builder, ":path", 5, path_lf, sizeof(path_lf)));
    }

    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
              processHeader(builder, ":authority", 10, authority_nul,
                            sizeof(authority_nul)));
    }

    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("x-test", 6, value_cr, sizeof(value_cr)));
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("x-test", 6, value_lf, sizeof(value_lf)));
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("x-test", 6, value_nul, sizeof(value_nul)));
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("cookie", 6, cookie_lf, sizeof(cookie_lf)));
    CHECK(LSXPACK_OK ==
          processRealHeader("x-test", 6, leading_space,
                            sizeof(leading_space)));
    CHECK(LSXPACK_OK ==
          processRealHeader("x-test", 6, trailing_tab,
                            sizeof(trailing_tab)));
}


TEST(UnpackedHeadersTest_normalizeRegularFieldWhitespace)
{
    for (int qpack = 0; qpack < 2; ++qpack)
    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, qpack);
        addRequiredPseudoHeaders(builder);
        CHECK(LSXPACK_OK == processHeader(builder, "x-test", 6,
                                          " \talpha\t ", 9));
        CHECK(LSXPACK_OK == processHeader(builder, "x-empty", 7, " \t", 2));
        CHECK(LSXPACK_OK == processHeader(builder, "cookie", 6, " a=1 ", 5));
        CHECK(LSXPACK_OK == builder.end());
        const AutoBuf *buf = headers->getBuf();
        CHECK(memmem(buf->begin(), buf->size(), "x-test: alpha\r\n", 15));
        CHECK(memmem(buf->begin(), buf->size(), "x-empty: \r\n", 11));
        CHECK(memmem(buf->begin(), buf->size(), "cookie: a=1\r\n", 13));
    }
}

TEST(UnpackedHeadersTest_rejectFragmentInPath)
{
    UnpackedHeaders *headers = new UnpackedHeaders();
    UpkdHdrBuilder builder(headers, false);
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processHeader(builder, ":path", 5, "/public#private", 15));
}


TEST(UnpackedHeadersTest_requireOriginFormPath)
{
    const char *invalid[] =
    {
        "relative/path", "http://example.com/path"
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER == processHeader(
                  builder, ":path", 5, invalid[i], strlen(invalid[i])));
    }
}


TEST(UnpackedHeadersTest_allowAsteriskFormOnlyForOptions)
{
    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == processHeader(builder, ":path", 5, "*", 1));
        CHECK(LSXPACK_OK == processHeader(builder, ":method", 7,
                                          "OPTIONS", 7));
        CHECK(LSXPACK_OK == processHeader(builder, ":scheme", 7,
                                          "https", 5));
        CHECK(LSXPACK_OK == processHeader(builder, ":authority", 10,
                                          "example.com", 11));
        CHECK(LSXPACK_OK == builder.end());
    }

    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_OK == processHeader(builder, ":method", 7, "GET", 3));
        CHECK(LSXPACK_OK == processHeader(builder, ":scheme", 7,
                                          "https", 5));
        CHECK(LSXPACK_OK == processHeader(builder, ":authority", 10,
                                          "example.com", 11));
        CHECK(LSXPACK_OK == processHeader(builder, ":path", 5, "*", 1));
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER == builder.end());
    }
}


TEST(UnpackedHeadersTest_validateScheme)
{
    const char *invalid[] = { "1https", "ht_tps", "https bad" };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, false);
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER == processHeader(
                  builder, ":scheme", 7, invalid[i], strlen(invalid[i])));
    }
}


TEST(UnpackedHeadersTest_requireMethodPseudoHeader)
{
    UnpackedHeaders *headers = new UnpackedHeaders();
    UpkdHdrBuilder builder(headers, false);

    CHECK(LSXPACK_OK == processHeader(builder, ":scheme", 7, "https", 5));
    CHECK(LSXPACK_OK == processHeader(builder, ":authority", 10,
                                      "example.com", 11));
    CHECK(LSXPACK_OK == processHeader(builder, ":path", 5, "/", 1));
    CHECK(LSXPACK_ERR_INCOMPL_REQ_PSDO_HDR == builder.end());
}


TEST(UnpackedHeadersTest_invalidFieldNames)
{
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER == processRealHeader("", 0, "v", 1));
    CHECK(LSXPACK_ERR_UPPERCASE_HEADER ==
          processRealHeader("X-Test", 6, "v", 1));
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("bad:name", 8, "v", 1));
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("bad name", 8, "v", 1));
    CHECK(LSXPACK_ERR_BAD_REQ_HEADER ==
          processRealHeader("bad@", 4, "v", 1));
}


TEST(UnpackedHeadersTest_rejectConnectionSpecificFields)
{
    const char *names[] =
    {
        "connection", "keep-alive", "proxy-connection", "upgrade",
        "transfer-encoding"
    };
    const char *values[] =
    {
        "close", "timeout=5", "close", "websocket", "gzip"
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        CHECK(LSXPACK_ERR_BAD_REQ_HEADER == processRealHeader(
                  names[i], strlen(names[i]), values[i], strlen(values[i])));

    CHECK(LSXPACK_OK == processRealHeader("te", 2, "trailers", 8));
}


TEST(UnpackedHeadersTest_cumulativeDecodedSizeLimit)
{
    size_t cumulative_size = 0;

    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, true, &cumulative_size, 256);

        addRequiredPseudoHeaders(builder);
        CHECK(LSXPACK_OK == processHeader(builder, "x-test", 6,
                                          "0123456789012345678901234567890123456789",
                                          40));
        CHECK_EQUAL((size_t)255, cumulative_size);
    }

    /* A new QPACK field section for the same stream shares the budget. */
    {
        UnpackedHeaders *headers = new UnpackedHeaders();
        UpkdHdrBuilder builder(headers, true, &cumulative_size, 256);

        CHECK(LSXPACK_ERR_HEADERS_TOO_LARGE ==
              processHeader(builder, ":method", 7, "GET", 3));
        CHECK_EQUAL((size_t)255, cumulative_size);
    }
}


TEST(UnpackedHeadersTest_localCumulativeDecodedSizeLimit)
{
    UnpackedHeaders *headers = new UnpackedHeaders();
    UpkdHdrBuilder builder(headers, true, NULL, 64);

    CHECK(LSXPACK_OK == processHeader(builder, ":method", 7, "GET", 3));
    CHECK_EQUAL((size_t)42, builder.getCumulativeSize());
    CHECK(LSXPACK_ERR_HEADERS_TOO_LARGE ==
          processHeader(builder, "x", 1, "v", 1));
    CHECK_EQUAL((size_t)42, builder.getCumulativeSize());
}


TEST(UnpackedHeadersTest_rejectOverflowingDecodeBufferRequest)
{
    UnpackedHeaders *headers = new UnpackedHeaders();
    UpkdHdrBuilder builder(headers, false);
    lsxpack_header *hdr = builder.prepareDecode(NULL, 0);
    CHECK(hdr != NULL);

    CHECK(builder.prepareDecode(hdr, (size_t)-1) == NULL);
    CHECK(builder.getWorking() == NULL);
}

#endif
