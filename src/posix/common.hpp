//  common.hpp  ------------------------------------------------------------------------//

//  Copyright 2021-2024 Andrey Semashev

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  See library home page at http://www.boost.org/libs/filesystem

//--------------------------------------------------------------------------------------//

#ifndef BOOST_FILESYSTEM_SRC_POSIX_COMMON_HPP_
#define BOOST_FILESYSTEM_SRC_POSIX_COMMON_HPP_

#include "../platform_config.hpp"
#include <boost/filesystem/config.hpp>
#include <cerrno>
#include <cstddef>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>

#include <boost/scope/unique_fd.hpp>
#include <boost/system/error_code.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/file_status.hpp>
#include <boost/filesystem/directory.hpp>
#include "../error_handling.hpp"

#include <boost/filesystem/detail/header.hpp> // must be the last #include

namespace boost {
namespace filesystem {
namespace detail {

//! Platform-specific parameters for directory iterator construction
struct directory_iterator_params
{
#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    //! File descriptor of the directory to iterate over. If not a negative value, the directory path is only used to generate paths returned by the iterator.
    boost::scope::unique_fd dir_fd;
#endif
};

//! status() implementation
file_status status_impl
(
    path const& p,
    system::error_code* ec
#if defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS) || defined(BOOST_FILESYSTEM_USE_STATX)
    , int basedir_fd = AT_FDCWD
#endif
);

//! symlink_status() implementation
file_status symlink_status_impl
(
    path const& p,
    system::error_code* ec
#if defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS) || defined(BOOST_FILESYSTEM_USE_STATX)
    , int basedir_fd = AT_FDCWD
#endif
);

//! canonical() implementation
path canonical_impl(path&& source, system::error_code* ec);

//! Result of the `weakly_canonical_split` function
struct weakly_canonical_split_result
{
    //! Leading part of the path that exists
    path head;
    //! Trailing path of the path
    path tail;
    //! Indicates whether the trailing part of the path contains dot or dot-dot elements
    bool tail_has_dots;

    weakly_canonical_split_result() noexcept : tail_has_dots(false) {}
    explicit weakly_canonical_split_result(path const& source) : head(source), tail_has_dots(false) {}
};

//! Splits `source` into two parts, the head that exists and the tail
weakly_canonical_split_result weakly_canonical_split(path const& source, system::error_code* ec);

//! Opens a file and returns a file descriptor. Returns an invalid `unique_fd` in case of error.
boost::scope::unique_fd open_file(char const* pathname, int flags, system::error_code& ec, mode_t mode = 0);

//! Opens a file and returns a file descriptor. Returns an invalid `unique_fd` in case of error.
inline boost::scope::unique_fd open_file(path const& p, int flags, system::error_code& ec, mode_t mode = 0)
{
    return detail::open_file(p.c_str(), flags, ec, mode);
}

//! Opens a directory file and returns a file descriptor. Returns an invalid `unique_fd` in case of error.
boost::scope::unique_fd open_directory(path const& p, directory_options opts, system::error_code& ec);

#if defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
//! Opens a directory file and returns a file descriptor. Returns an invalid `unique_fd` in case of error.
boost::scope::unique_fd openat_directory(int basedir_fd, path const& p, directory_options opts, system::error_code& ec);
#endif // defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

//! Alignment of the extra data allocated along with the directory iterator implementation
BOOST_INLINE_VARIABLE BOOST_CONSTEXPR_OR_CONST std::size_t dir_itr_imp_extra_data_alignment = 16u;

//! Closes the directory iterator implementation
system::error_code dir_itr_close(dir_itr_imp& imp) noexcept;

//! Reads the next directory entry into the directory iterator implementation
system::error_code dir_itr_increment(dir_itr_imp& imp, path& filename, file_status& sf, file_status& symlink_sf);

//! Creates the directory iterator implementation
system::error_code dir_itr_create
(
    boost::intrusive_ptr< dir_itr_imp >& imp,
    path const& dir,
    directory_options opts,
    directory_iterator_params* params,
    path& first_filename,
    file_status& sf,
    file_status& symlink_sf
);

//! Tests if the directory is empty. Implemented in directory.cpp.
bool is_empty_directory(boost::scope::unique_fd&& fd, path const& p, system::error_code* ec);

//! Fills the buffer with cryptographically random data obtained from the system
void system_crypt_random(void* buf, std::size_t len, system::error_code* ec);

} // namespace detail
} // namespace filesystem
} // namespace boost

#include <boost/filesystem/detail/footer.hpp>

#endif // BOOST_FILESYSTEM_SRC_POSIX_COMMON_HPP_
