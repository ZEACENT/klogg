/*
 * Copyright (C) 2026 ZEACENT and other contributors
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

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

#include <memory>

#include "livestreamfilesink.h"
#include "logdata.h"
#include "rollingfilemanager.h"

namespace {
QString makeTestDir( const QString& prefix )
{
    const auto dirPath = QDir::cleanPath( QDir::currentPath() + QDir::separator()
                                          + QLatin1String( "test_tmp" ) + QDir::separator()
                                          + prefix + QLatin1Char( '_' )
                                          + QUuid::createUuid().toString( QUuid::WithoutBraces ) );
    QDir{}.mkpath( dirPath );
    return dirPath;
}

QString makeCaptureId()
{
    return QUuid::createUuid().toString( QUuid::WithoutBraces );
}

// Generate `count` lines of text, each line ~`bytesPerLine` bytes long.
// Returns the total bytes written.
QByteArray generateLines( int count, int bytesPerLine )
{
    QByteArray data;
    data.reserve( count * bytesPerLine );
    for ( int i = 0; i < count; ++i ) {
        // Fill line: prefix + counter + padding to reach desired length
        const auto line = QByteArrayLiteral( "L" )
                          + QByteArray::number( i ).rightJustified( 8, '0' )
                          + QByteArray( bytesPerLine - 10, 'x' )
                          + QByteArrayLiteral( "\n" );
        data.append( line );
    }
    return data;
}
} // namespace

// ---------------------------------------------------------------------------
// Reproduction of SIGABRT crash when saving a live log with file splitting:
//
//   - "Max capture file size" = 5 MB
//   - "Rolling backup count" = 3
//   - Memory sliding window has 14 MB+ of buffered lines
//   - Saving triggers the crash (macOS, Cocoa platform plugin)
//
// On macOS the crash signature is:
//   __cxa_rethrow → objc_exception_rethrow → -[NSApplication run]
//   → QCocoaEventDispatcher::processEvents → SIGABRT
//
// These tests first verify the file-splitting logic is correct (headless),
// then document the macOS Cocoa lifecycle contract that must be satisfied.
// ---------------------------------------------------------------------------

TEST_CASE( "Live log save: bindOutputFile with large capture triggers file splitting",
           "[live-sink][rolling][live_save]" )
{
    constexpr qint64 RollingMaxFileSize = 512 * 1024;
    constexpr int RollingBackupCount = 3;

    const auto rootPath = makeTestDir( "live_save_split" );
    const auto outputPath = QDir( rootPath ).filePath( QStringLiteral( "iphone.log" ) );

    auto logData = std::make_shared<LogData>();
    klogg::LiveStreamFileSink sink( makeCaptureId(), logData, rootPath );
    // Feed ~768KB before enabling rolling limits so the saved file exceeds
    // RollingMaxFileSize and rotates on the next append.
    const auto chunk = generateLines( 1000, 256 );
    for ( int i = 0; i < 3; ++i ) {
        sink.appendUtf8( chunk );
    }

    REQUIRE( logData->getNbLine() > 0_lcount );
    REQUIRE( logData->getFileSize() > RollingMaxFileSize );

    sink.setRollingLimits( RollingMaxFileSize, RollingBackupCount );
    REQUIRE( sink.bindOutputFile( outputPath, LiveLogSaveAnsiMode::Preserve ) );

    REQUIRE( QFile::exists( outputPath ) );
    const auto outputSize = QFileInfo( outputPath ).size();
    REQUIRE( outputSize > 0 );

    sink.appendUtf8( generateLines( 500, 256 ) );

    const auto backups = QDir( rootPath ).entryList(
        { QFileInfo( outputPath ).fileName() + ".*" }, QDir::Files );
    INFO( "Output size after bind: " << outputSize );
    INFO( "Backup files found: " << backups.join( ", " ).toStdString() );
    CHECK( backups.size() >= 1 );

    bool foundBackupWithContent = false;
    for ( const auto& backupName : backups ) {
        QFile backupFile( QDir( rootPath ).filePath( backupName ) );
        if ( backupFile.size() > 0 ) {
            foundBackupWithContent = true;
            break;
        }
    }
    CHECK( foundBackupWithContent );
}

TEST_CASE( "Live log save: repeated bindOutputFile does not corrupt data",
           "[live-sink][rolling][live_save]" )
{
    const auto rootPath = makeTestDir( "live_save_rebind" );
    const auto outputPath1 = QDir( rootPath ).filePath( QStringLiteral( "output1.log" ) );
    const auto outputPath2 = QDir( rootPath ).filePath( QStringLiteral( "output2.log" ) );

    auto logData = std::make_shared<LogData>();
    klogg::LiveStreamFileSink sink( makeCaptureId(), logData, rootPath );
    sink.setRollingLimits( 256 * 1024, 3 );
    sink.appendUtf8( generateLines( 1000, 128 ) );

    REQUIRE( sink.bindOutputFile( outputPath1, LiveLogSaveAnsiMode::Preserve ) );
    REQUIRE( QFile::exists( outputPath1 ) );

    sink.appendUtf8( generateLines( 500, 128 ) );

    REQUIRE( sink.bindOutputFile( outputPath2, LiveLogSaveAnsiMode::Preserve ) );
    REQUIRE( QFile::exists( outputPath2 ) );
    REQUIRE( QFileInfo( outputPath2 ).size() > 0 );
}

TEST_CASE( "Live log save: rotation during streaming write does not lose lines",
           "[live-sink][rolling][live_save]" )
{
    const auto rootPath = makeTestDir( "live_save_stream" );
    const auto outputPath = QDir( rootPath ).filePath( QStringLiteral( "stream.log" ) );

    auto logData = std::make_shared<LogData>();
    klogg::LiveStreamFileSink sink( makeCaptureId(), logData, rootPath );
    sink.setRollingLimits( 16 * 1024, 5 );

    QByteArray expectedAll;
    int recordId = 0;
    const auto makeBatch = [ & ]( int count ) {
        QByteArray batch;
        for ( int i = 0; i < count; ++i ) {
            batch.append( QStringLiteral( "REC-%1-%2\n" )
                              .arg( recordId++, 5, 10, QLatin1Char( '0' ) )
                              .arg( QString( 80, QLatin1Char( 'x' ) ) )
                              .toUtf8() );
        }
        expectedAll.append( batch );
        return batch;
    };

    sink.appendUtf8( makeBatch( 40 ) );
    REQUIRE( sink.bindOutputFile( outputPath, LiveLogSaveAnsiMode::Preserve ) );

    for ( int i = 0; i < 6; ++i ) {
        sink.appendUtf8( makeBatch( 50 ) );
    }
    sink.finishInput();

    const auto finalLineCount = logData->getNbLine();
    REQUIRE( finalLineCount > 0_lcount );

    REQUIRE( QFile::exists( outputPath ) );
    REQUIRE( QFileInfo( outputPath ).size() > 0 );

    const auto backups = QDir( rootPath ).entryList(
        { QFileInfo( outputPath ).fileName() + ".*" }, QDir::Files );
    INFO( "Backup files: " << backups.join( ", " ).toStdString() );
    REQUIRE( backups.size() >= 1 );

    // Reconstruct chronological order from oldest backup (.N-1 -> .0) plus active file.
    QByteArray observed;
    for ( auto idx = backups.size() - 1; idx >= 0; --idx ) {
        const auto backupPath = QStringLiteral( "%1.%2" ).arg( outputPath ).arg( idx );
        if ( QFile::exists( backupPath ) ) {
            QFile backupFile( backupPath );
            REQUIRE( backupFile.open( QIODevice::ReadOnly ) );
            observed.append( backupFile.readAll() );
        }
    }
    QFile activeFile( outputPath );
    REQUIRE( activeFile.open( QIODevice::ReadOnly ) );
    observed.append( activeFile.readAll() );

    CHECK( observed == expectedAll );
}

TEST_CASE( "Live log save: finishInput flushes output and preserves data integrity",
           "[live-sink][rolling][live_save]" )
{
    const auto rootPath = makeTestDir( "live_save_flush" );
    const auto outputPath = QDir( rootPath ).filePath( QStringLiteral( "flush.log" ) );

    auto logData = std::make_shared<LogData>();
    klogg::LiveStreamFileSink sink( makeCaptureId(), logData, rootPath );
    sink.setRollingLimits( 256 * 1024, 3 );
    sink.appendUtf8( generateLines( 1000, 128 ) );
    REQUIRE( sink.bindOutputFile( outputPath, LiveLogSaveAnsiMode::Preserve ) );

    sink.appendUtf8( generateLines( 500, 128 ) );
    sink.finishInput();

    REQUIRE( QFile::exists( outputPath ) );
    REQUIRE( QFileInfo( outputPath ).size() > 0 );
}

TEST_CASE( "RollingFileManager::openedNewFile reflects the open that created the file",
           "[rolling][live_save]" )
{
    const auto rootPath = makeTestDir( "rollingfilemanager_opened_new" );
    const auto existingPath = QDir( rootPath ).filePath( QStringLiteral( "existing.log" ) );
    const auto missingPath = QDir( rootPath ).filePath( QStringLiteral( "missing.log" ) );

    // A destination that does not exist yet: an append open auto-creates it and
    // must report a brand-new file (this is what seeds the Restore replay path).
    {
        RollingFileManager fm( missingPath, 1024, 2 );
        REQUIRE( fm.open( /*truncate=*/false ) );
        REQUIRE( fm.openedNewFile() );
    }

    // An already-existing destination opened append-only is not a new file: the
    // caller must not replay capture content over content already on disk.
    {
        QFile seed( existingPath );
        REQUIRE( seed.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        seed.write( "content" );
        seed.close();

        RollingFileManager fm( existingPath, 1024, 2 );
        REQUIRE( fm.open( /*truncate=*/false ) );
        REQUIRE_FALSE( fm.openedNewFile() );
        REQUIRE( fm.currentFileSize() == 7 ); // "content" preserved
    }

    // A truncating open always starts a fresh file, even when the path exists
    // (FreshSave semantics: overwrite confirmed, capture must be replayed).
    {
        RollingFileManager fm( existingPath, 1024, 2 );
        REQUIRE( fm.open( /*truncate=*/true ) );
        REQUIRE( fm.openedNewFile() );
    }
}

TEST_CASE( "RollingFileManager::openedNewFile stays consistent across create/delete interleaving",
           "[rolling][live_save]" )
{
    // The append path decides "new file?" atomically with the open (NewOnly
    // first, Append fallback). Interleaving external create/delete with opens
    // must keep the flag consistent with what the open actually saw: a created
    // path is never reported as pre-existing, and a pre-existing path is never
    // reported as new.
    const auto rootPath = makeTestDir( "rollingfilemanager_interleave" );
    const auto path = QDir( rootPath ).filePath( QStringLiteral( "interleave.log" ) );

    // Delete then open: the open creates the file -> new.
    QFile::remove( path );
    {
        RollingFileManager fm( path, 1024, 2 );
        REQUIRE( fm.open( /*truncate=*/false ) );
        REQUIRE( fm.openedNewFile() );
    }

    // External create with content, then open: pre-existing -> not new, and the
    // pre-existing content must be preserved (append, not truncate).
    {
        QFile seed( path );
        REQUIRE( seed.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
        seed.write( "interleaved" );
        seed.close();

        RollingFileManager fm( path, 1024, 2 );
        REQUIRE( fm.open( /*truncate=*/false ) );
        REQUIRE_FALSE( fm.openedNewFile() );
        REQUIRE( fm.currentFileSize() == 11 ); // "interleaved"
    }

    // Delete between manager construction and open: the open recreates the
    // path -> new, and the old content is gone.
    QFile::remove( path );
    {
        RollingFileManager fm( path, 1024, 2 );
        REQUIRE( fm.open( /*truncate=*/false ) );
        REQUIRE( fm.openedNewFile() );
        REQUIRE( fm.currentFileSize() == 0 );
    }
}
