# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# The load balancers of many busy CPUs must not pile threads onto one idle
# CPU.  Boot tests/tst-sched-overshoot.cc on 10 vCPUs: with fewer, too few
# balancers send at once for a pile-up to show (the default 4-vCPU run of the
# test passes even when the balancer piles up).

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

@test
def sched_overshoot():
    manifest = os.path.join(osv_base, 'build/last/usr.manifest')
    with open(manifest) as f:
        if '/tests/tst-sched-overshoot.so' not in f.read():
            print('SKIP (the test is not in the image)', end=' ')
            return
    run_args = ['-c', '10']
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '/tests/tst-sched-overshoot.so'], run_py_args=run_args)
    line = wait_for_line_starts(guest, ('PASS', 'FAIL', 'SKIP'))
    guest.join()
    print(line, end=' ')
    assert line.startswith('PASS'), line
