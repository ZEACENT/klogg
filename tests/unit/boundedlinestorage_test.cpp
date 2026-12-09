#include <catch2/catch.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <variant>

#include <QByteArray>
#include <QFile>
#include <QTemporaryDir>
#include <QTextCodec>

#include "boundedlinestorage.h"
#include "logdata.h"
#include "logdataworker.h"
#include "test_utils.h"

namespace {
klogg::BoundedLinePositionStorage::ByteReader memoryReader( const QByteArray& buffer )
{
    return [ &buffer ]( qint64 offset, char* dst, qint64 maxLength ) -> qint64 {
        if ( offset < 0 || offset >= buffer.size() || maxLength <= 0 ) {
            return 0;
        }
        const auto available = std::min<qint64>( maxLength, buffer.size() - offset );
        std::memcpy( dst, buffer.constData() + offset, static_cast<size_t>( available ) );
        return available;
    };
}

void writeFileBytes( const QString& path, const QByteArray& bytes,
                     QIODevice::OpenMode mode = QIODevice::WriteOnly | QIODevice::Truncate )
{
    QFile file( path );
    REQUIRE( file.open( mode ) );
    REQUIRE( file.write( bytes ) == bytes.size() );
}
} // namespace

TEST_CASE( "BoundedLinePositionStorage caps memory via adaptive stride decimation",
           "[bounded-line-storage][large-file-index]" )
{
    constexpr size_t BudgetBytes = 512; // 64 checkpoints max
    klogg::BoundedLinePositionStorage storage( BudgetBytes );

    QByteArray payload;
    payload.reserve( 200000 );
    std::vector<qint64> expectedEnds;
    constexpr uint64_t TotalLines = 12000;
    expectedEnds.reserve( TotalLines );

    for ( uint64_t line = 0; line < TotalLines; ++line ) {
        const QByteArray text = "row-" + QByteArray::number( static_cast<qulonglong>( line ) ) + "\n";
        payload.append( text );
        expectedEnds.push_back( payload.size() );
        storage.append( OffsetInFile( payload.size() ) );
        REQUIRE( storage.allocatedSize() <= BudgetBytes );
    }

    REQUIRE( storage.isSparse() );
    REQUIRE( storage.stride() > 1 );
    REQUIRE( storage.size() == LinesCount( TotalLines ) );
    REQUIRE( storage.allocatedSize() <= BudgetBytes );

    const auto reader = memoryReader( payload );
    const EncodingParameters utf8Params{ QTextCodec::codecForName( "UTF-8" ) };

    for ( uint64_t idx : { uint64_t{ 0 }, uint64_t{ 1 }, uint64_t{ 63 }, uint64_t{ 64 },
                           uint64_t{ 127 }, uint64_t{ 511 }, uint64_t{ 4097 },
                           TotalLines / 2, TotalLines - 2, TotalLines - 1 } ) {
        CHECK( storage.at( LineNumber( idx ), reader, utf8Params ).get() == expectedEnds[ idx ] );
    }

    const auto middleRange = storage.range( 3000_lnum, 250_lcount, reader, utf8Params );
    REQUIRE( middleRange.size() == 250 );
    for ( size_t i = 0; i < middleRange.size(); ++i ) {
        CHECK( middleRange[ i ].get() == expectedEnds[ 3000 + i ] );
    }

    // Verify large range exceeding the LRU window cache limit resolves accurately.
    const auto wideRange = storage.range( 100_lnum, 3000_lcount, reader, utf8Params );
    REQUIRE( wideRange.size() == 3000 );
    for ( size_t i = 0; i < wideRange.size(); ++i ) {
        CHECK( wideRange[ i ].get() == expectedEnds[ 100 + i ] );
    }
}

TEST_CASE( "BoundedLinePositionStorage resolves UTF-16LE multi-byte newlines in sparse mode",
           "[bounded-line-storage][large-file-index]" )
{
    constexpr size_t BudgetBytes = 256;
    klogg::BoundedLinePositionStorage storage( BudgetBytes );

    QTextCodec* codec = QTextCodec::codecForName( "UTF-16LE" );
    REQUIRE( codec != nullptr );
    const EncodingParameters params( codec );
    REQUIRE( params.lineFeedWidth == 2 );

    QByteArray payload;
    std::vector<qint64> expectedEnds;
    constexpr uint64_t TotalLines = 1500;
    for ( uint64_t line = 0; line < TotalLines; ++line ) {
        const QString text = QStringLiteral( "utf16-line-%1\n" ).arg( line );
        // Encode raw UTF-16LE code units without repeating BOM per line.
        QByteArray encoded;
        encoded.reserve( text.size() * 2 );
        for ( const QChar ch : text ) {
            const uint16_t u = ch.unicode();
            encoded.append( static_cast<char>( u & 0xFFu ) );
            encoded.append( static_cast<char>( ( u >> 8u ) & 0xFFu ) );
        }
        payload.append( encoded );
        expectedEnds.push_back( payload.size() );
        storage.append( OffsetInFile( payload.size() ) );
    }

    REQUIRE( storage.isSparse() );
    REQUIRE( storage.allocatedSize() <= BudgetBytes );

    const auto reader = memoryReader( payload );
    for ( uint64_t idx : { uint64_t{ 0 }, uint64_t{ 17 }, uint64_t{ 777 }, TotalLines - 1 } ) {
        CHECK( storage.at( LineNumber( idx ), reader, params ).get() == expectedEnds[ idx ] );
    }
    const auto slice = storage.range( 700_lnum, 120_lcount, reader, params );
    REQUIRE( slice.size() == 120 );
    for ( size_t i = 0; i < slice.size(); ++i ) {
        CHECK( slice[ i ].get() == expectedEnds[ 700 + i ] );
    }
}

TEST_CASE( "FullIndexOperation and PartialIndexOperation work seamlessly in sparse file-backed mode",
           "[bounded-line-storage][large-file-index][indexedcontent]" )
{
    QTemporaryDir temporary;
    REQUIRE( temporary.isValid() );
    const auto path = temporary.filePath( "sparse-indexed.log" );

    QByteArray initialBytes;
    constexpr uint64_t InitialLines = 5000;
    for ( uint64_t i = 0; i < InitialLines; ++i ) {
        initialBytes.append( "entry-" + QByteArray::number( static_cast<qulonglong>( i ) ) + "\n" );
    }
    initialBytes.append( "unterminated-tail" );
    writeFileBytes( path, initialBytes );

    IndexingSettings settings = IndexingSettings::capture();
    settings.lineIndexMemoryBudget = 512;

    auto data = std::make_shared<IndexingData>();
    AtomicFlag interrupted;
    interrupted.clear();
    {
        FullIndexOperation full( path, data, interrupted, QTextCodec::codecForName( "UTF-8" ),
                                 settings );
        REQUIRE( std::get<bool>( full.run() ) );
    }

    const auto first = IndexingData::ConstAccessor{ data.get() }.getContentSnapshot();
    REQUIRE( first );
    CHECK( first->isFileBacked() );
    CHECK( first->isSparseLineIndex() );
    CHECK( first->spillFileNamesForTesting().isEmpty() );
    CHECK( first->residentBytes() <= settings.lineIndexMemoryBudget );
    CHECK( first->lineCount() == LinesCount( InitialLines + 1 ) );

    const auto readLineText = []( const IndexedContentSnapshot::Ptr& snap, LineNumber line ) {
        const qint64 start = line == 0_lnum ? 0 : snap->lineEnd( line - 1_lcount ).get();
        const qint64 end = std::min<qint64>( snap->lineEnd( line ).get(), snap->byteSize() );
        return snap->readBytes( start, end - start );
    };

    CHECK( readLineText( first, 0_lnum ) == "entry-0\n" );
    CHECK( readLineText( first, 2500_lnum ) == "entry-2500\n" );
    CHECK( readLineText( first, LineNumber( InitialLines - 1 ) ) == "entry-4999\n" );
    CHECK( readLineText( first, LineNumber( InitialLines ) ) == "unterminated-tail" );

    // Append more lines and run PartialIndexOperation.
    QByteArray appended = "-completed\n";
    for ( uint64_t i = 0; i < 1000; ++i ) {
        appended.append( "extra-" + QByteArray::number( static_cast<qulonglong>( i ) ) + "\n" );
    }
    writeFileBytes( path, appended, QIODevice::WriteOnly | QIODevice::Append );
    {
        PartialIndexOperation partial( path, data, interrupted, settings );
        REQUIRE( std::get<bool>( partial.run() ) );
    }

    const auto second = IndexingData::ConstAccessor{ data.get() }.getContentSnapshot();
    REQUIRE( second );
    CHECK( second->incarnation() == first->incarnation() );
    CHECK( second->spillFileNamesForTesting().isEmpty() );
    CHECK( second->residentBytes() <= settings.lineIndexMemoryBudget );
    CHECK( second->lineCount() == LinesCount( InitialLines + 1 + 1000 ) );
    CHECK( readLineText( second, LineNumber( InitialLines ) ) == "unterminated-tail-completed\n" );
    CHECK( readLineText( second, LineNumber( InitialLines + 1000 ) ) == "extra-999\n" );
    // Old snapshot keeps its frozen cutoff.
    CHECK( readLineText( first, LineNumber( InitialLines ) ) == "unterminated-tail" );

    // POSIX rename/unlink logrotate: acquired handle remains readable.
    REQUIRE( QFile::remove( path ) );
    CHECK( readLineText( second, LineNumber( InitialLines + 500 ) ) == "extra-499\n" );
}
