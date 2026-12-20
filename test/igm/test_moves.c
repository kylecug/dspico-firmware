// PC test of the moves of the reader as the firmware does them: the text is read through a window of 1024 bytes that is
// filled the way FatFs fills it (a part of the first sector, then whole sectors straight into the buffer), and every
// kind of move is run, in a fixed order and 200 jumps. It checks that the layout always ends, that the place stays
// inside the text, and counts the reads of whole sectors that would go to a buffer that is not on a 4 byte boundary
// (the firmware sends those through a buffer of its own, see diskio.cpp: the sd card driver faults on them).
// usage: test_moves font.fnt text.txt
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/igm/igmText.h"

#define WINDOW_SIZE 1024

static uint8_t* gText;
static uint32_t gLen;
static uint8_t gWindow[WINDOW_SIZE] __attribute__((aligned(4)));
static uint32_t gWindowOffset, gWindowLength;
static unsigned gRefills, gUnalignedDirect, gGetbCalls;

// what f_read does: the bytes up to the end of the first sector come from the cache, the whole sectors that follow are
// read straight into the destination (the address that matters for the card driver)
static void fake_f_read(uint32_t base, uint8_t* dst, uint32_t want, uint32_t* got)
{
    uint32_t n = want;
    if (base + n > gLen)
        n = base > gLen ? 0 : gLen - base;
    uint32_t done = 0, pos = base;
    while (done < n)
    {
        if (pos % 512 == 0 && n - done >= 512)
        {
            if (((uintptr_t)(dst + done) & 3) != 0)
                gUnalignedDirect++;
            memcpy(dst + done, gText + pos, 512);
            done += 512; pos += 512;
        }
        else
        {
            uint32_t part = 512 - pos % 512;
            if (part > n - done) part = n - done;
            memcpy(dst + done, gText + pos, part);
            done += part; pos += part;
        }
    }
    *got = n;
}

// the same as getByte in ntrCardRomGameIgmView.cpp
static int getb(void* ctx, uint32_t off)
{
    (void)ctx;
    gGetbCalls++;
    if (off - gWindowOffset >= gWindowLength)
    {
        const uint32_t back = off < gWindowOffset ? WINDOW_SIZE - 128 : 128;
        const uint32_t base = off > back ? off - back : 0;
        uint32_t read = 0;
        fake_f_read(base, gWindow, WINDOW_SIZE, &read);
        gWindowOffset = base;
        gWindowLength = read;
        gRefills++;
        if (off - gWindowOffset >= gWindowLength)
            return 0;
    }
    return gWindow[off - gWindowOffset];
}

static uint8_t* load(const char* p, size_t* n)
{
    FILE* f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END); *n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) exit(1);
    fclose(f);
    return b;
}

static igm_font_t gFont;
static igm_src_t gSrc;
static uint32_t gStart, gTop;
static igm_view_t gView;
static uint8_t gPage[IGM_PAGE_BYTES];
static unsigned gFails;

static uint32_t prevLine(uint32_t off)
{
    const uint32_t p = igm_prev_line(&gFont, &gSrc, off, IGM_TEXT_W);
    return p < gStart ? gStart : p;
}

// the same as doMove in ntrCardRomGameIgmView.cpp
static void move(uint32_t m, uint32_t arg)
{
    const uint32_t len = gSrc.len;
    const uint32_t step = (len - gStart) / 10 ? (len - gStart) / 10 : 1;
    switch (m)
    {
        case 1: if (gView.next < len && IGM_ROWS > 1) gTop = gView.line_start[1]; break;
        case 2: if (gTop > gStart) gTop = prevLine(gTop); break;
        case 3: if (gView.next < len) gTop = gView.next; break;
        case 4: for (uint32_t i = 0; i < IGM_ROWS && gTop > gStart; i++) gTop = prevLine(gTop); break;
        case 5: gTop = gStart; break;
        case 6: { uint32_t t = len; for (uint32_t i = 0; i < IGM_ROWS && t > gStart; i++) t = prevLine(t); gTop = t; break; }
        case 7: case 9: case 10:
        {
            uint32_t t;
            if (m == 7) t = gStart + (uint32_t)(((uint64_t)(len - gStart) * (arg > 100 ? 100 : arg)) / 100);
            else if (m == 9) t = gTop > gStart + step ? gTop - step : gStart;
            else t = gTop + step < len ? gTop + step : (len ? len - 1 : 0);
            t = igm_para_start(&gSrc, t, 4096);
            gTop = t > gStart ? t : gStart;
            break;
        }
        default: break;
    }
    igm_draw_view(&gFont, &gSrc, gStart, gTop, "test.txt", gPage, &gView);
    if (gTop < gStart || gTop > len) { printf("FAIL top %u out of the text (move %u)\n", gTop, m); gFails++; }
    if (gView.next < gTop) { printf("FAIL next %u before top %u (move %u)\n", gView.next, gTop, m); gFails++; }
}

int main(int argc, char** argv)
{
    if (argc < 3) { puts("usage: test_moves font.fnt text.txt"); return 2; }
    size_t fs, ts;
    uint8_t* fb = load(argv[1], &fs);
    gText = load(argv[2], &ts);
    gLen = (uint32_t)ts;
    if (!igm_font_open(&gFont, fb, fs)) { puts("bad font"); return 1; }
    gSrc.getb = getb; gSrc.ctx = NULL; gSrc.len = gLen;
    gStart = (ts >= 3 && gText[0] == 0xEF && gText[1] == 0xBB && gText[2] == 0xBF) ? 3 : 0;
    gTop = gStart;
    igm_draw_view(&gFont, &gSrc, gStart, gTop, "test.txt", gPage, &gView);

    static const unsigned char seq[][2] = {{1, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {3, 0}, {4, 0}, {10, 0},
        {9, 0}, {10, 0}, {10, 0}, {9, 0}, {7, 0}, {7, 7}, {7, 53}, {7, 99}, {7, 100}, {6, 0}, {4, 0}, {2, 0}, {5, 0}, {0, 0}};
    for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++)
        move(seq[i][0], seq[i][1]);
    uint32_t rng = 0x1234567;
    static const unsigned char kinds[] = {7, 9, 10, 3, 4, 2, 1, 6, 5, 9, 10};
    for (unsigned i = 0; i < 200; i++)
    {
        rng = rng * 1664525u + 1013904223u;
        const unsigned k = kinds[(rng >> 8) % sizeof(kinds)];
        rng = rng * 1664525u + 1013904223u;
        move(k, k == 7 ? (rng >> 8) % 101 : 0);
    }
    printf("%u moves, %u window refills, %u reads of whole sectors to an unaligned buffer, %u failures\n",
        (unsigned)(sizeof(seq) / sizeof(seq[0]) + 200), gRefills, gUnalignedDirect, gFails);
    return gFails != 0;
}
