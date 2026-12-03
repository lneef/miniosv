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

namespace ena {

namespace {

static_assert(std::has_single_bit(admin_queue::depth));
static_assert(admin_queue::depth - 1 <=
              admin::aq_common_desc::command_id_bits.mask);

// The bit of the admin interrupt in the register at regs::intr_mask_off.
constexpr u32 admin_irq_mask = 1;

constexpr u32 aq_caps =
    regs::aq_caps::aq_depth.prep(admin_queue::depth) |
    regs::aq_caps::aq_entry_size.prep(sizeof(admin::aq_entry));

constexpr u32 acq_caps =
    regs::acq_caps::acq_depth.prep(admin_queue::depth) |
    regs::acq_caps::acq_entry_size.prep(sizeof(admin::acq_entry));

constexpr int status_to_errno(admin::aq_completion_status comp_status) {
  switch (comp_status) {
  case admin::aq_completion_status::success:
    return 0;
  case admin::aq_completion_status::resource_allocation_failure:
    return -ENOMEM;
  case admin::aq_completion_status::unsupported_opcode:
    return -EOPNOTSUPP;
  case admin::aq_completion_status::bad_opcode:
  case admin::aq_completion_status::malformed_request:
  case admin::aq_completion_status::illegal_parameter:
  case admin::aq_completion_status::unknown_error:
    return -EINVAL;
  case admin::aq_completion_status::resource_busy:
    return -EAGAIN;
  }
  return -EINVAL;
}

} // namespace

int admin_queue::init(controller &dev) {
  const u32 dev_sts = dev.read(regs::dev_sts_off);

  if (dev_sts == controller::read_failed) {
    tprintf_e("ena", "Reg read timeout occurred");
    return -ETIME;
  }
  if (!(dev_sts & regs::dev_sts::ready.mask)) {
    tprintf_e("ena", "Device isn't ready, abort com init");
    return -ENODEV;
  }

  _sq = dma_buf(depth * sizeof(admin::aq_entry));
  _cq = dma_buf(depth * sizeof(admin::acq_entry));
  if (!_sq || !_cq) {
    tprintf_e("ena", "Cannot allocate the admin queue");
    destroy();
    return -ENOMEM;
  }

  std::lock_guard guard(_lock);

  _dev = &dev;
  _sq_db = dev.reg(regs::aq_db_off);
  _sq_tail = 0;
  _sq_phase = 1;
  _cq_head = 0;
  _cq_phase = 1;
  _next_id = 0;
  _outstanding = 0;
  _timeout = dev.admin_timeout();
  _contexts = {};

  // The device takes the rings only after a reset (controller::reset()).
  dev.write(regs::aq_base_lo_off, lower_32_bits(_sq.phys()));
  dev.write(regs::aq_base_hi_off, upper_32_bits(_sq.phys()));
  dev.write(regs::acq_base_lo_off, lower_32_bits(_cq.phys()));
  dev.write(regs::acq_base_hi_off, upper_32_bits(_cq.phys()));
  dev.write(regs::aq_caps_off, aq_caps);
  dev.write(regs::acq_caps_off, acq_caps);

  _running = true;
  return 0;
}

void admin_queue::destroy() {
  std::lock_guard guard(_lock);

  // The rings are freed: no command may wait any more (stop() sees to that)
  // and the device must not write completions.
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
  _dev->write(regs::intr_mask_off, mask ? admin_irq_mask : 0);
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
      tprintf_e("ena", "Failed to submit command [%d]", rc);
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
    tprintf_e("ena", "Completion context is occupied");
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
  admin::aq_entry entry = {};

  memcpy(&entry, cmd, cmd_size);
  entry.aq_common_descriptor.flags |=
      admin::aq_common_desc::phase.prep(_sq_phase);
  entry.aq_common_descriptor.command_id |=
      admin::aq_common_desc::command_id_bits.prep(id);
  _sq.as<admin::aq_entry>()[_sq_tail & (depth - 1)] = entry;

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
  admin::aq_completion_status comp_status;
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
        tprintf_e("ena", "Wait for completion (polling) timeout");
        _running = false;
        release(ctx);
        return -ETIME;
      }
    }
    poll_backoff(polls);
  }

  // The context is back, so stop() may have returned and the queue may be
  // gone: it is not touched from here on.
  if (status == cmd_status::aborted) {
    tprintf_e("ena", "Command was aborted");
    return -ENODEV;
  }

  const int rc = status_to_errno(comp_status);

  if (comp_status != admin::aq_completion_status::success)
    tprintf_e("ena", "Admin command failed[%u]", to_underlying(comp_status));
  if (rc && running)
    tprintf_e("ena", "Failed to process command [%d]", rc);
  return rc;
}

// Hands new completions to the waiting commands. Called with _lock held.
void admin_queue::reap() {
  const admin::acq_entry *ring = _cq.as<admin::acq_entry>();

  for (;;) {
    const admin::acq_entry *cqe = &ring[_cq_head & (depth - 1)];
    const u8 flags =
        *static_cast<const volatile u8 *>(&cqe->acq_common_descriptor.flags);

    if ((flags & admin::acq_common_desc::phase.mask) != _cq_phase)
      return;

    // The device writes the phase bit last, so the rest of the completion
    // may only be read after the bit was seen.
    processor::load_barrier();
    complete(*cqe);

    if ((++_cq_head & (depth - 1)) == 0)
      _cq_phase ^= 1;
  }
}

void admin_queue::complete(const admin::acq_entry &cqe) {
  const u16 id =
      admin::acq_common_desc::command_id.get(cqe.acq_common_descriptor.command);

  if (id >= depth) {
    tprintf_e("ena", "Completion for command id %u, the queue has %u entries",
              id, depth);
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
int admin_queue::feature(admin::aq_opcode opcode, admin::aq_feature_id id,
                         Cmd &cmd, Resp &resp, dma_addr_t addr, u32 len) {
  // A feature the device does not list is not asked for. The device
  // attributes are what tells which other features there are.
  if (id != admin::aq_feature_id::device_attributes && !_dev->supports(id))
    return -EOPNOTSUPP;

  cmd.aq_common_descriptor.opcode = opcode;
  cmd.aq_common_descriptor.flags =
      len ? admin::aq_common_desc::ctrl_data_indirect.mask : 0;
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
    tprintf_e("ena", "Feature %u: command %u failed [%d]", to_underlying(id),
              to_underlying(opcode), rc);
  return rc;
}

int admin_queue::get_feature(admin::aq_feature_id id,
                             admin::get_feat_resp &resp, u8 version,
                             dma_addr_t addr, u32 len) {
  admin::get_feat_cmd cmd = {};

  cmd.feat_common.feature_version = version;
  return feature(admin::aq_opcode::get_feature, id, cmd, resp, addr, len);
}

int admin_queue::set_feature(admin::aq_feature_id id, admin::set_feat_cmd &cmd,
                             dma_addr_t addr, u32 len) {
  admin::set_feat_resp resp;

  return feature(admin::aq_opcode::set_feature, id, cmd, resp, addr, len);
}

int admin_queue::set_mem_addr(mem_addr &dst, dma_addr_t addr) const {
  if (addr >> _dev->dma_addr_bits()) {
    tprintf_e("ena", "DMA address has more bits than the device supports");
    return -EINVAL;
  }

  dst.mem_addr_low = lower_32_bits(addr);
  dst.mem_addr_high = u16(upper_32_bits(addr));
  return 0;
}

} // namespace ena
