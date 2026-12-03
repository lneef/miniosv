/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

/* The device struct of the base driver, its registers and the reset. The admin
 * queue is in ena_admin.h, which this header includes. The event queue is C++
 * (../ena_aenq.hh).
 */

#ifndef ENA_COM
#define ENA_COM

#include "ena_plat.h"

#include "ena_admin.h"

#define ENA_MAX_PHYS_ADDR_SIZE_BITS 48

/* Unit in usec */
#define ENA_REG_READ_TIMEOUT 200000

/* What ena_com_reg_bar_read32 returns on a timeout */
#define ENA_MMIO_READ_TIMEOUT 0xFFFFFFFF

#define ENA_DMA_ADDR_TO_UINT32_LOW(x) ((u32)((u64)(x)))
#define ENA_DMA_ADDR_TO_UINT32_HIGH(x) ((u32)(((u64)(x)) >> 32))

/* Macros used to extract LSB/MSB from the
 * enums defining the reset reasons
 */
#define ENA_RESET_REASON_LSB_OFFSET 0
#define ENA_RESET_REASON_LSB_MASK 0xf
#define ENA_RESET_REASON_MSB_OFFSET 4
#define ENA_RESET_REASON_MSB_MASK 0xf0

struct ena_com_mmio_read {
  struct ena_admin_ena_mmio_req_read_less_resp *read_resp;
  dma_addr_t read_resp_dma_addr;
  ena_mem_handle_t read_resp_mem_handle;
  u32 reg_read_to; /* in us */
  u16 seq_num;
  bool readless_supported;
  /* spin lock to ensure a single outstanding read */
  ena_spinlock_t lock;
};

/* Each ena_dev is a PCI function. */
struct ena_com_dev {
  struct ena_com_admin_queue admin_queue;
  u8 __iomem *reg_bar;
  void *dmadev;
  void *bus;

  u32 ena_min_poll_delay_us;
  /* How long an admin command may take, set by ena_com_dev_reset. */
  u32 admin_timeout_us;

  struct ena_com_mmio_read mmio_read;

  u32 supported_features;
  u32 capabilities;
  u32 dma_addr_bits;
};

/*****************************************************************************/
/*****************************************************************************/
#if defined(__cplusplus)
extern "C" {
#endif

/* ena_com_mmio_reg_read_request_init - Init the mmio reg read mechanism
 * @ena_dev: ENA communication layer struct
 *
 * Initialize the register read mechanism.
 *
 * @note: This method must be the first stage in the initialization sequence.
 *
 * @return - 0 on success, negative value on failure.
 */
int ena_com_mmio_reg_read_request_init(struct ena_com_dev *ena_dev);

/* ena_com_set_mmio_read_mode - Enable/disable the indirect mmio reg read
 * mechanism
 * @ena_dev: ENA communication layer struct
 * @readless_supported: readless mode (enable/disable)
 */
void ena_com_set_mmio_read_mode(struct ena_com_dev *ena_dev,
                                bool readless_supported);

/* ena_com_mmio_reg_read_request_write_dev_addr - Write the mmio reg read return
 * value physical address.
 * @ena_dev: ENA communication layer struct
 */
void ena_com_mmio_reg_read_request_write_dev_addr(struct ena_com_dev *ena_dev);

/* ena_com_mmio_reg_read_request_destroy - Destroy the mmio reg read mechanism
 * @ena_dev: ENA communication layer struct
 */
void ena_com_mmio_reg_read_request_destroy(struct ena_com_dev *ena_dev);

/* ena_com_reg_bar_read32 - Read a device register
 * @ena_dev: ENA communication layer struct
 * @offset: the register's offset in the register BAR
 *
 * This method read the hardware device register through posting writes
 * and waiting for response
 *
 * @return - the register's value, ENA_MMIO_READ_TIMEOUT on timeout.
 */
u32 ena_com_reg_bar_read32(struct ena_com_dev *ena_dev, u16 offset);

/* ena_delay_exponential_backoff_us - Sleep between two polls of the device
 * @exp: how many polls preceded this one; the delay doubles with each
 * @delay_us: the delay of the first poll
 *
 * The delay stays between ENA_MIN_ADMIN_POLL_US and ENA_MAX_ADMIN_POLL_US.
 */
void ena_delay_exponential_backoff_us(u32 exp, u32 delay_us);

/* ena_com_dev_reset - Perform device FLR to the device.
 * @ena_dev: ENA communication layer struct
 * @reset_reason: Specify what is the trigger for the reset in case of an error.
 *
 * @return - 0 on success, negative value on failure.
 */
int ena_com_dev_reset(struct ena_com_dev *ena_dev,
                      enum ena_regs_reset_reason_types reset_reason);

/* ena_com_validate_version - Validate the device parameters
 * @ena_dev: ENA communication layer struct
 *
 * This method verifies the device parameters are the same as the saved
 * parameters in ena_dev.
 * This method is useful after device reset, to validate the device mac address
 * and the device offloads are the same as before the reset.
 *
 * @return - 0 on success negative value otherwise.
 */
int ena_com_validate_version(struct ena_com_dev *ena_dev);

/* ena_com_get_dma_width - Retrieve physical dma address width the device
 * supports.
 * @ena_dev: ENA communication layer struct
 *
 * Retrieve the maximum physical address bits the device can handle.
 *
 * @return: > 0 on Success and negative value otherwise.
 */
int ena_com_get_dma_width(struct ena_com_dev *ena_dev);

/* ena_com_get_cap - query whether device supports a capability.
 * @ena_dev: ENA communication layer struct
 * @cap_id: enum value representing the capability
 *
 * @return - true if capability is supported or false otherwise
 */
static inline bool ena_com_get_cap(struct ena_com_dev *ena_dev,
                                   enum ena_admin_aq_caps_id cap_id) {
  return !!(ena_dev->capabilities & BIT(cap_id));
}

#if defined(__cplusplus)
}
#endif /* __cplusplus */
#endif /* !(ENA_COM) */
