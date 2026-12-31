/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/drivers_config.h>
#include <bsd/porting/netport.h>
#include <osv/kernel_config.h>
#include "fs/fs.hh"
#include <bsd/init.hh>
#include <bsd/net.hh>
#include <cctype>
#include <osv/elf.hh>
#include "arch-tls.hh"
#include <osv/debug.hh>
#include <osv/clock.hh>
#include <osv/version.hh>

#include "smp.hh"

#if CONF_drivers_acpi
#include "drivers/acpi.hh"
#endif

#include <osv/sched.hh>
#include <osv/numa.hh>
#include <osv/barrier.hh>
#include "arch.hh"
#include "arch-setup.hh"
#include "osv/trace.hh"
#include <osv/strace.hh>
#include <osv/power.hh>
#include <osv/rcu.hh>
#include <osv/mempool.hh>
#include <bsd/porting/networking.hh>
#include <bsd/porting/shrinker.h>
#include <bsd/porting/route.h>
#include <osv/dhcp.hh>
#include <osv/dhcp6.hh>
#include <osv/version.h>
#include <osv/run.hh>
#include <osv/shutdown.hh>
#include <osv/commands.hh>
#include <osv/boot.hh>
#include <osv/sampler.hh>
#include <osv/app.hh>
#include <osv/firmware.hh>
#if CONF_drivers_xen
#include <osv/xen.hh>
#endif
#include <osv/options.hh>
#include <osv/stubbing.hh>
#include <osv/mount.h>
#include <dirent.h>
#include <mntent.h>

#include "drivers/zfs.hh"
#include "drivers/random.hh"
#include "drivers/console.hh"
#include "drivers/null.hh"
#include "drivers/crucible-blk.hh"
#include "drivers/crucible-config.hh"

#include "libc/network/__dns.hh"
#include <processor.hh>
#include <dlfcn.h>
#include <osv/string_utils.hh>

using namespace osv;
using namespace osv::clock::literals;

asm(".pushsection \".debug_gdb_scripts\", \"MS\",@progbits,1 \n"
    ".byte 1 \n"
    ".asciz \"scripts/loader.py\" \n"
    ".popsection \n");

elf::Elf64_Ehdr* elf_header __attribute__ ((aligned(8)));

size_t elf_size;
void* elf_start;
elf::tls_data tls_data;

boot_time_chart boot_time;

static void setup_tls(elf::init_table& inittab)
{
    tls_data = inittab.tls;
    sched::init_tls(tls_data);

    extern char tcb0[]; // defined by linker script
    arch_setup_tls(tcb0, tls_data);
}

extern "C" {
    void premain();
    void vfs_init(void);
    void pivot_rootfs(const char*);
    void unmount_devfs();
    int mount_rootfs(const char*, const char*, const char*, int, const void*, bool);
    void import_extra_zfs_pools();
    void rofs_disable_cache();
}

void osv_set_app_uid(uid_t uid);

void premain()
{
    arch_init_early_console();

    /* besides reporting the OSV version, this string has the function
       to check if the early console really works early enough,
       without depending on prior initialization. */
    debug_early("OSv " OSV_VERSION "\n");

    arch_init_premain();

#ifdef __x86_64__
    auto elf_header_virt_address = (void*)elf_header + OSV_KERNEL_VM_SHIFT;
#endif

#ifdef __aarch64__
    extern u64 kernel_vm_shift;
    auto elf_header_virt_address = (void*)elf_header + kernel_vm_shift;
#endif

    auto inittab = elf::get_init(reinterpret_cast<elf::Elf64_Ehdr*>(
        elf_header_virt_address));

    if (inittab.tls.start == nullptr) {
        debug_early("premain: failed to get TLS data from ELF\n");
        arch::halt_no_interrupts();
    }

    setup_tls(inittab);
    boot_time.event(3,"TLS initialization");
    for (auto init = inittab.start; init < inittab.start + inittab.count; ++init) {
        (*init)();
    }
    boot_time.event(".init functions");
}

int main(int loader_argc, char **loader_argv)
{
    smp_initial_find_current_cpu()->init_on_cpu();
    void main_cont(int loader_argc, char** loader_argv);
    sched::init([=] { main_cont(loader_argc, loader_argv); });
}

static bool opt_preload_zfs_library = false;
static bool opt_extra_zfs_pools = false;
static bool opt_zfs_auto_upgrade_internal = true;  // Auto-upgrade ZFS pools by default
static bool opt_disable_rofs_cache = false;

#if CONF_libzfs
// C-compatible export for ZFS auto-upgrade (defined in zfs_vfsops.c)
extern "C" bool opt_zfs_auto_upgrade;
#endif
#if CONF_memory_tracker
static bool opt_leak = false;
#endif
static bool opt_noshutdown = false;
bool opt_power_off_on_abort = false;
#if CONF_tracepoints
static bool opt_log_backtrace = false;
static bool opt_list_tracepoints = false;
#if CONF_tracepoints_strace
static bool opt_strace = false;
#endif
#endif
static bool opt_mount = true;
static bool opt_pivot = true;
static std::string opt_rootfs;
static bool opt_random = true;
static bool opt_init = true;
static std::string opt_console = "all";
static bool opt_verbose = false;
static std::string opt_chdir;
static bool opt_bootchart = false;
static std::vector<std::string> opt_ip;
static int opt_uid = 0;
static std::vector<std::string> opt_defaultgw;
static std::vector<std::string> opt_nameserver;
#ifdef INET6
static bool opt_ipv6_only = false;
#endif
static std::string opt_redirect;
static std::chrono::nanoseconds boot_delay;
std::vector<mntent> opt_mount_fs;
bool opt_maxnic = false;
int maxnic;
bool opt_pci_disabled = false;
#if CONF_drivers_ena
bool opt_ena_llq = false;
#endif
extern "C" uint64_t zfs_arc_max_option;

#if CONF_drivers_crucible
static std::string opt_crucible_targets;
static std::string opt_crucible_uuid;
static uint64_t opt_crucible_generation = 0;
static uint32_t opt_crucible_block_size = 512;
static bool opt_crucible_read_only = false;

// Multi-volume support (up to 8 devices)
#define MAX_CRUCIBLE_DEVICES 8
static std::string opt_crucible_targets_indexed[MAX_CRUCIBLE_DEVICES];
static std::string opt_crucible_uuid_indexed[MAX_CRUCIBLE_DEVICES];
static uint64_t opt_crucible_generation_indexed[MAX_CRUCIBLE_DEVICES]{};
#endif

#if CONF_tracepoints_sampler
static int sampler_frequency;
static bool opt_enable_sampler = false;
#endif

static void usage()
{
    printf(
        "OSv options:\n"
        "  --help                show help text\n"
#if CONF_tracepoints
#if CONF_tracepoints_sampler
        "  --sampler=arg         start stack sampling profiler\n"
#endif
        "  --trace=arg           tracepoints to enable\n"
        "  --trace-backtrace     log backtraces in the tracepoint log\n"
        "  --trace-list          list available tracepoints\n"
#if CONF_tracepoints_strace
        "  --strace              start a thread to print tracepoints to the console on the fly\n"
#endif
#endif
#if CONF_memory_tracker
        "  --leak                start leak detector after boot\n"
#endif
        "  --nomount             don't mount the root file system\n"
        "  --nopivot             do not pivot the root from bootfs to the root fs\n"
        "  --rootfs=arg          root filesystem to use (zfs, rofs, ramfs or virtiofs)\n"
        "  --assign-net          assign virtio network to the application\n"
        "  --maxnic=arg          maximum NIC number\n"
        "  --norandom            don't initialize any random device\n"
        "  --noshutdown          continue running after main() returns\n"
        "  --power-off-on-abort  use poweroff instead of halt if it's aborted\n"
        "  --noinit              don't run commands from /init\n"
        "  --verbose             be verbose, print debug messages\n"
        "  --console=arg         select console driver\n"
        "  --env=arg             set Unix-like environment variable (putenv())\n"
        "  --cwd=arg             set current working directory\n"
        "  --uid=arg             run applications as this user id, not root\n"
        "  --bootchart           perform a test boot measuring a time distribution of\n"
        "                        the various operations\n\n"
#if CONF_networking_stack
        "  --ip=arg              set static IP on NIC\n"
        "  --defaultgw=arg       set default gateway address\n"
        "  --nameserver=arg      set nameserver address\n"
#ifdef INET6
        "  --ipv6                IPv6-only boot: do not wait for DHCPv4, wait\n"
        "                        for SLAAC or DHCPv6 instead\n"
#endif
#endif
        "  --delay=arg (=0)      delay in seconds before boot\n"
        "  --redirect=arg        redirect stdout and stderr to file\n"
        "  --disable_rofs_cache  disable ROFS memory cache\n"
        "  --nopci               disable PCI enumeration\n"
#if CONF_drivers_ena
        "  --ena-llq             use the ENA low-latency queue (LLQ) for\n"
        "                        transmit when the device offers it\n"
#endif
        "  --extra-zfs-pools     import extra ZFS pools\n"
        "  --no-zfs-auto-upgrade disable automatic ZFS pool upgrade on boot\n"
        "  --mount-fs=arg        mount extra filesystem, format:<fs_type,url,path>\n"
        "  --preload-zfs-library preload ZFS library from /usr/lib/fs\n"
        "  --zfs-arc-max=arg     maximum size of the ZFS ARC, in bytes or with a\n"
        "                        K, M, G or T suffix (64M up to the memory size)\n"
        "  --idle-spin-max=arg   longest time an idle CPU polls for work before it\n"
        "                        halts, in microseconds (0 to 500, default 500)\n"
#if CONF_drivers_crucible
        "  --crucible=arg        Crucible downstairs servers (host1:port1,host2:port2,host3:port3)\n"
        "  --crucible-generation=arg Required operator-leased generation (nonzero)\n"
        "  --crucibleN-generation=arg Required per indexed volume (N=0..7)\n"
        "  --crucible-uuid=arg   Crucible region UUID\n"
        "  --crucible-block-size=arg Block size in bytes (default: 512)\n"
        "  --crucible-read-only  Mount Crucible volume read-only\n"
        "  --crucible0=arg       Crucible device 0 downstairs servers\n"
        "  --crucible0-uuid=arg  Crucible device 0 region UUID\n"
        "  --crucible1=arg       Crucible device 1 downstairs servers\n"
        "  --crucible1-uuid=arg  Crucible device 1 region UUID\n"
        "  --crucible2=arg       Crucible device 2 downstairs servers\n"
        "  --crucible2-uuid=arg  Crucible device 2 region UUID\n"
        "  --crucible3=arg       Crucible device 3 downstairs servers\n"
        "  --crucible3-uuid=arg  Crucible device 3 region UUID\n"
        "  --crucible4=arg       Crucible device 4 downstairs servers\n"
        "  --crucible4-uuid=arg  Crucible device 4 region UUID\n"
        "  --crucible5=arg       Crucible device 5 downstairs servers\n"
        "  --crucible5-uuid=arg  Crucible device 5 region UUID\n"
        "  --crucible6=arg       Crucible device 6 downstairs servers\n"
        "  --crucible6-uuid=arg  Crucible device 6 region UUID\n"
        "  --crucible7=arg       Crucible device 7 downstairs servers\n"
        "  --crucible7-uuid=arg  Crucible device 7 region UUID\n"
#endif
        "\n");
}

static void handle_parse_error(const std::string &message)
{
    printf("%s\n", message.c_str());
    usage();
    osv::poweroff();
}

static bool extract_option_flag(std::map<std::string,std::vector<std::string>> &options_values, const std::string &name)
{
    return options::extract_option_flag(options_values, name, handle_parse_error);
}

static void parse_options(int loader_argc, char** loader_argv)
{
    auto options_values = options::parse_options_values(loader_argc, loader_argv, handle_parse_error, false);

    if (extract_option_flag(options_values, "help")) {
        usage();
    }

#if CONF_memory_tracker
    if (extract_option_flag(options_values, "leak")) {
        opt_leak = true;
    }
#endif

    if (extract_option_flag(options_values, "disable_rofs_cache")) {
        opt_disable_rofs_cache = true;
    }

    if (extract_option_flag(options_values, "preload-zfs-library")) {
        opt_preload_zfs_library = true;
    }

    if (extract_option_flag(options_values, "extra-zfs-pools")) {
        opt_extra_zfs_pools = true;
    }

    // Note: negation pattern - default is true, flag disables it
    opt_zfs_auto_upgrade_internal = !extract_option_flag(options_values, "no-zfs-auto-upgrade");
#if CONF_libzfs
    opt_zfs_auto_upgrade = opt_zfs_auto_upgrade_internal;
#endif

    if (extract_option_flag(options_values, "noshutdown")) {
        opt_noshutdown = true;
    }

    if (extract_option_flag(options_values, "power-off-on-abort")) {
        opt_power_off_on_abort = true;
    }

    if (options::option_value_exists(options_values, "maxnic")) {
        opt_maxnic = true;
        maxnic = options::extract_option_int_value(options_values, "maxnic", handle_parse_error);
    }

#if CONF_tracepoints
    if (extract_option_flag(options_values, "trace-backtrace")) {
        opt_log_backtrace = true;
    }

    if (extract_option_flag(options_values, "trace-list")) {
        opt_list_tracepoints = true;
    }
#endif

    if (extract_option_flag(options_values, "verbose")) {
        opt_verbose = true;
        enable_verbose();
    }

#if CONF_tracepoints_sampler
    if (options::option_value_exists(options_values, "sampler")) {
        sampler_frequency = options::extract_option_int_value(options_values, "sampler", handle_parse_error);
        opt_enable_sampler = true;
    }
#endif

    if (extract_option_flag(options_values, "bootchart")) {
        opt_bootchart = true;
    }

#if CONF_tracepoints
    if (options::option_value_exists(options_values, "trace")) {
        auto tv = options::extract_option_values(options_values, "trace");
        for (auto t : tv) {
            std::vector<std::string> tmp;
            osv::split(tmp, t, " ,", true);
            for (auto t : tmp) {
                enable_tracepoint(t);
            }
        }
#if CONF_tracepoints_strace
        if (extract_option_flag(options_values, "strace")) {
            opt_strace = true;
        }
#endif
    }
#endif

    opt_mount = !extract_option_flag(options_values, "nomount");
    opt_pivot = !extract_option_flag(options_values, "nopivot");
    opt_random = !extract_option_flag(options_values, "norandom");
    opt_init = !extract_option_flag(options_values, "noinit");

    if (options::option_value_exists(options_values, "console")) {
        auto v = options::extract_option_values(options_values, "console");
        if (v.size() > 1) {
            printf("Ignoring '--console' options after the first.");
        }
        opt_console = v.front();
        debugf("console=%s\n", opt_console.c_str());
    }

    if (options::option_value_exists(options_values, "rootfs")) {
        auto v = options::extract_option_values(options_values, "rootfs");
        if (v.size() > 1) {
            printf("Ignoring '--rootfs' options after the first.");
        }
        opt_rootfs = v.front();
    }

    if (options::option_value_exists(options_values, "mount-fs")) {
        auto mounts = options::extract_option_values(options_values, "mount-fs");
        for (auto m : mounts) {
            std::vector<std::string> tmp;
            osv::split(tmp, m, ",", true);
            if (tmp.size() != 3 || tmp[0].empty() || tmp[1].empty() || tmp[2].empty()) {
                printf("Ignoring value: '%s' for option mount-fs, expected in format: <fs_type,url,path>\n", m.c_str());
                continue;
            }
            mntent mount = {
                .mnt_fsname = strdup(tmp[1].c_str()),
                .mnt_dir = strdup(tmp[2].c_str()),
                .mnt_type = strdup(tmp[0].c_str()),
                .mnt_opts = nullptr
            };
            opt_mount_fs.push_back(mount);
        }
    }

    if (options::option_value_exists(options_values, "env")) {
        for (auto t : options::extract_option_values(options_values, "env")) {
            debugf("Setting in environment: %s\n", t.c_str());
            putenv(strdup(t.c_str()));
        }
    }

    if (options::option_value_exists(options_values, "cwd")) {
        auto v = options::extract_option_values(options_values, "cwd");
        if (v.size() > 1) {
            printf("Ignoring '--cwd' options after the first.");
        }
        opt_chdir = v.front();
    }

    if (options::option_value_exists(options_values, "uid")) {
        opt_uid = options::extract_option_int_value(options_values, "uid", handle_parse_error);
        if (opt_uid < 0) {
            handle_parse_error("the argument for option '--uid' must not be negative");
        }
    }

    if (options::option_value_exists(options_values, "ip")) {
        opt_ip = options::extract_option_values(options_values, "ip");
    }

    if (options::option_value_exists(options_values, "defaultgw")) {
        for (auto t : options::extract_option_values(options_values, "defaultgw")) {
            opt_defaultgw.push_back(t);
        }
    }

    if (options::option_value_exists(options_values, "nameserver")) {
        for (auto t : options::extract_option_values(options_values, "nameserver")) {
            opt_nameserver.push_back(t);
        }
    }

#ifdef INET6
    // --ipv6 selects the IPv6-only boot path: DHCPv4 runs in the background,
    // and boot waits for SLAAC or DHCPv6 instead.  On an IPv6-only network
    // the wait for a DHCPv4 lease would otherwise never end.
    opt_ipv6_only = extract_option_flag(options_values, "ipv6");
#endif

    if (options::option_value_exists(options_values, "redirect")) {
        opt_redirect = options::extract_option_value(options_values, "redirect");
    }

    if (options::option_value_exists(options_values, "delay")) {
        boot_delay = std::chrono::duration_cast<std::chrono::nanoseconds>(1_s * options::extract_option_float_value(options_values, "delay", handle_parse_error));
    } else {
        boot_delay = std::chrono::duration_cast<std::chrono::nanoseconds>(1_s * 0.0f);
    }

    if (extract_option_flag(options_values, "nopci")) {
        opt_pci_disabled = true;
    }

#if CONF_drivers_ena
    if (extract_option_flag(options_values, "ena-llq")) {
        opt_ena_llq = true;
    }
#endif

    if (options::option_value_exists(options_values, "zfs-arc-max")) {
        // OpenZFS's arc_init() ignores a ceiling below MIN_ARC_MAX (64 MiB) or
        // at or above the memory size and keeps its default; the BSD ZFS's
        // lower bound is 16 MiB.  Refuse anything outside the stricter range
        // rather than boot with a cache size other than the one asked for.
        auto size = options::extract_option_size_value(options_values, "zfs-arc-max", handle_parse_error);
        if (size < (64ULL << 20) || size >= memory::phys_mem_size) {
            handle_parse_error("the argument for option '--zfs-arc-max' must be at least 64M "
                               "and less than the memory size");
        }
        zfs_arc_max_option = size;
    }

    if (options::option_value_exists(options_values, "idle-spin-max")) {
        auto us = options::extract_option_int_value(options_values, "idle-spin-max", handle_parse_error);
        auto limit = std::chrono::duration_cast<std::chrono::microseconds>(
            sched::cpu::idle_spin_max_limit).count();
        if (us < 0 || us > limit) {
            handle_parse_error("the argument for option '--idle-spin-max' must be from 0 to " +
                               std::to_string(limit));
        }
        sched::cpu::idle_spin_max = std::chrono::microseconds(us);
    }

#if CONF_drivers_crucible
    if (options::option_value_exists(options_values, "crucible")) {
        opt_crucible_targets = options::extract_option_value(options_values, "crucible");
    }

    if (options::option_value_exists(options_values, "crucible-uuid")) {
        opt_crucible_uuid = options::extract_option_value(options_values, "crucible-uuid");
    }

    if (options::option_value_exists(options_values, "crucible-block-size")) {
        opt_crucible_block_size = options::extract_option_int_value(options_values, "crucible-block-size", handle_parse_error);
    }

    if (options::extract_option_flag(options_values, "crucible-read-only", handle_parse_error)) {
        opt_crucible_read_only = true;
    }

    auto extract_generation = [&](const std::string& key) -> uint64_t {
        if (!options::option_value_exists(options_values, key)) { return 0; }
        try {
            return crucible::parse_generation(options::extract_option_value(options_values, key));
        } catch (const std::exception& e) {
            handle_parse_error(key + ": " + e.what());
            return 0;
        }
    };
    opt_crucible_generation = extract_generation("crucible-generation");

    // Parse indexed Crucible volumes (crucible0, crucible1, ...)
    for (int i = 0; i < MAX_CRUCIBLE_DEVICES; i++) {
        std::string targets_key = "crucible" + std::to_string(i);
        std::string uuid_key = "crucible" + std::to_string(i) + "-uuid";
        opt_crucible_generation_indexed[i] = extract_generation(targets_key + "-generation");

        if (options::option_value_exists(options_values, targets_key)) {
            opt_crucible_targets_indexed[i] = options::extract_option_value(options_values, targets_key);
        }

        if (options::option_value_exists(options_values, uuid_key)) {
            opt_crucible_uuid_indexed[i] = options::extract_option_value(options_values, uuid_key);
        }
    }
#endif

    if (!options_values.empty()) {
        for (auto other_option : options_values) {
            printf("unrecognized option: %s\n", other_option.first.c_str());
        }

        usage();
        osv::poweroff();
    }
}

// return the std::string and the commands_args poiting to them as a move
#if HIDE_SYMBOLS < 1
#include <iostream>
#endif
std::vector<std::vector<std::string> > prepare_commands(char* app_cmdline)
{
    std::vector<std::vector<std::string> > commands;
    bool ok;

//When the kernel is linked in with full standard C++ library
//and all symbols exposed, the std::cout needs to be initialized
//early before any C++ application is executed. This is not necessary
//when the kernel is built with all symbols but glibc and standard C++
//library hidden.
//For details please read comments of this commit a5e83688f1aa30498c5e270a6cdc04222ede8cb6
#if HIDE_SYMBOLS < 1
    std::cout << "Cmdline: " << app_cmdline << "\n";
#else
    printf("Cmdline: %s\n", app_cmdline);
#endif
    commands = osv::parse_command_line(app_cmdline, ok);

    if (!ok) {
        puts("Failed to parse command line.");
        osv::poweroff();
    }
    if (commands.size() == 0) {
        puts("This image has an empty command line. Nothing to run.");
        osv::poweroff();
    }

    return commands;
}

static std::string read_file(std::string fn)
{
    FILE *fp = fopen(fn.c_str(), "r");
    if (!fp) {
        return "";
    }

    size_t line_length = 0;
    char *line_buffer = nullptr;
    ssize_t read;
    std::string content;
    while ((read = getline(&line_buffer, &line_length, fp)) != -1) {
        content += line_buffer;
    }
    free(line_buffer);
    fclose(fp);

    return content;
}

static void stop_all_remaining_app_threads()
{
    while(!application::unsafe_stop_and_abandon_other_threads()) {
        usleep(100000);
    }
}

static int load_fs_library(const char* fs_library_path, std::function<int()> on_load_fun = nullptr)
{
    // Load and initialize filesystem driver
    if (dlopen(fs_library_path, RTLD_LAZY)) {
        if (on_load_fun) {
           return on_load_fun();
        } else {
           return 0;
        }
    } else {
        debugf("Could not load and/or initialize %s.\n", fs_library_path);
        return 1;
    }
}

const auto libsolaris_path = "/usr/lib/fs/libsolaris.so";
static int load_zfs_library_and_mount_zfs_root(bool pivot_when_error = false)
{
    // Load and initialize ZFS filesystem driver implemented in libsolaris.so
    return load_fs_library(libsolaris_path, [pivot_when_error]() {
        zfsdev::zfsdev_init();

        auto error = mount_rootfs("/zfs", "/dev/vblk0.1", "zfs", 0, (void *)"osv", opt_pivot);
        if (!error && opt_pivot && opt_extra_zfs_pools) {
            import_extra_zfs_pools();
        }
        if (error) {
            debug("Could not mount zfs root filesystem.\n");
            if (pivot_when_error) {
                // Continue with ramfs (already mounted)
                pivot_rootfs("/");
            }
        } else {
            bsd_shrinker_init();
            boot_time.event("ZFS mounted");
        }
        return error;
    });
}


static int load_ext_library_and_mount_ext_root(bool pivot_when_error = false)
{
    // Load and initialize EXT filesystem driver implemented in libext.so
    return load_fs_library("/usr/lib/fs/libext.so", [pivot_when_error]() {
        auto error = mount_rootfs("/ext", "/dev/vblk0.1", "ext", 0, nullptr, opt_pivot);
        if (error) {
            debug("Could not mount ext root filesystem.\n");
            if (pivot_when_error) {
                // Continue with ramfs (already mounted)
                pivot_rootfs("/");
            }
        } else {
            boot_time.event("EXT mounted");
        }
        return error;
    });
}

// Wait for a command given on the command line to finish.  A non-zero return
// code is printed on the console even without --verbose: it is the only sign
// of failure from a program that prints none, and scripts/test.py looks for it.
static void join_command(shared_app_t app)
{
    int ret = app->join();
    if (ret) {
        debug_always("program %s returned %d\n", app->get_command().c_str(), ret);
    }
}

#if CONF_networking_stack && defined(INET6)
// Solicit a Router Advertisement on each interface and wait, up to
// timeout_ms, for the address SLAAC forms from it, or for an RA that asks for
// DHCPv6; then start the DHCPv6 client if the network asked for it.  The
// kernel keeps processing later RAs, so this only decides how long boot (or
// the background thread) watches.
static void ipv6_autoconf(const std::vector<std::string>& ifs, int timeout_ms)
{
    for (auto& if_name : ifs) {
        if (osv::if_ipv6_autoconf(if_name, timeout_ms) != 0) {
            continue;
        }
        if (!osv::if_ipv6_wants_dhcp(if_name)) {
            debugf("%s: IPv6 address configured by SLAAC\n", if_name.c_str());
            continue;
        }
#if CONF_networking_dhcp6
        debugf("%s: Router Advertisement requests DHCPv6, starting the client\n",
               if_name.c_str());
        dhcp6_start(true);
#endif
    }
}
#endif

void* do_main_thread(void *_main_args)
{
    auto app_cmdline = static_cast<char*>(_main_args);

    if (!arch_setup_console(opt_console)) {
        abort("Unknown console:%s\n", opt_console.c_str());
    }
    arch_init_drivers();
    console::console_init();
    nulldev::nulldev_init();
    if (opt_random) {
        randomdev::randomdev_init();
    }

    boot_time.event("drivers loaded");

    if (opt_mount) {
        unmount_devfs();

        if (opt_rootfs.compare("rofs") == 0) {
            auto error = mount_rootfs("/rofs", "/dev/vblk0.1", "rofs", MNT_RDONLY, nullptr, opt_pivot);
            if (error) {
                debug("Could not mount rofs root filesystem.\n");
            }

            if (opt_disable_rofs_cache) {
                debug("Disabling ROFS memory cache.\n");
                rofs_disable_cache();
            }
            boot_time.event("ROFS mounted");
        } else if (opt_rootfs.compare("ext") == 0) {
            load_ext_library_and_mount_ext_root();
        } else if (opt_rootfs.compare("zfs") == 0) {
            load_zfs_library_and_mount_zfs_root();
        } else if (opt_rootfs.compare("ramfs") == 0) {
            // NOTE: The ramfs is already mounted, we just need to mount fstab
            // entries. That's the only difference between this and --nomount.

            // TODO: Avoid the hack of using pivot_rootfs() just for mounting
            // the fstab entries.
            pivot_rootfs("/");
        } else if (opt_rootfs.compare("virtiofs") == 0) {
            auto error = mount_rootfs("/virtiofs", "/dev/virtiofs0", "virtiofs", MNT_RDONLY, nullptr, opt_pivot);
            if (error) {
                debug("Could not mount virtiofs root filesystem.\n");
            }

            boot_time.event("Virtio-fs mounted");
        } else {
            // Auto-discovery: try rofs -> virtio-fs -> ext -> ZFS
            debug("Auto-discovering the root filesystem...\n");
            if (mount_rootfs("/rofs", "/dev/vblk0.1", "rofs", MNT_RDONLY, nullptr, opt_pivot) == 0) {
                if (opt_disable_rofs_cache) {
                    debug("Disabling ROFS memory cache.\n");
                    rofs_disable_cache();
                }
                boot_time.event("ROFS mounted");
            } else if (mount_rootfs("/virtiofs", "/dev/virtiofs0", "virtiofs", MNT_RDONLY, nullptr, opt_pivot) == 0) {
                boot_time.event("Virtio-fs mounted");
            } else if (load_ext_library_and_mount_ext_root(true) == 0) {
                boot_time.event("Extfs mounted");
            } else {
                if (load_zfs_library_and_mount_zfs_root(true)) {
                    debug("Failed to discover the rootfs filesystem. Staying on bootfs.\n");
                }
            }
        }
    }

    //This option is only used by ZFS builder
    if (opt_preload_zfs_library) {
        if (load_fs_library(libsolaris_path)) {
            fprintf(stderr, "Failed to preload ZFS library. Powering off.\n");
            osv::poweroff();
        }
    }

#if CONF_networking_stack
#ifdef INET6
    // Enable IPv6 StateLess Address AutoConfiguration (SLAAC)
    osv::set_ipv6_accept_rtadv(true);
#endif

    bool has_if = false;
    osv::for_each_if([&has_if] (std::string if_name) {
        if (if_name == "lo0")
            return;

        has_if = true;

        if (osv::ifup(if_name) != 0)
            debug("Could not initialize network interface.\n");

        if (opt_ip.size() == 0) {
            // Start DHCP by default and wait for an IP
            if (osv::if_add_addr(if_name, "0.0.0.0", "255.255.255.0") != 0)
                debug("Could not add 0.0.0.0 IP to interface.\n");
        }
    });
    if (has_if) {
#if CONF_networking_dhcp
        if (opt_ip.size() == 0) {
#ifdef INET6
            if (opt_ipv6_only) {
                // IPv6-only: don't block on a DHCPv4 lease that will never
                // arrive. Kick DHCPv4 off in the background (harmless if there
                // is no v4 server) and rely on SLAAC below for addressing.
                dhcp_start(false);
            } else
#endif
            dhcp_start(true);
        } else {
#endif
            // Add interface IP addresses
            for (auto t : opt_ip) {
                std::vector<std::string> tmp;
                osv::split(tmp, t, " ,", true);
                if (tmp.size() != 3)
                    abort("incorrect parameter on --ip");

                printf("%s: %s %s\n",tmp[0].c_str(),tmp[1].c_str(), tmp[2].c_str());

                if (osv::if_add_addr(tmp[0], tmp[1], tmp[2]) != 0)
                    debug("Could not add IP address to interface.\n");
            }
            // Add default gateway routes
            // One default route is allowed for IPv4 and one for IPv6
            if (opt_defaultgw.size() != 0) {
                bool has_defaultgw_v4=false, has_defaultgw_v6=false;
                for (auto t : opt_defaultgw) {
                    auto addr = boost::asio::ip::make_address(t);
                    if (addr.is_v4()) {
                        if (!has_defaultgw_v4) {
                            osv_route_add_network("0.0.0.0",
                                                  "0.0.0.0",
                                                  t.c_str());
                            has_defaultgw_v4 = true;
                        }
                    }
                    else {
                        if (!has_defaultgw_v6) {
                            osv_route_add_network("::",
                                                  "::",
                                                  t.c_str());
                            has_defaultgw_v6 = true;
                        }
                    }
                }
            }
            // Add nameserver addresses
            if (opt_nameserver.size() != 0) {
                std::vector<boost::asio::ip::address> dns_servers;
                for (auto t : opt_nameserver) {
                    auto addr = boost::asio::ip::make_address(t);
                    dns_servers.push_back(addr);
                }
                if (!dns_servers.empty()) {
                    osv::set_dns_config(dns_servers, std::vector<std::string>());
                }
            }
#if CONF_networking_dhcp
        }
#endif
    }

#ifdef INET6
    // Router discovery and SLAAC run in the background, as on Linux and
    // FreeBSD, so that they do not delay boot.  Boot waits for them only when
    // IPv6 is the way to get an address: with --ipv6, or when no interface
    // got an IPv4 address.  Skipped when a static --ip was set.
    if (has_if && opt_ip.size() == 0 && osv::get_ipv6_accept_rtadv()) {
        std::vector<std::string> ifs;
        bool has_ipv4 = false;
        osv::for_each_if([&] (std::string if_name) {
            if (if_name == "lo0")
                return;
            ifs.push_back(if_name);
            auto ip = osv::if_ip(if_name);
            has_ipv4 |= !ip.empty() && ip != "0.0.0.0";
        });
        if (opt_ipv6_only || !has_ipv4) {
            ipv6_autoconf(ifs, opt_ipv6_only ? 10000 : 3000);
        } else {
            sched::thread::make([ifs] { ipv6_autoconf(ifs, 10000); },
                sched::thread::attr().detached().name("ipv6-autoconf"))->start();
        }
    }
#endif

    std::string if_ip;
    auto nr_ips = 0;

    osv::for_each_if([&](std::string if_name) {
        if (if_name == "lo0")
            return;
        if_ip = osv::if_ip(if_name);
        nr_ips++;
    });
    if (nr_ips == 1) {
       setenv("OSV_IP", if_ip.c_str(), 1);
    }
#endif

    // Initialize Crucible after network is configured
#if CONF_drivers_crucible
    // Legacy single volume support (--crucible)
    if (!opt_crucible_targets.empty()) {
        int ret = crucible::crucible_init(opt_crucible_targets, opt_crucible_uuid,
                                          opt_crucible_block_size, opt_crucible_read_only, 0, opt_crucible_generation);
        if (ret != 0) {
            kprintf("loader: Crucible initialization returned error %d (boot continues)\n", ret);
        }
    }

    // Multi-volume support (--crucible0, --crucible1, ...)
    for (int i = 0; i < MAX_CRUCIBLE_DEVICES; i++) {
        if (!opt_crucible_targets_indexed[i].empty()) {
            int ret = crucible::crucible_init(opt_crucible_targets_indexed[i],
                                              opt_crucible_uuid_indexed[i],
                                              opt_crucible_block_size, opt_crucible_read_only, i,
                                              opt_crucible_generation_indexed[i]);
            if (ret != 0) {
                kprintf("loader: Crucible device %d initialization returned error %d (boot continues)\n",
                        i, ret);
            }
        }
    }
#endif

    if (!opt_chdir.empty()) {
        debugf("Chdir to: '%s'\n", opt_chdir.c_str());

        if (chdir(opt_chdir.c_str()) != 0) {
            perror("chdir");
        }
        debug("chdir done\n");
    }

#if CONF_memory_tracker
    if (opt_leak) {
        debug("Enabling leak detector.\n");
        memory::tracker_enabled = true;
    }
#endif

    boot_time.event("Total time");
#ifdef __x86_64__
    // Some hypervisors like firecracker when booting OSv
    // look for this write to this port as a signal of end of
    // boot time.
    processor::outb(123, 0x3f0);
#endif /* __x86_64__ */

    if (opt_bootchart) {
        boot_time.print_chart();
    } else {
        boot_time.print_total_time();
    }

    if (!opt_redirect.empty()) {
        // redirect stdout and stdin to the given file, instead of the console
        // use ">>filename" to append, instead of replace, to a file.
        bool append = (opt_redirect.substr(0, 2) == ">>");
        auto fn = opt_redirect.substr(append ? 2 : 0);
        int fd = open(fn.c_str(),
                O_WRONLY | O_CREAT | (append ? O_APPEND: O_TRUNC), 777);
        if (fd < 0) {
            perror("output redirection failed");
        } else {
            printf("%s stdout and stderr to %s\n", (append ? "Appending" : "Writing"), fn.c_str());
            close(1);
            close(2);
            dup(fd);
            dup(fd);
        }
    }

    // Only now, so that the boot's own work (mounting filesystems, importing
    // extra ZFS pools) runs as root, and every command, those in /init
    // included, as the --uid user.
    osv_set_app_uid(opt_uid);

    auto commands = prepare_commands(app_cmdline);

    // Run command lines in /init/* before the manual command line
    if (opt_init) {
        std::vector<std::vector<std::string>> init_commands;
        struct dirent **namelist = nullptr;
        int count = scandir("/init", &namelist, NULL, alphasort);
        for (int i = 0; i < count; i++) {
            if (!strcmp(".", namelist[i]->d_name) ||
                    !strcmp("..", namelist[i]->d_name)) {
                free(namelist[i]);
                continue;
            }
            std::string fn("/init/");
            fn += namelist[i]->d_name;
            auto cmdline = read_file(fn);
            debugf("Running from %s: %s\n", fn.c_str(), cmdline.c_str());
            bool ok;
            auto new_commands = osv::parse_command_line(cmdline, ok);
            free(namelist[i]);
            if (ok) {
                init_commands.insert(init_commands.end(),
                        new_commands.begin(), new_commands.end());
            }
        }
        free(namelist);
        commands.insert(commands.begin(),
                 init_commands.begin(), init_commands.end());
    }

    // run each payload in order
    // Our parse_command_line() leaves at the end of each command a delimiter,
    // can be '&' if we need to run this command in a new thread, or ';' or
    // empty otherwise, to run in this thread. '&!' is the same as '&', but
    // doesn't wait for the thread to finish before exiting OSv.
    std::vector<shared_app_t> detached;
    std::vector<shared_app_t> bg;
    for (auto &it : commands) {
        std::vector<std::string> newvec(it.begin(), std::prev(it.end()));
        auto suffix = it.back();
        try {
            bool background = (suffix == "&") || (suffix == "&!");

            shared_app_t app;
            if (suffix == "!") {
                app = application::run(newvec[0], newvec, false, nullptr, "main", stop_all_remaining_app_threads);
            } else {
                app = application::run(newvec);
            }

            if (suffix == "&!") {
                detached.push_back(app);
            } else if (!background) {
                join_command(app);
            } else {
                bg.push_back(app);
            }
        } catch (const launch_error& e) {
            fprintf(stderr, "%s. Powering off.\n", e.what());
            osv::poweroff();
        }
    }

    for (auto app : bg) {
        join_command(app);
    }

    for (auto app : detached) {
        app->request_termination();
        debugf("Requested termination of %s, waiting...\n", app->get_command().c_str());
    }

    application::join_all();
    return nullptr;
}

void main_cont(int loader_argc, char** loader_argv)
{
    osv::firmware_probe();

    debugf("Firmware vendor: %s\n", osv::firmware_vendor().c_str());

    elf::create_main_program();

    std::vector<std::vector<std::string> > cmds;

    parse_options(loader_argc, loader_argv);

    setenv("OSV_VERSION", osv::version().c_str(), 1);

#if CONF_drivers_xen
    xen::irq_init();
#endif
#if CONF_drivers_acpi && defined(__x86_64__)
    // The page allocator switches to its per-CPU pools once smp_launch() has
    // brought up the other CPUs, and it sizes and places those pools by NUMA
    // node, so the topology must be known before then.
    numa::init();
#endif
    smp_launch();
    setenv("OSV_CPUS", std::to_string(sched::cpus.size()).c_str(), 1);
    boot_time.event("SMP launched");

    auto end = osv::clock::uptime::now() + boot_delay;
    while (end > osv::clock::uptime::now()) {
        // spin
    }

    memory::enable_debug_allocator();

#if CONF_drivers_acpi
    acpi::init();
#endif

    if (sched::cpus.size() > sched::max_cpus) {
        printf("Too many cpus, can't boot with greater than %u cpus.\n", sched::max_cpus);
        poweroff();
    }

#if CONF_tracepoints
    if (opt_list_tracepoints) {
        list_all_tracepoints();
    }

    enable_trace();
    if (opt_log_backtrace) {
        // can only do this after smp_launch, otherwise the IDT is not initialized,
        // and backtrace_safe() fails as soon as we get an exception
        enable_backtraces();
    }
#if CONF_tracepoints_strace
    if (opt_strace) {
        start_strace();
    }
#endif
#endif
    sched::init_detached_threads_reaper();
    elf::setup_missing_symbols_detector();

    bsd_init();

    vfs_init();
    boot_time.event("VFS initialized");
    //ramdisk_init();

#if CONF_networking_stack
    net_init();
    boot_time.event("Network initialized");
#endif

    arch::irq_enable();

#ifndef AARCH64_PORT_STUB
#if CONF_tracepoints_sampler
    if (opt_enable_sampler) {
        prof::config config{std::chrono::nanoseconds(1000000000 / sampler_frequency)};
        prof::start_sampler(config);
    }
#endif
#endif /* !AARCH64_PORT_STUB */

    // multiple programs can be run -> separate their arguments

    pthread_t pthread;
    // run the payload in a pthread, so pthread_self() etc. work
    // start do_main_thread unpinned (== pinned to all cpus)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    for (size_t ii=0; ii<sched::cpus.size(); ii++) {
        CPU_SET(ii, &cpuset);
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setaffinity_np(&attr, sizeof(cpuset), &cpuset);
    pthread_create(&pthread, &attr, do_main_thread, (void *) __app_cmdline);
    void* retval;
    pthread_join(pthread, &retval);

    if (opt_noshutdown) {
        // If the --noshutdown option is given, continue running the system,
        // and whatever threads might be running, even after main returns
        debug("main() returned.\n");
        sched::thread::wait_until([] { return false; });
    }

#if CONF_memory_tracker
    if (memory::tracker_enabled) {
        debug("Leak testing done. Please use 'osv leak show' in gdb to analyze results.\n");
        osv::halt();
    } else {
#endif
        osv::shutdown();
#if CONF_memory_tracker
    }
#endif
}

int __loader_argc = 0;
char** __loader_argv = nullptr;
char* __app_cmdline = nullptr;
