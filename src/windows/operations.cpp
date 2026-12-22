//  operations.cpp  --------------------------------------------------------------------//

//  Copyright 2002-2009, 2014 Beman Dawes
//  Copyright 2001 Dietmar Kuehl
//  Copyright 2018-2026 Andrey Semashev

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  See library home page at http://www.boost.org/libs/filesystem

//--------------------------------------------------------------------------------------//

#include "../platform_config.hpp"

#include <boost/predef/os/bsd/open.h>
#include <boost/filesystem/config.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/file_status.hpp>
#include <boost/filesystem/exception.hpp>
#include <boost/filesystem/directory.hpp>
#include <boost/system/error_code.hpp>
#include <boost/winapi/dll.hpp> // get_proc_address, GetModuleHandleW
#include <boost/core/bit.hpp>
#include <boost/cstdint.hpp>
#include <boost/assert.hpp>
#include <new> // std::bad_alloc, std::nothrow
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <cstddef>
#include <cstdlib> // for malloc, free
#include <cstring>
#include <cerrno>
#include <stdio.h> // for rename
#include <cwchar>
#include <io.h>
#include <windows.h>
#include <winnt.h>
#include <winioctl.h> // FSCTL_GET_REPARSE_POINT
#if defined(__MINGW32__)
#include <_mingw.h> // __MINGW64_VERSION_MAJOR/MINOR
#endif

#include "common.hpp"

#include "../atomic_tools.hpp"
#include "../error_handling.hpp"
#include "../private_config.hpp"

#include <boost/filesystem/detail/header.hpp> // must be the last #include

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

namespace boost {
namespace filesystem {
namespace detail {

#if defined(BOOST_FILESYSTEM_WINDOWS_API)
//! Initializes directory iterator implementation. Implemented in directory.cpp.
void init_directory_iterator_impl() noexcept;
#endif // defined(BOOST_FILESYSTEM_WINDOWS_API)

// NtCreateFile and NtQueryDirectoryFile native functions are not exposed through import
// libraries and must be accessed through pointers loaded from ntdll.dll
NtCreateFile_t* nt_create_file_api = nullptr;
NtQueryDirectoryFile_t* nt_query_directory_file_api = nullptr;

namespace {

//--------------------------------------------------------------------------------------//
//                                                                                      //
//                            Windows-specific helpers                                  //
//                                                                                      //
//--------------------------------------------------------------------------------------//

// Note: The following structs are not provided by MinGW-w64 headers in Desktop API family, so we define them locally

//! FILE_BASIC_INFO definition from Windows SDK
struct file_basic_info
{
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    DWORD FileAttributes;
};

//! FILE_DISPOSITION_INFO definition from Windows SDK
struct file_disposition_info
{
    BOOLEAN DeleteFile;
};

//! FILE_DISPOSITION_INFO_EX definition from Windows SDK
struct file_disposition_info_ex
{
    DWORD Flags;
};

// MinGW-w64 WinAPI headers prior to 12.0.0 have a buggy preprocessor condition on _WIN32_WINNT instead of NTDDI_VERSION,
// which effectively hides the FileDispositionInfoEx value of the FILE_INFO_BY_HANDLE_CLASS enum.
#if defined(__MINGW64_VERSION_MAJOR) && (__MINGW64_VERSION_MAJOR < 12)
BOOST_INLINE_VARIABLE constexpr FILE_INFO_BY_HANDLE_CLASS FileDispositionInfoEx = static_cast< FILE_INFO_BY_HANDLE_CLASS >(21);
#endif // defined(__MINGW64_VERSION_MAJOR) && (__MINGW64_VERSION_MAJOR < 12)

#ifndef FILE_DISPOSITION_FLAG_DELETE
#define FILE_DISPOSITION_FLAG_DELETE 0x00000001
#endif
// Available since Windows 10 1709
#ifndef FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
#define FILE_DISPOSITION_FLAG_POSIX_SEMANTICS 0x00000002
#endif
// Available since Windows 10 1809
#ifndef FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
#define FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE 0x00000010
#endif

//  REPARSE_DATA_BUFFER related definitions are found in ntifs.h, which is part of the
//  Windows Device Driver Kit. Since that's inconvenient, the definitions are provided
//  here. See http://msdn.microsoft.com/en-us/library/ms791514.aspx
struct reparse_data_buffer
{
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    union
    {
        /*
         * In SymbolicLink and MountPoint reparse points, there are two names.
         * SubstituteName is the effective replacement path for the reparse point.
         * This is what should be used for path traversal.
         * PrintName is intended for presentation to the user and may omit some
         * elements of the path or be absent entirely.
         *
         * Examples of substitute and print names:
         * mklink /D ldrive c:\
         * SubstituteName: "\??\c:\"
         * PrintName: "c:\"
         *
         * mklink /J ldrive c:\
         * SubstituteName: "\??\C:\"
         * PrintName: "c:\"
         *
         * junction ldrive c:\
         * SubstituteName: "\??\C:\"
         * PrintName: ""
         *
         * box.com mounted cloud storage
         * SubstituteName: "\??\Volume{<UUID>}\"
         * PrintName: ""
         */
        struct
        {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            ULONG Flags;
            WCHAR PathBuffer[1];
        } SymbolicLinkReparseBuffer;
        struct
        {
            USHORT SubstituteNameOffset;
            USHORT SubstituteNameLength;
            USHORT PrintNameOffset;
            USHORT PrintNameLength;
            WCHAR PathBuffer[1];
        } MountPointReparseBuffer;
        struct
        {
            UCHAR DataBuffer[1];
        } GenericReparseBuffer;
    };
};

// Our convenience type for allocating REPARSE_DATA_BUFFER along with sufficient space after it
union reparse_data_buffer_with_storage
{
    reparse_data_buffer rdb;
    unsigned char storage[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
};

//! remove() implementation type
enum remove_impl_type
{
    remove_disp,                           //!< Use FILE_DISPOSITION_INFO
    remove_disp_ex_flag_posix_semantics,   //!< Use FILE_DISPOSITION_INFO_EX with FILE_DISPOSITION_FLAG_POSIX_SEMANTICS
    remove_disp_ex_flag_ignore_readonly    //!< Use FILE_DISPOSITION_INFO_EX with FILE_DISPOSITION_FLAG_POSIX_SEMANTICS | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
};

BOOST_INLINE_VARIABLE remove_impl_type g_remove_impl_type = remove_disp_ex_flag_ignore_readonly;

//! The flag indicates whether OBJ_DONT_REPARSE flag is not supported by the kernel
BOOST_INLINE_VARIABLE bool g_no_obj_dont_reparse = false;

//! Initializes native WinAPI function pointers
BOOST_FILESYSTEM_INIT_FUNC init_winapi_func_ptrs()
{
    // Note: ntdll.dll is always loaded into the process
    boost::winapi::HMODULE_ h = boost::winapi::GetModuleHandleW(L"ntdll.dll");
    if (BOOST_LIKELY(!!h))
    {
        filesystem::detail::atomic_store_relaxed(nt_create_file_api, boost::winapi::get_proc_address<NtCreateFile_t*>(h, "NtCreateFile"));
        filesystem::detail::atomic_store_relaxed(nt_query_directory_file_api, boost::winapi::get_proc_address<NtQueryDirectoryFile_t*>(h, "NtQueryDirectoryFile"));
    }

    init_directory_iterator_impl();

    return BOOST_FILESYSTEM_INITRETSUCCESS_V;
}

#if defined(_MSC_VER)

#if _MSC_VER >= 1400

#pragma section(".CRT$XCL", long, read)
__declspec(allocate(".CRT$XCL")) BOOST_ATTRIBUTE_UNUSED BOOST_FILESYSTEM_ATTRIBUTE_RETAIN
extern const init_func_ptr_t p_init_winapi_func_ptrs = &init_winapi_func_ptrs;

#else // _MSC_VER >= 1400

#if (_MSC_VER >= 1300) // 1300 == VC++ 7.0
#pragma data_seg(push, old_seg)
#endif
#pragma data_seg(".CRT$XCL")
BOOST_ATTRIBUTE_UNUSED BOOST_FILESYSTEM_ATTRIBUTE_RETAIN
extern const init_func_ptr_t p_init_winapi_func_ptrs = &init_winapi_func_ptrs;
#pragma data_seg()
#if (_MSC_VER >= 1300) // 1300 == VC++ 7.0
#pragma data_seg(pop, old_seg)
#endif

#endif // _MSC_VER >= 1400

#if defined(BOOST_FILESYSTEM_NO_ATTRIBUTE_RETAIN)
//! Makes sure the global initializer pointers are referenced and not removed by linker
struct globals_retainer
{
    const init_func_ptr_t* volatile m_p_init_winapi_func_ptrs;

    globals_retainer() { m_p_init_winapi_func_ptrs = &p_init_winapi_func_ptrs; }
};
BOOST_ATTRIBUTE_UNUSED
const globals_retainer g_globals_retainer;
#endif // defined(BOOST_FILESYSTEM_NO_ATTRIBUTE_RETAIN)

#else // defined(_MSC_VER)

//! Invokes WinAPI function pointers initialization
struct winapi_func_ptrs_initializer
{
    winapi_func_ptrs_initializer() { init_winapi_func_ptrs(); }
};

BOOST_FILESYSTEM_INIT_PRIORITY(BOOST_FILESYSTEM_FUNC_PTR_INIT_PRIORITY) BOOST_ATTRIBUTE_UNUSED BOOST_FILESYSTEM_ATTRIBUTE_RETAIN
const winapi_func_ptrs_initializer winapi_func_ptrs_init;

#endif // defined(_MSC_VER)


inline std::wstring wgetenv(const wchar_t* name)
{
    // Note: environment is inherently volatile, as different threads may modify environment variables concurrently with
    // Boost.Filesystem trying to read them. GetEnvironmentVariableW itself is thread-safe, but calling it multiple times
    // may return different values each time, if another thread sets a new value between the calls. We have to use a loop
    // to ensure we actually obtain the value instead of getting just the required size of the buffer for the value.
    std::wstring result;
    while (true)
    {
        const DWORD size = ::GetEnvironmentVariableW(name, &result[0], static_cast< DWORD >(result.size())); // note: result[0] is valid for an empty string
        if (size == 0u)
            return std::wstring();

        // Upon success, GetEnvironmentVariableW returns length not including the terminating zero, which it also writes
        // and which we should remove since std::wstring has its own.
        const bool done = size < result.size();
        result.resize(size);

        if (done)
            break;
    }

    return result;
}

//! Checks if the error code indicates a "file not found error"
inline bool not_found_error(int errval) noexcept
{
    return errval == ERROR_FILE_NOT_FOUND || errval == ERROR_PATH_NOT_FOUND || errval == ERROR_INVALID_NAME // "tools/jam/src/:sys:stat.h", "//foo"
        || errval == ERROR_INVALID_DRIVE                                                                    // USB card reader with no card inserted
        || errval == ERROR_NOT_READY                                                                        // CD/DVD drive with no disc inserted
        || errval == ERROR_INVALID_PARAMETER                                                                // ":sys:stat.h"
        || errval == ERROR_BAD_PATHNAME                                                                     // "//no-host" on Win64
        || errval == ERROR_BAD_NETPATH                                                                      // "//no-host" on Win32
        || errval == ERROR_BAD_NET_NAME;                                                                    // "//no-host/no-share" on Win10 x64
}

// these constants come from inspecting some Microsoft sample code
inline DWORD to_time_t(FILETIME const& ft, std::time_t& t)
{
    uint64_t ut = (static_cast< uint64_t >(ft.dwHighDateTime) << 32u) | ft.dwLowDateTime;
    if (BOOST_UNLIKELY(ut > static_cast< uint64_t >((std::numeric_limits< int64_t >::max)())))
        return ERROR_INVALID_DATA;

    // On Windows, time_t is signed, and negative values are possible since FILETIME epoch is earlier than POSIX epoch
    int64_t st = static_cast< int64_t >(ut) / 10000000 - 11644473600ll;
    if (BOOST_UNLIKELY(st < static_cast< int64_t >((std::numeric_limits< std::time_t >::min)()) ||
        st > static_cast< int64_t >((std::numeric_limits< std::time_t >::max)())))
    {
        return ERROR_INVALID_DATA;
    }

    t = static_cast< std::time_t >(st);
    return 0u;
}

inline DWORD to_FILETIME(std::time_t t, FILETIME& ft)
{
    // On Windows, time_t is signed, and negative values are possible since FILETIME epoch is earlier than POSIX epoch
    int64_t st = static_cast< int64_t >(t);
    if (BOOST_UNLIKELY(st < ((std::numeric_limits< int64_t >::min)() / 10000000 - 11644473600ll) ||
        st > ((std::numeric_limits< int64_t >::max)() / 10000000 - 11644473600ll)))
    {
        return ERROR_INVALID_DATA;
    }

    st = (st + 11644473600ll) * 10000000;
    uint64_t ut = static_cast< uint64_t >(st);
    ft.dwLowDateTime = static_cast< DWORD >(ut);
    ft.dwHighDateTime = static_cast< DWORD >(ut >> 32u);

    return 0u;
}

inline filesystem::file_status process_status_failure(DWORD errval, path const& p, system::error_code* ec)
{
    if (ec)                                            // always report errval, even though some
        ec->assign(errval, system::system_category()); // errval values are not status_errors

    if (not_found_error(errval))
    {
        return filesystem::file_status(filesystem::file_not_found, filesystem::no_perms);
    }
    else if (errval == ERROR_SHARING_VIOLATION)
    {
        return filesystem::file_status(filesystem::type_unknown);
    }

    if (!ec)
        BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::status", p, system::error_code(errval, system::system_category())));

    return filesystem::file_status(filesystem::status_error);
}

inline filesystem::file_status process_status_failure(path const& p, system::error_code* ec)
{
    const DWORD err = ::GetLastError();
    return process_status_failure(err, p, ec);
}

//! remove() by handle implementation
DWORD remove_by_handle(HANDLE handle)
{
    remove_impl_type impl = filesystem::detail::atomic_load_relaxed(g_remove_impl_type);

    DWORD err = 0u;
    switch (impl)
    {
    case remove_disp_ex_flag_ignore_readonly:
        {
            file_disposition_info_ex info;
            info.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
            BOOL res = ::SetFileInformationByHandle(handle, FileDispositionInfoEx, &info, sizeof(info));
            if (BOOST_LIKELY(!!res))
                break;

            err = ::GetLastError();
            if (BOOST_UNLIKELY(err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED || err == ERROR_CALL_NOT_IMPLEMENTED))
            {
                // Downgrade to the older implementation
                impl = remove_disp_ex_flag_posix_semantics;
                filesystem::detail::atomic_store_relaxed(g_remove_impl_type, impl);
            }
            else
            {
                break;
            }
        }
        BOOST_FALLTHROUGH;

    case remove_disp_ex_flag_posix_semantics:
        {
            file_disposition_info_ex info;
            info.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
            BOOL res = ::SetFileInformationByHandle(handle, FileDispositionInfoEx, &info, sizeof(info));
            if (BOOST_LIKELY(!!res))
            {
                err = 0u;
                break;
            }

            err = ::GetLastError();
            if (err == ERROR_ACCESS_DENIED)
            {
                // Check if the file is read-only and reset the attribute
                file_basic_info basic_info;
                res = ::GetFileInformationByHandleEx(handle, FileBasicInfo, &basic_info, sizeof(basic_info));
                if (BOOST_UNLIKELY(!res || (basic_info.FileAttributes & FILE_ATTRIBUTE_READONLY) == 0))
                    break; // return ERROR_ACCESS_DENIED

                basic_info.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;

                res = ::SetFileInformationByHandle(handle, FileBasicInfo, &basic_info, sizeof(basic_info));
                if (BOOST_UNLIKELY(!res))
                {
                    err = ::GetLastError();
                    break;
                }

                // Try to set the flag again
                res = ::SetFileInformationByHandle(handle, FileDispositionInfoEx, &info, sizeof(info));
                if (BOOST_LIKELY(!!res))
                {
                    err = 0u;
                    break;
                }

                err = ::GetLastError();

                // Try to restore the read-only flag
                basic_info.FileAttributes |= FILE_ATTRIBUTE_READONLY;
                ::SetFileInformationByHandle(handle, FileBasicInfo, &basic_info, sizeof(basic_info));

                break;
            }
            else if (BOOST_UNLIKELY(err == ERROR_INVALID_PARAMETER || err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED || err == ERROR_CALL_NOT_IMPLEMENTED))
            {
                // Downgrade to the older implementation
                impl = remove_disp;
                filesystem::detail::atomic_store_relaxed(g_remove_impl_type, impl);
            }
            else
            {
                break;
            }
        }
        BOOST_FALLTHROUGH;

    default:
        {
            file_disposition_info info;
            info.DeleteFile = true;
            BOOL res = ::SetFileInformationByHandle(handle, FileDispositionInfo, &info, sizeof(info));
            if (BOOST_LIKELY(!!res))
            {
                err = 0u;
                break;
            }

            err = ::GetLastError();
            if (err == ERROR_ACCESS_DENIED)
            {
                // Check if the file is read-only and reset the attribute
                file_basic_info basic_info;
                res = ::GetFileInformationByHandleEx(handle, FileBasicInfo, &basic_info, sizeof(basic_info));
                if (BOOST_UNLIKELY(!res || (basic_info.FileAttributes & FILE_ATTRIBUTE_READONLY) == 0))
                    break; // return ERROR_ACCESS_DENIED

                basic_info.FileAttributes &= ~FILE_ATTRIBUTE_READONLY;

                res = ::SetFileInformationByHandle(handle, FileBasicInfo, &basic_info, sizeof(basic_info));
                if (BOOST_UNLIKELY(!res))
                {
                    err = ::GetLastError();
                    break;
                }

                // Try to set the flag again
                res = ::SetFileInformationByHandle(handle, FileDispositionInfo, &info, sizeof(info));
                if (BOOST_LIKELY(!!res))
                {
                    err = 0u;
                    break;
                }

                err = ::GetLastError();

                // Try to restore the read-only flag
                basic_info.FileAttributes |= FILE_ATTRIBUTE_READONLY;
                ::SetFileInformationByHandle(handle, FileBasicInfo, &basic_info, sizeof(basic_info));
            }

            break;
        }
    }

    return err;
}

//! remove_all() by handle implementation
uintmax_t remove_all_by_handle(HANDLE h, path const& p, system::error_code* ec)
{
    system::error_code local_ec;
    filesystem::file_status st(filesystem::detail::status_by_handle(h, p, &local_ec));
    if (BOOST_UNLIKELY(st.type() == filesystem::status_error))
    {
        if (!ec)
            BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::remove_all", p, local_ec));

        *ec = local_ec;
        return static_cast< uintmax_t >(-1);
    }

    uintmax_t count = 0u;
    if (st.type() == filesystem::directory_file)
    {
        local_ec.clear();

        filesystem::directory_iterator itr;
        directory_iterator_params params;
        params.dir_handle = h;
        params.close_handle = false; // the caller will close the handle
        filesystem::detail::directory_iterator_construct(itr, p, directory_options::_detail_no_follow, &params, &local_ec);
        if (BOOST_UNLIKELY(!!local_ec))
        {
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::remove_all", p, local_ec));

            *ec = local_ec;
            return static_cast< uintmax_t >(-1);
        }

        NtCreateFile_t* nt_create_file = filesystem::detail::atomic_load_relaxed(nt_create_file_api);
        const filesystem::directory_iterator end_dit;
        while (itr != end_dit)
        {
            filesystem::path nested_path(itr->path());
            unique_handle hh;
            if (BOOST_LIKELY(nt_create_file != nullptr))
            {
                // Note: WinAPI methods like CreateFileW implicitly request SYNCHRONIZE access but NtCreateFile doesn't.
                // Without SYNCHRONIZE access querying file attributes via GetFileInformationByHandleEx fails with ERROR_ACCESS_DENIED.
                boost::winapi::NTSTATUS_ status = nt_create_file_handle_at
                (
                    hh,
                    h,
                    path_algorithms::filename_v4(nested_path),
                    0u, // FileAttributes
                    FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    FILE_OPEN,
                    FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT | FILE_OPEN_REPARSE_POINT
                );

                if (!NT_SUCCESS(status))
                {
                    if (not_found_ntstatus(status))
                        goto next_entry;

                    DWORD err = translate_ntstatus(status);
                    emit_error(err, nested_path, ec, "boost::filesystem::remove_all");
                    return static_cast< uintmax_t >(-1);
                }
            }
            else
            {
                hh = create_file_handle(
                    nested_path,
                    FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);

                if (BOOST_UNLIKELY(!hh))
                {
                    DWORD err = ::GetLastError();
                    if (not_found_error(err))
                        goto next_entry;

                    emit_error(err, nested_path, ec, "boost::filesystem::remove_all");
                    return static_cast< uintmax_t >(-1);
                }
            }

            count += filesystem::detail::remove_all_by_handle(hh.get(), nested_path, ec);
            if (ec && *ec)
                return static_cast< uintmax_t >(-1);

        next_entry:
            filesystem::detail::directory_iterator_increment(itr, ec);
            if (ec && *ec)
                return static_cast< uintmax_t >(-1);
        }
    }

    DWORD err = filesystem::detail::remove_by_handle(h);
    if (BOOST_UNLIKELY(err != 0u))
    {
        emit_error(err, p, ec, "boost::filesystem::remove_all");
        return static_cast< uintmax_t >(-1);
    }

    ++count;
    return count;
}

//! Converts NT path to a Win32 path
inline path convert_nt_path_to_win32_path(const wchar_t* nt_path, std::size_t size)
{
    // https://googleprojectzero.blogspot.com/2016/02/the-definitive-guide-on-win32-to-nt.html
    // https://stackoverflow.com/questions/23041983/path-prefixes-and
    //
    // NT paths can be used to identify practically any named objects, devices, files, local and remote shares, etc.
    // The path starts with a leading backslash and consists of one or more path elements separated with backslashes.
    // The set of characters allowed in NT path elements is significantly larger than that of Win32 paths - basically,
    // any character except the backslash is allowed. Path elements are case-insensitive.
    //
    // NT paths that start with the "\??\" prefix are used to indicate the current user's session namespace. The prefix
    // indicates to the NT object manager to lookup the object relative to "\Sessions\0\DosDevices\[Logon Authentication ID]".
    //
    // There is also a special "\Global??\" prefix that refers to the system logon. User's session directory shadows
    // the system logon directory, so that when the referenced object is not found in the user's namespace,
    // system logon is looked up instead.
    //
    // There is a symlink "Global" in the user's session namespace that refers to the global namespace, so "\??\Global"
    // effectively resolves to "\Global??". This allows Win32 applications to directly refer to the system objects,
    // even if shadowed by the current user's logon object.
    //
    // NT paths can be used to reference not only local filesystems, but also devices and remote shares identifiable via
    // UNC paths. For this, there is a special "UNC" device (which is a symlink to "\Device\Mup") in the system logon
    // namespace, so "\??\UNC\host\share" (or "\??\Global\UNC\host\share", or "\Global??\UNC\host\share") is equivalent
    // to "\\host\share".
    //
    // NT paths are not universally accepted by Win32 applications and APIs. For example, Far supports paths starting
    // with "\??\" and "\??\Global\" but not with "\Global??\". As of Win10 21H1, File Explorer, cmd.exe and PowerShell
    // don't support any of these. Given this, and that NT paths have a different set of allowed characters from Win32 paths,
    // we should normally avoid exposing NT paths to users that expect Win32 paths.
    //
    // In Boost.Filesystem we only deal with NT paths that come from reparse points, such as symlinks and mount points,
    // including directory junctions. It was observed that reparse points created by junction.exe and mklink use the "\??\"
    // prefix for directory junctions and absolute symlink and unqualified relative path for relative symlinks.
    // Absolute paths are using drive letters for mounted drives (e.g. "\??\C:\directory"), although it is possible
    // to create a junction to an directory using a different way of identifying the filesystem (e.g.
    // "\??\Volume{00000000-0000-0000-0000-000000000000}\directory").
    // mklink does not support creating junctions pointing to a UNC path. junction.exe does create a junction that
    // uses a seemingly invalid syntax like "\??\\\host\share", i.e. it basically does not expect an UNC path. It is not known
    // if reparse points that refer to a UNC path are considered valid.
    // There are reparse points created as mount points for local and remote filsystems (for example, a cloud storage mounted
    // in the local filesystem). Such mount points have the form of "\??\Volume{00000000-0000-0000-0000-000000000000}\",
    // "\??\Harddisk0Partition1\" or "\??\HarddiskVolume1\".
    // Reparse points that refer directly to a global namespace (through "\??\Global\" or "\Global??\" prefixes) or
    // devices (e.g. "\Device\HarddiskVolume1") have not been observed so far.

    path win32_path;
    std::size_t pos = 0u;
    bool global_namespace = false;

    // Check for the "\??\" prefix
    if (size >= 4u &&
        nt_path[0] == path::preferred_separator &&
        nt_path[1] == questionmark &&
        nt_path[2] == questionmark &&
        nt_path[3] == path::preferred_separator)
    {
        pos = 4u;

        // Check "Global"
        if ((size - pos) >= 6u &&
            (nt_path[pos] == L'G' || nt_path[pos] == L'g') &&
            (nt_path[pos + 1] == L'l' || nt_path[pos + 1] == L'L') &&
            (nt_path[pos + 2] == L'o' || nt_path[pos + 2] == L'O') &&
            (nt_path[pos + 3] == L'b' || nt_path[pos + 3] == L'B') &&
            (nt_path[pos + 4] == L'a' || nt_path[pos + 4] == L'A') &&
            (nt_path[pos + 5] == L'l' || nt_path[pos + 5] == L'L'))
        {
            if ((size - pos) == 6u)
            {
                pos += 6u;
                global_namespace = true;
            }
            else if (detail::is_directory_separator(nt_path[pos + 6u]))
            {
                pos += 7u;
                global_namespace = true;
            }
        }
    }
    // Check for the "\Global??\" prefix
    else if (size >= 10u &&
        nt_path[0] == path::preferred_separator &&
        (nt_path[1] == L'G' || nt_path[1] == L'g') &&
        (nt_path[2] == L'l' || nt_path[2] == L'L') &&
        (nt_path[3] == L'o' || nt_path[3] == L'O') &&
        (nt_path[4] == L'b' || nt_path[4] == L'B') &&
        (nt_path[5] == L'a' || nt_path[5] == L'A') &&
        (nt_path[6] == L'l' || nt_path[6] == L'L') &&
        nt_path[7] == questionmark &&
        nt_path[8] == questionmark &&
        nt_path[9] == path::preferred_separator)
    {
        pos = 10u;
        global_namespace = true;
    }

    if (pos > 0u)
    {
        if ((size - pos) >= 2u &&
        (
            // Check if the following is a drive letter
            (
                nt_path[pos + 1u] == colon && detail::is_letter(nt_path[pos]) &&
                ((size - pos) == 2u || detail::is_directory_separator(nt_path[pos + 2u]))
            ) ||
            // Check for an "incorrect" syntax for UNC path junction points
            (
                detail::is_directory_separator(nt_path[pos]) && detail::is_directory_separator(nt_path[pos + 1u]) &&
                ((size - pos) == 2u || !detail::is_directory_separator(nt_path[pos + 2u]))
            )
        ))
        {
            // Strip the NT path prefix
            goto done;
        }

        static const wchar_t win32_path_prefix[4u] = { path::preferred_separator, path::preferred_separator, questionmark, path::preferred_separator };

        // Check for a UNC path
        if ((size - pos) >= 4u &&
            (nt_path[pos] == L'U' || nt_path[pos] == L'u') &&
            (nt_path[pos + 1] == L'N' || nt_path[pos + 1] == L'n') &&
            (nt_path[pos + 2] == L'C' || nt_path[pos + 2] == L'c') &&
            nt_path[pos + 3] == path::preferred_separator)
        {
            win32_path.assign(win32_path_prefix, win32_path_prefix + 2);
            pos += 4u;
            goto done;
        }

        // This is some other NT path, possibly a volume mount point. Replace the NT prefix with a Win32 filesystem prefix "\\?\".
        win32_path.assign(win32_path_prefix, win32_path_prefix + 4);
        if (global_namespace)
        {
            static const wchar_t win32_path_global_prefix[7u] = { L'G', L'l', L'o', L'b', L'a', L'l', path::preferred_separator };
            win32_path.concat(win32_path_global_prefix, win32_path_global_prefix + 7);
        }
    }

done:
    win32_path.concat(nt_path + pos, nt_path + size);
    return win32_path;
}

} // unnamed namespace

//! Creates a file handle for a file relative to a previously opened base directory. The file path must be relative and in preferred format.
boost::winapi::NTSTATUS_ nt_create_file_handle_at
(
    unique_handle& out,
    HANDLE basedir_handle,
    boost::filesystem::path const& p,
    ULONG FileAttributes,
    ACCESS_MASK DesiredAccess,
    ULONG ShareMode,
    ULONG CreateDisposition,
    ULONG CreateOptions
)
{
    NtCreateFile_t* nt_create_file = filesystem::detail::atomic_load_relaxed(nt_create_file_api);
    if (BOOST_UNLIKELY(!nt_create_file))
        return static_cast< boost::winapi::NTSTATUS_ >(STATUS_NOT_IMPLEMENTED);

    unicode_string obj_name = {};
    obj_name.Buffer = const_cast< wchar_t* >(p.c_str());
    obj_name.Length = obj_name.MaximumLength = static_cast< USHORT >(p.size() * sizeof(wchar_t));

    object_attributes obj_attrs = {};
    obj_attrs.Length = sizeof(obj_attrs);
    obj_attrs.RootDirectory = basedir_handle;
    obj_attrs.ObjectName = &obj_name;

    obj_attrs.Attributes = OBJ_CASE_INSENSITIVE;
    if ((CreateOptions & FILE_OPEN_REPARSE_POINT) != 0u && !filesystem::detail::atomic_load_relaxed(g_no_obj_dont_reparse))
        obj_attrs.Attributes |= OBJ_DONT_REPARSE;

    io_status_block iosb;
    HANDLE out_handle = INVALID_HANDLE_VALUE;
    boost::winapi::NTSTATUS_ status = nt_create_file
    (
        &out_handle,
        DesiredAccess,
        &obj_attrs,
        &iosb,
        nullptr, // AllocationSize
        FileAttributes,
        ShareMode,
        CreateDisposition,
        CreateOptions,
        nullptr, // EaBuffer
        0u // EaLength
    );

    if (BOOST_UNLIKELY(BOOST_NTSTATUS_EQ(status, STATUS_INVALID_PARAMETER) && (obj_attrs.Attributes & OBJ_DONT_REPARSE) != 0u))
    {
        // OBJ_DONT_REPARSE is supported since Windows 10 1607, retry without it
        filesystem::detail::atomic_store_relaxed(g_no_obj_dont_reparse, true);
        obj_attrs.Attributes &= ~static_cast< ULONG >(OBJ_DONT_REPARSE);

        status = nt_create_file
        (
            &out_handle,
            DesiredAccess,
            &obj_attrs,
            &iosb,
            nullptr, // AllocationSize
            FileAttributes,
            ShareMode,
            CreateDisposition,
            CreateOptions,
            nullptr, // EaBuffer
            0u // EaLength
        );
    }

    out.reset(out_handle);

    return status;
}

ULONG get_reparse_point_tag_ioctl(HANDLE h, path const& p, system::error_code* ec)
{
    std::unique_ptr< reparse_data_buffer_with_storage > buf(new (std::nothrow) reparse_data_buffer_with_storage);
    if (BOOST_UNLIKELY(!buf.get()))
    {
        if (!ec)
            BOOST_FILESYSTEM_THROW(filesystem_error("Cannot allocate memory to query reparse point", p, make_error_code(system::errc::not_enough_memory)));

        *ec = make_error_code(system::errc::not_enough_memory);
        return 0u;
    }

    // Query the reparse data
    DWORD dwRetLen = 0u;
    BOOL result = ::DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.get(), sizeof(*buf), &dwRetLen, nullptr);
    if (BOOST_UNLIKELY(!result))
    {
        DWORD err = ::GetLastError();
        if (!ec)
            BOOST_FILESYSTEM_THROW(filesystem_error("Failed to query reparse point", p, system::error_code(err, system::system_category())));

        ec->assign(err, system::system_category());
        return 0u;
    }

    return buf->rdb.ReparseTag;
}

//! (symlink_)status() by handle implementation
filesystem::file_status status_by_handle(HANDLE h, path const& p, system::error_code* ec)
{
    filesystem::file_type ftype;
    DWORD attrs;
    ULONG reparse_tag = 0u;
    FILE_ATTRIBUTE_TAG_INFO info;
    BOOL res = ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &info, sizeof(info));
    if (BOOST_LIKELY(!!res))
    {
        attrs = info.FileAttributes;
        reparse_tag = info.ReparseTag;
    }
    else
    {
        // On FAT/exFAT filesystems requesting FILE_ATTRIBUTE_TAG_INFO returns ERROR_INVALID_PARAMETER.
        // Presumably, this is because these filesystems don't support reparse points, so ReparseTag
        // cannot be returned. Also check ERROR_NOT_SUPPORTED for good measure. Fall back to the legacy
        // code path in this case.
        DWORD err = ::GetLastError();
        if (err != ERROR_INVALID_PARAMETER && err != ERROR_NOT_SUPPORTED)
            return process_status_failure(err, p, ec);

        BY_HANDLE_FILE_INFORMATION legacy_info;
        res = ::GetFileInformationByHandle(h, &legacy_info);
        if (BOOST_UNLIKELY(!res))
            return process_status_failure(p, ec);

        attrs = legacy_info.dwFileAttributes;

        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
        {
            reparse_tag = get_reparse_point_tag_ioctl(h, p, ec);
            if (ec && BOOST_UNLIKELY(!!*ec))
                return filesystem::file_status(filesystem::status_error);
        }
    }

    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u)
    {
        if (reparse_tag == IO_REPARSE_TAG_DEDUP)
            ftype = filesystem::regular_file;
        else if (is_reparse_point_tag_a_symlink(reparse_tag))
            ftype = filesystem::symlink_file;
        else
            ftype = filesystem::reparse_file;
    }
    else if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u)
    {
        ftype = filesystem::directory_file;
    }
    else
    {
        ftype = filesystem::regular_file;
    }

    return filesystem::file_status(ftype, make_permissions(p, attrs));
}

//! symlink_status() implementation
filesystem::file_status symlink_status_impl(path const& p, system::error_code* ec)
{
    // Normally, we only need FILE_READ_ATTRIBUTES access mode. But SMBv1 reports incorrect
    // file attributes in GetFileInformationByHandleEx in this case (e.g. it reports FILE_ATTRIBUTE_NORMAL
    // for a directory in a SMBv1 share), so we add FILE_READ_EA as a workaround.
    // https://github.com/boostorg/filesystem/issues/282
    unique_handle h(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES | FILE_READ_EA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, // lpSecurityAttributes
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));

    if (!h)
    {
        // For some system files and folders like "System Volume Information" CreateFileW fails
        // with ERROR_ACCESS_DENIED. GetFileAttributesW succeeds for such files, so try that.
        // Though this will only help if the file is not a reparse point (symlink or not).
        DWORD err = ::GetLastError();
        if (err == ERROR_ACCESS_DENIED)
        {
            DWORD attrs = ::GetFileAttributesW(p.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES)
            {
                if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0u)
                    return filesystem::file_status((attrs & FILE_ATTRIBUTE_DIRECTORY) ? filesystem::directory_file : filesystem::regular_file, make_permissions(p, attrs));
            }
            else
            {
                err = ::GetLastError();
            }
        }

        return process_status_failure(err, p, ec);
    }

    return detail::status_by_handle(h.get(), p, ec);
}

//! status() implementation
filesystem::file_status status_impl(path const& p, system::error_code* ec)
{
    // We should first test if the file is a symlink or a reparse point. Resolving some reparse
    // points by opening the file may fail, and status() should return file_status(reparse_file) in this case.
    // Which is what symlink_status() returns.
    filesystem::file_status st(detail::symlink_status_impl(p, ec));
    if (st.type() == symlink_file)
    {
        // Resolve the symlink
        unique_handle h(create_file_handle(
            p.c_str(),
            FILE_READ_ATTRIBUTES | FILE_READ_EA, // see the comment in symlink_status_impl re. access mode
            FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, // lpSecurityAttributes
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS));

        if (!h)
            return process_status_failure(p, ec);

        st = detail::status_by_handle(h.get(), p, ec);
    }

    return st;
}

BOOST_FILESYSTEM_DECL
bool copy_file(path const& from, path const& to, copy_options options, system::error_code* ec)
{
    BOOST_ASSERT((((options & copy_options::overwrite_existing) != copy_options::none) +
        ((options & copy_options::skip_existing) != copy_options::none) +
        ((options & copy_options::update_existing) != copy_options::none)) <= 1);

    if (ec)
        ec->clear();

    DWORD copy_flags = 0u;
    if ((options & copy_options::overwrite_existing) == copy_options::none ||
        (options & copy_options::skip_existing) != copy_options::none)
    {
        copy_flags |= COPY_FILE_FAIL_IF_EXISTS;
    }

    if ((options & copy_options::update_existing) != copy_options::none)
    {
        // Create unique_handle wrappers here so that CloseHandle calls don't clobber error code returned by GetLastError
        unique_handle hw_from, hw_to;

        // See the comment in last_write_time regarding access rights used here for GetFileTime.
        hw_from = create_file_handle(
            from.c_str(),
            FILE_READ_ATTRIBUTES | FILE_READ_EA,
            FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS);

        FILETIME lwt_from;
        if (!hw_from)
        {
        fail_last_error:
            DWORD err = ::GetLastError();
            emit_error(err, from, to, ec, "boost::filesystem::copy_file");
            return false;
        }

        if (!::GetFileTime(hw_from.get(), nullptr, nullptr, &lwt_from))
            goto fail_last_error;

        hw_to = create_file_handle(
            to.c_str(),
            FILE_READ_ATTRIBUTES | FILE_READ_EA,
            FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS);

        if (!!hw_to)
        {
            FILETIME lwt_to;
            if (!::GetFileTime(hw_to.get(), nullptr, nullptr, &lwt_to))
                goto fail_last_error;

            ULONGLONG tfrom = (static_cast< ULONGLONG >(lwt_from.dwHighDateTime) << 32u) | static_cast< ULONGLONG >(lwt_from.dwLowDateTime);
            ULONGLONG tto = (static_cast< ULONGLONG >(lwt_to.dwHighDateTime) << 32u) | static_cast< ULONGLONG >(lwt_to.dwLowDateTime);
            if (tfrom <= tto)
                return false;
        }

        copy_flags &= ~static_cast< DWORD >(COPY_FILE_FAIL_IF_EXISTS);
    }

    struct callback_context
    {
        DWORD flush_error;
    };

    struct local
    {
        //! Callback that is called to report progress of \c CopyFileExW
        static DWORD WINAPI on_copy_file_progress(
            LARGE_INTEGER total_file_size,
            LARGE_INTEGER total_bytes_transferred,
            LARGE_INTEGER stream_size,
            LARGE_INTEGER stream_bytes_transferred,
            DWORD stream_number,
            DWORD callback_reason,
            HANDLE from_handle,
            HANDLE to_handle,
            LPVOID ctx)
        {
            // For each stream, CopyFileExW will open a separate pair of file handles, so we need to flush each stream separately.
            if (stream_bytes_transferred.QuadPart == stream_size.QuadPart)
            {
                BOOL res = ::FlushFileBuffers(to_handle);
                if (BOOST_UNLIKELY(!res))
                {
                    callback_context* context = static_cast< callback_context* >(ctx);
                    if (BOOST_LIKELY(context->flush_error == 0u))
                        context->flush_error = ::GetLastError();
                }
            }

            return PROGRESS_CONTINUE;
        }
    };

    callback_context cb_context = {};
    LPPROGRESS_ROUTINE cb = nullptr;
    LPVOID cb_ctx = nullptr;

    if ((options & (copy_options::synchronize_data | copy_options::synchronize)) != copy_options::none)
    {
        cb = &local::on_copy_file_progress;
        cb_ctx = &cb_context;
    }

    BOOL cancelled = FALSE;
    BOOL res = ::CopyFileExW(from.c_str(), to.c_str(), cb, cb_ctx, &cancelled, copy_flags);
    DWORD err;
    if (BOOST_UNLIKELY(!res))
    {
        err = ::GetLastError();
        if ((err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) && (options & copy_options::skip_existing) != copy_options::none)
            return false;

    copy_failed:
        emit_error(err, from, to, ec, "boost::filesystem::copy_file");
        return false;
    }

    if (BOOST_UNLIKELY(cb_context.flush_error != 0u))
    {
        err = cb_context.flush_error;
        goto copy_failed;
    }

    return true;
}

BOOST_FILESYSTEM_DECL
bool create_directory(path const& p, const path* existing, system::error_code* ec)
{
    if (ec)
        ec->clear();

    BOOL res;
    if (existing)
        res = ::CreateDirectoryExW(existing->c_str(), p.c_str(), nullptr);
    else
        res = ::CreateDirectoryW(p.c_str(), nullptr);

    if (res)
        return true;

    //  attempt to create directory failed
    DWORD errval = ::GetLastError(); // save reason for failure
    system::error_code dummy;

    if (is_directory(p, dummy))
        return false;

    //  attempt to create directory failed && it doesn't already exist
    emit_error(errval, p, ec, "boost::filesystem::create_directory");
    return false;
}

BOOST_FILESYSTEM_DECL
void create_directory_symlink(path const& to, path const& from, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (!::CreateSymbolicLinkW(from.c_str(), to.c_str(), SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, to, from, ec, "boost::filesystem::create_directory_symlink");
    }
}

BOOST_FILESYSTEM_DECL
void create_hard_link(path const& to, path const& from, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (BOOST_UNLIKELY(!::CreateHardLinkW(from.c_str(), to.c_str(), nullptr)))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, to, from, ec, "boost::filesystem::create_hard_link");
    }
}

BOOST_FILESYSTEM_DECL
void create_symlink(path const& to, path const& from, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (BOOST_UNLIKELY(!::CreateSymbolicLinkW(from.c_str(), to.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, to, from, ec, "boost::filesystem::create_symlink");
    }
}

BOOST_FILESYSTEM_DECL
path current_path(system::error_code* ec)
{
    if (ec)
        ec->clear();

    DWORD sz;
    if ((sz = ::GetCurrentDirectoryW(0, nullptr)) == 0)
        sz = 1;

    std::unique_ptr< path::value_type[] > buf(new path::value_type[sz]);
    if (BOOST_UNLIKELY(!::GetCurrentDirectoryW(sz, buf.get())))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, ec, "boost::filesystem::current_path");
        return path();
    }

    return path(buf.get());
}

BOOST_FILESYSTEM_DECL
void current_path(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (BOOST_UNLIKELY(!::SetCurrentDirectoryW(p.c_str())))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, p, ec, "boost::filesystem::current_path");
    }
}

BOOST_FILESYSTEM_DECL
bool equivalent_v3(path const& p1, path const& p2, system::error_code* ec)
{
    if (ec)
        ec->clear();

    // Thanks to Jeremy Maitin-Shepard for much help and for permission to
    // base the equivalent() implementation on portions of his
    // file-equivalence-win32.cpp experimental code.

    // Note well: Physical location on external media is part of the
    // equivalence criteria. If there are no open handles, physical location
    // can change due to defragmentation or other relocations. Thus handles
    // must be held open until location information for both paths has
    // been retrieved.

    // p2 is done first, so any error reported is for p1
    unique_handle h2(create_file_handle(
        p2.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    unique_handle h1(create_file_handle(
        p1.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    if (BOOST_UNLIKELY(!h1 || !h2))
    {
        // if one is invalid and the other isn't, then they aren't equivalent,
        // but if both are invalid then it is an error
        if (!h1 && !h2)
        {
            const DWORD err = ::GetLastError();
            emit_error(err, p1, p2, ec, "boost::filesystem::equivalent");
        }
        return false;
    }

    // at this point, both handles are known to be valid

    BY_HANDLE_FILE_INFORMATION info1, info2;

    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h1.get(), &info1)))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, p1, p2, ec, "boost::filesystem::equivalent");
        return false;
    }

    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h2.get(), &info2)))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, p1, p2, ec, "boost::filesystem::equivalent");
        return false;
    }

    // In theory, volume serial numbers are sufficient to distinguish between
    // devices, but in practice VSN's are sometimes duplicated, so last write
    // time and file size are also checked.
    return info1.dwVolumeSerialNumber == info2.dwVolumeSerialNumber &&
        info1.nFileIndexHigh == info2.nFileIndexHigh &&
        info1.nFileIndexLow == info2.nFileIndexLow &&
        info1.nFileSizeHigh == info2.nFileSizeHigh &&
        info1.nFileSizeLow == info2.nFileSizeLow &&
        info1.ftLastWriteTime.dwLowDateTime == info2.ftLastWriteTime.dwLowDateTime &&
        info1.ftLastWriteTime.dwHighDateTime == info2.ftLastWriteTime.dwHighDateTime;
}

BOOST_FILESYSTEM_DECL
bool equivalent_v4(path const& p1, path const& p2, system::error_code* ec)
{
    if (ec)
        ec->clear();

    // Thanks to Jeremy Maitin-Shepard for much help and for permission to
    // base the equivalent() implementation on portions of his
    // file-equivalence-win32.cpp experimental code.

    // Note well: Physical location on external media is part of the
    // equivalence criteria. If there are no open handles, physical location
    // can change due to defragmentation or other relocations. Thus handles
    // must be held open until location information for both paths has
    // been retrieved.

    unique_handle h1(create_file_handle(
        p1.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));
    if (BOOST_UNLIKELY(!h1))
    {
    fail_last_error:
        const DWORD err = ::GetLastError();
        emit_error(err, p1, p2, ec, "boost::filesystem::equivalent");
        return false;
    }

    unique_handle h2(create_file_handle(
        p2.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));
    if (BOOST_UNLIKELY(!h2))
        goto fail_last_error;

    BY_HANDLE_FILE_INFORMATION info1;
    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h1.get(), &info1)))
        goto fail_last_error;

    BY_HANDLE_FILE_INFORMATION info2;
    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h2.get(), &info2)))
        goto fail_last_error;

    // In theory, volume serial numbers are sufficient to distinguish between
    // devices, but in practice VSN's are sometimes duplicated, so last write
    // time and file size are also checked.
    return info1.dwVolumeSerialNumber == info2.dwVolumeSerialNumber &&
        info1.nFileIndexHigh == info2.nFileIndexHigh &&
        info1.nFileIndexLow == info2.nFileIndexLow &&
        info1.nFileSizeHigh == info2.nFileSizeHigh &&
        info1.nFileSizeLow == info2.nFileSizeLow &&
        info1.ftLastWriteTime.dwLowDateTime == info2.ftLastWriteTime.dwLowDateTime &&
        info1.ftLastWriteTime.dwHighDateTime == info2.ftLastWriteTime.dwHighDateTime;
}

BOOST_FILESYSTEM_DECL
uintmax_t file_size(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    // assume uintmax_t is 64-bits on all Windows compilers

    unique_handle h(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    DWORD err;
    if (BOOST_UNLIKELY(!h))
    {
    fail_last_error:
        err = ::GetLastError();
    fail:
        emit_error(err, p, ec, "boost::filesystem::file_size");
        return static_cast< uintmax_t >(-1);
    }

    BY_HANDLE_FILE_INFORMATION info;
    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h.get(), &info)))
        goto fail_last_error;

    if (BOOST_UNLIKELY((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u))
    {
        err = ERROR_NOT_SUPPORTED;
        goto fail;
    }

    return (static_cast< uintmax_t >(info.nFileSizeHigh) << 32u) | info.nFileSizeLow;
}

BOOST_FILESYSTEM_DECL
uintmax_t hard_link_count(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    unique_handle h(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    if (BOOST_UNLIKELY(!h))
    {
    fail_last_error:
        const DWORD err = ::GetLastError();
        emit_error(err, p, ec, "boost::filesystem::hard_link_count");
        return static_cast< uintmax_t >(-1);
    }

    // Link count info is only available through GetFileInformationByHandle
    BY_HANDLE_FILE_INFORMATION info;
    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h.get(), &info)))
        goto fail_last_error;

    return static_cast< uintmax_t >(info.nNumberOfLinks);
}

BOOST_FILESYSTEM_DECL
bool is_empty(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    unique_handle h(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    if (BOOST_UNLIKELY(!h))
    {
    fail_last_error:
        const DWORD err = ::GetLastError();
        emit_error(err, p, ec, "boost::filesystem::is_empty");
        return false;
    }

    BY_HANDLE_FILE_INFORMATION info;
    if (BOOST_UNLIKELY(!::GetFileInformationByHandle(h.get(), &info)))
        goto fail_last_error;

    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u)
        return detail::is_empty_directory(std::move(h), p, ec);

    return (info.nFileSizeHigh | info.nFileSizeLow) == 0u;
}

BOOST_FILESYSTEM_DECL
std::time_t creation_time(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    // See the comment in last_write_time regarding access rights used here for GetFileTime.
    unique_handle hw(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES | FILE_READ_EA,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    DWORD err;
    if (BOOST_UNLIKELY(!hw))
    {
    fail_last_error:
        err = ::GetLastError();
    fail:
        emit_error(err, p, ec, "boost::filesystem::creation_time");
        return (std::numeric_limits< std::time_t >::min)();
    }

    FILETIME ct;
    if (BOOST_UNLIKELY(!::GetFileTime(hw.get(), &ct, nullptr, nullptr)))
        goto fail_last_error;

    std::time_t t;
    err = to_time_t(ct, t);
    if (BOOST_UNLIKELY(err != 0u))
        goto fail;

    return t;
}

BOOST_FILESYSTEM_DECL
std::time_t last_write_time(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    // GetFileTime is documented to require GENERIC_READ access right, but this causes problems if the file
    // is opened by another process without FILE_SHARE_READ. In practice, FILE_READ_ATTRIBUTES works, and
    // FILE_READ_EA is also added for good measure, in case if it matters for SMBv1.
    unique_handle hw(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES | FILE_READ_EA,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    DWORD err;
    if (BOOST_UNLIKELY(!hw))
    {
    fail_last_error:
        err = ::GetLastError();
    fail:
        emit_error(err, p, ec, "boost::filesystem::last_write_time");
        return (std::numeric_limits< std::time_t >::min)();
    }

    FILETIME lwt;
    if (BOOST_UNLIKELY(!::GetFileTime(hw.get(), nullptr, nullptr, &lwt)))
        goto fail_last_error;

    std::time_t t;
    err = to_time_t(lwt, t);
    if (BOOST_UNLIKELY(err != 0u))
        goto fail;

    return t;
}

BOOST_FILESYSTEM_DECL
void last_write_time(path const& p, const std::time_t new_time, system::error_code* ec)
{
    if (ec)
        ec->clear();

    unique_handle hw(create_file_handle(
        p.c_str(),
        FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    DWORD err;
    if (BOOST_UNLIKELY(!hw))
    {
    fail_last_error:
        err = ::GetLastError();
    fail:
        emit_error(err, p, ec, "boost::filesystem::last_write_time");
        return;
    }

    FILETIME lwt;
    err = to_FILETIME(new_time, lwt);
    if (BOOST_UNLIKELY(err != 0u))
        goto fail;

    if (BOOST_UNLIKELY(!::SetFileTime(hw.get(), nullptr, nullptr, &lwt)))
        goto fail_last_error;
}

BOOST_FILESYSTEM_DECL
void permissions(path const& p, perms prms, system::error_code* ec)
{
    if (ec)
        ec->clear();

    BOOST_ASSERT_MSG(!((prms & add_perms) && (prms & remove_perms)), "add_perms and remove_perms are mutually exclusive");

    if ((prms & add_perms) && (prms & remove_perms)) // precondition failed
        return;

    // if not going to alter FILE_ATTRIBUTE_READONLY, just return
    if (!(!((prms & (add_perms | remove_perms))) || (prms & (owner_write | group_write | others_write))))
        return;

    DWORD attr = ::GetFileAttributesW(p.c_str());
    if (BOOST_UNLIKELY(attr == 0u))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, p, ec, "boost::filesystem::permissions");
        return;
    }

    if (prms & add_perms)
        attr &= ~FILE_ATTRIBUTE_READONLY;
    else if (prms & remove_perms)
        attr |= FILE_ATTRIBUTE_READONLY;
    else if (prms & (owner_write | group_write | others_write))
        attr &= ~FILE_ATTRIBUTE_READONLY;
    else
        attr |= FILE_ATTRIBUTE_READONLY;

    if (BOOST_UNLIKELY(!::SetFileAttributesW(p.c_str(), attr)))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, p, ec, "boost::filesystem::permissions");
    }
}

BOOST_FILESYSTEM_DECL
path read_symlink(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    path symlink_path;

    unique_handle h(create_file_handle(
        p.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));

    DWORD error;
    if (BOOST_UNLIKELY(!h))
    {
    return_last_error:
        error = ::GetLastError();
        emit_error(error, p, ec, "boost::filesystem::read_symlink");
        return symlink_path;
    }

    std::unique_ptr< reparse_data_buffer_with_storage > buf(new reparse_data_buffer_with_storage);
    DWORD sz = 0u;
    if (BOOST_UNLIKELY(!::DeviceIoControl(h.get(), FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.get(), sizeof(*buf), &sz, nullptr)))
        goto return_last_error;

    const wchar_t* buffer;
    std::size_t offset, len;
    switch (buf->rdb.ReparseTag)
    {
    case IO_REPARSE_TAG_MOUNT_POINT:
        buffer = buf->rdb.MountPointReparseBuffer.PathBuffer;
        offset = buf->rdb.MountPointReparseBuffer.SubstituteNameOffset;
        len = buf->rdb.MountPointReparseBuffer.SubstituteNameLength;
        break;

    case IO_REPARSE_TAG_SYMLINK:
        buffer = buf->rdb.SymbolicLinkReparseBuffer.PathBuffer;
        offset = buf->rdb.SymbolicLinkReparseBuffer.SubstituteNameOffset;
        len = buf->rdb.SymbolicLinkReparseBuffer.SubstituteNameLength;
        // Note: iff info.rdb.SymbolicLinkReparseBuffer.Flags & SYMLINK_FLAG_RELATIVE
        //       -> resulting path is relative to the source
        break;

    default:
        emit_error(BOOST_ERROR_NOT_SUPPORTED, p, ec, "Unknown ReparseTag in boost::filesystem::read_symlink");
        return symlink_path;
    }

    symlink_path = convert_nt_path_to_win32_path(buffer + offset / sizeof(wchar_t), len / sizeof(wchar_t));

    return symlink_path;
}

BOOST_FILESYSTEM_DECL
bool remove(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    unique_handle h(create_file_handle(
        p,
        DELETE | FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));
    DWORD err = 0u;
    if (BOOST_UNLIKELY(!h))
    {
        err = ::GetLastError();

    return_error:
        if (!not_found_error(err))
            emit_error(err, p, ec, "boost::filesystem::remove");

        return false;
    }

    err = detail::remove_by_handle(h.get());
    if (BOOST_UNLIKELY(err != 0u))
        goto return_error;

    return true;
}

BOOST_FILESYSTEM_DECL
uintmax_t remove_all(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    unique_handle h(create_file_handle(
        p,
        FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT));

    if (BOOST_UNLIKELY(!h))
    {
        DWORD err = ::GetLastError();
        if (not_found_error(err))
            return 0u;

        emit_error(err, p, ec, "boost::filesystem::remove_all");
        return static_cast< uintmax_t >(-1);
    }

    return detail::remove_all_by_handle(h.get(), p, ec);
}

BOOST_FILESYSTEM_DECL
void rename(path const& old_p, path const& new_p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (BOOST_UNLIKELY(!::MoveFileExW(old_p.c_str(), new_p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)))
    {
        const DWORD err = ::GetLastError();
        emit_error(err, old_p, new_p, ec, "boost::filesystem::rename");
    }
}

BOOST_FILESYSTEM_DECL
void resize_file(path const& p, uintmax_t size, system::error_code* ec)
{
    if (BOOST_UNLIKELY(size > static_cast< ULONGLONG >((std::numeric_limits< decltype(LARGE_INTEGER::QuadPart) >::max)())))
    {
        emit_error(ERROR_FILE_TOO_LARGE, p, ec, "boost::filesystem::resize_file");
        return;
    }

    if (ec)
        ec->clear();

    unique_handle h(create_file_handle(
        p,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL));
    if (BOOST_UNLIKELY(!h))
    {
    return_last_error:
        DWORD error = ::GetLastError();
        emit_error(error, p, ec, "boost::filesystem::resize_file");
        return;
    }

    LARGE_INTEGER sz;
    sz.QuadPart = static_cast< decltype(LARGE_INTEGER::QuadPart) >(size);
    if (BOOST_UNLIKELY(!::SetFilePointerEx(h.get(), sz, 0, FILE_BEGIN) || !::SetEndOfFile(h.get())))
        goto return_last_error;
}

BOOST_FILESYSTEM_DECL
space_info space(path const& p, system::error_code* ec)
{
    space_info info;
    // Initialize members to -1, as required by C++20 [fs.op.space]/1 in case of error
    info.capacity = static_cast< uintmax_t >(-1);
    info.free = static_cast< uintmax_t >(-1);
    info.available = static_cast< uintmax_t >(-1);

    if (ec)
        ec->clear();

    // GetDiskFreeSpaceExW requires a directory path, which is unlike statvfs, which accepts any file.
    // To work around this, test if the path refers to a directory and use the parent directory if not.
    system::error_code local_ec;
    file_status status = detail::status_impl(p, &local_ec);
    if (status.type() == filesystem::status_error || status.type() == filesystem::file_not_found)
    {
    fail_local_ec:
        if (!ec)
            BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::space", p, local_ec));
        *ec = local_ec;
        return info;
    }

    path dir_path = p;
    if (!is_directory(status))
    {
        path cur_path = detail::current_path(ec);
        if (ec && *ec)
            return info;

        status = detail::symlink_status_impl(p, &local_ec);
        if (status.type() == filesystem::status_error)
            goto fail_local_ec;
        if (is_symlink(status))
        {
            // We need to resolve the symlink so that we report the space for the symlink target
            dir_path = detail::canonical_v4(p, cur_path, ec);
            if (ec && *ec)
                return info;
        }

        dir_path = path_algorithms::parent_path_v4(dir_path);
        if (dir_path.empty())
        {
            // The original path was just a filename, which is a relative path wrt. current directory
            dir_path = cur_path;
        }
    }

    // For UNC names, the path must also include a trailing slash.
    path::string_type str = dir_path.native();
    if (str.size() >= 2u && detail::is_directory_separator(str[0]) && detail::is_directory_separator(str[1]) && !detail::is_directory_separator(*(str.end() - 1)))
        str.push_back(path::preferred_separator);

    ULARGE_INTEGER avail, total, free;
    if (BOOST_UNLIKELY(!::GetDiskFreeSpaceExW(str.c_str(), &avail, &total, &free)))
    {
        DWORD errval = ::GetLastError();
        emit_error(errval, p, ec, "boost::filesystem::space");
        return info;
    }

    info.capacity = static_cast< uintmax_t >(total.QuadPart);
    info.free = static_cast< uintmax_t >(free.QuadPart);
    info.available = static_cast< uintmax_t >(avail.QuadPart);

    return info;
}

// contributed by Jeff Flinn
BOOST_FILESYSTEM_DECL
path temp_directory_path(system::error_code* ec)
{
    if (ec)
        ec->clear();

    static const wchar_t* const env_list[] = { L"TMP", L"TEMP", L"LOCALAPPDATA", L"USERPROFILE" };
    static const wchar_t temp_dir[] = L"Temp";

    path p;
    for (unsigned int i = 0u; i < sizeof(env_list) / sizeof(*env_list); ++i)
    {
        std::wstring env = wgetenv(env_list[i]);
        if (!env.empty())
        {
            p = env;
            if (i >= 2)
                path_algorithms::append_v4(p, temp_dir, temp_dir + (sizeof(temp_dir) / sizeof(*temp_dir) - 1u));
            system::error_code lcl_ec;
            if (exists(p, lcl_ec) && !lcl_ec && is_directory(p, lcl_ec) && !lcl_ec)
                break;
            p.clear();
        }
    }

    if (p.empty())
    {
        const UINT size = ::GetWindowsDirectoryW(nullptr, 0);
        if (BOOST_UNLIKELY(size == 0))
        {
        getwindir_error:
            DWORD errval = ::GetLastError();
            emit_error(errval, ec, "boost::filesystem::temp_directory_path");
            return path();
        }

        std::unique_ptr< wchar_t[] > buf(new wchar_t[size]);
        if (BOOST_UNLIKELY(::GetWindowsDirectoryW(buf.get(), size) == 0))
            goto getwindir_error;

        p = buf.get(); // do not depend on initial buf size, see ticket #10388
        path_algorithms::append_v4(p, temp_dir, temp_dir + (sizeof(temp_dir) / sizeof(*temp_dir) - 1u));
    }

    return p;
}

BOOST_FILESYSTEM_DECL
path system_complete(path const& p, system::error_code* ec)
{
    if (ec)
        ec->clear();

    if (p.empty())
        return p;

    wchar_t buf[BOOST_FILESYSTEM_SMALL_PATH_SIZE];
    DWORD len = ::GetFullPathNameW(p.c_str(), sizeof(buf) / sizeof(*buf), buf, nullptr);
    if (BOOST_UNLIKELY(len == 0u))
    {
    return_last_error:
        DWORD error = ::GetLastError();
        emit_error(error, p, ec, "boost::filesystem::system_complete");
        return path();
    }

    if (len < (sizeof(buf) / sizeof(*buf))) // len does not include null termination character
        return path(buf, buf + len);

    std::unique_ptr< wchar_t[] > big_buf(new wchar_t[len]);
    len = ::GetFullPathNameW(p.c_str(), len, buf, nullptr);
    if (BOOST_UNLIKELY(len == 0u))
        goto return_last_error;

    return path(big_buf.get(), big_buf.get() + len);
}

//! canonical() implementation
path canonical_impl(path const& source, system::error_code* ec)
{
    unique_handle h(create_file_handle(
        source.c_str(),
        FILE_READ_ATTRIBUTES | FILE_READ_EA,
        FILE_SHARE_DELETE | FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, // lpSecurityAttributes
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS));

    DWORD err;
    if (!h)
    {
        err = ::GetLastError();

    fail_err:
        emit_error(err, source, ec, "boost::filesystem::canonical");
        return path();
    }

    WCHAR path_small_buf[BOOST_FILESYSTEM_SMALL_PATH_SIZE];
    std::unique_ptr< WCHAR[] > path_large_buf;
    WCHAR* path_buf = path_small_buf;
    DWORD path_buf_size = sizeof(path_small_buf) / sizeof(*path_small_buf);
    DWORD flags = FILE_NAME_NORMALIZED;
    DWORD path_len;

    while (true)
    {
        path_len = ::GetFinalPathNameByHandleW(h.get(), path_buf, path_buf_size, flags);
        if (path_len > 0)
        {
            if (path_len < path_buf_size)
                break;

            // The buffer is not large enough, path_len is the required buffer size, including the terminating zero
            path_large_buf.reset(new WCHAR[path_len]);
            path_buf = path_large_buf.get();
            path_buf_size = path_len;
        }
        else
        {
            err = ::GetLastError();
            if (BOOST_UNLIKELY(err == ERROR_PATH_NOT_FOUND && (flags & VOLUME_NAME_NT) == 0u))
            {
                // Drive letter does not exist for the file, obtain an NT path for it
                flags |= VOLUME_NAME_NT;
                continue;
            }

            goto fail_err;
        }
    }

    path result;
    if ((flags & VOLUME_NAME_NT) == 0u)
    {
        // If the input path did not contain a long path prefix, convert
        // "\\?\X:" to "X:" and "\\?\UNC\" to "\\". Otherwise, preserve the prefix.
        const path::value_type* source_str = source.c_str();
        if (source.size() < 4u ||
            source_str[0] != path::preferred_separator ||
            source_str[1] != path::preferred_separator ||
            source_str[2] != questionmark ||
            source_str[3] != path::preferred_separator)
        {
            if (path_len >= 6u &&
                path_buf[0] == path::preferred_separator &&
                path_buf[1] == path::preferred_separator &&
                path_buf[2] == questionmark &&
                path_buf[3] == path::preferred_separator)
            {
                if (path_buf[5] == colon && detail::is_letter(path_buf[4]))
                {
                    path_buf += 4;
                    path_len -= 4u;
                }
                else if (path_len >= 8u &&
                    (path_buf[4] == L'U' || path_buf[4] == L'u') &&
                    (path_buf[5] == L'N' || path_buf[5] == L'n') &&
                    (path_buf[6] == L'C' || path_buf[6] == L'c') &&
                    path_buf[7] == path::preferred_separator)
                {
                    path_buf += 6;
                    path_len -= 6u;
                    path_buf[0] = path::preferred_separator;
                }
            }
        }

        result.assign(path_buf, path_buf + path_len);
    }
    else
    {
        // Convert NT path to a Win32 path
        result.assign(L"\\\\?\\GLOBALROOT");
        result.concat(path_buf, path_buf + path_len);
    }

    BOOST_ASSERT_MSG(result.is_absolute(), "canonical() implementation error; please report");
    return result;
}

//! Splits `source` into two parts, the head that exists and the tail
weakly_canonical_split_result weakly_canonical_split(path const& source, system::error_code* ec)
{
    weakly_canonical_split_result result;

    system::error_code local_ec;
    const path::iterator source_end(source.end());

    path const& dot_p = dot_path();
    path const& dot_dot_p = dot_dot_path();

    // On Windows, filesystem APIs such as GetFileAttributesW and CreateFileW perform lexical path normalization
    // internally. As a result, a path like "c:\a\.." can be reported as present even if "c:\a" is not. This would
    // break canonical, as symlink_status that it calls internally would report an error that the file at the
    // intermediate path does not exist. To avoid this, scan the initial path in the forward direction.
    // Also, operate on paths with preferred separators. This can be important on Windows since GetFileAttributesW
    // or CreateFileW, which is called in status() may return "file not found" for paths to network shares and
    // mounted cloud storages that have forward slashes as separators.
    // Also, avoid querying status of the root name such as \\?\c: as CreateFileW returns ERROR_INVALID_FUNCTION for
    // such path. Querying the status of a root name such as c: is also not right as this path refers to the current
    // directory on drive C:, which is not what we want to test for existence anyway.
    path::iterator itr(source.begin());
    if (source.has_root_name())
    {
        BOOST_ASSERT(itr != source_end);
        result.head = *itr;
        path_algorithms::increment_v4(itr);
    }

    if (source.has_root_directory())
    {
        BOOST_ASSERT(itr != source_end);
        // Convert generic separator returned by the iterator for the root directory to
        // the preferred separator.
        result.head += path::preferred_separator;
        path_algorithms::increment_v4(itr);
    }

    file_status head_status;
    if (!result.head.empty())
    {
        head_status = detail::status_impl(result.head, &local_ec);
        if (BOOST_UNLIKELY(head_status.type() == filesystem::status_error))
        {
        return_on_head_error:
            if (!ec)
                BOOST_FILESYSTEM_THROW(filesystem_error("boost::filesystem::weakly_canonical", result.head, local_ec));

            *ec = local_ec;
            return {};
        }

        if (head_status.type() == filesystem::file_not_found)
        {
            // If the root path does not exist then no path element exists
            itr = source.begin();
            result.head.clear();
            goto skip_head;
        }
    }

    for (; itr != source_end; path_algorithms::increment_v4(itr))
    {
        path const& source_elem = *itr;

        // Avoid querying status of paths containing dot and dot-dot elements, as this will break
        // if the root name starts with "\\?\".
        if (path_algorithms::compare_v4(source_elem, dot_p) == 0)
            continue;

        if (path_algorithms::compare_v4(source_elem, dot_dot_p) == 0)
        {
            if (result.head.has_relative_path())
                result.head.remove_filename_and_trailing_separators();

            continue;
        }

        path_algorithms::append_v4(result.head, source_elem);

        head_status = detail::status_impl(result.head, &local_ec);
        if (BOOST_UNLIKELY(head_status.type() == filesystem::status_error))
            goto return_on_head_error;

        if (head_status.type() == filesystem::file_not_found)
        {
            result.head.remove_filename_and_trailing_separators();
            break;
        }
    }

skip_head:
    for (; itr != source_end; path_algorithms::increment_v4(itr))
    {
        path const& tail_elem = *itr;
        path_algorithms::append_v4(result.tail, tail_elem);
        // for a later optimization, track if any dot or dot-dot elements are present
        if (!result.tail_has_dots && (path_algorithms::compare_v4(tail_elem, dot_p) == 0 || path_algorithms::compare_v4(tail_elem, dot_dot_p) == 0))
            result.tail_has_dots = true;
    }

    return result;
}

BOOST_FILESYSTEM_DECL bool possible_large_file_size_support()
{
    return true;
}

} // namespace detail
} // namespace filesystem
} // namespace boost

#include <boost/filesystem/detail/footer.hpp>
