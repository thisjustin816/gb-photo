#include "Core/gb.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition, message) do { if (!(condition)) { fprintf(stderr, "FAIL: %s\n", message); exit(1); } } while (0)

static uint32_t pixels[160 * 144];
static uint8_t *sram;
static bool pending_capture;
static unsigned requests[4], invalid_requests;
static uint8_t requested_channel;
static const char *symbols_path;
static uint8_t camera_bank, sensor[54], locked_sensor[54];
static bool sensor_locked;
static uint8_t *wram;
static unsigned hicolor_address, palette_writes;
static const char *scenario = "normal";
static bool host_handshake = true;
static unsigned frame_number, prompt_frame, prompt_count, prompt_mask, message_address;
static uint8_t physical_channel, prompt_channel;
static bool prompt_pending, roll_full_message;
static unsigned first_active_frame;
static unsigned cancel_channel = 2;
static unsigned text_address;
static bool adjust_filters, shooting, bracket;
static struct { uint8_t channel; uint16_t exposure; } shots[64];
static unsigned shot_count;
static uint16_t exposures[4], base_exposure, resumed_exposure;
static unsigned printed_green_rows;
static bool advance_entry;
static uint32_t transition_frames[100][160 * 144];
static unsigned transition_count;
static bool record_transition;

static void printed_image(GB_gameboy_t *gb, uint32_t *image, uint8_t height,
                          uint8_t top, uint8_t bottom, uint8_t exposure)
{
    (void)gb; (void)top; (void)bottom; (void)exposure;
    for (unsigned y = 0; y < height; y++) {
        bool matches = true;
        for (unsigned x = 16; x < 144; x++) {
            uint32_t expected = (((x - 16) / 16) & 2) ? 0xFFFFFF : 0;
            if (image[y * 160 + x] != expected) { matches = false; break; }
        }
        printed_green_rows += matches;
    }
}

static void be32(FILE *file, uint32_t value)
{
    fputc(value >> 24, file); fputc(value >> 16, file); fputc(value >> 8, file); fputc(value, file);
}

static uint32_t crc_update(uint32_t crc, const uint8_t *data, size_t size)
{
    while (size--) {
        crc ^= *data++;
        for (unsigned bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320 : 0);
    }
    return crc;
}

static void chunk(FILE *file, const char *type, const uint8_t *data, size_t size)
{
    be32(file, size);
    fwrite(type, 1, 4, file);
    if (size) fwrite(data, 1, size, file);
    be32(file, crc_update(crc_update(0xFFFFFFFF, (const uint8_t *)type, 4), data, size) ^ 0xFFFFFFFF);
}

static void screenshot(const char *path)
{
    const size_t raw_size = 144 * (1 + 160 * 3);
    uint8_t *raw = malloc(raw_size), *encoded = malloc(raw_size + 32);
    CHECK(raw && encoded, "allocate PNG buffers");
    size_t offset = 0;
    uint32_t a = 1, b = 0;
    for (unsigned y = 0; y < 144; y++) {
        raw[offset++] = 0;
        for (unsigned x = 0; x < 160; x++) {
            uint32_t pixel = pixels[y * 160 + x];
            raw[offset++] = pixel >> 16; raw[offset++] = pixel >> 8; raw[offset++] = pixel;
        }
    }
    for (size_t i = 0; i < raw_size; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    offset = 0;
    encoded[offset++] = 0x78; encoded[offset++] = 0x01;
    for (size_t pos = 0; pos < raw_size;) {
        unsigned size = raw_size - pos > 65535 ? 65535 : raw_size - pos;
        encoded[offset++] = pos + size == raw_size;
        encoded[offset++] = size; encoded[offset++] = size >> 8;
        encoded[offset++] = ~size; encoded[offset++] = (~size) >> 8;
        memcpy(encoded + offset, raw + pos, size);
        pos += size; offset += size;
    }
    uint32_t adler = (b << 16) | a;
    encoded[offset++] = adler >> 24; encoded[offset++] = adler >> 16;
    encoded[offset++] = adler >> 8; encoded[offset++] = adler;
    FILE *file = fopen(path, "wb");
    CHECK(file, "open PNG output");
    static const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    static const uint8_t header[] = {0, 0, 0, 160, 0, 0, 0, 144, 8, 2, 0, 0, 0};
    fwrite(signature, 1, sizeof(signature), file);
    chunk(file, "IHDR", header, sizeof(header));
    chunk(file, "IDAT", encoded, offset);
    chunk(file, "IEND", NULL, 0);
    CHECK(!ferror(file), "write complete PNG");
    fclose(file);
    free(raw); free(encoded);
}

static bool memory_write(GB_gameboy_t *gb, uint16_t address, uint8_t value)
{
    (void)gb;
    if (address >= 0x4000 && address < 0x6000) camera_bank = value;
    if (camera_bank == 16 && address >= 0xA000 && address < 0xA036) sensor[address - 0xA000] = value;
    if (address == 0xFF69 && hicolor_address && wram[hicolor_address - 0xC000]) {
        if ((GB_read_memory(gb, 0xFF41) & 3) != 0) {
            screenshot("build/tests/hblank-failure.png");
            fprintf(stderr, "Palette write at LY=%u STAT=%02x PC=%04x BCPS=%02x LYC=%u SVBK=%u\n",
                    GB_read_memory(gb, 0xFF44), GB_read_memory(gb, 0xFF41), GB_get_registers(gb)->pc,
                    GB_read_memory(gb, 0xFF68), GB_read_memory(gb, 0xFF45), GB_read_memory(gb, 0xFF70));
            CHECK(false, "HiColor palette writes stay inside HBlank");
        }
        CHECK(GB_read_memory(gb, 0xFF4D) & 0x80, "HiColor runs in double speed");
        palette_writes++;
    }
    return true;
}

static unsigned symbol(const char *wanted)
{
    FILE *file = fopen(symbols_path, "r");
    CHECK(file, "open ROM symbols");
    char line[256], name[128];
    unsigned address, bank;
    while (fgets(line, sizeof(line), file)) {
        if ((sscanf(line, "DEF %127s 0x%x", name, &address) == 2 ||
             sscanf(line, "%x:%x %127s", &bank, &address, name) == 3) && !strcmp(name, wanted)) {
            fclose(file);
            return address;
        }
    }
    fprintf(stderr, "Missing symbol: %s\n", wanted);
    exit(1);
}

static uint32_t rgb(GB_gameboy_t *gb, uint8_t r, uint8_t g, uint8_t b)
{
    (void)gb;
    return (r << 16) | (g << 8) | b;
}

static void capture_request(GB_gameboy_t *gb)
{
    (void)gb;
    if (!strcmp(scenario, "gray") || !strcmp(scenario, "compat")) {
        requested_channel = 0;
        requests[0]++;
        pending_capture = true;
        return;
    }
    uint8_t *request = sram + 0xF0;
    if (memcmp(request, "RGB?", 4) || request[4] != 1 || request[5] > 3) {
        invalid_requests++;
        requested_channel = 0;
    } else {
        for (unsigned i = 6; i < 16; i++) CHECK(request[i] == 0, "reply and reserved bytes cleared before each exposure");
        requested_channel = request[5];
        requests[requested_channel]++;
        if (shooting && !requested_channel) sensor_locked = false;
        if (requested_channel && (host_handshake || physical_channel) && shot_count < 64) {
            shots[shot_count].channel = requested_channel;
            shots[shot_count++].exposure = sensor[2] << 8 | sensor[3];
        }
        if (requested_channel) {
            exposures[requested_channel] = sensor[2] << 8 | sensor[3];
            if (requested_channel == 1 && !prompt_count) base_exposure = exposures[1];
            resumed_exposure = 0;
        } else if (!resumed_exposure) resumed_exposure = sensor[2] << 8 | sensor[3];
        if (requested_channel && strcmp(scenario, "filter-exposure") && strcmp(scenario, "bracket-filters")) {
            unsigned locked = bracket ? 4 : 1; /* a bracket changes the exposure time in registers 2 and 3 */
            if (sensor_locked) CHECK(!memcmp(sensor + locked, locked_sensor + locked, 54 - locked), "sensor settings locked across RGB exposures");
            else { memcpy(locked_sensor, sensor, sizeof(sensor)); sensor_locked = true; }
        }
        if (host_handshake || !strcmp(scenario, "bad-version")) {
            memcpy(request + 6, "HOST", 4);
            request[10] = host_handshake ? 1 : 2;
            request[11] = 0;
        }
    }
    pending_capture = true;
}

static uint8_t camera_pixel(GB_gameboy_t *gb, uint8_t x, uint8_t y)
{
    (void)gb;
    (void)y;
    uint8_t bar = x / 16;
    uint8_t r = (bar & 4) ? 255 : 0;
    uint8_t g = (bar & 2) ? 255 : 0;
    uint8_t b = (bar & 1) ? 255 : 0;
    switch (host_handshake ? requested_channel : physical_channel) {
        case 1: return r;
        case 2: return g;
        case 3: return b;
        default: return ((unsigned)r + g + b) / 3;
    }
}

static uint8_t memory_read(GB_gameboy_t *gb, uint16_t address, uint8_t value)
{
    if (!strcmp(scenario, "fresh-sensor") && !requests[0] && camera_bank == 0 &&
        address >= 0xA100 && address < 0xAF00) return 0x22;
    GB_registers_t *regs = GB_get_registers(gb);
    if (advance_entry && address == 0x100 && (regs->pc == address || regs->pc == address + 1)) {
        // The shared CGB bootstrap needs Advance's B=1 entry convention.
        regs->bc |= 0x100;
        advance_entry = false;
    }
    if (address != message_address || (regs->pc != address && regs->pc != address + 1)) return value;
    char text[64];
    unsigned i;
    for (i = 0; i < sizeof(text) - 1; i++) {
        text[i] = GB_safe_read_memory(gb, regs->de + i);
        if (!text[i]) break;
    }
    text[i] = 0;
    if (!strcmp(text, bracket ? "Need 9 free slots!" : "Need 3 free slots!")) {
        roll_full_message = prompt_pending = true;
        prompt_channel = 0;
        prompt_frame = frame_number;
    }
    return value;
}

/* The filter screen draws its line from text_buffer, so a new filter's name there is a new prompt. */
static void filter_prompt(GB_gameboy_t *gb)
{
    static const char *prompts[] = {" Red filter ", " Green filter ", " Blue filter "};
    char text[20] = {0};
    if (prompt_count == 3 || !text_address) return;
    for (unsigned i = 0; i < sizeof(text) - 1; i++) text[i] = GB_safe_read_memory(gb, text_address + i);
    for (unsigned i = 0; i < 3; i++) {
        if (strncmp(text, prompts[i], strlen(prompts[i])) || prompt_mask & (1 << i)) continue;
        CHECK(i == prompt_count, "filter prompts appear in red, green, blue order");
        prompt_count++;
        prompt_mask |= 1 << i;
        physical_channel = prompt_channel = i + 1;
        prompt_frame = frame_number;
        prompt_pending = true;
        fprintf(stderr, "PROMPT:%s\n", prompts[i]);
    }
}

/* Up or Down presses before A in the filter-exposure scenario, a quarter stop each.
   They are 30 frames apart because the camera ignores buttons for 12 frames after each change. */
static const int filter_presses[3] = {3, -2, 1};

/* How long the host takes for one exposure. A real sensor needs up to a second in the dark. */
static unsigned exposure_frames = 1, exposed;

static void frames(GB_gameboy_t *gb, unsigned count)
{
    while (count--) {
        GB_run_frame(gb);
        frame_number++;
        filter_prompt(gb);
        if (record_transition && transition_count < 100)
            memcpy(transition_frames[transition_count++], pixels, sizeof(pixels));
        if (hicolor_address && wram[hicolor_address - 0xC000] && !first_active_frame) first_active_frame = frame_number;
        if (pending_capture && ++exposed >= exposure_frames) {
            exposed = 0;
            pending_capture = false;
            GB_camera_updated(gb);
        }
        if (prompt_pending) {
            GB_key_t key = ((!strncmp(scenario, "cancel", 6) || !strcmp(scenario, "bracket-cancel")) && prompt_channel == cancel_channel) ? GB_KEY_B : GB_KEY_A;
            int presses = adjust_filters && prompt_channel ? filter_presses[prompt_channel - 1] : 0;
            unsigned step = frame_number - prompt_frame, shown = 30 * abs(presses);
            if (step < shown) GB_set_key_state(gb, presses > 0 ? GB_KEY_UP : GB_KEY_DOWN, step % 30 >= 20 && step % 30 < 23);
            if (step == shown + 40) {
                if (!strcmp(scenario, "filter-exposure") && prompt_channel) {
                    static const char *changes[3] = {"+0.75 EV", "-0.5 EV", "+0.25 EV"};
                    char text[40] = {0};
                    for (unsigned i = 0; i < sizeof(text) - 1; i++) text[i] = GB_safe_read_memory(gb, text_address + i);
                    CHECK(strstr(text, changes[prompt_channel - 1]), "the prompt shows the filter's exposure change");
                }
                char path[80];
                snprintf(path, sizeof(path), "build/tests/filter-%u.png", prompt_channel);
                screenshot(path);
            }
            if (step == shown + 60) GB_set_key_state(gb, key, true);
            if (step >= shown + 63) {
                GB_set_key_state(gb, key, false);
                prompt_pending = false;
            }
        }
    }
}

static void press(GB_gameboy_t *gb, GB_key_t key)
{
    GB_set_key_state(gb, key, true);
    frames(gb, 3);
    GB_set_key_state(gb, key, false);
    frames(gb, 90);
}

static void write_roll(uint8_t *save, const uint8_t orders[30])
{
    for (unsigned echo = 0; echo < 2; echo++) {
        uint8_t *vector = save + 0x11B2 + echo * 37;
        memcpy(vector, orders, 30);
        memcpy(vector + 30, "Magic", 5);
        uint8_t sum = 0x2F, xor = 0x15;
        for (unsigned slot = 0; slot < 30; slot++) { sum += vector[slot]; xor ^= vector[slot]; }
        vector[35] = sum;
        vector[36] = xor;
    }
}

static void empty_roll(void)
{
    uint8_t orders[30];
    memset(orders, 255, sizeof(orders));
    if (!strcmp(scenario, "repeat-full")) {
        for (unsigned slot = 0; slot < 24; slot++) orders[slot] = slot;
    }
    if (!strcmp(scenario, "no-space") || !strcmp(scenario, "bracket-space")) {
        for (unsigned slot = 0; slot < 28; slot++) orders[slot] = slot;
    }
    if (!strcmp(scenario, "last-slots")) {
        for (unsigned slot = 3; slot < 30; slot++) orders[slot] = slot - 3;
    }
    write_roll(sram, orders);
    if (strcmp(scenario, "normal") && strcmp(scenario, "gray")) {
        memcpy(sram + 11 * 0x2000 + 0xFEB, "RGB\x01\x01\x01\x00", 7);
    }
}

static unsigned photo_count(void)
{
    unsigned count = 0;
    for (unsigned slot = 0; slot < 30; slot++) count += sram[0x11B2 + slot] < 30;
    return count;
}

static void checksum(unsigned address, unsigned length)
{
    uint8_t sum = 0x2F, xor = 0x15;
    for (unsigned i = 0; i < length; i++) { sum += sram[address + i]; xor ^= sram[address + i]; }
    CHECK(!memcmp(sram + address + length, "Magic", 5), "stock checksum magic");
    CHECK(sram[address + length + 5] == sum && sram[address + length + 6] == xor, "stock additive and XOR checksums");
}

static void stock_checksums(void)
{
    checksum(0x1000, 0xD2); checksum(0x1000 + 0xD9, 0xD2);
    checksum(0x11B2, 30); checksum(0x11D7, 30);
    checksum(0x2FB8, 18); checksum(0x2FD1, 18);
    for (unsigned bank = 1; bank < 16; bank++) {
        for (unsigned half = 0; half < 2; half++) {
            unsigned address = bank * 0x2000 + half * 0x1000 + 0xF00;
            checksum(address, 0x55);
            checksum(address + 0x5C, 0x55);
            CHECK(!memcmp(sram + address, sram + address + 0x5C, 0x5C), "image metadata echo");
        }
    }
}

static uint8_t *photo_record(uint8_t *save, unsigned slot)
{
    return save + ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000;
}

/* Slot 1's marker is in bank 0 because Photo!'s settings occupy its usual place. */
static uint8_t *photo_marker(uint8_t *save, unsigned slot)
{
    return slot == 1 ? save + 0xD0 : photo_record(save, slot) + 0xFEB;
}

static uint8_t stored_pixel(unsigned slot, unsigned x, unsigned y)
{
    unsigned base = ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000;
    unsigned offset = (y / 8 * 16 + x / 8) * 16 + (y & 7) * 2;
    unsigned bit = 7 - (x & 7);
    return ((sram[base + offset] >> bit) & 1) | (((sram[base + offset + 1] >> bit) & 1) << 1);
}

static void color_photos(void)
{
    unsigned channels = 0;
    uint16_t group = 0;
    CHECK(photo_count() == 3, "one color photo occupies three stock slots");
    for (unsigned slot = 0; slot < 30; slot++) {
        if (sram[0x11B2 + slot] >= 30) continue;
        unsigned base = ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000;
        uint8_t *marker = sram + base + 0xFEB;
        CHECK(!memcmp(marker, "RGB\x01", 4), "color marker magic and version");
        CHECK(marker[4] >= 1 && marker[4] <= 3, "color channel marker");
        unsigned channel = marker[4] - 1;
        CHECK(!(channels & (1 << channel)), "exactly one image per channel");
        channels |= 1 << channel;
        uint16_t id = marker[5] | (marker[6] << 8);
        CHECK(id >= (!strcmp(scenario, "fresh-color") ? 1u : 2u) && (!group || group == id), "shared group ID avoids a marker in a deleted slot");
        group = id;
        for (unsigned bar = 0; bar < 8; bar++) {
            uint8_t level = (bar & (4 >> channel)) ? 0 : 3;
            for (unsigned y = 8; y < 104; y += 8) {
                CHECK(stored_pixel(slot, bar * 16 + 8, y) == level, "saved channel matches fixed RGB color bars");
            }
        }
    }
    CHECK(channels == 7, "complete RGB group");
    stock_checksums();
}

static void screen_bars(void)
{
    static const uint32_t expected[] = {0, 0x0000FF, 0x00FF00, 0x00FFFF, 0xFF0000, 0xFF00FF, 0xFFFF00, 0xFFFFFF};
    for (unsigned y = 16; y < 128; y++) {
        for (unsigned x = 16; x < 144; x++) {
            if (pixels[y * 160 + x] != expected[(x - 16) / 16]) {
                fprintf(stderr, "Pixel (%u,%u) = %06x, expected %06x\n", x, y, pixels[y * 160 + x], expected[(x - 16) / 16]);
                CHECK(false, "HiColor screenshot matches all eight RGB color bars");
            }
        }
    }
}

static void renderer_fixture(bool neutral)
{
    uint32_t random = 1;
    for (unsigned y = 0; y < 112; y++) {
        for (unsigned x = 0; x < 128; x++) {
            random = random * 1664525 + 1013904223;
            unsigned color = neutral ? (x / 32) * 21 : random >> 26;
            for (unsigned slot = 0; slot < 30; slot++) {
                if (sram[0x11B2 + slot] >= 30) continue;
                unsigned base = ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000;
                unsigned channel = sram[base + 0xFEF] - 1;
                unsigned level = (color >> (4 - channel * 2)) & 3;
                unsigned offset = base + (y / 8 * 16 + x / 8) * 16 + (y & 7) * 2;
                unsigned mask = 0x80 >> (x & 7);
                for (unsigned bit = 0; bit < 2; bit++) {
                    sram[offset + bit] = (sram[offset + bit] & ~mask) | ((level & (1 << bit)) ? mask : 0);
                }
            }
        }
    }
}

static void renderer_pixels(GB_gameboy_t *gb, const unsigned bases[3], bool neutral)
{
    unsigned palette = symbol("_BkgPalette");
    uint64_t colors = 0;
    unsigned total_error = 0;
    for (unsigned y = 0; y < 112; y++) {
        for (unsigned x = 0; x < 128; x++) {
            uint32_t actual = pixels[(y + 16) * 160 + x + 16];
            if (neutral) {
                unsigned address = palette + (x / 32) * 2;
                unsigned color = GB_read_memory(gb, address) | (GB_read_memory(gb, address + 1) << 8);
                uint32_t expected = 0;
                for (unsigned channel = 0; channel < 3; channel++) {
                    unsigned component = (color >> (channel * 5)) & 31;
                    expected = (expected << 8) | (component << 3) | (component >> 2);
                }
                CHECK(actual == expected, "neutral RGB reproduces all four selected palette shades");
            } else {
                unsigned rendered = 0;
                for (unsigned channel = 0; channel < 3; channel++) {
                    unsigned component = (actual >> (16 - channel * 8)) & 255;
                    unsigned level = (component * 3 + 127) / 255;
                    unsigned slot = (bases[channel] / 0x2000 - 1) * 2 + ((bases[channel] & 0x1000) != 0);
                    int difference = (int)level - (3 - stored_pixel(slot, x, y));
                    total_error += difference * difference;
                    rendered = (rendered << 2) | level;
                }
                colors |= UINT64_C(1) << rendered;
            }
        }
    }
    if (!neutral) {
        unsigned unique = 0;
        while (colors) { unique += colors & 1; colors >>= 1; }
        CHECK(unique >= 16 && total_error < 6 * 128 * 112, "64-color approximation retains varied colors with bounded error");
        fprintf(stderr, "PASS: stress view has %u colors; squared level error %.2f per pixel\n", unique, total_error / (128.0 * 112));
    }
}

static void ui_pixels(const char *name, unsigned x0, unsigned y0, unsigned width, unsigned height,
                      unsigned crop_x, unsigned crop_y, unsigned crop_width, unsigned crop_height)
{
    char path[128];
    snprintf(path, sizeof(path), "obj/gbc/%s-expected.rgb", name);
    FILE *file = fopen(path, "rb");
    CHECK(file, "open generated UI reference");
    for (unsigned y = 0; y < height; y++) for (unsigned x = 0; x < width; x++) {
        uint8_t expected[3];
        CHECK(fread(expected, 1, 3, file) == 3, "read UI reference pixel");
        if (x < crop_x || x >= crop_x + crop_width || y < crop_y || y >= crop_y + crop_height) continue;
        uint32_t want = (expected[0] << 16) | (expected[1] << 8) | expected[2];
        CHECK((pixels[(y0+y)*160+x0+x] & 0xFFFFFF) == want, "UI preserves every authored color pixel");
    }
    CHECK(fgetc(file) == EOF, "UI reference has exact dimensions");
    fclose(file);
}

static void transition(GB_gameboy_t *gb, GB_key_t key, const char *name)
{
    uint32_t before[160 * 144];
    memcpy(before, pixels, sizeof(before));
    transition_count = 0;
    record_transition = true;
    press(gb, key);
    record_transition = false;
    unsigned bad = 0;
    for (unsigned f = 0; f < transition_count; f++) {
        unsigned old = 31, next = 31;
        bool black = true;
        for (unsigned y = 0; y < 128; y++) for (unsigned x = 0; x < 160; x++) {
            /* The hub's hand animates independently of its background. */
            if (y >= 56 && y < 96) continue;
            if (strstr(name, "flash") && x >= 32 && x < 50 && y >= 24 && y < 42) continue;
            if (strstr(name, "camera") && x >= 8 && x < 152 && y >= 8) continue;
            unsigned p = y * 160 + x;
            unsigned mask = 0x7FFF;
            for (unsigned step = 0; step < 5; step++) {
                unsigned r = mask & 31, g = (mask >> 5) & 31, b = mask >> 10;
                uint32_t rgb_mask = (((r << 3) | (r >> 2)) << 16) |
                                    (((g << 3) | (g >> 2)) << 8) | (b << 3) | (b >> 2);
                if (transition_frames[f][p] != (before[p] & rgb_mask)) old &= ~(1u << step);
                if (transition_frames[f][p] != (pixels[p] & rgb_mask)) next &= ~(1u << step);
                mask = step == 3 ? 0 : (mask & ~0x420u) >> 1;
            }
            black &= (transition_frames[f][p] & 0xFFFFFF) == 0;
        }
        if (!old && !next && !black) bad++;
        if (getenv("PHOTO_TRANSITION_FRAMES")) {
            uint32_t after[160 * 144];
            memcpy(after, pixels, sizeof(after));
            memcpy(pixels, transition_frames[f], sizeof(pixels));
            char path[160];
            snprintf(path, sizeof(path), "build/tests/%s-%03u.png", name, f);
            screenshot(path);
            memcpy(pixels, after, sizeof(pixels));
        }
    }
    fprintf(stderr, "%s: %u mixed frames out of %u\n", name, bad, transition_count);
    CHECK(!bad, "scene transition shows only complete old/new screens or black");
}

static void transitions_test(GB_gameboy_t *gb)
{
    transition(gb, GB_KEY_START, "title-hub");
    transition(gb, GB_KEY_B, "hub-title");
    transition(gb, GB_KEY_START, "title-hub-again");
    for (unsigned i = 0; i < 4; i++) press(gb, GB_KEY_RIGHT);
    transition(gb, GB_KEY_A, "hub-about");
    transition(gb, GB_KEY_B, "about-hub");
    press(gb, GB_KEY_LEFT);
    transition(gb, GB_KEY_A, "hub-settings");
    transition(gb, GB_KEY_B, "settings-hub");
    for (unsigned i = 0; i < 3; i++) press(gb, GB_KEY_LEFT);
    transition(gb, GB_KEY_A, "hub-camera");
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 3, "transition enters camera");
    transition(gb, GB_KEY_B, "camera-hub");
    press(gb, GB_KEY_RIGHT);
    transition(gb, GB_KEY_A, "hub-gallery");
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 1, "transition enters gallery");
    transition(gb, GB_KEY_B, "gallery-hub");
    press(gb, GB_KEY_RIGHT);
    transition(gb, GB_KEY_A, "hub-flash");
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 4, "transition enters flash storage");
    transition(gb, GB_KEY_B, "flash-hub");
    fprintf(stderr, "PASS: consecutive scene-transition frames contain no partial redraws\n");
}

static void font_boundary_test(GB_gameboy_t *gb)
{
    uint8_t *rom = GB_get_direct_access(gb, GB_DIRECT_ACCESS_ROM, NULL, NULL);
    const char *names[] = {"_vwf_print_shift_char_right", "_vwf_print_shift_char_left", "_vwf_swap_tiles"};
    for (unsigned direction = 0; direction < 2; direction++) {
        unsigned start = symbol(names[direction]), length = symbol(names[direction + 1]) - start;
        uint8_t code[128];
        CHECK(length < sizeof(code), "glyph shifter fits relocation fixture");
        memcpy(code, rom + start, length);
        unsigned table = 0;
        for (unsigned i = 0; i + 14 < length; i++) {
            bool match = true;
            for (unsigned j = 0; j < 7; j++)
                match &= code[i + j * 2] == 0xCB && code[i + j * 2 + 1] == (direction ? 0x27 : 0x3F);
            if (match) { table = i + 14; break; }
        }
        CHECK(table, "locate all seven glyph shift instructions");
        for (unsigned shift = 0; shift < 8; shift++) {
            /* Force the computed jump to end at xx00 for every shift count. */
            unsigned target = 0x3C00 + shift * 2, relocated = target - table;
            memcpy(rom + relocated, code, length);
            unsigned patched = 0;
            for (unsigned i = 0; i + 2 < length; i++) {
                if (code[i] == 0x21 && (unsigned)(code[i + 1] | code[i + 2] << 8) == start + table) {
                    rom[relocated + i + 1] = target;
                    rom[relocated + i + 2] = target >> 8;
                    patched++;
                }
            }
            CHECK(patched == 1, "relocate the glyph jump-table address");
            rom[0x3D00] = 0x18; rom[0x3D01] = 0xFE;
            GB_write_memory(gb, 0xFFFF, 1);
            GB_write_memory(gb, 0xFF0F, 1);
            GB_run(gb);
            GB_write_memory(gb, 0xFFFF, 0);
            GB_write_memory(gb, 0x2000, 2);
            GB_write_memory(gb, 0xFF90, 2);
            GB_write_memory(gb, symbol("_vwf_current_rotate"), shift);
            for (unsigned y = 0; y < 8; y++) {
                GB_write_memory(gb, 0xC500 + y, 0x3C);
                GB_write_memory(gb, 0xC600 + y, 0xA5 + y);
            }
            GB_write_memory(gb, 0xDF00, 0); GB_write_memory(gb, 0xDF01, 0x3D);
            GB_write_memory(gb, 0xDF02, 5);
            GB_registers_t *registers = GB_get_registers(gb);
            registers->pc = relocated; registers->sp = 0xDF00;
            registers->bc = 0xC600; registers->de = 0xC500;
            frames(gb, 1);
            if (registers->pc != 0x3D00 || registers->sp != 0xDF03)
                fprintf(stderr, "shifter=%u shift=%u PC=%04x SP=%04x\n", direction, shift, registers->pc, registers->sp);
            CHECK(registers->pc == 0x3D00 && registers->sp == 0xDF03,
                  "glyph shifter returns normally across a page boundary");
            CHECK(GB_read_memory(gb, 0xFF90) == 2, "glyph shifter restores its caller's ROM bank");
            for (unsigned y = 0; y < 8; y++) {
                uint8_t expected = (direction ? (0xA5 + y) << shift : (0xA5 + y) >> shift) ^ 0x3C;
                CHECK(GB_read_memory(gb, 0xC500 + y) == expected, "glyph shift preserves all eight rows");
            }
        }
    }
    fprintf(stderr, "PASS: both glyph shifters return correct pixels at every page-boundary offset\n");
}

static void ui_test(GB_gameboy_t *gb)
{
    screenshot("build/tests/ui-title.png");
    ui_pixels("title", 0, 0, 160, 128, 0, 0, 160, 128);
    press(gb, GB_KEY_START);
    screenshot("build/tests/ui-hub.png");
    uint8_t lcdc = GB_read_memory(gb, 0xFF40);
    GB_write_memory(gb, 0xFF40, lcdc & ~2);
    frames(gb, 2);
    ui_pixels("hub", 8, 24, 144, 48, 40, 0, 80, 16);
    ui_pixels("hub", 8, 24, 144, 48, 0, 16, 144, 32);
    GB_write_memory(gb, 0xFF40, lcdc);
    for (unsigned i = 4; i < 40; i++) CHECK(!GB_read_memory(gb, 0xFE00+i*4), "title sprites hidden in hub");
    press(gb, GB_KEY_B);
    ui_pixels("title", 0, 0, 160, 128, 0, 0, 160, 128);
    press(gb, GB_KEY_START);
    for (unsigned i = 0; i < 4; i++) press(gb, GB_KEY_RIGHT);
    press(gb, GB_KEY_A);
    screenshot("build/tests/ui-about.png");
    press(gb, GB_KEY_B);
    press(gb, GB_KEY_B);
    press(gb, GB_KEY_A);
    frames(gb, 120);
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 3, "camera entered after About");
    size_t size;
    uint8_t *vram = GB_get_direct_access(gb, GB_DIRECT_ACCESS_VRAM, &size, NULL);
    for (unsigned y = 1; y < 15; y++) for (unsigned x = 2; x < 18; x++)
        CHECK(vram[0x3800+y*32+x] == 0, "UI colors do not tint the live camera image");
    screenshot("build/tests/ui-camera.png");
    press(gb, GB_KEY_SELECT);
    screenshot("build/tests/ui-popup.png");
    press(gb, GB_KEY_B);
    unsigned previews = requests[0];
    frames(gb, 120);
    if (requests[0] == previews) {
        uint16_t rom_bank;
        GB_get_direct_access(gb, GB_DIRECT_ACCESS_ROM, NULL, &rom_bank);
        screenshot("build/tests/ui-stalled.png");
        fprintf(stderr, "preview stalled PC=%04x LCDC=%02x STAT=%02x HDMA=%02x camera=%02x\n",
                GB_get_registers(gb)->pc, GB_read_memory(gb, 0xFF40), GB_read_memory(gb, 0xFF41),
                GB_read_memory(gb, 0xFF55), sensor[0]);
        fprintf(stderr, "depth=%u faded=%u speed=%02x state=%u bank=%u sp=%04x\n",
                GB_read_memory(gb, symbol("_color_ui_depth")), GB_read_memory(gb, symbol("_palette_faded")),
                GB_read_memory(gb, 0xFF4D), GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")), rom_bank, GB_get_registers(gb)->sp);
    }
    CHECK(requests[0] > previews, "preview resumes after UI transitions");
    fprintf(stderr, "PASS: exact title and hub pixels, title restoration, About, camera and popup transitions\n");
}

/* Channel 0 paints a photo whose upper half is black, 1-3 paint one component of the color bars. */
static void paint_photo(uint8_t *save, unsigned slot, unsigned channel)
{
    uint8_t *record = photo_record(save, slot);
    for (unsigned y = 0; y < 112; y++) for (unsigned x = 0; x < 128; x += 8) {
        bool dark = channel ? !((x / 16) & (8 >> channel)) : y < 56;
        memset(record + (y / 8 * 16 + x / 8) * 16 + (y & 7) * 2, dark ? 0xFF : 0, 2);
    }
}

static void mark_photo(uint8_t *save, unsigned slot, unsigned channel, unsigned group)
{
    uint8_t marker[7] = {'R', 'G', 'B', 1, channel, group, group >> 8};
    memcpy(photo_marker(save, slot), marker, sizeof(marker));
}

/* The flash roll holds a color photo in slots 4, 17 and 9, then an ordinary photo in slot 12. */
static uint8_t *flash_rom(const char *path)
{
    uint8_t *rom = malloc(0x100000);
    CHECK(rom, "allocate 1 MiB flash cartridge");
    memset(rom, 0xFF, 0x100000);
    FILE *file = fopen(path, "rb");
    CHECK(file && fread(rom, 1, 0x20000, file) == 0x20000, "read ROM into flash cartridge");
    fclose(file);
    uint8_t *roll = rom + 0x20000, orders[30];
    memcpy(roll, sram, 0x20000);
    memset(orders, 255, sizeof(orders));
    orders[4] = 0; orders[17] = 1; orders[9] = 2; orders[12] = 3;
    write_roll(roll, orders);
    for (unsigned slot = 0; slot < 30; slot++) memset(photo_marker(roll, slot), 0, 7);
    paint_photo(roll, 4, 1); mark_photo(roll, 4, 1, 7);
    paint_photo(roll, 17, 2); mark_photo(roll, 17, 2, 7);
    paint_photo(roll, 9, 3); mark_photo(roll, 9, 3, 7);
    paint_photo(roll, 12, 0);
    return rom;
}

/* The camera roll already holds a group with the flash roll's ID, and every free slot has a stale marker. */
static void flash_camera_roll(void)
{
    uint8_t orders[30];
    memset(orders, 255, sizeof(orders));
    unsigned used = !strcmp(scenario, "flash-full") ? 28 : 3;
    for (unsigned slot = 0; slot < 30; slot++) {
        if (slot < used) orders[slot] = slot;
        if (slot < 3) mark_photo(sram, slot, slot + 1, 7);
        else if (slot < used) memset(photo_marker(sram, slot), 0, 7);
        else mark_photo(sram, slot, 2, 7);
    }
    write_roll(sram, orders);
}

static unsigned color_group(unsigned group, unsigned slots[3])
{
    unsigned found = 0;
    for (unsigned slot = 0; slot < 30; slot++) {
        uint8_t *marker = photo_marker(sram, slot);
        if (sram[0x11B2 + slot] >= 30 || memcmp(marker, "RGB\x01", 4)) continue;
        if ((unsigned)(marker[5] | marker[6] << 8) != group) continue;
        slots[marker[4] - 1] = slot;
        found++;
    }
    return found;
}

static void check_bars(const unsigned slots[3])
{
    for (unsigned channel = 0; channel < 3; channel++) for (unsigned bar = 0; bar < 8; bar++)
        CHECK(stored_pixel(slots[channel], bar * 16 + 8, 60) == ((bar & (4 >> channel)) ? 0 : 3),
              "restored channel keeps its own pixels");
}

static void confirm_yes(GB_gameboy_t *gb)
{
    press(gb, GB_KEY_A);
    press(gb, GB_KEY_RIGHT);
    press(gb, GB_KEY_A);
    frames(gb, 200);
}

static unsigned serial_bytes;
static void serial_start(GB_gameboy_t *gb, bool bit) { (void)gb; (void)bit; serial_bytes++; }
static bool serial_end(GB_gameboy_t *gb) { (void)gb; return true; }

static void flash_test(GB_gameboy_t *gb)
{
    unsigned slots[3];
    press(gb, GB_KEY_START);
    press(gb, GB_KEY_RIGHT);
    press(gb, GB_KEY_RIGHT);
    press(gb, GB_KEY_A);
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 4, "flash storage entered");
    screenshot("build/tests/flash-folder.png");
    if (!strcmp(scenario, "flash-load")) {
        press(gb, GB_KEY_SELECT);
        confirm_yes(gb);
        CHECK(photo_count() == 4, "loading a roll replaces the camera roll");
        CHECK(color_group(7, slots) == 3, "loaded color photo keeps exactly its three channels");
        CHECK(slots[0] == 4 && slots[1] == 17 && slots[2] == 9, "loaded channels keep their colors");
        check_bars(slots);
        press(gb, GB_KEY_B);
        press(gb, GB_KEY_LEFT);
        press(gb, GB_KEY_A);
        frames(gb, 400);
        CHECK(GB_read_memory(gb, symbol("_color_gallery_count")) == 2, "gallery shows one color and one ordinary photo");
        stock_checksums();
        fprintf(stderr, "PASS: a color photo survives loading its roll from flash\n");
        return;
    }
    CHECK(GB_read_memory(gb, symbol("_flash_image_slots")) == 2, "flash roll lists a color photo once");
    press(gb, GB_KEY_A);
    if (!strcmp(scenario, "flash-view")) {
        hicolor_address = symbol("_hicolor_active");
        press(gb, GB_KEY_A);
        frames(gb, 500);
        CHECK(wram[hicolor_address - 0xC000], "flash preview opens in color");
        screenshot("build/tests/flash-color.png");
        screen_bars();
        press(gb, GB_KEY_B);
        CHECK(!wram[hicolor_address - 0xC000], "closing the preview stops HiColor");
        press(gb, GB_KEY_RIGHT);
        press(gb, GB_KEY_A);
        frames(gb, 500);
        CHECK(!wram[hicolor_address - 0xC000], "ordinary flash photo previews in the selected palette");
        CHECK(pixels[30 * 160 + 80] != pixels[100 * 160 + 80], "ordinary flash photo is drawn");
        screenshot("build/tests/flash-ordinary.png");
        press(gb, GB_KEY_B);
        press(gb, GB_KEY_LEFT);
        press(gb, GB_KEY_SELECT);
        press(gb, GB_KEY_DOWN);
        press(gb, GB_KEY_DOWN);
        GB_set_serial_transfer_bit_start_callback(gb, serial_start);
        GB_set_serial_transfer_bit_end_callback(gb, serial_end);
        press(gb, GB_KEY_A);
        frames(gb, 300);
        unsigned color = serial_bytes / 8;
        CHECK(color >= 3 * 3584 && color < 3 * 3700, "color transfer sends three images");
        GB_connect_printer(gb, printed_image, NULL);
        press(gb, GB_KEY_SELECT);
        press(gb, GB_KEY_DOWN);
        press(gb, GB_KEY_A);
        frames(gb, 2000);
        CHECK(printed_green_rows >= 112, "printing a color photo sends its green channel");
        fprintf(stderr, "PASS: flash viewer groups, shows, transfers and prints a color photo\n");
        return;
    }
    uint8_t *before = malloc(0x20000);
    CHECK(before, "allocate SRAM snapshot");
    memcpy(before, sram, 0x20000);
    press(gb, GB_KEY_SELECT);
    screenshot("build/tests/flash-menu.png");
    confirm_yes(gb);
    if (!strcmp(scenario, "flash-full")) {
        CHECK(!memcmp(before + 0x1000, sram + 0x1000, 0x1F000), "a color photo is refused whole when three slots are not free");
        fprintf(stderr, "PASS: restoring a color photo needs three free slots\n");
        free(before);
        return;
    }
    free(before);
    CHECK(photo_count() == 6, "restoring a color photo adds three channels");
    CHECK(color_group(7, slots) == 3, "photos already on the roll keep their group");
    unsigned group = 0;
    for (unsigned slot = 3; slot < 30; slot++) if (sram[0x11B2 + slot] == 3) {
        uint8_t *marker = photo_marker(sram, slot);
        group = marker[5] | marker[6] << 8;
    }
    CHECK(group && group != 7 && color_group(group, slots) == 3, "restored color photo forms its own group");
    check_bars(slots);
    press(gb, GB_KEY_RIGHT);
    press(gb, GB_KEY_SELECT);
    confirm_yes(gb);
    CHECK(photo_count() == 7, "restoring an ordinary photo adds one");
    for (unsigned slot = 0; slot < 30; slot++) if (sram[0x11B2 + slot] == 6)
        CHECK(memcmp(photo_marker(sram, slot), "RGB", 3), "ordinary photo clears a stale color marker");
    CHECK(color_group(7, slots) == 3 && color_group(group, slots) == 3, "ordinary photo joins no color group");
    stock_checksums();
    fprintf(stderr, "PASS: color and ordinary photos restore from flash without mixing groups\n");
}

/* Red +0.75 EV, green -0.5 EV and blue +0.25 EV, as exposure times relative to the scene's. */
static void check_filter_exposures(void)
{
    static const unsigned per_mille[3] = {1682, 707, 1189};
    CHECK(base_exposure >= 0x100 && base_exposure < 0x8000, "scene exposure leaves room for each filter's change");
    for (unsigned i = 0; i < 3; i++) {
        long wanted = (long)base_exposure * per_mille[i] / 1000, error = exposures[i + 1] - wanted;
        fprintf(stderr, "filter %u: exposure %u, scene %u\n", i + 1, exposures[i + 1], base_exposure);
        CHECK(labs(error) <= wanted / 200 + 2, "each filter is exposed with its own change");
    }
    CHECK(resumed_exposure == base_exposure, "live view returns to the scene exposure");
}

static void confirm_photo(GB_gameboy_t *gb)
{
    unsigned photos = photo_count();
    frames(gb, 60);
    CHECK(photo_count() == photos, "a color photo waits for the save confirmation");
    press(gb, GB_KEY_A);
    frames(gb, 60);
    CHECK(photo_count() == photos + 3, "confirming saves the three channels");
}

static bool black_frame(void)
{
    for (unsigned i = 0; i < 160 * 144; i++) if (pixels[i] & 0xFFFFFF) return false;
    return true;
}

/* Counts the pictures of the status line, where the progress bar is, during one color photo. */
static void watch_shutter(GB_gameboy_t *gb)
{
    enum { LINE = 160 * 136, SIZE = 160 * 8 };
    uint32_t line[SIZE];
    unsigned black = 0, changes = 0, start = frame_number;
    bool sound = false;
    memcpy(line, pixels + LINE, sizeof(line));
    memset(requests, 0, sizeof(requests));
    GB_set_key_state(gb, GB_KEY_A, true);
    while ((!requests[3] || pending_capture) && frame_number < start + 300) {
        frames(gb, 1);
        if (frame_number == start + 4) GB_set_key_state(gb, GB_KEY_A, false);
        sound |= !requests[2] && GB_read_memory(gb, 0xFF26) & 0x0F;
        black += black_frame();
        if (memcmp(line, pixels + LINE, sizeof(line))) changes++;
        memcpy(line, pixels + LINE, sizeof(line));
        if (requests[3] == 1 && exposed == 20) screenshot("build/tests/shutter-progress.png");
    }
    CHECK(requests[1] == 1 && requests[2] == 1 && requests[3] == 1, "three exposures were taken");
    for (unsigned i = 0; i < 60; i++) frames(gb, 1), black += black_frame();
    fprintf(stderr, "sound %d, %u changes of the status line, %u black frames\n", sound, changes, black);
    CHECK(sound, "the shutter sounds at the first exposure");
    CHECK(changes >= 3, "the status line follows each exposure");
    CHECK(!black, "the screen stays on");
}

static void color_shutter_test(GB_gameboy_t *gb)
{
    unsigned options = symbol("_camera_state");
    static uint8_t before[15 * 0x2000];
    GB_write_memory(gb, symbol("_color_enabled"), 1);
    exposure_frames = 30;
    frames(gb, 60);
    memcpy(before, sram + 0x2000, sizeof(before));
    watch_shutter(gb);
    screenshot("build/tests/shutter-confirm.png");
    unsigned previews = requests[0];
    press(gb, GB_KEY_B);
    frames(gb, 120);
    CHECK(!memcmp(before, sram + 0x2000, sizeof(before)), "a discarded photo changes nothing in the roll");
    CHECK(requests[0] > previews, "live view resumes after a discarded photo");
    watch_shutter(gb);
    confirm_photo(gb);
    GB_write_memory(gb, options + 4, GB_read_memory(gb, options + 4) & ~8);
    watch_shutter(gb);
    CHECK(photo_count() == 6, "with confirmation off, the photo is saved at once");
    stock_checksums();
    fprintf(stderr, "PASS: a color photo sounds, shows its progress and asks before saving\n");
}

/* Holding Start in manual mode takes one automatic exposure step per picture. */
static void auto_once_test(GB_gameboy_t *gb)
{
    unsigned options = symbol("_camera_state"), black = 0;
    press(gb, GB_KEY_B);
    GB_write_memory(gb, options, GB_read_memory(gb, options) & 0xF0);
    press(gb, GB_KEY_A);
    frames(gb, 60);
    for (unsigned i = 0; i < 6; i++) press(gb, GB_KEY_DOWN);
    unsigned before = sensor[2] << 8 | sensor[3];
    GB_set_key_state(gb, GB_KEY_START, true);
    for (unsigned i = 0; i < 120; i++) frames(gb, 1), black += black_frame();
    GB_set_key_state(gb, GB_KEY_START, false);
    for (unsigned i = 0; i < 60; i++) frames(gb, 1), black += black_frame();
    fprintf(stderr, "exposure %u to %u, %u black frames\n", before, sensor[2] << 8 | sensor[3], black);
    CHECK((sensor[2] << 8 | sensor[3]) != (int)before, "Start adjusts the exposure");
    CHECK(!black, "the screen stays on while the exposure settles");
    fprintf(stderr, "PASS: one-time automatic exposure does not flash\n");
}

static void filter_exposure_test(GB_gameboy_t *gb)
{
    check_filter_exposures();
    for (unsigned slot = 0; slot < 30; slot++) if (sram[0x11B2 + slot] < 30) {
        /* The camera registers are spread over the thumbnail's hidden last row. */
        uint8_t *exposure = photo_record(sram, slot) + 0xEC0 + 10;
        CHECK((exposure[0] << 8 | exposure[1]) == exposures[photo_marker(sram, slot)[4]], "each photo records its own exposure");
    }
    CHECK(GB_save_battery(gb, "build/tests/filter-exposure.sav") == 0, "save filter exposures");
    GB_reset(gb);
    CHECK(GB_load_battery(gb, "build/tests/filter-exposure.sav") == 0, "reload filter exposures after power cycle");
    prompt_count = prompt_mask = 0;
    base_exposure = 0;
    adjust_filters = false;
    memset(exposures, 0, sizeof(exposures));
    frames(gb, 600);
    if (GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) != 1) press(gb, GB_KEY_A);
    frames(gb, 200);
    press(gb, GB_KEY_A);
    frames(gb, 1300);
    confirm_photo(gb);
    CHECK(photo_count() == 6, "second color photo captured");
    check_filter_exposures();
    stock_checksums();
    fprintf(stderr, "PASS: each filter keeps its own exposure, also after a power cycle\n");
}

/* Ten color photos of four bars each, rotating red, green and blue from one photo to the next. */
static bool browse_lit(unsigned photo, unsigned channel, unsigned bar)
{
    static const uint8_t bars[4] = {1, 3, 6, 7};
    return bars[bar] & (4 >> ((photo + channel) % 3));
}

static void browse_roll(void)
{
    uint8_t orders[30];
    for (unsigned slot = 0; slot < 30; slot++) {
        unsigned photo = slot / 3, channel = slot % 3;
        orders[slot] = slot;
        for (unsigned y = 0; y < 112; y++) for (unsigned x = 0; x < 16; x++)
            memset(photo_record(sram, slot) + (y / 8 * 16 + x) * 16 + (y & 7) * 2, browse_lit(photo, channel, x / 4) ? 0 : 0xFF, 2);
        mark_photo(sram, slot, channel + 1, photo + 1);
    }
    write_roll(sram, orders);
}

static uint32_t browse_color(unsigned photo, unsigned bar)
{
    uint32_t color = 0;
    for (unsigned channel = 0; channel < 3; channel++) color = color << 8 | (browse_lit(photo, channel, bar) ? 0xFF : 0);
    return color;
}

/* Gray shows the green channel, which the default palette draws in black and white. */
static bool browse_shown(unsigned photo, bool gray)
{
    for (unsigned y = 16; y < 128; y++) for (unsigned x = 16; x < 144; x++) {
        uint32_t color = browse_color(photo, (x - 16) / 32);
        if (gray) color = color & 0xFF00 ? 0xFFFFFF : 0;
        if (pixels[y * 160 + x] != color) return false;
    }
    return true;
}

static void tap(GB_gameboy_t *gb, GB_key_t key)
{
    GB_set_key_state(gb, key, true);
    frames(gb, 3);
    GB_set_key_state(gb, key, false);
}

static unsigned wait_shown(GB_gameboy_t *gb, unsigned photo, bool gray, unsigned limit)
{
    unsigned waited = 0;
    while (!browse_shown(photo, gray) && waited < limit) { frames(gb, 1); waited++; }
    return waited;
}

static void browse_test(GB_gameboy_t *gb)
{
    hicolor_address = symbol("_hicolor_active");
    bool *active = (bool *)&wram[hicolor_address - 0xC000];
    press(gb, GB_KEY_START);
    press(gb, GB_KEY_RIGHT);
    tap(gb, GB_KEY_A);
    unsigned waited = wait_shown(gb, 0, true, 200);
    CHECK(waited < 100, "the gallery opens with a gray version of the color photo");
    for (unsigned photo = 1; photo < 5; photo++) {
        frames(gb, 14);
        tap(gb, GB_KEY_RIGHT);
        waited = wait_shown(gb, photo, true, 200);
        fprintf(stderr, "photo %u shown after %u frames\n", photo + 1, waited + 3);
        CHECK(waited < 40, "the next photo appears without waiting for the conversion");
        CHECK(!*active, "a photo skipped early is not converted");
    }
    screenshot("build/tests/browse-gray.png");
    /* Every frame until the color version is complete shows one or the other. */
    unsigned mixed = 0, conversion = 0;
    while (!browse_shown(4, false) && conversion < 400) {
        mixed += !browse_shown(4, true);
        frames(gb, 1);
        conversion++;
    }
    fprintf(stderr, "color followed after %u frames with %u mixed frames\n", conversion, mixed);
    CHECK(conversion < 300, "the photo turns to color by itself");
    CHECK(mixed <= 2, "color replaces gray without passing through a broken picture");
    frames(gb, 30);
    CHECK(browse_shown(4, false) && *active, "the color version stays");
    press(gb, GB_KEY_SELECT);
    CHECK(!*active, "HiColor stops for the menu");
    for (unsigned y = 60; y < 120; y++) for (unsigned x = 100; x < 144; x++)
        CHECK(pixels[y * 160 + x] == (browse_color(4, (x - 16) / 32) & 0xFF00 ? 0xFFFFFF : 0), "the gray version shows beside the menu");
    press(gb, GB_KEY_B);
    CHECK(browse_shown(4, false), "closing the menu restores the converted photo");
    frames(gb, 20);
    tap(gb, GB_KEY_LEFT);
    CHECK(wait_shown(gb, 3, true, 200) < 40, "the previous photo appears at once too");
    frames(gb, 40);
    press(gb, GB_KEY_SELECT);
    CHECK(!*active, "the menu opens during a conversion");
    screenshot("build/tests/browse-menu.png");
    press(gb, GB_KEY_B);
    frames(gb, 300);
    CHECK(browse_shown(3, false), "the conversion resumes after the menu closes");

    tap(gb, GB_KEY_A);
    frames(gb, 60);
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 2 && !*active, "thumbnails open before they are converted");
    screenshot("build/tests/browse-thumbnails-gray.png");
    for (unsigned move = 0; move < 3; move++) {
        uint8_t x = GB_read_memory(gb, 0xFE01);
        tap(gb, move == 1 ? GB_KEY_RIGHT : GB_KEY_LEFT);
        for (waited = 3; waited < 60 && GB_read_memory(gb, 0xFE01) == x; waited++) frames(gb, 1);
        fprintf(stderr, "cursor moved after %u frames\n", waited);
        CHECK(waited < 15, "the cursor moves during thumbnail conversion");
        CHECK(!*active, "conversion continues after the cursor moves");
        frames(gb, 20);
    }
    for (waited = 0; waited < 600 && !*active; waited++) frames(gb, 1);
    fprintf(stderr, "ten color thumbnails finished after %u more frames\n", waited);
    CHECK(waited < 200, "moving the cursor keeps the thumbnails already converted");
    frames(gb, 5);
    screenshot("build/tests/browse-thumbnails.png");
    for (unsigned photo = 0; photo < 10; photo++) for (unsigned x = 0; x < 32; x++) {
        if (photo == 2) continue; /* under the cursor */
        CHECK(pixels[(8 + photo / 4 * 32 + 6) * 160 + 16 + photo % 4 * 32 + x] == browse_color(photo, x / 8), "each thumbnail has its own colors");
    }
    tap(gb, GB_KEY_A);
    frames(gb, 60);
    CHECK(*active, "selecting a converted thumbnail keeps the color page");
    screenshot("build/tests/browse-selected.png");
    press(gb, GB_KEY_B);
    frames(gb, 120);
    CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 1, "back to the gallery");
    fprintf(stderr, "PASS: photos and thumbnails respond while color conversion runs\n");
}

/* Bytes sent over the link cable */
static uint8_t link_data[0x10000];
static unsigned link_bits;
static void link_start(GB_gameboy_t *gb, bool bit)
{
    (void)gb;
    unsigned at = link_bits++ / 8;
    if (at < sizeof(link_data)) link_data[at] = link_data[at] << 1 | bit;
}

static void color_group_bars(unsigned group, unsigned slots[3])
{
    CHECK(color_group(group, slots) == 3, "every color photo is a complete group");
    for (unsigned channel = 0; channel < 3; channel++) for (unsigned bar = 0; bar < 8; bar++)
        CHECK(stored_pixel(slots[channel], bar * 16 + 8, 60) == ((bar & (4 >> channel)) ? 0 : 3), "saved channel matches fixed RGB color bars");
}

static void wait_shots(GB_gameboy_t *gb, unsigned count)
{
    for (unsigned i = 0; i < 3000 && shot_count < count; i++) frames(gb, 1);
    CHECK(shot_count >= count, "the series continues with another color photo");
}

/* The options are the same bytes that the trigger, action and AEB menus change. */
static void shoot_test(GB_gameboy_t *gb)
{
    enum { TIMER = 1, REPEAT, AEB };
    enum { SAVE, PRINT, PRINT_SAVE, TRANSFER, TRANSFER_SAVE };
    unsigned options = symbol("_camera_state"), slots[3], used = photo_count();
    unsigned trigger = bracket ? AEB : REPEAT;
    unsigned action = strstr(scenario, "print") ? PRINT : strstr(scenario, "transfer") ? TRANSFER_SAVE : SAVE;
    bool stopped = !strcmp(scenario, "repeat-stop") || !strcmp(scenario, "repeat-print-stop");
    GB_write_memory(gb, options, (GB_read_memory(gb, options) & 0x0F) | trigger << 4);
    GB_write_memory(gb, options + 1, (GB_read_memory(gb, options + 1) & 0xF0) | action);
    GB_write_memory(gb, options + 5, 3);
    GB_write_memory(gb, options + 6, 3);
    GB_write_memory(gb, options + 8, !strcmp(scenario, "bracket-large") ? 7 : 1);
    GB_write_memory(gb, options + 9, 0);
    GB_write_memory(gb, symbol("_color_enabled"), 1);
    frames(gb, 60);
    uint8_t *before = malloc(15 * 0x2000);
    CHECK(before, "allocate SRAM snapshot");
    memcpy(before, sram + 0x2000, 15 * 0x2000);
    if (action == PRINT && strcmp(scenario, "bracket-print-none")) GB_connect_printer(gb, printed_image, NULL);
    if (action == TRANSFER_SAVE) {
        GB_set_serial_transfer_bit_start_callback(gb, link_start);
        GB_set_serial_transfer_bit_end_callback(gb, serial_end);
    }
    shot_count = 0;
    unsigned camera = GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE"));
    unsigned previews = requests[0], scene = sensor[2] << 8 | sensor[3];
    press(gb, GB_KEY_A);
    if (!strcmp(scenario, "repeat-stop")) {
        wait_shots(gb, 6);
        frames(gb, 60);
        screenshot("build/tests/repeat.png");
        press(gb, GB_KEY_B);
    }
    if (!strcmp(scenario, "repeat-print-stop")) {
        wait_shots(gb, 6);
        frames(gb, 240);
        screenshot("build/tests/color-printing.png");
        GB_set_key_state(gb, GB_KEY_B, true);
        frames(gb, 10);
        GB_set_key_state(gb, GB_KEY_B, false);
    }
    if (trigger == REPEAT && !stopped && used < 24) {
        wait_shots(gb, 6);
        frames(gb, 60);
        CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == camera, "the camera stays open during a series");
        screenshot("build/tests/repeat.png");
    }
    frames(gb, !strcmp(scenario, "bracket-large") ? 5000 : 3500);
    fprintf(stderr, "%s: %u exposures, %u photos, scene %u\n", scenario, shot_count, photo_count(), scene);
    CHECK(!wram[symbol("_camera_shutter_timer") - 0xC000] && !wram[symbol("_camera_repeat_counter") - 0xC000], "the series ends");
    CHECK(requests[0] > previews + 5, "live preview resumes after the series");
    CHECK((sensor[2] << 8 | sensor[3]) == (int)scene, "live view returns to the scene exposure");
    screenshot("build/tests/shoot-done.png");
    if (!strcmp(scenario, "bracket-cancel") || !strcmp(scenario, "bracket-space")) {
        CHECK(photo_count() == used, "no photo is kept from an unfinished bracket");
        for (unsigned slot = 0; slot < used; slot++)
            CHECK(!memcmp(before + (photo_record(sram, slot) - sram - 0x2000), photo_record(sram, slot), 0x1000), "existing photos stay as they were");
        if (roll_full_message) CHECK(!shot_count, "a bracket that does not fit is refused before the first exposure");
        else CHECK(prompt_count == 3 && shot_count == 6, "B cancels at the last filter, after two filters took every exposure");
        CHECK(roll_full_message == !strcmp(scenario, "bracket-space"), "the message names the slots a bracket needs");
        fprintf(stderr, "PASS: %s keeps the camera roll\n", scenario);
        free(before);
        return;
    }
    free(before);
    unsigned photos = !strcmp(scenario, "bracket-large") ? 9 : !strcmp(scenario, "repeat-full") ? 2 : stopped ? 2 : 3;
    CHECK(photo_count() == used + photos * 3, "every trigger saves one color photo");
    CHECK(shot_count == photos * 3, "three exposures per color photo");
    CHECK(roll_full_message == !strcmp(scenario, "repeat-full"), "a full roll ends the series with its message");
    /* Slot 11 starts with a lone marker of group 1, which counts only when that slot is in the roll. */
    unsigned found = 0;
    for (unsigned group = used > 11 ? 2 : 1; group < 16; group++) {
        if (!color_group(group, slots)) continue;
        color_group_bars(group, slots);
        found++;
    }
    CHECK(found == photos, "each color photo has its own group");
    for (unsigned i = 0; i < shot_count; i++) {
        unsigned photo = i / 3, channel = i % 3 + 1;
        if (!host_handshake) { photo = i % photos; channel = i / photos + 1; }
        CHECK(shots[i].channel == channel, host_handshake ? "a host sees whole photos in turn" : "each filter goes on once for all exposures");
        double wanted = scene;
        if (bracket) {
            int step = (int)photo - (int)photos / 2;
            for (; step < 0; step++) wanted *= 7.0 / 8;
            for (; step > 0; step--) wanted *= 9.0 / 8;
        }
        if (adjust_filters) wanted *= (const double[]){1.6818, 0.7071, 1.1892}[channel - 1];
        double error = shots[i].exposure - wanted;
        fprintf(stderr, "photo %u channel %u exposure %u, wanted %.0f\n", photo + 1, channel, shots[i].exposure, wanted);
        CHECK(error < wanted / 100 + 8 && error > -wanted / 100 - 8, "each photo has its step of the bracket");
        unsigned matches = 0;
        for (unsigned slot = 0; slot < 30; slot++) {
            uint8_t *exposure = photo_record(sram, slot) + 0xEC0 + 10;
            if (sram[0x11B2 + slot] == used + photo * 3 + channel - 1)
                matches += photo_marker(sram, slot)[4] == channel && (exposure[0] << 8 | exposure[1]) == shots[i].exposure;
        }
        CHECK(matches == 1, "the roll lists the photos in order, each with its own exposure");
    }
    if (action == PRINT) {
        unsigned prints = !strcmp(scenario, "bracket-print-none") ? 0 : photos;
        fprintf(stderr, "printer received %u green rows\n", printed_green_rows);
        CHECK(stopped ? printed_green_rows >= 112 && printed_green_rows <= 224 : printed_green_rows == prints * 112, "the printer gets the green channel of every photo");
    }
    if (action == TRANSFER_SAVE) {
        unsigned at = 0;
        for (unsigned position = 0; position < photos * 3; position++) {
            unsigned slot = 0;
            while (slot < 30 && sram[0x11B2 + slot] != used + position) slot++;
            uint8_t *image = photo_record(sram, slot);
            while (at + 3584 <= link_bits / 8 && memcmp(link_data + at, image, 3584)) at++;
            CHECK(at + 3584 <= link_bits / 8, "every channel of every photo is sent in order");
            at += 3584;
        }
        CHECK(link_bits / 8 < photos * 3 * 3700, "nothing else is sent");
    }
    stock_checksums();
    CHECK(GB_save_battery(gb, "build/tests/shoot.sav") == 0, "save the series");
    fprintf(stderr, "PASS: %s saves %u color photos\n", scenario, photos);
}

/* A bright scene switches assisted and automatic exposure to another dither matrix. */
static void auto_dither_test(GB_gameboy_t *gb)
{
    unsigned options = symbol("_camera_state");
    press(gb, GB_KEY_B);
    GB_write_memory(gb, options, (GB_read_memory(gb, options) & 0xF0) | 1); /* assisted mode */
    press(gb, GB_KEY_A);
    press(gb, GB_KEY_DOWN); /* loads the sensor registers of this mode */
    press(gb, GB_KEY_UP);
    unsigned exposure = sensor[2] << 8 | sensor[3];
    uint8_t matrix[48];
    memcpy(matrix, sensor + 6, sizeof(matrix));
    for (unsigned i = 0; i < 6; i++) press(gb, GB_KEY_DOWN);
    fprintf(stderr, "exposure %u to %u\n", exposure, sensor[2] << 8 | sensor[3]);
    CHECK((sensor[2] << 8 | sensor[3]) < 96, "the exposure reaches the range for bright scenes");
    CHECK(memcmp(matrix, sensor + 6, sizeof(matrix)), "a bright scene has its own dither matrix");
    for (unsigned i = 0; i < 6; i++) press(gb, GB_KEY_UP);
    CHECK((sensor[2] << 8 | sensor[3]) == (int)exposure, "the exposure returns to where it was");
    CHECK(!memcmp(matrix, sensor + 6, sizeof(matrix)), "the dither matrix returns with the exposure");
    fprintf(stderr, "PASS: dithering follows the exposure in both directions\n");
}

static void timer_test(GB_gameboy_t *gb)
{
    unsigned options = symbol("_camera_state"), timer = symbol("_camera_shutter_timer") - 0xC000;
    GB_write_memory(gb, options, (GB_read_memory(gb, options) & 0x0F) | 1 << 4);
    GB_write_memory(gb, options + 5, 10);
    GB_write_memory(gb, options + 4, GB_read_memory(gb, options + 4) & ~8); /* no confirmation */
    unsigned photos = photo_count(), start = frame_number;
    GB_set_key_state(gb, GB_KEY_A, true);
    while (!wram[timer] && frame_number < start + 60) frames(gb, 1);
    GB_set_key_state(gb, GB_KEY_A, false);
    CHECK(wram[timer] == 10, "A starts the timer");
    start = frame_number;
    while (wram[timer] && frame_number < start + 1000) frames(gb, 1);
    fprintf(stderr, "a ten second timer took %u frames\n", frame_number - start);
    CHECK(frame_number - start >= 598 && frame_number - start <= 602, "a timer second is 60 frames");
    frames(gb, 120);
    CHECK(photo_count() == photos + 1, "the timer takes one photo");
    fprintf(stderr, "PASS: the timer is exact\n");
}

static void timer_popup_test(GB_gameboy_t *gb)
{
    unsigned options = symbol("_camera_state"), timer = symbol("_camera_shutter_timer") - 0xC000;
    GB_write_memory(gb, options, (GB_read_memory(gb, options) & 0x0F) | 1 << 4);
    GB_write_memory(gb, options + 5, 3);
    GB_write_memory(gb, options + 4, GB_read_memory(gb, options + 4) & ~8); /* no confirmation */
    unsigned photos = photo_count();
    press(gb, GB_KEY_A);
    CHECK(wram[timer], "A starts the timer");
    press(gb, GB_KEY_SELECT);
    frames(gb, 300);
    screenshot("build/tests/timer-popup.png");
    press(gb, GB_KEY_B);
    frames(gb, 300);
    screenshot("build/tests/timer-closed.png");
    CHECK(photo_count() == photos, "opening the menu cancels the timer");
    fprintf(stderr, "PASS: the menu cancels a running timer\n");
}

/* Everything that needs VBlank relies on sync_vblank() returning inside it. */
static unsigned sync_entry, sync_return, sync_stack, sync_calls, sync_late;
static void watch_sync(GB_gameboy_t *gb, uint16_t address, uint8_t opcode)
{
    (void)opcode;
    if (address == sync_entry) {
        sync_stack = GB_get_registers(gb)->sp;
        sync_return = GB_read_memory(gb, sync_stack) | GB_read_memory(gb, sync_stack + 1) << 8;
    } else if (sync_return && address == sync_return && GB_get_registers(gb)->sp == sync_stack + 2) {
        unsigned line = GB_read_memory(gb, 0xFF44);
        sync_calls++;
        if (line < 144) sync_late++;
        sync_return = 0;
    }
}

static void vblank_wait_test(GB_gameboy_t *gb)
{
    sync_entry = symbol("_sync_vblank");
    GB_set_execution_callback(gb, watch_sync);
    press(gb, GB_KEY_B);
    frames(gb, 3000);
    GB_set_execution_callback(gb, NULL);
    fprintf(stderr, "%u of %u waits ended outside VBlank\n", sync_late, sync_calls);
    CHECK(sync_calls > 2900, "the menu waits for every frame");
    CHECK(!sync_late, "a wait for VBlank ends inside it");
    fprintf(stderr, "PASS: every wait for VBlank ends inside it\n");
}

/* Pic'n'Rec needs normal speed, so switching to double speed must drop every action that uses it. */
static void speed_action_test(GB_gameboy_t *gb)
{
    unsigned options = symbol("_camera_state");
    for (unsigned action = 5; action <= 7; action++) {
        press(gb, GB_KEY_B);
        GB_write_memory(gb, options + 1, (GB_read_memory(gb, options + 1) & 0xF0) | action);
        GB_write_memory(gb, options + 4, GB_read_memory(gb, options + 4) & ~0x40);
        for (unsigned i = 0; i < 3; i++) press(gb, GB_KEY_RIGHT);
        press(gb, GB_KEY_A);
        for (unsigned i = 0; i < 10; i++) press(gb, GB_KEY_DOWN);
        press(gb, GB_KEY_A);
        CHECK(GB_read_memory(gb, options + 4) & 0x40, "double speed is on");
        CHECK(!(GB_read_memory(gb, options + 1) & 0x0F), "double speed returns the action to saving");
        press(gb, GB_KEY_B);
        for (unsigned i = 0; i < 3; i++) press(gb, GB_KEY_LEFT);
        press(gb, GB_KEY_A);
    }
    fprintf(stderr, "PASS: double speed drops the Pic'n'Rec actions\n");
}

/* One damaged photo record must not cost the sensor calibration, which stock software cannot restore. */
static void repair_test(GB_gameboy_t *gb)
{
    enum { CALIBRATION = 2 * 0x2000 + 0xFF2, ECHO = 8 * 0x2000 + 0x1FF2 };
    uint8_t calibration[14];
    CHECK(!memcmp(sram + CALIBRATION, sram + ECHO, sizeof(calibration)), "the fixture has two equal calibration copies");
    memcpy(calibration, sram + CALIBRATION, sizeof(calibration));
    for (unsigned damaged = 0; damaged < 2; damaged++) {
        sram[4 * 0x2000 + 0xF10] ^= 0xFF;
        sram[4 * 0x2000 + 0xF10 + 0x5C] ^= 0x55;
        if (damaged) sram[CALIBRATION + 3] ^= 0x10;
        CHECK(GB_save_battery(gb, "build/tests/repair.sav") == 0, "save the damaged roll");
        GB_reset(gb);
        CHECK(GB_load_battery(gb, "build/tests/repair.sav") == 0, "load the damaged roll");
        frames(gb, 600);
        CHECK(GB_read_memory(gb, symbol("_protected_status")) == (damaged ? 0x18 : 0x08), "only damaged blocks are reset");
        CHECK(!memcmp(sram + CALIBRATION, sram + ECHO, sizeof(calibration)), "the calibration copies are equal again");
        CHECK(!memcmp(sram + CALIBRATION, calibration, sizeof(calibration)) == !damaged, "an intact calibration survives a repair");
        stock_checksums();
    }
    fprintf(stderr, "PASS: a repair keeps the sensor calibration\n");
}

int main(int argc, char **argv)
{
    CHECK(argc >= 5 && argc <= 7, "usage: color_camera ROM SYMBOLS SAVE BOOT_ROM [SCENARIO] [cgb|agb|dmg]; see tests/sameboy/README.md");
    if (argc >= 6) scenario = argv[5];
    bool flash_scenario = !strncmp(scenario, "flash-", 6);
    shooting = !strncmp(scenario, "repeat", 6) || !strncmp(scenario, "bracket", 7);
    bracket = !strncmp(scenario, "bracket", 7);
    static const char *shoot_scenarios = " repeat repeat-stop repeat-full repeat-print-stop repeat-transfer"
        " bracket bracket-large bracket-filters bracket-cancel bracket-space bracket-print bracket-print-none bracket-transfer ";
    char listed[40];
    snprintf(listed, sizeof(listed), " %s ", scenario);
    CHECK((shooting && strstr(shoot_scenarios, listed)) || !strcmp(scenario, "flash-load") || !strcmp(scenario, "flash-view") || !strcmp(scenario, "flash-restore") || !strcmp(scenario, "flash-full") ||
          !strcmp(scenario, "browse") || !strcmp(scenario, "auto-dither") || !strcmp(scenario, "timer") || !strcmp(scenario, "timer-popup") || !strcmp(scenario, "speed-action") || !strcmp(scenario, "repair") || !strcmp(scenario, "vblank-wait") || !strcmp(scenario, "color-shutter") || !strcmp(scenario, "auto-once") || !strcmp(scenario, "last-slots") || !strcmp(scenario, "filter-exposure") || !strcmp(scenario, "normal") || !strcmp(scenario, "color") || !strcmp(scenario, "filters") ||
          !strcmp(scenario, "cancel") || !strcmp(scenario, "no-space") || !strcmp(scenario, "bad-version") ||
          !strcmp(scenario, "compat") || !strcmp(scenario, "gray") || !strcmp(scenario, "fresh") ||
          !strcmp(scenario, "fresh-zero") || !strcmp(scenario, "fresh-color") || !strcmp(scenario, "fresh-sensor") || !strcmp(scenario, "stress") ||
          !strcmp(scenario, "cancel-red") || !strcmp(scenario, "cancel-blue") || !strcmp(scenario, "ui") || !strcmp(scenario, "transitions") || !strcmp(scenario, "font-boundary") ||
          !strcmp(scenario, "shuffled") || !strcmp(scenario, "incomplete") || !strcmp(scenario, "duplicate") || !strcmp(scenario, "neutral"), "known scenario");
    if (!strcmp(scenario, "cancel-red")) cancel_channel = 1;
    if (!strcmp(scenario, "cancel-blue")) cancel_channel = 3;
    if (!strcmp(scenario, "bracket-cancel")) cancel_channel = 3;
    adjust_filters = !strcmp(scenario, "filter-exposure") || !strcmp(scenario, "bracket-filters");
    host_handshake = strncmp(scenario, "filter", 6) && strncmp(scenario, "cancel", 6) && strcmp(scenario, "bad-version") &&
        strcmp(scenario, "bracket-filters") && strcmp(scenario, "bracket-cancel");
    symbols_path = argv[2];
    GB_model_t model = GB_MODEL_CGB_E;
    if (argc == 7) {
        CHECK(!strcmp(argv[6], "cgb") || !strcmp(argv[6], "agb") || !strcmp(argv[6], "dmg"), "known hardware model");
        if (!strcmp(argv[6], "agb")) model = GB_MODEL_AGB_A;
        if (!strcmp(argv[6], "dmg")) model = GB_MODEL_DMG_B;
    }
    GB_gameboy_t *gb = GB_init(GB_alloc(), model);
    advance_entry = model == GB_MODEL_AGB_A;
    CHECK(gb, "allocate SameBoy");
    GB_set_pixels_output(gb, pixels);
    GB_set_rgb_encode_callback(gb, rgb);
    GB_set_color_correction_mode(gb, GB_COLOR_CORRECTION_DISABLED);
    FILE *rom = fopen(argv[1], "rb");
    CHECK(rom && !fseek(rom, 0, SEEK_END), "open ROM for flash-layout check");
    CHECK(ftell(rom) == 0x20000, "128 KiB ROM preserves the existing flash-roll layout");
    fclose(rom);
    CHECK(GB_load_rom(gb, argv[1]) == 0, "load ROM");
    CHECK(GB_load_battery(gb, argv[3]) == 0, "load disposable save");
    CHECK(GB_load_boot_rom(gb, argv[4]) == 0, "load open-source boot ROM");
    size_t size;
    sram = GB_get_direct_access(gb, GB_DIRECT_ACCESS_CART_RAM, &size, NULL);
    CHECK(sram && size >= 0x20000, "128 KiB camera SRAM");
    uint8_t original_sram[0x20000];
    if (!strcmp(scenario, "compat")) memcpy(original_sram, sram, sizeof(original_sram));
    else if (!strncmp(scenario, "fresh", 5)) memset(sram, !strcmp(scenario, "fresh-zero") ? 0 : 0xFF, 0x20000);
    else if (!strcmp(scenario, "browse")) browse_roll();
    else empty_roll();
    if (flash_scenario) {
        uint8_t *cartridge = flash_rom(argv[1]);
        GB_load_rom_from_buffer(gb, cartridge, 0x100000);
        free(cartridge);
        sram = GB_get_direct_access(gb, GB_DIRECT_ACCESS_CART_RAM, &size, NULL);
        CHECK(sram && size >= 0x20000 && GB_load_battery(gb, argv[3]) == 0, "reload save after inserting the flash cartridge");
        flash_camera_roll();
    }
    uint8_t original_request[16];
    memcpy(original_request, sram + 0xF0, sizeof(original_request));
    wram = GB_get_direct_access(gb, GB_DIRECT_ACCESS_RAM, &size, NULL);
    CHECK(wram && size >= (model == GB_MODEL_DMG_B ? 0x2000 : 0x8000), "hardware WRAM size");
    GB_set_camera_update_request_callback(gb, capture_request);
    GB_set_camera_get_pixel_callback(gb, camera_pixel);
    GB_set_write_memory_callback(gb, memory_write);
    message_address = symbol("_MessageBox");
    text_address = symbol("_text_buffer");
    GB_set_read_memory_callback(gb, memory_read);
    frames(gb, 600);
    if (!strcmp(scenario, "font-boundary")) {
        font_boundary_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    if (!strncmp(scenario, "fresh", 5)) {
        screenshot("build/tests/fresh-boot.png");
        CHECK(photo_count() == 0, "fresh SRAM starts with an empty camera roll");
        CHECK(!GB_read_memory(gb, symbol("_protected_status")), "fresh SRAM is initialized without reporting corruption");
        CHECK(GB_read_memory(gb, symbol("_color_enabled")), "Color defaults to On for new settings");
        unsigned options = symbol("_camera_state");
        CHECK((GB_read_memory(gb, options + 4) & 0x51) == 0x51,
              "fresh settings enable fast printing, IR shutter, and double speed");
        CHECK(GB_read_memory(gb, options + 7) & 0x20, "fresh settings enable CGB DMA");
        CHECK(GB_read_memory(gb, 0xFF4D) & 0x80, "fresh settings apply double speed at boot");
    }
    if (model != GB_MODEL_DMG_B && strcmp(scenario, "compat") && strcmp(scenario, "fresh-color") && strcmp(scenario, "ui")) GB_write_memory(gb, symbol("_color_enabled"), 0);
    if (model == GB_MODEL_AGB_A) CHECK(GB_read_memory(gb, symbol("__is_ADVANCE")), "ROM detects Advance entry registers on AGB model");
    if (GB_read_memory(gb, symbol("_OLD_PROGRAM_STATE")) >= 5) press(gb, GB_KEY_START);
    if (!strcmp(scenario, "browse")) {
        press(gb, GB_KEY_B);
        browse_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    if (flash_scenario) {
        flash_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    if (!strcmp(scenario, "transitions")) {
        transitions_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    if (!strcmp(scenario, "ui")) {
        ui_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    if (!strcmp(scenario, "compat")) {
        press(gb, GB_KEY_START);
        press(gb, GB_KEY_RIGHT);
        press(gb, GB_KEY_A);
        CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 1, "old release gallery entered");
        CHECK(GB_read_memory(gb, symbol("_used_slots")) == 3, "unmodified release lists three ordinary photos");
        for (unsigned channel = 1; channel <= 3; channel++) {
            char path[80];
            snprintf(path, sizeof(path), "build/tests/legacy-%u.png", channel);
            screenshot(path);
            press(gb, GB_KEY_RIGHT);
        }
        stock_checksums();
        CHECK(!memcmp(original_sram, sram, sizeof(original_sram)), "old release leaves all SRAM unchanged while viewing color save");
        fprintf(stderr, "PASS: unmodified release lists three grayscale photos; all 128 KiB SRAM unchanged\n");
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    press(gb, GB_KEY_A);
    frames(gb, 120);
    CHECK(invalid_requests == 0, "preview exposure contains RGB? version 1 request");
    CHECK(requests[0] > 0, "ordinary brightness preview observed");
    CHECK(requests[1] + requests[2] + requests[3] == 0, "Color off does not request an RGB exposure");
    if (!strcmp(scenario, "auto-dither") || !strncmp(scenario, "timer", 5) || !strcmp(scenario, "speed-action") || !strcmp(scenario, "repair") || !strcmp(scenario, "vblank-wait") || !strcmp(scenario, "color-shutter") || !strcmp(scenario, "auto-once")) {
        if (!strcmp(scenario, "auto-dither")) auto_dither_test(gb);
        else if (!strcmp(scenario, "speed-action")) speed_action_test(gb);
        else if (!strcmp(scenario, "repair")) repair_test(gb);
        else if (!strcmp(scenario, "vblank-wait")) vblank_wait_test(gb);
        else if (!strcmp(scenario, "color-shutter")) color_shutter_test(gb);
        else if (!strcmp(scenario, "auto-once")) auto_once_test(gb);
        else if (!strcmp(scenario, "timer")) timer_test(gb);
        else timer_popup_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    if (shooting) {
        shoot_test(gb);
        GB_free(gb); GB_dealloc(gb);
        return 0;
    }
    fprintf(stderr, "PASS: %u ordinary preview exposures%s\n", requests[0], !strcmp(scenario, "gray") ? " on GB" : " request channel 0");
    if (strcmp(scenario, "normal") && strcmp(scenario, "gray") && strcmp(scenario, "fresh") && strcmp(scenario, "fresh-zero") && strcmp(scenario, "fresh-sensor")) {
        if (strcmp(scenario, "fresh-color")) {
            press(gb, GB_KEY_SELECT);
            for (unsigned i = 0; i < 4; i++) press(gb, GB_KEY_DOWN);
            press(gb, GB_KEY_A);
            press(gb, GB_KEY_DOWN);
            press(gb, GB_KEY_A);
            press(gb, GB_KEY_SELECT);
            press(gb, GB_KEY_DOWN);
            press(gb, GB_KEY_A);
            CHECK(GB_read_memory(gb, symbol("_color_enabled")), "Color setting enabled through camera menu");
        }
        uint8_t settings[3 * 14];
        for (unsigned i = 0; i < sizeof(settings); i++) settings[i] = GB_read_memory(gb, symbol("_current_settings") + i);
        uint8_t *before = malloc(15 * 0x2000);
        CHECK(before, "allocate SRAM snapshot");
        memcpy(before, sram + 0x2000, 15 * 0x2000);
        press(gb, GB_KEY_A);
        frames(gb, 1300);
        if (!strncmp(scenario, "cancel", 6) || !strcmp(scenario, "no-space")) {
            CHECK(!memcmp(before, sram + 0x2000, 15 * 0x2000), "canceled or rejected capture leaves all image SRAM unchanged");
            if (!strncmp(scenario, "cancel", 6)) CHECK(prompt_count == cancel_channel && photo_count() == 0, "B cancels the complete color group at the requested prompt");
            else CHECK(roll_full_message && photo_count() == 28 && requests[1] + requests[2] + requests[3] == 0, "fewer than three slots rejected before RGB exposure");
            fprintf(stderr, "PASS: %s leaves all image SRAM unchanged\n", scenario);
            free(before);
            GB_free(gb); GB_dealloc(gb);
            return 0;
        }
        confirm_photo(gb);
        if (!strcmp(scenario, "last-slots")) {
            free(before);
            CHECK(photo_count() == 30, "a color photo fills the last three slots");
            CHECK(GB_save_battery(gb, "build/tests/last-slots.sav") == 0, "save full roll");
            GB_reset(gb);
            CHECK(GB_load_battery(gb, "build/tests/last-slots.sav") == 0, "reload full roll after power cycle");
            frames(gb, 600);
            unsigned changed = 0;
            /* The active automatic mode follows the scene; the assisted and manual modes stay as they were. */
            for (unsigned i = 14; i < sizeof(settings); i++)
                changed += settings[i] != GB_read_memory(gb, symbol("_current_settings") + i);
            CHECK(!changed, "color markers leave the saved camera settings alone");
            press(gb, GB_KEY_START);
            press(gb, GB_KEY_RIGHT);
            press(gb, GB_KEY_A);
            frames(gb, 400);
            CHECK(GB_read_memory(gb, symbol("_color_gallery_count")) == 28, "the color photo stays one group beside 27 ordinary photos");
            stock_checksums();
            fprintf(stderr, "PASS: a color photo in the first three slots survives a power cycle with its settings\n");
            GB_free(gb); GB_dealloc(gb);
            return 0;
        }
        CHECK(!memcmp(before + 0x2FF2, sram + 0x4FF2, 14) && !memcmp(before + 0xFFF2, sram + 0x11FF2, 14), "RGB markers preserve both calibration records");
        free(before);
        if (host_handshake) CHECK(requests[1] == 1 && requests[2] == 1 && requests[3] == 1, "red, green and blue requested once");
        else CHECK(prompt_mask == 7 && requests[1] == 2 && requests[2] == 1 && requests[3] == 1, "unacknowledged probe discarded before all three filter exposures");
        color_photos();
        if (!strcmp(scenario, "filter-exposure")) {
            filter_exposure_test(gb);
            GB_free(gb); GB_dealloc(gb);
            return 0;
        }
        unsigned previews = requests[0];
        frames(gb, 180);
        CHECK(requests[0] > previews, "live preview resumes after color capture");
        fprintf(stderr, "PASS: RGB exposures, locked settings, stock photos, group markers and checksums\n");
        CHECK(GB_save_battery(gb, "build/tests/color.sav") == 0, "save color fixture");
        if (!strcmp(scenario, "fresh-color")) {
            GB_reset(gb);
            CHECK(GB_load_battery(gb, "build/tests/color.sav") == 0, "reload color photo after power cycle");
            frames(gb, 600);
            CHECK(photo_count() == 3 && GB_read_memory(gb, symbol("_color_enabled")), "fresh color photo and default Color On survive power cycle");
            CHECK(!GB_read_memory(gb, symbol("_protected_status")), "color save survives power cycle without repairs");
            stock_checksums();
            fprintf(stderr, "PASS: fresh Color-On capture, responsive preview, and color save power cycle\n");
            GB_free(gb); GB_dealloc(gb);
            return 0;
        }
        bool renderer_test = !strcmp(scenario, "stress") || !strcmp(scenario, "neutral");
        if (renderer_test) renderer_fixture(!strcmp(scenario, "neutral"));
        unsigned bases[3];
        for (unsigned slot = 0; slot < 30; slot++) {
            if (sram[0x11B2 + slot] >= 30) continue;
            unsigned base = ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000;
            bases[sram[base + 0xFEF] - 1] = base;
        }
        if (!strcmp(scenario, "shuffled")) {
            uint8_t record[0x1000];
            memcpy(record, sram + bases[0], sizeof(record));
            memcpy(sram + bases[0], sram + bases[2], sizeof(record));
            memcpy(sram + bases[2], record, sizeof(record));
        }
        if (!strcmp(scenario, "incomplete")) sram[bases[2] + 0xFEF] = 0;
        if (!strcmp(scenario, "duplicate")) sram[bases[2] + 0xFEF] = 1;
        hicolor_address = symbol("_hicolor_active");
        press(gb, GB_KEY_B);
        press(gb, GB_KEY_RIGHT);
        unsigned conversion_frame = frame_number;
        press(gb, GB_KEY_A);
        frames(gb, 1000);
        CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 1, "gallery entered through main menu");
        if (!strcmp(scenario, "incomplete") || !strcmp(scenario, "duplicate")) {
            CHECK(GB_read_memory(gb, symbol("_color_gallery_count")) == 3, "incomplete or ambiguous markers remain three grayscale photos");
            CHECK(!wram[hicolor_address - 0xC000], "invalid group does not enable HiColor");
            fprintf(stderr, "PASS: %s markers remain independent grayscale photos\n", scenario);
            GB_free(gb); GB_dealloc(gb);
            return 0;
        }
        CHECK(GB_read_memory(gb, symbol("_color_gallery_count")) == 1, "gallery groups RGB slots into one photo");
        if (!wram[hicolor_address - 0xC000]) {
            screenshot("build/tests/before-hicolor.png");
            fprintf(stderr, "Conversion pending at frame %u: PC=%04x ROM=%u KEY1=%02x waiting=%u first-active=%u\n",
                    frame_number - conversion_frame, GB_get_registers(gb)->pc, GB_read_memory(gb, 0xFF90),
                    GB_read_memory(gb, 0xFF4D), GB_read_memory(gb, symbol("_hicolor_waiting")), first_active_frame);
        }
        CHECK(wram[hicolor_address - 0xC000], "HiColor view active");
        CHECK(palette_writes > 1000, "actual palette streaming observed");
        screenshot("build/tests/hicolor.png");
        fprintf(stderr, "Conversion took %u frames\n", first_active_frame - conversion_frame);
        if (renderer_test) renderer_pixels(gb, bases, !strcmp(scenario, "neutral"));
        else screen_bars();
        CHECK(first_active_frame && first_active_frame - conversion_frame < 210, "on-device conversion finishes within three and a half seconds");
        fprintf(stderr, "PASS: conversion in %u frames; %u HiColor palette writes in HBlank at double speed; saved hicolor.png\n",
                first_active_frame - conversion_frame, palette_writes);
        press(gb, GB_KEY_SELECT);
        CHECK(!wram[hicolor_address - 0xC000], "HiColor stops for gallery menu");
        screenshot("build/tests/gallery-menu.png");
        unsigned cache_start = frame_number;
        press(gb, GB_KEY_B);
        CHECK(wram[hicolor_address - 0xC000], "cached HiColor restores after closing menu");
        CHECK(frame_number - cache_start < 120, "cached redisplay avoids full conversion");
        if (!renderer_test) screen_bars();
        if (!strcmp(scenario, "color")) {
            GB_connect_printer(gb, printed_image, NULL);
            press(gb, GB_KEY_SELECT);
            press(gb, GB_KEY_DOWN);
            press(gb, GB_KEY_A);
            frames(gb, 2000);
            CHECK(printed_green_rows >= 112, "real printer packets contain the green channel");
            CHECK(wram[hicolor_address - 0xC000], "HiColor restored after printing");
            fprintf(stderr, "PASS: printer received %u rows from green channel\n", printed_green_rows);
            press(gb, GB_KEY_SELECT);
            for (unsigned i = 0; i < 5; i++) press(gb, GB_KEY_DOWN);
            press(gb, GB_KEY_A);
            screenshot("build/tests/delete-group.png");
            CHECK(photo_count() == 3, "delete confirmation leaves group intact");
            press(gb, GB_KEY_A);
            CHECK(photo_count() == 3, "group deletion defaults to No");
            press(gb, GB_KEY_A);
            frames(gb, 1000);
            CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 2, "thumbnail view entered");
            CHECK(wram[hicolor_address - 0xC000], "color thumbnail uses HiColor");
            screenshot("build/tests/thumbnails.png");
            press(gb, GB_KEY_A);
            CHECK(GB_read_memory(gb, symbol("_selected_images")), "one logical color thumbnail selected");
            screenshot("build/tests/selected-thumbnail.png");
            press(gb, GB_KEY_SELECT);
            press(gb, GB_KEY_A);
            screenshot("build/tests/delete-selected.png");
            press(gb, GB_KEY_B);
            CHECK(photo_count() == 3, "canceling thumbnail deletion preserves all channels");
            press(gb, GB_KEY_A);
            press(gb, GB_KEY_SELECT);
            press(gb, GB_KEY_A);
            press(gb, GB_KEY_RIGHT);
            press(gb, GB_KEY_A);
            frames(gb, 300);
            CHECK(photo_count() == 0 && GB_read_memory(gb, symbol("_color_gallery_count")) == 0, "confirmed thumbnail deletion removes all three channels");
            CHECK(!wram[hicolor_address - 0xC000], "empty gallery restores normal LCD operation");
            stock_checksums();
            fprintf(stderr, "PASS: color thumbnails, selection, default-No and canceled deletion, whole-group deletion\n");
            press(gb, GB_KEY_B);
            press(gb, GB_KEY_B);
            press(gb, GB_KEY_LEFT);
            press(gb, GB_KEY_A);
            press(gb, GB_KEY_SELECT);
            press(gb, GB_KEY_A);
            CHECK(!GB_read_memory(gb, symbol("_color_enabled")), "Color switched off through camera popup");
            press(gb, GB_KEY_A);
            press(gb, GB_KEY_A);
            CHECK(photo_count() == 1, "ordinary capture reuses one deleted RGB slot");
            for (unsigned slot = 0; slot < 30; slot++) {
                if (sram[0x11B2 + slot] >= 30) continue;
                unsigned base = ((slot >> 1) + 1) * 0x2000 + (slot & 1) * 0x1000;
                static const uint8_t cleared[7] = {0};
                CHECK(!memcmp(sram + base + 0xFEB, cleared, 7), "ordinary overwrite clears the old color marker");
            }
            stock_checksums();
            fprintf(stderr, "PASS: ordinary overwrite clears a deleted group's marker\n");
        }
    } else {
        press(gb, GB_KEY_A);
        press(gb, GB_KEY_A);
        CHECK(photo_count() == 1, "Color off saves one ordinary photo");
        CHECK(requests[1] + requests[2] + requests[3] == 0, "ordinary shutter requests only channel 0");
        stock_checksums();
        if (!strcmp(scenario, "gray")) CHECK(!memcmp(original_request, sram + 0xF0, sizeof(original_request)), "GB leaves the unused handshake area unchanged");
        fprintf(stderr, "PASS: ordinary photo and stock checksums\n");
        unsigned previews = requests[0];
        frames(gb, 180);
        CHECK(requests[0] > previews, "live preview continues after saving an ordinary photo");
        press(gb, GB_KEY_B);
        press(gb, GB_KEY_RIGHT);
        press(gb, GB_KEY_A);
        CHECK(GB_read_memory(gb, symbol("_CURRENT_PROGRAM_STATE")) == 1, "camera responds after saving and opens the gallery");
        screenshot("build/tests/ordinary-saved.png");
        CHECK(GB_save_battery(gb, "build/tests/ordinary-saved.sav") == 0, "persist ordinary photo for a power cycle");
        GB_reset(gb);
        CHECK(GB_load_battery(gb, "build/tests/ordinary-saved.sav") == 0, "reload saved battery after power cycle");
        frames(gb, 600);
        CHECK(photo_count() == 1 && !GB_read_memory(gb, symbol("_protected_status")), "ordinary photo survives power cycle with valid checksums");
        stock_checksums();
        fprintf(stderr, "PASS: preview and menus respond after save; photo survives a power cycle\n");
    }
    GB_free(gb);
    GB_dealloc(gb);
    return 0;
}
