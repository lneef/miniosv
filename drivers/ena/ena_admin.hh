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
#include <chrono>
#include <concepts>
#include <cstddef>
#include <type_traits>

#include <osv/mutex.h>

#include "ena_controller.hh"
#include "ena_dma.hh"

namespace ena {

// A command: at most one submission ring entry, the common descriptor first.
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

  // Allocates the rings and hands them to `dev`, which must outlive the queue.
  int init(controller &dev);

  // Frees the rings. Later commands fail with -ENODEV.
  void destroy();

  // Fails waiting and later commands with -ENODEV; returns once none waits.
  void stop();

  // Masks or unmasks the admin interrupt, which the event queue shares.
  void mask_irq(bool mask);

  // Runs a command and waits for its completion, which is copied to `resp`.
  template <admin_command Cmd, admin_response Resp>
  int exec(const Cmd &cmd, Resp &resp) {
    static_assert(offsetof(Cmd, aq_common_descriptor) == 0);
    return exec(&cmd, sizeof(cmd), &resp, sizeof(resp));
  }

  // GET_FEATURE in the given version of the feature's layout.
  int get_feature(ena_admin_aq_feature_id id, ena_admin_get_feat_resp &resp,
                  u8 version = 0, dma_addr_t addr = 0, u32 len = 0);

  // SET_FEATURE with the values in cmd.u.
  int set_feature(ena_admin_aq_feature_id id, ena_admin_set_feat_cmd &cmd,
                  dma_addr_t addr = 0, u32 len = 0);

  // Writes the address of host memory into a command.
  int set_mem_addr(ena_common_mem_addr &dst, dma_addr_t addr) const;

private:
  enum class cmd_status : u8 {
    submitted,
    completed,
    // By stop().
    aborted,
  };

  // What a waiting command needs, indexed by its id. Guarded by _lock.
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

  controller *_dev = nullptr;
  // Guards the rings, the contexts and the state below. Not held over a sleep.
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
  std::chrono::microseconds _timeout{0};
  bool _running = false;
  std::array<context, depth> _contexts{};
};

} // namespace ena
