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

#include <cwchar>
#include <cstddef>
#include <cerrno>
#include <limits>
#include <new>     // std::bad_alloc
#include <string>
#include <utility> // std::move
#include <windows.h>
#include <boost/assert.hpp>
#include <boost/system/error_code.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <boost/winapi/basic_types.hpp> // NTSTATUS_

#include "common.hpp"

#include "../atomic_tools.hpp"
#include "../error_handling.hpp"
#include "../private_config.hpp"

#include <boost/filesystem/detail/header.hpp> // must be the last #include

namespace boost {
namespace filesystem {
namespace detail {

namespace {

inline void* get_dir_itr_imp_extra_data(dir_itr_imp* imp) noexcept
{
    BOOST_CONSTEXPR_OR_CONST std::size_t extra_data_offset = (sizeof(dir_itr_imp) + dir_itr_imp_extra_data_alignment - 1u) & ~(dir_itr_imp_extra_data_alignment - 1u);
    return reinterpret_cast< unsigned char* >(imp) + extra_data_offset;
}

inline void set_file_statuses
(
    DWORD attrs,
    const ULONG* reparse_point_tag,
    filesystem::path const& filename,
    filesystem::file_status& sf,
    filesystem::file_status& symlink_sf
)
{
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
    {
        // Reparse points are complex, so don't try to resolve them here; instead just mark
        // them as status_error which causes directory_entry caching to call status()
        // and symlink_status() which do handle reparse points fully
        if (reparse_point_tag)
        {
            // If we have a reparse point tag we can at least populate the symlink status,
            // consistent with symlink_status() behavior
            symlink_sf.type(is_reparse_point_tag_a_symlink(*reparse_point_tag) ? filesystem::symlink_file : filesystem::reparse_file);
            symlink_sf.permissions(make_permissions(filename, attrs));
        }
        else
        {
            symlink_sf.type(filesystem::status_error);
        }

        sf.type(filesystem::status_error);
    }
    else
    {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u)
        {
            sf.type(filesystem::directory_file);
            symlink_sf.type(filesystem::directory_file);
        }
        else
        {
            sf.type(filesystem::regular_file);
            symlink_sf.type(filesystem::regular_file);
        }

        sf.permissions(make_permissions(filename, attrs));
        symlink_sf.permissions(sf.permissions());
    }
}

/*!
 * \brief `FILE_DIRECTORY_INFORMATION` definition from Windows DDK. Used by `NtQueryDirectoryFile`, supported since Windows NT 4.0 (probably).
 *
 * Note: Not provided by <windows.h> on any supported compiler (MinGW-w64 defines it in <winternl.h>
 *       but the Windows SDK doesn't), so it has to be defined here.
 */
struct file_directory_information
{
    ULONG NextEntryOffset;
    ULONG FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG FileAttributes;
    ULONG FileNameLength;
    WCHAR FileName[1];
};

//! Indicates format of the extra data in the directory iterator
enum extra_data_format
{
    file_directory_information_format,
    file_id_both_dir_info_format,
    file_full_dir_info_format,
    file_id_extd_dir_info_format
};

//! Indicates extra data format that should be used by directory iterator by default
BOOST_INLINE_VARIABLE extra_data_format g_extra_data_format = file_directory_information_format;

/*!
 * \brief Extra buffer size for GetFileInformationByHandleEx-based or NtQueryDirectoryFile-based directory iterator.
 *
 * Must be large enough to accommodate at least one FILE_DIRECTORY_INFORMATION or *_DIR_INFO struct and one filename.
 * NTFS, VFAT, exFAT and ReFS support filenames up to 255 UTF-16/UCS-2 characters. (For ReFS, there is no information
 * on the on-disk format, and it is possible that it supports longer filenames, up to 32768 UTF-16/UCS-2 characters.)
 * The buffer cannot be larger than 64k, otherwise up to Windows 8.1, NtQueryDirectoryFile and GetFileInformationByHandleEx
 * fail with ERROR_INVALID_PARAMETER when trying to retrieve filenames from a network share.
 */
BOOST_INLINE_VARIABLE BOOST_CONSTEXPR_OR_CONST std::size_t dir_itr_extra_size = 65536u;

//! Returns \c true if the error code indicates that the OS or the filesystem does not support a particular directory info class
inline bool is_dir_info_class_not_supported(DWORD error)
{
    // Some mounted filesystems may not support FILE_ID_128 identifiers, which will cause
    // GetFileInformationByHandleEx(FileIdExtdDirectoryRestartInfo) return ERROR_INVALID_PARAMETER,
    // even though in general the operation is supported by the kernel. SMBv1 returns a special error
    // code ERROR_INVALID_LEVEL in this case.
    //
    // Some other filesystems also don't implement other info classes and return ERROR_INVALID_PARAMETER
    // (e.g. see https://github.com/boostorg/filesystem/issues/266), ERROR_GEN_FAILURE, ERROR_INVALID_FUNCTION
    // or ERROR_INTERNAL_ERROR (https://github.com/boostorg/filesystem/issues/286). Treat these error codes
    // as "non-permanent", even though ERROR_INVALID_PARAMETER is also returned if GetFileInformationByHandleEx
    // in general does not support a certain info class. Worst case, we will make extra syscalls on directory
    // iterator construction.
    //
    // Also note that Wine returns ERROR_CALL_NOT_IMPLEMENTED for unimplemented info classes, and
    // up until 7.21 it didn't implement FileIdExtdDirectoryRestartInfo and FileFullDirectoryRestartInfo.
    // (https://bugs.winehq.org/show_bug.cgi?id=53590)
    //
    // NTE_BAD_SIGNATURE (0x80090006) is returned from GetFileInformationByHandleEx(FileIdExtdDirectoryInformation)
    // for a Samba 3.0.2 share, when RequireSecuritySignature is set to 1 on the Windows Server 2019 client
    // (https://github.com/boostorg/filesystem/issues/334). FileBothDirectoryInformation succeeds in this case.
    // This doesn't reproduce with Samba 4.19 server and Windows 10 client, so this may be a bug in either
    // the client or the server.
    return error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_PARAMETER ||
        error == ERROR_INVALID_LEVEL || error == ERROR_CALL_NOT_IMPLEMENTED ||
        error == ERROR_GEN_FAILURE || error == ERROR_INVALID_FUNCTION ||
        error == ERROR_INTERNAL_ERROR || error == static_cast< DWORD >(NTE_BAD_SIGNATURE);
}

} // namespace

system::error_code dir_itr_close(dir_itr_imp& imp) noexcept
{
    imp.extra_data_format = 0u;
    imp.current_offset = 0u;

    if (imp.handle != nullptr)
    {
        if (BOOST_LIKELY(imp.close_handle))
            ::CloseHandle(imp.handle);
        imp.handle = nullptr;
    }

    return system::error_code();
}

system::error_code dir_itr_increment(dir_itr_imp& imp, filesystem::path& filename, filesystem::file_status& sf, filesystem::file_status& symlink_sf)
{
    void* extra_data = get_dir_itr_imp_extra_data(&imp);
    const void* current_data = static_cast< const unsigned char* >(extra_data) + imp.current_offset;
    switch (imp.extra_data_format)
    {
    case file_id_extd_dir_info_format:
        {
            const FILE_ID_EXTD_DIR_INFO* data = static_cast< const FILE_ID_EXTD_DIR_INFO* >(current_data);
            if (data->NextEntryOffset == 0u)
            {
                if (!::GetFileInformationByHandleEx(imp.handle, FileIdExtdDirectoryInfo, extra_data, dir_itr_extra_size))
                {
                    DWORD error = ::GetLastError();

                    dir_itr_close(imp);
                    if (error == ERROR_NO_MORE_FILES)
                        goto done;

                    return system::error_code(error, system::system_category());
                }

                imp.current_offset = 0u;
                data = static_cast< const FILE_ID_EXTD_DIR_INFO* >(extra_data);
            }
            else
            {
                imp.current_offset += data->NextEntryOffset;
                data = reinterpret_cast< const FILE_ID_EXTD_DIR_INFO* >(static_cast< const unsigned char* >(current_data) + data->NextEntryOffset);
            }

            filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));
            set_file_statuses(data->FileAttributes, &data->ReparsePointTag, filename, sf, symlink_sf);
        }
        break;

    case file_full_dir_info_format:
        {
            const FILE_FULL_DIR_INFO* data = static_cast< const FILE_FULL_DIR_INFO* >(current_data);
            if (data->NextEntryOffset == 0u)
            {
                if (!::GetFileInformationByHandleEx(imp.handle, FileFullDirectoryInfo, extra_data, dir_itr_extra_size))
                {
                    DWORD error = ::GetLastError();

                    dir_itr_close(imp);
                    if (error == ERROR_NO_MORE_FILES)
                        goto done;

                    return system::error_code(error, system::system_category());
                }

                imp.current_offset = 0u;
                data = static_cast< const FILE_FULL_DIR_INFO* >(extra_data);
            }
            else
            {
                imp.current_offset += data->NextEntryOffset;
                data = reinterpret_cast< const FILE_FULL_DIR_INFO* >(static_cast< const unsigned char* >(current_data) + data->NextEntryOffset);
            }

            filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));
            set_file_statuses(data->FileAttributes, nullptr, filename, sf, symlink_sf);
        }
        break;

    case file_id_both_dir_info_format:
        {
            const FILE_ID_BOTH_DIR_INFO* data = static_cast< const FILE_ID_BOTH_DIR_INFO* >(current_data);
            if (data->NextEntryOffset == 0u)
            {
                if (!::GetFileInformationByHandleEx(imp.handle, FileIdBothDirectoryInfo, extra_data, dir_itr_extra_size))
                {
                    DWORD error = ::GetLastError();

                    dir_itr_close(imp);
                    if (error == ERROR_NO_MORE_FILES)
                        goto done;

                    return system::error_code(error, system::system_category());
                }

                imp.current_offset = 0u;
                data = static_cast< const FILE_ID_BOTH_DIR_INFO* >(extra_data);
            }
            else
            {
                imp.current_offset += data->NextEntryOffset;
                data = reinterpret_cast< const FILE_ID_BOTH_DIR_INFO* >(static_cast< const unsigned char* >(current_data) + data->NextEntryOffset);
            }

            filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));
            set_file_statuses(data->FileAttributes, nullptr, filename, sf, symlink_sf);
        }
        break;

    default:
        {
            const file_directory_information* data = static_cast< const file_directory_information* >(current_data);
            if (data->NextEntryOffset == 0u)
            {
                io_status_block iosb;
                boost::winapi::NTSTATUS_ status = filesystem::detail::atomic_load_relaxed(nt_query_directory_file_api)
                (
                    imp.handle,
                    nullptr, // Event
                    nullptr, // ApcRoutine
                    nullptr, // ApcContext
                    &iosb,
                    extra_data,
                    dir_itr_extra_size,
                    file_directory_information_class,
                    FALSE, // ReturnSingleEntry
                    nullptr, // FileName
                    FALSE // RestartScan
                );

                if (!NT_SUCCESS(status))
                {
                    dir_itr_close(imp);
                    if (BOOST_NTSTATUS_EQ(status, STATUS_NO_MORE_FILES))
                        goto done;

                    return system::error_code(translate_ntstatus(status), system::system_category());
                }

                imp.current_offset = 0u;
                data = static_cast< const file_directory_information* >(extra_data);
            }
            else
            {
                imp.current_offset += data->NextEntryOffset;
                data = reinterpret_cast< const file_directory_information* >(static_cast< const unsigned char* >(current_data) + data->NextEntryOffset);
            }

            filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));
            set_file_statuses(data->FileAttributes, nullptr, filename, sf, symlink_sf);
        }
        break;
    }

done:
    return system::error_code();
}

system::error_code dir_itr_create
(
    boost::intrusive_ptr< detail::dir_itr_imp >& imp,
    filesystem::path const& dir,
    directory_options opts,
    directory_iterator_params* params,
    filesystem::path& first_filename,
    filesystem::file_status& sf,
    filesystem::file_status& symlink_sf
)
{
    boost::intrusive_ptr< detail::dir_itr_imp > pimpl(new (dir_itr_extra_size) detail::dir_itr_imp());
    if (BOOST_UNLIKELY(!pimpl))
        return make_error_code(system::errc::not_enough_memory);

    unique_handle h;
    HANDLE iterator_handle;
    bool close_handle = true;
    if (params != nullptr && params->dir_handle != INVALID_HANDLE_VALUE)
    {
        // Operate on externally provided handle, which must be a directory handle
        iterator_handle = params->dir_handle;
        close_handle = params->close_handle;
    }
    else
    {
        DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
        if ((opts & directory_options::_detail_no_follow) != directory_options::none)
            flags |= FILE_FLAG_OPEN_REPARSE_POINT;

        h = create_file_handle(dir, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags);
        if (BOOST_UNLIKELY(!h))
        {
        return_last_error:
            DWORD error = ::GetLastError();
            return system::error_code(error, system::system_category());
        }

        iterator_handle = h.get();

        FILE_ATTRIBUTE_TAG_INFO info;
        BOOL res = ::GetFileInformationByHandleEx(iterator_handle, FileAttributeTagInfo, &info, sizeof(info));
        if (BOOST_LIKELY(!!res))
        {
            if (BOOST_UNLIKELY((info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u))
                return make_error_code(system::errc::not_a_directory);

            if ((opts & directory_options::_detail_no_follow) != directory_options::none)
            {
                if ((info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u && is_reparse_point_tag_a_symlink(info.ReparseTag))
                    return make_error_code(system::errc::too_many_symbolic_link_levels);
            }
        }
        else
        {
            // On FAT/exFAT filesystems requesting FILE_ATTRIBUTE_TAG_INFO returns ERROR_INVALID_PARAMETER. See the comment in symlink_status.
            DWORD error = ::GetLastError();
            if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED)
                return system::error_code(error, system::system_category());

            BY_HANDLE_FILE_INFORMATION legacy_info;
            res = ::GetFileInformationByHandle(iterator_handle, &legacy_info);
            if (BOOST_UNLIKELY(!res))
                goto return_last_error;

            if (BOOST_UNLIKELY((legacy_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u))
                return make_error_code(system::errc::not_a_directory);

            if ((opts & directory_options::_detail_no_follow) != directory_options::none && (legacy_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
            {
                system::error_code ec;
                const ULONG reparse_point_tag = detail::get_reparse_point_tag_ioctl(iterator_handle, dir, &ec);
                if (BOOST_UNLIKELY(!!ec))
                    return ec;

                if (detail::is_reparse_point_tag_a_symlink(reparse_point_tag))
                    return make_error_code(system::errc::too_many_symbolic_link_levels);
            }
        }
    }

    void* extra_data = get_dir_itr_imp_extra_data(pimpl.get());
    switch (filesystem::detail::atomic_load_relaxed(g_extra_data_format))
    {
    case file_id_extd_dir_info_format:
        {
            if (!::GetFileInformationByHandleEx(iterator_handle, FileIdExtdDirectoryRestartInfo, extra_data, dir_itr_extra_size))
            {
                DWORD error = ::GetLastError();

                if (is_dir_info_class_not_supported(error))
                {
                    // Fall back to file_full_dir_info_format.
                    if (error == ERROR_NOT_SUPPORTED || error == ERROR_CALL_NOT_IMPLEMENTED)
                        filesystem::detail::atomic_store_relaxed(g_extra_data_format, file_full_dir_info_format);
                    goto fallback_to_file_full_dir_info_format;
                }

                if (error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND)
                    goto done;

                return system::error_code(error, system::system_category());
            }

            pimpl->extra_data_format = file_id_extd_dir_info_format;

            const FILE_ID_EXTD_DIR_INFO* data = static_cast< const FILE_ID_EXTD_DIR_INFO* >(extra_data);
            first_filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));

            set_file_statuses(data->FileAttributes, &data->ReparsePointTag, first_filename, sf, symlink_sf);
        }
        break;

    case file_full_dir_info_format:
    fallback_to_file_full_dir_info_format:
        {
            if (!::GetFileInformationByHandleEx(iterator_handle, FileFullDirectoryRestartInfo, extra_data, dir_itr_extra_size))
            {
                DWORD error = ::GetLastError();

                if (is_dir_info_class_not_supported(error))
                {
                    // Fall back to file_id_both_dir_info
                    if (error == ERROR_NOT_SUPPORTED || error == ERROR_CALL_NOT_IMPLEMENTED)
                        filesystem::detail::atomic_store_relaxed(g_extra_data_format, file_id_both_dir_info_format);
                    goto fallback_to_file_id_both_dir_info_format;
                }

                if (error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND)
                    goto done;

                return system::error_code(error, system::system_category());
            }

            pimpl->extra_data_format = file_full_dir_info_format;

            const FILE_FULL_DIR_INFO* data = static_cast< const FILE_FULL_DIR_INFO* >(extra_data);
            first_filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));

            set_file_statuses(data->FileAttributes, nullptr, first_filename, sf, symlink_sf);
        }
        break;

    case file_id_both_dir_info_format:
    fallback_to_file_id_both_dir_info_format:
        {
            if (!::GetFileInformationByHandleEx(iterator_handle, FileIdBothDirectoryRestartInfo, extra_data, dir_itr_extra_size))
            {
                DWORD error = ::GetLastError();

                if (is_dir_info_class_not_supported(error))
                {
                    // Fall back to file_directory_information
                    if (error == ERROR_NOT_SUPPORTED || error == ERROR_CALL_NOT_IMPLEMENTED)
                        filesystem::detail::atomic_store_relaxed(g_extra_data_format, file_directory_information_format);
                    goto fallback_to_file_directory_information_format;
                }

                if (error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND)
                    goto done;

                return system::error_code(error, system::system_category());
            }

            pimpl->extra_data_format = file_id_both_dir_info_format;

            const FILE_ID_BOTH_DIR_INFO* data = static_cast< const FILE_ID_BOTH_DIR_INFO* >(extra_data);
            first_filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));

            set_file_statuses(data->FileAttributes, nullptr, first_filename, sf, symlink_sf);
        }
        break;

    default:
    fallback_to_file_directory_information_format:
        {
            NtQueryDirectoryFile_t* nt_query_directory_file = filesystem::detail::atomic_load_relaxed(boost::filesystem::detail::nt_query_directory_file_api);
            if (BOOST_UNLIKELY(!nt_query_directory_file))
                return system::error_code(BOOST_ERROR_NOT_SUPPORTED, system::system_category());

            io_status_block iosb;
            boost::winapi::NTSTATUS_ status = nt_query_directory_file
            (
                iterator_handle,
                nullptr, // Event
                nullptr, // ApcRoutine
                nullptr, // ApcContext
                &iosb,
                extra_data,
                dir_itr_extra_size,
                file_directory_information_class,
                FALSE, // ReturnSingleEntry
                nullptr, // FileName
                TRUE // RestartScan
            );

            if (!NT_SUCCESS(status))
            {
                // Note: an empty root directory has no "." or ".." entries, so this
                // causes a ERROR_FILE_NOT_FOUND error returned from FindFirstFileW
                // (which is presumably equivalent to STATUS_NO_SUCH_FILE) which we
                // do not consider an error. It is treated as eof instead.
                if (BOOST_NTSTATUS_EQ(status, STATUS_NO_MORE_FILES) || BOOST_NTSTATUS_EQ(status, STATUS_NO_SUCH_FILE))
                    goto done;

                return system::error_code(translate_ntstatus(status), system::system_category());
            }

            pimpl->extra_data_format = file_directory_information_format;

            const file_directory_information* data = static_cast< const file_directory_information* >(extra_data);
            first_filename.assign(data->FileName, data->FileName + data->FileNameLength / sizeof(WCHAR));

            set_file_statuses(data->FileAttributes, nullptr, first_filename, sf, symlink_sf);
        }
        break;
    }

    pimpl->handle = iterator_handle;
    h.release();
    pimpl->close_handle = close_handle;

done:
    imp.swap(pimpl);
    return system::error_code();
}

//! Tests if the directory is empty
bool is_empty_directory(unique_handle&& h, path const& p, system::error_code* ec)
{
    filesystem::directory_iterator itr;
    filesystem::detail::directory_iterator_params params{ h.get(), false };
    filesystem::detail::directory_iterator_construct(itr, p, directory_options::none, &params, ec);
    return itr == filesystem::directory_iterator();
}

//! Initializes directory iterator implementation
void init_directory_iterator_impl() noexcept
{
    // Enable the latest format we support. It will get downgraded, if needed, as we attempt
    // to create the directory iterator the first time.
    filesystem::detail::atomic_store_relaxed(g_extra_data_format, file_id_extd_dir_info_format);
}

//! Attempts to descend into a directory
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

        unique_handle direntry_handle;

        // If we are not recursing into symlinks, we are going to have to know if the
        // stack top is a symlink, so get symlink_status and verify no error occurred.
        if ((imp->m_options & directory_options::follow_directory_symlink) == directory_options::none ||
            (imp->m_options & directory_options::skip_dangling_symlinks) != directory_options::none)
        {
            directory_iterator const& dir_it = imp->m_stack.back();
            if (!filesystem::type_present(dir_it->m_symlink_status))
            {

                boost::winapi::NTSTATUS_ status = nt_create_file_handle_at
                (
                    direntry_handle,
                    static_cast< HANDLE >(dir_it.m_imp->handle),
                    detail::path_algorithms::filename_v4(dir_it->path()),
                    0u, // FileAttributes
                    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    FILE_OPEN,
                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT | FILE_OPEN_REPARSE_POINT
                );

                if (NT_SUCCESS(status))
                {
                    dir_it->m_symlink_status = detail::status_by_handle(direntry_handle.get(), dir_it->path(), &ec);
                }
                else if (BOOST_NTSTATUS_EQ(status, STATUS_NOT_IMPLEMENTED))
                {
                    dir_it->m_symlink_status = detail::symlink_status_impl(dir_it->path(), &ec);
                }
                else
                {
                    if (!not_found_ntstatus(status))
                        ec.assign(translate_ntstatus(status), system::system_category());

                    return result;
                }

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

            if (!!direntry_handle && symlink_ft == symlink_file)
            {
                // Close the symlink to reopen the target file below
                direntry_handle.reset();
            }

            if (!direntry_handle)
            {
                boost::winapi::NTSTATUS_ status = nt_create_file_handle_at
                (
                    direntry_handle,
                    static_cast< HANDLE >(dir_it.m_imp->handle),
                    detail::path_algorithms::filename_v4(dir_it->path()),
                    0u, // FileAttributes
                    FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    FILE_OPEN,
                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT
                );

                if (NT_SUCCESS(status))
                {
                    goto get_file_type_by_handle;
                }
                else if (BOOST_NTSTATUS_EQ(status, STATUS_NOT_IMPLEMENTED))
                {
                    dir_it->m_status = detail::status(dir_it->path(), &ec);
                    ft = dir_it->m_status.type();
                }
                else
                {
                    ec.assign(translate_ntstatus(status), system::system_category());
                }
            }
            else
            {
            get_file_type_by_handle:
                dir_it->m_status = detail::status_by_handle(direntry_handle.get(), dir_it->path(), &ec);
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


            if (BOOST_UNLIKELY((imp->m_stack.size() - 1u) >= static_cast< std::size_t >((std::numeric_limits< int >::max)())))
            {
                // We cannot let depth to overflow
                ec = make_error_code(system::errc::value_too_large);
                // When depth overflow happens, avoid popping the current directory iterator
                // and attempt to continue iteration on the current depth.
                result = push_directory_result::keep_depth;
                return result;
            }

            detail::directory_iterator_params params;
            params.dir_handle = direntry_handle.get();
            params.close_handle = true;
            directory_iterator next;
            detail::directory_iterator_construct(next, dir_it->path(), imp->m_options, &params, &ec);

            if (BOOST_LIKELY(!ec))
            {
                direntry_handle.release();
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
