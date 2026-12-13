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
#include <QSaveFile>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <memory>
#include <thread>

#include "ansicolorprocessor.h"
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
    while ( !filtered.isSearchComplete() && deadline.elapsed() < 5000 ) {
        QCoreApplication::processEvents();
        std::this_thread::yield();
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
