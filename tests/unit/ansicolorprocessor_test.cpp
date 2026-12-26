#include <catch2/catch.hpp>

#include "ansicolorprocessor.h"
#include "searchablelogdata.h"

TEST_CASE( "Raw text colors and UTF8 search share per-row normalization",
           "[text-normalization][normalized-backends]" )
{
    SearchableLogData::RawLines lines;
    const QByteArray bytes{ "\x1b[31mprefix ERROR\x1b[0m\r\nprefix NEXT\r\n" };
    lines.buffer.assign( bytes.begin(), bytes.end() );
    lines.endOfLines = { bytes.indexOf( '\n' ) + 1, bytes.size() };
    lines.textDecoder = TextCodecHolder{ QTextCodec::codecForName( "UTF-8" ) }.makeDecoder();
    lines.prefilterPattern = QRegularExpression{ QStringLiteral( "^prefix " ) };
    lines.ansiProcessingMode = AnsiProcessingMode::Render;
    SECTION( "Color coordinates follow removed prefixes" )
    {
        const auto colors = lines.decodeLineAnsiColors();
        REQUIRE( colors.size() == 2 );
        REQUIRE( colors.front().size() == 1 );
        REQUIRE( colors.front().front().length == 5_length );
    }
    SECTION( "Optimized search normalizes each record instead of the whole block" )
    {
        const auto decoded = lines.buildUtf8View();
        REQUIRE( decoded.size() == 2 );
        REQUIRE( decoded.front() == "ERROR" );
        REQUIRE( decoded.back() == "NEXT" );
    }
}

TEST_CASE( "Shared normalization remaps ANSI colors after prefix removal", "[text-normalization]" )
{
    const auto processed = processLogLine(
        QStringLiteral( "\x1b[31mprefix ERROR\x1b[0m" ), AnsiProcessingMode::Render,
        QRegularExpression{ QStringLiteral( "^prefix " ) } );
    REQUIRE( processed.text == QStringLiteral( "ERROR" ) );
    REQUIRE( processed.colorSpans.size() == 1 );
    REQUIRE( processed.colorSpans.front().startColumn == 0_lcol );
    REQUIRE( processed.colorSpans.front().length == 5_length );
    REQUIRE( processed.colorSpans.front().foreground == 0xde382b );
}

TEST_CASE( "Shared normalization drops removed colors and preserves surviving coordinates",
           "[text-normalization]" )
{
    const auto processed = processLogLine(
        QStringLiteral( "a\x1b[31mred\x1b[0m-\x1b[32mgreen\x1b[0m" ),
        AnsiProcessingMode::Render, QRegularExpression{ QStringLiteral( "red-|re" ) } );
    REQUIRE( processed.text == QStringLiteral( "agen" ) );
    REQUIRE( processed.colorSpans.size() == 1 );
    REQUIRE( processed.colorSpans.front().startColumn == 1_lcol );
    REQUIRE( processed.colorSpans.front().length == 3_length );
}

TEST_CASE( "ANSI processor strips CSI sequences without rendering colors" )
{
    const auto processed = processAnsiSequences(
        QStringLiteral( "plain \x1b[31mred\x1b[0m tail\x1b[K" ), AnsiProcessingMode::Strip );

    REQUIRE( processed.text == QStringLiteral( "plain red tail" ) );
    REQUIRE( processed.colorSpans.empty() );
}

TEST_CASE( "ANSI processor renders SGR color ranges on stripped text" )
{
    const auto processed = processAnsiSequences(
        QStringLiteral( "a\x1b[31mred\x1b[0m b\x1b[38;2;1;2;3mtrue\x1b[39m" ),
        AnsiProcessingMode::Render );

    REQUIRE( processed.text == QStringLiteral( "ared btrue" ) );
    REQUIRE( processed.colorSpans.size() == 2 );

    REQUIRE( processed.colorSpans[ 0 ].startColumn == 1_lcol );
    REQUIRE( processed.colorSpans[ 0 ].length == 3_length );
    REQUIRE( processed.colorSpans[ 0 ].foreground == 0xde382b );

    REQUIRE( processed.colorSpans[ 1 ].startColumn == 6_lcol );
    REQUIRE( processed.colorSpans[ 1 ].length == 4_length );
    REQUIRE( processed.colorSpans[ 1 ].foreground == 0x010203 );
}

TEST_CASE( "ANSI processor leaves escape text untouched in plain mode" )
{
    const auto source = QStringLiteral( "\x1b[32mgreen" );
    const auto processed = processAnsiSequences( source, AnsiProcessingMode::Plain );

    REQUIRE( processed.text == source );
    REQUIRE( processed.colorSpans.empty() );
}

TEST_CASE( "UTF-8 byte-level ANSI stripping matches QString processor bit-for-bit",
           "[text-normalization][perf-01]" )
{
    const std::vector<QByteArray> inputs{
        QByteArrayLiteral( "" ),
        QByteArrayLiteral( "plain ascii without escapes" ),
        QByteArrayLiteral( "\x1b[31mred\x1b[0m plain \x1b[38;2;1;2;3mtrue\x1b[K" ),
        QByteArray::fromStdString( "\x1b[32mcaf\xC3\xA9 \xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x9A\x80\x1b[0m tail" ),
        QByteArrayLiteral( "bare esc \x1b and unterminated \x1b[31;1" ),
        QByteArrayLiteral( "nested \x1b[12\x1b[31mred\x1b[0m end" ),
        QByteArrayLiteral( "csi with utf8 before final \x1b[31\xC3\xA9mrest" ),
        QByteArrayLiteral( "\x1b[0m\x1b[31m\x1b[K" ),
    };

    for ( const auto& input : inputs ) {
        klogg::vector<char> stripped;
        appendStrippedAnsiUtf8( std::string_view{ input.constData(), static_cast<size_t>( input.size() ) },
                                stripped );
        const auto expected = processAnsiSequences( QString::fromUtf8( input ), AnsiProcessingMode::Strip )
                                  .text.toUtf8();
        CHECK( QByteArray( stripped.data(), static_cast<int>( stripped.size() ) ) == expected );
    }
}

TEST_CASE( "RawLines buildUtf8Block ANSI fast path matches decodeLinesStrict",
           "[text-normalization][perf-01]" )
{
    const auto mode = GENERATE( AnsiProcessingMode::Strip, AnsiProcessingMode::Render );
    const auto crPolicy = GENERATE( SearchableLogData::RawLines::TrailingCrPolicy::StripFramingCr,
                                    SearchableLogData::RawLines::TrailingCrPolicy::Preserve );

    const auto assertParity = [ mode, crPolicy ]( const QByteArray& rawBytes ) {
        SearchableLogData::RawLines lines;
        lines.buffer.assign( rawBytes.begin(), rawBytes.end() );
        for ( int index = 0; index < rawBytes.size(); ++index ) {
            if ( rawBytes.at( index ) == '\n' ) {
                lines.endOfLines.push_back( index + 1 );
            }
        }
        lines.textDecoder = TextCodecHolder{ QTextCodec::codecForName( "UTF-8" ) }.makeDecoder();
        lines.ansiProcessingMode = mode;
        lines.trailingCrPolicy = crPolicy;

        const auto block = lines.buildUtf8Block();
        const auto strict = lines.decodeLinesStrict();
        REQUIRE( block.lines.size() == strict.size() );
        REQUIRE( block.endOfLines.size() == strict.size() );
        for ( size_t row = 0; row < strict.size(); ++row ) {
            const auto expected = strict[ row ].toUtf8();
            const std::string_view expectedView{ expected.constData(),
                                                 static_cast<size_t>( expected.size() ) };
            CHECK( block.lines[ row ] == expectedView );
        }
    };

    SECTION( "valid UTF-8 with CRLF, Unicode, and unterminated escapes" ) {
        assertParity( QByteArray::fromStdString(
            "\x1b[31mERROR\x1b[0m caf\xC3\xA9\r\n"
            "plain line\n"
            "\x1b[38;2;10;20;30m\xE4\xB8\xAD\xE6\x96\x87\x1b[K\r\n"
            "unterminated \x1b[31;2\n"
            "\n" ) );
    }

    SECTION( "UTF-8 BOM header falls back cleanly to strict decoder" ) {
        assertParity( QByteArray::fromStdString(
            "\xEF\xBB\xBF\x1b[31mBOM ERROR\x1b[0m\r\n"
            "\x1b[32mSECOND\x1b[0m\n" ) );
    }

    SECTION( "malformed UTF-8 bytes fall back cleanly to strict decoder" ) {
        assertParity( QByteArray( "\x1b[31mbad\xFF" "byte\x1b[0m\n", 18 ) );
    }
}
