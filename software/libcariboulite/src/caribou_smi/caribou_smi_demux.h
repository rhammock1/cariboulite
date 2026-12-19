#ifndef __CARIBOU_SMI_DEMUX_H__
#define __CARIBOU_SMI_DEMUX_H__

/*
 * Demultiplexer for the dual-RX gateware stream (firmware/docs/dual-rx.md).
 *
 * The dual gateware interleaves the RX09 (S1G) and RX24 (HiF) word streams in
 * one SMI byte stream. Each 32-bit word keeps the stock framing:
 *
 *   [31:30] '10'  [29:17] I  [16] '0'  [15:14] '01'  [13:1] Q  [0] tag
 *
 * and bit 0 (always 0 from the modem on RX) is the source tag:
 * 0 = RX09 (S1G), 1 = RX24 (HiF).
 *
 * The demux is pure C with no hardware access, so it builds and is tested on
 * any host. It is not thread safe: the owner serialises feed/read/arm calls.
 *
 *  - feed() takes any byte count; partial words are carried to the next call.
 *  - Word alignment uses the stock framing mask over four consecutive words.
 *    A word that fails the mask is counted, dropped, and alignment is searched
 *    again from the next byte. A framing error cannot be attributed to a
 *    channel, and a flipped tag bit cannot be detected at all (every value of
 *    bit 0 is a valid tag).
 *  - Each channel has its own ring of decoded samples. When a ring is full the
 *    oldest sample is overwritten and counted as a ring overflow.
 *  - arm_drop(ch, window, settle) drops every word of channel ch found among
 *    the next 'window' words of the combined stream (both channels, framing
 *    errors included), then drops 'settle' more words of channel ch. Bytes
 *    skipped while searching for alignment do not count towards the window,
 *    which only makes the window longer (safer).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CARIBOU_DEMUX_WORD_BYTES        4
#define CARIBOU_DEMUX_SYNC_WORDS        4
#define CARIBOU_DEMUX_FRAME_MASK        0xC001C000u
#define CARIBOU_DEMUX_FRAME_VALUE       0x80004000u

typedef enum
{
    caribou_demux_ch_s1g = 0,       // RX09, tag 0
    caribou_demux_ch_hif = 1,       // RX24, tag 1
    caribou_demux_ch_num = 2,
} caribou_demux_ch_en;

// same layout as caribou_smi_sample_complex_int16 / cariboulite_sample_complex_int16
typedef struct
{
    int16_t i;
    int16_t q;
} caribou_demux_sample_st;

typedef struct
{
    uint64_t words;                 // words decoded for this channel (incl. dropped)
    uint64_t delivered;             // samples written to the ring
    uint64_t dropped_retune;        // words dropped by arm_drop() (window + settle)
    uint64_t ring_overflow;         // oldest samples overwritten because the ring was full
    uint64_t last_drop;             // words dropped since the last arm_drop()
    uint32_t drop_seq;              // number of arm_drop() calls
    bool drop_active;               // window or settle still running
} caribou_demux_ch_stats_st;

typedef struct
{
    uint64_t words_total;           // aligned words consumed (both channels + framing errors)
    uint64_t framing_errors;        // words that failed the framing mask
    uint64_t resyncs;               // times alignment was (re)acquired
    uint64_t bytes_skipped;         // bytes discarded while searching for alignment
    caribou_demux_ch_stats_st ch[caribou_demux_ch_num];
} caribou_demux_stats_st;

typedef struct
{
    caribou_demux_sample_st *buf;
    size_t cap;
    size_t head;                    // index of the oldest sample
    size_t count;
} caribou_demux_ring_st;

typedef struct
{
    uint64_t window;                // combined words left in the drop window
    uint64_t settle;                // channel words left to drop after the window
} caribou_demux_drop_st;

typedef struct
{
    uint8_t carry[CARIBOU_DEMUX_WORD_BYTES * CARIBOU_DEMUX_SYNC_WORDS];
    size_t carry_len;
    bool synced;
    caribou_demux_ring_st ring[caribou_demux_ch_num];
    caribou_demux_drop_st drop[caribou_demux_ch_num];
    caribou_demux_stats_st st;
} caribou_demux_st;

int caribou_demux_init(caribou_demux_st *d, size_t ring_samples_per_channel);
void caribou_demux_free(caribou_demux_st *d);

// forget alignment, carried bytes, ring contents and pending drops (stats kept)
void caribou_demux_reset(caribou_demux_st *d);

// returns the number of words consumed from (carry + data)
size_t caribou_demux_feed(caribou_demux_st *d, const uint8_t *data, size_t len);

size_t caribou_demux_available(const caribou_demux_st *d, caribou_demux_ch_en ch);
size_t caribou_demux_read(caribou_demux_st *d, caribou_demux_ch_en ch,
                          caribou_demux_sample_st *out, size_t max_samples);
void caribou_demux_clear_channel(caribou_demux_st *d, caribou_demux_ch_en ch);

void caribou_demux_arm_drop(caribou_demux_st *d, caribou_demux_ch_en ch,
                            uint64_t window_words, uint64_t settle_words);

// bytes held inside the demux that are not yet decoded (< 16)
size_t caribou_demux_residue_bytes(const caribou_demux_st *d);

void caribou_demux_get_stats(const caribou_demux_st *d, caribou_demux_stats_st *st);

// helpers shared with the tests
static inline bool caribou_demux_word_framed(uint32_t w)
{
    return (w & CARIBOU_DEMUX_FRAME_MASK) == CARIBOU_DEMUX_FRAME_VALUE;
}

// Decode one word the same way the stock single-channel path does:
// S1G: I = bits 29:17, Q = bits 13:1; HiF: I = bits 13:1, Q = bits 29:17
// (caribou_smi_rx_data_analyze). 13-bit two's complement.
static inline caribou_demux_ch_en caribou_demux_decode(uint32_t w, caribou_demux_sample_st *s)
{
    int16_t lo = (int16_t)((w >> 1) & 0x1FFF);
    int16_t hi = (int16_t)((w >> 17) & 0x1FFF);
    if (lo >= 0x1000) lo -= 0x2000;
    if (hi >= 0x1000) hi -= 0x2000;
    if (w & 1u)
    {
        s->i = lo; s->q = hi;
        return caribou_demux_ch_hif;
    }
    s->i = hi; s->q = lo;
    return caribou_demux_ch_s1g;
}

#ifdef __cplusplus
}
#endif

#endif // __CARIBOU_SMI_DEMUX_H__
