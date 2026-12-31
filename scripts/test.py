#!/usr/bin/env python3
import subprocess
import argparse
import glob
import time
import sys
import os
import tempfile
import threading
import traceback
import concurrent.futures

import tests.test_abort as test_abort
import tests.test_blk as test_blk
import tests.test_net as test_net
import tests.test_tracing as test_tracing
import tests.test_zfs_arc_max as test_zfs_arc_max
import tests.test_idle_spin_max as test_idle_spin_max
import tests.test_uid as test_uid
import tests.test_numa_l2 as test_numa_l2
import tests.test_fork_arc_evict as test_fork_arc_evict
import tests.test_sched_overshoot as test_sched_overshoot

from operator import attrgetter
from tests.testing import *

host_arch = os.uname().machine

os.environ["LC_ALL"]="C"
os.environ["LANG"]="C"

disabled_list= [
    "tst-dns-resolver.so",
    "tst-dns-resolver",
    "tst-ipv6-internet.so", # needs live IPv6 internet; run manually (see its header)
    "tst-ipv6-internet",
    "tst-feexcept.so", # On AArch64 the tests around floating point exceptions (SIGFPE) fail even on KVM - see issue #1150
    "tst-feexcept",
]

qemu_disabled_list= [
    "tcp_close_without_reading_on_fc"
]

firecracker_disabled_list= [
    "blk_all_devices_nvme",
    "blk_nvme_dirty_memory",
    "tracing_smoke_test",
    "tcp_syncache_flood_on_qemu",
    "tcp_close_without_reading_on_qemu"
]

linux_ld_disabled_list= [
    "blk_all_devices_nvme",
    "blk_nvme_dirty_memory",
    "tracing_smoke_test",
    "tcp_close_without_reading_on_fc",
    "tcp_syncache_flood_on_qemu",
    "tcp_close_without_reading_on_qemu"
]

if host_arch == 'aarch64':
    linux_ld = '/lib/ld-linux-aarch64.so.1'
else:
    linux_ld = '/lib64/ld-linux-x86-64.so.2'

# Tests that need a scratch NVMe disk, with the arguments they get.  Such a test
# boots from NVMe (vblk0) and gets a fresh scratch image as a second NVMe disk
# (vblk1); with another hypervisor it runs without arguments and SKIPs.
scratch_nvme_tests = {
    "tst-blk-inflight.so": "vblk1 100000 32",
}

# Tests that need a guest with no hardware random number source (run.py
# --no-rng).  With another hypervisor they get its usual devices, and skip
# if those include a hardware source.
no_rng_tests = [
    "tst-random-seed.so",
]

# Tests that also run on a root disk with four virtio-blk queues and four
# vCPUs (the driver uses at most one queue per CPU): once with an MSI-X vector
# per queue, and once with vectors=0, where the device has no MSI-X and one
# shared interrupt must wake every queue's completion thread.  The default
# run, with one queue, reaches neither path.  These runs pass the test its
# disk, so that it fails if it cannot submit I/O on every queue.
multiqueue_blk_tests = ["tst-mq-smoke.so"]
multiqueue_blk_args = [
    ['-c', '4', '--virtio-blk-queues', '4'],
    ['-c', '4', '--virtio-blk-queues', '4', '--pass-args=-global virtio-blk-pci.vectors=0'],
]

class TestRunnerTest(SingleCommandTest):
    def __init__(self, name):
        super(TestRunnerTest, self).__init__(name, '%s /tests/%s' % (linux_ld if cmdargs.linux_ld else '', name))

    def run(self):
        if self.name in no_rng_tests and self.hypervisor == 'qemu':
            run_command_in_guest(self.command, hypervisor=self.hypervisor,
                                 run_py_args=self.run_py_args + ['--no-rng']).join()
            return
        if self.name in multiqueue_blk_tests and self.hypervisor == 'qemu':
            super(TestRunnerTest, self).run()
            for extra in multiqueue_blk_args:
                run_command_in_guest(self.command + ' /dev/vblk0', hypervisor=self.hypervisor,
                                     run_py_args=self.run_py_args + extra).join()
            return
        scratch_args = scratch_nvme_tests.get(self.name)
        if scratch_args is None or self.hypervisor != 'qemu':
            super(TestRunnerTest, self).run()
            return
        with tempfile.TemporaryDirectory() as tmp:
            image = os.path.join(tmp, 'scratch.qcow2')
            subprocess.check_call(['qemu-img', 'create', '-q', '-f', 'qcow2', image, '128M'])
            args = self.run_py_args + ['--nvme', '--second-nvme-image', image]
            run_command_in_guest(self.command + ' ' + scratch_args, hypervisor=self.hypervisor,
                                 run_py_args=args).join()

# Not all files in build/release/tests/tst-*.so may be on the test image
# (e.g., some may have actually remain there from old builds) - so lets take
# the list of tests actually in the image form the image's manifest file.
test_files = []
is_comment = re.compile("^[ \t]*(|#.*|\\[manifest])$")
is_test = re.compile("^/tests/tst-.*")

def running_with_kvm_on(arch, hypervisor):
    if os.path.exists('/dev/kvm') and arch == host_arch and hypervisor in ['qemu', 'qemu_microvm', 'firecracker']:
        return True
    return False

def collect_tests():
    with open(cmdargs.manifest, 'r') as f:
        for line in f:
            line = line.rstrip();
            if is_comment.match(line): continue;
            components = line.split(": ", 2);
            guestpath = components[0].strip();
            hostpath = components[1].strip()
            if is_test.match(guestpath):
                test_files.append(guestpath);
    add_tests((TestRunnerTest(os.path.basename(x)) for x in test_files))

java_test_commands_file = 'modules/java-tests/test_commands'

def collect_java_tests():
    if not os.path.exists(java_test_commands_file):
        return
    with open(java_test_commands_file, 'r') as f:
        for line in f:
            line = line.rstrip();
            if is_comment.match(line): continue;
            components = line.split(": ", 2);
            test_name = components[0].strip();
            test_command = components[1].strip()
            add_tests([SingleCommandTest(test_name, linux_ld + ' ' + test_command if cmdargs.linux_ld else test_command)])

def run_test(test):
    sys.stdout.write("  TEST %-35s" % test.name)
    sys.stdout.flush()

    start = time.time()
    try:
        test.set_run_py_args(run_py_args)
        test.set_hypervisor(cmdargs.hypervisor)
        test.run()
    except:
        sys.stdout.write("Test %s FAILED\n" % test.name)
        sys.stdout.flush()
        raise
    end = time.time()

    duration = end - start
    sys.stdout.write(" OK  (%.3f s)\n" % duration)
    sys.stdout.flush()

def is_not_skipped(test):
    return test.name not in disabled_list

def run_tests_in_single_instance():
    run([test for test in tests if not isinstance(test, TestRunnerTest)])

    disabled_tests = ' '.join(disabled_list)
    args = run_py_args + ["-s", "-e", "/testrunner.so -d %s" % (disabled_tests)]
    if subprocess.call(["./scripts/run.py"] + args):
        exit(1)

def run(tests):
    if cmdargs.jobs > 1:
        run_in_parallel(sorted(tests, key=attrgetter('name')))
        return
    for test in sorted(tests, key=attrgetter('name')):
        if is_not_skipped(test):
            run_test(test)
        else:
            sys.stdout.write("  TEST %-35s SKIPPED\n" % test.name)
            sys.stdout.flush()

# With -j, sys.stdout becomes a ThreadOutput: what a thread running a test
# writes is kept, and printed in one piece when the test ends, so the output
# of tests that run at once doesn't interleave.  A thread that collects a
# guest's output keeps it with the output of the test that started the guest
# (see SupervisedProcess).
class ThreadOutput:
    def __init__(self, out):
        self.out = out
        self.lock = threading.Lock()
        self.local = threading.local()

    def write(self, s):
        buffer = getattr(self.local, 'buffer', None)
        if buffer is None:
            with self.lock:
                return self.out.write(s)
        buffer.append(s)
        return len(s)

    def flush(self):
        if getattr(self.local, 'buffer', None) is None:
            self.out.flush()

    def __getattr__(self, name):
        return getattr(self.out, name)

    def current_buffer(self):
        return getattr(self.local, 'buffer', None)

    def use_buffer(self, buffer):
        self.local.buffer = buffer

    def run_buffered(self, f, buffer):
        self.local.buffer = buffer
        try:
            return f()
        finally:
            with self.lock:
                self.out.write(''.join(buffer))
                self.out.flush()
            self.local.buffer = None

# A test that run_in_parallel() started: its output so far, and its guests.
class RunningTest:
    def __init__(self, test):
        self.test = test
        self.start = time.time()
        self.output = []
        self.guests = []
        self.reported = False
        self.timed_out = False

    # The last lines of the console output of the test's latest guest (which
    # is kept even when it isn't printed), indented.
    def guest_output_tail(self, lines):
        if not self.guests:
            return '    (no guest started yet)'
        tail = self.guests[-1].output.splitlines()[-lines:]
        return '\n'.join('    ' + line for line in tail) or '    (no guest output yet)'

def run_test_in_parallel(r):
    def run_and_report():
        try:
            run_test(r.test)
            return True
        except:
            traceback.print_exc(file=sys.stdout)
            return False
    # The test's guests keep their disk overlay and QEMU monitor socket in
    # this directory (see set_test_dir()).
    with tempfile.TemporaryDirectory(prefix='osv-test-') as test_dir:
        set_test_dir(test_dir, r.guests)
        try:
            return sys.stdout.run_buffered(run_and_report, r.output)
        finally:
            set_test_dir(None)

# Tests that measure time spans short enough for the host's scheduling to
# stretch them: with -j they run alone, after all other tests.
# idle_spin_max checks how long an idle vCPU polls before it halts, in
# microseconds, and with 16 guests of 4 vCPUs each on 8 CPUs it measured
# twice the expected length.
run_alone_tests = ["idle_spin_max"]

# Run up to cmdargs.jobs tests at once, starting the next one whenever one
# ends.  After a test fails, start no more tests, wait for the running ones,
# and exit with an error, as the tests stop at a failure when run one by one.
# A test's output is printed only when it ends, so a test still running after
# a minute (it may be hung) is reported then with the end of its output so
# far.  After cmdargs.timeout seconds its guests are stopped, which fails it.
# (One by one, tests have no time limit: a guest may be held in a debugger.)
def run_in_parallel(tests):
    if not isinstance(sys.stdout, ThreadOutput):
        sys.stdout = ThreadOutput(sys.stdout)
    queue = [test for test in tests if test.name not in run_alone_tests] + \
            [test for test in tests if test.name in run_alone_tests]
    running = {}    # future -> RunningTest
    failed = False
    with concurrent.futures.ThreadPoolExecutor(max_workers=cmdargs.jobs) as pool:
        while running or (queue and not failed):
            while queue and not failed and len(running) < cmdargs.jobs:
                test = queue[0]
                if test.name in run_alone_tests and running:
                    break
                queue.pop(0)
                if is_not_skipped(test):
                    r = RunningTest(test)
                    running[pool.submit(run_test_in_parallel, r)] = r
                else:
                    sys.stdout.write("  TEST %-35s SKIPPED\n" % test.name)
                    sys.stdout.flush()
                if test.name in run_alone_tests:
                    break
            if running:
                done, _ = concurrent.futures.wait(running, timeout=5,
                                                  return_when=concurrent.futures.FIRST_COMPLETED)
                for f in done:
                    if not f.result() or running[f].timed_out:
                        failed = True
                    del running[f]
                for r in running.values():
                    elapsed = time.time() - r.start
                    if not r.reported and elapsed > 60:
                        sys.stdout.write("  TEST %-35s still running after 60 s, its guest's output so far ends with:\n%s\n" %
                                         (r.test.name, r.guest_output_tail(20)))
                        sys.stdout.flush()
                        r.reported = True
                    if cmdargs.timeout and elapsed > cmdargs.timeout:
                        if not r.timed_out:
                            sys.stdout.write("  TEST %-35s still running after %d s, stopping its guests; the output ends with:\n%s\n" %
                                             (r.test.name, cmdargs.timeout, r.guest_output_tail(20)))
                            sys.stdout.flush()
                            r.timed_out = True
                            failed = True
                        # Again every few seconds, until each guest has exited:
                        # QEMU may not have created its monitor socket yet.
                        for guest in list(r.guests):
                            if guest.is_alive():
                                guest.stop('test ran longer than %d s (test.py --timeout)' % cmdargs.timeout)
    if failed:
        exit(1)

# The number of tests -j without a number runs at once: one per CPU (on an
# 8-CPU host, twice as many were only 10% faster), and 1 GB of the memory now
# available for each: most guests use less than 200 MB, a few up to 2 GB.
def default_jobs():
    with open('/proc/meminfo') as f:
        available = int(re.search(r'MemAvailable:\s+(\d+) kB', f.read()).group(1)) << 10
    return max(1, min(os.cpu_count(), available >> 30))

def pluralize(word, count):
    if count == 1:
        return word
    return word + 's'

def run_tests():
    start = time.time()

    if cmdargs.name:
        tests_to_run = list((t for t in tests if re.match('^' + cmdargs.name + '$', t.name)))
        if not tests_to_run:
            print('No test matches: ' + cmdargs.name)
            exit(1)
    else:
        tests_to_run = tests

    if cmdargs.single:
        if tests_to_run != tests:
            print('Cannot restrict the set of tests when --single option is used')
            exit(1)
        run_tests_in_single_instance()
    else:
        run(tests_to_run)

    end = time.time()

    duration = end - start
    print(("OK (%d %s run, %.3f s)" % (len(tests_to_run), pluralize("test", len(tests_to_run)), duration)))

def main():
    collect_java_tests()
    collect_tests()
    count = 0
    while True:
        run_tests()
        count = count + 1
        if not (cmdargs.repeat or (cmdargs.count and count < cmdargs.count)):
            break

if __name__ == "__main__":
    parser = argparse.ArgumentParser(prog='test')
    parser.add_argument("-v", "--verbose", action="store_true", help="verbose test output")
    parser.add_argument("-r", "--repeat", action="store_true", help="repeat until test fails")
    parser.add_argument("-c", "--count", action="store", type=int, help="run tests specified number of times")
    parser.add_argument("-s", "--single", action="store_true", help="run as much tests as possible in a single OSv instance")
    parser.add_argument("-p", "--hypervisor", action="store", default="qemu", help="choose hypervisor to run: qemu, firecracker")
    parser.add_argument("-n", "--name", action="store", help="run all tests whose names match given regular expression")

    parser.add_argument("--run_options", action="store", help="pass extra options to run.py")
    parser.add_argument("-m", "--manifest", action="store", default="modules/tests/usr.manifest", help="test manifest")
    parser.add_argument("-d", "--disabled_list", action="append", help="test to be disabled", default=[])
    parser.add_argument("--arch", action="store", choices=["x86_64","aarch64"], default=host_arch,
                        help="specify QEMU architecture: x86_64, aarch64")
    parser.add_argument("--linux_ld", action="store_true", help="launch tests with Linux dynamic linker")
    parser.add_argument("-j", "--jobs", action="store", type=int, nargs='?', default=1, const=0,
                        help="run up to this many tests at once; without a number, as many as "
                             "the host's CPUs and memory allow (not with firecracker or --single)")
    parser.add_argument("--timeout", action="store", type=int, default=600,
                        help="with -j, fail a test that runs longer than this many seconds, "
                             "stopping its guests (default 600; 0 for no limit)")
    cmdargs = parser.parse_args()
    if cmdargs.jobs == 0:
        cmdargs.jobs = default_jobs()
    if cmdargs.jobs > 1 and (cmdargs.hypervisor == 'firecracker' or cmdargs.single):
        print('-j cannot be used with firecracker or --single')
        exit(1)
    set_verbose_output(cmdargs.verbose)

    if cmdargs.run_options != None:
        run_py_args = cmdargs.run_options.split()
    else:
        run_py_args = []

    if cmdargs.arch != None:
        run_py_args = run_py_args + ['--arch', cmdargs.arch]

    if cmdargs.hypervisor == 'firecracker':
        disabled_list.extend(firecracker_disabled_list)
    else:
        disabled_list.extend(qemu_disabled_list)

    if cmdargs.linux_ld:
        disabled_list.extend(linux_ld_disabled_list)

    if running_with_kvm_on(cmdargs.arch, cmdargs.hypervisor) and cmdargs.arch != 'aarch64':
        disabled_list.remove("tst-feexcept.so")
        disabled_list.remove("tst-feexcept")

    test_abort.set_arch(cmdargs.arch)
    test_blk.set_arch(cmdargs.arch)
    test_net.set_arch(cmdargs.arch)
    test_tracing.set_arch(cmdargs.arch)
    test_zfs_arc_max.set_arch(cmdargs.arch)
    test_idle_spin_max.set_arch(cmdargs.arch)
    test_uid.set_arch(cmdargs.arch)
    test_numa_l2.set_arch(cmdargs.arch)
    test_fork_arc_evict.set_arch(cmdargs.arch)
    test_sched_overshoot.set_arch(cmdargs.arch)

    disabled_list.extend(cmdargs.disabled_list)
    main()
