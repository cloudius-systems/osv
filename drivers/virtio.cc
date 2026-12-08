/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <errno.h>
#include <string.h>
#include <atomic>
#include <algorithm>

#include "drivers/virtio.hh"
#include "virtio-vring.hh"
#include <osv/debug.h>
#include "osv/trace.hh"
#include <osv/kernel_config_logger_debug.h>

TRACEPOINT(trace_virtio_wait_for_queue, "queue(%p) have_elements=%d", void*, int);

namespace virtio {

// Process-wide MSI-X vector budget shared by all virtio devices.  The x86-64
// IDT exposes 224 usable vectors (32..255); GSI/legacy IRQs, the APIC timer
// and a few IPIs also consume some, so we hand out at most a conservative
// fraction to per-queue MSI-X and leave headroom.  Each multiqueue device caps
// its interrupt-bearing queue count against what remains here so that a
// high-vCPU guest with several such devices still boots.  This is a soft cap:
// it only limits how many queues a device arms with a distinct interrupt, not
// how many virtqueues exist.
static std::atomic<int> msix_vector_budget{192};

unsigned virtio_driver::reserve_msix_vectors(unsigned want)
{
    if (want == 0) {
        return 0;
    }
    int remaining = msix_vector_budget.load(std::memory_order_relaxed);
    while (true) {
        if (remaining <= 0) {
            // Pool empty: still allow a single vector so the device is usable
            // (it will run single-queue / shared-interrupt).
            return 1;
        }
        unsigned grant = std::min<unsigned>(want, (unsigned)remaining);
        if (msix_vector_budget.compare_exchange_weak(
                remaining, remaining - (int)grant,
                std::memory_order_relaxed)) {
            return grant;
        }
        // remaining reloaded by compare_exchange_weak; retry.
    }
}

virtio_driver::virtio_driver(virtio_device& dev)
    : hw_driver()
    , _dev(dev)
    , _num_queues(0)
    , _cap_indirect_buf(false)
{
    for (unsigned i = 0; i < max_virtqueues_nr; i++) {
        _queues[i] = nullptr;
    }

    // Initialize device
    _dev.init();

    // Step 1 - make sure the device is reset
    reset_device();

    // Steps 2 & 3 - acknowledge device
    add_dev_status(VIRTIO_CONFIG_S_ACKNOWLEDGE);
    add_dev_status(VIRTIO_CONFIG_S_DRIVER);
}

virtio_driver::~virtio_driver()
{
    reset_device();
    free_queues();
}

void virtio_driver::setup_features()
{
    int error = setup_features_checked();
    assert(error == 0);
}

// Returns 0, or ENODEV when a modern device refuses the negotiated subset by
// clearing FEATURES_OK.  The device is then unusable: this sets FAILED (virtio
// spec 3.1.1) and features_refused(), and the driver's constructor must stop
// there.  The device is reset when the driver is deleted.
int virtio_driver::setup_features_checked()
{
    // Step 4 - negotiate features
    u64 dev_features = get_device_features();
    u64 drv_features = this->get_driver_features();

    u64 subset = dev_features & drv_features;

    //notify the host about the features in used according
    //to the virtio spec
    for (int i = 0; i < 64; i++)
        if (subset & (1 << i))
            virtio_d("%s: found feature intersec of bit %d\n", __FUNCTION__,  i);

    if (subset & (1 << VIRTIO_RING_F_INDIRECT_DESC))
        set_indirect_buf_cap(true);

    if (subset & (1 << VIRTIO_RING_F_EVENT_IDX))
        set_event_idx_cap(true);

    set_guest_features(subset);

    if (_dev.is_modern()) {
        //
        // Step 5 - confirm features (only applies to modern devices)
        add_dev_status(VIRTIO_CONFIG_S_FEATURES_OK);
        //
        // Step 6 - re-read device status to ensure the FEATURES_OK bit is still set
        if (!(get_dev_status() & VIRTIO_CONFIG_S_FEATURES_OK)) {
            virtio_e("%s: device refused features %llx", get_name().c_str(), (unsigned long long)subset);
            add_dev_status(VIRTIO_CONFIG_S_FAILED);
            _features_refused = true;
            return ENODEV;
        }
    }
    return 0;
}

void virtio_driver::dump_config()
{
    _dev.dump_config();

#if CONF_logger_debug
    auto device_features = get_device_features();
    virtio_d("    virtio features: ");

    for (int i = 0; i < 64; i++) {
        virtio_d(" %d ", 0 != (device_features & (1 << i)));
    }
#endif
}

void virtio_driver::reset_device()
{
    set_dev_status(0);
}

void virtio_driver::free_queues()
{
    for (unsigned i = 0; i < max_virtqueues_nr; i++) {
        if (nullptr != _queues[i]) {
            delete (_queues[i]);
            _queues[i] = nullptr;
        }
    }
}

bool virtio_driver::kick(int queue)
{
    _dev.kick_queue(queue);
    return true;
}

void virtio_driver::probe_virt_queues()
{
    u16 qsize = 0;

    do {

        if (_num_queues >= max_virtqueues_nr) {
            return;
        }

        // Read queue size
        _dev.select_queue(_num_queues);
        qsize = _dev.get_queue_size();
        if (0 == qsize) {
            break;
        }

        // Init a new queue
        vring* queue = new vring(this, qsize, _num_queues);
        _queues[_num_queues] = queue;

        // Activate queue
        _dev.setup_queue(queue);
        _dev.activate_queue(_num_queues);
        _num_queues++;

        // Debug print
        virtio_d("Queue[%d] -> size %d, paddr %x\n", (_num_queues-1), qsize, queue->get_paddr());

    } while (true);
}

vring* virtio_driver::get_virt_queue(unsigned idx)
{
    if (idx >= _num_queues) {
        return nullptr;
    }

    return _queues[idx];
}

void virtio_driver::wait_for_queue(vring* queue, bool (vring::*pred)() const)
{
    sched::thread::wait_until([queue,pred] {
        bool have_elements = (queue->*pred)();
        if (!have_elements) {
            queue->enable_interrupts();

            // we must check that the ring is not empty *after*
            // we enable interrupts to avoid a race where a packet
            // may have been delivered between queue->used_ring_not_empty()
            // and queue->enable_interrupts() above
            have_elements = (queue->*pred)();
            if (have_elements) {
                queue->disable_interrupts();
            }
        }

        trace_virtio_wait_for_queue(queue, have_elements);
        return have_elements;
    });
}

u64 virtio_driver::get_device_features()
{
    return _dev.get_available_features();
}

void virtio_driver::set_guest_features(u64 features)
{
    // Write negotiated features to the device
    _dev.set_enabled_features(features);
    // Save negotiated features
    _enabled_features = features;
}

bool virtio_driver::get_guest_feature_bit(int bit)
{
    return (_enabled_features & (1 << bit)) != 0;
}

u8 virtio_driver::get_dev_status()
{
    return _dev.get_status();
}

void virtio_driver::set_dev_status(u8 status)
{
    _dev.set_status(status);
}

void virtio_driver::add_dev_status(u8 status)
{
    _dev.set_status(get_dev_status() | status);
}

void virtio_driver::virtio_conf_read(u32 offset, void* buf, int length)
{
    unsigned char* ptr = reinterpret_cast<unsigned char*>(buf);
    for (int i = 0; i < length; i++)
        ptr[i] = _dev.read_config(offset + i);
}

void virtio_driver::virtio_conf_write(u32 offset, const void* buf, int length)
{
    const unsigned char* ptr = reinterpret_cast<const unsigned char*>(buf);
    for (int i = 0; i < length; i++)
        _dev.write_config(offset + i, ptr[i]);
}

}
