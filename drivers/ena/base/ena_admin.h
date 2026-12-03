/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

/* The admin queue and the commands the base driver sends through it. Included
 * through ena_com.h, which defines struct ena_com_dev.
 */

#ifndef ENA_ADMIN_H_
#define ENA_ADMIN_H_

#include "ena_plat.h"

#define ADMIN_SQ_SIZE(depth) ((depth) * sizeof(struct ena_admin_aq_entry))
#define ADMIN_CQ_SIZE(depth) ((depth) * sizeof(struct ena_admin_acq_entry))

#define ENA_FEATURE_MAX_QUEUE_EXT_VER 1

struct ena_com_dev;

struct ena_com_admin_cq {
  struct ena_admin_acq_entry *entries;
  ena_mem_handle_t mem_handle;
  dma_addr_t dma_addr;

  u16 head;
  u8 phase;
};

struct ena_com_admin_sq {
  struct ena_admin_aq_entry *entries;
  ena_mem_handle_t mem_handle;
  dma_addr_t dma_addr;

  u32 __iomem *db_addr;

  u16 head;
  u16 tail;
  u8 phase;
};

struct ena_com_admin_queue {
  void *q_dmadev;
  void *bus;
  struct ena_com_dev *ena_dev;
  ena_spinlock_t q_lock; /* spinlock for the admin queue */

  struct ena_comp_ctx *comp_ctx;
  u32 completion_timeout;
  u16 q_depth;
  struct ena_com_admin_cq cq;
  struct ena_com_admin_sq sq;

  u16 curr_cmd_id;

  /* Indicate that the ena was initialized and can
   * process new admin commands
   */
  bool running_state;

  /* Count the number of outstanding admin commands */
  ena_atomic32_t outstanding_cmds;
};

struct ena_host_attribute {
  /* Host information */
  struct ena_admin_host_info *host_info;
  dma_addr_t host_info_dma_addr;
  ena_mem_handle_t host_info_dma_handle;
};

struct ena_com_dev_get_features_ctx {
  struct ena_admin_queue_feature_desc max_queues;
  struct ena_admin_queue_ext_feature_desc max_queue_ext;
  struct ena_admin_device_attr_feature_desc dev_attr;
  struct ena_admin_feature_aenq_desc aenq;
  struct ena_admin_feature_offload_desc offload;
  struct ena_admin_feature_llq_desc llq;
};

/*****************************************************************************/
/*****************************************************************************/
#if defined(__cplusplus)
extern "C" {
#endif

/* ena_com_admin_init - Init the admin queue
 * @ena_dev: ENA communication layer struct
 *
 * Initialize the admin submission and completion queues. The device has to be
 * reset first (ena_com_dev_reset), which also sets the completion timeout.
 *
 * @return - 0 on success, negative value on failure.
 */
int ena_com_admin_init(struct ena_com_dev *ena_dev);

/* ena_com_admin_destroy - Destroy the admin queue.
 * @ena_dev: ENA communication layer struct
 *
 * @note: Before calling this method, the caller must validate that the device
 * won't send any additional admin completions.
 * To achieve that, a FLR is recommended.
 */
void ena_com_admin_destroy(struct ena_com_dev *ena_dev);

/* ena_com_set_admin_running_state - Set the state of the admin queue
 * @ena_dev: ENA communication layer struct
 *
 * Change the state of the admin queue (enable/disable)
 */
void ena_com_set_admin_running_state(struct ena_com_dev *ena_dev, bool state);

/* ena_com_set_admin_polling_mode - Mask or unmask the admin interrupt
 * @ena_dev: ENA communication layer struct
 * @polling: mask (true) or unmask (false) the interrupt
 *
 * Admin completions are always polled; this only sets the interrupt mask.
 * The AENQ raises the same interrupt, so the mask covers its events as well.
 */
void ena_com_set_admin_polling_mode(struct ena_com_dev *ena_dev, bool polling);

/* ena_com_abort_admin_commands - Abort all the outstanding admin commands.
 * @ena_dev: ENA communication layer struct
 *
 * This method aborts all the outstanding admin commands.
 * The caller should then call ena_com_wait_for_abort_completion to make sure
 * all the commands were completed.
 */
void ena_com_abort_admin_commands(struct ena_com_dev *ena_dev);

/* ena_com_wait_for_abort_completion - Wait for admin commands abort.
 * @ena_dev: ENA communication layer struct
 *
 * This method waits until all the outstanding admin commands are completed.
 */
void ena_com_wait_for_abort_completion(struct ena_com_dev *ena_dev);

/* ena_com_execute_admin_command - Execute admin command
 * @admin_queue: admin queue.
 * @cmd: the admin command to execute.
 * @cmd_size: the command size.
 * @cmd_completion: command completion return value.
 * @cmd_comp_size: command completion size.

 * Submit an admin command and then wait until the device returns a
 * completion.
 * The completion will be copied into cmd_comp.
 *
 * @return - 0 on success, negative value on failure.
 */
int ena_com_execute_admin_command(struct ena_com_admin_queue *admin_queue,
                                  struct ena_admin_aq_entry *cmd,
                                  size_t cmd_size,
                                  struct ena_admin_acq_entry *cmd_comp,
                                  size_t cmd_comp_size);

/* ena_com_mem_addr_set - Fill the address of host memory in a command.
 * @ena_dev: ENA communication layer struct
 * @ena_addr: the address field of the command
 * @addr: the address
 *
 * @return - 0 on success, ENA_COM_INVAL if the address has more bits than the
 * device supports.
 */
int ena_com_mem_addr_set(struct ena_com_dev *ena_dev,
                         struct ena_common_mem_addr *ena_addr, dma_addr_t addr);

/* ena_com_get_feature - Read a feature from the device
 * @ena_dev: ENA communication layer struct
 * @get_resp: the completion of the GET_FEATURE command
 * @feature_id: the feature to read
 * @feature_ver: the version of the feature's layout the caller expects
 *
 * @return - 0 on success, ENA_COM_UNSUPPORTED if the device does not offer
 * the feature, another negative value on failure.
 */
int ena_com_get_feature(struct ena_com_dev *ena_dev,
                        struct ena_admin_get_feat_resp *get_resp,
                        enum ena_admin_aq_feature_id feature_id,
                        u8 feature_ver);

/* ena_com_get_dev_attr_feat - Get device features
 * @ena_dev: ENA communication layer struct
 * @get_feat_ctx: returned context that contain the get features.
 *
 * @return: 0 on Success and negative value otherwise.
 */
int ena_com_get_dev_attr_feat(
    struct ena_com_dev *ena_dev,
    struct ena_com_dev_get_features_ctx *get_feat_ctx);

/* ena_com_get_dev_basic_stats - Get device basic statistics
 * @ena_dev: ENA communication layer struct
 * @stats: stats return value
 *
 * @return: 0 on Success and negative value otherwise.
 */
int ena_com_get_dev_basic_stats(struct ena_com_dev *ena_dev,
                                struct ena_admin_basic_stats *stats);

/* ena_com_set_dev_mtu - Configure the device mtu.
 * @ena_dev: ENA communication layer struct
 * @mtu: mtu value
 *
 * @return: 0 on Success and negative value otherwise.
 */
int ena_com_set_dev_mtu(struct ena_com_dev *ena_dev, u32 mtu);

/* ena_com_allocate_host_info - Allocate host info resources.
 * @ena_dev: ENA communication layer struct
 *
 * @return: 0 on Success and negative value otherwise.
 */
int ena_com_allocate_host_info(struct ena_com_dev *ena_dev);

/* ena_com_delete_host_info - Free the host info resources.
 * @ena_dev: ENA communication layer struct
 *
 * Free the allocated host info.
 */
void ena_com_delete_host_info(struct ena_com_dev *ena_dev);

/* ena_com_set_host_attributes - Update the device with the host
 * attributes (debug area and host info) base address.
 * @ena_dev: ENA communication layer struct
 *
 * @return: 0 on Success and negative value otherwise.
 */
int ena_com_set_host_attributes(struct ena_com_dev *ena_dev);

#if defined(__cplusplus)
}
#endif /* __cplusplus */
#endif /* ENA_ADMIN_H_ */
