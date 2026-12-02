/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Checks the link counts that rename() leaves behind when it replaces an
// existing file. The replaced file loses the link, so its inode is freed
// once nothing uses it, and a descriptor still open on it keeps reading
// its data. Also checks a directory's link count, which counts its
// subdirectories (each one's ".." entry), across rmdir() and rename() of
// a subdirectory. Passes on Linux too:
//   g++ tests/tst-rename-links.cc -o /tmp/tst-rename-links && /tmp/tst-rename-links /tmp

#include <dirent.h>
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

static std::string read_file(const std::string& p)
{
    char buf[64] = {};
    int fd = open(p.c_str(), O_RDONLY);
    if (fd < 0 || read(fd, buf, sizeof(buf) - 1) < 0) {
        buf[0] = 0;
    }
    close(fd);
    return buf;
}

// The type that readdir() reports for name in dir, or DT_UNKNOWN if the
// name is not there.
static unsigned char listed_type(const std::string& dir, const char* name)
{
    unsigned char type = DT_UNKNOWN;
    DIR* d = opendir(dir.c_str());
    while (struct dirent* e = d ? readdir(d) : nullptr) {
        if (!strcmp(e->d_name, name)) {
            type = e->d_type;
        }
    }
    if (d) {
        closedir(d);
    }
    return type;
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
    report(rename(path("h1").c_str(), path("h2").c_str()) == 0, "rename h1 over its link h2");
    report(links(path("h1")) == 2 && links(path("h2")) == 2, "a rename between links does nothing");
    report(rename(path("s").c_str(), path("h1").c_str()) == 0, "rename s over h1");
    report(links(path("h2")) == 1, "h2 has one link left");

    // Check that rmdir() of a subdirectory gives back the link that its
    // ".." entry made to the parent.
    mkdir(path("d").c_str(), 0755);
    mkdir(path("d/sub").c_str(), 0755);
    report(links(path("d")) == 3, "a directory with one subdirectory has three links");
    rmdir(path("d/sub").c_str());
    report(links(path("d")) == 2, "after rmdir() of the subdirectory, two links");

    // Check that moving a subdirectory to another directory moves the link.
    mkdir(path("e").c_str(), 0755);
    mkdir(path("d/m").c_str(), 0755);
    report(rename(path("d/m").c_str(), path("e/m").c_str()) == 0, "rename d/m to e/m");
    report(links(path("d")) == 2 && links(path("e")) == 3,
           "the moved directory's link moved from d to e");

    // Check that renaming a subdirectory within its directory keeps the
    // parent's link count.
    report(rename(path("e/m").c_str(), path("e/m2").c_str()) == 0, "rename e/m to e/m2");
    report(links(path("e")) == 3, "a rename within e keeps its link count");

    // Check that a directory that rename() replaces gives back its link.
    mkdir(path("e/x").c_str(), 0755);
    report(rename(path("e/m2").c_str(), path("e/x").c_str()) == 0, "rename e/m2 over empty e/x");
    report(links(path("e")) == 3, "replacing a subdirectory keeps e's link count");

    // Check that a file renamed over a file in another directory takes its
    // name there, and the name lists the right type: a symbolic link over
    // a file, and a file over a symbolic link.
    make_file(path("d/f"), "d/f data");
    make_file(path("e/f"), "e/f data");
    report(rename(path("d/f").c_str(), path("e/f").c_str()) == 0, "rename d/f over e/f");
    report(read_file(path("e/f")) == "d/f data" && links(path("e/f")) == 1 &&
           links(path("d/f")) == 0, "e/f is the file from d, d/f is gone");
    symlink("e/f", path("l").c_str());
    make_file(path("g"), "g data");
    report(rename(path("l").c_str(), path("g").c_str()) == 0, "rename a symbolic link over g");
    report(listed_type(base, "g") == DT_LNK && read_file(path("g")) == "d/f data",
           "g is the symbolic link, listed as one");
    make_file(path("l"), "l data");
    report(rename(path("l").c_str(), path("g").c_str()) == 0, "rename a file over the link g");
    report(listed_type(base, "g") == DT_REG && read_file(path("g")) == "l data",
           "g is the file, listed as one");

    // Check that a directory that rename() replaces in another directory
    // gives back its link there, and the moved directory's link moves.
    mkdir(path("d/y").c_str(), 0755);
    report(links(path("d")) == 3, "d has three links with d/y");
    report(rename(path("e/x").c_str(), path("d/y").c_str()) == 0, "rename e/x over empty d/y");
    report(links(path("d")) == 3 && links(path("e")) == 2,
           "d keeps three links, e has two");
    report(listed_type(path("d"), "y") == DT_DIR, "d/y is listed as a directory");

    unlink(path("old").c_str());
    unlink(path("h1").c_str());
    unlink(path("h2").c_str());
    unlink(path("e/f").c_str());
    unlink(path("g").c_str());
    rmdir(path("d/y").c_str());
    rmdir(path("e").c_str());
    rmdir(path("d").c_str());
    rmdir(base.c_str());
    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails != 0;
}
