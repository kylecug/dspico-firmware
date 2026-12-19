.section .flashdata,"a"
// The data after this (the rom of the console, read a word at a time) must stay word aligned: the size of the font
// is not a multiple of four, so the end is padded.
.balign 16

.global gIgmFont
gIgmFont:
    .incbin "../src/igm/igm.fnt"

gIgmFontEnd:
.global gIgmFontSize
.equ gIgmFontSize, gIgmFontEnd - gIgmFont
.balign 16
.end
