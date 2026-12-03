/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 */

#include <bit>
#include <cerrno>
#include <cstring>
#include <mutex>

#include <osv/clock.hh>
#include <osv/debug.h>

#include "processor.hh"

#include "ena_admin.hh"

#define ena_e(...) tprintf_e("ena", __VA_ARGS__)

namespace ena {

namespace {

static_assert(std::has_single_bit(admin_queue::depth));
static_assert(admin_queue::depth - 1 <=
              ENA_ADMIN_AQ_COMMON_DESC_COMMAND_ID_MASK);

// The bit of the admin interrupt in ENA_REGS_INTR_MASK.
constexpr u32 admin_irq_mask = 1;

constexpr u32 aq_caps =
    ENA_FIELD_PREP(u32{admin_queue::depth}, ENA_REGS_AQ_CAPS_AQ_DEPTH_MASK,
                   ENA_ZERO_SHIFT) |
    ENA_FIELD_PREP(u32{sizeof(ena_admin_aq_entry)},
                   ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_MASK,
                   ENA_REGS_AQ_CAPS_AQ_ENTRY_SIZE_SHIFT);

constexpr u32 acq_caps =
    ENA_FIELD_PREP(u32{admin_queue::depth}, ENA_REGS_ACQ_CAPS_ACQ_DEPTH_MASK,
                   ENA_ZERO_SHIFT) |
    ENA_FIELD_PREP(u32{sizeof(ena_admin_acq_entry)},
                   ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_MASK,
                   ENA_REGS_ACQ_CAPS_ACQ_ENTRY_SIZE_SHIFT);

constexpr int status_to_errno(u8 comp_status) {
  switch (comp_status) {
  case ENA_ADMIN_SUCCESS:
    return 0;
  case ENA_ADMIN_RESOURCE_ALLOCATION_FAILURE:
    return -ENOMEM;
  case ENA_ADMIN_UNSUPPORTED_OPCODE:
    return -EOPNOTSUPP;
  case ENA_ADMIN_BAD_OPCODE:
  case ENA_ADMIN_MALFORMED_REQUEST:
  case ENA_ADMIN_ILLEGAL_PARAMETER:
  case ENA_ADMIN_UNKNOWN_ERROR:
    return -EINVAL;
  case ENA_ADMIN_RESOURCE_BUSY:
    return -EAGAIN;
  }
  return -EINVAL;
}

} // namespace

int admin_queue::init(controller &dev) {
  const u32 dev_sts = dev.read(ENA_REGS_DEV_STS_OFF);

  if (dev_sts == controller::read_failed) {
    ena_e("Reg read timeout occurred");
    return -ETIME;
  }
  if (!(dev_sts & ENA_REGS_DEV_STS_READY_MASK)) {
    ena_e("Device isn't ready, abort com init");
    return -ENODEV;
  }

  _sq = dma_buf(depth * sizeof(ena_admin_aq_entry));
  _cq = dma_buf(depth * sizeof(ena_admin_acq_entry));
  if (!_sq || !_cq) {
    ena_e("Cannot allocate the admin queue");
    destroy();
    return -ENOMEM;
  }

  std::lock_guard guard(_lock);

  _dev = &dev;
  _sq_db = dev.reg(ENA_REGS_AQ_DB_OFF);
  _sq_tail = 0;
  _sq_phase = 1;
  _cq_head = 0;
  _cq_phase = 1;
  _next_id = 0;
  _outstanding = 0;
  _timeout = dev.admin_timeout();
  _contexts = {};

  // The device takes the rings only after a reset (controller::reset()).
  dev.write(ENA_REGS_AQ_BASE_LO_OFF, lower_32_bits(_sq.phys()));
  dev.write(ENA_REGS_AQ_BASE_HI_OFF, upper_32_bits(_sq.phys()));
  dev.write(ENA_REGS_ACQ_BASE_LO_OFF, lower_32_bits(_cq.phys()));
  dev.write(ENA_REGS_ACQ_BASE_HI_OFF, upper_32_bits(_cq.phys()));
  dev.write(ENA_REGS_AQ_CAPS_OFF, aq_caps);
  dev.write(ENA_REGS_ACQ_CAPS_OFF, acq_caps);

  _running = true;
  return 0;
}

void admin_queue::destroy() {
  std::lock_guard guard(_lock);

  // The rings are freed: no command may be waiting for its completion (stop()
  // sees to that if other threads run commands), and the device must not
  // write completions any more.
  _running = false;
  _sq.reset();
  _cq.reset();
  _sq_db = nullptr;
}

void admin_queue::stop() {
  {
    std::lock_guard guard(_lock);

    _running = false;
    for (context &ctx : _contexts)
      ctx.status = cmd_status::aborted;
  }

  // Every waiting command sees the abort with its next poll.
  for (u32 polls = 0;; polls++) {
    {
      std::lock_guard guard(_lock);

      if (!_outstanding)
        return;
    }
    poll_backoff(polls);
  }
}

void admin_queue::mask_irq(bool mask) {
  _dev->write(ENA_REGS_INTR_MASK_OFF, mask ? admin_irq_mask : 0);
}

int admin_queue::exec(const void *cmd, size_t cmd_size, void *resp,
                      size_t resp_size) {
  context *ctx;
  int rc;

  {
    std::lock_guard guard(_lock);

    rc = submit(cmd, cmd_size, resp, resp_size, ctx);
  }
  if (rc) {
    if (rc != -ENODEV)
      ena_e("Failed to submit command [%d]", rc);
    return rc;
  }

  return wait(*ctx);
}

// Hands a command to the device. Called with _lock held.
int admin_queue::submit(const void *cmd, size_t cmd_size, void *resp,
                        size_t resp_size, context *&ctx) {
  if (!_running)
    return -ENODEV;

  // Commands are not queued up: a full queue stops the queue.
  if (_outstanding >= depth) {
    _running = false;
    return -ENOSPC;
  }

  const u16 id = _next_id;

  // An id is not reused before its command has finished: a next id whose
  // command still waits stops the queue. The device's completion status can
  // map to -EINVAL as well (wait()), but the queue keeps running then.
  if (_contexts[id].occupied) {
    ena_e("Completion context is occupied");
    _running = false;
    return -EINVAL;
  }

  ctx = &_contexts[id];
  *ctx = {.resp = resp,
          .resp_size = u32(resp_size),
          .status = cmd_status::submitted,
          .occupied = true};
  _outstanding++;

  // The device gets a whole entry: the command, zeroes behind it.
  ena_admin_aq_entry entry = {};

  memcpy(&entry, cmd, cmd_size);
  entry.aq_common_descriptor.flags |=
      _sq_phase & ENA_ADMIN_AQ_COMMON_DESC_PHASE_MASK;
  entry.aq_common_descriptor.command_id |=
      id & ENA_ADMIN_AQ_COMMON_DESC_COMMAND_ID_MASK;
  _sq.as<ena_admin_aq_entry>()[_sq_tail & (depth - 1)] = entry;

  _next_id = (_next_id + 1) & (depth - 1);
  if ((++_sq_tail & (depth - 1)) == 0)
    _sq_phase ^= 1;

  // The device reads the entry as soon as it has the doorbell.
  processor::store_barrier();
  *_sq_db = _sq_tail;
  return 0;
}

// Polls until the command has its completion, was aborted or timed out.
int admin_queue::wait(context &ctx) {
  const auto deadline = osv::clock::uptime::now() + _timeout;
  cmd_status status;
  u8 comp_status;
  bool running;

  for (u32 polls = 0;; polls++) {
    {
      std::lock_guard guard(_lock);

      reap();
      status = ctx.status;
      comp_status = ctx.comp_status;

      if (status != cmd_status::submitted) {
        running = _running;
        release(ctx);
        break;
      }
      if (deadline < osv::clock::uptime::now()) {
        ena_e("Wait for completion (polling) timeout");
        _running = false;
        release(ctx);
        return -ETIME;
      }
    }
    poll_backoff(polls);
  }

  // The command has given its context back. The queue is not touched after
  // that: stop() returns once the last context is back, and the queue may be
  // gone then.
  if (status == cmd_status::aborted) {
    ena_e("Command was aborted");
    return -ENODEV;
  }

  const int rc = status_to_errno(comp_status);

  if (comp_status != ENA_ADMIN_SUCCESS)
    ena_e("Admin command failed[%u]", comp_status);
  if (rc && running)
    ena_e("Failed to process command [%d]", rc);
  return rc;
}

// Hands new completions to the waiting commands. Called with _lock held.
void admin_queue::reap() {
  const ena_admin_acq_entry *ring = _cq.as<ena_admin_acq_entry>();

  for (;;) {
    const ena_admin_acq_entry *cqe = &ring[_cq_head & (depth - 1)];
    const u8 flags =
        *static_cast<const volatile u8 *>(&cqe->acq_common_descriptor.flags);

    if ((flags & ENA_ADMIN_ACQ_COMMON_DESC_PHASE_MASK) != _cq_phase)
      return;

    // The device writes the phase bit last, so the rest of the completion
    // may only be read after the bit was seen.
    processor::load_barrier();
    complete(*cqe);

    if ((++_cq_head & (depth - 1)) == 0)
      _cq_phase ^= 1;
  }
}

void admin_queue::complete(const ena_admin_acq_entry &cqe) {
  const u16 id = cqe.acq_common_descriptor.command &
                 ENA_ADMIN_ACQ_COMMON_DESC_COMMAND_ID_MASK;

  if (id >= depth) {
    ena_e("Completion for command id %u, the queue has %u entries", id, depth);
    _running = false;
    return;
  }

  context &ctx = _contexts[id];

  if (!ctx.occupied)
    return;

  ctx.comp_status = cqe.acq_common_descriptor.status;
  memcpy(ctx.resp, &cqe, ctx.resp_size);
  ctx.status = cmd_status::completed;
}

void admin_queue::release(context &ctx) {
  ctx.resp = nullptr;
  ctx.occupied = false;
  _outstanding--;
}

template <class Cmd, class Resp>
int admin_queue::feature(ena_admin_aq_opcode opcode, ena_admin_aq_feature_id id,
                         Cmd &cmd, Resp &resp, dma_addr_t addr, u32 len) {
  // A feature the device does not list is not asked for. The device
  // attributes are what tells which other features there are.
  if (id != ENA_ADMIN_DEVICE_ATTRIBUTES && !_dev->supports(id))
    return -EOPNOTSUPP;

  cmd.aq_common_descriptor.opcode = opcode;
  cmd.aq_common_descriptor.flags =
      len ? ENA_ADMIN_AQ_COMMON_DESC_CTRL_DATA_INDIRECT_MASK : 0;
  cmd.feat_common.feature_id = id;
  cmd.control_buffer = {};
  // With `len` the device writes the feature's data to `addr` (GET_FEATURE)
  // or reads further data there (SET_FEATURE).
  if (len) {
    cmd.control_buffer.length = len;

    int rc = set_mem_addr(cmd.control_buffer.address, addr);
    if (rc)
      return rc;
  }

  int rc = exec(cmd, resp);
  if (rc)
    ena_e("Feature %u: command %u failed [%d]", id, opcode, rc);
  return rc;
}

int admin_queue::get_feature(ena_admin_aq_feature_id id,
                             ena_admin_get_feat_resp &resp, u8 version,
                             dma_addr_t addr, u32 len) {
  ena_admin_get_feat_cmd cmd = {};

  cmd.feat_common.feature_version = version;
  return feature(ENA_ADMIN_GET_FEATURE, id, cmd, resp, addr, len);
}

int admin_queue::set_feature(ena_admin_aq_feature_id id,
                             ena_admin_set_feat_cmd &cmd, dma_addr_t addr,
                             u32 len) {
  ena_admin_set_feat_resp resp;

  return feature(ENA_ADMIN_SET_FEATURE, id, cmd, resp, addr, len);
}

int admin_queue::set_mem_addr(ena_common_mem_addr &dst, dma_addr_t addr) const {
  if ((addr & GENMASK_ULL(_dev->dma_addr_bits() - 1, 0)) != addr) {
    ena_e("DMA address has more bits than the device supports");
    return -EINVAL;
  }

  dst.mem_addr_low = lower_32_bits(addr);
  dst.mem_addr_high = u16(upper_32_bits(addr));
  return 0;
}

} // namespace ena
