#include <stdlib.h>
#include <string.h>
#include "caribou_smi_demux.h"

// little-endian load, same as the stock path's *(uint32_t*) on the Pi
static inline uint32_t load_word(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

//=========================================================================
int caribou_demux_init(caribou_demux_st *d, size_t ring_samples_per_channel)
{
    memset(d, 0, sizeof(*d));
    if (ring_samples_per_channel == 0) return -1;
    for (int ch = 0; ch < caribou_demux_ch_num; ch++)
    {
        d->ring[ch].buf = (caribou_demux_sample_st*)calloc(ring_samples_per_channel, sizeof(caribou_demux_sample_st));
        if (d->ring[ch].buf == NULL)
        {
            caribou_demux_free(d);
            return -1;
        }
        d->ring[ch].cap = ring_samples_per_channel;
    }
    return 0;
}

//=========================================================================
void caribou_demux_free(caribou_demux_st *d)
{
    for (int ch = 0; ch < caribou_demux_ch_num; ch++)
    {
        free(d->ring[ch].buf);
        d->ring[ch].buf = NULL;
        d->ring[ch].cap = 0;
    }
}

//=========================================================================
void caribou_demux_reset(caribou_demux_st *d)
{
    d->carry_len = 0;
    d->synced = false;
    for (int ch = 0; ch < caribou_demux_ch_num; ch++)
    {
        caribou_demux_clear_channel(d, (caribou_demux_ch_en)ch);
        d->drop[ch].window = 0;
        d->drop[ch].settle = 0;
        d->st.ch[ch].drop_active = false;
    }
}

//=========================================================================
static void ring_push(caribou_demux_st *d, caribou_demux_ch_en ch, const caribou_demux_sample_st *s)
{
    caribou_demux_ring_st *r = &d->ring[ch];
    if (r->count == r->cap)
    {
        // overwrite the oldest
        r->head = (r->head + 1) % r->cap;
        r->count--;
        d->st.ch[ch].ring_overflow++;
    }
    r->buf[(r->head + r->count) % r->cap] = *s;
    r->count++;
    d->st.ch[ch].delivered++;
}

//=========================================================================
// one aligned word (framed or not)
static void process_word(caribou_demux_st *d, uint32_t w)
{
    caribou_demux_sample_st s;
    caribou_demux_ch_en ch;
    bool framed = caribou_demux_word_framed(w);

    d->st.words_total++;

    // every aligned word, framed or not, advances every drop window
    bool drop_now[caribou_demux_ch_num] = {false, false};
    for (int c = 0; c < caribou_demux_ch_num; c++)
    {
        if (d->drop[c].window)
        {
            d->drop[c].window--;
            drop_now[c] = true;
        }
    }

    if (!framed)
    {
        d->st.framing_errors++;
        return;
    }

    ch = caribou_demux_decode(w, &s);
    d->st.ch[ch].words++;

    if (!drop_now[ch] && d->drop[ch].settle)
    {
        d->drop[ch].settle--;
        drop_now[ch] = true;
    }

    if (drop_now[ch])
    {
        d->st.ch[ch].dropped_retune++;
        d->st.ch[ch].last_drop++;
    }
    else
    {
        ring_push(d, ch, &s);
    }

    for (int c = 0; c < caribou_demux_ch_num; c++)
    {
        d->st.ch[c].drop_active = d->drop[c].window || d->drop[c].settle;
    }
}

//=========================================================================
// search mode: carry holds a sliding window of up to 16 bytes
static bool try_sync(caribou_demux_st *d)
{
    for (int k = 0; k < CARIBOU_DEMUX_SYNC_WORDS; k++)
    {
        if (!caribou_demux_word_framed(load_word(&d->carry[k * CARIBOU_DEMUX_WORD_BYTES])))
            return false;
    }
    return true;
}

//=========================================================================
size_t caribou_demux_feed(caribou_demux_st *d, const uint8_t *data, size_t len)
{
    size_t i = 0;
    size_t words = 0;

    while (i < len)
    {
        if (!d->synced)
        {
            d->carry[d->carry_len++] = data[i++];
            if (d->carry_len == sizeof(d->carry))
            {
                if (try_sync(d))
                {
                    d->synced = true;
                    d->st.resyncs++;
                    d->carry_len = 0;
                    for (int k = 0; k < CARIBOU_DEMUX_SYNC_WORDS; k++)
                    {
                        process_word(d, load_word(&d->carry[k * CARIBOU_DEMUX_WORD_BYTES]));
                        words++;
                    }
                }
                else
                {
                    memmove(d->carry, d->carry + 1, sizeof(d->carry) - 1);
                    d->carry_len--;
                    d->st.bytes_skipped++;
                }
            }
            continue;
        }

        uint32_t w;
        if (d->carry_len)
        {
            while (d->carry_len < CARIBOU_DEMUX_WORD_BYTES && i < len)
                d->carry[d->carry_len++] = data[i++];
            if (d->carry_len < CARIBOU_DEMUX_WORD_BYTES)
                break;
            w = load_word(d->carry);
            d->carry_len = 0;
        }
        else if (len - i >= CARIBOU_DEMUX_WORD_BYTES)
        {
            w = load_word(&data[i]);
            i += CARIBOU_DEMUX_WORD_BYTES;
        }
        else
        {
            while (i < len) d->carry[d->carry_len++] = data[i++];
            break;
        }

        process_word(d, w);
        words++;

        if (!caribou_demux_word_framed(w))
        {
            // re-search from the byte after the first byte of the bad word:
            // a slip of 1..3 bytes is found again within the next words
            d->synced = false;
            d->carry[0] = (uint8_t)(w >> 8);
            d->carry[1] = (uint8_t)(w >> 16);
            d->carry[2] = (uint8_t)(w >> 24);
            d->carry_len = 3;
        }
    }
    return words;
}

//=========================================================================
size_t caribou_demux_available(const caribou_demux_st *d, caribou_demux_ch_en ch)
{
    return d->ring[ch].count;
}

//=========================================================================
size_t caribou_demux_read(caribou_demux_st *d, caribou_demux_ch_en ch,
                          caribou_demux_sample_st *out, size_t max_samples)
{
    caribou_demux_ring_st *r = &d->ring[ch];
    size_t n = r->count < max_samples ? r->count : max_samples;
    size_t first = r->cap - r->head;
    if (first > n) first = n;
    if (out)
    {
        memcpy(out, &r->buf[r->head], first * sizeof(*out));
        memcpy(out + first, &r->buf[0], (n - first) * sizeof(*out));
    }
    r->head = (r->head + n) % r->cap;
    r->count -= n;
    return n;
}

//=========================================================================
void caribou_demux_clear_channel(caribou_demux_st *d, caribou_demux_ch_en ch)
{
    d->ring[ch].head = 0;
    d->ring[ch].count = 0;
}

//=========================================================================
void caribou_demux_arm_drop(caribou_demux_st *d, caribou_demux_ch_en ch,
                            uint64_t window_words, uint64_t settle_words)
{
    d->drop[ch].window = window_words;
    d->drop[ch].settle = settle_words;
    d->st.ch[ch].last_drop = 0;
    d->st.ch[ch].drop_seq++;
    d->st.ch[ch].drop_active = window_words || settle_words;
}

//=========================================================================
size_t caribou_demux_residue_bytes(const caribou_demux_st *d)
{
    return d->carry_len;
}

//=========================================================================
void caribou_demux_get_stats(const caribou_demux_st *d, caribou_demux_stats_st *st)
{
    *st = d->st;
}
