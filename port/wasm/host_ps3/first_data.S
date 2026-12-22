/* port/wasm/host_ps3/first_data.S -- the files the first start's pages are drawn with, as they are (first_pages.c) */
#define FILE(name, path) .balign 16; .globl name; name: .incbin path; .globl name##_end; name##_end: .byte 0
    .section .rodata
FILE(first_font_png, "first_font.png")
FILE(first_icon_png, "ICON0.PNG")
FILE(first_settings_json, "first_settings.json")
#ifndef HOST_PS3
    .section .note.GNU-stack, "", @progbits
#endif
