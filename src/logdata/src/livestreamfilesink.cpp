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
#include <atomic>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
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

std::mutex& activeCaptureMutex()
{
    static std::mutex captureMutex;
    return captureMutex;
}

std::set<QString>& activeCapturePaths()
{
    static std::set<QString> paths;
    return paths;
}

std::mutex& cleanupWorkersMutex()
{
    static std::mutex workersMutex;
    return workersMutex;
}

QString captureLeaseLockPath( const QString& captureDirPath )
{
    const QFileInfo dirInfo( QDir::cleanPath( captureDirPath ) );
    return QDir( dirInfo.path() ).filePath( QStringLiteral( ".%1.lock" ).arg( dirInfo.fileName() ) );
}

bool isManagerOpen( const RollingFileManager& manager )
{
    return manager.isValid() && manager.isOpen();
}

bool migrateLegacySegmentsIfNeeded( const QString& captureDirPath, const QString& captureLogPath )
{
    const QFileInfo existingCapture( captureLogPath );
    if ( existingCapture.exists() && existingCapture.size() > 0 ) {
        return true;
    }

    QDir dir( captureDirPath );
    if ( !dir.exists() ) {
        return true;
    }

    static const QRegularExpression segmentPattern( QStringLiteral( "^segment_(\\d+)\\.log$" ) );
    struct LegacySegment {
        quint64 index = 0;
        QString filePath;
    };
    std::vector<LegacySegment> segments;
    const QStringList entries = dir.entryList( QDir::Files | QDir::NoDotAndDotDot );
    for ( const auto& entry : entries ) {
        const auto match = segmentPattern.match( entry );
        if ( !match.hasMatch() ) {
            continue;
        }
        bool parsed = false;
        const quint64 segmentIndex = match.captured( 1 ).toULongLong( &parsed );
        if ( parsed ) {
            segments.push_back( LegacySegment{ segmentIndex, dir.filePath( entry ) } );
        }
    }
    if ( segments.empty() ) {
        return true;
    }

    std::sort( segments.begin(), segments.end(),
               []( const LegacySegment& lhs, const LegacySegment& rhs ) {
                   return lhs.index < rhs.index;
               } );

    QSaveFile staged( captureLogPath );
    if ( !staged.open( QIODevice::WriteOnly ) ) {
        LOG_WARNING << "Failed to stage legacy capture segment migration for "
                    << captureDirPath.toStdString();
        return false;
    }

    QByteArray buffer( static_cast<int>( kExportSnapshotChunkBytes ), Qt::Uninitialized );
    bool hasWrittenSegment = false;
    bool previousEndedWithNewline = true;
    for ( const auto& segment : segments ) {
        QFile reader( segment.filePath );
        if ( !klogg::platform::openFileSharedForReplacement( reader, QIODevice::ReadOnly ) ) {
            staged.cancelWriting();
            LOG_WARNING << "Failed to open legacy capture segment "
                        << segment.filePath.toStdString();
            return false;
        }
        // Legacy CaptureStore sealed each segment's trailing bytes as a distinct
        // record even without a trailing LF; preserve that boundary before the
        // next segment begins.
        if ( hasWrittenSegment && !previousEndedWithNewline ) {
            if ( staged.write( "\n", 1 ) != 1 ) {
                staged.cancelWriting();
                LOG_WARNING << "Failed to write migrated segment boundary "
                            << captureLogPath.toStdString();
                return false;
            }
            previousEndedWithNewline = true;
        }
        bool segmentHadBytes = false;
        while ( true ) {
            const auto bytesRead = reader.read( buffer.data(), buffer.size() );
            if ( bytesRead < 0 ) {
                staged.cancelWriting();
                LOG_WARNING << "Failed to read legacy capture segment "
                            << segment.filePath.toStdString();
                return false;
            }
            if ( bytesRead == 0 ) {
                if ( !reader.atEnd() ) {
                    staged.cancelWriting();
                    LOG_WARNING << "Unexpected short read in legacy capture segment "
                                << segment.filePath.toStdString();
                    return false;
                }
                break;
            }
            segmentHadBytes = true;
            previousEndedWithNewline = buffer.at( static_cast<int>( bytesRead - 1 ) ) == '\n';
            qint64 offset = 0;
            while ( offset < bytesRead ) {
                const auto written
                    = staged.write( buffer.constData() + offset, bytesRead - offset );
                if ( written <= 0 ) {
                    staged.cancelWriting();
                    LOG_WARNING << "Failed to write migrated capture log "
                                << captureLogPath.toStdString();
                    return false;
                }
                offset += written;
            }
        }
        if ( !segmentHadBytes ) {
            // Legacy CaptureStore treated a 0-byte segment file as one sealed empty row.
            if ( staged.write( "\n", 1 ) != 1 ) {
                staged.cancelWriting();
                LOG_WARNING << "Failed to write migrated empty legacy segment "
                            << captureLogPath.toStdString();
                return false;
            }
            previousEndedWithNewline = true;
        }
        hasWrittenSegment = true;
    }

    if ( !staged.commit() ) {
        LOG_WARNING << "Failed to commit migrated capture log " << captureLogPath.toStdString();
        return false;
    }

    for ( const auto& segment : segments ) {
        (void) QFile::remove( segment.filePath );
    }
    return true;
}

std::vector<std::thread>& cleanupWorkers()
{
    static std::vector<std::thread> workers;
    return workers;
}

std::atomic<bool>& cleanupShuttingDown()
{
    static std::atomic<bool> shuttingDown{ false };
    return shuttingDown;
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
         || captureId == QLatin1String( ".." ) || QDir::isAbsolutePath( captureId )
         || captureId.endsWith( QLatin1Char( '.' ) )
         || captureId.endsWith( QLatin1Char( ' ' ) ) ) {
        return false;
    }

    for ( const auto character : captureId ) {
        if ( character.unicode() < 0x20
             || QStringLiteral( "/\\:*?\"<>|" ).contains( character ) ) {
            return false;
        }
    }

    const auto deviceName = captureId.section( QLatin1Char( '.' ), 0, 0 ).toUpper();
    static const QSet<QString> reservedDeviceNames{
        QStringLiteral( "CON" ), QStringLiteral( "PRN" ), QStringLiteral( "AUX" ),
        QStringLiteral( "NUL" ), QStringLiteral( "COM1" ), QStringLiteral( "COM2" ),
        QStringLiteral( "COM3" ), QStringLiteral( "COM4" ), QStringLiteral( "COM5" ),
        QStringLiteral( "COM6" ), QStringLiteral( "COM7" ), QStringLiteral( "COM8" ),
        QStringLiteral( "COM9" ), QStringLiteral( "LPT1" ), QStringLiteral( "LPT2" ),
        QStringLiteral( "LPT3" ), QStringLiteral( "LPT4" ), QStringLiteral( "LPT5" ),
        QStringLiteral( "LPT6" ), QStringLiteral( "LPT7" ), QStringLiteral( "LPT8" ),
        QStringLiteral( "LPT9" ),
    };
    return !reservedDeviceNames.contains( deviceName );
}

QString LiveStreamFileSink::defaultRootPath()
{
    return QDir( QDir::tempPath() ).filePath( QStringLiteral( "klogg_live" ) );
}

void LiveStreamFileSink::cleanupUnusedCapturesAsync( const QSet<QString>& retainedCaptureIds,
                                                     const QString& captureRoot )
{
    const QString rootPath = captureRoot.isEmpty() ? defaultRootPath() : captureRoot;
    QDir rootDir( rootPath );
    if ( !rootDir.exists() ) {
        return;
    }

    const QStringList entries = rootDir.entryList( QDir::Dirs | QDir::NoDotAndDotDot );
    std::vector<QString> candidates;
    {
        std::lock_guard<std::mutex> lock( activeCaptureMutex() );
        for ( const auto& entry : entries ) {
            if ( !isValidCaptureId( entry ) || retainedCaptureIds.contains( entry ) ) {
                continue;
            }
            const QString dirPath = QDir::cleanPath( rootDir.filePath( entry ) );
            if ( activeCapturePaths().count( dirPath ) != 0 ) {
                continue;
            }
            candidates.push_back( dirPath );
        }
    }

    if ( candidates.empty() || cleanupShuttingDown().load() ) {
        return;
    }

    std::lock_guard<std::mutex> lock( cleanupWorkersMutex() );
    if ( cleanupShuttingDown().load() ) {
        return;
    }
    cleanupWorkers().emplace_back( [ paths = std::move( candidates ) ]() {
        for ( const auto& path : paths ) {
            if ( cleanupShuttingDown().load() ) {
                break;
            }
            {
                std::lock_guard<std::mutex> activeLock( activeCaptureMutex() );
                if ( activeCapturePaths().count( path ) != 0 ) {
                    continue;
                }
            }
            // Hold a sibling per-capture process lease through removal so a
            // second application instance never deletes an active unsaved capture.
            QLockFile cleanupGate( captureLeaseLockPath( path ) );
            cleanupGate.setStaleLockTime( 0 );
            if ( !cleanupGate.tryLock( 0 ) ) {
                continue;
            }
            {
                std::lock_guard<std::mutex> activeLock( activeCaptureMutex() );
                if ( activeCapturePaths().count( path ) != 0 ) {
                    cleanupGate.unlock();
                    continue;
                }
            }
            SecureCaptureDirectory dir( path );
            if ( dir.bindExisting() ) {
                (void) dir.removeRecursively();
            }
            cleanupGate.unlock();
        }
    } );
}

void LiveStreamFileSink::shutdownBackgroundWorkers()
{
    cleanupShuttingDown().store( true );
    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> lock( cleanupWorkersMutex() );
        workers.swap( cleanupWorkers() );
    }
    for ( auto& worker : workers ) {
        if ( worker.joinable() ) {
            worker.join();
        }
    }
    cleanupShuttingDown().store( false );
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
    captureDirectory_ = QDir::cleanPath( QDir( captureRoot_ ).filePath( captureId_ ) );
    {
        std::lock_guard<std::mutex> lock( activeCaptureMutex() );
        if ( activeCapturePaths().count( captureDirectory_ ) != 0 ) {
            throw std::runtime_error( "Live capture directory is already active in this process" );
        }
        activeCapturePaths().insert( captureDirectory_ );
    }
    const auto releaseOwnership = [ this ]() {
        backingFile_.close();
        if ( processLease_ ) {
            processLease_->unlock();
            processLease_.reset();
        }
        std::lock_guard<std::mutex> lock( activeCaptureMutex() );
        activeCapturePaths().erase( captureDirectory_ );
    };

    processLease_ = std::make_unique<QLockFile>( captureLeaseLockPath( captureDirectory_ ) );
    processLease_->setStaleLockTime( 0 );
    if ( !processLease_->tryLock( 0 ) ) {
        processLease_.reset();
        releaseOwnership();
        throw std::runtime_error( "Failed to acquire live capture directory lease" );
    }

    captureDir_ = std::make_unique<SecureCaptureDirectory>( captureDirectory_ );
    if ( !captureDir_->ensureExists() ) {
        releaseOwnership();
        throw std::runtime_error( "Failed to create secure live capture directory" );
    }

    tempCaptureLogPath_ = QDir( captureDirectory_ ).filePath( QStringLiteral( "capture.log" ) );
    activeBackingPath_ = tempCaptureLogPath_;

    if ( !migrateLegacySegmentsIfNeeded( captureDirectory_, tempCaptureLogPath_ ) ) {
        releaseOwnership();
        throw std::runtime_error( "Failed to migrate legacy live capture segments" );
    }

    if ( !openBackingFile( activeBackingPath_, false ) ) {
        releaseOwnership();
        throw std::runtime_error( "Failed to open live capture backing file" );
    }

    syncTrailingNewlineStateFromFile( activeBackingPath_ );
    pendingGenerationSeparator_ = !lastWrittenByteWasNewline_;

    if ( !logData_->attachManagedFile( activeBackingPath_ ) ) {
        releaseOwnership();
        throw std::runtime_error( "Failed to attach LogData to live capture backing file" );
    }

    flushTimer_.setSingleShot( false );
    flushTimer_.setInterval( kOutputFlushIntervalMs );
    connect( &flushTimer_, &QTimer::timeout, this, &LiveStreamFileSink::onFlushTimer );
}

LiveStreamFileSink::~LiveStreamFileSink()
{
    stopFlushTimer();
    {
        std::lock_guard<std::recursive_mutex> lock( mutex_ );
        (void) backingFile_.flush();
        backingFile_.close();
        if ( isManagerOpen( stripMirror_ ) ) {
            (void) stripMirror_.flush();
            stripMirror_.close();
        }
    }
    if ( processLease_ ) {
        processLease_->unlock();
        processLease_.reset();
    }
    std::lock_guard<std::mutex> lock( activeCaptureMutex() );
    activeCapturePaths().erase( captureDirectory_ );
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

IndexedContentSnapshot::Ptr LiveStreamFileSink::syncedSnapshot()
{
    if ( isManagerOpen( backingFile_ ) && !backingFile_.isDeletedOnDisk() ) {
        (void) logData_->syncManagedFileForSnapshot( backingFile_.currentFileSize() );
    }
    return logData_->indexedContentSnapshot();
}

bool LiveStreamFileSink::prepareTempRawBacking(
    RollingFileManager& outTempBacking,
    std::optional<klogg::platform::FileIdentity>& outTempId )
{
    const auto snapshot = syncedSnapshot();
    QSaveFile stagedTemp( tempCaptureLogPath_ );
    if ( !stagedTemp.open( QIODevice::WriteOnly ) ) {
        return false;
    }
    if ( snapshot
         && !streamSnapshotToDevice(
             snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
             [ &stagedTemp ]( const QByteArray& chunk ) -> qint64 {
                 return writeAllToDevice( &stagedTemp, chunk ) ? chunk.size() : -1;
             } ) ) {
        stagedTemp.cancelWriting();
        return false;
    }
    const auto stagedId = klogg::platform::fileIdentity( stagedTemp );
    if ( !stagedTemp.commit() ) {
        return false;
    }
    RollingFileManager candidateTemp( tempCaptureLogPath_, rollingMaxFileSize_,
                                      rollingBackupCount_ );
    if ( !candidateTemp.openExisting( stagedId ) ) {
        return false;
    }
    outTempBacking = std::move( candidateTemp );
    outTempId = stagedId;
    return true;
}

void LiveStreamFileSink::syncTrailingNewlineStateFromFile( const QString& path )
{
    QFile probe( path );
    if ( !klogg::platform::openFileSharedForReplacement( probe, QIODevice::ReadOnly ) ) {
        lastWrittenByteWasNewline_ = true;
        return;
    }
    const qint64 fileSize = probe.size();
    if ( fileSize <= 0 ) {
        lastWrittenByteWasNewline_ = true;
        return;
    }
    if ( !probe.seek( fileSize - 1 ) ) {
        lastWrittenByteWasNewline_ = true;
        return;
    }
    const QByteArray lastByte = probe.read( 1 );
    lastWrittenByteWasNewline_ = lastByte.size() == 1 && lastByte.at( 0 ) == '\n';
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
    return isBoundInPreserveMode() ? isManagerOpen( backingFile_ )
                                   : ( isBoundInStripMode() && isManagerOpen( stripMirror_ ) );
}

LiveStreamFileSink::AppendResult LiveStreamFileSink::appendUtf8( const QByteArray& data )
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    AppendResult result;
    if ( data.isEmpty() ) {
        return result;
    }

    if ( failNextAppendForTesting_.has_value() ) {
        const auto failure = *failNextAppendForTesting_;
        failNextAppendForTesting_.reset();
        result.disposition = AppendDisposition::RejectedUnchanged;
        result.failure = failure;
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

    if ( !isManagerOpen( backingFile_ ) ) {
        result.disposition = AppendDisposition::RejectedUnchanged;
        result.failure = CaptureFailure::Write;
        if ( isBoundInPreserveMode() ) {
            reportOutputError( CaptureOutputError::Write );
            result.outputFailure = CaptureOutputError::Write;
            result.outputBytes.reset();
        }
        return result;
    }

    QByteArray payloadStorage;
    const QByteArray* activeData = &data;
    bool prependedSeparator = false;
    if ( pendingGenerationSeparator_ ) {
        payloadStorage.reserve( data.size() + 1 );
        payloadStorage.append( '\n' );
        payloadStorage.append( data );
        activeData = &payloadStorage;
        prependedSeparator = true;
    }

    qint64 offset = 0;
    while ( offset < activeData->size() ) {
        const QByteArray remaining = offset == 0
            ? *activeData
            : QByteArray::fromRawData( activeData->constData() + offset,
                                       static_cast<int>( activeData->size() - offset ) );
        const auto written = backingFile_.write( remaining );
        if ( written <= 0 ) {
            result.disposition = offset > 0 ? AppendDisposition::PartialKnown
                                            : AppendDisposition::RejectedUnchanged;
            result.failure = CaptureFailure::Write;
            if ( isBoundInPreserveMode() ) {
                reportOutputError( CaptureOutputError::Write );
                result.outputFailure = CaptureOutputError::Write;
                result.outputBytes.reset();
            }
            break;
        }

        inputFinished_ = false;
        if ( prependedSeparator && offset == 0 ) {
            pendingGenerationSeparator_ = false;
        }

        const bool chunkRotated = backingFile_.rotated();
        if ( !backingFile_.flush() ) {
            result.disposition = AppendDisposition::PartialUnknown;
            result.failure = CaptureFailure::Write;
            if ( pendingExport_ && !pendingExport_->failure ) {
                pendingExport_->failure = ExportFailure::PartialUnknown;
                pendingExport_->tail.clear();
                pendingExport_->tailBytes = 0;
            }
            if ( isBoundInPreserveMode() ) {
                reportOutputError( CaptureOutputError::Flush );
                result.outputFailure = CaptureOutputError::Flush;
                result.outputBytes.reset();
            }
            break;
        }

        const char* chunkPtr = activeData->constData() + offset;
        const auto chunkSize = static_cast<size_t>( written );
        const qint64 callerBytesInChunk
            = ( prependedSeparator && offset == 0 ) ? ( written - 1 ) : written;
        result.acceptedBytes += callerBytesInChunk;
        result.committedBytes += callerBytesInChunk;
        result.committedLines += countNewlines(
            ( prependedSeparator && offset == 0 ) ? ( chunkPtr + 1 ) : chunkPtr,
            static_cast<size_t>( callerBytesInChunk ) );
        lastWrittenByteWasNewline_ = chunkPtr[ chunkSize - 1 ] == '\n';
        if ( isBoundInPreserveMode() && result.outputBytes.has_value() ) {
            *result.outputBytes += written;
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
                result.outputFailure = stripErr;
                result.outputBytes.reset();
            }
            else if ( result.outputBytes.has_value() ) {
                *result.outputBytes += strippedBytes;
            }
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
    inputFinished_ = true;

    AppendResult result;
    if ( isManagerOpen( backingFile_ ) && !backingFile_.flush() ) {
        if ( isBoundInPreserveMode() ) {
            reportOutputError( CaptureOutputError::Flush );
            result.outputFailure = CaptureOutputError::Flush;
            result.outputBytes.reset();
        }
    }

    if ( isManagerOpen( backingFile_ ) && backingFile_.currentFileSize() > 0
         && !lastWrittenByteWasNewline_ ) {
        pendingGenerationSeparator_ = true;
    }

    if ( isBoundInStripMode() ) {
        qint64 strippedBytes = 0;
        if ( const auto stripErr = writeStrippedMirrorBytes( {}, true, strippedBytes ) ) {
            reportOutputError( *stripErr );
            result.outputFailure = stripErr;
            result.outputBytes.reset();
        }
        else if ( result.outputBytes.has_value() ) {
            *result.outputBytes += strippedBytes;
        }
    }

    logData_->flushManagedLoadingFinished();
    return result;
}

void LiveStreamFileSink::clear()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    stripPartialLine_.clear();
    inputFinished_ = false;
    pendingGenerationSeparator_ = false;
    lastWrittenByteWasNewline_ = true;

    if ( isManagerOpen( backingFile_ ) ) {
        if ( !backingFile_.clearIfCurrent() ) {
            if ( isBoundInPreserveMode() && activeBackingPath_ == boundOutputFile_ ) {
                // Bound Preserve output was externally replaced or deleted; never
                // truncate an unrelated replacement file at boundOutputFile_.
                backingFile_.close();
                reportOutputError( CaptureOutputError::Open );
                (void) openBackingFile( tempCaptureLogPath_, true );
            }
            else {
                (void) openBackingFile( activeBackingPath_, true );
            }
        }
        if ( isManagerOpen( backingFile_ ) ) {
            (void) backingFile_.flush();
        }
    }

    if ( isBoundInStripMode() && isManagerOpen( stripMirror_ ) ) {
        if ( !stripMirror_.clearIfCurrent() ) {
            // Bound Strip output was externally replaced or deleted; never
            // truncate an unrelated replacement file at boundOutputFile_.
            stripMirror_.close();
            reportOutputError( CaptureOutputError::Open );
        }
        else {
            (void) stripMirror_.flush();
        }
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

    if ( isManagerOpen( backingFile_ ) ) {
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

    if ( isBoundInStripMode() && isManagerOpen( stripMirror_ ) ) {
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

    const bool hadHealthyBinding
        = !boundOutputFile_.isEmpty() && isOutputActive() && !lastOutputError_.has_value();
    const auto failBind = [ this, hadHealthyBinding ]( CaptureOutputError err ) {
        if ( !hadHealthyBinding ) {
            reportOutputError( err );
        }
        return false;
    };

    const auto outputDir = QFileInfo( outputPath ).absoluteDir();
    if ( !QDir().mkpath( outputDir.absolutePath() ) ) {
        return failBind( CaptureOutputError::Open );
    }

    if ( ansiMode == LiveLogSaveAnsiMode::Preserve ) {
        if ( mode == OutputBindMode::FreshSave ) {
            const auto snapshot = syncedSnapshot();
            RollingFileManager stagedTempBacking;
            std::optional<klogg::platform::FileIdentity> stagedTempId;
            bool movedLogDataToTemp = false;
            const QString previousBacking = activeBackingPath_;
            const auto previousBackingId = backingFile_.currentFile()
                ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
                : std::nullopt;
            if ( activeBackingPath_ != tempCaptureLogPath_
                 && backingFile_.refersToPath( outputPath ) ) {
                // Release LogData's read handle on outputPath before QSaveFile::commit()
                // so same-path replacement succeeds on Windows.
                if ( !prepareTempRawBacking( stagedTempBacking, stagedTempId )
                     || !logData_->rebindManagedFile( tempCaptureLogPath_, stagedTempId, true ) ) {
                    return failBind( CaptureOutputError::Open );
                }
                movedLogDataToTemp = true;
            }
            std::optional<klogg::platform::FileIdentity> suspendedBackingId;
            if ( isManagerOpen( backingFile_ ) && backingFile_.refersToPath( outputPath ) ) {
                suspendedBackingId = backingFile_.suspendForReplacement( outputPath );
            }
            const auto restoreAfterCommitFailure = [ & ]() {
                const bool reopenedPrevious = !suspendedBackingId.has_value()
                    || openBackingFile( previousBacking, false, suspendedBackingId );
                if ( movedLogDataToTemp ) {
                    if ( reopenedPrevious
                         && logData_->rebindManagedFile( previousBacking, previousBackingId,
                                                         true ) ) {
                        stagedTempBacking.close();
                        QFile::remove( tempCaptureLogPath_ );
                    }
                    else {
                        backingFile_.close();
                        backingFile_ = std::move( stagedTempBacking );
                        activeBackingPath_ = tempCaptureLogPath_;
                        reportOutputError( CaptureOutputError::Reopen );
                    }
                }
            };
            QSaveFile staged( outputPath );
            if ( !staged.open( QIODevice::WriteOnly ) ) {
                restoreAfterCommitFailure();
                return failBind( CaptureOutputError::Open );
            }
            const auto writeCb = [ &staged ]( const QByteArray& chunk ) -> qint64 {
                return writeAllToDevice( &staged, chunk ) ? chunk.size() : -1;
            };
            if ( snapshot
                 && !streamSnapshotToDevice( snapshot, LiveLogSaveAnsiMode::Preserve, nullptr, {},
                                             writeCb ) ) {
                staged.cancelWriting();
                restoreAfterCommitFailure();
                return failBind( CaptureOutputError::Write );
            }
            const auto newIdentity = klogg::platform::fileIdentity( staged );
            if ( !staged.commit() ) {
                restoreAfterCommitFailure();
                return failBind( CaptureOutputError::Flush );
            }
            RollingFileManager nextBacking( outputPath, rollingMaxFileSize_, rollingBackupCount_ );
            if ( !nextBacking.openExisting( newIdentity ) ) {
                if ( movedLogDataToTemp ) {
                    backingFile_.close();
                    backingFile_ = std::move( stagedTempBacking );
                    activeBackingPath_ = tempCaptureLogPath_;
                }
                else if ( suspendedBackingId.has_value() ) {
                    (void) openBackingFile( previousBacking, false, suspendedBackingId );
                }
                return failBind( CaptureOutputError::Reopen );
            }
            if ( !logData_->rebindManagedFile( outputPath, newIdentity, true ) ) {
                if ( movedLogDataToTemp ) {
                    backingFile_.close();
                    backingFile_ = std::move( stagedTempBacking );
                    activeBackingPath_ = tempCaptureLogPath_;
                }
                else if ( suspendedBackingId.has_value() ) {
                    (void) openBackingFile( previousBacking, false, suspendedBackingId );
                }
                reportOutputError( CaptureOutputError::Reopen );
                return false;
            }
            if ( isManagerOpen( stripMirror_ ) ) {
                (void) stripMirror_.flush();
                stripMirror_.close();
            }
            stripPartialLine_.clear();

            stagedTempBacking.close();
            backingFile_.close();
            backingFile_ = std::move( nextBacking );
            activeBackingPath_ = outputPath;
            syncTrailingNewlineStateFromFile( activeBackingPath_ );
            if ( ( previousBacking == tempCaptureLogPath_ || movedLogDataToTemp )
                 && tempCaptureLogPath_ != outputPath ) {
                QFile::remove( tempCaptureLogPath_ );
            }
        }
        else {
            // OutputBindMode::Restore: preserve existing destination file on disk.
            // Use openExisting() so a destination that vanishes right before open
            // falls through to the no-overwrite seed path instead of creating an empty file.
            RollingFileManager nextBacking( outputPath, rollingMaxFileSize_, rollingBackupCount_ );
            bool adoptedExisting = nextBacking.openExisting();
            bool preserveIndexOnRebind = false;
            std::optional<klogg::platform::FileIdentity> targetId;
            if ( adoptedExisting ) {
                targetId = nextBacking.currentFile()
                    ? klogg::platform::fileIdentity( *nextBacking.currentFile() )
                    : std::nullopt;
            }
            else if ( !QFileInfo::exists( outputPath ) ) {
                // Destination missing on restore: publish current capture (if any) without overwrite.
                const auto snapshot = syncedSnapshot();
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
                if ( pub.result == klogg::stagedoutput::Result::Published ) {
                    if ( !nextBacking.openExisting( pub.identity ) ) {
                        return failBind( CaptureOutputError::Reopen );
                    }
                    targetId = pub.identity;
                    preserveIndexOnRebind = true;
                }
                else if ( pub.result == klogg::stagedoutput::Result::DestinationExists ) {
                    if ( !nextBacking.openExisting() ) {
                        return failBind( CaptureOutputError::Open );
                    }
                    targetId = nextBacking.currentFile()
                        ? klogg::platform::fileIdentity( *nextBacking.currentFile() )
                        : std::nullopt;
                }
                else {
                    return failBind( CaptureOutputError::Open );
                }
            }
            else {
                return failBind( CaptureOutputError::Open );
            }

            if ( !logData_->rebindManagedFile( outputPath, targetId, preserveIndexOnRebind ) ) {
                reportOutputError( CaptureOutputError::Reopen );
                return false;
            }
            if ( isManagerOpen( stripMirror_ ) ) {
                (void) stripMirror_.flush();
                stripMirror_.close();
            }
            stripPartialLine_.clear();

            const QString previousBacking = activeBackingPath_;
            backingFile_.close();
            backingFile_ = std::move( nextBacking );
            activeBackingPath_ = outputPath;
            syncTrailingNewlineStateFromFile( activeBackingPath_ );
            pendingGenerationSeparator_ = !lastWrittenByteWasNewline_;
            if ( previousBacking == tempCaptureLogPath_ && previousBacking != outputPath ) {
                QFile::remove( previousBacking );
            }
        }

        boundOutputFile_ = outputPath;
        outputAnsiMode_ = LiveLogSaveAnsiMode::Preserve;
        clearOutputError();
        startFlushTimer();
        return true;
    }

    // Scheme A (Strip ANSI):
    // Prepare the raw temp backing (if currently backed by another file) BEFORE
    // publishing outputPath so same-path Preserve->Strip cutovers release handles
    // on Windows and never leave capture unwritable on failure.
    QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }

    RollingFileManager preparedTempBacking;
    std::optional<klogg::platform::FileIdentity> preparedTempId;
    bool movedLogDataToTemp = false;
    const QString previousBacking = activeBackingPath_;
    const auto previousBackingId = backingFile_.currentFile()
        ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
        : std::nullopt;
    if ( activeBackingPath_ != tempCaptureLogPath_ ) {
        if ( !prepareTempRawBacking( preparedTempBacking, preparedTempId ) ) {
            return failBind( CaptureOutputError::Open );
        }
        if ( backingFile_.refersToPath( outputPath ) ) {
            if ( !logData_->rebindManagedFile( tempCaptureLogPath_, preparedTempId, true ) ) {
                preparedTempBacking.close();
                return failBind( CaptureOutputError::Reopen );
            }
            movedLogDataToTemp = true;
        }
    }

    RollingFileManager nextStrip( outputPath, rollingMaxFileSize_, rollingBackupCount_ );
    bool seedCaptureFromRestoredOutput = false;
    if ( mode == OutputBindMode::FreshSave ) {
        const auto snapshot = syncedSnapshot();
        std::optional<klogg::platform::FileIdentity> suspendedBackingId;
        std::optional<klogg::platform::FileIdentity> suspendedStripId;
        if ( isManagerOpen( backingFile_ ) && backingFile_.refersToPath( outputPath ) ) {
            suspendedBackingId = backingFile_.suspendForReplacement( outputPath );
        }
        if ( isManagerOpen( stripMirror_ ) && stripMirror_.refersToPath( outputPath ) ) {
            suspendedStripId = stripMirror_.suspendForReplacement( outputPath );
        }
        const auto restoreStripTargets = [ & ]() {
            const bool reopenedPrevious = !suspendedBackingId.has_value()
                || openBackingFile( previousBacking, false, suspendedBackingId );
            if ( movedLogDataToTemp ) {
                if ( reopenedPrevious
                     && logData_->rebindManagedFile( previousBacking, previousBackingId, true ) ) {
                    preparedTempBacking.close();
                    QFile::remove( tempCaptureLogPath_ );
                }
                else {
                    backingFile_.close();
                    backingFile_ = std::move( preparedTempBacking );
                    activeBackingPath_ = tempCaptureLogPath_;
                    reportOutputError( CaptureOutputError::Reopen );
                }
            }
            if ( suspendedStripId.has_value() ) {
                stripMirror_ = RollingFileManager( boundOutputFile_, rollingMaxFileSize_,
                                                   rollingBackupCount_ );
                (void) stripMirror_.openExisting( suspendedStripId );
            }
        };
        QSaveFile staged( outputPath );
        if ( !staged.open( QIODevice::WriteOnly ) ) {
            restoreStripTargets();
            return failBind( CaptureOutputError::Open );
        }
        const auto writeCb = [ &staged ]( const QByteArray& chunk ) -> qint64 {
            return writeAllToDevice( &staged, chunk ) ? chunk.size() : -1;
        };
        if ( snapshot
             && !streamSnapshotToDevice( snapshot, LiveLogSaveAnsiMode::Strip, codec, {}, writeCb ) ) {
            staged.cancelWriting();
            restoreStripTargets();
            return failBind( CaptureOutputError::Write );
        }
        const auto publishedId = klogg::platform::fileIdentity( staged );
        if ( !staged.commit() ) {
            restoreStripTargets();
            return failBind( CaptureOutputError::Flush );
        }
        if ( !nextStrip.openExisting( publishedId ) ) {
            if ( movedLogDataToTemp ) {
                backingFile_.close();
                backingFile_ = std::move( preparedTempBacking );
                activeBackingPath_ = tempCaptureLogPath_;
            }
            else if ( suspendedBackingId.has_value() ) {
                (void) openBackingFile( previousBacking, false, suspendedBackingId );
            }
            if ( suspendedStripId.has_value() ) {
                stripMirror_ = RollingFileManager( boundOutputFile_, rollingMaxFileSize_,
                                                   rollingBackupCount_ );
                (void) stripMirror_.openExisting( suspendedStripId );
            }
            return failBind( CaptureOutputError::Reopen );
        }
    }
    else {
        // OutputBindMode::Restore in Strip mode:
        // Use openExisting() first so a missing destination falls through to
        // no-overwrite seeding instead of creating an empty file.
        if ( nextStrip.openExisting() ) {
            seedCaptureFromRestoredOutput
                = backingFile_.currentFileSize() == 0 && QFileInfo( outputPath ).size() > 0;
        }
        else if ( !QFileInfo::exists( outputPath ) ) {
            const auto snapshot = syncedSnapshot();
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
            if ( pub.result == klogg::stagedoutput::Result::Published ) {
                if ( !nextStrip.openExisting( pub.identity ) ) {
                    return failBind( CaptureOutputError::Reopen );
                }
            }
            else if ( pub.result == klogg::stagedoutput::Result::DestinationExists ) {
                if ( !nextStrip.openExisting() ) {
                    return failBind( CaptureOutputError::Open );
                }
                seedCaptureFromRestoredOutput
                    = backingFile_.currentFileSize() == 0 && QFileInfo( outputPath ).size() > 0;
            }
            else {
                return failBind( CaptureOutputError::Open );
            }
        }
        else {
            return failBind( CaptureOutputError::Open );
        }
    }

    if ( activeBackingPath_ != tempCaptureLogPath_ ) {
        if ( !movedLogDataToTemp
             && !logData_->rebindManagedFile( tempCaptureLogPath_, preparedTempId, true ) ) {
            return failBind( CaptureOutputError::Reopen );
        }
        backingFile_.close();
        backingFile_ = std::move( preparedTempBacking );
        activeBackingPath_ = tempCaptureLogPath_;
    }

    if ( seedCaptureFromRestoredOutput ) {
        const auto rollbackSeed = [ this ]() {
            if ( !isManagerOpen( backingFile_ ) || !backingFile_.clearIfCurrent() ) {
                (void) openBackingFile( tempCaptureLogPath_, true );
            }
            if ( isManagerOpen( backingFile_ ) ) {
                (void) backingFile_.flush();
            }
        };
        QFile existing( outputPath );
        if ( !klogg::platform::openFileSharedForReplacement( existing, QIODevice::ReadOnly ) ) {
            return failBind( CaptureOutputError::Open );
        }
        QByteArray buf( static_cast<int>( kExportSnapshotChunkBytes ), Qt::Uninitialized );
        while ( true ) {
            const auto bytesRead = existing.read( buf.data(), buf.size() );
            if ( bytesRead < 0 ) {
                rollbackSeed();
                return failBind( CaptureOutputError::Write );
            }
            if ( bytesRead == 0 ) {
                if ( !existing.atEnd() ) {
                    rollbackSeed();
                    return failBind( CaptureOutputError::Write );
                }
                break;
            }
            qint64 writeOffset = 0;
            while ( writeOffset < bytesRead ) {
                const auto slice = QByteArray::fromRawData(
                    buf.constData() + writeOffset, static_cast<int>( bytesRead - writeOffset ) );
                const auto written = backingFile_.write( slice );
                if ( written <= 0 ) {
                    rollbackSeed();
                    return failBind( CaptureOutputError::Write );
                }
                writeOffset += written;
            }
        }
        if ( !backingFile_.flush() ) {
            rollbackSeed();
            return failBind( CaptureOutputError::Flush );
        }
        if ( !logData_->resetManagedFile( activeBackingPath_ ) ) {
            rollbackSeed();
            return failBind( CaptureOutputError::Reopen );
        }
        syncTrailingNewlineStateFromFile( activeBackingPath_ );
        pendingGenerationSeparator_ = !lastWrittenByteWasNewline_;
    }

    stripMirror_.close();
    stripPartialLine_.clear();
    stripMirror_ = std::move( nextStrip );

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
        if ( isManagerOpen( backingFile_ ) && activeBackingPath_ == boundOutputFile_
             && !backingFile_.isDeletedOnDisk() ) {
            return true;
        }
        return recreateDeletedPreserveOutput();
    }
    if ( isBoundInStripMode() ) {
        if ( isManagerOpen( stripMirror_ ) && !stripMirror_.isDeletedOnDisk() ) {
            return true;
        }
        return recreateDeletedStripOutput();
    }
    return true;
}

bool LiveStreamFileSink::recreateDeletedPreserveOutput()
{
    const auto snapshot = syncedSnapshot();
    const bool wasUsingBoundBacking = activeBackingPath_ == boundOutputFile_;
    if ( wasUsingBoundBacking ) {
        backingFile_.close();
    }

    const auto ensureFallbackRawWriter = [ this ]() {
        if ( isManagerOpen( backingFile_ ) ) {
            return;
        }
        RollingFileManager fallbackTemp;
        std::optional<klogg::platform::FileIdentity> fallbackId;
        if ( prepareTempRawBacking( fallbackTemp, fallbackId )
             && logData_->rebindManagedFile( tempCaptureLogPath_, fallbackId, true ) ) {
            backingFile_ = std::move( fallbackTemp );
            activeBackingPath_ = tempCaptureLogPath_;
        }
    };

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
        if ( !wasUsingBoundBacking && isManagerOpen( backingFile_ )
             && backingFile_.currentFileSize() > 0 ) {
            // Fallback records were already captured into tempCaptureLogPath_ while
            // boundOutputFile_ was missing. Retain them instead of discarding them
            // for an unrelated file that reappeared at boundOutputFile_.
            reportOutputError( CaptureOutputError::Reopen );
            return false;
        }
        // Externally recreated concurrently: reattach cleanly without overwriting.
        RollingFileManager reopened( boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_ );
        if ( !reopened.openExisting() ) {
            ensureFallbackRawWriter();
            reportOutputError( CaptureOutputError::Reopen );
            return false;
        }
        const auto newId = reopened.currentFile()
            ? klogg::platform::fileIdentity( *reopened.currentFile() )
            : std::nullopt;
        if ( !logData_->rebindManagedFile( boundOutputFile_, newId, false ) ) {
            ensureFallbackRawWriter();
            reportOutputError( CaptureOutputError::Reopen );
            return false;
        }
        backingFile_.close();
        backingFile_ = std::move( reopened );
        activeBackingPath_ = boundOutputFile_;
        syncTrailingNewlineStateFromFile( activeBackingPath_ );
        if ( inputFinished_ ) {
            pendingGenerationSeparator_ = !lastWrittenByteWasNewline_;
        }
        if ( tempCaptureLogPath_ != boundOutputFile_ ) {
            QFile::remove( tempCaptureLogPath_ );
        }
        clearOutputError();
        return true;
    }

    if ( recreated.result != klogg::stagedoutput::Result::Published ) {
        ensureFallbackRawWriter();
        reportOutputError( CaptureOutputError::Reopen );
        return false;
    }

    const auto newId = recreated.output.currentFile()
        ? klogg::platform::fileIdentity( *recreated.output.currentFile() )
        : std::nullopt;
    if ( !logData_->rebindManagedFile( boundOutputFile_, newId, true ) ) {
        ensureFallbackRawWriter();
        reportOutputError( CaptureOutputError::Reopen );
        return false;
    }
    backingFile_.close();
    backingFile_ = std::move( recreated.output );
    activeBackingPath_ = boundOutputFile_;
    syncTrailingNewlineStateFromFile( activeBackingPath_ );
    if ( inputFinished_ ) {
        pendingGenerationSeparator_ = !lastWrittenByteWasNewline_;
    }
    if ( tempCaptureLogPath_ != boundOutputFile_ ) {
        QFile::remove( tempCaptureLogPath_ );
    }
    clearOutputError();
    return true;
}

bool LiveStreamFileSink::recreateDeletedStripOutput()
{
    const auto snapshot = syncedSnapshot();
    QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }
    stripMirror_.close();

    ExportCandidate candidate;
    candidate.snapshot = snapshot;
    candidate.ansiMode = LiveLogSaveAnsiMode::Strip;
    candidate.codecName = codec ? codec->name() : QByteArrayLiteral( "UTF-8" );
    ExportEncodingState recoveryState;
    const bool flushTrailingNow = inputFinished_;

    auto recreated = klogg::stagedoutput::recreateMissingOutput(
        boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_,
        [ &candidate, &recoveryState, flushTrailingNow ]( QIODevice* device ) {
            recoveryState = ExportEncodingState{};
            if ( !candidate.snapshot || candidate.snapshot->byteSize() == 0 ) {
                return true;
            }
            const auto writeCb = [ device ]( const QByteArray& chunk ) -> qint64 {
                return writeAllToDevice( device, chunk ) ? chunk.size() : -1;
            };
            if ( !writeOutputExportSnapshot( candidate, recoveryState, writeCb ) ) {
                return false;
            }
            if ( flushTrailingNow ) {
                return flushOutputExportTrailingPartial( candidate, recoveryState, writeCb );
            }
            return true;
        } );

    if ( recreated.result == klogg::stagedoutput::Result::DestinationExists ) {
        stripMirror_
            = RollingFileManager( boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_ );
        if ( !stripMirror_.openExisting() ) {
            reportOutputError( CaptureOutputError::Reopen );
            return false;
        }
        clearOutputError();
        return true;
    }

    if ( recreated.result != klogg::stagedoutput::Result::Published ) {
        reportOutputError( CaptureOutputError::Reopen );
        return false;
    }

    stripMirror_ = std::move( recreated.output );
    stripPartialLine_ = std::move( recoveryState.partialLine );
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

std::optional<CaptureOutputError> LiveStreamFileSink::outputError() const
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return lastOutputError_;
}

std::optional<CaptureOutputError> LiveStreamFileSink::flushOutputForClose()
{
    std::lock_guard<std::recursive_mutex> lock( mutex_ );
    stopFlushTimer();
    if ( closeFlushErrorForTesting_.has_value() ) {
        return closeFlushErrorForTesting_;
    }
    if ( isManagerOpen( backingFile_ ) && !backingFile_.flush() ) {
        reportOutputError( CaptureOutputError::Flush );
        return CaptureOutputError::Flush;
    }
    if ( isBoundInStripMode() && isManagerOpen( stripMirror_ ) && !stripMirror_.flush() ) {
        reportOutputError( CaptureOutputError::Flush );
        return CaptureOutputError::Flush;
    }
    if ( lastOutputError_.has_value() ) {
        // A successful retry flush resolves an earlier transient Flush error;
        // actual write/open/reopen loss stays reported to the close dialog even
        // if a subsequent periodic flush also failed.
        if ( *lastOutputError_ == CaptureOutputError::Flush
             && !unresolvedOutputLossError_.has_value() ) {
            clearOutputError();
            return std::nullopt;
        }
        return unresolvedOutputLossError_.has_value() ? unresolvedOutputLossError_
                                                      : lastOutputError_;
    }
    if ( unresolvedOutputLossError_.has_value() ) {
        return unresolvedOutputLossError_;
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

    if ( isManagerOpen( backingFile_ ) && !backingFile_.isDeletedOnDisk()
         && !logData_->syncManagedFileForSnapshot( backingFile_.currentFileSize() ) ) {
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
    const bool flushTrailingNow
        = candidate.ansiMode == LiveLogSaveAnsiMode::Strip && inputFinished_;
    if ( !writeOutputExportBatches( candidate, finalTail, encodingState, writeCb )
         || ( flushTrailingNow
              && !flushOutputExportTrailingPartial( candidate, encodingState, writeCb ) ) ) {
        stagedOutput.cancelWriting();
        pendingExport_.reset();
        return { false, ExportFailure::Write };
    }

    // Prepare tempCaptureLogPath_ BEFORE QSaveFile::commit() when switching away
    // from an active non-temp backing file (Strip mode) or overwriting the active
    // Preserve file at the same path. On Windows, rebinding LogData away from
    // outputPath releases its read handle so MoveFileExW/ReplaceFileW can succeed,
    // and failing preparation leaves the previous binding completely untouched.
    const auto targetAnsiMode = candidate.ansiMode;
    RollingFileManager preparedTempBacking;
    std::optional<klogg::platform::FileIdentity> preparedTempId;
    bool movedLogDataToTemp = false;
    const QString previousBacking = activeBackingPath_;
    const auto previousBackingId = backingFile_.currentFile()
        ? klogg::platform::fileIdentity( *backingFile_.currentFile() )
        : std::nullopt;
    const bool needsTempBackingForStrip
        = targetAnsiMode == LiveLogSaveAnsiMode::Strip && activeBackingPath_ != tempCaptureLogPath_;
    const bool samePathActiveBacking
        = isManagerOpen( backingFile_ ) && backingFile_.refersToPath( outputPath );
    if ( needsTempBackingForStrip
         || ( samePathActiveBacking && activeBackingPath_ != tempCaptureLogPath_ ) ) {
        if ( !prepareTempRawBacking( preparedTempBacking, preparedTempId ) ) {
            stagedOutput.cancelWriting();
            pendingExport_.reset();
            return { false, ExportFailure::Write };
        }
        if ( samePathActiveBacking ) {
            if ( !logData_->rebindManagedFile( tempCaptureLogPath_, preparedTempId, true ) ) {
                preparedTempBacking.close();
                stagedOutput.cancelWriting();
                pendingExport_.reset();
                return { false, ExportFailure::Write };
            }
            movedLogDataToTemp = true;
        }
    }

    // Suspend any writer handle pointing to outputPath (required on Windows for QSaveFile::commit).
    std::optional<klogg::platform::FileIdentity> suspendedBackingId;
    std::optional<klogg::platform::FileIdentity> suspendedStripId;
    if ( samePathActiveBacking ) {
        suspendedBackingId = backingFile_.suspendForReplacement( outputPath );
    }
    if ( isManagerOpen( stripMirror_ ) && stripMirror_.refersToPath( outputPath ) ) {
        suspendedStripId = stripMirror_.suspendForReplacement( outputPath );
    }

    const auto publishedIdentity = klogg::platform::fileIdentity( stagedOutput );
    const bool committed = stagedOutput.commit();
    if ( !committed ) {
        const bool reopenedPrevious = !suspendedBackingId.has_value()
            || openBackingFile( previousBacking, false, suspendedBackingId );
        if ( movedLogDataToTemp ) {
            if ( reopenedPrevious
                 && logData_->rebindManagedFile( previousBacking, previousBackingId, true ) ) {
                preparedTempBacking.close();
                QFile::remove( tempCaptureLogPath_ );
            }
            else {
                backingFile_.close();
                backingFile_ = std::move( preparedTempBacking );
                activeBackingPath_ = tempCaptureLogPath_;
                reportOutputError( CaptureOutputError::Reopen );
            }
        }
        if ( suspendedStripId.has_value() ) {
            stripMirror_
                = RollingFileManager( boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_ );
            (void) stripMirror_.openExisting( suspendedStripId );
        }
        pendingExport_.reset();
        return { false, ExportFailure::Publish };
    }

    pendingExport_.reset();

    // Open and identity-verify the published destination BEFORE invoking afterPublish
    // or mutating any previously active binding. Keeping the published handle open
    // prevents Linux filesystems from immediately reusing an unlinked inode for a
    // same-path replacement.
    RollingFileManager nextOutput( outputPath, rollingMaxFileSize_, rollingBackupCount_ );
    const bool openedPublished = nextOutput.openExisting( publishedIdentity );

    if ( afterPublish ) {
        afterPublish();
    }

    if ( !openedPublished || !nextOutput.refersToPath( outputPath ) ) {
        if ( movedLogDataToTemp ) {
            backingFile_.close();
            backingFile_ = std::move( preparedTempBacking );
            activeBackingPath_ = tempCaptureLogPath_;
        }
        else if ( suspendedBackingId.has_value() ) {
            (void) openBackingFile( previousBacking, false, suspendedBackingId );
        }
        if ( suspendedStripId.has_value() ) {
            stripMirror_
                = RollingFileManager( boundOutputFile_, rollingMaxFileSize_, rollingBackupCount_ );
            (void) stripMirror_.openExisting( suspendedStripId );
        }
        reportOutputError( CaptureOutputError::Reopen );
        return { false, ExportFailure::PublishedReopen };
    }

    if ( targetAnsiMode == LiveLogSaveAnsiMode::Preserve ) {
        if ( !logData_->rebindManagedFile( outputPath, publishedIdentity, true ) ) {
            if ( movedLogDataToTemp ) {
                backingFile_.close();
                backingFile_ = std::move( preparedTempBacking );
                activeBackingPath_ = tempCaptureLogPath_;
            }
            else if ( suspendedBackingId.has_value() ) {
                (void) openBackingFile( previousBacking, false, suspendedBackingId );
            }
            reportOutputError( CaptureOutputError::Reopen );
            return { false, ExportFailure::PublishedCutover };
        }
        if ( isManagerOpen( stripMirror_ ) ) {
            (void) stripMirror_.flush();
            stripMirror_.close();
        }
        stripPartialLine_.clear();

        preparedTempBacking.close();
        backingFile_.close();
        backingFile_ = std::move( nextOutput );
        activeBackingPath_ = outputPath;
        syncTrailingNewlineStateFromFile( activeBackingPath_ );
        if ( ( previousBacking == tempCaptureLogPath_ || movedLogDataToTemp )
             && tempCaptureLogPath_ != outputPath ) {
            QFile::remove( tempCaptureLogPath_ );
        }
    }
    else {
        // Strip mode: ensure backing stays on tempCaptureLogPath_, bind stripMirror_ to outputPath.
        if ( activeBackingPath_ != tempCaptureLogPath_ ) {
            if ( !movedLogDataToTemp
                 && !logData_->rebindManagedFile( tempCaptureLogPath_, preparedTempId, true ) ) {
                reportOutputError( CaptureOutputError::Reopen );
                return { false, ExportFailure::PublishedCutover };
            }
            backingFile_.close();
            backingFile_ = std::move( preparedTempBacking );
            activeBackingPath_ = tempCaptureLogPath_;
        }

        stripMirror_.close();
        // Carry any unfinished active-stream raw bytes across cutover so split
        // UTF-8 sequences or ANSI escapes decode cleanly when completed.
        stripPartialLine_ = std::move( encodingState.partialLine );
        stripMirror_ = std::move( nextOutput );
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
            QByteArray chunk;
            try {
                chunk = candidate.snapshot->readBytes( offset, len );
            } catch ( ... ) {
                return false;
            }
            if ( chunk.size() != len ) {
                return false;
            }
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
        QByteArray chunk;
        try {
            chunk = candidate.snapshot->readBytes( offset, len );
        } catch ( ... ) {
            return false;
        }
        if ( chunk.size() != len ) {
            return false;
        }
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
            const auto newlinePos = state.partialLine.indexOf( '\n', start );
            if ( newlinePos < 0 ) {
                break;
            }
            auto lineEnd = newlinePos;
            if ( lineEnd > start && state.partialLine.at( lineEnd - 1 ) == '\r' ) {
                --lineEnd;
            }
            const QByteArray rawLine = state.partialLine.mid( start, lineEnd - start );
            outBuffer.append( formatStrippedLine( rawLine, codec, prefilter ) );
            outBuffer.append( '\n' );
            start = newlinePos + 1;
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
    const QByteArray out = formatStrippedLine( rawLine, codec, prefilter );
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
    if ( isManagerOpen( stripMirror_ ) ) {
        (void) stripMirror_.flush();
        stripMirror_.close();
    }
    if ( captureDir_ ) {
        (void) captureDir_->removeRecursively();
    }
    if ( processLease_ ) {
        processLease_->unlock();
        processLease_.reset();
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

std::optional<CaptureOutputError>
LiveStreamFileSink::writeStrippedMirrorBytes( const QByteArray& bytes, bool flushTrailingPartial,
                                              qint64& outputBytesWritten )
{
    outputBytesWritten = 0;
    if ( !isManagerOpen( stripMirror_ ) ) {
        return CaptureOutputError::Write;
    }

    QTextCodec* codec = logData_->getDisplayEncoding();
    if ( !codec ) {
        codec = QTextCodec::codecForName( "UTF-8" );
    }

    stripPartialLine_.append( bytes );
    QByteArray outBuffer;
    klogg::ContainerIndex start = 0;
    while ( true ) {
        const auto newlinePos = stripPartialLine_.indexOf( '\n', start );
        if ( newlinePos < 0 ) {
            break;
        }
        auto lineEnd = newlinePos;
        if ( lineEnd > start && stripPartialLine_.at( lineEnd - 1 ) == '\r' ) {
            --lineEnd;
        }
        outBuffer.append( formatStrippedLine( stripPartialLine_.mid( start, lineEnd - start ),
                                              codec, {} ) );
        outBuffer.append( '\n' );
        start = newlinePos + 1;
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
            return CaptureOutputError::Write;
        }
        outputBytesWritten += written;
        offset += written;
    }
    if ( !stripMirror_.flush() ) {
        return CaptureOutputError::Flush;
    }
    return std::nullopt;
}

void LiveStreamFileSink::reportOutputError( CaptureOutputError error )
{
    if ( error != CaptureOutputError::Flush && !unresolvedOutputLossError_.has_value() ) {
        unresolvedOutputLossError_ = error;
    }
    const bool changed = !lastOutputError_.has_value() || *lastOutputError_ != error;
    lastOutputError_ = error;
    if ( changed ) {
        Q_EMIT outputHealthChanged( false, error );
    }
}

void LiveStreamFileSink::clearOutputError()
{
    unresolvedOutputLossError_.reset();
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
    if ( isManagerOpen( backingFile_ ) && !backingFile_.flush() && isBoundInPreserveMode() ) {
        reportOutputError( CaptureOutputError::Flush );
    }
    if ( isBoundInStripMode() && isManagerOpen( stripMirror_ ) && !stripMirror_.flush() ) {
        reportOutputError( CaptureOutputError::Flush );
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
