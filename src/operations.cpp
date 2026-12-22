//  operations.cpp  --------------------------------------------------------------------//

//  Copyright 2002-2009, 2014 Beman Dawes
//  Copyright 2001 Dietmar Kuehl
//  Copyright 2018-2026 Andrey Semashev

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  See library home page at http://www.boost.org/libs/filesystem

//--------------------------------------------------------------------------------------//

#include "platform_config.hpp"

#include <boost/filesystem/config.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/file_status.hpp>
#include <boost/filesystem/exception.hpp>
#include <boost/filesystem/directory.hpp>
#include <boost/system/error_code.hpp>
#include <boost/assert.hpp>
#include <utility>

#if defined(BOOST_FILESYSTEM_POSIX_API)
#include "posix/common.hpp"
#else
#include "windows/common.hpp"
#endif

#include "error_handling.hpp"

#include <boost/filesystem/detail/header.hpp> // must be the last #include

namespace boost {
namespace filesystem {
namespace detail {

//--------------------------------------------------------------------------------------//
//                                                                                      //
//                operations functions declared in operations.hpp                       //
//                                                                                      //
//--------------------------------------------------------------------------------------//

BOOST_FILESYSTEM_DECL
path absolute_v3(path const& p, path const& base, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (p.is_absolute())
        return p;

    //  recursively calling absolute is sub-optimal, but is sure and simple
    path abs_base = base;
    if (!base.is_absolute())
    {
        path cur_path = detail::current_path(ec);
        if (ec && *ec)
        {
        return_empty_path:
            return path();
        }

        if (BOOST_UNLIKELY(!cur_path.is_absolute()))
        {
            system::error_code local_ec = system::errc::make_error_code(system::errc::invalid_argument);
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::absolute", p, base, local_ec));

            *ec = local_ec;
            goto return_empty_path;
        }

        abs_base = detail::absolute_v3(base, cur_path, ec);
        if (ec && *ec)
            goto return_empty_path;
    }

    if (p.empty())
        return abs_base;

    path res;
    if (p.has_root_name())
        res = p.root_name();
    else
        res = abs_base.root_name();

    if (p.has_root_directory())
    {
        res.concat(p.root_directory());
    }
    else
    {
        res.concat(abs_base.root_directory());
        path_algorithms::append_v4(res, abs_base.relative_path());
    }

    path p_relative_path(p.relative_path());
    if (!p_relative_path.empty())
        path_algorithms::append_v4(res, p_relative_path);

    return res;
}

BOOST_FILESYSTEM_DECL
path absolute_v4(path const& p, path const& base, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (p.is_absolute())
        return p;

    path abs_base = base;
    if (!base.is_absolute())
    {
        path cur_path = detail::current_path(ec);
        if (ec && *ec)
        {
        return_empty_path:
            return path();
        }

        if (BOOST_UNLIKELY(!cur_path.is_absolute()))
        {
            system::error_code local_ec = system::errc::make_error_code(system::errc::invalid_argument);
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::absolute", p, base, local_ec));

            *ec = local_ec;
            goto return_empty_path;
        }

        abs_base = detail::absolute_v4(base, cur_path, ec);
        if (ec && *ec)
            goto return_empty_path;
    }

    path res;
    if (p.has_root_name())
        res = p.root_name();
    else
        res = abs_base.root_name();

    if (p.has_root_directory())
    {
        res.concat(p.root_directory());
    }
    else
    {
        res.concat(abs_base.root_directory());
        path_algorithms::append_v4(res, abs_base.relative_path());
    }

    path_algorithms::append_v4(res, p.relative_path());

    return res;
}

BOOST_FILESYSTEM_DECL
void copy(path const& from, path const& to, copy_options options, system::error_code* ec)
{
    BOOST_ASSERT((((options & copy_options::overwrite_existing) != copy_options::none) +
        ((options & copy_options::skip_existing) != copy_options::none) +
        ((options & copy_options::update_existing) != copy_options::none)) <= 1);

    BOOST_ASSERT((((options & copy_options::copy_symlinks) != copy_options::none) +
        ((options & copy_options::skip_symlinks) != copy_options::none)) <= 1);

    BOOST_ASSERT((((options & copy_options::directories_only) != copy_options::none) +
        ((options & copy_options::create_symlinks) != copy_options::none) +
        ((options & copy_options::create_hard_links) != copy_options::none)) <= 1);

    if (ec)
        ec->clear();

    file_status from_stat;
    if ((options & (copy_options::copy_symlinks | copy_options::skip_symlinks | copy_options::create_symlinks)) != copy_options::none)
    {
        from_stat = detail::symlink_status_impl(from, ec);
    }
    else
    {
        from_stat = detail::status_impl(from, ec);
    }

    if (ec && *ec)
        return;

    if (!exists(from_stat))
    {
        emit_error(BOOST_ERROR_FILE_NOT_FOUND, from, to, ec, "boost::filesystem::copy");
        return;
    }

    if (is_symlink(from_stat))
    {
        if ((options & copy_options::skip_symlinks) != copy_options::none)
            return;

        if ((options & copy_options::copy_symlinks) == copy_options::none)
            goto fail;

        detail::copy_symlink(from, to, ec);
    }
    else if (is_regular_file(from_stat))
    {
        if ((options & copy_options::directories_only) != copy_options::none)
            return;

        if ((options & copy_options::create_symlinks) != copy_options::none)
        {
            const path* pfrom = &from;
            path relative_from;
            if (!from.is_absolute())
            {
                // Try to generate a relative path from the target location to the original file
                path cur_dir = detail::current_path(ec);
                if (ec && *ec)
                    return;
                path abs_from = detail::absolute_v4(path_algorithms::parent_path_v4(from), cur_dir, ec);
                if (ec && *ec)
                    return;
                path abs_to = path_algorithms::parent_path_v4(to);
                if (!abs_to.is_absolute())
                {
                    abs_to = detail::absolute_v4(abs_to, cur_dir, ec);
                    if (ec && *ec)
                        return;
                }
                relative_from = detail::relative(abs_from, abs_to, ec);
                if (ec && *ec)
                    return;
                if (path_algorithms::compare_v4(relative_from, dot_path()) != 0)
                    path_algorithms::append_v4(relative_from, path_algorithms::filename_v4(from));
                else
                    relative_from = path_algorithms::filename_v4(from);
                pfrom = &relative_from;
            }
            detail::create_symlink(*pfrom, to, ec);
            return;
        }

        if ((options & copy_options::create_hard_links) != copy_options::none)
        {
            detail::create_hard_link(from, to, ec);
            return;
        }

        system::error_code local_ec;
        file_status to_stat;
        if ((options & (copy_options::skip_symlinks | copy_options::create_symlinks)) != copy_options::none)
        {
            to_stat = detail::symlink_status_impl(to, &local_ec);
        }
        else
        {
            to_stat = detail::status_impl(to, &local_ec);
        }

        // Note: local_ec may be set by (symlink_)status() even in some non-fatal situations, e.g. when the file does not exist.
        //       OTOH, when it returns status_error, then a real error have happened and it must have set local_ec.
        if (to_stat.type() == filesystem::status_error)
        {
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::copy", from, to, local_ec));
            *ec = local_ec;
            return;
        }

        if (is_directory(to_stat))
        {
            path target(to);
            path_algorithms::append_v4(target, path_algorithms::filename_v4(from));
            detail::copy_file(from, target, options, ec);
        }
        else
            detail::copy_file(from, to, options, ec);
    }
    else if (is_directory(from_stat))
    {
        system::error_code local_ec;
        if ((options & copy_options::create_symlinks) != copy_options::none)
        {
            local_ec = make_error_code(system::errc::is_a_directory);
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::copy", from, to, local_ec));
            *ec = local_ec;
            return;
        }

        file_status to_stat;
        if ((options & (copy_options::skip_symlinks | copy_options::create_symlinks)) != copy_options::none)
        {
            to_stat = detail::symlink_status_impl(to, &local_ec);
        }
        else
        {
            to_stat = detail::status_impl(to, &local_ec);
        }

        // Note: ec may be set by (symlink_)status() even in some non-fatal situations, e.g. when the file does not exist.
        //       OTOH, when it returns status_error, then a real error have happened and it must have set local_ec.
        if (to_stat.type() == filesystem::status_error)
        {
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::copy", from, to, local_ec));
            *ec = local_ec;
            return;
        }

        if (!exists(to_stat))
        {
            detail::create_directory(to, &from, ec);
            if (ec && *ec)
                return;
        }

        if ((options & copy_options::recursive) != copy_options::none || options == copy_options::none)
        {
            filesystem::directory_iterator itr;
            detail::directory_iterator_construct(itr, from, directory_options::none, nullptr, ec);
            if (ec && *ec)
                return;

            const filesystem::directory_iterator end_dit;
            while (itr != end_dit)
            {
                path const& p = itr->path();
                {
                    path target(to);
                    path_algorithms::append_v4(target, path_algorithms::filename_v4(p));
                    // Set _detail_recursing flag so that we don't recurse more than for one level deeper into the directory if options are copy_options::none
                    detail::copy(p, target, options | copy_options::_detail_recursing, ec);
                }
                if (ec && *ec)
                    return;

                detail::directory_iterator_increment(itr, ec);
                if (ec && *ec)
                    return;
            }
        }
    }
    else
    {
    fail:
        emit_error(BOOST_ERROR_NOT_SUPPORTED, from, to, ec, "boost::filesystem::copy");
    }
}

BOOST_FILESYSTEM_DECL
void copy_symlink(path const& existing_symlink, path const& new_symlink, system::error_code* ec)
{
    path p(read_symlink(existing_symlink, ec));
    if (ec && *ec)
        return;
    create_symlink(p, new_symlink, ec);
}

BOOST_FILESYSTEM_DECL
bool create_directories(path const& p, system::error_code* ec)
{
    if (p.empty())
    {
        if (!ec)
        {
            BOOST_FILESYSTEM_THROW(filesystem_error(
                "boost::filesystem::create_directories", p,
                system::errc::make_error_code(system::errc::invalid_argument)));
        }
        ec->assign(system::errc::invalid_argument, system::generic_category());
        return false;
    }

    if (ec)
        ec->clear();

    path::const_iterator e(p.end()), it(e);
    path parent(p);
    path const& dot_p = dot_path();
    path const& dot_dot_p = dot_dot_path();
    system::error_code local_ec;

    // Find the initial part of the path that exists
    for (path fname = path_algorithms::filename_v4(parent); parent.has_relative_path(); fname = path_algorithms::filename_v4(parent))
    {
        if (!fname.empty() && path_algorithms::compare_v4(fname, dot_p) != 0 && path_algorithms::compare_v4(fname, dot_dot_p) != 0)
        {
            file_status existing_status = detail::status_impl(parent, &local_ec);

            if (existing_status.type() == directory_file)
            {
                break;
            }
            else if (BOOST_UNLIKELY(existing_status.type() == status_error))
            {
                if (!ec)
                    BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::create_directories", p, parent, local_ec));
                *ec = local_ec;
                return false;
            }
        }

        path_algorithms::decrement_v4(it);
        parent.remove_filename_and_trailing_separators();
    }

    // Create missing directories
    bool created = false;
    for (; it != e; path_algorithms::increment_v4(it))
    {
        path const& fname = *it;
        path_algorithms::append_v4(parent, fname);
        if (!fname.empty() && path_algorithms::compare_v4(fname, dot_p) != 0 && path_algorithms::compare_v4(fname, dot_dot_p) != 0)
        {
            created = detail::create_directory(parent, nullptr, &local_ec);
            if (BOOST_UNLIKELY(!!local_ec))
            {
                if (!ec)
                    BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::create_directories", p, parent, local_ec));
                *ec = local_ec;
                return false;
            }
        }
    }

    return created;
}

BOOST_FILESYSTEM_DECL
path initial_path(system::error_code* ec)
{
    static path init_path;
    if (init_path.empty())
        init_path = current_path(ec);
    else if (ec)
        ec->clear();
    return init_path;
}

BOOST_FILESYSTEM_DECL
path relative(path const& p, path const& base, system::error_code* ec)
{
    if (ec)
        ec->clear();

    system::error_code local_ec;
    path cur_path;
    if (!p.is_absolute() || !base.is_absolute())
    {
        cur_path = detail::current_path(&local_ec);
        if (BOOST_UNLIKELY(!!local_ec))
        {
        fail_local_ec:
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::relative", p, base, local_ec));

            *ec = local_ec;
            return path();
        }
    }

    path wc_base(detail::weakly_canonical_v4(base, cur_path, &local_ec));
    if (BOOST_UNLIKELY(!!local_ec))
        goto fail_local_ec;
    path wc_p(detail::weakly_canonical_v4(p, cur_path, &local_ec));
    if (BOOST_UNLIKELY(!!local_ec))
        goto fail_local_ec;
    return path_algorithms::lexically_relative_v4(wc_p, wc_base);
}

BOOST_FILESYSTEM_DECL
file_status status(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    return detail::status_impl(p, ec);
}

BOOST_FILESYSTEM_DECL
file_status symlink_status(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    return detail::symlink_status_impl(p, ec);
}

BOOST_FILESYSTEM_DECL
path canonical_v3(path const& p, path const& base, system::error_code* ec)
{
    path source(detail::absolute_v3(p, base, ec));
    if (ec && BOOST_UNLIKELY(!!*ec))
        return path();

    return detail::canonical_impl(std::move(source), ec);
}

BOOST_FILESYSTEM_DECL
path canonical_v4(path const& p, path const& base, system::error_code* ec)
{
    path source(detail::absolute_v4(p, base, ec));
    if (ec && BOOST_UNLIKELY(!!*ec))
        return path();

    return detail::canonical_impl(std::move(source), ec);
}

BOOST_FILESYSTEM_DECL
path weakly_canonical_v3(path const& p, path const& base, system::error_code* ec)
{
    path source(detail::absolute_v3(p, base, ec));
    if (ec && BOOST_UNLIKELY(!!*ec))
    {
    return_empty_path:
        return path();
    }

    detail::weakly_canonical_split_result split = detail::weakly_canonical_split(source, ec);
    if (ec && BOOST_UNLIKELY(!!*ec))
        goto return_empty_path;

    system::error_code local_ec;
    split.head = detail::canonical_v3(split.head, base, &local_ec);
    if (BOOST_UNLIKELY(!!local_ec))
    {
        if (!ec)
            BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::weakly_canonical", split.head, local_ec));

        *ec = local_ec;
        goto return_empty_path;
    }

    if (BOOST_LIKELY(!split.tail.empty()))
    {
        path_algorithms::append_v4(split.head, split.tail);

        // optimization: only normalize if tail had dot or dot-dot element
        if (split.tail_has_dots)
            split.head = path_algorithms::lexically_normal_v4(split.head);
    }

    return split.head;
}

BOOST_FILESYSTEM_DECL
path weakly_canonical_v4(path const& p, path const& base, system::error_code* ec)
{
    path source(detail::absolute_v4(p, base, ec));
    if (ec && BOOST_UNLIKELY(!!*ec))
    {
    return_empty_path:
        return path();
    }

    detail::weakly_canonical_split_result split = detail::weakly_canonical_split(source, ec);
    if (ec && BOOST_UNLIKELY(!!*ec))
        goto return_empty_path;

    system::error_code local_ec;
    split.head = detail::canonical_v4(split.head, base, &local_ec);
    if (BOOST_UNLIKELY(!!local_ec))
    {
        if (!ec)
            BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::weakly_canonical", split.head, local_ec));

        *ec = local_ec;
        goto return_empty_path;
    }

    if (BOOST_LIKELY(!split.tail.empty()))
    {
        path_algorithms::append_v4(split.head, split.tail);

        // optimization: only normalize if tail had dot or dot-dot element
        if (split.tail_has_dots)
            split.head = path_algorithms::lexically_normal_v4(split.head);
    }

    return split.head;
}

} // namespace detail
} // namespace filesystem
} // namespace boost

#include <boost/filesystem/detail/footer.hpp>
