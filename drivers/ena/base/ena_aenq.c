/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include "ena_com.h"

#define ENA_ASYNC_QUEUE_DEPTH 16

int ena_com_aenq_init(struct ena_com_dev *ena_dev,
                      struct ena_aenq_handlers *aenq_handlers) {
  struct ena_com_aenq *aenq = &ena_dev->aenq;
  u32 addr_low, addr_high, aenq_caps;
  u16 size;

  ena_dev->aenq.q_depth = ENA_ASYNC_QUEUE_DEPTH;
  size = ADMIN_AENQ_SIZE(ENA_ASYNC_QUEUE_DEPTH);
  ENA_MEM_ALLOC_COHERENT(ena_dev->dmadev, size, aenq->entries, aenq->dma_addr,
                         aenq->mem_handle);

  if (unlikely(!aenq->entries)) {
    ena_trc_err(ena_dev, "Memory allocation failed\n");
    return ENA_COM_NO_MEM;
  }

  aenq->head = aenq->q_depth;
  aenq->phase = 1;

  addr_low = ENA_DMA_ADDR_TO_UINT32_LOW(aenq->dma_addr);
  addr_high = ENA_DMA_ADDR_TO_UINT32_HIGH(aenq->dma_addr);

  ENA_REG_WRITE32(ena_dev->bus, addr_low,
                  ena_dev->reg_bar + ENA_REGS_AENQ_BASE_LO_OFF);
  ENA_REG_WRITE32(ena_dev->bus, addr_high,
                  ena_dev->reg_bar + ENA_REGS_AENQ_BASE_HI_OFF);

  aenq_caps = 0;
  aenq_caps |=
      ENA_FIELD_PREP(ena_dev->aenq.q_depth, ENA_REGS_AENQ_CAPS_AENQ_DEPTH_MASK,
                     ENA_ZERO_SHIFT);

  aenq_caps |= ENA_FIELD_PREP(sizeof(struct ena_admin_aenq_entry),
                              ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_MASK,
                              ENA_REGS_AENQ_CAPS_AENQ_ENTRY_SIZE_SHIFT);
  ENA_REG_WRITE32(ena_dev->bus, aenq_caps,
                  ena_dev->reg_bar + ENA_REGS_AENQ_CAPS_OFF);

  if (unlikely(!aenq_handlers)) {
    ena_trc_err(ena_dev, "AENQ handlers pointer is NULL\n");
    ena_com_aenq_destroy(ena_dev);
    return ENA_COM_INVAL;
  }

  aenq->aenq_handlers = aenq_handlers;

  return 0;
}

void ena_com_aenq_destroy(struct ena_com_dev *ena_dev) {
  struct ena_com_aenq *aenq = &ena_dev->aenq;
  u16 size = ADMIN_AENQ_SIZE(aenq->q_depth);

  if (aenq->entries)
    ENA_MEM_FREE_COHERENT(ena_dev->dmadev, size, aenq->entries, aenq->dma_addr,
                          aenq->mem_handle);
  aenq->entries = NULL;
}

void ena_com_admin_aenq_enable(struct ena_com_dev *ena_dev) {
  u16 depth = ena_dev->aenq.q_depth;

  ENA_WARN(ena_dev->aenq.head != depth, ena_dev, "Invalid AENQ state\n");

  /* Init head_db to mark that all entries in the queue
   * are initially available
   */
  ENA_REG_WRITE32(ena_dev->bus, depth,
                  ena_dev->reg_bar + ENA_REGS_AENQ_HEAD_DB_OFF);
}

int ena_com_set_aenq_config(struct ena_com_dev *ena_dev, u32 groups_flag) {
  struct ena_com_admin_queue *admin_queue;
  struct ena_admin_set_feat_cmd cmd;
  struct ena_admin_set_feat_resp resp;
  struct ena_admin_get_feat_resp get_resp;
  int ret;

  ret = ena_com_get_feature(ena_dev, &get_resp, ENA_ADMIN_AENQ_CONFIG, 0);
  if (unlikely(ret)) {
    ena_trc_info(ena_dev, "Can't get aenq configuration\n");
    return ret;
  }

  if ((get_resp.u.aenq.supported_groups & groups_flag) != groups_flag) {
    ena_trc_warn(ena_dev,
                 "Trying to set unsupported aenq events. supported flag: 0x%x "
                 "asked flag: 0x%x\n",
                 get_resp.u.aenq.supported_groups, groups_flag);
    return ENA_COM_UNSUPPORTED;
  }

  memset(&cmd, 0x0, sizeof(cmd));
  admin_queue = &ena_dev->admin_queue;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_SET_FEATURE;
  cmd.aq_common_descriptor.flags = 0;
  cmd.feat_common.feature_id = ENA_ADMIN_AENQ_CONFIG;
  cmd.u.aenq.enabled_groups = groups_flag;

  ret = ena_com_execute_admin_command(
      admin_queue, (struct ena_admin_aq_entry *)&cmd, sizeof(cmd),
      (struct ena_admin_acq_entry *)&resp, sizeof(resp));

  if (unlikely(ret))
    ena_trc_err(ena_dev, "Failed to config AENQ ret: %d\n", ret);

  return ret;
}

/* ena_handle_specific_aenq_event:
 * return the handler that is relevant to the specific event group
 */
static ena_aenq_handler
ena_com_get_specific_aenq_cb(struct ena_com_dev *ena_dev, u16 group) {
  struct ena_aenq_handlers *aenq_handlers = ena_dev->aenq.aenq_handlers;

  if ((group < ENA_MAX_HANDLERS) && aenq_handlers->handlers[group])
    return aenq_handlers->handlers[group];

  return aenq_handlers->unimplemented_handler;
}

/* ena_aenq_intr_handler:
 * handles the aenq incoming events.
 * pop events from the queue and apply the specific handler
 */
void ena_com_aenq_intr_handler(struct ena_com_dev *ena_dev, void *data) {
  struct ena_admin_aenq_entry *aenq_e;
  struct ena_admin_aenq_common_desc *aenq_common;
  struct ena_com_aenq *aenq = &ena_dev->aenq;
  ena_aenq_handler handler_cb;
  u16 masked_head, processed = 0;
  u8 phase;

  masked_head = aenq->head & (aenq->q_depth - 1);
  phase = aenq->phase;
  aenq_e = &aenq->entries[masked_head]; /* Get first entry */
  aenq_common = &aenq_e->aenq_common_desc;

  /* Go over all the events */
  while ((READ_ONCE8(aenq_common->flags) &
          ENA_ADMIN_AENQ_COMMON_DESC_PHASE_MASK) == phase) {
    /* When the phase bit of the AENQ descriptor aligns with the driver's phase
     * bit, it signifies the readiness of the entire AENQ descriptor. The driver
     * should proceed to read the descriptor's data only after confirming and
     * synchronizing the phase bit. This memory fence guarantees the correct
     * sequence of accesses to the descriptor's memory.
     */
    dma_rmb();

    ena_trc_dbg(ena_dev,
                "AENQ! Group[%x] Syndrome[%x] timestamp: [%" ENA_PRIu64 "s]\n",
                aenq_common->group, aenq_common->syndrome,
                ((u64)aenq_common->timestamp_low |
                 ((u64)aenq_common->timestamp_high << 32)));

    /* Handle specific event*/
    handler_cb = ena_com_get_specific_aenq_cb(ena_dev, aenq_common->group);
    handler_cb(data, aenq_e); /* call the actual event handler*/

    /* Get next event entry */
    masked_head++;
    processed++;

    if (unlikely(masked_head == aenq->q_depth)) {
      masked_head = 0;
      phase = !phase;
    }
    aenq_e = &aenq->entries[masked_head];
    aenq_common = &aenq_e->aenq_common_desc;
  }

  aenq->head += processed;
  aenq->phase = phase;

  /* Don't update aenq doorbell if there weren't any processed events */
  if (!processed)
    return;

  /* write the aenq doorbell after all AENQ descriptors were read */
  mb();
  ENA_REG_WRITE32_RELAXED(ena_dev->bus, (u32)aenq->head,
                          ena_dev->reg_bar + ENA_REGS_AENQ_HEAD_DB_OFF);
  mmiowb();
}
