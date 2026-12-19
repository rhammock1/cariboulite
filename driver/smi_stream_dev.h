/**
 * Declarations and definitions for Broadcom's Secondary Memory Interface
 *
 * Written by David Michaeli <cariboulabs.co@gmail.com>
 * Copyright (c) 2021, CaribouLabs.co
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions, and the following disclaimer,
 *    without modification.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. The names of the above-listed copyright holders may not be used
 *    to endorse or promote products derived from this software without
 *    specific prior written permission.
 *
 * ALTERNATIVELY, this software may be distributed under the terms of the
 * GNU General Public License ("GPL") version 2, as published by the Free
 * Software Foundation.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
 * IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef _SMI_STREAM_DEV_H_
#define _SMI_STREAM_DEV_H_

#include <linux/ioctl.h>

#ifndef __KERNEL__
	#include <stdint.h>
	#include <stdbool.h>
#else
	#define BCM2835_SMI_IMPLEMENTATION
	#include <linux/broadcom/bcm2835_smi.h>
#endif

#define DEVICE_NAME "smi-stream-dev"
#define DRIVER_NAME "smi-stream-dev"
#define DEVICE_MINOR 0

typedef enum
{
	smi_stream_dir_smi_to_device = 0,		// device data-bus is highZ (TX)
	smi_stream_dir_device_to_smi = 1,		// device data-bus is push-pull (RX)
} smi_stream_direction_en;

typedef enum
{
	smi_stream_channel_0 = 0,
	smi_stream_channel_1 = 1,
	smi_stream_channel_max,
} smi_stream_channel_en;

typedef enum
{
    smi_stream_idle = 0,
    smi_stream_rx_channel_0 = 1,
    smi_stream_rx_channel_1 = 2,
    smi_stream_tx_channel = 3,
    // dual-RX gateware (firmware DUAL_RX): both RX channels interleaved in one
    // stream, tagged per word in bit 0. Same SMI address as rx_channel_0; the
    // FPGA selects dual mode over SPI, not over the SMI address lines.
    smi_stream_rx_both = 4,
    smi_stream_state_max,
} smi_stream_state_en;

// SMI_STREAM_IOC_GET_VERSION: (major << 16) | minor. Feature bits below are
// present from the given version on. Drivers older than 1.1 do not know the
// ioctl and return -ENOTTY.
// 1.2 appended dma_pending, dma_pending_valid and read_chunk to
// struct smi_stream_rx_fifo_info (the ioctl copies the whole struct: user
// space must pass the 1.2 layout to a 1.2 driver).
#define SMI_STREAM_DRIVER_VERSION              ((1 << 16) | 2)
#define SMI_STREAM_DRIVER_FEAT_RX_BOTH         (1 << 0)
#define SMI_STREAM_DRIVER_FEAT_RX_FIFO_LEN     (1 << 1)
#define SMI_STREAM_DRIVER_FEAT_RX_DMA_PENDING  (1 << 2)

struct smi_stream_version
{
	uint32_t version;           // SMI_STREAM_DRIVER_VERSION
	uint32_t features;          // SMI_STREAM_DRIVER_FEAT_*
};

// SMI_STREAM_IOC_GET_RX_FIFO_LEN: RX data that has been taken off the SMI bus
// but not yet read by user space. Every count is in bytes.
struct smi_stream_rx_fifo_info
{
	uint32_t kfifo_len;         // bytes in the rx kfifo, ready to read()
	uint32_t kfifo_size;        // capacity of the rx kfifo
	uint32_t dma_chunk;         // bytes per DMA period (one kfifo_in per callback)
	uint32_t dma_periods;       // periods in the cyclic DMA buffer
	uint32_t dma_residue;       // dmaengine residue of the cyclic transfer (bytes to the buffer end)
	uint32_t dma_residue_valid; // 1 if dma_residue came from dmaengine_tx_status
	uint32_t missed_chunks;     // chunks dropped because the kfifo was full (since start)
	uint32_t state;             // smi_stream_state_en
	// Bytes the DMA has written to the bounce buffer that are not in the
	// kfifo yet: completed periods whose callback has not copied them (or is
	// copying them) plus the partial current period. Sampled so that
	// kfifo_len + dma_pending covers every byte taken off the SMI bus by the
	// end of the ioctl. Valid only with a valid residue.
	uint32_t dma_pending;
	uint32_t dma_pending_valid;
	uint32_t read_chunk;        // periods handled by the read callback (since start)
};

#ifdef __KERNEL__
struct bcm2835_smi_instance {
	struct device *dev;
	struct smi_settings settings;

	__iomem void *smi_regs_ptr;
	dma_addr_t smi_regs_busaddr;

	struct dma_chan *dma_chan;
	struct dma_slave_config dma_config;

	struct bcm2835_smi_bounce_info bounce;

	struct scatterlist buffer_sgl;

	struct clk *clk;

	/* Sometimes we are called into in an atomic context (e.g. by
	   JFFS2 + MTD) so we can't use a mutex */
	spinlock_t transaction_lock;
};
#endif // __KERNEL__

// Expansion of ioctls
#define SMI_STREAM_IOC_GET_NATIVE_BUF_SIZE	 	_IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+1))
#define SMI_STREAM_IOC_SET_STREAM_STATUS	 	_IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+2))
#define SMI_STREAM_IOC_SET_STREAM_IN_CHANNEL 	_IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+3))
#define SMI_STREAM_IOC_SET_FIFO_MULT 	        _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+4))
#define SMI_STREAM_IOC_SET_ADDR_DIR_OFFSET 	    _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+5))
#define SMI_STREAM_IOC_SET_ADDR_CH_OFFSET 	    _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+6))
#define SMI_STREAM_IOC_GET_FIFO_MULT 	        _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+7))
#define SMI_STREAM_IOC_GET_ADDR_DIR_OFFSET 	    _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+8))
#define SMI_STREAM_IOC_GET_ADDR_CH_OFFSET 	    _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+9))
#define SMI_STREAM_IOC_FLUSH_FIFO 	            _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+10))
#define SMI_STREAM_IOC_GET_VERSION 	            _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+11))
#define SMI_STREAM_IOC_GET_RX_FIFO_LEN 	        _IO(BCM2835_SMI_IOC_MAGIC,(BCM2835_SMI_IOC_MAX+12))


#endif /* _SMI_STREAM_DEV_H_ */
