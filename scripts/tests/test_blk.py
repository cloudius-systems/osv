# Copyright (C) 2026 Greg Burd
# BSD license; see LICENSE in the top-level directory.
from tests.testing import *
import os
import tempfile

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

# Run tst-blk-all-devices on a second NVMe controller, so that every per-CPU
# IO queue of the NVMe driver gets a request.  The root disk is the default
# virtio-blk one, vblk0, so the NVMe disk is vblk1.
@test
def blk_all_devices_nvme():
    global arch
    run_args = []
    if os.uname().machine != arch:
        run_args = ['--arch', arch]
    with tempfile.NamedTemporaryFile(prefix='osv-blk-', suffix='.img') as disk:
        disk.truncate(64 << 20)
        guest = Guest(['--second-nvme-image', disk.name,
                       '-e', '/tests/tst-blk-all-devices.so /dev/vblk1'],
                      run_py_args=run_args)
        wait_for_line(guest, 'PASS')
        guest.join()

# Boot with guest memory set to 0xff, the way firmware or an earlier kernel
# can leave it, and use an NVMe disk.  The driver's admin queue comes from
# aligned_new, which does not clear memory, so any of its state that lacks an
# initializer starts out nonzero.  -k loads the kernel directly, because the
# x86 BIOS disk boot cannot run from such memory, and the first 2 MiB stay
# zero: on x86 they hold the boot information that only the BIOS path writes.
@test
def blk_nvme_dirty_memory():
    global arch
    run_args = []
    if os.uname().machine != arch:
        run_args = ['--arch', arch]
    with tempfile.NamedTemporaryFile(prefix='osv-mem-') as mem, \
         tempfile.NamedTemporaryFile(prefix='osv-blk-', suffix='.img') as disk:
        mem.write(bytes(2 << 20))
        chunk = b'\xff' * (1 << 20)
        for _ in range(1022):
            mem.write(chunk)
        mem.flush()
        disk.truncate(64 << 20)
        backend = 'memory-backend-file,id=dirty,size=1G,mem-path=%s,share=off' % mem.name
        guest = Guest(['-k', '-m', '1G', '--second-nvme-image', disk.name,
                       '--pass-args=-object %s -machine memory-backend=dirty' % backend,
                       '-e', '--power-off-on-abort /tests/tst-blk-all-devices.so /dev/vblk1'],
                      run_py_args=run_args)
        wait_for_line(guest, 'PASS')
        guest.join()
