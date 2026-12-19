# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# Each CPU's page and malloc allocations must come from its own NUMA node.
# Boot tests/tst-numa-l2.cc on a two-node guest (two CPUs and 1 GB per
# node).  It prints SKIP where OSv does not read the firmware's NUMA table.

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

two_nodes = ('-object memory-backend-ram,id=m0,size=1G '
             '-numa node,nodeid=0,cpus=0-1,memdev=m0 '
             '-object memory-backend-ram,id=m1,size=1G '
             '-numa node,nodeid=1,cpus=2-3,memdev=m1')

@test
def numa_l2():
    manifest = os.path.join(osv_base, 'build/last/usr.manifest')
    with open(manifest) as f:
        if '/tests/tst-numa-l2.so' not in f.read():
            print('SKIP (not in the image)', end=' ')
            return
    run_args = ['-c', '4', '-m', '2G', '--pass-args=' + two_nodes]
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '/tests/tst-numa-l2.so'], run_py_args=run_args)
    line = next((l for l in guest.read_lines()
                 if l.startswith('numa-l2') or l.startswith('SKIP')), 'no result')
    guest.join()
    print(line, end=' ')
    if line.startswith('SKIP'):
        return
    assert line == 'numa-l2 PASSED', line
