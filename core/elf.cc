/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/elf.hh>
#include <osv/app.hh>
#include <osv/mmu.hh>
#include <osv/kernel_config_fork.h>
#if CONF_fork
#include <osv/fork_arena.hh>
#endif
#include <osv/kernel_config_elf_debug.h>
#include <osv/kernel_config_lazy_stack.h>
#include <osv/kernel_config_lazy_stack_invariant.h>
#include <exception>
#include <memory>
#include <string.h>
#include <osv/align.hh>
#include <osv/debug.hh>
#include <stdlib.h>
#include <unistd.h>
#include <boost/range/algorithm/find.hpp>
#include <functional>
#include <iterator>
#include <osv/sched.hh>
#include <osv/trace.hh>
#include <osv/version.hh>
#include <osv/stubbing.hh>
#include <sys/utsname.h>
#include <osv/demangle.hh>
#include <osv/export.h>
#include <boost/version.hpp>
#include <deque>
#include <osv/string_utils.hh>

#include "arch.hh"
#include "arch-elf.hh"
#include "cpuid.hh"
#include "libc/pthread.hh"

#if CONF_elf_debug
#define elf_debug(format,...) kprintf("ELF [tid:%d, mod:%d, %s]: " format, sched::thread::current()->id(), _module_index, _pathname.c_str(), ##__VA_ARGS__)
#else
#define elf_debug(...)
#endif

TRACEPOINT(trace_elf_load, "%s", const char *);
TRACEPOINT(trace_elf_unload, "%s", const char *);
TRACEPOINT(trace_elf_lookup, "%s", const char *);
TRACEPOINT(trace_elf_lookup_next, "%s", const char *);
TRACEPOINT(trace_elf_lookup_addr, "%p", const void *);

extern void* elf_start;
extern size_t elf_size;
extern char libvdso_start[];

using namespace boost::range;

namespace elf {

#if CONF_fork
void cxa_forget_range(void *start, void *end);   // runtime.cc
#endif


const ulong program::core_module_index = 0;

namespace {

unsigned symbol_type(Elf64_Sym& sym)
{
    return sym.st_info & 15;
}

unsigned symbol_binding(Elf64_Sym& sym)
{
    return sym.st_info >> 4;
}

}

symbol_module::symbol_module()
    : symbol()
    , obj()
{
}

symbol_module::symbol_module(Elf64_Sym* _sym, object* _obj)
    : symbol(_sym)
    , obj(_obj)
{
}

void* symbol_module::relocated_addr() const
{
    void* base = obj->base();
    if (symbol->st_shndx == SHN_UNDEF || symbol->st_shndx == SHN_ABS) {
        base = 0;
    }
    switch (symbol_type(*symbol)) {
    case STT_NOTYPE:
    case STT_OBJECT:
    case STT_FUNC:
        return base + symbol->st_value;
        break;
    case STT_IFUNC:
        return reinterpret_cast<void *(*)()>(base + symbol->st_value)();
    case STT_TLS:
        return obj->tls_addr() + symbol->st_value;
    default:
        abort("Unknown symbol type %d\n", symbol_type(*symbol));
    }
}

u64 symbol_module::size() const
{
    return symbol->st_size;
}

std::atomic<ptrdiff_t> object::_static_tls_alloc;

object::object(program& prog, std::string pathname)
    : _prog(prog)
    , _pathname(pathname)
    , _tls_segment()
    , _tls_init_size()
    , _tls_uninit_size()
    , _static_tls(false)
    , _static_tls_offset(0)
    , _initial_tls_size(0)
    , _dynamic_table(nullptr)
    , _module_index(_prog.register_dtv(this))
    , _is_dynamically_linked_executable(false)
    , _init_called(false)
    , _eh_frame(0)
    , _visibility_thread(nullptr)
    , _visibility_level(VisibilityLevel::Public)
    , _dlopen_ed(false)
    , _kernel_module(false)
{
    elf_debug("Instantiated\n");
}

object::~object()
{
    elf_debug("Removed\n");
    _prog.free_dtv(this);
}

ulong object::module_index() const
{
    return _module_index;
}

#if CONF_fork
// An object loaded in AS0 is visible everywhere.  One a fork child loaded is
// visible in its owner, and in an address space that maps its range: a child
// the owner forked after the load (its clone maps the object).  AS0 never maps
// a child's object: each load takes a range no other listed object has.
static mmu::address_space *const gone_owner = reinterpret_cast<mmu::address_space*>(1);

bool object::visible_here() const
{
    auto owner = owner_as();
    if (!owner) {
        return true;
    }
    auto cur = mmu::current_address_space();
    if (owner == cur) {
        return true;
    }
    if (cur == mmu::kernel_address_space()) {
        return false;
    }
    return mmu::intersects_vma(reinterpret_cast<uintptr_t>(_base),
                               reinterpret_cast<uintptr_t>(_end));
}

bool object::visible_here_nolock() const
{
    auto owner = owner_as();
    return !owner || owner == mmu::current_address_space();
}
#endif

bool object::visible(void) const
{
#if CONF_fork
    if (!visible_here()) {
        return false;
    }
#endif
    auto level = _visibility_level.load(std::memory_order_acquire);
    if (level == VisibilityLevel::Public) {
        return true;
    }

    auto thread = _visibility_thread.load(std::memory_order_acquire);
    if (!thread) { //Unlikely, but ...
        return true;
    }

    auto current_thread = sched::thread::current();
    if (level == VisibilityLevel::ThreadOnly) {
        return thread == current_thread;
    }

    // Is current thread the same as "thread" or is it a child of it?
    if (thread == current_thread) {
        return true;
    }

    bool visible = false;
    auto next_parent_id = current_thread->parent_id();
    while (next_parent_id) {
        sched::with_thread_by_id(next_parent_id, [&next_parent_id, &visible, thread] (sched::thread *t) {
            if (t == thread) {
                visible = true;
                next_parent_id = 0;
            } else {
                next_parent_id = t ? t->parent_id() : 0;
            }
        });
    }
    return visible;
}

void object::set_visibility(elf::VisibilityLevel visibilityLevel)
{
    _visibility_thread.store(visibilityLevel == VisibilityLevel::Public ? nullptr : sched::thread::current(),
             std::memory_order_release);
    _visibility_level.store(visibilityLevel, std::memory_order_release);
}

template <>
void* object::lookup(const char* symbol)
{
    symbol_module sm{lookup_symbol(symbol, false), this};
    if (!sm.symbol || sm.symbol->st_shndx == SHN_UNDEF) {
        return nullptr;
    }
    return sm.relocated_addr();
}

void* object::cached_lookup(const std::string& name)
{
    auto cached_address_it = _cached_symbols.find(name);
    if (cached_address_it != _cached_symbols.end()) {
        return cached_address_it->second;
    }
    else {
        void *symbol_address = lookup(name.c_str());
#if CONF_fork
        fork_arena::kernel_heap_scope kh;   // the object's cache is global
#endif
        _cached_symbols[name] = symbol_address;
        return symbol_address;
    }
}

std::vector<Elf64_Shdr> object::sections()
{
    size_t bytes = size_t(_ehdr.e_shentsize) * _ehdr.e_shnum;
    std::unique_ptr<char[]> tmp(new char[bytes]);
    read(_ehdr.e_shoff, tmp.get(), bytes);
    auto p = tmp.get();
    std::vector<Elf64_Shdr> ret;
    for (unsigned i = 0; i < _ehdr.e_shnum; ++i, p += _ehdr.e_shentsize) {
        ret.push_back(*reinterpret_cast<Elf64_Shdr*>(p));
    }
    return ret;
}

std::string object::section_name(const Elf64_Shdr& shdr)
{
    if (_ehdr.e_shstrndx == SHN_UNDEF) {
        return {};
    }
    if (!_section_names_cache) {
#if CONF_fork
        fork_arena::kernel_heap_scope kh;   // the object's cache is global
#endif
        auto s = sections().at(_ehdr.e_shstrndx);
        std::unique_ptr<char[]> p(new char[s.sh_size]);
        read(s.sh_offset, p.get(), s.sh_size);
        _section_names_cache = std::move(p);
    }
    return _section_names_cache.get() + shdr.sh_name;
}

std::vector<Elf64_Sym> object::symbols() {
    auto symtab = dynamic_ptr<Elf64_Sym>(DT_SYMTAB);
    auto len = symtab_len();
    return std::vector<Elf64_Sym>(symtab, symtab + len);
}

const char * object::symbol_name(const Elf64_Sym * sym) {
    auto strtab = dynamic_ptr<char>(DT_STRTAB);
    return strtab + sym->st_name;
}

void* object::entry_point() const {
    return _base + _ehdr.e_entry;
}

file::file(program& prog, ::fileref f, std::string pathname)
    : object(prog, pathname)
    , _f(f)
{
    load_elf_header();
    load_program_headers();
#if CONF_fork
    // A non-PIE (ET_EXEC) image keeps its writable .data/.bss at the fixed low
    // virtual addresses the linker chose, which fall in PML4 slot 0 (VA 0 ..
    // 512 GB).  clone_address_space() SHARES slot 0 verbatim -- it is the
    // kernel's own slot and is never COW-cloned -- so a fork child and its
    // parent would share the SAME physical pages for the app's globals: the
    // child's writes to them silently leak into and corrupt the parent's
    // address space (no fault, no assert).  Refuse such an image at load with a
    // clear, actionable error rather than corrupt; it must be relinked as PIE
    // (-pie) so the loader can place its writable data in a COW-isolated
    // application slot.  Checked here in the ctor (not set_base) so the throw
    // unwinds cleanly before the object is wrapped in a shared_ptr whose
    // partial-construction deleter would run.  The VA bound
    // (pml4_app_first << 39 == 1 << 39 == 0x8000000000) is arch-independent in
    // clone_address_space, so this guard holds for x86-64 and aarch64.
    if (!is_pic()) {
        for (auto& phdr : _phdrs) {
            if (phdr.p_type == PT_LOAD && (phdr.p_flags & PF_W) &&
                phdr.p_vaddr < 0x8000000000ull /* slot 1 start = 512 GB */) {
                throw osv::invalid_elf_error(
                    "non-PIE executable [" + pathname + "] has writable data in"
                    " the shared kernel PML4 slot 0; it cannot be safely"
                    " fork()ed -- relink as PIE (-pie)");
            }
        }
    }
#endif
}

file::~file()
{
}

memory_image::memory_image(program& prog, void* base)
    : object(prog, "")
{
    _ehdr = *static_cast<Elf64_Ehdr*>(base);
    auto p = static_cast<Elf64_Phdr*>(base + _ehdr.e_phoff);
    assert(_ehdr.e_phentsize == sizeof(*p));
    _phdrs.assign(p, p + _ehdr.e_phnum);
}

void memory_image::load_segment(const Elf64_Phdr& phdr)
{
}

void memory_image::unload_segment(const Elf64_Phdr& phdr)
{
}

void memory_image::read(Elf64_Off offset, void* data, size_t size)
{
    throw std::runtime_error("cannot load from Elf memory image");
}

void file::load_elf_header()
{
    try {
        read(0, &_ehdr, sizeof(_ehdr));
    } catch(error &e) {
        throw osv::invalid_elf_error(
                std::string("can't read elf header: ") + strerror(e.get()));
    }
    if (!(_ehdr.e_ident[EI_MAG0] == '\x7f'
          && _ehdr.e_ident[EI_MAG1] == 'E'
          && _ehdr.e_ident[EI_MAG2] == 'L'
          && _ehdr.e_ident[EI_MAG3] == 'F')) {
        throw osv::invalid_elf_error("bad elf header");
    }
    if (!(_ehdr.e_ident[EI_CLASS] == ELFCLASS64)) {
        throw osv::invalid_elf_error("bad elf class");
    }
    if (!(_ehdr.e_ident[EI_DATA] == ELFDATA2LSB)) {
        throw osv::invalid_elf_error("bad elf endianness");
    }
    if (!(_ehdr.e_ident[EI_VERSION] == EV_CURRENT)) {
        throw osv::invalid_elf_error("bad elf version");
    }
    if (!(_ehdr.e_ident[EI_OSABI] == ELFOSABI_LINUX
          || _ehdr.e_ident[EI_OSABI] == 0)) {
        throw osv::invalid_elf_error("bad os abi");
    }
    if (!(_ehdr.e_type == ET_DYN || _ehdr.e_type == ET_EXEC)) {
        throw osv::invalid_elf_error(
                "bad executable type (only shared-object, PIE or non-PIE executable supported)");
    }
    if(_ehdr.e_machine != ELF_KERNEL_MACHINE_TYPE) {
        throw osv::invalid_elf_error("machine type for " + _pathname + " differs from the kernel");
    }
}

void file::read(Elf64_Off offset, void* data, size_t size)
{
    // read(fileref, ...) is void, and crashes with assertion failure if the
    // file is not long enough. So we need to check first.
    auto fsize = ::size(_f);
    if (fsize < offset + size) {
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "executable too short %s: file_size=%lu need=%lu",
                 _pathname.c_str(), (unsigned long)fsize,
                 (unsigned long)(offset + size));
        throw osv::invalid_elf_error(buf);
    }
    ::read(_f, data, offset, size);
}

namespace {

void* align(void* addr, ulong align, ulong offset)
{
    return align_up(addr - offset, align) + offset;
}

}

static bool intersects_with_kernel(Elf64_Addr elf_addr)
{
    void *addr = reinterpret_cast<void*>(elf_addr);
    return addr >= elf_start && addr < elf_start + elf_size;
}

void object::set_base(void* base)
{
    std::vector<const Elf64_Phdr*> pt_load_headers;
    for (auto& p : _phdrs) {
        if (p.p_type == PT_LOAD) {
            pt_load_headers.push_back(&p);
        }
    }

    auto p = *std::min_element(pt_load_headers.begin(), pt_load_headers.end(),
                              [](const Elf64_Phdr* a, const Elf64_Phdr* b)
                                  { return a->p_vaddr < b->p_vaddr; });
    auto q = *std::max_element(pt_load_headers.begin(), pt_load_headers.end(),
                              [](const Elf64_Phdr* a, const Elf64_Phdr* b)
                                  { return a->p_vaddr < b->p_vaddr; });

    if (!is_core() && !is_pic()) {
        // Verify non-PIC executable ((aka position dependent)) does not collide with the kernel
        if (intersects_with_kernel(p->p_vaddr) || intersects_with_kernel(q->p_vaddr + q->p_memsz)) {
            abort("Non-PIC executable [%s] collides with kernel: [%p-%p] !\n",
                    pathname().c_str(), p->p_vaddr, q->p_vaddr + q->p_memsz);
        }
        // Override the passed in value as the base for non-PICs (Position Dependant Executables)
        // needs to be set to 0 because all the addresses in it are absolute
        _base = 0x0;
        _headers_start = reinterpret_cast<void*>(p->p_vaddr) + _ehdr.e_phoff;
    } else {
        // Otherwise for kernel, PIEs and shared libraries set the base as requested by caller
        _base = align(base, p->p_align, p->p_vaddr & (p->p_align - 1)) - p->p_vaddr;
        _headers_start = _base + _ehdr.e_phoff;
    }

    _end = _base + q->p_vaddr + q->p_memsz;
    elf_debug("The base set to: %018p and end: %018p\n", _base, _end);
}

void object::reserve_address_range(void* hint)
{
    set_base(hint);
    if (!is_pic()) {
        // A position dependent executable is loaded at the addresses it was
        // linked for.
        return;
    }
    // Reserve a free range of addresses for the segments, with room to
    // align the first one (up to its p_align, e.g. 2 MB, more than the
    // segments need: unmapped addresses, not memory), and map the segments
    // over the reservation.
    // unload_segments() frees the whole range, for a later object to reuse.
    // (Segments are mapped with mmap_fixed, which replaces whatever is
    // already mapped there, so they must only be mapped in a reserved range.)
    const Elf64_Phdr* first = nullptr;
    for (auto& p : _phdrs) {
        if (p.p_type == PT_LOAD && (!first || p.p_vaddr < first->p_vaddr)) {
            first = &p;
        }
    }
    auto start = align_down(reinterpret_cast<uintptr_t>(_base) + first->p_vaddr, mmu::page_size);
    auto end = align_up(reinterpret_cast<uintptr_t>(_end), mmu::page_size);
    size_t size = end - start + std::max<size_t>(first->p_align, mmu::page_size);
    _reserved_start = mmu::map_anon(hint, size, 0, 0);
    _reserved_size = size;
    set_base(_reserved_start);
}

void* object::base() const
{
    return _base;
}

void* object::end() const
{
    return _end;
}

void file::load_program_headers()
{
    _phdrs.resize(_ehdr.e_phnum);
    for (unsigned i = 0; i < _ehdr.e_phnum; ++i) {
        read(_ehdr.e_phoff + i * _ehdr.e_phentsize,
            &_phdrs[i],
            _ehdr.e_phentsize);
    }
}

void file::load_segment(const Elf64_Phdr& phdr)
{
    ulong vstart = align_down(phdr.p_vaddr, mmu::page_size);
    ulong filesz_unaligned = phdr.p_vaddr + phdr.p_filesz - vstart;
    ulong filesz = align_up(filesz_unaligned, mmu::page_size);
    ulong memsz = align_up(phdr.p_vaddr + phdr.p_memsz, mmu::page_size) - vstart;

    unsigned perm = get_segment_mmap_permissions(phdr);

    // Under CONF_fork, eagerly POPULATE every file-backed segment at load.
    //
    // Two distinct fork hazards make the on-demand (lazy) mapping of a
    // file-backed PT_LOAD segment unsafe once the program fork()s:
    //
    //  1. WRITABLE segments (.data/.got/.got.plt) are RELOCATED in memory at
    //     load (object::relocate / relocate_pltgot rewrite the GOT with this
    //     object's base, the resolver trampoline pointer and jump-slot
    //     targets).  Those writes diverge the page from its on-disk contents.
    //     If a relocated page is demand-paged (not resident) when fork() clones
    //     the address space, the child inherits an EMPTY leaf PTE and its first
    //     access re-reads the ORIGINAL, unrelocated bytes from the file
    //     (pltgot[1]=0, raw jump slots) -- the child's lazy PLT resolver then
    //     dereferences a NULL elf::object and faults (the resolve_pltgot
    //     fork-coherence bug).
    //
    //  2. READ-ONLY exec/rodata segments (.text/.rodata) are byte-identical to
    //     the file, so they have no relocation-divergence problem -- but when
    //     the executable lives on a DEMAND-PAGED backing store (ROFS) a forked
    //     child that touches a page not yet resident takes a page fault whose
    //     servicing must READ FROM DISK (rofs_read_blocks -> blocking
    //     virtio-blk I/O) and/or acquire the AS-wide vmas write lock.  Both can
    //     BLOCK and reschedule.  That fault can be NESTED inside another
    //     in-flight fork/COW fault (exception_depth >= 2), where no reschedule
    //     is allowed, so the reschedule trips assert(exception_depth <= 1) in
    //     reschedule_from_interrupt (seen as the "ROFS-demand-page-nested-in-
    //     fork-fault" wall: a forked PostgreSQL backend touching a cold .text
    //     page aborts the unikernel -- reproduced on an fs=rofs_with_zfs
    //     conf_fork=1 image).  The fs=ramfs image sidesteps this by baking
    //     .text into the loader so nothing is ever demand-paged; we instead PIN
    //     the whole segment resident at load so no fork child ever takes a
    //     demand fault on it.  (A pure fs=zfs root, where the whole image is one
    //     ZFS pool, happens not to hit the abort in practice because the
    //     postmaster warms most .text through the ZFS ARC before forking, but
    //     pinning closes the race there too and is correct for any backing fs.)
    //
    // Populating the WHOLE segment resident at load makes clone_address_space
    // COW-share already-present pages, so every fork child resolves .text/.data
    // accesses against a present PTE -- no demand read, no nested blocking
    // fault, and writable pages carry the correct RELOCATED contents.  This is
    // load-time work (preemptable, not at nested exception depth) so it is
    // safe.  Gated on CONF_fork: the non-fork build is byte-identical.
    //
    // CAVEATS (do not read this as an absolute guarantee):
    //  - populate is BEST-EFFORT: map_file does not fail if a page cannot be
    //    populated and populate::page swallows an allocation failure, so under
    //    memory pressure a page can still be left demand-paged.  It removes the
    //    fault in the common case, it does not make the fault impossible.
    //  - It covers only objects loaded through THIS path: the main executable
    //    and every shared library present at load/DT_NEEDED time (so all of
    //    PostgreSQL's .so's, which the postmaster loads BEFORE forking).  A
    //    library a CHILD dlopen()s AFTER fork is mapped only in that child and
    //    is NOT covered here; the same nested-fault class can recur for it.
    //    That is a latent gap, not something this change introduces, and PG's
    //    pre-fork load order avoids it.  The deeper fix is to make the nested
    //    blocking fault safe (relax/handle assert(exception_depth <= 1)); this
    //    populate is the smaller, more upstreamable step.
    //  - COST direction: this pins the whole RO text+rodata (and the writable
    //    segments as before) resident for the object's lifetime and does the
    //    read I/O synchronously at load.  The cost scales with binary+library
    //    size, NOT with child count (children COW-share the resident pages).
    //    Fine for a ~50 MB postgres under a multi-GiB guest; weigh it for a very
    //    large executable in a memory-tight guest or a cold-boot-latency path.
    unsigned populate = 0;
#if CONF_fork
    populate = mmu::mmap_populate;
#endif
    auto flag = mmu::mmap_fixed | (mlocked() ? mmu::mmap_populate : populate);
#if CONF_fork
    if (kernel_module() && (perm & mmu::perm_write)) {
        // Fork shares this segment with every child (see
        // add_fork_shared_module_range()), so it must be memory of its own:
        // a private file mapping would map the page cache's pages
        // copy-on-write, and sharing such a page would let a write reach the
        // cache.  Copy the file's bytes into populated anonymous memory.
        mmu::map_anon(_base + vstart, memsz, mmu::mmap_fixed | mmu::mmap_populate, perm);
        read(phdr.p_offset, _base + phdr.p_vaddr, phdr.p_filesz);
        mmu::add_fork_shared_module_range(reinterpret_cast<uintptr_t>(_base) + vstart,
                                          reinterpret_cast<uintptr_t>(_base) + vstart + memsz);
        elf_debug("Loaded and mapped shared PT_LOAD segment at: %018p of size: 0x%x\n",
                  _base + vstart, memsz);
        return;
    }
#endif
    mmu::map_file(_base + vstart, filesz, flag, perm, _f, align_down(phdr.p_offset, mmu::page_size));
    if (phdr.p_filesz != phdr.p_memsz) {
        assert(perm & mmu::perm_write);
        memset(_base + vstart + filesz_unaligned, 0, filesz - filesz_unaligned);
        if (memsz != filesz) {
            // The anonymous tail of .bss is not populated under fork: a page
            // never written faults in as a zero page, in a child as here,
            // without I/O.  Populating it would allocate all of a large .bss.
            auto tail_flag = mmu::mmap_fixed | (mlocked() ? mmu::mmap_populate : 0);
            mmu::map_anon(_base + vstart + filesz, memsz - filesz, tail_flag, perm);
        }
    }
    elf_debug("Loaded and mapped PT_LOAD segment at: %018p of size: 0x%x\n", _base + vstart, filesz);
}

bool object::mlocked()
{
    for (auto&& s : sections()) {
        if (section_name(s) == ".note.osv-mlock") {
            return true;
        }
    }
    return false;
}

bool object::has_non_writable_text_relocations()
{
    return dynamic_exists(DT_TEXTREL);
}

Elf64_Note::Elf64_Note(void *_base, char *str)
{
    Elf64_Word *base = reinterpret_cast<Elf64_Word *>(_base);
    n_type = base[2];

    n_owner.reserve(base[0]);
    n_value.reserve(base[1]);

    // The note section strings will include the trailing 0. std::string
    // doesn't like that very much, and comparisons against a string that is
    // constructed from this string will fail. Therefore the - 1 at the end
    if (base[0] > 0) {
        n_owner.assign(str, base[0] -1);
    }
    str = align_up(str + base[0], 4);
    if (base[1] > 0) {
        n_value.assign(str, base[1] - 1);
    }
}

extern "C" char _pie_static_tls_start, _pie_static_tls_end;
void object::load_segments()
{
    elf_debug("Loading segments\n");
    for (unsigned i = 0; i < _ehdr.e_phnum; ++i) {
        auto &phdr = _phdrs[i];
        if (phdr.p_type == PT_LOAD) {
            load_segment(phdr);
        }
    }
}

void object::process_headers()
{
    elf_debug("Processing headers\n");
    for (unsigned i = 0; i < _ehdr.e_phnum; ++i) {
        auto &phdr = _phdrs[i];
        switch (phdr.p_type) {
        case PT_NULL:
            break;
        case PT_DYNAMIC:
            _dynamic_table = reinterpret_cast<Elf64_Dyn*>(_base + phdr.p_vaddr);
            break;
        case PT_INTERP:
            _is_dynamically_linked_executable = true;
            break;
        case PT_NOTE: {
            if (phdr.p_memsz < 16) {
                /* we have the PT_NOTE segment in the linker scripts,
                 * but if we have no note sections we will end up with
                 * a zero length segment. Handle this case by validating
                 * the phdr length.
                 */
                break;
            }
            void *start = _base + phdr.p_vaddr;
            char *str = align_up((char *)start + 3 * sizeof(Elf64_Word), 4);
            struct Elf64_Note header(start, str);

            if (header.n_type != NT_VERSION) {
                break;
            }

            if (header.n_owner != "OSv") {
                break;
            }

            // FIXME: In the future, we should probably prevent loading of libosv.so in this
            // situation.
            if (header.n_value != osv::version()) {
                printf("WARNING: libosv.so version mismatch. Kernel is %s, lib is %s\n",
                        osv::version().c_str(), header.n_value.c_str());
            }
            break;
        }
        case PT_LOAD:
        case PT_PHDR:
        case PT_GNU_STACK:
        case PT_GNU_RELRO:
        case PT_PAX_FLAGS:
        case PT_GNU_PROPERTY:
            break;
        case PT_GNU_EH_FRAME:
            _eh_frame = _base + phdr.p_vaddr;
            break;
        case PT_TLS:
            _tls_segment = _base + phdr.p_vaddr;
            _tls_init_size = phdr.p_filesz;
            _tls_uninit_size = phdr.p_memsz - phdr.p_filesz;
            _tls_alignment = phdr.p_align;
            elf_debug("Found TLS segment at %018p of aligned size: 0x%x\n", _tls_segment, get_aligned_tls_size());
            break;
        default:
            abort("Unknown p_type in executable %s: %d\n", pathname(), phdr.p_type);
        }
    }
    if (_is_dynamically_linked_executable && _tls_segment) {
        auto app_tls_size = get_aligned_tls_size();
        ulong pie_static_tls_maximum_size = &_pie_static_tls_end - &_pie_static_tls_start;
        if (app_tls_size > pie_static_tls_maximum_size) {
            // The reservation at the end of the kernel TLS is NOT big enough
            // to hold the app static TLS. Let us calculate what the reservation should be
            // and inform user how to relink kernel
            auto kernel_tls_size = sched::kernel_tls_size();
            auto kernel_tls_used_size = kernel_tls_size - pie_static_tls_maximum_size;
            auto kernel_tls_needed_size = align_up(kernel_tls_used_size + app_tls_size, 64UL);
            auto app_tls_needed_size = kernel_tls_needed_size - kernel_tls_used_size;
            printf("WARNING: %s is a PIE using TLS of size %lu "
                   "which is greater than the %lu bytes limit. "
                   "Either re-link the kernel by adding 'app_local_exec_tls_size=%lu' "
                   "to ./scripts/build or re-link the app with '-shared' instead of '-pie'.\n",
                    pathname().c_str(), app_tls_size, pie_static_tls_maximum_size, app_tls_needed_size);
        }
    }
}

void file::unload_segment(const Elf64_Phdr& phdr)
{
    ulong vstart = align_down(phdr.p_vaddr, mmu::page_size);
    ulong filesz_unaligned = phdr.p_vaddr + phdr.p_filesz - vstart;
    ulong filesz = align_up(filesz_unaligned, mmu::page_size);
    ulong memsz = align_up(phdr.p_vaddr + phdr.p_memsz, mmu::page_size) - vstart;
    mmu::munmap(_base + vstart, filesz);
    mmu::munmap(_base + vstart + filesz, memsz - filesz);
}

void object::unload_segments()
{
    if (_reserved_size) {
        // The segments and what is left of the reservation around them
        // cover the reserved range, so free all of it at once.
        mmu::munmap(_reserved_start, _reserved_size);
        return;
    }
    for (unsigned i = 0; i < _ehdr.e_phnum; ++i) {
        auto &phdr = _phdrs[i];
        switch (phdr.p_type) {
        case PT_LOAD:
            unload_segment(phdr);
            break;
        default:
            break;
        }
     }
}

unsigned object::get_segment_mmap_permissions(const Elf64_Phdr& phdr)
{
    unsigned perm = 0;
    if (phdr.p_flags & PF_X)
        perm |= mmu::perm_exec;
    if (phdr.p_flags & PF_W)
        perm |= mmu::perm_write;
    if (phdr.p_flags & PF_R)
        perm |= mmu::perm_read;
    return perm;
}

void object::fix_permissions()
{
    if(has_non_writable_text_relocations()) {
        make_text_writable(false);
    }

    //Process GNU_RELRO segments only to make GOT and others read-only
    for (auto&& phdr : _phdrs) {
        if (phdr.p_type != PT_GNU_RELRO)
            continue;

        ulong vstart = align_down(phdr.p_vaddr, mmu::page_size);
        ulong memsz = align_up(phdr.p_vaddr + phdr.p_memsz, mmu::page_size) - vstart;

        mmu::mprotect(_base + vstart, memsz, mmu::perm_read);
    }
}

void object::make_text_writable(bool flag)
{
    for (auto&& phdr : _phdrs) {
        if (phdr.p_type != PT_LOAD)
            continue;

        ulong vstart = align_down(phdr.p_vaddr, mmu::page_size);
        ulong memsz = align_up(phdr.p_vaddr + phdr.p_memsz, mmu::page_size) - vstart;

        unsigned perm = get_segment_mmap_permissions(phdr);
        mmu::mprotect(_base + vstart, memsz, flag ? perm | mmu::perm_write : perm);
    }
}

template <typename T>
T* object::dynamic_ptr(unsigned tag)
{
    return static_cast<T*>(_base + dynamic_tag(tag).d_un.d_ptr);
}

template <typename T>
T* object::opt_dynamic_ptr(unsigned tag)
{
    auto r = _dynamic_tag(tag);
    if (r) {
        return static_cast<T*>(_base + r->d_un.d_ptr);
    }
    return nullptr;
}

Elf64_Xword object::dynamic_val(unsigned tag)
{
    return dynamic_tag(tag).d_un.d_val;
}

const char* object::dynamic_str(unsigned tag)
{
    return dynamic_ptr<const char>(DT_STRTAB) + dynamic_val(tag);
}

bool object::dynamic_exists(unsigned tag)
{
    return _dynamic_tag(tag);
}

Elf64_Dyn* object::_dynamic_tag(unsigned tag)
{
    if (!_dynamic_table) {
        return nullptr;
    }
    for (auto p = _dynamic_table; p->d_tag != DT_NULL; ++p) {
        if (p->d_tag == tag) {
            return p;
        }
    }
    return nullptr;
}

Elf64_Dyn& object::dynamic_tag(unsigned tag)
{
    auto r = _dynamic_tag(tag);
    if (!r) {
        throw osv::invalid_elf_error("missing tag");
    }
    return *r;
}

std::vector<const char *>
object::dynamic_str_array(unsigned tag)
{
    auto strtab = dynamic_ptr<const char>(DT_STRTAB);
    std::vector<const char *> r;
    for (auto p = _dynamic_table; p->d_tag != DT_NULL; ++p) {
        if (p->d_tag == tag) {
            r.push_back(strtab + p->d_un.d_val);
        }
    }
    return r;
}

static std::string demangle(const char *name) {
    auto demangled = osv::demangle(name);
    std::string ret(name);
    if (demangled) {
        ret += " (";
        ret += demangled.get();
        ret += ")";
    }
    return ret;
}

symbol_module object::symbol(unsigned idx, bool ignore_missing)
{
    auto symtab = dynamic_ptr<Elf64_Sym>(DT_SYMTAB);
    assert(dynamic_val(DT_SYMENT) == sizeof(Elf64_Sym));
    auto sym = &symtab[idx];
    auto binding = symbol_binding(*sym);
    if (binding == STB_LOCAL) {
        return symbol_module(sym, this);
    }
    auto nameidx = sym->st_name;
    auto name = dynamic_ptr<const char>(DT_STRTAB) + nameidx;
    auto ret = _prog.lookup(name, this);
    if (!ret.symbol && binding == STB_WEAK) {
        return symbol_module(sym, this);
    }
    if (!ret.symbol) {
        if (ignore_missing) {
            debugf("%s: ignoring missing symbol %s\n", pathname().c_str(), demangle(name).c_str());
        } else {
            abort("%s: failed looking up symbol %s\n", pathname().c_str(), demangle(name).c_str());
        }
    }
    return ret;
}

// symbol_other(idx) is similar to symbol(idx), except that the symbol is not
// looked up in the object itself, just in the other objects.
symbol_module object::symbol_other(unsigned idx)
{
    auto symtab = dynamic_ptr<Elf64_Sym>(DT_SYMTAB);
    assert(dynamic_val(DT_SYMENT) == sizeof(Elf64_Sym));
    auto sym = &symtab[idx];
    auto nameidx = sym->st_name;
    auto name = dynamic_ptr<const char>(DT_STRTAB) + nameidx;
    symbol_module ret(nullptr,nullptr);
    _prog.with_modules([&](const elf::program::modules_list &ml) {
        for (auto module : ml.objects) {
            if (module == this)
                continue; // do not match this module
            if (auto sym = module->lookup_symbol(name, false)) {
                ret = symbol_module(sym, module);
                break;
            }
        }
    });
    if (!ret.symbol) {
        abort("%s: failed looking up symbol %s in other objects\n",
                pathname().c_str(), demangle(name).c_str());
    }
    return ret;
}

void object::relocate_rela()
{
    if(has_non_writable_text_relocations()) {
        make_text_writable(true);
    }

    auto rela = dynamic_ptr<Elf64_Rela>(DT_RELA);
    assert(dynamic_val(DT_RELAENT) == sizeof(Elf64_Rela));
    unsigned nb = dynamic_val(DT_RELASZ) / sizeof(Elf64_Rela);
    for (auto p = rela; p < rela + nb; ++p) {
        auto info = p->r_info;
        u32 sym = info >> 32;
        u32 type = info & 0xffffffff;
        void *addr = _base + p->r_offset;
        auto addend = p->r_addend;

        // TLS descriptor relocations were traditionally placed in DT_JMPREL
        // (see relocate_pltgot()), but newer linkers (e.g., GNU ld 2.46)
        // place them in DT_RELA.
        if (type == ARCH_TLSDESC) {
            arch_relocate_tls_desc(sym, addr, addend);
            continue;
        }
        if (!arch_relocate_rela(type, sym, addr, addend)) {
            debug_early_u64("relocate_rela(): unknown relocation type ", type);
            abort();
        }
    }
    elf_debug("Relocated %d symbols in DT_RELA\n", nb);
}

void object::relocate_relr()
{
    //SHT_RELR: The section holds an array of relocation entries, used to encode
    //relative relocations that do not require explicit addends or other information.
    auto relr = dynamic_ptr<Elf64_Relr>(DT_RELR);
    unsigned nb = dynamic_val(DT_RELRSZ) / sizeof(Elf64_Relr);
    void **reloc_addr = 0;
    for (auto p = relr; p < relr + nb; ++p) {
        // - An even entry indicates a location which needs a relocation
        //   and sets up where for subsequent odd entries.
        // - An odd entry indicates a bitmap encoding up to 63 locations following where.
        // - Odd entries can be chained.
        auto entry = *p;
        if ((entry & 1) == 0) {
            reloc_addr = static_cast<void**>(_base + entry);
            u64 val = *reinterpret_cast<u64*>(reloc_addr);
            *reloc_addr++ = _base + val;
        } else {
            int bit_idx = 0;
            for (size_t bitmap = entry; (bitmap >>= 1); bit_idx++) {
                if (bitmap & 1) {
                    u64 val = *reinterpret_cast<u64*>(reloc_addr + bit_idx);
                    *(reloc_addr + bit_idx) = _base + val;
                }
            }
            reloc_addr += (8 * sizeof(Elf64_Addr) - 1);
	}
    }
    elf_debug("Relocated %d symbols in DT_RELR\n", nb);
}

extern "C" { void __elf_resolve_pltgot(void); }

void object::relocate_pltgot()
{
    auto pltgot = dynamic_ptr<void*>(DT_PLTGOT);
    void *original_plt = nullptr;
    if (pltgot[1]) {
        // The library was prelinked before being copied to OSV, so the
        // .GOT.PLT entries point not to the .PLT but to a prelinked address
        // of the actual function. We'll need to return the link to the .PLT.
        // The prelinker saved us in pltgot[1] the address of .plt + 0x16.
#ifdef AARCH64_PORT_STUB
        assert(0);
#endif /* AARCH64_PORT_STUB */
        original_plt = static_cast<void*>(_base + (u64)pltgot[1]);
    }
    // PLTGOT resolution has a special calling convention,
    // for x64 the symbol index and some word is pushed on the stack,
    // for AArch64 &pltgot[n] and LR are pushed on the stack,
    // so we need an assembly stub to convert it back to the
    // standard calling convention.
    pltgot[1] = this;
    pltgot[2] = reinterpret_cast<void*>(__elf_resolve_pltgot);

    bool bind_now = dynamic_exists(DT_BIND_NOW) ||
        (dynamic_exists(DT_FLAGS) && (dynamic_val(DT_FLAGS) & DF_BIND_NOW)) ||
        (dynamic_exists(DT_FLAGS_1) && (dynamic_val(DT_FLAGS_1) & DF_1_NOW)) || mlocked();

#if CONF_fork
    // Under CONF_fork, EAGERLY bind every PLT jump slot at load time (in AS0,
    // before any fork).  Lazy PLT binding is not fork-coherent: a forked child
    // running in its own COW address space that is the FIRST to hit an
    // unresolved slot must run the resolver (elf::object::resolve_pltgot ->
    // object::symbol -> program::lookup) in that child.  Two facets bite there:
    //   (1) GOT-slot: a demand-paged, relocation-dirtied GOT page not resident
    //       at fork is re-read UNRELOCATED from the file in the child (the
    //       resolve_pltgot NULL-deref fixed in 8d775cc01), and
    //   (2) SYMBOL-LOOKUP: the child's resolver walks the shared object list /
    //       symbol tables and can fail to FIND a symbol the parent resolves
    //       fine (the "sem_wait/preadv/pwritev not found" wall under heavy PG
    //       fork load).
    // Resolving all slots up front in AS0 removes BOTH: no forked child ever
    // runs the resolver, and the resolution WRITES each GOT slot so its page is
    // anonymous + resident and clone_address_space() COW-shares the RELOCATED
    // contents.  This runs before fix_permissions() write-protects RELRO, so
    // the slot writes never hit a read-only page.  It supersedes the
    // mmap_populate-of-writable-segments half of 8d775cc01 (the writes here
    // already pin the GOT resident) while remaining complementary to its
    // identity-heap _used_by_resolve_plt_got insert (which now only matters for
    // objects dlopen'd AFTER the first fork).
    bind_now = true;
#endif

    auto rel = dynamic_ptr<Elf64_Rela>(DT_JMPREL);
    auto nrel = dynamic_val(DT_PLTRELSZ) / sizeof(*rel);
    for (auto p = rel; p < rel + nrel; ++p) {
        auto info = p->r_info;
        u32 type = info & 0xffffffff;
        void *addr = _base + p->r_offset;
        assert(type == ARCH_JUMP_SLOT || type == ARCH_TLSDESC || type == ARCH_IRELATIVE);
        if (type == ARCH_JUMP_SLOT) {
            if (bind_now) {
                // If on-load binding is requested (instead of the default lazy
                // binding), try to resolve all the PLT entries now.
                // If symbol cannot be resolved warn about it instead of aborting
                u32 sym = info >> 32;
                auto _sym = symbol(sym, true);
                if (arch_relocate_jump_slot(_sym, addr, p->r_addend))
                    continue;
            }
            if (original_plt) {
                // Restore the link to the original plt.
                // We know the JUMP_SLOT entries are in plt order, and that
                // each plt entry is 16 bytes.
                *static_cast<void**>(addr) = original_plt + (p-rel)*16;
            } else {
                // The JUMP_SLOT entry already points back to the PLT, just
                // make sure it is relocated relative to the object base.
                *static_cast<u64*>(addr) += reinterpret_cast<u64>(_base);
            }
        } else if (type == ARCH_IRELATIVE) {
            *static_cast<void**>(addr) = reinterpret_cast<void *(*)()>(_base + p->r_addend)();
        } else {
            u32 sym = info >> 32;
            arch_relocate_tls_desc(sym, addr, p->r_addend);
        }
    }
    elf_debug("Relocated %d PLT symbols\n", nrel);
}

void* object::resolve_pltgot(unsigned index)
{
    assert(sched::preemptable());
    auto rel = dynamic_ptr<Elf64_Rela>(DT_JMPREL);
    auto slot = rel[index];
    auto info = slot.r_info;
    u32 sym = info >> 32;
    u32 type = info & 0xffffffff;
    assert(type == ARCH_JUMP_SLOT);
    void *addr = _base + slot.r_offset;
    auto sm = symbol(sym);

    if (sm.obj != this) {
        WITH_LOCK(_used_by_resolve_plt_got_mutex) {
#if CONF_fork
            // A lazily-resolved PLT slot may first be hit by a FORKED CHILD,
            // running in its own COW address space.  Without this scope the set
            // node std::unordered_set::insert allocates would land in the
            // child's private COW arena, while the set itself lives in the
            // shared elf::object (identity heap).  A sibling or AS0 later walking
            // this shared set (e.g. at module unload, or its own resolve) would
            // dereference a node mapped only in that child's -- possibly already
            // reclaimed -- address space: the NULL/COW-stale fault in the elf
            // resolver.  Forcing the node onto the identity heap keeps the set
            // coherent across every fork address space.
            fork_arena::kernel_heap_scope kh;
            // Only an AS0 object needs pinning here.  An object a fork child
            // loaded is held by its address space until it retires, and a
            // reference to it from another object would keep it (and a cycle
            // between two of them, both) loaded for good.
            if (!sm.obj->owner_as())
#endif
            _used_by_resolve_plt_got.insert(sm.obj->shared_from_this());
        }
    }

    if (!arch_relocate_jump_slot(sm, addr, slot.r_addend)) {
        debug_early("resolve_pltgot(): failed jump slot relocation\n");
        abort();
    }

    return *static_cast<void**>(addr);
}

void object::relocate()
{
    assert(!dynamic_exists(DT_REL));
    if (dynamic_exists(DT_JMPREL)) {
        relocate_pltgot();
    }
    if (dynamic_exists(DT_RELA)) {
        relocate_rela();
    }
    if (dynamic_exists(DT_RELR)) {
        relocate_relr();
    }
}

unsigned long
elf64_hash(const char *name)
{
    unsigned long h = 0, g;
    while (*name) {
        h = (h << 4) + (unsigned char)(*name++);
        if ((g = h & 0xf0000000)) {
            h ^= g >> 24;
        }
        h  &=  0x0fffffff;
    }
    return h;
}

uint_fast32_t
dl_new_hash(const char *s)
{
    uint_fast32_t h = 5381;
    for (unsigned char c = *s; c != '\0'; c = *++s) {
        h = h * 33 + c;
    }
    return h & 0xffffffff;
}

constexpr Elf64_Versym old_version_symbol_mask = Elf64_Versym(1) << 15;

// Lookup the given name in the ELF symbol hash table. Two formats of
// hash tables are supported:
// 1. Traditional UNIX System V ELF format (the "DT_HASH" dynamic tag).
// 2. Newer "DT_GNU_HASH" dynamic tag introduced in 2006 in GNU binutils.
// The newer format has recently become the default because it does
// faster lookups when the symbol table is large.
static Elf64_Sym*
lookup_symbol(const char* name, Elf64_Sym* symtab, const char* strtab,
              const Elf64_Word* dt_hash, const Elf64_Word* dt_gnu_hash,
              const Elf64_Versym* version_symtab)
{
    if (dt_gnu_hash) { // prefer DT_GNU_HASH, if it exists
        auto nbucket = dt_gnu_hash[0];
        auto symndx = dt_gnu_hash[1];
        auto maskwords = dt_gnu_hash[2];
        auto shift2 = dt_gnu_hash[3];
        auto bloom = reinterpret_cast<const Elf64_Xword*>(dt_gnu_hash + 4);
        auto C = sizeof(*bloom) * 8;
        auto hashval = dl_new_hash(name);
        auto bword = bloom[(hashval / C) % maskwords];
        auto hashbit1 = hashval % C;
        auto hashbit2 = (hashval >> shift2) % C;
        if ((bword >> hashbit1) == 0 || (bword >> hashbit2) == 0) {
            return nullptr;
        }
        auto buckets = reinterpret_cast<const Elf64_Word*>(bloom + maskwords);
        auto chains = buckets + nbucket - symndx;
        auto idx = buckets[hashval % nbucket];
        if (idx == 0) {
            return nullptr;
        }
        do {
            if ((chains[idx] & ~1) != (hashval & ~1)) {
                continue;
            }
            if (version_symtab && version_symtab[idx] & old_version_symbol_mask) { //Ignore old version symbols
                continue;
            }
            if (strcmp(&strtab[symtab[idx].st_name], name) == 0) {
                return &symtab[idx];
            }
        } while ((chains[idx++] & 1) == 0);
    } else { // DT_HASH:
        auto nbucket = dt_hash[0];
        auto buckets = dt_hash + 2;
        auto chain = buckets + nbucket;
        for (auto ent = buckets[elf64_hash(name) % nbucket];
                ent != STN_UNDEF;
                ent = chain[ent]) {
            auto &sym = symtab[ent];
            if (strcmp(name, &strtab[sym.st_name]) == 0) {
                return &sym;
            }
        }
    }
    return nullptr;
}


Elf64_Sym* object::lookup_symbol(const char* name, bool self_lookup)
{
    if (!visible()) {
        return nullptr;
    }
    Elf64_Sym* symtab = dynamic_ptr<Elf64_Sym>(DT_SYMTAB);
    char* strtab = dynamic_ptr<char>(DT_STRTAB);
    Elf64_Word* dt_hash = opt_dynamic_ptr<Elf64_Word>(DT_HASH);
    Elf64_Word* dt_gnu_hash = opt_dynamic_ptr<Elf64_Word>(DT_GNU_HASH);
    Elf64_Versym* version_symtab = (!self_lookup) ? opt_dynamic_ptr<Elf64_Versym>(DT_VERSYM) : nullptr;

    Elf64_Sym* sym = elf::lookup_symbol(name, symtab, strtab, dt_hash,
                                        dt_gnu_hash, version_symtab);
    if (sym && sym->st_shndx == SHN_UNDEF) {
        sym = nullptr;
    }
    return sym;
}

symbol_module object::lookup_symbol_deep(const char* name)
{
    symbol_module sym = { lookup_symbol(name, false), this };
    if (!sym.symbol) {
        auto deps = this->collect_dependencies_bfs();
        for (auto&& _obj : deps) {
            auto symbol = _obj->lookup_symbol(name, false);
            if (symbol) {
                sym = { symbol, _obj };
                break;
            }
        }
    }
    return sym;
}

unsigned object::symtab_len()
{
    if (dynamic_exists(DT_HASH)) {
        auto hashtab = dynamic_ptr<Elf64_Word>(DT_HASH);
        return hashtab[1];
    }
    auto hashtab = dynamic_ptr<Elf64_Word>(DT_GNU_HASH);
    auto nbucket = hashtab[0];
    auto symndx = hashtab[1];
    auto maskwords = hashtab[2];
    auto bloom = reinterpret_cast<const Elf64_Xword*>(hashtab + 4);
    auto buckets = reinterpret_cast<const Elf64_Word*>(bloom + maskwords);
    auto chains = buckets + nbucket - symndx;
    unsigned len = 0;
    for (unsigned b = 0; b < nbucket; ++b) {
        auto idx = buckets[b];
        if (idx == 0) {
            continue;
        }
        do {
            ++len;
        } while ((chains[idx++] & 1) == 0);
    }
    return len;
}

dladdr_info object::lookup_addr(const void* addr)
{
    dladdr_info ret;
    if (addr < _base || addr >= _end) {
        return ret;
    }
    if (!dynamic_exists(DT_STRTAB)) {
        return ret;
    }
    ret.fname = _pathname.c_str();
    ret.base = _base;
    auto strtab = dynamic_ptr<char>(DT_STRTAB);
    auto symtab = dynamic_ptr<Elf64_Sym>(DT_SYMTAB);
    auto len = symtab_len();
    symbol_module best;
    for (unsigned i = 1; i < len; ++i) {
        auto& sym = symtab[i];
        auto type = sym.st_info & 15;
        if (type != STT_OBJECT && type != STT_FUNC) {
            continue;
        }
        auto bind = symbol_binding(sym);
        if (bind != STB_GLOBAL && bind != STB_WEAK) {
            continue;
        }
        symbol_module sm{&sym, this};
        auto s_addr = sm.relocated_addr();
        if (s_addr > addr) {
            continue;
        }
        if (!best.symbol || sm.relocated_addr() > best.relocated_addr()) {
            best = sm;
        }
    }
    if (!best.symbol || addr > best.relocated_addr() + best.size()) {
        return ret;
    }
    ret.sym = strtab + best.symbol->st_name;
    ret.addr = best.relocated_addr();
    return ret;
}

bool object::contains_addr(const void* addr)
{
    return addr >= _base && addr < _end;
}

static std::string dirname(std::string path)
{
    auto pos = path.rfind('/');
    if (pos == path.npos) {
        return "/";
    }
    return path.substr(0, pos);
}

void object::load_needed(std::vector<std::shared_ptr<object>>& loaded_objects)
{
    std::vector<std::string> rpath;

    std::string rpath_str;
    // Prefer newer DT_RUNPATH
    if (dynamic_exists(DT_RUNPATH)) {
        rpath_str = dynamic_str(DT_RUNPATH);
    // Otherwise fall back to older DT_RPATH
    } else if (dynamic_exists(DT_RPATH)) {
        rpath_str = dynamic_str(DT_RPATH);
    }

    if (!rpath_str.empty()) {
        osv::replace_all(rpath_str, "$ORIGIN", dirname(_pathname));
        osv::split(rpath, rpath_str, ":");
    }
    auto needed = dynamic_str_array(DT_NEEDED);
    for (auto lib : needed) {
        elf_debug("Loading DT_NEEDED object: %s \n", lib);
        // A dependency newly loaded for a dlopen()-ed object is itself
        // loaded by dlopen(), e.g., its TLS cannot be in static TLS.
        auto obj = _prog.load_object(lib, rpath, loaded_objects, _dlopen_ed, kernel_module());
        if (obj) {
            // Keep a reference to the needed object, so it won't be
            // unloaded until this object is unloaded.
            _needed.push_back(std::move(obj));
        } else {
            debugf("could not load %s\n", lib);
        }
    }
}

void object::unload_needed()
{
    elf_debug("Unloading object dependent objects \n");
    _used_by_resolve_plt_got.clear();
    while (!_needed.empty()) {
        _needed.pop_back();
    }
}

ulong object::get_tls_size()
{
    return _tls_init_size + _tls_uninit_size;
}

ulong object::get_aligned_tls_size()
{
    return align_up(_tls_init_size + _tls_uninit_size, _tls_alignment);
}

void object::collect_dependencies(std::unordered_set<elf::object*>& ds)
{
    ds.insert(this);
    for (auto&& d : _needed) {
        if (!ds.count(d.get())) {
            d->collect_dependencies(ds);
        }
    }
}

std::deque<elf::object*> object::collect_dependencies_bfs()
{
    std::unordered_set<object*> deps_set;
    std::deque<object*> operate_queue;
    std::deque<object*> deps;
    operate_queue.push_back(this);
    deps_set.insert(this);

    while (!operate_queue.empty()) {
        object* obj = operate_queue.front();
        operate_queue.pop_front();
        deps.push_back(obj);
        for (auto&& d : obj->_needed) {
            if (!deps_set.count(d.get())) {
                deps_set.insert(d.get());
                operate_queue.push_back(d.get());
            }
        }
    }
    return deps;
}

std::string object::soname()
{
    return dynamic_exists(DT_SONAME) ? dynamic_str(DT_SONAME) : std::string();
}

const std::vector<Elf64_Phdr> *object::phdrs()
{
    return &_phdrs;
}

std::string object::pathname()
{
    return _pathname;
}

// Run the object's static constructors or similar initialization
void object::run_init_funcs(int argc, char** argv)
{
    if (is_statically_linked_executable() || is_linux_dl()) {
        return;
    }
    // Invoke any init functions if present and pass in argc and argv
    // The reason why we pass argv and argc is explained in issue #795
    if (dynamic_exists(DT_INIT)) {
        auto func = dynamic_ptr<void>(DT_INIT);
        if (func) {
            elf_debug("Executing DT_INIT function\n");
            reinterpret_cast<void(*)(int, char**)>(func)(argc, argv);
            elf_debug("Finished executing DT_INIT function\n");
        }
    }
    if (dynamic_exists(DT_INIT_ARRAY)) {
        auto funcs = dynamic_ptr<void(*)(int, char**)>(DT_INIT_ARRAY);
        auto nr = dynamic_val(DT_INIT_ARRAYSZ) / sizeof(*funcs);
        elf_debug("Executing %d DT_INIT_ARRAYSZ functions\n", nr);
        for (auto i = 0u; i < nr; ++i) {
            funcs[i](argc, argv);
        }
        elf_debug("Finished executing %d DT_INIT_ARRAYSZ functions\n", nr);
    }
    _init_called = true;
}

// Run the object's static destructors or similar finalization
void object::run_fini_funcs()
{
    if (is_statically_linked_executable() || is_linux_dl()) {
        return;
    }
    if(!_init_called){
        return;
    }
    if (dynamic_exists(DT_FINI_ARRAY)) {
        auto funcs = dynamic_ptr<void (*)()>(DT_FINI_ARRAY);
        auto nr = dynamic_val(DT_FINI_ARRAYSZ) / sizeof(*funcs);
        elf_debug("Executing %d DT_FINI_ARRAYSZ functions\n", nr);
        // According to the standard, call functions in reverse order.
        for (int i = nr - 1; i >= 0; --i) {
            funcs[i]();
        }
        elf_debug("Finished executing %d DT_FINI_ARRAYSZ functions\n", nr);
    }
    if (dynamic_exists(DT_FINI)) {
        auto func = dynamic_ptr<void>(DT_FINI);
        if (func) {
            elf_debug("Executing DT_FINI function\n");
            reinterpret_cast<void(*)()>(func)();
        }
    }
}

void* object::tls_addr()
{
    auto t = sched::thread::current();
    auto r = t->get_tls(_module_index);
    if (!r) {
        r = t->setup_tls(_module_index, _tls_segment, _tls_init_size, _tls_uninit_size);
    }
    return r;
}

void object::alloc_static_tls()
{
    if (is_core()) {
        return;
    }

    auto tls_size = get_tls_size();
    if (!_static_tls && tls_size) {
        _static_tls = true;
        if (_is_dynamically_linked_executable) {
            elf_debug("Marked static TLS for a PIE of size: 0x%x\n", tls_size);
        } else {
            _static_tls_offset = _static_tls_alloc.fetch_add(tls_size, std::memory_order_relaxed);
            elf_debug("Allocated static TLS at offset: 0x%x of size: 0x%x\n", _static_tls_offset, tls_size);
        }
    }
}

bool object::is_core()
{
    return _prog._core.get() == this;
}

void object::init_static_tls()
{
    std::unordered_set<object*> deps;
    collect_dependencies(deps);
    bool static_tls = false;
    for (auto&& obj : deps) {
        if (obj->is_core()) {
            continue;
        }
        static_tls |= obj->_static_tls;
        _initial_tls_size = std::max(_initial_tls_size, obj->static_tls_end());
        // Align initial_tls_size to 64 bytes, to not break the 64-byte
        // alignment of the TLS segment defined in loader.ld.
        _initial_tls_size = align_up(_initial_tls_size, (size_t)64);
    }
    if (!static_tls) {
        _initial_tls_size = 0;
        return;
    }
    if (_initial_tls_size) {
        _initial_tls.reset(new char[_initial_tls_size]);
    }
    for (auto&& obj : deps) {
        if (obj->is_core()) {
            continue;
        }
        if (obj->is_dynamically_linked_executable()) {
            obj->prepare_local_tls(_initial_tls_offsets);
            elf_debug("Initialized local-exec static TLS for %s\n", obj->pathname().c_str());
        }
        else if (_initial_tls_size) {
            obj->prepare_initial_tls(_initial_tls.get(), _initial_tls_size,
                                     _initial_tls_offsets);
            elf_debug("Initialized initial-exec static TLS for %s of size: 0x%x\n", obj->pathname().c_str(), _initial_tls_size);
        }
    }
}

// This allocates single page of memory and sets its permissions so
// that any read, write or execution attempt would trigger a page fault
// to indicate to user that application tried to access missing symbol
// ignored by relocate_rela().
// TODO: In future this page can store the name addresses for each missing symbol
// and allow informing user which particular symbol was missing
void *missing_symbols_page_addr;
void setup_missing_symbols_detector()
{
    missing_symbols_page_addr = mmu::map_anon(nullptr, mmu::page_size, mmu::mmap_populate, mmu::perm_rw);
    assert(missing_symbols_page_addr);
    mmu::mprotect(missing_symbols_page_addr, mmu::page_size, 0);
}

program* s_program;

void create_main_program()
{
    assert(!s_program);
    s_program = new elf::program();
}

program::program(void* addr)
    : _load_hint(addr)
{
#ifdef __x86_64__
    void *program_base = (void*)(ELF_IMAGE_START + OSV_KERNEL_VM_SHIFT);
#else
    void *program_base = (void*)(ELF_IMAGE_START);
#endif
    _core = std::make_shared<memory_image>(*this, program_base);
    _core->set_base(program_base);
    assert(_core->module_index() == core_module_index);
    _core->load_segments();
    _core->process_headers();
    set_search_path({"/", "/usr/lib"});
    // Our kernel already supplies the features of a bunch of traditional
    // shared libraries:
    static const auto supplied_modules = {
          linux_dl_soname,
          "libresolv.so.2",
          "libc.so.6",
          "libm.so.6",
#ifdef __x86_64__
          "libc.musl-x86_64.so.1",
          "ld-musl-x86_64.so.1",
          // As noted in issue #1040 Boost version 1.69.0 and above is
          // compiled with hidden visibility, so even if the kernel uses
          // this library, it will not be visible for the application and
          // it will need to load its own version of this library.
#if BOOST_VERSION < 106900
#if HIDE_SYMBOLS < 1
          "libboost_system.so.1.55.0",
#endif
#endif
#endif /* __x86_64__ */
#ifdef __aarch64__
#if BOOST_VERSION < 106900
#if HIDE_SYMBOLS < 1
          "libboost_system-mt.so.1.55.0",
#endif
#endif
#endif /* __aarch64__ */
          "libpthread.so.0",
          "libdl.so.2",
          "librt.so.1",
#if HIDE_SYMBOLS < 1
          "libstdc++.so.6",
#endif
          "libaio.so.1",
          "libxenstore.so.3.0",
          "libcrypt.so.1",
          "libutil.so",
    };
    modules_list *ml;
    {
#if CONF_fork
        // The object-list vector (modules_list::objects) is read by forked
        // children under rcu_read_lock (object_containing_addr), which runs
        // with preemption DISABLED.  Keep its backing store on the shared
        // identity kernel heap (resident at the same VA in every address
        // space) instead of the per-AS COW fork arena, so the non-preemptable
        // read in a child cannot take a not-present fault on an arena page the
        // child's clone did not capture.
        fork_arena::kernel_heap_scope kh;
#endif
        ml = new modules_list();
        ml->objects.push_back(_core.get());
    }
    for (auto name : supplied_modules) {
        _files[name] = _core;
    }
    _modules_rcu.assign(ml);

    initialize_libvdso();
}

program::~program()
{
    // The core object first: its destructor takes its entry out of the dtv
    // list, which must still exist.  (A namespace's vdso object is the base
    // program's.)  Then the lists, which the rcu_ptr members do not free.
    _core.reset();
    _libvdso.reset();
    osv::rcu_dispose(_modules_rcu.read_by_owner());
    osv::rcu_dispose(_module_index_list_rcu.read_by_owner());
}

bool program::idle()
{
    // remove_object() and get_library() run under _mutex.  A program whose
    // _mutex another thread holds is busy, not idle, and the caller tries
    // again later.  Waiting for it instead could deadlock: remove_object()
    // runs fini functions under _mutex, and they may start or destroy an
    // application in a new namespace, which waits for our caller's lock.
    // (The thread that holds _mutex gets it here too, but then the object
    // it is unloading is still in the list checked below.)
    if (!_mutex.try_lock()) {
        return false;
    }
    SCOPE_ADOPT_LOCK(_mutex);
    // dlopen() of a library the kernel supplies (libc.so.6, for one) returns
    // the core object itself, so a handle can hold it after every loaded
    // object is gone.
    if (_core.use_count() > 1) {
        return false;
    }
    // An object waiting in _modules_to_delete still has its entry in this
    // list, until its destructor's free_dtv().
    SCOPE_LOCK(_module_index_list_mutex);
    auto list = _module_index_list_rcu.read_by_owner();
    for (auto obj : *list) {
        if (obj && obj != _core.get()) {
            return false;
        }
    }
    return true;
}

void program::initialize_libvdso()
{
    if (!s_program) {
        _libvdso = std::make_shared<memory_image>(*this, &libvdso_start);
        _libvdso->set_base(&libvdso_start);
        _libvdso->load_segments();
        _libvdso->process_headers();
        _libvdso->relocate();
        _libvdso->fix_permissions();
    } else {
        _libvdso = s_program->_libvdso;
    }
}

void program::set_search_path(std::initializer_list<std::string> path)
{
    _search_path = path;
}

static std::string getcwd()
{
    auto r = ::getcwd(NULL, 0);
    std::string rs = r;
    free(r);
    return rs;
}

static std::string canonicalize(std::string p)
{
    auto r = realpath(p.c_str(), NULL);
    if (r) {
        std::string rs = r;
        free(r);
        return rs;
    } else {
        return p;
    }
}

// This is the part of program::get_library() which loads an object and all
// its dependencies, but doesn't yet run the objects' init functions. We can
// only do this after loading all the dependent objects, as we need to run the
// init functions of the deepest needed object first, yet it may use symbols
// from the shalower objects (as those are first in the search path).
// So while loading the objects, we just collect a list of them, and
// get_library() will run the init functions later.
std::shared_ptr<elf::object>
program::load_object(std::string name, std::vector<std::string> extra_path,
        std::vector<std::shared_ptr<object>> &loaded_objects, bool dlopen,
        bool kernel_module)
{
    fileref f;
#if CONF_fork
    if (auto obj = find_loaded(name)) {
        return obj;
    }
#else
    if (_files.count(name)) {
        auto obj = _files[name].lock();
        if (obj) {
            return obj;
        }
    }
#endif
    if (name.find('/') == name.npos) {
        std::vector<std::string> search_path;
        search_path.insert(search_path.end(), extra_path.begin(), extra_path.end());
        search_path.insert(search_path.end(), _search_path.begin(), _search_path.end());
        for (auto dir : search_path) {
            auto dname = canonicalize(dir + "/" + name);
            f = fileref_from_fname(dname);
            if (f) {
                name = dname;
                break;
            }
        }
    } else {
        if (name[0] != '/') {
            name = getcwd() + "/" + name;
        }
        name = canonicalize(name);
        f = fileref_from_fname(name);
    }

#if CONF_fork
    if (auto obj = find_loaded(name)) {
        return obj;
    }
#else
    if (_files.count(name)) {
        auto obj = _files[name].lock();
        if (obj) {
            return obj;
        }
    }
#endif
    if (f) {
        trace_elf_load(name.c_str());
        auto ef = std::shared_ptr<object>(new file(*this, f, name),
                [=](object *obj) { remove_object(obj); });
#if CONF_fork
        auto as = mmu::current_address_space();
        if (as != mmu::kernel_address_space()) {
            ef->_owner_as.store(as, std::memory_order_release);
            // Held before it is mapped: a fork that clones the mapping
            // copies the hold too (inherit_as_objects runs after the clone).
            hold_in_as(as, ef);
        }
        claim_range(ef.get(), _load_hint);
#else
        ef->reserve_address_range(_load_hint);
#endif
        ef->set_visibility(ThreadOnly);
        ef->set_dlopen_ed(dlopen);
        // The filesystem drivers, and what they need, are kernel modules.
        ef->set_kernel_module(kernel_module || name.compare(0, 12, "/usr/lib/fs/") == 0);
        // We need to push the object at the end of the list (so that the main
        // shared object gets searched before the shared libraries it uses),
        // with one exception: the kernel needs to remain at the end of the
        // list - We want it to behave like a library, not the main program.
        auto old_modules = _modules_rcu.read_by_owner();
        std::unique_ptr<modules_list> new_modules;
        {
#if CONF_fork
            // Identity heap, not the COW arena: forked children walk this
            // vector under rcu_read_lock (preemption off) via
            // object_containing_addr.  Both the copy ctor and insert() grow the
            // backing store, so wrap both.
            fork_arena::kernel_heap_scope kh;
#endif
            new_modules.reset(new modules_list(*old_modules));
            new_modules->objects.insert(
                    std::prev(new_modules->objects.end()), ef.get());
        }
        new_modules->adds++;
        _modules_rcu.assign(new_modules.release());
        osv::rcu_dispose(old_modules);
        ef->load_segments();
        ef->process_headers();
#if CONF_fork
        if (!ef->owner_as())
            add_debugger_obj(ef.get());   // gdb reads AS0
#else
        add_debugger_obj(ef.get());
#endif
        loaded_objects.push_back(ef);
        // Do not try to load any dependant libraries for static executable, they don't apply here.
        if (!ef->is_statically_linked_executable() && !ef->is_linux_dl()) {
            ef->load_needed(loaded_objects);
        }
#if CONF_fork
        if (ef->owner_as()) {
            // Found through its address space (find_loaded), not _files.
            return ef;
        }
#endif
        _files[name] = ef;
        _files[ef->soname()] = ef;
        return ef;
    } else {
        return std::shared_ptr<object>();
    }
}

std::shared_ptr<object>
program::get_library(std::string name, std::vector<std::string> extra_path, bool delay_init, bool dlopen)
{
    SCOPE_LOCK(_mutex);
    //
    // Shared library needs to be initialized before any of its symbols (function or variable)
    // is accessed. The initialization involves invoking so called init functions and is handled by
    // the init_library() method below. The parameter delay_init determines whether init_library is
    // called right away or at some arbitrary time later.
    //
    // Because init_library() needs to access the library object itself and it's dependencies possibly
    // later we push the loaded objects list on a _loaded_objects_stack member variable of the program.
    //
    // Since a library can load another one like java.so does in OSv, we want a stack
    // structure so each init_library call gets it's corresponding list of objects to operate on.
    //
    std::shared_ptr<object> ret;
    {
#if CONF_fork
    // The objects are global: every address space finds them in the module
    // list and _files.  So is everything a load allocates for them (the file
    // object, its headers, caches and vectors, the list nodes), and a fork
    // child or an exec'd program can be loading.  Keep all of it on the
    // identity heap, not in the loading process's arena.  The objects' init
    // functions below are the application's own code, and are not scoped.
    fork_arena::kernel_heap_scope kh;
#endif
    std::vector<std::shared_ptr<object>> loaded_objects;
    ret = load_object(name, extra_path, loaded_objects, dlopen);
    _loaded_objects_stack.push(loaded_objects);

    // Relocate objects *after* loading all objects, otherwise, we cannot resolve circluar relocations.
    for (auto ef : loaded_objects) {
        // Do not relocate static executables as they are linked with its own dynamic linker.
        if (!ef->is_statically_linked_executable() && !ef->is_linux_dl()) {
            ef->relocate();
            ef->fix_permissions();
        }
    }

    if (ret) {
        ret->init_static_tls();
    }
#if CONF_fork
    // The process keeps what it asked for loaded until it exits, like the
    // objects it loaded itself (load_object).
    auto as = mmu::current_address_space();
    if (ret && as != mmu::kernel_address_space()) {
        hold_in_as(as, ret);
    }
#endif
    }

    if (!delay_init) {
        init_library();
    }

    return ret;
}

void program::init_library(int argc, char** argv)
{
    // Get the list of pointers to shared objects from stack before iterating on them
    if(!_loaded_objects_stack.empty()) {
        std::vector<std::shared_ptr<object>> loaded_objects =
                _loaded_objects_stack.top();
        //
        // After loading the object and all its needed objects, run these objects'
        // init functions in reverse order (so those of deepest needed object runs
        // first) and finally make the loaded objects visible in search order.
        auto size = loaded_objects.size();
        for (unsigned i = 0; i < size; i++) {
            loaded_objects[i]->set_visibility(ThreadAndItsChildren);
        }
        for (int i = size - 1; i >= 0; i--) {
            loaded_objects[i]->run_init_funcs(argc, argv);
        }
        for (unsigned i = 0; i < size; i++) {
            loaded_objects[i]->set_visibility(Public);
        }
        _loaded_objects_stack.pop();
    }
}

void program::discard_delayed_init()
{
    SCOPE_LOCK(_mutex);
    while (!_loaded_objects_stack.empty()) {
        _loaded_objects_stack.pop();
    }
}

void program::remove_object(object *ef)
{
    SCOPE_LOCK(_mutex);
    trace_elf_unload(ef->pathname().c_str());
#if CONF_fork
    // An object a fork child loaded goes when that process's address space
    // retires (release_as_objects), on a thread outside it: none of its
    // memory is mapped here.  As after _exit(), its fini functions do not run.
    bool owned = ef->owner_as();
#else
    constexpr bool owned = false;
#endif

    if (!owned) {
    // ensure that any module rcu callbacks are completed before static destructors
    osv::rcu_flush();

    ef->run_fini_funcs();
    }

    // ensure that any module rcu callbacks launched by static destructors
    // are completed before we delete the module
    osv::rcu_flush();

    // Its handlers would outlive its code, and a later object may take its range.
    pthread_private::forget_atfork(ef->base(), ef->end());
    del_debugger_obj(ef);
    // Note that if we race with get_library() of the same library, we may
    // find in _files a new copy of the same library, and mustn't remove it.
    // (An owned object is not in _files, and soname() would read its memory.)
    if (!owned) {
    if (_files[ef->pathname()].expired())
        _files.erase(ef->pathname());
    if (_files[ef->soname()].expired())
        _files.erase(ef->soname());
    }
    auto old_modules = _modules_rcu.read_by_owner();
    std::unique_ptr<modules_list> new_modules;
    {
#if CONF_fork
        // Identity heap, not the COW arena (same reason as add_object): the new
        // modules_list and its copied objects vector are read by forked
        // children under rcu_read_lock with preemption off.
        fork_arena::kernel_heap_scope kh;
#endif
        new_modules.reset(new modules_list(*old_modules));
        new_modules->objects.erase(std::find(
                new_modules->objects.begin(), new_modules->objects.end(), ef));
    }
    new_modules->subs++;
    _modules_rcu.assign(new_modules.release());
    osv::rcu_dispose(old_modules);

    ef->unload_needed();

    // We want to unload and delete ef, but need to delay that until no
    // concurrent dl_iterate_phdr() is still using the modules it got from
    // modules_get().
    module_delete_disable();
    WITH_LOCK(_modules_delete_mutex) {
#if CONF_fork
        fork_arena::kernel_heap_scope kh;   // read by whichever process enables
#endif
        _modules_to_delete.push_back(ef);
    }
    module_delete_enable();
}

std::vector<object*> program::s_objs;
mutex program::s_objs_mutex;

void program::add_debugger_obj(object* obj)
{
    SCOPE_LOCK(s_objs_mutex);
    s_objs.push_back(obj);
}

void program::del_debugger_obj(object* obj)
{
    SCOPE_LOCK(s_objs_mutex);
    auto it = std::find(s_objs.begin(), s_objs.end(), obj);
    if (it != s_objs.end()) {
        s_objs.erase(it);
    }
}

#if CONF_fork
// The page range [first, second) an object's PT_LOAD segments occupy.
static std::pair<char*, char*> load_range(object *ef)
{
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    for (auto &p : *ef->phdrs()) {
        if (p.p_type == PT_LOAD) {
            lo = std::min<uintptr_t>(lo, p.p_vaddr);
            hi = std::max<uintptr_t>(hi, p.p_vaddr + p.p_memsz);
        }
    }
    auto base = reinterpret_cast<uintptr_t>(ef->base());
    return {reinterpret_cast<char*>(align_down(base + lo, mmu::page_size)),
            reinterpret_cast<char*>(align_up(base + hi, mmu::page_size))};
}

std::vector<std::pair<uintptr_t, uintptr_t>> program::s_claims;
mutex program::s_claims_mutex;
unsigned program::s_live_children;
std::vector<std::pair<uintptr_t, uintptr_t>> program::s_claims_held;

// Place @ef in the first free range at or above @hint, both in the current
// address space (whose mappings its reservation avoids) and among the claims
// of every other one.  A reservation that overlaps a claim made in another
// address space is dropped, and the search goes on from that claim's end, so
// the loop ends.  A position dependent object reserves nothing.
void program::claim_range(object *ef, void *hint)
{
    fork_arena::kernel_heap_scope kh;
    SCOPE_LOCK(s_claims_mutex);
    for (;;) {
        // NB: load_object() cannot unwind an object that is not yet in the
        // module list, so running out of addresses is fatal here.
        try {
            ef->reserve_address_range(hint);
        } catch (error&) {
            abort("No free address range to load %s\n", ef->pathname().c_str());
        }
        if (!ef->_reserved_size) {
            return;
        }
        auto start = reinterpret_cast<uintptr_t>(ef->_reserved_start);
        auto end = start + ef->_reserved_size;
        if (start < reinterpret_cast<uintptr_t>(hint)) {
            // A hint at or past the end of the mmap area makes find_hole()
            // start over below it: there is no room above the claims.
            abort("No free address range to load %s\n", ef->pathname().c_str());
        }
        auto taken = std::find_if(s_claims.begin(), s_claims.end(),
                [&](const std::pair<uintptr_t, uintptr_t> &c) {
                    return c.first < end && start < c.second;
                });
        if (taken == s_claims.end()) {
            s_claims.emplace_back(start, end);
            return;
        }
        mmu::munmap(ef->_reserved_start, ef->_reserved_size);
        ef->_reserved_size = 0;   // if the next reservation throws, nothing is reserved
        hint = reinterpret_cast<void*>(taken->second);
    }
}

// Let later loads use @ef's range.  NB: the caller makes sure no address
// space that might find an object there still maps @ef.
void program::release_claim(object *ef)
{
    if (!ef->_reserved_size) {
        return;
    }
    auto start = reinterpret_cast<uintptr_t>(ef->_reserved_start);
    std::pair<uintptr_t, uintptr_t> claim{start, start + ef->_reserved_size};
    SCOPE_LOCK(s_claims_mutex);
    auto it = std::find(s_claims.begin(), s_claims.end(), claim);
    assert(it != s_claims.end());
    s_claims.erase(it);
}

void program::note_fork()
{
    SCOPE_LOCK(s_claims_mutex);
    s_live_children++;
}

std::shared_ptr<object> program::find_loaded(const std::string &name)
{
    if (_files.count(name)) {
        auto obj = _files[name].lock();
        if (obj) {
            return obj;
        }
    }
    if (mmu::current_address_space() == mmu::kernel_address_space()) {
        return nullptr;
    }
    // An object a fork child loaded is not in _files: in this address space
    // it is the one its owner or an ancestor loaded, if any.
    for (auto obj : _modules_rcu.read_by_owner()->objects) {
        if (obj->owner_as() && obj->visible_here() &&
                (obj->pathname() == name || obj->soname() == name)) {
            return obj->shared_from_this();
        }
    }
    return nullptr;
}

namespace {
mutex as_objects_mutex;
std::unordered_map<mmu::address_space*, std::vector<std::shared_ptr<object>>> as_objects;
}

void program::hold_in_as(mmu::address_space *as, std::shared_ptr<object> obj)
{
    fork_arena::kernel_heap_scope kh;
    SCOPE_LOCK(as_objects_mutex);
    auto &v = as_objects[as];
    if (std::find(v.begin(), v.end(), obj) == v.end()) {
        v.push_back(std::move(obj));
    }
}

void program::inherit_as_objects(mmu::address_space *parent, mmu::address_space *child)
{
    fork_arena::kernel_heap_scope kh;
    SCOPE_LOCK(as_objects_mutex);
    auto it = as_objects.find(parent);
    if (it != as_objects.end()) {
        as_objects[child] = it->second;
    }
}

void program::release_as_objects(mmu::address_space *as)
{
    fork_arena::kernel_heap_scope kh;
    WITH_LOCK(s_claims_mutex) {
        // Once no child is left, no address space maps an unloaded AS0 object.
        assert(s_live_children);
        if (--s_live_children == 0) {
            for (auto &c : s_claims_held) {
                auto it = std::find(s_claims.begin(), s_claims.end(), c);
                assert(it != s_claims.end());
                s_claims.erase(it);
            }
            s_claims_held.clear();
        }
    }
    std::vector<std::shared_ptr<object>> v;
    WITH_LOCK(as_objects_mutex) {
        auto it = as_objects.find(as);
        if (it == as_objects.end()) {
            return;
        }
        v = std::move(it->second);
        as_objects.erase(it);
    }
    // A newer address space may get this pointer.  The objects still held
    // (by this process's children) stay visible where they are mapped.
    for (auto &obj : v) {
        mmu::address_space *o = as;
        obj->_owner_as.compare_exchange_strong(o, gone_owner);
    }
    v.clear();   // the last reference unloads (remove_object)
}
#endif

symbol_module program::lookup(const char* name, object* seeker)
{
    trace_elf_lookup(name);
    symbol_module ret(nullptr,nullptr);
    with_modules([&](const elf::program::modules_list &ml)
    {
        for (auto module : ml.objects) {
            if (auto sym = module->lookup_symbol(name, seeker == module)) {
                ret = symbol_module(sym, module);
                return;
            }
        }
    });
    return ret;
}

symbol_module program::lookup_next(const char* name, const void* retaddr)
{
    trace_elf_lookup_next(name);
    symbol_module ret(nullptr,nullptr);
    if (retaddr == nullptr) {
        return ret;
    }
    with_modules([&](const elf::program::modules_list &ml)
    {
        auto start = ml.objects.end();
        for (auto it = ml.objects.begin(), end = ml.objects.end(); it != end; ++it) {
            auto module = *it;
            if (module->contains_addr(retaddr)) {
                start = it;
                break;
            }
        }
        if (start == ml.objects.end()) {
            return;
        }
        start = ++start;
        for (auto it = start, end = ml.objects.end(); it != end; ++it) {
            auto module = *it;
            if (auto sym = module->lookup_symbol(name, false)) {
                ret = symbol_module(sym, module);
                break;
            }
        }
    });
    return ret;
}

void* program::do_lookup_function(const char* name)
{
    auto sym = lookup(name, nullptr);
    if (!sym.symbol) {
        throw std::runtime_error("symbol not found " + demangle(name));
    }
    if ((sym.symbol->st_info & 15) != STT_FUNC) {
        throw std::runtime_error("symbol is not a function " + demangle(name));
    }
    return sym.relocated_addr();
}

dladdr_info program::lookup_addr(const void* addr)
{
    trace_elf_lookup_addr(addr);
    dladdr_info ret;
    with_modules([&](const elf::program::modules_list &ml)
    {
        for (auto module : ml.objects) {
#if CONF_fork
            if (!module->contains_addr(addr) || !module->visible_here()) {
                continue;
            }
#endif
            ret = module->lookup_addr(addr);
            if (ret.fname) {
                return;
            }
        }
        ret = {};
    });
    return ret;
}

object *program::object_containing_addr(const void *addr)
{
    object *ret = nullptr;
    module_delete_disable();
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(osv::rcu_read_lock) {
         const auto &modules = _modules_rcu.read()->objects;
         for (object *module : modules) {
#if CONF_fork
             // No vma lock here (preemption is off), so the owner check
             // alone: a nested descendant (a fork child's child) sees only
             // AS0's objects and its own here, not one its parent loaded.
             if (!module->visible_here_nolock()) {
                 continue;
             }
#endif
             if (module->contains_addr(addr)) {
                 ret = module;
                 break;
             }
         }
    }
    module_delete_enable();
    return ret;
}

program* get_program()
{
    auto app = sched::thread::current_app();

    if (app && app->program()) {
        return app->program();
    }

    return s_program;
}

const Elf64_Sym *init_dyn_tabs::lookup(u32 sym)
{
    const char *name = strtab + symtab[sym].st_name;
    return elf::lookup_symbol(name, symtab, strtab, dt_hash,
                              dt_gnu_hash, nullptr/*version_symtab*/);
};

init_table get_init(Elf64_Ehdr* header)
{
    void* pbase = static_cast<void*>(header);
    void* base = pbase;
    auto phdr = static_cast<Elf64_Phdr*>(pbase + header->e_phoff);
    auto n = header->e_phnum;
    bool base_adjusted = false;
    init_table ret = { 0 };
    for (auto i = 0; i < n; ++i, ++phdr) {
        if (!base_adjusted && phdr->p_type == PT_LOAD) {
            base_adjusted = true;
            base -= phdr->p_vaddr;
        }
        if (phdr->p_type == PT_DYNAMIC) {
            auto dyn = reinterpret_cast<Elf64_Dyn*>(phdr->p_vaddr);
            unsigned ndyn = phdr->p_memsz / sizeof(*dyn);
            ret.dyn_tabs = {
                .symtab = nullptr, .dt_hash = nullptr, .dt_gnu_hash = nullptr, .strtab = nullptr,
            };
            const Elf64_Rela* rela = nullptr;
            const Elf64_Rela* jmp = nullptr;
            unsigned nrela = 0;
            unsigned njmp = 0;

            for (auto d = dyn; d < dyn + ndyn; ++d) {
                switch (d->d_tag) {
                case DT_INIT_ARRAY:
                    ret.start = reinterpret_cast<void (**)()>(d->d_un.d_ptr);
                    break;
                case DT_INIT_ARRAYSZ:
                    ret.count = d->d_un.d_val / sizeof(ret.start);
                    break;
                case DT_RELA:
                    rela = reinterpret_cast<const Elf64_Rela*>(d->d_un.d_ptr);
                    break;
                case DT_RELASZ:
                    nrela = d->d_un.d_val / sizeof(*rela);
                    break;
                case DT_SYMTAB:
                    ret.dyn_tabs.symtab = reinterpret_cast<Elf64_Sym*>(d->d_un.d_ptr);
                    break;
                case DT_HASH:
                    ret.dyn_tabs.dt_hash = reinterpret_cast<const Elf64_Word*>(d->d_un.d_ptr);
                    break;
                case DT_GNU_HASH:
                    ret.dyn_tabs.dt_gnu_hash = reinterpret_cast<const Elf64_Word*>(d->d_un.d_ptr);
                    break;
                case DT_STRTAB:
                    ret.dyn_tabs.strtab = reinterpret_cast<const char*>(d->d_un.d_ptr);
                    break;
                case DT_JMPREL:
                    jmp = reinterpret_cast<const Elf64_Rela*>(d->d_un.d_ptr);
                    break;
                case DT_PLTRELSZ:
                    njmp = d->d_un.d_val / sizeof(*jmp);
                    break;
                }
            }
            auto relocate_table = [=](struct init_table *t,
                                      const Elf64_Rela *rtab, unsigned n) {
                if (!rtab) {
                    return;
                }
                for (auto r = rtab; r < rtab + n; ++r) {
                    auto info = r->r_info;
                    u32 sym = info >> 32;
                    u32 type = info & 0xffffffff;
                    void *addr = base + r->r_offset;
                    auto addend = r->r_addend;

                    if (!arch_init_reloc_dyn(t, type, sym,
                                             addr, base, addend)) {
                        debug_early_u64("Unsupported relocation type=", type);
                        abort();
                    }
                }
            };
            relocate_table(&ret, rela, nrela);
            relocate_table(&ret, jmp, njmp);
        } else if (phdr->p_type == PT_TLS) {
            ret.tls.start = reinterpret_cast<void*>(phdr->p_vaddr);
            ret.tls.filesize = phdr->p_filesz;
            ret.tls.size = align_up(phdr->p_memsz, (u64)64);
        }
    }
    return ret;
}

ulong program::register_dtv(object* obj)
{
    SCOPE_LOCK(_module_index_list_mutex);
    auto list = _module_index_list_rcu.read_by_owner();
    if (!list) {
#if CONF_fork
        // Identity heap, not the COW arena: this DTV index vector is read by
        // forked children under rcu_read_lock (preemption off) in tls_object()
        // on the first dynamic-TLS access of a module.  Keep its backing store
        // resident at the same VA in every address space.
        fork_arena::kernel_heap_scope kh;
#endif
        _module_index_list_rcu.assign(new std::vector<object*>({obj}));
        return 0;
    }
    auto i = find(*list, nullptr);
    if (i != list->end()) {
        *i = obj;
        return i - list->begin();
    } else {
        std::vector<object*> *newlist;
        {
#if CONF_fork
            fork_arena::kernel_heap_scope kh;
#endif
            newlist = new std::vector<object*>(*list);
            newlist->push_back(obj);
        }
        _module_index_list_rcu.assign(newlist);
        osv::rcu_dispose(list);
        return newlist->size() - 1;
    }
}

void program::free_dtv(object* obj)
{
    SCOPE_LOCK(_module_index_list_mutex);
    auto list = _module_index_list_rcu.read_by_owner();
    auto i = find(*list, obj);
    assert(i != list->end());
    *i = nullptr;
}

// Used in implementation of program::with_modules. We cannot keep the RCU
// read lock (which disables preemption) while a user function is running,
// so we use this function to make a copy the current list of modules.
program::modules_list program::modules_get() const
{
#if CONF_fork
    // The returned list's `objects` vector is grown here (reserve) and written
    // (assign) while holding osv::rcu_read_lock -- i.e. with preemption OFF.
    // On an application thread (e.g. a dladdr()/dl_iterate_phdr() caller) an
    // unscoped std::vector allocation routes to the COW fork arena (app slot
    // 97).  A concurrent fork() can then COW-write-protect that arena page, so
    // the non-preemptable assign() takes an illegal COW write-fault -> abort
    // (tst-fork-concfork-objlist: "assert(preemptable())" / a wild write at the
    // win_slot).  Force the identity kernel heap for this vector, exactly as
    // add_object()/remove_object() already do for the published modules_list,
    // so it is never a COW page and the non-preemptable write is always safe.
    fork_arena::kernel_heap_scope kh;
#endif
    modules_list ret;
#if CONF_lazy_stack_invariant
    assert(sched::preemptable() && arch::irq_enabled());
#endif
#if CONF_lazy_stack
    arch::ensure_next_stack_page();
#endif
    WITH_LOCK(osv::rcu_read_lock) {
        auto modules = _modules_rcu.read();
        auto needed = modules->objects.size();
        while (ret.objects.capacity() < needed) {
            // tmp isn't large enough to copy the list without allocations,
            // which are not allowed in rcu critical section.
            DROP_LOCK(osv::rcu_read_lock) {
                ret.objects.reserve(needed);
            }
            // After re-entering rcu critical section, need to reread
            modules = _modules_rcu.read();
            needed = modules->objects.size();
        }
        ret.objects.assign(modules->objects.begin(), modules->objects.end());
        ret.adds = modules->adds;
        ret.subs = modules->subs;
    }
    return ret;
}

// Prevent actual freeing of modules by remove_object() until the
// matching modules_delete_enable(). We need this so the user can iterate on
// the output of dl_iterate_phdr() without fearing that concurrently some
// of the modules are freed (they can be removed from the search path,
// but not actually freed).
void program::module_delete_disable()
{
    WITH_LOCK(_modules_delete_mutex) {
        _module_delete_disable++;
    }
}

void program::module_delete_enable()
{
#if CONF_fork
    fork_arena::kernel_heap_scope kh;   // to_delete copies a global vector
#endif
    std::vector<object*> to_delete;
    WITH_LOCK(_modules_delete_mutex) {
        assert(_module_delete_disable >= 0);
        if (--_module_delete_disable || _modules_to_delete.empty()) {
            return;
        }
        to_delete = _modules_to_delete;
        _modules_to_delete.clear();
    }

    for (auto ef : to_delete) {
#if CONF_fork
        if (ef->owner_as()) {
            // Its mappings went with its address spaces.  Its destructors
            // never run; forget them, then let a later load use the range.
            auto r = load_range(ef);
            cxa_forget_range(r.first, r.second);
            release_claim(ef);
            delete ef;
            continue;
        }
#endif
        ef->unload_segments();
#if CONF_fork
        // fork() counts a child before it clones.  A fork of AS0 clones under
        // the vma lock the unmap above took, and any other fork is made by a
        // child that is counted, so no child that maps this object is missed.
        bool held = false;
        WITH_LOCK(s_claims_mutex) {
            if (s_live_children && ef->_reserved_size) {
                auto start = reinterpret_cast<uintptr_t>(ef->_reserved_start);
                s_claims_held.emplace_back(start, start + ef->_reserved_size);
                held = true;
            }
        }
        if (!held) {
            release_claim(ef);
        }
#endif
        delete ef;
    }
}

}

using namespace elf;

extern "C" { void* elf_resolve_pltgot(unsigned long index, elf::object* obj); }

void* elf_resolve_pltgot(unsigned long index, elf::object* obj)
{
    // symbol resolution of a variable can happen with a dirty fpu
    sched::fpu_lock fpu;
    WITH_LOCK(fpu) {
        return obj->resolve_pltgot(index);
    }
}

char *object::setup_tls()
{
    elf_debug("Setting up dynamic TLS of %d bytes\n", _tls_init_size + _tls_uninit_size);
    return (char *) sched::thread::current()->setup_tls(
            _module_index, _tls_segment, _tls_init_size, _tls_uninit_size);
}


extern "C" OSV_LD_LINUX_x86_64_API
void* __tls_dynamic_setup(module_and_offset* mao)
{
    // Invocation of dynamic TLS descriptor can happen with a dirty fpu
    sched::fpu_lock fpu;
    WITH_LOCK(fpu) {
        object *obj = get_program()->tls_object(mao->module);
        assert(mao->module == obj->module_index());
        return obj->setup_tls();
    }
}

extern "C" OSV_LD_LINUX_x86_64_API
void* __tls_get_addr(module_and_offset* mao)
{
#ifdef AARCH64_PORT_STUB
    abort();
#endif /* AARCH64_PORT_STUB */

    auto tls = sched::thread::current()->get_tls(mao->module);
    if (tls) {
        return tls + mao->offset;
    } else {
        // This module's TLS block hasn't yet been allocated for this thread:
        object *obj = get_program()->tls_object(mao->module);
        assert(mao->module == obj->module_index());
        return obj->setup_tls() + mao->offset;
    }
}


// We can just call uname, because that will copy the strings to a temporary
// buffer, that won't be alive after this function return. We could of course
// have a static area and copy only once. But since our uname implementation
// also uses a static area for uname, we can just return that.
extern utsname utsname;

extern "C" OSV_LIBC_API
unsigned long getauxval(unsigned long type)
{
    switch (type) {
    // Implemented, and really 0
    case AT_EUID:
    case AT_EGID:
    case AT_UID:
        return 0;

    // Implemented, with real value
    case AT_BASE:
        return program_base;
    case AT_PLATFORM:
        return reinterpret_cast<long>(utsname.machine);
    case AT_PAGESZ:
        return sysconf(_SC_PAGESIZE);
    case AT_CLKTCK:
        return sysconf(_SC_CLK_TCK);
#ifdef __aarch64__
    case AT_HWCAP:
        return processor::hwcap32();
#endif

    // Unimplemented, man page says we should return 0
    case AT_PHDR:
    case AT_PHENT:
    case AT_PHNUM:
    case AT_DCACHEBSIZE:
    case AT_ENTRY:
    case AT_EXECFD:
    case AT_EXECFN:
#ifdef __x86_64__
    case AT_HWCAP:
#endif
    case AT_ICACHEBSIZE:
    case AT_RANDOM:
    case AT_SECURE:
    case AT_UCACHEBSIZE:
        WARN_STUBBED();
        return 0;
    default:
        return 0;
    }
}
