#ifndef HICOLOR_H
#define HICOLOR_H

#include <gbdk/platform.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(COLOR_PHOTOS)
extern bool hicolor_active;
extern bool hicolor_pending;
void hicolor_scanline(void) NONBANKED;
// A color view is waiting for its conversion. The screen shows its gray version meanwhile.
extern bool hicolor_waiting;
// Starts or resumes the view named by key. Returns true when its conversion is complete.
bool hicolor_begin(uint8_t key) BANKED;
// Converts one photo of the view, from the flash roll starting at rom_bank, or from SRAM when rom_bank is 0.
// "index" names the photo within the view. Returns false when a button press interrupts the conversion.
bool hicolor_draw(const uint8_t *channels, uint8_t rom_bank, uint8_t index, uint8_t x, uint8_t y, bool thumbnail) BANKED;
// Shows a complete view, or leaves it waiting.
void hicolor_end(bool complete) BANKED;
void hicolor_start(void) BANKED;
void hicolor_stop(void) BANKED;
void hicolor_invalidate(void) BANKED;
void hicolor_ui_cell(uint8_t x, uint8_t y) BANKED;
#else
inline void hicolor_stop(void) {}
inline void hicolor_invalidate(void) {}
#endif

#endif
