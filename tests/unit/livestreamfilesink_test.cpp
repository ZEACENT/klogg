/*
 * Copyright (C) 2026
 *
 * This file is part of klogg.
 */

#include <catch2/catch.hpp>

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QTimerEvent>
#include <QUuid>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "ansicolorprocessor.h"
#include "livelogexportservice.h"
#include "livestreamfilesink.h"
#include "logdata.h"
#include "logfiltereddata.h"
#include "regularexpression.h"
#include "test_utils.h"

using klogg::LiveStreamFileSink;

namespace {

QByteArray readAllBytes( const QString& path )
{
    QFile file( path );
    if ( !file.open( QIODevice::ReadOnly ) ) {
        return {};
    }
    return file.readAll();
}

void waitForSearchDone( LogFilteredData& filtered )
{
    QElapsedTimer deadline;
    deadline.start();
    while ( !filtered.isSearchComplete() && deadline.elapsed() < kAsyncCompletionTimeoutMs ) {
        QCoreApplication::processEvents( QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents,
                                         10 );
    }
    REQUIRE( filtered.isSearchComplete() );
}

} // namespace

TEST_CASE( "LiveStreamFileSink reuses LogData indexing, batched reads, search, encoding, and reload",
           "[phase3-live-sink]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );

    auto logData = std::make_shared<LogData>();
    LiveStreamFileSink sink( QStringLiteral( "live-parity-1" ), logData, root.path() );

    QSignalSpy loadedSpy( logData.get(), &SearchableLogData::loadingFinished );
    QSignalSpy changedSpy( logData.get(), &SearchableLogData::fileChanged );
    REQUIRE( loadedSpy.isValid() );
    REQUIRE( changedSpy.isValid() );

    const auto r1 = sink.appendUtf8( "alpha\nERROR beta\npartial" );
    CHECK( r1.acceptedBytes == 24 );
    CHECK( r1.committedLines == 2_lcount );
    CHECK_FALSE( r1.outputFailure.has_value() );
    CHECK( logData->getNbLine() == 3_lcount );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "alpha" ) );
    CHECK( logData->getLineString( 1_lnum ) == QStringLiteral( "ERROR beta" ) );
    CHECK( logData->getLineString( 2_lnum ) == QStringLiteral( "partial" ) );

    // Underlying snapshot is a real FileBackedIndexedStorage LogData snapshot.
    const auto snapshot = logData->indexedContentSnapshot();
    REQUIRE( snapshot );
    CHECK( snapshot->isFileBacked() );
    CHECK( snapshot->byteSize() == 24 );

    // Incremental search via LogFilteredData works seamlessly across appends.
    auto filtered = logData->getNewFilteredData();
    filtered->runSearch( RegularExpressionPattern{ QStringLiteral( "ERROR" ) } );
    waitForSearchDone( *filtered );
    REQUIRE( filtered->getNbMatches() == 1_lcount );
    CHECK( filtered->getMatchingLineNumber( 0_lnum ) == 1_lnum );

    // Finish partial line and append another matching line.
    const auto r2 = sink.appendUtf8( "-tail\nERROR gamma\n" );
    CHECK( r2.committedLines == 2_lcount );
    CHECK( logData->getNbLine() == 4_lcount );
    CHECK( logData->getLineString( 2_lnum ) == QStringLiteral( "partial-tail" ) );
    CHECK( logData->getLineString( 3_lnum ) == QStringLiteral( "ERROR gamma" ) );

    filtered->updateSearch( 0_lnum, 4_lnum );
    waitForSearchDone( *filtered );
    CHECK( filtered->getNbMatches() == 2_lcount );
    CHECK( filtered->getMatchingLineNumber( 1_lnum ) == 3_lnum );

    // Genuine single-file reload() reindexes from the backing file on disk.
    sink.finishInput();
    loadedSpy.clear();
    logData->reload();
    REQUIRE( waitUiState( [ & ] { return loadedSpy.count() > 0; } ) );
    CHECK( logData->getNbLine() == 4_lcount );
    CHECK( logData->getLineString( 3_lnum ) == QStringLiteral( "ERROR gamma" ) );

    // Encoding auto-detection returns UTF-8 and display encoding switching works.
    REQUIRE( logData->getDetectedEncoding() != nullptr );
    CHECK( logData->getDetectedEncoding()->name().compare( "UTF-8", Qt::CaseInsensitive ) == 0 );
    logData->setDisplayEncoding( "ISO-8859-1" );
    CHECK( logData->getDetectedEncoding()->name().compare( "UTF-8", Qt::CaseInsensitive ) == 0 );
    logData->setDisplayEncoding( logData->getDetectedEncoding()->name().constData() );
    CHECK( logData->getDisplayEncoding()->name().compare( "UTF-8", Qt::CaseInsensitive ) == 0 );

    // Retirement works cleanly like any single-file LogData.
    auto retired = logData->retire();
    REQUIRE( waitUiState( [ & ] { return retired.isFinished(); } ) );
}

TEST_CASE( "LiveStreamFileSink rolling Option A rotates active file and resets LogData",
           "[phase3-live-sink]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );

    auto logData = std::make_shared<LogData>();
    LiveStreamFileSink sink( QStringLiteral( "live-rolling-optA" ), logData, root.path() );
    sink.setRollingLimits( 32, 2 );

    QSignalSpy changedSpy( logData.get(), &SearchableLogData::fileChanged );
    REQUIRE( changedSpy.isValid() );

    sink.appendUtf8( "01234567890123456789\n" ); // 21 bytes
    REQUIRE( logData->getNbLine() == 1_lcount );

    const auto r2 = sink.appendUtf8( "abcdefghijklmnopqrstuvwx\n" ); // triggers rotation (> 32)
    CHECK( r2.rotated );

    bool sawTruncated = false;
    for ( const auto& args : changedSpy ) {
        if ( args.at( 0 ).value<MonitoredFileStatus>() == MonitoredFileStatus::Truncated ) {
            sawTruncated = true;
        }
    }
    CHECK( sawTruncated );

    // Rotated backup .0 exists on disk with prior content; active file holds fresh content.
    const QString backup0 = sink.backingFilePath() + QStringLiteral( ".0" );
    CHECK( QFileInfo::exists( backup0 ) );
    CHECK( readAllBytes( backup0 ).contains( "01234567890123456789" ) );
    CHECK( logData->getNbLine() <= 1_lcount );

    sink.appendUtf8( "post-rotation-line\n" );
    CHECK( logData->getLineString( LineNumber( logData->getNbLine().get() - 1 ) )
           == QStringLiteral( "post-rotation-line" ) );
}

TEST_CASE( "LiveStreamFileSink Save As Preserve rebinds LogData directly and removes temp capture",
           "[phase3-live-sink]" )
{
    QTemporaryDir root;
    QTemporaryDir userDir;
    REQUIRE( root.isValid() );
    REQUIRE( userDir.isValid() );

    auto logData = std::make_shared<LogData>();
    LiveStreamFileSink sink( QStringLiteral( "live-preserve-cutover" ), logData, root.path() );
    const QString tempBacking = sink.backingFilePath();
    REQUIRE( QFileInfo::exists( tempBacking ) );

    sink.appendUtf8( "\033[31mred line\033[0m\nplain line\n" );
    const auto incarnationBefore = logData->indexedContentSnapshot()->incarnation();

    // Exercise async staged export + concurrent tail + atomic cutover.
    auto candidate = sink.beginOutputExport( LiveLogSaveAnsiMode::Preserve, 1024 * 1024 );
    REQUIRE( candidate.has_value() );

    const QString targetPath = userDir.filePath( QStringLiteral( "saved-preserve.log" ) );
    QSaveFile staged( targetPath );
    REQUIRE( staged.open( QIODevice::WriteOnly ) );
    LiveStreamFileSink::ExportEncodingState state;
    REQUIRE( LiveStreamFileSink::writeOutputExportSnapshot(
        *candidate, state,
        [ &staged ]( const QByteArray& chunk ) { return staged.write( chunk ); } ) );

    // Concurrent live append while export is in progress.
    sink.appendUtf8( "concurrent tail line\n" );

    const auto tail = sink.takeOutputExportTail( candidate->id );
    REQUIRE_FALSE( tail.failure.has_value() );
    REQUIRE( LiveStreamFileSink::writeOutputExportBatches(
        *candidate, tail.batches, state,
        [ &staged ]( const QByteArray& chunk ) { return staged.write( chunk ); } ) );

    const auto activation
        = sink.publishStagedOutputExport( candidate->id, targetPath, std::move( state ), staged );
    REQUIRE( activation.success );
    CHECK( sink.boundOutputFile() == targetPath );
    CHECK( sink.backingFilePath() == targetPath );
    CHECK( logData->attachedFileName() == targetPath );
    // Zero double disk usage: temporary capture.log is removed after Preserve cutover.
    CHECK_FALSE( QFileInfo::exists( tempBacking ) );
    // Incarnation preserved: zero re-indexing needed!
    CHECK( logData->indexedContentSnapshot()->incarnation() == incarnationBefore );

    // Subsequent appends write directly to user's targetPath.
    sink.appendUtf8( "after cutover\n" );
    sink.finishInput();
    const QByteArray diskBytes = readAllBytes( targetPath );
    CHECK( diskBytes.contains( "\033[31mred line\033[0m\n" ) );
    CHECK( diskBytes.contains( "concurrent tail line\n" ) );
    CHECK( diskBytes.contains( "after cutover\n" ) );
    CHECK( logData->getNbLine() == 4_lcount );

    // Deleted output file recovery (aa6fa136) in Preserve mode via LogData's open handle.
    REQUIRE( QFile::remove( targetPath ) );
    REQUIRE_FALSE( QFileInfo::exists( targetPath ) );
    REQUIRE( sink.ensureBoundOutputFile() );
    REQUIRE( QFileInfo::exists( targetPath ) );
    CHECK( readAllBytes( targetPath ) == diskBytes );

    sink.appendUtf8( "after recreate\n" );
    sink.finishInput();
    CHECK( readAllBytes( targetPath ).contains( "after recreate\n" ) );

    // deleteCaptureFiles() must NEVER delete the user's bound Preserve file.
    sink.deleteCaptureFiles();
    CHECK( QFileInfo::exists( targetPath ) );
}

TEST_CASE( "LiveStreamFileSink Save As Strip Scheme A keeps user dir clean and preserves raw ANSI in LogData",
           "[phase3-live-sink]" )
{
    QTemporaryDir root;
    QTemporaryDir userDir;
    REQUIRE( root.isValid() );
    REQUIRE( userDir.isValid() );

    auto logData = std::make_shared<LogData>();
    LiveStreamFileSink sink( QStringLiteral( "live-strip-schemeA" ), logData, root.path() );
    sink.appendUtf8( "\033[31mred alert\033[0m\nnormal\n" );

    const QString targetPath = userDir.filePath( QStringLiteral( "device-clean.log" ) );
    REQUIRE( sink.bindOutputFile( targetPath, LiveLogSaveAnsiMode::Strip,
                                  OutputBindMode::FreshSave ) );

    // User directory must contain ONLY the target file (zero hidden/sidecar files).
    const QStringList userEntries
        = QDir( userDir.path() )
              .entryList( QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot );
    CHECK( userEntries == QStringList{ QStringLiteral( "device-clean.log" ) } );

    // Target file has ANSI stripped; LogData still reads raw capture.log and renders ANSI spans.
    CHECK( readAllBytes( targetPath ) == QByteArray( "red alert\nnormal\n" ) );
    logData->setAnsiProcessingMode( AnsiProcessingMode::Render );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "red alert" ) );
    CHECK_FALSE( logData->getLineAnsiColors( 0_lnum ).empty() );
    logData->setAnsiProcessingMode( AnsiProcessingMode::Plain );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "\033[31mred alert\033[0m" ) );

    // New appends go raw to capture.log and stripped to targetPath.
    sink.appendUtf8( "\033[32mgreen ok\033[0m\n" );
    sink.finishInput();
    CHECK( readAllBytes( targetPath ) == QByteArray( "red alert\nnormal\ngreen ok\n" ) );

    // Deleted output file recovery (aa6fa136) in Strip mode recreates stripped output from raw capture.log.
    REQUIRE( QFile::remove( targetPath ) );
    REQUIRE_FALSE( QFileInfo::exists( targetPath ) );
    REQUIRE( sink.ensureBoundOutputFile() );
    CHECK( readAllBytes( targetPath ) == QByteArray( "red alert\nnormal\ngreen ok\n" ) );

    // Session restore after temp dir cleared degrades gracefully to reading saved targetPath.
    QTemporaryDir freshRoot;
    REQUIRE( freshRoot.isValid() );
    auto restoredLogData = std::make_shared<LogData>();
    LiveStreamFileSink restoredSink( QStringLiteral( "live-strip-restored" ), restoredLogData,
                                     freshRoot.path() );
    REQUIRE( restoredSink.bindOutputFile( targetPath, LiveLogSaveAnsiMode::Strip,
                                          OutputBindMode::Restore ) );
    CHECK( restoredLogData->getNbLine() == 3_lcount );
    CHECK( restoredLogData->getLineString( 2_lnum ) == QStringLiteral( "green ok" ) );
}

namespace klogg::livelog {
struct LiveLogExportServiceTestAccess {
    static void setBeforeSnapshotWrite( LiveLogExportService& service,
                                        std::function<void()> callback )
    {
        service.beforeSnapshotWriteForTesting_ = std::move( callback );
    }

    static void setBeforePublication( LiveLogExportService& service,
                                      std::function<void()> callback )
    {
        service.beforePublicationForTesting_ = std::move( callback );
    }

    static void setAfterPublish( LiveLogExportService& service,
                                 std::function<void()> callback )
    {
        service.afterPublishForTesting_ = std::move( callback );
    }

    static std::thread::id dataAccessThreadId( const LiveLogExportJob& job )
    {
        const std::lock_guard<std::mutex> lock( job.stateMutex_ );
        return job.dataAccessThreadId_;
    }

    static void setOwnerEventPump(
        LiveLogExportJob& job,
        std::function<void( QEventLoop::ProcessEventsFlags, int )> callback )
    {
        job.ownerEventPumpForTesting_ = std::move( callback );
    }

    static bool waitForPendingOwnerCall( LiveLogExportJob& job )
    {
        std::unique_lock<std::mutex> lock( job.ownerCallsMutex_ );
        return job.ownerCallsCv_.wait_for(
            lock, std::chrono::seconds{ 60 },
            [ &job ] { return !job.ownerCalls_.empty() || job.isFinished(); } )
               && !job.ownerCalls_.empty();
    }

    static QTimer* progressTimer( LiveLogExportJob& job )
    {
        return job.progressTimer_;
    }

    static void recordProgress( LiveLogExportJob& job, qint64 bytesWritten )
    {
        job.recordProgress( bytesWritten );
    }
};
} // namespace klogg::livelog

namespace {

QString makeExportCaptureId()
{
    return QUuid::createUuid().toString( QUuid::WithoutBraces );
}

template <typename Predicate>
bool waitForSemanticStateWithMetaCalls( QObject* receiver, Predicate&& predicate,
                                        int timeoutMs = 5000 )
{
    QElapsedTimer deadline;
    deadline.start();
    while ( deadline.elapsed() < timeoutMs ) {
        if ( predicate() ) {
            return true;
        }
        QCoreApplication::sendPostedEvents( receiver, QEvent::MetaCall );
        std::this_thread::yield();
    }
    return predicate();
}

class ExportBarrier {
  public:
    ~ExportBarrier() { release(); }

    void block()
    {
        std::unique_lock<std::mutex> lock( mutex_ );
        entered_ = true;
        condition_.notify_all();
        condition_.wait( lock, [ this ] { return released_; } );
    }

    bool waitUntilEntered()
    {
        std::unique_lock<std::mutex> lock( mutex_ );
        return condition_.wait_for( lock, std::chrono::milliseconds{ 5000 },
                                    [ this ] { return entered_; } );
    }

    bool waitUntilEnteredWithEvents()
    {
        QElapsedTimer deadline;
        deadline.start();
        while ( deadline.elapsed() < kAsyncCompletionTimeoutMs ) {
            QCoreApplication::processEvents( QEventLoop::AllEvents, 10 );
            std::unique_lock<std::mutex> lock( mutex_ );
            if ( entered_ ) {
                return true;
            }
            condition_.wait_for( lock, std::chrono::milliseconds{ 5 } );
        }
        return false;
    }

    bool entered()
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return entered_;
    }

    void release()
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        released_ = true;
        condition_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool entered_ = false;
    bool released_ = false;
};

QByteArray makeProgressBurstSnapshot()
{
    // Exceed kExportSnapshotChunkBytes (256 KiB) across multiple chunks using
    // long lines so multiple real recordProgress() callbacks fire without
    // incurring hundreds of thousands of per-line regex calls under ASan.
    constexpr int LineCount = 32;
    constexpr int LinePayloadBytes = 16 * 1024;
    const QByteArray line = QByteArray( LinePayloadBytes, 'p' ) + '\n';
    return line.repeated( LineCount );
}

class ExportTeardownGuard {
  public:
    ExportTeardownGuard( std::initializer_list<ExportBarrier*> barriers,
                         std::shared_ptr<klogg::livelog::LiveLogExportJob> job )
        : barriers_( barriers )
        , job_( std::move( job ) )
    {
    }

    ~ExportTeardownGuard()
    {
        for ( auto* barrier : barriers_ ) {
            if ( barrier != nullptr ) {
                barrier->release();
            }
        }
        if ( job_ != nullptr ) {
            job_->cancel();
            job_->waitForFinished();
        }
    }

  private:
    std::vector<ExportBarrier*> barriers_;
    std::shared_ptr<klogg::livelog::LiveLogExportJob> job_;
};

std::pair<std::shared_ptr<LogData>, std::shared_ptr<LiveStreamFileSink>>
makeLiveExportSink( const QString& captureId, const QString& rootPath )
{
    auto logData = std::make_shared<LogData>();
    auto sink = std::make_shared<LiveStreamFileSink>( captureId, logData, rootPath );
    return { std::move( logData ), std::move( sink ) };
}

} // namespace

TEST_CASE( "Live export progress coalesces a write burst into one coarse timer delivery",
           "[live-sink][live-save-progress]" )
{
    constexpr int ProgressIntervalMs = 33;
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto snapshot = makeProgressBurstSnapshot();
    data->appendUtf8( snapshot );

    ExportBarrier snapshotBarrier;
    ExportBarrier publicationBarrier;
    klogg::livelog::LiveLogExportService service( data );
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforeSnapshotWrite(
        service, [ &snapshotBarrier ] { snapshotBarrier.block(); } );
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforePublication(
        service, [ &publicationBarrier ] { publicationBarrier.block(); } );
    const auto job = service.start( root.filePath( QStringLiteral( "saved.log" ) ),
                                    LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    ExportTeardownGuard teardownGuard( { &snapshotBarrier, &publicationBarrier }, job );
    REQUIRE( snapshotBarrier.waitUntilEntered() );

    std::mutex progressMutex;
    std::vector<qint64> progress;
    QObject::connect(
        job.get(), &klogg::livelog::LiveLogExportJob::progressChanged, job.get(),
        [ &progressMutex, &progress ]( qint64 bytes ) {
            const std::lock_guard<std::mutex> lock( progressMutex );
            progress.push_back( bytes );
        },
        Qt::DirectConnection );
    const auto progressValues = [ & ] {
        const std::lock_guard<std::mutex> lock( progressMutex );
        return progress;
    };

    snapshotBarrier.release();
    REQUIRE( klogg::livelog::LiveLogExportServiceTestAccess::waitForPendingOwnerCall( *job ) );
    CHECK( progressValues().size() == 0u );

    REQUIRE( waitForSemanticStateWithMetaCalls(
        job.get(), [ &publicationBarrier ] { return publicationBarrier.entered(); } ) );
    auto* const timer = klogg::livelog::LiveLogExportServiceTestAccess::progressTimer( *job );
    REQUIRE( timer != nullptr );
    REQUIRE( timer->isActive() );
    CHECK( timer->parent() == job.get() );
    CHECK( timer->thread() == job->thread() );
    CHECK( timer->isSingleShot() );
    CHECK( timer->interval() == ProgressIntervalMs );
    CHECK( timer->timerType() == Qt::CoarseTimer );

    const auto timerId = timer->timerId();
    REQUIRE( timerId >= 0 );
    QTimerEvent delivery{ timerId };
    QCoreApplication::sendEvent( timer, &delivery );
    REQUIRE( progressValues().size() == 1u );
    CHECK( progressValues().front() == snapshot.size() );

    REQUIRE( QMetaObject::invokeMethod( job.get(), "deliverProgress", Qt::DirectConnection ) );
    CHECK( progressValues().size() == 1u );

    const qint64 secondProgress = static_cast<qint64>( snapshot.size() ) + 1;
    std::thread reporter( [ & ] {
        klogg::livelog::LiveLogExportServiceTestAccess::recordProgress( *job, secondProgress );
    } );
    reporter.join();
    CHECK( progressValues().size() == 1u );
    REQUIRE( waitForSemanticStateWithMetaCalls( job.get(),
                                                [ timer ] { return timer->isActive(); } ) );
    const auto secondTimerId = timer->timerId();
    REQUIRE( secondTimerId >= 0 );
    QTimerEvent secondDelivery{ secondTimerId };
    QCoreApplication::sendEvent( timer, &secondDelivery );
    REQUIRE( progressValues().size() == 2u );
    CHECK( progressValues().back() == secondProgress );

    publicationBarrier.release();
    REQUIRE( waitForSemanticStateWithMetaCalls( job.get(),
                                                [ &job ] { return job->isFinished(); } ) );
    CHECK( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );
}

TEST_CASE( "Live export completion and cancellation suppress pending late progress",
           "[live-sink][live-save-progress]" )
{
    const bool cancel = GENERATE( false, true );
    CAPTURE( cancel );
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto snapshot = makeProgressBurstSnapshot();
    data->appendUtf8( snapshot );

    ExportBarrier snapshotBarrier;
    ExportBarrier publicationBarrier;
    klogg::livelog::LiveLogExportService service( data );
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforeSnapshotWrite(
        service, [ &snapshotBarrier ] { snapshotBarrier.block(); } );
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforePublication(
        service, [ &publicationBarrier ] { publicationBarrier.block(); } );
    const auto job = service.start( root.filePath( QStringLiteral( "saved.log" ) ),
                                    LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    ExportTeardownGuard teardownGuard( { &snapshotBarrier, &publicationBarrier }, job );
    REQUIRE( snapshotBarrier.waitUntilEntered() );

    std::mutex progressMutex;
    int progressCount = 0;
    QObject::connect(
        job.get(), &klogg::livelog::LiveLogExportJob::progressChanged, job.get(),
        [ &progressMutex, &progressCount ]( qint64 ) {
            const std::lock_guard<std::mutex> lock( progressMutex );
            ++progressCount;
        },
        Qt::DirectConnection );
    const auto observedProgress = [ & ] {
        const std::lock_guard<std::mutex> lock( progressMutex );
        return progressCount;
    };

    snapshotBarrier.release();
    REQUIRE( klogg::livelog::LiveLogExportServiceTestAccess::waitForPendingOwnerCall( *job ) );
    REQUIRE( waitForSemanticStateWithMetaCalls(
        job.get(), [ &publicationBarrier ] { return publicationBarrier.entered(); } ) );
    auto* const timer = klogg::livelog::LiveLogExportServiceTestAccess::progressTimer( *job );
    REQUIRE( timer != nullptr );
    REQUIRE( timer->isActive() );
    const auto pendingTimerId = timer->timerId();

    QObject completionContext;
    std::optional<klogg::livelog::LiveLogExportResult> completion;
    job->onFinished( &completionContext,
                     [ &completion ]( auto result ) { completion = result; } );
    if ( cancel ) {
        job->cancel();
    }
    publicationBarrier.release();
    REQUIRE( waitForSemanticStateWithMetaCalls( job.get(),
                                                [ &job ] { return job->isFinished(); } ) );
    REQUIRE( waitForSemanticStateWithMetaCalls(
        &completionContext, [ &completion ] { return completion.has_value(); } ) );
    CHECK( *completion == ( cancel ? klogg::livelog::LiveLogExportResult::Cancelled
                                   : klogg::livelog::LiveLogExportResult::Succeeded ) );

    REQUIRE( timer->isActive() );
    REQUIRE( timer->timerId() == pendingTimerId );
    const auto progressBeforeLateCycle = observedProgress();
    QTimerEvent lateDelivery{ pendingTimerId };
    QCoreApplication::sendEvent( timer, &lateDelivery );
    CHECK( observedProgress() == progressBeforeLateCycle );
    CHECK( observedProgress() == 0 );
}

TEST_CASE( "Async live save publishes snapshot concurrent tail and future writes in order",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    const auto mode = GENERATE( LiveLogSaveAnsiMode::Strip, LiveLogSaveAnsiMode::Preserve );
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );

    const auto oldPath = root.filePath( QStringLiteral( "old.log" ) );
    const auto newPath = root.filePath( QStringLiteral( "new.log" ) );
    REQUIRE( data->bindOutputFile( oldPath, mode ) );
    data->appendUtf8( QByteArrayLiteral( "\033[31mprefix-0\033[0m\nprefix-1\n" ) );
    QFile sentinel( newPath );
    REQUIRE( sentinel.open( QIODevice::WriteOnly ) );
    REQUIRE( sentinel.write( "sentinel" ) == 8 );
    sentinel.close();

    klogg::livelog::LiveLogExportService service( data );
    ExportBarrier snapshotBarrier;
    ExportBarrier publicationBarrier;
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforeSnapshotWrite(
        service, [ &snapshotBarrier ] { snapshotBarrier.block(); } );
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforePublication(
        service, [ &publicationBarrier ] { publicationBarrier.block(); } );
    const auto job = service.start( newPath, mode, 4096 );
    REQUIRE( job != nullptr );
    REQUIRE_FALSE( service.start( root.filePath( QStringLiteral( "second.log" ) ), mode, 4096 ) );
    REQUIRE( snapshotBarrier.waitUntilEntered() );
    data->appendUtf8( QByteArrayLiteral( "tail-2\ntail-3\n" ) );
    snapshotBarrier.release();
    REQUIRE( publicationBarrier.waitUntilEnteredWithEvents() );
    data->appendUtf8( QByteArrayLiteral( "cutover-4\n" ) );
    publicationBarrier.release();
    job->waitForFinished();
    REQUIRE( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );
    CHECK( job->workerThreadId() != std::this_thread::get_id() );
    CHECK( klogg::livelog::LiveLogExportServiceTestAccess::dataAccessThreadId( *job )
           == std::this_thread::get_id() );

    data->appendUtf8( QByteArrayLiteral( "future-5\n" ) );
    data->finishInput();
    QFile saved( newPath );
    REQUIRE( saved.open( QIODevice::ReadOnly ) );
    const auto prefix = mode == LiveLogSaveAnsiMode::Strip
                            ? QByteArrayLiteral( "prefix-0\nprefix-1\n" )
                            : QByteArrayLiteral( "\033[31mprefix-0\033[0m\nprefix-1\n" );
    CHECK( saved.readAll()
           == prefix + QByteArrayLiteral( "tail-2\ntail-3\ncutover-4\nfuture-5\n" ) );

    QFile old( oldPath );
    REQUIRE( old.open( QIODevice::ReadOnly ) );
    CHECK( old.readAll() == prefix + QByteArrayLiteral( "tail-2\ntail-3\ncutover-4\n" ) );
}

TEST_CASE( "Live save completion remains observable after a fast export finishes",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    data->appendUtf8( QByteArrayLiteral( "snapshot\n" ) );

    klogg::livelog::LiveLogExportService service( data );
    const auto job = service.start( root.filePath( QStringLiteral( "saved.log" ) ),
                                    LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    job->waitForFinished();
    REQUIRE( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );

    QObject context;
    int completions = 0;
    job->onFinished( &context, [ &completions ]( auto result ) {
        CHECK( result == klogg::livelog::LiveLogExportResult::Succeeded );
        ++completions;
    } );
    QCoreApplication::processEvents();
    CHECK( completions == 1 );
}

TEST_CASE( "Completed live save releases snapshot handles cleanly before clear",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    data->appendUtf8( QByteArrayLiteral( "a\nb\nc\n" ) );

    klogg::livelog::LiveLogExportService service( data );
    const auto job = service.start( root.filePath( QStringLiteral( "saved.log" ) ),
                                    LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    job->waitForFinished();
    REQUIRE( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );

    data->clear();
    CHECK( logData->getNbLine() == 0_lcount );
}

TEST_CASE( "Async live save cancel and tail overflow preserve destination and old binding",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    const bool cancel = GENERATE( false, true );
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto oldPath = root.filePath( QStringLiteral( "old.log" ) );
    const auto newPath = root.filePath( QStringLiteral( "new.log" ) );
    REQUIRE( data->bindOutputFile( oldPath, LiveLogSaveAnsiMode::Strip ) );
    data->appendUtf8( QByteArrayLiteral( "prefix\n" ) );
    QFile sentinel( newPath );
    REQUIRE( sentinel.open( QIODevice::WriteOnly ) );
    REQUIRE( sentinel.write( "sentinel" ) == 8 );
    sentinel.close();

    klogg::livelog::LiveLogExportService service( data );
    ExportBarrier barrier;
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforeSnapshotWrite(
        service, [ &barrier ] { barrier.block(); } );
    const auto job = service.start( newPath, LiveLogSaveAnsiMode::Strip, cancel ? 4096 : 8 );
    REQUIRE( job != nullptr );
    REQUIRE( barrier.waitUntilEntered() );
    data->appendUtf8( QByteArrayLiteral( "concurrent-tail-is-larger-than-eight\n" ) );
    if ( cancel ) {
        job->cancel();
    }
    barrier.release();
    job->waitForFinished();
    CHECK( job->result() == ( cancel ? klogg::livelog::LiveLogExportResult::Cancelled
                                     : klogg::livelog::LiveLogExportResult::TailOverflow ) );
    CHECK( data->boundOutputFile() == oldPath );
    data->appendUtf8( QByteArrayLiteral( "old-still-active\n" ) );
    data->finishInput();

    REQUIRE( sentinel.open( QIODevice::ReadOnly ) );
    CHECK( sentinel.readAll() == QByteArrayLiteral( "sentinel" ) );
    QFile old( oldPath );
    REQUIRE( old.open( QIODevice::ReadOnly ) );
    CHECK( old.readAll() == QByteArrayLiteral(
               "prefix\nconcurrent-tail-is-larger-than-eight\nold-still-active\n" ) );
}

TEST_CASE( "Live save validates the final tail before replacing the destination",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto oldPath = root.filePath( QStringLiteral( "old.log" ) );
    const auto newPath = root.filePath( QStringLiteral( "new.log" ) );
    REQUIRE( data->bindOutputFile( oldPath, LiveLogSaveAnsiMode::Strip ) );
    data->appendUtf8( QByteArrayLiteral( "prefix\n" ) );

    QFile sentinel( newPath );
    REQUIRE( sentinel.open( QIODevice::WriteOnly ) );
    REQUIRE( sentinel.write( "sentinel" ) == 8 );
    sentinel.close();

    klogg::livelog::LiveLogExportService service( data );
    ExportBarrier publicationBarrier;
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforePublication(
        service, [ &publicationBarrier ] { publicationBarrier.block(); } );
    const auto job = service.start( newPath, LiveLogSaveAnsiMode::Strip, 8 );
    REQUIRE( job != nullptr );
    REQUIRE( publicationBarrier.waitUntilEnteredWithEvents() );

    data->appendUtf8( QByteArrayLiteral( "tail-larger-than-eight\n" ) );
    publicationBarrier.release();
    job->waitForFinished();

    CHECK( job->result() == klogg::livelog::LiveLogExportResult::TailOverflow );
    CHECK( data->boundOutputFile() == oldPath );
    REQUIRE( sentinel.open( QIODevice::ReadOnly ) );
    CHECK( sentinel.readAll() == QByteArrayLiteral( "sentinel" ) );
}

TEST_CASE( "Live save teardown excludes user input while pumping owner events",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    data->appendUtf8( QByteArrayLiteral( "snapshot\n" ) );
    klogg::livelog::LiveLogExportService service( data );
    ExportBarrier workerBarrier;
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforeSnapshotWrite(
        service, [ &workerBarrier ] { workerBarrier.block(); } );
    const auto job = service.start( root.filePath( QStringLiteral( "saved.log" ) ),
                                    LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    REQUIRE( workerBarrier.waitUntilEntered() );

    std::optional<QEventLoop::ProcessEventsFlags> observedFlags;
    bool released = false;
    klogg::livelog::LiveLogExportServiceTestAccess::setOwnerEventPump(
        *job, [ & ]( QEventLoop::ProcessEventsFlags flags, int maximumTime ) {
            observedFlags = flags;
            if ( !std::exchange( released, true ) ) {
                workerBarrier.release();
            }
            QCoreApplication::processEvents( flags, maximumTime );
        } );
    job->waitForFinished();

    REQUIRE( observedFlags.has_value() );
    CHECK( observedFlags->testFlag( QEventLoop::ExcludeUserInputEvents ) );
}

TEST_CASE( "Async live save cancellation wins the final publication decision",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto oldPath = root.filePath( QStringLiteral( "old.log" ) );
    const auto newPath = root.filePath( QStringLiteral( "new.log" ) );
    REQUIRE( data->bindOutputFile( oldPath, LiveLogSaveAnsiMode::Strip ) );
    data->appendUtf8( QByteArrayLiteral( "prefix\n" ) );

    QFile sentinel( newPath );
    REQUIRE( sentinel.open( QIODevice::WriteOnly ) );
    REQUIRE( sentinel.write( "sentinel" ) == 8 );
    sentinel.close();

    klogg::livelog::LiveLogExportService service( data );
    ExportBarrier publicationDecision;
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforePublication(
        service, [ &publicationDecision ] { publicationDecision.block(); } );
    const auto job = service.start( newPath, LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    REQUIRE( publicationDecision.waitUntilEnteredWithEvents() );

    job->cancel();
    publicationDecision.release();
    job->waitForFinished();

    CHECK( job->result() == klogg::livelog::LiveLogExportResult::Cancelled );
    CHECK( data->boundOutputFile() == oldPath );
    REQUIRE( sentinel.open( QIODevice::ReadOnly ) );
    CHECK( sentinel.readAll() == QByteArrayLiteral( "sentinel" ) );
}

TEST_CASE( "Published live save never adopts a same-path replacement",
           "[live-sink][live-save-cutover][live-save-async]" )
{
    const auto mode = GENERATE( LiveLogSaveAnsiMode::Strip, LiveLogSaveAnsiMode::Preserve );
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, data ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto oldPath = root.filePath( QStringLiteral( "old.log" ) );
    const auto newPath = root.filePath( QStringLiteral( "published.log" ) );
    REQUIRE( data->bindOutputFile( oldPath, mode ) );
    data->appendUtf8( QByteArrayLiteral( "prefix\n" ) );

    klogg::livelog::LiveLogExportService service( data );
    ExportBarrier publicationBarrier;
    bool replacementCreated = false;
    klogg::livelog::LiveLogExportServiceTestAccess::setBeforePublication(
        service, [ &publicationBarrier ] { publicationBarrier.block(); } );
    klogg::livelog::LiveLogExportServiceTestAccess::setAfterPublish( service, [ & ] {
        if ( !QFile::remove( newPath ) ) {
            return;
        }
        QFile replacement( newPath );
        replacementCreated = replacement.open( QIODevice::WriteOnly )
                             && replacement.write( "replacement-sentinel" ) == 20;
    } );
    const auto job = service.start( newPath, mode, 4096 );
    REQUIRE( job != nullptr );
    REQUIRE( publicationBarrier.waitUntilEnteredWithEvents() );
    data->appendUtf8( QByteArrayLiteral( "after-publication\n" ) );
    publicationBarrier.release();
    job->waitForFinished();

    if ( replacementCreated ) {
        CHECK( job->result() == klogg::livelog::LiveLogExportResult::PublishedReopenFailed );
        CHECK( data->boundOutputFile() == oldPath );
        data->appendUtf8( QByteArrayLiteral( "old-remains-active\n" ) );
        data->finishInput();

        QFile replacement( newPath );
        REQUIRE( replacement.open( QIODevice::ReadOnly ) );
        CHECK( replacement.readAll() == QByteArrayLiteral( "replacement-sentinel" ) );
        QFile old( oldPath );
        REQUIRE( old.open( QIODevice::ReadOnly ) );
        CHECK( old.readAll()
               == QByteArrayLiteral( "prefix\nafter-publication\nold-remains-active\n" ) );
    }
    else {
        CHECK( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );
        CHECK( data->boundOutputFile() == newPath );
        data->appendUtf8( QByteArrayLiteral( "new-remains-active\n" ) );
        data->finishInput();

        QFile published( newPath );
        REQUIRE( published.open( QIODevice::ReadOnly ) );
        CHECK( published.readAll()
               == QByteArrayLiteral( "prefix\nafter-publication\nnew-remains-active\n" ) );
        QFile old( oldPath );
        REQUIRE( old.open( QIODevice::ReadOnly ) );
        CHECK( old.readAll() == QByteArrayLiteral( "prefix\nafter-publication\n" ) );
    }
}

TEST_CASE( "LiveStreamFileSink cleanupUnusedCapturesAsync removes stale dirs while preserving active and retained ones",
           "[live-sink][cleanup]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );

    const QString staleId = QStringLiteral( "stale-capture" );
    const QString retainedId = QStringLiteral( "retained-capture" );
    const QString activeId = QStringLiteral( "active-capture" );

    {
        auto staleLog = std::make_shared<LogData>();
        LiveStreamFileSink staleSink( staleId, staleLog, root.path() );
        staleSink.appendUtf8( "stale\n" );
        staleSink.finishInput();
    }
    {
        auto retainedLog = std::make_shared<LogData>();
        LiveStreamFileSink retainedSink( retainedId, retainedLog, root.path() );
        retainedSink.appendUtf8( "retained\n" );
        retainedSink.finishInput();
    }

    auto activeLog = std::make_shared<LogData>();
    LiveStreamFileSink activeSink( activeId, activeLog, root.path() );
    activeSink.appendUtf8( "active\n" );

    LiveStreamFileSink::cleanupUnusedCapturesAsync( QSet<QString>{ retainedId }, root.path() );
    const QString stalePath = QDir( root.path() ).filePath( staleId );
    REQUIRE( waitUiState( [ &stalePath ] { return !QDir( stalePath ).exists(); } ) );
    LiveStreamFileSink::shutdownBackgroundWorkers();

    CHECK_FALSE( QDir( stalePath ).exists() );
    CHECK( QDir( QDir( root.path() ).filePath( retainedId ) ).exists() );
    CHECK( QDir( QDir( root.path() ).filePath( activeId ) ).exists() );
}

TEST_CASE( "LiveStreamFileSink migrates legacy segment_*.log files on startup",
           "[live-sink][migration]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );

    const QString captureId = QStringLiteral( "legacy-session-001" );
    const QString captureDir = QDir( root.path() ).filePath( captureId );
    REQUIRE( QDir().mkpath( captureDir ) );

    auto writeSegment = [ & ]( const QString& name, const QByteArray& bytes ) {
        QFile seg( QDir( captureDir ).filePath( name ) );
        REQUIRE( seg.open( QIODevice::WriteOnly ) );
        REQUIRE( seg.write( bytes ) == bytes.size() );
    };
    writeSegment( QStringLiteral( "segment_000001.log" ), QByteArrayLiteral( "second" ) );
    writeSegment( QStringLiteral( "segment_000000.log" ), QByteArrayLiteral( "first\n" ) );
    writeSegment( QStringLiteral( "segment_000010.log" ), QByteArrayLiteral( "tenth\n" ) );

    auto logData = std::make_shared<LogData>();
    LiveStreamFileSink sink( captureId, logData, root.path() );

    REQUIRE( logData->getNbLine() == 3_lcount );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "first" ) );
    CHECK( logData->getLineString( 1_lnum ) == QStringLiteral( "second" ) );
    CHECK( logData->getLineString( 2_lnum ) == QStringLiteral( "tenth" ) );
    CHECK( QFileInfo::exists( QDir( captureDir ).filePath( QStringLiteral( "capture.log" ) ) ) );
    CHECK_FALSE(
        QFileInfo::exists( QDir( captureDir ).filePath( QStringLiteral( "segment_000000.log" ) ) ) );
}

TEST_CASE( "Strip export activation preserves split UTF-8 and ANSI sequences across cutover",
           "[live-sink][live-save-cutover][strip]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );

    // Append a line whose ANSI escape (\x1b[31m) is split across cutover.
    sink->appendUtf8( QByteArrayLiteral( "ok\n\x1b[3" ) );

    const auto outPath = root.filePath( QStringLiteral( "split-strip.log" ) );
    klogg::livelog::LiveLogExportService service( sink );
    const auto job = service.start( outPath, LiveLogSaveAnsiMode::Strip, 4096 );
    REQUIRE( job != nullptr );
    job->waitForFinished();
    REQUIRE( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );

    // Complete the ANSI sequence and also split UTF-8 'é' (C3 A9) across appends.
    sink->appendUtf8( QByteArrayLiteral( "1mred\x1b[0m caf\xC3" ) );
    sink->appendUtf8( QByteArrayLiteral( "\xA9\n" ) );
    sink->finishInput();

    QFile outFile( outPath );
    REQUIRE( outFile.open( QIODevice::ReadOnly ) );
    CHECK( outFile.readAll() == QByteArrayLiteral( "ok\nred caf\xC3\xA9\n" ) );
}

TEST_CASE( "LiveStreamFileSink cleanup skips capture directories with an active cross-process lease",
           "[live-sink][cleanup]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );

    const QString leasedId = QStringLiteral( "other-instance-capture" );
    const QString leasedDir = QDir( root.path() ).filePath( leasedId );
    REQUIRE( QDir().mkpath( leasedDir ) );
    {
        QFile marker( QDir( leasedDir ).filePath( QStringLiteral( "capture.log" ) ) );
        REQUIRE( marker.open( QIODevice::WriteOnly ) );
        REQUIRE( marker.write( "busy\n" ) == 5 );
    }

    QLockFile externalLease(
        QDir( root.path() ).filePath( QStringLiteral( ".%1.lock" ).arg( leasedId ) ) );
    externalLease.setStaleLockTime( 0 );
    REQUIRE( externalLease.tryLock( 0 ) );

    LiveStreamFileSink::cleanupUnusedCapturesAsync( {}, root.path() );
    LiveStreamFileSink::shutdownBackgroundWorkers();

    CHECK( QDir( leasedDir ).exists() );
    externalLease.unlock();
}

TEST_CASE( "LiveStreamFileSink seals unterminated partial line across generation reconnect",
           "[live-sink][generation]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );

    sink->appendUtf8( QByteArrayLiteral( "old-partial" ) );
    sink->finishInput();
    sink->appendUtf8( QByteArrayLiteral( "new-record\n" ) );
    sink->finishInput();

    REQUIRE( logData->getNbLine() == 2_lcount );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "old-partial" ) );
    CHECK( logData->getLineString( 1_lnum ) == QStringLiteral( "new-record" ) );
}

TEST_CASE( "Managed live indexing calculates identical tab-stop width for single and split appends",
           "[live-sink][tabs]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ singleLog, singleSink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    auto [ splitLog, splitSink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );

    singleSink->appendUtf8( QByteArrayLiteral( "abc\tX\n" ) );
    splitSink->appendUtf8( QByteArrayLiteral( "abc" ) );
    splitSink->appendUtf8( QByteArrayLiteral( "\tX\n" ) );

    CHECK( singleLog->getMaxLength() == 9_length );
    CHECK( splitLog->getMaxLength() == 9_length );
}

TEST_CASE( "LiveStreamFileSink writeOutputExportSnapshot returns false cleanly on external truncation",
           "[live-sink][live-save-cutover]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    sink->appendUtf8( QByteArrayLiteral( "0123456789abcdef\n" ) );

    const auto candidate = sink->beginOutputExport( LiveLogSaveAnsiMode::Preserve, 4096 );
    REQUIRE( candidate.has_value() );

    QFile truncateFile( sink->backingFilePath() );
    REQUIRE( truncateFile.open( QIODevice::ReadWrite ) );
    REQUIRE( truncateFile.resize( 0 ) );
    truncateFile.close();

    LiveStreamFileSink::ExportEncodingState state;
    const bool ok = LiveStreamFileSink::writeOutputExportSnapshot(
        *candidate, state, []( const QByteArray& chunk ) -> qint64 { return chunk.size(); } );
    CHECK_FALSE( ok );
    sink->cancelOutputExport( candidate->id );
}

namespace klogg {
struct LiveStreamFileSinkCloseTestAccess {
    static void injectOutputError( LiveStreamFileSink& sink, CaptureOutputError error )
    {
        std::lock_guard<std::recursive_mutex> lock( sink.mutex_ );
        sink.reportOutputError( error );
    }
};
} // namespace klogg

TEST_CASE( "LiveStreamFileSink flushOutputForClose retry clears Flush error but preserves Write error",
           "[live-sink][close]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto outPath = root.filePath( QStringLiteral( "retry-close.log" ) );
    REQUIRE( sink->bindOutputFile( outPath, LiveLogSaveAnsiMode::Strip ) );
    sink->appendUtf8( QByteArrayLiteral( "line\n" ) );

    klogg::LiveStreamFileSinkCloseTestAccess::injectOutputError( *sink, CaptureOutputError::Flush );
    REQUIRE( sink->outputError() == CaptureOutputError::Flush );
    CHECK_FALSE( sink->flushOutputForClose().has_value() );
    CHECK_FALSE( sink->outputError().has_value() );

    klogg::LiveStreamFileSinkCloseTestAccess::injectOutputError( *sink, CaptureOutputError::Write );
    CHECK( sink->flushOutputForClose() == CaptureOutputError::Write );

    // A later transient Flush error must not mask the earlier unresolved Write loss.
    klogg::LiveStreamFileSinkCloseTestAccess::injectOutputError( *sink, CaptureOutputError::Flush );
    CHECK( sink->flushOutputForClose() == CaptureOutputError::Write );
}

TEST_CASE( "LiveStreamFileSink clear never truncates an externally replaced bound output file",
           "[live-sink][clear]" )
{
    const auto mode = GENERATE( LiveLogSaveAnsiMode::Preserve, LiveLogSaveAnsiMode::Strip );
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto outPath = root.filePath( QStringLiteral( "replaced-on-clear.log" ) );
    REQUIRE( sink->bindOutputFile( outPath, mode ) );
    sink->appendUtf8( QByteArrayLiteral( "original\n" ) );

    if ( !QFile::remove( outPath ) ) {
        SUCCEED( "Platform disallows unlinking open file; skip replacement check." );
        return;
    }
    {
        QFile foreign( outPath );
        REQUIRE( foreign.open( QIODevice::WriteOnly ) );
        REQUIRE( foreign.write( "foreign-content\n" ) == 16 );
    }

    sink->clear();

    QFile verifyForeign( outPath );
    REQUIRE( verifyForeign.open( QIODevice::ReadOnly ) );
    CHECK( verifyForeign.readAll() == QByteArrayLiteral( "foreign-content\n" ) );
    CHECK( sink->outputError() == CaptureOutputError::Open );
    CHECK( logData->getNbLine() == 0_lcount );
}

TEST_CASE( "LiveStreamFileSink rejects concurrent capture directory lease acquisition",
           "[live-sink][lease]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    const QString sharedId = QStringLiteral( "leased-duplicate-session" );
    auto firstLog = std::make_shared<LogData>();
    LiveStreamFileSink firstSink( sharedId, firstLog, root.path() );

    auto secondLog = std::make_shared<LogData>();
    CHECK_THROWS_AS( LiveStreamFileSink( sharedId, secondLog, root.path() ), std::runtime_error );

    const QString externalId = QStringLiteral( "externally-leased-session" );
    QLockFile externalLease(
        QDir( root.path() ).filePath( QStringLiteral( ".%1.lock" ).arg( externalId ) ) );
    externalLease.setStaleLockTime( 0 );
    REQUIRE( externalLease.tryLock( 0 ) );
    auto thirdLog = std::make_shared<LogData>();
    CHECK_THROWS_AS( LiveStreamFileSink( externalId, thirdLog, root.path() ), std::runtime_error );
    externalLease.unlock();
}

TEST_CASE( "LiveStreamFileSink Strip output recovery preserves active partial line",
           "[live-sink][strip][recovery]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    const auto outPath = root.filePath( QStringLiteral( "strip-recovery.log" ) );
    REQUIRE( sink->bindOutputFile( outPath, LiveLogSaveAnsiMode::Strip ) );

    sink->appendUtf8( QByteArrayLiteral( "ok\n\x1b[3" ) );
    if ( !QFile::remove( outPath ) ) {
        SUCCEED( "Platform disallows unlinking open file; skip delete recovery check." );
        return;
    }

    REQUIRE( sink->ensureBoundOutputFile() );
    sink->appendUtf8( QByteArrayLiteral( "1mred\x1b[0m\n" ) );
    sink->finishInput();

    QFile verifyOut( outPath );
    REQUIRE( verifyOut.open( QIODevice::ReadOnly ) );
    CHECK( verifyOut.readAll() == QByteArrayLiteral( "ok\nred\n" ) );
}

TEST_CASE( "Live export includes deferred managed append bytes flushed while reload is busy",
           "[live-sink][live-save-cutover][deferred]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    sink->appendUtf8( QByteArrayLiteral( "initial-line\n" ) );

    // Trigger an asynchronous reload and immediately append while the worker is busy.
    logData->reload();
    sink->appendUtf8( QByteArrayLiteral( "deferred-batch\n" ) );

    const auto outPath = root.filePath( QStringLiteral( "deferred-export.log" ) );
    klogg::livelog::LiveLogExportService service( sink );
    const auto job = service.start( outPath, LiveLogSaveAnsiMode::Preserve, 4096 );
    REQUIRE( job != nullptr );
    job->waitForFinished();
    REQUIRE( job->result() == klogg::livelog::LiveLogExportResult::Succeeded );

    QFile exported( outPath );
    REQUIRE( exported.open( QIODevice::ReadOnly ) );
    CHECK( exported.readAll() == QByteArrayLiteral( "initial-line\ndeferred-batch\n" ) );
}

TEST_CASE( "Managed append preserves exact tab width after worker reload on trailing tab line",
           "[live-sink][tabs]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    sink->appendUtf8( QByteArrayLiteral( "1234567\t\n\t" ) );

    QSignalSpy loadedSpy( logData.get(), &SearchableLogData::loadingFinished );
    REQUIRE( loadedSpy.isValid() );
    logData->reload();
    REQUIRE( waitUiState( [ & ] { return loadedSpy.count() > 0; } ) );

    sink->appendUtf8( QByteArrayLiteral( "12345678\n" ) );
    // Line 1 is "\t12345678" -> tab expands to 8 spaces + 8 chars = 16 columns.
    CHECK( logData->getMaxLength() == 16_length );
}

TEST_CASE( "Snapshot sync on verified growth preserves complete-row identities",
           "[live-sink][live-save-cutover][deferred]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    auto [ logData, sink ] = makeLiveExportSink( makeExportCaptureId(), root.path() );
    sink->appendUtf8( QByteArrayLiteral( "line-zero\nline-one\n" ) );

    const auto beforeSnapshot = logData->createReadSnapshot( klogg::SnapshotScope::PresentedRows );
    REQUIRE( beforeSnapshot );
    const auto rowZeroId = beforeSnapshot->row( 0_lnum ).identity;

    // Append directly to the backing file to simulate deferred growth on disk.
    {
        QFile diskFile( sink->backingFilePath() );
        REQUIRE( diskFile.open( QIODevice::WriteOnly | QIODevice::Append ) );
        REQUIRE( diskFile.write( "line-two\n" ) == 9 );
    }

    REQUIRE( logData->syncManagedFileForSnapshot( 28 ) );
    CHECK( logData->getNbLine() == 3_lcount );
    CHECK( logData->rowForIdentity( rowZeroId ) == 0_lnum );
}

TEST_CASE( "LiveStreamFileSink initializes generation separator when restoring unterminated capture.log",
           "[live-sink][generation][restore]" )
{
    QTemporaryDir root;
    REQUIRE( root.isValid() );

    const QString captureId = QStringLiteral( "restore-unterminated-capture" );
    const QString captureLogPath = QDir( QDir( root.path() ).filePath( captureId ) )
                                       .filePath( QStringLiteral( "capture.log" ) );

    {
        auto firstLog = std::make_shared<LogData>();
        LiveStreamFileSink firstSink( captureId, firstLog, root.path() );
        firstSink.appendUtf8( QByteArrayLiteral( "old-partial" ) );
        firstSink.finishInput();
    }
    REQUIRE( readAllBytes( captureLogPath ) == QByteArrayLiteral( "old-partial" ) );

    auto restoredLog = std::make_shared<LogData>();
    LiveStreamFileSink restoredSink( captureId, restoredLog, root.path() );

    // Restoring must preserve original file bytes until the next append arrives.
    CHECK( readAllBytes( captureLogPath ) == QByteArrayLiteral( "old-partial" ) );
    REQUIRE( restoredLog->getNbLine() == 1_lcount );
    CHECK( restoredLog->getLineString( 0_lnum ) == QStringLiteral( "old-partial" ) );

    const auto appendRes = restoredSink.appendUtf8( QByteArrayLiteral( "new-record\n" ) );
    CHECK( appendRes.acceptedBytes == 11 );
    CHECK( appendRes.committedLines == 1_lcount );
    CHECK( readAllBytes( captureLogPath ) == QByteArrayLiteral( "old-partial\nnew-record\n" ) );
    REQUIRE( restoredLog->getNbLine() == 2_lcount );
    CHECK( restoredLog->getLineString( 0_lnum ) == QStringLiteral( "old-partial" ) );
    CHECK( restoredLog->getLineString( 1_lnum ) == QStringLiteral( "new-record" ) );
}

TEST_CASE( "LiveStreamFileSink Restore bind separates unterminated ANSI tail in Preserve and Strip modes",
           "[live-sink][generation][restore][ansi]" )
{
    const auto mode = GENERATE( LiveLogSaveAnsiMode::Preserve, LiveLogSaveAnsiMode::Strip );
    const bool tempCapturePresent = GENERATE( true, false );
    CAPTURE( static_cast<int>( mode ), tempCapturePresent );

    QTemporaryDir root;
    QTemporaryDir userDir;
    REQUIRE( root.isValid() );
    REQUIRE( userDir.isValid() );

    const QByteArray oldRaw = QByteArrayLiteral( "\x1b[31mold\x1b[0m" );
    const QByteArray oldStripped = QByteArrayLiteral( "old" );
    const QByteArray newRaw = QByteArrayLiteral( "\x1b[32mnew\x1b[0m\n" );
    const QByteArray newStripped = QByteArrayLiteral( "new\n" );

    const QString outPath = userDir.filePath( QStringLiteral( "restored-output.log" ) );
    const QByteArray initialOut = ( mode == LiveLogSaveAnsiMode::Preserve ) ? oldRaw : oldStripped;
    {
        QFile out( outPath );
        REQUIRE( out.open( QIODevice::WriteOnly ) );
        REQUIRE( out.write( initialOut ) == initialOut.size() );
    }

    const QString captureId = QStringLiteral( "restore-bind-ansi" );
    if ( tempCapturePresent ) {
        const QString captureDir = QDir( root.path() ).filePath( captureId );
        REQUIRE( QDir().mkpath( captureDir ) );
        QFile temp( QDir( captureDir ).filePath( QStringLiteral( "capture.log" ) ) );
        REQUIRE( temp.open( QIODevice::WriteOnly ) );
        REQUIRE( temp.write( oldRaw ) == oldRaw.size() );
    }

    auto logData = std::make_shared<LogData>();
    LiveStreamFileSink sink( captureId, logData, root.path() );
    REQUIRE( sink.bindOutputFile( outPath, mode, OutputBindMode::Restore ) );

    // Original bound output file bytes remain untouched until the next append.
    CHECK( readAllBytes( outPath ) == initialOut );

    const auto appendRes = sink.appendUtf8( newRaw );
    CHECK( appendRes.acceptedBytes == newRaw.size() );
    CHECK( appendRes.committedLines == 1_lcount );
    sink.finishInput();

    REQUIRE( logData->getNbLine() == 2_lcount );
    if ( mode == LiveLogSaveAnsiMode::Preserve ) {
        CHECK( readAllBytes( outPath ) == oldRaw + QByteArrayLiteral( "\n" ) + newRaw );
        CHECK( logData->getLineString( 0_lnum ) == QString::fromUtf8( oldRaw ) );
        CHECK( logData->getLineString( 1_lnum ) == QStringLiteral( "\x1b[32mnew\x1b[0m" ) );
    }
    else {
        CHECK( readAllBytes( outPath ) == oldStripped + QByteArrayLiteral( "\n" ) + newStripped );
        const QByteArray expectedLine0 = tempCapturePresent ? oldRaw : oldStripped;
        CHECK( logData->getLineString( 0_lnum ) == QString::fromUtf8( expectedLine0 ) );
        CHECK( logData->getLineString( 1_lnum ) == QStringLiteral( "\x1b[32mnew\x1b[0m" ) );
    }
}

TEST_CASE( "LiveStreamFileSink migrates zero-byte sealed legacy segments and preserves non-LF tail boundary",
           "[live-sink][migration][generation]" )
{
    struct MigrationCase {
        const char* name;
        std::vector<QByteArray> segments;
        QByteArray expectedFile;
        std::vector<QString> expectedLines;
        bool checkReconnect = false;
    };

    const std::vector<MigrationCase> cases = {
        { "sole-empty", { "" }, "\n", { "" }, false },
        { "leading-empty", { "", "b\n" }, "\nb\n", { "", "b" }, false },
        { "middle-empty-after-lf", { "a\n", "", "c\n" }, "a\n\nc\n", { "a", "", "c" }, false },
        { "middle-empty-after-non-lf", { "a", "", "c\n" }, "a\n\nc\n", { "a", "", "c" }, false },
        { "trailing-empty-after-non-lf", { "a", "" }, "a\n\n", { "a", "" }, false },
        { "trailing-empty-after-lf", { "a\n", "" }, "a\n\n", { "a", "" }, false },
        { "consecutive-empty", { "", "" }, "\n\n", { "", "" }, false },
        { "non-lf-final-reconnect", { "first\n", "second" }, "first\nsecond", { "first", "second" }, true },
    };

    for ( const auto& testCase : cases ) {
        DYNAMIC_SECTION( testCase.name )
        {
            QTemporaryDir root;
            REQUIRE( root.isValid() );

            const QString captureId = QStringLiteral( "legacy-empty-%1" ).arg( testCase.name );
            const QString captureDir = QDir( root.path() ).filePath( captureId );
            REQUIRE( QDir().mkpath( captureDir ) );

            for ( size_t idx = 0; idx < testCase.segments.size(); ++idx ) {
                const QString segName
                    = QStringLiteral( "segment_%1.log" )
                          .arg( static_cast<qulonglong>( idx ), 6, 10, QLatin1Char( '0' ) );
                QFile seg( QDir( captureDir ).filePath( segName ) );
                REQUIRE( seg.open( QIODevice::WriteOnly ) );
                const auto& bytes = testCase.segments[ idx ];
                REQUIRE( seg.write( bytes ) == bytes.size() );
            }

            auto logData = std::make_shared<LogData>();
            LiveStreamFileSink sink( captureId, logData, root.path() );
            const QString captureLogPath
                = QDir( captureDir ).filePath( QStringLiteral( "capture.log" ) );

            CHECK( readAllBytes( captureLogPath ) == testCase.expectedFile );
            REQUIRE( logData->getNbLine() == LinesCount( testCase.expectedLines.size() ) );
            for ( size_t idx = 0; idx < testCase.expectedLines.size(); ++idx ) {
                CHECK( logData->getLineString( LineNumber( idx ) ) == testCase.expectedLines[ idx ] );
            }

            if ( testCase.checkReconnect ) {
                sink.appendUtf8( QByteArrayLiteral( "reconnected\n" ) );
                sink.finishInput();
                CHECK( readAllBytes( captureLogPath )
                       == QByteArrayLiteral( "first\nsecond\nreconnected\n" ) );
                REQUIRE( logData->getNbLine() == 3_lcount );
                CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "first" ) );
                CHECK( logData->getLineString( 1_lnum ) == QStringLiteral( "second" ) );
                CHECK( logData->getLineString( 2_lnum ) == QStringLiteral( "reconnected" ) );
            }
        }
    }
}
