module: usr.manifest common.manifest fs.manifest build_all_tests

include ../common.gmk

# Ask make to not delete "intermediate" results, such as the .o in the chain
# .cc -> .o -> .so. Otherwise, during the first build, make considers the .o
# to be intermediate, and deletes it, but the newly-created ".d" files lists
# the ".o" as a target - so it needs to be created again on the second make.
# See commit fac05c95 for a longer explanation.
.SECONDARY:

COMMON += -g -O2 -fPIC -DBOOST_TEST_DYN_LINK \
	-U _FORTIFY_SOURCE -D_KERNEL -D__OSV__ -DCONF_debug_memory=0 \
	-Wall -Wno-pointer-arith -Wformat=0 -Wno-format-security

LIBS = $(libgcc_s_dir)/libgcc_s.so.1

CXXFLAGS = -std=$(conf_cxx_level) $(COMMON)
CFLAGS = -std=gnu99 $(COMMON)

# The following are rules for making a .so from .c or .cc. We could have
# done the compilation from .c to .so directly, in one step without an
# intermediate file (which needs to stay behind, as explained above).
# but this prevents "ccache" from working - because it doesn't cache results
# of linking. So with the intermediate step, the (slow) compilation result is
# cached, and just the (fast) linking is redone. This intermediate step
# speeds up "make clean; scripts/build image=tests" from 1:40 minutes to
# just 32 seconds.
$(out)/%.o: $(src)/%.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX $*.cc)
$(out)/%.o: $(src)/%.c
	$(makedir)
	$(call quiet, $(CC) $(CFLAGS) -c -o $@ $< , CC $*.c)
$(out)/tests/rofs/%.o: $(src)/tests/%.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -DREAD_ONLY_FS -c -o $@ $<, CXX $*.cc)
$(out)/tests/rofs/%.o: $(src)/tests/%.c
	$(makedir)
	$(call quiet, $(CC) $(CFLAGS) -DREAD_ONLY_FS -c -o $@ $< , CC $*.c)
$(out)/%.so: $(out)/%.o
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(LIBS), LD $*.so)

# Nothing but the program it is loaded in may refer to this library, so it
# has no DT_NEEDED entry.
$(out)/tests/lib-namespace-reuse.so: LDFLAGS += -nostdlib
$(out)/tests/lib-namespace-reuse.so: LIBS =

$(out)/tests/tst-non-fpic.o: CXXFLAGS:=$(subst -fPIC,-fno-pic -mcmodel=large,$(CXXFLAGS))
# This test deliberately has text relocations, which some linkers (e.g.,
# Fedora 44's) reject by default.
$(out)/tests/tst-non-fpic.so: LDFLAGS += -Wl,-z,notext

$(out)/tests/tst-getopt-pie.o: CXXFLAGS:=$(subst -fPIC,-fpie,$(CXXFLAGS))
$(out)/tests/tst-getopt-pie.o: $(src)/tests/tst-getopt.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-getopt-pie.cc)
$(out)/tests/tst-getopt-pie.so: $(out)/tests/tst-getopt-pie.o
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -fpie -o $@ $< $(LIBS), LD tests/tst-getopt-pie.so)

$(out)/tests/tst-non-pie.so: CXXFLAGS:=$(subst -fPIC,-no-pie,$(CXXFLAGS))
$(out)/tests/tst-non-pie.so: $(src)/tests/tst-non-pie.cc
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -o $@ $< $(LIBS), LD tests/tst-non-pie.so)

$(out)/tests/options.o: $(src)/core/options.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX core/options.cc => tests/options.o)
$(out)/tests/tst-options.so: $(out)/tests/tst-options.o $(out)/tests/options.o
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(out)/tests/options.o $(LIBS), LD tests/tst-options.so)

$(out)/tests/string_utils.o: $(src)/core/string_utils.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX core/string_utils.cc => tests/string_utils.o)
$(out)/tests/tst-string-utils.so: $(out)/tests/tst-string-utils.o $(out)/tests/string_utils.o
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(out)/tests/string_utils.o $(LIBS), LD tests/tst-string-utils.so)

$(out)/tests/tst-reloc.o: CFLAGS:=$(subst -fPIC,-fpie,$(CFLAGS))
$(out)/tests/tst-reloc.so: $(src)/tests/tst-reloc.c
	$(call quiet, $(CC) $(CFLAGS) $(LDFLAGS) -pie -o $@ $< $(LIBS), LD tests/tst-reloc.so)

$(out)/tests/lib-circular-reloc1.so: $(src)/tests/lib-circular-reloc1.cc
$(out)/tests/lib-circular-reloc2.so: $(src)/tests/lib-circular-reloc2.cc

# tst-fork-vislookup is LINKED against libforksym.so so its forksym_fn_* calls
# go through the executable PLT (lazy resolve in a forked child).
$(out)/tests/tst-fork-vislookup.so: \
		$(out)/tests/tst-fork-vislookup.o \
		$(out)/tests/libforksym.so
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ tests/tst-fork-vislookup.o $(LIBS) tests/libforksym.so, LD tests/tst-fork-vislookup.so)

$(out)/tests/tst-elf-circular-reloc.so: \
		$(out)/tests/tst-elf-circular-reloc.o \
		$(out)/tests/lib-circular-reloc1.so \
		$(out)/tests/lib-circular-reloc2.so
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(LIBS) tests/lib-circular-reloc1.so tests/lib-circular-reloc2.so, LD tests/tst-elf-circular-reloc.so)

$(out)/tests/commands.o: $(src)/core/commands.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX core/commands.cc => tests/commands.o)
$(out)/tests/printf.o: $(src)/core/printf.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX core/printf.cc => tests/printf.o)
$(out)/tests/debug.o: $(src)/core/debug.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX core/debug.cc => tests/debug.o)
$(out)/tests/stresep.o: $(src)/libc/string/stresep.c
	$(makedir)
	$(call quiet, $(CC) $(CFLAGS) -c -o $@ $<, CC libc/string/stresep.c => tests/stresep.o)
$(out)/tests/tst-commands.so: $(out)/tests/tst-commands.o $(out)/tests/commands.o $(out)/tests/stresep.o $(out)/tests/printf.o $(out)/tests/debug.o
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(out)/tests/commands.o $(out)/tests/stresep.o $(out)/tests/printf.o $(out)/tests/debug.o $(LIBS), LD tests/tst-commands.so)

# The rofs test image mounts /tmp as ramfs and 4 tests that exercise file system
# fail due to some unresolved bugs or other shortcomings of the ramfs implementation
# and are temporarily removed from the rofs-only-tests list. The tests tst-readdir.so
# and tst-rename.so would fail until the issue #68 is fixed. Similarly
# tst-fs-link.so do not pass due to lack of hard links support in the ramfs
# implementation. Lastly tst-fallocate.so also does not work with ramfs due to
# the shortcomings in ramfs implementation of statfs that does not report free/used
# blocks adequately.
#
# These 4 tests are compiled from the same source files but passed in READ_ONLY_FS
# to switch relevant logic in those tests to exercise scenarios applicable
# to read-only filesystem
rofs-only-tests := rofs/tst-chdir.so rofs/tst-symlink.so rofs/tst-readdir.so \
	rofs/tst-concurrent-read.so

# conf_zfs selects the in-kernel ZFS implementation (see top-level Makefile).
# It reaches this Makefile via the environment (scripts/build exports every
# name=value build argument).  Default to bsd to match the top-level Makefile
# when this module Makefile is invoked directly.
conf_zfs ?= bsd

zfs-only-tests := tst-readdir.so tst-fallocate.so tst-fs-link.so \
	tst-concurrent-read.so tst-solaris-taskq.so tst-zfs-crucible-stress.so \
	tst-fork-zfs-write.so

# ZFS tests that drive the OpenZFS userspace C API (libzfs / libzfs_core) via
# dlopen("libzfs.so").  Those libraries are only built in conf_zfs=openzfs; in
# conf_zfs=bsd they do not exist, so on bsd these tests would only ever print
# "SKIP: cannot load libzfs.so".  They are therefore built and added to the
# manifests only for conf_zfs=openzfs (appended to zfs-only-tests and tests
# below), so a conf_zfs=bsd test run does not include them.
zfs-openzfs-only-tests := tst-zfs-recordsize.so tst-zfs-direct-io.so \
	tst-zfs-encryption.so misc-zfs-db-sim.so tst-zfs-trim.so misc-zfs-mmap-bench.so
zfs-openzfs-only-tests += tst-zfs-nested-umount.so
zfs-openzfs-only-tests += tst-zfs-recordsize-mount.so
zfs-openzfs-only-tests += tst-zfs-unlink-space.so
zfs-openzfs-only-tests += tst-zfs-unlinked-readonly.so
zfs-openzfs-only-tests += tst-zfs-umount-busy.so
# Run by scripts/tests/test_fork_arc_evict.py, under --zfs-arc-max.
zfs-openzfs-only-tests += misc-fork-arc-evict.so

# OpenZFS user-space libraries needed by the dlopen("libzfs.so") tests above.
# libsolaris.so is already resident as the mounted fs driver, so only these six.
# Built only in conf_zfs=openzfs (see the manifest rule below).
zfs-user-libs := libzfs.so libzfs_core.so libzutil.so libuutil.so libshare.so libtpool.so

ifeq ($(conf_zfs),openzfs)
zfs-only-tests += $(zfs-openzfs-only-tests)
else
# Regression test for the BSD ZFS ZIL space check in zio_alloc_zil().
zfs-only-tests += tst-zfs-zil-full.so
endif
zfs-only-tests += misc-zfs-arc-probe.so

ext-only-tests := tst-readdir.so tst-concurrent-read.so tst-fs-link.so
ext-only-tests += tst-ext-readlink.so
ext-only-tests += tst-ext4-rw.so
ext-only-tests += tst-ext-concurrent-io.so
ext-only-tests += tst-ext-rename-full.so
ext-only-tests += tst-ext-second-mount.so
ext-only-tests += misc-ext4-bench.so
ext-only-tests += tst-ext4-oracle.so
ext-only-tests += tst-ext4-lifecycle.so
ext-only-tests += tst-ext4-readahead.so

specific-fs-tests := $($(fs_type)-only-tests)

tests := tst-iovcnt-guard.so tst-pthread.so misc-ramdisk.so tst-vblk.so tst-blk-scattered-buf.so tst-mq-smoke.so tst-bsd-evh.so \
	misc-bsd-callout.so tst-bsd-kthread.so tst-bsd-taskqueue.so \
	tst-fpu.so tst-preempt.so tst-tracepoint.so tst-hub.so \
	misc-console.so misc-leak.so misc-readbench.so misc-mmap-anon-perf.so \
	misc-munmap-perf.so \
	misc-balloon.so \
	tst-mmap-file.so misc-mmap-big-file.so tst-mmap.so tst-huge.so \
	tst-pthread-timedlock.so \
	tst-signal-fills.so \
	tst-dentry-lock.so \
	tst-epoll-pwait2.so \
	tst-splice.so \
	tst-fs-syscalls.so \
	tst-append-offset.so \
	tst-vfs-mount-pins.so \
	tst-mmap-private-race.so \
	tst-prctl.so \
	tst-mmap-file-cow.so \
	tst-malloc-in-fault.so \
	tst-membarrier.so \
	tst-mremap.so \
	tst-elf-permissions.so misc-mutex.so misc-sockets.so tst-condvar.so \
	tst-queue-mpsc.so tst-af-local.so tst-pipe.so tst-yield.so \
	misc-ctxsw.so tst-read.so tst-symlink.so tst-openat.so \
	tst-eventfd.so tst-remove.so misc-wake.so tst-epoll.so misc-lfring.so \
	tst-sig-dfl-ignore.so \
	tst-pgfork.so tst-fork-preempt.so \
	tst-fork-cow-lost-write.so \
	tst-fork-sharedptr-drift.so \
	tst-fork-thread-unload.so \
	tst-fork-pltgot.so \
	tst-fork-symlookup.so \
	tst-fork-vislookup.so \
	libforksym.so \
	tst-fork-child-mmap.so \
	tst-fork-socket.so \
	tst-fork-conn-socket.so \
	tst-fork-overlap-sockets.so \
	tst-fork-cow-leak.so \
	tst-fork-shm-private.so \
	tst-fork-ro-lifetime.so \
	tst-cow-range-cover.so \
	tst-fork-fdleak.so \
	tst-fork-posix-shm.so \
	tst-fork-shared-write.so \
	tst-fork-shared-catalog.so \
	tst-fork-serial.so \
	tst-fork-sigchld-latch.so \
	tst-fork-arena-freelist.so \
	tst-fork-irq-cow.so \
	tst-fork-shared-race.so \
	tst-fork-timer-park-stress.so \
	tst-fork-urandom.so \
	tst-fork-concfork-objlist.so \
	tst-fork-lock-noalloc.so \
	tst-fork-itimer.so \
	tst-reaper-unblocked.so \
	tst-fork-wait-teardown.so \
	misc-fsx.so tst-sleep.so tst-resolve.so tst-except.so \
	misc-tcp-sendonly.so tst-tcp-nbwrite.so misc-tcp-hash-srv.so \
	misc-loadbalance.so misc-scheduler.so tst-console.so tst-app.so \
	misc-setpriority.so misc-timeslice.so misc-tls.so misc-gtod.so \
	tst-dns-resolver.so tst-dns-decname.so tst-kill.so tst-truncate.so \
	misc-panic.so tst-utimes.so tst-utimensat.so tst-futimesat.so \
	misc-tcp.so tst-strerror_r.so misc-random.so misc-urandom.so \
	tst-commands.so tst-options.so tst-threadcomplete.so tst-timerfd.so \
	tst-nway-merger.so tst-memmove.so tst-pthread-clock.so misc-procfs.so \
	tst-chdir.so tst-chmod.so tst-hello.so misc-concurrent-io.so \
	tst-concurrent-init.so tst-ring-spsc-wraparound.so tst-shm.so tst-shm-consistency.so tst-shm-stale-id.so \
	tst-setsid.so \
	tst-shm-nattch.so \
	tst-io_uring.so \
	tst-align.so tst-cxxlocale.so misc-tcp-close-without-reading.so \
	tst-sigwait.so tst-sampler.so misc-malloc.so misc-memcpy.so \
	misc-free-perf.so misc-printf.so tst-hostname.so \
	tst-sendfile.so misc-lock-perf.so tst-uio.so tst-printf.so \
	tst-pthread-affinity.so tst-pthread-tsd.so tst-thread-local.so \
	tst-zfs-mount.so tst-regex.so tst-tcp-siocoutq.so \
	tst-select-timeout.so tst-faccessat.so \
	tst-fstatat.so tst-empty-path.so misc-reboot.so tst-fcntl.so payload-namespace.so \
	tst-namespace.so tst-without-namespace.so payload-env.so \
	payload-merge-env.so misc-execve.so misc-execve-payload.so misc-mutex2.so \
	tst-pthread-setcancelstate.so tst-pin.so tst-run.so \
	tst-pthread-affinity-inherit.so tst-sem-timed-wait.so \
	tst-ttyname.so tst-pthread-barrier.so tst-feexcept.so tst-math.so \
	tst-sigaltstack.so tst-fread.so tst-tcp-cork.so \
	tst-calloc.so tst-crypt.so tst-non-fpic.so tst-small-malloc.so \
	tst-getopt.so tst-getopt-pie.so tst-non-pie.so tst-semaphore.so \
	tst-elf-init.so tst-realloc.so tst-setjmp.so \
	libtls.so libtls_gold.so lib-misc-tls.so tst-tls.so \
	tst-tls-gold.so tst-tls-pie.so tst-tls-pie-dlopen.so \
	tst-sigaction.so tst-syscall.so tst-ifaddrs.so tst-getdents.so \
	tst-netlink.so misc-zfs-io.so misc-zfs-arc.so \
	tst-fs-bench.so tst-pthread-create.so \
	misc-futex-perf.so misc-syscall-perf.so tst-brk.so tst-reloc.so \
	misc-vdso-perf.so tst-string-utils.so tst-elf-circular-reloc.so \
	lib-circular-reloc1.so lib-circular-reloc2.so tst-rwlock.so \
	tst-socket-timestamp.so tst-pktinfo.so
#	tst-f128.so \

# The OpenZFS-userspace-API tests only build/run under conf_zfs=openzfs (they
# dlopen libzfs.so / libzfs_core.so, which conf_zfs=bsd does not build).  They
# are already appended to zfs-only-tests (hence to specific-fs-tests for
# fs_type=zfs) under the same conf_zfs=openzfs guard above, so they must NOT be
# added to the unconditional tests list here as well or they build and run twice.


#This is a list of the tests that interact with the internal C++ or C
#api which is unavailable when kernel is built with all but glibc symbols
#hidden.
internal-api-tests := tst-app.so tst-async.so tst-dns-decname.so tst-bsd-evh.so \
	tst-bsd-kthread.so tst-bsd-taskqueue.so tst-bsd-tcp1-zrcv.so \
	tst-bsd-tcp1-zsnd.so tst-bsd-tcp1-zsndrcv.so tst-clock.so \
	tst-condvar.so tst-dax.so tst-fpu.so tst-fs-link.so tst-hub.so \
	tst-huge.so tst-mmap.so tst-namespace.so tst-pin.so tst-preempt.so \
	tst-rcu-hashtable.so tst-rcu-list.so tst-run.so tst-sampler.so \
	tst-sem-timed-wait.so tst-small-malloc.so tst-solaris-taskq.so \
	tst-threadcomplete.so tst-tracepoint.so tst-unordered-ring-mpsc.so \
	tst-vfs.so tst-wait-for.so tst-without-namespace.so
internal-api-tests += tst-vfs-mount-pins.so
internal-api-tests += tst-malloc-in-fault.so
internal-api-tests += misc-munmap-perf.so
tests += tst-vfs-remote.so
internal-api-tests += tst-vfs-remote.so
tests += tst-tlb-flush-kernel-thread.so
internal-api-tests += tst-tlb-flush-kernel-thread.so
tests += tst-namespace-reuse.so
tests += lib-namespace-reuse.so
internal-api-tests += tst-namespace-reuse.so
tests += misc-idle-spin.so
tests += misc-fd-lookup.so
internal-api-tests += misc-idle-spin.so
tests += misc-abort-message.so
tests += tst-uid.so
tests += tst-clearenv.so
tests += tst-ipv6-nd6-race.so
internal-api-tests += tst-fork-lock-noalloc.so
internal-api-tests += tst-reaper-unblocked.so
tests += tst-sched-overshoot.so
internal-api-tests += tst-sched-overshoot.so

ifeq ($(arch),aarch64)
tests += tst-aarch64-dc-cvau.so
endif

# The 9P client (fs/9p) is in the kernel only with conf_fs_9p=1 and its TCP
# transport only with conf_fs_9p_tcp=1 (conf/kconfig/fs). Like conf_zfs, a
# value given to scripts/build reaches this Makefile via the environment
# (scripts/build exports every name=value build argument). A kernel
# configured through menuconfig or conf_dot_file has them only in
# kernel_conf.mk, which the config step writes before modules are built, so
# when neither the environment nor the command line sets one, read just that
# one from there; including the whole file would override other environment
# values such as conf_hide_symbols. The tests call p9:: functions in the
# kernel, so they are also internal-API tests.
p9-kernel-conf := $(out)/gen/config/kernel_conf.mk
ifeq ($(origin conf_fs_9p),undefined)
conf_fs_9p := $(shell sed -n 's/^conf_fs_9p=//p' $(p9-kernel-conf) 2>/dev/null)
endif
ifeq ($(origin conf_fs_9p_tcp),undefined)
conf_fs_9p_tcp := $(shell sed -n 's/^conf_fs_9p_tcp=//p' $(p9-kernel-conf) 2>/dev/null)
endif
ifeq ($(conf_fs_9p),1)
tests += tst-9p-wire.so
internal-api-tests += tst-9p-wire.so
tests += tst-9p-session-state.so
internal-api-tests += tst-9p-session-state.so
tests += tst-9p-session.so
internal-api-tests += tst-9p-session.so
endif
ifeq ($(conf_fs_9p_tcp),1)
tests += tst-9p-tcp.so
internal-api-tests += tst-9p-tcp.so
endif
ifeq ($(conf_fs_9p_tcp),1)
tests += tst-9p-fs.so
internal-api-tests += tst-9p-fs.so
endif

ifeq ($(arch),x64)
tests += tst-x64-unhandled-vector.so
internal-api-tests += tst-x64-unhandled-vector.so
tests += tst-mmx-fpu.so tst-tls-desc.so tst-tls-pie-desc.so libtls_desc.so
tests += tst-tls-pie-dlopen-desc.so tst-tls-pie-dlopen-desc-needed.so libtls_desc_user.so
tests += tst-tls-dlopen-gd.so libtls_gd.so libtls_gd_user.so
tests += tst-swapcontext.so
endif
tests += tst-stdout-unbuffered.so
tests += tst-tls-osv.so
tests += libtls_osv.so

tests += testrunner.so
tests += tst-inotify.so

# Needs a drivers profile with virtio; the default "all" profile has it.
tests += tst-virtio-lifecycle.so
internal-api-tests += tst-virtio-lifecycle.so

tests += tst-libaio.so
tests += tst-ramfs-unlink-race.so
tests += tst-rlimit.so
tests += misc-nvme-sq-full.so
tests += tst-rename-deadlock.so
tests += tst-at-deadlock.so
tests += tst-rename-concurrent.so
tests += tst-unlink-race.so
tests += tst-dir-remove-race.so
tests += misc-ext4-headers.so
tests += tst-close-range.so
tests += tst-sendmsg-cmsg.so
tests += tst-blk-all-devices.so
tests += tst-numa-mempolicy.so
internal-api-tests += tst-numa-mempolicy.so
tests += tst-numa-alloc.so
internal-api-tests += tst-numa-alloc.so
tests += tst-numa.so
internal-api-tests += tst-numa.so
tests += tst-numa-l2.so
internal-api-tests += tst-numa-l2.so
tests += tst-pthread-cleanup.so
tests += tst-random-flush.so
tests += tst-ramfs-rename.so
tests += tst-rename-links.so
tests += tst-dentry-rename-child.so
tests += misc-tcp-syncache-flood.so
tests += tst-umount-vget.so
tests += tst-signalfd.so
tests += tst-fstat-special.so
tests += lib-fork-atfork.so
tests += tst-locale-builtin.so
tests += tst-locale-ctype.so
tests += misc-ctype-dump.so
tests += tst-mmap-cow.so
tests += tst-pagecache-cow-mt.so
tests += tst-locale-data.so
tests += tst-locale-numeric.so
tests += misc-locale-dump.so
tests += tst-listen-backlog.so
tests += tst-listen-close-queued.so
tests += tst-listen-close-load.so
tests += tst-rename-dentry-path.so
tests += tst-fchdir.so
tests += tst-locale-messages.so
tests += tst-locale-collate.so
tests += tst-mprotect-none.so
tests += tst-fork.so
tests += tst-fork-resume.so
tests += tst-fork-ramfs.so
tests += tst-fork-atfork.so
tests += tst-execve.so
tests += payload-exit7.so
tests += tst-fork-exec-closefds.so
tests += tst-fork-fd-overlay.so
tests += tst-fork-cow.so
tests += tst-shmin.so
tests += tst-fork-deep.so
tests += tst-fork-fs-io.so
tests += tst-fork-file-mmap.so
tests += tst-fork-cow-file-race.so
tests += tst-fork-pagecache-ptes.so
internal-api-tests += tst-fork-pagecache-ptes.so
tests += tst-fork-pagecache-many.so
internal-api-tests += tst-fork-pagecache-many.so
tests += tst-fork-xcpu-free.so
internal-api-tests += tst-fork-xcpu-free.so
tests += tst-fork-msleep-wake.so
tests += tst-fork-nvme-cid.so
internal-api-tests += tst-fork-nvme-cid.so
tests += tst-fork-large-alloc-frag.so
internal-api-tests += tst-fork-large-alloc-frag.so
tests += tst-fork-stack-frag.so
internal-api-tests += tst-fork-stack-frag.so
tests += tst-fork-kheap-headerless.so
internal-api-tests += tst-fork-kheap-headerless.so
tests += tst-fork-vma-split.so
tests += tst-fork-cow-mt.so
tests += tst-fork-hugepage-exit.so
tests += tst-fork-pipe-blocks.so
tests += tst-fork-window-tlb.so
internal-api-tests += tst-fork-window-tlb.so
tests += tst-fork-many-procs.so
internal-api-tests += tst-fork-many-procs.so
tests += tst-fork-arena-churn.so
internal-api-tests += tst-fork-arena-churn.so
tests += tst-fork-arena-big.so
internal-api-tests += tst-fork-arena-big.so
tests += tst-fork-arena-reuse.so
internal-api-tests += tst-fork-arena-reuse.so
tests += tst-fork-pthread-self.so
tests += tst-fork-nested.so
tests += tst-fork-shared-ro.so
tests += tst-fork-stack-reshare.so
tests += tst-fork-cow-count.so
internal-api-tests += tst-fork-cow-count.so
tests += tst-fork-signal-exit.so
internal-api-tests += tst-fork-signal-exit.so
tests += tst-fork-signal-interrupts.so
tests += tst-fork-realloc-foreign.so
internal-api-tests += tst-fork-realloc-foreign.so
tests += tst-fork-dlopen.so
internal-api-tests += tst-fork-dlopen.so
internal-api-tests += tst-random-flush.so
tests += tst-umount-release.so
internal-api-tests += tst-umount-release.so
ifeq ($(conf_zfs),openzfs)
$(out)/tests/tst-umount-release.o: COMMON += -DCONF_ZFS_OPENZFS
endif
tests += tst-blk-inflight.so
internal-api-tests += tst-blk-inflight.so
tests += tst-pagecache-ptes.so
internal-api-tests += tst-pagecache-ptes.so
tests += tst-safe-load.so
internal-api-tests += tst-safe-load.so

# tst-pmu calls the kernel's x64 PMU readout, which only conf_pmu=1 builds.
ifeq ($(arch),x64)
ifeq ($(conf_pmu),1)
tests += tst-pmu.so
endif
endif
tests += tst-random-vfs.so
internal-api-tests += tst-random-vfs.so
tests += tst-random-seed.so
internal-api-tests += tst-random-seed.so
tests += tst-pin-storm.so
tests += tst-elf-reuse-address.so libelf_big_bss.so
tests += tst-iconv-gb18030.so
tests += tst-qsort.so

# tst-qsort compiles musl's qsort.c in to test its internal helpers.
$(out)/tests/tst-qsort.o: CFLAGS += -iquote $(src)/musl/src/internal \
	-iquote $(src)/musl/arch/$(ARCH_STR) -Wno-dangling-pointer

# Named locales (conf_locale=1, which reaches this Makefile via the
# environment like conf_zfs): tst-locale-data checks either mode. With
# conf_locale=1 the test locales are compiled with the build host's
# localedef and go into the image under /usr/share/osv-locale-test (LOCPATH)
# and, when the locale-data module is NOT in the image, /usr/lib/locale; the
# build fails if they cannot be made (tst-locale-data would otherwise test
# nothing). With conf_locale=0 no data is built.
conf_locale ?= 0
# scripts/module.py sets conf_locale_data (14, full or none) only when the
# locale-data module is in the image, to the value it ships (14 unless the build
# line says otherwise). With 14 or full that module owns /usr/lib/locale, so the
# test harness does NOT also ship its own archive and da_DK there, and
# tst-locale-data runs its shipped-data checks (OSV_LOCALE_SHIPPED).
conf_locale_data ?=
locale-shipped := $(if $(filter 14 full,$(conf_locale_data)),1,0)
# -fno-builtin-to{upper,lower}: GCC otherwise folds comparisons of their
# results with the C locale's range (tr_TR's toupper('i') is 'i').
$(out)/tests/tst-locale-data.o: CXXFLAGS += -std=gnu++17 -DOSV_CONF_LOCALE=$(conf_locale) \
	-DOSV_LOCALE_SHIPPED=$(locale-shipped) -fno-builtin-toupper -fno-builtin-tolower
# tst-locale-builtin assumes the default directory holds no named locale; the
# locale-data module ships the 14 there, so tell it (OSV_LOCALE_SHIPPED).
$(out)/tests/tst-locale-builtin.o: CXXFLAGS += -std=gnu++17 -DOSV_LOCALE_SHIPPED=$(locale-shipped)
$(out)/tests/tst-locale-numeric.o: CXXFLAGS += -std=gnu++17 -DOSV_CONF_LOCALE=$(conf_locale)
# tst-locale-collate.inc is glibc's expected output (generated on Linux by
# scripts/locale-oracle/collate/gen-collate-expected.c).
$(out)/tests/tst-locale-collate.o: CXXFLAGS += -std=gnu++17 -I$(src)/tests -DOSV_CONF_LOCALE=$(conf_locale)
$(out)/tests/tst-locale-messages.o: CXXFLAGS += -std=gnu++17 -DOSV_CONF_LOCALE=$(conf_locale)
ifeq ($(conf_locale),1)
# The test-data build runs ONLY at conf_locale=1 (localedef and msgfmt produce
# the named-locale data, message catalogs and libc.mo the conf1 tests need).
# make-test-locales.sh hard-fails if localedef/msgfmt are missing, so a conf1
# image cannot ship without the data; conf0 never enters this block, so a
# localedef failure cannot break the conf0 build.
locale-test-data := $(out)/tests/locale-data
locale-test-stamp := $(locale-test-data)/.stamp
$(locale-test-stamp): $(src)/scripts/locale-oracle/make-test-locales.sh \
		$(src)/scripts/locale-oracle/messages/mk-cats.sh
	$(call quiet, sh $< $(locale-test-data) && touch $@, LOCALEDEF tests/locale-data)
endif

# Tests with special compilation parameters needed...
$(out)/tests/tst-mmap.so: COMMON += -Wl,-z,now
$(out)/tests/tst-elf-permissions.so: COMMON += -Wl,-z,relro
$(out)/tests/misc-free-perf.so: COMMON += -faligned-new

# The following tests use special linker trickery which apprarently
# doesn't work as expected with GOLD linker, so we need to choose BFD.
# TODO: figure out why this workaround was needed (the reason may be
# different for each of these tests), and avoid this workaround!
$(out)/tests/tst-mmap.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-elf-permissions.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls-pie.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls-desc.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls-pie-desc.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls-pie-dlopen.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls-pie-dlopen-desc.so: COMMON += -fuse-ld=bfd
$(out)/tests/tst-tls-pie-dlopen-desc-needed.so: COMMON += -fuse-ld=bfd

$(out)/tests/tst-dlfcn.so: COMMON += -rdynamic -ldl

$(out)/tests/tst-tls.so: \
		$(src)/tests/tst-tls.cc \
		$(out)/tests/libtls.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -pthread -D__SHARED_OBJECT__=1 -shared -o $@ $< tests/libtls.so, CXX tests/tst-tls.cc)

$(out)/tests/tst-tls-pie.o: CXXFLAGS:=$(subst -fPIC,-fpie,$(CXXFLAGS))
$(out)/tests/tst-tls-pie.o: $(src)/tests/tst-tls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-tls.cc => tests/tst-tls-pie.o)
$(out)/tests/tst-tls-pie.so: \
		$(out)/tests/tst-tls-pie.o \
		$(out)/tests/libtls.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -pthread -fpie -o $@ $< $(LIBS) tests/libtls.so, LD tests/tst-tls-pie.so)

$(out)/tests/tst-tls-desc.o: CXXFLAGS += -mtls-dialect=gnu2 -fPIC -D__SHARED_OBJECT__=1
$(out)/tests/tst-tls-desc.o: $(src)/tests/tst-tls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-tls.cc => tests/tst-tls-desc.0)
$(out)/tests/tst-tls-desc.so: \
		$(out)/tests/tst-tls-desc.o \
		$(out)/tests/libtls_desc.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -pthread -shared -o $@ $< $(LIBS) tests/libtls_desc.so, LD tests/tst-tls-desc.so)

$(out)/tests/tst-tls-pie-desc.o: CXXFLAGS += -mtls-dialect=gnu2 -fPIC -D__SHARED_OBJECT__=1
$(out)/tests/tst-tls-pie-desc.o: $(src)/tests/tst-tls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-tls.cc => tests/tst-tls-pie-desc.o)
$(out)/tests/tst-tls-pie-desc.so: \
		$(out)/tests/tst-tls-pie-desc.o \
		$(out)/tests/libtls_desc.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -pthread -fpie -o $@ $< $(LIBS) tests/libtls_desc.so, LD tests/tst-tls-pie-desc.so)

$(out)/tests/libtls_desc.so: CXXFLAGS += -mtls-dialect=gnu2
$(out)/tests/libtls_desc.so: $(src)/tests/libtls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(LIBS), LD tests/libtls_desc.so)

$(out)/tests/tst-tls-pie-dlopen.o: CXXFLAGS:=$(subst -fPIC,-fpie,$(CXXFLAGS)) -D__DLOPEN__=1
$(out)/tests/tst-tls-pie-dlopen.o: $(src)/tests/tst-tls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-tls.cc => tests/tst-tls-pie-dlopen.o)
$(out)/tests/tst-tls-pie-dlopen.so: \
		$(out)/tests/tst-tls-pie-dlopen.o
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -export-dynamic -pthread -fpie -o $@ $< $(LIBS), LD tests/tst-tls-pie-dlopen.so)

# Like tst-tls-pie-dlopen.so, but dlopen() libraries that use TLS descriptors
# regardless of the compiler's default TLS dialect. tst-tls-pie-dlopen-desc.so
# dlopen()s libtls_desc.so, which accesses its own thread-local variables.
# tst-tls-pie-dlopen-desc-needed.so dlopen()s libtls_desc_user.so, which
# accesses thread-local variables defined in its DT_NEEDED libtls_desc.so.
$(out)/tests/tst-tls-pie-dlopen-desc.o: CXXFLAGS:=$(subst -fPIC,-fpie,$(CXXFLAGS)) -D__DLOPEN__=1 -D__DLOPEN_LIB__='"/tests/libtls_desc.so"'
$(out)/tests/tst-tls-pie-dlopen-desc.o: $(src)/tests/tst-tls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-tls.cc => tests/tst-tls-pie-dlopen-desc.o)
$(out)/tests/tst-tls-pie-dlopen-desc.so: \
		$(out)/tests/tst-tls-pie-dlopen-desc.o
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -export-dynamic -pthread -fpie -o $@ $< $(LIBS), LD tests/tst-tls-pie-dlopen-desc.so)

$(out)/tests/tst-tls-pie-dlopen-desc-needed.o: CXXFLAGS:=$(subst -fPIC,-fpie,$(CXXFLAGS)) -D__DLOPEN__=1 -D__DLOPEN_LIB__='"/tests/libtls_desc_user.so"'
$(out)/tests/tst-tls-pie-dlopen-desc-needed.o: $(src)/tests/tst-tls.cc
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) -c -o $@ $<, CXX tests/tst-tls.cc => tests/tst-tls-pie-dlopen-desc-needed.o)
$(out)/tests/tst-tls-pie-dlopen-desc-needed.so: \
		$(out)/tests/tst-tls-pie-dlopen-desc-needed.o
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -export-dynamic -pthread -fpie -o $@ $< $(LIBS), LD tests/tst-tls-pie-dlopen-desc-needed.so)

$(out)/tests/libtls_desc_user.so: CXXFLAGS += -mtls-dialect=gnu2
$(out)/tests/libtls_desc_user.so: \
		$(src)/tests/libtls_user.cc \
		$(out)/tests/libtls_desc.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(LIBS) tests/libtls_desc.so, LD tests/libtls_desc_user.so)

# tst-tls-dlopen-gd.so is linked with libtls_gd.so, which accesses its
# thread-local variable only through __tls_get_addr() so it has no static TLS
# block, and dlopen()s libtls_gd_user.so, which accesses the same variable
# through a TLS descriptor.
$(out)/tests/libtls_gd.o: CXXFLAGS += -mtls-dialect=gnu
$(out)/tests/libtls_gd_user.so: CXXFLAGS += -mtls-dialect=gnu2
$(out)/tests/libtls_gd_user.so: \
		$(src)/tests/libtls_gd_user.cc \
		$(out)/tests/libtls_gd.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(LIBS) tests/libtls_gd.so, LD tests/libtls_gd_user.so)
$(out)/tests/tst-tls-dlopen-gd.so: \
		$(src)/tests/tst-tls-dlopen-gd.cc \
		$(out)/tests/libtls_gd.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -pthread -shared -o $@ $< tests/libtls_gd.so, CXX tests/tst-tls-dlopen-gd.cc)

# libtls_osv.so is built by the main Makefile (in stage1), with the rules for
# OSv's own shared objects, which is what tst-tls-osv.so tests: never rebuild
# it here with this Makefile's rules.
$(out)/tests/libtls_osv.so: ;
$(out)/tests/tst-tls-osv.so: \
		$(src)/tests/tst-tls-osv.cc \
		$(out)/tests/libtls_osv.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -pthread -shared -o $@ $< tests/libtls_osv.so, CXX tests/tst-tls-osv.cc)

$(out)/tests/libtls_gold.so: COMMON += -fuse-ld=gold
$(out)/tests/libtls_gold.so: $(out)/tests/libtls.o
	$(makedir)
	$(call quiet, $(CXX) $(CXXFLAGS) $(LDFLAGS) -shared -o $@ $< $(LIBS), LD tests/libtls_gold.so)

$(out)/tests/tst-tls-gold.so: COMMON += -fuse-ld=gold
$(out)/tests/tst-tls-gold.so: \
		$(src)/tests/tst-tls.cc \
		$(out)/tests/libtls_gold.so
	$(makedir)
	$(call quiet, cd $(out); $(CXX) $(CXXFLAGS) $(LDFLAGS) -D__SHARED_OBJECT__=1 -shared -o $@ $< tests/libtls_gold.so, CXX tests/tst-tls.cc)

common-boost-tests := tst-vfs.so tst-libc-locking.so misc-fs-stress.so \
	misc-bdev-write.so misc-bdev-wlatency.so misc-bdev-rw.so \
	tst-promise.so tst-dlfcn.so tst-stat.so tst-wait-for.so \
	tst-bsd-tcp1.so tst-bsd-tcp1-zsnd.so tst-bsd-tcp1-zrcv.so \
	tst-bsd-tcp1-zsndrcv.so tst-async.so tst-rcu-list.so tst-tcp-listen.so \
	tst-poll.so tst-bitset-iter.so tst-timer-set.so tst-clock.so \
	tst-rcu-hashtable.so tst-unordered-ring-mpsc.so \
	tst-seek.so tst-ctype.so tst-wctype.so tst-string.so tst-time.so tst-dax.so \
	tst-net_if_test.so tst-tcp-v6.so tst-tcp-v6-smoke.so tst-ipv6-internet.so tst-ifaddr-dump.so

common-boost-tests += tst-rename-failure.so
internal-api-tests += tst-rename-failure.so

boost-tests := $(common-boost-tests)

rofs-only-boost-tests := rofs/tst-stdio.so

zfs-only-boost-tests := tst-rename.so tst-stdio.so

ext-only-boost-tests := tst-rename.so tst-stdio.so

boost-tests += $($(fs_type)-only-boost-tests)

$(boost-tests:%=$(out)/tests/%): LIBS += \
	-lboost_unit_test_framework \
	-lboost_filesystem

boost-program-options-tests := misc-tcp.so misc-zfs-arc.so tst-rwlock.so
$(boost-program-options-tests:%=$(out)/tests/%): LIBS += \
	-lboost_program_options

common-tests := $(tests) $(common-boost-tests)
tests += $(boost-tests)

solaris-tests := tst-solaris-taskq.so

# The BSD sleep/wakeup port (bsd/porting/synch.cc) and the taskqueue on it.
tests += tst-bsd-synch.so misc-bsd-taskq-bench.so
internal-api-tests += tst-bsd-synch.so misc-bsd-taskq-bench.so
tests += tst-fork-msleep-noalloc.so
internal-api-tests += tst-fork-msleep-noalloc.so

#FIXME: the misc-zfs-disk.c does not compile due to some header issues
#zfs-tests := misc-zfs-disk.so misc-zfs-io.so misc-zfs-arc.so
zfs-tests := misc-zfs-io.so misc-zfs-arc.so
solaris-tests += $(zfs-tests)

$(zfs-tests:%=$(out)/tests/%): COMMON+= \
        -DBUILDING_ZFS \
        -I$(src)/bsd/sys/cddl/contrib/opensolaris/uts/common/fs/zfs \
        -I$(src)/bsd/sys/cddl/contrib/opensolaris/common/zfs

$(solaris-tests:%=$(out)/tests/%): COMMON+= \
        -Wno-strict-aliasing \
        -Wno-unknown-pragmas \
        -Wno-unused-variable \
        -Wno-unused-but-set-variable \
        -Wno-switch \
        -Wno-maybe-uninitialized \
        -I$(src)/bsd/sys/cddl/contrib/opensolaris/common \
        -I$(src)/bsd/sys/cddl/contrib/opensolaris/uts/common \
        -I$(src)/bsd/sys/cddl/compat/opensolaris \
	-I $(src)/bsd/sys -I $(src)/bsd -I $(src)/bsd/$(ARCH)

#We need to filter out the tests that use internal API if
#kernel is built with all but glibc symbols hidden.
#In addition, we also add standard C++ library file to the image
#because the libstdc++.so.6 is not exposed neither in this case.
ifeq ($(conf_hide_symbols),1)
the-tests := $(filter-out $(internal-api-tests),$(tests))
the-tests += $(filter-out $(internal-api-tests),$(specific-fs-tests))
all_tests := $(the-tests:%=tests/%)
manifest-lib-pattern := 'boost\|libstdc++'
else
all_tests := $(tests:%=tests/%)
all_tests += $(specific-fs-tests:%=tests/%)
manifest-lib-pattern := 'boost'
endif

build_all_tests: $(all_tests:%=$(out)/%)
.PHONY: build_all_tests clean

# Automatically generate usr.manifest which includes all tests.
usr.manifest: build_all_tests $(lastword $(MAKEFILE_LIST)) usr.manifest.skel $(locale-test-stamp) FORCE
	@echo "  generating modules/tests/usr.manifest"
	@cat $@.skel > $@
	@if [ -n "$(locale-test-stamp)" ]; then \
		echo "/usr/share/osv-locale-test/dir/**: ./tests/locale-data/dir/**"; \
		echo "/usr/share/osv-locale-test/fb/**: ./tests/locale-data/fb/**"; \
		echo "/usr/share/osv-locale-test/localedef-version.txt: ./tests/locale-data/localedef-version.txt"; \
		if [ "$(locale-shipped)" != 1 ]; then \
			echo "/usr/lib/locale/locale-archive: ./tests/locale-data/arch/usr/lib/locale/locale-archive"; \
			echo "/usr/lib/locale/da_DK.utf8/**: ./tests/locale-data/default/da_DK.utf8/**"; \
		fi; \
	fi >> $@
	@if [ -d $(locale-test-data)/msg ]; then \
		echo "/usr/share/osv-locale-test/msg/**: ./tests/locale-data/msg/**"; \
	fi >> $@
	@if [ -d $(locale-test-data)/libc-mo ]; then \
		echo "/usr/share/locale/**: ./tests/locale-data/libc-mo/**"; \
	fi >> $@
	@if [ -f $(locale-test-data)/locale.alias ]; then \
		echo "/usr/share/locale/locale.alias: ./tests/locale-data/locale.alias"; \
	fi >> $@
	@case "$(CROSS_PREFIX)" in \
		"aarch64"*) ./add_aarch64_boost_libraries.sh $(OSV_BASE) $(addprefix $(out)/tests/,$(boost-tests)) $(addprefix $(out)/tests/,$(boost-program-options-tests)) >> $@ ;; \
		*) LD_LIBRARY_PATH=$(boost-lib-dir) ldd $(addprefix $(out)/tests/,$(boost-tests)) $(addprefix $(out)/tests/,$(boost-program-options-tests)) | grep $(manifest-lib-pattern) | sed 's/ *[^ ] *\(.*\) => \(.*\) .*/\/usr\/lib\/\1: \2/' | sort | uniq >> $@ ;; \
	esac
	@echo $(all_tests) | tr ' ' '\n' | grep -v "tests/rofs/tst-.*.so" | awk '{print "/" $$0 ": ./" $$0}' >> $@
	@echo $(all_tests) | tr ' ' '\n' | grep "tests/rofs/tst-.*.so" | sed 's/\.so//' | awk 'BEGIN { FS = "/" } ; { print "/tests/" $$3 "-rofs.so: ./tests/" $$2 "/" $$3 ".so"}' >> $@
	$(if $(filter openzfs,$(conf_zfs)),@for l in $(zfs-user-libs); do echo "/usr/lib/$$l: ./$$l" >> $@; done)
	$(call very-quiet, ./create_static.sh $(out) usr.manifest $(fs_type))
.PHONY: FORCE
FORCE:

common.manifest: build_all_tests $(lastword $(MAKEFILE_LIST)) usr.manifest.skel FORCE
	@echo "  generating modules/tests/common.manifest"
	@cat usr.manifest.skel > $@
	@case "$(CROSS_PREFIX)" in \
		"aarch64"*) ./add_aarch64_boost_libraries.sh $(OSV_BASE) $(addprefix $(out)/tests/,$(boost-tests)) $(addprefix $(out)/tests/,$(boost-program-options-tests)) >> $@ ;; \
		*) LD_LIBRARY_PATH=$(boost-lib-dir) ldd $(addprefix $(out)/tests/,$(boost-tests)) $(addprefix $(out)/tests/,$(boost-program-options-tests)) | grep $(manifest-lib-pattern) | sed 's/ *[^ ] *\(.*\) => \(.*\) .*/\/usr\/lib\/\1: \2/' | sort | uniq >> $@ ;; \
	esac
	@echo $(common-tests) | tr ' ' '\n' | awk '{print "/tests/" $$0 ": ./tests/" $$0}' >> $@

fs.manifest: build_all_tests $(lastword $(MAKEFILE_LIST)) FORCE
	@echo "  generating modules/tests/fs.manifest"
	@echo $(specific-fs-tests) $($(fs_type)-only-boost-tests) | tr ' ' '\n' | grep -v "rofs/tst-.*.so" | awk '{print "/tests/" $$0 ": ./tests/" $$0}' > $@
	@echo $(specific-fs-tests) $($(fs_type)-only-boost-tests) | tr ' ' '\n' | grep "rofs/tst-.*.so" | sed 's/\.so//' | awk 'BEGIN { FS = "/" } ; { print "/tests/" $$2 "-rofs.so: ./tests/" $$1 "/" $$2 ".so"}' >> $@
	$(call very-quiet, ./create_static.sh $(out) fs.manifest $(fs_type))

clean:
	-rm -f usr.manifest common.manifest fs.manifest

ifneq ($(MAKECMDGOALS),clean)
include $(shell test -d $(out)/tests && find $(out)/tests -name '*.d')
endif
