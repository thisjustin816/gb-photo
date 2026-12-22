#pragma bank 255

#include <gbdk/platform.h>

#if defined(COLOR_PHOTOS)

#include <stdio.h>
#include <string.h>

#include "bankdata.h"
#include "buffers.h"
#include "color_photo.h"
#include "compat.h"
#include "gbcamera.h"
#include "joy.h"
#include "menu_codes.h"
#include "menu_msgbox.h"
#include "protected.h"
#include "state_camera.h"
#include "state_flasher.h"
#include "state_gallery.h"
#include "systemhelpers.h"

#include "misc_assets.h"

static volatile uint8_t AT(COLOR_REQUEST_ADDRESS) request[16];
static uint8_t AT(0xA0E0) color_options[6];
static uint8_t AT(0xA0E6) color_filter_options[COLOR_CHANNELS + 1];

// Exposure change for each physical filter, in quarter stops
#define FILTER_EV_LIMIT 16
static int8_t filter_ev[COLOR_CHANNELS];

bool color_enabled = false;
uint8_t color_gallery_slots[CAMERA_MAX_IMAGE_SLOTS], color_gallery_count;

void color_settings_load(void) BANKED {
    CAMERA_SWITCH_RAM(0);
    bool valid = !memcmp(color_options, "RGBS", 4) && color_options[4] <= 1 &&
                 color_options[5] == (uint8_t)~color_options[4];
    color_enabled = _is_COLOR && (!valid || color_options[4]);
    uint8_t sum = 0;
    valid = true;
    for (uint8_t i = 0; i != COLOR_CHANNELS; i++) {
        filter_ev[i] = color_filter_options[i];
        sum += color_filter_options[i];
        if (filter_ev[i] < -FILTER_EV_LIMIT || filter_ev[i] > FILTER_EV_LIMIT) valid = false;
    }
    if (!valid || color_filter_options[COLOR_CHANNELS] != (uint8_t)~sum) memset(filter_ev, 0, sizeof(filter_ev));
}

static void filter_ev_save(void) {
    uint8_t sum = 0;
    CAMERA_SWITCH_RAM(0);
    for (uint8_t i = 0; i != COLOR_CHANNELS; i++) {
        color_filter_options[i] = filter_ev[i];
        sum += color_filter_options[i];
    }
    color_filter_options[COLOR_CHANNELS] = ~sum;
}

void color_settings_save(void) BANKED {
    CAMERA_SWITCH_RAM(0);
    memcpy(color_options, "RGBS", 4);
    color_options[4] = color_enabled;
    color_options[5] = ~color_options[4];
}

void color_request(uint8_t channel) NONBANKED {
    CAMERA_SWITCH_RAM(0);
    request[0] = 'R'; request[1] = 'G'; request[2] = 'B'; request[3] = '?';
    request[4] = 1;
    request[5] = channel;
    for (uint8_t i = 6; i != sizeof(request); i++) request[i] = 0;
    CAMERA_SWITCH_RAM(CAMERA_BANK_REGISTERS);
}

bool color_host_replied(void) NONBANKED {
    CAMERA_SWITCH_RAM(0);
    return request[6] == 'H' && request[7] == 'O' && request[8] == 'S' && request[9] == 'T' &&
           request[10] == 1 && request[11] == 0;
}

static uint8_t *marker(uint8_t slot) {
    if (slot == COLOR_MARKER_SETTINGS_SLOT) {
        CAMERA_SWITCH_RAM(0);
        return (uint8_t *)COLOR_MARKER_SETTINGS_ADDRESS;
    }
    CAMERA_SWITCH_RAM((slot >> 1) + 1);
    return (uint8_t *)(COLOR_MARKER_ADDRESS + ((slot & 1) ? 0x1000 : 0));
}

// Markers come from SRAM while marker_rom_bank is 0, otherwise from the flash roll starting at that bank.
static uint8_t marker_rom_bank = 0;

static void flash_marker_read(uint8_t *data, uint8_t rom_bank, uint8_t slot) {
    if (slot == COLOR_MARKER_SETTINGS_SLOT) {
        banked_memcpy(data, (const uint8_t *)(COLOR_MARKER_SETTINGS_ADDRESS - 0xA000 + 0x4000), COLOR_MARKER_SIZE, rom_bank);
    } else {
        banked_memcpy(data, flash_picture_address(slot) + (COLOR_MARKER_ADDRESS - 0xA000), COLOR_MARKER_SIZE, flash_picture_bank(rom_bank, slot));
    }
}

static uint16_t marker_id(uint8_t slot, uint8_t *channel) {
    static uint8_t flash_marker[COLOR_MARKER_SIZE];
    uint8_t *data = flash_marker;
    if (marker_rom_bank) flash_marker_read(data, marker_rom_bank, slot); else data = marker(slot);
    if (memcmp(data, "RGB\x01", 4) || data[4] < 1 || data[4] > 3) return 0;
    *channel = data[4] - 1;
    return (uint16_t)data[5] | ((uint16_t)data[6] << 8);
}

void color_marker_clear(uint8_t slot) BANKED {
    memset(marker(slot), 0, COLOR_MARKER_SIZE);
}

static bool group_find(const uint8_t *roll, uint8_t slot, uint8_t *channels) {
    if (!_is_COLOR || slot >= CAMERA_MAX_IMAGE_SLOTS) return false;
    uint8_t channel;
    uint16_t id = marker_id(slot, &channel);
    if (!id) return false;
    memset(channels, CAMERA_IMAGE_DELETED, COLOR_CHANNELS);
    for (uint8_t i = 0; i != VECTOR_LEN(roll); i++) {
        uint8_t member = VECTOR_GET(roll, i);
        if (marker_id(member, &channel) != id) continue;
        if (channels[channel] != CAMERA_IMAGE_DELETED) return false;
        channels[channel] = member;
    }
    return channels[0] != CAMERA_IMAGE_DELETED && channels[1] != CAMERA_IMAGE_DELETED && channels[2] != CAMERA_IMAGE_DELETED;
}

bool color_group_read(uint8_t slot, uint8_t channels[COLOR_CHANNELS]) BANKED {
    return group_find(used_slots, slot, channels);
}

bool color_flash_group_read(const uint8_t *roll, uint8_t rom_bank, uint8_t slot, uint8_t channels[COLOR_CHANNELS]) BANKED {
    marker_rom_bank = rom_bank;
    bool found = group_find(roll, slot, channels);
    marker_rom_bank = 0;
    return found;
}

void color_flash_marker_restore(uint8_t slot, uint8_t rom_bank, uint8_t flash_slot, uint16_t group) BANKED {
    uint8_t *data = marker(slot);
    flash_marker_read(data, rom_bank, flash_slot);
    if (group) {
        data[5] = group;
        data[6] = group >> 8;
    }
}

void color_gallery_refresh(void) BANKED {
    uint8_t channels[COLOR_CHANNELS];
    color_gallery_count = 0;
    for (uint8_t i = 0; i != images_taken(); i++) {
        uint8_t slot = VECTOR_GET(used_slots, i);
        if (color_group_read(slot, channels) && slot != channels[0]) continue;
        color_gallery_slots[color_gallery_count++] = slot;
    }
}

uint16_t color_next_group_id(void) BANKED {
    uint16_t id = 0;
    bool found;
    do {
        if (!++id) ++id;
        found = false;
        for (uint8_t slot = 0, channel; slot != CAMERA_MAX_IMAGE_SLOTS; slot++) {
            if (marker_id(slot, &channel) == id) { found = true; break; }
        }
    } while (found);
    return id;
}

static void exposure_set(uint16_t value) {
    SETTING(current_exposure) = value;
    CAMERA_SWITCH_RAM(CAMERA_BANK_REGISTERS);
    CAM_REG_EXPTIME = SHADOW.CAM_REG_EXPTIME = swap_bytes(value);
}

static uint16_t filter_exposure(uint16_t base, int8_t ev) {
    static const uint16_t quarter_stops[] = {256, 304, 362, 431};
    uint8_t steps = ev + FILTER_EV_LIMIT;
    uint32_t value = ((uint32_t)base * quarter_stops[steps & 3]) >> 8;
    for (uint8_t stop = steps >> 2; stop > (FILTER_EV_LIMIT >> 2); stop--) value <<= 1;
    for (uint8_t stop = steps >> 2; stop < (FILTER_EV_LIMIT >> 2); stop++) value >>= 1;
    uint16_t lowest = _is_CPU_FAST ? (EXPOSURE_LOW_LIMIT << 1) : EXPOSURE_LOW_LIMIT;
    return (value > EXPOSURE_HIGH_LIMIT) ? EXPOSURE_HIGH_LIMIT : (value < lowest) ? lowest : value;
}

// Shows the scene through one filter while Up and Down set its exposure. Returns false when B cancels.
static bool filter_prompt(uint8_t channel, uint16_t base) {
    static const uint8_t * const names[COLOR_CHANNELS] = {"Red", "Green", "Blue"};
    static const uint8_t * const quarters[] = {"0", "25", "5", "75"};
    int8_t *ev = &filter_ev[channel - 1];
    uint8_t key = 0;
    bool changed = true;
    JOYPAD_RESET();
    do {
        if (changed) {
            uint8_t size = (*ev < 0) ? -*ev : *ev;
            exposure_set(filter_exposure(base, *ev));
            sprintf(text_buffer, " %s filter " ICON_A " " ICON_SPIN_UP ICON_SPIN_DOWN "%c%hd.%s EV",
                    names[channel - 1], (char)((*ev < 0) ? '-' : '+'), (uint8_t)(size >> 2), quarters[size & 3]);
            menu_text_out(0, 17, HELP_CONTEXT_WIDTH, WHITE_ON_BLACK, ITEM_DEFAULT, text_buffer);
            changed = false;
        }
        color_request(0);
        SHADOW.CAM_REG_CAPTURE = CAM_REG_CAPTURE = CAM00F_POSITIVE | CAM00F_CAPTURING;
        do {
            PROCESS_INPUT();
            if (KEY_PRESSED(J_A | J_B)) key = KEY_PRESSED(J_A | J_B);
            else if (KEY_PRESSED(J_UP) && *ev < FILTER_EV_LIMIT) ++*ev, changed = true;
            else if (KEY_PRESSED(J_DOWN) && *ev > -FILTER_EV_LIMIT) --*ev, changed = true;
            sync_vblank();
        } while (image_is_capturing());
        display_last_seen(false);
    } while (!key || changed);
    JOYPAD_RESET();
    return !(key & J_B);
}

static bool exposure(uint8_t channel) {
    color_request(channel);
    SHADOW.CAM_REG_CAPTURE = CAM_REG_CAPTURE = CAM00F_POSITIVE | CAM00F_CAPTURING;
    bool canceled = false;
    do {
        PROCESS_INPUT();
        if (KEY_PRESSED(J_B)) canceled = true;
    } while (image_is_capturing());
    return !canceled;
}

bool color_capture(void) BANKED {
    static uint16_t channel_exposures[COLOR_CHANNELS];
    bool captured = false;
    if (images_free() < COLOR_CHANNELS) {
        MessageBox("Need 3 free slots!");
        return false;
    }
    while (image_is_capturing());
    JOYPAD_RESET();
    bool filters = false;
    uint16_t base = SETTING(current_exposure);
    for (uint8_t channel = 1; channel <= COLOR_CHANNELS; channel++) {
        if (!filters) {
            if (!exposure(channel)) break;
            filters = !color_host_replied();
        }
        if (filters) {
            if (!filter_prompt(channel, base) || !exposure(channel)) break;
        }
        channel_exposures[channel - 1] = SETTING(current_exposure);
        get_flipped_last_seen_image(OPTION(flip_live_view), true);
        color_buffer_write(COLOR_STAGE_BANK + channel - 1, 0, CAMERA_IMAGE_SIZE);
        captured = (channel == COLOR_CHANNELS);
    }
    if (filters) filter_ev_save();
    if (!captured) {
        exposure_set(base);
        return false;
    }
    uint16_t id = color_next_group_id();
    for (uint8_t channel = 0; channel != COLOR_CHANNELS; channel++) {
        uint8_t slot = VECTOR_POP(free_slots);
        color_buffer_read(COLOR_STAGE_BANK + channel, 0, CAMERA_IMAGE_SIZE);
        CAMERA_SWITCH_RAM((slot >> 1) + 1);
        memcpy((slot & 1) ? image_second : image_first, frame_buffer, CAMERA_IMAGE_SIZE);
        protected_generate_thumbnail(slot);
        exposure_set(channel_exposures[channel]);
        protected_capture_metadata_write(slot);
        uint8_t *data = marker(slot);
        memcpy(data, "RGB\x01", 4);
        data[4] = channel + 1;
        data[5] = id;
        data[6] = id >> 8;
        protected_modify_slot(slot, images_taken());
        VECTOR_ADD(used_slots, slot);
    }
    exposure_set(base);
    color_gallery_refresh();
    return true;
}

#endif
