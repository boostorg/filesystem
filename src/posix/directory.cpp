//  directory.cpp  --------------------------------------------------------------------//

//  Copyright 2002-2009, 2014 Beman Dawes
//  Copyright 2001 Dietmar Kuehl
//  Copyright 2019-2026 Andrey Semashev

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  See library home page at http://www.boost.org/libs/filesystem

//--------------------------------------------------------------------------------------//

#include "../platform_config.hpp"

#include <boost/filesystem/config.hpp>
#include <boost/filesystem/directory.hpp>
#include <boost/filesystem/exception.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/file_status.hpp>

#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>

#include <cstddef>
#include <cerrno>
#include <limits>
#include <memory>
#include <string>
#include <utility> // std::move
#include <boost/assert.hpp>
#include <boost/scope/unique_fd.hpp>
#include <boost/system/error_code.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

#if defined(_POSIX_THREAD_SAFE_FUNCTIONS) && (_POSIX_THREAD_SAFE_FUNCTIONS >= 0) && defined(_SC_THREAD_SAFE_FUNCTIONS) && \
    !(defined(linux) || defined(__linux) || defined(__linux__)) && \
    !defined(__ANDROID__) && \
    !defined(__APPLE__) && \
    !defined(__FreeBSD__) && \
    !defined(__OpenBSD__) && \
    !(defined(__NETBSD__) || defined(__NetBSD__)) && \
    !defined(__DragonFly__) && \
    !(defined(__SunOS_5_10) || defined(__SunOS_5_11)) && \
    !defined(__illumos__) && \
    !defined(__QNXNTO__) && \
    !defined(__CYGWIN__) && \
    (!defined(__hpux) || defined(_REENTRANT)) && \
    (!defined(_AIX) || defined(__THREAD_SAFE)) && \
    !defined(__wasm)
#define BOOST_FILESYSTEM_USE_READDIR_R
#endif

#if defined(BOOST_FILESYSTEM_USE_READDIR_R) && !defined(BOOST_ALLOW_DEPRECATED)
#include <boost/config/pragma_message.hpp>
BOOST_PRAGMA_MESSAGE("Boost.Filesystem: readdir_r is used instead of readdir because the latter is assumed to be not thread-safe. " \
    "If this assumption is wrong, please report to the library developers. " \
    "Otherwise, support for this platform is deprecated and will be removed in a future release.")
#endif // defined(BOOST_FILESYSTEM_USE_READDIR_R)

// At least Mac OS X 10.6 and older doesn't support O_CLOEXEC
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#define BOOST_FILESYSTEM_NO_O_CLOEXEC
#endif

#include "common.hpp"

#include "../atomic_tools.hpp"
#include "../error_handling.hpp"
#include "../private_config.hpp"

#include <boost/filesystem/detail/header.hpp> // must be the last #include

namespace boost {
namespace filesystem {
namespace detail {

//! Opens a directory file and returns a file descriptor. Returns an invalid `unique_fd` in case of error.
boost::scope::unique_fd open_directory(path const& p, directory_options opts, system::error_code& ec)
{
    ec.clear();

    int flags = O_DIRECTORY | O_RDONLY | O_NONBLOCK | O_CLOEXEC;

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    if ((opts & directory_options::_detail_no_follow) != directory_options::none)
        flags |= O_NOFOLLOW;
#endif

    int res;
    while (true)
    {
        res = ::open(p.c_str(), flags);
        if (BOOST_UNLIKELY(res < 0))
        {
            const int err = errno;
            if (err == EINTR)
                continue;
            ec = system::error_code(err, system::system_category());
            return boost::scope::unique_fd();
        }

        break;
    }

#if defined(BOOST_FILESYSTEM_NO_O_CLOEXEC) && defined(FD_CLOEXEC)
    boost::scope::unique_fd fd(res);

    res = ::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
    if (BOOST_UNLIKELY(res < 0))
    {
        const int err = errno;
        ec = system::error_code(err, system::system_category());
        return boost::scope::unique_fd();
    }

    return fd;
#else
    return boost::scope::unique_fd(res);
#endif
}

#if defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

//! Opens a directory file and returns a file descriptor. Returns an invalid `unique_fd` in case of error.
boost::scope::unique_fd openat_directory(int basedir_fd, path const& p, directory_options opts, system::error_code& ec)
{
    ec.clear();

    int flags = O_DIRECTORY | O_RDONLY | O_NONBLOCK | O_CLOEXEC;

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    if ((opts & directory_options::_detail_no_follow) != directory_options::none)
        flags |= O_NOFOLLOW;
#endif

    int res;
    while (true)
    {
        res = ::openat(basedir_fd, p.c_str(), flags);
        if (BOOST_UNLIKELY(res < 0))
        {
            const int err = errno;
            if (err == EINTR)
                continue;
            ec = system::error_code(err, system::system_category());
            return boost::scope::unique_fd();
        }

        break;
    }

#if defined(BOOST_FILESYSTEM_NO_O_CLOEXEC) && defined(FD_CLOEXEC)
    boost::scope::unique_fd fd(res);

    res = ::fcntl(fd.get(), F_SETFD, FD_CLOEXEC);
    if (BOOST_UNLIKELY(res < 0))
    {
        const int err = errno;
        ec = system::error_code(err, system::system_category());
        return boost::scope::unique_fd();
    }

    return fd;
#else
    return boost::scope::unique_fd(res);
#endif
}

#endif // defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

namespace {

inline void* get_dir_itr_imp_extra_data(dir_itr_imp* imp) noexcept
{
    BOOST_CONSTEXPR_OR_CONST std::size_t extra_data_offset = (sizeof(dir_itr_imp) + dir_itr_imp_extra_data_alignment - 1u) & ~(dir_itr_imp_extra_data_alignment - 1u);
    return reinterpret_cast< unsigned char* >(imp) + extra_data_offset;
}

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)

// Obtains a file descriptor from the directory iterator
inline int dir_itr_fd(dir_itr_imp const& imp, system::error_code& ec)
{
    // Note: dirfd is a macro on FreeBSD 9 and older
    const int fd = dirfd(static_cast< DIR* >(imp.handle));
    if (BOOST_UNLIKELY(fd < 0))
    {
        int err = errno;
        ec = system::error_code(err, system::system_category());
    }

    return fd;
}

#endif // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)

#if defined(BOOST_FILESYSTEM_USE_READDIR_R)

// Obtains maximum length of a path, not including the terminating zero
inline std::size_t get_path_max()
{
    // this code is based on Stevens and Rago, Advanced Programming in the
    // UNIX envirnment, 2nd Ed., ISBN 0-201-43307-9, page 49
    std::size_t max = 0;
    errno = 0;
    long res = ::pathconf("/", _PC_PATH_MAX);
    if (res < 0)
    {
#if defined(PATH_MAX)
        max = PATH_MAX;
#else
        max = 4096;
#endif
    }
    else
    {
        max = static_cast< std::size_t >(res); // relative root
#if defined(PATH_MAX)
        if (max < PATH_MAX)
            max = PATH_MAX;
#endif
    }

    if ((max + 1) < sizeof(dirent().d_name))
        max = sizeof(dirent().d_name) - 1;

    return max;
}

// Returns maximum length of a path, not including the terminating zero
inline std::size_t path_max()
{
    static const std::size_t max = get_path_max();
    return max;
}

#endif // BOOST_FILESYSTEM_USE_READDIR_R

// *result set to nullptr on end of directory
#if !defined(BOOST_FILESYSTEM_USE_READDIR_R)
inline
#endif
int readdir_impl(dir_itr_imp& imp, struct dirent** result)
{
    errno = 0;

    struct dirent* p = ::readdir(static_cast< DIR* >(imp.handle));
    *result = p;
    if (!p)
        return errno;
    return 0;
}

#if !defined(BOOST_FILESYSTEM_USE_READDIR_R)

inline int invoke_readdir(dir_itr_imp& imp, struct dirent** result)
{
    return readdir_impl(imp, result);
}

#else // !defined(BOOST_FILESYSTEM_USE_READDIR_R)

int readdir_r_impl(dir_itr_imp& imp, struct dirent** result)
{
    return ::readdir_r
    (
        static_cast< DIR* >(imp.handle),
        static_cast< struct dirent* >(get_dir_itr_imp_extra_data(&imp)),
        result
    );
}

int readdir_select_impl(dir_itr_imp& imp, struct dirent** result);

using readdir_impl_t = int (dir_itr_imp& imp, struct dirent** result);

//! Pointer to the actual implementation of readdir
BOOST_INLINE_VARIABLE readdir_impl_t* readdir_impl_ptr = &readdir_select_impl;

void init_readdir_impl()
{
    readdir_impl_t* impl = &readdir_impl;
    if (::sysconf(_SC_THREAD_SAFE_FUNCTIONS) >= 0)
        impl = &readdir_r_impl;

    filesystem::detail::atomic_store_relaxed(readdir_impl_ptr, impl);
}

struct readdir_initializer
{
    readdir_initializer()
    {
        init_readdir_impl();
    }
};

BOOST_FILESYSTEM_INIT_PRIORITY(BOOST_FILESYSTEM_FUNC_PTR_INIT_PRIORITY) BOOST_ATTRIBUTE_UNUSED BOOST_FILESYSTEM_ATTRIBUTE_RETAIN
const readdir_initializer readdir_init;

int readdir_select_impl(dir_itr_imp& imp, struct dirent** result)
{
    init_readdir_impl();
    return filesystem::detail::atomic_load_relaxed(readdir_impl_ptr)(imp, result);
}

inline int invoke_readdir(dir_itr_imp& imp, struct dirent** result)
{
    return filesystem::detail::atomic_load_relaxed(readdir_impl_ptr)(imp, result);
}

#endif // !defined(BOOST_FILESYSTEM_USE_READDIR_R)

} // namespace

system::error_code dir_itr_close(dir_itr_imp& imp) noexcept
{
    if (imp.handle != nullptr)
    {
        DIR* h = static_cast< DIR* >(imp.handle);
        imp.handle = nullptr;
        int err = 0;
        if (BOOST_UNLIKELY(::closedir(h) != 0))
        {
            err = errno;
            return system::error_code(err, system::system_category());
        }
    }

    return system::error_code();
}

system::error_code dir_itr_increment(dir_itr_imp& imp, filesystem::path& filename, filesystem::file_status& sf, filesystem::file_status& symlink_sf)
{
    dirent* result = nullptr;
    while (true)
    {
        int err = invoke_readdir(imp, &result);
        if (BOOST_UNLIKELY(err != 0))
        {
            if (err == EINTR)
                continue;
            return system::error_code(err, system::system_category());
        }

        if (result == nullptr)
            return dir_itr_close(imp);

        break;
    }

    filename = result->d_name;

#if defined(BOOST_FILESYSTEM_HAS_DIRENT_D_TYPE)
    if (result->d_type == DT_UNKNOWN) // filesystem does not supply d_type value
    {
        sf = symlink_sf = filesystem::file_status(filesystem::status_error);
    }
    else // filesystem supplies d_type value
    {
        if (result->d_type == DT_REG)
            sf = symlink_sf = filesystem::file_status(filesystem::regular_file);
        else if (result->d_type == DT_DIR)
            sf = symlink_sf = filesystem::file_status(filesystem::directory_file);
        else if (result->d_type == DT_LNK)
        {
            sf = filesystem::file_status(filesystem::status_error);
            symlink_sf = filesystem::file_status(filesystem::symlink_file);
        }
        else
        {
            switch (result->d_type)
            {
            case DT_SOCK:
                sf = symlink_sf = filesystem::file_status(filesystem::socket_file);
                break;
            case DT_FIFO:
                sf = symlink_sf = filesystem::file_status(filesystem::fifo_file);
                break;
            case DT_BLK:
                sf = symlink_sf = filesystem::file_status(filesystem::block_file);
                break;
            case DT_CHR:
                sf = symlink_sf = filesystem::file_status(filesystem::character_file);
                break;
            default:
                sf = symlink_sf = filesystem::file_status(filesystem::status_error);
                break;
            }
        }
    }
#else
    sf = symlink_sf = filesystem::file_status(filesystem::status_error);
#endif
    return system::error_code();
}

system::error_code dir_itr_create
(
    boost::intrusive_ptr< detail::dir_itr_imp >& imp,
    filesystem::path const& dir,
    directory_options opts,
    directory_iterator_params* params,
    filesystem::path& first_filename,
    filesystem::file_status&,
    filesystem::file_status&
)
{
    std::size_t extra_size = 0u;
#if defined(BOOST_FILESYSTEM_USE_READDIR_R)
    {
        readdir_impl_t* rdimpl = filesystem::detail::atomic_load_relaxed(readdir_impl_ptr);
        if (BOOST_UNLIKELY(rdimpl == &readdir_select_impl))
        {
            init_readdir_impl();
            rdimpl = filesystem::detail::atomic_load_relaxed(readdir_impl_ptr);
        }

        if (rdimpl == &readdir_r_impl)
        {
            // According to readdir description, there's no reliable way to predict the length of the d_name string.
            // It may exceed NAME_MAX and pathconf(_PC_NAME_MAX) limits. We are being conservative here and allocate
            // buffer that is enough for PATH_MAX as the directory name. Still, this doesn't guarantee there won't be
            // a buffer overrun. The readdir_r API is fundamentally flawed and we should avoid it as much as possible
            // in favor of readdir.
            extra_size = (sizeof(dirent) - sizeof(dirent().d_name)) + path_max() + 1u; // + 1 for "\0"
        }
    }
#endif // defined(BOOST_FILESYSTEM_USE_READDIR_R)

    boost::intrusive_ptr< detail::dir_itr_imp > pimpl(new (extra_size) detail::dir_itr_imp());
    if (BOOST_UNLIKELY(!pimpl))
        return make_error_code(system::errc::not_enough_memory);

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    boost::scope::unique_fd fd;
    if (params && params->dir_fd)
    {
        fd = std::move(params->dir_fd);
    }
    else
    {
        system::error_code ec;
        fd = open_directory(dir, opts, ec);
        if (BOOST_UNLIKELY(!!ec))
            return ec;
    }

    while (true)
    {
        pimpl->handle = ::fdopendir(fd.get());
        if (BOOST_UNLIKELY(!pimpl->handle))
        {
            const int err = errno;
            if (err == EINTR)
                continue;
            return system::error_code(err, system::system_category());
        }

        break;
    }

    // At this point fd will be closed by closedir
    fd.release();
#else // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    while (true)
    {
        pimpl->handle = ::opendir(dir.c_str());
        if (BOOST_UNLIKELY(!pimpl->handle))
        {
            const int err = errno;
            if (err == EINTR)
                continue;
            return system::error_code(err, system::system_category());
        }

        break;
    }
#endif // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)

    // Force initial readdir call by the caller. This will initialize the actual first filename and statuses.
    first_filename.assign(".");

    imp.swap(pimpl);
    return system::error_code();
}

//! Tests if the directory is empty
bool is_empty_directory(boost::scope::unique_fd&& fd, path const& p, system::error_code* ec)
{
#if !defined(BOOST_FILESYSTEM_USE_READDIR_R)
    // Use a more optimal implementation without the overhead of constructing the iterator state

    struct closedir_deleter
    {
        using result_type = void;
        result_type operator() (DIR* dir) const noexcept
        {
            ::closedir(dir);
        }
    };
    std::unique_ptr< DIR, closedir_deleter > dir;

    int err;

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    while (true)
    {
        dir.reset(::fdopendir(fd.get()));
        if (BOOST_UNLIKELY(!dir))
        {
            err = errno;
            if (err == EINTR)
                continue;
        fail:
            emit_error(err, p, ec, "boost::filesystem::is_empty");
            return false;
        }

        break;
    }

    // At this point fd will be closed by closedir
    fd.release();
#else // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    while (true)
    {
        dir.reset(::opendir(p.c_str()));
        if (BOOST_UNLIKELY(!dir))
        {
            err = errno;
            if (err == EINTR)
                continue;
        fail:
            emit_error(err, p, ec, "boost::filesystem::is_empty");
            return false;
        }

        break;
    }
#endif // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)

    while (true)
    {
        errno = 0;
        struct dirent* const ent = ::readdir(dir.get());
        if (!ent)
        {
            err = errno;
            if (err == EINTR)
                continue;
            if (err != 0)
                goto fail;

            return true;
        }

        // Skip dot and dot-dot entries
        if (!(ent->d_name[0] == path::dot
            && (ent->d_name[1] == static_cast< path::string_type::value_type >('\0') ||
                (ent->d_name[1] == path::dot && ent->d_name[2] == static_cast< path::string_type::value_type >('\0')))))
        {
            return false;
        }
    }

#else // !defined(BOOST_FILESYSTEM_USE_READDIR_R)

    filesystem::directory_iterator itr;
#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW)
    filesystem::detail::directory_iterator_params params{ std::move(fd) };
    filesystem::detail::directory_iterator_construct(itr, p, directory_options::none, &params, ec);
#else
    filesystem::detail::directory_iterator_construct(itr, p, directory_options::none, nullptr, ec);
#endif
    return itr == filesystem::directory_iterator();

#endif // !defined(BOOST_FILESYSTEM_USE_READDIR_R)
}

//! Attempts to descend into a directory
BOOST_FILESYSTEM_DECL
push_directory_result recursive_directory_iterator_push_directory(recur_dir_itr_imp* imp, system::error_code& ec)
{
    push_directory_result result = push_directory_result::directory_not_pushed;
    try
    {
        //  Discover if the iterator is for a directory that needs to be recursed into,
        //  taking symlinks and options into account.

        if ((imp->m_options & directory_options::_detail_no_push) != directory_options::none)
        {
            imp->m_options &= ~directory_options::_detail_no_push;
            return result;
        }

        file_type symlink_ft = status_error;

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
        int parentdir_fd = -1;
        path dir_it_filename;
#endif

        // If we are not recursing into symlinks, we are going to have to know if the
        // stack top is a symlink, so get symlink_status and verify no error occurred.
        if ((imp->m_options & directory_options::follow_directory_symlink) == directory_options::none ||
            (imp->m_options & directory_options::skip_dangling_symlinks) != directory_options::none)
        {
            directory_iterator const& dir_it = imp->m_stack.back();
            if (!filesystem::type_present(dir_it->m_symlink_status))
            {

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
                parentdir_fd = dir_itr_fd(*dir_it.m_imp, ec);
                if (BOOST_UNLIKELY(!!ec))
                    return result;

                dir_it_filename = detail::path_algorithms::filename_v4(dir_it->path());

                dir_it->m_symlink_status = detail::symlink_status_impl(dir_it_filename, &ec, parentdir_fd);
#else // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
                dir_it->m_symlink_status = detail::symlink_status_impl(dir_it->path(), &ec);
#endif // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
                if (BOOST_UNLIKELY(!!ec))
                    return result;

            }

            symlink_ft = dir_it->m_symlink_status.type();
        }

        // Logic for following predicate was contributed by Daniel Aarno to handle cyclic
        // symlinks correctly and efficiently, fixing ticket #5652.
        //   if (((m_options & directory_options::follow_directory_symlink) == directory_options::follow_directory_symlink
        //         || !is_symlink(m_stack.back()->symlink_status()))
        //       && is_directory(m_stack.back()->status())) ...
        // The predicate code has since been rewritten to pass error_code arguments,
        // per ticket #5653.

        if ((imp->m_options & directory_options::follow_directory_symlink) != directory_options::none || symlink_ft != symlink_file)
        {
            directory_iterator const& dir_it = imp->m_stack.back();

            // Don't query the file type from the filesystem yet, if not known. We will use dir_it for that below.
            file_type ft = dir_it->m_status.type();
            if (ft != status_error && ft != directory_file)
                return result;

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

            if (parentdir_fd < 0)
            {
                parentdir_fd = dir_itr_fd(*dir_it.m_imp, ec);
                if (ec)
                    return result;

                dir_it_filename = detail::path_algorithms::filename_v4(dir_it->path());
            }

            // Try to open the file as a directory right away. This effectively tests whether the file is a directory, and, if it is,
            // opens the directory in one system call.
            detail::directory_iterator_params params{ detail::openat_directory(parentdir_fd, dir_it_filename, imp->m_options, ec) };
            if (!!ec)
            {
                if
                (
                    // Skip non-directory files
                    ec == system::error_code(ENOTDIR, system::system_category()) ||
                    (
                        // Skip dangling symlink, if requested by options
                        ec == system::error_code(ENOENT, system::system_category()) && symlink_ft == symlink_file &&
                        (imp->m_options & (directory_options::follow_directory_symlink | directory_options::skip_dangling_symlinks)) ==
                            (directory_options::follow_directory_symlink | directory_options::skip_dangling_symlinks)
                    )
                )
                {
                    ec.clear();
                }

                return result;
            }

#else // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

            if (ft == status_error)
            {
                dir_it->m_status = detail::status_impl(dir_it->path(), &ec);
                ft = dir_it->m_status.type();
            }


            if (BOOST_UNLIKELY(!!ec))
            {
                if (ec == make_error_condition(system::errc::no_such_file_or_directory) && symlink_ft == symlink_file &&
                    (imp->m_options & (directory_options::follow_directory_symlink | directory_options::skip_dangling_symlinks)) ==
                        (directory_options::follow_directory_symlink | directory_options::skip_dangling_symlinks))
                {
                    // Skip dangling symlink and continue iteration on the current depth level
                    ec.clear();
                }

                return result;
            }

            if (ft != directory_file)
                return result;

#endif // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

            if (BOOST_UNLIKELY((imp->m_stack.size() - 1u) >= static_cast< std::size_t >((std::numeric_limits< int >::max)())))
            {
                // We cannot let depth to overflow
                ec = make_error_code(system::errc::value_too_large);
                // When depth overflow happens, avoid popping the current directory iterator
                // and attempt to continue iteration on the current depth.
                result = push_directory_result::keep_depth;
                return result;
            }

#if defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
            directory_iterator next;
            detail::directory_iterator_construct(next, dir_it->path(), imp->m_options, &params, &ec);
#else // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)
            directory_iterator next(dir_it->path(), imp->m_options, ec);
#endif // defined(BOOST_FILESYSTEM_HAS_FDOPENDIR_NOFOLLOW) && defined(BOOST_FILESYSTEM_HAS_POSIX_AT_APIS)

            if (BOOST_LIKELY(!ec))
            {
                if (!next.is_end())
                {
                    imp->m_stack.push_back(std::move(next)); // may throw
                    return push_directory_result::directory_pushed;
                }
            }
        }
    }
    catch (std::bad_alloc&)
    {
        ec = make_error_code(system::errc::not_enough_memory);
    }

    return result;
}

} // namespace detail
} // namespace filesystem
} // namespace boost

#include <boost/filesystem/detail/footer.hpp>
