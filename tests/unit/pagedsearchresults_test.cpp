#include <catch2/catch.hpp>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include "pagedsearchresults.h"

TEST_CASE( "PagedSearchResultSet run-optimizes massive contiguous ranges with zero disk spill",
           "[paged-search-results][large-file-search]" )
{
    klogg::PagedSearchResultSet set;
    constexpr uint64_t TenMillion = 10'000'000ULL;
    set.addRange( 0, TenMillion );

    REQUIRE( set.cardinality() == TenMillion );
    REQUIRE( set.maximum() == TenMillion - 1 );
    CHECK( set.spilledChunkCount() == 0 );
    CHECK( set.spillFileNameForTesting().isEmpty() );
    // Run-length optimization compresses 10M contiguous lines to a few KiB.
    CHECK( set.residentBytes() < 64 * 1024 );

    uint64_t selected = 0;
    REQUIRE( set.select( 0, &selected ) );
    CHECK( selected == 0 );
    REQUIRE( set.select( TenMillion - 1, &selected ) );
    CHECK( selected == TenMillion - 1 );
    CHECK( set.rank( 5'000'000ULL ) == 5'000'001ULL );
}

TEST_CASE( "PagedSearchResultSet handles 64-bit line numbers beyond 2^32 accurately",
           "[paged-search-results][large-file-search]" )
{
    klogg::PagedSearchResultSet set;
    constexpr uint64_t LineA = 10ULL;
    constexpr uint64_t LineB = 4'294'967'296ULL + 77ULL;
    constexpr uint64_t LineC = 8'440'000'000ULL;

    set.add( LineA );
    set.add( LineB );
    set.add( LineC );
    set.runOptimize();

    REQUIRE( set.cardinality() == 3 );
    REQUIRE( set.maximum() == LineC );
    CHECK( set.contains( LineA ) );
    CHECK( set.contains( LineB ) );
    CHECK( set.contains( LineC ) );
    CHECK_FALSE( set.contains( LineC - 1 ) );

    CHECK( set.rank( LineA ) == 1 );
    CHECK( set.rank( LineB ) == 2 );
    CHECK( set.rank( LineC ) == 3 );

    uint64_t elem = 0;
    REQUIRE( set.select( 0, &elem ) );
    CHECK( elem == LineA );
    REQUIRE( set.select( 1, &elem ) );
    CHECK( elem == LineB );
    REQUIRE( set.select( 2, &elem ) );
    CHECK( elem == LineC );
    CHECK_FALSE( set.select( 3, &elem ) );

    std::vector<uint64_t> iterated;
    for ( const auto v : set ) {
        iterated.push_back( v );
    }
    REQUIRE( iterated == std::vector<uint64_t>{ LineA, LineB, LineC } );
}

TEST_CASE( "PagedSearchResultSet spills cold incompressible chunks under budget without data loss",
           "[paged-search-results][large-file-search]" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    klogg::PagedSearchResultSet::Options opts;
    opts.memoryBudget = 16 * 1024; // 16 KiB tight budget to force LRU spill across chunks
    opts.temporaryDirectory = tempDir.path();

    QString spillPath;
    {
        klogg::PagedSearchResultSet set( opts );
        constexpr uint64_t ChunkSpan = klogg::PagedSearchResultSet::ChunkSpan;
        constexpr uint64_t NumChunks = 6;
        constexpr uint64_t LinesPerChunk = 8000; // alternating bits -> incompressible

        for ( uint64_t c = 0; c < NumChunks; ++c ) {
            const uint64_t base = c * ChunkSpan;
            for ( uint64_t i = 0; i < LinesPerChunk; ++i ) {
                set.add( base + i * 2 );
            }
        }
        set.runOptimize();

        REQUIRE( set.cardinality() == NumChunks * LinesPerChunk );
        REQUIRE( set.spilledChunkCount() > 0 );
        REQUIRE( set.residentBytes() <= opts.memoryBudget );
        spillPath = set.spillFileNameForTesting();
        REQUIRE_FALSE( spillPath.isEmpty() );
        REQUIRE( QFile::exists( spillPath ) );

        // Copy-on-write snapshot shares chunks without losing spilled data.
        const klogg::PagedSearchResultSet snapshot = set;
        REQUIRE( snapshot == set );
        REQUIRE( snapshot.isSubset( set ) );

        // Verify random contains, rank, select across both spilled and resident chunks.
        for ( uint64_t c = 0; c < NumChunks; ++c ) {
            const uint64_t base = c * ChunkSpan;
            CHECK( snapshot.contains( base ) );
            CHECK_FALSE( snapshot.contains( base + 1 ) );
            CHECK( snapshot.contains( base + ( LinesPerChunk - 1 ) * 2 ) );
            CHECK( snapshot.rank( base ) == c * LinesPerChunk + 1 );
            uint64_t out = 0;
            REQUIRE( snapshot.select( c * LinesPerChunk + 123, &out ) );
            CHECK( out == base + 123 * 2 );
        }

        // Full iteration over spilled chunks produces every single value in order.
        uint64_t count = 0;
        uint64_t prev = 0;
        for ( const auto value : snapshot ) {
            if ( count > 0 ) {
                REQUIRE( value > prev );
            }
            prev = value;
            ++count;
        }
        REQUIRE( count == NumChunks * LinesPerChunk );

        // Duplicate writes across every spilled chunk must keep resident memory bounded.
        for ( uint64_t c = 0; c < NumChunks; ++c ) {
            CHECK_FALSE( set.addChecked( c * ChunkSpan ) );
            CHECK( set.residentBytes() <= opts.memoryBudget );
        }

        // Union with another set preserves all elements.
        klogg::PagedSearchResultSet extra;
        extra.add( 1 );
        extra.add( 3 * ChunkSpan + 1 );
        const auto merged = snapshot | extra;
        REQUIRE( merged.cardinality() == NumChunks * LinesPerChunk + 2 );
        CHECK( merged.contains( 1 ) );
        CHECK( merged.contains( 3 * ChunkSpan + 1 ) );
        CHECK( snapshot.isSubset( merged ) );
        CHECK_FALSE( merged.isSubset( snapshot ) );

        // Create an equal set with a distinct Impl so operator== exercises
        // chunk-by-chunk reload and eviction rather than the Impl-identity shortcut.
        klogg::PagedSearchResultSet distinctEqual = snapshot;
        constexpr uint64_t AbsentLine = ( NumChunks + 1 ) * ChunkSpan + 7;
        REQUIRE( distinctEqual.addChecked( AbsentLine ) );
        REQUIRE( distinctEqual.removeChecked( AbsentLine ) );
        REQUIRE( distinctEqual.spilledChunkCount() > 0 );
        REQUIRE( snapshot == distinctEqual );

        // Concurrent readers calling select/contains/isSubset/operator== while
        // chunks evict and reload must stay race-free and consistent.
        std::atomic<bool> ok{ true };
        std::vector<std::thread> readers;
        readers.reserve( 4 );
        for ( uint64_t worker = 0; worker < 4; ++worker ) {
            readers.emplace_back( [ &snapshot, &distinctEqual, &merged, &ok, worker ]() {
                for ( uint64_t iter = 0; iter < 16; ++iter ) {
                    const uint64_t chunk = ( worker + iter ) % NumChunks;
                    uint64_t out = 0;
                    if ( !snapshot.select( chunk * LinesPerChunk + 17, &out )
                         || out != chunk * ChunkSpan + 17 * 2 ) {
                        ok.store( false, std::memory_order_relaxed );
                    }
                    if ( !snapshot.isSubset( merged ) || merged.isSubset( snapshot )
                         || !( snapshot == distinctEqual ) ) {
                        ok.store( false, std::memory_order_relaxed );
                    }
                }
            } );
        }
        for ( auto& thread : readers ) {
            thread.join();
        }
        CHECK( ok.load( std::memory_order_relaxed ) );
    }

    // Spill file is cleaned up automatically when the last handle drops.
    CHECK_FALSE( QFile::exists( spillPath ) );
    CHECK( QDir( tempDir.path() ).entryList( QDir::Files ).isEmpty() );
}
