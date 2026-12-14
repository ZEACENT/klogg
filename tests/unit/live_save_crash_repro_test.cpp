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

// Regression test verifying that saving a live log with rolling file splitting
// followed by continued streaming across multiple rotations never throws or
// crashes.

#include <catch2/catch.hpp>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

#include <limits>
#include <memory>

#include "livestreamfilesink.h"
#include "logdata.h"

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

// iOS-syslog-style line with ANSI color escapes, ~300 bytes.
QByteArray makeAnsiLine( int index )
{
    QByteArray line;
    line.reserve( 320 );
    line.append( "\x1b[90m2026-06-28 17:42:0" );
    line.append( QByteArray::number( index % 10 ) );
    line.append( "Z device\x1b[0m " );
    const char* colors[] = { "\x1b[31m", "\x1b[33m", "\x1b[32m", "\x1b[36m", "\x1b[0m" };
    line.append( colors[ index % 5 ] );
    line.append( "App[" + QByteArray::number( 1000 + index % 500 ) + "]: " );
    line.append( "streaming payload segment " );
    line.append( QByteArray::number( index ) );
    line.append( " " );
    line.append( QByteArray( 200, 'x' ) );
    line.append( "\x1b[0m\n" );
    return line;
}

QByteArray makeChunk( int lineStart, int lineCount )
{
    QByteArray chunk;
    chunk.reserve( lineCount * 340 );
    for ( int i = 0; i < lineCount; ++i ) {
        chunk.append( makeAnsiLine( lineStart + i ) );
    }
    return chunk;
}
} // namespace

TEST_CASE( "LiveStreamFileSink: save with file splitting then stream past rolling limit does not crash",
           "[live-sink][live_save][live_crash]" )
{
    constexpr qint64 RollingMaxBytes = 1 * 1024 * 1024;
    constexpr int RollingBackups = 3;

    auto log = std::make_shared<LogData>();
    klogg::LiveStreamFileSink sink( QUuid::createUuid().toString( QUuid::WithoutBraces ), log );
    sink.setRollingLimits( RollingMaxBytes, RollingBackups );

    // Feed just under the rolling limit before saving so rotation triggers
    // during post-save streaming.
    int lineIndex = 0;
    constexpr int LinesPerChunk = 200;
    constexpr qint64 TargetBytes = 768 * 1024;
    qint64 fed = 0;
    while ( fed < TargetBytes ) {
        const auto chunk = makeChunk( lineIndex, LinesPerChunk );
        lineIndex += LinesPerChunk;
        fed += chunk.size();
        sink.appendUtf8( chunk );
    }

    const auto linesAtSave = log->getNbLine().get();
    REQUIRE( linesAtSave > 0 );
    REQUIRE( log->getFileSize() >= TargetBytes );
    REQUIRE( log->getFileSize() < RollingMaxBytes );

    const auto dir = makeTestDir( "live_crash_repro" );
    const auto outputPath = QDir( dir ).filePath( QStringLiteral( "iphone.log" ) );

    REQUIRE( sink.bindOutputFile( outputPath, LiveLogSaveAnsiMode::Strip ) );
    REQUIRE( QFile::exists( outputPath ) );

    bool threw = false;
    std::string what;
    bool observedRotation = false;
    qint64 observedMin = std::numeric_limits<qint64>::max();

    for ( int step = 0; step < 60; ++step ) {
        const auto before = static_cast<qint64>( log->getNbLine().get() );
        try {
            sink.appendUtf8( makeChunk( lineIndex, LinesPerChunk / 2 ) );
            lineIndex += LinesPerChunk / 2;
        } catch ( const std::exception& e ) {
            threw = true;
            what = e.what();
            break;
        }
        const auto after = static_cast<qint64>( log->getNbLine().get() );
        observedMin = std::min( observedMin, after );
        if ( after < before ) {
            observedRotation = true;
        }
    }

    INFO( "post-save streaming threw: " << ( threw ? what : std::string( "no" ) ) );
    REQUIRE_FALSE( threw );
    REQUIRE( observedRotation );
    REQUIRE( observedMin < static_cast<qint64>( linesAtSave ) );

    const auto backups = QDir( dir ).entryList(
        { QFileInfo( outputPath ).fileName() + QStringLiteral( ".*" ) }, QDir::Files );
    CHECK( backups.size() >= 1 );
}
