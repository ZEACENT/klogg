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

#include <catch2/catch.hpp>

#include "test_utils.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include <atomic>
#include <memory>
#include <thread>

#include "configuration.h"
#include "filewatcher.h"
#include "logdata.h"

// Generous bound for "the dispatched efsw work completed"; it only has to
// outlast a loaded runner, it is not a latency budget. The unit tests assert
// the executing thread instead of the elapsed time, so CI keeps checking the
// non-blocking contract without gating on machine speed.
constexpr int WorkerIdleTimeoutMs = 5000;

TEST_CASE( "Retiring one source preserves another owner's watcher after reload and polling",
           "[filewatcher-ownership]" )
{
    const bool closeFirst = GENERATE( false, true );
    QTemporaryDir root;
    REQUIRE( root.isValid() );
    const auto path = root.filePath( "shared.log" );
    {
        QFile file{ path };
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( "one\n" ) == 4 );
    }
    QCoreApplication::sendPostedEvents( nullptr, QEvent::DeferredDelete );
    auto& watcher = FileWatcher::getFileWatcher();
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    const auto baseline = watcher.watchedFileCountForTest();
    auto first = std::make_unique<LogData>();
    auto second = std::make_unique<LogData>();
    SafeQSignalSpy firstLoaded( first.get(), &SearchableLogData::loadingFinished );
    SafeQSignalSpy secondLoaded( second.get(), &SearchableLogData::loadingFinished );
    first->attachFile( path );
    REQUIRE( firstLoaded.safeWait( 10000 ) );
    second->attachFile( path );
    REQUIRE( secondLoaded.safeWait( 10000 ) );
    firstLoaded.clear();
    first->reload(); // Re-registering the same owner must not leak another claim.
    REQUIRE( firstLoaded.safeWait( 10000 ) );
    REQUIRE( QMetaObject::invokeMethod( &watcher, "checkWatches", Qt::DirectConnection ) );
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    REQUIRE( watcher.watchedFileCountForTest() == baseline + 1 );
    if ( closeFirst ) first.reset();
    else second.reset();
    auto* survivor = closeFirst ? second.get() : first.get();
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    REQUIRE( watcher.watchedFileCountForTest() == baseline + 1 );
    SafeQSignalSpy changed( survivor, &SearchableLogData::loadingFinished );
    {
        QFile file{ path };
        REQUIRE( file.open( QIODevice::WriteOnly | QIODevice::Append ) );
        REQUIRE( file.write( "two\n" ) == 4 );
    }
    // Exercise the real watch registry deterministically, without relying on a
    // platform notification racing the test. Polling and native events share it.
    REQUIRE( QMetaObject::invokeMethod( &watcher, "checkWatches", Qt::DirectConnection ) );
    REQUIRE( waitUiState( [&] { return changed.count() > 0 && survivor->getNbLine() == 2_lcount; } ) );
    first.reset();
    second.reset();
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    CHECK( watcher.watchedFileCountForTest() == baseline );
}

TEST_CASE( "FileWatcher named slot accepts queued cross-thread notifications" )
{
    auto& watcher = FileWatcher::getFileWatcher();
    REQUIRE( watcher.metaObject()->indexOfSlot( "fileChangedOnDisk(QString)" ) >= 0 );

    QSignalSpy changedSpy{ &watcher, &FileWatcher::fileChanged };
    REQUIRE( changedSpy.isValid() );
    const QString changedFile = QStringLiteral( "queued-slot-regression.log" );
    std::atomic<bool> invoked{ false };
    std::thread notifier{ [ & ] {
        invoked.store( QMetaObject::invokeMethod( &watcher, "fileChangedOnDisk",
                                                  Qt::QueuedConnection,
                                                  Q_ARG( QString, changedFile ) ) );
    } };
    notifier.join();
    REQUIRE( invoked.load() );

    QElapsedTimer timer;
    timer.start();
    bool delivered = false;
    while ( timer.elapsed() < 2000 && !delivered ) {
        const auto remaining = 2000 - static_cast<int>( timer.elapsed() );
        if ( remaining <= 0 ) {
            break;
        }
        changedSpy.wait( qMin( 100, remaining ) );
        for ( const auto& signal : changedSpy ) {
            if ( signal.at( 0 ).toString() == changedFile ) {
                delivered = true;
                break;
            }
        }
    }
    REQUIRE( delivered );
}

TEST_CASE( "FileWatcher addFile returns immediately without blocking caller" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    QTemporaryFile tempFile( tempDir.path() + "/test.log" );
    REQUIRE( tempFile.open() );
    tempFile.write( "test\n" );
    tempFile.flush();

    auto& watcher = FileWatcher::getFileWatcher();

    // The contract is that addFile only *dispatches* the efsw work to the
    // serial worker; it must never run it on the calling thread. Asserting on
    // the executing thread keeps this check active on every CI leg, where a
    // wall-clock bound would not be: KLOGG_CHECK_PERF_BUDGET skips its
    // expression unless KLOGG_PERF_GATES is set, and CI never sets it.
    const auto callerThread = std::this_thread::get_id();
    watcher.addFile( tempFile.fileName(), &tempFile );
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    REQUIRE( watcher.efswOperationThreadForTest() != callerThread );

    watcher.removeFile( tempFile.fileName(), &tempFile );
}

TEST_CASE( "FileWatcher removeFile works after addFile" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    QTemporaryFile tempFile( tempDir.path() + "/test2.log" );
    REQUIRE( tempFile.open() );
    tempFile.write( "test\n" );
    tempFile.flush();

    auto& watcher = FileWatcher::getFileWatcher();

    watcher.addFile( tempFile.fileName(), &tempFile );
    QCoreApplication::processEvents();

    // Should not crash or hang
    watcher.removeFile( tempFile.fileName(), &tempFile );

    SUCCEED( "removeFile after addFile works" );
}

TEST_CASE( "FileWatcher::updateConfiguration returns immediately" )
{
    auto& watcher = FileWatcher::getFileWatcher();

    // enableWatch must run on the serial worker, not on the calling thread.
    const auto callerThread = std::this_thread::get_id();
    watcher.updateConfiguration();
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    REQUIRE( watcher.efswOperationThreadForTest() != callerThread );
}

TEST_CASE( "FileWatcher::checkWatches returns immediately" )
{
    auto& watcher = FileWatcher::getFileWatcher();

    // checkWatches is a private slot; invoke it via the meta-object
    const auto callerThread = std::this_thread::get_id();
    const bool invoked
        = QMetaObject::invokeMethod( &watcher, "checkWatches", Qt::DirectConnection );
    REQUIRE( invoked );
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    REQUIRE( watcher.efswOperationThreadForTest() != callerThread );
}

TEST_CASE( "FileWatcher polling detects same-size same-mtime inode replacement",
           "[filewatcher-polling][phase1-filewatch]" )
{
    auto& config = Configuration::get();
    const bool previousNative = config.nativeFileWatchEnabled();
    const bool previousPolling = config.pollingEnabled();
    struct RestoreWatchConfig {
        bool native;
        bool polling;
        ~RestoreWatchConfig()
        {
            auto& cfg = Configuration::get();
            cfg.setNativeFileWatchEnabled( native );
            cfg.setPollingEnabled( polling );
            FileWatcher::getFileWatcher().updateConfiguration();
            FileWatcher::getFileWatcher().waitForIdleForTest( WorkerIdleTimeoutMs );
        }
    } restore{ previousNative, previousPolling };
    config.setNativeFileWatchEnabled( false );
    config.setPollingEnabled( true );

    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const QString targetPath = tempDir.filePath( QStringLiteral( "rotated.log" ) );
    const QString stagingPath = tempDir.filePath( QStringLiteral( "rotated.log.new" ) );

    {
        QFile f{ targetPath };
        REQUIRE( f.open( QIODevice::WriteOnly ) );
        REQUIRE( f.write( "AAAA\n" ) == 5 );
    }
    const auto originalMtime = QFileInfo{ targetPath }.lastModified();

    auto& watcher = FileWatcher::getFileWatcher();
    watcher.updateConfiguration();
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );

    QSignalSpy changedSpy{ &watcher, &FileWatcher::fileChanged };
    REQUIRE( changedSpy.isValid() );

    int ownerToken = 0;
    watcher.addFile( targetPath, &ownerToken );
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );

    // Atomically replace targetPath with a new file of identical size and identical mtime.
    {
        QFile f{ stagingPath };
        REQUIRE( f.open( QIODevice::WriteOnly ) );
        REQUIRE( f.write( "BBBB\n" ) == 5 );
        f.close();
        REQUIRE( f.open( QIODevice::ReadWrite ) );
        REQUIRE( f.setFileTime( originalMtime, QFileDevice::FileModificationTime ) );
    }
    REQUIRE( QFile::remove( targetPath ) );
    REQUIRE( QFile::rename( stagingPath, targetPath ) );
    REQUIRE( QFileInfo{ targetPath }.size() == 5 );
    REQUIRE( QFileInfo{ targetPath }.lastModified() == originalMtime );

    changedSpy.clear();
    REQUIRE( QMetaObject::invokeMethod( &watcher, "checkWatches", Qt::DirectConnection ) );
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );

    QElapsedTimer deadline;
    deadline.start();
    bool notified = false;
    while ( !notified && deadline.elapsed() < 2000 ) {
        QCoreApplication::processEvents();
        for ( const auto& args : changedSpy ) {
            if ( args.at( 0 ).toString() == QDir::cleanPath( targetPath ) ) {
                notified = true;
                break;
            }
        }
        std::this_thread::yield();
    }
    watcher.removeFile( targetPath, &ownerToken );
    REQUIRE( watcher.waitForIdleForTest( WorkerIdleTimeoutMs ) );
    CHECK( notified );
}
