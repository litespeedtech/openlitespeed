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

#include <http/moov.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum FixtureKind
{
    CONSTANT_SAMPLES,
    VARIABLE_SAMPLES,
    EXTRA_SAMPLE_SIZE_BYTES,
    EXCESS_SAMPLE_COUNT
};

struct Fixture
{
    unsigned char data[12288];
    size_t size;
    int valid;
};

static void write32(unsigned char *dst, uint32_t value)
{
    dst[0] = value >> 24;
    dst[1] = value >> 16;
    dst[2] = value >> 8;
    dst[3] = value;
}

static uint32_t read32(const unsigned char *src)
{
    return ((uint32_t)src[0] << 24) | ((uint32_t)src[1] << 16)
           | ((uint32_t)src[2] << 8) | src[3];
}

static void appendZeros(Fixture *fixture, size_t size)
{
    if (!fixture->valid || size > sizeof(fixture->data) - fixture->size)
    {
        fixture->valid = 0;
        return;
    }
    memset(fixture->data + fixture->size, 0, size);
    fixture->size += size;
}

static void append32(Fixture *fixture, uint32_t value)
{
    size_t at = fixture->size;
    appendZeros(fixture, 4);
    if (fixture->valid)
        write32(fixture->data + at, value);
}

static size_t beginBox(Fixture *fixture, const char *type)
{
    size_t at = fixture->size;
    appendZeros(fixture, 8);
    if (fixture->valid)
        memcpy(fixture->data + at + 4, type, 4);
    return at;
}

static void endBox(Fixture *fixture, size_t at)
{
    if (fixture->valid)
        write32(fixture->data + at, fixture->size - at);
}

static void buildFixture(Fixture *fixture, FixtureKind kind)
{
    fixture->size = 0;
    fixture->valid = 1;
    uint32_t chunks = kind == EXCESS_SAMPLE_COUNT ? 50 : 10;
    size_t box = beginBox(fixture, "ftyp");
    appendZeros(fixture, 16);
    endBox(fixture, box);

    box = beginBox(fixture, "mdat");
    appendZeros(fixture, 4096);
    endBox(fixture, box);

    size_t moov = beginBox(fixture, "moov");
    box = beginBox(fixture, "mvhd");
    appendZeros(fixture, 100);
    if (fixture->valid)
    {
        write32(fixture->data + box + 20,
                kind == EXCESS_SAMPLE_COUNT ? 1 : 1000);
        write32(fixture->data + box + 24,
                kind == EXCESS_SAMPLE_COUNT ? UINT32_MAX : 10000);
    }
    endBox(fixture, box);

    size_t trak = beginBox(fixture, "trak");
    box = beginBox(fixture, "tkhd");
    appendZeros(fixture, 104);
    if (fixture->valid)
        write32(fixture->data + box + 28, 10000);
    endBox(fixture, box);

    size_t mdia = beginBox(fixture, "mdia");
    box = beginBox(fixture, "mdhd");
    appendZeros(fixture, 36);
    if (fixture->valid)
    {
        write32(fixture->data + box + 20,
                kind == EXCESS_SAMPLE_COUNT ? 2 : 1000);
        write32(fixture->data + box + 24, 10000);
    }
    endBox(fixture, box);

    size_t minf = beginBox(fixture, "minf");
    size_t stbl = beginBox(fixture, "stbl");
    box = beginBox(fixture, "stsd");
    appendZeros(fixture, 8);
    endBox(fixture, box);

    box = beginBox(fixture, "stts");
    append32(fixture, 0);
    if (kind == EXCESS_SAMPLE_COUNT)
    {
        append32(fixture, 2);
        append32(fixture, UINT32_MAX);
        append32(fixture, 1);
        append32(fixture, 11);
        append32(fixture, 1);
    }
    else
    {
        append32(fixture, 1);
        append32(fixture, 10);
        append32(fixture, 1000);
    }
    endBox(fixture, box);

    box = beginBox(fixture, "stco");
    append32(fixture, 0);
    append32(fixture, chunks);
    for (uint32_t i = 0; i < chunks; ++i)
    {
        uint32_t offset = 32 + i;
        if (kind == EXCESS_SAMPLE_COUNT && i == 10)
            offset = 3000;
        if (kind == EXCESS_SAMPLE_COUNT && i == 35)
            offset = 100;
        append32(fixture, offset);
    }
    endBox(fixture, box);

    box = beginBox(fixture, "stsz");
    append32(fixture, 0);
    append32(fixture, kind == VARIABLE_SAMPLES ? 0 : 1);
    append32(fixture, chunks);
    if (kind == VARIABLE_SAMPLES)
    {
        for (uint32_t i = 0; i < chunks; ++i)
            append32(fixture, 1);
    }
    if (kind == EXTRA_SAMPLE_SIZE_BYTES)
        appendZeros(fixture, 4096);
    endBox(fixture, box);

    box = beginBox(fixture, "stsc");
    append32(fixture, 0);
    append32(fixture, 1);
    append32(fixture, 1);
    append32(fixture, 1);
    append32(fixture, 1);
    endBox(fixture, box);
    endBox(fixture, stbl);
    endBox(fixture, minf);
    endBox(fixture, mdia);
    endBox(fixture, trak);
    endBox(fixture, moov);
}

static int checkFixture(FixtureKind kind, int expectedValid)
{
    Fixture fixture;
    buildFixture(&fixture, kind);
    if (!fixture.valid)
        return 0;
    FILE *file = tmpfile();
    if (!file)
        return 0;
    int ok = fwrite(fixture.data, 1, fixture.size, file) == fixture.size
             && fflush(file) == 0;
    unsigned char *mini = NULL;
    uint32_t miniSize = 0;
    int result = ok ? get_mini_moov(fileno(file), &mini, &miniSize) : -1;
    if ((result == 1) != expectedValid)
        ok = 0;
    if (result == 1 && expectedValid)
    {
        moov_data_t data;
        memset(&data, 0, sizeof(data));
        data.remaining_bytes = 1;
        int sawSampleSize = 0;
        int steps = 0;
        do
        {
            result = get_moov(fileno(file), 2.0f, 0, &data, mini, miniSize);
            if (result < 0 || ++steps > 8)
            {
                ok = 0;
                break;
            }
            if (data.is_mem)
            {
                const unsigned char *bytes = (const unsigned char *)data.mem.buffer;
                for (uint32_t i = 4; i + 16 <= data.mem.buf_size; ++i)
                {
                    if (memcmp(bytes + i, "stsz", 4) == 0)
                    {
                        sawSampleSize = 1;
                        if (read32(bytes + i + 12) != 9)
                            ok = 0;
                    }
                }
                free(data.mem.buffer);
            }
        }
        while (result == 0 && ok);
        if (!sawSampleSize || result != 1)
            ok = 0;
    }
    free(mini);
    fclose(file);
    return ok;
}

int main()
{
    if (!checkFixture(CONSTANT_SAMPLES, 1))
    {
        fprintf(stderr, "constant sample table failed\n");
        return 1;
    }
    if (!checkFixture(VARIABLE_SAMPLES, 1))
    {
        fprintf(stderr, "variable sample table failed\n");
        return 1;
    }
    if (!checkFixture(EXTRA_SAMPLE_SIZE_BYTES, 0))
    {
        fprintf(stderr, "extra sample-size data was accepted\n");
        return 1;
    }
    if (!checkFixture(EXCESS_SAMPLE_COUNT, 0))
    {
        fprintf(stderr, "excess sample count was accepted\n");
        return 1;
    }
    return 0;
}
