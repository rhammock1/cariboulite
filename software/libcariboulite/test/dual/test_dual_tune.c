/*
 * Real-tune SPI log: a dual-RX HiF retune through the production code path
 * (cariboulite_dual_hw_ops -> caribou_dual_core_retune -> cariboulite_dual_modem
 * and cariboulite_radio_tune_only -> at86rf215 / rffc507x / caribou_fpga), with
 * io_utils_spi_transmit stubbed to log every SPI transaction per chip.
 *
 * Full board (6 GHz version), HiF frequencies in all three conversion regions
 * (up-conversion, 2.4 GHz bypass, down-conversion), several sweeps. Checks:
 *  - no modem access outside RF24 (0x02xx): no RF09 (0x01xx), no common
 *    (0x00xx, e.g. RF_CLKO / RF_IQIFC) and no baseband register access, once
 *    RF_CLKO holds its dual-mode value (32 MHz, set at init);
 *  - RF24_CMD sees TRXOFF and RX for every retune;
 *  - the mixer and the FPGA io_ctrl (HiF front end) are the only other chips
 *    accessed; the FPGA SMI-control module (channel, direction, dual) is not.
 *  - before the cache knows RF_CLKO, the first retune writes it once (32 MHz);
 *    the same after a modem reset that followed the cached write.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cariboulite_internal.h"
#include "zf_log/zf_log.h"
#include "at86rf215/at86rf215.h"
void at86rf215_chip_reset_with_spi(at86rf215_st* dev);   // (not in at86rf215.h)
#include "cariboulite_dual_modem.h"
#include "caribou_smi/caribou_dual_core.h"

#define H_MODEM 1
#define H_MIXER 2
#define H_FPGA  3

typedef struct { int handle; uint8_t b0, b1, b2; int write; uint16_t addr; } spi_rec;
static spi_rec spi_log[1 << 16];
static int spi_n = 0;

// Minimal AT86RF215 register model: writes are stored, reads return the
// stored value, RFn_STATE follows RFn_CMD (TXPREP/RX/TRXOFF settle at once)
// and RFn_PLL reports lock. The mixer and the FPGA answer 0xFF to reads (the
// RFFC507x readback then shows PLL lock).
static uint8_t modem_regs[0x4000];

static void modem_access(const unsigned char *tx, unsigned char *rx, size_t length)
{
    if (length < 3) return;
    uint16_t a = (uint16_t)(((tx[0] & 0x3F) << 8) | tx[1]);
    int wr = (tx[0] & 0x80) != 0;
    for (size_t i = 2; i < length; i++, a = (a + 1) & 0x3FFF)
    {
        if (wr)
        {
            modem_regs[a] = tx[i];
            if (a == 0x0103 || a == 0x0203) modem_regs[a - 1] = tx[i] & 0x7;   // STATE <= CMD
        }
        else if (rx)
        {
            uint8_t v = modem_regs[a];
            if (a == 0x0121 || a == 0x0221) v |= 0x02;                       // PLL locked
            rx[i] = v;
        }
    }
}

int io_utils_spi_transmit(io_utils_spi_st *dev, int chip_handle, const unsigned char *tx, unsigned char *rx,
                          size_t length, io_utils_spi_dir_en dir)
{
    (void)dev;
    // the mixer read path passes a 1-byte tx buffer with the rx length
    size_t txlen = (chip_handle == H_MIXER && dir == io_utils_spi_read) ? 1 : length;
    if (spi_n < (1 << 16))
    {
        spi_rec r = { chip_handle, tx[0], txlen > 1 ? tx[1] : 0, txlen > 2 ? tx[2] : 0, 0, 0 };
        if (chip_handle == H_MODEM)
        {
            r.write = (tx[0] & 0x80) != 0;
            r.addr = (uint16_t)(((tx[0] & 0x3F) << 8) | tx[1]);
        }
        spi_log[spi_n++] = r;
    }
    if (chip_handle == H_MODEM) modem_access(tx, rx, length);
    else if (rx) memset(rx, 0xFF, length);
    return 0;   // io_utils_spi_transmit returns 0 on success
}
int io_utils_spi_add_chip(io_utils_spi_st *dev, int cs_pin, int speed, int swap_mi_mo, int mode,
                          io_utils_spi_chip_type_en chip_type, io_utils_hard_spi_st *hard_dev) { return 0; }
int io_utils_spi_remove_chip(io_utils_spi_st *dev, int chip_handle) { return 0; }
void io_utils_usleep(int usec) { (void)usec; }
void io_utils_set_gpio_mode(int gpio, io_utils_alt_en mode) { }
void io_utils_setup_gpio(int gpio, io_utils_dir_en direction, io_utils_pull_en pud) { }
int io_utils_setup_interrupt(int gpio, gpioAlertFuncEx_t cb, void *context) { return 0; }
void io_utils_write_gpio(int gpio, int value) { }
void io_utils_write_gpio_with_wait(int gpio, int value, int nopcnt) { }
int caribou_prog_init(caribou_prog_st *dev, io_utils_spi_st *io_spi) { return 0; }
int caribou_prog_release(caribou_prog_st *dev) { return 0; }
int caribou_prog_configure(caribou_prog_st *dev, char *bitfilename) { return 0; }
int caribou_prog_configure_from_buffer(caribou_prog_st *dev, uint8_t *buffer, uint32_t buffer_size) { return 0; }

static sys_st sys;
static io_utils_spi_st spi;

static void setup(void)
{
    memset(&sys, 0, sizeof(sys));
    memset(modem_regs, 0, sizeof(modem_regs));
    sys.board_info.numeric_product_id = system_type_cariboulite_full;
    sys.modem.io_spi = &spi; sys.modem.io_spi_handle = H_MODEM; sys.modem.initialized = 1;
    sys.mixer.io_spi = &spi; sys.mixer.io_spi_handle = H_MIXER; sys.mixer.initialized = 1;
    sys.fpga.io_spi = &spi; sys.fpga.io_spi_handle = H_FPGA; sys.fpga.initialized = 1;
    sys.radio_low.sys = &sys; sys.radio_low.type = cariboulite_channel_s1g;
    sys.radio_high.sys = &sys; sys.radio_high.type = cariboulite_channel_hif;
    sys.radio_high.channel_direction = cariboulite_channel_dir_rx;
    sys.radio_low.channel_direction = cariboulite_channel_dir_rx;
    // dual RX active (tune_only only tests the pointer)
    sys.dual = (struct cariboulite_dual_st_t *)&sys;
}

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void run(const char *title, int clko_known, int reset_after_write)
{
    caribou_dual_core_st core;
    caribou_dual_hw_ops_st ops;
    const double freqs[] = { 1.0e9, 2.45e9, 4.0e9, 300e6, 2.41e9, 5.8e9, 2.48e9, 900e6 };
    const int nf = sizeof(freqs) / sizeof(freqs[0]);
    const int sweeps = 3;

    setup();
    sys.ext_ref_clko_applied = clko_known ? (int)cariboulite_ext_ref_32mhz + 1 : 0;
    // a modem reset after the cached write makes RF_CLKO unknown again
    if (reset_after_write) at86rf215_chip_reset_with_spi(&sys.modem);
    cariboulite_dual_hw_ops(&sys, &ops);
    caribou_dual_core_init(&core, 1024, &ops);
    spi_n = 0;      // (the reset's own RF_RST write is not counted)

    int fails = 0;
    for (int s = 0; s < sweeps; s++)
        for (int k = 0; k < nf; k++)
        {
            double f = freqs[k];
            if (caribou_dual_core_retune(&core, caribou_demux_ch_hif, &f, 0, NULL) != 0) fails++;
        }

    int rf09 = 0, common = 0, bbc = 0, clko_w = 0, cmd_off = 0, cmd_rx = 0, rf24 = 0, mixer = 0, fpga = 0, fpga_smi = 0;
    for (int i = 0; i < spi_n; i++)
    {
        spi_rec *r = &spi_log[i];
        if (r->handle == H_MODEM)
        {
            if (r->addr >= 0x0200 && r->addr <= 0x02FF)
            {
                rf24++;
                if (r->write && r->addr == 0x0203 && r->b2 == 0x2) cmd_off++;
                if (r->write && r->addr == 0x0203 && r->b2 == 0x5) cmd_rx++;
            }
            else if (r->addr >= 0x0100 && r->addr <= 0x01FF) { rf09++; printf("  RF09 %c 0x%04X\n", r->write ? 'W' : 'R', r->addr); }
            else if (r->addr < 0x0100)
            {
                common++;
                if (r->write && r->addr == 0x0007) clko_w++;
                printf("  common %c 0x%04X = 0x%02X\n", r->write ? 'W' : 'R', r->addr, r->b2);
            }
            else { bbc++; printf("  baseband %c 0x%04X\n", r->write ? 'W' : 'R', r->addr); }
        }
        else if (r->handle == H_MIXER) mixer++;
        else if (r->handle == H_FPGA)
        {
            fpga++;
            int mid = (r->b0 >> 5) & 0x3;       // opcode: [7] rw, [6:5] module, [4:0] ioc
            if (mid == 2) fpga_smi++;
        }
    }
    int retunes = sweeps * nf;
    printf("%s: %d HiF retunes (%d failed), %d SPI transactions\n", title, retunes, fails, spi_n);
    printf("  modem: RF24 %d (CMD TRXOFF %d, RX %d), RF09 %d, common %d (RF_CLKO writes %d), baseband %d\n",
           rf24, cmd_off, cmd_rx, rf09, common, clko_w, bbc);
    printf("  mixer %d, FPGA %d (SMI-control module %d)\n", mixer, fpga, fpga_smi);
    CHECK(fails == 0, "retunes failed");
    CHECK(rf09 == 0 && bbc == 0, "RF09/baseband access");
    CHECK(cmd_off >= retunes && cmd_rx == retunes, "RF24_CMD TRXOFF/RX per retune");
    CHECK(fpga_smi == 0, "FPGA SMI-control access");
    if (clko_known && !reset_after_write) CHECK(common == 0, "common register access with RF_CLKO known");
    else CHECK(common == 1 && clko_w == 1, "exactly one RF_CLKO write when unknown");
    caribou_dual_core_free(&core);
}

int main(void)
{
    zf_log_set_output_level(ZF_LOG_WARN);   // the tune path logs every step at DEBUG
    run("RF_CLKO known (32 MHz from init)", 1, 0);
    run("RF_CLKO unknown", 0, 0);
    run("RF_CLKO known, then a modem reset", 1, 1);
    printf("%s (%d failures)\n", g_fail ? "RESULT: FAIL" : "RESULT: PASS", g_fail);
    return g_fail ? 1 : 0;
}
