# VirtIO Block Multiqueue I/O

## Overview

The virtio-blk driver can negotiate `VIRTIO_BLK_F_MQ` with the host and
operate multiple virtqueues, one selected per submitting CPU.  This lets
several vCPUs submit block I/O in parallel against independent rings
instead of serialising on a single queue lock.

The implementation lives entirely in `drivers/virtio-blk.cc` and
`drivers/virtio-blk.hh`; there is no separate generic block-multiqueue
framework.  Each queue is an ordinary virtio virtqueue guarded by its own
mutex.

## Queue assignment

A request is steered to a queue by the id of the CPU that submits it:

```c
int qid = sched::cpu::current()->id % _num_queues;
```

So a given CPU consistently uses the same ring, which keeps the request's
data structures warm in that CPU's cache and avoids cross-CPU contention
on the common path.

## Feature negotiation and initialization

When the host offers `VIRTIO_BLK_F_MQ`, the driver reads `num_queues`
from the device config and `probe_virt_queues()` sets up that many
virtqueues.  The probed count, capped at the number of CPUs, is
authoritative: a per-queue lock vector (`_queue_locks`) is sized to match, and
each queue gets its own completion thread.  More queues than CPUs would never
be used, because `make_request()` picks the queue by CPU.

```c
probe_virt_queues();
_num_queues = std::min<u32>(virtio_driver::_num_queues, sched::cpus.size());
...
_queue_locks = std::vector<mutex>(_num_queues);
```

## Submission path

`make_request()` selects the queue by CPU id and holds only that queue's
lock while building and kicking the descriptor chain:

```c
int qid = sched::cpu::current()->id % _num_queues;
WITH_LOCK(_queue_locks[qid]) {
    auto* queue = get_virt_queue(qid);
    // build descriptor, add to ring, kick
}
```

Two CPUs mapped to different queues never block each other here; two CPUs
mapped to the same queue (more vCPUs than queues) share that queue's lock.

## Completion path

Each queue has its own completion thread.  With several queues, thread i is
created pinned to CPU i.  `make_request()` sends CPU i's requests to queue i
(CPU i modulo the queue count when there are fewer queues than CPUs), so a
completion is handled on its queue's CPU.  Each thread has a 256 KB stack, as
the single thread did, so a device with N queues uses N of them.

With MSI-X the transport assigns one interrupt vector per virtqueue
(`setup_queue()` maps queue index i to MSI-X entry i), so a completion on any
queue raises that queue's own vector.  We register a per-queue ISR for every
vector; each ISR disables its own queue's interrupts and wakes that queue's
thread, and the interrupt manager moves the vector to the thread's CPU.

Without MSI-X (PCI INTx, or MMIO) one shared interrupt line does not say
which queue completed.  Its handler disables interrupts on every queue and
wakes every queue's thread.

Each thread sleeps until its own queue's used ring has pending completions
(re-arming that queue's interrupts and re-checking before it sleeps, so a
completion arriving during the check is never missed), then drains that
queue.  It takes no lock while draining: it is the queue's only consumer.  It
must not take the queue's submission lock, because a submitter sleeping in
`add_buf_wait()` for ring space holds that lock.

```c
void blk::req_done(int qid)
{
    auto* queue = get_virt_queue(qid);
    while (1) {
        virtio_driver::wait_for_queue(queue, &vring::used_ring_not_empty);
        // complete every finished request on this queue
        queue->wakeup_waiter();
    }
}
```

## Configuration

Enable multiqueue in QEMU by giving the device more than one queue and the
guest more than one vCPU:

```bash
qemu-system-x86_64 \
  -device virtio-blk-pci,drive=drive0,num-queues=4 \
  -drive file=disk.img,if=none,id=drive0 \
  -smp 4 \
  ...
```

`scripts/run.py` exposes this through the `--virtio-blk-queues` option so
test images can request multiple queues without hand-editing the QEMU
command line.  Its default is one queue, so `scripts/run.py -c 4` boots
with a single queue unless `--virtio-blk-queues` is given.  With one vCPU or one queue the driver behaves exactly as the
original single-queue path.

## Testing

Boot any image on a multi-vCPU guest with `num-queues > 1` (see the QEMU
invocation above) and drive concurrent I/O from multiple threads; each
submitting CPU exercises an independent ring.  The driver falls back to the
single-queue path automatically when the host offers one queue or the guest
has one vCPU, so existing single-queue tests continue to pass unchanged.

## References

- [VirtIO Block device specification](https://docs.oasis-open.org/virtio/virtio/v1.1/cs01/virtio-v1.1-cs01.html#x1-2430006)
