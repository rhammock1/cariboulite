#include <cmath>
#include <chrono>
#include <sstream>
#include <algorithm>
#include "Cariboulite.hpp"
#include "CaribouliteDual.hpp"

namespace
{
struct DualStream
{
    std::vector<size_t> chans;
    bool cf32;
    bool active;
    std::vector<cariboulite_sample_complex_int16> tmp;
};

const double kRates[] = {4000000.0, 2000000.0, 4000000.0 / 3, 1000000.0, 800000.0, 2000000.0 / 3, 500000.0, 400000.0};
const cariboulite_radio_sample_rate_en kRateEn[] = {
    cariboulite_radio_rx_sample_rate_4000khz, cariboulite_radio_rx_sample_rate_2000khz,
    cariboulite_radio_rx_sample_rate_1333khz, cariboulite_radio_rx_sample_rate_1000khz,
    cariboulite_radio_rx_sample_rate_800khz, cariboulite_radio_rx_sample_rate_666khz,
    cariboulite_radio_rx_sample_rate_500khz, cariboulite_radio_rx_sample_rate_400khz,
};
const size_t kNumRates = sizeof(kRates) / sizeof(kRates[0]);

bool rateToEnum(double rate, cariboulite_radio_sample_rate_en &out)
{
    for (size_t k = 0; k < kNumRates; k++)
    {
        // 1 kHz tolerance accepts rounded forms such as 1333333 or 666667
        if (std::fabs(rate - kRates[k]) < 1000.0) { out = kRateEn[k]; return true; }
    }
    return false;
}

double enumToRate(cariboulite_radio_sample_rate_en e)
{
    for (size_t k = 0; k < kNumRates; k++) if (kRateEn[k] == e) return kRates[k];
    return 0.0;
}
}

//========================================================
CaribouliteDual::CaribouliteDual(const SoapySDR::Kwargs &args)
    : sys(&Cariboulite::sess.sys), activeStreams(0)
{
    cariboulite_dual_default_config(&cfg);
    cariboulite_dual_support_en sup = cariboulite_dual_supported_sys(sys);
    if (sup != cariboulite_dual_ok)
    {
        throw std::runtime_error(sup == cariboulite_dual_err_fpga_image
            ? "Cariboulite dual RX: the stock gateware is loaded; run with CARIBOULITE_FPGA=dual"
            : sup == cariboulite_dual_err_driver
            ? "Cariboulite dual RX: smi_stream_dev driver 1.1 or newer is needed"
            : "Cariboulite dual RX: board not initialized");
    }
    SoapySDR_logf(SOAPY_SDR_INFO, "Cariboulite dual RX device (channel 0 = S1G, 1 = HiF)");
}

CaribouliteDual::~CaribouliteDual(void)
{
    std::lock_guard<std::mutex> lock(mtx);
    if (cariboulite_dual_is_active_sys(sys)) cariboulite_dual_deactivate_sys(sys);
}

cariboulite_radio_state_st *CaribouliteDual::radioOf(const size_t channel) const
{
    if (channel > 1) throw std::runtime_error("Cariboulite dual RX: channel must be 0 (S1G) or 1 (HiF)");
    return channel == 0 ? &sys->radio_low : &sys->radio_high;
}

SoapySDR::Kwargs CaribouliteDual::getHardwareInfo(void) const
{
    SoapySDR::Kwargs args;
    args["mode"] = "dual";
    args["channels"] = "0=S1G,1=HiF";
    args["fpga_smi_ctrl_version"] = std::to_string(sys->fpga.versions.smi_ctrl_mod_ver);
    args["product_name"] = sys->board_info.product_name;
    args["vendor_name"] = sys->board_info.product_vendor;
    args["hardware_revision"] = sys->board_info.product_version;
    return args;
}

//======================================================== streams
std::vector<std::string> CaribouliteDual::getStreamFormats(const int direction, const size_t channel) const
{
    std::vector<std::string> f;
    if (direction == SOAPY_SDR_RX) { f.push_back(SOAPY_SDR_CS16); f.push_back(SOAPY_SDR_CF32); }
    return f;
}

std::string CaribouliteDual::getNativeStreamFormat(const int direction, const size_t channel, double &fullScale) const
{
    fullScale = 4096.0;
    return SOAPY_SDR_CS16;
}

SoapySDR::Stream *CaribouliteDual::setupStream(const int direction, const std::string &format,
                                               const std::vector<size_t> &channels, const SoapySDR::Kwargs &args)
{
    if (direction != SOAPY_SDR_RX) throw std::runtime_error("Cariboulite dual RX: RX only");
    if (format != SOAPY_SDR_CS16 && format != SOAPY_SDR_CF32)
        throw std::runtime_error("Cariboulite dual RX: format must be CS16 or CF32");
    DualStream *s = new DualStream();
    s->chans = channels.empty() ? std::vector<size_t>{0} : channels;
    for (size_t c : s->chans) radioOf(c);   // validates
    if (s->chans.size() > 2 || (s->chans.size() == 2 && s->chans[0] == s->chans[1]))
    {
        delete s;
        throw std::runtime_error("Cariboulite dual RX: channels {0}, {1} or {0, 1}");
    }
    s->cf32 = (format == SOAPY_SDR_CF32);
    s->active = false;
    return reinterpret_cast<SoapySDR::Stream *>(s);
}

void CaribouliteDual::closeStream(SoapySDR::Stream *stream)
{
    DualStream *s = reinterpret_cast<DualStream *>(stream);
    if (s->active) deactivateStream(stream);
    delete s;
}

size_t CaribouliteDual::getStreamMTU(SoapySDR::Stream *stream) const
{
    return 8192;
}

int CaribouliteDual::activateStream(SoapySDR::Stream *stream, const int flags, const long long timeNs, const size_t numElems)
{
    DualStream *s = reinterpret_cast<DualStream *>(stream);
    std::lock_guard<std::mutex> lock(mtx);
    if (s->active) return 0;
    if (activeStreams == 0 && !cariboulite_dual_is_active_sys(sys))
    {
        if (cariboulite_dual_activate_sys(sys, &cfg) != 0) return SOAPY_SDR_STREAM_ERROR;
    }
    s->active = true;
    activeStreams++;
    return 0;
}

int CaribouliteDual::deactivateStream(SoapySDR::Stream *stream, const int flags, const long long timeNs)
{
    DualStream *s = reinterpret_cast<DualStream *>(stream);
    std::lock_guard<std::mutex> lock(mtx);
    if (!s->active) return 0;
    s->active = false;
    if (--activeStreams == 0) cariboulite_dual_deactivate_sys(sys);
    return 0;
}

int CaribouliteDual::readStream(SoapySDR::Stream *stream, void * const *buffs, const size_t numElems,
                                int &flags, long long &timeNs, const long timeoutUs)
{
    DualStream *s = reinterpret_cast<DualStream *>(stream);
    flags = 0;
    timeNs = 0;
    if (!s->active || !cariboulite_dual_is_active_sys(sys)) return SOAPY_SDR_STREAM_ERROR;
    if (numElems == 0) return 0;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeoutUs);
    size_t n = 0;
    for (;;)
    {
        long m = (long)numElems;
        for (size_t c : s->chans)
        {
            long a = cariboulite_dual_available_sys(sys, c == 0 ? cariboulite_channel_s1g : cariboulite_channel_hif);
            if (a < 0) return SOAPY_SDR_STREAM_ERROR;
            m = std::min(m, a);
        }
        if (m > 0) { n = (size_t)m; break; }
        long left_ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                           deadline - std::chrono::steady_clock::now()).count();
        if (left_ms <= 0) return SOAPY_SDR_TIMEOUT;
        cariboulite_dual_wait_sys(sys, (int)std::min(left_ms, 100L));
    }

    for (size_t k = 0; k < s->chans.size(); k++)
    {
        cariboulite_channel_en ch = s->chans[k] == 0 ? cariboulite_channel_s1g : cariboulite_channel_hif;
        cariboulite_sample_complex_int16 *dst;
        if (s->cf32)
        {
            if (s->tmp.size() < n) s->tmp.resize(n);
            dst = s->tmp.data();
        }
        else
        {
            dst = (cariboulite_sample_complex_int16 *)buffs[k];
        }
        int got = cariboulite_dual_read_sys(sys, ch, dst, n, 0);
        if (got != (int)n) return SOAPY_SDR_STREAM_ERROR;   // cannot happen: n <= available
        if (s->cf32)
        {
            float *f = (float *)buffs[k];
            for (size_t i = 0; i < n; i++)
            {
                f[2 * i] = (float)dst[i].i / 4096.0f;
                f[2 * i + 1] = (float)dst[i].q / 4096.0f;
            }
        }
    }
    return (int)n;
}

//======================================================== antennas / gains
std::vector<std::string> CaribouliteDual::listAntennas(const int direction, const size_t channel) const
{
    return std::vector<std::string>{ channel == 0 ? "TX/RX Sub1GHz" : "TX/RX 6GHz" };
}

std::string CaribouliteDual::getAntenna(const int direction, const size_t channel) const
{
    return channel == 0 ? "TX/RX Sub1GHz" : "TX/RX 6GHz";
}

std::vector<std::string> CaribouliteDual::listGains(const int direction, const size_t channel) const
{
    return std::vector<std::string>{ "Modem AGC" };
}

void CaribouliteDual::setGain(const int direction, const size_t channel, const double value)
{
    cariboulite_radio_state_st *r = radioOf(channel);
    if (direction == SOAPY_SDR_RX) cariboulite_radio_set_rx_gain_control(r, r->rx_agc_on, (int)value);
}

double CaribouliteDual::getGain(const int direction, const size_t channel) const
{
    int value = 0;
    cariboulite_radio_get_rx_gain_control(radioOf(channel), NULL, &value);
    return (double)value;
}

SoapySDR::Range CaribouliteDual::getGainRange(const int direction, const size_t channel) const
{
    return SoapySDR::Range(0.0, 23.0 * 3.0);
}

void CaribouliteDual::setGainMode(const int direction, const size_t channel, const bool automatic)
{
    cariboulite_radio_state_st *r = radioOf(channel);
    if (direction == SOAPY_SDR_RX) cariboulite_radio_set_rx_gain_control(r, automatic, r->rx_gain_value_db);
}

bool CaribouliteDual::getGainMode(const int direction, const size_t channel) const
{
    bool mode = false;
    cariboulite_radio_get_rx_gain_control(radioOf(channel), &mode, NULL);
    return mode;
}

//======================================================== frequency
void CaribouliteDual::setFrequency(const int direction, const size_t channel, const std::string &name,
                                   const double frequency, const SoapySDR::Kwargs &args)
{
    if (name != "RF") return;
    double f = frequency;
    cariboulite_radio_state_st *r = radioOf(channel);
    int err;
    if (cariboulite_dual_is_active_sys(sys))
    {
        cariboulite_dual_retune_report_st rep;
        err = cariboulite_dual_retune_sys(sys, r->type, &f, -1, &rep);
        if (err == 0)
            SoapySDR_logf(SOAPY_SDR_DEBUG, "dual retune ch %zu -> %.0f Hz, window %llu words", channel, f,
                          (unsigned long long)rep.window_words);
    }
    else
    {
        // not streaming: program the channel only; activation puts it in RX
        r->channel_direction = cariboulite_channel_dir_rx;
        err = cariboulite_radio_tune_only(r, true, &f);
    }
    if (err != 0) SoapySDR_logf(SOAPY_SDR_ERROR, "setFrequency ch %zu %.0f Hz FAILED", channel, frequency);
}

double CaribouliteDual::getFrequency(const int direction, const size_t channel, const std::string &name) const
{
    double f = 0;
    if (name != "RF") return 0.0;
    cariboulite_radio_get_frequency(radioOf(channel), &f, NULL, NULL);
    return f;
}

std::vector<std::string> CaribouliteDual::listFrequencies(const int direction, const size_t channel) const
{
    return std::vector<std::string>{ "RF" };
}

SoapySDR::RangeList CaribouliteDual::getFrequencyRange(const int direction, const size_t channel, const std::string &name) const
{
    SoapySDR::RangeList list;
    if (channel == 0)
    {
        list.push_back(SoapySDR::Range(389.5e6, 510e6));
        list.push_back(SoapySDR::Range(779e6, 1020e6));
    }
    else
    {
        list.push_back(SoapySDR::Range(1e6, 6000e6));
    }
    return list;
}

//======================================================== sample rate / bandwidth
void CaribouliteDual::setSampleRate(const int direction, const size_t channel, const double rate)
{
    cariboulite_radio_sample_rate_en e;
    radioOf(channel);
    if (!rateToEnum(rate, e))
    {
        SoapySDR_logf(SOAPY_SDR_ERROR, "setSampleRate: %.1f is not a modem rate (4e6, 2e6, 4e6/3, 1e6, 8e5, 2e6/3, 5e5, 4e5)", rate);
        return;
    }
    std::lock_guard<std::mutex> lock(mtx);
    if (cariboulite_dual_is_active_sys(sys))
    {
        SoapySDR_logf(SOAPY_SDR_ERROR, "setSampleRate: deactivate the dual stream first");
        return;
    }
    if (channel == 0) cfg.s1g_rate = e; else cfg.hif_rate = e;
}

double CaribouliteDual::getSampleRate(const int direction, const size_t channel) const
{
    return enumToRate(channel == 0 ? cfg.s1g_rate : cfg.hif_rate);
}

std::vector<double> CaribouliteDual::listSampleRates(const int direction, const size_t channel) const
{
    return std::vector<double>(kRates, kRates + kNumRates);
}

void CaribouliteDual::setBandwidth(const int direction, const size_t channel, const double bw)
{
    static const double opts[] = {160e3, 200e3, 250e3, 320e3, 400e3, 500e3, 630e3, 800e3, 1000e3, 1250e3, 1600e3, 2000e3};
    static const cariboulite_radio_rx_bw_en en[] = {
        cariboulite_radio_rx_bw_160KHz, cariboulite_radio_rx_bw_200KHz, cariboulite_radio_rx_bw_250KHz,
        cariboulite_radio_rx_bw_320KHz, cariboulite_radio_rx_bw_400KHz, cariboulite_radio_rx_bw_500KHz,
        cariboulite_radio_rx_bw_630KHz, cariboulite_radio_rx_bw_800KHz, cariboulite_radio_rx_bw_1000KHz,
        cariboulite_radio_rx_bw_1250KHz, cariboulite_radio_rx_bw_1600KHz, cariboulite_radio_rx_bw_2000KHz,
    };
    size_t k = 0;
    while (k + 1 < sizeof(opts) / sizeof(opts[0]) && opts[k] < bw - 1.0) k++;
    cariboulite_radio_set_rx_bandwidth(radioOf(channel), en[k]);
}

double CaribouliteDual::getBandwidth(const int direction, const size_t channel) const
{
    float bw = 0;
    cariboulite_radio_get_rx_bandwidth_flt(radioOf(channel), &bw);
    return bw;
}

std::vector<double> CaribouliteDual::listBandwidths(const int direction, const size_t channel) const
{
    return std::vector<double>{160e3, 200e3, 250e3, 320e3, 400e3, 500e3, 630e3, 800e3, 1000e3, 1250e3, 1600e3, 2000e3};
}

//======================================================== settings
SoapySDR::ArgInfoList CaribouliteDual::getSettingInfo(void) const
{
    SoapySDR::ArgInfoList l;
    SoapySDR::ArgInfo a;
    a.key = "settle_samples"; a.type = SoapySDR::ArgInfo::INT; a.value = std::to_string(cfg.settle_samples);
    a.description = "samples of the retuned channel dropped after the stale window"; l.push_back(a);
    a.key = "stale_margin_words"; a.value = std::to_string(cfg.stale_margin_words);
    a.description = "words added to the stale-sample bound of a retune"; l.push_back(a);
    a.key = "max_combined_sps"; a.type = SoapySDR::ArgInfo::FLOAT; a.value = "0";
    a.description = "cap on the sum of both channel rates (0 = default 4e6 or CARIBOULITE_DUAL_MAX_SPS)"; l.push_back(a);
    a.key = "dual_stats"; a.type = SoapySDR::ArgInfo::STRING; a.value = "";
    a.description = "read-only per-channel counters"; l.push_back(a);
    return l;
}

void CaribouliteDual::writeSetting(const std::string &key, const std::string &value)
{
    std::lock_guard<std::mutex> lock(mtx);
    if (key == "settle_samples") cfg.settle_samples = (uint32_t)std::stoul(value);
    else if (key == "stale_margin_words") cfg.stale_margin_words = (uint32_t)std::stoul(value);
    else if (key == "max_combined_sps") cfg.max_combined_sps = std::stod(value);
    else SoapySDR_logf(SOAPY_SDR_WARNING, "writeSetting: unknown key %s", key.c_str());
}

std::string CaribouliteDual::readSetting(const std::string &key) const
{
    if (key == "settle_samples") return std::to_string(cfg.settle_samples);
    if (key == "stale_margin_words") return std::to_string(cfg.stale_margin_words);
    if (key == "max_combined_sps") return std::to_string(cfg.max_combined_sps);
    if (key == "dual_stats")
    {
        cariboulite_dual_stats_st st;
        if (cariboulite_dual_get_stats_sys(sys, &st) != 0) return "active=0";
        std::ostringstream o;
        o << "active=1 words_total=" << st.words_total << " framing_errors=" << st.framing_errors
          << " resyncs=" << st.resyncs << " driver_missed_chunks=" << st.driver_missed_chunks;
        const char *names[2] = {"s1g", "hif"};
        for (int k = 0; k < 2; k++)
        {
            o << " " << names[k] << ".words=" << st.ch[k].words << " " << names[k] << ".delivered=" << st.ch[k].delivered
              << " " << names[k] << ".dropped_retune=" << st.ch[k].dropped_retune
              << " " << names[k] << ".last_drop=" << st.ch[k].last_drop
              << " " << names[k] << ".drop_active=" << (st.ch[k].drop_active ? 1 : 0)
              << " " << names[k] << ".retunes=" << st.ch[k].retunes
              << " " << names[k] << ".ring_overflow=" << st.ch[k].ring_overflow
              << " " << names[k] << ".fpga_overflow=" << st.ch[k].fpga_overflow
              << " " << names[k] << ".last_window_words=" << st.ch[k].last_window_words;
        }
        return o.str();
    }
    return "";
}
