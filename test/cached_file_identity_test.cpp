//  filesystem cached_file_identity_test.cpp  -------------------------------------------  //

//  Copyright 2026, The MathWorks Inc.

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  Library home page: http://www.boost.org/libs/filesystem

#include <boost/config/warning_disable.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/cached_file_identity.hpp>
#include <boost/filesystem/exception.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/system/error_code.hpp>
#include <boost/container_hash/hash.hpp>
#include <boost/detail/lightweight_test_report.hpp>
#include <algorithm>
#include <ctime>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = boost::filesystem;
using std::cout;
using std::endl;

namespace {

//! Removes the test directory on destruction
struct test_dir_guard
{
    fs::path dir;

    explicit test_dir_guard(fs::path const& p) : dir(p)
    {
        fs::create_directory(dir);
    }

    ~test_dir_guard()
    {
        boost::system::error_code ec;
        fs::remove_all(dir, ec);
    }
};

void create_file(fs::path const& p, const char* contents = "")
{
    fs::ofstream f(p);
    f << contents;
}

void default_constructed_test(fs::path const& dir)
{
    cout << "default_constructed_test..." << endl;

    const fs::path file = dir / "default";
    create_file(file);

    BOOST_TEST(fs::cached_file_identity() == fs::cached_file_identity());
    BOOST_TEST(fs::file_identity(file) != fs::cached_file_identity());
}

void same_file_test(fs::path const& dir)
{
    cout << "same_file_test..." << endl;

    const fs::path file = dir / "same";
    create_file(file);

    const fs::cached_file_identity id = fs::file_identity(file);
    BOOST_TEST(id == fs::file_identity(file));
    BOOST_TEST(id == fs::file_identity(dir / "." / "same"));
    BOOST_TEST(id == fs::symlink_file_identity(file));
    BOOST_TEST(hash_value(id) == hash_value(fs::file_identity(dir / "." / "same")));
    BOOST_TEST(!(id < id));
    BOOST_TEST(id <= id);
    BOOST_TEST(id >= id);

    BOOST_TEST(fs::file_identity(dir) == fs::file_identity(dir / "."));
    BOOST_TEST(fs::file_identity(dir) != id);
}

void different_files_test(fs::path const& dir)
{
    cout << "different_files_test..." << endl;

    const fs::path file1 = dir / "different1";
    const fs::path file2 = dir / "different2";
    create_file(file1);
    create_file(file2);

    const fs::cached_file_identity id1 = fs::file_identity(file1);
    const fs::cached_file_identity id2 = fs::file_identity(file2);
    BOOST_TEST(id1 != id2);
    BOOST_TEST((id1 < id2) != (id2 < id1));
    BOOST_TEST((id1 > id2) == (id2 < id1));
    BOOST_TEST((id1 <= id2) == !(id2 < id1));
    BOOST_TEST((id1 >= id2) == !(id1 < id2));
    BOOST_TEST((id1 == id2) == fs::equivalent(file1, file2));
}

void hard_link_test(fs::path const& dir)
{
    cout << "hard_link_test..." << endl;

    const fs::path file = dir / "hard_link_target";
    const fs::path link = dir / "hard_link";
    create_file(file);

    boost::system::error_code ec;
    fs::create_hard_link(file, link, ec);
    if (ec)
    {
        cout << "  hard links are not supported, skipping: " << ec.message() << endl;
        return;
    }

    BOOST_TEST(fs::file_identity(link) == fs::file_identity(file));
    BOOST_TEST(fs::symlink_file_identity(link) == fs::file_identity(file));
    BOOST_TEST(fs::equivalent(link, file));
}

void symlink_test(fs::path const& dir)
{
    cout << "symlink_test..." << endl;

    const fs::path file = dir / "symlink_target";
    const fs::path link = dir / "symlink";
    const fs::path dangling_link = dir / "dangling_symlink";
    create_file(file);

    boost::system::error_code ec;
    fs::create_symlink(file, link, ec);
    if (ec)
    {
        cout << "  symlinks are not supported, skipping: " << ec.message() << endl;
        return;
    }

    BOOST_TEST(fs::file_identity(link) == fs::file_identity(file));
    BOOST_TEST(fs::symlink_file_identity(link) != fs::file_identity(file));
    BOOST_TEST(fs::symlink_file_identity(link) == fs::symlink_file_identity(link));

    fs::create_symlink(dir / "no_such_file", dangling_link, ec);
    if (!ec)
    {
        fs::file_identity(dangling_link, ec);
        BOOST_TEST(!!ec);
        BOOST_TEST(fs::symlink_file_identity(dangling_link, ec) != fs::cached_file_identity());
        BOOST_TEST(!ec);
    }
}

void modification_test(fs::path const& dir)
{
    cout << "modification_test..." << endl;

    // Unlike equivalent() on Windows, the identity does not depend on the file size and last write time
    const fs::path file = dir / "modified";
    create_file(file, "a");
    const fs::cached_file_identity id = fs::file_identity(file);

    {
        fs::ofstream f(file, std::ios_base::app);
        f << "more data";
    }
    fs::last_write_time(file, std::time(nullptr) - 1000);

    BOOST_TEST(fs::file_identity(file) == id);
}

void lifetime_test(fs::path const& dir)
{
    cout << "lifetime_test..." << endl;

    const fs::path file = dir / "lifetime";
    const fs::path renamed = dir / "lifetime_renamed";
    create_file(file);

    // A copy remains valid after the original identity is destroyed
    fs::cached_file_identity copy;
    {
        const fs::cached_file_identity id = fs::file_identity(file);
        copy = id;
        BOOST_TEST(copy == id);
    }
    BOOST_TEST(copy == fs::file_identity(file));

    // An identity doesn't prevent renaming or removing the file
    fs::rename(file, renamed);
    BOOST_TEST(copy == fs::file_identity(renamed));
    BOOST_TEST(fs::remove(renamed));

    const fs::cached_file_identity copy2 = copy;
    BOOST_TEST(copy2 == copy);
}

void error_test(fs::path const& dir)
{
    cout << "error_test..." << endl;

    const fs::path missing = dir / "missing";

    boost::system::error_code ec;
    BOOST_TEST(fs::file_identity(missing, ec) == fs::cached_file_identity());
    BOOST_TEST(!!ec);
    BOOST_TEST(fs::symlink_file_identity(missing, ec) == fs::cached_file_identity());
    BOOST_TEST(!!ec);
    BOOST_TEST_THROWS(fs::file_identity(missing), fs::filesystem_error);
    BOOST_TEST_THROWS(fs::symlink_file_identity(missing), fs::filesystem_error);

    const fs::path file = dir / "existing";
    create_file(file);
    fs::file_identity(file, ec);
    BOOST_TEST(!ec);
}

void sorted_lookup_test(fs::path const& dir)
{
    cout << "sorted_lookup_test..." << endl;

    const unsigned int file_count = 100u;
    std::vector< fs::cached_file_identity > ids;
    for (unsigned int i = 0u; i < file_count; ++i)
    {
        const fs::path file = dir / ("lookup" + std::to_string(i));
        create_file(file);
        ids.push_back(fs::file_identity(file));
    }

    std::sort(ids.begin(), ids.end());
    BOOST_TEST(std::adjacent_find(ids.begin(), ids.end()) == ids.end());

    for (unsigned int i = 0u; i < file_count; ++i)
        BOOST_TEST(std::binary_search(ids.begin(), ids.end(), fs::file_identity(dir / "." / ("lookup" + std::to_string(i)))));

    const fs::path other = dir / "lookup_other";
    create_file(other);
    BOOST_TEST(!std::binary_search(ids.begin(), ids.end(), fs::file_identity(other)));

    // Boost.Hash support
    const std::unordered_set< fs::cached_file_identity, boost::hash< fs::cached_file_identity > > id_set(ids.begin(), ids.end());
    BOOST_TEST_EQ(id_set.size(), ids.size());
    BOOST_TEST_EQ(id_set.count(fs::file_identity(dir / "." / "lookup0")), 1u);
    BOOST_TEST_EQ(id_set.count(fs::file_identity(other)), 0u);
}

} // namespace

int test_main(int, char*[])
{
    const test_dir_guard guard(fs::temp_directory_path() / fs::unique_path("cached-file-identity-test-%%%%-%%%%-%%%%"));

    default_constructed_test(guard.dir);
    same_file_test(guard.dir);
    different_files_test(guard.dir);
    hard_link_test(guard.dir);
    symlink_test(guard.dir);
    modification_test(guard.dir);
    lifetime_test(guard.dir);
    error_test(guard.dir);
    sorted_lookup_test(guard.dir);

    return ::boost::report_errors();
}
