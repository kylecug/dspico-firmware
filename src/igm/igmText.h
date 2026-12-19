#pragma once
// The text reader of the in-game menu, laid out the way the guide of SuperFW's in-game menu is (and the
// reader of the launcher): no pages, the text is a flow of lines around the reading place. Up / down move a
// line, left / right a screen, L / R a tenth of the text. Plain C without any hardware, so it builds and is
// tested on the PC (tools/igmfont/test_flow.c). The rules of the lines follow longge-sc/src/txtview.c.
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IGM_PAGE_W        256
#define IGM_PAGE_H        192
#define IGM_PAGE_TILES    768                        // 32 x 24 tiles of 8 x 8
#define IGM_PAGE_BYTES    (IGM_PAGE_TILES * 32)      // 4 bits per pixel, in the order of the tiles
#define IGM_TEXT_X        6                          // as GUIDE_X / GUIDE_W of SuperFW
#define IGM_TEXT_W        (IGM_PAGE_W - 12)
#define IGM_TEXT_TOP      18                         // the file name line and a rule are above
#define IGM_ROW_H         13                         // the 12 pixel font and a pixel (the launcher's normal spacing)
#define IGM_ROWS          ((IGM_PAGE_H - IGM_TEXT_TOP) / IGM_ROW_H)
#define IGM_LINE_MAX      256                        // TXT_LINE_MAX

typedef struct
{
    const uint8_t* blob;
    uint32_t count;
    const uint16_t* cps;      // sorted
    const uint32_t* offs;
    const uint8_t* data;
} igm_font_t;

/// 0 when the blob is not a font
int igm_font_open(igm_font_t* f, const uint8_t* blob, size_t size);

/// The text, read a byte at a time (the firmware keeps a window of the file in memory).
typedef struct
{
    int (*getb)(void* ctx, uint32_t off);
    void* ctx;
    uint32_t len;
} igm_src_t;

/// Width in pixels of the character at s (UTF-8), 0 when the font has none.
uint32_t igm_char_width(const igm_font_t* f, const char* s);

/// One line of the text from off: the line (UTF-8, zero ended, at most IGM_LINE_MAX bytes) in out, the
/// offset of the next line as the result. Rules of txt_line: a paragraph ends at a line feed, carriage
/// returns are dropped, tabs are spaces, a byte that is not UTF-8 is a '?', latin words are not split.
uint32_t igm_txt_line(const igm_font_t* f, const igm_src_t* s, uint32_t off, uint32_t maxw, char* out);

uint32_t igm_para_start(const igm_src_t* s, uint32_t off, uint32_t limit);
uint32_t igm_prev_line(const igm_font_t* f, const igm_src_t* s, uint32_t off, uint32_t maxw);
uint32_t igm_percent(uint32_t pos, uint32_t span);

typedef struct
{
    uint32_t line_start[IGM_ROWS];   // the offset each row starts at
    uint32_t next;                   // where the line after the last row starts
    uint32_t percent;                // of the top line
} igm_view_t;

/// Draws the screen with the line at `top` first into page (IGM_PAGE_BYTES, 4 bits per pixel in the order of
/// the tiles; colour 0 is the background, 15 the text): the name of the file and the percentage on top, a
/// rule, the lines. `start` is the first offset of the text (after a byte order mark).
void igm_draw_view(const igm_font_t* f, const igm_src_t* s, uint32_t start, uint32_t top, const char* name,
                   uint8_t* page, igm_view_t* view);

#ifdef __cplusplus
}
#endif
