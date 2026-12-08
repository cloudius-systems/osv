#!/usr/bin/env python3
# Copyright (C) 2026 Greg Burd. BSD license, see LICENSE.
"""Host sanitizer checks of exact production syscall bodies and core/numa.cc.

linux.cc cannot be linked on Linux (scheduler/OSv syscall dispatcher). Extract
its complete NUMA policy block and getcpu block without rewriting either body;
replace only the scheduler and logging. Private immutable topology is populated
with compact fixtures; firmware ingestion has its own tst-numa-parser.py suite.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'linux.cc').read_text()
policy = source[source.index('#define MPOL_DEFAULT'):source.index('#if CONF_syscall_sys_sched_getaffinity')]
cpu = source[source.index('#if CONF_syscall_sys_getcpu'):source.index('#if CONF_syscall_sys_set_robust_list')]
cases = ['default', 'allowed', 'bounds', 'flags', 'reset', 'high-padding',
         'placement', 'cpu', 'unaligned', 'physical']
(root / 'build').mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(prefix='numa-query-', dir=root / 'build') as tmp:
    tmp = Path(tmp)
    (tmp / 'osv').mkdir()
    (tmp / 'osv/sched.hh').write_text('''#pragma once
namespace sched {
struct cpu { unsigned id; static cpu* current(); };
inline cpu current_cpu{0};
inline cpu* cpu::current() { return &current_cpu; }
}
''')
    (tmp / 'osv/debug.hh').write_text('#pragma once\ninline void debugf(const char*, ...) {}\n')
    (tmp / 'osv/drivers_config.h').write_text('#define CONF_drivers_acpi 0\n')
    (tmp / 'query-bodies.hh').write_text(policy + '\n' + cpu)
    exe = tmp / 'numa-queries'
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-O1', '-g',
                    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-fno-omit-frame-pointer', '-no-pie',
                    '-DCONF_syscall_get_mempolicy=1', '-DCONF_syscall_set_mempolicy=1',
                    '-DCONF_syscall_sys_getcpu=1',
                    '-I' + str(tmp), '-I' + str(root / 'include'),
                    str(root / 'tests/tst-numa-queries.cc'), '-o', str(exe)], check=True)
    failures = []
    for case in cases:
        result = subprocess.run([str(exe), case], timeout=15,
                                stdout=subprocess.PIPE, text=True)
        print(result.stdout, end='', flush=True)
        if result.returncode:
            failures.append(case)
    print(f'{len(cases)-len(failures)}/{len(cases)} passed; failures: {failures}', flush=True)
    raise SystemExit(bool(failures))
