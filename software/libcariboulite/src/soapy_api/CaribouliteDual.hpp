#pragma once
/*
 * SoapySDR device for simultaneous dual-channel RX (firmware/docs/dual-rx.md).
 *
 * Enumerated as "channel=Dual" when the process runs with CARIBOULITE_FPGA=dual
 * (the library then loads the dual-RX gateware), or made explicitly with
 * "driver=Cariboulite,mode=dual". The single-channel S1G / HiF devices are
 * unchanged.
 *
 * RX channels: 0 = S1G (RX09), 1 = HiF (RX24). Each channel has its own
 * sample rate (the modem's RXDFE.SR); set rates before activating a stream.
 *
 * Streams: setupStream(SOAPY_SDR_RX, CS16 or CF32, {0, 1}) gives one stream
 * that fills two buffers per readStream (the same element count in each, so
 * use equal rates for it), or {0} / {1} for one channel each; two single-
 * channel streams can run at the same time and suit unequal rates.
 *
 * setFrequency on a channel while streaming is a dual retune: only that
 * channel is retuned, the other streams on without a gap, and stale samples
 * of the retuned channel are dropped (conservative bound). The dropped counts
 * and the other per-channel counters are readable with readSetting("dual_stats").
 *
 * Settings (writeSetting before activation): settle_samples,
 * stale_margin_words, max_combined_sps.
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Logger.h>
#include <SoapySDR/Formats.hpp>
#include <mutex>
#include <vector>
#include "cariboulite_setup.h"
#include "cariboulite_radio.h"
#include "cariboulite_dual.h"

class CaribouliteDual : public SoapySDR::Device
{
public:
    CaribouliteDual(const SoapySDR::Kwargs &args);
    virtual ~CaribouliteDual(void);

    std::string getDriverKey(void) const { return "Cariboulite"; }
    std::string getHardwareKey(void) const { return "Cariboulite Rev2.8 Dual RX"; }
    SoapySDR::Kwargs getHardwareInfo(void) const;

    size_t getNumChannels(const int direction) const { return direction == SOAPY_SDR_RX ? 2 : 0; }
    bool getFullDuplex(const int direction, const size_t channel) const { return false; }

    std::vector<std::string> getStreamFormats(const int direction, const size_t channel) const;
    std::string getNativeStreamFormat(const int direction, const size_t channel, double &fullScale) const;
    SoapySDR::Stream *setupStream(const int direction, const std::string &format,
                                  const std::vector<size_t> &channels = std::vector<size_t>(),
                                  const SoapySDR::Kwargs &args = SoapySDR::Kwargs());
    void closeStream(SoapySDR::Stream *stream);
    size_t getStreamMTU(SoapySDR::Stream *stream) const;
    int activateStream(SoapySDR::Stream *stream, const int flags = 0, const long long timeNs = 0, const size_t numElems = 0);
    int deactivateStream(SoapySDR::Stream *stream, const int flags = 0, const long long timeNs = 0);
    int readStream(SoapySDR::Stream *stream, void * const *buffs, const size_t numElems,
                   int &flags, long long &timeNs, const long timeoutUs = 100000);

    std::vector<std::string> listAntennas(const int direction, const size_t channel) const;
    void setAntenna(const int direction, const size_t channel, const std::string &name) {}
    std::string getAntenna(const int direction, const size_t channel) const;

    std::vector<std::string> listGains(const int direction, const size_t channel) const;
    void setGain(const int direction, const size_t channel, const double value);
    double getGain(const int direction, const size_t channel) const;
    SoapySDR::Range getGainRange(const int direction, const size_t channel) const;
    bool hasGainMode(const int direction, const size_t channel) const { return direction == SOAPY_SDR_RX; }
    void setGainMode(const int direction, const size_t channel, const bool automatic);
    bool getGainMode(const int direction, const size_t channel) const;

    void setFrequency(const int direction, const size_t channel, const std::string &name,
                      const double frequency, const SoapySDR::Kwargs &args = SoapySDR::Kwargs());
    double getFrequency(const int direction, const size_t channel, const std::string &name) const;
    std::vector<std::string> listFrequencies(const int direction, const size_t channel) const;
    SoapySDR::RangeList getFrequencyRange(const int direction, const size_t channel, const std::string &name) const;

    void setSampleRate(const int direction, const size_t channel, const double rate);
    double getSampleRate(const int direction, const size_t channel) const;
    std::vector<double> listSampleRates(const int direction, const size_t channel) const;

    void setBandwidth(const int direction, const size_t channel, const double bw);
    double getBandwidth(const int direction, const size_t channel) const;
    std::vector<double> listBandwidths(const int direction, const size_t channel) const;

    SoapySDR::ArgInfoList getSettingInfo(void) const;
    void writeSetting(const std::string &key, const std::string &value);
    std::string readSetting(const std::string &key) const;

private:
    cariboulite_radio_state_st *radioOf(const size_t channel) const;
    sys_st *sys;
    cariboulite_dual_config_st cfg;
    std::mutex mtx;
    int activeStreams;
};
