#include "igmText.h"
#include <string.h>

int igm_font_open(igm_font_t* f, const uint8_t* blob, size_t size)
{
    if (size < 12 || memcmp(blob, "IGF1", 4) != 0) return 0;
    uint32_t count, dataOff;
    memcpy(&count, blob + 4, 4);
    memcpy(&dataOff, blob + 8, 4);
    if (dataOff > size || 12 + (size_t)count * 6 != dataOff) return 0;
    f->blob = blob;
    f->count = count;
    f->cps = (const uint16_t*)(blob + 12);
    f->offs = (const uint32_t*)(blob + 12 + (size_t)count * 2);
    f->data = blob + dataOff;
    return 1;
}

// the width, and the 12 rows with the leftmost pixel at bit 15; 0 when the font has no such character
static int glyph(const igm_font_t* f, uint32_t cp, uint16_t rows[12])
{
    if (cp > 0xFFFF) return 0;
    uint32_t lo = 0, hi = f->count;
    while (lo < hi)
    {
        uint32_t mid = (lo + hi) / 2;
        uint16_t c = f->cps[mid];
        if (c == cp)
        {
            const uint8_t* g = f->data + f->offs[mid];
            int w = g[0];
            if (rows)
                for (int r = 0; r < 12; r++)
                    rows[r] = w <= 8 ? (uint16_t)(g[1 + r] << 8) : (uint16_t)((g[1 + r * 2] << 8) | g[2 + r * 2]);
            return w;
        }
        if (c < cp) lo = mid + 1; else hi = mid;
    }
    return 0;
}

// the character at s: its code (U+FFFD for a bad sequence) and its length in bytes (at least 1)
static uint32_t decode(const uint8_t* s, uint32_t* cp)
{
    uint8_t b = s[0];
    if (b < 0x80) { *cp = b; return 1; }
    uint32_t n = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 0;
    if (n == 0) { *cp = 0xFFFD; return 1; }
    uint32_t c = b & (0xFF >> (n + 1));
    for (uint32_t k = 1; k < n; k++)
    {
        if ((s[k] & 0xC0) != 0x80) { *cp = 0xFFFD; return 1; }
        c = (c << 6) | (s[k] & 0x3F);
    }
    *cp = c;
    return n;
}

uint32_t igm_char_width(const igm_font_t* f, const char* s)
{
    uint32_t cp;
    decode((const uint8_t*)s, &cp);
    int w = glyph(f, cp, NULL);
    if (!w) w = glyph(f, '?', NULL);
    return (uint32_t)w;
}

// how many bytes of s fit in maxw pixels (font_width_cap)
static uint32_t width_cap(const igm_font_t* f, const char* s, uint32_t maxw)
{
    uint32_t w = 0, i = 0;
    while (s[i])
    {
        uint32_t cp;
        uint32_t n = decode((const uint8_t*)s + i, &cp);
        uint32_t cw = igm_char_width(f, s + i);
        if (w + cw > maxw) break;
        w += cw;
        i += n;
    }
    return i;
}

// Length of the UTF-8 sequence at off, 0 when it is not valid (or cut by the end)
static uint32_t seq_len(const igm_src_t* s, uint32_t off, int c)
{
    uint32_t l = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (!l || (l == 2 && c < 0xC2) || off + l > s->len) return 0;
    for (uint32_t k = 1; k < l; k++)
        if ((s->getb(s->ctx, off + k) & 0xC0) != 0x80) return 0;
    return l;
}

static int is_word(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '\'' || c == '-' || c == '_';
}

uint32_t igm_txt_line(const igm_font_t* f, const igm_src_t* s, uint32_t off, uint32_t maxw, char* out)
{
    static uint8_t map[IGM_LINE_MAX];   // source offset (from off) of each output byte (static: the stack is small)
    uint32_t n = 0, p = off;

    while (p < s->len && n + 4 < IGM_LINE_MAX && p - off < 250)
    {
        int c = s->getb(s->ctx, p);
        if (c == '\n') break;
        if (c == '\r' || c == 0) { p++; continue; }
        uint32_t l = seq_len(s, p, c);
        if (!l)
        {
            map[n] = (uint8_t)(p - off);
            out[n++] = '?';
            p++;
            continue;
        }
        for (uint32_t k = 0; k < l; k++)
        {
            map[n] = (uint8_t)(p - off);
            out[n++] = k ? (char)s->getb(s->ctx, p + k) : (char)(c == '\t' ? ' ' : c);
        }
        p += l;
    }
    out[n] = 0;

    uint32_t fit = width_cap(f, out, maxw);
    if (fit >= n)
    {
        // the rest of the paragraph fits: the next line starts after the line break
        if (p < s->len && s->getb(s->ctx, p) == '\n') p++;
        return p;
    }
    if (!fit)
    {
        // a character wider than the line goes alone
        uint32_t cp;
        fit = decode((const uint8_t*)out, &cp);
        if (fit > n) fit = n;
    }
    // do not split words of latin text: break at the last space instead (if there is one)
    if (is_word(out[fit]) && is_word(out[fit - 1]))
    {
        uint32_t k = fit;
        while (k > 0 && out[k - 1] != ' ') k--;
        if (k > 0) fit = k;
    }
    uint32_t next = off + map[fit];
    // a wrapped line does not start with the space it was broken at
    if (out[fit] == ' ') next++;
    out[fit] = 0;
    return next;
}

uint32_t igm_para_start(const igm_src_t* s, uint32_t off, uint32_t limit)
{
    uint32_t stop = off > limit ? off - limit : 0;
    uint32_t p = off;
    while (p > stop && s->getb(s->ctx, p - 1) != '\n') p--;
    while (p < off && (s->getb(s->ctx, p) & 0xC0) == 0x80) p++;
    return p;
}

uint32_t igm_prev_line(const igm_font_t* f, const igm_src_t* s, uint32_t off, uint32_t maxw)
{
    if (!off) return 0;
    static char tmp[IGM_LINE_MAX]; // static: the stack of the firmware is small
    uint32_t p = igm_para_start(s, off - 1, 4096), prev = p;
    while (p < off)
    {
        prev = p;
        uint32_t q = igm_txt_line(f, s, p, maxw, tmp);
        if (q <= p) break;
        p = q;
    }
    return prev;
}

uint32_t igm_percent(uint32_t pos, uint32_t span)
{
    if (!span) return 0;
    return span < 40000000u ? pos * 100 / span : pos / (span / 100);
}

static void setpx(uint8_t* page, int x, int y)
{
    if (x < 0 || y < 0 || x >= IGM_PAGE_W || y >= IGM_PAGE_H) return;
    uint8_t* p = page + ((y >> 3) * 32 + (x >> 3)) * 32 + (y & 7) * 4 + ((x & 7) >> 1);
    *p |= (x & 1) ? 0xF0 : 0x0F;
}

// draws s at (x, y), not further than x + maxw; returns the width drawn
static uint32_t draw_text(const igm_font_t* f, uint8_t* page, const char* s, int x, int y, uint32_t maxw)
{
    uint32_t w0 = 0;
    for (uint32_t i = 0; s[i];)
    {
        uint32_t cp;
        uint32_t n = decode((const uint8_t*)s + i, &cp);
        uint16_t rows[12];
        int w = glyph(f, cp, rows);
        if (!w) { w = glyph(f, '?', rows); }
        i += n;
        if (!w) continue;
        if (w0 + (uint32_t)w > maxw) break;
        for (int r = 0; r < 12; r++)
            for (int c = 0; c < w; c++)
                if (rows[r] & (0x8000 >> c)) setpx(page, x + (int)w0 + c, y + r);
        w0 += (uint32_t)w;
    }
    return w0;
}

static uint32_t text_width(const igm_font_t* f, const char* s)
{
    uint32_t w = 0;
    for (uint32_t i = 0; s[i];)
    {
        uint32_t cp;
        w += igm_char_width(f, s + i);
        i += decode((const uint8_t*)s + i, &cp);
    }
    return w;
}

void igm_draw_view(const igm_font_t* f, const igm_src_t* s, uint32_t start, uint32_t top, const char* name,
                   uint8_t* page, igm_view_t* view)
{
    memset(page, 0, IGM_PAGE_BYTES);
    static char line[IGM_LINE_MAX]; // static: the stack of the firmware is small
    uint32_t p = top;
    for (uint32_t i = 0; i < IGM_ROWS; i++)
    {
        view->line_start[i] = p;
        if (p < s->len)
        {
            p = igm_txt_line(f, s, p, IGM_TEXT_W, line);
            draw_text(f, page, line, IGM_TEXT_X, IGM_TEXT_TOP + (int)i * IGM_ROW_H + 1, IGM_TEXT_W);
        }
    }
    view->next = p;
    uint32_t span = s->len > start ? s->len - start : 1;
    uint32_t pc = igm_percent(top - start, span);
    view->percent = pc;

    char pct[8];
    int k = 0;
    if (pc >= 100) pct[k++] = (char)('0' + pc / 100);
    if (pc >= 10) pct[k++] = (char)('0' + pc / 10 % 10);
    pct[k++] = (char)('0' + pc % 10);
    pct[k++] = '%';
    pct[k] = 0;
    uint32_t pw = text_width(f, pct);
    draw_text(f, page, name, IGM_TEXT_X, 1, IGM_PAGE_W - IGM_TEXT_X - 10 - pw - IGM_TEXT_X);
    draw_text(f, page, pct, IGM_PAGE_W - IGM_TEXT_X - (int)pw, 1, pw);
    for (int x = 4; x < IGM_PAGE_W - 4; x++) setpx(page, x, 15);
}
