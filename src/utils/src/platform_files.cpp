#include "platform/platform_files.h"

#include <cerrno>
#include <cstdint>
#include <limits>
#include <mutex>
#include <system_error>
#include <vector>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QtGlobal>

#if defined( Q_OS_WIN )
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <aclapi.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace klogg::platform {
namespace {

class NativeDescriptorGuard final {
public:
    explicit NativeDescriptorGuard( int descriptor ) noexcept : descriptor_( descriptor ) {}
    ~NativeDescriptorGuard()
    {
        if ( descriptor_ >= 0 ) {
#if defined( Q_OS_WIN )
            _close( descriptor_ );
#else
            ::close( descriptor_ );
#endif
        }
    }
    NativeDescriptorGuard( const NativeDescriptorGuard& ) = delete;
    NativeDescriptorGuard& operator=( const NativeDescriptorGuard& ) = delete;
    void release() noexcept { descriptor_ = -1; }
private:
    int descriptor_;
};

#if defined( Q_OS_WIN )

class NativeHandle final {
public:
    explicit NativeHandle( HANDLE handle )
        : handle_( handle )
    {
    }

    ~NativeHandle()
    {
        if ( handle_ != INVALID_HANDLE_VALUE ) {
            CloseHandle( handle_ );
        }
    }

    NativeHandle( const NativeHandle& ) = delete;
    NativeHandle& operator=( const NativeHandle& ) = delete;

    NativeHandle( NativeHandle&& other ) noexcept
        : handle_( other.handle_ )
    {
        other.handle_ = INVALID_HANDLE_VALUE;
    }

    NativeHandle& operator=( NativeHandle&& other ) noexcept
    {
        if ( this != &other ) {
            if ( handle_ != INVALID_HANDLE_VALUE ) {
                CloseHandle( handle_ );
            }
            handle_ = other.handle_;
            other.handle_ = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    HANDLE get() const
    {
        return handle_;
    }

    HANDLE release()
    {
        const auto handle = handle_;
        handle_ = INVALID_HANDLE_VALUE;
        return handle;
    }

    explicit operator bool() const
    {
        return handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_{ INVALID_HANDLE_VALUE };
};

std::vector<std::uint8_t> currentUserToken()
{
    HANDLE rawToken = nullptr;
    if ( !OpenProcessToken( GetCurrentProcess(), TOKEN_QUERY, &rawToken ) ) {
        return {};
    }
    NativeHandle token( rawToken );

    DWORD requiredBytes = 0;
    GetTokenInformation( token.get(), TokenUser, nullptr, 0, &requiredBytes );
    if ( requiredBytes == 0 ) {
        return {};
    }

    std::vector<std::uint8_t> storage( requiredBytes );
    if ( !GetTokenInformation( token.get(), TokenUser, storage.data(), requiredBytes,
                               &requiredBytes ) ) {
        return {};
    }
    return storage;
}

PSID tokenUserSid( std::vector<std::uint8_t>& token )
{
    if ( token.empty() ) {
        return nullptr;
    }
    return reinterpret_cast<TOKEN_USER*>( token.data() )->User.Sid;
}

PACL ownerOnlyAcl( PSID owner, bool directory )
{
    EXPLICIT_ACCESSW access{};
    access.grfAccessPermissions = FILE_ALL_ACCESS;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = directory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>( owner );

    PACL acl = nullptr;
    if ( SetEntriesInAclW( 1, &access, nullptr, &acl ) != ERROR_SUCCESS ) {
        return nullptr;
    }
    return acl;
}

QString extendedNativePath( const QString& path )
{
    const auto nativePath = QDir::toNativeSeparators( path );
    if ( nativePath.startsWith( QStringLiteral( "\\\\?\\" ) )
         || nativePath.startsWith( QStringLiteral( "\\\\.\\" ) ) ) {
        return nativePath;
    }

    const auto absolutePath = QDir::toNativeSeparators(
        QFileInfo( path ).absoluteFilePath() );
    if ( absolutePath.startsWith( QStringLiteral( "\\\\" ) ) ) {
        return QStringLiteral( "\\\\?\\UNC\\" ) + absolutePath.mid( 2 );
    }
    return QStringLiteral( "\\\\?\\" ) + absolutePath;
}

std::optional<FileIdentity> fileIdentityForHandle( HANDLE handle )
{
    BY_HANDLE_FILE_INFORMATION info{};
    if ( !GetFileInformationByHandle( handle, &info ) ) {
        return std::nullopt;
    }
    const auto fileIndex = ( static_cast<std::uint64_t>( info.nFileIndexHigh ) << 32u )
                           | static_cast<std::uint64_t>( info.nFileIndexLow );
    return FileIdentity{ info.dwVolumeSerialNumber, fileIndex };
}

NativeHandle openObject( const QString& path, bool directory, DWORD access )
{
    const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT
                        | ( directory ? FILE_FLAG_BACKUP_SEMANTICS : 0 );
    const auto nativePath = extendedNativePath( path );
    return NativeHandle( CreateFileW(
        reinterpret_cast<LPCWSTR>( nativePath.utf16() ), access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags,
        nullptr ) );
}

bool objectMatchesKind( HANDLE handle, bool directory )
{
    BY_HANDLE_FILE_INFORMATION info{};
    if ( !GetFileInformationByHandle( handle, &info ) ) {
        return false;
    }
    if ( ( info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ) != 0 ) {
        return false;
    }
    const bool isDirectory = ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) != 0;
    return isDirectory == directory;
}

bool ownerMatchesCurrentUser( HANDLE handle, PSID currentUser )
{
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const auto result = GetSecurityInfo( handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                         &owner, nullptr, nullptr, nullptr, &descriptor );
    const bool matches
        = result == ERROR_SUCCESS && owner != nullptr && EqualSid( owner, currentUser );
    if ( descriptor != nullptr ) {
        LocalFree( descriptor );
    }
    return matches;
}

bool handleHasOwnerOnlyAccess( HANDLE handle, PSID currentUser, bool directory )
{
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const auto result = GetSecurityInfo(
        handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &dacl, nullptr, &descriptor );
    if ( result != ERROR_SUCCESS || descriptor == nullptr || owner == nullptr || dacl == nullptr
         || !EqualSid( owner, currentUser ) ) {
        if ( descriptor != nullptr ) {
            LocalFree( descriptor );
        }
        return false;
    }

    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    const bool protectedDacl
        = GetSecurityDescriptorControl( descriptor, &control, &revision )
          && ( control & SE_DACL_PROTECTED ) != 0;
    bool ownerOnly = protectedDacl && dacl->AceCount == 1;
    if ( ownerOnly ) {
        void* rawAce = nullptr;
        ownerOnly = GetAce( dacl, 0, &rawAce ) != FALSE && rawAce != nullptr;
        if ( ownerOnly ) {
            const auto* header = static_cast<ACE_HEADER*>( rawAce );
            ownerOnly = header->AceType == ACCESS_ALLOWED_ACE_TYPE;
            if ( ownerOnly ) {
                const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>( rawAce );
                ownerOnly = EqualSid( const_cast<DWORD*>( &ace->SidStart ), currentUser );
                if ( directory ) {
                    const auto inheritance = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
                    ownerOnly = ownerOnly && ( header->AceFlags & inheritance ) == inheritance;
                }
            }
        }
    }

    LocalFree( descriptor );
    return ownerOnly;
}

bool secureHandle( HANDLE handle, PSID currentUser, bool directory )
{
    if ( !objectMatchesKind( handle, directory )
         || !ownerMatchesCurrentUser( handle, currentUser ) ) {
        return false;
    }

    auto* acl = ownerOnlyAcl( currentUser, directory );
    if ( acl == nullptr ) {
        return false;
    }
    const auto result = SetSecurityInfo(
        handle, SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl,
        nullptr );
    LocalFree( acl );
    return result == ERROR_SUCCESS
           && handleHasOwnerOnlyAccess( handle, currentUser, directory );
}

#else

bool securePosixObject( const QString& path, bool directory )
{
    const auto encodedPath = QFile::encodeName( path );
    const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | ( directory ? O_DIRECTORY : 0 );
    // POSIX open() is variadic only for O_CREAT; this call never creates files.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int descriptor = ::open( encodedPath.constData(), flags );
    if ( descriptor < 0 ) {
        return false;
    }

    struct stat status{};
    const mode_t mode = directory ? 0700 : 0600;
    const bool secured = ::fstat( descriptor, &status ) == 0
                         && ( directory ? S_ISDIR( status.st_mode ) : S_ISREG( status.st_mode ) )
                         && status.st_uid == ::geteuid() && ::fchmod( descriptor, mode ) == 0;
    ::close( descriptor );
    return secured;
}

#endif

} // namespace

bool operator==( const FileIdentity& left, const FileIdentity& right )
{
    return left.device == right.device && left.file == right.file;
}

bool operator!=( const FileIdentity& left, const FileIdentity& right )
{
    return !( left == right );
}

std::optional<FileIdentity> fileIdentity( const QFileDevice& file )
{
    if ( !file.isOpen() ) {
        return std::nullopt;
    }
#if defined( Q_OS_WIN )
    const auto fileHandle = file.handle();
    if ( fileHandle < 0 || fileHandle > std::numeric_limits<int>::max() ) {
        return std::nullopt;
    }
    const auto nativeDescriptor = static_cast<int>( fileHandle );
    const auto nativeHandle = _get_osfhandle( nativeDescriptor );
    if ( nativeHandle == -1 ) {
        return std::nullopt;
    }
    return fileIdentityForHandle( reinterpret_cast<HANDLE>( nativeHandle ) );
#else
    struct stat info{};
    if ( ::fstat( file.handle(), &info ) != 0 ) {
        return std::nullopt;
    }
    return FileIdentity{ static_cast<std::uint64_t>( info.st_dev ),
                         static_cast<std::uint64_t>( info.st_ino ) };
#endif
}

std::optional<FileIdentity> fileIdentity( const QString& path )
{
#if defined( Q_OS_WIN )
    const auto nativePath = extendedNativePath( path );
    NativeHandle handle( CreateFileW(
        reinterpret_cast<LPCWSTR>( nativePath.utf16() ), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr ) );
    return handle ? fileIdentityForHandle( handle.get() ) : std::nullopt;
#else
    const auto encodedPath = QFile::encodeName( path );
    struct stat info{};
    if ( ::stat( encodedPath.constData(), &info ) != 0 ) {
        return std::nullopt;
    }
    return FileIdentity{ static_cast<std::uint64_t>( info.st_dev ),
                         static_cast<std::uint64_t>( info.st_ino ) };
#endif
}

bool isFileDeletedAtPath( const QFileDevice& file, const QString& path )
{
    if ( !file.isOpen() || path.isEmpty() ) {
        return false;
    }
    if ( !fileIdentity( file ).has_value() || fileIdentity( path ).has_value() ) {
        return false;
    }
#if defined( Q_OS_WIN )
    const auto fileHandle = file.handle();
    if ( fileHandle >= 0 && fileHandle <= std::numeric_limits<int>::max() ) {
        const auto nativeHandle = _get_osfhandle( static_cast<int>( fileHandle ) );
        if ( nativeHandle != -1 ) {
            FILE_STANDARD_INFO standardInfo{};
            if ( GetFileInformationByHandleEx( reinterpret_cast<HANDLE>( nativeHandle ),
                                               FileStandardInfo, &standardInfo,
                                               sizeof( standardInfo ) )
                 && standardInfo.DeletePending != FALSE ) {
                return true;
            }
        }
    }
    const auto nativePath = extendedNativePath( path );
    NativeHandle probe( CreateFileW(
        reinterpret_cast<LPCWSTR>( nativePath.utf16() ), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr ) );
    if ( probe ) {
        return false;
    }
    const auto error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
#else
    const auto encodedPath = QFile::encodeName( path );
    struct stat info{};
    if ( ::lstat( encodedPath.constData(), &info ) == 0 ) {
        return false;
    }
    const auto error = errno;
    return error == ENOENT || error == ENOTDIR;
#endif
}

ReadOnlyFileOpenResult openFileReadOnly( QFile& file )
{
    if ( file.isOpen() || file.fileName().isEmpty() ) {
        return { ReadOnlyFileOpenStatus::Failed,
                 QStringLiteral( "read-only open requires a closed file and a nonempty path" ) };
    }
#if defined( Q_OS_WIN )
    const auto nativePath = extendedNativePath( file.fileName() );
    const auto rawHandle
        = CreateFileW( reinterpret_cast<LPCWSTR>( nativePath.utf16() ), GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr );
    const auto openError = rawHandle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    NativeHandle handle( rawHandle );
    if ( !handle ) {
        const auto missing = openError == ERROR_FILE_NOT_FOUND || openError == ERROR_PATH_NOT_FOUND;
        return { missing ? ReadOnlyFileOpenStatus::Missing : ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString(
                     std::system_category().message( static_cast<int>( openError ) ) ) };
    }
    const auto descriptor = _open_osfhandle(
        reinterpret_cast<intptr_t>( handle.get() ), _O_RDONLY | _O_BINARY | _O_NOINHERIT );
    const auto descriptorError = errno;
    if ( descriptor == -1 ) {
        return { ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString( std::generic_category().message( descriptorError ) ) };
    }
    (void) handle.release(); // The CRT descriptor now owns the HANDLE.
#else
    const auto nativePath = QFile::encodeName( file.fileName() );
    int descriptor;
    int openError;
    while ( true ) {
        // POSIX open() is variadic for creation flags; these fixed flags never create files.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        descriptor = ::open( nativePath.constData(), O_RDONLY | O_CLOEXEC );
        openError = errno;
        if ( descriptor != -1 || openError != EINTR ) {
            break;
        }
    }
    if ( descriptor == -1 ) {
        const auto status = openError == ENOENT ? ReadOnlyFileOpenStatus::Missing
                                              : ReadOnlyFileOpenStatus::Failed;
        return { status, QString::fromStdString( std::generic_category().message( openError ) ) };
    }
#endif
    NativeDescriptorGuard descriptorOwner{ descriptor };
    if ( file.open( descriptor, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle ) ) {
        descriptorOwner.release();
        return { ReadOnlyFileOpenStatus::Opened, {} };
    }
    return { ReadOnlyFileOpenStatus::Failed, file.errorString() };
}

RegularFileOpenResult openRegularFileReadOnly( QFile& file )
{
    if ( file.isOpen() || file.fileName().isEmpty() ) {
        return { ReadOnlyFileOpenStatus::Failed,
                 QStringLiteral( "regular-file acquisition requires a closed file and a nonempty path" ), {} };
    }
#if defined( Q_OS_WIN )
    const auto nativePath = extendedNativePath( file.fileName() );
    const auto rawHandle = CreateFileW(
        reinterpret_cast<LPCWSTR>( nativePath.utf16() ), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr );
    const auto openError = rawHandle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    NativeHandle handle{ rawHandle };
    if ( !handle ) {
        const bool missing = openError == ERROR_FILE_NOT_FOUND || openError == ERROR_PATH_NOT_FOUND;
        return { missing ? ReadOnlyFileOpenStatus::Missing : ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString( std::system_category().message( static_cast<int>( openError ) ) ), {} };
    }
    if ( GetFileType( handle.get() ) != FILE_TYPE_DISK ) {
        return { ReadOnlyFileOpenStatus::NotRegular, QStringLiteral( "source is not a regular file" ), {} };
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if ( !GetFileInformationByHandle( handle.get(), &info ) ) {
        const auto error = GetLastError();
        return { ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString( std::system_category().message( static_cast<int>( error ) ) ), {} };
    }
    if ( ( info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ) != 0 ) {
        return { ReadOnlyFileOpenStatus::NotRegular, QStringLiteral( "source is not a regular file" ), {} };
    }
    const auto descriptor = _open_osfhandle(
        reinterpret_cast<intptr_t>( handle.get() ), _O_RDONLY | _O_BINARY | _O_NOINHERIT );
    const auto descriptorError = errno;
    if ( descriptor == -1 ) {
        return { ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString( std::generic_category().message( descriptorError ) ), {} };
    }
    (void) handle.release(); // The CRT descriptor now owns the HANDLE.
#else
    const auto nativePath = QFile::encodeName( file.fileName() );
    int descriptor;
    int openError;
    while ( true ) {
        // Fixed read-only flags never create files. NONBLOCK prevents a FIFO open
        // from waiting for a writer; it does not change regular-file read semantics.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        descriptor = ::open( nativePath.constData(), O_RDONLY | O_CLOEXEC | O_NONBLOCK );
        openError = errno;
        if ( descriptor != -1 || openError != EINTR ) break;
    }
    if ( descriptor == -1 ) {
        return { openError == ENOENT ? ReadOnlyFileOpenStatus::Missing : ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString( std::generic_category().message( openError ) ), {} };
    }
    struct stat info{};
    if ( ::fstat( descriptor, &info ) != 0 ) {
        const auto error = errno;
        ::close( descriptor );
        return { ReadOnlyFileOpenStatus::Failed,
                 QString::fromStdString( std::generic_category().message( error ) ), {} };
    }
    if ( !S_ISREG( info.st_mode ) ) {
        ::close( descriptor );
        return { ReadOnlyFileOpenStatus::NotRegular, QStringLiteral( "source is not a regular file" ), {} };
    }
#endif
    NativeDescriptorGuard descriptorOwner{ descriptor };
    if ( !file.open( descriptor, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle ) ) {
        return { ReadOnlyFileOpenStatus::Failed, file.errorString(), {} };
    }
    descriptorOwner.release();
    const auto identity = fileIdentity( file );
    const auto size = file.size();
    if ( !identity || size < 0 ) {
        file.close();
        return { ReadOnlyFileOpenStatus::Failed,
                 QStringLiteral( "acquired source metadata is unavailable" ), {} };
    }
    // QFileDevice queries its opened descriptor, unlike QFileInfo(path).
    return { ReadOnlyFileOpenStatus::Opened, {},
             AcquiredFileMetadata{ *identity, size, file.fileTime( QFileDevice::FileModificationTime ) } };
}

bool openFileSharedForReplacement( QFile& file, QIODevice::OpenMode mode )
{
#if defined( Q_OS_WIN )
    if ( file.isOpen() || file.fileName().isEmpty() ) {
        return false;
    }

    const bool read = mode.testFlag( QIODevice::ReadOnly );
    const bool write = mode.testFlag( QIODevice::WriteOnly );
    const bool newOnly = mode.testFlag( QIODevice::NewOnly );
    const bool existingOnly = mode.testFlag( QIODevice::ExistingOnly );
    if ( ( !read && !write ) || ( newOnly && existingOnly ) ) {
        return false;
    }

    DWORD access = 0;
    if ( read ) {
        access |= GENERIC_READ;
    }
    if ( write ) {
        access |= GENERIC_WRITE;
    }

    DWORD creation = OPEN_EXISTING;
    if ( newOnly ) {
        creation = CREATE_NEW;
    }
    else if ( existingOnly ) {
        creation = mode.testFlag( QIODevice::Truncate ) ? TRUNCATE_EXISTING
                                                        : OPEN_EXISTING;
    }
    else if ( write ) {
        creation = mode.testFlag( QIODevice::Truncate ) ? CREATE_ALWAYS
                                                        : OPEN_ALWAYS;
    }

    const auto nativePath = extendedNativePath( file.fileName() );
    NativeHandle handle( CreateFileW(
        reinterpret_cast<LPCWSTR>( nativePath.utf16() ), access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        creation, FILE_ATTRIBUTE_NORMAL, nullptr ) );
    if ( !handle ) {
        return false;
    }

    int descriptorFlags = _O_BINARY;
    if ( read && write ) {
        descriptorFlags |= _O_RDWR;
    }
    else if ( write ) {
        descriptorFlags |= _O_WRONLY;
    }
    else {
        descriptorFlags |= _O_RDONLY;
    }
    if ( mode.testFlag( QIODevice::Append ) ) {
        descriptorFlags |= _O_APPEND;
    }

    const auto descriptor = _open_osfhandle(
        reinterpret_cast<intptr_t>( handle.get() ), descriptorFlags );
    if ( descriptor == -1 ) {
        return false;
    }
    (void) handle.release();

    const auto adoptedMode
        = mode & ~( QIODevice::NewOnly | QIODevice::ExistingOnly
                    | QIODevice::Truncate );
    if ( file.open( descriptor, adoptedMode, QFileDevice::AutoCloseHandle ) ) {
        return true;
    }
    _close( descriptor );
    return false;
#else
    return file.open( mode );
#endif
}

bool ensureOwnerOnlyDirectory( const QString& path )
{
#if defined( Q_OS_WIN )
    auto token = currentUserToken();
    auto* currentUser = tokenUserSid( token );
    if ( currentUser == nullptr ) {
        return false;
    }

    auto directory = openObject( path, true, READ_CONTROL | WRITE_DAC );
    if ( !directory ) {
        auto* acl = ownerOnlyAcl( currentUser, true );
        if ( acl == nullptr ) {
            return false;
        }
        SECURITY_DESCRIPTOR descriptor{};
        const bool descriptorReady
            = InitializeSecurityDescriptor( &descriptor, SECURITY_DESCRIPTOR_REVISION )
              && SetSecurityDescriptorDacl( &descriptor, TRUE, acl, FALSE )
              && SetSecurityDescriptorControl( &descriptor, SE_DACL_PROTECTED,
                                                SE_DACL_PROTECTED );
        SECURITY_ATTRIBUTES attributes{ sizeof( SECURITY_ATTRIBUTES ), &descriptor, FALSE };
        const bool created = descriptorReady
                             && CreateDirectoryW(
                                 reinterpret_cast<LPCWSTR>( path.utf16() ), &attributes );
        const auto createError = GetLastError();
        LocalFree( acl );
        if ( !created && createError != ERROR_ALREADY_EXISTS ) {
            return false;
        }
        directory = openObject( path, true, READ_CONTROL | WRITE_DAC );
    }
    return directory && secureHandle( directory.get(), currentUser, true );
#else
    const auto encodedPath = QFile::encodeName( path );
    if ( ::mkdir( encodedPath.constData(), 0700 ) != 0 && errno != EEXIST ) {
        return false;
    }
    return securePosixObject( path, true );
#endif
}

bool restrictRegularFileToOwner( const QString& path )
{
#if defined( Q_OS_WIN )
    auto token = currentUserToken();
    auto* currentUser = tokenUserSid( token );
    if ( currentUser == nullptr ) {
        return false;
    }
    auto file = openObject( path, false, READ_CONTROL | WRITE_DAC );
    return file && secureHandle( file.get(), currentUser, false );
#else
    return securePosixObject( path, false );
#endif
}

bool ownerOnlyAccessIsEnforced( const QString& path )
{
#if defined( Q_OS_WIN )
    const QFileInfo info( path );
    if ( !info.exists() ) {
        return false;
    }
    const bool directory = info.isDir();
    auto token = currentUserToken();
    auto* currentUser = tokenUserSid( token );
    if ( currentUser == nullptr ) {
        return false;
    }
    auto object = openObject( path, directory, READ_CONTROL );
    return object && objectMatchesKind( object.get(), directory )
           && handleHasOwnerOnlyAccess( object.get(), currentUser, directory );
#else
    const auto encodedPath = QFile::encodeName( path );
    struct stat status{};
    if ( ::lstat( encodedPath.constData(), &status ) != 0 || status.st_uid != ::geteuid() ) {
        return false;
    }
    if ( S_ISDIR( status.st_mode ) ) {
        return ( status.st_mode & 0777 ) == 0700;
    }
    if ( S_ISREG( status.st_mode ) ) {
        return ( status.st_mode & 0777 ) == 0600;
    }
    return false;
#endif
}

struct SharedReadOnlyHandle::Impl {
#if defined( Q_OS_WIN )
    mutable std::mutex readMutex;
    HANDLE handle{ INVALID_HANDLE_VALUE };
    ~Impl()
    {
        if ( handle != INVALID_HANDLE_VALUE ) {
            CloseHandle( handle );
        }
    }
#else
    int fd{ -1 };
    ~Impl()
    {
        if ( fd >= 0 ) {
            ::close( fd );
        }
    }
#endif
};

SharedReadOnlyHandle::SharedReadOnlyHandle( std::unique_ptr<Impl> impl ) noexcept
    : impl_( std::move( impl ) )
{
}

SharedReadOnlyHandle::~SharedReadOnlyHandle() = default;

bool SharedReadOnlyHandle::isValid() const noexcept
{
    if ( !impl_ ) {
        return false;
    }
#if defined( Q_OS_WIN )
    return impl_->handle != INVALID_HANDLE_VALUE;
#else
    return impl_->fd >= 0;
#endif
}

std::shared_ptr<SharedReadOnlyHandle> SharedReadOnlyHandle::duplicateFrom( const QFileDevice& file,
                                                                           QString* error )
{
    const int sourceFd = file.handle();
    if ( sourceFd < 0 ) {
        if ( error ) {
            *error = QStringLiteral( "Source file handle is not open" );
        }
        return nullptr;
    }

#if defined( Q_OS_WIN )
    const auto osHandle = _get_osfhandle( sourceFd );
    if ( osHandle == -1 ) {
        if ( error ) {
            *error = QStringLiteral( "Cannot resolve native Windows handle" );
        }
        return nullptr;
    }
    HANDLE nativeSource = reinterpret_cast<HANDLE>( osHandle );
    HANDLE cloned = ReOpenFile( nativeSource, GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0 );
    if ( cloned == INVALID_HANDLE_VALUE ) {
        if ( !DuplicateHandle( GetCurrentProcess(), nativeSource, GetCurrentProcess(), &cloned,
                               GENERIC_READ, FALSE, 0 ) ) {
            if ( error ) {
                *error = QString::fromStdString(
                    std::system_category().message( static_cast<int>( GetLastError() ) ) );
            }
            return nullptr;
        }
    }
    auto impl = std::make_unique<Impl>();
    impl->handle = cloned;
    return std::shared_ptr<SharedReadOnlyHandle>( new SharedReadOnlyHandle( std::move( impl ) ) );
#else
    int clonedFd = -1;
#if defined( F_DUPFD_CLOEXEC )
    clonedFd = ::fcntl( sourceFd, F_DUPFD_CLOEXEC, 0 );
#else
    clonedFd = ::dup( sourceFd );
    if ( clonedFd >= 0 ) {
        ::fcntl( clonedFd, F_SETFD, FD_CLOEXEC );
    }
#endif
    if ( clonedFd < 0 ) {
        if ( error ) {
            *error = QString::fromStdString( std::generic_category().message( errno ) );
        }
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->fd = clonedFd;
    return std::shared_ptr<SharedReadOnlyHandle>( new SharedReadOnlyHandle( std::move( impl ) ) );
#endif
}

qint64 SharedReadOnlyHandle::readAt( qint64 offset, char* buffer, qint64 maxLength,
                                     QString* error ) const
{
    if ( !isValid() || offset < 0 || maxLength < 0 || ( maxLength > 0 && !buffer ) ) {
        if ( error ) {
            *error = QStringLiteral( "Invalid positional read arguments" );
        }
        return -1;
    }
    if ( maxLength == 0 ) {
        return 0;
    }

#if defined( Q_OS_WIN )
    const std::lock_guard<std::mutex> lock( impl_->readMutex );
    qint64 totalRead = 0;
    while ( totalRead < maxLength ) {
        LARGE_INTEGER targetPos{};
        targetPos.QuadPart = offset + totalRead;
        if ( !SetFilePointerEx( impl_->handle, targetPos, nullptr, FILE_BEGIN ) ) {
            if ( error ) {
                *error = QString::fromStdString(
                    std::system_category().message( static_cast<int>( GetLastError() ) ) );
            }
            return -1;
        }
        const auto remaining = maxLength - totalRead;
        const auto chunk = static_cast<DWORD>(
            std::min<qint64>( remaining, std::numeric_limits<DWORD>::max() ) );
        DWORD bytesRead = 0;
        if ( !ReadFile( impl_->handle, buffer + totalRead, chunk, &bytesRead, nullptr ) ) {
            if ( error ) {
                *error = QString::fromStdString(
                    std::system_category().message( static_cast<int>( GetLastError() ) ) );
            }
            return -1;
        }
        if ( bytesRead == 0 ) {
            break;
        }
        totalRead += static_cast<qint64>( bytesRead );
    }
    return totalRead;
#else
    qint64 totalRead = 0;
    while ( totalRead < maxLength ) {
        const auto remaining = maxLength - totalRead;
        const auto chunk = static_cast<size_t>(
            std::min<qint64>( remaining, static_cast<qint64>( std::numeric_limits<int>::max() ) ) );
        const auto ret = ::pread( impl_->fd, buffer + totalRead, chunk,
                                  static_cast<off_t>( offset + totalRead ) );
        if ( ret < 0 ) {
            if ( errno == EINTR ) {
                continue;
            }
            if ( error ) {
                *error = QString::fromStdString( std::generic_category().message( errno ) );
            }
            return -1;
        }
        if ( ret == 0 ) {
            break;
        }
        totalRead += static_cast<qint64>( ret );
    }
    return totalRead;
#endif
}

void adviseDontNeed( const QFileDevice& file, qint64 offset, qint64 length ) noexcept
{
#if defined( Q_OS_LINUX )
    const int fileDescriptor = file.handle();
    if ( fileDescriptor >= 0 && offset >= 0 && length > 0 ) {
        (void)::posix_fadvise( fileDescriptor, static_cast<off_t>( offset ),
                               static_cast<off_t>( length ), POSIX_FADV_DONTNEED );
    }
#else
    Q_UNUSED( file );
    Q_UNUSED( offset );
    Q_UNUSED( length );
#endif
}

} // namespace klogg::platform
