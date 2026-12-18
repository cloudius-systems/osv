/*
 * Copyright (C) 2014 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include <osv/app.hh>
#include <osv/stubbing.hh>
#include <string>
#include <osv/run.hh>
#include <osv/power.hh>
#include <osv/trace.hh>
#include <osv/export.h>
#include <functional>
#include <thread>
#include <libgen.h>
#include <errno.h>
#include <algorithm>
#include <bitset>
#include <boost/range/algorithm/transform.hpp>
#include <osv/wait_record.hh>
#include "libc/pthread.hh"
#include <osv/kernel_config_core_namespaces.h>
#include <osv/kernel_config_fork.h>
#if CONF_fork
#include <osv/fork_arena.hh>
#endif

using namespace boost::range;

extern int optind;

// Java uses this global variable (supplied by Glibc) to figure out
// aproximatively where the initial thread's stack end.
OSV_LD_LINUX_x86_64_API
void *__libc_stack_end;

extern "C" OSV_LIBC_API
void __libc_start_main(int (*main)(int, char**), int, char**,
    void(*)(), void(*)(), void(*)(), void*)
{
    auto app = osv::application::get_current();
    assert(app->_entry_point);
    app->_main = main;
    app->run_main();
    app.reset();
    pthread_exit(nullptr);
}

namespace osv {

__thread application* override_current_app;

void app_registry::join() {
    while (true) {
        shared_app_t p;
        WITH_LOCK(lock) {
            if (apps.empty()) {
                return;
            }
            p = apps.front();
        }
        try {
            p->join();
        } catch (const multiple_join_error& e) {
            // At the clean up stage even if join was called before
            // it will be ignore allowing to complete the join
        }
    }
}

bool app_registry::remove(application* app) {
    bool found = false;
    WITH_LOCK(lock) {
        apps.remove_if([app, &found](shared_app_t a){
            if (a.get() == app) {
                found = true;
                return true;
            }
            return false;
        });
    }
    return found;
}

void app_registry::push(shared_app_t app) {
    WITH_LOCK(lock) {
        apps.push_back(app);
    }
}

application_runtime::~application_runtime()
{
    if (app._joiner) {
        app._joiner->wake_with([&] { app._terminated.store(true); });
    }
}

app_registry application::apps;

shared_app_t application::get_current()
{
    auto runtime = sched::thread::current()->app_runtime();
    if (!runtime) {
        return nullptr;
    }
    return runtime->app.get_shared();
}

bool application::unsafe_stop_and_abandon_other_threads()
{
    auto current = sched::thread::current();
    auto current_runtime = current->app_runtime();
    bool success = true;
    // We don't have a list of threads belonging to this app, so need to do
    // it the long slow way, listing all threads...
    sched::with_all_threads([&](sched::thread &t) {
        if (&t != current && t.app_runtime() == current_runtime) {
            if (t.unsafe_stop()) {
                t.set_app_runtime(nullptr);
            } else {
                success = false;
            }
        }
    });
    return success;
}

shared_app_t application::run(const std::vector<std::string>& args)
{
    return run(args[0], args);
}

shared_app_t application::run(const std::string& command,
                      const std::vector<std::string>& args,
                      bool new_program,
                      const std::unordered_map<std::string, std::string> *env,
                      const std::string& main_function_name,
                      std::function<void()> post_main)
{
    auto app = std::make_shared<application>(command, args, new_program, env,
                                             main_function_name, post_main);
    app->start();
    apps.push(app);
    return app;
}

shared_app_t application::run_and_join(const std::string& command,
                      const std::vector<std::string>& args,
                      bool new_program,
                      const std::unordered_map<std::string, std::string> *env,
                      waiter* setup_waiter,
                      const std::string& main_function_name,
                      std::function<void()> post_main)
{
    auto app = std::make_shared<application>(command, args, new_program, env,
                                             main_function_name, post_main);
    app->start_and_join(setup_waiter);
    return app;
}

#if CONF_fork
// Allocate the application_runtime AND its shared_ptr control block on the
// identity kernel heap (make_shared co-allocates both in one block).  Called
// from the application ctor's init list; the kernel_heap_scope forces the
// allocation off the COW fork arena so the runtime is byte-identical in every
// address space (see the note at _runtime's initializer).
static std::shared_ptr<application_runtime>
make_identity_heap_runtime(application& app)
{
    fork_arena::kernel_heap_scope kh;
    return std::make_shared<application_runtime>(app);
}
#endif

application::application(const std::string& command,
                     const std::vector<std::string>& args,
                     bool new_program,
                     const std::unordered_map<std::string, std::string> *env,
                     const std::string& main_function_name,
                     std::function<void()> post_main)
    : _args(args)
    , _command(command)
    , _termination_requested(false)
#if CONF_fork
    // The application_runtime (and the shared_ptr control block below) MUST
    // live on the identity kernel heap, not the COW fork arena.  Every forked
    // backend thread's _app_runtime points at this object, and
    // application::get_current() (run in the fork()'ing thread's ctor for each
    // new backend) dereferences runtime->app.  If the runtime lands in the
    // arena (VA 0x3000..) it is COW-cloned per address space; across fork/reap
    // cycles the forking thread reads a DIVERGENT arena copy whose `app`
    // reference has been clobbered to garbage -> get_shared() faults on a wild
    // application*.  Route it to the identity heap so it is byte-identical in
    // every address space.  (Same rule as the DSM registry
    // nodes, mbufs, thread stack, etc.)
    , _runtime(make_identity_heap_runtime(*this))
#else
    , _runtime(new application_runtime(*this))
#endif
    , _joiner(nullptr)
    , _terminated(false)
    , _post_main(post_main)
{
    try {
        load(new_program, env, main_function_name);
    } catch (...) {
#if CONF_core_namespaces
        // The destructor does not run when the constructor throws, so give
        // the namespace back here.
        release_namespace();
#endif
        throw;
    }
}

void application::load(bool new_program,
                       const std::unordered_map<std::string, std::string> *env,
                       const std::string& main_function_name)
{
    try {
        elf::program *current_program;

        if (new_program) {
#if CONF_core_namespaces
            this->new_program();
            clone_osv_environ();
            current_program = _program.get();
#else
            throw launch_error("Creating new program in a new namespace not supported: " + _command);
#endif
        } else {
            // Do it in a separate branch because elf::get_program() would not
            // have found us yet in the previous branch.
            current_program = elf::get_program();
        }

        merge_in_environ(new_program, env);
        prepare_argv(current_program);
        //
        // Some applications (specifically Golang ones) during initialization of it's ELF object
        // invoke init functions that access variables from TLS (Thread Local Storage) memory
        // area by offset determined during compilation. This type of TLS access is called
        // "initial exec" (or static) and is best explained by the Ulrich Drepper's paper -
        // https://www.uclibc.org/docs/tls.pdf.
        //
        // In essence library code accesses thread-local variables located in application static
        // TLS memory area that belongs to the current thread. The static TLS memory area is
        // setup by thread::setup_tcb() during thread construction phase based on TLS templates
        // of the corresponding application ELF object. The TLS templates are captured by
        // object::init_static_tls() (called by program::get_library()) but only used when
        // creating new threads to run the application code. So the TLS memory area of the current
        // thread is not affected.
        //
        // Hopefully it is clear by now that the TLS memory area of the thread invoking this constructor,
        // which typically is a parent to new application thread yet to be started, is not setup
        // and therefore should not be accessed by init functions during ELF object initialization.
        // In order to overcome this constraint, which by the way is well explained by the
        // issue #810 and very hard to fix correctly, we need to delay initialization of the application
        // ELF object and pass delay_init set to true (3rd argument) to the get_library method below.
        // The ELF object will be initialized by explicitly calling program::init_library() from
        // application::main() invoked by new thread later.
        _lib = current_program->get_library(_command, {}, true);
    } catch (const launch_error &e) {
        throw;
    } catch (const std::exception &e) {
        throw launch_error(e.what());
    }

    if (!_lib) {
        throw launch_error("Failed to load object: " + _command);
    }

    if (_lib->is_statically_linked_executable() || _lib->is_linux_dl()) {
        //Augment auxiliary vector with extra entries like AT_PHDR, AT_ENTRY, etc
        //that are necessary by a static executable to bootstrap itself
        augment_auxv();
    } else {
        _main = _lib->lookup<int (int, char**)>(main_function_name.c_str());

        if (!_main) {
            _entry_point = reinterpret_cast<void(*)()>(_lib->entry_point());
        }
        if (!_entry_point && !_main) {
            throw launch_error("Failed looking up main");
        }
    }
}

void application::start()
{
    // FIXME: we cannot create the thread inside the constructor because
    // the thread would attempt to call shared_from_this() before object
    // is constructed which is illegal.
    override_current_app = this;
    auto err = pthread_create(&_thread, NULL, [](void *app) -> void* {
        ((application*)app)->main();
        return nullptr;
    }, this);
    override_current_app = nullptr;
    if (err) {
        throw launch_error("Failed to create the main thread, err=" + std::to_string(err));
    }
}

TRACEPOINT(trace_app_destroy, "app=%p", application*);

application::~application()
{
    assert(_runtime.use_count() == 1 || !_runtime);
    trace_app_destroy(this);
#if CONF_core_namespaces
    release_namespace();
#endif
}

TRACEPOINT(trace_app_join, "app=%p", application*);
TRACEPOINT(trace_app_join_ret, "return_code=%d", int);

int application::join()
{
    if (!apps.remove(this)) {
        throw multiple_join_error();
    }
    trace_app_join(this);
    auto err = pthread_join(_thread, NULL);
    assert(!err);

    _joiner = sched::thread::current();
    _runtime.reset();
    sched::thread::wait_until([&] { return _terminated.load(); });

    _termination_request_callbacks.clear();
    _lib.reset();

    trace_app_join_ret(_return_code);
    return _return_code;
}

void application::start_and_join(waiter* setup_waiter)
{
    // We start the new application code in the current thread. We temporarily
    // change the app_runtime pointer of this thread, while keeping the old
    // pointer saved and restoring it when the new application ends (keeping
    // the shared pointer also keeps the calling application alive).
    auto original_app = sched::thread::current()->app_runtime();
    sched::thread::current()->set_app_runtime(runtime());
    auto original_name = sched::thread::current()->name();
    if (setup_waiter) {
        setup_waiter->wake();
    }
    _thread = pthread_self(); // may be null if the caller is not a pthread.
    main();
    // FIXME: run_tsd_dtors() is a hack - If the new program registered a
    // destructor via pthread_key_create() and this thread keeps living with
    // data for this key, the destructor function, part of the new program,
    // may be called after the program is unloaded - and crash. Let's run
    // the destructors now. This is wrong if the calling program has its own
    // thread-local data. It is fine if the thread was created specially for
    // running start_and_join (or run_and_join() or osv::run()).
    pthread_private::run_tsd_dtors();
    sched::thread::current()->set_name(original_name);
    sched::thread::current()->set_app_runtime(original_app);
    original_app.reset();
    _joiner = sched::thread::current();
    _runtime.reset();
    sched::thread::wait_until([&] { return _terminated.load(); });
    _termination_request_callbacks.clear();
    _lib.reset();
}

TRACEPOINT(trace_app_main, "app=%p, cmd=%s", application*, const char*);
TRACEPOINT(trace_app_main_ret, "return_code=%d", int);

void application::main()
{
    __libc_stack_end = __builtin_frame_address(0);
    //
    // Explicitly initialize the application ELF object which would have been
    // loaded earlier most likely by parent thread in application constructor.
    // Effectively the ELF initialization has been delayed until this moment
    // for reasons explained in application::application().
    elf::get_program()->init_library(_args.size(), _argv.get());
    sched::thread::current()->set_name(_command);

    if (_lib->is_statically_linked_executable() || _lib->is_linux_dl()) {
        run_entry_point(_lib->entry_point(), _args.size(), _argv.get(), _argv_size);
    } else {
        if (_main) {
            run_main();
        } else {
            // The application is expected not to initialize the environment in
            // which it runs on its owns but to call __libc_start_main(). If that's
            // not the case bad things may happen: constructors of global objects
            // may be called twice, TLS may be overriden and the program may not
            // received correct arguments, environment variables and auxiliary
            // vector.
            _entry_point();
        }
    }
    // _entry_point() doesn't return
}

static u64 random_bytes[2];

static constexpr int max_auxv_parameters_count = 8;
void application::prepare_argv(elf::program *program)
{
    // Prepare program_* variable used by the libc
    char *c_path = (char *)(_command.c_str());
    program_invocation_name = c_path;
    program_invocation_short_name = basename(c_path);

    // Allocate a continuous buffer for arguments: _argv_buf
    // First count the trailing zeroes
    auto sz = _args.size();
    // Then add the sum of each argument size to sz
    for (auto &str: _args) {
        sz += str.size();
    }
    _argv_buf.reset(new char[sz]);

    // In Linux, the pointer arrays argv[] and envp[] are continguous.
    // Unfortunately, some programs rely on this fact (e.g., libgo's
    // runtime_goenvs_unix()) so it is useful that we do this too.

    // First count the number of environment variables
    int envcount = 0;
    while (environ[envcount]) {
        envcount++;
    }

    // Initialize random bytes array so it can be passed as AT_RANDOM auxv vector
    //TODO: Ideally we would love to use something better than the pseudo-random scheme below
    //based on the time since epoch and rand_r(). But the getrandom() at this points does
    //no always work and is also very slow. Once we figure out how to fix or improve it
    //we may refine it with a better solution. For now it will do.
    auto d = osv::clock::wall::now().time_since_epoch();
    unsigned seed = std::chrono::duration_cast<std::chrono::nanoseconds>(d).count() % 1000000000;
    for (unsigned idx = 0; idx < sizeof(random_bytes)/(sizeof(int)); idx++) {
        reinterpret_cast<int*>(random_bytes)[idx] = rand_r(&seed);
    }

    // Allocate the continuous buffer for argv[] and envp[]
    _argv_size = _args.size() + 1 + envcount + 1 + sizeof(Elf64_auxv_t) * (max_auxv_parameters_count + 1);
    _argv.reset(new char*[_argv_size]);

    // Fill the argv part of these buffers
    char *ab = _argv_buf.get();
    char **contig_argv = _argv.get();
    for (size_t i = 0; i < _args.size(); i++) {
	auto &str = _args[i];
        memcpy(ab, str.c_str(), str.size());
        ab[str.size()] = '\0';
        contig_argv[i] = ab;
        ab += str.size() + 1;
    }
    contig_argv[_args.size()] = nullptr;

    // Do the same for environ
    for (int i = 0; i < envcount; i++) {
        contig_argv[_args.size() + 1 + i] = environ[i];
    }
    contig_argv[_args.size() + 1 + envcount] = nullptr;

    _auxv = reinterpret_cast<Elf64_auxv_t *>(&contig_argv[_args.size() + 1 + envcount + 1]);
    _auxv_idx = 0;

    // Pass the VDSO library to the application.
    _auxv[_auxv_idx].a_type = AT_SYSINFO_EHDR;
    _auxv[_auxv_idx++].a_un.a_val = reinterpret_cast<uint64_t>(program->get_libvdso_base());

    _auxv[_auxv_idx].a_type = AT_PAGESZ;
    _auxv[_auxv_idx++].a_un.a_val = sysconf(_SC_PAGESIZE);

    _auxv[_auxv_idx].a_type = AT_MINSIGSTKSZ;
    _auxv[_auxv_idx++].a_un.a_val = sysconf(_SC_MINSIGSTKSZ);

    _auxv[_auxv_idx].a_type = AT_RANDOM;
    _auxv[_auxv_idx++].a_un.a_val = reinterpret_cast<uint64_t>(random_bytes);

    _auxv[_auxv_idx].a_type = AT_NULL;
    _auxv[_auxv_idx].a_un.a_val = 0;
}

// Augments auxiliary vector with extra entries like AT_PHDR, AT_ENTRY, etc
// that are necessary by a static executable to bootstrap itself.
// Please note these entries are _lib/ELF specific unlike the entries
// set by prepare_argv()
void application::augment_auxv()
{
    //Let us verify there is space for 4 extra entries needed
    assert(_auxv_idx + 4 == max_auxv_parameters_count);

    _auxv[_auxv_idx].a_type = AT_PHDR;
    _auxv[_auxv_idx++].a_un.a_val = reinterpret_cast<uint64_t>(_lib->headers_start());

    _auxv[_auxv_idx].a_type = AT_PHENT;
    _auxv[_auxv_idx++].a_un.a_val = _lib->headers_size();

    _auxv[_auxv_idx].a_type = AT_PHNUM;
    _auxv[_auxv_idx++].a_un.a_val = _lib->headers_count();

    _auxv[_auxv_idx].a_type = AT_ENTRY;
    _auxv[_auxv_idx++].a_un.a_val = reinterpret_cast<uint64_t>(_lib->entry_point());

    _auxv[_auxv_idx].a_type = AT_NULL;
    _auxv[_auxv_idx].a_un.a_val = 0;
}

void application::run_main()
{
    trace_app_main(this, _command.c_str());

    // make sure to have a fresh optind across calls
    // FIXME: fails if run() is executed in parallel
    int old_optind = optind;
    optind = 0;
    _return_code = _main(_args.size(), _argv.get());
    optind = old_optind;

    if(_post_main) {
        _post_main();
    }

    trace_app_main_ret(_return_code);
}

TRACEPOINT(trace_app_termination_callback_added, "app=%p", application*);
TRACEPOINT(trace_app_termination_callback_fired, "app=%p", application*);

void application::on_termination_request(std::function<void()> callback)
{
    auto app = get_current();
    std::unique_lock<mutex> lock(app->_termination_mutex);
    if (app->_termination_requested) {
        lock.unlock();
        callback();
        return;
    }

    app->_termination_request_callbacks.push_front(std::move(callback));
}

TRACEPOINT(trace_app_request_termination, "app=%p, requested=%d", application*, bool);
TRACEPOINT(trace_app_request_termination_ret, "");

void application::request_termination()
{
    WITH_LOCK(_termination_mutex) {
        trace_app_request_termination(this, _termination_requested);
        if (_termination_requested) {
            trace_app_request_termination_ret();
            return;
        }
        _termination_requested = true;
    }

    if (get_current().get() == this) {
        for (auto &callback : _termination_request_callbacks) {
            callback();
        }
    } else {
        override_current_app = this;
        std::thread terminator([&] {
            for (auto &callback : _termination_request_callbacks) {
                callback();
            }
        });
        override_current_app = nullptr;
        terminator.join();
    }

    trace_app_request_termination_ret();
}

int application::get_return_code()
{
    return _return_code;
}

std::string application::get_command()
{
    return _command;
}

pid_t application::get_main_thread_id() {
    return pthread_gettid_np(_thread);
}

#if CONF_core_namespaces
// The program of namespace i places its objects from its base,
// program_base + (i + 1) * 8 GB.  The bases stay below 0x200000000000, where
// unhinted mmap() places mappings, which leaves room for 2047 namespaces.
// Namespace 0 is never used, so 2046 programs can be loaded at once.  A
// namespace is free again once its program is destroyed, which happens when
// its application is gone and every object loaded in it has been unloaded.
// Until then the program is kept on the retired list.
constexpr uintptr_t namespace_size = uintptr_t(1) << 33;
constexpr int max_namespaces =
    (0x200000000000ul - elf::program_base) / namespace_size - 1;
static mutex namespaces_lock;
static std::bitset<max_namespaces> namespaces(1);
static std::vector<std::pair<int, std::unique_ptr<elf::program>>> retired_programs;

// Destroy the retired programs that are idle and free their namespaces.
// Called with namespaces_lock held.
static void reclaim_programs()
{
    for (auto it = retired_programs.begin(); it != retired_programs.end();) {
        if (it->second->idle()) {
            it->second.reset();
            namespaces.reset(it->first);
            it = retired_programs.erase(it);
        } else {
            ++it;
        }
    }
}

// Drop what holds the objects loaded in this application's namespace, then
// retire its program.  Does nothing if the application has no namespace.
void application::release_namespace()
{
    if (!_program) {
        return;
    }
    _termination_request_callbacks.clear();
    _program->discard_delayed_init();
    _lib.reset();
    _libenviron.reset();
    SCOPE_LOCK(namespaces_lock);
    retired_programs.emplace_back(_namespace, std::move(_program));
    reclaim_programs();
}

void application::new_program()
{
    SCOPE_LOCK(namespaces_lock);
    reclaim_programs();
    for (int i = 0; i < max_namespaces; ++i) {
        if (!namespaces.test(i)) {
            // Each program's objects are placed at the first free addresses
            // above its base, so namespace_size (8 GB) apart gives each
            // program room to load 8 GB of objects before they mix with the
            // next program's (which is harmless, as no two objects overlap).
            void *addr = reinterpret_cast<void *>(elf::program_base +
                                                  (i + 1) * namespace_size);
            _program.reset(new elf::program(addr));
            namespaces.set(i);
            _namespace = i;
            return;
        }
    }
    throw launch_error("out of namespaces: " +
                       std::to_string(max_namespaces - 1) +
                       " programs are still loaded");
}
#endif

elf::program *application::program() {
    return _program.get();
}


void application::clone_osv_environ()
{
    _libenviron = _program->get_library("libenviron.so");
    if (!_libenviron) {
        abort("could not load libenviron.so\n");
        return;
    }

    if (!environ) {
        return;
    }

    auto putenv = _libenviron->lookup<int (const char *)>("putenv");

    for (int i=0; environ[i] ; i++) {
        // putenv simply assign the char * we have to duplicate it.
        // FIXME: this will leak memory when the application is destroyed.
        putenv(strdup(environ[i]));
    }
}

void application::set_environ(const std::string &key, const std::string &value,
                              bool new_program)
{
    // create a pointer to OSv's libc setenv()
    auto my_setenv = setenv;

#if CONF_core_namespaces
    if (new_program) {
        // If we are starting a new program use the libenviron.so's setenv()
        my_setenv =
            _libenviron->lookup<int (const char *, const char *, int)>("setenv");
    }
#endif

    // We do not need to strdup() since the libc will malloc() for us
    // Note that we merge in the existing environment variables by
    // using setenv() merge parameter.
    // FIXME: This will leak at application exit.
    my_setenv(key.c_str(), value.c_str(), 1);
}

void application::merge_in_environ(bool new_program,
        const std::unordered_map<std::string, std::string> *env)
{
    if (!env) {
        return;
    }

    for (auto &iter: *env) {
        set_environ(iter.first, iter.second, new_program);
    }
}

void with_all_app_threads(std::function<void(sched::thread &)> f, sched::thread& th1) {
    sched::with_all_threads([&](sched::thread &th2) {
        if (th2.app_runtime() == th1.app_runtime()) {
            f(th2);
        }
    });
}

namespace this_application {

void on_termination_request(std::function<void()> callback)
{
    application::on_termination_request(callback);
}

}

}
