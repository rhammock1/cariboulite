/*
 * Host unit tests for the dual-RX library support (no hardware):
 *
 *  1. decode: the demux decodes S1G and HiF words exactly like the stock
 *     single-channel path (caribou_smi_rx_data_analyze).
 *  2. split + alignment: random chunking (down to 1 byte), a byte slip and a
 *     corrupted word; every framed word lands in the right channel, in order.
 *  3. sweep: HiF retunes every 20 ms for 10 s of simulated stream while S1G
 *     streams; zero S1G gaps, no pre-retune (or unsettled) HiF word leaks.
 *     The pipeline model (see sim_st) has chunk-aligned DMA periods whose
 *     callbacks run up to one period late (so two completed periods can wait
 *     while the next fills), a FIFO fill that sits at its (1024 + 64)-word
 *     maximum a quarter of the time, random reader sizes, retunes that land
 *     in the middle of a reader read and 25% zero-time retunes. Exact DMA
 *     pending bytes (driver report) and the 2-chunk fallback. Several rate
 *     pairs and seeds.
 *  4. negative control: zero-time retunes give the exact bound no slack; a
 *     bound 8 words short must leak, the correct one must not.
 *  5. SPI log: the modem state mapping (cariboulite_dual_modem) writes only
 *     RF24_CMD for HiF. The full real-tune SPI log, through
 *     cariboulite_radio_tune_only, is test_dual_tune.c.
 *  6. bound arithmetic, exact and fallback DMA terms.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include "caribou_smi/caribou_smi_demux.h"
#include "caribou_smi/caribou_dual_core.h"
#include "cariboulite_dual_modem.h"

static int g_fail = 0;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

//------------------------------------------------------------------ helpers
static uint64_t rng_state = 1;
static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}
static uint64_t rnd_range(uint64_t lo, uint64_t hi) { return lo + rnd() % (hi - lo + 1); }

// word with raw 13-bit fields: hi -> bits 29:17, lo -> bits 13:1
static uint32_t make_word(unsigned hi13, unsigned lo13, unsigned tag)
{
    return 0x80004000u | ((hi13 & 0x1FFFu) << 17) | ((lo13 & 0x1FFFu) << 1) | (tag & 1u);
}
static void put_word(uint8_t *p, uint32_t w)
{
    p[0] = (uint8_t)w; p[1] = (uint8_t)(w >> 8); p[2] = (uint8_t)(w >> 16); p[3] = (uint8_t)(w >> 24);
}

// the stock decode, copied from caribou_smi_rx_data_analyze()
static void stock_decode(uint32_t s, int hif, int16_t *i, int16_t *q)
{
    int16_t a, b;
    s >>= 1;
    a = s & 0x00001FFF; s >>= 13;
    s >>= 3;
    b = s & 0x00001FFF;
    if (!hif) { *q = a; *i = b; } else { *i = a; *q = b; }
    if (*i >= (int16_t)0x1000) *i -= (int16_t)0x2000;
    if (*q >= (int16_t)0x1000) *q -= (int16_t)0x2000;
}

//------------------------------------------------------------------ 1. decode
static void test_decode(void)
{
    printf("test_decode\n");
    unsigned vals[] = {0, 1, 2, 0x7FF, 0xFFF, 0x1000, 0x1001, 0x1FFE, 0x1FFF, 0x0AAA, 0x1555};
    int n = sizeof(vals) / sizeof(vals[0]);
    for (int a = 0; a < n; a++)
        for (int b = 0; b < n; b++)
            for (int tag = 0; tag < 2; tag++)
            {
                uint32_t w = make_word(vals[a], vals[b], tag);
                caribou_demux_sample_st s;
                int16_t ri, rq;
                caribou_demux_ch_en ch = caribou_demux_decode(w, &s);
                stock_decode(w, tag, &ri, &rq);
                CHECK(ch == (tag ? caribou_demux_ch_hif : caribou_demux_ch_s1g), "tag");
                CHECK(s.i == ri && s.q == rq, "w=%08X tag=%d got %d,%d want %d,%d", w, tag, s.i, s.q, ri, rq);
                CHECK(caribou_demux_word_framed(w), "framing");
            }
    // demux bit 0 removal: tag must not leak into Q
    caribou_demux_sample_st s;
    caribou_demux_decode(make_word(5, 7, 1), &s);
    CHECK(s.i == 7 && s.q == 5, "hif swap");
    caribou_demux_decode(make_word(5, 7, 0), &s);
    CHECK(s.i == 5 && s.q == 7, "s1g order");
}

//------------------------------------------------------------------ 2. split + alignment
static void test_split_align(void)
{
    printf("test_split_align\n");
    enum { NW = 20000 };
    static uint8_t buf[NW * 4 + 64];
    size_t len = 0;
    unsigned seq[2] = {0, 0};
    int slip_at = 7000, bad_at = 13000;
    caribou_demux_st d;
    caribou_demux_init(&d, NW);

    for (int k = 0; k < NW; k++)
    {
        unsigned tag = (unsigned)(rnd() & 1);
        // S1G: I = seq (bits 29:17); HiF: I = seq (bits 13:1)
        uint32_t w = tag ? make_word(0x123, seq[1] & 0xFFF, 1) : make_word(seq[0] & 0xFFF, 0x321, 0);
        seq[tag]++;
        if (k == slip_at) buf[len++] = 0x5A;            // one stray byte
        put_word(&buf[len], w);
        if (k == bad_at) buf[len + 3] ^= 0x40;          // break bit 30 of this word
        len += 4;
    }

    size_t pos = 0;
    while (pos < len)
    {
        size_t n = rnd_range(1, 300);
        if (n > len - pos) n = len - pos;
        caribou_demux_feed(&d, &buf[pos], n);
        pos += n;
    }

    caribou_demux_stats_st st;
    caribou_demux_get_stats(&d, &st);
    printf("  words %" PRIu64 " framing_errors %" PRIu64 " resyncs %" PRIu64 " skipped %" PRIu64 "\n",
           st.words_total, st.framing_errors, st.resyncs, st.bytes_skipped);
    CHECK(st.resyncs >= 2 && st.resyncs <= 4, "resyncs %" PRIu64, st.resyncs);
    CHECK(st.framing_errors <= 4, "framing errors %" PRIu64, st.framing_errors);

    // every delivered sample is in order; at most a few words lost around the
    // slip and the bad word (the resync window), none misattributed
    static caribou_demux_sample_st out[NW];
    for (int ch = 0; ch < 2; ch++)
    {
        size_t got = caribou_demux_read(&d, (caribou_demux_ch_en)ch, out, NW);
        int16_t prev = -1;
        int order_err = 0, foreign = 0;
        for (size_t k = 0; k < got; k++)
        {
            int16_t v = out[k].i, other = out[k].q;
            if (other != (ch ? 0x123 : 0x321)) foreign++;
            if (prev >= 0 && v != ((prev + 1) & 0xFFF) && v <= prev) order_err++;
            prev = v;
        }
        CHECK(foreign == 0, "ch %d: %d samples from the other channel", ch, foreign);
        CHECK(order_err == 0, "ch %d: order errors %d", ch, order_err);
        CHECK(got + 12 >= seq[ch], "ch %d: got %zu of %u", ch, got, seq[ch]);
    }
    caribou_demux_free(&d);
}

//------------------------------------------------------------------ 3/4. sweep simulation
/*
 * Pipeline model (byte offsets into one combined stream):
 *
 *   [head, vis)        kfifo: delivered by DMA callbacks, readable
 *   [vis, dma_done)    completed DMA periods whose callback has not run yet
 *   [dma_done, dma_pos) the partial DMA period being written
 *   [dma_pos, tail)    FPGA RX FIFO + SMI FIFO, up to (1024 + 64) words
 *
 * Periods are chunk-aligned (cyclic buffer of 4 periods). Each completed
 * period's callback runs after a random latency in [0, one period at the
 * nominal combined rate), in order, so up to two completed periods can wait
 * while the next one fills. The FIFO fill wanders and sits at its maximum a
 * quarter of the time. The mock driver reports the exact pending bytes
 * dma_pos - vis (what GET_RX_FIFO_LEN computes from the DMA residue), or, in
 * fallback mode, nothing (the core then assumes two chunks).
 */
typedef struct
{
    uint8_t *buf;
    uint64_t mask;
    uint64_t head, vis, dma_pos, tail;
    uint32_t chunk;
    uint32_t fifo_bytes_max;
    uint64_t fifo_target;

    // DMA period callbacks
    uint64_t periods_done, periods_called;
    uint64_t cb_due[64];                // ring, indexed by period number
    uint64_t period_us;                 // one period at the nominal rate
    uint64_t max_pending, max_stale;    // observed, bytes

    // producer
    double r09, r24;                    // words per second
    double acc09, acc24;
    uint64_t t_us;
    uint32_t s1g_seq;                   // 24-bit
    uint32_t hif_gen, hif_seq;
    int hif_on;

    // mock driver report / retune timing
    int exact;                          // report exact pending bytes
    int zero_gap_pct;                   // % of retunes that take no time
} sim_st;

#define SETTLE_REQ 200

static void sim_push(sim_st *s, uint32_t w)
{
    uint8_t b[4];
    put_word(b, w);
    for (int k = 0; k < 4; k++) s->buf[(s->tail++) & s->mask] = b[k];
}

static void sim_dma(sim_st *s)
{
    // FIFO fill: a new target now and then, a quarter of them at the maximum
    if ((rnd() & 255) == 0)
        s->fifo_target = (rnd() & 3) == 0 ? s->fifo_bytes_max : (rnd_range(0, s->fifo_bytes_max) & ~3ull);
    // the DMA drains the FIFO down to the target (it never runs ahead of the
    // producer, and the FIFO never exceeds its depth)
    if (s->tail - s->dma_pos > s->fifo_target) s->dma_pos = s->tail - s->fifo_target;
    if (s->tail - s->dma_pos > s->fifo_bytes_max) s->dma_pos = s->tail - s->fifo_bytes_max;

    // periods completing now get a callback time
    while ((s->periods_done + 1) * s->chunk <= s->dma_pos)
    {
        uint64_t due = s->t_us + rnd_range(0, s->period_us - 1);
        if (s->periods_done > s->periods_called)
        {
            uint64_t prev = s->cb_due[(s->periods_done - 1) & 63];
            if (due < prev) due = prev;     // callbacks run in order
        }
        s->cb_due[s->periods_done & 63] = due;
        s->periods_done++;
    }
    // callbacks that are due move their period into the kfifo
    while (s->periods_called < s->periods_done && s->cb_due[s->periods_called & 63] <= s->t_us)
    {
        s->periods_called++;
        s->vis = s->periods_called * s->chunk;
    }
    if (s->dma_pos - s->vis > s->max_pending) s->max_pending = s->dma_pos - s->vis;
    if (s->tail - s->vis > s->max_stale) s->max_stale = s->tail - s->vis;
}

static void sim_step_us(sim_st *s, uint64_t us)
{
    for (uint64_t k = 0; k < us; k++)
    {
        s->acc09 += s->r09 * 1e-6;
        s->acc24 += s->r24 * 1e-6;
        int first_hif = (int)(rnd() & 1);
        for (int pass = 0; pass < 2; pass++)
        {
            int hif = pass ^ first_hif;
            if (!hif)
            {
                while (s->acc09 >= 1.0)
                {
                    s->acc09 -= 1.0;
                    // decoded i = seq[11:0], q = seq[23:12]
                    sim_push(s, make_word(s->s1g_seq & 0xFFF, (s->s1g_seq >> 12) & 0xFFF, 0));
                    s->s1g_seq = (s->s1g_seq + 1) & 0xFFFFFF;
                }
            }
            else
            {
                while (s->acc24 >= 1.0)
                {
                    s->acc24 -= 1.0;
                    if (!s->hif_on) continue;       // TRXOFF: no RX24 words
                    // decoded i = gen, q = seq within the dwell (saturating)
                    unsigned sq = s->hif_seq < 0xFFF ? s->hif_seq : 0xFFF;
                    sim_push(s, make_word(sq, s->hif_gen & 0xFFF, 1));
                    s->hif_seq++;
                }
            }
        }
        s->t_us++;
        sim_dma(s);
    }
}

static int mock_set_state(void *ctx, caribou_demux_ch_en ch, caribou_dual_trx_state_en st)
{
    sim_st *s = (sim_st *)ctx;
    if (ch == caribou_demux_ch_hif) s->hif_on = (st == caribou_dual_trx_rx);
    return 0;
}

static int mock_tune(void *ctx, caribou_demux_ch_en ch, double *f)
{
    sim_st *s = (sim_st *)ctx;
    (void)f;
    if (ch != caribou_demux_ch_hif) return 0;
    // the retune takes 0.2..3 ms of real time (S1G keeps streaming), or, for
    // a share of the retunes, no time at all: then the last pre-retune HiF
    // word is the newest word in the pipeline and the bound has no slack
    if ((int)rnd_range(0, 99) >= s->zero_gap_pct) sim_step_us(s, rnd_range(200, 3000));
    s->hif_gen++;
    s->hif_seq = 0;
    return 0;
}

static int mock_query(void *ctx, caribou_dual_fifo_info_st *fi)
{
    sim_st *s = (sim_st *)ctx;
    fi->kfifo_len = (uint32_t)(s->vis - s->head);
    fi->kfifo_size = 6 * 512 * 1024;
    fi->dma_chunk = s->chunk;
    fi->dma_pending = (uint32_t)(s->dma_pos - s->vis);
    fi->dma_pending_valid = s->exact != 0;
    return 0;
}

typedef struct
{
    uint64_t s1g_got, s1g_gaps, hif_got, hif_leaks, hif_unsettled, retunes, framing;
    uint64_t window_sum, window_max;
    uint64_t max_pending, max_stale, period_us;
    double hif_yield;
} sweep_result_st;

typedef struct
{
    int exact;              // driver reports exact pending bytes
    int zero_gap_pct;       // % of retunes that take no time
    int smi_fifo_words;     // < 0: library default
    double seconds;
    int dwell_ms;
} sweep_opts_st;

static void drain_and_check(caribou_dual_core_st *c, sim_st *s, uint32_t *s1g_expect, int *s1g_started,
                            sweep_result_st *r)
{
    static caribou_demux_sample_st out[1 << 16];
    size_t n;
    while ((n = caribou_dual_core_read(c, caribou_demux_ch_s1g, out, 1 << 16, 0)) > 0)
    {
        for (size_t k = 0; k < n; k++)
        {
            uint32_t seq = ((uint32_t)(out[k].q & 0xFFF) << 12) | (uint32_t)(out[k].i & 0xFFF);
            if (*s1g_started && seq != *s1g_expect) r->s1g_gaps++;
            *s1g_started = 1;
            *s1g_expect = (seq + 1) & 0xFFFFFF;
        }
        r->s1g_got += n;
    }
    while ((n = caribou_dual_core_read(c, caribou_demux_ch_hif, out, 1 << 16, 0)) > 0)
    {
        for (size_t k = 0; k < n; k++)
        {
            if ((uint32_t)(out[k].i & 0xFFF) != (s->hif_gen & 0xFFF)) r->hif_leaks++;
            else if ((out[k].q & 0xFFF) < SETTLE_REQ) r->hif_unsettled++;
        }
        r->hif_got += n;
    }
}

static sweep_result_st run_sweep(double r09, double r24, uint64_t seed, const sweep_opts_st *o)
{
    double seconds = o->seconds;
    int dwell_ms = o->dwell_ms;
    sim_st s;
    caribou_dual_core_st c;
    sweep_result_st r;
    uint32_t s1g_expect = 0;
    int s1g_started = 0;
    static uint8_t rbuf[64 * 1024];

    memset(&s, 0, sizeof(s));
    memset(&r, 0, sizeof(r));
    rng_state = seed * 0x9E3779B97F4A7C15ull + 1;
    s.mask = (1ull << 24) - 1;
    s.buf = (uint8_t *)malloc(s.mask + 1);
    s.chunk = 128 * 1024;
    s.fifo_bytes_max = (CARIBOU_DUAL_FPGA_FIFO_WORDS + CARIBOU_DUAL_SMI_FIFO_WORDS) * 4;
    s.fifo_target = s.fifo_bytes_max;
    s.period_us = (uint64_t)(s.chunk / (4.0 * (r09 + r24)) * 1e6);
    s.r09 = r09; s.r24 = r24;
    s.hif_on = 1;
    s.hif_seq = SETTLE_REQ;             // the stream start counts as settled
    s.exact = o->exact;
    s.zero_gap_pct = o->zero_gap_pct;

    caribou_dual_hw_ops_st ops = { .ctx = &s, .set_state = mock_set_state, .tune = mock_tune, .query_fifo = mock_query };
    caribou_dual_core_init(&c, 1 << 20, &ops);
    if (o->smi_fifo_words >= 0) c.smi_fifo_words = (uint32_t)o->smi_fifo_words;

    uint64_t end_us = (uint64_t)(seconds * 1e6);
    uint64_t next_retune = (uint64_t)dwell_ms * 1000;
    uint64_t hif_total_dwell_words = 0;
    while (s.t_us < end_us)
    {
        // reader: wakes every 0..2 ms and reads the kfifo in random pieces
        sim_step_us(&s, rnd_range(1, 2000));
        while (s.vis > s.head)
        {
            size_t want = (size_t)rnd_range(1, 32 * 1024);
            caribou_dual_core_reader_begin(&c, want);
            size_t n = (size_t)(s.vis - s.head) < want ? (size_t)(s.vis - s.head) : want;
            for (size_t k = 0; k < n; k++) rbuf[k] = s.buf[(s.head + k) & s.mask];
            s.head += n;

            // half of the retunes land while a read is in flight
            if (s.t_us >= next_retune && (rnd() & 1))
            {
                caribou_dual_retune_info_st info;
                double f = 2.4e9;
                caribou_dual_core_retune(&c, caribou_demux_ch_hif, &f, SETTLE_REQ, &info);
                r.retunes++;
                r.window_sum += info.window_words;
                if (info.window_words > r.window_max) r.window_max = info.window_words;
                next_retune += (uint64_t)dwell_ms * 1000;
            }
            caribou_dual_core_reader_end(&c, rbuf, (ssize_t)n);
            drain_and_check(&c, &s, &s1g_expect, &s1g_started, &r);
        }
        if (s.t_us >= next_retune)
        {
            caribou_dual_retune_info_st info;
            double f = 2.4e9;
            caribou_dual_core_retune(&c, caribou_demux_ch_hif, &f, SETTLE_REQ, &info);
            r.retunes++;
            r.window_sum += info.window_words;
            if (info.window_words > r.window_max) r.window_max = info.window_words;
            next_retune += (uint64_t)dwell_ms * 1000;
            drain_and_check(&c, &s, &s1g_expect, &s1g_started, &r);
        }
    }
    hif_total_dwell_words = (uint64_t)(r24 * seconds);
    r.hif_yield = hif_total_dwell_words ? (double)r.hif_got / (double)hif_total_dwell_words : 0;

    caribou_demux_stats_st st;
    caribou_dual_core_get_stats(&c, &st);
    r.framing = st.framing_errors;
    r.max_pending = s.max_pending;
    r.max_stale = s.max_stale;
    r.period_us = s.period_us;
    // every S1G word produced and fully transferred must have arrived
    // (the tail still in the hidden part of the pipeline is not counted)
    uint64_t s1g_in_flight_max = (s.tail - s.head) / 4 + 16;
    if (r.s1g_got + s1g_in_flight_max < (uint64_t)s.s1g_seq && s.s1g_seq < 0xFFFFFF)
        r.s1g_gaps++;
    caribou_dual_core_free(&c);
    free(s.buf);
    return r;
}

static void print_sweep(const char *name, uint64_t seed, const sweep_result_st *r, double rate)
{
    printf("  %-26s seed %" PRIu64 ": retunes %" PRIu64 ", S1G %" PRIu64 " gaps %" PRIu64
           ", HiF %" PRIu64 " (yield %.1f%%) leaks %" PRIu64 " unsettled %" PRIu64
           ", window mean %.0f / max %" PRIu64 " words (%.1f / %.1f ms), max DMA pending %.2f chunks\n",
           name, seed, r->retunes, r->s1g_got, r->s1g_gaps, r->hif_got, 100 * r->hif_yield,
           r->hif_leaks, r->hif_unsettled,
           r->retunes ? (double)r->window_sum / r->retunes : 0, r->window_max,
           r->retunes ? 1e3 * (double)r->window_sum / r->retunes / rate : 0, 1e3 * (double)r->window_max / rate,
           (double)r->max_pending / (128 * 1024));
}

static void test_sweep(void)
{
    printf("test_sweep (HiF retune every 20 ms for 10 s, S1G streaming; callback latency up to one period;\n"
           "            25%% of retunes take no time; exact DMA pending, then the 2-chunk fallback)\n");
    struct { double r09, r24; const char *name; } cfgs[] = {
        {2e6, 2e6, "2+2 Msps"},
        {1e6, 1e6, "1+1 Msps"},
        {4e6 / 3, 2e6 / 3, "1.33+0.67 Msps"},
        {2e6, 500e3, "2+0.5 Msps"},
        {4e6, 4e6, "4+4 Msps (bus permitting)"},
    };
    for (int exact = 1; exact >= 0; exact--)
    {
        printf(" %s\n", exact ? "exact DMA pending (driver report)" : "fallback: 2 chunks (no driver report)");
        for (unsigned k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]); k++)
        {
            for (uint64_t seed = 1; seed <= (exact ? 3u : 2u); seed++)
            {
                sweep_opts_st o = { .exact = exact, .zero_gap_pct = 25, .smi_fifo_words = -1, .seconds = 10.0, .dwell_ms = 20 };
                sweep_result_st r = run_sweep(cfgs[k].r09, cfgs[k].r24, seed * 7 + k + 100 * (1 - exact), &o);
                print_sweep(cfgs[k].name, seed, &r, cfgs[k].r09 + cfgs[k].r24);
                CHECK(r.retunes >= 490, "retunes %" PRIu64, r.retunes);
                CHECK(r.s1g_gaps == 0, "S1G gaps %" PRIu64, r.s1g_gaps);
                CHECK(r.s1g_got > (uint64_t)(cfgs[k].r09 * 9.9), "S1G got %" PRIu64, r.s1g_got);
                CHECK(r.hif_leaks == 0, "HiF pre-retune leaks %" PRIu64, r.hif_leaks);
                CHECK(r.hif_unsettled == 0, "HiF unsettled %" PRIu64, r.hif_unsettled);
                CHECK(r.framing == 0, "framing %" PRIu64, r.framing);
                // the model must actually exercise two completed periods waiting
                CHECK(r.max_pending > 2ull * 128 * 1024 - 64 * 1024, "max DMA pending %" PRIu64 " never near 2 chunks", r.max_pending);
            }
        }
    }
    // a slower sweep shows the HiF yield once the dwell is longer than the window
    for (int exact = 1; exact >= 0; exact--)
    {
        sweep_opts_st o = { .exact = exact, .zero_gap_pct = 25, .smi_fifo_words = -1, .seconds = 10.0, .dwell_ms = 100 };
        sweep_result_st r = run_sweep(2e6, 2e6, 99, &o);
        printf("  2+2 Msps, 100 ms dwell, %s: HiF yield %.1f%%, leaks %" PRIu64 ", unsettled %" PRIu64 ", S1G gaps %" PRIu64 "\n",
               exact ? "exact" : "fallback", 100 * r.hif_yield, r.hif_leaks, r.hif_unsettled, r.s1g_gaps);
        CHECK(r.hif_leaks == 0 && r.s1g_gaps == 0 && r.hif_unsettled == 0, "100 ms dwell");
        CHECK(r.hif_yield > 0.5, "100 ms dwell yield %.2f", r.hif_yield);
    }
}

static void test_negative_control(void)
{
    // Every retune takes no time and the FIFO sits at its maximum a quarter of
    // the time, so the exact bound has zero slack. Understating it by 8 words
    // (SMI FIFO 56 instead of 64) must show up as leaked or unsettled HiF
    // words; the same run with the correct bound must be clean.
    printf("test_negative_control (bound understated by 8 words must leak; exact bound, zero-time retunes)\n");
    sweep_opts_st bad = { .exact = 1, .zero_gap_pct = 100, .smi_fifo_words = CARIBOU_DUAL_SMI_FIFO_WORDS - 8, .seconds = 4.0, .dwell_ms = 20 };
    sweep_result_st r = run_sweep(2e6, 2e6, 5, &bad);
    printf("  understated: leaks %" PRIu64 " unsettled %" PRIu64 " S1G gaps %" PRIu64 " (%" PRIu64 " retunes)\n",
           r.hif_leaks, r.hif_unsettled, r.s1g_gaps, r.retunes);
    CHECK(r.hif_leaks + r.hif_unsettled > 0, "the simulation did not detect a bound 8 words short");
    CHECK(r.s1g_gaps == 0, "S1G gaps %" PRIu64, r.s1g_gaps);

    sweep_opts_st good = bad;
    good.smi_fifo_words = -1;
    r = run_sweep(2e6, 2e6, 5, &good);
    printf("  correct:     leaks %" PRIu64 " unsettled %" PRIu64 " S1G gaps %" PRIu64 " (%" PRIu64 " retunes)\n",
           r.hif_leaks, r.hif_unsettled, r.s1g_gaps, r.retunes);
    CHECK(r.hif_leaks == 0 && r.hif_unsettled == 0, "the exact bound leaked with zero-time retunes");

    // fallback (2 chunks) with the same zero-slack retunes
    good.exact = 0;
    r = run_sweep(2e6, 2e6, 6, &good);
    printf("  fallback:    leaks %" PRIu64 " unsettled %" PRIu64 " (max DMA pending %.2f chunks)\n",
           r.hif_leaks, r.hif_unsettled, (double)r.max_pending / (128 * 1024));
    CHECK(r.hif_leaks == 0 && r.hif_unsettled == 0, "the 2-chunk fallback leaked");
}

//------------------------------------------------------------------ 5. SPI log
typedef struct { uint16_t addr; uint8_t val; char rw; } spi_log_entry;
static spi_log_entry spi_log[4096];
static int spi_log_n = 0;

int at86rf215_write_byte(at86rf215_st *dev, uint16_t addr, uint8_t val)
{
    (void)dev;
    if (spi_log_n < 4096) spi_log[spi_log_n++] = (spi_log_entry){ addr, val, 'W' };
    return 0;
}
int at86rf215_read_byte(at86rf215_st *dev, uint16_t addr)
{
    (void)dev;
    if (spi_log_n < 4096) spi_log[spi_log_n++] = (spi_log_entry){ addr, 0, 'R' };
    // RFn_STATE reads report TRXOFF so the errata retry loop ends
    return 0x2;
}
int at86rf215_write_buffer(at86rf215_st *dev, uint16_t addr, uint8_t *buffer, uint8_t size)
{
    (void)dev; (void)buffer;
    for (int k = 0; k < size; k++) at86rf215_write_byte(dev, (uint16_t)(addr + k), buffer[k]);
    return 0;
}
int at86rf215_read_buffer(at86rf215_st *dev, uint16_t addr, uint8_t *buffer, uint8_t size)
{
    for (int k = 0; k < size; k++) buffer[k] = (uint8_t)at86rf215_read_byte(dev, (uint16_t)(addr + k));
    return 0;
}
void io_utils_usleep(int usec) { (void)usec; }

typedef struct { at86rf215_st *modem; int tune_calls[2]; } spi_ctx_st;
static int spi_set_state(void *ctx, caribou_demux_ch_en ch, caribou_dual_trx_state_en st)
{
    return cariboulite_dual_modem_set_state(((spi_ctx_st *)ctx)->modem, ch, st);
}
static int spi_tune(void *ctx, caribou_demux_ch_en ch, double *f) { (void)f; ((spi_ctx_st *)ctx)->tune_calls[ch]++; return 0; }
static int spi_query(void *ctx, caribou_dual_fifo_info_st *fi) { (void)ctx; fi->kfifo_len = 0; fi->kfifo_size = 1; fi->dma_chunk = 4; return 0; }

static void test_spi_log(void)
{
    printf("test_spi_log (HiF retune touches RF24 only)\n");
    at86rf215_st modem;
    memset(&modem, 0, sizeof(modem));
    spi_ctx_st sc = { .modem = &modem };
    caribou_dual_hw_ops_st ops = { .ctx = &sc, .set_state = spi_set_state, .tune = spi_tune, .query_fifo = spi_query };
    caribou_dual_core_st c;
    caribou_dual_core_init(&c, 1024, &ops);

    for (int k = 0; k < 3; k++)
    {
        double f = 2.45e9;
        caribou_dual_core_retune(&c, caribou_demux_ch_hif, &f, 0, NULL);
    }
    int rf24_cmd_trxoff = 0, rf24_cmd_rx = 0, rf09 = 0, common = 0, other = 0;
    for (int k = 0; k < spi_log_n; k++)
    {
        uint16_t a = spi_log[k].addr;
        if (a >= 0x0100 && a <= 0x01FF) { rf09++; printf("  RF09 access %c 0x%04X\n", spi_log[k].rw, a); }
        else if (a < 0x0100) { common++; printf("  common access %c 0x%04X\n", spi_log[k].rw, a); }
        else if (a >= 0x0200 && a <= 0x02FF)
        {
            if (spi_log[k].rw == 'W' && a == 0x0203 && spi_log[k].val == 0x2) rf24_cmd_trxoff++;
            if (spi_log[k].rw == 'W' && a == 0x0203 && spi_log[k].val == 0x5) rf24_cmd_rx++;
        }
        else other++;
    }
    printf("  %d SPI accesses: RF24_CMD TRXOFF %d, RX %d; RF09 %d, common %d, other %d; tune S1G %d HiF %d\n",
           spi_log_n, rf24_cmd_trxoff, rf24_cmd_rx, rf09, common, other, sc.tune_calls[0], sc.tune_calls[1]);
    CHECK(rf24_cmd_trxoff == 3 && rf24_cmd_rx == 3, "RF24_CMD writes");
    CHECK(rf09 == 0 && common == 0 && other == 0, "accesses outside RF24");
    CHECK(sc.tune_calls[0] == 0 && sc.tune_calls[1] == 3, "tune calls");

    // and the S1G mapping goes to RF09_CMD (0x0103)
    spi_log_n = 0;
    cariboulite_dual_modem_set_state(&modem, caribou_demux_ch_s1g, caribou_dual_trx_off);
    int ok = 0;
    for (int k = 0; k < spi_log_n; k++) if (spi_log[k].rw == 'W' && spi_log[k].addr == 0x0103) ok++;
    CHECK(ok >= 1, "S1G maps to RF09_CMD");
    caribou_dual_core_free(&c);
}

//------------------------------------------------------------------ 6. bound
static int bound_q_valid;
static int bound_query(void *ctx, caribou_dual_fifo_info_st *fi)
{
    (void)ctx;
    fi->kfifo_len = 4000; fi->kfifo_size = 6 * 512 * 1024; fi->dma_chunk = 65536;
    fi->dma_pending = 200000; fi->dma_pending_valid = bound_q_valid != 0;
    return 0;
}
static void test_bound(void)
{
    printf("test_bound\n");
    caribou_dual_stale_inputs_st in = { .kfifo_bytes = 1001, .reader_inflight_bytes = 64, .dma_pending_bytes = 131072,
                                        .demux_residue_bytes = 3, .fpga_fifo_words = 1024, .smi_fifo_words = 64,
                                        .margin_words = 10 };
    // ceil((1001+64+131072+3)/4) = ceil(132140/4) = 33035
    CHECK(caribou_dual_stale_bound_words(&in) == 33035 + 1024 + 64 + 10, "bound %" PRIu64, caribou_dual_stale_bound_words(&in));

    // query failure: assume a full kfifo
    caribou_dual_core_st c;
    caribou_dual_hw_ops_st ops = { 0 };
    caribou_dual_core_init(&c, 16, &ops);
    caribou_dual_retune_info_st info;
    double f = 1;
    caribou_dual_core_retune(&c, caribou_demux_ch_hif, &f, 5, &info);
    CHECK(!info.fifo_query_ok && info.inputs.kfifo_bytes == 6ull * 512 * 1024, "fallback kfifo %" PRIu64, info.inputs.kfifo_bytes);
    CHECK(info.settle_words == 5, "settle");
    CHECK(info.inputs.dma_pending_bytes == 2ull * CARIBOU_DUAL_DEFAULT_CHUNK, "query failure: DMA term %" PRIu64, info.inputs.dma_pending_bytes);
    caribou_dual_core_free(&c);

    // driver reports exact pending bytes / does not (2-chunk fallback)
    for (int valid = 1; valid >= 0; valid--)
    {
        bound_q_valid = valid;
        caribou_dual_hw_ops_st qops = { .query_fifo = bound_query };
        caribou_dual_core_init(&c, 16, &qops);
        caribou_dual_core_retune(&c, caribou_demux_ch_hif, &f, 0, &info);
        uint64_t want_dma = valid ? 200000 : 2ull * 65536;
        CHECK(info.fifo_query_ok && info.dma_exact == (valid != 0) && info.inputs.dma_pending_bytes == want_dma,
              "valid %d: exact %d DMA term %" PRIu64, valid, info.dma_exact, info.inputs.dma_pending_bytes);
        CHECK(info.window_words == (4000 + want_dma) / 4 + 1024 + 64, "valid %d: window %" PRIu64, valid, info.window_words);
        caribou_dual_core_free(&c);
    }
}

int main(void)
{
    test_decode();
    test_split_align();
    test_bound();
    test_spi_log();
    test_negative_control();
    test_sweep();
    printf("%s (%d failures)\n", g_fail ? "RESULT: FAIL" : "RESULT: PASS", g_fail);
    return g_fail ? 1 : 0;
}
