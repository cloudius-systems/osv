# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# --idle-spin-max must cap how long an idle CPU polls for work before it
# halts.  tests/misc-idle-spin.cc reports the median length of the polling
# stretches that end in a halt; boot it with the default cap (500 us), with
# --idle-spin-max=200 and with --idle-spin-max=0, and check that a cap above
# the limit is refused.

from tests.testing import *
import os
import re

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

def boot(kernel_args, wait_for):
    run_args = []
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', kernel_args + '/tests/misc-idle-spin.so'], run_py_args=run_args)
    line = wait_for_line_contains(guest, wait_for)
    guest.join()
    return line

def median_spin_us(kernel_args=''):
    line = boot(kernel_args, 'idle-spin ')
    m = re.search(r'idle-spin median_us=([0-9.]+) ', line)
    assert m, line
    return float(m.group(1))

@test
def idle_spin_max():
    manifest = os.path.join(osv_base, 'build/last/usr.manifest')
    with open(manifest) as f:
        if '/tests/misc-idle-spin.so' not in f.read():
            print('SKIP (the probe is not in the image)', end=' ')
            return
    default = median_spin_us()
    capped = median_spin_us('--idle-spin-max=200 ')
    zero = median_spin_us('--idle-spin-max=0 ')
    print('median idle spin %.1f us default, %.1f us at 200, %.1f us at 0' %
          (default, capped, zero), end=' ')
    assert 400 <= default <= 650, default
    assert 160 <= capped <= 260, capped
    assert zero <= 20, zero
    line = boot('--idle-spin-max=501 ', "the argument for option '--idle-spin-max'")
    assert line.endswith('must be from 0 to 500'), line
