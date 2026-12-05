#include "gbc.h"
#include "gbc_pal.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LINE_DOTS 456
#define FRAME_DOTS (LINE_DOTS * 154)
#define CPU_HZ 4194304

enum { MBC_NONE, MBC1, MBC2, MBC3, MBC5 };

typedef struct {
    uint8_t enabled, dac, duty, duty_pos, len_en, vol, env_init, env_dir, env_period, env_timer;
    uint8_t sweep_period, sweep_dir, sweep_shift, sweep_timer, sweep_on, neg_used;
    uint16_t freq, shadow, length;
    int timer;
} Square;
typedef struct {
    uint8_t enabled, dac, len_en, vol_code, sample, pos;
    uint16_t freq, length;
    int timer;
    uint8_t ram[16];
} Wave;
typedef struct {
    uint8_t enabled, dac, len_en, vol, env_init, env_dir, env_period, env_timer;
    uint8_t shift, width7, div_code;
    uint16_t length, lfsr;
    int timer;
} Noise;

struct GBC {
    // non-staet
    uint8_t *rom; size_t rom_size; uint32_t rom_banks;
    uint8_t *cram; size_t cram_size;
    char title[17];
    int mbc, has_battery, has_rtc, is_cgb_game, mbc1m;
    uint32_t fb[GBC_SCREEN_W * GBC_SCREEN_H];
    uint32_t lut[32768];
    int color_correct;
    int16_t *abuf; size_t acap, ar, aw; int sample_rate;
    void (*serial_cb)(void *, uint8_t); void *serial_user;
    int save_dirty;
    uint8_t buttons_in;

    // state
    uint8_t state_start;

    // CPU
    uint8_t a, f, b, c, d, e, h, l; uint16_t sp, pc;
    uint8_t ime, ei_count, halted, halt_bug, stopped;
    uint8_t ie, iflag;

    // memory
    uint8_t vram[2][0x2000], wram[8][0x1000], oam[0xA0], hram[0x7F];
    uint8_t vbk, svbk, cgb_mode, opri;

    // mapper
    int rom_bank, rom0_bank, ram_bank, ram_en, mbc1_mode, mbc1_lo, mbc1_hi;
    uint8_t rtc_live[5], rtc_lat[5], rtc_sel, rtc_latch_state; int rtc_halt; time_t rtc_last;

    // timer / serial / joypad
    uint16_t div; uint8_t tima, tma, tac, tima_state; // 0 run, 1 reloading, 2 reloaded
    uint8_t sb, sc, serial_count, serial_clock, serial_out;
    uint8_t p1, joy_prev;

    // speed
    uint8_t key1_armed, dbl;

    // DMA
    uint8_t dma_reg, dma_active; int dma_delay, dma_idx; uint16_t dma_src;
    uint16_t hdma_src, hdma_dst; uint8_t hdma_on, hdma_hblank, hdma_left, hdma_trigger;
    
    // PPU
    uint8_t lcdc, stat, scy, scx, ly, lyc, bgp, obp0, obp1, wy, wx;
    uint8_t bcps, ocps, bgpal[64], objpal[64];
    int cur, line_dot, mode, first_line, lyc_flag, cmp_ly, stat_line, off_dots;
    int wy_trig, win_line, win_active, in_win;
    int nspr, spr_next; uint8_t spr_x[10], spr_y[10], spr_idx[10];

    // mode 3 pipeline
    int m3, lx, fd, tile_ctr, first_fetch, discard, spr_dots, spr_cur;
    uint8_t fe_tile, fe_attr, fe_lo, fe_hi, fe_row;
    uint8_t row_col[8], row_attr, row_pos, row_cnt;
    uint8_t ob_col[176], ob_attr[176], ob_idx[176];
    uint8_t frame_ready;

    // APU
    uint8_t apu_on, nr50, nr51, fs_step;
    Square sq[2]; Wave wv; Noise nz;
    int outL, outR; float hp_l, hp_r; int acc_l, acc_r, acc_n, phase;
    uint8_t pcm12, pcm34;
    uint8_t state_end;
};

static void apu_remix(GBC *g);
static void apu_div_event(GBC *g);
static void apu_reset_regs(GBC *g);
static void apu_write(GBC *g, uint8_t r, uint8_t v);
static uint8_t apu_read(GBC *g, uint8_t r);
static void stat_update(GBC *g);
static void tick(GBC *g);

// colors
static void build_lut(GBC *g)
{
    for (int i = 0; i < 32768; i++) {
        int r = i & 31, gg = (i >> 5) & 31, b = (i >> 10) & 31, R, G, B;
        if (g->color_correct) {
            R = (r * 26 + gg * 4 + b * 2); G = (gg * 24 + b * 8); B = (r * 6 + gg * 4 + b * 22);
            R = R * 255 / (31 * 32); G = G * 255 / (31 * 32); B = B * 255 / (31 * 32);

            // mild brightness lift so full white stays white
            if (R > 255) R = 255;
            if (G > 255) G = 255;
            if (B > 255) B = 255;
            if (i == 0x7FFF) R = G = B = 255;
        } else { R = r * 255 / 31; G = gg * 255 / 31; B = b * 255 / 31; }
        g->lut[i] = ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
    }
}

// RTC
static void rtc_update(GBC *g)
{
    time_t now = time(NULL);
    if (g->rtc_halt) { g->rtc_last = now; return; }
    while (g->rtc_last < now) {
        g->rtc_last++;
        if (++g->rtc_live[0] < 60) continue;
        g->rtc_live[0] = 0;
        if (++g->rtc_live[1] < 60) continue;
        g->rtc_live[1] = 0;
        if (++g->rtc_live[2] < 24) continue;
        g->rtc_live[2] = 0;
        if (++g->rtc_live[3] == 0) {
            if (g->rtc_live[4] & 1) g->rtc_live[4] |= 0x80;
            g->rtc_live[4] ^= 1;
        }
    }
}

// cart
static uint8_t cart_read_rom(GBC *g, uint16_t a)
{
    uint32_t bank = (a < 0x4000) ? (uint32_t)g->rom0_bank : (uint32_t)g->rom_bank;
    bank &= g->rom_banks - 1;
    return g->rom[((size_t)bank << 14) | (a & 0x3FFF)];
}

static void mbc_write(GBC *g, uint16_t a, uint8_t v)
{
    switch (g->mbc) {
    case MBC1:
        if (a < 0x2000) g->ram_en = (v & 0xF) == 0xA;
        else if (a < 0x4000) g->mbc1_lo = v & 0x1F;
        else if (a < 0x6000) g->mbc1_hi = v & 3;
        else g->mbc1_mode = v & 1;
        {
            int lo = g->mbc1_lo, shift = g->mbc1m ? 4 : 5;
            if (g->mbc1m) lo &= 0xF;
            g->rom_bank = lo | (g->mbc1_hi << shift);
            if ((g->mbc1_lo & 0x1F) == 0) g->rom_bank++;
            g->rom0_bank = g->mbc1_mode ? (g->mbc1_hi << shift) : 0;
            g->ram_bank = (g->mbc1_mode && !g->mbc1m) ? g->mbc1_hi : 0;
        }
        break;
    case MBC2:
        if (a < 0x4000) {
            if (!(a & 0x100)) g->ram_en = (v & 0xF) == 0xA;
            else { g->rom_bank = v & 0xF; if (!g->rom_bank) g->rom_bank = 1; }
        }
        break;
    case MBC3:
        if (a < 0x2000) g->ram_en = (v & 0xF) == 0xA;
        else if (a < 0x4000) { g->rom_bank = (g->rom_banks > 128 ? v : (v & 0x7F)); if (!g->rom_bank) g->rom_bank = 1; }
        else if (a < 0x6000) { if (v < 8) { g->ram_bank = v; g->rtc_sel = 0; } else if (v >= 8 && v <= 0xC) g->rtc_sel = v; }
        else {
            if (g->rtc_latch_state == 0 && v == 0) g->rtc_latch_state = 1;
            else if (g->rtc_latch_state == 1 && v == 1) {
                rtc_update(g); memcpy(g->rtc_lat, g->rtc_live, 5); g->rtc_latch_state = 0;
            } else if (v != 0) g->rtc_latch_state = 0;
        }
        break;
    case MBC5:
        if (a < 0x2000) g->ram_en = (v & 0xF) == 0xA;
        else if (a < 0x3000) g->rom_bank = (g->rom_bank & 0x100) | v;
        else if (a < 0x4000) g->rom_bank = (g->rom_bank & 0xFF) | ((v & 1) << 8);
        else if (a < 0x6000) g->ram_bank = v & 0x0F;
        break;
    default: break;
    }
}

static uint8_t cram_read(GBC *g, uint16_t a)
{
    if (!g->ram_en) return 0xFF;
    if (g->mbc == MBC2) return g->cram ? (0xF0 | g->cram[a & 0x1FF]) : 0xFF;
    if (g->mbc == MBC3 && g->rtc_sel) {
        rtc_update(g);
        static const uint8_t mask[5] = {0x3F, 0x3F, 0x1F, 0xFF, 0xC1};
        return g->rtc_lat[g->rtc_sel - 8] & mask[g->rtc_sel - 8];
    }
    if (!g->cram_size) return 0xFF;
    return g->cram[(((size_t)g->ram_bank << 13) | (a & 0x1FFF)) % g->cram_size];
}

static void cram_write(GBC *g, uint16_t a, uint8_t v)
{
    if (!g->ram_en) return;
    if (g->mbc == MBC2) { if (g->cram) { g->cram[a & 0x1FF] = v & 0xF; g->save_dirty = 1; } return; }
    if (g->mbc == MBC3 && g->rtc_sel) {
        rtc_update(g);
        int i = g->rtc_sel - 8;
        static const uint8_t mask[5] = {0x3F, 0x3F, 0x1F, 0xFF, 0xC1};
        g->rtc_live[i] = v & mask[i]; g->rtc_lat[i] = g->rtc_live[i];
        if (i == 4) g->rtc_halt = (v & 0x40) != 0;
        if (i == 0) g->rtc_last = time(NULL);
        g->save_dirty = 1;
        return;
    }
    if (!g->cram_size) return;
    g->cram[(((size_t)g->ram_bank << 13) | (a & 0x1FFF)) % g->cram_size] = v;
    g->save_dirty = 1;
}

// joypad
static uint8_t joy_lines(GBC *g)
{
    uint8_t n = 0x0F, k = g->buttons_in;
    if (!(g->p1 & 0x10)) n &= ~(k & 0x0F);
    if (!(g->p1 & 0x20)) n &= ~((k >> 4) & 0x0F);
    return n;
}

static void joy_update(GBC *g)
{
    uint8_t n = joy_lines(g);
    if (g->joy_prev & ~n & 0x0F) g->iflag |= 0x10;
    g->joy_prev = n;
    if (g->stopped && n != 0x0F) g->stopped = 0;
}

// timer
static const uint16_t tac_bits[4] = {512, 8, 32, 128};

static void serial_edge(GBC *g)
{
    g->serial_clock ^= 1;
    if (!g->serial_clock && (g->sc & 0x81) == 0x81) {
        g->serial_count++;
        g->sb = (uint8_t)((g->sb << 1) | 1);
        if (g->serial_count == 8) {
            g->serial_count = 0; g->sc &= ~0x80; g->iflag |= 8;
            if (g->serial_cb) g->serial_cb(g->serial_user, g->serial_out);
        }
    }
}

static void inc_tima(GBC *g)
{
    if (++g->tima == 0) { g->tima = g->tma; g->tima_state = 1; }
}

static void set_div(GBC *g, uint16_t nv)
{
    uint16_t trig = g->div & ~nv;
    if ((g->tac & 4) && (trig & tac_bits[g->tac & 3])) inc_tima(g);
    if (trig & ((g->sc & 2 && g->cgb_mode) ? 0x04 : 0x80)) serial_edge(g);
    if (g->apu_on && (trig & (g->dbl ? 0x2000 : 0x1000))) apu_div_event(g);
    g->div = nv;
}

static void timer_tick(GBC *g)
{
    if (g->tima_state == 2) g->tima_state = 0;
    else if (g->tima_state == 1) { g->iflag |= 4; g->tima_state = 2; }
    set_div(g, (uint16_t)(g->div + 4));
}

// DMA
static int oam_blocked(GBC *g)
{
    return g->dma_active || ((g->lcdc & 0x80) && (g->mode == 2 || g->mode == 3));
}

static uint8_t raw_read(GBC *g, uint16_t a)
{
    if (a < 0x8000) return cart_read_rom(g, a);
    if (a < 0xA000) return g->vram[g->vbk & g->cgb_mode][a & 0x1FFF];
    if (a < 0xC000) return cram_read(g, a);
    if (a < 0xD000) return g->wram[0][a & 0xFFF];
    return g->wram[g->cgb_mode ? (g->svbk ? g->svbk : 1) : 1][a & 0xFFF];
}

static void dma_step(GBC *g)
{
    if (g->dma_delay) { if (--g->dma_delay == 0) { g->dma_active = 1; g->dma_idx = 0; } return; }
    if (!g->dma_active) return;
    uint16_t s = g->dma_src + (uint16_t)g->dma_idx;
    if (s >= 0xE000) s -= 0x2000;
    g->oam[g->dma_idx] = (s >= 0xE000) ? 0xFF : raw_read(g, s);
    if (++g->dma_idx == 0xA0) g->dma_active = 0;
}

static void hdma_block(GBC *g)
{
    for (int i = 0; i < 16; i++) {
        uint16_t s = (uint16_t)(g->hdma_src + i);
        uint8_t v = (s < 0x8000 || (s >= 0xA000 && s < 0xE000)) ? raw_read(g, s) : 0xFF;
        g->vram[g->vbk & g->cgb_mode][(g->hdma_dst + i) & 0x1FFF] = v;
    }
    g->hdma_src += 16; g->hdma_dst = (g->hdma_dst + 16) & 0x1FFF;
    // CPU is stalled while the block copies
    int n = g->dbl ? 16 : 8;
    for (int i = 0; i < n; i++) tick(g);
    if (g->hdma_left == 0) { g->hdma_on = 0; g->hdma_hblank = 0; g->hdma_left = 0x7F; }
    else g->hdma_left--;
}

// memory
static uint8_t io_read(GBC *g, uint8_t r)
{
    int cgb = g->cgb_mode;
    switch (r) {
    case 0x00: return 0xC0 | (g->p1 & 0x30) | joy_lines(g);
    case 0x01: return g->sb;
    case 0x02: return (g->sc & (cgb ? 0x83 : 0x81)) | (cgb ? 0x7C : 0x7E);
    case 0x04: return g->div >> 8;
    case 0x05: return g->tima_state == 1 ? 0 : g->tima;
    case 0x06: return g->tma;
    case 0x07: return g->tac | 0xF8;
    case 0x0F: return g->iflag | 0xE0;
    case 0x40: return g->lcdc;
    case 0x41: return 0x80 | (g->stat & 0x78) | ((g->lcdc & 0x80) ? ((g->lyc_flag ? 4 : 0) | g->mode) : 0);
    case 0x42: return g->scy;
    case 0x43: return g->scx;
    case 0x44: return g->ly;
    case 0x45: return g->lyc;
    case 0x46: return g->dma_reg;
    case 0x47: return g->bgp;
    case 0x48: return g->obp0;
    case 0x49: return g->obp1;
    case 0x4A: return g->wy;
    case 0x4B: return g->wx;
    case 0x4D: return cgb ? (uint8_t)(0x7E | (g->dbl << 7) | g->key1_armed) : 0xFF;
    case 0x4F: return 0xFE | (g->vbk & cgb);
    case 0x51: case 0x52: case 0x53: case 0x54: return 0xFF;
    case 0x55: return cgb ? (uint8_t)((g->hdma_on ? 0 : 0x80) | g->hdma_left) : 0xFF;
    case 0x56: return cgb ? 0x3E : 0xFF;
    case 0x68: return cgb ? (g->bcps | 0x40) : 0xFF;
    case 0x6A: return cgb ? (g->ocps | 0x40) : 0xFF;
    case 0x69:
        if (!cgb || ((g->lcdc & 0x80) && g->mode == 3)) return 0xFF;
        return g->bgpal[g->bcps & 0x3F];
    case 0x6B:
        if (!cgb || ((g->lcdc & 0x80) && g->mode == 3)) return 0xFF;
        return g->objpal[g->ocps & 0x3F];
    case 0x6C: return 0xFE | g->opri;
    case 0x70: return cgb ? (0xF8 | g->svbk) : 0xFF;
    case 0x76: return g->pcm12;
    case 0x77: return g->pcm34;
    case 0xFF: return g->ie;
    default:
        if (r >= 0x10 && r <= 0x3F) return apu_read(g, r);
        return 0xFF;
    }
}

static uint8_t mem_read(GBC *g, uint16_t a)
{
    switch (a >> 12) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: return cart_read_rom(g, a);
    case 8: case 9:
        if ((g->lcdc & 0x80) && g->mode == 3) return 0xFF;
        return g->vram[g->vbk & g->cgb_mode][a & 0x1FFF];
    case 0xA: case 0xB: return cram_read(g, a);
    case 0xC: return g->wram[0][a & 0xFFF];
    case 0xD: return g->wram[g->cgb_mode ? (g->svbk ? g->svbk : 1) : 1][a & 0xFFF];
    case 0xE: return g->wram[0][a & 0xFFF];
    default:
        if (a < 0xFE00) return g->wram[g->cgb_mode ? (g->svbk ? g->svbk : 1) : 1][a & 0xFFF];
        if (a < 0xFEA0) return oam_blocked(g) ? 0xFF : g->oam[a - 0xFE00];
        if (a < 0xFF00) {
            if (oam_blocked(g)) return 0xFF;
            uint8_t n = (uint8_t)((a >> 4) & 0xF); return (uint8_t)(n | (n << 4));
        }
        if (a < 0xFF80) return io_read(g, (uint8_t)a);
        if (a < 0xFFFF) return g->hram[a - 0xFF80];
        return g->ie;
    }
}

static void lcd_set(GBC *g, uint8_t v)
{
    uint8_t old = g->lcdc;
    g->lcdc = v;
    if (!(old & 0x80) && (v & 0x80)) {
        g->ly = 0; g->cur = 0; g->line_dot = 4; g->first_line = 1; g->mode = 0; g->wy_trig = 0; g->win_line = -1;
        g->nspr = 0; g->cmp_ly = 0; g->lyc_flag = (g->lyc == 0); g->off_dots = 0; g->m3 = -1;
        stat_update(g);
    } else if ((old & 0x80) && !(v & 0x80)) {
        g->ly = 0; g->mode = 0; g->line_dot = 0; g->stat_line = 0; g->off_dots = 0;
    }
}

static void io_write(GBC *g, uint8_t r, uint8_t v)
{
    int cgb = g->cgb_mode;
    switch (r) {
    case 0x00: g->p1 = v & 0x30; joy_update(g); break;
    case 0x01: g->sb = v; break;
    case 0x02:
        if (v & 0x80) { g->serial_count = 0; g->serial_out = g->sb; }
        g->sc = v; break;
    case 0x04: set_div(g, 0); break;
    case 0x05: if (g->tima_state != 2) g->tima = v; g->tima_state = (g->tima_state == 1) ? 0 : g->tima_state; break;
    case 0x06:
        g->tma = v; if (g->tima_state == 2) g->tima = v; break;
    case 0x07: {
        uint8_t old = g->tac; g->tac = v & 7;
        if (old & 4) {
            uint16_t ob = tac_bits[old & 3], nb = tac_bits[g->tac & 3];
            if ((g->div & ob) && (!(g->tac & 4) || !(g->div & nb))) inc_tima(g);
        }
        break; }
    case 0x0F: g->iflag = v & 0x1F; break;
    case 0x40: lcd_set(g, v); break;
    case 0x41: g->stat = v & 0x78; if (g->lcdc & 0x80) stat_update(g); break;
    case 0x42: g->scy = v; break;
    case 0x43: g->scx = v; break;
    case 0x44: break;
    case 0x45: g->lyc = v; if (g->lcdc & 0x80) { if (g->cmp_ly >= 0) g->lyc_flag = (g->cmp_ly == g->lyc); stat_update(g); } break;
    case 0x46: g->dma_reg = v; g->dma_src = (uint16_t)(v << 8); g->dma_delay = 1; break;
    case 0x47: g->bgp = v; break;
    case 0x48: g->obp0 = v; break;
    case 0x49: g->obp1 = v; break;
    case 0x4A: g->wy = v; break;
    case 0x4B: g->wx = v; break;
    case 0x4D: if (cgb) g->key1_armed = v & 1; break;
    case 0x4F: if (cgb) g->vbk = v & 1; break;
    case 0x51: g->hdma_src = (uint16_t)((g->hdma_src & 0x00FF) | (v << 8)); break;
    case 0x52: g->hdma_src = (uint16_t)((g->hdma_src & 0xFF00) | (v & 0xF0)); break;
    case 0x53: g->hdma_dst = (uint16_t)((g->hdma_dst & 0x00FF) | ((v & 0x1F) << 8)); break;
    case 0x54: g->hdma_dst = (uint16_t)((g->hdma_dst & 0xFF00) | (v & 0xF0)); break;
    case 0x55:
        if (!cgb) break;
        if (g->hdma_hblank) {
            if (!(v & 0x80)) { g->hdma_hblank = 0; g->hdma_on = 0; }
            else g->hdma_left = v & 0x7F;
            break;
        }
        g->hdma_left = v & 0x7F; g->hdma_on = 1;
        if (v & 0x80) { g->hdma_hblank = 1; g->hdma_trigger = ((g->lcdc & 0x80) && g->mode == 0); }
        else { while (g->hdma_on) hdma_block(g); }
        break;
    case 0x68: if (cgb) g->bcps = v & 0xBF; break;
    case 0x6A: if (cgb) g->ocps = v & 0xBF; break;
    case 0x69: case 0x6B: {
        if (!cgb) break;
        uint8_t *idx = (r == 0x69) ? &g->bcps : &g->ocps;
        uint8_t *pal = (r == 0x69) ? g->bgpal : g->objpal;
        if (!((g->lcdc & 0x80) && g->mode == 3)) pal[*idx & 0x3F] = v;
        if (*idx & 0x80) *idx = (uint8_t)(0x80 | ((*idx + 1) & 0x3F));
        break; }
    case 0x6C: if (cgb) g->opri = v & 1; break;
    case 0x70: if (cgb) g->svbk = v & 7; break;
    case 0xFF: g->ie = v; break;
    default:
        if (r >= 0x10 && r <= 0x3F) apu_write(g, r, v);
        break;
    }
}

static void mem_write(GBC *g, uint16_t a, uint8_t v)
{
    switch (a >> 12) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: mbc_write(g, a, v); break;
    case 8: case 9:
        if ((g->lcdc & 0x80) && g->mode == 3) break;
        g->vram[g->vbk & g->cgb_mode][a & 0x1FFF] = v; break;
    case 0xA: case 0xB: cram_write(g, a, v); break;
    case 0xC: g->wram[0][a & 0xFFF] = v; break;
    case 0xD: g->wram[g->cgb_mode ? (g->svbk ? g->svbk : 1) : 1][a & 0xFFF] = v; break;
    case 0xE: g->wram[0][a & 0xFFF] = v; break;
    default:
        if (a < 0xFE00) g->wram[g->cgb_mode ? (g->svbk ? g->svbk : 1) : 1][a & 0xFFF] = v;
        else if (a < 0xFEA0) { if (!oam_blocked(g)) g->oam[a - 0xFE00] = v; }
        else if (a < 0xFF00) {}
        else if (a < 0xFF80) io_write(g, (uint8_t)a, v);
        else if (a < 0xFFFF) g->hram[a - 0xFF80] = v;
        else g->ie = v;
    }
}

// PPU
static void stat_update(GBC *g)
{
    if (!(g->lcdc & 0x80)) return;
    int line = (g->mode == 0 && (g->stat & 8)) || (g->mode == 1 && (g->stat & 0x10)) ||
               (g->mode == 2 && (g->stat & 0x20)) || (g->lyc_flag && (g->stat & 0x40));
    if (line && !g->stat_line) g->iflag |= 2;
    g->stat_line = line;
}

static void cmp_set(GBC *g, int v)
{
    g->cmp_ly = v;
    if (v >= 0) g->lyc_flag = (v == g->lyc);
}

static void oam_scan_entry(GBC *g, int i)
{
    int y = g->oam[i * 4], h = (g->lcdc & 4) ? 16 : 8;
    if (g->nspr < 10 && g->cur + 16 >= y && g->cur + 16 < y + h) {
        g->spr_x[g->nspr] = g->oam[i * 4 + 1];
        g->spr_y[g->nspr] = (uint8_t)y;
        g->spr_idx[g->nspr] = (uint8_t)i;
        g->nspr++;
    }
}

static void sort_sprites(GBC *g)
{
    for (int i = 1; i < g->nspr; i++) {
        uint8_t x = g->spr_x[i], y = g->spr_y[i], id = g->spr_idx[i];
        int j = i - 1;
        while (j >= 0 && g->spr_x[j] > x) {
            g->spr_x[j + 1] = g->spr_x[j]; g->spr_y[j + 1] = g->spr_y[j]; g->spr_idx[j + 1] = g->spr_idx[j]; j--;
        }
        g->spr_x[j + 1] = x; g->spr_y[j + 1] = y; g->spr_idx[j + 1] = id;
    }
}

static void sprite_merge(GBC *g)
{
    int k = g->spr_next;
    int oi = g->spr_idx[k], x = g->spr_x[k], y = g->spr_y[k];
    uint8_t tile = g->oam[oi * 4 + 2], attr = g->oam[oi * 4 + 3];
    int h = (g->lcdc & 4) ? 16 : 8;
    int row = g->cur + 16 - y;
    if (attr & 0x40) row = h - 1 - row;
    if (h == 16) { tile = (uint8_t)((tile & 0xFE) | (row >> 3)); row &= 7; }
    int bank = g->cgb_mode ? ((attr >> 3) & 1) : 0;
    uint8_t lo = g->vram[bank][tile * 16 + row * 2], hi = g->vram[bank][tile * 16 + row * 2 + 1];
    for (int i = 0; i < 8; i++) {
        int bit = (attr & 0x20) ? i : 7 - i;
        uint8_t c = (uint8_t)(((lo >> bit) & 1) | (((hi >> bit) & 1) << 1));
        int ax = x + i;
        if (!c || ax < 8 || ax >= 168) continue;
        if (g->ob_col[ax] == 0 || (g->opri == 0 && g->cgb_mode && oi < g->ob_idx[ax])) {
            g->ob_col[ax] = c; g->ob_attr[ax] = attr; g->ob_idx[ax] = (uint8_t)oi;
        }
    }
}

static void fetcher_tick(GBC *g)
{
    if (g->fd < 6) {
        g->fd++;
        if (g->fd == 2) {
            int y, col, map;
            if (g->in_win) { map = (g->lcdc & 0x40) ? 0x1C00 : 0x1800; col = g->tile_ctr & 31; y = g->win_line; }
            else { map = (g->lcdc & 8) ? 0x1C00 : 0x1800; col = ((g->scx >> 3) + g->tile_ctr) & 31; y = (g->cur + g->scy) & 255; }
            int addr = map + (y >> 3) * 32 + col;
            g->fe_tile = g->vram[0][addr];
            g->fe_attr = g->cgb_mode ? g->vram[1][addr] : 0;
            g->fe_row = (uint8_t)(y & 7);
            if (g->fe_attr & 0x40) g->fe_row = (uint8_t)(7 - g->fe_row);
        } else if (g->fd == 4 || g->fd == 6) {
            int base = (g->lcdc & 0x10) ? g->fe_tile * 16 : 0x1000 + (int8_t)g->fe_tile * 16;
            base += g->fe_row * 2;
            int bank = (g->fe_attr >> 3) & 1;
            if (g->fd == 4) g->fe_lo = g->vram[bank][base]; else g->fe_hi = g->vram[bank][base + 1];
        }
        if (g->fd == 6 && g->first_fetch) { g->first_fetch = 0; g->fd = 0; }
    } else if (g->row_pos >= g->row_cnt) {
        for (int i = 0; i < 8; i++) {
            int bit = (g->fe_attr & 0x20) ? i : 7 - i;
            g->row_col[i] = (uint8_t)(((g->fe_lo >> bit) & 1) | (((g->fe_hi >> bit) & 1) << 1));
        }
        g->row_attr = g->fe_attr; g->row_pos = 0; g->row_cnt = 8;
        g->fd = 0; g->tile_ctr++;
    }
}

static uint16_t pal15(const uint8_t *p, int idx) { return (uint16_t)((p[idx * 2] | (p[idx * 2 + 1] << 8)) & 0x7FFF); }

static void m3_dot(GBC *g)
{
    g->m3++;
    if (g->spr_cur >= 0) {
        if (++g->spr_dots >= 6) { sprite_merge(g); g->spr_cur = -1; g->spr_next++; }
        return;
    }
    fetcher_tick(g);
    if (g->row_pos >= g->row_cnt) return;

    if (g->discard == 0) {
        if (!g->in_win && (g->lcdc & 0x20) && g->wy_trig && g->wx < 167 &&
            (g->lx + 7 == g->wx || (g->wx < 7 && g->lx == 0))) {
            g->in_win = 1; g->win_line++; g->tile_ctr = 0; g->row_pos = g->row_cnt = 0; g->fd = 1;
            g->discard = g->wx < 7 ? 7 - g->wx : 0;
            return;
        }
        if (g->spr_next < g->nspr && g->spr_x[g->spr_next] <= g->lx + 8) {
            if (g->fd >= 5) { g->spr_cur = g->spr_next; g->spr_dots = 1; }
            return;
        }
    }

    uint8_t col = g->row_col[g->row_pos++];
    uint8_t attr = g->row_attr;
    if (g->discard) { g->discard--; return; }

    int bgprio = g->cgb_mode ? (attr & 0x80) : 0;
    if (!g->cgb_mode && !(g->lcdc & 1)) col = 0;
    int ax = g->lx + 8;
    uint8_t oc = g->ob_col[ax], oa = g->ob_attr[ax];
    int master_off = g->cgb_mode && !(g->lcdc & 1);
    int use_obj = oc && (g->lcdc & 2) && (col == 0 || master_off || (!bgprio && !(oa & 0x80)));
    uint16_t c15;
    if (g->cgb_mode) {
        c15 = use_obj ? pal15(g->objpal, (oa & 7) * 4 + oc) : pal15(g->bgpal, (attr & 7) * 4 + col);
    } else if (use_obj) {
        int p = (oa >> 4) & 1, ci = ((p ? g->obp1 : g->obp0) >> (oc * 2)) & 3;
        c15 = pal15(g->objpal, p * 4 + ci);
    } else {
        c15 = pal15(g->bgpal, (g->bgp >> (col * 2)) & 3);
    }
    g->fb[g->cur * GBC_SCREEN_W + g->lx] = g->lut[c15];
    if (++g->lx == 160) {
        g->mode = 0;
        if (g->hdma_hblank && g->hdma_on) g->hdma_trigger = 1;
        stat_update(g);
    }
}

static void ppu_dot(GBC *g)
{
    if (!(g->lcdc & 0x80)) {
        if (++g->off_dots >= FRAME_DOTS) {
            g->off_dots = 0;
            for (int i = 0; i < GBC_SCREEN_W * GBC_SCREEN_H; i++) g->fb[i] = g->lut[0x7FFF];
            g->frame_ready = 1;
        }
        return;
    }
    int d = g->line_dot, cur = g->cur;
    if (cur < 144) {
        if (d == 0 && !g->first_line) {
            g->mode = 2; g->nspr = 0; g->spr_next = 0;
            if (cur) { g->ly = (uint8_t)cur; cmp_set(g, -1); }
            if ((g->lcdc & 0x20) && g->wy == cur) g->wy_trig = 1;
            stat_update(g);
        }
        if (d == 2 && cur && !g->first_line) { cmp_set(g, cur); stat_update(g); }
        if (g->mode == 2 && (d & 1) && d < 80) oam_scan_entry(g, d >> 1);
        if (d == 80) {
            if ((g->lcdc & 0x20) && g->wy == cur) g->wy_trig = 1;
            g->mode = 3; g->m3 = 0; g->lx = 0; g->fd = 0; g->first_fetch = 1; g->tile_ctr = 0;
            g->row_pos = g->row_cnt = 0; g->discard = g->scx & 7; g->in_win = 0;
            g->spr_cur = -1; g->spr_dots = 0; g->spr_next = 0;
            memset(g->ob_col, 0, sizeof g->ob_col);
            sort_sprites(g);
            stat_update(g);
        }
        if (g->mode == 3) m3_dot(g);
    } else {
        if (d == 0) { g->ly = (uint8_t)cur; cmp_set(g, -1); }
        if (cur == 153) {
            if (d == 2) { cmp_set(g, 153); stat_update(g); }
            if (d == 4) g->ly = 0;
            if (d == 8) { cmp_set(g, 0); stat_update(g); }
        } else if (d == 2) { cmp_set(g, cur); stat_update(g); }
        if (cur == 144 && d == 4) {
            g->iflag |= 1;
            if (!g->stat_line && (g->stat & 0x20)) g->iflag |= 2;
            g->mode = 1; g->frame_ready = 1;
            stat_update(g);
        }
    }
    g->first_line = (g->first_line && d + 1 < LINE_DOTS) ? 1 : 0;
    if (++g->line_dot == LINE_DOTS) {
        g->line_dot = 0;
        if (++g->cur == 154) { g->cur = 0; g->wy_trig = 0; g->win_line = -1; }
        if (g->cur == 0) { g->ly = 0; }
    }
}

/* ------------------------------------------------------------ APU */
static const uint8_t duty_tab[4][8] = {{0,0,0,0,0,0,0,1},{1,0,0,0,0,0,0,1},{1,0,0,0,0,1,1,1},{0,1,1,1,1,1,1,0}};

static int sq_out(const Square *s) { return (s->enabled && s->dac) ? (duty_tab[s->duty][s->duty_pos] ? s->vol : 0) : -1; }

static void apu_remix(GBC *g)
{
    int o[4];
    o[0] = sq_out(&g->sq[0]); o[1] = sq_out(&g->sq[1]);
    {
        const Wave *w = &g->wv;
        int v = -1;
        if (w->enabled && w->dac) { static const uint8_t sh[4] = {4, 0, 1, 2}; v = w->sample >> sh[w->vol_code]; }
        o[2] = v;
    }
    o[3] = (g->nz.enabled && g->nz.dac) ? ((g->nz.lfsr & 1) ? 0 : g->nz.vol) : -1;
    int l = 0, r = 0;
    for (int i = 0; i < 4; i++) {
        int v = o[i] < 0 ? 0 : (o[i] * 2 - 15);
        if (g->nr51 & (0x10 << i)) l += v;
        if (g->nr51 & (1 << i)) r += v;
    }
    g->outL = l * (((g->nr50 >> 4) & 7) + 1);
    g->outR = r * ((g->nr50 & 7) + 1);
    g->pcm12 = (uint8_t)(((o[0] > 0 ? o[0] : 0)) | ((o[1] > 0 ? o[1] : 0) << 4));
    g->pcm34 = (uint8_t)(((o[2] > 0 ? o[2] : 0)) | ((o[3] > 0 ? o[3] : 0) << 4));
}

static int sweep_calc(GBC *g)
{
    Square *s = &g->sq[0];
    int d = s->shadow >> s->sweep_shift;
    int n = s->sweep_dir ? s->shadow - d : s->shadow + d;
    if (s->sweep_dir) s->neg_used = 1;
    if (n > 2047) s->enabled = 0;
    return n;
}

static void len_clock(uint16_t *len, uint8_t en, uint8_t *enabled)
{
    if (en && *len) { if (--*len == 0) *enabled = 0; }
}

static void env_clock(uint8_t *vol, uint8_t dir, uint8_t period, uint8_t *timer, uint8_t enabled)
{
    if (!period || !enabled) return;
    if (*timer && --*timer == 0) {
        *timer = period;
        if (dir && *vol < 15) (*vol)++; else if (!dir && *vol > 0) (*vol)--;
    }
}

static void apu_div_event(GBC *g)
{
    int s = g->fs_step;
    if (!(s & 1)) {
        len_clock(&g->sq[0].length, g->sq[0].len_en, &g->sq[0].enabled);
        len_clock(&g->sq[1].length, g->sq[1].len_en, &g->sq[1].enabled);
        len_clock(&g->wv.length, g->wv.len_en, &g->wv.enabled);
        len_clock(&g->nz.length, g->nz.len_en, &g->nz.enabled);
    }
    if (s == 2 || s == 6) {
        Square *q = &g->sq[0];
        if (q->sweep_timer > 0 && --q->sweep_timer == 0) {
            q->sweep_timer = q->sweep_period ? q->sweep_period : 8;
            if (q->sweep_on && q->sweep_period) {
                int n = sweep_calc(g);
                if (n <= 2047 && q->sweep_shift) { q->shadow = q->freq = (uint16_t)n; sweep_calc(g); }
            }
        }
    }
    if (s == 7) {
        env_clock(&g->sq[0].vol, g->sq[0].env_dir, g->sq[0].env_period, &g->sq[0].env_timer, g->sq[0].enabled);
        env_clock(&g->sq[1].vol, g->sq[1].env_dir, g->sq[1].env_period, &g->sq[1].env_timer, g->sq[1].enabled);
        env_clock(&g->nz.vol, g->nz.env_dir, g->nz.env_period, &g->nz.env_timer, g->nz.enabled);
    }
    g->fs_step = (uint8_t)((s + 1) & 7);
    apu_remix(g);
}

static int noise_period(const Noise *n)
{
    int base = n->div_code ? n->div_code * 16 : 8;
    return base << n->shift;
}

static void apu_dot(GBC *g)
{
    if (g->apu_on) {
        int ch = 0;
        for (int i = 0; i < 2; i++) {
            Square *s = &g->sq[i];
            if (s->enabled && --s->timer <= 0) { s->timer += (2048 - s->freq) * 4; s->duty_pos = (s->duty_pos + 1) & 7; ch = 1; }
        }
        Wave *w = &g->wv;
        if (w->enabled && --w->timer <= 0) {
            w->timer += (2048 - w->freq) * 2; w->pos = (w->pos + 1) & 31;
            uint8_t b = w->ram[w->pos >> 1];
            w->sample = (w->pos & 1) ? (b & 0xF) : (b >> 4); ch = 1;
        }
        Noise *n = &g->nz;
        if (n->enabled && n->shift < 14 && --n->timer <= 0) {
            n->timer += noise_period(n);
            int x = (n->lfsr & 1) ^ ((n->lfsr >> 1) & 1);
            n->lfsr = (uint16_t)((n->lfsr >> 1) | (x << 14));
            if (n->width7) n->lfsr = (uint16_t)((n->lfsr & ~0x40) | (x << 6));
            ch = 1;
        }
        if (ch) apu_remix(g);
    }
    g->acc_l += g->outL; g->acc_r += g->outR; g->acc_n++;
    g->phase += g->sample_rate;
    if (g->phase >= CPU_HZ) {
        g->phase -= CPU_HZ;
        float l = (float)g->acc_l / g->acc_n, r = (float)g->acc_r / g->acc_n;
        g->acc_l = g->acc_r = g->acc_n = 0;
        float charge = 0.9989f; // approximates the DC-blocking capacitor at ~48kHz
        float ol = l - g->hp_l; g->hp_l = l - ol * charge;
        float or_ = r - g->hp_r; g->hp_r = r - or_ * charge;
        ol *= 60.f; or_ *= 60.f;
        if (ol > 32767) ol = 32767;
        if (ol < -32768) ol = -32768;
        if (or_ > 32767) or_ = 32767;
        if (or_ < -32768) or_ = -32768;
        size_t nw = (g->aw + 1) % g->acap;
        if (nw == g->ar) g->ar = (g->ar + 2) % g->acap; // drop oldest frame on overflow
        g->abuf[g->aw * 2] = (int16_t)ol; g->abuf[g->aw * 2 + 1] = (int16_t)or_;
        g->aw = (g->aw + 1) % g->acap;
    }
}

static void sq_trigger(GBC *g, int i)
{
    Square *s = &g->sq[i];
    s->enabled = s->dac;
    if (!s->length) { s->length = 64; if (s->len_en && (g->fs_step & 1)) s->length--; }
    s->timer = (2048 - s->freq) * 4 + 4;
    s->env_timer = s->env_period ? s->env_period : 8;
    s->vol = s->env_init;
    if (i == 0) {
        s->shadow = s->freq; s->neg_used = 0;
        s->sweep_timer = s->sweep_period ? s->sweep_period : 8;
        s->sweep_on = s->sweep_period || s->sweep_shift;
        if (s->sweep_shift) sweep_calc(g);
    }
}

static void apu_power_off(GBC *g)
{
    uint8_t ram[16]; memcpy(ram, g->wv.ram, 16);
    memset(g->sq, 0, sizeof g->sq); memset(&g->wv, 0, sizeof g->wv); memset(&g->nz, 0, sizeof g->nz);
    memcpy(g->wv.ram, ram, 16);
    g->nr50 = g->nr51 = 0; g->apu_on = 0;
    apu_remix(g);
}

static void apu_write(GBC *g, uint8_t r, uint8_t v)
{
    if (r >= 0x30) { if (g->wv.enabled) g->wv.ram[g->wv.pos >> 1] = v; else g->wv.ram[r - 0x30] = v; return; }
    if (r == 0x26) {
        int on = (v & 0x80) != 0;
        if (on && !g->apu_on) { g->apu_on = 1; g->fs_step = 0; }
        else if (!on && g->apu_on) apu_power_off(g);
        return;
    }
    if (!g->apu_on) return;
    Square *s0 = &g->sq[0], *s1 = &g->sq[1]; Wave *w = &g->wv; Noise *n = &g->nz;
    switch (r) {
    case 0x10:
        if (s0->neg_used && s0->sweep_dir && !(v & 8)) s0->enabled = 0;
        s0->sweep_period = (v >> 4) & 7; s0->sweep_dir = (v >> 3) & 1; s0->sweep_shift = v & 7; break;
    case 0x11: s0->duty = v >> 6; s0->length = 64 - (v & 63); break;
    case 0x16: s1->duty = v >> 6; s1->length = 64 - (v & 63); break;
    case 0x12: case 0x17: {
        Square *s = (r == 0x12) ? s0 : s1;
        s->env_init = v >> 4; s->env_dir = (v >> 3) & 1; s->env_period = v & 7;
        s->dac = (v & 0xF8) != 0; if (!s->dac) s->enabled = 0; break; }
    case 0x13: s0->freq = (uint16_t)((s0->freq & 0x700) | v); break;
    case 0x18: s1->freq = (uint16_t)((s1->freq & 0x700) | v); break;
    case 0x14: case 0x19: {
        Square *s = (r == 0x14) ? s0 : s1;
        s->freq = (uint16_t)((s->freq & 0xFF) | ((v & 7) << 8));
        int was = s->len_en; s->len_en = (v >> 6) & 1;
        if (!was && s->len_en && (g->fs_step & 1) && s->length) { if (--s->length == 0 && !(v & 0x80)) s->enabled = 0; }
        if (v & 0x80) sq_trigger(g, r == 0x14 ? 0 : 1);
        break; }
    case 0x1A: w->dac = (v >> 7) & 1; if (!w->dac) w->enabled = 0; break;
    case 0x1B: w->length = 256 - v; break;
    case 0x1C: w->vol_code = (v >> 5) & 3; break;
    case 0x1D: w->freq = (uint16_t)((w->freq & 0x700) | v); break;
    case 0x1E: {
        w->freq = (uint16_t)((w->freq & 0xFF) | ((v & 7) << 8));
        int was = w->len_en; w->len_en = (v >> 6) & 1;
        if (!was && w->len_en && (g->fs_step & 1) && w->length) { if (--w->length == 0 && !(v & 0x80)) w->enabled = 0; }
        if (v & 0x80) {
            w->enabled = w->dac;
            if (!w->length) { w->length = 256; if (w->len_en && (g->fs_step & 1)) w->length--; }
            w->timer = (2048 - w->freq) * 2 + 6; w->pos = 0;
        }
        break; }
    case 0x20: n->length = 64 - (v & 63); break;
    case 0x21:
        n->env_init = v >> 4; n->env_dir = (v >> 3) & 1; n->env_period = v & 7;
        n->dac = (v & 0xF8) != 0; if (!n->dac) n->enabled = 0; break;
    case 0x22: n->shift = v >> 4; n->width7 = (v >> 3) & 1; n->div_code = v & 7; break;
    case 0x23: {
        int was = n->len_en; n->len_en = (v >> 6) & 1;
        if (!was && n->len_en && (g->fs_step & 1) && n->length) { if (--n->length == 0 && !(v & 0x80)) n->enabled = 0; }
        if (v & 0x80) {
            n->enabled = n->dac;
            if (!n->length) { n->length = 64; if (n->len_en && (g->fs_step & 1)) n->length--; }
            n->timer = noise_period(n); n->lfsr = 0x7FFF;
            n->env_timer = n->env_period ? n->env_period : 8; n->vol = n->env_init;
        }
        break; }
    case 0x24: g->nr50 = v; break;
    case 0x25: g->nr51 = v; break;
    default: break;
    }
    apu_remix(g);
}

static uint8_t apu_read(GBC *g, uint8_t r)
{
    if (r >= 0x30) {
        if (g->wv.enabled) return g->wv.ram[g->wv.pos >> 1];
        return g->wv.ram[r - 0x30];
    }
    const Square *s0 = &g->sq[0], *s1 = &g->sq[1]; const Wave *w = &g->wv; const Noise *n = &g->nz;
    switch (r) {
    case 0x10: return 0x80 | (s0->sweep_period << 4) | (s0->sweep_dir << 3) | s0->sweep_shift;
    case 0x11: return 0x3F | (s0->duty << 6);
    case 0x12: return (s0->env_init << 4) | (s0->env_dir << 3) | s0->env_period;
    case 0x14: return 0xBF | (s0->len_en << 6);
    case 0x16: return 0x3F | (s1->duty << 6);
    case 0x17: return (s1->env_init << 4) | (s1->env_dir << 3) | s1->env_period;
    case 0x19: return 0xBF | (s1->len_en << 6);
    case 0x1A: return 0x7F | (w->dac << 7);
    case 0x1C: return 0x9F | (w->vol_code << 5);
    case 0x1E: return 0xBF | (w->len_en << 6);
    case 0x21: return (n->env_init << 4) | (n->env_dir << 3) | n->env_period;
    case 0x22: return (n->shift << 4) | (n->width7 << 3) | n->div_code;
    case 0x23: return 0xBF | (n->len_en << 6);
    case 0x24: return g->nr50;
    case 0x25: return g->nr51;
    case 0x26: return 0x70 | (g->apu_on << 7) | s0->enabled | (s1->enabled << 1) | (w->enabled << 2) | (n->enabled << 3);
    default: return 0xFF;
    }
}

static void apu_reset_regs(GBC *g)
{
    memset(g->sq, 0, sizeof g->sq); memset(&g->wv, 0, sizeof g->wv); memset(&g->nz, 0, sizeof g->nz);
    g->apu_on = 1; g->fs_step = 0; g->nz.lfsr = 0x7FFF;
    // wave RAM pattern left by CGB boot
    for (int i = 0; i < 16; i++) g->wv.ram[i] = (i & 1) ? 0xFF : 0x00;
    apu_write(g, 0x26, 0x80);
    apu_write(g, 0x11, 0xBF); apu_write(g, 0x12, 0xF3); apu_write(g, 0x25, 0xF3); apu_write(g, 0x24, 0x77);
    g->sq[0].enabled = 1; g->sq[0].vol = 0; g->sq[0].length = 0; g->sq[0].timer = 8192;
    apu_remix(g);
}

// CPU
static void tick(GBC *g)
{
    timer_tick(g);
    dma_step(g);
    int n = g->dbl ? 2 : 4;
    while (n--) { ppu_dot(g); apu_dot(g); }
}

static uint8_t rd(GBC *g, uint16_t a) { uint8_t v = mem_read(g, a); tick(g); return v; }
static void wr(GBC *g, uint16_t a, uint8_t v) { mem_write(g, a, v); tick(g); }

#define BC(g) ((uint16_t)((g)->b << 8 | (g)->c))
#define DE(g) ((uint16_t)((g)->d << 8 | (g)->e))
#define HL(g) ((uint16_t)((g)->h << 8 | (g)->l))
#define AF(g) ((uint16_t)((g)->a << 8 | ((g)->f & 0xF0)))
#define FZ 0x80
#define FN 0x40
#define FH 0x20
#define FC 0x10

static void set_hl(GBC *g, uint16_t v) { g->h = v >> 8; g->l = (uint8_t)v; }
static uint8_t fetch8(GBC *g) { return rd(g, g->pc++); }
static uint16_t fetch16(GBC *g) { uint8_t lo = fetch8(g); uint8_t hi = fetch8(g); return (uint16_t)(lo | hi << 8); }
static void push16(GBC *g, uint16_t v) { g->sp--; wr(g, g->sp, v >> 8); g->sp--; wr(g, g->sp, (uint8_t)v); }
static uint16_t pop16(GBC *g) { uint8_t lo = rd(g, g->sp++); uint8_t hi = rd(g, g->sp++); return (uint16_t)(lo | hi << 8); }

static uint8_t get_r(GBC *g, int i)
{
    switch (i) {
    case 0: return g->b; case 1: return g->c; case 2: return g->d; case 3: return g->e;
    case 4: return g->h; case 5: return g->l; case 6: return rd(g, HL(g)); default: return g->a;
    }
}
static void set_r(GBC *g, int i, uint8_t v)
{
    switch (i) {
    case 0: g->b = v; break; case 1: g->c = v; break; case 2: g->d = v; break; case 3: g->e = v; break;
    case 4: g->h = v; break; case 5: g->l = v; break; case 6: wr(g, HL(g), v); break; default: g->a = v;
    }
}
static uint16_t get_rr(GBC *g, int p) { return p == 0 ? BC(g) : p == 1 ? DE(g) : p == 2 ? HL(g) : g->sp; }
static void set_rr(GBC *g, int p, uint16_t v)
{
    if (p == 0) { g->b = v >> 8; g->c = (uint8_t)v; } else if (p == 1) { g->d = v >> 8; g->e = (uint8_t)v; }
    else if (p == 2) set_hl(g, v); else g->sp = v;
}
static int cond(GBC *g, int y)
{
    switch (y & 3) { case 0: return !(g->f & FZ); case 1: return (g->f & FZ) != 0; case 2: return !(g->f & FC); default: return (g->f & FC) != 0; }
}

static void alu(GBC *g, int op, uint8_t v)
{
    unsigned a = g->a, r; int c = (g->f & FC) ? 1 : 0;
    switch (op) {
    case 0: case 1:
        if (op == 0) c = 0;
        r = a + v + c; g->f = (uint8_t)(((r & 0xFF) == 0 ? FZ : 0) | (((a & 0xF) + (v & 0xF) + c) > 0xF ? FH : 0) | (r > 0xFF ? FC : 0));
        g->a = (uint8_t)r; break;
    case 2: case 3: case 7:
        if (op != 3) c = 0;
        r = a - v - c; g->f = (uint8_t)(FN | ((r & 0xFF) == 0 ? FZ : 0) | (((a & 0xF) - (v & 0xF) - c) & 0x10 ? FH : 0) | (r > 0xFF ? FC : 0));
        if (op != 7) g->a = (uint8_t)r;
        break;
    case 4: g->a &= v; g->f = (uint8_t)(FH | (g->a ? 0 : FZ)); break;
    case 5: g->a ^= v; g->f = g->a ? 0 : FZ; break;
    case 6: g->a |= v; g->f = g->a ? 0 : FZ; break;
    }
}

static uint8_t inc8(GBC *g, uint8_t v) { v++; g->f = (uint8_t)((g->f & FC) | (v ? 0 : FZ) | ((v & 0xF) == 0 ? FH : 0)); return v; }
static uint8_t dec8(GBC *g, uint8_t v) { v--; g->f = (uint8_t)((g->f & FC) | FN | (v ? 0 : FZ) | ((v & 0xF) == 0xF ? FH : 0)); return v; }

static uint8_t cb_op(GBC *g, int y, uint8_t v)
{
    uint8_t c = 0, r = v;
    switch (y) {
    case 0: c = v >> 7; r = (uint8_t)((v << 1) | c); break;
    case 1: c = v & 1; r = (uint8_t)((v >> 1) | (c << 7)); break;
    case 2: c = v >> 7; r = (uint8_t)((v << 1) | ((g->f & FC) ? 1 : 0)); break;
    case 3: c = v & 1; r = (uint8_t)((v >> 1) | ((g->f & FC) ? 0x80 : 0)); break;
    case 4: c = v >> 7; r = (uint8_t)(v << 1); break;
    case 5: c = v & 1; r = (uint8_t)((v >> 1) | (v & 0x80)); break;
    case 6: r = (uint8_t)((v << 4) | (v >> 4)); c = 0; break;
    case 7: c = v & 1; r = v >> 1; break;
    }
    g->f = (uint8_t)((r ? 0 : FZ) | (c ? FC : 0));
    return r;
}

static void do_cb(GBC *g)
{
    uint8_t op = fetch8(g);
    int x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    uint8_t v = get_r(g, z);
    if (x == 0) set_r(g, z, cb_op(g, y, v));
    else if (x == 1) g->f = (uint8_t)((g->f & FC) | FH | ((v >> y) & 1 ? 0 : FZ));
    else if (x == 2) set_r(g, z, (uint8_t)(v & ~(1 << y)));
    else set_r(g, z, (uint8_t)(v | (1 << y)));
}

static void interrupt_dispatch(GBC *g)
{
    tick(g); tick(g);
    g->sp--; wr(g, g->sp, g->pc >> 8);
    uint8_t pend = g->iflag & g->ie & 0x1F;
    g->sp--; wr(g, g->sp, (uint8_t)g->pc);
    if (!pend) g->pc = 0;
    else {
        int n = 0; while (!(pend & (1 << n))) n++;
        g->iflag &= (uint8_t)~(1 << n); g->pc = (uint16_t)(0x40 + n * 8);
    }
    tick(g);
    g->ime = 0; g->ei_count = 0;
}

static void cpu_step(GBC *g)
{
    if (g->hdma_trigger) { g->hdma_trigger = 0; if (g->hdma_on && g->hdma_hblank) hdma_block(g); }
    if (g->halted) {
        if (g->iflag & g->ie & 0x1F) g->halted = 0;
        else { tick(g); return; }
    }
    if (g->stopped) { tick(g); return; }
    if (g->ime && (g->iflag & g->ie & 0x1F)) { interrupt_dispatch(g); return; }

    uint8_t op = rd(g, g->pc);
    if (g->halt_bug) g->halt_bug = 0; else g->pc++;
    int x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    int was_ei = 0; (void)was_ei;

    if (x == 1) {
        if (op == 0x76) {
            if (!g->ime && (g->iflag & g->ie & 0x1F)) g->halt_bug = 1; else g->halted = 1;
        } else set_r(g, y, get_r(g, z));
    } else if (x == 2) {
        alu(g, y, get_r(g, z));
    } else if (x == 0) {
        switch (z) {
        case 0:
            if (y == 0) {}
            else if (y == 1) { uint16_t a = fetch16(g); wr(g, a, (uint8_t)g->sp); wr(g, (uint16_t)(a + 1), g->sp >> 8); }
            else if (y == 2) {
                fetch8(g);
                if (g->key1_armed && g->cgb_mode) {
                    g->dbl ^= 1; g->key1_armed = 0; set_div(g, 0);
                    for (int i = 0; i < 2050; i++) tick(g);
                } else { set_div(g, 0); g->stopped = 1; }
            }
            else {
                int8_t e = (int8_t)fetch8(g);
                if (y == 3 || cond(g, y - 4)) { tick(g); g->pc = (uint16_t)(g->pc + e); }
            }
            break;
        case 1:
            if (!q) set_rr(g, p, fetch16(g));
            else {
                unsigned hl = HL(g), v = get_rr(g, p), r = hl + v;
                tick(g);
                g->f = (uint8_t)((g->f & FZ) | (((hl & 0xFFF) + (v & 0xFFF)) > 0xFFF ? FH : 0) | (r > 0xFFFF ? FC : 0));
                set_hl(g, (uint16_t)r);
            }
            break;
        case 2: {
            uint16_t a;
            if (p == 0) a = BC(g); else if (p == 1) a = DE(g); else a = HL(g);
            if (!q) wr(g, a, g->a); else g->a = rd(g, a);
            if (p == 2) set_hl(g, (uint16_t)(HL(g) + 1)); else if (p == 3) set_hl(g, (uint16_t)(HL(g) - 1));
            break; }
        case 3: tick(g); set_rr(g, p, (uint16_t)(get_rr(g, p) + (q ? -1 : 1))); break;
        case 4: set_r(g, y, inc8(g, get_r(g, y))); break;
        case 5: set_r(g, y, dec8(g, get_r(g, y))); break;
        case 6: { uint8_t n = fetch8(g); set_r(g, y, n); break; }
        case 7:
            switch (y) {
            case 0: g->f = 0; { uint8_t c = g->a >> 7; g->a = (uint8_t)((g->a << 1) | c); g->f = c ? FC : 0; } break;
            case 1: { uint8_t c = g->a & 1; g->a = (uint8_t)((g->a >> 1) | (c << 7)); g->f = c ? FC : 0; } break;
            case 2: { uint8_t c = g->a >> 7; g->a = (uint8_t)((g->a << 1) | ((g->f & FC) ? 1 : 0)); g->f = c ? FC : 0; } break;
            case 3: { uint8_t c = g->a & 1; g->a = (uint8_t)((g->a >> 1) | ((g->f & FC) ? 0x80 : 0)); g->f = c ? FC : 0; } break;
            case 4: {
                int a = g->a, adj = 0, c = (g->f & FC) != 0;
                if (g->f & FN) { if (g->f & FH) adj |= 6; if (c) adj |= 0x60; a -= adj; }
                else { if ((g->f & FH) || (a & 0xF) > 9) adj |= 6; if (c || a > 0x99) { adj |= 0x60; c = 1; } a += adj; }
                g->a = (uint8_t)a; g->f = (uint8_t)((g->f & FN) | (g->a ? 0 : FZ) | (c ? FC : 0)); break; }
            case 5: g->a = (uint8_t)~g->a; g->f |= FN | FH; break;
            case 6: g->f = (uint8_t)((g->f & FZ) | FC); break;
            case 7: g->f = (uint8_t)((g->f & FZ) | ((g->f & FC) ? 0 : FC)); break;
            }
            break;
        }
    } else {
        switch (z) {
        case 0:
            if (y < 4) { tick(g); if (cond(g, y)) { g->pc = pop16(g); tick(g); } }
            else if (y == 4) { uint8_t n = fetch8(g); wr(g, (uint16_t)(0xFF00 | n), g->a); }
            else if (y == 6) { uint8_t n = fetch8(g); g->a = rd(g, (uint16_t)(0xFF00 | n)); }
            else {
                int8_t e = (int8_t)fetch8(g); unsigned sp = g->sp;
                uint8_t fl = (uint8_t)((((sp & 0xF) + ((uint8_t)e & 0xF)) > 0xF ? FH : 0) | (((sp & 0xFF) + (uint8_t)e) > 0xFF ? FC : 0));
                uint16_t r = (uint16_t)(g->sp + e);
                tick(g);
                if (y == 5) { tick(g); g->sp = r; } else set_hl(g, r);
                g->f = fl;
            }
            break;
        case 1:
            if (!q) {
                uint16_t v = pop16(g);
                if (p == 0) { g->b = v >> 8; g->c = (uint8_t)v; } else if (p == 1) { g->d = v >> 8; g->e = (uint8_t)v; }
                else if (p == 2) set_hl(g, v); else { g->a = v >> 8; g->f = v & 0xF0; }
            } else if (p == 0) { g->pc = pop16(g); tick(g); }
            else if (p == 1) { g->pc = pop16(g); tick(g); g->ime = 1; }
            else if (p == 2) g->pc = HL(g);
            else { tick(g); g->sp = HL(g); }
            break;
        case 2:
            if (y < 4) { uint16_t a = fetch16(g); if (cond(g, y)) { g->pc = a; tick(g); } }
            else if (y == 4) wr(g, (uint16_t)(0xFF00 | g->c), g->a);
            else if (y == 6) g->a = rd(g, (uint16_t)(0xFF00 | g->c));
            else if (y == 5) { uint16_t a = fetch16(g); wr(g, a, g->a); }
            else { uint16_t a = fetch16(g); g->a = rd(g, a); }
            break;
        case 3:
            if (y == 0) { uint16_t a = fetch16(g); g->pc = a; tick(g); }
            else if (y == 1) do_cb(g);
            else if (y == 6) { g->ime = 0; g->ei_count = 0; }
            else if (y == 7) g->ei_count = 2;
            break;
        case 4:
            if (y < 4) { uint16_t a = fetch16(g); if (cond(g, y)) { tick(g); push16(g, g->pc); g->pc = a; } }
            break;
        case 5:
            if (!q) {
                uint16_t v = p == 0 ? BC(g) : p == 1 ? DE(g) : p == 2 ? HL(g) : AF(g);
                tick(g); push16(g, v);
            } else if (y == 1) { uint16_t a = fetch16(g); tick(g); push16(g, g->pc); g->pc = a; }
            break;
        case 6: { uint8_t n = fetch8(g); alu(g, y, n); break; }
        case 7: tick(g); push16(g, g->pc); g->pc = (uint16_t)(y * 8); break;
        }
    }
    if (g->ei_count && --g->ei_count == 0) g->ime = 1;
}

// API
static void set_compat_palettes(GBC *g)
{
    const uint8_t *r = g->rom;
    int nint = (r[0x14B] == 0x01) || (r[0x14B] == 0x33 && r[0x144] == '0' && r[0x145] == '1');
    int idx = 0;
    uint8_t cs = 0;
    if (nint) {
        for (int i = 0; i < 16; i++) cs = (uint8_t)(cs + r[0x134 + i]);
        for (int i = 0; i < (int)sizeof pal_checksums; i++) {
            if (pal_checksums[i] != cs) continue;
            if (i >= PAL_FIRST_DUP && r[0x137] != (uint8_t)pal_dups[i - PAL_FIRST_DUP]) continue;
            idx = pal_index[i]; break;
        }
    }
    g->b = cs;
    const uint8_t *cb = pal_combos[idx];
    for (int p = 0; p < 3; p++) {
        uint8_t *dst = (p == 0) ? g->objpal : (p == 1) ? g->objpal + 8 : g->bgpal;
        for (int i = 0; i < 4; i++) {
            uint16_t c = pal_colors[cb[p] + i];
            dst[i * 2] = (uint8_t)c; dst[i * 2 + 1] = (uint8_t)(c >> 8);
        }
    }
}

void gbc_reset(GBC *g)
{
    memset(&g->state_start, 0, (size_t)(&g->state_end - &g->state_start) + 1);
    g->cgb_mode = (g->rom[0x143] & 0x80) != 0;
    g->opri = g->cgb_mode ? 0 : 1;
    g->a = 0x11; g->f = 0x80; g->b = 0; g->c = 0;
    if (g->cgb_mode) { g->d = 0xFF; g->e = 0x56; g->h = 0; g->l = 0x0D; }
    else { g->d = 0; g->e = 0x08; g->h = 0; g->l = 0x7C; }
    g->sp = 0xFFFE; g->pc = 0x0100;
    g->iflag = 0x01; g->p1 = 0x30; g->joy_prev = 0x0F;
    g->tac = 0; g->div = 0x2678;
    g->bgp = 0xFC; g->obp0 = g->obp1 = 0xFF;
    g->hdma_left = 0x7F; g->hdma_src = g->hdma_dst = 0;
    g->bcps = g->ocps = 0;
    for (int i = 0; i < 64; i++) { g->bgpal[i] = 0xFF; g->objpal[i] = (i & 1) ? 0x7F : 0xFF; }
    if (!g->cgb_mode) {
        memset(g->bgpal, 0, 64); memset(g->objpal, 0, 64);
        set_compat_palettes(g);
    }
    g->rom_bank = 1; g->rom0_bank = 0; g->ram_bank = 0; g->ram_en = 0;
    g->rtc_last = time(NULL);
    g->win_line = -1; g->cmp_ly = 0; g->m3 = -1; g->spr_cur = -1;
    apu_reset_regs(g);
    g->lcdc = 0;
    lcd_set(g, 0x91);
    g->stat = 0;
}

GBC *gbc_new(void)
{
    GBC *g = (GBC *)calloc(1, sizeof *g);
    if (!g) return NULL;
    g->color_correct = 1;
    build_lut(g);
    g->sample_rate = 48000; g->acap = 32768;
    g->abuf = (int16_t *)calloc(g->acap * 2, sizeof(int16_t));
    return g;
}

void gbc_free(GBC *g)
{
    if (!g) return;
    free(g->rom); free(g->cram); free(g->abuf); free(g);
}

int gbc_load_rom(GBC *g, const uint8_t *data, size_t size)
{
    if (size < 0x150) return 1;
    uint8_t type = data[0x147];
    int mbc, bat = 0, rtc = 0;
    switch (type) {
    case 0x00: case 0x08: case 0x09: mbc = MBC_NONE; bat = (type == 9); break;
    case 0x01: case 0x02: case 0x03: mbc = MBC1; bat = (type == 3); break;
    case 0x05: case 0x06: mbc = MBC2; bat = (type == 6); break;
    case 0x0F: case 0x10: mbc = MBC3; bat = 1; rtc = 1; break;
    case 0x11: case 0x12: case 0x13: mbc = MBC3; bat = (type == 0x13); break;
    case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: mbc = MBC5; bat = (type == 0x1B || type == 0x1E); break;
    default: return 2;
    }
    size_t banks = 2;
    while (banks * 0x4000 < size) banks <<= 1;
    free(g->rom); free(g->cram); g->cram = NULL; g->cram_size = 0;
    g->rom = (uint8_t *)malloc(banks * 0x4000);
    if (!g->rom) return 3;
    memset(g->rom, 0xFF, banks * 0x4000);
    memcpy(g->rom, data, size);
    g->rom_size = banks * 0x4000; g->rom_banks = (uint32_t)banks;
    g->mbc = mbc; g->has_battery = bat; g->has_rtc = rtc;
    g->mbc1m = (mbc == MBC1 && size >= 0x44000 && memcmp(data + 0x104, data + 0x40104, 0x30) == 0);
    g->is_cgb_game = (data[0x143] & 0x80) != 0;
    static const size_t rs[6] = {0, 0x800, 0x2000, 0x8000, 0x20000, 0x10000};
    if (mbc == MBC2) g->cram_size = 0x200;
    else if (data[0x149] < 6 && (type == 0x02 || type == 0x03 || type == 0x08 || type == 0x09 || type == 0x10 ||
             type == 0x12 || type == 0x13 || (type >= 0x1A && type != 0x1C && type <= 0x1E)))
        g->cram_size = rs[data[0x149]];
    if (g->cram_size) { g->cram = (uint8_t *)malloc(g->cram_size); memset(g->cram, mbc == MBC2 ? 0x0F : 0xFF, g->cram_size); }
    for (int i = 0; i < 16; i++) { char c = (char)data[0x134 + i]; g->title[i] = (c >= 32 && c < 127) ? c : 0; }
    g->title[16] = 0;
    g->save_dirty = 0;
    gbc_reset(g);
    return 0;
}

void gbc_set_buttons(GBC *g, uint8_t m) { g->buttons_in = m; joy_update(g); }

void gbc_run_frame(GBC *g)
{
    if (!g->rom) return;
    g->frame_ready = 0;
    long guard = 0;
    while (!g->frame_ready && guard++ < 200000) cpu_step(g);
}

const uint32_t *gbc_framebuffer(const GBC *g) { return g->fb; }

void gbc_set_sample_rate(GBC *g, int hz) { if (hz >= 8000 && hz <= 192000) g->sample_rate = hz; g->phase = 0; }

size_t gbc_read_audio(GBC *g, int16_t *out, size_t max)
{
    size_t n = 0;
    while (n < max && g->ar != g->aw) {
        out[n * 2] = g->abuf[g->ar * 2]; out[n * 2 + 1] = g->abuf[g->ar * 2 + 1];
        g->ar = (g->ar + 1) % g->acap; n++;
    }
    return n;
}

const char *gbc_title(const GBC *g) { return g->title; }
int gbc_is_cgb_game(const GBC *g) { return g->is_cgb_game; }
int gbc_has_battery(const GBC *g) { return g->has_battery; }
size_t gbc_save_size(const GBC *g) { return g->cram_size + (g->has_rtc ? 18 : 0); }

void gbc_save_get(GBC *g, uint8_t *out)
{
    if (g->cram_size) memcpy(out, g->cram, g->cram_size);
    if (g->has_rtc) {
        uint8_t *p = out + g->cram_size;
        rtc_update(g);
        memcpy(p, g->rtc_live, 5); memcpy(p + 5, g->rtc_lat, 5);
        uint64_t t = (uint64_t)g->rtc_last;
        for (int i = 0; i < 8; i++) p[10 + i] = (uint8_t)(t >> (8 * i));
    }
}

void gbc_save_set(GBC *g, const uint8_t *in, size_t size)
{
    size_t n = size < g->cram_size ? size : g->cram_size;
    if (n) memcpy(g->cram, in, n);
    if (g->has_rtc && size >= g->cram_size + 18) {
        const uint8_t *p = in + g->cram_size;
        memcpy(g->rtc_live, p, 5); memcpy(g->rtc_lat, p + 5, 5);
        uint64_t t = 0;
        for (int i = 0; i < 8; i++) t |= (uint64_t)p[10 + i] << (8 * i);
        g->rtc_last = (time_t)t; g->rtc_halt = (g->rtc_live[4] & 0x40) != 0;
        rtc_update(g);
    }
    g->save_dirty = 0;
}

int gbc_save_dirty(const GBC *g) { return g->save_dirty; }
void gbc_save_clear_dirty(GBC *g) { g->save_dirty = 0; }

#define STATE_LEN ((size_t)(offsetof(GBC, state_end) - offsetof(GBC, state_start) + 1))
size_t gbc_state_size(const GBC *g) { return 8 + STATE_LEN + g->cram_size; }

int gbc_state_save(const GBC *g, uint8_t *out)
{
    memcpy(out, "GBS1", 4);
    uint32_t n = (uint32_t)STATE_LEN; memcpy(out + 4, &n, 4);
    memcpy(out + 8, &g->state_start, STATE_LEN);
    if (g->cram_size) memcpy(out + 8 + STATE_LEN, g->cram, g->cram_size);
    return 0;
}

int gbc_state_load(GBC *g, const uint8_t *in, size_t size)
{
    uint32_t n;
    if (size != gbc_state_size(g) || memcmp(in, "GBS1", 4)) return 1;
    memcpy(&n, in + 4, 4);
    if (n != STATE_LEN) return 1;
    memcpy(&g->state_start, in + 8, STATE_LEN);
    if (g->cram_size) memcpy(g->cram, in + 8 + STATE_LEN, g->cram_size);
    g->ar = g->aw = 0;
    return 0;
}

void gbc_set_color_correction(GBC *g, int en) { g->color_correct = en; build_lut(g); }
uint8_t gbc_peek(GBC *g, uint16_t a) { return mem_read(g, a); }
void gbc_set_serial_callback(GBC *g, void (*cb)(void *, uint8_t), void *u) { g->serial_cb = cb; g->serial_user = u; }
