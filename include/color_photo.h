#ifndef COLOR_PHOTO_H
#define COLOR_PHOTO_H

#include <gbdk/platform.h>
#include <stdbool.h>
#include <stdint.h>

#if defined(COLOR_PHOTOS)

#define COLOR_REQUEST_ADDRESS 0xA0F0
#define COLOR_MARKER_ADDRESS 0xAFEB
// Photo!'s settings end bank 1, where the second photo's marker would be, so slot 1 keeps its marker in bank 0.
#define COLOR_MARKER_SETTINGS_SLOT 1
#define COLOR_MARKER_SETTINGS_ADDRESS 0xA0D0
#define COLOR_MARKER_SIZE 7
#define COLOR_CHANNELS 3
#define COLOR_MAX_OVEREXPOSURE 4    // nine color photos fill 27 of the 30 slots
#define COLOR_STAGE_BANK 2
#define COLOR_PALETTES_BANK 5
#define COLOR_TILES_BANK 6

extern bool color_enabled;
extern uint8_t color_gallery_slots[30], color_gallery_count;

void color_settings_load(void) BANKED;
void color_settings_save(void) BANKED;
void color_request(uint8_t channel) NONBANKED;
bool color_host_replied(void) NONBANKED;
// Makes the next color_shoot() take one color photo per exposure, darkest first.
void color_bracket(const uint16_t *exposures, uint8_t shots) BANKED;
// Takes and saves one color photo, or a bracket of them. Returns false when nothing was saved.
bool color_shoot(void) BANKED;
// Prints or sends the photos from the last color_shoot() as the after-action asks. Returns false when canceled.
bool color_output(void) BANKED;
bool color_group_read(uint8_t slot, uint8_t channels[COLOR_CHANNELS]) BANKED;
// Reads a group from a roll saved in flash. "roll" is the VECTOR of its used slots, "rom_bank" its first ROM bank.
bool color_flash_group_read(const uint8_t *roll, uint8_t rom_bank, uint8_t slot, uint8_t channels[COLOR_CHANNELS]) BANKED;
// Copies a color marker from a flash roll. A group of 0 keeps the marker's own group ID.
void color_flash_marker_restore(uint8_t slot, uint8_t rom_bank, uint8_t flash_slot, uint16_t group) BANKED;
uint16_t color_next_group_id(void) BANKED;
void color_marker_clear(uint8_t slot) BANKED;
void color_gallery_refresh(void) BANKED;

void color_buffer_read(uint8_t bank, uint16_t offset, uint16_t size) BANKED;
void color_buffer_write(uint8_t bank, uint16_t offset, uint16_t size) BANKED;
void color_tile_row_write(uint16_t offset) BANKED;

#endif
#endif
