# Porting upstream ENA features

MiniOSv derives from the DPDK driver in `~/amzn-drivers/userspace/dpdk/ena/`.
Read the Linux implementation first (`kernel/linux/ena/` and
`kernel/linux/common/ena_com/`). Use Linux as the behavioral model where the
two differ. The upstream checkout used for this comparison is `9d5ca40`.

Trace a feature from its OS caller through its registers, admin commands,
events and packet descriptors. Search [drivers/ena](../drivers/ena/) for the
opcode, feature ID or descriptor mask before porting an upstream helper.
Several helpers share one local implementation. The tables give entry points.

| Local source | What belongs here |
|---|---|
| [defs/ena_defs.hh](../drivers/ena/defs/ena_defs.hh) and the `ena_*_defs.hh` it includes | Device wire layouts, enums and fields: registers, admin commands, descriptors |
| [ena_dma.hh](../drivers/ena/ena_dma.hh) | Contiguous DMA memory, ownership and physical addresses |
| [ena_controller.hh](../drivers/ena/ena_controller.hh) | Register access, reset, version, DMA width and feature bits |
| [ena_admin.cc](../drivers/ena/ena_admin.cc) and [ena_aenq.cc](../drivers/ena/ena_aenq.cc) | Admin command transport and asynchronous event ring |
| [ena.cc](../drivers/ena/ena.cc) and [ena.hh](../drivers/ena/ena.hh) | Probe, feature negotiation, event handlers, queue pairs and public API |
| [ena_wr.hh](../drivers/ena/ena_wr.hh) | Header-only packet submission and completion |

When updating definitions, compare against DPDK's `base/ena_defs/`. The headers
in [drivers/ena/defs](../drivers/ena/defs/) hold the definitions the driver uses
as C++: `ena_regs_defs.hh`, `ena_admin_defs.hh`, `ena_eth_io_defs.hh` and
`ena_common_defs.hh`. They omit the generated getter/setter blocks,
`ena_gen_info.h`, and every register, descriptor, enum and union alternative no
code here refers to. Take a definition a new feature needs from upstream in
the same form. Preserve the upstream wire layouts, masks and shifts.

| Upstream | MiniOSv |
|---|---|
| Prefix `ENA_ADMIN_`/`ena_admin_`, `ENA_ETH_IO_`/`ena_eth_io_`, `ENA_REGS_`, `ena_common_` | Namespace `ena::admin`, `ena::eth_io`, `ena::regs`, `ena` |
| `struct ena_admin_aq_create_sq_cmd` | `admin::aq_create_sq_cmd`, members named as upstream |
| `ENA_ETH_IO_TX_DESC_REQ_ID_HI_MASK` and `_SHIFT` | One `ena::field`, a static member below the struct member it lies in: `eth_io::tx_desc::req_id_hi` with `.mask`, `.shift`, `.width`, `.get(word)`, `.prep(value)`. A field named like its member has the suffix `_bits` |
| `ENA_REGS_CAPS_OFF`, `ENA_REGS_CAPS_RESET_TIMEOUT_MASK` | `regs::caps_off`, `regs::caps::reset_timeout` |
| `enum ena_admin_sq_direction`, `ENA_ADMIN_SQ_DIRECTION_TX` | `enum class admin::sq_direction`, `admin::sq_direction::tx`. A member that holds one enumerator has the enum as its type |
| `ENA_ADMIN_RSS_TCP4`, `ENA_ADMIN_LIST_ENTRY_SIZE_256B`, `ENA_ADMIN_LLQ_FEATURE_VERSION_1`, `ENA_ADMIN_LLQ_NUM_DESCS_BEFORE_HEADER_2` | An enumerator drops the words all enumerators of its enum start with, and gets a word in front where a digit would lead: `flow_hash_proto::tcp4`, `llq_ring_entry_size::size_256b`, `llq_feature_version::v1`, `llq_num_descs_before_header::descs_2` |
| `BIT(ENA_ADMIN_LINK_CHANGE)` | `ena::bit_of(admin::aenq_group::link_change)` |
| Count enumerators such as `ENA_ADMIN_RSS_PROTO_NUM` | Constants next to the enum: `admin::rss_proto_num` |

For Linux-only features such as flow steering or hardware
timestamps, take the required definitions from the matching Linux revision
and check their command and completion layouts against the local types.

## Platform and register access

| Upstream | MiniOSv equivalent |
|---|---|
| `ENA_REG_WRITE32(bus, v, reg)` | `ctrl.write(offset, v)` for a register, `ctrl.reg(offset)` for a queue's doorbell or unmask pointer |
| `ena_com_reg_bar_read32()`, `ENA_MMIO_READ_TIMEOUT` | `ctrl.read(offset)`. Check `controller::read_failed` before decoding the value |
| `ENA_MEM_ALLOC_COHERENT*`, `ENA_MEM_FREE_COHERENT` | `ena::dma_buf` owns zeroed contiguous memory. Raw rings use `dma_alloc()` and `dma_free()` |
| `ena_com_mem_addr_set()` | `admin.set_mem_addr(dst, phys)` checks the negotiated DMA width. Register pairs use `ena::lower_32_bits()` and `ena::upper_32_bits()` |
| `ENA_SPINLOCK_*`, `ENA_WAIT_EVENT_*` | Control paths use a sleeping `mutex` and poll completions in thread context |
| `ENA_MSLEEP`, `ENA_USLEEP`, `ena_delay_exponential_backoff_us()` | `sched::thread::sleep()` or `ena::poll_backoff(polls)`. Use an uptime deadline and `processor::spin_hint()` for a busy wait |
| `READ_ONCE*` | Volatile access to a field the device updates, such as a completion phase |
| `ENA_MEMCPY_TO_DEVICE_64(dst, src, bytes)` | `put_words(dst, src, bytes / sizeof(u64))` copies whole **64-bit words**. For a partial header word, `write_send()` copies the remaining bytes into a zeroed word before the MMIO store |
| `ena_trc_err/warn/info`, `ENA_COM_*` | `tprintf_e/w/i("ena", ...)` and negative errno for control operations |

A register access of the BAR is a plain load or store. The barriers upstream
gets from `writel()` or writes out are explicit here:

| Upstream barrier | MiniOSv equivalent |
|---|---|
| `writel()` (barrier before the store) | `ctrl.write()` calls `processor::store_barrier()` first. A store through a `ctrl.reg()` pointer has none: put `store_barrier()` before it, as the SQ doorbells, `aenq.enable()` and the interrupt unmask do |
| `readl()` (barrier after the load) | None. A direct `ctrl.read()` is a plain load |
| `dma_rmb()` after a phase check | `processor::load_barrier()` between reading the volatile phase and the payload, in the completion and event readers |
| `wmb()` before the LLQ copy | `processor::store_barrier()` in `write_send()` before the first `put_words()` |
| `mb()` before the AENQ head doorbell | `processor::full_barrier()` in `aenq.release()`, so the event reads are done first |

On [x64](../arch/x64/processor.hh), `store_barrier()` and `load_barrier()` are
compiler barriers and `full_barrier()` is `mfence`. On
[aarch64](../arch/aarch64/processor.hh) they are `dmb oshst`, `dmb oshld` and
`dsb sy`. The Tx path writes a write-combining LLQ BAR, so verify any required
hardware fencing when porting an MMIO sequence.

| Upstream controller operation | MiniOSv equivalent |
|---|---|
| `ena_com_mmio_reg_read_request_init()`, `ena_com_set_mmio_read_mode()` | `ctrl.init(regs, readless)` allocates and publishes the response buffer. `ctrl.destroy()` clears its registers and frees it |
| `ena_com_dev_reset()`, `ena_com_mmio_reg_read_request_write_dev_addr()` | `ctrl.reset(reason)` republishes the response address and obtains `ctrl.admin_timeout()` |
| `ena_com_validate_version()`, `ena_com_get_dma_width()` | `ctrl.check_version()`, then `ctrl.read_dma_width()` before using `ctrl.dma_addr_bits()` |
| `ena_com_check_supported_feature_id()`, `ena_com_get_cap()` | After `ctrl.set_attributes()`, use `ctrl.supports(id)` for a feature and `ctrl.has_cap(cap)` for a capability |

Direct register reads use the BAR immediately. A readless read takes a mutex
and spins for the matching response. Reset sleeps between status polls.
Keep these operations out of I/O interrupt handlers.

## Probe, admin commands and events

1. Probe enables PCI bus mastering, maps the register BAR and requests a
   write-combining mapping for the LLQ memory BAR. It initializes and resets
   the controller, checks the version and DMA width, then initializes the
   admin queue and AENQ. MSI-X entry 0 is shared by both and stays masked.
2. `ena_config_host_info()` sends host attributes **before** feature discovery.
   It sets the opcode and feature ID and uses `admin.exec()` directly. After
   success, the adapter owns the host-info DMA page for the device's lifetime.
3. `ena_get_dev_features()` calls `admin.get_feature(admin::aq_feature_id::device_attributes, resp)`.
   This query bypasses the initially empty feature bitmap. Its response feeds
   `ctrl.set_attributes()`, after which the feature helpers reject unadvertised
   IDs with `-EOPNOTSUPP`. Request and check the version for a versioned layout,
   as the extended queue limits query does.
4. Probe negotiates LLQ, calculates queue limits, checks checksum offloads,
   requests the maximum MTU, enables MSI-X and calls `aenq.enable()` to offer
   event slots. The caller subscribes to event groups later with `ena::aenq_init()`.

| Upstream admin operation | MiniOSv equivalent |
|---|---|
| `ena_com_admin_init()`, `ena_com_set_admin_polling_mode()` | `admin.init(ctrl)`, `aenq.init(ctrl)` and `admin.mask_irq(true)`. Each submitting thread polls |
| `ena_com_execute_admin_command()` | `admin.exec(cmd, resp)` infers the sizes. Zero-initialize the command, put the common descriptor first and set its opcode |
| `ena_com_get_feature()`, `ena_com_get_feature_ex()` | `admin.get_feature(id, resp, version, addr, len)`. Version, address and length default to zero |
| SET_FEATURE | `admin.set_feature(id, cmd, addr, len)`. Fill the feature payload in a zero-initialized command. For indirect data pass its physical address and length in bytes |
| `ena_com_get_dev_attr_feat()`, `ena_com_get_offload_settings()` | `ena_get_dev_features()`, `ena_check_offloads()` |
| `ena_com_allocate_host_info()`, `ena_com_set_host_attributes()` | `ena_config_host_info()` |
| `ena_com_config_dev_mode()`, `ena_com_set_dev_mtu()`, `ena_com_get_dev_basic_stats()` | `ena_config_llq()`, `ena_set_max_mtu()`, `ena::get_basic_stats()` |
| `ena_com_set_aenq_config()`, `ena_com_aenq_intr_handler()` | `ena::aenq_init()` subscribes, `ena::poll_aenq()` dispatches through `ena_handle_aenq_event()` |
| `ena_com_admin_aenq_enable()` | `aenq.enable()` writes the initial head doorbell |
| `ena_com_abort_admin_commands()`, `ena_com_wait_for_abort_completion()` | `admin.stop()` closes submission and waits for outstanding callers. `admin.destroy()` frees the rings |

For a command-scoped DMA payload, follow `rss_set_hash_function()`. Allocate
a `ctrl_buf<T>`, check `virt`, populate the buffer and pass `phys` and `bytes`
to the helper. A retained device address needs a longer-lived owner, as in
host-info setup. Concurrent admin callers share 32 slots. A timeout, full
queue or occupied next command ID stops submission. Later calls return
`-ENODEV`. A device completion reporting resource busy maps to `-EAGAIN`.

For a new event group, add its bit to `aenq_groups` in `ena_device_init()`
and handle it in `ena_handle_aenq_event()`. Probe intersects the requested
groups with device support. One caller polls the AENQ. A time-sensitive
feature such as keep-alive also needs a caller that polls at the required cadence.

## Queue pairs, RSS and teardown

After probe, call `ena::aenq_init()`, create each pair, then pass the created
Rx queues to `ena::rss_init()` if configuring RSS. Post receive buffers before
starting traffic. [The ENA benchmark](../demos/20-ena_bench.cc) shows the sequence.

| Upstream queue operation | MiniOSv equivalent |
|---|---|
| `ena_com_create_io_queue()`, `ena_com_get_io_handlers()`, `ena_com_destroy_io_queue()` | The caller owns an `ena::qp` and uses `ena::create_qp()` and `ena::destroy_qp()` |
| `ena_com_create_io_cq()`, `ena_com_destroy_io_cq()` | `create_cq()`, `destroy_cq()`. The CQ ring is page-aligned and its entry size is programmed in 32-bit words |
| `ena_com_create_io_sq()`, `ena_com_destroy_io_sq()` | `create_sq()`, `destroy_sq()`. Create the CQ first, pass its device index to CREATE_SQ, and unwind partial creation in reverse order |
| `ena_com_set_hash_function()`, `ena_com_set_hash_ctrl()`, `ena_com_indirect_table_set()` | `rss_set_hash_function()`, `rss_set_hash_fields()`, `rss_set_table()` inside `ena::rss_init()` |

**Queue limits.** Probe can succeed after LLQ negotiation fails. Creating a
Tx queue then returns `-EOPNOTSUPP`. The supported layout uses 256-byte
entries, two descriptors before the inline header and multiple descriptors
per continuation entry. Queue depths must be powers of two within the
legacy or extended device limits. `ena_calc_io_queue_size()` caps Tx depth at
`max_wide_llq_depth` or halves it when the device reports zero. Creation
requires room for four data descriptors plus metadata and, when burst-limited,
enough LLQ entries for that whole send. Changing the layout or SGL limit
affects negotiation, queue creation, posting and completion credit accounting.

**Queue identity.** CREATE_CQ and CREATE_SQ return their own device indices.
The RSS table field named `cq_idx` takes the **Rx SQ index** (`qp.rx.idx`).
`rss_init()` fills the table round-robin and retains no software copy.
Unsupported hash function or field settings leave their device defaults in
effect. A table-programming failure propagates to the caller.

**Interrupts.** A polled pair has no handler. For an interrupt-driven pair,
both CQs share MSI-X entry `1 + index`. Initialize the callback context before
`create_qp()` because the handler can run before it returns. Keep the handler
nonblocking and serialize access to each queue. `qp_irq` unmasks through the
Tx CQ after the callback. `destroy_qp()` masks the vector and waits for an
RCU grace period before destroying the queues and releasing the vector.

**Interrupt moderation.** `qp_attr::rx_irq_delay` and `tx_irq_delay` are fixed
for the pair's lifetime. `create_qp()` hands them to the device with the first
unmask. Later unmasks carry the same delays with `no_moderation_update` set,
so the interrupt path stays one register write. A delay is divided by the
device's resolution and rounded down, so one below the resolution is none. A
positive delay returns `-EOPNOTSUPP` on a device without the feature. It
returns `-EINVAL` on a polled pair or when its units exceed the 15-bit
register field, as does a negative delay. Linux' adaptive Rx moderation
(`net_dim` in `ena_adjust_adaptive_rx_intr_moderation()`) is not ported.

Measured on c8in.large (2026-12-04, resolution 1 usec), not documented by the
device: a delay is the minimum time between the pair's previous interrupt and
the next one raised for a completion of that direction. A completion of the
other direction still raises its interrupt after its own delay, and that
interrupt reports both queues. Delays above 256 usec act like 256.

**Removal and reset.** The caller destroys its pairs before adapter removal.
`ena_remove()` requests a shutdown reset, stops admin callers and releases the
event ring, admin rings and persistent DMA memory before unmapping the BARs.
A runtime recovery port must quiesce queue users, recreate queues after reset
and restore event subscriptions and RSS with the newly returned queue IDs.

## Posting and completing packets

| Upstream data path | MiniOSv equivalent |
|---|---|
| `ena_com_io_sq`, `ena_com_io_cq` | `tx_queue` / `rx_queue` and `send_cq` / `recv_cq` |
| `ena_com_prepare_tx()`, `ena_com_is_doorbell_needed()`, `ena_com_write_sq_doorbell()` | `post_send(q, wrs)` maps each `send_wr::sgl`, emits metadata for every packet and rings the doorbell within the negotiated burst limit |
| `ena_com_free_q_entries()`, `ena_com_sq_have_enough_space()` | `sq::free()` leaves one slot unused. A send fits when `q.free() >= llq_entries(wr)` |
| `ena_com_tx_comp_req_id_get()`, `ena_com_comp_ack()` | `poll_send_cq(cq, wc)` fills `wc` with IDs and status and returns the completion count. The caller releases each completed ID's LLQ entries with `q.release(entries)` |
| `ena_com_add_single_rx_desc()`, `ena_com_rx_pkt()` | `post_recv(q, wrs)` rings its own doorbell. `poll_recv_cq(cq, q, wc)` fills `wc` with ID, length, offset and status, releases Rx credits and returns the completion count |
| `ena_com_cq_inc_head()`, phase checks | `ring_pos::advance()`, `cq::next()` |
| `ena_com_update_intr_reg()`, `ena_com_unmask_intr()` | `irq_unmask_value()` composes the register value. `qp_irq::unmask()` writes the pair's fixed one: with `irq_delays::update` once in `create_qp()`, with `irq_delays::keep` after every handler call |
| `ena_com_init_interrupt_moderation()`, `ena_com_update_nonadaptive_moderation_interval_rx/tx()` | `ena_init_irq_moderation()` reads the delay unit into `adapter->irq_delay_resolution`. `create_qp()` converts `qp_attr::rx_irq_delay` and `tx_irq_delay` |

Both post calls return the **number of requests accepted** from the start of
the batch. Size the Tx ring so the largest send fits in its `depth - 1` usable
entries. After a short post, reclaim enough credits for the first pending
request before retrying the suffix. Track buffers by request ID and keep
DMA-referenced bytes valid until completion. Save each send's LLQ entry count
before reusing its work request. On Rx, packet data begins at the posted
buffer plus the completion's byte offset. The driver asserts both FIRST and LAST.
Multi-buffer Rx requires assembly across descriptors and crediting each buffer.

For an offload, trace capability discovery, the caller's packet preparation
and `tx_meta` through to `write_send()`. For example, when `adapter->l4_partial`
is set, the benchmark seeds the UDP checksum with the pseudo-header sum.
For a new completion format, select the CQ descriptor type at queue creation,
implement `phase()` for it, and decode the negotiated layout into the WC type.

## Validation

Build with `make arch=x64 app=tests` and boot with `./scripts/run.py` on a KVM
host. Look for `RESULT: ALL ENA TESTS PASSED`. The [ENA suite](../tests/os-ena.cc)
uses `test_bar` for controller transactions and failure paths, simulated rings
for packet layout, credits and wraparound, and a callback test for IRQ rearming.
The burst test checks the accepted count and final doorbell value. To verify
each burst boundary, trace the doorbell writes within a batch. The default
build enables ENA on x64 for write-combining LLQ.

On an EC2 instance pair, exercise the device exchange the port changes.
For admin or AENQ work, check the command result or trigger and poll the event.
For RSS, send varied flows and verify traffic on the intended Rx queues.
For IRQ work, check repeated delivery after rearm. For LLQ or offload changes,
check payload and checksum at the peer across the affected packet sizes.
