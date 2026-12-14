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

#include <catch2/catch.hpp>

#include <QElapsedTimer>
#include <QFile>
#include <QDir>
#include <QSignalSpy>
#include <QTemporaryFile>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <qglobal.h>

#include "configuration.h"
#include "log.h"
#include "test_utils.h"

#include "logdata.h"
#include "logfiltereddata.h"
#include "livestreamfilesink.h"

static const qint64 SL_NB_LINES = 500LL;

namespace {

QString makeTempFileTemplate( const QString& fileNameTemplate )
{
    return QDir( QDir::tempPath() ).filePath( fileNameTemplate );
}

bool generateDataFiles( QTemporaryFile& file )
{
    char newLine[ 90 ];

    if ( file.open() ) {
        for ( int i = 0; i < SL_NB_LINES; i++ ) {
            snprintf( newLine, 89,
                      "LOGDATA \t is a part of glogg, we are going to test it thoroughly, this is "
                      "line %06d\n",
                      i );
            file.write( newLine, static_cast<qint64>( qstrlen( newLine ) ) );
        }
        file.flush();
    }

    return true;
}

void runSearch( LogFilteredData* filtered_data, const QString& regexp,
                SafeQSignalSpy& searchProgressSpy )
{

    filtered_data->runSearch( RegularExpressionPattern( regexp ) );

    int progress = 0;
    int consumedSignals = 0;
    do {
        while ( searchProgressSpy.count() <= consumedSignals ) {
            REQUIRE( searchProgressSpy.wait() );
        }
        QList<QVariant> progressArgs = searchProgressSpy.at( consumedSignals );
        ++consumedSignals;
        progress = progressArgs.at( 1 ).toInt();
    } while ( progress < 100 );

    // Drain any pending throttled signals to avoid a use-after-free when the
    // LogFilteredData teardown races with a still-pending throttler timer.
    // Do NOT clear() the spy first -- callers (e.g. the TASK-001 generation
    // SCENARIOs) need to introspect the signals captured during the consume
    // loop, and on Windows the throttler may not emit any extra signal after
    // the unthrottled progress==100 emit, leaving spy.count() == 0 if cleared.
    // Gate on the semantic condition (no armed publication timers) instead of
    // waiting out a fixed idle window: a completed search usually leaves
    // nothing pending, so the drain then returns immediately.
    QElapsedTimer drainTimer;
    drainTimer.start();
    const int maxDrainMs = 5000;
    while ( filtered_data->hasPendingPublicationsForTest()
            && drainTimer.elapsed() < maxDrainMs ) {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 20 );
    }
    REQUIRE( !filtered_data->hasPendingPublicationsForTest() );
}

} // namespace

using LineTypeFlags = LogFilteredData::LineTypeFlags;
using VisibilityFlags = LogFilteredData::VisibilityFlags;
using LineType = LogFilteredData::LineType;

static LogFilteredData::LineTypeFlags toFlags( LogFilteredData::LineType type )
{
    return static_cast<LineTypeFlags>( static_cast<LineType::Int>( type ) );
}

struct LogDataLoader {
    struct FileWatchConfigGuard {
        FileWatchConfigGuard()
        {
            auto& config = Configuration::getSynced();
            previousPollingEnabled_ = config.pollingEnabled();
            previousNativeWatchEnabled_ = config.nativeFileWatchEnabled();
            config.setPollingEnabled( false );
            config.setNativeFileWatchEnabled( false );
        }

        ~FileWatchConfigGuard()
        {
            auto& config = Configuration::getSynced();
            config.setPollingEnabled( previousPollingEnabled_ );
            config.setNativeFileWatchEnabled( previousNativeWatchEnabled_ );
        }

        bool previousPollingEnabled_{ false };
        bool previousNativeWatchEnabled_{ false };
    };

    LogDataLoader()
    {
        static int counter = 0;
        counter++;
        LOG_INFO << "Test run " << counter;

        // Keep cleanup explicit; QTemporaryFile auto-remove/close can race with
        // background file watching during test teardown on Windows.
        file.setAutoRemove( false );

        auto& config = Configuration::getSynced();
        configureProductLikeRegexpEngine( config );

        REQUIRE( generateDataFiles( file ) );
        SafeQSignalSpy loadEndSpy( &log_data, SIGNAL( loadingFinished( LoadingStatus ) ) );

        log_data.attachFile( file.fileName() );
        REQUIRE( loadEndSpy.safeWait( 10000 ) );
#if !defined( Q_OS_WIN )
        if ( file.isOpen() ) {
            file.close();
        }
#endif
    }

    ~LogDataLoader()
    {
#ifdef Q_OS_WIN
        // Windows UI tests still hit sporadic QObject teardown crashes in LogData
        // destruction after many short-lived scenarios. Leak in tests to avoid
        // the flaky destructor path (process exits after test run).
        (void)logDataHolder.release();
#endif
    }

    FileWatchConfigGuard fileWatchConfigGuard;
    QTemporaryFile file{ makeTempFileTemplate( QLatin1String( "filtered_test_XXXXXX" ) ) };
    std::unique_ptr<LogData> logDataHolder{ std::make_unique<LogData>() };
    LogData& log_data{ *logDataHolder };
};

class TestFilteredDataHandle {
  public:
    explicit TestFilteredDataHandle( std::unique_ptr<LogFilteredData>&& data )
        : data_( std::move( data ) )
    {
    }

    ~TestFilteredDataHandle() = default;

    TestFilteredDataHandle( const TestFilteredDataHandle& ) = delete;
    TestFilteredDataHandle& operator=( const TestFilteredDataHandle& ) = delete;
    TestFilteredDataHandle( TestFilteredDataHandle&& ) noexcept = default;
    TestFilteredDataHandle& operator=( TestFilteredDataHandle&& ) noexcept = default;

    LogFilteredData* get() const { return data_.get(); }
    LogFilteredData* operator->() const { return data_.get(); }
    LogFilteredData& operator*() const { return *data_; }

  private:
    std::unique_ptr<LogFilteredData> data_;
};

TestFilteredDataHandle makeTestFilteredData( LogData& logData )
{
    return TestFilteredDataHandle{ logData.getNewFilteredData() };
}

void requireOverviewRangeCounts( const LogFilteredData& filteredData, LineNumber first,
                                 LineNumber end, LinesCount expectedMatches,
                                 LinesCount expectedMarks )
{
    const auto counts = filteredData.countLineTypesInRange( first, end );
    REQUIRE( counts.matches == expectedMatches );
    REQUIRE( counts.marks == expectedMarks );
}

struct SearchConfigurationGuard {
    explicit SearchConfigurationGuard( Configuration& config )
        : config_( config )
        , previousThreadPoolSize_( config.searchThreadPoolSize() )
        , previousParallelSearch_( config.useParallelSearch() )
        , previousResultsCache_( config.useSearchResultsCache() )
    {
    }

    ~SearchConfigurationGuard()
    {
        config_.setSearchThreadPoolSize( previousThreadPoolSize_ );
        config_.setUseParallelSearch( previousParallelSearch_ );
        config_.setUseSearchResultsCache( previousResultsCache_ );
    }

    SearchConfigurationGuard( const SearchConfigurationGuard& ) = delete;
    SearchConfigurationGuard& operator=( const SearchConfigurationGuard& ) = delete;

  private:
    Configuration& config_;
    int previousThreadPoolSize_;
    bool previousParallelSearch_;
    bool previousResultsCache_;
};

TEST_CASE( "Native file presentation proof accepts sealed append and rejects a changed mutable tail",
           "[filtered-snapshot][match-layout-work]" )
{
    LogDataLoader loader;
    const auto sealed = loader.log_data.searchableSnapshot();
    REQUIRE( sealed );
    auto filtered = loader.log_data.getNewFilteredData();
    const auto sealedMarks = LogFilteredData::prepareMarksUpdate( filtered->captureMarksUpdate( { 0_lnum } ) );
    REQUIRE( sealedMarks );
    const auto append = [ &loader ]( const QByteArray& bytes ) {
        SafeQSignalSpy loaded{ &loader.log_data, &SearchableLogData::loadingFinished };
        {
            QFile file{ loader.file.fileName() };
            REQUIRE( file.open( QIODevice::WriteOnly | QIODevice::Append ) );
            REQUIRE( file.write( bytes ) == bytes.size() );
        }
        REQUIRE( QMetaObject::invokeMethod( &loader.log_data, "fileChangedOnDisk",
                                            Qt::DirectConnection,
                                            Q_ARG( QString, loader.file.fileName() ) ) );
        REQUIRE( loaded.safeWait( 10000 ) );
    };
    append( QByteArrayLiteral( "ERROR mutable tail" ) );
    const auto tail = loader.log_data.searchableSnapshot();
    REQUIRE( tail );
    REQUIRE( tail->isAppendOf( *sealed ) );
    CHECK( tail->preservesPresentationOf( *sealed ) );
    CHECK( filtered->lockMarksUpdate( sealedMarks ) );
    const auto tailMarks = LogFilteredData::prepareMarksUpdate(
        filtered->captureMarksUpdate( { LineNumber{ tail->lineCount().get() - 1 } } ) );
    REQUIRE( tailMarks );
    append( QByteArrayLiteral( " extended" ) );
    const auto changed = loader.log_data.searchableSnapshot();
    REQUIRE( changed );
    REQUIRE( changed->isAppendOf( *tail ) );
    REQUIRE( changed->lineCount() == tail->lineCount() );
    CHECK_FALSE( changed->preservesPresentationOf( *tail ) );
    CHECK_FALSE( filtered->lockMarksUpdate( tailMarks ) );
    CHECK( filtered->lockMarksUpdate( sealedMarks ) );
    CHECK( changed->preservesPresentationOf( *sealed ) );
    CHECK( tail->lineString( LineNumber{ tail->lineCount().get() - 1 } )
           == QStringLiteral( "ERROR mutable tail" ) );
}

TEST_CASE( "Prepared file marks compose with actual search results and reject replaced membership",
           "[review-mark-preparation][context]" )
{
    LogDataLoader loader;
    auto filtered = loader.log_data.getNewFilteredData();
    SafeQSignalSpy searched( filtered.get(), &LogFilteredData::searchProgressed );
    runSearch( filtered.get(), QStringLiteral( "000010|000020" ), searched );
    REQUIRE( filtered->getNbMatches() == 2_lcount );
    filtered->setVisibility( VisibilityFlags::Marks | VisibilityFlags::Matches );
    filtered->setContextLines( 1, 1 );
    const auto prepared = LogFilteredData::prepareMarksUpdate( filtered->captureMarksUpdate( { 15_lnum } ) );
    REQUIRE( prepared );
    SECTION( "native union and context install without changing the accepted matches" ) {
        auto publication = filtered->lockMarksUpdate( prepared );
        REQUIRE( publication );
        REQUIRE( publication->install() );
        publication.reset();
        CHECK( filtered->getNbMarks() == 1_lcount );
        CHECK( filtered->getNbMatches() == 2_lcount );
        CHECK( filtered->getNbLine() == 9_lcount );
        CHECK( filtered->getMatchingLineNumber( 0_lnum ) == 9_lnum );
        CHECK( filtered->getMatchingLineNumber( 3_lnum ) == 14_lnum );
        CHECK( filtered->getMatchingLineNumber( 8_lnum ) == 21_lnum );
        const auto snapshot = filtered->createReadSnapshot( klogg::SnapshotScope::PresentedRows );
        REQUIRE( snapshot );
        CHECK( snapshot->lineCount() == 9_lcount );
    }
    SECTION( "another search publishes before mark commit" ) {
        searched.clear();
        runSearch( filtered.get(), QStringLiteral( "000030" ), searched );
        CHECK_FALSE( filtered->lockMarksUpdate( prepared ) );
        CHECK( filtered->getNbMarks() == 0_lcount );
        CHECK( filtered->getNbMatches() == 1_lcount );
    }
}

TEST_CASE( "Overview range counts classify only visible matches and marks",
           "[logdata][overview][range-counts]" )
{
    LogDataLoader logDataLoader;
    auto& config = Configuration::get();
    SearchConfigurationGuard configGuard( config );
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );

    auto filteredData = makeTestFilteredData( logDataLoader.log_data );
    SafeQSignalSpy searchProgressSpy{ filteredData.get(),
                                      &LogFilteredData::searchProgressed };
    runSearch( filteredData.get(),
               "this is line (000000|000009|000019|000499)$",
               searchProgressSpy );
    REQUIRE( filteredData->getNbMatches() == 4_lcount );

    // Line 5 is mark-only. Lines 0, 9, and 499 overlap matches. The remaining
    // source lines are plain, including both sides of every tested boundary.
    filteredData->addMark( 0_lnum );
    filteredData->addMark( 5_lnum );
    filteredData->addMark( 9_lnum );
    filteredData->addMark( 499_lnum );

    filteredData->setVisibility( VisibilityFlags::Matches | VisibilityFlags::Marks );
    requireOverviewRangeCounts( *filteredData, 19_lnum, 20_lnum, 1_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 5_lnum, 6_lnum, 0_lcount,
                                1_lcount );
    requireOverviewRangeCounts( *filteredData, 9_lnum, 10_lnum, 1_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 1_lnum, 5_lnum, 0_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 1_lnum, 1_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 499_lnum, 500_lnum,
                                1_lcount, 0_lcount );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                4_lcount, 1_lcount );
    requireOverviewRangeCounts( *filteredData, 499_lnum, maxValue<LineNumber>(),
                                1_lcount, 0_lcount );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 0_lnum, 0_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 9_lnum, 9_lnum, 0_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 500_lnum, 500_lnum,
                                0_lcount, 0_lcount );
    requireOverviewRangeCounts( *filteredData, maxValue<LineNumber>(), 0_lnum,
                                0_lcount, 0_lcount );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 10_lnum, 2_lcount,
                                1_lcount );

    filteredData->setVisibility( VisibilityFlags::Matches );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                4_lcount, 0_lcount );

    filteredData->setVisibility( VisibilityFlags::Marks );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                0_lcount, 4_lcount );

    filteredData->setVisibility( VisibilityFlags::None );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                0_lcount, 0_lcount );

    filteredData->setAllLinesVisible( true );
    filteredData->setVisibility( VisibilityFlags::Matches | VisibilityFlags::Marks );
    requireOverviewRangeCounts( *filteredData, 1_lnum, 5_lnum, 0_lcount,
                                0_lcount );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                4_lcount, 1_lcount );

    filteredData->setVisibility( VisibilityFlags::Matches );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                4_lcount, 0_lcount );

    filteredData->setVisibility( VisibilityFlags::Marks );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                0_lcount, 4_lcount );

    filteredData->setVisibility( VisibilityFlags::None );
    requireOverviewRangeCounts( *filteredData, 0_lnum, 500_lnum,
                                0_lcount, 0_lcount );
}

TEST_CASE( "Filtered model mark snapshots track actual mutations and semantic ABA",
           "[logdata][marks-state]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    const auto initial = filtered->marksSnapshot();
    REQUIRE( initial.revision == 0 );
    REQUIRE( initial.marks.isEmpty() );
    filtered->addMark( 25_lnum );
    filtered->addMark( 10_lnum );
    const auto marked = filtered->marksSnapshot();
    REQUIRE( marked.marks == QList<LineNumber>{ 10_lnum, 25_lnum } );
    REQUIRE( marked.revision == initial.revision + 2 );
    filtered->addMark( 25_lnum );
    filtered->deleteMark( 24_lnum );
    filtered->addMark( LineNumber( SL_NB_LINES + 1 ) );
    filtered->toggleMark( LineNumber( SL_NB_LINES + 1 ) );
    REQUIRE( filtered->marksSnapshot().revision == marked.revision );

    // No intervening read: reverting to the same marks must still invalidate
    // a dependency captured before the human/API edits.
    filtered->toggleMark( 10_lnum );
    filtered->toggleMark( 10_lnum );
    REQUIRE( filtered->marksSnapshot().marks == marked.marks );
    REQUIRE( filtered->marksSnapshot().revision == marked.revision + 2 );
    filtered->deleteMark( 25_lnum );
    REQUIRE( filtered->marksSnapshot().marks == QList<LineNumber>{ 10_lnum } );
    REQUIRE( filtered->marksSnapshot().revision == marked.revision + 3 );
    filtered->clearMarks();
    REQUIRE( filtered->marksSnapshot().marks.isEmpty() );
    REQUIRE( filtered->marksSnapshot().revision == marked.revision + 4 );
    filtered->clearMarks();
    REQUIRE( filtered->marksSnapshot().revision == marked.revision + 4 );
}

TEST_CASE( "Filtered mark snapshots are detached per model and ignore search presentation",
           "[logdata][marks-state]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    auto otherPane = makeTestFilteredData( loader.log_data );
    filtered->addMark( 10_lnum );
    filtered->addMark( 25_lnum );
    const auto before = filtered->marksSnapshot();
    REQUIRE( otherPane->marksSnapshot().marks.isEmpty() );
    REQUIRE( otherPane->marksSnapshot().revision == 0 );
    SafeQSignalSpy progress( filtered.get(), &LogFilteredData::searchProgressed );
    runSearch( filtered.get(), QStringLiteral( "this is line 000099" ), progress );
    filtered->setVisibility( VisibilityFlags::Matches );
    REQUIRE( filtered->getNbLine() == 1_lcount );
    REQUIRE( filtered->marksSnapshot().marks == before.marks );
    REQUIRE( filtered->marksSnapshot().revision == before.revision );
    filtered->setContextLines( 2, 3 );
    filtered->setAllLinesVisible( true );
    filtered->clearSearch();
    filtered->setAllLinesVisible( false );
    filtered->setVisibility( VisibilityFlags::Marks );
    REQUIRE( filtered->marksSnapshot().revision == before.revision );

    const auto generation = filtered->currentSearchGeneration();
    const auto visibleCount = filtered->getNbLine();
    const auto sourceCount = loader.log_data.getNbLine();
    QSignalSpy results( filtered.get(), &LogFilteredData::searchResultsChanged );
    progress.clear();
    auto detached = static_cast<const LogFilteredData&>( *filtered ).marksSnapshot();
    detached.marks.clear();
    REQUIRE( filtered->marksSnapshot().marks == before.marks );
    REQUIRE( filtered->marksSnapshot().revision == before.revision );
    REQUIRE( filtered->currentSearchGeneration() == generation );
    REQUIRE( filtered->getNbLine() == visibleCount );
    REQUIRE( loader.log_data.getNbLine() == sourceCount );
    REQUIRE( results.isEmpty() );
    REQUIRE( progress.count() == 0 );

    LogFilteredData::MarksSnapshot retained;
    {
        auto shortLived = makeTestFilteredData( loader.log_data );
        shortLived->addMark( 7_lnum );
        retained = shortLived->marksSnapshot();
    }
    REQUIRE( retained.marks == QList<LineNumber>{ 7_lnum } );
    REQUIRE( retained.revision == 1 );
}

TEST_CASE( "Live filtered models retain their own mark revisions across source append",
           "[logdata][marks-state]" )
{
    QTemporaryDir dir;
    REQUIRE( dir.isValid() );
    auto source = std::make_shared<LogData>();
    klogg::LiveStreamFileSink sink( QStringLiteral( "marks-state" ), source, dir.path() );
    sink.appendUtf8( QByteArray( "first\nsecond\nthird\n" ) );
    REQUIRE( source->getNbLine() == 3_lcount );
    auto filtered = source->getNewFilteredData();
    filtered->addMark( 1_lnum );
    const auto before = filtered->marksSnapshot();
    REQUIRE( before.marks == QList<LineNumber>{ 1_lnum } );
    REQUIRE( before.revision == 1 );
    sink.appendUtf8( QByteArray( "fourth\nfifth\n" ) );
    REQUIRE( source->getNbLine() == 5_lcount );
    REQUIRE( filtered->marksSnapshot().marks == before.marks );
    REQUIRE( filtered->marksSnapshot().revision == before.revision );
    auto anotherPane = source->getNewFilteredData();
    REQUIRE( anotherPane->marksSnapshot().marks.isEmpty() );
    REQUIRE( anotherPane->marksSnapshot().revision == 0 );
    filtered->toggleMark( 4_lnum );
    filtered->toggleMark( 4_lnum );
    REQUIRE( filtered->marksSnapshot().marks == before.marks );
    REQUIRE( filtered->marksSnapshot().revision == before.revision + 2 );
}

SCENARIO( "marks in filtered log data", "[logdata]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        WHEN( "Adding mark outside file" )
        {
            filtered_data->addMark( LineNumber( SL_NB_LINES + 25 ) );

            THEN( "No marked lines stored" )
            {
                for ( LineNumber i = 0_lnum; i < LineNumber( SL_NB_LINES ); ++i )
                    REQUIRE_FALSE(
                        filtered_data->lineTypeByLine( i ).testFlag( LineTypeFlags::Mark ) );
            }
        }

        WHEN( "Adding marks in log file" )
        {
            filtered_data->addMark( 10_lnum );
            filtered_data->addMark( 25_lnum );

            AND_WHEN( "Check for marked line" )
            {
                THEN( "Return true" )
                {
                    REQUIRE(
                        filtered_data->lineTypeByLine( 10_lnum ).testFlag( LineTypeFlags::Mark ) );
                    REQUIRE(
                        filtered_data->lineTypeByLine( 25_lnum ).testFlag( LineTypeFlags::Mark ) );
                }
            }

            AND_WHEN( "Get marks count" )
            {
                THEN( "Return all marks count" )
                {
                    REQUIRE( filtered_data->getNbMarks() == 2_lcount );
                }

                AND_WHEN( "Get marks" )
                {
                    auto marks = filtered_data->getMarks();
                    THEN( "Provide all marks" )
                    {
                        REQUIRE( marks.size() == 2 );
                    }
                }
            }

            AND_WHEN( "Get mark before has mark" )
            {
                const auto markBefore = filtered_data->getMarkBefore( 25_lnum );
                THEN( "Return previous mark" )
                {
                    REQUIRE( markBefore.has_value() );
                    REQUIRE( *markBefore == 10_lnum );
                }
            }

            AND_WHEN( "Get mark before has no data" )
            {
                const auto markBefore = filtered_data->getMarkBefore( 10_lnum );
                THEN( "Return no mark" )
                {
                    REQUIRE_FALSE( markBefore.has_value() );
                }
            }

            AND_WHEN( "Get mark before from an unmarked line below both marks" )
            {
                // The cursor is routinely unmarked while mark-hopping; the
                // nearest mark strictly above must be returned (rank() is
                // inclusive, so the implementation must not treat the line as
                // marked).
                const auto markBefore = filtered_data->getMarkBefore( 30_lnum );
                THEN( "Return the nearest mark above" )
                {
                    REQUIRE( markBefore.has_value() );
                    REQUIRE( *markBefore == 25_lnum );
                }
            }

            AND_WHEN( "Get mark before from an unmarked line between the marks" )
            {
                const auto markBefore = filtered_data->getMarkBefore( 20_lnum );
                THEN( "Return the nearest mark above" )
                {
                    REQUIRE( markBefore.has_value() );
                    REQUIRE( *markBefore == 10_lnum );
                }
            }

            AND_WHEN( "Get mark before from an unmarked line above both marks" )
            {
                const auto markBefore = filtered_data->getMarkBefore( 9_lnum );
                THEN( "Return no mark" )
                {
                    REQUIRE_FALSE( markBefore.has_value() );
                }
            }

            AND_WHEN( "Get mark after from an unmarked line between the marks" )
            {
                const auto markAfter = filtered_data->getMarkAfter( 11_lnum );
                THEN( "Return the mark below" )
                {
                    REQUIRE( markAfter.has_value() );
                    REQUIRE( *markAfter == 25_lnum );
                }
            }

            AND_WHEN( "Get mark after has mark" )
            {
                const auto markAfter = filtered_data->getMarkAfter( 10_lnum );
                THEN( "Return next mark" )
                {
                    REQUIRE( markAfter.has_value() );
                    REQUIRE( *markAfter == 25_lnum );
                }
            }

            AND_WHEN( "Get mark after has no data" )
            {
                const auto markAfter = filtered_data->getMarkAfter( 25_lnum );
                THEN( "Return no mark" )
                {
                    REQUIRE_FALSE( markAfter.has_value() );
                }
            }

            AND_WHEN( "Delete mark" )
            {
                filtered_data->deleteMark( 10_lnum );
                THEN( "Mark is removed" )
                {
                    REQUIRE_FALSE(
                        filtered_data->lineTypeByLine( 10_lnum ).testFlag( LineTypeFlags::Mark ) );
                    REQUIRE( filtered_data->getNbMarks() == 1_lcount );
                }
            }

            AND_WHEN( "Clear marks" )
            {
                filtered_data->clearMarks();
                THEN( "All marks are removed" )
                {
                    REQUIRE( filtered_data->getNbMarks() == 0_lcount );
                }
            }
        }
    }
}

SCENARIO( "search for regex", "[logdata]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        WHEN( "Searched for regex" )
        {
            const auto threadPoolSize = GENERATE( 0, 1, 2 );

            auto& config = Configuration::getSynced();

            config.setSearchThreadPoolSize( threadPoolSize );
            config.setUseParallelSearch( threadPoolSize > 0 );

            auto filtered_lines = filtered_data->getNbLine();
            REQUIRE( filtered_lines.get() == 0 );

            SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                              &LogFilteredData::searchProgressed };

            runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );

            THEN( "Matched lines are in data" )
            {
                const auto matches_count = filtered_data->getNbMatches();
                REQUIRE( matches_count == 50_lcount );

                const auto lines = filtered_data->getExpandedLines( 0_lnum, matches_count );
                for ( const auto& l : lines ) {
                    REQUIRE( l.endsWith( '9' ) );
                }
            }
        }
    }
}

SCENARIO( "repeated filtered data lifecycle is stable after search", "[logdata][stability]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "repeated create-search-destroy cycles" )
    {
        auto& config = Configuration::getSynced();

        for ( int threadPoolSize : { 0, 1, 2 } ) {
            config.setSearchThreadPoolSize( threadPoolSize );
            config.setUseParallelSearch( threadPoolSize > 0 );

            for ( int i = 0; i < 20; ++i ) {
                auto filtered_data = makeTestFilteredData( logDataLoader.log_data );
                SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                                  &LogFilteredData::searchProgressed };

                runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
                REQUIRE( filtered_data->getNbMatches() == 50_lcount );
            }
        }
    }
}

SCENARIO( "marks and matches in filtered log data", "[logdata]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        WHEN( "Searched for regex" )
        {
            auto& config = Configuration::getSynced();
            config.setSearchThreadPoolSize( 2 );
            config.setUseParallelSearch( true );

            auto filtered_lines = filtered_data->getNbLine();
            REQUIRE( filtered_lines.get() == 0 );

            SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                              &LogFilteredData::searchProgressed };

            runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );

            AND_WHEN( "Add marks at matched line" )
            {
                const auto& firstMatchedLine = filtered_data->getLineString( 0_lnum );
                REQUIRE( firstMatchedLine.right( 2 ).toStdString() == "09" );

                filtered_data->addMark( 9_lnum );

                THEN( "Has same number of lines" )
                {
                    REQUIRE( filtered_data->getNbLine() == 50_lcount );
                }
            }

            AND_WHEN( "Add marks at not matched line" )
            {
                filtered_data->addMark( 5_lnum );

                THEN( "Has one more line" )
                {
                    REQUIRE( filtered_data->getNbLine() == 51_lcount );
                }
            }

            AND_WHEN( "Has mixed marks and matches" )
            {
                filtered_data->addMark( 9_lnum );
                filtered_data->addMark( 5_lnum );

                AND_WHEN( "Only marks are visible" )
                {
                    filtered_data->setVisibility( VisibilityFlags::Marks );

                    THEN( "Has only marked lines count" )
                    {
                        REQUIRE( filtered_data->getNbLine() == 2_lcount );
                    }

                    AND_WHEN( "Ask for line type by line" )
                    {
                        THEN( "Return mark" )
                        {
                            auto type = filtered_data->lineTypeByLine( 5_lnum );
                            REQUIRE( toFlags( type ) == LineTypeFlags::Mark );
                        }
                        THEN( "Return match" )
                        {
                            auto type = filtered_data->lineTypeByLine( 19_lnum );
                            REQUIRE( toFlags( type ) == LineTypeFlags::Match );
                        }

                        THEN( "Return mark & match" )
                        {
                            auto type = filtered_data->lineTypeByLine( 9_lnum );
                            REQUIRE( toFlags( type )
                                     == toFlags( LineTypeFlags::Mark | LineTypeFlags::Match ) );
                        }
                    }

                    WHEN( "Ask for line type by index" )
                    {
                        THEN( "Return mark" )
                        {
                            auto type = filtered_data->lineTypeByIndex( 0_lnum );
                            REQUIRE( toFlags( type ) == LineTypeFlags::Mark );
                        }
                        THEN( "Return mark & match" )
                        {
                            auto type = filtered_data->lineTypeByIndex( 1_lnum );
                            REQUIRE( toFlags( type )
                                     == toFlags( LineTypeFlags::Mark | LineTypeFlags::Match ) );
                        }
                    }
                }

                AND_WHEN( "Only matches are visible" )
                {
                    filtered_data->setVisibility( VisibilityFlags::Matches );

                    THEN( "Has only matches lines count" )
                    {
                        REQUIRE( filtered_data->getNbLine() == 50_lcount );
                    }

                    AND_WHEN( "Ask for line type by line" )
                    {
                        THEN( "Return mark" )
                        {
                            auto type = filtered_data->lineTypeByLine( 5_lnum );
                            REQUIRE( toFlags( type ) == LineTypeFlags::Mark );
                        }
                        THEN( "Return match" )
                        {
                            auto type = filtered_data->lineTypeByLine( 19_lnum );
                            REQUIRE( toFlags( type ) == LineTypeFlags::Match );
                        }
                        THEN( "Return mark & match" )
                        {
                            auto type = filtered_data->lineTypeByLine( 9_lnum );
                            REQUIRE( toFlags( type )
                                     == toFlags( LineTypeFlags::Mark | LineTypeFlags::Match ) );
                        }
                    }

                    AND_WHEN( "Ask for line type by index" )
                    {
                        THEN( "Return match" )
                        {
                            auto type = filtered_data->lineTypeByIndex( 1_lnum );
                            REQUIRE( toFlags( type ) == LineTypeFlags::Match );
                        }
                        THEN( "Return mark & match" )
                        {
                            auto type = filtered_data->lineTypeByIndex( 0_lnum );
                            REQUIRE( toFlags( type )
                                     == toFlags( LineTypeFlags::Mark | LineTypeFlags::Match ) );
                        }
                    }
                }

                filtered_data->setVisibility( VisibilityFlags::Matches | VisibilityFlags::Marks );

                AND_WHEN( "Ask for line type by line" )
                {
                    THEN( "Return Mark" )
                    {
                        auto type = filtered_data->lineTypeByLine( 5_lnum );
                        REQUIRE( toFlags( type ) == LineTypeFlags::Mark );
                    }
                    THEN( "Return match" )
                    {
                        auto type = filtered_data->lineTypeByLine( 19_lnum );
                        REQUIRE( toFlags( type ) == LineTypeFlags::Match );
                    }
                    THEN( "Return mark & match" )
                    {
                        auto type = filtered_data->lineTypeByLine( 9_lnum );
                        REQUIRE( toFlags( type )
                                 == toFlags( LineTypeFlags::Mark | LineTypeFlags::Match ) );
                    }
                }

                AND_WHEN( "Ask for line type by index" )
                {
                    THEN( "Return mark" )
                    {
                        auto type = filtered_data->lineTypeByIndex( 0_lnum );
                        REQUIRE( toFlags( type ) == LineTypeFlags::Mark );
                    }
                    THEN( "Return match" )
                    {
                        auto type = filtered_data->lineTypeByIndex( 2_lnum );
                        REQUIRE( toFlags( type ) == LineTypeFlags::Match );
                    }
                    THEN( "Return mark & match" )
                    {
                        auto type = filtered_data->lineTypeByIndex( 1_lnum );
                        REQUIRE( toFlags( type )
                                 == toFlags( LineTypeFlags::Mark | LineTypeFlags::Match ) );
                    }
                }
            }

            AND_WHEN( "Ask for matching line number" )
            {
                filtered_data->addMark( 1_lnum );

                AND_WHEN( "For marked line" )
                {
                    auto original_line = filtered_data->getMatchingLineNumber( 0_lnum );
                    THEN( "Original line is on mark" )
                    {
                        REQUIRE( original_line == 1_lnum );
                    }
                }

                AND_WHEN( "For matched line" )
                {
                    auto original_line = filtered_data->getMatchingLineNumber( 1_lnum );

                    const auto& firstMatchedLine = filtered_data->getLineString( 1_lnum );
                    REQUIRE( firstMatchedLine.right( 2 ).toStdString() == "09" );

                    THEN( "Original line is on match" )
                    {
                        REQUIRE( original_line == 9_lnum );
                    }
                }

                AND_WHEN( "For last line" )
                {
                    auto max_filtered_line = LineNumber( filtered_data->getNbLine().get() - 1 );
                    auto original_line = filtered_data->getMatchingLineNumber( max_filtered_line );
                    THEN( "Original line is last" )
                    {
                        REQUIRE( original_line == 499_lnum );
                    }
                }

                AND_WHEN( "For invalid line" )
                {
                    auto max_filtered_line = LineNumber( filtered_data->getNbLine().get() - 1 );
                    auto original_line
                        = filtered_data->getMatchingLineNumber( max_filtered_line + 1_lcount );
                    THEN( "Max line number is returned" )
                    {
                        REQUIRE( original_line == maxValue<LineNumber>() );
                    }
                }
            }

            AND_WHEN( "Ask for filtered line index" )
            {
                filtered_data->addMark( 1_lnum );

                AND_WHEN( "For marked line" )
                {
                    auto filtered_line = filtered_data->getLineIndexNumber( 1_lnum );
                    THEN( "Marked line returned" )
                    {
                        REQUIRE( filtered_line == 0_lnum );
                    }
                }

                AND_WHEN( "For matched line" )
                {
                    auto filtered_line = filtered_data->getLineIndexNumber( 9_lnum );
                    THEN( "Matched line returned" )
                    {
                        REQUIRE( filtered_line == 1_lnum );
                    }
                }

                AND_WHEN( "For last line" )
                {
                    auto max_filtered_line = LineNumber( filtered_data->getNbLine().get() - 1 );
                    auto filtered_line = filtered_data->getLineIndexNumber( 499_lnum );
                    THEN( "Last matched line returned" )
                    {
                        REQUIRE( filtered_line == max_filtered_line );
                    }
                }

                AND_WHEN( "For invalid line" )
                {
                    auto filtered_line = filtered_data->getMatchingLineNumber( 500_lnum );
                    THEN( "Max line number is returned" )
                    {
                        REQUIRE( filtered_line == maxValue<LineNumber>() );
                    }
                }
            }

            AND_WHEN( "Asked for line length" )
            {
                THEN( "Return expanded length" )
                {
                    REQUIRE( filtered_data->getLineLength( 1_lnum ) == LineLength( 92 ) );
                }
            }

            AND_WHEN( "Asked for line" )
            {
                THEN( "Return original line" )
                {
                    REQUIRE( filtered_data->getLineString( 2_lnum ).size() == 85 );
                }
            }

            AND_WHEN( "Asked for expanded line" )
            {
                THEN( "Return expanded line" )
                {
                    REQUIRE( filtered_data->getExpandedLineString( 2_lnum ).size() == 92 );
                }
            }

            AND_WHEN( "Asked to clear search" )
            {
                filtered_data->clearSearch();
                THEN( "Clear search results" )
                {
                    REQUIRE( filtered_data->getNbLine() == 0_lcount );
                }
            }
        }
    }
}

// ============================================================================
// Issue 4: marks should be visible with empty filter + context lines > 0
// ============================================================================
SCENARIO( "marks visible with context lines and no search", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with marks but no search" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        // Add some marks
        filtered_data->addMark( 10_lnum );
        filtered_data->addMark( 50_lnum );
        filtered_data->addMark( 100_lnum );

        WHEN( "context lines are zero" )
        {
            filtered_data->setContextLines( 0, 0 );

            THEN( "marks are visible (3 marks)" )
            {
                REQUIRE( filtered_data->getNbLine() == 3_lcount );
            }
        }

        WHEN( "context lines before is set to 2" )
        {
            filtered_data->setContextLines( 2, 0 );

            THEN( "marks plus context before are visible" )
            {
                // Mark at 10 -> context lines 8, 9, 10 = 3
                // Mark at 50 -> context lines 48, 49, 50 = 3
                // Mark at 100 -> context lines 98, 99, 100 = 3
                // Total = 9 (no overlap)
                REQUIRE( filtered_data->getNbLine() == 9_lcount );
            }

            THEN( "line content is accessible" )
            {
                // First line should be context line 8
                // getLineNumber adds +1 (converts 0-based to 1-based for display)
                auto lineNum = filtered_data->getLineNumber( 0_lnum );
                REQUIRE( lineNum.get() == 9 ); // 8 + 1 for 1-based display
            }
        }

        WHEN( "context lines after is set to 2" )
        {
            filtered_data->setContextLines( 0, 2 );

            THEN( "marks plus context after are visible" )
            {
                // Mark at 10 -> lines 10, 11, 12 = 3
                // Mark at 50 -> lines 50, 51, 52 = 3
                // Mark at 100 -> lines 100, 101, 102 = 3
                // Total = 9 (no overlap)
                REQUIRE( filtered_data->getNbLine() == 9_lcount );
            }
        }

        WHEN( "context lines both before and after" )
        {
            filtered_data->setContextLines( 1, 1 );

            THEN( "marks plus context in both directions" )
            {
                // Mark at 10 -> lines 9, 10, 11 = 3
                // Mark at 50 -> lines 49, 50, 51 = 3
                // Mark at 100 -> lines 99, 100, 101 = 3
                // Total = 9 (no overlap)
                REQUIRE( filtered_data->getNbLine() == 9_lcount );
            }
        }
    }
}

SCENARIO( "marks visible with context lines and adjacent marks", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with adjacent marks" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        // Marks close together so context ranges overlap
        filtered_data->addMark( 10_lnum );
        filtered_data->addMark( 12_lnum );

        WHEN( "context lines cause overlap" )
        {
            filtered_data->setContextLines( 2, 2 );

            THEN( "overlapping context lines are deduplicated" )
            {
                // Mark at 10 -> lines 8, 9, 10, 11, 12
                // Mark at 12 -> lines 10, 11, 12, 13, 14
                // Union = 8, 9, 10, 11, 12, 13, 14 = 7
                REQUIRE( filtered_data->getNbLine() == 7_lcount );
            }
        }
    }
}

SCENARIO( "marks at file boundary with context lines", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with mark at line 0" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        filtered_data->addMark( 0_lnum );

        WHEN( "context before is set" )
        {
            filtered_data->setContextLines( 3, 0 );

            THEN( "no negative line numbers - just the mark line" )
            {
                REQUIRE( filtered_data->getNbLine() == 1_lcount );
                // getLineNumber adds +1 (0-based to 1-based)
                auto lineNum = filtered_data->getLineNumber( 0_lnum );
                REQUIRE( lineNum.get() == 1 ); // 0 + 1
            }
        }
    }

    GIVEN( "loaded log data with mark at last line" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        auto lastLine = LineNumber( SL_NB_LINES - 1 );
        filtered_data->addMark( lastLine );

        WHEN( "context after is set" )
        {
            filtered_data->setContextLines( 0, 3 );

            THEN( "no lines beyond file end - just the mark line" )
            {
                REQUIRE( filtered_data->getNbLine() == 1_lcount );
                // getLineNumber adds +1 (0-based to 1-based)
                auto lineNum = filtered_data->getLineNumber( 0_lnum );
                REQUIRE( lineNum.get() == lastLine.get() + 1 );
            }
        }
    }
}

// ============================================================================
// Issue 4: marks + matches combined with context lines
// ============================================================================
SCENARIO( "marks and matches combined with context lines", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with search results and marks" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        auto& config = Configuration::getSynced();
        config.setSearchThreadPoolSize( 0 );
        config.setUseParallelSearch( false );

        SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                          &LogFilteredData::searchProgressed };

        // Search for lines ending in "9" -> matches lines 9, 19, 29, ...
        runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 50_lcount );

        // Add a mark at a non-matching line
        filtered_data->addMark( 5_lnum );

        WHEN( "context lines are set with both marks and matches visible" )
        {
            filtered_data->setContextLines( 1, 1 );

            THEN( "context includes lines around both marks and matches" )
            {
                // Matches at 9, 19, 29, ... + mark at 5
                // Context around match at 9: lines 8, 9, 10
                // Context around mark at 5: lines 4, 5, 6
                // Context around match at 19: lines 18, 19, 20
                // etc.
                auto nbLines = filtered_data->getNbLine();
                // Should be more than just matches + 1 mark
                REQUIRE( nbLines.get() > 51 );
            }
        }

        WHEN( "only marks visible with context" )
        {
            filtered_data->setVisibility( VisibilityFlags::Marks );
            filtered_data->setContextLines( 1, 1 );

            THEN( "context is around marks only" )
            {
                // Mark at 5 -> lines 4, 5, 6 = 3
                REQUIRE( filtered_data->getNbLine() == 3_lcount );
            }

            THEN( "line content is correct" )
            {
                auto line = filtered_data->getExpandedLineString( 1_lnum );
                REQUIRE( line.contains( "000005" ) );
            }
        }

        WHEN( "only matches visible with context" )
        {
            filtered_data->setVisibility( VisibilityFlags::Matches );
            filtered_data->setContextLines( 1, 0 );

            THEN( "context is around matches only, mark excluded from context source" )
            {
                // 50 matches, each with 1 line before
                // Some overlap at boundaries (e.g. line 18 is context for match 19,
                // but 20 is context for nothing unless there's a match at 21)
                auto nbLines = filtered_data->getNbLine();
                REQUIRE( nbLines.get() > 50 );
                REQUIRE( nbLines.get() <= 100 );
            }
        }
    }
}

// ============================================================================
// Issue 1: maxLength should include context line lengths
// ============================================================================
SCENARIO( "max length includes context line lengths", "[logdata][context]" )
{
    // We need a custom data file with varying line lengths
    QTemporaryFile file{
        makeTempFileTemplate( QLatin1String( "maxlen_context_test_XXXXXX" ) ) };

    REQUIRE( file.open() );

    // Write lines with varying lengths:
    // Line 0: short (10 chars)
    // Line 1: short (10 chars)
    // Line 2: very long (200 chars) - this will be a context line
    // Line 3: short (10 chars) - this will be a match
    // Line 4: short (10 chars)
    file.write( "short_ln_0\n" );     // line 0
    file.write( "short_ln_1\n" );     // line 1

    // line 2: a very long line (non-matching, will be context)
    QByteArray longLine( 200, 'X' );
    file.write( longLine );
    file.write( "\n" );

    file.write( "MATCH_ln_3\n" );     // line 3: will match
    file.write( "short_ln_4\n" );     // line 4
    file.flush();

    LogData logData;
    SafeQSignalSpy loadSpy( &logData, SIGNAL( loadingFinished( LoadingStatus ) ) );
    logData.attachFile( file.fileName() );
    REQUIRE( loadSpy.safeWait( 10000 ) );
    REQUIRE( logData.getNbLine() == 5_lcount );

    auto filtered_data = makeTestFilteredData( logData );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );
    configureProductLikeRegexpEngine( config );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    // Search for "MATCH" - only line 3 matches
    runSearch( filtered_data.get(), "MATCH", searchProgressSpy );
    REQUIRE( filtered_data->getNbMatches() == 1_lcount );

    GIVEN( "no context lines" )
    {
        filtered_data->setContextLines( 0, 0 );

        THEN( "maxLength covers the source data max length" )
        {
            // The file has a 200-char non-matching line, so sourceMax = 200.
            // getMaxLength() must be >= sourceMax to ensure the horizontal
            // scrollbar range covers every line in the file.
            REQUIRE( filtered_data->getMaxLength() >= LineLength( 200 ) );
        }
    }

    GIVEN( "context lines that include the long line" )
    {
        // Context before = 1 means line 2 (the 200-char line) is included
        filtered_data->setContextLines( 1, 0 );

        THEN( "maxLength includes the long context line" )
        {
            REQUIRE( filtered_data->getMaxLength() >= LineLength( 200 ) );
        }

        THEN( "number of visible lines includes context" )
        {
            // Match at line 3, context before = line 2
            REQUIRE( filtered_data->getNbLine() == 2_lcount );
        }
    }

    GIVEN( "context lines that include lines after" )
    {
        filtered_data->setContextLines( 0, 1 );

        THEN( "maxLength covers the source data max length" )
        {
            // Match at line 3, context after = line 4 (short).
            // Source max is 200 (line 2), so getMaxLength() must be >= 200
            // to keep the horizontal scrollbar range sufficient.
            REQUIRE( filtered_data->getMaxLength() >= LineLength( 200 ) );
        }
    }
}

// ============================================================================
// Issue 4: context lines with no search but with marks (zero context path)
// ============================================================================
SCENARIO( "marks appear when no search and zero context", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with marks, no search, no context" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        filtered_data->addMark( 10_lnum );
        filtered_data->addMark( 20_lnum );

        // No search, no context lines
        filtered_data->setContextLines( 0, 0 );

        THEN( "marks are visible" )
        {
            REQUIRE( filtered_data->getNbLine() == 2_lcount );
        }

        THEN( "line numbers map to marks" )
        {
            auto line0 = filtered_data->getMatchingLineNumber( 0_lnum );
            auto line1 = filtered_data->getMatchingLineNumber( 1_lnum );
            REQUIRE( line0 == 10_lnum );
            REQUIRE( line1 == 20_lnum );
        }
    }
}

// ============================================================================
// Issue 1: context lines getLineNumber mapping
// ============================================================================
SCENARIO( "context lines getLineNumber returns correct mapping", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with search and context" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        auto& config = Configuration::getSynced();
        config.setSearchThreadPoolSize( 0 );
        config.setUseParallelSearch( false );

        SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                          &LogFilteredData::searchProgressed };

        // Match lines ending in "9" -> first match at line 9
        runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );

        WHEN( "context lines are set to 2 before" )
        {
            filtered_data->setContextLines( 2, 0 );

            THEN( "getLineNumber returns correct original line numbers" )
            {
                // First match is at line 9, context before = lines 7, 8
                // So context list starts with: 7, 8, 9, ...
                // getLineNumber adds +1 (0-based to 1-based for display)
                auto line0 = filtered_data->getLineNumber( 0_lnum );
                auto line1 = filtered_data->getLineNumber( 1_lnum );
                auto line2 = filtered_data->getLineNumber( 2_lnum );
                REQUIRE( line0.get() == 8 );  // line 7 + 1
                REQUIRE( line1.get() == 9 );  // line 8 + 1
                REQUIRE( line2.get() == 10 ); // line 9 + 1
            }

            THEN( "getLineIndexNumber selects the nearest preceding context row" )
            {
                REQUIRE( filtered_data->getLineIndexNumber( 6_lnum ) == 0_lnum );
                REQUIRE( filtered_data->getLineIndexNumber( 10_lnum ) == 2_lnum );
                const auto lastFilteredLine
                    = LineNumber( filtered_data->getNbLine().get() - 1 );
                REQUIRE( filtered_data->getLineIndexNumber( 500_lnum ) == lastFilteredLine );
            }
        }
    }
}

// ============================================================================
// Issue 1: getLineLength with context lines
// ============================================================================
SCENARIO( "getLineLength works with context lines", "[logdata][context]" )
{
    LogDataLoader logDataLoader;

    GIVEN( "loaded log data with search and context" )
    {
        auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

        auto& config = Configuration::getSynced();
        config.setSearchThreadPoolSize( 0 );
        config.setUseParallelSearch( false );

        SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                          &LogFilteredData::searchProgressed };

        runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );

        WHEN( "context lines are set" )
        {
            filtered_data->setContextLines( 1, 0 );

            THEN( "getLineLength returns valid length for all context lines" )
            {
                auto nbLines = filtered_data->getNbLine();
                for ( LineNumber::UnderlyingType i = 0; i < nbLines.get(); ++i ) {
                    auto len = filtered_data->getLineLength( LineNumber( i ) );
                    // All test lines have tabs so expanded length > 0
                    REQUIRE( len.get() > 0 );
                }
            }
        }
    }
}

// ----------------------------------------------------------------------------
// TASK-001: Search generation IDs
//
// Each call to runSearch() / updateSearch() advances a monotonic generation
// counter on LogFilteredData.  Every searchProgressed signal carries the
// generation that was active when the underlying SearchOperation started, so
// receivers (CrawlerWidget) can drop stale signals from a superseded search
// without relying on the disconnect/reconnect-around-replaceCurrentSearch
// hack.
// ----------------------------------------------------------------------------

SCENARIO( "interruptSearch does not advance the search generation",
          "[logdata][search-generation]" )
{
    // Codifies the Stop-button vs Replace-button contract: interruptSearch()
    // must leave the generation untouched so the final progress signal from
    // the in-flight search still reaches CrawlerWidget::updateSearchStatus()
    // and triggers UI cleanup (hide gauge, hide Stop button, show Search /
    // Clear buttons).  Replace-flows that need stale signals dropped use
    // bumpSearchGeneration() explicitly.
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };
    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );

    const auto generationAfterSearch = filtered_data->currentSearchGeneration();
    REQUIRE( generationAfterSearch > 0 );

    filtered_data->interruptSearch();
    REQUIRE( filtered_data->currentSearchGeneration() == generationAfterSearch );
}

SCENARIO( "bumpSearchGeneration advances by exactly one",
          "[logdata][search-generation]" )
{
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    const auto before = filtered_data->currentSearchGeneration();
    filtered_data->bumpSearchGeneration();
    REQUIRE( filtered_data->currentSearchGeneration() == before + 1 );

    filtered_data->bumpSearchGeneration();
    REQUIRE( filtered_data->currentSearchGeneration() == before + 2 );
}

SCENARIO( "search generation increments on each runSearch", "[logdata][search-generation]" )
{
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    REQUIRE( filtered_data->currentSearchGeneration() == 0 );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
    const auto firstGen = filtered_data->currentSearchGeneration();
    REQUIRE( firstGen > 0 );

    runSearch( filtered_data.get(), "this is line [0-9]{5}3", searchProgressSpy );
    const auto secondGen = filtered_data->currentSearchGeneration();
    REQUIRE( secondGen > firstGen );
}

SCENARIO( "searchProgressed signal carries the search generation",
          "[logdata][search-generation]" )
{
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );

    REQUIRE( searchProgressSpy.count() > 0 );
    const auto activeGeneration = filtered_data->currentSearchGeneration();
    for ( int i = 0; i < searchProgressSpy.count(); ++i ) {
        const auto args = searchProgressSpy.at( i );
        REQUIRE( args.size() == 4 );
        const auto gen = args.at( 3 ).toULongLong();
        REQUIRE( gen == activeGeneration );
    }
}

// ============================================================================
// Regression tests for follow-mode search result loss
//
// BUG: In follow mode, each call to updateSearch() bumps the generation counter
// in LogFilteredDataWorker.  When the search completes, its progress signal
// carries the generation that was active when the operation started.  By the
// time the signal arrives at the result/status consumers, the active generation has
// moved on (because another updateSearch was dispatched), and
// isStaleSearchGeneration() drops the signal.  Result: matches ARE found but
// NEVER displayed.
// ============================================================================

SCENARIO( "updateSearch should not bump generation beyond what the search itself produces",
          "[logdata][search-generation][regression]" )
{
    // This test exposes the core bug: each updateSearch() call increments
    // operationGeneration_ inside the worker, so if two updateSearch calls
    // happen in rapid succession, the first search's completion signal
    // carries a generation that no longer matches currentGeneration(),
    // and the results are silently dropped.
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    // First search
    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
    REQUIRE( filtered_data->currentSearchGeneration() > 0 );
    REQUIRE( filtered_data->getNbMatches() == 50_lcount );

    // Now do an updateSearch (simulating follow-mode file growth).
    // In the BUGGY behavior, updateSearch bumps the generation, so a
    // subsequent updateSearch would cause the first one's results to be
    // dropped as stale.
    searchProgressSpy.clear();

    filtered_data->updateSearch( 0_lnum, LineNumber( SL_NB_LINES ) );

    // Wait for the search to complete
    int progress = 0;
    int consumedSignals = 0;
    do {
        while ( searchProgressSpy.count() <= consumedSignals ) {
            REQUIRE( searchProgressSpy.wait() );
        }
        QList<QVariant> progressArgs = searchProgressSpy.at( consumedSignals );
        ++consumedSignals;
        progress = progressArgs.at( 1 ).toInt();
    } while ( progress < 100 );

    // Drain throttled signals until no publication timer remains armed
    // (semantic completion; returns immediately when nothing is pending).
    QElapsedTimer drainTimer;
    drainTimer.start();
    while ( filtered_data->hasPendingPublicationsForTest()
            && drainTimer.elapsed() < 3000 ) {
        QCoreApplication::processEvents( QEventLoop::AllEvents, 20 );
    }
    REQUIRE( !filtered_data->hasPendingPublicationsForTest() );

    // CRITICAL ASSERTION: after updateSearch completes, the results must
    // still be accessible.  The BUG is that the generation bump from
    // updateSearch causes the searchProgressed signal to be considered
    // stale, and the matches are never delivered to the UI.
    REQUIRE( filtered_data->getNbMatches() > 0_lcount );

    // The searchProgressed signals we received should all carry a generation
    // that matches what the worker reports as current at completion time.
    // If updateSearch bumped the generation AFTER dispatching the search,
    // some signals will carry a stale generation.
    const auto finalGeneration = filtered_data->currentSearchGeneration();
    bool allSignalsMatch = true;
    for ( int i = 0; i < searchProgressSpy.count(); ++i ) {
        const auto args = searchProgressSpy.at( i );
        if ( args.size() == 4 ) {
            const auto gen = args.at( 3 ).toULongLong();
            if ( gen != finalGeneration ) {
                allSignalsMatch = false;
                break;
            }
        }
    }
    REQUIRE( allSignalsMatch );
}

SCENARIO( "rapid updateSearch calls do not lose search results",
          "[logdata][search-generation][regression]" )
{
    // Simulates follow-mode behavior: the file keeps growing and
    // loadingFinished triggers updateSearch in rapid succession.
    // Each call should not cause the previous search's results to be
    // silently dropped.
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    // Initial search
    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
    REQUIRE( filtered_data->getNbMatches() == 50_lcount );
    searchProgressSpy.clear();

    // Rapid updateSearch calls (simulating follow mode)
    for ( int i = 0; i < 3; ++i ) {
        filtered_data->updateSearch( 0_lnum, LineNumber( SL_NB_LINES ) );
    }

    // Wait for the final search to complete
    int progress = 0;
    int consumedSignals = 0;
    do {
        while ( searchProgressSpy.count() <= consumedSignals ) {
            REQUIRE( searchProgressSpy.wait() );
        }
        QList<QVariant> progressArgs = searchProgressSpy.at( consumedSignals );
        ++consumedSignals;
        progress = progressArgs.at( 1 ).toInt();
    } while ( progress < 100 );

    // Drain
    QElapsedTimer drainTimer;
    drainTimer.start();
    while ( drainTimer.elapsed() < 3000 ) {
        if ( !searchProgressSpy.wait( 500 ) ) {
            break;
        }
    }

    // The results must still be present and non-zero.
    // In the buggy behavior, rapid updateSearch calls bump the generation
    // so much that all completion signals are dropped as stale.
    REQUIRE( filtered_data->getNbMatches() > 0_lcount );
}

SCENARIO( "regex search with various patterns produces correct results",
          "[logdata][search-regex]" )
{
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    SECTION( "simple literal match" )
    {
        runSearch( filtered_data.get(), "LOGDATA", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 500_lcount );
    }

    SECTION( "regex character class" )
    {
        runSearch( filtered_data.get(), "line [0-3]", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() > 0_lcount );
    }

    SECTION( "regex alternation" )
    {
        runSearch( filtered_data.get(), "line 00000[0-2]|line 000499", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() >= 3_lcount );
    }

    SECTION( "regex with anchoring" )
    {
        runSearch( filtered_data.get(), "^LOGDATA", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 500_lcount );
    }

    SECTION( "regex with quantifier" )
    {
        runSearch( filtered_data.get(), "line [0-9]{6}", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 500_lcount );
    }

    SECTION( "regex match at end of line" )
    {
        runSearch( filtered_data.get(), "\\d{3}9$", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 50_lcount );
    }

    SECTION( "case insensitive match via pattern" )
    {
        auto pattern = RegularExpressionPattern( "logdata", false, false, false, false );
        filtered_data->runSearch( pattern );
        int progress = 0;
        int consumedSignals = 0;
        do {
            while ( searchProgressSpy.count() <= consumedSignals ) {
                REQUIRE( searchProgressSpy.wait() );
            }
            QList<QVariant> progressArgs = searchProgressSpy.at( consumedSignals );
            ++consumedSignals;
            progress = progressArgs.at( 1 ).toInt();
        } while ( progress < 100 );
        QElapsedTimer drainTimer;
        drainTimer.start();
        while ( drainTimer.elapsed() < 3000 ) {
            if ( !searchProgressSpy.wait( 500 ) ) {
                break;
            }
        }
        REQUIRE( filtered_data->getNbMatches() == 500_lcount );
    }
}

SCENARIO( "search with empty or invalid regex does not crash",
          "[logdata][search-edge-cases]" )
{
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );

    SECTION( "empty search pattern matches all lines" )
    {
        SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                          &LogFilteredData::searchProgressed };
        runSearch( filtered_data.get(), "", searchProgressSpy );
        // Empty pattern matches every line
        REQUIRE( filtered_data->getNbMatches() == 500_lcount );
    }

    SECTION( "invalid regex does not crash" )
    {
        SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                          &LogFilteredData::searchProgressed };
        auto pattern = RegularExpressionPattern( "(", false, false, false, false );
        RegularExpression hsExpression{ pattern };
        REQUIRE_FALSE( hsExpression.isValid() );

        filtered_data->runSearch( pattern );
        int progress = 0;
        int consumedSignals = 0;
        do {
            while ( searchProgressSpy.count() <= consumedSignals ) {
                REQUIRE( searchProgressSpy.wait() );
            }
            const auto progressArgs = searchProgressSpy.at( consumedSignals );
            ++consumedSignals;
            progress = progressArgs.at( 1 ).toInt();
        } while ( progress < 100 );
        REQUIRE( filtered_data->getNbMatches() == 0_lcount );
    }
}

SCENARIO( "runSearch followed by updateSearch preserves results",
          "[logdata][search-update][regression]" )
{
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    // Full search
    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
    const auto matchesAfterFullSearch = filtered_data->getNbMatches();
    REQUIRE( matchesAfterFullSearch == 50_lcount );
    searchProgressSpy.clear();

    // Update search (same range, simulating re-check after file growth)
    filtered_data->updateSearch( 0_lnum, LineNumber( SL_NB_LINES ) );

    // Wait for completion
    int progress = 0;
    int consumedSignals = 0;
    do {
        while ( searchProgressSpy.count() <= consumedSignals ) {
            REQUIRE( searchProgressSpy.wait() );
        }
        QList<QVariant> progressArgs = searchProgressSpy.at( consumedSignals );
        ++consumedSignals;
        progress = progressArgs.at( 1 ).toInt();
    } while ( progress < 100 );

    QElapsedTimer drainTimer;
    drainTimer.start();
    while ( drainTimer.elapsed() < 3000 ) {
        if ( !searchProgressSpy.wait( 500 ) ) {
            break;
        }
    }

    // After updateSearch, the same matches should still be present
    const auto matchesAfterUpdate = filtered_data->getNbMatches();
    REQUIRE( matchesAfterUpdate == matchesAfterFullSearch );

    // The filtered view line count should also match
    REQUIRE( filtered_data->getNbLine() > 0_lcount );
}

SCENARIO( "search generation is stable across updateSearch calls with same criteria",
          "[logdata][search-generation][regression]" )
{
    // The generation should only change when search criteria change,
    // NOT when updateSearch is called for the same pattern on an
    // expanded range (follow mode).  This is the root cause of the
    // follow-mode search result loss.
    LogDataLoader logDataLoader;
    auto filtered_data = makeTestFilteredData( logDataLoader.log_data );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    runSearch( filtered_data.get(), "this is line [0-9]{5}9", searchProgressSpy );
    const auto genAfterSearch = filtered_data->currentSearchGeneration();
    REQUIRE( genAfterSearch > 0 );

    // updateSearch should NOT advance the generation when the search
    // criteria (pattern) haven't changed.  Only the search range expanded.
    filtered_data->updateSearch( 0_lnum, LineNumber( SL_NB_LINES ) );

    // The generation should remain the same since the search criteria
    // (pattern) have not changed.
    const auto genAfterUpdate = filtered_data->currentSearchGeneration();
    REQUIRE( genAfterUpdate == genAfterSearch );
}

// ============================================================================
// getMaxLength must not under-report — the horizontal scrollbar range in the
// filtered view is derived from getMaxLength().  When the filtered view shows
// matching lines that are shorter than non-matching, non-visible lines in the
// source file, the horizontal scrollbar range is too small.  If any other
// mechanism (marks, context lines, all-lines-visible fallback) later makes a
// longer line visible, the stale scrollbar range can clip the content.
//
// The fix: LogFilteredData::doGetMaxLength() must fall back to the source
// data's max length so the horizontal scrollbar always covers every line
// that could become visible in the filtered subset.
// ============================================================================
SCENARIO( "getMaxLength covers source data max length for horizontal scrollbar", "[logdata][maxlength]" )
{
    // Create a file with both short matching lines and a long non-matching line.
    // The long non-matching line drives sourceMax higher than the filtered max.
    QTemporaryFile file{
        makeTempFileTemplate( QLatin1String( "maxlen_hscroll_test_XXXXXX" ) ) };

    REQUIRE( file.open() );

    // Line 0: short matching line (10 chars)
    file.write( "MATCH_0000\n" );
    // Line 1: very long NON-matching line (500 chars)
    QByteArray longLine( 500, 'Z' );
    file.write( "SKIP__" );
    file.write( longLine );
    file.write( "\n" );
    // Line 2: short matching line (10 chars)
    file.write( "MATCH_0002\n" );
    file.flush();

    LogData logData;
    SafeQSignalSpy loadSpy( &logData, SIGNAL( loadingFinished( LoadingStatus ) ) );
    logData.attachFile( file.fileName() );
    REQUIRE( loadSpy.safeWait( 10000 ) );
    REQUIRE( logData.getNbLine() == 3_lcount );

    const auto sourceMax = logData.getMaxLength();
    // The long non-matching line determines the source max (500+ chars)
    REQUIRE( sourceMax.get() >= 500 );

    auto filtered_data = makeTestFilteredData( logData );

    auto& config = Configuration::getSynced();
    config.setSearchThreadPoolSize( 0 );
    config.setUseParallelSearch( false );
    configureProductLikeRegexpEngine( config );

    SafeQSignalSpy searchProgressSpy{ filtered_data.get(),
                                      &LogFilteredData::searchProgressed };

    GIVEN( "a search that matches only short lines" )
    {
        runSearch( filtered_data.get(), "MATCH", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 2_lcount );

        THEN( "getMaxLength is at least the source data's max length" )
        {
            const auto filteredMax = filtered_data->getMaxLength();

            INFO( "filteredMax: " << filteredMax.get()
                  << ", sourceMax: " << sourceMax.get() );
            // This must hold so the horizontal scrollbar can reach the end
            // of every line that is (or could become) visible.
            REQUIRE( filteredMax >= sourceMax );
        }
    }

    GIVEN( "a search with context lines enabled" )
    {
        filtered_data->setContextLines( 1, 1 );

        runSearch( filtered_data.get(), "MATCH_0000", searchProgressSpy );
        REQUIRE( filtered_data->getNbMatches() == 1_lcount );

        THEN( "getMaxLength with context is at least the source data's max length" )
        {
            const auto filteredMax = filtered_data->getMaxLength();

            INFO( "filteredMax: " << filteredMax.get()
                  << ", sourceMax: " << sourceMax.get() );
            REQUIRE( filteredMax >= sourceMax );
        }
    }
}

struct LogFilteredDataPresentationAccess;
template <>
struct LogFilteredData::access_by<LogFilteredDataPresentationAccess> {
    static void publishWorkerProgress( LogFilteredData* data, LinesCount matches, int progress,
                                       LineNumber initialLine, quint64 generation )
    {
        data->handleSearchProgressed( matches, progress, initialLine, generation );
    }

    static bool resultsPending( const LogFilteredData* data )
    {
        return data->searchResultsRefreshTimer_.isPending();
    }

    static bool statusPending( const LogFilteredData* data )
    {
        return data->searchStatusRefreshTimer_.isPending();
    }

    static void flushResults( LogFilteredData* data )
    {
        data->searchResultsRefreshTimer_.flushPending();
    }

    static void flushStatus( LogFilteredData* data )
    {
        data->searchStatusRefreshTimer_.flushPending();
    }
};

namespace {

using PresentationAccess = LogFilteredData::access_by<LogFilteredDataPresentationAccess>;

void publishSearchProgress( LogFilteredData& data, LinesCount matches, int progress,
                            LineNumber initialLine, quint64 generation )
{
    PresentationAccess::publishWorkerProgress( &data, matches, progress, initialLine, generation );
}

} // namespace

TEST_CASE( "LogFilteredData publishes result and status streams on independent fixed windows",
           "[logdata][refresh-throttling][presentation]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    SafeQSignalSpy results{ filtered.get(),
                            SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
    SafeQSignalSpy status{ filtered.get(), &LogFilteredData::searchProgressed };
    REQUIRE( results.isValid() );
    REQUIRE( status.isValid() );

    const auto generation = filtered->currentSearchGeneration();
    publishSearchProgress( *filtered, 1_lcount, 10, 3_lnum, generation );
    publishSearchProgress( *filtered, 2_lcount, 20, 7_lnum, generation );

    // The same latest state is pending in two owner-controlled windows: results
    // publish at 33 ms, status at 100 ms. There is deliberately no Windows bypass.
    CHECK( results.count() == 0 );
    CHECK( status.count() == 0 );
    CHECK( PresentationAccess::resultsPending( filtered.get() ) );
    CHECK( PresentationAccess::statusPending( filtered.get() ) );

    PresentationAccess::flushResults( filtered.get() );
    REQUIRE( results.count() == 1 );
    CHECK( results.at( 0 ).at( 0 ).value<LinesCount>() == 2_lcount );
    CHECK( results.at( 0 ).at( 1 ).value<LineNumber>() == 7_lnum );
    CHECK_FALSE( results.at( 0 ).at( 2 ).toBool() );
    CHECK( results.at( 0 ).at( 3 ).toULongLong() == generation );
    CHECK( status.count() == 0 );

    PresentationAccess::flushStatus( filtered.get() );
    REQUIRE( status.count() == 1 );
    CHECK( status.at( 0 ).at( 0 ).value<LinesCount>() == 2_lcount );
    CHECK( status.at( 0 ).at( 1 ).toInt() == 20 );
    CHECK( status.at( 0 ).at( 2 ).value<LineNumber>() == 7_lnum );
    CHECK( status.at( 0 ).at( 3 ).toULongLong() == generation );
}

TEST_CASE( "LogFilteredData terminal publication is result-before-status and leaves no residue",
           "[logdata][refresh-throttling][presentation]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    SafeQSignalSpy results{ filtered.get(),
                            SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
    SafeQSignalSpy status{ filtered.get(), &LogFilteredData::searchProgressed };
    REQUIRE( results.isValid() );

    int resultsSeenWhenTerminalStatusArrived = -1;
    QObject::connect( filtered.get(), &LogFilteredData::searchProgressed, filtered.get(),
                      [ & ]( LinesCount, int progress, LineNumber, quint64 ) {
                          if ( progress == 100 ) {
                              resultsSeenWhenTerminalStatusArrived = results.count();
                          }
                      } );

    const auto generation = filtered->currentSearchGeneration();
    publishSearchProgress( *filtered, 3_lcount, 40, 0_lnum, generation );
    publishSearchProgress( *filtered, 4_lcount, 100, 0_lnum, generation );

    REQUIRE( results.count() == 1 );
    REQUIRE( status.count() == 1 );
    CHECK( resultsSeenWhenTerminalStatusArrived == 1 );
    CHECK( results.at( 0 ).at( 0 ).value<LinesCount>() == 4_lcount );
    CHECK( results.at( 0 ).at( 2 ).toBool() );
    CHECK( status.at( 0 ).at( 0 ).value<LinesCount>() == 4_lcount );
    CHECK( status.at( 0 ).at( 1 ).toInt() == 100 );
    CHECK_FALSE( PresentationAccess::resultsPending( filtered.get() ) );
    CHECK_FALSE( PresentationAccess::statusPending( filtered.get() ) );

    PresentationAccess::flushResults( filtered.get() );
    PresentationAccess::flushStatus( filtered.get() );
    CHECK( results.count() == 1 );
    CHECK( status.count() == 1 );
}

TEST_CASE( "LogFilteredData generation replacement cancels pending publications",
           "[logdata][refresh-throttling][presentation]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    SafeQSignalSpy results{ filtered.get(),
                            SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
    SafeQSignalSpy status{ filtered.get(), &LogFilteredData::searchProgressed };
    REQUIRE( results.isValid() );

    filtered->bumpSearchGeneration();
    const auto oldGeneration = filtered->currentSearchGeneration();
    publishSearchProgress( *filtered, 5_lcount, 50, 0_lnum, oldGeneration );
    filtered->bumpSearchGeneration();
    const auto newGeneration = filtered->currentSearchGeneration();
    REQUIRE( newGeneration != oldGeneration );

    PresentationAccess::flushResults( filtered.get() );
    PresentationAccess::flushStatus( filtered.get() );
    CHECK( results.count() == 0 );
    CHECK( status.count() == 0 );

    publishSearchProgress( *filtered, 6_lcount, 60, 0_lnum, newGeneration );
    PresentationAccess::flushResults( filtered.get() );
    PresentationAccess::flushStatus( filtered.get() );
    REQUIRE( results.count() == 1 );
    REQUIRE( status.count() == 1 );
    CHECK_FALSE( results.at( 0 ).at( 2 ).toBool() );
    CHECK( results.at( 0 ).at( 3 ).toULongLong() == newGeneration );
    CHECK( status.at( 0 ).at( 3 ).toULongLong() == newGeneration );
}

TEST_CASE( "LogFilteredData clear retires queued publications from the cleared search",
           "[logdata][search-generation][refresh-throttling][presentation]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    SafeQSignalSpy results{ filtered.get(),
                            SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
    SafeQSignalSpy status{ filtered.get(), &LogFilteredData::searchProgressed };
    REQUIRE( results.isValid() );

    const auto clearedGeneration = filtered->currentSearchGeneration();
    filtered->clearSearch();
    REQUIRE( filtered->currentSearchGeneration() != clearedGeneration );

    publishSearchProgress( *filtered, 5_lcount, 50, 0_lnum, clearedGeneration );
    PresentationAccess::flushResults( filtered.get() );
    PresentationAccess::flushStatus( filtered.get() );

    CHECK( results.count() == 0 );
    CHECK( status.count() == 0 );
}

TEST_CASE( "LogFilteredData clear invalidates queued publications from the abandoned search",
           "[logdata][search-generation][refresh-throttling][presentation]" )
{
    LogDataLoader loader;
    auto filtered = makeTestFilteredData( loader.log_data );
    SafeQSignalSpy results{ filtered.get(),
                            SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
    SafeQSignalSpy status{ filtered.get(), &LogFilteredData::searchProgressed };
    REQUIRE( results.isValid() );

    filtered->bumpSearchGeneration();
    const auto abandonedGeneration = filtered->currentSearchGeneration();
    publishSearchProgress( *filtered, 4_lcount, 40, 0_lnum, abandonedGeneration );
    REQUIRE( PresentationAccess::resultsPending( filtered.get() ) );
    REQUIRE( PresentationAccess::statusPending( filtered.get() ) );

    filtered->clearSearch();
    REQUIRE( filtered->currentSearchGeneration() != abandonedGeneration );
    PresentationAccess::flushResults( filtered.get() );
    PresentationAccess::flushStatus( filtered.get() );
    publishSearchProgress( *filtered, 5_lcount, 100, 0_lnum, abandonedGeneration );

    CHECK( results.count() == 0 );
    CHECK( status.count() == 0 );
    CHECK( filtered->getNbMatches() == 0_lcount );
}

TEST_CASE( "LogFilteredData cache hit emits both terminal streams for its new generation",
           "[logdata][refresh-throttling][cache][presentation]" )
{
    LogDataLoader loader;
    auto& config = Configuration::get();
    SearchConfigurationGuard guard( config );
    config.setUseSearchResultsCache( true );
    auto filtered = makeTestFilteredData( loader.log_data );
    SafeQSignalSpy results{ filtered.get(),
                            SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
    SafeQSignalSpy status{ filtered.get(), &LogFilteredData::searchProgressed };
    REQUIRE( results.isValid() );

    runSearch( filtered.get(), QStringLiteral( "line 00001" ), status );
    results.clear();
    status.clear();

    int resultsSeenAtTerminalStatus = -1;
    QObject::connect( filtered.get(), &LogFilteredData::searchProgressed, filtered.get(),
                      [ & ]( LinesCount, int progress, LineNumber, quint64 ) {
                          if ( progress == 100 ) {
                              resultsSeenAtTerminalStatus = results.count();
                          }
                      } );
    filtered->runSearch( RegularExpressionPattern( QStringLiteral( "line 00001" ) ) );

    REQUIRE( results.count() == 1 );
    REQUIRE( status.count() == 1 );
    CHECK( resultsSeenAtTerminalStatus == 1 );
    CHECK( results.at( 0 ).at( 2 ).toBool() );
    CHECK( results.at( 0 ).at( 3 ).toULongLong()
           == filtered->currentSearchGeneration() );
    CHECK( status.at( 0 ).at( 1 ).toInt() == 100 );
    CHECK( status.at( 0 ).at( 3 ).toULongLong()
           == filtered->currentSearchGeneration() );
}

TEST_CASE( "Destroying LogFilteredData discards both pending publication callbacks",
           "[logdata][refresh-throttling][lifetime][presentation]" )
{
    LogDataLoader loader;
    int statusDeliveries = 0;
    {
        auto filtered = makeTestFilteredData( loader.log_data );
        SafeQSignalSpy results{ filtered.get(),
                                SIGNAL( searchResultsChanged( LinesCount, LineNumber, bool, quint64 ) ) };
        REQUIRE( results.isValid() );
        QObject::connect( filtered.get(), &LogFilteredData::searchProgressed, &loader.log_data,
                          [ & ]( LinesCount, int, LineNumber, quint64 ) {
                              ++statusDeliveries;
                          } );
        const auto generation = filtered->currentSearchGeneration();
        publishSearchProgress( *filtered, 8_lcount, 80, 0_lnum, generation );
        CHECK( results.count() == 0 );
        CHECK( statusDeliveries == 0 );
    }

    QCoreApplication::sendPostedEvents( nullptr, QEvent::MetaCall );
    QCoreApplication::processEvents();
    CHECK( statusDeliveries == 0 );
}
