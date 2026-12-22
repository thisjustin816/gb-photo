#include <gbdk/platform.h>

#include "state_camera.h"

static SFR AT(0xFF91) vbl_done;

void sync_vblank(void) {
    if (!(LCDC_REG & LCDCF_ON)) return;
    vbl_done = 0;
    // The flag is checked with interrupts off. Otherwise VBlank could pass between the check and the halt,
    // and the halt would last until the next timer interrupt, far into the frame.
    while (true) {
        disable_interrupts();
        if (vbl_done) break;
        // halt still ends when an interrupt is pending, and the interrupt runs once they are on again
        if (OPTION(cart_type) != cart_type_iG_AIO) __asm__("halt\nnop");
        enable_interrupts();
        __asm__("nop");
    }
    enable_interrupts();
}
