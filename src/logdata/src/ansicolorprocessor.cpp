#include "ansicolorprocessor.h"

#include <QChar>
#include <algorithm>
#include <cstring>

ProcessedAnsiLine processLogLine( QString line, AnsiProcessingMode mode,
                                  const QRegularExpression& prefilter )
{
    auto result = processAnsiSequences( std::move( line ), mode );
    if ( prefilter.pattern().isEmpty() ) {
        return result;
    }
    struct Removal {
        klogg::ContainerIndex start;
        klogg::ContainerIndex end;
        klogg::ContainerIndex removedBefore;
    };
    klogg::vector<Removal> removals;
    klogg::ContainerIndex removed = 0;
    auto matches = prefilter.globalMatch( result.text );
    while ( matches.hasNext() ) {
        const auto match = matches.next();
        if ( match.capturedLength() > 0 ) {
            removals.push_back( { match.capturedStart(), match.capturedEnd(), removed } );
            removed += match.capturedLength();
        }
    }
    if ( removals.empty() ) {
        return result;
    }
    const auto mapColumn = [ &removals ]( LineColumn column ) {
        const auto position = column.get();
        const auto next = std::upper_bound(
            removals.begin(), removals.end(), position,
            []( auto value, const Removal& removal ) { return value < removal.start; } );
        if ( next == removals.begin() ) {
            return column;
        }
        const auto& removal = *std::prev( next );
        const auto inside = std::min<LineColumn::UnderlyingType>(
            position - removal.start, removal.end - removal.start );
        return LineColumn{ position - removal.removedBefore - inside };
    };
    size_t count = 0;
    for ( const auto& span : result.colorSpans ) {
        const auto start = mapColumn( span.startColumn );
        const auto end = mapColumn( span.startColumn + span.length );
        if ( end > start ) {
            result.colorSpans[ count++ ] = { start, end - start, span.foreground, span.background };
        }
    }
    result.colorSpans.resize( count );
    QString kept;
    kept.reserve( result.text.size() - removed );
    klogg::ContainerIndex cursor = 0;
    for ( const auto& removal : removals ) {
        kept.append( result.text.constData() + cursor, removal.start - cursor );
        cursor = removal.end;
    }
    kept.append( result.text.constData() + cursor, result.text.size() - cursor );
    result.text = std::move( kept );
    return result;
}

namespace {
constexpr ushort Escape = 0x1B;
constexpr ushort Csi = '[';

struct AttrState {
    std::optional<quint32> foreground;
    std::optional<quint32> background;

    bool hasColor() const
    {
        return foreground.has_value() || background.has_value();
    }
};

bool isCsiFinalByte( const QChar ch )
{
    const auto value = ch.unicode();
    return value >= 0x40 && value <= 0x7e;
}

std::optional<int> parseInt( QStringView value )
{
    if ( value.isEmpty() ) {
        return 0;
    }

    int number = 0;
    for ( const auto ch : value ) {
        if ( !ch.isDigit() ) {
            return {};
        }
        number = number * 10 + ch.digitValue();
    }
    return number;
}

klogg::vector<int> parseParameters( QStringView parameters )
{
    klogg::vector<int> parsed;
    if ( parameters.isEmpty() ) {
        parsed.push_back( 0 );
        return parsed;
    }

    qsizetype start = 0;
    for ( qsizetype i = 0; i <= parameters.size(); ++i ) {
        if ( i == parameters.size() || parameters[ i ] == QLatin1Char( ';' )
             || parameters[ i ] == QLatin1Char( ':' ) ) {
            const auto value = parseInt( parameters.mid( start, i - start ) );
            parsed.push_back( value.value_or( -1 ) );
            start = i + 1;
        }
    }

    return parsed;
}

quint32 rgb( int r, int g, int b )
{
    return ( static_cast<quint32>( r ) << 16 ) | ( static_cast<quint32>( g ) << 8 )
           | static_cast<quint32>( b );
}

std::optional<quint32> standardColor( int code )
{
    static constexpr quint32 normal[] = {
        0x010101, 0xde382b, 0x39b54a, 0xffc706, 0x006fb8, 0x762671, 0x2cb5e9,
        0xcccccc,
    };
    static constexpr quint32 bright[] = {
        0x808080, 0xff0000, 0x00ff00, 0xffff00, 0x0000ff, 0xff00ff, 0x00ffff, 0xffffff,
    };

    if ( code >= 30 && code <= 37 ) {
        return normal[ code - 30 ];
    }
    if ( code >= 40 && code <= 47 ) {
        return normal[ code - 40 ];
    }
    if ( code >= 90 && code <= 97 ) {
        return bright[ code - 90 ];
    }
    if ( code >= 100 && code <= 107 ) {
        return bright[ code - 100 ];
    }
    return {};
}

std::optional<quint32> extendedColor( const klogg::vector<int>& params, size_t& index )
{
    if ( index + 1 >= params.size() ) {
        return {};
    }

    const auto colorMode = params[ index + 1 ];
    if ( colorMode == 5 ) {
        if ( index + 2 >= params.size() ) {
            return {};
        }
        const auto value = params[ index + 2 ];
        index += 2;
        if ( value < 0 || value > 255 ) {
            return {};
        }

        if ( value <= 7 ) {
            return standardColor( 30 + value );
        }
        if ( value <= 15 ) {
            return standardColor( 90 + value - 8 );
        }
        if ( value >= 232 ) {
            const auto gray = ( value - 232 ) * 10 + 8;
            return rgb( gray, gray, gray );
        }

        static constexpr int values[] = { 0, 95, 135, 175, 215, 255 };
        const auto colorIndex = value - 16;
        const auto remainder = colorIndex % 36;
        return rgb( values[ colorIndex / 36 ], values[ remainder / 6 ],
                    values[ remainder % 6 ] );
    }

    if ( colorMode == 2 ) {
        if ( index + 4 >= params.size() ) {
            return {};
        }
        const auto r = params[ index + 2 ];
        const auto g = params[ index + 3 ];
        const auto b = params[ index + 4 ];
        index += 4;
        if ( r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255 ) {
            return {};
        }
        return rgb( r, g, b );
    }

    return {};
}

void applySgr( QStringView parameters, AttrState& state )
{
    const auto params = parseParameters( parameters );
    for ( size_t i = 0; i < params.size(); ++i ) {
        const auto code = params[ i ];
        if ( code == 0 ) {
            state = {};
        }
        else if ( code == 39 ) {
            state.foreground.reset();
        }
        else if ( code == 49 ) {
            state.background.reset();
        }
        else if ( ( code >= 30 && code <= 37 ) || ( code >= 90 && code <= 97 ) ) {
            state.foreground = standardColor( code );
        }
        else if ( ( code >= 40 && code <= 47 ) || ( code >= 100 && code <= 107 ) ) {
            state.background = standardColor( code );
        }
        else if ( code == 38 || code == 48 ) {
            const auto color = extendedColor( params, i );
            if ( color.has_value() ) {
                if ( code == 38 ) {
                    state.foreground = color;
                }
                else {
                    state.background = color;
                }
            }
        }
    }
}

void appendColorSpan( klogg::vector<AnsiColorSpan>& spans, const AttrState& state, int start,
                      int end )
{
    if ( !state.hasColor() || end <= start ) {
        return;
    }

    spans.push_back( AnsiColorSpan{ LineColumn{ start }, LineLength{ end - start },
                                    state.foreground, state.background } );
}
} // namespace

ProcessedAnsiLine processAnsiSequences( QString line, AnsiProcessingMode mode )
{
    if ( mode == AnsiProcessingMode::Plain || line.isEmpty() ) {
        return { std::move( line ), {} };
    }

    ProcessedAnsiLine processed;
    processed.text.reserve( line.size() );

    AttrState state;
    qsizetype colorSpanStart = 0;

    for ( int i = 0; i < line.size(); ) {
        const auto ch = line[ i ];
        if ( ch.unicode() != Escape || i + 1 >= line.size() || line[ i + 1 ].unicode() != Csi ) {
            processed.text.append( ch );
            ++i;
            continue;
        }

        int end = i + 2;
        while ( end < line.size() && !isCsiFinalByte( line[ end ] ) ) {
            ++end;
        }

        if ( end >= line.size() ) {
            processed.text.append( ch );
            ++i;
            continue;
        }

        if ( mode == AnsiProcessingMode::Render ) {
            appendColorSpan( processed.colorSpans, state, static_cast<int>( colorSpanStart ),
                             static_cast<int>( processed.text.size() ) );

            if ( line[ end ] == QLatin1Char( 'm' ) ) {
                applySgr( QStringView{ line }.mid( i + 2, end - i - 2 ), state );
            }
            colorSpanStart = processed.text.size();
        }

        i = end + 1;
    }

    if ( mode == AnsiProcessingMode::Render ) {
        appendColorSpan( processed.colorSpans, state, static_cast<int>( colorSpanStart ),
                         static_cast<int>( processed.text.size() ) );
    }

    return processed;
}

void appendStrippedAnsiUtf8( std::string_view line, klogg::vector<char>& output )
{
    if ( line.empty() ) {
        return;
    }

    const char* const data = line.data();
    const size_t totalSize = line.size();
    size_t cursor = 0;

    while ( cursor < totalSize ) {
        const auto* escPtr = static_cast<const char*>(
            std::memchr( data + cursor, static_cast<int>( Escape ), totalSize - cursor ) );
        if ( escPtr == nullptr ) {
            output.insert( output.end(), data + cursor, data + totalSize );
            return;
        }

        const auto escPos = static_cast<size_t>( escPtr - data );
        if ( escPos > cursor ) {
            output.insert( output.end(), data + cursor, data + escPos );
        }

        if ( escPos + 1 >= totalSize || data[ escPos + 1 ] != static_cast<char>( Csi ) ) {
            output.push_back( data[ escPos ] );
            cursor = escPos + 1;
            continue;
        }

        size_t endPos = escPos + 2;
        while ( endPos < totalSize ) {
            const auto byteVal = static_cast<unsigned char>( data[ endPos ] );
            if ( byteVal >= 0x40u && byteVal <= 0x7Eu ) {
                break;
            }
            ++endPos;
        }

        if ( endPos >= totalSize ) {
            output.push_back( data[ escPos ] );
            cursor = escPos + 1;
            continue;
        }

        cursor = endPos + 1;
    }
}
