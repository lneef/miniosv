/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

/* The asynchronous event notification queue (AENQ). Included through
 * ena_com.h, which defines struct ena_com_dev.
 */

#ifndef ENA_AENQ_H_
#define ENA_AENQ_H_

#include "ena_plat.h"

#define ENA_MAX_HANDLERS 256

#define ADMIN_AENQ_SIZE(depth) ((depth) * sizeof(struct ena_admin_aenq_entry))

struct ena_com_dev;
struct ena_aenq_handlers;

struct ena_com_aenq {
  u16 head;
  u8 phase;
  struct ena_admin_aenq_entry *entries;
  dma_addr_t dma_addr;
  ena_mem_handle_t mem_handle;
  u16 q_depth;
  struct ena_aenq_handlers *aenq_handlers;
};

typedef void (*ena_aenq_handler)(void *data,
                                 struct ena_admin_aenq_entry *aenq_e);

/* Holds aenq handlers. Indexed by AENQ event group */
struct ena_aenq_handlers {
  ena_aenq_handler handlers[ENA_MAX_HANDLERS];
  ena_aenq_handler unimplemented_handler;
};

/*****************************************************************************/
/*****************************************************************************/
#if defined(__cplusplus)
extern "C" {
#endif

/* ena_com_aenq_init - Init the async event notification queue
 * @ena_dev: ENA communication layer struct
 * @aenq_handlers: Those handlers to be called upon event.
 *
 * Allocates the queue and hands it to the device. Call it after
 * ena_com_admin_init and before the first admin command. On failure nothing
 * stays allocated.
 *
 * @return - 0 on success, negative value on failure.
 */
int ena_com_aenq_init(struct ena_com_dev *ena_dev,
                      struct ena_aenq_handlers *aenq_handlers);

/* ena_com_aenq_destroy - Destroy the async event notification queue.
 * @ena_dev: ENA communication layer struct
 *
 * @note: Before calling this method, the caller must validate that the device
 * won't send any additional aenq.
 * To achieve that, a FLR is recommended.
 */
void ena_com_aenq_destroy(struct ena_com_dev *ena_dev);

/* ena_com_admin_aenq_enable - ENAble asynchronous event notifications
 * @ena_dev: ENA communication layer struct
 *
 * After this method, aenq event can be received via AENQ.
 * The queue has to be initialized (ena_com_aenq_init).
 */
void ena_com_admin_aenq_enable(struct ena_com_dev *ena_dev);

/* ena_com_aenq_intr_handler - AENQ interrupt handler
 * @ena_dev: ENA communication layer struct
 *
 * This method goes over the async event notification queue and calls the proper
 * aenq handler.
 * The queue has to be initialized (ena_com_aenq_init).
 */
void ena_com_aenq_intr_handler(struct ena_com_dev *ena_dev, void *data);

/* ena_com_set_aenq_config - Set aenq groups configurations
 * @ena_dev: ENA communication layer struct
 * @groups flag: bit fields flags of enum ena_admin_aenq_group.
 *
 * Configure which aenq event group the driver would like to receive.
 *
 * @return: 0 on Success and negative value otherwise.
 */
int ena_com_set_aenq_config(struct ena_com_dev *ena_dev, u32 groups_flag);

#if defined(__cplusplus)
}
#endif /* __cplusplus */
#endif /* ENA_AENQ_H_ */
