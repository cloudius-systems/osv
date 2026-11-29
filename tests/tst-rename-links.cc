/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Checks the link counts that rename() leaves behind when it replaces an
// existing file. The replaced file loses the link, so its inode is freed
// once nothing uses it, and a descriptor still open on it keeps reading
// its data. Passes on Linux too:
//   g++ tests/tst-rename-links.cc -o /tmp/tst-rename-links && /tmp/tst-rename-links /tmp

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <string>

static int tests = 0, fails = 0;
static std::string base;

static void report(bool ok, const char* what)
{
    tests++;
    if (!ok) {
        fails++;
    }
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

static std::string path(const char* name)
{
    return base + "/" + name;
}

static void make_file(const std::string& p, const char* data)
{
    int fd = open(p.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    write(fd, data, strlen(data));
    close(fd);
}

static nlink_t links(const std::string& p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0 ? st.st_nlink : 0;
}

int main(int argc, char** argv)
{
    base = std::string(argc > 1 ? argv[1] : "/tmp") + "/tst-rename-links";
    mkdir(base.c_str(), 0755);

    // A file system that doesn't keep link counts (such as OSv's ramfs)
    // reports 0 for every file. Skip the checks there.
    make_file(path("probe"), "probe");
    bool counts_links = links(path("probe")) == 1;
    unlink(path("probe").c_str());
    if (!counts_links) {
        printf("SKIP: this file system does not keep link counts\n");
        return 0;
    }

    // Check that a file that rename() replaces, and that is still open,
    // has no links left, and still reads its old data.
    make_file(path("old"), "old data");
    make_file(path("new"), "new data");
    int fd = open(path("old").c_str(), O_RDONLY);
    report(rename(path("new").c_str(), path("old").c_str()) == 0, "rename new over old");
    struct stat st;
    report(fstat(fd, &st) == 0 && st.st_nlink == 0, "the replaced open file has no links");
    char buf[16] = {};
    report(pread(fd, buf, sizeof(buf) - 1, 0) == 8 && !strcmp(buf, "old data"),
           "the replaced open file still reads its data");
    close(fd);
    report(links(path("old")) == 1, "the new file under the old name has one link");

    // Check that a replaced file that has another name loses one link,
    // and keeps its data under the other name.
    make_file(path("h1"), "linked");
    link(path("h1").c_str(), path("h2").c_str());
    make_file(path("s"), "s");
    report(rename(path("s").c_str(), path("h1").c_str()) == 0, "rename s over h1");
    report(links(path("h2")) == 1, "h2 has one link left");

    unlink(path("old").c_str());
    unlink(path("h1").c_str());
    unlink(path("h2").c_str());
    rmdir(base.c_str());
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails != 0;
}
