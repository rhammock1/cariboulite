#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/types.h>
#include "caribou_dual_core.h"

//=========================================================================
int caribou_dual_core_init(caribou_dual_core_st *c, size_t ring_samples_per_channel,
                           const caribou_dual_hw_ops_st *ops)
{
    memset(c, 0, sizeof(*c));
    if (caribou_demux_init(&c->demux, ring_samples_per_channel) != 0) return -1;
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->data_cond, NULL);
    if (ops) c->ops = *ops;
    c->fpga_fifo_words = CARIBOU_DUAL_FPGA_FIFO_WORDS;
    c->smi_fifo_words = CARIBOU_DUAL_SMI_FIFO_WORDS;
    c->margin_words = 0;
    c->default_dma_chunk = CARIBOU_DUAL_DEFAULT_CHUNK;
    return 0;
}

//=========================================================================
void caribou_dual_core_free(caribou_dual_core_st *c)
{
    caribou_demux_free(&c->demux);
    pthread_cond_destroy(&c->data_cond);
    pthread_mutex_destroy(&c->lock);
}

//=========================================================================
void caribou_dual_core_reset(caribou_dual_core_st *c)
{
    pthread_mutex_lock(&c->lock);
    caribou_demux_reset(&c->demux);
    __atomic_store_n(&c->reading_req, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&c->lock);
}

//=========================================================================
uint64_t caribou_dual_stale_bound_words(const caribou_dual_stale_inputs_st *in)
{
    uint64_t bytes = in->kfifo_bytes + in->reader_inflight_bytes +
                     in->dma_pending_bytes + in->demux_residue_bytes;
    return (bytes + CARIBOU_DEMUX_WORD_BYTES - 1) / CARIBOU_DEMUX_WORD_BYTES +
           in->fpga_fifo_words + in->smi_fifo_words + in->margin_words;
}

//=========================================================================
void caribou_dual_core_reader_begin(caribou_dual_core_st *c, size_t len)
{
    // must be visible before the read() that takes the bytes out of the kfifo
    __atomic_store_n(&c->reading_req, len, __ATOMIC_SEQ_CST);
}

//=========================================================================
void caribou_dual_core_reader_end(caribou_dual_core_st *c, const uint8_t *buf, ssize_t n)
{
    pthread_mutex_lock(&c->lock);
    c->reader_reads++;
    if (n > 0)
    {
        caribou_demux_feed(&c->demux, buf, (size_t)n);
        c->reader_bytes += (uint64_t)n;
    }
    else if (n < 0)
    {
        c->reader_errors++;
    }
    // cleared under the lock: a retune holding the lock still sees it
    __atomic_store_n(&c->reading_req, 0, __ATOMIC_SEQ_CST);
    pthread_cond_broadcast(&c->data_cond);
    pthread_mutex_unlock(&c->lock);
}

//=========================================================================
int caribou_dual_core_retune(caribou_dual_core_st *c, caribou_demux_ch_en ch,
                             double *freq_hz, uint32_t settle_words,
                             caribou_dual_retune_info_st *info)
{
    caribou_dual_retune_info_st r;
    caribou_dual_fifo_info_st fi;
    int ret = 0;

    if (ch != caribou_demux_ch_s1g && ch != caribou_demux_ch_hif) return -1;
    memset(&r, 0, sizeof(r));
    memset(&fi, 0, sizeof(fi));

    pthread_mutex_lock(&c->lock);

    // 1. everything demuxed so far for this channel is pre-retune
    caribou_demux_clear_channel(&c->demux, ch);

    // 2. retune this channel's transceiver only
    if (c->ops.set_state) c->ops.set_state(c->ops.ctx, ch, caribou_dual_trx_off);
    r.tune_result = c->ops.tune ? c->ops.tune(c->ops.ctx, ch, freq_hz) : 0;
    if (r.tune_result == 0)
    {
        if (c->ops.set_state) c->ops.set_state(c->ops.ctx, ch, caribou_dual_trx_rx);
    }
    else
    {
        ret = -1;   // the channel stays in TRXOFF; the other channel is untouched
    }

    // 3. bound snapshot, after the retune commands: driver first, then the
    //    reader's in-flight read (it cannot be fed while we hold the lock)
    r.fifo_query_ok = c->ops.query_fifo && c->ops.query_fifo(c->ops.ctx, &fi) == 0;
    if (r.fifo_query_ok)
    {
        r.inputs.kfifo_bytes = fi.kfifo_len;
        if (fi.dma_pending_valid)
        {
            r.inputs.dma_pending_bytes = fi.dma_pending;
            r.dma_exact = true;
        }
        else
        {
            // one completed period waiting for its callback + the partial one
            r.inputs.dma_pending_bytes = 2ull * (fi.dma_chunk ? fi.dma_chunk : c->default_dma_chunk);
        }
    }
    else
    {
        // unknown fill level: assume a full kfifo
        r.inputs.kfifo_bytes = fi.kfifo_size ? fi.kfifo_size : 6ull * 4 * c->default_dma_chunk;
        r.inputs.dma_pending_bytes = 2ull * c->default_dma_chunk;
    }
    r.inputs.reader_inflight_bytes = __atomic_load_n(&c->reading_req, __ATOMIC_SEQ_CST);
    r.inputs.demux_residue_bytes = caribou_demux_residue_bytes(&c->demux);
    r.inputs.fpga_fifo_words = c->fpga_fifo_words;
    r.inputs.smi_fifo_words = c->smi_fifo_words;
    r.inputs.margin_words = c->margin_words;
    r.window_words = caribou_dual_stale_bound_words(&r.inputs);
    r.settle_words = settle_words;

    // 4. arm the drop
    caribou_demux_arm_drop(&c->demux, ch, r.window_words, r.settle_words);
    r.seq = c->demux.st.ch[ch].drop_seq;
    c->last_retune[ch] = r;

    pthread_mutex_unlock(&c->lock);

    if (info) *info = r;
    return ret;
}

//=========================================================================
static void deadline_in(struct timespec *ts, int timeout_ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ms / 1000;
    ts->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

//=========================================================================
size_t caribou_dual_core_available(caribou_dual_core_st *c, caribou_demux_ch_en ch)
{
    size_t n;
    pthread_mutex_lock(&c->lock);
    n = caribou_demux_available(&c->demux, ch);
    pthread_mutex_unlock(&c->lock);
    return n;
}

//=========================================================================
int caribou_dual_core_wait(caribou_dual_core_st *c, int timeout_ms)
{
    struct timespec ts;
    int rc;
    deadline_in(&ts, timeout_ms);
    pthread_mutex_lock(&c->lock);
    uint64_t reads = c->reader_reads;
    do
    {
        rc = pthread_cond_timedwait(&c->data_cond, &c->lock, &ts);
    } while (rc != ETIMEDOUT && c->reader_reads == reads);
    rc = (c->reader_reads != reads) ? 0 : -1;
    pthread_mutex_unlock(&c->lock);
    return rc;
}

//=========================================================================
size_t caribou_dual_core_read(caribou_dual_core_st *c, caribou_demux_ch_en ch,
                              caribou_demux_sample_st *out, size_t max, int timeout_ms)
{
    size_t n;
    pthread_mutex_lock(&c->lock);
    if (timeout_ms > 0 && caribou_demux_available(&c->demux, ch) == 0)
    {
        struct timespec ts;
        deadline_in(&ts, timeout_ms);
        while (caribou_demux_available(&c->demux, ch) == 0)
        {
            if (pthread_cond_timedwait(&c->data_cond, &c->lock, &ts) == ETIMEDOUT) break;
        }
    }
    n = caribou_demux_read(&c->demux, ch, out, max);
    pthread_mutex_unlock(&c->lock);
    return n;
}

//=========================================================================
void caribou_dual_core_get_stats(caribou_dual_core_st *c, caribou_demux_stats_st *st)
{
    pthread_mutex_lock(&c->lock);
    caribou_demux_get_stats(&c->demux, st);
    pthread_mutex_unlock(&c->lock);
}
