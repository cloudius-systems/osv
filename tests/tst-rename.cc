/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// This test can be run on either OSv or Linux. To compile for Linux, use
// c++ -std=c++11 -DBOOST_TEST_DYN_LINK tst-rename.cc -lboost_unit_test_framework -lboost_filesystem -lboost_system

#define BOOST_TEST_MODULE tst-rename

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/algorithm/string/join.hpp>
#include <boost/test/unit_test.hpp>

#include "tst-fs.hh"

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

namespace fs = boost::filesystem;

static const char *SECRET = "Hello, world";


static std::string read_line(const fs::path &path)
{
    std::string line;
    fs::ifstream file(path);
    std::getline(file, line);
    return line;
}

static void prepare_file(const fs::path &path, const char *secret = SECRET)
{
    BOOST_REQUIRE_MESSAGE(!fs::exists(path), "File should not exist");

    BOOST_TEST_MESSAGE("Writing secret to " + path.string());
    fs::ofstream file(path);
    BOOST_REQUIRE_MESSAGE(file, "File should be open");
    file << secret;
}

static void check_file(const fs::path &path) {
    BOOST_CHECK_EQUAL(SECRET, read_line(path));
}

template<typename T>
static bool contains(std::vector<T> values, T value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

template<typename Iter>
static std::vector<std::string> to_strings(Iter values)
{
    std::vector<std::string> strings;
    for (auto v : values) {
        strings.push_back(std::to_string(v));
    }
    return strings;
}

static void assert_one_of(int value, std::vector<int> values) {
    BOOST_REQUIRE_MESSAGE(contains(values, value),
                          fmt("%s shound be in {%s}") % value % boost::algorithm::join(to_strings(values), ", "));
}

static void assert_rename_fails(const fs::path &src, const fs::path &dst, std::vector<int> errnos)
{
    BOOST_TEST_MESSAGE("Renaming " + src.string() + " to " + dst.string());
    BOOST_REQUIRE(rename(src.c_str(), dst.c_str()) == -1);
    assert_one_of(errno, errnos);
    BOOST_TEST_MESSAGE("Renaming(at) " + src.string() + " to " + dst.string());
    BOOST_REQUIRE(renameat(AT_FDCWD, src.c_str(), AT_FDCWD, dst.c_str()) == -1);
    assert_one_of(errno, errnos);
}

static void assert_renames(const fs::path src, const fs::path dst)
{
    BOOST_TEST_MESSAGE("Renaming " + src.string() + " to " + dst.string());
    int result = rename(src.c_str(), dst.c_str());
    BOOST_REQUIRE_MESSAGE(result == 0, fmt("Rename should succeed, errno=%d") % errno);
}

static void assert_renames_at(const fs::path src, const fs::path dst)
{
    BOOST_TEST_MESSAGE("Renaming " + src.string() + " to " + dst.string());
    auto src_dir_fd = open(src.parent_path().c_str(), O_DIRECTORY);
    auto dst_dir_fd = open(dst.parent_path().c_str(), O_DIRECTORY);
    int result = renameat(src_dir_fd, src.filename().c_str(), dst_dir_fd, dst.filename().c_str());
    BOOST_REQUIRE_MESSAGE(result == 0, fmt("Renameat should succeed, errno=%d") % errno);
    close(src_dir_fd);
    close(dst_dir_fd);
}

static void test_rename(const fs::path &src, const fs::path &dst, bool at = false)
{
    prepare_file(src);

    if (at) {
        assert_renames_at(src, dst);
    }
    else {
        assert_renames(src, dst);
    }

    check_file(dst);
    BOOST_CHECK_MESSAGE(!fs::exists(src), "Old file should not exist");
    BOOST_CHECK_MESSAGE(fs::remove(dst), "Sould be possible to remove new file");
}

static void test_rename_from_open_file(const fs::path &src, const fs::path &dst)
{
    prepare_file(src);

    fs::ifstream file(src);

    assert_renames(src, dst);

    check_file(dst);
    BOOST_CHECK_MESSAGE(!fs::exists(src), "Old file should not exist");
    BOOST_CHECK_MESSAGE(fs::remove(dst), "Sould be possible to remove new file");
}

static void test_rename_to_open_file(const fs::path &src, const fs::path &dst)
{
    prepare_file(src);
    prepare_file(dst, "old");

    fs::ifstream before(dst);

    assert_renames(src, dst);

    check_file(dst);
    BOOST_CHECK_MESSAGE(!fs::exists(src), "Old file should not exist");
    BOOST_CHECK_MESSAGE(fs::remove(dst), "Sould be possible to remove new file");
}

static void test_file_rename_fails(const fs::path &src, const fs::path &dst, std::vector<int> errnos)
{
    prepare_file(src);
    assert_rename_fails(src, dst, errnos);
    check_file(src);
    BOOST_CHECK_MESSAGE(fs::remove(src), "Sould be possible to remove old file");
}

BOOST_AUTO_TEST_CASE(test_renaming_in_the_same_directory)
{
    TempDir dir;

    test_rename(
            dir / "file1",
            dir / "file2");

    test_rename(
            dir / "file1",
            dir / "file2", true);

    test_rename_from_open_file(
            dir / "file1",
            dir / "file2");

    test_rename_to_open_file(
            dir / "file1",
            dir / "file2");

    test_rename(
            dir / "a",
            dir / "aaaaa");

    test_rename(
            dir / "a",
            dir / "aaaaa", true);

    test_rename(
            dir / "aaaaaaaaa",
            dir / "aa");

    test_rename(
            dir / "aaaaaaaaa",
            dir / "aa", true);
}

BOOST_AUTO_TEST_CASE(test_renaming_to_child_path_should_fail) {
    TempDir dir;
    assert_rename_fails(dir, dir / "child", {EINVAL});
}

BOOST_AUTO_TEST_CASE(test_moving_file_to_another_directory)
{
    TempDir dir;

    std::string sub("sub");
    BOOST_REQUIRE(fs::create_directories(dir / sub));

    test_rename(
            dir / "file",
            dir / sub / "file");

    test_rename(
            dir / "file",
            dir / sub / "file", true);

    test_rename(
            dir / sub / "file2",
            dir / "file2");

    test_rename(
            dir / sub / "file2",
            dir / "file2", true);

    test_rename(
            dir / sub / "a",
            dir / "aaaa");

    test_rename(
            dir / sub / "a",
            dir / "aaaa", true);
}

BOOST_AUTO_TEST_CASE(test_renaming_when_destination_is_substring)
{
    TempDir dir;

    test_rename(
            dir / "one_two",
            dir / "one");

    test_rename(
            dir / "two",
            dir / "two_one");
}

BOOST_AUTO_TEST_CASE(test_renaming_works_with_non_uniform_paths)
{
    TempDir dir;
    std::string sub("sub");
    fs::path file(dir / sub / "file");

    BOOST_REQUIRE(fs::create_directories(dir / sub));

    test_rename(file, dir / "/file2");
    test_rename(file, dir / "/sub///file2");
    test_rename(file, dir / "/sub///file2", true);
}

BOOST_AUTO_TEST_CASE(test_file_can_be_located_using_different_paths_after_rename)
{
    TempDir dir;
    fs::path file(dir / "file");
    fs::path subDir(dir / "sub");
    fs::path dst(subDir / "//file2");

    BOOST_REQUIRE(fs::create_directories(subDir));
    prepare_file(file);

    assert_renames(file, dst);

    check_file(dst);
    BOOST_CHECK(!fs::exists(file));
    BOOST_CHECK(fs::exists(dst));
    BOOST_CHECK(fs::exists(dir / "sub" / "file2"));
    BOOST_CHECK(fs::exists(dir / "sub" / ".." / "sub//file2"));
    BOOST_CHECK(fs::exists(dir / "sub" / "." / "file2"));
}

BOOST_AUTO_TEST_CASE(test_renaming_to_parent)
{
    TempDir dir;
    std::string sub("sub");
    fs::path file(dir / sub / "file");

    BOOST_REQUIRE(fs::create_directories(dir / sub));

    test_file_rename_fails(file, dir, {ENOTEMPTY, EISDIR, EEXIST});
    test_file_rename_fails(file, dir / sub, {ENOTEMPTY, EISDIR, EEXIST});
    test_file_rename_fails(file, dir / "/sub", {ENOTEMPTY, EISDIR, EEXIST});
    test_file_rename_fails(file, dir / "sub/", {ENOTDIR, EISDIR, EEXIST});
    test_file_rename_fails(file, dir / "/", {ENOTDIR, EEXIST, EISDIR});
    test_file_rename_fails(file, dir / "//", {ENOTDIR, EEXIST, EISDIR});
    test_file_rename_fails(file, dir / "///", {ENOTDIR, EEXIST, EISDIR});
    test_file_rename_fails(file, dir / "." / sub, {ENOTEMPTY, EEXIST, EISDIR});
    test_file_rename_fails(file, dir / sub / ".." / sub, {ENOTEMPTY, EEXIST, EISDIR});
    test_file_rename_fails(file, dir / sub / ".." / sub / "/", {ENOTDIR, EEXIST, EISDIR});
}

static fs::path make_dir(const fs::path &path) {
    BOOST_REQUIRE(fs::create_directories(path));
    return path;
}

BOOST_AUTO_TEST_CASE(test_renaming_non_empty_directory)
{
    TempDir dir;

    fs::path src = dir / "sub1";
    fs::path dst = dir / "sub2";

    BOOST_REQUIRE(fs::create_directories(src));
    BOOST_REQUIRE(fs::exists(src));
    prepare_file(src / "file");

    assert_renames(src, dst);

    BOOST_CHECK(!fs::exists(src));
    BOOST_CHECK(!fs::exists(src / "file"));
    BOOST_CHECK(fs::exists(dst));
    check_file(dst / "file");

    BOOST_CHECK_MESSAGE(fs::remove_all(dst), "Sould be possible to remove new directory");
}

BOOST_AUTO_TEST_CASE(test_assert_old_child_will_not_exist)
{
    TempDir dir;

    fs::path src = dir / "sub1";
    fs::path dst = dir / "sub2";

    BOOST_REQUIRE(fs::create_directories(src));
    BOOST_REQUIRE(fs::exists(src));

    fs::path file = src / "file";
    prepare_file(file);

    // Keep dentry underlying file in hash table.
    auto fd = open(file.string().c_str(), O_RDONLY);
    BOOST_CHECK(fd > 0);

    assert_renames(src, dst);

    BOOST_CHECK(!fs::exists(src));

    // Assure that file (src's child) will not be found.
    BOOST_CHECK(!fs::exists(file));

    BOOST_CHECK(fs::exists(dst));
    check_file(dst / "file");

    close(fd);

    BOOST_CHECK_MESSAGE(fs::remove_all(dst), "Should be possible to remove new directory");
}

BOOST_AUTO_TEST_CASE(test_renaming_file_to_directory)
{
    TempDir tmp;
    fs::path file(tmp / "file");
    fs::path empty_dir = make_dir(tmp / "dir3");

    fs::path dir = make_dir(tmp / "dir");
    prepare_file(dir / "file2");

    test_file_rename_fails(file, dir, {EISDIR});
    test_file_rename_fails(file, empty_dir, {EISDIR});
}

BOOST_AUTO_TEST_CASE(test_renaming_directory_to_non_empty_directory)
{
    TempDir dir;
    fs::path src = make_dir(dir / "dir1");
    fs::path dst = make_dir(dir / "dir2");

    prepare_file(dst / "file2");
    assert_rename_fails(src, dst, {ENOTEMPTY, EEXIST});
}

BOOST_AUTO_TEST_CASE(test_renaming_directory_to_empty_directory)
{
    TempDir dir;
    fs::path src = make_dir(dir / "dir1");
    fs::path dst = make_dir(dir / "dir2");

    assert_renames(src, dst);
    BOOST_REQUIRE(fs::exists(dst));
    BOOST_REQUIRE(!fs::exists(src));

    assert_renames(dst, src / "/");
    BOOST_REQUIRE(!fs::exists(dst));
    BOOST_REQUIRE(fs::exists(src));
}

BOOST_AUTO_TEST_CASE(test_renaming_file_to_non_existing_path_with_trailing_slash)
{
    TempDir dir;
    fs::path src(dir / "file");
    fs::path dst(dir / "dir2");

    BOOST_REQUIRE(!fs::exists(dst));
    prepare_file(src);

    assert_rename_fails(src, dst / "/", {ENOTDIR});
    assert_rename_fails(src, dst / "//", {ENOTDIR});
    assert_rename_fails(src, dst / "///", {ENOTDIR});

    assert_rename_fails(dst / "/", src, {ENOENT});
}

BOOST_AUTO_TEST_CASE(test_renaming_non_exising_file_should_fail)
{
    TempDir dir;
    fs::path dst(dir / "dst");

    assert_rename_fails(dir / "file", dst, {ENOENT});
    assert_rename_fails(dir / "file/", dst, {ENOENT});
}

BOOST_AUTO_TEST_CASE(test_renaming_exising_file_with_trailing_slash_to_non_existing_path_should_fail)
{
    TempDir dir;
    fs::path src(dir / "file");
    fs::path dst(dir / "file2");

    prepare_file(src);
    BOOST_REQUIRE(fs::exists(src));

    assert_rename_fails(src / "/", dst, {ENOTDIR});
    assert_rename_fails(src / "//", dst, {ENOTDIR});
    assert_rename_fails(src / "///", dst, {ENOTDIR});

    assert_rename_fails(src / "/", src / "/", {ENOTDIR});
}

BOOST_AUTO_TEST_CASE(test_renaming_directory_to_existing_file_when_dst_ends_with_slash_should_fail)
{
    TempDir dir;
    fs::path file(dir / "file");

    prepare_file(file);

    fs::path empty_dir = make_dir(dir / "empty_dir");
    assert_rename_fails(empty_dir, file / "/", {ENOTDIR});
    assert_rename_fails(empty_dir, file, {ENOTDIR});
}

BOOST_AUTO_TEST_CASE(test_renaming_directory_to_nonexisting_file_ending_with_slash_succeeds) {
    TempDir tmp;
    fs::path dir = make_dir(tmp / "dir");

    assert_renames(dir, tmp / "dir2/");
}

BOOST_AUTO_TEST_CASE(test_renaming_root) {
    TempDir dir;
    assert_rename_fails("/", dir, {EBUSY, EINVAL, EXDEV});
    assert_rename_fails(dir, "/", {EBUSY, EINVAL, EEXIST, EXDEV});
}

BOOST_AUTO_TEST_CASE(test_renaming_to_self_succeeds)
{
    TempDir dir;
    fs::path file(dir / "file");

    prepare_file(file);
    assert_renames(file, file);
    check_file(file);
}

BOOST_AUTO_TEST_CASE(test_renaming_dir_to_self_succeeds)
{
    TempDir dir;

    assert_renames(dir, dir);
    assert_renames(dir / "/", dir);
    assert_renames(dir / "/", dir / "/");
    assert_renames(dir, dir / "/");

    BOOST_REQUIRE(fs::exists(dir));
}

BOOST_AUTO_TEST_CASE(test_renaming_to_hard_link_of_self_does_nothing)
{
    TempDir dir;
    fs::path file(dir / "file");
    fs::path hard_link(dir / "hard_link");

    prepare_file(file);
    BOOST_REQUIRE(link(file.c_str(), hard_link.c_str()) == 0);
    assert_renames(file, hard_link);
    check_file(file);
    check_file(hard_link);
    BOOST_CHECK_EQUAL(fs::hard_link_count(file), 2);

    // A rename over the hard link from a different file still replaces it
    fs::path other(dir / "other");
    prepare_file(other, "other");
    assert_renames(other, hard_link);
    BOOST_CHECK(!fs::exists(other));
    BOOST_CHECK_EQUAL("other", read_line(hard_link));
    check_file(file);
}

BOOST_AUTO_TEST_CASE(test_renaming_to_self_through_symlinked_parent_does_nothing)
{
    TempDir tmp;
    fs::path dir = make_dir(tmp / "dir");
    fs::path dir_link(tmp / "dir_link");
    fs::create_directory_symlink(dir, dir_link);

    prepare_file(dir / "file");
    assert_renames(dir / "file", dir_link / "file");
    check_file(dir / "file");

    make_dir(dir / "sub");
    assert_renames(dir / "sub", dir_link / "sub");
    BOOST_CHECK(fs::is_directory(dir / "sub"));
}

BOOST_AUTO_TEST_CASE(test_renaming_non_empty_dir_to_self_through_symlinked_parent_does_nothing)
{
    TempDir tmp;
    fs::path dir = make_dir(tmp / "dir");
    fs::path dir_link(tmp / "dir_link");
    fs::create_directory_symlink(dir, dir_link);

    make_dir(dir / "sub");
    prepare_file(dir / "sub" / "file");
    assert_renames(dir / "sub", dir / "sub");
    assert_renames(dir / "sub", dir_link / "sub");
    check_file(dir / "sub" / "file");
}

BOOST_AUTO_TEST_CASE(test_renaming_file_to_self_fails_if_path_ends_with_slash)
{
    TempDir dir;
    fs::path file(dir / "file");
    prepare_file(file);

    assert_rename_fails(file / "/", file / "/", {ENOTDIR});
    assert_rename_fails(file / "/", file, {ENOTDIR});
    assert_rename_fails(file, file / "/", {ENOTDIR});
}

BOOST_AUTO_TEST_CASE(test_renaming_with_last_coponent_as_dot_or_dot_dot_shall_fail)
{
    TempDir tmp;
    fs::path dir = make_dir(tmp / "dir");
    fs::path dir2 = make_dir(tmp / "sub" / "subsub");

    assert_rename_fails(dir, dir2 / "..", {EBUSY, EINVAL});
    assert_rename_fails(dir, dir2 / "../", {EBUSY, EINVAL});
    assert_rename_fails(dir, dir2 / "..//", {EBUSY, EINVAL});
    assert_rename_fails(dir, dir2 / ".", {EBUSY, EINVAL});
    assert_rename_fails(dir, dir2 / "./", {EBUSY, EINVAL});
    assert_rename_fails(dir, dir2 / ".//", {EBUSY, EINVAL});

    fs::path empty_dir = make_dir(tmp / "empty");
    assert_rename_fails(dir2 / "..", empty_dir, {EBUSY, EINVAL});
    assert_rename_fails(dir2 / "../", empty_dir, {EBUSY, EINVAL});
    assert_rename_fails(dir2 / "..//", empty_dir, {EBUSY, EINVAL});
    assert_rename_fails(dir2 / ".", empty_dir, {EBUSY, EINVAL});
    assert_rename_fails(dir2 / "./", empty_dir, {EBUSY, EINVAL});
    assert_rename_fails(dir2 / ".//", empty_dir, {EBUSY, EINVAL});

    assert_rename_fails(fs::path("."), empty_dir, {EBUSY, EINVAL, EXDEV});
    assert_rename_fails(fs::path("./"), empty_dir, {EBUSY, EINVAL, EXDEV});
    assert_rename_fails(fs::path(".//"), empty_dir, {EBUSY, EINVAL, EXDEV});
    assert_rename_fails(fs::path(".."), empty_dir, {EBUSY, EINVAL, EXDEV});
    assert_rename_fails(fs::path("../"), empty_dir, {EBUSY, EINVAL, EXDEV});
    assert_rename_fails(fs::path("..//"), empty_dir, {EBUSY, EINVAL, EXDEV});
}

BOOST_AUTO_TEST_CASE(test_renaming_with_empty_paths_fails) {
    TempDir dir;
    assert_rename_fails("", dir, {ENOENT});
    assert_rename_fails(dir, "", {ENOENT});
}

BOOST_AUTO_TEST_CASE(test_renaming_unwritable_file)
{
    // It should be perfectly fine to rename an unwritable file - it is the
    // permissions of the parent directory, not the file itself, which matter.
    TempDir dir;
    fs::path src = dir / "sub1";
    fs::path dst = dir / "sub2";
    prepare_file(src);
    BOOST_CHECK_MESSAGE(chmod(src.c_str(), 0) == 0, "Remove permissions on old");
    assert_renames(src, dst);
    BOOST_CHECK_MESSAGE(chmod(dst.c_str(), 777) == 0, "Give permissions on new");
    check_file(dst);
    BOOST_CHECK_MESSAGE(!fs::exists(src), "Old file should not exist");
    BOOST_CHECK_MESSAGE(fs::remove(dst), "Sould be possible to remove new file");
}
