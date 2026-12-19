.section .flashdata,"a"
.balign 4

.global gIgmFont
gIgmFont:
    .incbin "igm.fnt"

gIgmFontEnd:
.global gIgmFontSize
.equ gIgmFontSize, gIgmFontEnd - gIgmFont
.end
