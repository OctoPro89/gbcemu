/*
 * Browser-facing adapter for GBC core.
 * Build with Emscripten. The emulator core itself remains ordinary C99.
 */
#include "gbc.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <emscripten/emscripten.h>

#define AUDIO_BLOCK_FRAMES 2048
#define SAVE_DIR "/saves"
#define MAX_ROM_SIZE 0x800000

static GBC *g_gb;

static int16_t audio_block[AUDIO_BLOCK_FRAMES * 2];
static int16_t audio_queue[AUDIO_BLOCK_FRAMES * 2];

static size_t audio_queued_frames;
static char current_save_path[1024];

static int frontend_loaded;
static int frontend_paused;
static int frontend_turbo;
static int frames_since_save;

EM_JS(void, request_idbfs_sync, (), {
    if (typeof Module !== 'undefined' &&
        typeof Module.syncSaves === 'function') {
        Module.syncSaves();
    }
});

static void make_save_path(const uint8_t *data, size_t size, char *out, size_t out_size) {
    // Two independent 32-bit hashes keep save paths deterministic and independent of the uploaded filename.
    uint32_t h1 = 2166136261u;
    uint32_t h2 = 5381u;

    size_t i;

    for (i = 0; i < size; ++i) {
        h1 = (h1 ^ data[i]) * 16777619u;
        h2 = ((h2 << 5) + h2) ^ data[i];
    }

    snprintf(out, out_size, SAVE_DIR "/%08x%08x.sav", (unsigned)h1, (unsigned)h2);
}

static void drain_audio(void) {
    int16_t discard[AUDIO_BLOCK_FRAMES * 2];
    size_t n;

    audio_queued_frames = 0;

    if (!g_gb)
        return;

    do {
        n = gbc_read_audio(g_gb, discard, AUDIO_BLOCK_FRAMES);
    } while (n > 0);
}

/*
 * Pull audio from the GBC core into staging queue.
 * gbc_read_audio() consumes samples, so keep those samples
 * here until JavaScript requests them.
 */
static void fill_audio_queue(void) {
    if (!g_gb || !frontend_loaded || frontend_turbo)
        return;

    while (audio_queued_frames < AUDIO_BLOCK_FRAMES) {
        size_t remaining = AUDIO_BLOCK_FRAMES - audio_queued_frames;

        size_t n = gbc_read_audio(
            g_gb,
            audio_queue + audio_queued_frames * 2,
            remaining
        );

        if (n == 0)
            break;

        audio_queued_frames += n;
    }
}

static int write_file(const char *path, const void *d, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    size_t w = fwrite(d, 1, n, f);
    fclose(f);
    return w == n;
}

static void load_battery(void) {
    FILE *f;
    uint8_t *data;
    size_t n;
    size_t read_size;

    if (!frontend_loaded || !gbc_has_battery(g_gb))
        return;

    n = gbc_save_size(g_gb);
    if (!n)
        return;

    f = fopen(current_save_path, "rb");

    if (!f)
        return; // No previous save exists yet.

    data = (uint8_t *)malloc(n);

    if (!data) {
        fclose(f);
        return;
    }

    read_size = fread(data, 1, n, f);
    fclose(f);

    if (read_size == n) {
        gbc_save_set(g_gb, data, n);
        printf("Battery save loaded: %s\n", current_save_path);
    } else {
        printf("Battery save has incorrect size.\n");
    }

    free(data);
}

static void save_battery(void) {
    size_t n;
    uint8_t *data;

    if (!frontend_loaded || !gbc_has_battery(g_gb) || !gbc_save_size(g_gb))
        return;

    if (!gbc_save_dirty(g_gb))
        return;

    n = gbc_save_size(g_gb);

    if (!n)
        return;

    data = (uint8_t *)malloc(n);

    if (!data)
        return;

    gbc_save_get(g_gb, data);

    if (write_file(current_save_path, data, n)) gbc_save_clear_dirty(g_gb);

    free(data);
}

static void flush_save(void) {
    if (!frontend_loaded)
        return;

    save_battery();

    request_idbfs_sync();
}

EMSCRIPTEN_KEEPALIVE void frontend_init(void) {
    g_gb = gbc_new();

    frontend_loaded = 0;
    frontend_paused = 0;
    frontend_turbo = 0;
    frames_since_save = 0;

    current_save_path[0] = '\0';

    if (g_gb)
        gbc_set_sample_rate(g_gb, 44100);
}

EMSCRIPTEN_KEEPALIVE int frontend_load_rom(const uint8_t *data, int length) {
    int result;

    if (!g_gb || !data ||
        length <= 0 ||
        length > MAX_ROM_SIZE)
        return 0;

    if (frontend_loaded) {
        flush_save();
    }

    make_save_path(data, (size_t)length, current_save_path, sizeof(current_save_path));

    result = gbc_load_rom(g_gb, data, (size_t)length);

    if (result != 0) {
        frontend_loaded = 0;
        frontend_paused = 0;
        frontend_turbo = 0;
        return 0;
    }

    frontend_loaded = 1;
    frontend_paused = 0;
    frontend_turbo = 0;
    frames_since_save = 0;

    load_battery();

    gbc_set_buttons(g_gb, 0);
    gbc_set_color_correction(g_gb, 1);

    /*
     * Restore battery data from the browser's save file.
     * The frontend should call frontend_import_save() after
     * loading its matching save from IDBFS.
     */

    drain_audio();

    return 1;
}

EMSCRIPTEN_KEEPALIVE void frontend_unload(void) {
    if (frontend_loaded) {
        flush_save();
    }

    frontend_loaded = 0;
    frontend_paused = 0;
    frontend_turbo = 0;

    current_save_path[0] = '\0';
}

EMSCRIPTEN_KEEPALIVE int frontend_is_loaded(void) {
    return frontend_loaded;
}

EMSCRIPTEN_KEEPALIVE void frontend_run_frame(void) {
    if (!frontend_loaded || frontend_paused)
        return;

    gbc_run_frame(g_gb);

    if (++frames_since_save >= 120) {
        frames_since_save = 0;
        flush_save();
    }

    if (frontend_turbo)
        drain_audio();
}

EMSCRIPTEN_KEEPALIVE void frontend_set_keys(uint32_t keys) {
    if (!frontend_loaded)
        return;

    gbc_set_buttons(g_gb, (uint8_t)keys);
}

EMSCRIPTEN_KEEPALIVE void frontend_set_paused(int paused) {
    frontend_paused = paused != 0;
}

EMSCRIPTEN_KEEPALIVE int frontend_is_paused(void) {
    return frontend_paused;
}

EMSCRIPTEN_KEEPALIVE void frontend_toggle_pause(void) {
    if (frontend_loaded)
        frontend_paused = !frontend_paused;
}

EMSCRIPTEN_KEEPALIVE void frontend_reset(void) {
    if (!frontend_loaded)
        return;

    flush_save();

    gbc_reset(g_gb);

    frames_since_save = 0;

    drain_audio();
}

EMSCRIPTEN_KEEPALIVE void frontend_set_turbo(int enabled) {
    frontend_turbo = enabled != 0;

    if (frontend_turbo && g_gb)
        drain_audio();
}

EMSCRIPTEN_KEEPALIVE int frontend_audio_available(void) {
    if (!frontend_loaded || frontend_turbo)
        return 0;

    fill_audio_queue();

    return (int)audio_queued_frames;
}

EMSCRIPTEN_KEEPALIVE int frontend_audio_read(int max_frames) {
    size_t n;
    size_t remaining;

    if (!frontend_loaded || frontend_turbo || max_frames <= 0)
        return 0;

    if (max_frames > AUDIO_BLOCK_FRAMES)
        max_frames = AUDIO_BLOCK_FRAMES;

    fill_audio_queue();

    n = audio_queued_frames;

    if (n > (size_t)max_frames)
        n = (size_t)max_frames;

    if (n == 0)
        return 0;

    /*
     * Copy requested samples into the output buffer.
     * JavaScript reads this buffer using frontend_audio_ptr().
     */
    memcpy(audio_block, audio_queue, n * 2 * sizeof(int16_t));

    /*
     * Preserve any samples that JavaScript hasn't requested yet.
     */
    remaining = audio_queued_frames - n;

    if (remaining > 0) {
        memmove(
            audio_queue,
            audio_queue + n * 2,
            remaining * 2 * sizeof(int16_t)
        );
    }

    audio_queued_frames = remaining;

    return (int)n;
}

EMSCRIPTEN_KEEPALIVE uintptr_t frontend_audio_ptr(void) {
    return (uintptr_t)audio_block;
}

EMSCRIPTEN_KEEPALIVE uintptr_t frontend_screen_ptr(void) {
    if (!frontend_loaded)
        return 0;

    return (uintptr_t)gbc_framebuffer(g_gb);
}

EMSCRIPTEN_KEEPALIVE uintptr_t frontend_title_ptr(void) {
    if (!frontend_loaded)
        return 0;

    return (uintptr_t)gbc_title(g_gb);
}

EMSCRIPTEN_KEEPALIVE uintptr_t frontend_save_path_ptr(void) {
    return (uintptr_t)current_save_path;
}

EMSCRIPTEN_KEEPALIVE int frontend_save_size(void) {
    if (!frontend_loaded || !gbc_has_battery(g_gb))
        return 0;

    return (int)gbc_save_size(g_gb);
}

EMSCRIPTEN_KEEPALIVE uintptr_t frontend_save_data_ptr(void) {
    /*
     * GBC save data is copied out using gbc_save_get().
     */
    return 0;
}

EMSCRIPTEN_KEEPALIVE int frontend_import_save(const uint8_t *data, int length) {
    size_t expected;

    if (!frontend_loaded || !data || length <= 0)
        return 0;

    if (!gbc_has_battery(g_gb))
        return 0;

    expected = gbc_save_size(g_gb);

    if (!expected || (size_t)length != expected)
        return 0;

    gbc_save_set(g_gb, data, expected);
    return 1;
}

EMSCRIPTEN_KEEPALIVE void frontend_flush_save(void) {
    if (!frontend_loaded)
        return;

    flush_save();
}

EMSCRIPTEN_KEEPALIVE void frontend_set_color_correction(int enabled) {
    if (!g_gb)
        return;

    gbc_set_color_correction(g_gb, enabled != 0);
}