/*
 * Copyright (C) 2026 Anton Filimonov and other contributors
 *
 * This file is part of klogg.
 *
 * klogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * klogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; even without implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with klogg.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "foldersearchengine.h"

#include <QFile>
#include <QMetaObject>
#include <QTextCodec>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <exception>
#include <memory>
#include <string_view>
#include <utility>

#include "configuration.h"
#include "encodingdetector.h"
#include "encodingutils.h"
#include "foldersearchtypes.h"
#include "linetypes.h"
#include "log.h"
#include "regularexpression.h"
#include "searchablelogdata.h"
#include "singlefilesearch.h"

namespace {

// Whole-file fast-path cap, binary detection window, and default block size are
// owned by klogg::search::SingleFileScanOptions (singlefilesearch.h).
constexpr int MaxDetachedEnumerations = 1;
constexpr auto CooperativeEnumerationStopGrace = std::chrono::milliseconds( 100 );

// True if `shouldStop` is set and reports stop. A null predicate never stops.
bool stopped( const std::function<bool()>& shouldStop )
{
    return shouldStop && shouldStop();
}

struct FolderEnumerationState {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> canceled{ false };
    std::shared_ptr<std::atomic<int>> detachedCount;
    bool done{ false };
    bool detached{ false };
    QStringList filePaths;
    std::exception_ptr failure;
};

// The only variation between a worker-owned batch and the native streaming
// engine is where each finished group goes. The matcher, arena, cancellation
// and bounded file pool must have identical semantics for both consumers.
using Status = FolderSearchEngine::CompletionStatus;

template <typename Publish>
Status scanMembers( const QStringList& paths, const RegularExpression& expression,
                    klogg::folder::ContextOptions context, const FolderSearchEngine::ScanSettings& settings,
                    const FolderSearchEngine::StopPredicate& stop, Publish publish )
{
    if ( stop() ) return Status::Cancelled;
    if ( paths.isEmpty() ) return Status::Ready;
    auto cores = std::thread::hardware_concurrency();
    if ( cores == 0 ) cores = 4;
    const auto count = std::min<size_t>( std::min( cores, 16u ), static_cast<size_t>( paths.size() ) );

    // hs_clone_scratch reads the shared prototype. Build matchers serially,
    // then grant each worker exclusive use of its matcher until the pool joins.
    std::vector<std::unique_ptr<PatternMatcher>> matchers;
    matchers.reserve( count );
    for ( size_t i = 0; i < count; ++i ) {
        if ( stop() ) return Status::Cancelled;
        matchers.push_back( expression.createMatcher() );
    }
    const auto arena = std::make_shared<klogg::folder::ScanArena>();
    std::atomic<int> next{ 0 };
    std::atomic<bool> retentionFailed{ false };
    const auto scan = [&]( size_t workerIndex, const std::atomic<bool>& failed ) {
        const FolderSearchEngine::StopPredicate shouldStop = [&] {
            return failed.load( std::memory_order_relaxed ) || stop();
        };
        while ( true ) {
            const int fileIndex = next.fetch_add( 1, std::memory_order_relaxed );
            if ( fileIndex >= paths.size() || shouldStop() ) break;
            auto group = FolderSearchEngine::scanFileWithSettings( paths[ fileIndex ], *matchers[ workerIndex ],
                settings, FolderSearchEngine::DefaultBlockSize, shouldStop, context, arena );
            if ( !group.retentionError.isEmpty() ) retentionFailed = true;
            publish( fileIndex, std::move( group ) );
        }
    };
    const auto launch = []( std::function<void()> task ) { return std::thread( std::move( task ) ); };
    if ( !klogg::folder::detail::runScannerPool( count, scan, launch ) ) return Status::Failed;
    if ( stop() ) return Status::Cancelled;
    return retentionFailed ? Status::RetentionFailure : Status::Ready;
}

} // namespace

bool klogg::folder::detail::runScannerPool( size_t count, const ScannerTask& scan,
                                           const ScannerLauncher& launch )
{
    std::atomic<bool> failed{ false };
    const auto work = [&]( size_t index ) {
        try {
            scan( index, failed );
        } catch ( ... ) {
            failed = true;
        }
    };
    if ( count == 1 ) {
        work( 0 ); // Single file/core: no thread or launch overhead.
    } else {
        std::vector<std::thread> pool;
        try {
            pool.reserve( count ); // Moving a launched thread into its slot cannot throw.
            for ( size_t i = 0; i < count && !failed; ++i ) {
                pool.push_back( launch( [&, i] { work( i ); } ) );
            }
        } catch ( ... ) {
            failed = true;
        }
        for ( auto& thread : pool ) thread.join();
    }
    return !failed;
}

FolderSearchEngine::ScanSettings FolderSearchEngine::ScanSettings::capture()
{
    return { SearchSettings::capture(), Configuration::get().defaultEncodingMib() };
}

FolderSearchEngine::FolderSearchEngine( QObject* parent )
    : FolderSearchEngine( FolderEnumerator{}, parent )
{
}

FolderSearchEngine::FolderSearchEngine( FolderEnumerator folderEnumerator, QObject* parent )
    : QObject( parent )
    , folderEnumerator_( std::move( folderEnumerator ) )
{
    workerThread_ = std::thread( [ this ] { workerLoop(); } );
}

FolderSearchEngine::~FolderSearchEngine()
{
    requestShutdown();
    finishRetirement();
}

void FolderSearchEngine::requestShutdown()
{
    {
        std::lock_guard<std::mutex> lock( requestMutex_ );
        shutdown_ = true;
        pendingRequest_.valid = false;
    }
    interruptRequested_ = true;
    requestCv_.notify_all();
}

QFuture<void> FolderSearchEngine::retire()
{
    if ( !retirementCompletion_.isStarted() ) {
        retirementCompletion_.reportStarted();
        requestShutdown();
        bumpGeneration();
    }
    return retirementCompletion_.future();
}

void FolderSearchEngine::finishRetirement()
{
    if ( workerThread_.joinable() ) workerThread_.join();
    if ( retirementCompletion_.isStarted() && !retirementCompletion_.isFinished() ) {
        retirementCompletion_.reportFinished();
    }
}

quint64 FolderSearchEngine::submit( Request request )
{
    if ( shutdown_.load( std::memory_order_relaxed ) ) return currentGeneration();
    request.settings = ScanSettings::capture();
    request.generation = bumpGeneration();
    request.valid = true;
    interruptRequested_ = false;
    const auto generation = request.generation;
    {
        std::lock_guard<std::mutex> lock( requestMutex_ );
        pendingRequest_ = std::move( request );
    }
    requestCv_.notify_one();
    return generation;
}

quint64 FolderSearchEngine::startSearch( const QStringList& filePaths,
                                         const RegularExpressionPattern& pattern,
                                         klogg::folder::ContextOptions context )
{
    Request request;
    request.source = RequestSource::FilePaths;
    request.filePaths = filePaths;
    request.pattern = pattern;
    request.context = context;
    return submit( std::move( request ) );
}

quint64 FolderSearchEngine::startFolderSearch(
    const QString& folderPath, const RegularExpressionPattern& pattern,
    klogg::folder::ContextOptions context )
{
    Request request;
    request.source = RequestSource::Folder;
    request.folderPath = folderPath;
    request.pattern = pattern;
    request.context = context;
    return submit( std::move( request ) );
}

quint64 FolderSearchEngine::scanSynchronously( const QStringList& filePaths,
                                               const RegularExpressionPattern& pattern,
                                               klogg::folder::ContextOptions context )
{
    if ( shutdown_.load( std::memory_order_relaxed ) ) return currentGeneration();
    const auto settings = ScanSettings::capture();
    const quint64 gen = bumpGeneration();
    interruptRequested_ = false;
    runSearchWithSettings( gen, filePaths, pattern, context, settings );
    return gen;
}

quint64 FolderSearchEngine::bumpGeneration()
{
    const auto generation = generation_.fetch_add( 1, std::memory_order_relaxed ) + 1;
    const std::lock_guard<std::mutex> lock( resultsMutex_ );
    completion_.reset();
    resultsConsumed_ = false;
    // Keep the slots allocated while old workers unwind, but release all
    // unclaimed leases. Publication checks the generation under this same lock.
    for ( auto& group : pending_ ) {
        group.reset();
    }
    return generation;
}

void FolderSearchEngine::interrupt()
{
    interruptRequested_ = true;
    std::lock_guard<std::mutex> lock( requestMutex_ );
    pendingRequest_.valid = false;
}

std::vector<klogg::folder::FileGroup> FolderSearchEngine::takeResults()
{
    std::lock_guard<std::mutex> lock( resultsMutex_ );
    std::vector<klogg::folder::FileGroup> out;
    for ( auto& group : pending_ ) {
        if ( group ) resultsConsumed_ = true;
        if ( group && ( !group->matches.empty() || group->content
                        || !group->retentionError.isEmpty() ) ) {
            out.push_back( std::move( *group ) );
        }
        group.reset();
    }
    return out;
}

std::optional<FolderSearchEngine::CompletedSearch> FolderSearchEngine::takeCompletedSearch( quint64 generation )
{
    std::lock_guard<std::mutex> lock( resultsMutex_ );
    if ( !completion_ || completion_->generation != generation
         || currentGeneration() != generation ) return {};
    const bool sizeMatches = pending_.size() == static_cast<size_t>( completion_->filePaths.size() );
    std::vector<klogg::folder::FileGroup> groups;
    if ( !resultsConsumed_ && completion_->status == CompletionStatus::Ready && sizeMatches ) {
        groups.reserve( pending_.size() ); // Allocate before consuming the receipt.
        for ( auto& group : pending_ ) {
            if ( !group ) break;
            groups.push_back( std::move( *group ) );
        }
    }
    auto result = std::move( *completion_ );
    completion_.reset();
    if ( resultsConsumed_ ) {
        // Reject a competing bulk owner without destroying the streaming
        // consumer's remaining groups or retained source leases.
        if ( result.status == CompletionStatus::Ready ) result.status = CompletionStatus::ResultsConsumed;
        return result;
    }
    if ( result.status == CompletionStatus::Ready ) {
        if ( sizeMatches && groups.size() == pending_.size() ) {
            result.groups = std::move( groups );
        } else {
            result.status = CompletionStatus::Failed;
        }
    }
    for ( auto& group : pending_ ) group.reset();
    resultsConsumed_ = true;
    return result;
}

void FolderSearchEngine::finishSearch( quint64 generation, CompletionStatus status,
                                       const ScanSettings& settings, const QStringList& filePaths )
{
    {
        std::lock_guard<std::mutex> lock( resultsMutex_ );
        if ( currentGeneration() == generation ) {
            completion_ = CompletedSearch{ generation, status, filePaths, {}, settings };
        }
    }
    Q_EMIT searchFinished( generation );
}

std::optional<klogg::folder::FileGroup> FolderSearchEngine::takeCompletedGroup( int fileIndex )
{
    std::lock_guard<std::mutex> lock( resultsMutex_ );
    if ( fileIndex < 0 || static_cast<size_t>( fileIndex ) >= pending_.size() ) {
        return std::nullopt;
    }
    auto& group = pending_[ static_cast<size_t>( fileIndex ) ];
    if ( group ) resultsConsumed_ = true;
    return std::exchange( group, std::nullopt );
}

void FolderSearchEngine::runSearch( quint64 gen, const QStringList& filePaths,
                                    const RegularExpressionPattern& pattern,
                                    klogg::folder::ContextOptions context )
{
    runSearchWithSettings( gen, filePaths, pattern, context, ScanSettings::capture() );
}

void FolderSearchEngine::runSearchWithSettings( quint64 gen, const QStringList& filePaths,
                                    const RegularExpressionPattern& pattern,
                                    klogg::folder::ContextOptions context, const ScanSettings& settings )
{
    if ( shutdown_.load( std::memory_order_relaxed ) ) return;
    const StopPredicate stop = [this, gen] {
        return currentGeneration() != gen || interruptRequested_.load( std::memory_order_relaxed );
    };
    const auto run = [&] {
        if ( stop() ) return Status::Cancelled;
        const RegularExpression expression( pattern, settings.search.backend );
        if ( !expression.isValid() ) return Status::CompileFailure;
        {
            std::lock_guard<std::mutex> lock( resultsMutex_ );
            if ( currentGeneration() != gen ) return Status::Cancelled;
            pending_.assign( static_cast<size_t>( filePaths.size() ), std::nullopt );
            completion_.reset();
            resultsConsumed_ = false;
            matchCount_ = 0;
        }
        Q_EMIT searchStarted( gen );
        std::atomic<int> completedCount{ 0 };
        const auto publish = [&]( int fileIndex, klogg::folder::FileGroup group ) {
            // Context rows must not inflate the native status/header count.
            const auto matches = std::count_if( group.matches.begin(), group.matches.end(),
                []( const auto& record ) { return record.role == klogg::folder::RecordRole::Match; } );
            {
                std::lock_guard<std::mutex> lock( resultsMutex_ );
                if ( currentGeneration() != gen ) return;
                pending_[ static_cast<size_t>( fileIndex ) ] = std::move( group );
                matchCount_.fetch_add( static_cast<quint64>( matches ), std::memory_order_relaxed );
            }
            Q_EMIT fileGroupReady( fileIndex, gen );
            const auto done = completedCount.fetch_add( 1, std::memory_order_relaxed ) + 1;
            const auto percent = static_cast<int>( qint64{ done } * 100 / filePaths.size() );
            Q_EMIT searchProgressed( matchCount(), percent, gen );
        };
        return scanMembers( filePaths, expression, context, settings, stop, publish );
    };
    Status status;
    try {
        status = run();
    } catch ( ... ) {
        // A setup failure (e.g. cloning the matcher scratch) is request-local.
        status = Status::Failed;
    }
    finishSearch( gen, status, settings, filePaths );
}

FolderSearchEngine::CompletedSearch FolderSearchEngine::prepareFolderSearch(
    const QString& folderPath, const RegularExpressionPattern& pattern,
    klogg::folder::ContextOptions context, const ScanSettings& settings,
    const FolderEnumerator& enumerate, const StopPredicate& shouldStop )
{
    CompletedSearch result;
    result.requestSettings = settings;
    // Enumeration and all scanners share one decision. Once any participant
    // abandons work, a later false poll must not turn partial groups into Ready.
    std::atomic<bool> cancelled{ false };
    const StopPredicate stop = [&] {
        if ( cancelled.load( std::memory_order_relaxed ) ) return true;
        if ( !stopped( shouldStop ) ) return false;
        cancelled.store( true, std::memory_order_relaxed );
        return true;
    };
    const auto run = [&] {
        if ( stop() ) return Status::Cancelled;
        const RegularExpression expression( pattern, settings.search.backend );
        if ( !expression.isValid() ) return Status::CompileFailure;
        if ( !enumerate ) return Status::EnumerationFailure;
        try {
            // A blocked filesystem call stays on the caller's private worker,
            // keeping its admission permit owned until that worker really exits.
            result.filePaths = enumerate( folderPath, stop );
        } catch ( ... ) {
            return stop() ? Status::Cancelled : Status::EnumerationFailure;
        }
        if ( stop() ) return Status::Cancelled;
        result.groups.resize( static_cast<size_t>( result.filePaths.size() ) );
        return scanMembers( result.filePaths, expression, context, settings, stop,
                            [&]( int fileIndex, klogg::folder::FileGroup group ) {
                                result.groups[ static_cast<size_t>( fileIndex ) ] = std::move( group );
                            } );
    };
    try {
        result.status = run();
    } catch ( ... ) {
        result.status = Status::Failed;
    }
    if ( result.status != Status::Ready ) result.groups.clear();
    return result;
}

void FolderSearchEngine::runFolderSearch( const Request& request )
{
    const auto requestStopped = [ this, generation = request.generation ]() {
        return shutdown_.load( std::memory_order_relaxed )
               || generation_.load( std::memory_order_relaxed ) != generation
               || interruptRequested_.load( std::memory_order_relaxed );
    };
    if ( requestStopped() ) {
        finishSearch( request.generation, CompletionStatus::Cancelled, request.settings );
        return;
    }

    matchCount_ = 0;
    {
        std::lock_guard<std::mutex> lock( resultsMutex_ );
        pending_.clear();
    }

    const RegularExpression validation( request.pattern, request.settings.search.backend );
    if ( !validation.isValid() || !folderEnumerator_ ) {
        LOG_WARNING << "FolderSearchEngine: folder request has no valid enumerator or pattern";
        finishSearch( request.generation, !validation.isValid() ? CompletionStatus::CompileFailure
                                                              : CompletionStatus::EnumerationFailure, request.settings );
        return;
    }

    auto state = std::make_shared<FolderEnumerationState>();
    state->detachedCount = detachedEnumerationCount_;
    const auto enumerator = folderEnumerator_;
    const auto folderPath = request.folderPath;
    std::thread enumerationThread;
    try {
        enumerationThread = std::thread( [ state, enumerator, folderPath ] {
            try {
                auto filePaths = enumerator( folderPath, [ state ] {
                    return state->canceled.load( std::memory_order_relaxed );
                } );
                std::lock_guard<std::mutex> lock( state->mutex );
                state->filePaths = std::move( filePaths );
            } catch ( ... ) {
                std::lock_guard<std::mutex> lock( state->mutex );
                state->failure = std::current_exception();
            }
            {
                std::lock_guard<std::mutex> lock( state->mutex );
                state->done = true;
                if ( state->detached ) {
                    state->detachedCount->fetch_sub( 1, std::memory_order_relaxed );
                }
            }
            state->changed.notify_all();
        } );
    } catch ( const std::exception& error ) {
        LOG_WARNING << "FolderSearchEngine: failed to start folder enumeration: " << error.what();
        finishSearch( request.generation, CompletionStatus::EnumerationFailure, request.settings );
        return;
    }

    QStringList filePaths;
    std::exception_ptr enumerationFailure;
    bool cancellationRequested = false;
    while ( true ) {
        {
            std::unique_lock<std::mutex> lock( state->mutex );
            state->changed.wait_for( lock, std::chrono::milliseconds( 25 ),
                                     [ &state ] { return state->done; } );
            if ( state->done ) {
                filePaths = std::move( state->filePaths );
                enumerationFailure = state->failure;
                break;
            }
        }

        if ( requestStopped() ) {
            state->canceled = true;
            if ( !cancellationRequested ) {
                cancellationRequested = true;
                std::unique_lock<std::mutex> lock( state->mutex );
                state->changed.wait_for( lock, CooperativeEnumerationStopGrace,
                                         [ &state ] { return state->done; } );
                if ( state->done ) {
                    break;
                }
            }

            // Permit one quarantined filesystem call so a latest request can
            // bypass a stalled mount, but bound ordinary supersession so repeated
            // searches cannot create an unbounded detached-thread pileup. Shutdown
            // may force one additional detach for the active coordinator request.
            int detached = detachedEnumerationCount_->load( std::memory_order_relaxed );
            while ( detached < MaxDetachedEnumerations
                    && !detachedEnumerationCount_->compare_exchange_weak(
                        detached, detached + 1, std::memory_order_relaxed ) ) {
            }
            bool reservedDetach = detached < MaxDetachedEnumerations;
            if ( !reservedDetach && shutdown_.load( std::memory_order_relaxed ) ) {
                detachedEnumerationCount_->fetch_add( 1, std::memory_order_relaxed );
                reservedDetach = true;
            }
            if ( reservedDetach ) {
                {
                    std::lock_guard<std::mutex> lock( state->mutex );
                    if ( state->done ) {
                        detachedEnumerationCount_->fetch_sub( 1,
                                                              std::memory_order_relaxed );
                        break;
                    }
                    state->detached = true;
                }
                enumerationThread.detach();
                finishSearch( request.generation, CompletionStatus::Cancelled, request.settings );
                return;
            }
        }
    }
    enumerationThread.join();

    if ( requestStopped() ) {
        finishSearch( request.generation, CompletionStatus::Cancelled, request.settings );
        return;
    }
    if ( enumerationFailure != nullptr ) {
        try {
            std::rethrow_exception( enumerationFailure );
        } catch ( const std::exception& error ) {
            LOG_WARNING << "FolderSearchEngine: folder enumeration failed: " << error.what();
        } catch ( ... ) {
            LOG_WARNING << "FolderSearchEngine: folder enumeration failed";
        }
        finishSearch( request.generation, CompletionStatus::EnumerationFailure, request.settings );
        return;
    }

    Q_EMIT folderSnapshotReady( filePaths, request.generation );
    runSearchWithSettings( request.generation, filePaths, request.pattern, request.context, request.settings );
}

void FolderSearchEngine::workerLoop()
{
    while ( true ) {
        Request req;
        {
            std::unique_lock<std::mutex> lock( requestMutex_ );
            requestCv_.wait( lock, [ this ]() {
                return shutdown_.load( std::memory_order_relaxed ) || pendingRequest_.valid;
            } );
            if ( shutdown_.load( std::memory_order_relaxed ) ) {
                break;
            }
            req = std::move( pendingRequest_ );
            pendingRequest_.valid = false;
        }
        try {
            if ( req.source == RequestSource::Folder ) {
                runFolderSearch( req );
            } else {
                runSearchWithSettings( req.generation, req.filePaths, req.pattern, req.context, req.settings );
            }
        } catch ( ... ) {
            finishSearch( req.generation, CompletionStatus::Failed, req.settings );
        }
    }
    QMetaObject::invokeMethod( this, "finishRetirement", Qt::QueuedConnection );
}

klogg::folder::FileGroup FolderSearchEngine::scanFile( const QString& path,
                                                       const PatternMatcher& matcher,
                                                       qint64 blockSize,
                                                       std::function<bool()> shouldStop,
                                                       klogg::folder::ContextOptions context,
                                                       std::shared_ptr<klogg::folder::ScanArena> arena )
{
    return scanFileWithSettings( path, matcher, ScanSettings::capture(), blockSize,
                                 std::move( shouldStop ), context, std::move( arena ) );
}

klogg::folder::FileGroup FolderSearchEngine::scanFileWithSettings( const QString& path,
                                                       const PatternMatcher& matcher,
                                                       const ScanSettings& settings,
                                                       qint64 blockSize,
                                                       std::function<bool()> shouldStop,
                                                       klogg::folder::ContextOptions context,
                                                       std::shared_ptr<klogg::folder::ScanArena> arena )
{
    klogg::folder::FileGroup group;
    group.filePath = path;
    try {
        if ( !arena ) {
            arena = std::make_shared<klogg::folder::ScanArena>();
        }
        const auto member = arena->nextMember();
        std::vector<klogg::folder::ScanSpan> spans;
        std::vector<klogg::folder::ScanSpan> rowSpans;
        uint64_t flushedLines = 0;
        qint64 retainedSize = 0;

        klogg::search::SingleFileScanOptions scanOptions;
        scanOptions.search = settings.search;
        scanOptions.defaultEncodingMib = settings.defaultEncodingMib;
        scanOptions.blockSize = blockSize > 0 ? blockSize : DefaultBlockSize;
        scanOptions.binaryDetectionWindow = BinaryDetectionWindow;
        scanOptions.context = { context.before, context.after };

        klogg::search::SingleFileScanHooks scanHooks;
        scanHooks.shouldStop = std::move( shouldStop );
        scanHooks.onCodecDetected = [ &group ]( QTextCodec* detectedCodec ) {
            group.sourceCodec = detectedCodec;
        };
        scanHooks.onRawBytes = [ &arena, &spans, &retainedSize ]( const QByteArray& bytes ) {
            arena->append( spans, retainedSize, bytes );
            retainedSize += bytes.size();
        };
        scanHooks.onLineEndsBatch
            = [ &arena, &rowSpans, &flushedLines ]( const qint64* ends, size_t count ) {
                  arena->appendLineEnds( rowSpans, flushedLines, ends, count );
                  flushedLines += static_cast<uint64_t>( count );
              };
        scanHooks.onMatch = [ &group ]( const klogg::search::SingleFileMatchRecord& match ) {
            klogg::folder::MatchRecord record;
            record.localLine = match.localLine;
            record.lineStartByte = match.lineStartByte;
            record.lineEndByte = match.lineEndByte;
            record.lineLength = match.lineLength;
            record.matchLen = 0_length;
            record.role = match.role == klogg::search::SingleFileRecordRole::Context
                              ? klogg::folder::RecordRole::Context
                              : klogg::folder::RecordRole::Match;
            group.matches.push_back( record );
        };

        const auto summary
            = klogg::search::scanSingleFile( path, matcher, scanOptions, scanHooks );
        if ( summary.unreadable || summary.skippedBinary || summary.stoppedBeforeScan ) {
            return group;
        }
        if ( summary.readError ) {
            throw IndexedContentError( "Cannot finish retaining scanned folder source" );
        }
        group.content = arena->seal( std::move( spans ), retainedSize, member,
                                     group.sourceCodec ? group.sourceCodec->name()
                                                       : QByteArrayLiteral( "UTF-8" ),
                                     summary.totalLines, std::move( rowSpans ) );
        return group;
    }
    catch ( const IndexedContentError& error ) {
        // Only known retention errors describe unavailable source bytes. An
        // unexpected scanner/matcher failure belongs to the whole request.
        LOG_WARNING << "Folder scanned source unavailable for" << path << error.what();
        group.content.reset();
        group.retentionError = QString::fromUtf8( error.what() );
        return group;
    }
}
