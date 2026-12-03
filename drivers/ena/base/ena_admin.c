/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include "ena_com.h"

#define ENA_ADMIN_QUEUE_DEPTH 32

#define ENA_REGS_ADMIN_INTR_MASK 1

enum ena_cmd_status {
  ENA_CMD_SUBMITTED,
  ENA_CMD_COMPLETED,
  /* Abort - canceled by the driver */
  ENA_CMD_ABORTED,
};

struct ena_comp_ctx {
  struct ena_admin_acq_entry *user_cqe;
  u32 comp_size;
  enum ena_cmd_status status;
  /* status from the device */
  u8 comp_status;
  bool occupied;
};

struct ena_com_stats_ctx {
  struct ena_admin_aq_get_stats_cmd get_cmd;
  struct ena_admin_acq_get_stats_resp get_resp;
};

int ena_com_mem_addr_set(struct ena_com_dev *ena_dev,
                         struct ena_common_mem_addr *ena_addr,
                         dma_addr_t addr) {
  if (unlikely((addr & GENMASK_ULL(ena_dev->dma_addr_bits - 1, 0)) != addr)) {
    ena_trc_err(ena_dev,
                "DMA address has more bits than the device supports\n");
    return ENA_COM_INVAL;
  }

  ena_addr->mem_addr_low = lower_32_bits(addr);
  ena_addr->mem_addr_high = (u16)upper_32_bits(addr);

  return 0;
}

static int ena_com_admin_init_sq(struct ena_com_admin_queue *admin_queue) {
  struct ena_com_dev *ena_dev = admin_queue->ena_dev;
  struct ena_com_admin_sq *sq = &admin_queue->sq;
  u16 size = ADMIN_SQ_SIZE(admin_queue->q_depth);

  ENA_MEM_ALLOC_COHERENT(admin_queue->q_dmadev, size, sq->entries, sq->dma_addr,
                         sq->mem_handle);

  if (unlikely(!sq->entries)) {
    ena_trc_err(ena_dev, "Memory allocation failed\n");
    return ENA_COM_NO_MEM;
  }

  sq->head = 0;
  sq->tail = 0;
  sq->phase = 1;

  sq->db_addr = NULL;

  return 0;
}

static int ena_com_admin_init_cq(struct ena_com_admin_queue *admin_queue) {
  struct ena_com_dev *ena_dev = admin_queue->ena_dev;
  struct ena_com_admin_cq *cq = &admin_queue->cq;
  u16 size = ADMIN_CQ_SIZE(admin_queue->q_depth);

  ENA_MEM_ALLOC_COHERENT(admin_queue->q_dmadev, size, cq->entries, cq->dma_addr,
                         cq->mem_handle);

  if (unlikely(!cq->entries)) {
    ena_trc_err(ena_dev, "Memory allocation failed\n");
    return ENA_COM_NO_MEM;
  }

  cq->head = 0;
  cq->phase = 1;

  return 0;
}

static void comp_ctxt_release(struct ena_com_admin_queue *queue,
                              struct ena_comp_ctx *comp_ctx) {
  comp_ctx->user_cqe = NULL;
  comp_ctx->occupied = false;
  ATOMIC32_DEC(&queue->outstanding_cmds);
}

static struct ena_comp_ctx *
get_comp_ctxt(struct ena_com_admin_queue *admin_queue, u16 command_id,
              bool capture) {
  if (unlikely(command_id >= admin_queue->q_depth)) {
    ena_trc_err(
        admin_queue->ena_dev,
        "Command id is larger than the queue size. cmd_id: %u queue size %d\n",
        command_id, admin_queue->q_depth);
    return NULL;
  }

  if (unlikely(!admin_queue->comp_ctx)) {
    ena_trc_err(admin_queue->ena_dev, "Completion context is NULL\n");
    return NULL;
  }

  if (unlikely(admin_queue->comp_ctx[command_id].occupied && capture)) {
    ena_trc_err(admin_queue->ena_dev, "Completion context is occupied\n");
    return NULL;
  }

  if (capture) {
    ATOMIC32_INC(&admin_queue->outstanding_cmds);
    admin_queue->comp_ctx[command_id].occupied = true;
  }

  return &admin_queue->comp_ctx[command_id];
}

static struct ena_comp_ctx *__ena_com_submit_admin_cmd(
    struct ena_com_admin_queue *admin_queue, struct ena_admin_aq_entry *cmd,
    size_t cmd_size_in_bytes, struct ena_admin_acq_entry *comp,
    size_t comp_size_in_bytes) {
  struct ena_comp_ctx *comp_ctx;
  u16 tail_masked, cmd_id;
  u16 queue_size_mask;
  u16 cnt;

  queue_size_mask = admin_queue->q_depth - 1;

  tail_masked = admin_queue->sq.tail & queue_size_mask;

  /* In case of queue FULL */
  cnt = (u16)ATOMIC32_READ(&admin_queue->outstanding_cmds);
  if (unlikely(cnt >= admin_queue->q_depth)) {
    ena_trc_dbg(admin_queue->ena_dev, "Admin queue is full.\n");
    return ERR_PTR(ENA_COM_NO_SPACE);
  }

  cmd_id = admin_queue->curr_cmd_id;

  cmd->aq_common_descriptor.flags |=
      admin_queue->sq.phase & ENA_ADMIN_AQ_COMMON_DESC_PHASE_MASK;

  cmd->aq_common_descriptor.command_id |=
      cmd_id & ENA_ADMIN_AQ_COMMON_DESC_COMMAND_ID_MASK;

  comp_ctx = get_comp_ctxt(admin_queue, cmd_id, true);
  if (unlikely(!comp_ctx))
    return ERR_PTR(ENA_COM_INVAL);

  comp_ctx->status = ENA_CMD_SUBMITTED;
  comp_ctx->comp_size = (u32)comp_size_in_bytes;
  comp_ctx->user_cqe = comp;

  memcpy(&admin_queue->sq.entries[tail_masked], cmd, cmd_size_in_bytes);

  admin_queue->curr_cmd_id = (admin_queue->curr_cmd_id + 1) & queue_size_mask;

  admin_queue->sq.tail++;

  if (unlikely((admin_queue->sq.tail & queue_size_mask) == 0))
    admin_queue->sq.phase = !admin_queue->sq.phase;

  ENA_DB_SYNC(&admin_queue->sq.mem_handle);
  ENA_REG_WRITE32(admin_queue->bus, admin_queue->sq.tail,
                  admin_queue->sq.db_addr);

  return comp_ctx;
}

static int ena_com_init_comp_ctxt(struct ena_com_admin_queue *admin_queue) {
  struct ena_com_dev *ena_dev = admin_queue->ena_dev;
  size_t size = admin_queue->q_depth * sizeof(struct ena_comp_ctx);

  admin_queue->comp_ctx = ENA_MEM_ALLOC(admin_queue->q_dmadev, size);
  if (unlikely(!admin_queue->comp_ctx)) {
    ena_trc_err(ena_dev, "Memory allocation failed\n");
    return ENA_COM_NO_MEM;
  }

  return 0;
}

static struct ena_comp_ctx *ena_com_submit_admin_cmd(
    struct ena_com_admin_queue *admin_queue, struct ena_admin_aq_entry *cmd,
    size_t cmd_size_in_bytes, struct ena_admin_acq_entry *comp,
    size_t comp_size_in_bytes) {
  unsigned long flags = 0;
  struct ena_comp_ctx *comp_ctx;

  ENA_SPINLOCK_LOCK(admin_queue->q_lock, flags);
  if (unlikely(!admin_queue->running_state)) {
    ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);
    return ERR_PTR(ENA_COM_NO_DEVICE);
  }
  comp_ctx = __ena_com_submit_admin_cmd(admin_queue, cmd, cmd_size_in_bytes,
                                        comp, comp_size_in_bytes);
  if (IS_ERR(comp_ctx))
    admin_queue->running_state = false;
  ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);

  return comp_ctx;
}

static void
ena_com_handle_single_admin_completion(struct ena_com_admin_queue *admin_queue,
                                       struct ena_admin_acq_entry *cqe) {
  struct ena_comp_ctx *comp_ctx;
  u16 cmd_id;

  cmd_id = cqe->acq_common_descriptor.command &
           ENA_ADMIN_ACQ_COMMON_DESC_COMMAND_ID_MASK;

  comp_ctx = get_comp_ctxt(admin_queue, cmd_id, false);
  if (unlikely(!comp_ctx)) {
    ena_trc_err(admin_queue->ena_dev,
                "comp_ctx is NULL. Changing the admin queue running state\n");
    admin_queue->running_state = false;
    return;
  }

  if (!comp_ctx->occupied)
    return;

  comp_ctx->status = ENA_CMD_COMPLETED;
  comp_ctx->comp_status = cqe->acq_common_descriptor.status;

  if (comp_ctx->user_cqe)
    memcpy(comp_ctx->user_cqe, (void *)cqe, comp_ctx->comp_size);
}

static void
ena_com_handle_admin_completion(struct ena_com_admin_queue *admin_queue) {
  struct ena_admin_acq_entry *cqe = NULL;
  u16 comp_num = 0;
  u16 head_masked;
  u8 phase;

  head_masked = admin_queue->cq.head & (admin_queue->q_depth - 1);
  phase = admin_queue->cq.phase;

  cqe = &admin_queue->cq.entries[head_masked];

  /* Go over all the completions */
  while ((READ_ONCE8(cqe->acq_common_descriptor.flags) &
          ENA_ADMIN_ACQ_COMMON_DESC_PHASE_MASK) == phase) {
    /* Do not read the rest of the completion entry before the
     * phase bit was validated
     */
    dma_rmb();
    ena_com_handle_single_admin_completion(admin_queue, cqe);

    head_masked++;
    comp_num++;
    if (unlikely(head_masked == admin_queue->q_depth)) {
      head_masked = 0;
      phase = !phase;
    }

    cqe = &admin_queue->cq.entries[head_masked];
  }

  admin_queue->cq.head += comp_num;
  admin_queue->cq.phase = phase;
  admin_queue->sq.head += comp_num;
}

static int ena_com_comp_status_to_errno(struct ena_com_admin_queue *admin_queue,
                                        u8 comp_status) {
  if (unlikely(comp_status != 0))
    ena_trc_err(admin_queue->ena_dev, "Admin command failed[%u]\n",
                comp_status);

  switch (comp_status) {
  case ENA_ADMIN_SUCCESS:
    return ENA_COM_OK;
  case ENA_ADMIN_RESOURCE_ALLOCATION_FAILURE:
    return ENA_COM_NO_MEM;
  case ENA_ADMIN_UNSUPPORTED_OPCODE:
    return ENA_COM_UNSUPPORTED;
  case ENA_ADMIN_BAD_OPCODE:
  case ENA_ADMIN_MALFORMED_REQUEST:
  case ENA_ADMIN_ILLEGAL_PARAMETER:
  case ENA_ADMIN_UNKNOWN_ERROR:
    return ENA_COM_INVAL;
  case ENA_ADMIN_RESOURCE_BUSY:
    return ENA_COM_TRY_AGAIN;
  }

  return ENA_COM_INVAL;
}

static int ena_com_wait_and_process_admin_cq_polling(
    struct ena_comp_ctx *comp_ctx, struct ena_com_admin_queue *admin_queue) {
  unsigned long flags = 0;
  ena_time_t timeout;
  int ret;
  u32 exp = 0;

  timeout = ENA_GET_SYSTEM_TIMEOUT(admin_queue->completion_timeout);

  while (1) {
    ENA_SPINLOCK_LOCK(admin_queue->q_lock, flags);
    ena_com_handle_admin_completion(admin_queue);
    ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);

    if (comp_ctx->status != ENA_CMD_SUBMITTED)
      break;

    if (unlikely(ENA_TIME_EXPIRE(timeout))) {
      ena_trc_err(admin_queue->ena_dev,
                  "Wait for completion (polling) timeout\n");
      /* ENA didn't have any completion */
      ENA_SPINLOCK_LOCK(admin_queue->q_lock, flags);
      admin_queue->running_state = false;
      ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);

      ret = ENA_COM_TIMER_EXPIRED;
      goto err;
    }

    ena_delay_exponential_backoff_us(
        exp++, admin_queue->ena_dev->ena_min_poll_delay_us);
  }

  if (unlikely(comp_ctx->status == ENA_CMD_ABORTED)) {
    ena_trc_err(admin_queue->ena_dev, "Command was aborted\n");
    ret = ENA_COM_NO_DEVICE;
    goto err;
  }

  ret = ena_com_comp_status_to_errno(admin_queue, comp_ctx->comp_status);
err:
  comp_ctxt_release(admin_queue, comp_ctx);
  return ret;
}

static bool
ena_com_check_supported_feature_id(struct ena_com_dev *ena_dev,
                                   enum ena_admin_aq_feature_id feature_id) {
  u32 feature_mask = 1 << feature_id;

  /* Device attributes is always supported */
  if ((feature_id != ENA_ADMIN_DEVICE_ATTRIBUTES) &&
      !(ena_dev->supported_features & feature_mask))
    return false;

  return true;
}

static int ena_com_get_feature(struct ena_com_dev *ena_dev,
                               struct ena_admin_get_feat_resp *get_resp,
                               enum ena_admin_aq_feature_id feature_id,
                               u8 feature_ver) {
  struct ena_com_admin_queue *admin_queue;
  struct ena_admin_get_feat_cmd get_cmd;
  int ret;

  if (!ena_com_check_supported_feature_id(ena_dev, feature_id)) {
    ena_trc_dbg(ena_dev, "Feature %d isn't supported\n", feature_id);
    return ENA_COM_UNSUPPORTED;
  }

  memset(&get_cmd, 0x0, sizeof(get_cmd));
  admin_queue = &ena_dev->admin_queue;

  get_cmd.aq_common_descriptor.opcode = ENA_ADMIN_GET_FEATURE;
  get_cmd.feat_common.feature_version = feature_ver;
  get_cmd.feat_common.feature_id = feature_id;

  ret = ena_com_execute_admin_command(
      admin_queue, (struct ena_admin_aq_entry *)&get_cmd, sizeof(get_cmd),
      (struct ena_admin_acq_entry *)get_resp, sizeof(*get_resp));

  if (unlikely(ret))
    ena_trc_err(ena_dev, "Failed to submit get_feature command %d error: %d\n",
                feature_id, ret);

  return ret;
}

/*****************************************************************************/
/*******************************      API       ******************************/
/*****************************************************************************/

int ena_com_execute_admin_command(struct ena_com_admin_queue *admin_queue,
                                  struct ena_admin_aq_entry *cmd,
                                  size_t cmd_size,
                                  struct ena_admin_acq_entry *comp,
                                  size_t comp_size) {
  struct ena_comp_ctx *comp_ctx;
  int ret;

  comp_ctx =
      ena_com_submit_admin_cmd(admin_queue, cmd, cmd_size, comp, comp_size);
  if (IS_ERR(comp_ctx)) {
    ret = PTR_ERR(comp_ctx);
    if (ret != ENA_COM_NO_DEVICE)
      ena_trc_err(admin_queue->ena_dev, "Failed to submit command [%d]\n", ret);

    return ret;
  }

  ret = ena_com_wait_and_process_admin_cq_polling(comp_ctx, admin_queue);
  if (unlikely(ret)) {
    if (admin_queue->running_state)
      ena_trc_err(admin_queue->ena_dev, "Failed to process command [%d]\n",
                  ret);
  }
  return ret;
}

void ena_com_abort_admin_commands(struct ena_com_dev *ena_dev) {
  struct ena_com_admin_queue *admin_queue = &ena_dev->admin_queue;
  struct ena_comp_ctx *comp_ctx;
  u16 i;

  if (!admin_queue->comp_ctx)
    return;

  for (i = 0; i < admin_queue->q_depth; i++) {
    comp_ctx = get_comp_ctxt(admin_queue, i, false);
    if (unlikely(!comp_ctx))
      break;

    comp_ctx->status = ENA_CMD_ABORTED;
  }
}

void ena_com_wait_for_abort_completion(struct ena_com_dev *ena_dev) {
  struct ena_com_admin_queue *admin_queue = &ena_dev->admin_queue;
  unsigned long flags = 0;
  u32 exp = 0;

  ENA_SPINLOCK_LOCK(admin_queue->q_lock, flags);
  while (ATOMIC32_READ(&admin_queue->outstanding_cmds) != 0) {
    ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);
    ena_delay_exponential_backoff_us(exp++, ena_dev->ena_min_poll_delay_us);
    ENA_SPINLOCK_LOCK(admin_queue->q_lock, flags);
  }
  ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);
}

void ena_com_set_admin_running_state(struct ena_com_dev *ena_dev, bool state) {
  struct ena_com_admin_queue *admin_queue = &ena_dev->admin_queue;
  unsigned long flags = 0;

  ENA_SPINLOCK_LOCK(admin_queue->q_lock, flags);
  ena_dev->admin_queue.running_state = state;
  ENA_SPINLOCK_UNLOCK(admin_queue->q_lock, flags);
}

static void
ena_com_free_ena_admin_queue_comp_ctx(struct ena_com_dev *ena_dev,
                                      struct ena_com_admin_queue *admin_queue)

{
  if (!admin_queue->comp_ctx)
    return;

  ENA_MEM_FREE(ena_dev->dmadev, admin_queue->comp_ctx,
               (admin_queue->q_depth * sizeof(struct ena_comp_ctx)));

  admin_queue->comp_ctx = NULL;
}

void ena_com_admin_destroy(struct ena_com_dev *ena_dev) {
  struct ena_com_admin_queue *admin_queue = &ena_dev->admin_queue;
  struct ena_com_admin_cq *cq = &admin_queue->cq;
  struct ena_com_admin_sq *sq = &admin_queue->sq;
  u16 size;

  ena_com_free_ena_admin_queue_comp_ctx(ena_dev, admin_queue);

  size = ADMIN_SQ_SIZE(admin_queue->q_depth);
  if (sq->entries)
    ENA_MEM_FREE_COHERENT(ena_dev->dmadev, size, sq->entries, sq->dma_addr,
                          sq->mem_handle);
  sq->entries = NULL;

  size = ADMIN_CQ_SIZE(admin_queue->q_depth);
  if (cq->entries)
    ENA_MEM_FREE_COHERENT(ena_dev->dmadev, size, cq->entries, cq->dma_addr,
                          cq->mem_handle);
  cq->entries = NULL;
  ENA_SPINLOCK_DESTROY(admin_queue->q_lock);
}

void ena_com_set_admin_polling_mode(struct ena_com_dev *ena_dev, bool polling) {
  u32 mask_value = 0;

  if (polling)
    mask_value = ENA_REGS_ADMIN_INTR_MASK;

  ENA_REG_WRITE32(ena_dev->bus, mask_value,
                  ena_dev->reg_bar + ENA_REGS_INTR_MASK_OFF);
}

int ena_com_admin_init(struct ena_com_dev *ena_dev) {
  struct ena_com_admin_queue *admin_queue = &ena_dev->admin_queue;
  u32 aq_caps, acq_caps, dev_sts, addr_low, addr_high;
  int ret;

  dev_sts = ena_com_reg_bar_read32(ena_dev, ENA_REGS_DEV_STS_OFF);

  if (unlikely(dev_sts == ENA_MMIO_READ_TIMEOUT)) {
    ena_trc_err(ena_dev, "Reg read timeout occurred\n");
    return ENA_COM_TIMER_EXPIRED;
  }

  if (!(dev_sts & ENA_REGS_DEV_STS_READY_MASK)) {
    ena_trc_err(ena_dev, "Device isn't ready, abort com init\n");
    return ENA_COM_NO_DEVICE;
  }

  admin_queue->q_depth = ENA_ADMIN_QUEUE_DEPTH;

  admin_queue->bus = ena_dev->bus;
  admin_queue->q_dmadev = ena_dev->dmadev;
  admin_queue->curr_cmd_id = 0;

  ATOMIC32_SET(&admin_queue->outstanding_cmds, 0);

  ENA_SPINLOCK_INIT(admin_queue->q_lock);

  ret = ena_com_init_comp_ctxt(admin_queue);
  if (unlikely(ret))
    goto error;

  ret = ena_com_admin_init_sq(admin_queue);
  if (unlikely(ret))
    goto error;

  ret = ena_com_admin_init_cq(admin_queue);
  if (unlikely(ret))
    goto error;

  admin_queue->sq.db_addr =
      (u32 __iomem *)((uintptr_t)ena_dev->reg_bar + ENA_REGS_AQ_DB_OFF);

  addr_low = ENA_DMA_ADDR_TO_UINT32_LOW(admin_queue->sq.dma_addr);
  addr_high = ENA_DMA_ADDR_TO_UINT32_HIGH(admin_queue->sq.dma_addr);

  ENA_REG_WRITE32(ena_dev->bus, addr_low,
                  ena_dev->reg_bar + ENA_REGS_AQ_BASE_LO_OFF);
  ENA_REG_WRITE32(ena_dev->bus, addr_high,
                  ena_dev->reg_bar + ENA_REGS_AQ_BASE_HI_OFF);

  addr_low = ENA_DMA_ADDR_TO_UINT32_LOW(admin_queue->cq.dma_addr);
  addr_high = ENA_DMA_ADDR_TO_UINT32_HIGH(admin_queue->cq.dma_addr);

  ENA_REG_WRITE32(ena_dev->bus, addr_low,
                  ena_dev->reg_bar + ENA_REGS_ACQ_BASE_LO_OFF);
  ENA_REG_WRITE32(ena_dev->bus, addr_high,
                  ena_dev->reg_bar + ENA_REGS_ACQ_BASE_HI_OFF);

  aq_caps = 0;
  aq_caps |= ENA_FIELD_PREP(admin_queue->q_depth,
                            ENA_REGS_AQ_CAPS_AQ_DEPTH_MASK, ENA_ZERO_SHIFT);
  aq_caps |= ENA_FIELD_PREP(sizeof(struct ena_admin_aq_entry),
                            ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_MASK,
                            ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_SHIFT);

  acq_caps = 0;
  acq_caps |= ENA_FIELD_PREP(admin_queue->q_depth,
                             ENA_REGS_ACQ_CAPS_ACQ_DEPTH_MASK, ENA_ZERO_SHIFT);
  acq_caps |= ENA_FIELD_PREP(sizeof(struct ena_admin_acq_entry),
                             ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_MASK,
                             ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_SHIFT);

  ENA_REG_WRITE32(ena_dev->bus, aq_caps,
                  ena_dev->reg_bar + ENA_REGS_AQ_CAPS_OFF);
  ENA_REG_WRITE32(ena_dev->bus, acq_caps,
                  ena_dev->reg_bar + ENA_REGS_ACQ_CAPS_OFF);

  admin_queue->ena_dev = ena_dev;
  admin_queue->running_state = true;

  return 0;
error:
  ena_com_admin_destroy(ena_dev);

  return ret;
}

static int ena_get_dev_stats(struct ena_com_dev *ena_dev,
                             struct ena_com_stats_ctx *ctx,
                             enum ena_admin_get_stats_type type) {
  struct ena_admin_acq_get_stats_resp *get_resp = &ctx->get_resp;
  struct ena_admin_aq_get_stats_cmd *get_cmd = &ctx->get_cmd;
  struct ena_com_admin_queue *admin_queue;
  int ret;

  admin_queue = &ena_dev->admin_queue;

  get_cmd->aq_common_descriptor.opcode = ENA_ADMIN_GET_STATS;
  get_cmd->aq_common_descriptor.flags = 0;
  get_cmd->type = type;

  ret = ena_com_execute_admin_command(
      admin_queue, (struct ena_admin_aq_entry *)get_cmd, sizeof(*get_cmd),
      (struct ena_admin_acq_entry *)get_resp, sizeof(*get_resp));

  if (unlikely(ret))
    ena_trc_err(ena_dev, "Failed to get stats. error: %d\n", ret);

  return ret;
}

int ena_com_get_dev_attr_feat(
    struct ena_com_dev *ena_dev,
    struct ena_com_dev_get_features_ctx *get_feat_ctx) {
  struct ena_admin_get_feat_resp get_resp;
  int rc;

  rc = ena_com_get_feature(ena_dev, &get_resp, ENA_ADMIN_DEVICE_ATTRIBUTES, 0);
  if (rc)
    return rc;

  memcpy(&get_feat_ctx->dev_attr, &get_resp.u.dev_attr,
         sizeof(get_resp.u.dev_attr));

  ena_dev->supported_features = get_resp.u.dev_attr.supported_features;
  ena_dev->capabilities = get_resp.u.dev_attr.capabilities;

  if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
    rc = ena_com_get_feature(ena_dev, &get_resp, ENA_ADMIN_MAX_QUEUES_EXT,
                             ENA_FEATURE_MAX_QUEUE_EXT_VER);
    if (rc)
      return rc;

    if (get_resp.u.max_queue_ext.version != ENA_FEATURE_MAX_QUEUE_EXT_VER)
      return ENA_COM_INVAL;

    memcpy(&get_feat_ctx->max_queue_ext, &get_resp.u.max_queue_ext,
           sizeof(get_resp.u.max_queue_ext));
  } else {
    rc = ena_com_get_feature(ena_dev, &get_resp, ENA_ADMIN_MAX_QUEUES_NUM, 0);
    memcpy(&get_feat_ctx->max_queues, &get_resp.u.max_queue,
           sizeof(get_resp.u.max_queue));

    if (rc)
      return rc;
  }

  rc = ena_com_get_feature(ena_dev, &get_resp, ENA_ADMIN_AENQ_CONFIG, 0);
  if (rc)
    return rc;

  memcpy(&get_feat_ctx->aenq, &get_resp.u.aenq, sizeof(get_resp.u.aenq));

  rc = ena_com_get_feature(ena_dev, &get_resp,
                           ENA_ADMIN_STATELESS_OFFLOAD_CONFIG, 0);
  if (rc)
    return rc;

  memcpy(&get_feat_ctx->offload, &get_resp.u.offload,
         sizeof(get_resp.u.offload));

  rc = ena_com_get_feature(ena_dev, &get_resp, ENA_ADMIN_LLQ,
                           ENA_ADMIN_LLQ_FEATURE_VERSION_1);
  if (!rc)
    memcpy(&get_feat_ctx->llq, &get_resp.u.llq, sizeof(get_resp.u.llq));
  else if (rc == ENA_COM_UNSUPPORTED)
    memset(&get_feat_ctx->llq, 0x0, sizeof(get_feat_ctx->llq));
  else
    return rc;

  return 0;
}

int ena_com_get_dev_basic_stats(struct ena_com_dev *ena_dev,
                                struct ena_admin_basic_stats *stats) {
  struct ena_com_stats_ctx ctx;
  int ret;

  memset(&ctx, 0x0, sizeof(ctx));
  ret = ena_get_dev_stats(ena_dev, &ctx, ENA_ADMIN_GET_STATS_TYPE_BASIC);
  if (likely(ret == 0))
    memcpy(stats, &ctx.get_resp.u.basic_stats,
           sizeof(ctx.get_resp.u.basic_stats));

  return ret;
}

int ena_com_set_dev_mtu(struct ena_com_dev *ena_dev, u32 mtu) {
  struct ena_com_admin_queue *admin_queue;
  struct ena_admin_set_feat_cmd cmd;
  struct ena_admin_set_feat_resp resp;
  int ret;

  if (!ena_com_check_supported_feature_id(ena_dev, ENA_ADMIN_MTU)) {
    ena_trc_dbg(ena_dev, "Feature %d isn't supported\n", ENA_ADMIN_MTU);
    return ENA_COM_UNSUPPORTED;
  }

  memset(&cmd, 0x0, sizeof(cmd));
  admin_queue = &ena_dev->admin_queue;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_SET_FEATURE;
  cmd.aq_common_descriptor.flags = 0;
  cmd.feat_common.feature_id = ENA_ADMIN_MTU;
  cmd.u.mtu.mtu = mtu;

  ret = ena_com_execute_admin_command(
      admin_queue, (struct ena_admin_aq_entry *)&cmd, sizeof(cmd),
      (struct ena_admin_acq_entry *)&resp, sizeof(resp));

  if (unlikely(ret))
    ena_trc_err(ena_dev, "Failed to set mtu %d. error: %d\n", mtu, ret);

  return ret;
}

int ena_com_allocate_host_info(struct ena_com_dev *ena_dev) {
  struct ena_host_attribute *host_attr = &ena_dev->host_attr;

  ENA_MEM_ALLOC_COHERENT(ena_dev->dmadev, SZ_4K, host_attr->host_info,
                         host_attr->host_info_dma_addr,
                         host_attr->host_info_dma_handle);
  if (unlikely(!host_attr->host_info))
    return ENA_COM_NO_MEM;

  host_attr->host_info->ena_spec_version =
      ((ENA_COMMON_SPEC_VERSION_MAJOR << ENA_REGS_VERSION_MAJOR_VERSION_SHIFT) |
       (ENA_COMMON_SPEC_VERSION_MINOR));

  return 0;
}

void ena_com_delete_host_info(struct ena_com_dev *ena_dev) {
  struct ena_host_attribute *host_attr = &ena_dev->host_attr;

  if (host_attr->host_info) {
    ENA_MEM_FREE_COHERENT(ena_dev->dmadev, SZ_4K, host_attr->host_info,
                          host_attr->host_info_dma_addr,
                          host_attr->host_info_dma_handle);
    host_attr->host_info = NULL;
  }
}

int ena_com_set_host_attributes(struct ena_com_dev *ena_dev) {
  struct ena_host_attribute *host_attr = &ena_dev->host_attr;
  struct ena_com_admin_queue *admin_queue;
  struct ena_admin_set_feat_cmd cmd;
  struct ena_admin_set_feat_resp resp;

  int ret;

  /* Host attribute config is called before ena_com_get_dev_attr_feat
   * so ena_com can't check if the feature is supported.
   */

  memset(&cmd, 0x0, sizeof(cmd));
  admin_queue = &ena_dev->admin_queue;

  cmd.aq_common_descriptor.opcode = ENA_ADMIN_SET_FEATURE;
  cmd.feat_common.feature_id = ENA_ADMIN_HOST_ATTR_CONFIG;

  ret = ena_com_mem_addr_set(ena_dev, &cmd.u.host_attr.os_info_ba,
                             host_attr->host_info_dma_addr);
  if (unlikely(ret)) {
    ena_trc_err(ena_dev, "Memory address set failed\n");
    return ret;
  }

  ret = ena_com_execute_admin_command(
      admin_queue, (struct ena_admin_aq_entry *)&cmd, sizeof(cmd),
      (struct ena_admin_acq_entry *)&resp, sizeof(resp));

  if (unlikely(ret))
    ena_trc_err(ena_dev, "Failed to set host attributes: %d\n", ret);

  return ret;
}
