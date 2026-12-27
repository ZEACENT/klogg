/*
 * Copyright (C) 2021 Anton Filimonov and other contributors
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

#include <algorithm>
#include <set>
#include <string>

#include "configuration.h"
#include "containers.h"
#include "cpu_info.h"
#include "hsregularexpression.h"
#include "matchercache.h"
#include "regularexpression.h"
#include "test_utils.h"

TEST_CASE( "Prepared search matchers retain their backend across preference changes",
           "[patternmatcher][matcher-backend]" )
{
    ScopedRegexpEngine engine( RegexpEngine::QRegularExpression );
    RegularExpressionPattern pattern{ QStringLiteral( "ERROR" ) };
    SECTION( "single pattern" ) {}
    SECTION( "inverse pattern" ) { pattern.isExclude = true; }
    SECTION( "boolean operands" ) {
        pattern.pattern = QStringLiteral( "\"ERROR\" | \"WARN\"" );
        pattern.isBoolean = true;
    }
    RegularExpression expression{ pattern };
    REQUIRE( expression.isValid() );
    Configuration::get().setRegexpEnging( RegexpEngine::Vectorscan );
    const auto matcher = expression.createMatcher();
    CHECK( matcher->hasMatch( "ERROR: operation failed" ) == !pattern.isExclude );
    CHECK( matcher->hasMatch( "ordinary data" ) == pattern.isExclude );
    CHECK_FALSE( matcher->hasBufferScan() );
}

SCENARIO( "Pattern matcher in boolean mode", "[patternmatcher]" )
{
    std::string_view matchLine = "\"This\" is matching pattern";

    WHEN( "Using single pattern" )
    {
        RegularExpression expression(
            RegularExpressionPattern( "\"matching\"", false, false, true, true ) );
        const auto matcher = expression.createMatcher();
        REQUIRE( matcher->hasMatch( matchLine ) );
    }

    WHEN( "Using complex pattern" )
    {
        RegularExpression expression(
            RegularExpressionPattern( "\"not_match\" | \"match\"", false, false, true, true ) );
        const auto matcher = expression.createMatcher();
        REQUIRE( matcher->hasMatch( matchLine ) );
    }

    WHEN( "Using complex pattern with ()" )
    {
        RegularExpression expression( RegularExpressionPattern(
            "(\"not_match\" | \"match\") & !(\"pattern\")", false, false, true, false ) );
        const auto matcher = expression.createMatcher();
        REQUIRE_FALSE( matcher->hasMatch( matchLine ) );
    }

    WHEN( "Using pattern with escaped quotes" )
    {
        RegularExpression expression(
            RegularExpressionPattern( "\"\\\"This\\\"\"", false, false, true, false ) );
        const auto matcher = expression.createMatcher();
        REQUIRE( matcher->hasMatch( matchLine ) );
    }

    WHEN( "Using pattern with not matched quotes" )
    {
        RegularExpression expression(
            RegularExpressionPattern( "\"not_match\" | \"match", false, false, true, false ) );

        REQUIRE_FALSE( expression.isValid() );
    }

    WHEN( "Using an operand that ends in a backslash (escaped form)" )
    {
        // The wrapped/escaped form of operand C:\Users\ is "C:\\Users\\". The
        // parser must count the backslash run before the closing quote: an even
        // run means a real boundary, so this operand must parse and match the
        // literal path. A naive single-char lookback would see the '\'
        // immediately before the closer and reject it as unmatched.
        RegularExpression expression(
            RegularExpressionPattern( "\"C:\\\\Users\\\\\"", false, false, true, true ) );
        REQUIRE( expression.isValid() );

        const auto matcher = expression.createMatcher();
        REQUIRE( matcher->hasMatch( "path C:\\Users\\" ) );
        REQUIRE_FALSE( matcher->hasMatch( "path C:\\Users" ) );
    }

    WHEN( "Using a boolean OR where the first operand ends in a backslash" )
    {
        // Exercises boundary counting across operands: the parser must close the
        // first operand at the even-run closer, then parse the second normally.
        RegularExpression expression( RegularExpressionPattern(
            "\"C:\\\\Users\\\\\" or \"error\"", false, false, true, true ) );
        REQUIRE( expression.isValid() );

        const auto matcher = expression.createMatcher();
        REQUIRE( matcher->hasMatch( "path C:\\Users\\" ) );
        REQUIRE( matcher->hasMatch( "an error here" ) );
        REQUIRE_FALSE( matcher->hasMatch( "nothing relevant" ) );
    }
}

TEST_CASE( "Block scan matches per-line scan results", "[patternmatcher]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    // Simple plaintext pattern to search for.
    RegularExpression expression(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    REQUIRE( expression.isValid() );
    const auto matcher = expression.createMatcher();

    // Build a multi-line buffer with a mix of matching and non-matching lines.
    const std::vector<std::string> lines = {
        "INFO: system started",
        "ERROR: disk full",
        "WARN: low memory",
        "ERROR: timeout reached",
        "DEBUG: checkpoint",
        "INFO: recovery complete",
        "ERROR: connection refused",
    };

    // Build a contiguous buffer with newline-separated lines and endOfLines offsets.
    std::string buffer;
    klogg::vector<qint64> endOfLines;
    for ( const auto& line : lines ) {
        buffer += line;
        buffer += '\n';
        endOfLines.push_back( static_cast<qint64>( buffer.size() ) );
    }

    // Per-line scan: run hasMatch on each line individually.
    std::set<size_t> perLineMatches;
    for ( size_t i = 0; i < lines.size(); ++i ) {
        if ( matcher->hasMatch( std::string_view{ lines[ i ] } ) ) {
            perLineMatches.insert( i );
        }
    }

    // Verify that the per-line scan found the expected lines.
    REQUIRE( perLineMatches.count( 1 ) == 1 ); // "ERROR: disk full"
    REQUIRE( perLineMatches.count( 3 ) == 1 ); // "ERROR: timeout reached"
    REQUIRE( perLineMatches.count( 6 ) == 1 ); // "ERROR: connection refused"
    REQUIRE( perLineMatches.size() == 3 );

    // Block scan: if available, it should produce identical results.
    klogg::vector<uint64_t> blockMatches;
    const bool blockScanPerformed = matcher->scanBuffer(
        buffer.data(), static_cast<unsigned int>( buffer.size() ), endOfLines, blockMatches );

    if ( matcher->hasBufferScan() ) {
        REQUIRE( blockScanPerformed );

        std::set<size_t> blockMatchSet;
        for ( const auto idx : blockMatches ) {
            blockMatchSet.insert( static_cast<size_t>( idx ) );
        }
        REQUIRE( blockMatchSet == perLineMatches );
    }
    else {
        // Without vectorscan, scanBuffer should return false.
        REQUIRE_FALSE( blockScanPerformed );
    }
}

TEST_CASE( "Block scan matches per-line scan for complex patterns", "[patternmatcher]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );
    // hasBufferScan() is true on PATTERN CAPABILITY (vectorscan + single +
    // non-boolean + non-inverse), independent of the useBlockScan toggle, so the
    // scanBuffer parity below is exercised for any eligible pattern. The toggle
    // only gates the higher-level fast paths (filterLines / folder scanFile).
    config.setUseBlockScan( true );
    // Block scan requires vectorscan; on a KLOGG_USE_VECTORSCAN=OFF build there
    // is nothing to parity-check, so pass vacuously instead of failing.
    if ( config.regexpEngine() != RegexpEngine::Vectorscan ) {
        return;
    }

    // A corpus with varied line shapes: field alternation, numbers, paths,
    // quotes, an optional nested group, and a blank line.
    const std::vector<std::string> lines = {
        "level=INFO component=auth msg=\"ok\" path=/api/v1/task/123 shard=4",
        "level=ERROR component=auth msg=\"timeout\" path=/api/v1/job/7 shard=2 retry=false",
        "level=WARN component=storage msg=\"failed\" path=/api/v1/task/999 shard=12",
        "ordinary payload with no fields at all",
        "level=ERROR component=scheduler msg=\"exception\" path=/api/v1/job/3 shard=0 retry=false",
        "level=DEBUG component=parser msg=\"peer reset during remote link handover\" path=/api/v1/node/55 shard=9",
        "level=INFO component=crawler req=AABBCCDDEEFF0011 session=11223344 msg=\"ok\"",
        "short",
        "level=WARN component=replication msg=\"timeout\" path=/api/v1/task/2 shard=15",
        "",
    };

    // Contiguous buffer + endOfLines (byte offset one past each newline).
    std::string buffer;
    klogg::vector<qint64> endOfLines;
    for ( const auto& line : lines ) {
        buffer += line;
        buffer += '\n';
        endOfLines.push_back( static_cast<qint64>( buffer.size() ) );
    }

    const std::vector<QString> patterns = {
        QStringLiteral( "ERROR" ), // baseline literal
        QStringLiteral( "(ERROR|WARN)" ), // alternation
        QStringLiteral( "level=(ERROR|WARN)" ), // anchored alternation
        QStringLiteral( "component=(auth|scheduler|replication|storage|parser|crawler)" ),
        QStringLiteral( "shard=[0-9]{1,2}" ), // bounded repetition
        QStringLiteral( "req=[A-F0-9]{16}( session=([A-F0-9]{8}|[A-F0-9]{16}))?" ), // optional group
        QStringLiteral( "level=(ERROR|WARN).*msg=\\\"(timeout|failed|exception).*\\\""
                        ".*path=/api/v1/(task|job)/[0-9]{1,4}.*shard=[0-9]{1,2} retry=false" ),
        // Line anchors: a whole-buffer scan must compile with HS_FLAG_MULTILINE so
        // ^ / $ match each line boundary, otherwise block scan only matches at the
        // buffer edges and silently undercounts vs per-line.
        QStringLiteral( "^level=ERROR" ),
        QStringLiteral( "retry=false$" ),
    };

    for ( const auto& pattern : patterns ) {
        RegularExpression expression(
            RegularExpressionPattern( pattern, true, false, false, false ) );
        REQUIRE( expression.isValid() );
        const auto matcher = expression.createMatcher();
        REQUIRE( matcher->hasBufferScan() );

        std::set<size_t> perLineMatches;
        for ( size_t i = 0; i < lines.size(); ++i ) {
            if ( matcher->hasMatch( std::string_view{ lines[ i ] } ) ) {
                perLineMatches.insert( i );
            }
        }

        klogg::vector<uint64_t> blockMatches;
        REQUIRE( matcher->scanBuffer( buffer.data(), static_cast<unsigned int>( buffer.size() ),
                                      endOfLines, blockMatches ) );
        // Output contract: matched line indices are strictly ascending -- sorted
        // and deduped by construction (guards the occupancy-vector dedup).
        for ( size_t k = 1; k < blockMatches.size(); ++k ) {
            INFO( "pattern: " << pattern.toStdString() << " | blockMatches[" << k
                              << "]=" << blockMatches[ k ] << " <= [" << ( k - 1 )
                              << "]=" << blockMatches[ k - 1 ] );
            REQUIRE( blockMatches[ k ] > blockMatches[ k - 1 ] );
        }
        std::set<size_t> blockMatchSet;
        for ( const auto idx : blockMatches ) {
            blockMatchSet.insert( static_cast<size_t>( idx ) );
        }
        INFO( "pattern: " << pattern.toStdString() << " | perLine=" << perLineMatches.size()
                          << " block=" << blockMatchSet.size() );
        REQUIRE( blockMatchSet == perLineMatches );
    }
}

TEST_CASE( "Block scan dedups multi-match lines and attributes an unterminated final line",
           "[patternmatcher]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );
    config.setUseBlockScan( true );
    if ( config.regexpEngine() != RegexpEngine::Vectorscan ) {
        return; // block scan requires vectorscan
    }

    SECTION( "multiple matches in one line collapse to a single line index" )
    {
        // "aaa" matches twice in line 0 -- both callbacks must map to line 0 and
        // dedup to one entry; line 1 does not match.
        const std::vector<std::string> lines = { "aaa bbb aaa", "ccc" };
        std::string buffer;
        klogg::vector<qint64> endOfLines;
        for ( const auto& line : lines ) {
            buffer += line;
            buffer += '\n';
            endOfLines.push_back( static_cast<qint64>( buffer.size() ) );
        }

        RegularExpression expression( RegularExpressionPattern( QStringLiteral( "aaa" ), true, false,
                                                                false, false ) );
        const auto matcher = expression.createMatcher();

        std::set<size_t> perLine;
        for ( size_t i = 0; i < lines.size(); ++i ) {
            if ( matcher->hasMatch( std::string_view{ lines[ i ] } ) ) {
                perLine.insert( i );
            }
        }

        klogg::vector<uint64_t> blockMatches;
        REQUIRE( matcher->scanBuffer( buffer.data(), static_cast<unsigned int>( buffer.size() ),
                                      endOfLines, blockMatches ) );
        REQUIRE( blockMatches.size() == 1 );
        REQUIRE( blockMatches[ 0 ] == 0 );
        std::set<size_t> blockSet;
        for ( const auto idx : blockMatches ) {
            blockSet.insert( static_cast<size_t>( idx ) );
        }
        REQUIRE( blockSet == perLine );
    }

    SECTION( "an unterminated final line is attributed via the size sentinel" )
    {
        // Last line has no trailing newline; endOfLines.back() == buffer.size()
        // acts as the sentinel (mirrors single-file's fake-LF index entry and
        // folder's appended sentinel), so the last line still maps correctly.
        const std::vector<std::string> lines = { "error one", "error two", "error three no newline" };
        std::string buffer;
        klogg::vector<qint64> endOfLines;
        for ( size_t i = 0; i < lines.size(); ++i ) {
            buffer += lines[ i ];
            if ( i + 1 < lines.size() ) {
                buffer += '\n';
            }
            endOfLines.push_back( static_cast<qint64>( buffer.size() ) );
        }

        RegularExpression expression( RegularExpressionPattern( QStringLiteral( "error" ), true, false,
                                                                false, false ) );
        const auto matcher = expression.createMatcher();

        std::set<size_t> perLine;
        for ( size_t i = 0; i < lines.size(); ++i ) {
            if ( matcher->hasMatch( std::string_view{ lines[ i ] } ) ) {
                perLine.insert( i );
            }
        }
        REQUIRE( perLine.size() == 3 );

        klogg::vector<uint64_t> blockMatches;
        REQUIRE( matcher->scanBuffer( buffer.data(), static_cast<unsigned int>( buffer.size() ),
                                      endOfLines, blockMatches ) );
        REQUIRE( blockMatches.size() == 3 );
        REQUIRE( blockMatches[ 2 ] == 2 ); // the unterminated final line
        std::set<size_t> blockSet;
        for ( const auto idx : blockMatches ) {
            blockSet.insert( static_cast<size_t>( idx ) );
        }
        REQUIRE( blockSet == perLine );
    }
}

TEST_CASE( "Block scan falls back when Vectorscan is unavailable", "[patternmatcher]" )
{
    // Force the Qt regex engine, which does not support block scanning.
    ScopedRegexpEngine scopedEngine( RegexpEngine::QRegularExpression );

    RegularExpression expression(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    REQUIRE( expression.isValid() );
    const auto matcher = expression.createMatcher();

    REQUIRE_FALSE( matcher->hasBufferScan() );

    // scanBuffer should return false when the engine lacks block scan support.
    std::string buffer = "ERROR: something\nINFO: ok\n";
    klogg::vector<qint64> endOfLines = { 17, 26 };
    klogg::vector<uint64_t> matchedIndices;

    const bool result = matcher->scanBuffer( buffer.data(),
                                              static_cast<unsigned int>( buffer.size() ),
                                              endOfLines, matchedIndices );
    REQUIRE_FALSE( result );
    REQUIRE( matchedIndices.empty() );

    // Per-line hasMatch still works correctly as the fallback.
    REQUIRE( matcher->hasMatch( std::string_view{ "ERROR: something" } ) );
    REQUIRE_FALSE( matcher->hasMatch( std::string_view{ "INFO: ok" } ) );
}

// --- MatcherCache tests ---

TEST_CASE( "MatcherCache returns reusable matchers for the same expression",
           "[matchercache]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    auto expression = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    REQUIRE( expression->isValid() );

    MatcherCache cache;

    // First access: no cached matchers, should create new ones.
    auto m1 = cache.acquire( expression );
    REQUIRE( m1 != nullptr );
    REQUIRE( m1->hasMatch( std::string_view{ "ERROR: crash" } ) );
    REQUIRE_FALSE( m1->hasMatch( std::string_view{ "INFO: ok" } ) );

    // Return the matcher to the pool.
    cache.release( std::move( m1 ) );

    // Second access: should reuse the returned matcher (no new creation).
    auto m2 = cache.acquire( expression );
    REQUIRE( m2 != nullptr );
    REQUIRE( m2->hasMatch( std::string_view{ "ERROR: crash" } ) );
    REQUIRE_FALSE( m2->hasMatch( std::string_view{ "INFO: ok" } ) );
}

TEST_CASE( "MatcherCache evicts matchers when expression changes",
           "[matchercache]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    auto expr1 = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    auto expr2 = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "WARN" ), true, false, false, true ) );
    REQUIRE( expr1->isValid() );
    REQUIRE( expr2->isValid() );

    MatcherCache cache;

    auto m1 = cache.acquire( expr1 );
    REQUIRE( m1->hasMatch( std::string_view{ "ERROR: crash" } ) );
    cache.release( std::move( m1 ) );

    // Acquire for a different expression — old matchers should be evicted.
    auto m2 = cache.acquire( expr2 );
    REQUIRE( m2->hasMatch( std::string_view{ "WARN: low mem" } ) );
    REQUIRE_FALSE( m2->hasMatch( std::string_view{ "ERROR: crash" } ) );
}

TEST_CASE( "MatcherCache supports multiple matchers per expression",
           "[matchercache]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    auto expression = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    REQUIRE( expression->isValid() );

    MatcherCache cache;

    // Acquire multiple matchers (simulating TBB parallel threads).
    auto m1 = cache.acquire( expression );
    auto m2 = cache.acquire( expression );
    auto m3 = cache.acquire( expression );
    REQUIRE( m1 != nullptr );
    REQUIRE( m2 != nullptr );
    REQUIRE( m3 != nullptr );

    // All should produce correct results.
    const std::string_view line{ "ERROR: disk full" };
    REQUIRE( m1->hasMatch( line ) );
    REQUIRE( m2->hasMatch( line ) );
    REQUIRE( m3->hasMatch( line ) );

    // Return them.
    cache.release( std::move( m1 ) );
    cache.release( std::move( m2 ) );
    cache.release( std::move( m3 ) );

    // Acquire again — should reuse from pool without creating new ones.
    auto m4 = cache.acquire( expression );
    auto m5 = cache.acquire( expression );
    REQUIRE( m4 != nullptr );
    REQUIRE( m5 != nullptr );
    REQUIRE( m4->hasMatch( line ) );
    REQUIRE( m5->hasMatch( line ) );
}

TEST_CASE( "MatcherCache pooled matchers produce identical results to fresh matchers",
           "[matchercache]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    RegularExpression expression(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    REQUIRE( expression.isValid() );

    MatcherCache cache;
    auto expr = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );

    // Create a fresh matcher for reference.
    const auto fresh = expression.createMatcher();

    // Get a matcher from the cache (first call creates, then release and re-acquire).
    auto pooled = cache.acquire( expr );
    cache.release( std::move( pooled ) );
    pooled = cache.acquire( expr );

    const std::vector<std::string> testLines = {
        "ERROR: disk full",
        "WARN: low memory",
        "INFO: system started",
        "ERROR: timeout",
        "DEBUG: checkpoint",
    };

    for ( const auto& line : testLines ) {
        REQUIRE( fresh->hasMatch( std::string_view{ line } )
                 == pooled->hasMatch( std::string_view{ line } ) );
    }
}

TEST_CASE( "MatcherCache evicts stale matchers when prior expression expires",
           "[matchercache]" )
{
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    auto expr1 = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "ERROR" ), true, false, false, true ) );
    REQUIRE( expr1->isValid() );

    MatcherCache cache;

    // Acquire and release a matcher for expr1 — it goes into the pool.
    auto m1 = cache.acquire( expr1 );
    REQUIRE( m1->hasMatch( std::string_view{ "ERROR: crash" } ) );
    cache.release( std::move( m1 ) );

    // Let expr1 go out of scope so the weak_ptr in the cache expires.
    expr1.reset();

    // Now acquire for a different expression.  The pool must be cleared
    // because the cached weak_ptr has expired — returning the stale
    // matcher would produce wrong results.
    auto expr2 = std::make_shared<RegularExpression>(
        RegularExpressionPattern( QStringLiteral( "WARN" ), true, false, false, true ) );
    REQUIRE( expr2->isValid() );

    auto m2 = cache.acquire( expr2 );
    REQUIRE( m2 != nullptr );
    REQUIRE( m2->hasMatch( std::string_view{ "WARN: low mem" } ) );
    REQUIRE_FALSE( m2->hasMatch( std::string_view{ "ERROR: crash" } ) );
}

// --- Lookahead / Lookbehind assertion tests ---

// Helper struct to hold a regex test case.
struct AssertionTestCase {
    std::string description;
    QString pattern;
    std::string testLine;
    bool shouldMatch;
};

// Test lookahead and lookbehind with the given regex engine.
static void runAssertionTests( RegexpEngine engine )
{
    ScopedRegexpEngine scoped( engine );

    const std::string logLine1
        = "2026-06-06 00:10:09.238613 familycircled{Network}[3078] <DEBUG>: endpoint "
          "<private> has associations";

    // Patterns where lookbehind/lookahead are expected to work correctly.
    const std::vector<AssertionTestCase> cases = {
        // --- Positive lookbehind ---
        {
            "positive lookbehind: 'associations' immediately after 'has ' → match",
            QStringLiteral( "(?<=has )associations" ),
            logLine1,
            true,
        },
        {
            "positive lookbehind: 'associations' NOT immediately after 'familycircled' → no match",
            QStringLiteral( "(?<=familycircled)associations" ),
            logLine1,
            false,
        },
        // --- Negative lookbehind ---
        {
            "negative lookbehind: 'associations' NOT preceded by 'missed' → match",
            QStringLiteral( "(?<!missed )associations" ),
            logLine1,
            true,
        },
        {
            "negative lookbehind: 'associations' IS preceded by 'has ' → no match",
            QStringLiteral( "(?<!has )associations" ),
            logLine1,
            false,
        },
        // --- Positive lookahead ---
        {
            "positive lookahead: 'has' followed by ' associations' → match",
            QStringLiteral( "has(?= associations)" ),
            logLine1,
            true,
        },
        {
            "positive lookahead: 'has' NOT followed by ' nothing' → no match",
            QStringLiteral( "has(?= nothing)" ),
            logLine1,
            false,
        },
        // --- Negative lookahead ---
        {
            "negative lookahead: 'has' NOT followed by ' nothing' → match",
            QStringLiteral( "has(?! nothing)" ),
            logLine1,
            true,
        },
        {
            "negative lookahead: 'has' IS followed by ' associations' → no match",
            QStringLiteral( "has(?! associations)" ),
            logLine1,
            false,
        },
        // --- Lookbehind on shorter simple string ---
        {
            "simple lookbehind on 'foo bar' → match",
            QStringLiteral( "(?<=foo )bar" ),
            "foo bar",
            true,
        },
        {
            "simple lookahead on 'foo bar' → match",
            QStringLiteral( "foo(?= bar)" ),
            "foo bar",
            true,
        },
        // --- Pattern with only lookbehind and no trailing literal ---
        {
            "lookbehind with dot-star: 'endpoint' somewhere after 'familycircled' → match",
            QStringLiteral( "(?<=familycircled).*endpoint" ),
            logLine1,
            true,
        },
    };

    for ( const auto& tc : cases ) {
        INFO( "Engine: " << static_cast<int>( engine ) << " — " << tc.description );
        INFO( "Pattern: " << tc.pattern.toStdString() );
        INFO( "Test line: " << tc.testLine );

        RegularExpression expr(
            RegularExpressionPattern( tc.pattern, true, false, false, false ) );
        REQUIRE( expr.isValid() );

        const auto matcher = expr.createMatcher();
        if ( tc.shouldMatch ) {
            REQUIRE( matcher->hasMatch( std::string_view{ tc.testLine } ) );
        }
        else {
            REQUIRE_FALSE( matcher->hasMatch( std::string_view{ tc.testLine } ) );
        }
    }
}

TEST_CASE( "Lookahead and lookbehind assertions with Vectorscan engine",
           "[patternmatcher][lookaround]" )
{
    // Only meaningful when Vectorscan is available; otherwise the ScopedRegexpEngine
    // silently stays on Qt and we still test the QRegularExpression path.
    runAssertionTests( RegexpEngine::Vectorscan );
}

TEST_CASE( "Lookahead and lookbehind assertions with Qt engine",
           "[patternmatcher][lookaround]" )
{
    runAssertionTests( RegexpEngine::QRegularExpression );
}

// Verify the exact user-reported scenario with explicit annotation.
TEST_CASE( "User-reported lookbehind scenario", "[patternmatcher][lookaround]" )
{
    // Configure the product-like engine (Vectorscan when available).
    auto& config = Configuration::getSynced();
    configureProductLikeRegexpEngine( config );

    const std::string logLine
        = "2026-06-06 00:10:09.238613 familycircled{Network}[3078] <DEBUG>: endpoint "
          "<private> has associations";

    SECTION( "Pattern that should match: (?<=has )associations" )
    {
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "(?<=has )associations" ), true, false, false, false ) );
        REQUIRE( expr.isValid() );
        const auto matcher = expr.createMatcher();
        REQUIRE( matcher->hasMatch( std::string_view{ logLine } ) );
    }

    SECTION( "Pattern that should NOT match: (?<=familycircled)associations" )
    {
        // (?<=familycircled)associations means: match "associations" only when
        // IMMEDIATELY preceded by "familycircled".  In the log line above,
        // "associations" is preceded by "has ", NOT by "familycircled".
        // Therefore this correctly does NOT match.
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "(?<=familycircled)associations" ), true, false, false, false ) );
        REQUIRE( expr.isValid() );
        const auto matcher = expr.createMatcher();
        REQUIRE_FALSE( matcher->hasMatch( std::string_view{ logLine } ) );
    }

    SECTION( "Pattern familycircled.*associations matches (no lookbehind)" )
    {
        // If the user wants to find lines containing "familycircled" followed
        // (anywhere) by "associations", a simple .* pattern works:
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "familycircled.*associations" ), true, false, false, false ) );
        REQUIRE( expr.isValid() );
        const auto matcher = expr.createMatcher();
        REQUIRE( matcher->hasMatch( std::string_view{ logLine } ) );
    }

    SECTION( "Variable-length lookbehind: (?<=familycircled.*)associations — KNOWN LIMITATION" )
    {
        // Variable-length lookbehind: asserts that "familycircled" appears
        // somewhere before "associations" in the same line. The match itself
        // is only "associations" — "familycircled" and the characters in
        // between are NOT part of the match.
        //
        // BUG: QRegularExpression rejects .* (or any variable-length quantifier)
        // inside a lookbehind assertion.  The pattern is marked invalid and
        // the expression will never match.
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "(?<=familycircled.*)associations" ), true, false, false, false ) );
        // QRegularExpression considers this pattern INVALID.
        REQUIRE_FALSE( expr.isValid() );
    }

    SECTION( "\\K reset: familycircled.*\\Kassociations — match only 'associations'" )
    {
        // \K resets the match start after "familycircled.*" has been consumed.
        // The match text is only "associations".
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "familycircled.*\\Kassociations" ), true, false, false, false ) );
        REQUIRE( expr.isValid() );
        const auto matcher = expr.createMatcher();
        REQUIRE( matcher->hasMatch( std::string_view{ logLine } ) );

        // Also verify with QRegularExpression directly to check match position.
        QRegularExpression re( QStringLiteral( "familycircled.*\\Kassociations" ),
                               QRegularExpression::UseUnicodePropertiesOption );
        REQUIRE( re.isValid() );
        auto match = re.match( QString::fromStdString( logLine ) );
        REQUIRE( match.hasMatch() );
        REQUIRE( match.captured() == QStringLiteral( "associations" ) );
    }

    SECTION( "Lookahead anchor: ^(?=.*familycircled).*?\\Kassociations" )
    {
        // Anchored at start, lookahead asserts "familycircled" exists,
        // then consume to "associations" and \K reset.
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "^(?=.*familycircled).*?\\Kassociations" ), true, false, false,
            false ) );
        REQUIRE( expr.isValid() );
        const auto matcher = expr.createMatcher();
        REQUIRE( matcher->hasMatch( std::string_view{ logLine } ) );
    }

    SECTION( "Boolean filter: \"familycircled\" & \"associations\"" )
    {
        // klogg's boolean filter syntax keeps the two patterns independent.
        RegularExpression expr( RegularExpressionPattern(
            QStringLiteral( "\"familycircled\" & \"associations\"" ), true, false, true, false ) );
        REQUIRE( expr.isValid() );
        const auto matcher = expr.createMatcher();
        REQUIRE( matcher->hasMatch( std::string_view{ logLine } ) );
    }
}

TEST_CASE( "CPU instruction flags cover x86 AVX512/VBMI and ARM NEON without overlap",
           "[vs-01][cpu-info]" )
{
    const auto allFlags = { CpuInstructions::SSE2,      CpuInstructions::SSE3,
                            CpuInstructions::SSSE3,     CpuInstructions::SSE41,
                            CpuInstructions::POPCNT,    CpuInstructions::AVX,
                            CpuInstructions::AVX2,      CpuInstructions::AVX512F,
                            CpuInstructions::AVX512VBMI, CpuInstructions::NEON };
    unsigned combined = 0;
    for ( const auto flag : allFlags ) {
        const auto bits = static_cast<unsigned>( flag );
        CHECK( bits != 0u );
        CHECK( ( combined & bits ) == 0u );
        combined |= bits;
    }

    const auto required = requiredVectorscanCpuInstructions();
    CHECK( static_cast<unsigned>( required ) != 0u );
    CHECK( hasRequiredInstructions( supportedCpuInstructions(), required ) );
}

#ifdef KLOGG_HAS_VECTORSCAN
TEST_CASE( "Vectorscan hs_scan failures are recorded and recover via Qt fallback",
           "[vs-01][hs-scan-error]" )
{
    const RegularExpressionPattern pattern( QStringLiteral( "ERR_[0-9]+" ), true, false, false,
                                            false );
    const klogg::vector<RegularExpressionPattern> singlePatterns{ pattern };
    const klogg::vector<RegularExpressionPattern> multiPatterns{
        pattern, RegularExpressionPattern( QStringLiteral( "WARN_[A-Z]+" ), true, false, false,
                                           false )
    };

    hs_database_t* rawSingleDb = nullptr;
    hs_compile_error_t* compileErr = nullptr;
    REQUIRE( hs_compile( "ERR_[0-9]+", HS_FLAG_UTF8 | HS_FLAG_UCP | HS_FLAG_SINGLEMATCH,
                         HS_MODE_BLOCK, nullptr, &rawSingleDb, &compileErr )
             == HS_SUCCESS );
    HsDatabase singleDb( rawSingleDb, hs_free_database );

    hs_database_t* rawMultiDb = nullptr;
    const char* rawExprs[] = { "ERR_[0-9]+", "WARN_[A-Z]+" };
    const unsigned rawFlags[] = { HS_FLAG_UTF8 | HS_FLAG_UCP | HS_FLAG_SINGLEMATCH,
                                  HS_FLAG_UTF8 | HS_FLAG_UCP | HS_FLAG_SINGLEMATCH };
    const unsigned rawIds[] = { 0u, 1u };
    REQUIRE( hs_compile_multi( rawExprs, rawFlags, rawIds, 2, HS_MODE_BLOCK, nullptr, &rawMultiDb,
                               &compileErr )
             == HS_SUCCESS );
    HsDatabase multiDb( rawMultiDb, hs_free_database );

    SECTION( "HsSingleMatcher records hs_scan failure and falls back to Qt" )
    {
        HsRegularExpression::resetScanErrorDiagnosticsForTest();
        HsSingleMatcher broken( singleDb, HsScratch{}, singlePatterns );
        const auto hit = broken.match( "prefix ERR_42 suffix" );
        REQUIRE( hit.size() == 1 );
        CHECK( hit[ 0 ] != 0 );
        CHECK( HsRegularExpression::scanErrorCount() >= 1 );
        CHECK( HsRegularExpression::lastScanError() == HS_INVALID );

        const auto miss = broken.match( "prefix OK suffix" );
        REQUIRE( miss.size() == 1 );
        CHECK( miss[ 0 ] == 0 );
    }

    SECTION( "HsMultiMatcher records hs_scan failure and falls back to Qt" )
    {
        HsRegularExpression::resetScanErrorDiagnosticsForTest();
        HsMultiMatcher broken( multiDb, HsScratch{}, multiPatterns );
        const auto hit = broken.match( "WARN_IO and ERR_7" );
        REQUIRE( hit.size() == 2 );
        CHECK( hit[ 0 ] != 0 );
        CHECK( hit[ 1 ] != 0 );
        CHECK( HsRegularExpression::scanErrorCount() >= 1 );
        CHECK( HsRegularExpression::lastScanError() == HS_INVALID );
    }

    SECTION( "HsBufferScanner records hs_scan failure and falls back to Qt on scan and scanMulti" )
    {
        const std::string buf = "ok line\nERR_99 line\nWARN_DISK line\n";
        const klogg::vector<qint64> ends{ 8, 20, 35 };

        HsRegularExpression::resetScanErrorDiagnosticsForTest();
        HsBufferScanner brokenSingle( singleDb, HsScratch{}, singlePatterns );
        klogg::vector<uint64_t> matchedLines;
        brokenSingle.scan( buf.data(), static_cast<unsigned int>( buf.size() ), ends,
                           matchedLines );
        REQUIRE( matchedLines.size() == 1 );
        CHECK( matchedLines[ 0 ] == 1u );
        CHECK( HsRegularExpression::scanErrorCount() >= 1 );
        CHECK( HsRegularExpression::lastScanError() == HS_INVALID );

        HsRegularExpression::resetScanErrorDiagnosticsForTest();
        HsBufferScanner brokenMulti( multiDb, HsScratch{}, multiPatterns );
        std::vector<MatchedPatterns> perLine( ends.size(), MatchedPatterns( 2, 0 ) );
        brokenMulti.scanMulti( buf.data(), static_cast<unsigned int>( buf.size() ), ends,
                               perLine );
        CHECK( perLine[ 0 ][ 0 ] == 0 );
        CHECK( perLine[ 0 ][ 1 ] == 0 );
        CHECK( perLine[ 1 ][ 0 ] != 0 );
        CHECK( perLine[ 1 ][ 1 ] == 0 );
        CHECK( perLine[ 2 ][ 0 ] == 0 );
        CHECK( perLine[ 2 ][ 1 ] != 0 );
        CHECK( HsRegularExpression::scanErrorCount() >= 1 );
        CHECK( HsRegularExpression::lastScanError() == HS_INVALID );
    }
}

TEST_CASE( "Three-way differential parity: Qt per-line vs Vectorscan per-line vs Vectorscan block",
           "[vs-01][differential]" )
{
    const std::vector<std::string> lines{
        "",
        "ERROR start",
        "plain caf\xC3\xA9 line",
        "CAF\xC3\x89 uppercase",
        "word boundary ERROR here",
        "subERRORword",
        "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 123",
        "\xE4\xB8\xAD\xE6\x96\x87 ERROR tail",
        "   ",
        "end-without-lf",
    };

    struct DiffCase {
        QString pattern;
        bool caseSensitive;
    };
    const std::vector<DiffCase> cases{
        { QStringLiteral( "ERROR" ), true },
        { QStringLiteral( "^$" ), true },
        { QStringLiteral( "^" ), true },
        { QStringLiteral( "\\bERROR\\b" ), true },
        { QStringLiteral( "caf\xC3\xA9" ), false },
        { QStringLiteral( "\\p{L}+\\s+123" ), true },
        { QStringLiteral( "end-without-lf$" ), true },
    };

    for ( const auto& diffCase : cases ) {
        INFO( diffCase.pattern.toStdString() );
        const RegularExpressionPattern spec( diffCase.pattern, diffCase.caseSensitive, false, false,
                                             false );
        const DefaultRegularExpressionMatcher qtOracle( { spec } );
        const HsRegularExpression hsExpr( spec );
        REQUIRE( hsExpr.isValid() );
        const auto hsPerLine = hsExpr.createMatcher();
        const auto hsBlock = hsExpr.createBufferScanner();

        std::vector<uint64_t> expectedLines;
        std::vector<uint64_t> hsPerLineMatched;
        for ( size_t row = 0; row < lines.size(); ++row ) {
            const auto qtHit = qtOracle.match( lines[ row ] )[ 0 ] != 0;
            const auto hsHit
                = std::visit( [ & ]( const auto& m ) { return m.match( lines[ row ] )[ 0 ] != 0; },
                              hsPerLine );
            if ( qtHit ) expectedLines.push_back( static_cast<uint64_t>( row ) );
            if ( hsHit ) hsPerLineMatched.push_back( static_cast<uint64_t>( row ) );
        }
        CHECK( hsPerLineMatched == expectedLines );

        if ( hsBlock ) {
            for ( const size_t chunkLines : { size_t{ 1 }, size_t{ 2 }, size_t{ 3 }, size_t{ 5 },
                                              lines.size() } ) {
                std::vector<uint64_t> blockMatched;
                for ( size_t base = 0; base < lines.size(); base += chunkLines ) {
                    const size_t endRow = std::min( base + chunkLines, lines.size() );
                    std::string chunk;
                    klogg::vector<qint64> ends;
                    for ( size_t row = base; row < endRow; ++row ) {
                        chunk.append( lines[ row ] );
                        const bool emitLf = ( row + 1 < lines.size() );
                        if ( emitLf ) chunk.push_back( '\n' );
                        ends.push_back( static_cast<qint64>( chunk.size() ) );
                    }
                    klogg::vector<uint64_t> localMatches;
                    hsBlock->scan( chunk.data(), static_cast<unsigned int>( chunk.size() ), ends,
                                   localMatches );
                    for ( const auto localIdx : localMatches ) {
                        blockMatched.push_back( static_cast<uint64_t>( base ) + localIdx );
                    }
                }
                CHECK( blockMatched == expectedLines );
            }
        }
    }
}
#endif
