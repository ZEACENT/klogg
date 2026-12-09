/*
 * Copyright (C) 2024 Anton Filimonov and other contributors
 *
 * This file is part of klogg.
 *
 * klogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * klogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with klogg.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef KLOGG_PLATFORM_FILES_H
#define KLOGG_PLATFORM_FILES_H

#include <cstdint>
#include <memory>
#include <optional>

#include <QDateTime>
#include <QFile>
#include <QFileDevice>
#include <QIODevice>
#include <QString>

namespace klogg::platform {

struct FileIdentity {
    std::uint64_t device = 0;
    std::uint64_t file = 0;
};

bool operator==( const FileIdentity& left, const FileIdentity& right );
bool operator!=( const FileIdentity& left, const FileIdentity& right );
std::optional<FileIdentity> fileIdentity( const QFileDevice& file );
std::optional<FileIdentity> fileIdentity( const QString& path );
// True only when `file` is an open handle whose pathname `path` has been
// deleted (unlinked / moved away / marked delete-pending on Windows). Returns
// false if `path` still refers to `file`, was externally replaced by another
// entry, or cannot be confirmed missing.
bool isFileDeletedAtPath( const QFileDevice& file, const QString& path );

enum class ReadOnlyFileOpenStatus : std::uint8_t { Opened, Missing, Failed, NotRegular };

struct ReadOnlyFileOpenResult {
    ReadOnlyFileOpenStatus status{ ReadOnlyFileOpenStatus::Failed };
    QString error;
};

// Classify the native open operation itself, not a later pathname lookup.
// On success QFile owns the descriptor; failures leave the closed file closed.
ReadOnlyFileOpenResult openFileReadOnly( QFile& file );

struct AcquiredFileMetadata {
    FileIdentity identity;
    qint64 size = 0;
    QDateTime modified;
};
struct RegularFileOpenResult {
    ReadOnlyFileOpenStatus status{ ReadOnlyFileOpenStatus::Failed };
    QString error;
    std::optional<AcquiredFileMetadata> metadata;
};

// Acquire once, validate the opened object, and report metadata from that handle.
// Never creates a file; permits replacement on Windows and rejects POSIX FIFOs
// without waiting for a writer. Call off the GUI thread: filesystem acquisition
// itself may block. An already-open QFile is rejected without altering ownership.
RegularFileOpenResult openRegularFileReadOnly( QFile& file );

// Open a QFile with shared deletion/rename access. On Windows this adds
// FILE_SHARE_DELETE to Qt's normal sharing contract, but QSaveFile replacement
// still requires suspending the destination writer. Other platforms use QFile::open().
bool openFileSharedForReplacement( QFile& file, QIODevice::OpenMode mode );

// Whether the platform uses exclusive file locks (Windows). When true, the
// "keep file closed" option is shown in preferences.
#ifdef Q_OS_WIN
constexpr bool hasExclusiveFileLocks = true;
#else
constexpr bool hasExclusiveFileLocks = false;
#endif

// Whether file-polling should be the default (true on Windows where
// filesystem notifications are less reliable).
#ifdef Q_OS_WIN
constexpr bool pollingEnabledDefault = true;
#else
constexpr bool pollingEnabledDefault = false;
#endif

// Secure filesystem objects for the current account without exposing platform
// ACL or mode-bit details to callers.
bool ensureOwnerOnlyDirectory( const QString& path );
bool restrictRegularFileToOwner( const QString& path );
bool ownerOnlyAccessIsEnforced( const QString& path );

// Independent read-only handle bound to an already-open regular file object.
// Survives pathname rename/unlink without reopening the pathname, supports
// thread-safe positional reads without disturbing the source QFile offset, and
// can be destroyed on any thread.
class SharedReadOnlyHandle final {
public:
    static std::shared_ptr<SharedReadOnlyHandle> duplicateFrom( const QFileDevice& file,
                                                                QString* error = nullptr );
    ~SharedReadOnlyHandle();

    SharedReadOnlyHandle( const SharedReadOnlyHandle& ) = delete;
    SharedReadOnlyHandle& operator=( const SharedReadOnlyHandle& ) = delete;

    // Positional thread-safe read at [offset, offset + maxLength).
    // Returns bytes read (0 at EOF, -1 on error).
    qint64 readAt( qint64 offset, char* buffer, qint64 maxLength,
                   QString* error = nullptr ) const;
    bool isValid() const noexcept;

private:
    struct Impl;
    explicit SharedReadOnlyHandle( std::unique_ptr<Impl> impl ) noexcept;
    std::unique_ptr<Impl> impl_;
};

// Best-effort hint that sequential scan bytes in [offset, offset + length) are
// no longer needed in the OS page cache (POSIX_FADV_DONTNEED on Linux).
void adviseDontNeed( const QFileDevice& file, qint64 offset, qint64 length ) noexcept;

} // namespace klogg::platform

#endif // KLOGG_PLATFORM_FILES_H
