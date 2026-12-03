/* The console font (runtime/console/font/gogo12.font, the CJK blob)
 * embedded in the Linux board build of gogo-server: gogo_font_blob ..
 * gogo_font_blob_end (st7789_linux.c). The path is relative to the
 * repository root, where make runs the compiler. */
    .section .rodata
    .balign 4
    .global gogo_font_blob
    .global gogo_font_blob_end
gogo_font_blob:
    .incbin "runtime/console/font/gogo12.font"
gogo_font_blob_end:
    .section .note.GNU-stack,"",%progbits
