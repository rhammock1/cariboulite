#ifndef ZF_LOG_LEVEL
    #define ZF_LOG_LEVEL ZF_LOG_VERBOSE
#endif
#define ZF_LOG_DEF_SRCLOC ZF_LOG_SRCLOC_LONG
#define ZF_LOG_TAG "CARIBOULITE Dual"
#include "zf_log/zf_log.h"

#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "cariboulite_internal.h"
#include "cariboulite_dual.h"
#include "cariboulite_dual_modem.h"
#include "caribou_smi/caribou_dual_core.h"

#define DUAL_DEFAULT_RING_SAMPLES   (1u << 21)      // per channel: 0.5 s at 4 Msps
// Samples of the retuned channel dropped after the stale window (estimate,
// to be confirmed on hardware): the receiver AGC averages 32 samples per
// update (cariboulite_radio_set_rx_gain_control: AGCC.AVGS = 32) and takes
// several updates to converge after a step, 8 x 32 = 256. The RXDFE
// decimation filter transient is much shorter. The PLLs are locked before
// RX is commanded (tune_only waits for lock), so lock time is not part of it.
// 256 samples = 64 us at 4 Msps, 128 us at 2 Msps, 640 us at 400 ksps.
#define DUAL_DEFAULT_SETTLE_SAMPLES 256
#define DUAL_DEFAULT_MAX_SPS        4.0e6
#define DUAL_READ_CHUNK_BYTES       (32 * 1024)
#define DUAL_READ_TIMEOUT_MS        100

typedef struct cariboulite_dual_st_t
{
    caribou_dual_core_st core;
    sys_st *sys;
    cariboulite_dual_config_st cfg;

    pthread_t reader;
    volatile int run;
    bool reader_started;
    uint8_t *rbuf;

    pthread_mutex_t ctrl;           // serialises retune / stats / deactivate
    uint16_t ovf_last[2];
    uint64_t ovf_ext[2];
    uint32_t retunes[2];
} cariboulite_dual_st;

//=========================================================================
static cariboulite_radio_state_st *radio_of(sys_st *sys, caribou_demux_ch_en ch)
{
    return ch == caribou_demux_ch_hif ? &sys->radio_high : &sys->radio_low;
}

static caribou_demux_ch_en ch_of(cariboulite_channel_en ch)
{
    return ch == cariboulite_channel_hif ? caribou_demux_ch_hif : caribou_demux_ch_s1g;
}

static double rate_hz(cariboulite_radio_sample_rate_en r)
{
    switch (r)
    {
        case cariboulite_radio_rx_sample_rate_4000khz: return 4000000.0;
        case cariboulite_radio_rx_sample_rate_2000khz: return 2000000.0;
        case cariboulite_radio_rx_sample_rate_1333khz: return 4000000.0 / 3;
        case cariboulite_radio_rx_sample_rate_1000khz: return 1000000.0;
        case cariboulite_radio_rx_sample_rate_800khz: return 800000.0;
        case cariboulite_radio_rx_sample_rate_666khz: return 2000000.0 / 3;
        case cariboulite_radio_rx_sample_rate_500khz: return 500000.0;
        case cariboulite_radio_rx_sample_rate_400khz: return 400000.0;
        default: return 0.0;
    }
}

//=========================================================================
// hardware ops for the core
static int op_set_state(void *ctx, caribou_demux_ch_en ch, caribou_dual_trx_state_en st)
{
    sys_st *sys = (sys_st *)ctx;
    cariboulite_radio_state_st *radio = radio_of(sys, ch);
    cariboulite_dual_modem_set_state(&sys->modem, ch, st);
    radio->state = (st == caribou_dual_trx_rx) ? cariboulite_radio_state_cmd_rx
                                               : cariboulite_radio_state_cmd_trx_off;
    return 0;
}

static int op_tune(void *ctx, caribou_demux_ch_en ch, double *freq_hz)
{
    sys_st *sys = (sys_st *)ctx;
    // modem / mixer / RF front end of this channel only; no driver, FPGA
    // channel or I/Q interface change
    return cariboulite_radio_tune_only(radio_of(sys, ch), true, freq_hz);
}

static int op_query_fifo(void *ctx, caribou_dual_fifo_info_st *info)
{
    sys_st *sys = (sys_st *)ctx;
    struct smi_stream_rx_fifo_info fi;
    if (caribou_smi_get_rx_fifo_info(&sys->smi, &fi) != 0) return -1;
    info->kfifo_len = fi.kfifo_len;
    info->kfifo_size = fi.kfifo_size;
    info->dma_chunk = fi.dma_chunk;
    info->dma_pending = fi.dma_pending;
    info->dma_pending_valid = fi.dma_pending_valid != 0;
    return 0;
}

//=========================================================================
void cariboulite_dual_hw_ops(sys_st *sys, caribou_dual_hw_ops_st *ops)
{
    ops->ctx = sys;
    ops->set_state = op_set_state;
    ops->tune = op_tune;
    ops->query_fifo = op_query_fifo;
}

//=========================================================================
static void *reader_thread(void *arg)
{
    cariboulite_dual_st *d = (cariboulite_dual_st *)arg;
    while (d->run)
    {
        caribou_dual_core_reader_begin(&d->core, DUAL_READ_CHUNK_BYTES);
        int n = caribou_smi_read_raw(&d->sys->smi, d->rbuf, DUAL_READ_CHUNK_BYTES, DUAL_READ_TIMEOUT_MS);
        caribou_dual_core_reader_end(&d->core, d->rbuf, n);
    }
    return NULL;
}

//=========================================================================
cariboulite_dual_support_en cariboulite_dual_supported_sys(sys_st *sys)
{
    struct smi_stream_version v;
    uint32_t need = SMI_STREAM_DRIVER_FEAT_RX_BOTH | SMI_STREAM_DRIVER_FEAT_RX_FIFO_LEN;

    if (sys == NULL || sys->system_status != sys_status_full_init)
        return cariboulite_dual_err_not_initialized;
    if (caribou_fpga_get_versions(&sys->fpga, NULL) != 0 ||
        sys->fpga.versions.smi_ctrl_mod_ver != CARIBOU_FPGA_SMI_CTRL_VER_DUAL)
        return cariboulite_dual_err_fpga_image;
    if (caribou_smi_get_driver_version(&sys->smi, &v) != 0 || (v.features & need) != need)
        return cariboulite_dual_err_driver;
    return cariboulite_dual_ok;
}

//=========================================================================
void cariboulite_dual_default_config(cariboulite_dual_config_st *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->s1g_rate = cariboulite_radio_rx_sample_rate_2000khz;
    cfg->hif_rate = cariboulite_radio_rx_sample_rate_2000khz;
    cfg->s1g_fcut = cariboulite_radio_rx_f_cut_half_fs;
    cfg->hif_fcut = cariboulite_radio_rx_f_cut_half_fs;
    cfg->ring_samples = DUAL_DEFAULT_RING_SAMPLES;
    cfg->settle_samples = DUAL_DEFAULT_SETTLE_SAMPLES;
    cfg->stale_margin_words = 0;
    cfg->max_combined_sps = 0;
}

//=========================================================================
static double max_combined_sps(const cariboulite_dual_config_st *cfg)
{
    if (cfg->max_combined_sps > 0) return cfg->max_combined_sps;
    const char *env = getenv("CARIBOULITE_DUAL_MAX_SPS");
    if (env && atof(env) > 0) return atof(env);
    return DUAL_DEFAULT_MAX_SPS;
}

//=========================================================================
static void free_dual(cariboulite_dual_st *d)
{
    if (!d) return;
    caribou_dual_core_free(&d->core);
    pthread_mutex_destroy(&d->ctrl);
    free(d->rbuf);
    free(d);
}

//=========================================================================
int cariboulite_dual_activate_sys(sys_st *sys, const cariboulite_dual_config_st *cfg_in)
{
    cariboulite_dual_config_st cfg;
    cariboulite_dual_support_en sup;
    cariboulite_dual_st *d;
    cariboulite_radio_state_st *lo = &sys->radio_low, *hi = &sys->radio_high;

    if (sys->dual)
    {
        ZF_LOGE("dual RX is already active");
        return -1;
    }
    sup = cariboulite_dual_supported_sys(sys);
    if (sup != cariboulite_dual_ok)
    {
        ZF_LOGE("dual RX not supported (reason %d: %s)", sup,
                sup == cariboulite_dual_err_fpga_image ? "stock gateware loaded, set CARIBOULITE_FPGA=dual" :
                sup == cariboulite_dual_err_driver ? "smi_stream_dev driver older than 1.1" : "not initialized");
        return -1;
    }

    if (cfg_in) cfg = *cfg_in; else cariboulite_dual_default_config(&cfg);
    if (cfg.ring_samples == 0) cfg.ring_samples = DUAL_DEFAULT_RING_SAMPLES;
    double r09 = rate_hz(cfg.s1g_rate), r24 = rate_hz(cfg.hif_rate);
    if (r09 <= 0 || r24 <= 0)
    {
        ZF_LOGE("invalid dual RX sample rate");
        return -1;
    }
    if (r09 + r24 > max_combined_sps(&cfg) + 1.0)
    {
        ZF_LOGE("combined rate %.0f sps exceeds max_combined_sps %.0f (CARIBOULITE_DUAL_MAX_SPS)",
                r09 + r24, max_combined_sps(&cfg));
        return -1;
    }

    d = (cariboulite_dual_st *)calloc(1, sizeof(*d));
    if (!d) return -1;
    d->sys = sys;
    d->cfg = cfg;
    pthread_mutex_init(&d->ctrl, NULL);
    d->rbuf = (uint8_t *)malloc(DUAL_READ_CHUNK_BYTES);
    caribou_dual_hw_ops_st ops;
    cariboulite_dual_hw_ops(sys, &ops);
    if (!d->rbuf || caribou_dual_core_init(&d->core, cfg.ring_samples, &ops) != 0)
    {
        free(d->rbuf);
        pthread_mutex_destroy(&d->ctrl);
        free(d);
        return -1;
    }
    d->core.margin_words = cfg.stale_margin_words;

    // 1. everything off: both transceivers TRXOFF (I/Q drivers off), driver idle
    cariboulite_radio_set_modem_state(lo, cariboulite_radio_state_cmd_trx_off);
    cariboulite_radio_set_modem_state(hi, cariboulite_radio_state_cmd_trx_off);
    caribou_smi_set_driver_streaming_state(&sys->smi, smi_stream_idle);

    // 2. per-channel decimation (RXDFE.SR / RCUT)
    cariboulite_radio_set_rx_samp_cutoff(lo, cfg.s1g_rate, cfg.s1g_fcut);
    cariboulite_radio_set_rx_samp_cutoff(hi, cfg.hif_rate, cfg.hif_fcut);
    caribou_smi_set_sample_rate(&sys->smi, (uint32_t)(r09 + r24));

    // 3. both transceivers in I/Q radio mode (IQIFC1.CHPM = RF_MODE_RF),
    //    written while the LVDS link is off (SKEWDRV rule)
    at86rf215_iq_interface_config_st iq = {
        .loopback_enable = 0,
        .drv_strength = at86rf215_iq_drive_current_4ma,
        .common_mode_voltage = at86rf215_iq_common_mode_v_ieee1596_1v2,
        .tx_control_with_iq_if = false,
        .radio09_mode = at86rf215_iq_if_mode,
        .radio24_mode = at86rf215_iq_if_mode,
        .clock_skew = at86rf215_iq_clock_data_skew_4_906ns,
    };
    at86rf215_setup_iq_if(&sys->modem, &iq);

    // 4. FPGA: RX direction, dual interleaving on
    bool on = false;
    caribou_fpga_set_smi_ctrl_data_direction(&sys->fpga, 1);
    caribou_fpga_set_smi_dual(&sys->fpga, true);
    caribou_fpga_get_smi_dual(&sys->fpga, &on);
    if (!on)
    {
        ZF_LOGE("FPGA did not accept dual mode");
        free_dual(d);
        return -1;
    }
    caribou_fpga_get_smi_ovf_counters(&sys->fpga, &d->ovf_last[0], &d->ovf_last[1]);

    // 5. lock both PLLs, then RX on both
    cariboulite_radio_state_st *radios[2] = { lo, hi };
    for (int k = 0; k < 2; k++)
    {
        cariboulite_radio_set_modem_state(radios[k], cariboulite_radio_state_cmd_tx_prep);
        radios[k]->modem_pll_locked = cariboulite_radio_wait_modem_lock(radios[k], 5);
        if (!radios[k]->modem_pll_locked)
        {
            ZF_LOGE("PLL of channel %d did not lock", radios[k]->type);
            cariboulite_radio_set_modem_state(lo, cariboulite_radio_state_cmd_trx_off);
            cariboulite_radio_set_modem_state(hi, cariboulite_radio_state_cmd_trx_off);
            caribou_fpga_set_smi_dual(&sys->fpga, false);
            free_dual(d);
            return -1;
        }
    }
    for (int k = 0; k < 2; k++)
    {
        radios[k]->channel_direction = cariboulite_channel_dir_rx;
        radios[k]->active = true;
        cariboulite_radio_set_modem_state(radios[k], cariboulite_radio_state_cmd_rx);
    }

    // 6. stream both channels and start the reader
    caribou_dual_core_reset(&d->core);
    if (caribou_smi_set_driver_streaming_state(&sys->smi, smi_stream_rx_both) != 0)
    {
        ZF_LOGE("driver refused rx_both");
        cariboulite_radio_set_modem_state(lo, cariboulite_radio_state_cmd_trx_off);
        cariboulite_radio_set_modem_state(hi, cariboulite_radio_state_cmd_trx_off);
        caribou_fpga_set_smi_dual(&sys->fpga, false);
        lo->active = hi->active = false;
        free_dual(d);
        return -1;
    }
    d->run = 1;
    if (pthread_create(&d->reader, NULL, reader_thread, d) != 0)
    {
        ZF_LOGE("reader thread failed");
        d->run = 0;
        caribou_smi_set_driver_streaming_state(&sys->smi, smi_stream_idle);
        cariboulite_radio_set_modem_state(lo, cariboulite_radio_state_cmd_trx_off);
        cariboulite_radio_set_modem_state(hi, cariboulite_radio_state_cmd_trx_off);
        caribou_fpga_set_smi_dual(&sys->fpga, false);
        lo->active = hi->active = false;
        free_dual(d);
        return -1;
    }
    d->reader_started = true;
    sys->dual = d;
    ZF_LOGI("dual RX active: S1G %.0f sps, HiF %.0f sps", r09, r24);
    return 0;
}

//=========================================================================
int cariboulite_dual_deactivate_sys(sys_st *sys)
{
    cariboulite_dual_st *d = sys ? sys->dual : NULL;
    if (!d) return 0;

    pthread_mutex_lock(&d->ctrl);
    sys->dual = NULL;
    d->run = 0;
    if (d->reader_started) pthread_join(d->reader, NULL);

    caribou_smi_set_driver_streaming_state(&sys->smi, smi_stream_idle);
    cariboulite_radio_set_modem_state(&sys->radio_low, cariboulite_radio_state_cmd_trx_off);
    cariboulite_radio_set_modem_state(&sys->radio_high, cariboulite_radio_state_cmd_trx_off);
    sys->radio_low.active = false;
    sys->radio_high.active = false;
    caribou_fpga_set_smi_dual(&sys->fpga, false);
    pthread_mutex_unlock(&d->ctrl);

    free_dual(d);
    return 0;
}

//=========================================================================
bool cariboulite_dual_is_active_sys(sys_st *sys)
{
    return sys && sys->dual;
}

//=========================================================================
int cariboulite_dual_retune_sys(sys_st *sys, cariboulite_channel_en ch, double *freq_hz,
                                int settle_samples, cariboulite_dual_retune_report_st *report)
{
    cariboulite_dual_st *d = sys ? sys->dual : NULL;
    caribou_dual_retune_info_st info;
    caribou_demux_ch_en c = ch_of(ch);
    int ret;

    if (!d || !freq_hz) return -1;
    pthread_mutex_lock(&d->ctrl);
    uint32_t settle = settle_samples < 0 ? d->cfg.settle_samples : (uint32_t)settle_samples;
    ret = caribou_dual_core_retune(&d->core, c, freq_hz, settle, &info);
    d->retunes[c]++;
    pthread_mutex_unlock(&d->ctrl);

    if (report)
    {
        report->actual_freq_hz = *freq_hz;
        report->window_words = info.window_words;
        report->settle_samples = (uint32_t)info.settle_words;
        report->seq = info.seq;
        report->tune_result = info.tune_result;
        report->fifo_query_ok = info.fifo_query_ok;
    }
    if (ret != 0) ZF_LOGE("dual retune of channel %d failed; it stays off, the other channel keeps streaming", ch);
    return ret;
}

//=========================================================================
int cariboulite_dual_read_sys(sys_st *sys, cariboulite_channel_en ch,
                              cariboulite_sample_complex_int16 *buffer, size_t length, int timeout_ms)
{
    cariboulite_dual_st *d = sys ? sys->dual : NULL;
    caribou_demux_ch_en c = ch_of(ch);
    size_t got = 0;

    if (!d || !buffer) return -1;
    if (timeout_ms < 0)
    {
        // twice the time the request takes at the channel's rate, at least 10 ms
        double r = rate_hz(c == caribou_demux_ch_hif ? d->cfg.hif_rate : d->cfg.s1g_rate);
        timeout_ms = (int)(2000.0 * (double)length / (r > 0 ? r : 4e6)) + 10;
    }
    while (got < length)
    {
        size_t n = caribou_dual_core_read(&d->core, c, (caribou_demux_sample_st *)(buffer + got),
                                          length - got, timeout_ms);
        if (n == 0) break;
        got += n;
    }
    return (int)got;
}

//=========================================================================
int cariboulite_dual_get_stats_sys(sys_st *sys, cariboulite_dual_stats_st *out)
{
    cariboulite_dual_st *d = sys ? sys->dual : NULL;
    caribou_demux_stats_st st;
    struct smi_stream_rx_fifo_info fi;
    uint16_t ovf[2] = {0, 0};

    if (!d || !out) return -1;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&d->ctrl);
    if (caribou_fpga_get_smi_ovf_counters(&sys->fpga, &ovf[0], &ovf[1]) == 0)
    {
        for (int k = 0; k < 2; k++)
        {
            d->ovf_ext[k] += (uint16_t)(ovf[k] - d->ovf_last[k]);
            d->ovf_last[k] = ovf[k];
        }
    }
    if (caribou_smi_get_rx_fifo_info(&sys->smi, &fi) == 0) out->driver_missed_chunks = fi.missed_chunks;
    caribou_dual_core_get_stats(&d->core, &st);
    for (int k = 0; k < 2; k++)
    {
        out->ch[k].words = st.ch[k].words;
        out->ch[k].delivered = st.ch[k].delivered;
        out->ch[k].dropped_retune = st.ch[k].dropped_retune;
        out->ch[k].last_drop = st.ch[k].last_drop;
        out->ch[k].drop_active = st.ch[k].drop_active;
        out->ch[k].retunes = d->retunes[k];
        out->ch[k].ring_overflow = st.ch[k].ring_overflow;
        out->ch[k].fpga_overflow = d->ovf_ext[k];
        out->ch[k].last_window_words = d->core.last_retune[k].window_words;
    }
    out->words_total = st.words_total;
    out->framing_errors = st.framing_errors;
    out->resyncs = st.resyncs;
    out->bytes_skipped = st.bytes_skipped;
    pthread_mutex_lock(&d->core.lock);
    out->reader_bytes = d->core.reader_bytes;
    out->reader_errors = d->core.reader_errors;
    pthread_mutex_unlock(&d->core.lock);
    pthread_mutex_unlock(&d->ctrl);
    return 0;
}

//=========================================================================
long cariboulite_dual_available_sys(sys_st *sys, cariboulite_channel_en ch)
{
    cariboulite_dual_st *d = sys ? sys->dual : NULL;
    if (!d) return -1;
    return (long)caribou_dual_core_available(&d->core, ch_of(ch));
}

//=========================================================================
int cariboulite_dual_wait_sys(sys_st *sys, int timeout_ms)
{
    cariboulite_dual_st *d = sys ? sys->dual : NULL;
    if (!d) return -1;
    return caribou_dual_core_wait(&d->core, timeout_ms);
}
