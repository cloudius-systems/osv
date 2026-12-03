/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Programs started one after another, each in a new ELF namespace, must not
// run out of namespaces: a namespace is free again once its program is gone,
// when the program failed to start, when it was loaded but never run, and
// when it ran and was joined.  Each case uses more namespaces than the 2046
// that can be in use at once.  A program must also stay while one of its
// objects is still held, and unloading an object of a program whose
// application is gone must not block other programs from starting.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <osv/app.hh>
#include <osv/elf.hh>
#include <osv/kernel_config_core_namespaces.h>
#include <osv/run.hh>

static constexpr int programs = 2100;
static const std::string payload = "/tests/payload-env.so";
static const std::string held_lib = "/tests/lib-namespace-reuse.so";

// Launch a missing file in a new namespace, which must fail to load.
static bool failed_launches()
{
    std::vector<std::string> args{"/tests/no-such-program.so"};
    for (int i = 0; i < programs; i++) {
        std::string error;
        try {
            osv::run(args[0], args, nullptr, true);
        } catch (const osv::launch_error &e) {
            error = e.what();
        }
        if (error.find("Failed to load object") == std::string::npos) {
            printf("FAIL: launch %d of a missing file: %s\n", i,
                   error.empty() ? "no error" : error.c_str());
            return false;
        }
    }
    return true;
}

// Load a program in a new namespace, without starting it.
static std::shared_ptr<osv::application> unstarted_application()
{
    std::vector<std::string> args{payload};
    return std::make_shared<osv::application>(payload, args, true);
}

// Load programs in new namespaces and destroy their applications without
// starting them, so their main() and their objects' init functions never
// run.
static bool unstarted_programs()
{
    for (int i = 0; i < programs; i++) {
        unstarted_application();
    }
    return true;
}

// Run a program in a new namespace, joined and released before the next.
static bool joined_programs()
{
    std::vector<std::string> args{payload};
    for (int i = 0; i < programs; i++) {
        int ret = -1;
        osv::run(args[0], args, &ret, true);
        if (ret != 0) {
            printf("FAIL: program %d returned %d\n", i, ret);
            return false;
        }
    }
    return true;
}

// A program must not be destroyed while one of its objects is held: a
// library loaded in it, or its core object, which dlopen() of a library the
// kernel supplies (libc.so.6) returns.  Hold one of each, in two programs
// whose applications are gone, start more programs than there are
// namespaces, and check that both programs still exist and the library
// still works.  Then drop them, and the next launch must destroy both.
static bool held_objects()
{
    auto app1 = unstarted_application();
    auto lib = app1->program()->get_library(held_lib);
    // lib has no DT_NEEDED entry and no symbol resolved elsewhere, so once
    // the application is gone, nothing but the program holds its core
    // object, and this tells whether the program still exists.
    std::weak_ptr<elf::object> lib_program =
        app1->program()->get_library("libc.so.6");
    auto app2 = unstarted_application();
    auto core = app2->program()->get_library("libc.so.6", {}, false, true);
    std::weak_ptr<elf::object> core_program = core;
    if (!lib || !core) {
        printf("FAIL: could not load %s or libc.so.6\n", held_lib.c_str());
        return false;
    }
    app1.reset();
    app2.reset();

    unstarted_programs();
    bool ok = true;
    if (lib_program.expired()) {
        printf("FAIL: the program of a held library was destroyed\n");
        ok = false;
    } else {
        auto square = lib->lookup<int (int)>("namespace_reuse_square");
        int result = square ? square(7) : -1;
        if (result != 49) {
            printf("FAIL: the held library returned %d, not 49\n", result);
            ok = false;
        }
    }
    // The program holds its core object until it is destroyed.
    if (core.use_count() < 2) {
        printf("FAIL: the program of a held core object was destroyed\n");
        ok = false;
    }
    if (!ok) {
        // Releasing an object would use its destroyed program, so keep them.
        new std::shared_ptr<elf::object>(std::move(lib));
        new std::shared_ptr<elf::object>(std::move(core));
        return false;
    }

    lib.reset();
    core.reset();
    unstarted_application();
    if (!lib_program.expired() || !core_program.expired()) {
        printf("FAIL: a program was not destroyed after its objects were "
               "released\n");
        return false;
    }
    return true;
}

static std::atomic<bool> fini_started;
static std::atomic<int> fini_launch_ret;

// Runs as a fini function of lib-namespace-reuse.so, while its program is
// unloading it.  Give the main thread time to start a program, then start
// one too.
static void launch_from_fini()
{
    fini_started = true;
    std::this_thread::sleep_for(std::chrono::seconds(1));
    std::vector<std::string> args{payload};
    int ret = -1;
    try {
        osv::run(payload, args, &ret, true);
    } catch (const osv::launch_error &e) {
        printf("FAIL: launch from a fini function: %s\n", e.what());
    }
    fini_launch_ret = ret;
}

// Unload a library of a program whose application is gone, and have the
// library's fini function start a program in a new namespace, while this
// thread starts one too.  This thread's launch must not wait for the unload
// to finish, which waits for the launch in the fini function.
static bool launch_during_unload()
{
    auto app = unstarted_application();
    auto lib = app->program()->get_library(held_lib);
    app.reset();
    auto hook = lib ? lib->lookup<void (*)()>("namespace_reuse_fini_hook")
                    : nullptr;
    if (!hook) {
        printf("FAIL: could not load %s\n", held_lib.c_str());
        return false;
    }
    *hook = launch_from_fini;
    fini_launch_ret = -1;

    std::atomic<bool> done(false);
    std::thread watchdog([&] {
        for (int i = 0; i < 300 && !done; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!done) {
            printf("FAIL: launches during an unload did not finish in 30 "
                   "seconds\n");
            abort();
        }
    });
    std::thread unloader([&] { lib.reset(); });
    for (int i = 0; i < 10000 && !fini_started; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    int ret = -1;
    if (fini_started) {
        std::vector<std::string> args{payload};
        try {
            osv::run(payload, args, &ret, true);
        } catch (const osv::launch_error &e) {
            printf("FAIL: launch during an unload: %s\n", e.what());
        }
    } else {
        printf("FAIL: the fini function of %s did not run\n",
               held_lib.c_str());
    }
    unloader.join();
    done = true;
    watchdog.join();
    if (fini_started && (ret != 0 || fini_launch_ret != 0)) {
        printf("FAIL: programs returned %d and %d\n", ret,
               fini_launch_ret.load());
    }
    return ret == 0 && fini_launch_ret == 0;
}

int main()
{
    if (!CONF_core_namespaces) {
        printf("SKIP: built without ELF namespaces\n");
        return 0;
    }
    struct {
        bool (*run)();
        const char *what;
    } phases[] = {
        {failed_launches, "failed launches in new namespaces"},
        {unstarted_programs, "programs loaded in new namespaces and never run"},
        {joined_programs, "programs run in new namespaces"},
        {held_objects, "programs stay while their objects are held"},
        {launch_during_unload, "programs start while an object is unloaded"},
    };
    int failures = 0;
    for (auto &phase : phases) {
        bool ok = false;
        try {
            ok = phase.run();
        } catch (const osv::launch_error &e) {
            printf("FAIL: %s: %s\n", phase.what, e.what());
        }
        if (ok) {
            printf("PASS: %s\n", phase.what);
        } else {
            failures++;
        }
    }
    printf("SUMMARY: %d failures\n", failures);
    return failures ? 1 : 0;
}
