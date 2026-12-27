/*
 * Copyright (C) 2009, 2010, 2013, 2014, 2015 Nicolas Bonnefon and other contributors
 *
 * This file is part of glogg.
 *
 * glogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * glogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with glogg.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Copyright (C) 2016 -- 2019 Anton Filimonov and other contributors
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

// This file implements LogData, the content of a log file.

#include <algorithm>
#include <exception>
#include <limits>
#include <numeric>
#include <qregularexpression.h>
#include <qtextcodec.h>
#include <string_view>
#include <utility>
#include <vector>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

#include "simdutf_wrapper.h"

#include "coalescingtimer.h"
#include "configuration.h"
#include "containers.h"
#include "linetypes.h"
#include "log.h"
#include "logfiltereddata.h"

#include "logdata.h"
#include "preparedfilesource.h"

namespace {
class IndexedReadSnapshot final : public SearchableLogData::ReadSnapshot {
  public:
    IndexedReadSnapshot( IndexedContentSnapshot::Ptr content, QTextCodec* codec,
                         klogg::LineInterpretationPolicy policy )
        : content_( std::move( content ) )
        , codec_( codec )
        , policy_( std::move( policy ) )
    {}

    LinesCount lineCount() const override { return content_->lineCount(); }
    qint64 byteSize() const override { return content_->byteSize(); }
    std::optional<uint64_t> sourceBytesForLine( LineNumber index ) const override
    {
        if ( index >= lineCount() ) throw klogg::SnapshotError( "Snapshot row is out of bounds" );
        return content_->lineBytesFromMetadata( index );
    }
    std::optional<CacheKey> cacheKey() const override
    {
        return CacheKey{ klogg::LogRowId::Origin::IndexedFile, content_->incarnation(),
                         content_->version(), codec_.codec()->name(), policy_.prefilterPattern,
                         policy_.ansiMode };
    }
    bool isAppendOf( const ReadSnapshot& previous ) const override
    {
        const auto* old = dynamic_cast<const IndexedReadSnapshot*>( &previous );
        return old && content_->incarnation() == old->content_->incarnation()
               && byteSize() >= old->byteSize() && lineCount() >= old->lineCount()
               && codec_.mibEnum() == old->codec_.mibEnum() && policy_ == old->policy_;
    }

    klogg::SnapshotRow row( LineNumber index ) const override
    {
        if ( index.get() >= lineCount().get() ) {
            throw klogg::SnapshotError{ "Snapshot row is out of bounds" };
        }
        const bool tail = index.get() + 1 == lineCount().get()
                          && content_->lineEnd( index ).get() > byteSize();
        return { { klogg::LogRowId::Origin::IndexedFile, content_->incarnation(),
                   tail ? content_->version() : 0, index.get() },
                 index + 1_lcount, true, false };
    }

    SearchableLogData::RawLines getLinesRaw( LineNumber first, LinesCount count ) const override
    {
        SearchableLogData::RawLines lines;
        lines.startLine = first;
        if ( first.get() > lineCount().get()
             || count.get() > lineCount().get() - first.get() ) {
            throw klogg::SnapshotError{ "Snapshot range is out of bounds" };
        }
        if ( count == 0_lcount ) {
            return lines;
        }
        lines.textDecoder = codec_.makeDecoder();
        lines.setInterpretationPolicy( policy_ );
        const auto firstByte = first == 0_lnum ? 0 : content_->lineEnd( first - 1_lcount ).get();
        const auto ends = content_->lineEnds( first, count );
        const bool syntheticEnd = ends.back().get() > byteSize();
        const auto lastByte = std::min<qint64>( ends.back().get(), byteSize() );
        const auto bytes = content_->readBytes( firstByte, lastByte - firstByte );
        lines.buffer.assign( bytes.constData(), bytes.constData() + bytes.size() );
        lines.endOfLines.reserve( ends.size() );
        for ( const auto& end : ends ) {
            lines.endOfLines.push_back( end.get() - firstByte );
        }
        if ( syntheticEnd ) {
            // The index's EOF+1 marker is not a real source byte. Supply a
            // codec-sized delimiter to raw matchers without extending the lease.
            const auto width = lines.textDecoder.encodingParams.lineFeedWidth;
            const auto newline = codec_.codec()->fromUnicode( QStringLiteral( "\n" ) ).right( width );
            lines.buffer.insert( lines.buffer.end(), newline.constData(),
                                 newline.constData() + newline.size() );
            lines.endOfLines.back() = lastByte - firstByte + width;
        }
        return lines;
    }

  private:
    IndexedContentSnapshot::Ptr content_;
    TextCodecHolder codec_;
    klogg::LineInterpretationPolicy policy_;
};
} // namespace

SearchableLogData::ReadSnapshot::Ptr LogData::searchableSnapshot() const
{
    auto content = indexedContentSnapshot();
    if ( !content ) {
        return nullptr;
    }
    const QRegularExpression prefilter( prefilterPattern_, QRegularExpression::CaseInsensitiveOption );
    return std::make_shared<IndexedReadSnapshot>(
        std::move( content ), codec_.codec(),
        klogg::LineInterpretationPolicy{
            ansiProcessingMode_, prefilter,
            klogg::LineInterpretationPolicy::TrailingCrPolicy::StripFramingCr } );
}

klogg::LogSnapshot::Ptr LogData::createReadSnapshot( klogg::SnapshotScope ) const
{
    return searchableSnapshot();
}

OptionalLineNumber LogData::rowForIdentity( const klogg::LogRowId& identity ) const
{
    const auto content = indexedContentSnapshot();
    if ( !content || identity.origin != klogg::LogRowId::Origin::IndexedFile
         || identity.incarnation != content->incarnation()
         || identity.row >= content->lineCount().get() ) {
        return {};
    }
    const LineNumber index{ identity.row };
    const bool tail = identity.row + 1 == content->lineCount().get()
                      && content->lineEnd( index ).get() > content->byteSize();
    if ( identity.member != ( tail ? content->version() : 0 ) ) {
        return {};
    }
    return index;
}

IndexedContentSnapshot::Ptr LogData::indexedContentSnapshot() const
{
    return IndexingData::ConstAccessor{ indexing_data_.get() }.getContentSnapshot();
}

LogData::LogData()
    : LogData( std::make_shared<IndexingData>(), {} )
{
}

LogData::LogData( std::shared_ptr<IndexingData> index, const QString& preparedPath )
    : SearchableLogData()
    , indexing_data_( std::move( index ) )
    , operationQueue_( [ this ] {
        activeOperationHolder_ = attached_file_;
        if ( activeOperationHolder_ ) {
            activeOperationHolder_->attachReader();
        }
    } )
    , codec_( QTextCodec::codecForName( "UTF-8" ) )
{
    // A private source must not subscribe to global events from another owner
    // of the same path before its prepared snapshot is published.
    if ( preparedPath.isEmpty() ) connectFileWatcher();
    else preparedPhase_ = PreparedPhase::Ready;

    auto worker = std::make_unique<LogDataWorker>( indexing_data_ );
    if ( !preparedPath.isEmpty() ) worker->attachFile( preparedPath );

    // Forward the update signal
    workerIndexingProgressConnection_
        = connect( worker.get(), &LogDataWorker::indexingProgressed, this,
                   [ this ]( int percent ) {
                       if ( !retiring_ && !shuttingDown_ ) Q_EMIT loadingProgressed( percent );
                   }, Qt::QueuedConnection );
    workerIndexingFinishedConnection_
        = connect( worker.get(), &LogDataWorker::indexingFinished, this, &LogData::indexingFinished,
                   Qt::QueuedConnection );
    workerIndexingTruncatedConnection_
        = connect( worker.get(), &LogDataWorker::indexingTruncated, this,
                   &LogData::indexingTruncated, Qt::QueuedConnection );
    workerCheckFileChangesFinishedConnection_
        = connect( worker.get(), &LogDataWorker::checkFileChangesFinished, this,
                   &LogData::checkFileChangesFinished, Qt::QueuedConnection );

    operationQueue_.setWorker( std::move( worker ) );

    const auto& config = Configuration::get();
    keepFileClosed_ = config.keepFileClosed();

    if ( keepFileClosed_ ) {
        LOG_INFO << "Keep file closed option is set";
    }

    const auto defaultEncodingMib = config.defaultEncodingMib();
    if ( defaultEncodingMib >= 0 ) {
        codec_.setCodec( QTextCodec::codecForMib( defaultEncodingMib ) );
    }

    managedLoadingFinishedTimer_.setSingleShot( true );
    connect( &managedLoadingFinishedTimer_, &QTimer::timeout, this,
             &LogData::deliverManagedLoadingFinished );
}

LogData::~LogData()
{
    LOG_DEBUG << "Destroying log data";
    shuttingDown_ = true;
    managedLoadingFinishedTimer_.stop();
    managedLoadingFinishedQueued_ = false;
    QObject::disconnect( fileWatcherConnection_ );

    // Stop worker activity so no more queued worker callbacks are produced while
    // this QObject is tearing down.
    operationQueue_.shutdown();
    if ( retiring_ && !retirementCompletion_.isFinished() ) {
        retirementCompletion_.reportFinished();
    }

    // A queued file-changed or worker callback may already be posted for this
    // object. Purge them before this instance is destroyed.
    QCoreApplication::removePostedEvents( this );

    // Deregister from the FileWatcher singleton. The watcher outlives every
    // LogData (it is never destroyed), so without this the watch list would
    // keep every file ever opened for the lifetime of the process; in the
    // serial integration-test binary that means dead temp paths piling up and
    // the polling timer emitting cross-test file-changed traffic.
    //
    // The removal is keyed on actual registration (fileWatcherRegistered_ is
    // only set after a successful indexing) because EfswFileWatcher::removeFile
    // logs a warning for unknown paths. removeFile() itself is safe here: it
    // only posts a task to the watcher's SerialExecutor, which is alive for
    // the whole process and serializes this behind the matching addFile.
    //
    // Claims belong to individual LogData instances. Reindexing the same owner
    // is idempotent; retiring a duplicate/private source cannot remove another
    // source's watch. Removal is queued before this address can be reused.
    if ( fileWatcherRegistered_ ) {
        fileWatcherRegistered_ = false;
        try {
            FileWatcher::getFileWatcher().removeFile( indexingFileName_, this );
        } catch ( const std::exception& error ) {
            LOG_ERROR << "Failed to deregister file from watcher: " << error.what();
        }
    }
}

void LogData::setPrefilter( const QString& prefilterPattern )
{
    {
        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
        if ( prefilterPattern_ == prefilterPattern ) {
            return;
        }
        prefilterPattern_ = prefilterPattern;
    }
    notifyInterpretationChanged();
}

void LogData::setAnsiProcessingMode( AnsiProcessingMode mode )
{
    {
        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
        if ( ansiProcessingMode_ == mode ) {
            return;
        }
        ansiProcessingMode_ = mode;
    }
    notifyInterpretationChanged();
}

void LogData::setInterpretationPolicy( const klogg::LineInterpretationPolicy& policy )
{
    {
        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
        const auto nextPrefilter = policy.prefilterPattern.pattern();
        if ( ansiProcessingMode_ == policy.ansiMode && prefilterPattern_ == nextPrefilter ) {
            return;
        }
        ansiProcessingMode_ = policy.ansiMode;
        prefilterPattern_ = nextPrefilter;
    }
    notifyInterpretationChanged();
}

klogg::LineInterpretationPolicy LogData::interpretationPolicy() const
{
    IndexingData::ConstAccessor scopedAccessor{ indexing_data_.get() };
    return { ansiProcessingMode_,
             QRegularExpression( prefilterPattern_, QRegularExpression::CaseInsensitiveOption ),
             klogg::LineInterpretationPolicy::TrailingCrPolicy::StripFramingCr };
}

void LogData::attachFile( const QString& fileName )
{
    LOG_DEBUG << "LogData::attachFile " << fileName.toStdString();

    if ( retiring_ || shuttingDown_ ) return;
    if ( attached_file_ ) {
        // We cannot reattach
        throw CantReattachErr();
    }

    indexingFileName_ = fileName;
    watchedFilePath_ = QDir::cleanPath( QFileInfo( indexingFileName_ ).absoluteFilePath() );
    attached_file_ = std::make_shared<FileHolder>( keepFileClosed_ );
    attached_file_->open( indexingFileName_ );

    operationQueue_.enqueueOperation<AttachOperation>( fileName );
}

bool LogData::attachManagedFile( const QString& fileName )
{
    LOG_DEBUG << "LogData::attachManagedFile " << fileName.toStdString();

    if ( retiring_ || shuttingDown_ ) return false;
    if ( attached_file_ ) {
        throw CantReattachErr();
    }

    QFile file( fileName );
    if ( !klogg::platform::openFileSharedForReplacement( file, QIODevice::ReadOnly ) ) {
        LOG_ERROR << "LogData::attachManagedFile failed to open " << fileName.toStdString();
        return false;
    }

    const auto settings = IndexingSettings::capture();
    if ( !klogg::indexing::indexManagedFileInitial( *indexing_data_, file, settings ) ) {
        return false;
    }

    indexingFileName_ = fileName;
    watchedFilePath_ = QDir::cleanPath( QFileInfo( indexingFileName_ ).absoluteFilePath() );
    managedFile_ = true;
    attached_file_ = std::make_shared<FileHolder>( keepFileClosed_ );
    attached_file_->open( indexingFileName_ );
    operationQueue_.setWorkerFileName( indexingFileName_ );

    syncDetectedDisplayEncoding( false );
    hasCompletedLoad_ = true;
    fileChangedOnDisk_ = MonitoredFileStatus::Unchanged;

    FileWatcher::getFileWatcher().addFile( indexingFileName_, this );
    fileWatcherRegistered_ = true;

    const QFileInfo fileInfo( indexingFileName_ );
    if ( fileInfo.exists() ) {
        lastModifiedDate_ = fileInfo.lastModified();
    }

    scheduleManagedLoadingFinished( 0 );
    return true;
}

bool LogData::indexManagedAppend( const char* data, size_t size, qint64 expectedNewFileSize,
                                  const std::optional<klogg::platform::FileIdentity>& identity )
{
    if ( retiring_ || shuttingDown_ || !managedFile_ || !attached_file_ ) {
        return false;
    }
    if ( size == 0 ) {
        return true;
    }

    // Avoid blocking the UI thread joining an in-flight Reload or watcher check.
    // The new bytes are already flushed to disk; defer reconciliation until the
    // active worker operation finishes cleanly.
    if ( operationQueue_.isBusy() ) {
        managedAppendDeferred_ = true;
        return true;
    }

    const auto previousLineCount = doGetNbLine();
    const auto settings = IndexingSettings::capture();
    if ( !klogg::indexing::indexManagedFileAppend( *indexing_data_, data, size,
                                                   expectedNewFileSize, identity, settings ) ) {
        // Backing file diverged (e.g. external modification/rotation); rebuild cleanly.
        return resetManagedFile( indexingFileName_ );
    }

    syncDetectedDisplayEncoding( true );
    lastModifiedDate_ = QDateTime::currentDateTime();

    const auto currentLineCount = doGetNbLine();
    if ( currentLineCount != previousLineCount ) {
        Q_EMIT fileChanged( MonitoredFileStatus::DataAdded );
    }
    scheduleManagedLoadingFinished( klogg::kIncrementalPresentationIntervalMs );
    return true;
}

bool LogData::rebindManagedFile( const QString& newFileName,
                                 const std::optional<klogg::platform::FileIdentity>& expectedIdentity,
                                 bool preserveIndex )
{
    if ( retiring_ || shuttingDown_ || !managedFile_ || !attached_file_ ) {
        return false;
    }

    operationQueue_.interrupt();
    operationQueue_.waitForWorkerDone();

    QFile file( newFileName );
    if ( !klogg::platform::openFileSharedForReplacement( file, QIODevice::ReadOnly ) ) {
        LOG_ERROR << "LogData::rebindManagedFile failed to open " << newFileName.toStdString();
        return false;
    }
    const auto actualIdentity = klogg::platform::fileIdentity( file );
    if ( expectedIdentity && actualIdentity && *expectedIdentity != *actualIdentity ) {
        LOG_ERROR << "LogData::rebindManagedFile identity mismatch for "
                  << newFileName.toStdString();
        return false;
    }

    QString handleError;
    auto readHandle = klogg::platform::SharedReadOnlyHandle::duplicateFrom( file, &handleError );
    if ( !readHandle ) {
        LOG_ERROR << "LogData::rebindManagedFile failed to duplicate handle: " << handleError;
        return false;
    }

    const auto previousContent = indexedContentSnapshot();
    const bool canPreserve = preserveIndex && previousContent && previousContent->isFileBacked()
                             && file.size() == previousContent->byteSize();
    if ( !canPreserve ) {
        const auto settings = IndexingSettings::capture();
        QTextCodec* forcedEncoding
            = IndexingData::ConstAccessor{ indexing_data_.get() }.getForcedEncoding();
        // Prepare and commit the replacement index before mutating the active
        // path, reader, worker filename, or watcher. On failure, indexManagedFileInitial
        // leaves indexing_data_ untouched so the prior binding remains intact.
        if ( !klogg::indexing::indexManagedFileInitial( *indexing_data_, file, settings,
                                                        forcedEncoding ) ) {
            return false;
        }
    }
    else {
        IndexedContentBuilder builder( previousContent );
        builder.rebindFileHandle( std::move( readHandle ), actualIdentity );
    }

    const QString oldFileName = indexingFileName_;
    if ( fileWatcherRegistered_ && oldFileName != newFileName ) {
        FileWatcher::getFileWatcher().removeFile( oldFileName, this );
        fileWatcherRegistered_ = false;
    }

    indexingFileName_ = newFileName;
    watchedFilePath_ = QDir::cleanPath( QFileInfo( indexingFileName_ ).absoluteFilePath() );
    attached_file_ = std::make_shared<FileHolder>( keepFileClosed_ );
    attached_file_->open( indexingFileName_ );
    operationQueue_.setWorkerFileName( indexingFileName_ );

    if ( !canPreserve ) {
        syncDetectedDisplayEncoding( true );
        Q_EMIT fileChanged( MonitoredFileStatus::Truncated );
        scheduleManagedLoadingFinished( 0 );
    }

    if ( !fileWatcherRegistered_ ) {
        FileWatcher::getFileWatcher().addFile( indexingFileName_, this );
        fileWatcherRegistered_ = true;
    }

    const QFileInfo fileInfo( indexingFileName_ );
    if ( fileInfo.exists() ) {
        lastModifiedDate_ = fileInfo.lastModified();
    }
    return true;
}

bool LogData::resetManagedFile( const QString& fileName )
{
    if ( retiring_ || shuttingDown_ || !managedFile_ || !attached_file_ ) {
        return false;
    }

    operationQueue_.interrupt();
    operationQueue_.waitForWorkerDone();

    QFile file( fileName );
    if ( !klogg::platform::openFileSharedForReplacement( file, QIODevice::ReadOnly ) ) {
        LOG_ERROR << "LogData::resetManagedFile failed to open " << fileName.toStdString();
        return false;
    }

    const auto settings = IndexingSettings::capture();
    QTextCodec* forcedEncoding
        = IndexingData::ConstAccessor{ indexing_data_.get() }.getForcedEncoding();
    if ( !klogg::indexing::indexManagedFileInitial( *indexing_data_, file, settings,
                                                    forcedEncoding ) ) {
        return false;
    }

    const QString oldFileName = indexingFileName_;
    if ( fileWatcherRegistered_ && oldFileName != fileName ) {
        FileWatcher::getFileWatcher().removeFile( oldFileName, this );
        fileWatcherRegistered_ = false;
    }

    indexingFileName_ = fileName;
    watchedFilePath_ = QDir::cleanPath( QFileInfo( indexingFileName_ ).absoluteFilePath() );
    attached_file_ = std::make_shared<FileHolder>( keepFileClosed_ );
    attached_file_->open( indexingFileName_ );
    operationQueue_.setWorkerFileName( indexingFileName_ );

    if ( !fileWatcherRegistered_ ) {
        FileWatcher::getFileWatcher().addFile( indexingFileName_, this );
        fileWatcherRegistered_ = true;
    }

    syncDetectedDisplayEncoding( true );
    const QFileInfo fileInfo( indexingFileName_ );
    if ( fileInfo.exists() ) {
        lastModifiedDate_ = fileInfo.lastModified();
    }

    fileChangedOnDisk_ = MonitoredFileStatus::Truncated;
    Q_EMIT fileChanged( MonitoredFileStatus::Truncated );
    scheduleManagedLoadingFinished( 0 );
    return true;
}

bool LogData::syncManagedFileForSnapshot( qint64 expectedMinimumByteSize )
{
    if ( retiring_ || shuttingDown_ || !managedFile_ || !attached_file_ ) {
        return false;
    }

    const auto currentSnapshot = indexedContentSnapshot();
    const bool snapshotBehind
        = !currentSnapshot || !currentSnapshot->isFileBacked()
          || currentSnapshot->byteSize() < expectedMinimumByteSize;
    if ( !managedAppendDeferred_ && !operationQueue_.isBusy() && !snapshotBehind ) {
        return true;
    }

    // Wait for the active worker pass to finish normally instead of interrupting
    // it, so an in-flight Reload never reports LoadingStatus::Interrupted and
    // triggers tab closure after Save As reconciles the snapshot.
    operationQueue_.waitForWorkerDone();
    managedAppendDeferred_ = false;

    const auto postWaitSnapshot = indexedContentSnapshot();
    const QFileInfo fileInfo( indexingFileName_ );
    const qint64 diskSize = fileInfo.exists() ? fileInfo.size() : qint64{ 0 };
    const qint64 targetSize = std::max( expectedMinimumByteSize, diskSize );
    const auto diskIdentity = klogg::platform::fileIdentity( indexingFileName_ );
    const auto snapshotIdentity = postWaitSnapshot ? postWaitSnapshot->fileIdentity()
                                                   : std::optional<klogg::platform::FileIdentity>{};
    const bool sameIdentity = !diskIdentity || !snapshotIdentity
                              || *diskIdentity == *snapshotIdentity;
    if ( postWaitSnapshot && postWaitSnapshot->isFileBacked() && sameIdentity
         && postWaitSnapshot->byteSize() >= targetSize ) {
        return true;
    }

    const auto previousLineCount = doGetNbLine();
    const qint64 previousByteSize
        = postWaitSnapshot ? postWaitSnapshot->byteSize() : qint64{ 0 };
    QFile file( indexingFileName_ );
    if ( !klogg::platform::openFileSharedForReplacement( file, QIODevice::ReadOnly ) ) {
        LOG_ERROR << "LogData::syncManagedFileForSnapshot failed to open "
                  << indexingFileName_.toStdString();
        return false;
    }
    const auto settings = IndexingSettings::capture();
    bool reconciledByAppend = false;
    if ( postWaitSnapshot && postWaitSnapshot->isFileBacked() && sameIdentity
         && file.size() > previousByteSize && file.seek( previousByteSize ) ) {
        constexpr qint64 ReconcileChunkBytes = 256LL * 1024;
        QByteArray chunkBuffer( static_cast<int>( ReconcileChunkBytes ), Qt::Uninitialized );
        qint64 currentOffset = previousByteSize;
        bool appendFailed = false;
        while ( currentOffset < file.size() ) {
            const auto bytesRead = file.read( chunkBuffer.data(), chunkBuffer.size() );
            if ( bytesRead < 0 ) {
                appendFailed = true;
                break;
            }
            if ( bytesRead == 0 ) {
                break;
            }
            currentOffset += bytesRead;
            if ( !klogg::indexing::indexManagedFileAppend(
                     *indexing_data_, chunkBuffer.constData(), static_cast<size_t>( bytesRead ),
                     currentOffset, diskIdentity, settings ) ) {
                appendFailed = true;
                break;
            }
        }
        reconciledByAppend = !appendFailed && currentOffset >= file.size();
    }

    if ( !reconciledByAppend ) {
        if ( !file.seek( 0 ) ) {
            return false;
        }
        QTextCodec* forcedEncoding
            = IndexingData::ConstAccessor{ indexing_data_.get() }.getForcedEncoding();
        if ( !klogg::indexing::indexManagedFileInitial( *indexing_data_, file, settings,
                                                        forcedEncoding ) ) {
            return false;
        }
    }

    syncDetectedDisplayEncoding( true );
    lastModifiedDate_ = QDateTime::currentDateTime();
    if ( file.size() < previousByteSize || !sameIdentity ) {
        fileChangedOnDisk_ = MonitoredFileStatus::Truncated;
        Q_EMIT fileChanged( MonitoredFileStatus::Truncated );
        scheduleManagedLoadingFinished( 0 );
    }
    else if ( doGetNbLine() != previousLineCount ) {
        Q_EMIT fileChanged( MonitoredFileStatus::DataAdded );
        scheduleManagedLoadingFinished( 0 );
    }
    return true;
}

void LogData::flushManagedLoadingFinished()
{
    if ( !managedLoadingFinishedQueued_ ) {
        return;
    }
    managedLoadingFinishedTimer_.stop();
    deliverManagedLoadingFinished();
}

void LogData::scheduleManagedLoadingFinished( int delayMs )
{
    if ( retiring_ || shuttingDown_ ) {
        return;
    }
    if ( managedLoadingFinishedQueued_ ) {
        if ( delayMs == 0
             || ( managedLoadingFinishedTimer_.isActive()
                  && managedLoadingFinishedTimer_.remainingTime() > delayMs ) ) {
            managedLoadingFinishedTimer_.start( delayMs );
        }
        return;
    }
    managedLoadingFinishedQueued_ = true;
    managedLoadingFinishedTimer_.start( delayMs );
}

void LogData::deliverManagedLoadingFinished()
{
    if ( !managedLoadingFinishedQueued_ ) {
        return;
    }
    managedLoadingFinishedQueued_ = false;
    if ( retiring_ || shuttingDown_ ) {
        return;
    }
    fileChangedOnDisk_ = MonitoredFileStatus::Unchanged;
    Q_EMIT loadingFinished( LoadingStatus::Successful );
}

void LogData::syncDetectedDisplayEncoding( bool allowInterpretationSignal )
{
    if ( displayEncodingExplicit_ ) {
        return;
    }
    if ( auto* detected = getDetectedEncoding() ) {
        const bool codecChanged = codec_.mibEnum() != detected->mibEnum();
        if ( codecChanged ) {
            codec_.setCodec( detected );
            if ( allowInterpretationSignal && hasCompletedLoad_ ) {
                notifyInterpretationChanged();
            }
        }
    }
}

std::unique_ptr<LogData> LogData::fromPrepared( std::unique_ptr<PreparedFileSource>& source )
{
    if ( !source ) return {};
    auto model = std::unique_ptr<LogData>( new LogData( source->index_, source->path_ ) );
    model->indexingFileName_ = source->path_;
    model->watchedFilePath_ = QDir::cleanPath( QFileInfo( source->path_ ).absoluteFilePath() );
    model->lastModifiedDate_ = source->metadata_.modified;
    model->fileChangedOnDisk_ = MonitoredFileStatus::Unchanged;
    model->hasCompletedLoad_ = true;
    {
        IndexingData::ConstAccessor index{ source->index_.get() };
        model->codec_.setCodec( index.getForcedEncoding() ? index.getForcedEncoding()
                                                         : index.getEncodingGuess() );
    }
    model->attached_file_ = std::make_shared<FileHolder>( model->keepFileClosed_ );
    const auto& identity = source->metadata_.identity;
    if ( !model->attached_file_->adoptForReader(
             source->path_, source->file_, FileId{ identity.file, identity.device } ) ) {
        return {};
    }
    source.reset();
    return model;
}

void LogData::connectFileWatcher()
{
    if ( fileWatcherConnection_ ) return;
    fileWatcherConnection_ = connect( &FileWatcher::getFileWatcher(), &FileWatcher::fileChanged,
                                     this, &LogData::fileChangedOnDisk, Qt::QueuedConnection );
}

bool LogData::completePreparedLoading()
{
    if ( preparedPhase_ != PreparedPhase::Ready || retiring_ || shuttingDown_ ) return false;
    preparedPhase_ = PreparedPhase::Announced;
    Q_EMIT loadingFinished( LoadingStatus::Successful );
    // Observers can retire or destroy the private graph; do not access it again.
    return true;
}

bool LogData::activatePrepared()
{
    if ( preparedPhase_ != PreparedPhase::Announced || retiring_ || shuttingDown_ ) return false;
    connectFileWatcher();
    FileWatcher::getFileWatcher().addFile( indexingFileName_, this );
    fileWatcherRegistered_ = true;
    preparedPhase_ = PreparedPhase::Native;
    // Watch registration cannot replay changes made during private preparation.
    // Reconcile through the native queue while the preparation reader still
    // pins the handle, so admitting this check never reopens it on the GUI thread.
    operationQueue_.enqueueOperation<CheckDataChangesOperation>();
    attached_file_->detachReader();
    return true;
}

void LogData::interruptLoading()
{
    operationQueue_.interrupt();
}

QFuture<void> LogData::retire()
{
    if ( !retiring_ ) {
        retiring_ = true;
        managedLoadingFinishedTimer_.stop();
        managedLoadingFinishedQueued_ = false;
        retirementCompletion_.reportStarted();
        QObject::disconnect( fileWatcherConnection_ );
        if ( operationQueue_.beginRetirement() ) retirementCompletion_.reportFinished();
    }
    return retirementCompletion_.future();
}

qint64 LogData::getFileSize() const
{
    return IndexingData::ConstAccessor{ indexing_data_.get() }.getIndexedSize();
}

QDateTime LogData::getLastModifiedDate() const
{
    return lastModifiedDate_;
}

// Return an initialised LogFilteredData. The search is not started.
std::unique_ptr<LogFilteredData> LogData::getNewFilteredData() const
{
    return std::make_unique<LogFilteredData>( this );
}

void LogData::reload( QTextCodec* forcedEncoding )
{
    if ( retiring_ || shuttingDown_ || !attached_file_
         || preparedPhase_ != PreparedPhase::Native ) return;
    // Cancel any pending coalesced managed-append completion so it cannot emit
    // Successful while Reload has cleared or partially rebuilt the index.
    managedLoadingFinishedTimer_.stop();
    managedLoadingFinishedQueued_ = false;
    operationQueue_.interrupt();

    // Re-open the file, useful in case the file has been moved
    attached_file_->reOpenFile();

    operationQueue_.enqueueOperation<FullReindexOperation>( forcedEncoding );
}

void LogData::fileChangedOnDisk( const QString& filename )
{
    if ( retiring_ || shuttingDown_ || !attached_file_
         || preparedPhase_ != PreparedPhase::Native ) {
        return;
    }

    LOG_INFO << "signalFileChanged " << filename << ", indexed file " << indexingFileName_;

    // Filter unrelated watcher broadcasts before touching disk on the GUI thread.
    if ( filename != watchedFilePath_ && QDir::cleanPath( filename ) != watchedFilePath_ ) {
        LOG_DEBUG << "ignore other file update";
        return;
    }

    QFileInfo info( indexingFileName_ );
    if ( managedFile_ ) {
        // Ignore self-triggered FileWatcher echoes when our managed in-process
        // append already indexed the exact file identity and byte extent.
        const auto snapshot = indexedContentSnapshot();
        const auto diskIdentity = klogg::platform::fileIdentity( indexingFileName_ );
        const auto snapshotIdentity
            = snapshot ? snapshot->fileIdentity() : std::optional<klogg::platform::FileIdentity>{};
        if ( snapshot && snapshot->isFileBacked() && info.exists()
             && info.size() == snapshot->byteSize() && diskIdentity && snapshotIdentity
             && *diskIdentity == *snapshotIdentity ) {
            return;
        }
    }

    const auto currentFileId = FileId::getFileId( indexingFileName_ );
    const auto attachedFileId = attached_file_->getFileId();

    const auto indexedHash = IndexingData::ConstAccessor{ indexing_data_.get() }.getHash();

    LOG_INFO << "current indexed fileSize=" << indexedHash.size;
    LOG_INFO << "current indexed hash=" << indexedHash.fullDigest;
    LOG_INFO << "info file_->size()=" << info.size();

    LOG_INFO << "attached_file_->size()=" << attached_file_->size();
    LOG_INFO << "attached_file_id_ index " << attachedFileId.fileIndex;
    LOG_INFO << "currentFileId index " << currentFileId.fileIndex;

    const bool isFileIdChanged = attachedFileId != currentFileId;

    if ( isFileIdChanged || ( info.size() != attached_file_->size() )
         || ( !attached_file_->isOpen() ) ) {

        LOG_INFO << "Inconsistent size, or file index, the file might have changed, re-opening";

        attached_file_->reOpenFile();
    }

    operationQueue_.enqueueOperation<CheckDataChangesOperation>();
}

void LogData::finishOperation()
{
    operationQueue_.finishOperationAndStartNext();
    // Retirement may also have been requested reentrantly by a normal completion
    // observer. Publish quiescence only after its pending queue was cleared.
    if ( retiring_ && !retirementCompletion_.isFinished() ) {
        retirementCompletion_.reportFinished();
    }
}

void LogData::reconcileDeferredManagedAppend()
{
    if ( !managedFile_ || !managedAppendDeferred_ || retiring_ || shuttingDown_
         || operationQueue_.isBusy() ) {
        return;
    }
    managedAppendDeferred_ = false;
    const QFileInfo fileInfo( indexingFileName_ );
    const auto snapshot = indexedContentSnapshot();
    if ( !fileInfo.exists() ) {
        return;
    }
    const auto diskIdentity = klogg::platform::fileIdentity( indexingFileName_ );
    const auto snapshotIdentity
        = snapshot ? snapshot->fileIdentity() : std::optional<klogg::platform::FileIdentity>{};
    if ( !snapshot || !snapshot->isFileBacked() || fileInfo.size() < snapshot->byteSize()
         || ( diskIdentity && snapshotIdentity && *diskIdentity != *snapshotIdentity ) ) {
        fileChangedOnDisk_ = MonitoredFileStatus::Truncated;
        Q_EMIT fileChanged( MonitoredFileStatus::Truncated );
        operationQueue_.enqueueOperation<FullReindexOperation>();
        return;
    }
    if ( fileInfo.size() > snapshot->byteSize() ) {
        operationQueue_.enqueueOperation<PartialReindexOperation>();
    }
}

void LogData::indexingFinished( LoadingStatus status )
{
    if ( shuttingDown_ || !attached_file_ ) {
        return;
    }

    // The queued completion signal can arrive before the worker std::thread has
    // fully exited. Join first so temp-file tests and reader detach do not race
    // with the tail of the indexing operation on slower/x86 builds.
    operationQueue_.waitForWorkerDone();

    if ( auto operationHolder = std::exchange( activeOperationHolder_, nullptr ) ) {
        operationHolder->detachReader();
    }
    else {
        attached_file_->detachReader();
    }
    if ( retiring_ ) {
        finishOperation();
        return;
    }

    LOG_INFO << "indexingFinished for: " << indexingFileName_
             << ( status == LoadingStatus::Successful ) << ", found "
             << IndexingData::ConstAccessor{ indexing_data_.get() }.getNbLines() << " lines.";

    if ( status == LoadingStatus::Successful ) {
        syncDetectedDisplayEncoding( true );
        hasCompletedLoad_ = true;

        FileWatcher::getFileWatcher().addFile( indexingFileName_, this );
        // Paired with the guarded removeFile in ~LogData; the flag, not the
        // FileHolder state, is the source of truth for watcher registration.
        fileWatcherRegistered_ = true;

        // Update the modified date/time if the file exists
        lastModifiedDate_ = QDateTime();
        QFileInfo fileInfo( indexingFileName_ );
        if ( fileInfo.exists() )
            lastModifiedDate_ = fileInfo.lastModified();
    }

    fileChangedOnDisk_ = MonitoredFileStatus::Unchanged;

    LOG_DEBUG << "Sending indexingFinished.";
    Q_EMIT loadingFinished( status );

    finishOperation();
    reconcileDeferredManagedAppend();
}

void LogData::indexingTruncated()
{
    if ( shuttingDown_ || retiring_ || !attached_file_ ) {
        return;
    }
    fileChangedOnDisk_ = MonitoredFileStatus::Truncated;
    Q_EMIT fileChanged( MonitoredFileStatus::Truncated );
}

void LogData::checkFileChangesFinished( MonitoredFileStatus status )
{
    if ( shuttingDown_ || !attached_file_ ) {
        return;
    }

    // Ensure the worker operation has fully returned before detaching the
    // reader or scheduling follow-up operations.
    operationQueue_.waitForWorkerDone();

    if ( auto operationHolder = std::exchange( activeOperationHolder_, nullptr ) ) {
        operationHolder->detachReader();
    }
    else {
        attached_file_->detachReader();
    }
    if ( retiring_ ) {
        finishOperation();
        return;
    }

    LOG_INFO << "File " << indexingFileName_ << " status " << static_cast<uint8_t>( status );

    if ( fileChangedOnDisk_ != MonitoredFileStatus::Truncated ) {
        switch ( status ) {
        case MonitoredFileStatus::Truncated:
            fileChangedOnDisk_ = MonitoredFileStatus::Truncated;
            operationQueue_.enqueueOperation<FullReindexOperation>();
            break;
        case MonitoredFileStatus::DataAdded:
            fileChangedOnDisk_ = MonitoredFileStatus::DataAdded;
            operationQueue_.enqueueOperation<PartialReindexOperation>();
            break;
        case MonitoredFileStatus::Unchanged:
            fileChangedOnDisk_ = MonitoredFileStatus::Unchanged;
            break;
        }
    }
    else {
        operationQueue_.enqueueOperation<FullReindexOperation>();
    }

    if ( status != MonitoredFileStatus::Unchanged
         || fileChangedOnDisk_ == MonitoredFileStatus::Truncated ) {
        Q_EMIT fileChanged( fileChangedOnDisk_ );
    }

    finishOperation();
    reconcileDeferredManagedAppend();
}

//
// Implementation of virtual functions
//
LinesCount LogData::doGetNbLine() const
{
    return IndexingData::ConstAccessor{ indexing_data_.get() }.getNbLines();
}

LineLength LogData::doGetMaxLength() const
{
    return IndexingData::ConstAccessor{ indexing_data_.get() }.getMaxLength();
}

LineLength LogData::doGetLineLength( LineNumber line ) const
{
    if ( line >= IndexingData::ConstAccessor{ indexing_data_.get() }.getNbLines() ) {
        return 0_length; /* exception? */
    }

    return LineLength{ doGetExpandedLineString( line ).size() };
}

void LogData::doSetDisplayEncoding( const char* encoding )
{
    LOG_DEBUG << "AbstractLogData::setDisplayEncoding: " << encoding;
    displayEncodingExplicit_ = true;
    codec_.setCodec( QTextCodec::codecForName( encoding ) );
    auto needReload = false;
    auto useGuessedCodec = false;

    {
        IndexingData::ConstAccessor scopedAccessor{ indexing_data_.get() };

        const QTextCodec* currentIndexCodec = scopedAccessor.getForcedEncoding();
        if ( !currentIndexCodec ) {
            currentIndexCodec = scopedAccessor.getEncodingGuess();
        }

        if ( currentIndexCodec && codec_.mibEnum() != currentIndexCodec->mibEnum() ) {
            if ( codec_.encodingParameters() != EncodingParameters( currentIndexCodec ) ) {
                needReload = true;
                useGuessedCodec = codec_.mibEnum() == scopedAccessor.getEncodingGuess()->mibEnum();
            }
        }
    }

    if ( needReload ) {
        reload( useGuessedCodec ? nullptr : codec_.codec() );
    }
}

QTextCodec* LogData::doGetDisplayEncoding() const
{
    return codec_.codec();
}

QString LogData::doGetLineString( LineNumber line ) const
{
    const auto lines = doGetLines( line, 1_lcount );
    return lines.empty() ? QString{} : lines.front();
}

QString LogData::doGetExpandedLineString( LineNumber line ) const
{
    return untabify( doGetLineString( line ) );
}

klogg::vector<AnsiColorSpan> LogData::doGetLineAnsiColors( LineNumber line ) const
{
    const auto rawLines = getLinesRaw( line, 1_lcount );
    const auto colors = rawLines.decodeLineAnsiColors();
    return colors.empty() ? klogg::vector<AnsiColorSpan>{} : colors.front();
}

// Note this function is also called from the LogFilteredDataWorker thread, so
// data must be protected because they are changed in the main thread (by
// indexingFinished).
klogg::vector<QString> LogData::doGetLines( LineNumber first_line, LinesCount number ) const
{
    return getLinesFromFile( first_line, number,
                             []( QString&& lineData ) { return std::move( lineData ); } );
}

klogg::vector<QString> LogData::doGetExpandedLines( LineNumber first_line, LinesCount number ) const
{
    return getLinesFromFile( first_line, number, []( QString&& lineData ) {
        return untabify( std::move( lineData ) );
    } );
}

LineNumber LogData::doGetLineNumber( LineNumber index ) const
{
    return index;
}

LogData::RawLines LogData::getLinesRaw( LineNumber firstLine, LinesCount number ) const
{
    try {
        const auto snapshot = searchableSnapshot();
        if ( !snapshot || number == 0_lcount ) {
            return {};
        }
        const auto count = snapshot->lineCount().get();
        if ( firstLine.get() > count || number.get() > count - firstLine.get() ) {
            LOG_WARNING << "Lines out of bound asked for";
            return {};
        }
        return snapshot->getLinesRaw( firstLine, number );
    }
    catch ( const std::exception& error ) {
        // Ordinary presentation retains its warning-row policy. Strict search
        // and extraction use the snapshot directly and propagate read failures.
        LOG_ERROR << "Cannot read indexed presentation: " << error.what();
        return {};
    }
}

klogg::vector<QString> LogData::getLinesFromFile( LineNumber firstLine, LinesCount number,
                                                  QString ( *processLine )( QString&& ) ) const
{
    LOG_DEBUG << "firstLine:" << firstLine << " nb:" << number;

    if ( number.get() == 0 ) {
        return klogg::vector<QString>();
    }

    klogg::vector<QString> processedLines;
    try {
        const auto rawLines = getLinesRaw( firstLine, number );
        auto decodedLines = rawLines.decodeLines();

        processedLines.reserve( decodedLines.size() );

        for ( auto&& line : decodedLines ) {
            processedLines.push_back( processLine( std::move( line ) ) );
        }

    } catch ( const std::bad_alloc& e ) {
        LOG_ERROR << "not enough memory " << e.what();
        processedLines.emplace_back( "KLOGG WARNING: not enough memory" );
    }

    processedLines.reserve( number.get() - processedLines.size() );
    while ( processedLines.size() < number.get() ) {
        processedLines.emplace_back( "KLOGG WARNING: failed to read some lines before this one" );
    }

    return processedLines;
}

QTextCodec* LogData::getDetectedEncoding() const
{
    return IndexingData::ConstAccessor{ indexing_data_.get() }.getEncodingGuess();
}

void LogData::doAttachReader() const
{
    attached_file_->attachReader();
}

void LogData::doDetachReader() const
{
    attached_file_->detachReader();
}
