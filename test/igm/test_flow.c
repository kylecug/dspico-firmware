// PC test of the reader of the in-game menu: test_flow font.fnt text.txt [top] [lines-to-scroll]
// Prints the screen as it would be drawn, and checks the moves (down, up, a screen, back).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/igm/igmText.h"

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
static int getb(void* ctx, uint32_t off) { return ((uint8_t*)ctx)[off]; }

static void dump(const uint8_t* page)
{
    for (int y = 0; y < IGM_PAGE_H; y++)
    {
        for (int x = 0; x < IGM_PAGE_W; x++)
        {
            const uint8_t* p = page + ((y >> 3) * 32 + (x >> 3)) * 32 + (y & 7) * 4 + ((x & 7) >> 1);
            int v = (x & 1) ? (*p >> 4) : (*p & 15);
            putchar(v ? '#' : '.');
        }
        putchar('\n');
    }
}

int main(int argc, char** argv)
{
    size_t fs, ts;
    uint8_t* fb = load(argv[1], &fs);
    uint8_t* tx = load(argv[2], &ts);
    igm_font_t font;
    if (!igm_font_open(&font, fb, fs)) { puts("bad font"); return 1; }
    igm_src_t src = { getb, tx, (uint32_t)ts };
    uint32_t start = (ts >= 3 && tx[0] == 0xEF && tx[1] == 0xBB && tx[2] == 0xBF) ? 3 : 0;
    uint32_t top = argc > 3 ? (uint32_t)atoi(argv[3]) : start;
    static uint8_t page[IGM_PAGE_BYTES];
    igm_view_t v;
    igm_draw_view(&font, &src, start, top, "walkthrough.txt", page, &v);
    if (argc > 4) dump(page);
    printf("rows %d, top %u, next %u, percent %u\n", IGM_ROWS, top, v.next, v.percent);

    // down and up again must come back to where it was, line by line, over the whole text
    char line[IGM_LINE_MAX];
    uint32_t p = start, n = 0, bad = 0;
    while (p < src.len)
    {
        uint32_t q = igm_txt_line(&font, &src, p, IGM_TEXT_W, line);
        if (q <= p) { printf("no progress at %u\n", p); return 1; }
        uint32_t back = igm_prev_line(&font, &src, q, IGM_TEXT_W);
        if (back < start) back = start; // as guide_prev of SuperFW does
        if (back != p) { if (bad++ < 5) printf("prev_line(%u) = %u, expected %u\n", q, back, p); }
        p = q; n++;
    }
    printf("%u lines, %u prev_line mismatches\n", n, bad);
    return bad != 0;
}
