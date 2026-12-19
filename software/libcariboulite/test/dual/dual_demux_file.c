/*
 * Feed a raw dual-RX SMI byte capture through the demux.
 *
 *   dual_demux_file IN.bin [S1G.cs16 HIF.cs16]   demux a capture, print counts,
 *                                                optionally write each channel
 *   dual_demux_file --selftest                   write a synthetic capture to a
 *                                                temp file, demux it back from
 *                                                the file and verify
 *
 * The capture is the byte stream read() returns from /dev/smi in rx_both
 * state. Output files are interleaved int16 I/Q (CS16), host byte order.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include "caribou_smi/caribou_smi_demux.h"

static int demux_file(const char *in, const char *out0, const char *out1,
                      uint64_t *n0, uint64_t *n1, caribou_demux_stats_st *st_out,
                      int (*check)(int ch, const caribou_demux_sample_st *s, size_t n))
{
    FILE *f = fopen(in, "rb");
    FILE *o[2] = { NULL, NULL };
    static uint8_t buf[65537];
    static caribou_demux_sample_st smp[1 << 16];
    caribou_demux_st d;
    int bad = 0;

    if (!f) { perror(in); return -1; }
    if (out0 && !(o[0] = fopen(out0, "wb"))) { perror(out0); fclose(f); return -1; }
    if (out1 && !(o[1] = fopen(out1, "wb"))) { perror(out1); fclose(f); if (o[0]) fclose(o[0]); return -1; }
    caribou_demux_init(&d, 1 << 16);
    *n0 = *n1 = 0;

    size_t r;
    // odd read size: words straddle reads, as they do from the driver
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        caribou_demux_feed(&d, buf, r);
        for (int ch = 0; ch < 2; ch++)
        {
            size_t n;
            while ((n = caribou_demux_read(&d, (caribou_demux_ch_en)ch, smp, 1 << 16)) > 0)
            {
                if (o[ch]) fwrite(smp, sizeof(smp[0]), n, o[ch]);
                if (check && check(ch, smp, n)) bad = 1;
                if (ch) *n1 += n; else *n0 += n;
            }
        }
    }
    caribou_demux_get_stats(&d, st_out);
    caribou_demux_free(&d);
    fclose(f);
    for (int ch = 0; ch < 2; ch++) if (o[ch]) fclose(o[ch]);
    return bad ? 1 : 0;
}

//------------------------------------------------------------------ selftest
static uint32_t expect[2];
static int check_seq(int ch, const caribou_demux_sample_st *s, size_t n)
{
    for (size_t k = 0; k < n; k++)
    {
        // S1G: i = seq; HiF: i = seq (the demux undoes the HiF I/Q swap)
        if ((uint32_t)(s[k].i & 0xFFF) != (expect[ch] & 0xFFF) || s[k].q != (ch ? -7 : 9)) return 1;
        expect[ch]++;
    }
    return 0;
}

static int selftest(void)
{
    char path[] = "/tmp/dual_demux_selftestXXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 1; }
    FILE *f = fdopen(fd, "wb");
    uint32_t seq[2] = {0, 0};
    uint64_t lfsr = 0xACE1;
    const uint64_t N = 3000000;
    for (uint64_t k = 0; k < N; k++)
    {
        lfsr = (lfsr >> 1) ^ (-(lfsr & 1u) & 0xB400u);
        int ch = (int)(lfsr & 1);
        uint32_t w;
        if (ch == 0) w = 0x80004000u | ((seq[0] & 0xFFF) << 17) | ((9u & 0x1FFF) << 1);
        else w = 0x80004000u | (((uint32_t)-7 & 0x1FFF) << 17) | ((seq[1] & 0xFFF) << 1) | 1u;
        seq[ch]++;
        uint8_t b[4] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24) };
        fwrite(b, 1, 4, f);
    }
    fclose(f);

    uint64_t n0, n1;
    caribou_demux_stats_st st;
    expect[0] = expect[1] = 0;
    int rc = demux_file(path, NULL, NULL, &n0, &n1, &st, check_seq);
    remove(path);
    printf("selftest: %" PRIu64 " words -> S1G %" PRIu64 " (sent %u), HiF %" PRIu64 " (sent %u), framing errors %" PRIu64 "\n",
           N, n0, seq[0], n1, seq[1], st.framing_errors);
    if (rc != 0 || n0 != seq[0] || n1 != seq[1] || st.framing_errors != 0)
    {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--selftest")) return selftest();
    if (argc != 2 && argc != 4)
    {
        fprintf(stderr, "usage: %s IN.bin [S1G.cs16 HIF.cs16] | --selftest\n", argv[0]);
        return 2;
    }
    uint64_t n0, n1;
    caribou_demux_stats_st st;
    if (demux_file(argv[1], argc == 4 ? argv[2] : NULL, argc == 4 ? argv[3] : NULL, &n0, &n1, &st, NULL) < 0) return 1;
    printf("S1G %" PRIu64 " samples, HiF %" PRIu64 " samples; words %" PRIu64 ", framing errors %" PRIu64
           ", resyncs %" PRIu64 ", bytes skipped %" PRIu64 "\n",
           n0, n1, st.words_total, st.framing_errors, st.resyncs, st.bytes_skipped);
    return 0;
}
