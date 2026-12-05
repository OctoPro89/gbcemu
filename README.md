# GBA Emulator (from scratch, C99)

A Game Boy Advance emulator written from scratch in C, with a dependency-free Windows front-end (Win32 + GDI video + waveOut audio). mGBA was used as a behavioral reference.

You supply your own ROMs. **No BIOS file is needed** – BIOS calls are high-level emulated.

## Use
`gbaemu.exe game.gba`, or drag a ROM onto the window, or Ctrl+O.
Saves are written next to the ROM as `game.sav` (auto-detected SRAM / Flash 64K / Flash 128K / EEPROM 512B/8K).

| GBA | Key |  | Key |
|---|---|---|---|
| D-pad | Arrow keys | A / B | X / Z |
| L / R | A / S | Start | Enter |
| Select | Backspace or Right Shift | Turbo (hold) | Tab |

Ctrl+O open · Ctrl+R reset · P pause · M mute · Esc quit · Video menu: 1x–5x.
A joystick/gamepad (first Windows joystick device) also works.

## What's implemented
* ARM7TDMI: complete ARM + Thumb instruction sets, all modes/banking, IRQ, SWI,
  approximate wait-state/cycle timing (WAITCNT, sequential/non-sequential, prefetch approximation)
* PPU: modes 0–5, text + affine BGs, bitmap modes, regular + affine sprites (1D/2D),
  windows (WIN0/1/OBJ), mosaic (BG), alpha / brighten / darken blending, forced blank
* DMA 0–3 (immediate/VBlank/HBlank/FIFO-special), timers 0–3 with cascade, IRQs, HALT
* APU: PSG channels 1–4 (sweep/envelope/length/wave RAM banks/noise) + Direct Sound A/B FIFOs
* HLE BIOS: Div, Sqrt, ArcTan/2, CpuSet/FastSet, LZ77, Huffman, RLE, Diff, BitUnPack,
  Bg/ObjAffineSet, IntrWait/VBlankIntrWait, Halt, RegisterRamReset, SoftReset, MidiKey2Freq
* Backup: SRAM, Flash 64K/128K (incl. bank switch, chip/sector erase), EEPROM (DMA bit-serial)

## Testing done
Core (everything except `main_win32.c`) was built with gcc and run headless against
mGBA's `cinema` test ROMs, compared to their reference screenshots:
* `obj/2d-wrap` – pixel-exact
* `blend/disabled-bg-semitrans-blend` – matches except a ±1/255 colour rounding difference
  (the reference blends in 8-bit; hardware blends in 5-bit)
* `irq/keyirq` – all PPU/text output and IRQ/IntrWait flow match; one keypad-IRQ
  sub-check still reports FAIL
* Memory clean against sanitizers
`tests/` holds the headless runners (`make test`).

## Known limitations (be aware before expecting "plays everything")
* No RTC/GPIO (Pokémon R/S/E clock, Boktai solar sensor), no rumble/tilt, no link cable, no save states, no cheats, no frame-skip.
* Timing is approximate, not cycle-exact (no exact prefetch buffer, no VRAM/OAM access stalls, no sprite-per-scanline cycle limit). A few timing-sensitive games will glitch.
* Sprite mosaic and some obscure open-bus/unmapped-memory behaviours are not emulated.
* Audio is mixed at 44.1 kHz without GBA's PWM resolution/bias aliasing.
* GBA ROM "bad dump"/multiboot and compressed (zip) ROMs are not supported.
