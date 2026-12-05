/* Headless runner: test_headless rom.gb frames out.ppm [audio.raw] */
#include "gbc.h"
#include <stdio.h>
#include <stdlib.h>
static void ser(void *u, uint8_t b) { (void)u; putchar(b); fflush(stdout); }
int main(int argc, char **argv)
{
    if (argc < 4) return 1;
    FILE *f = fopen(argv[1], "rb"); if (!f) return 2;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(n); fread(d, 1, n, f); fclose(f);
    GBC *g = gbc_new(); int r = gbc_load_rom(g, d, n);
    if (r) { printf("load error %d\n", r); return 3; }
    gbc_set_serial_callback(g, ser, 0);
    int frames = atoi(argv[2]);
    FILE *au = argc > 4 ? fopen(argv[4], "wb") : NULL;
    static int16_t ab[4096 * 2];
    for (int i = 0; i < frames; i++) {
        gbc_run_frame(g);
        size_t k; while ((k = gbc_read_audio(g, ab, 4096))) if (au) fwrite(ab, 4, k, au);
    }
    FILE *o = fopen(argv[3], "wb");
    fprintf(o, "P6\n160 144\n255\n");
    const uint32_t *fb = gbc_framebuffer(g);
    for (int i = 0; i < 160 * 144; i++) { fputc(fb[i] >> 16, o); fputc(fb[i] >> 8, o); fputc(fb[i], o); }
    fclose(o);
    printf("\ntitle=%s cgb=%d\n", gbc_title(g), gbc_is_cgb_game(g));
    /* blargg result text at $A004.. when signature DE B0 61 at $A001 */
    if (gbc_peek(g, 0xA001) == 0xDE && gbc_peek(g, 0xA002) == 0xB0) {
        printf("status=%02x text: ", gbc_peek(g, 0xA000));
        for (int a = 0xA004; a < 0xA200 && gbc_peek(g, a); a++) putchar(gbc_peek(g, a));
        putchar('\n');
    }
    return 0;
}
