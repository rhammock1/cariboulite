#ifndef __CARIBOULITE_DUAL_H__
#define __CARIBOULITE_DUAL_H__

/*
 * Simultaneous dual-channel RX (S1G + HiF) on the dual-RX gateware.
 * See firmware/docs/dual-rx.md.
 *
 * Requirements, all checked by cariboulite_dual_supported():
 *  - the dual gateware is loaded: start the process with CARIBOULITE_FPGA=dual
 *    (the library then programs the embedded dual image; smi_ctrl module
 *    version 2). The default stays the stock single-channel image.
 *  - smi_stream_dev driver 1.1 or newer (rx_both state and the
 *    SMI_STREAM_IOC_GET_RX_FIFO_LEN ioctl).
 *
 * Each transceiver decimates to its own RXDFE.SR rate, so the two channels
 * can run at different rates. Their sum is what the SMI bus carries (4 bytes
 * per sample); it is capped at max_combined_sps (default 4 Msps, the stock
 * single-channel load; override with CARIBOULITE_DUAL_MAX_SPS once a higher
 * rate is proven on hardware).
 *
 * While dual RX is active, cariboulite_radio_set_frequency() on either radio
 * becomes a dual retune: only that channel's transceiver is touched, the
 * other channel keeps streaming with no gap, and stale samples of the retuned
 * channel are dropped by a conservative upper bound (see
 * caribou_smi/caribou_dual_core.h). cariboulite_radio_read_samples() reads
 * the channel's ring; the metadata sync bit is always 0 in dual mode (bit 0
 * of each word carries the channel tag, so there is no external sync).
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "cariboulite_radio.h"

#ifdef __cplusplus
extern "C" {
#endif

struct sys_st_t;

typedef enum
{
    cariboulite_dual_ok = 0,
    cariboulite_dual_err_not_initialized = 1,
    cariboulite_dual_err_fpga_image = 2,    // stock gateware loaded (CARIBOULITE_FPGA=dual not set?)
    cariboulite_dual_err_driver = 3,        // smi_stream_dev older than 1.1
} cariboulite_dual_support_en;

typedef struct
{
    cariboulite_radio_sample_rate_en s1g_rate;      // RF09 RXDFE.SR
    cariboulite_radio_sample_rate_en hif_rate;      // RF24 RXDFE.SR
    cariboulite_radio_f_cut_en s1g_fcut;
    cariboulite_radio_f_cut_en hif_fcut;
    size_t ring_samples;            // per channel ring capacity; 0 = default
    uint32_t settle_samples;        // samples of the retuned channel dropped after the stale window;
                                    // default 256 (AGC settling estimate, see cariboulite_dual.c);
                                    // 0 = none (the first samples then include the AGC transient)
    uint32_t stale_margin_words;    // added to the stale bound (dual_stale_margin_words)
    double max_combined_sps;        // 0 = default (4e6, or CARIBOULITE_DUAL_MAX_SPS)
} cariboulite_dual_config_st;

typedef struct
{
    double actual_freq_hz;
    uint64_t window_words;          // combined-stream words the drop window covers
    uint32_t settle_samples;
    uint32_t seq;                   // retune number of this channel
    int tune_result;
    bool fifo_query_ok;
} cariboulite_dual_retune_report_st;

typedef struct
{
    uint64_t words;                 // words seen for this channel
    uint64_t delivered;             // samples put in the ring
    uint64_t dropped_retune;        // samples dropped by retunes (all retunes)
    uint64_t last_drop;             // samples dropped by the latest retune so far
    bool drop_active;               // the latest retune's drop is still running
    uint32_t retunes;
    uint64_t ring_overflow;         // samples overwritten because the reader was slow
    uint64_t fpga_overflow;         // words lost in the FPGA (RX FIFO full), extended from 16 bits
    uint64_t last_window_words;
} cariboulite_dual_channel_stats_st;

typedef struct
{
    cariboulite_dual_channel_stats_st ch[2];    // [0] = S1G, [1] = HiF
    uint64_t words_total;
    uint64_t framing_errors;        // not attributable to a channel
    uint64_t resyncs;
    uint64_t bytes_skipped;
    uint64_t reader_bytes;
    uint64_t reader_errors;
    uint32_t driver_missed_chunks;  // DMA chunks dropped because the kfifo was full
} cariboulite_dual_stats_st;

// sys-level API (used by the Soapy module, which owns its own sys_st)
cariboulite_dual_support_en cariboulite_dual_supported_sys(struct sys_st_t *sys);
void cariboulite_dual_default_config(cariboulite_dual_config_st *cfg);
int cariboulite_dual_activate_sys(struct sys_st_t *sys, const cariboulite_dual_config_st *cfg);
int cariboulite_dual_deactivate_sys(struct sys_st_t *sys);
bool cariboulite_dual_is_active_sys(struct sys_st_t *sys);
int cariboulite_dual_retune_sys(struct sys_st_t *sys, cariboulite_channel_en ch, double *freq_hz,
                                int settle_samples, cariboulite_dual_retune_report_st *report);
int cariboulite_dual_read_sys(struct sys_st_t *sys, cariboulite_channel_en ch,
                              cariboulite_sample_complex_int16 *buffer, size_t length, int timeout_ms);
int cariboulite_dual_get_stats_sys(struct sys_st_t *sys, cariboulite_dual_stats_st *stats);
// samples waiting in a channel's ring; -1 if dual RX is not active
long cariboulite_dual_available_sys(struct sys_st_t *sys, cariboulite_channel_en ch);
// wait for the reader to bring new data: 0 = new data, -1 = timeout / not active
int cariboulite_dual_wait_sys(struct sys_st_t *sys, int timeout_ms);

// the same on the library's own instance (cariboulite_init)
cariboulite_dual_support_en cariboulite_dual_supported(void);
int cariboulite_dual_activate(const cariboulite_dual_config_st *cfg);
int cariboulite_dual_deactivate(void);
bool cariboulite_dual_is_active(void);
// settle_samples < 0: the activation config's value
int cariboulite_dual_retune(cariboulite_channel_en ch, double *freq_hz, int settle_samples,
                            cariboulite_dual_retune_report_st *report);
int cariboulite_dual_read(cariboulite_channel_en ch, cariboulite_sample_complex_int16 *buffer,
                          size_t length, int timeout_ms);
int cariboulite_dual_get_stats(cariboulite_dual_stats_st *stats);

#ifdef __cplusplus
}
#endif

#endif // __CARIBOULITE_DUAL_H__
