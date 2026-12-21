//  filesystem relative_test.cpp  ----------------------------------------------------  //

//  Copyright Beman Dawes 2015

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  Library home page: http://www.boost.org/libs/filesystem

//  ----------------------------------------------------------------------------------  //
//
//  At least initially, development is easier if these tests are in a separate file.
//
//  ----------------------------------------------------------------------------------  //

#include <boost/config/warning_disable.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/detail/lightweight_test_report.hpp>
#include <iostream>

using boost::filesystem::path;
using std::cout;
using std::endl;

namespace {

void lexically_relative_test()
{
    cout << "lexically_relative_test..." << endl;

    BOOST_TEST(path("").lexically_relative("") == ".");
    BOOST_TEST(path("").lexically_relative("/foo") == "");
#if defined(BOOST_FILESYSTEM_WINDOWS_API)
    // On Windows, "/foo" is not absolute, which means the special case
    // `p.is_absolute() != base.is_absolute()` does not trigger.
    BOOST_TEST(path("/foo").lexically_relative("") == "/foo");
#else
    BOOST_TEST(path("/foo").lexically_relative("") == "");
#endif
    BOOST_TEST(path("/foo").lexically_relative("/foo") == ".");
    BOOST_TEST(path("").lexically_relative("foo") == "..");
    BOOST_TEST(path("foo").lexically_relative("") == "foo");
    BOOST_TEST(path(".").lexically_relative("") == ".");
    BOOST_TEST(path("").lexically_relative(".") == ".");
    BOOST_TEST(path("foo").lexically_relative("foo") == ".");

    BOOST_TEST(path("a/b/c").lexically_relative("a") == "b/c");
    BOOST_TEST(path("a//b//c").lexically_relative("a") == "b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b") == "c");
    BOOST_TEST(path("a///b//c").lexically_relative("a//b") == "c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/c") == ".");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/c/x") == "..");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/c/x/y") == "../..");
    BOOST_TEST(path("a/b/c").lexically_relative("a/x") == "../b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/x") == "../c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/x/y") == "../../b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/x/y") == "../../c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/c/x/y/z") == "../../..");
    BOOST_TEST(path("a/b/c").lexically_relative("a/") == "b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/.") == "b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/./") == "b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/..") == "");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/../") == "");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/d/..") == "c");
    BOOST_TEST(path("a/b/c").lexically_relative("a/b/d/../") == "c");

    BOOST_TEST(path("//host/share/a/b/c").lexically_relative("//host/share/a/b/d/../") == "c");
    BOOST_TEST(path("//host/share/a/b/c").lexically_relative("//host/share/d/e/f") == "../../../a/b/c");

    // paths unrelated except first element, and first element is root directory
    BOOST_TEST(path("/a/b/c").lexically_relative("/x") == "../a/b/c");
    BOOST_TEST(path("/a/b/c").lexically_relative("/x/y") == "../../a/b/c");
    BOOST_TEST(path("/a/b/c").lexically_relative("/x/y/z") == "../../../a/b/c");

    // paths unrelated: the result is constructed from the mismatched elements
    BOOST_TEST(path("a/b/c").lexically_relative("x") == "../a/b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("x/y") == "../../a/b/c");
    BOOST_TEST(path("a/b/c").lexically_relative("x/y/z") == "../../../a/b/c");
    BOOST_TEST(path("a/b").lexically_relative("c/d") == "../../a/b");

    // incompatible roots (exactly one path is absolute): empty path
    BOOST_TEST(path("a/b/c").lexically_relative("/x") == "");
    BOOST_TEST(path("a/b/c").lexically_relative("/x/y") == "");
    BOOST_TEST(path("a/b/c").lexically_relative("/x/y/z") == "");
    BOOST_TEST(path("a/b/c").lexically_relative("/a/b/c") == "");

    BOOST_TEST(path("//host/share1/a/b/c").lexically_relative("//host/share2/a/b/c") == "");
    BOOST_TEST(path("//host/share1/a/b/c").lexically_relative("//host/share2/d/e/f") == "");

    // Incompatible roots produce an empty path. On POSIX and Windows, a root
    // name without a root directory arises from a path beginning with two
    // separators, e.g. "//host/share".
    BOOST_TEST(path("//host").lexically_relative("//host/x") == "");
    BOOST_TEST(path("//host").lexically_relative("//host2") == "");
    BOOST_TEST(path("//host/share/a").lexically_relative("//host2/share/a") == "");
    BOOST_TEST(path("//host/x/y").lexically_relative("//host/x") == "");
    BOOST_TEST(path("//host/share").lexically_relative("//host/share/a") == "");
    BOOST_TEST(path("//host/share/a").lexically_relative("//host/share") == "");

#if defined(BOOST_FILESYSTEM_WINDOWS_API)
    // A filename that can be interpreted as a root name also produces an empty
    // path. This condition is vacuous on POSIX.
    BOOST_TEST(path("a/c:").lexically_relative("a/b") == "");
#endif

    // TODO: add some Windows-only test cases that probe presence or absence of
    // drive specifier-and root-directory

    //  Some tests from Jamie Allsop's paper
    BOOST_TEST(path("/a/d").lexically_relative("/a/b/c") == "../../d");
    BOOST_TEST(path("/a/b/c").lexically_relative("/a/d") == "../b/c");
#ifdef BOOST_FILESYSTEM_WINDOWS_API
    BOOST_TEST(path("c:\\y").lexically_relative("c:\\x") == "../y");
#else
    BOOST_TEST(path("c:\\y").lexically_relative("c:\\x") == "../c:\\y");
#endif
#ifdef BOOST_FILESYSTEM_WINDOWS_API
    // different root names: incompatible roots, empty path
    BOOST_TEST(path("d:\\y").lexically_relative("c:\\x") == "");
#else
    BOOST_TEST(path("d:\\y").lexically_relative("c:\\x") == "../d:\\y");
#endif

    //  From issue #1976
    BOOST_TEST(path("/foo/new").lexically_relative("/foo/bar") == "../new");
}

void lexically_proximate_test()
{
    cout << "lexically_proximate_test..." << endl;
    // paths unrelated: lexically_relative() is non-empty, so it is returned
    BOOST_TEST(path("a/b/c").lexically_proximate("x") == "../a/b/c");
    // incompatible roots: lexically_relative() returns an empty path, so *this is returned
    BOOST_TEST(path("//host/share").lexically_proximate("//host/share/a") == "//host/share");
}

} // unnamed namespace

//--------------------------------------------------------------------------------------//
//                                                                                      //
//                                     main                                             //
//                                                                                      //
//--------------------------------------------------------------------------------------//

int test_main(int, char*[])
{
// document state of critical macros
#ifdef BOOST_FILESYSTEM_POSIX_API
    cout << "BOOST_FILESYSTEM_POSIX_API" << endl;
#endif
#ifdef BOOST_FILESYSTEM_WINDOWS_API
    cout << "BOOST_FILESYSTEM_WINDOWS_API" << endl;
#endif

    lexically_relative_test();
    lexically_proximate_test();

    return ::boost::report_errors();
}
