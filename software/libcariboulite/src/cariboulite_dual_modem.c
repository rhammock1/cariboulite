// Channel -> transceiver mapping used by the dual-RX retune. Kept apart from
// cariboulite_dual.c so the unit tests can link it against at86rf215_radio.c
// with a logging SPI stub and check which RFn_CMD registers a retune writes.
#include "cariboulite_dual_modem.h"

int cariboulite_dual_modem_set_state(at86rf215_st *modem, caribou_demux_ch_en ch,
                                     caribou_dual_trx_state_en state)
{
    at86rf215_rf_channel_en rf = (ch == caribou_demux_ch_hif) ? at86rf215_rf_channel_2400mhz
                                                               : at86rf215_rf_channel_900mhz;
    at86rf215_radio_state_cmd_en cmd = (state == caribou_dual_trx_rx) ? at86rf215_radio_state_cmd_rx
                                                                      : at86rf215_radio_state_cmd_trx_off;
    at86rf215_radio_set_state(modem, rf, cmd);
    return 0;
}
