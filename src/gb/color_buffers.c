#include <gbdk/platform.h>

#if defined(COLOR_PHOTOS)

#include "buffers.h"
#include "color_photo.h"

static uint8_t copy_bank, copy_write;
static uint16_t copy_address, copy_buffer_address;
static uint8_t copy_size;

// Offsets and sizes are multiples of 8, so the low byte of an address overflows only between groups of 8 bytes.
static void copy_buffer(void) NONBANKED NAKED {
    __asm
        ld hl, #_copy_address
        ld a, (hl+)
        ld e, a
        ld d, (hl)
        ld a, (_copy_size)
        rrca
        rrca
        rrca
        ld c, a
        ld hl, #_copy_buffer_address
        ld a, (hl+)
        ld h, (hl)
        ld l, a
        ld a, (_copy_write)
        or a
        ld a, (_copy_bank)
        ldh (_SVBK_REG), a
        jr z, 2$
        ld a, (_copy_write)
        cp #2
        jr z, 4$
1$:
        .rept 7
            ld a, (hl+)
            ld (de), a
            inc e
        .endm
        ld a, (hl+)
        ld (de), a
        inc de
        dec c
        jr nz, 1$
        jr 3$
2$:
        .rept 7
            ld a, (de)
            ld (hl+), a
            inc e
        .endm
        ld a, (de)
        ld (hl+), a
        inc de
        dec c
        jr nz, 2$
        jr 3$
4$:
        ld c, #4
5$:
        ld a, (hl+)
        ld (de), a
        inc de
        ld a, (hl+)
        ld (de), a
        ld a, e
        add #15
        ld e, a
        jr nc, 6$
        inc d
6$:
        dec c
        jr nz, 5$
3$:
        ld a, #1
        ldh (_SVBK_REG), a
        ret
    __endasm;
}

// The screen's tile area changes at lines 95 and 143. A copy blocks that interrupt, so it stays short and clear of both.
#define COPY_CHUNK 64
#define COPY_LINES 5

static void copy_wait(void) {
    uint8_t line;
    do line = LY_REG; while ((uint8_t)(line - (95 - COPY_LINES)) <= COPY_LINES || (uint8_t)(line - (143 - COPY_LINES)) <= COPY_LINES);
}

static void buffer_copy(uint8_t bank, uint16_t offset, uint16_t size) {
    copy_bank = bank;
    copy_address = 0xD000 + offset;
    copy_buffer_address = (uint16_t)frame_buffer;
    while (size) {
        copy_size = (size > COPY_CHUNK) ? COPY_CHUNK : size;
        copy_wait();
        // The caller's globals and stack remain in WRAM bank 1.
        CRITICAL { copy_buffer(); }
        copy_address += copy_size;
        copy_buffer_address += copy_size;
        size -= copy_size;
    }
}

void color_buffer_read(uint8_t bank, uint16_t offset, uint16_t size) BANKED {
    copy_write = false;
    buffer_copy(bank, offset, size);
}

void color_buffer_write(uint8_t bank, uint16_t offset, uint16_t size) BANKED {
    copy_write = true;
    buffer_copy(bank, offset, size);
}

void color_tile_row_write(uint16_t offset) BANKED {
    copy_bank = COLOR_TILES_BANK;
    copy_address = 0xD000 + offset;
    copy_write = 2;
    copy_buffer_address = (uint16_t)frame_buffer;
    copy_wait();
    CRITICAL { copy_buffer(); }
}

#endif
