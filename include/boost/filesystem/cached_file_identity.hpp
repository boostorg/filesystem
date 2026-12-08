//  boost/filesystem/cached_file_identity.hpp  -----------------------------------------//

//  Copyright 2026, The MathWorks Inc.

//  Distributed under the Boost Software License, Version 1.0.
//  See http://www.boost.org/LICENSE_1_0.txt

//  Library home page: http://www.boost.org/libs/filesystem

//--------------------------------------------------------------------------------------//

#ifndef BOOST_FILESYSTEM_CACHED_FILE_IDENTITY_HPP
#define BOOST_FILESYSTEM_CACHED_FILE_IDENTITY_HPP

#include <boost/filesystem/config.hpp>
#include <boost/cstdint.hpp>
#include <boost/container_hash/hash_fwd.hpp>
#include <cstddef>
#include <type_traits>
#if defined(BOOST_FILESYSTEM_WINDOWS_API)
#include <boost/smart_ptr/shared_ptr.hpp>
#endif

#include <boost/filesystem/detail/header.hpp> // must be the last #include

//--------------------------------------------------------------------------------------//

namespace boost {
namespace filesystem {

//! \cond
namespace detail {
struct cached_file_identity_access;
} // namespace detail
//! \endcond

//--------------------------------------------------------------------------------------//
//                                 cached_file_identity                                 //
//--------------------------------------------------------------------------------------//

/*!
 * \brief An object of type `cached_file_identity` identifies a file, as determined at the time of the query.
 *
 * Identities obtained for two paths compare equal if `equivalent()` would consider the paths to resolve to the same file,
 * except that the file size and last write time are not compared. Unlike `equivalent()`, identities can be ordered
 * and hashed, which allows finding equivalent files among many files without testing every pair of files.
 *
 * On ISO/IEC 9945 systems, the identity does not keep the file open, as `equivalent()` does not either. If the file
 * is removed after the identity is obtained, the file system may reuse its identifier for a different file, and
 * the identity of that file may compare equal to the cached identity.
 *
 * On Windows, file identifiers are only guaranteed to be unique while the file is open, so the identity keeps the file
 * open, as `equivalent()` does while comparing. The file is opened with sharing that allows other processes to read,
 * write, rename and delete it, although on file systems without POSIX delete semantics, such as SMB network shares,
 * a deleted file's name stays in use until the identity is destroyed. Copies of an identity share the open file,
 * which is closed when the last copy is destroyed.
 *
 * \sa \ref file_identity, \ref symlink_file_identity.
 */
class cached_file_identity
{
public:
    //! \name constructors
    //! @{

    /*!
     * \brief Default constructor.
     *
     * \post `*this` does not identify any file. `*this == cached_file_identity()` is `true`.
     */
    cached_file_identity() noexcept :
        m_device(0u),
        m_file_id(0u)
    {
    }

    /*!
     * \brief Copy constructor.
     *
     * \effects Copies the other `cached_file_identity` object. On Windows, the copy shares the open file with `rhs`.
     *
     * \post `*this == rhs` is `true`.
     *
     * \param rhs Object to copy from.
     */
    cached_file_identity(cached_file_identity const& rhs) noexcept = default;

    /*!
     * \brief Move constructor.
     *
     * \effects Moves from the other `cached_file_identity` object. On Windows, `*this` takes over the open file
     *          from `rhs`.
     *
     * \post `*this` is equal to the value `rhs` had before the operation.
     *
     * \param rhs Object to move from.
     */
    cached_file_identity(cached_file_identity&& rhs) noexcept = default;

    //! @}

    //! \name assignment
    //! @{

    /*!
     * \brief Copy assignment operator.
     *
     * \effects Copies the other `cached_file_identity` object. On Windows, `*this` releases the file it kept open,
     *          and shares the open file with `rhs`.
     *
     * \post `*this == rhs` is `true`.
     *
     * \param rhs Object to copy from.
     *
     * \returns `*this`.
     */
    cached_file_identity& operator=(cached_file_identity const& rhs) noexcept = default;

    /*!
     * \brief Move assignment operator.
     *
     * \effects Moves from the other `cached_file_identity` object. On Windows, `*this` releases the file it kept open,
     *          and takes over the open file from `rhs`.
     *
     * \post `*this` is equal to the value `rhs` had before the operation.
     *
     * \param rhs Object to move from.
     *
     * \returns `*this`.
     */
    cached_file_identity& operator=(cached_file_identity&& rhs) noexcept = default;

    //! @}

    //! \name comparison
    //! @{

    /*!
     * \param rhs Identity to compare with.
     *
     * \returns `true` if `*this` and `rhs` identify the same file, otherwise `false`.
     */
    bool operator==(cached_file_identity const& rhs) const noexcept
    {
        return m_device == rhs.m_device && m_file_id == rhs.m_file_id;
    }

    /*!
     * \param rhs Identity to compare with.
     *
     * \returns `!(*this == rhs)`.
     */
    bool operator!=(cached_file_identity const& rhs) const noexcept
    {
        return !(*this == rhs);
    }

    /*!
     * \param rhs Identity to compare with.
     *
     * \returns `true` if `*this` is ordered before `rhs`, otherwise `false`. The order is a strict total order that is
     *          consistent with `operator==`, but is otherwise unspecified.
     */
    bool operator<(cached_file_identity const& rhs) const noexcept
    {
        return m_device < rhs.m_device || (m_device == rhs.m_device && m_file_id < rhs.m_file_id);
    }

    /*!
     * \param rhs Identity to compare with.
     *
     * \returns `rhs < *this`.
     */
    bool operator>(cached_file_identity const& rhs) const noexcept
    {
        return rhs < *this;
    }

    /*!
     * \param rhs Identity to compare with.
     *
     * \returns `!(rhs < *this)`.
     */
    bool operator<=(cached_file_identity const& rhs) const noexcept
    {
        return !(rhs < *this);
    }

    /*!
     * \param rhs Identity to compare with.
     *
     * \returns `!(*this < rhs)`.
     */
    bool operator>=(cached_file_identity const& rhs) const noexcept
    {
        return !(*this < rhs);
    }

    //! @}

    //! \name hashing
    //! @{

#if !defined(BOOST_FILESYSTEM_DOXYGEN)
    // Note: Declared as a template to delay binding to Boost.ContainerHash functions and make the dependency optional
    template< typename Identity >
    friend typename std::enable_if<
        std::is_same< Identity, cached_file_identity >::value,
        std::size_t
    >::type hash_value(Identity const& id) noexcept
    {
        std::size_t seed = 0u;
        hash_combine(seed, id.m_device);
        hash_combine(seed, id.m_file_id);
        return seed;
    }
#else // !defined(BOOST_FILESYSTEM_DOXYGEN)
    /*!
     * \brief Computes a hash value for the identity.
     *
     * If for two identities, `a == b` then `hash_value(a) == hash_value(b)`. This allows identities to be used with
     * Boost.Hash.
     *
     * \param id The identity to compute hash for.
     *
     * \returns A hash value for the identity `id`.
     */
    friend std::size_t hash_value(cached_file_identity const& id) noexcept;
#endif // !defined(BOOST_FILESYSTEM_DOXYGEN)

    //! @}

    //! \cond
private:
    friend struct detail::cached_file_identity_access;

    //! Device ID or volume serial number
    boost::uint64_t m_device;
    //! File serial number or file index within the device
    boost::uint64_t m_file_id;
#if defined(BOOST_FILESYSTEM_WINDOWS_API)
    //! The open file, shared by the copies of the identity
    boost::shared_ptr< void > m_handle;
#endif
    //! \endcond
};

} // namespace filesystem

#if !defined(BOOST_FILESYSTEM_DOXYGEN)
namespace container_hash {

// Since the hash_value overload above is low priority, and since `cached_file_identity`
// becomes a described class when reflection is available, we need to explicitly specialize
// is_described_class to avoid the ambiguity with hash_value for described classes
template< >
struct is_described_class< filesystem::cached_file_identity > : std::false_type {};

} // namespace container_hash
#endif // !defined(BOOST_FILESYSTEM_DOXYGEN)

} // namespace boost

#include <boost/filesystem/detail/footer.hpp>

#endif // BOOST_FILESYSTEM_CACHED_FILE_IDENTITY_HPP
