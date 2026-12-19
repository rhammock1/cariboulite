#ifndef __CARIBOULITE_DUAL_MODEM_H__
#define __CARIBOULITE_DUAL_MODEM_H__

#include "at86rf215/at86rf215.h"
#include "at86rf215/at86rf215_radio.h"
#include "caribou_smi/caribou_dual_core.h"

#ifdef __cplusplus
extern "C" {
#endif

// RX09 for caribou_demux_ch_s1g, RX24 for caribou_demux_ch_hif; nothing else
int cariboulite_dual_modem_set_state(at86rf215_st *modem, caribou_demux_ch_en ch,
                                     caribou_dual_trx_state_en state);

// the hardware ops the dual retune uses on this board (cariboulite_dual.c)
struct sys_st_t;
void cariboulite_dual_hw_ops(struct sys_st_t *sys, caribou_dual_hw_ops_st *ops);

#ifdef __cplusplus
}
#endif

#endif
