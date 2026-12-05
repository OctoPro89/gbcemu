#ifndef GBC_H
#define GBC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GBC_SCREEN_W 160
#define GBC_SCREEN_H 144

// Joypad bit mask (1 = pressed)
enum {
    GBC_KEY_RIGHT = 0x01,
    GBC_KEY_LEFT = 0x02,
    GBC_KEY_UP = 0x04,
    GBC_KEY_DOWN = 0x08,
    GBC_KEY_A = 0x10,
    GBC_KEY_B = 0x20,
    GBC_KEY_SELECT = 0x40,
    GBC_KEY_START = 0x80
};

typedef struct GBC GBC;

GBC  *gbc_new(void);
void  gbc_free(GBC *g);

// Loads a ROM image (data is copied). Returns 0 on success, nonzero on error.
int   gbc_load_rom(GBC *g, const uint8_t *data, size_t size);
// Resets the machine to the state right after the CGB boot ROM finished.
void  gbc_reset(GBC *g);

void  gbc_set_buttons(GBC *g, uint8_t mask);

// Runs until one video frame has been completed.
void  gbc_run_frame(GBC *g);

// 160x144, 0x00RRGGBB pixels, valid after gbc_run_frame()
const uint32_t *gbc_framebuffer(const GBC *g);

// Audio: interleaved signed 16-bit stereo
void   gbc_set_sample_rate(GBC *g, int hz);
size_t gbc_read_audio(GBC *g, int16_t *out, size_t max_frames);

// Cartridge info / battery saves
const char *gbc_title(const GBC *g);
int    gbc_is_cgb_game(const GBC *g);
int    gbc_has_battery(const GBC *g);
size_t gbc_save_size(const GBC *g);
void   gbc_save_get(GBC *g, uint8_t *out);
void   gbc_save_set(GBC *g, const uint8_t *in, size_t size);
int    gbc_save_dirty(const GBC *g);
void   gbc_save_clear_dirty(GBC *g);

// Save states
size_t gbc_state_size(const GBC *g);
int    gbc_state_save(const GBC *g, uint8_t *out);
int    gbc_state_load(GBC *g, const uint8_t *in, size_t size);

// Options
void   gbc_set_color_correction(GBC *g, int enabled);

// Debug / test hooks
uint8_t gbc_peek(GBC *g, uint16_t addr);
void    gbc_set_serial_callback(GBC *g, void (*cb)(void *user, uint8_t byte), void *user);

#ifdef __cplusplus
}
#endif
#endif
