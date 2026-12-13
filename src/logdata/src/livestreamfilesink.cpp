/*
 * Copyright (C) 2026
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

#include "livestreamfilesink.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTextCodec>

#include "ansicolorprocessor.h"
#include "log.h"
#include "qtcontainerindex.h"
#include "securecapturedirectory.h"
#include "stagedoutputfile.h"

namespace klogg {

namespace {

constexpr int kOutputFlushIntervalMs = 1000;
constexpr qint64 kExportSnapshotChunkBytes = 256LL * 1024;

bool isSafeCaptureIdChar( QChar ch )
{
    const ushort code = ch.unicode();
    return ( code >= 'a' && code <= 'z' ) || ( code >= 'A' && code <= 'Z' )
           || ( code >= '0' && code <= '9' ) || code == '-' || code == '_' || code == '.';
}

bool writeAllToCallback( const LiveStreamFileSink::ExportWrite& write, const QByteArray& bytes )
{
    if ( bytes.isEmpty() ) {
        return true;
    }
    return write( bytes ) == bytes.size();
}

bool writeAllToDevice( QIODevice* device, const QByteArray& bytes )
{
    if ( !device ) {
        return false;
    }
    qint64 offset = 0;
    while ( offset < bytes.size() ) {
        const auto written = device->write( bytes.constData() + offset, bytes.size() - offset );
        if ( written <= 0 ) {
            return false;
        }
        offset += written;
    }
    return true;
}

LinesCount countNewlines( const char* data, size_t size )
{
    uint64_t count = 0;
    for ( size_t i = 0; i < size; ++i ) {
        if ( data[ i ] == '\n' ) {
            ++count;
        }
    }
    return LinesCount{ count };
}

} // namespace

bool LiveStreamFileSink::isValidCaptureId( const QString& captureId )
{
    if ( captureId.isEmpty() || captureId.size() > 128 || captureId == QLatin1String( "." )
         || captureId == QLatin1String( ".." ) ) {
        return false;
    }
    return std::all_of( captureId.cbegin(), captureId.cend(), isSafeCaptureIdChar );
}

QString LiveStreamFileSink::defaultRootPath()
{
    return QDir( QDir::tempPath() ).filePath( QStringLiteral( "klogg_live" ) );
}

LiveStreamFileSink::LiveStreamFileSink( QString captureId, std::shared_ptr<LogData> logData,
                                        QString captureRoot, QObject* parent )
    : QObject( parent )
    , captureId_( std::move( captureId ) )
    , captureRoot_( captureRoot.isEmpty() ? defaultRootPath() : std::move( captureRoot ) )
    , logData_( std::move( logData ) )
{
    if ( !isValidCaptureId( captureId_ ) ) {
        throw std::invalid_argument( "Invalid live capture id" );
    }
    if ( !logData_ ) {
        throw std::invalid_argument( "LiveStreamFileSink requires a non-null LogData" );
    }

    QDir().mkpath( captureRoot_ );
    captureDirectory_ = QDir( captureRoot_ ).filePath( captureId_ );
    captureDir_ = std::make_unique<SecureCaptureDirectory>( captureDirectory_ );
    if ( !captureDir_->ensureExists() ) {
        throw std::runtime_error( "Failed to create secure live capture directory" );
    }

    tempCaptureLogPath_ = QDir( captureDirectory_ ).filePath( QStringLiteral( "capture.log" ) );
    activeBackingPath_ = tempCaptureLogPath_;

    if ( !openBackingFile( activeBackingPath_, false ) ) {
        throw std::runtime_error( "Failed to open live capture backing file" );
    }

    logData_->setLiveSource( true );
    if ( !logData_->attachManagedFile( activeBackingPath_ ) ) {
        throw std::runtime_error( "Failed to attach LogData to live capture backing file" );
    }

    flushTimer_.setSingleShot( false );
    flushTimer_.setInterval( kOutputFlushIntervalMs );
    connect( &flushTimer_, &QTimer::timeout, this, &LiveStreamFileSink::onFlushTimer );
}

LiveStreamFileSink::~LiveStreamFileSink()
{
    stopFlushTimer();
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    (void) backingFile_.flush();
    backingFile_.close();
    if ( stripMirror_.isValid() ) {
        (void) stripMirror_.flush();
        stripMirror_.close();
    }
}

bool LiveStreamFileSink::openBackingFile(
    const QString& path, bool truncate,
    const std::optional<klogg::platform::FileIdentity>& expectedIdentity )
{
    backingFile_.close();
    backingFile_ = RollingFileManager( path, rollingMaxFileSize_, rollingBackupCount_ );
    const bool opened = expectedIdentity.has_value()
        ? backingFile_.openExisting( expectedIdentity )
        : backingFile_.open( truncate );
    if ( !opened ) {
        return false;
    }
    activeBackingPath_ = path;
    return true;
}

bool LiveStreamFileSink::isBoundInPreserveMode() const
{
    return !boundOutputFile_.isEmpty() && outputAnsiMode_ == LiveLogSaveAnsiMode::Preserve;
}

bool LiveStreamFileSink::isBoundInStripMode() const
{
    return !boundOutputFile_.isEmpty() && outputAnsiMode_ == LiveLogSaveAnsiMode::Strip;
}

bool LiveStreamFileSink::isOutputActive() const
{
    return isBoundInPreserveMode() ? backingFile_.isValid()
                                   : ( isBoundInStripMode() && stripMirror_.isValid() );
}

LiveStreamFileSink::AppendResult LiveStreamFileSink::appendUtf8( const QByteArray& data )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    AppendResult result;
    if ( data.isEmpty() ) {
        return result;
    }

    if ( !flushTimer_.isActive() && isOutputActive() ) {
        startFlushTimer();
    }

    // Recover a deleted bound file before an incoming batch can trigger rotation
    // and close the dead handle (commit aa6fa136).
    if ( rollingMaxFileSize_ > 0 && isOutputActive() ) {
        (void) ensureBoundOutputFile();
    }

    if ( !backingFile_.isValid() ) {
        if ( isBoundInPreserveMode() ) {
            reportOutputError( OutputError::Write );
            result.outputFailure = OutputError::Write;
        }
        return result;
    }

    qint64 offset = 0;
    while ( offset < data.size() ) {
        const QByteArray remaining
            = offset == 0 ? data : QByteArray::fromRawData( data.constData() + offset,
                                                            static_cast<int>( data.size() - offset ) );
        const auto written = backingFile_.write( remaining );
        if ( written <= 0 ) {
            if ( isBoundInPreserveMode() ) {
                reportOutputError( OutputError::Write );
                result.outputFailure = OutputError::Write;
            }
            break;
        }

        const bool chunkRotated = backingFile_.rotated();
        if ( !backingFile_.flush() ) {
            if ( isBoundInPreserveMode() ) {
                reportOutputError( OutputError::Flush );
                result.outputFailure = OutputError::Flush;
            }
        }

        const char* chunkPtr = data.constData() + offset;
        const auto chunkSize = static_cast<size_t>( written );
        result.acceptedBytes += written;
        result.committedBytes += written;
        result.committedLines += countNewlines( chunkPtr, chunkSize );
        if ( isBoundInPreserveMode() ) {
            result.outputBytes += written;
        }

        const auto chunkCopy = QByteArray( chunkPtr, static_cast<int>( written ) );
        journalExportBytes( chunkCopy );

        if ( chunkRotated ) {
            result.rotated = true;
            // Option A: rolling rotation resets LogData to the fresh active file,
            // matching Follow Mode on a logrotate-rotated single file.
            if ( !logData_->resetManagedFile( activeBackingPath_ ) ) {
                result.notificationFailed = true;
            }
        }
        else {
            const auto currentIdentity = backingFile_.currentFile()
                ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
                : std::nullopt;
            if ( !logData_->indexManagedAppend( chunkPtr, chunkSize,
                                                backingFile_.currentFileSize(),
                                                currentIdentity ) ) {
                result.notificationFailed = true;
            }
        }

        if ( isBoundInStripMode() ) {
            qint64 strippedBytes = 0;
            if ( const auto stripErr = writeStrippedMirrorBytes( chunkCopy, false, strippedBytes ) ) {
                reportOutputError( *stripErr );
                result.outputFailure = *stripErr;
            }
            result.outputBytes += strippedBytes;
        }

        offset += written;
    }

    return result;
}

LiveStreamFileSink::AppendResult LiveStreamFileSink::finishInput()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    stopFlushTimer();
    (void) ensureBoundOutputFile();

    AppendResult result;
    if ( backingFile_.isValid() && !backingFile_.flush() ) {
        if ( isBoundInPreserveMode() ) {
            reportOutputError( OutputError::Flush );
            result.outputFailure = OutputError::Flush;
        }
    }

    if ( isBoundInStripMode() ) {
        qint64 strippedBytes = 0;
        if ( const auto stripErr = writeStrippedMirrorBytes( {}, true, strippedBytes ) ) {
            reportOutputError( *stripErr );
            result.outputFailure = *stripErr;
        }
        result.outputBytes += strippedBytes;
    }

    logData_->flushManagedLoadingFinished();
    return result;
}

void LiveStreamFileSink::clear()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    stripPartialLine_.clear();

    if ( backingFile_.isValid() ) {
        if ( !backingFile_.clearIfCurrent() ) {
            (void) openBackingFile( activeBackingPath_, true );
        }
        (void) backingFile_.flush();
    }

    if ( isBoundInStripMode() && stripMirror_.isValid() ) {
        if ( !stripMirror_.clearIfCurrent() ) {
            stripMirror_.close();
            stripMirror_ = RollingFileManager( boundOutputFile_, rollingMaxFileSize_,
                                               rollingBackupCount_ );
            (void) stripMirror_.open( true );
        }
        (void) stripMirror_.flush();
    }

    if ( pendingExport_ && !pendingExport_->failure ) {
        pendingExport_->failure = ExportFailure::Cancelled;
        pendingExport_->tail.clear();
        pendingExport_->tailBytes = 0;
    }

    (void) logData_->resetManagedFile( activeBackingPath_ );
}

void LiveStreamFileSink::setRollingLimits( qint64 maxFileSize, int backupCount )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    const auto clampedMax = std::max<qint64>( 0, maxFileSize );
    const auto clampedBackups = std::max( 0, backupCount );
    if ( rollingMaxFileSize_ == clampedMax && rollingBackupCount_ == clampedBackups ) {
        return;
    }
    rollingMaxFileSize_ = clampedMax;
    rollingBackupCount_ = clampedBackups;

    if ( backingFile_.isValid() ) {
        (void) backingFile_.flush();
        const auto currentId = backingFile_.currentFile()
            ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
            : std::nullopt;
        backingFile_.close();
        backingFile_ = RollingFileManager( activeBackingPath_, rollingMaxFileSize_,
                                           rollingBackupCount_ );
        if ( !backingFile_.openExisting( currentId ) ) {
            (void) backingFile_.open( false );
        }
    }

    if ( isBoundInStripMode() && stripMirror_.isValid() ) {
        (void) stripMirror_.flush();
        const auto currentId = stripMirror_.currentFile()
            ? klogg::platform::fileIdentity( *stripMirror_.currentFile() )
            : std::nullopt;
        stripMirror_.close();
        stripMirror_ = RollingFileManager( boundOutputFile_, rollingMaxFileSize_,
                                           rollingBackupCount_ );
        if ( !stripMirror_.openExisting( currentId ) ) {
            (void) stripMirror_.open( false );
        }
    }
}

qint64 LiveStreamFileSink::rollingMaxFileSize() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return rollingMaxFileSize_;
}

int LiveStreamFileSink::rollingBackupCount() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return rollingBackupCount_;
}

bool LiveStreamFileSink::bindOutputFile( const QString& outputPath, LiveLogSaveAnsiMode ansiMode,
                                         OutputBindMode mode )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( outputPath.isEmpty() ) {
        return false;
    }

    const auto outputDir = QFileInfo( outputPath ).absoluteDir();
    if ( !QDir().mkpath( outputDir.absolutePath() ) ) {
        reportOutputError( OutputError::Open );
        return false;
    }

    if ( ansiMode == LiveLogSaveAnsiMode::Preserve ) {
        // Close any previous strip mirror.
        if ( stripMirror_.isValid() ) {
            (void) stripMirror_.flush();
            stripMirror_.close();
        }
        stripPartialLine_.clear();

        if ( mode == OutputBindMode::FreshSave ) {
            const auto snapshot = logData_->indexedContentSnapshot();
            if ( backingFile_.isValid() && backingFile_.refersToPath( outputPath ) ) {
                (void) backingFile_.suspendForReplacement( outputPath );
            }
            QSaveFile staged( outputPath );
            if ( !staged.open( QIODevice::WriteOnly ) ) {
                reportOutputError( OutputError::Open );
                return false;
            }
            const auto writeCb = [ &staged ]( const QByteArray& chunk ) -> qint64 {
                return writeAllToDevice( &staged, chunk ) ? chunk.size() : -1;
            };
            if ( snapshot
                 && !streamSnapshotToDevice( snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
                                             writeCb ) ) {
                staged.cancelWriting();
                reportOutputError( OutputError::Write );
                return false;
            }
            if ( !staged.commit() ) {
                reportOutputError( OutputError::Flush );
                return false;
            }
            const auto newIdentity = klogg::platform::fileIdentity( outputPath );
            const QString previousBacking = activeBackingPath_;
            if ( !openBackingFile( outputPath, false, newIdentity ) ) {
                reportOutputError( OutputError::Reopen );
                return false;
            }
            if ( !logData_->rebindManagedFile( outputPath, newIdentity, true ) ) {
                reportOutputError( OutputError::Reopen );
                return false;
            }
            if ( previousBacking == tempCaptureLogPath_ && previousBacking != outputPath ) {
                QFile::remove( previousBacking );
            }
        }
        else {
            // OutputBindMode::Restore: preserve existing destination file on disk.
            const bool destinationExists = QFileInfo::exists( outputPath );
            if ( destinationExists ) {
                const QString previousBacking = activeBackingPath_;
                if ( !openBackingFile( outputPath, false ) ) {
                    reportOutputError( OutputError::Open );
                    return false;
                }
                const auto restoredId = backingFile_.currentFile()
                    ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
                    : std::nullopt;
                if ( !logData_->rebindManagedFile( outputPath, restoredId, false ) ) {
                    reportOutputError( OutputError::Reopen );
                    return false;
                }
                if ( previousBacking == tempCaptureLogPath_ && previousBacking != outputPath ) {
                    QFile::remove( previousBacking );
                }
            }
            else {
                // Destination missing on restore: publish current capture (if any) without overwrite.
                const auto snapshot = logData_->indexedContentSnapshot();
                const auto pub = klogg::stagedoutput::publishSibling(
                    outputPath, [ &snapshot ]( QIODevice* device ) {
                        if ( !snapshot ) {
                            return true;
                        }
                        return streamSnapshotToDevice(
                            snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
                            [ device ]( const QByteArray& chunk ) -> qint64 {
                                return writeAllToDevice( device, chunk ) ? chunk.size() : -1;
                            } );
                    } );
                if ( pub.result != klogg::stagedoutput::Result::Published ) {
                    reportOutputError( OutputError::Open );
                    return false;
                }
                const QString previousBacking = activeBackingPath_;
                if ( !openBackingFile( outputPath, false, pub.identity ) ) {
                    reportOutputError( OutputError::Reopen );
                    return false;
                }
                if ( !logData_->rebindManagedFile( outputPath, pub.identity, true ) ) {
                    reportOutputError( OutputError::Reopen );
                    return false;
                }
                if ( previousBacking == tempCaptureLogPath_ && previousBacking != outputPath ) {
                    QFile::remove( previousBacking );
                }
            }
        }

        boundOutputFile_ = outputPath;
        outputAnsiMode_ = LiveLogSaveAnsiMode::Preserve;
        clearOutputError();
        startFlushTimer();
        return true;
    }

    // Scheme A (Strip ANSI):
    // Keep raw bytes in <captureRoot>/<captureId>/capture.log for LogData,
    // and write stripped plain-text output solely to <outputPath>.
    if ( activeBackingPath_ != tempCaptureLogPath_ ) {
        const auto snapshot = logData_->indexedContentSnapshot();
        QSaveFile stagedTemp( tempCaptureLogPath_ );
        if ( !stagedTemp.open( QIODevice::WriteOnly ) ) {
            reportOutputError( OutputError::Open );
            return false;
        }
        if ( snapshot
             && !streamSnapshotToDevice(
                 snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
                 [ &stagedTemp ]( const QByteArray& chunk ) -> qint64 {
                     return writeAllToDevice( &stagedTemp, chunk ) ? chunk.size() : -1;
                 } ) ) {
            stagedTemp.cancelWriting();
            reportOutputError( OutputError::Write );
            return false;
        }
        if ( !stagedTemp.commit() ) {
            reportOutputError( OutputError::Flush );
            return false;
        }
        const auto tempId = klogg::platform::fileIdentity( tempCaptureLogPath_ );
        if ( !openBackingFile( tempCaptureLogPath_, false, tempId )
             || !logData_->rebindManagedFile( tempCaptureLogPath_, tempId, true ) ) {
            reportOutputError( OutputError::Reopen );
            return false;
        }
    }

    stripMirror_.close();
    stripPartialLine_.clear();

    QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }

    if ( mode == OutputBindMode::FreshSave ) {
        const auto snapshot = logData_->indexedContentSnapshot();
        QSaveFile staged( outputPath );
        if ( !staged.open( QIODevice::WriteOnly ) ) {
            reportOutputError( OutputError::Open );
            return false;
        }
        const auto writeCb = [ &staged ]( const QByteArray& chunk ) -> qint64 {
            return writeAllToDevice( &staged, chunk ) ? chunk.size() : -1;
        };
        if ( snapshot
             && !streamSnapshotToDevice( snapshot, LiveLogSaveAnsiMode::Strip, codec, {}, writeCb ) ) {
            staged.cancelWriting();
            reportOutputError( OutputError::Write );
            return false;
        }
        if ( !staged.commit() ) {
            reportOutputError( OutputError::Flush );
            return false;
        }
        const auto publishedId = klogg::platform::fileIdentity( outputPath );
        stripMirror_ = RollingFileManager( outputPath, rollingMaxFileSize_, rollingBackupCount_ );
        if ( !stripMirror_.openExisting( publishedId ) ) {
            reportOutputError( OutputError::Reopen );
            return false;
        }
    }
    else {
        // OutputBindMode::Restore in Strip mode:
        // If temp capture.log was cleared (e.g. OS reboot) while outputPath
        // still exists on disk, seed capture.log from outputPath so previously
        // saved history remains visible in the restored tab.
        if ( QFileInfo::exists( outputPath ) ) {
            if ( backingFile_.currentFileSize() == 0 && QFileInfo( outputPath ).size() > 0 ) {
                QFile existing( outputPath );
                if ( klogg::platform::openFileSharedForReplacement( existing, QIODevice::ReadOnly ) ) {
                    QByteArray buf( static_cast<int>( kExportSnapshotChunkBytes ), Qt::Uninitialized );
                    while ( true ) {
                        const auto n = existing.read( buf.data(), buf.size() );
                        if ( n <= 0 ) break;
                        const auto slice = QByteArray::fromRawData( buf.constData(),
                                                                    static_cast<int>( n ) );
                        (void) backingFile_.write( slice );
                    }
                    (void) backingFile_.flush();
                    (void) logData_->resetManagedFile( activeBackingPath_ );
                }
            }
            stripMirror_ = RollingFileManager( outputPath, rollingMaxFileSize_,
                                               rollingBackupCount_ );
            if ( !stripMirror_.open( false ) ) {
                reportOutputError( OutputError::Open );
                return false;
            }
        }
        else {
            const auto snapshot = logData_->indexedContentSnapshot();
            const auto pub = klogg::stagedoutput::publishSibling(
                outputPath, [ &snapshot, codec ]( QIODevice* device ) {
                    if ( !snapshot ) {
                        return true;
                    }
                    return streamSnapshotToDevice(
                        snapshot, LiveLogSaveAnsiMode::Strip, codec, {},
                        [ device ]( const QByteArray& chunk ) -> qint64 {
                            return writeAllToDevice( device, chunk ) ? chunk.size() : -1;
                        } );
                } );
            if ( pub.result != klogg::stagedoutput::Result::Published ) {
                reportOutputError( OutputError::Open );
                return false;
            }
            stripMirror_ = RollingFileManager( outputPath, rollingMaxFileSize_,
                                               rollingBackupCount_ );
            if ( !stripMirror_.openExisting( pub.identity ) ) {
                reportOutputError( OutputError::Reopen );
                return false;
            }
        }
    }

    boundOutputFile_ = outputPath;
    outputAnsiMode_ = LiveLogSaveAnsiMode::Strip;
    clearOutputError();
    startFlushTimer();
    return true;
}

bool LiveStreamFileSink::ensureBoundOutputFile()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( boundOutputFile_.isEmpty() ) {
        return true;
    }
    if ( isBoundInPreserveMode() ) {
        if ( !backingFile_.isValid() || !backingFile_.isDeletedOnDisk() ) {
            return true;
        }
        return recreateDeletedPreserveOutput();
    }
    if ( isBoundInStripMode() ) {
        if ( !stripMirror_.isValid() || !stripMirror_.isDeletedOnDisk() ) {
            return true;
        }
        return recreateDeletedStripOutput();
    }
    return true;
}

bool LiveStreamFileSink::recreateDeletedPreserveOutput()
{
    const auto snapshot = logData_->indexedContentSnapshot();
    backingFile_.close();

    auto recreated = klogg::stagedoutput::recreateMissingOutput(
        boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_,
        [ &snapshot ]( QIODevice* device ) {
            if ( !snapshot ) {
                return true;
            }
            return streamSnapshotToDevice(
                snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
                [ device ]( const QByteArray& chunk ) -> qint64 {
                    return writeAllToDevice( device, chunk ) ? chunk.size() : -1;
                } );
        } );

    if ( recreated.result == klogg::stagedoutput::Result::DestinationExists ) {
        // Externally recreated concurrently: reattach cleanly without overwriting.
        if ( !openBackingFile( boundOutputFile_, false ) ) {
            reportOutputError( OutputError::Reopen );
            return false;
        }
        const auto newId = backingFile_.currentFile()
            ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
            : std::nullopt;
        (void) logData_->rebindManagedFile( boundOutputFile_, newId, false );
        return true;
    }

    if ( recreated.result != klogg::stagedoutput::Result::Published ) {
        reportOutputError( OutputError::Reopen );
        return false;
    }

    const auto newId = recreated.output.currentFile()
        ? klogg::platform::fileIdentity( *recreated.output.currentFile() )
        : std::nullopt;
    backingFile_ = std::move( recreated.output );
    activeBackingPath_ = boundOutputFile_;
    if ( !logData_->rebindManagedFile( boundOutputFile_, newId, true ) ) {
        reportOutputError( OutputError::Reopen );
        return false;
    }
    clearOutputError();
    return true;
}

bool LiveStreamFileSink::recreateDeletedStripOutput()
{
    const auto snapshot = logData_->indexedContentSnapshot();
    QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    stripMirror_.close();

    auto recreated = klogg::stagedoutput::recreateMissingOutput(
        boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_,
        [ &snapshot, codec ]( QIODevice* device ) {
            if ( !snapshot ) {
                return true;
            }
            return streamSnapshotToDevice(
                snapshot, LiveLogSaveAnsiMode::Strip, codec, {},
                [ device ]( const QByteArray& chunk ) -> qint64 {
                    return writeAllToDevice( device, chunk ) ? chunk.size() : -1;
                } );
        } );

    if ( recreated.result == klogg::stagedoutput::Result::DestinationExists ) {
        stripMirror_
            = RollingFileManager( boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_ );
        if ( !stripMirror_.open( false ) ) {
            reportOutputError( OutputError::Reopen );
            return false;
        }
        return true;
    }

    if ( recreated.result != klogg::stagedoutput::Result::Published ) {
        reportOutputError( OutputError::Reopen );
        return false;
    }

    stripMirror_ = std::move( recreated.output );
    clearOutputError();
    return true;
}

QString LiveStreamFileSink::boundOutputFile() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return boundOutputFile_;
}

LiveLogSaveAnsiMode LiveStreamFileSink::outputAnsiMode() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return outputAnsiMode_;
}

bool LiveStreamFileSink::hasActiveOutputBinding( const QString& outputPath,
                                                 LiveLogSaveAnsiMode ansiMode ) const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( boundOutputFile_.isEmpty() || outputAnsiMode_ != ansiMode || !isOutputActive() ) {
        return false;
    }
    if ( ansiMode == LiveLogSaveAnsiMode::Preserve ) {
        return backingFile_.refersToPath( outputPath );
    }
    return stripMirror_.refersToPath( outputPath );
}

std::optional<LiveStreamFileSink::OutputError> LiveStreamFileSink::outputError() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return lastOutputError_;
}

std::optional<LiveStreamFileSink::OutputError> LiveStreamFileSink::flushOutputForClose()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    stopFlushTimer();
    if ( backingFile_.isValid() && !backingFile_.flush() ) {
        reportOutputError( OutputError::Flush );
        return OutputError::Flush;
    }
    if ( isBoundInStripMode() && stripMirror_.isValid() && !stripMirror_.flush() ) {
        reportOutputError( OutputError::Flush );
        return OutputError::Flush;
    }
    return std::nullopt;
}

std::optional<LiveStreamFileSink::ExportCandidate>
LiveStreamFileSink::beginOutputExport( LiveLogSaveAnsiMode ansiMode, qint64 maximumTailBytes )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( pendingExport_.has_value() ) {
        return std::nullopt;
    }

    auto snapshot = logData_->indexedContentSnapshot();
    QTextCodec* codec = logData_->getDisplayEncoding();
    const QByteArray codecName = codec ? codec->name() : QByteArrayLiteral( "UTF-8" );

    PendingExport pending;
    pending.id = nextExportId_++;
    pending.firstTailSequence = nextExportSequence_;
    pending.maximumTailBytes = std::max<qint64>( 0, maximumTailBytes );
    pending.ansiMode = ansiMode;
    pending.codecName = codecName;

    ExportCandidate candidate;
    candidate.id = pending.id;
    candidate.firstTailSequence = pending.firstTailSequence;
    candidate.snapshot = std::move( snapshot );
    candidate.ansiMode = ansiMode;
    candidate.codecName = codecName;

    pendingExport_ = std::move( pending );
    return candidate;
}

LiveStreamFileSink::ExportTail LiveStreamFileSink::takeOutputExportTail( std::uint64_t candidateId )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    ExportTail result;
    if ( !pendingExport_ || pendingExport_->id != candidateId ) {
        result.failure = ExportFailure::Cancelled;
        return result;
    }
    if ( pendingExport_->failure ) {
        result.failure = pendingExport_->failure;
        return result;
    }
    while ( !pendingExport_->tail.empty() ) {
        auto batch = std::move( pendingExport_->tail.front() );
        pendingExport_->tail.pop_front();
        pendingExport_->tailBytes -= batch.rawBytes.size();
        result.batches.push_back( std::move( batch ) );
    }
    return result;
}

void LiveStreamFileSink::cancelOutputExport( std::uint64_t candidateId )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( pendingExport_ && pendingExport_->id == candidateId ) {
        pendingExport_.reset();
    }
}

LiveStreamFileSink::ExportActivation LiveStreamFileSink::publishStagedOutputExport(
    std::uint64_t candidateId, const QString& outputPath, ExportEncodingState encodingState,
    QSaveFile& stagedOutput, const std::function<void()>& afterPublish )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( !pendingExport_ || pendingExport_->id != candidateId ) {
        return { false, ExportFailure::Cancelled };
    }
    if ( pendingExport_->failure ) {
        const auto failure = *pendingExport_->failure;
        pendingExport_.reset();
        return { false, failure };
    }

    ExportCandidate candidate;
    candidate.id = pendingExport_->id;
    candidate.firstTailSequence = pendingExport_->firstTailSequence;
    candidate.ansiMode = pendingExport_->ansiMode;
    candidate.codecName = pendingExport_->codecName;
    candidate.prefilterPattern = pendingExport_->prefilterPattern;

    std::vector<ExportBatch> finalTail;
    while ( !pendingExport_->tail.empty() ) {
        finalTail.push_back( std::move( pendingExport_->tail.front() ) );
        pendingExport_->tail.pop_front();
    }
    pendingExport_->tailBytes = 0;

    const auto writeCb = [ &stagedOutput ]( const QByteArray& chunk ) -> qint64 {
        return writeAllToDevice( &stagedOutput, chunk ) ? chunk.size() : -1;
    };
    if ( !writeOutputExportBatches( candidate, finalTail, encodingState, writeCb )
         || !flushOutputExportTrailingPartial( candidate, encodingState, writeCb ) ) {
        stagedOutput.cancelWriting();
        pendingExport_.reset();
        return { false, ExportFailure::Write };
    }

    // Suspend any writer handle pointing to outputPath (required on Windows for QSaveFile::commit).
    std::optional<klogg::platform::FileIdentity> suspendedBackingId;
    std::optional<klogg::platform::FileIdentity> suspendedStripId;
    if ( backingFile_.isValid() && backingFile_.refersToPath( outputPath ) ) {
        suspendedBackingId = backingFile_.suspendForReplacement( outputPath );
    }
    if ( stripMirror_.isValid() && stripMirror_.refersToPath( outputPath ) ) {
        suspendedStripId = stripMirror_.suspendForReplacement( outputPath );
    }

    const bool committed = stagedOutput.commit();
    if ( !committed ) {
        if ( suspendedBackingId.has_value() ) {
            (void) openBackingFile( activeBackingPath_, false, suspendedBackingId );
        }
        if ( suspendedStripId.has_value() ) {
            stripMirror_
                = RollingFileManager( boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_ );
            (void) stripMirror_.openExisting( suspendedStripId );
        }
        pendingExport_.reset();
        return { false, ExportFailure::Publish };
    }

    if ( afterPublish ) {
        afterPublish();
    }

    const auto publishedIdentity = klogg::platform::fileIdentity( outputPath );
    const auto targetAnsiMode = candidate.ansiMode;
    pendingExport_.reset();

    if ( targetAnsiMode == LiveLogSaveAnsiMode::Preserve ) {
        if ( stripMirror_.isValid() ) {
            (void) stripMirror_.flush();
            stripMirror_.close();
        }
        stripPartialLine_.clear();

        const QString previousBacking = activeBackingPath_;
        if ( !openBackingFile( outputPath, false, publishedIdentity ) ) {
            reportOutputError( OutputError::Reopen );
            return { false, ExportFailure::PublishedReopen };
        }
        if ( !logData_->rebindManagedFile( outputPath, publishedIdentity, true ) ) {
            reportOutputError( OutputError::Reopen );
            return { false, ExportFailure::PublishedCutover };
        }
        if ( previousBacking == tempCaptureLogPath_ && previousBacking != outputPath ) {
            QFile::remove( previousBacking );
        }
    }
    else {
        // Strip mode: ensure backing stays on tempCaptureLogPath_, bind stripMirror_ to outputPath.
        if ( activeBackingPath_ != tempCaptureLogPath_ ) {
            const auto snapshot = logData_->indexedContentSnapshot();
            QSaveFile stagedTemp( tempCaptureLogPath_ );
            if ( !stagedTemp.open( QIODevice::WriteOnly ) ) {
                return { false, ExportFailure::PublishedCutover };
            }
            if ( snapshot
                 && !streamSnapshotToDevice(
                     snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
                     [ &stagedTemp ]( const QByteArray& chunk ) -> qint64 {
                         return writeAllToDevice( &stagedTemp, chunk ) ? chunk.size() : -1;
                     } ) ) {
                stagedTemp.cancelWriting();
                return { false, ExportFailure::PublishedCutover };
            }
            if ( !stagedTemp.commit() ) {
                return { false, ExportFailure::PublishedCutover };
            }
            const auto tempId = klogg::platform::fileIdentity( tempCaptureLogPath_ );
            if ( !openBackingFile( tempCaptureLogPath_, false, tempId )
                 || !logData_->rebindManagedFile( tempCaptureLogPath_, tempId, true ) ) {
                return { false, ExportFailure::PublishedCutover };
            }
        }

        stripMirror_.close();
        stripPartialLine_.clear();
        stripMirror_ = RollingFileManager( outputPath, rollingMaxFileSize_, rollingBackupCount_ );
        if ( !stripMirror_.openExisting( publishedIdentity ) ) {
            reportOutputError( OutputError::Reopen );
            return { false, ExportFailure::PublishedReopen };
        }
    }

    boundOutputFile_ = outputPath;
    outputAnsiMode_ = targetAnsiMode;
    clearOutputError();
    startFlushTimer();
    return { true, std::nullopt };
}

bool LiveStreamFileSink::writeOutputExportSnapshot( const ExportCandidate& candidate,
                                                    ExportEncodingState& state,
                                                    const ExportWrite& write,
                                                    const ExportCancelled& cancelled )
{
    state.nextTailSequence = candidate.firstTailSequence;
    if ( !candidate.snapshot || candidate.snapshot->byteSize() == 0 ) {
        return true;
    }

    const qint64 totalBytes = candidate.snapshot->byteSize();
    if ( candidate.ansiMode == LiveLogSaveAnsiMode::Preserve ) {
        qint64 offset = 0;
        while ( offset < totalBytes ) {
            if ( cancelled && cancelled() ) {
                return false;
            }
            const auto len = std::min<qint64>( kExportSnapshotChunkBytes, totalBytes - offset );
            const QByteArray chunk = candidate.snapshot->readBytes( offset, len );
            if ( !writeAllToCallback( write, chunk ) ) {
                return false;
            }
            offset += len;
        }
        return true;
    }

    // Strip mode: accumulate partial lines across chunks so ANSI sequences split
    // across chunk boundaries are stripped cleanly.
    QTextCodec* codec = QTextCodec::codecForName( candidate.codecName );
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    const QRegularExpression prefilter( candidate.prefilterPattern,
                                        QRegularExpression::CaseInsensitiveOption );

    qint64 offset = 0;
    while ( offset < totalBytes ) {
        if ( cancelled && cancelled() ) {
            return false;
        }
        const auto len = std::min<qint64>( kExportSnapshotChunkBytes, totalBytes - offset );
        const QByteArray chunk = candidate.snapshot->readBytes( offset, len );
        ExportBatch synthetic{ 0, chunk };
        if ( !writeOutputExportBatches( candidate, { synthetic }, state, write ) ) {
            return false;
        }
        offset += len;
    }
    // Reset nextTailSequence after synthetic snapshot batches.
    state.nextTailSequence = candidate.firstTailSequence;
    return true;
}

bool LiveStreamFileSink::writeOutputExportBatches( const ExportCandidate& candidate,
                                                   const std::vector<ExportBatch>& batches,
                                                   ExportEncodingState& state,
                                                   const ExportWrite& write )
{
    if ( batches.empty() ) {
        return true;
    }

    if ( candidate.ansiMode == LiveLogSaveAnsiMode::Preserve ) {
        for ( const auto& batch : batches ) {
            if ( batch.sequence != 0 && state.nextTailSequence.has_value()
                 && batch.sequence != *state.nextTailSequence ) {
                return false;
            }
            if ( batch.sequence != 0 ) {
                state.nextTailSequence = batch.sequence + 1;
            }
            if ( !writeAllToCallback( write, batch.rawBytes ) ) {
                return false;
            }
        }
        return true;
    }

    QTextCodec* codec = QTextCodec::codecForName( candidate.codecName );
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    const QRegularExpression prefilter( candidate.prefilterPattern,
                                        QRegularExpression::CaseInsensitiveOption );

    for ( const auto& batch : batches ) {
        if ( batch.sequence != 0 && state.nextTailSequence.has_value()
             && batch.sequence != *state.nextTailSequence ) {
            return false;
        }
        if ( batch.sequence != 0 ) {
            state.nextTailSequence = batch.sequence + 1;
        }

        state.partialLine.append( batch.rawBytes );
        QByteArray outBuffer;
        klogg::ContainerIndex start = 0;
        while ( true ) {
            const auto nl = state.partialLine.indexOf( '\n', start );
            if ( nl < 0 ) {
                break;
            }
            auto lineEnd = nl;
            if ( lineEnd > start && state.partialLine.at( lineEnd - 1 ) == '\r' ) {
                --lineEnd;
            }
            const QByteArray rawLine = state.partialLine.mid( start, lineEnd - start );
            outBuffer.append( formatStrippedLine( rawLine, codec, prefilter ) );
            outBuffer.append( '\n' );
            start = nl + 1;
        }
        if ( start > 0 ) {
            state.partialLine.remove( 0, start );
        }
        if ( !outBuffer.isEmpty() && !writeAllToCallback( write, outBuffer ) ) {
            return false;
        }
    }
    return true;
}

bool LiveStreamFileSink::flushOutputExportTrailingPartial( const ExportCandidate& candidate,
                                                           ExportEncodingState& state,
                                                           const ExportWrite& write )
{
    if ( candidate.ansiMode != LiveLogSaveAnsiMode::Strip || state.partialLine.isEmpty() ) {
        return true;
    }
    QTextCodec* codec = QTextCodec::codecForName( candidate.codecName );
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    const QRegularExpression prefilter( candidate.prefilterPattern,
                                        QRegularExpression::CaseInsensitiveOption );
    QByteArray rawLine = state.partialLine;
    if ( rawLine.endsWith( '\r' ) ) {
        rawLine.chop( 1 );
    }
    state.partialLine.clear();
    QByteArray out = formatStrippedLine( rawLine, codec, prefilter );
    out.append( '\n' );
    return writeAllToCallback( write, out );
}

bool LiveStreamFileSink::hasPendingOutputExport() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return pendingExport_.has_value();
}

QString LiveStreamFileSink::captureId() const
{
    return captureId_;
}

QString LiveStreamFileSink::captureDirectory() const
{
    return captureDirectory_;
}

QString LiveStreamFileSink::backingFilePath() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return activeBackingPath_;
}

std::shared_ptr<LogData> LiveStreamFileSink::logData() const
{
    return logData_;
}

void LiveStreamFileSink::deleteCaptureFiles()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    stopFlushTimer();
    if ( isBoundInPreserveMode() ) {
        // User's bound Preserve file must NEVER be deleted; only flush & close.
        (void) backingFile_.flush();
        backingFile_.close();
    }
    else {
        backingFile_.close();
        backingFile_.deleteAll();
    }
    if ( stripMirror_.isValid() ) {
        (void) stripMirror_.flush();
        stripMirror_.close();
    }
    if ( captureDir_ ) {
        (void) captureDir_->removeRecursively();
    }
}

void LiveStreamFileSink::journalExportBytes( const QByteArray& bytes )
{
    if ( !pendingExport_ || bytes.isEmpty() ) {
        return;
    }
    if ( pendingExport_->failure ) {
        return;
    }
    if ( pendingExport_->maximumTailBytes > 0
         && pendingExport_->tailBytes + bytes.size() > pendingExport_->maximumTailBytes ) {
        pendingExport_->failure = ExportFailure::TailOverflow;
        pendingExport_->tail.clear();
        pendingExport_->tailBytes = 0;
        return;
    }
    pendingExport_->tail.push_back( ExportBatch{ nextExportSequence_++, bytes } );
    pendingExport_->tailBytes += bytes.size();
}

std::optional<LiveStreamFileSink::OutputError>
LiveStreamFileSink::writeStrippedMirrorBytes( const QByteArray& bytes, bool flushTrailingPartial,
                                              qint64& outputBytesWritten )
{
    outputBytesWritten = 0;
    if ( !stripMirror_.isValid() ) {
        return OutputError::Write;
    }

    QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }

    stripPartialLine_.append( bytes );
    QByteArray outBuffer;
    klogg::ContainerIndex start = 0;
    while ( true ) {
        const auto nl = stripPartialLine_.indexOf( '\n', start );
        if ( nl < 0 ) {
            break;
        }
        auto lineEnd = nl;
        if ( lineEnd > start && stripPartialLine_.at( lineEnd - 1 ) == '\r' ) {
            --lineEnd;
        }
        outBuffer.append( formatStrippedLine( stripPartialLine_.mid( start, lineEnd - start ),
                                              codec, {} ) );
        outBuffer.append( '\n' );
        start = nl + 1;
    }
    if ( start > 0 ) {
        stripPartialLine_.remove( 0, start );
    }
    if ( flushTrailingPartial && !stripPartialLine_.isEmpty() ) {
        QByteArray tail = stripPartialLine_;
        if ( tail.endsWith( '\r' ) ) {
            tail.chop( 1 );
        }
        stripPartialLine_.clear();
        outBuffer.append( formatStrippedLine( tail, codec, {} ) );
        outBuffer.append( '\n' );
    }

    if ( outBuffer.isEmpty() ) {
        return std::nullopt;
    }

    qint64 offset = 0;
    while ( offset < outBuffer.size() ) {
        const QByteArray slice = offset == 0
            ? outBuffer
            : QByteArray::fromRawData( outBuffer.constData() + offset,
                                       static_cast<int>( outBuffer.size() - offset ) );
        const auto written = stripMirror_.write( slice );
        if ( written <= 0 ) {
            return OutputError::Write;
        }
        outputBytesWritten += written;
        offset += written;
    }
    if ( !stripMirror_.flush() ) {
        return OutputError::Flush;
    }
    return std::nullopt;
}

void LiveStreamFileSink::reportOutputError( OutputError error )
{
    const bool changed = !lastOutputError_.has_value() || *lastOutputError_ != error;
    lastOutputError_ = error;
    if ( changed ) {
        Q_EMIT outputHealthChanged( false, error );
    }
}

void LiveStreamFileSink::clearOutputError()
{
    if ( lastOutputError_.has_value() ) {
        const auto prev = *lastOutputError_;
        lastOutputError_.reset();
        Q_EMIT outputHealthChanged( true, prev );
    }
}

void LiveStreamFileSink::startFlushTimer()
{
    if ( !flushTimer_.isActive() ) {
        flushTimer_.start();
    }
}

void LiveStreamFileSink::stopFlushTimer()
{
    if ( flushTimer_.isActive() ) {
        flushTimer_.stop();
    }
}

void LiveStreamFileSink::onFlushTimer()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    (void) ensureBoundOutputFile();
    if ( backingFile_.isValid() && !backingFile_.flush() && isBoundInPreserveMode() ) {
        reportOutputError( OutputError::Flush );
    }
    if ( isBoundInStripMode() && stripMirror_.isValid() && !stripMirror_.flush() ) {
        reportOutputError( OutputError::Flush );
    }
}

QByteArray LiveStreamFileSink::formatStrippedLine( const QByteArray& rawLine, QTextCodec* codec,
                                                   const QRegularExpression& prefilter )
{
    QString text = codec ? codec->toUnicode( rawLine ) : QString::fromUtf8( rawLine );
    return processLogLine( std::move( text ), AnsiProcessingMode::Strip, prefilter ).text.toUtf8();
}

bool LiveStreamFileSink::streamSnapshotToDevice( const IndexedContentSnapshot::Ptr& snapshot,
                                                 LiveLogSaveAnsiMode ansiMode, QTextCodec* codec,
                                                 const QRegularExpression& prefilter,
                                                 const ExportWrite& write,
                                                 const ExportCancelled& cancelled )
{
    if ( !snapshot || snapshot->byteSize() == 0 ) {
        return true;
    }
    ExportCandidate candidate;
    candidate.snapshot = snapshot;
    candidate.ansiMode = ansiMode;
    candidate.codecName = codec ? codec->name() : QByteArrayLiteral( "UTF-8" );
    candidate.prefilterPattern = prefilter.pattern();
    ExportEncodingState state;
    if ( !writeOutputExportSnapshot( candidate, state, write, cancelled ) ) {
        return false;
    }
    return flushOutputExportTrailingPartial( candidate, state, write );
}

} // namespace klogg
