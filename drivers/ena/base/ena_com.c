/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include "ena_com.h"

/* Timeout in micro-sec */
#define ADMIN_CMD_TIMEOUT_US (3000000)

#define ENA_CTRL_MAJOR 0
#define ENA_CTRL_MINOR 0
#define ENA_CTRL_SUB_MINOR 1

#define MIN_ENA_CTRL_VER                                                       \
  (((ENA_CTRL_MAJOR) << (ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_SHIFT)) |   \
   ((ENA_CTRL_MINOR) << (ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_SHIFT)) |   \
   (ENA_CTRL_SUB_MINOR))

#define ENA_MAX_BACKOFF_DELAY_EXP 16U

#define ENA_MIN_ADMIN_POLL_US 100

#define ENA_MAX_ADMIN_POLL_US 5000

void ena_delay_exponential_backoff_us(u32 exp, u32 delay_us) {
  exp = ENA_MIN32(ENA_MAX_BACKOFF_DELAY_EXP, exp);
  delay_us = ENA_MAX32(ENA_MIN_ADMIN_POLL_US, delay_us);
  delay_us = ENA_MIN32(ENA_MAX_ADMIN_POLL_US, delay_us * (1U << exp));
  ENA_USLEEP(delay_us);
}

u32 ena_com_reg_bar_read32(struct ena_com_dev *ena_dev, u16 offset) {
  struct ena_com_mmio_read *mmio_read = &ena_dev->mmio_read;
  volatile struct ena_admin_ena_mmio_req_read_less_resp *read_resp =
      mmio_read->read_resp;
  u32 mmio_read_reg, ret, i;
  unsigned long flags = 0;
  u32 timeout = mmio_read->reg_read_to;

  ENA_MIGHT_SLEEP();

  if (timeout == 0)
    timeout = ENA_REG_READ_TIMEOUT;

  /* If readless is disabled, perform regular read */
  if (!mmio_read->readless_supported)
    return ENA_REG_READ32(ena_dev->bus, ena_dev->reg_bar + offset);

  ENA_SPINLOCK_LOCK(mmio_read->lock, flags);
  mmio_read->seq_num++;

  read_resp->req_id = mmio_read->seq_num + 0xDEAD;
  mmio_read_reg = ENA_FIELD_PREP(offset, ENA_REGS_MMIO_REG_READ_REG_OFF_MASK,
                                 ENA_REGS_MMIO_REG_READ_REG_OFF_SHIFT);
  mmio_read_reg |= mmio_read->seq_num & ENA_REGS_MMIO_REG_READ_REQ_ID_MASK;

  ENA_REG_WRITE32(ena_dev->bus, mmio_read_reg,
                  ena_dev->reg_bar + ENA_REGS_MMIO_REG_READ_OFF);

  for (i = 0; i < timeout; i++) {
    if (READ_ONCE16(read_resp->req_id) == mmio_read->seq_num)
      break;

    ENA_UDELAY(1);
  }

  if (unlikely(i == timeout)) {
    ena_trc_err(ena_dev,
                "Reading reg failed for timeout. expected: req id[%u] "
                "offset[%u] actual: req id[%u] offset[%u]\n",
                mmio_read->seq_num, offset, read_resp->req_id,
                read_resp->reg_off);
    ret = ENA_MMIO_READ_TIMEOUT;
    goto err;
  }

  if (unlikely(read_resp->reg_off != offset)) {
    ena_trc_err(ena_dev, "Read failure: wrong offset provided\n");
    ret = ENA_MMIO_READ_TIMEOUT;
  } else {
    ret = read_resp->reg_val;
  }
err:
  ENA_SPINLOCK_UNLOCK(mmio_read->lock, flags);

  return ret;
}

static int wait_for_reset_state(struct ena_com_dev *ena_dev, u32 timeout,
                                u16 exp_state) {
  u32 val, exp = 0;
  ena_time_t timeout_stamp;

  /* Convert timeout from resolution of 100ms to us resolution. */
  timeout_stamp = ENA_GET_SYSTEM_TIMEOUT(100 * 1000 * timeout);

  while (1) {
    val = ena_com_reg_bar_read32(ena_dev, ENA_REGS_DEV_STS_OFF);

    if (unlikely(val == ENA_MMIO_READ_TIMEOUT)) {
      ena_trc_err(ena_dev, "Reg read timeout occurred\n");
      return ENA_COM_TIMER_EXPIRED;
    }

    if ((val & ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK) == exp_state)
      return 0;

    if (unlikely(ENA_TIME_EXPIRE(timeout_stamp)))
      return ENA_COM_TIMER_EXPIRED;

    ena_delay_exponential_backoff_us(exp++, ena_dev->ena_min_poll_delay_us);
  }
}

int ena_com_get_dma_width(struct ena_com_dev *ena_dev) {
  u32 caps = ena_com_reg_bar_read32(ena_dev, ENA_REGS_CAPS_OFF);
  u32 width;

  if (unlikely(caps == ENA_MMIO_READ_TIMEOUT)) {
    ena_trc_err(ena_dev, "Reg read timeout occurred\n");
    return ENA_COM_TIMER_EXPIRED;
  }

  width = ENA_FIELD_GET(caps, ENA_REGS_CAPS_DMA_ADDR_WIDTH_MASK,
                        ENA_REGS_CAPS_DMA_ADDR_WIDTH_SHIFT);

  ena_trc_dbg(ena_dev, "ENA dma width: %d\n", width);

  if (unlikely(width < 32 || width > ENA_MAX_PHYS_ADDR_SIZE_BITS)) {
    ena_trc_err(ena_dev, "DMA width illegal value: %d\n", width);
    return ENA_COM_INVAL;
  }

  ena_dev->dma_addr_bits = width;

  return width;
}

int ena_com_validate_version(struct ena_com_dev *ena_dev) {
  u32 ver;
  u32 ctrl_ver;
  u32 ctrl_ver_masked;

  /* Make sure the ENA version and the controller version are at least
   * as the driver expects
   */
  ver = ena_com_reg_bar_read32(ena_dev, ENA_REGS_VERSION_OFF);
  ctrl_ver = ena_com_reg_bar_read32(ena_dev, ENA_REGS_CONTROLLER_VERSION_OFF);

  if (unlikely((ver == ENA_MMIO_READ_TIMEOUT) ||
               (ctrl_ver == ENA_MMIO_READ_TIMEOUT))) {
    ena_trc_err(ena_dev, "Reg read timeout occurred\n");
    return ENA_COM_TIMER_EXPIRED;
  }

  ena_trc_info(
      ena_dev, "ENA device version: %d.%d\n",
      ENA_FIELD_GET(ver, ENA_REGS_VERSION_MAJOR_VERSION_MASK,
                    ENA_REGS_VERSION_MAJOR_VERSION_SHIFT),
      ENA_FIELD_GET(ver, ENA_REGS_VERSION_MINOR_VERSION_MASK, ENA_ZERO_SHIFT));

  ena_trc_info(
      ena_dev, "ENA controller version: %d.%d.%d implementation version %d\n",
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_MASK,
                    ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_SHIFT),
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_MASK,
                    ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_SHIFT),
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_SUBMINOR_VERSION_MASK,
                    ENA_ZERO_SHIFT),
      ENA_FIELD_GET(ctrl_ver, ENA_REGS_CONTROLLER_VERSION_IMPL_ID_MASK,
                    ENA_REGS_CONTROLLER_VERSION_IMPL_ID_SHIFT));

  ctrl_ver_masked =
      (ctrl_ver & ENA_REGS_CONTROLLER_VERSION_MAJOR_VERSION_MASK) |
      (ctrl_ver & ENA_REGS_CONTROLLER_VERSION_MINOR_VERSION_MASK) |
      (ctrl_ver & ENA_REGS_CONTROLLER_VERSION_SUBMINOR_VERSION_MASK);

  /* Validate the ctrl version without the implementation ID */
  if (ctrl_ver_masked < MIN_ENA_CTRL_VER) {
    ena_trc_err(ena_dev, "ENA ctrl version is lower than the minimal ctrl "
                         "version the driver supports\n");
    return -1;
  }

  return 0;
}

int ena_com_mmio_reg_read_request_init(struct ena_com_dev *ena_dev) {
  struct ena_com_mmio_read *mmio_read = &ena_dev->mmio_read;

  ENA_SPINLOCK_INIT(mmio_read->lock);
  ENA_MEM_ALLOC_COHERENT(ena_dev->dmadev, sizeof(*mmio_read->read_resp),
                         mmio_read->read_resp, mmio_read->read_resp_dma_addr,
                         mmio_read->read_resp_mem_handle);
  if (unlikely(!mmio_read->read_resp))
    goto err;

  ena_com_mmio_reg_read_request_write_dev_addr(ena_dev);

  mmio_read->read_resp->req_id = 0x0;
  mmio_read->seq_num = 0x0;
  mmio_read->readless_supported = true;

  return 0;

err:
  ENA_SPINLOCK_DESTROY(mmio_read->lock);
  return ENA_COM_NO_MEM;
}

void ena_com_set_mmio_read_mode(struct ena_com_dev *ena_dev,
                                bool readless_supported) {
  struct ena_com_mmio_read *mmio_read = &ena_dev->mmio_read;

  mmio_read->readless_supported = readless_supported;
}

void ena_com_mmio_reg_read_request_destroy(struct ena_com_dev *ena_dev) {
  struct ena_com_mmio_read *mmio_read = &ena_dev->mmio_read;

  ENA_REG_WRITE32(ena_dev->bus, 0x0,
                  ena_dev->reg_bar + ENA_REGS_MMIO_RESP_LO_OFF);
  ENA_REG_WRITE32(ena_dev->bus, 0x0,
                  ena_dev->reg_bar + ENA_REGS_MMIO_RESP_HI_OFF);

  ENA_MEM_FREE_COHERENT(ena_dev->dmadev, sizeof(*mmio_read->read_resp),
                        mmio_read->read_resp, mmio_read->read_resp_dma_addr,
                        mmio_read->read_resp_mem_handle);

  mmio_read->read_resp = NULL;
  ENA_SPINLOCK_DESTROY(mmio_read->lock);
}

void ena_com_mmio_reg_read_request_write_dev_addr(struct ena_com_dev *ena_dev) {
  struct ena_com_mmio_read *mmio_read = &ena_dev->mmio_read;
  u32 addr_low, addr_high;

  addr_low = ENA_DMA_ADDR_TO_UINT32_LOW(mmio_read->read_resp_dma_addr);
  addr_high = ENA_DMA_ADDR_TO_UINT32_HIGH(mmio_read->read_resp_dma_addr);

  ENA_REG_WRITE32(ena_dev->bus, addr_low,
                  ena_dev->reg_bar + ENA_REGS_MMIO_RESP_LO_OFF);
  ENA_REG_WRITE32(ena_dev->bus, addr_high,
                  ena_dev->reg_bar + ENA_REGS_MMIO_RESP_HI_OFF);
}

int ena_com_dev_reset(struct ena_com_dev *ena_dev,
                      enum ena_regs_reset_reason_types reset_reason) {
  u32 reset_reason_msb, reset_reason_lsb;
  u32 stat, timeout, cap, reset_val;
  int rc;

  stat = ena_com_reg_bar_read32(ena_dev, ENA_REGS_DEV_STS_OFF);
  cap = ena_com_reg_bar_read32(ena_dev, ENA_REGS_CAPS_OFF);

  if (unlikely((stat == ENA_MMIO_READ_TIMEOUT) ||
               (cap == ENA_MMIO_READ_TIMEOUT))) {
    ena_trc_err(ena_dev, "Reg read32 timeout occurred\n");
    return ENA_COM_TIMER_EXPIRED;
  }

  if ((stat & ENA_REGS_DEV_STS_READY_MASK) == 0) {
    ena_trc_err(ena_dev, "Device isn't ready, can't reset device\n");
    return ENA_COM_INVAL;
  }

  timeout = ENA_FIELD_GET(cap, ENA_REGS_CAPS_RESET_TIMEOUT_MASK,
                          ENA_REGS_CAPS_RESET_TIMEOUT_SHIFT);
  if (timeout == 0) {
    ena_trc_err(ena_dev, "Invalid timeout value\n");
    return ENA_COM_INVAL;
  }

  /* start reset */
  reset_val = ENA_REGS_DEV_CTL_DEV_RESET_MASK;

  /* For backward compatibility, device will interpret
   * bits 24-27 as MSB, bits 28-31 as LSB
   */
  reset_reason_lsb = ENA_FIELD_GET(reset_reason, ENA_RESET_REASON_LSB_MASK,
                                   ENA_RESET_REASON_LSB_OFFSET);

  reset_reason_msb = ENA_FIELD_GET(reset_reason, ENA_RESET_REASON_MSB_MASK,
                                   ENA_RESET_REASON_MSB_OFFSET);

  reset_val |= reset_reason_lsb << ENA_REGS_DEV_CTL_RESET_REASON_SHIFT;

  if (ena_com_get_cap(ena_dev, ENA_ADMIN_EXTENDED_RESET_REASONS))
    reset_val |= reset_reason_msb << ENA_REGS_DEV_CTL_RESET_REASON_EXT_SHIFT;
  else if (reset_reason_msb) {
    /* In case the device does not support intended
     * extended reset reason fallback to generic
     */
    reset_val = ENA_REGS_DEV_CTL_DEV_RESET_MASK;
    reset_val |= ENA_FIELD_PREP(ENA_REGS_RESET_GENERIC,
                                ENA_REGS_DEV_CTL_RESET_REASON_MASK,
                                ENA_REGS_DEV_CTL_RESET_REASON_SHIFT);
  }
  ENA_REG_WRITE32(ena_dev->bus, reset_val,
                  ena_dev->reg_bar + ENA_REGS_DEV_CTL_OFF);

  /* Write again the MMIO read request address */
  ena_com_mmio_reg_read_request_write_dev_addr(ena_dev);

  rc = wait_for_reset_state(ena_dev, timeout,
                            ENA_REGS_DEV_STS_RESET_IN_PROGRESS_MASK);
  if (unlikely(rc)) {
    ena_trc_err(ena_dev, "Reset indication didn't turn on\n");
    return rc;
  }

  /* reset done */
  ENA_REG_WRITE32(ena_dev->bus, 0, ena_dev->reg_bar + ENA_REGS_DEV_CTL_OFF);
  rc = wait_for_reset_state(ena_dev, timeout, 0);
  if (unlikely(rc)) {
    ena_trc_err(ena_dev, "Reset indication didn't turn off\n");
    return rc;
  }

  timeout = ENA_FIELD_GET(cap, ENA_REGS_CAPS_ADMIN_CMD_TO_MASK,
                          ENA_REGS_CAPS_ADMIN_CMD_TO_SHIFT);
  if (timeout)
    /* the resolution of timeout reg is 100ms */
    ena_dev->admin_queue.completion_timeout = timeout * 100000;
  else
    ena_dev->admin_queue.completion_timeout = ADMIN_CMD_TIMEOUT_US;

  return 0;
}
