#ifndef __CARIBOU_DUAL_CORE_H__
#define __CARIBOU_DUAL_CORE_H__

/*
 * Dual-RX runtime core: the part of the dual-RX library support that has no
 * hardware dependency, so the retune logic can be unit tested on a host.
 *
 * One reader thread moves bytes from the SMI driver into the demux:
 *
 *     caribou_dual_core_reader_begin(core, len);   // before read()
 *     n = read(fd, buf, len);
 *     caribou_dual_core_reader_end(core, buf, n);  // feed under the lock
 *
 * A retune of one channel (normally HiF) runs under the same lock:
 *
 *  1. clear that channel's ring (everything demuxed so far is pre-retune),
 *  2. ops.set_state(ch, TRXOFF), ops.tune(ch, freq), ops.set_state(ch, RX):
 *     only that channel's transceiver is touched; the SMI driver, the FPGA
 *     and the other channel keep streaming,
 *  3. after the retune commands complete, snapshot an upper bound N of the
 *     words that may still be in flight between the modem and the demux:
 *
 *        N = ceil((kfifo_len + reader_inflight + dma_pending + demux_residue) / 4)
 *            + fpga_fifo_words + smi_fifo_words + margin_words
 *
 *     kfifo_len and dma_pending come from SMI_STREAM_IOC_GET_RX_FIFO_LEN
 *     (queried first). dma_pending is what the DMA has written to the bounce
 *     buffer that is not in the kfifo yet: every completed period whose
 *     callback has not run (or is mid-copy) plus the partial current period,
 *     computed by the driver from the dmaengine residue and its callback
 *     count. When the driver cannot report it, two periods are assumed (one
 *     completed period waiting for its callback + the partial one; this
 *     fallback assumes the callback runs within one period). reader_inflight
 *     is the size of the read() the reader thread has issued and not yet fed
 *     (set before read(), cleared under the lock after the feed). The FPGA RX
 *     FIFO and SMI FIFO depths cover words not yet written by the DMA,
 *  4. arm the demux: drop every word of ch among the next N words of the
 *     combined stream, then settle_words more words of ch.
 *
 * The bound needs no assumption about the ratio of the two channels' rates,
 * because it counts combined words. Taking the snapshot after the retune only
 * makes it larger.
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <pthread.h>
#include <sys/types.h>
#include "caribou_smi_demux.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    caribou_dual_trx_off = 0,
    caribou_dual_trx_rx = 1,
} caribou_dual_trx_state_en;

typedef struct
{
    uint32_t kfifo_len;
    uint32_t kfifo_size;
    uint32_t dma_chunk;
    uint32_t dma_pending;           // valid only with dma_pending_valid
    bool dma_pending_valid;
} caribou_dual_fifo_info_st;

// hardware operations used by the retune (mocked in the unit tests)
typedef struct
{
    void *ctx;
    int (*set_state)(void *ctx, caribou_demux_ch_en ch, caribou_dual_trx_state_en state);
    int (*tune)(void *ctx, caribou_demux_ch_en ch, double *freq_hz);
    int (*query_fifo)(void *ctx, caribou_dual_fifo_info_st *info);
} caribou_dual_hw_ops_st;

typedef struct
{
    uint64_t kfifo_bytes;
    uint64_t reader_inflight_bytes;
    uint64_t dma_pending_bytes;     // exact (driver) or 2 periods (fallback)
    uint64_t demux_residue_bytes;
    uint64_t fpga_fifo_words;
    uint64_t smi_fifo_words;
    uint64_t margin_words;
} caribou_dual_stale_inputs_st;

typedef struct
{
    uint64_t window_words;          // N, the combined-word drop window
    uint64_t settle_words;
    caribou_dual_stale_inputs_st inputs;
    bool fifo_query_ok;             // false: kfifo_size was used for kfifo_len
    bool dma_exact;                 // true: the driver reported dma_pending
    int tune_result;                // ops.tune() return value
    uint32_t seq;                   // retune sequence number of this channel
} caribou_dual_retune_info_st;

typedef struct
{
    caribou_demux_st demux;
    pthread_mutex_t lock;
    pthread_cond_t data_cond;
    size_t reading_req;             // guarded by the atomic builtins
    caribou_dual_hw_ops_st ops;

    // bound parameters (words)
    uint32_t fpga_fifo_words;       // RX FIFO depth in the gateware (1024)
    uint32_t smi_fifo_words;        // BCM2835 SMI FIFO + packing (small)
    uint32_t margin_words;          // extra safety margin
    uint32_t default_dma_chunk;     // used when the fifo query fails

    caribou_dual_retune_info_st last_retune[caribou_demux_ch_num];
    uint64_t reader_reads;
    uint64_t reader_bytes;
    uint64_t reader_errors;
} caribou_dual_core_st;

#define CARIBOU_DUAL_FPGA_FIFO_WORDS    1024
#define CARIBOU_DUAL_SMI_FIFO_WORDS     64
#define CARIBOU_DUAL_DEFAULT_CHUNK      (128 * 1024)

int caribou_dual_core_init(caribou_dual_core_st *c, size_t ring_samples_per_channel,
                           const caribou_dual_hw_ops_st *ops);
void caribou_dual_core_free(caribou_dual_core_st *c);
void caribou_dual_core_reset(caribou_dual_core_st *c);

uint64_t caribou_dual_stale_bound_words(const caribou_dual_stale_inputs_st *in);

void caribou_dual_core_reader_begin(caribou_dual_core_st *c, size_t len);
void caribou_dual_core_reader_end(caribou_dual_core_st *c, const uint8_t *buf, ssize_t n);

int caribou_dual_core_retune(caribou_dual_core_st *c, caribou_demux_ch_en ch,
                             double *freq_hz, uint32_t settle_words,
                             caribou_dual_retune_info_st *info);

// copies up to max samples; waits up to timeout_ms for the first one (0 = no wait)
size_t caribou_dual_core_read(caribou_dual_core_st *c, caribou_demux_ch_en ch,
                              caribou_demux_sample_st *out, size_t max, int timeout_ms);

size_t caribou_dual_core_available(caribou_dual_core_st *c, caribou_demux_ch_en ch);
// wait until the reader has fed new data (or timeout); returns 0 on data, -1 on timeout
int caribou_dual_core_wait(caribou_dual_core_st *c, int timeout_ms);

void caribou_dual_core_get_stats(caribou_dual_core_st *c, caribou_demux_stats_st *st);

#ifdef __cplusplus
}
#endif

#endif // __CARIBOU_DUAL_CORE_H__
