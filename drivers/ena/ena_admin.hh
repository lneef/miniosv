/* SPDX-License-Identifier: BSD-3-Clause */

#pragma once

// The admin queue: commands go to the device through a submission ring and
// their completions come back through a completion ring. Several threads may
// run commands at the same time.
//
// Thread context only. The queue is not irq safe: its state is guarded by a
// mutex, and a command is polled for by the thread that runs it, which sleeps
// between the polls. So nothing here may be called from an interrupt handler,
// or with interrupts or preemption disabled. No interrupt path needs the
// queue: the driver keeps the admin interrupt masked (mask_irq()) and polls,
// and the event queue that shares the vector (ena_aenq.hh) has no state in
// common with this one.

#include <array>
#include <concepts>
#include <cstddef>
#include <type_traits>

#include <osv/mutex.h>

#include "base/ena_com.h"
#include "ena_dma.hh"

namespace ena {

// A command is at most one entry of the submission ring and starts with the
// common descriptor.
template <class T>
concept admin_command =
    std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> &&
    sizeof(T) <= sizeof(ena_admin_aq_entry) && requires(T cmd) {
      { cmd.aq_common_descriptor } -> std::same_as<ena_admin_aq_common_desc &>;
    };

// A response is the leading part of an entry of the completion ring.
template <class T>
concept admin_response =
    std::is_trivially_copyable_v<T> && sizeof(T) <= sizeof(ena_admin_acq_entry);

class admin_queue {
public:
  static constexpr u16 depth = 32;

  // Allocates the rings and hands them to the device, which must have been
  // reset (ena_com_dev_reset()). `dev` has to outlive the queue.
  int init(ena_com_dev &dev);

  // Frees the rings. No command may be waiting for its completion (stop()
  // sees to that if other threads run commands), and the device must not
  // write completions any more. Later commands fail with ENA_COM_NO_DEVICE.
  void destroy();

  // Fails the commands that wait for their completion and all later ones with
  // ENA_COM_NO_DEVICE, and returns once none is waiting any more.
  void stop();

  // Masks or unmasks the admin interrupt. The event queue raises the same
  // interrupt, so the mask covers it as well.
  void mask_irq(bool mask);

  // Runs a command and waits for its completion, which is copied to `resp`.
  // 0, or a negative ENA_COM_* value:
  //  - ENA_COM_NO_DEVICE: the queue does not run (any more)
  //  - ENA_COM_TIMER_EXPIRED: no completion in time; the queue stops running
  //  - ENA_COM_NO_SPACE: `depth` commands are waiting already; the queue
  //    stops running
  //  - otherwise what the device's completion status maps to. That includes
  //    ENA_COM_INVAL, which is also what a command returns whose id is still
  //    in use by an earlier one; only then the queue stops running
  template <admin_command Cmd, admin_response Resp>
  int exec(const Cmd &cmd, Resp &resp) {
    static_assert(offsetof(Cmd, aq_common_descriptor) == 0);
    return exec(&cmd, sizeof(cmd), &resp, sizeof(resp));
  }

  // GET_FEATURE in the given version of the feature's layout. Returns
  // ENA_COM_UNSUPPORTED without asking the device if it does not list the
  // feature. With `len` the device writes the feature's data to `addr`.
  int get_feature(ena_admin_aq_feature_id id, ena_admin_get_feat_resp &resp,
                  u8 version = 0, dma_addr_t addr = 0, u32 len = 0);

  // SET_FEATURE with the values in cmd.u. Returns ENA_COM_UNSUPPORTED without
  // asking the device if it does not list the feature. With `len` the device
  // reads further data at `addr`.
  int set_feature(ena_admin_aq_feature_id id, ena_admin_set_feat_cmd &cmd,
                  dma_addr_t addr = 0, u32 len = 0);

  // Writes the address of host memory into a command. ENA_COM_INVAL if the
  // device cannot address it.
  int set_mem_addr(ena_common_mem_addr &dst, dma_addr_t addr) const;

private:
  enum class cmd_status : u8 {
    submitted,
    completed,
    // By stop().
    aborted,
  };

  // What a waiting command needs, indexed by the command's id. Guarded by
  // _lock.
  struct context {
    void *resp = nullptr;
    u32 resp_size = 0;
    cmd_status status = cmd_status::submitted;
    // The status the device completed the command with.
    u8 comp_status = 0;
    bool occupied = false;
  };

  int exec(const void *cmd, size_t cmd_size, void *resp, size_t resp_size);
  int submit(const void *cmd, size_t cmd_size, void *resp, size_t resp_size,
             context *&ctx);
  int wait(context &ctx);
  void reap();
  void complete(const ena_admin_acq_entry &cqe);
  void release(context &ctx);

  template <class Cmd, class Resp>
  int feature(ena_admin_aq_opcode opcode, ena_admin_aq_feature_id id, Cmd &cmd,
              Resp &resp, dma_addr_t addr, u32 len);

  ena_com_dev *_dev = nullptr;
  // Guards the rings, the contexts and the state below. A sleeping lock,
  // never held across a poll's sleep.
  mutex _lock;

  dma_buf _sq;
  dma_buf _cq;
  volatile u32 *_sq_db = nullptr;
  // The ring positions count entries and are not wrapped at the depth.
  u16 _sq_tail = 0;
  u16 _cq_head = 0;
  // The phase bit of the entries of the current lap of each ring.
  u8 _sq_phase = 0;
  u8 _cq_phase = 0;

  u16 _next_id = 0;
  u32 _outstanding = 0;
  u32 _timeout_us = 0;
  bool _running = false;
  std::array<context, depth> _contexts{};
};

} // namespace ena
