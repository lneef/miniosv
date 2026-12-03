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

/*****************************************************************************/
/*****************************************************************************/
#if defined(__cplusplus)
extern "C" {
#endif

/* ena_com_admin_init - Init the admin queue
 * @ena_dev: ENA communication layer struct
 *
 * Initialize the admin submission and completion queues. The device has to be
 * reset first (ena_com_dev_reset), which also sets admin_timeout_us.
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
 * The event queue raises the same interrupt, so the mask covers it as well.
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

#if defined(__cplusplus)
}
#endif /* __cplusplus */
#endif /* ENA_ADMIN_H_ */
