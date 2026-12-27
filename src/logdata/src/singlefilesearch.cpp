/*
 * Copyright (C) 2026 Anton Filimonov and other contributors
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

#include "singlefilesearch.h"

#include <QFile>
#include <QTextCodec>

#include <cstring>
#include <vector>

#include "encodingutils.h"

namespace klogg::search {

namespace {

constexpr size_t kLineEndBatchSize = 8192;

bool isStopped( const std::function<bool()>& shouldStop )
{
    return shouldStop && shouldStop();
}

} // namespace

EncodedSampleProbe probeTextSample( std::string_view sample, int defaultEncodingMib,
                                    int binaryDetectionWindow )
{
    EncodedSampleProbe probe;
    const size_t window = binaryDetectionWindow > 0
                              ? std::min( sample.size(), static_cast<size_t>( binaryDetectionWindow ) )
                              : sample.size();
    const std::string_view prefix = sample.substr( 0, window );
    // Binary short-circuit BEFORE any detection work (grep -I): a BOM-less
    // sample containing NULs is binary; BOM-bearing UTF-16/32 files proceed
    // through full encoding detection.
    if ( !klogg::encoding::startsWithUnicodeBom( prefix )
         && prefix.find( '\0' ) != std::string_view::npos ) {
        probe.isBinary = true;
        return probe;
    }

    const klogg::vector<char> sampleVec( sample.begin(), sample.end() );
    probe.codec
        = EncodingDetector::getInstance().detectEncoding( sampleVec, defaultEncodingMib );
    if ( probe.codec != nullptr ) {
        probe.params = EncodingParameters( probe.codec );
    }

    // Re-check single-byte codecs after detection (UTF-16/32 legitimately hold 0x00).
    if ( probe.params.lineFeedWidth == 1 && prefix.find( '\0' ) != std::string_view::npos ) {
        probe.isBinary = true;
    }
    return probe;
}

SingleFileScanSummary scanSingleFile( const QString& path, const PatternMatcher& matcher,
                                      const SingleFileScanOptions& options,
                                      const SingleFileScanHooks& hooks )
{
    SingleFileScanSummary summary;
    const qint64 effectiveBlockSize = options.blockSize > 0 ? options.blockSize : ( 1 << 20 );

    QFile file( path );
    if ( !file.open( QIODevice::ReadOnly | QIODevice::Unbuffered ) ) {
        summary.unreadable = true;
        return summary;
    }

    const auto effectiveContext = options.context.clamped();

    // Whole-file fast path: single regex on a UTF-8 single-byte file within
    // fastPathMaxBytes (supports both plain matching and -A/-B/-C context via
    // the shared expandContextRanges contract).
    if ( options.search.useBlockScan && matcher.hasBufferScan() ) {
        const qint64 fastFileSize = file.size();
        if ( fastFileSize > 0 && fastFileSize <= options.fastPathMaxBytes ) {
            if ( isStopped( hooks.shouldStop ) ) {
                summary.stoppedBeforeScan = true;
                return summary;
            }
            const QByteArray whole = file.readAll();
            if ( static_cast<qint64>( whole.size() ) == fastFileSize ) {
                const char* const wholeData = whole.constData();
                const qint64 wholeBytes = whole.size();
                const auto detectLen = static_cast<size_t>(
                    std::min<qint64>( wholeBytes, options.binaryDetectionWindow ) );
                const std::string_view detectView( wholeData, detectLen );
                const auto probe = probeTextSample( detectView, options.defaultEncodingMib,
                                                    options.binaryDetectionWindow );
                if ( probe.isBinary ) {
                    summary.skippedBinary = true;
                    return summary;
                }
                if ( probe.codec != nullptr ) {
                    summary.sourceCodec = probe.codec;
                    if ( hooks.onCodecDetected ) {
                        hooks.onCodecDetected( probe.codec );
                    }
                }
                const bool utf8SingleByte
                    = probe.params.isUtf8Compatible && probe.params.lineFeedWidth == 1;
                if ( utf8SingleByte ) {
                    klogg::vector<qint64> endOfLines;
                    endOfLines.reserve( static_cast<size_t>( wholeBytes / 40 ) + 1 );
                    const char* cursor = wholeData;
                    const char* const dataEnd = wholeData + wholeBytes;
                    while ( cursor < dataEnd ) {
                        cursor = static_cast<const char*>(
                            std::memchr( cursor, '\n', static_cast<size_t>( dataEnd - cursor ) ) );
                        if ( cursor == nullptr ) {
                            break;
                        }
                        endOfLines.push_back( static_cast<qint64>( cursor - wholeData ) + 1 );
                        ++cursor;
                    }
                    if ( endOfLines.empty() || endOfLines.back() != wholeBytes ) {
                        endOfLines.push_back( wholeBytes );
                    }

                    const auto emitRecord = [ & ]( uint64_t rowIndex, LineLength lineLength,
                                                   SingleFileRecordRole role ) {
                        if ( !hooks.onMatch ) {
                            return;
                        }
                        const qint64 lineEnd = endOfLines[ rowIndex ];
                        const qint64 lineStart
                            = ( rowIndex == 0u ) ? 0 : endOfLines[ rowIndex - 1u ];
                        hooks.onMatch( SingleFileMatchRecord{
                            LineNumber( rowIndex ),
                            OffsetInFile( lineStart ),
                            OffsetInFile( lineEnd ),
                            lineLength,
                            role } );
                    };

                    const auto emitDirectMatch
                        = [ & ]( uint64_t matchedIdx, LineLength lineLength ) {
                              emitRecord( matchedIdx, lineLength, SingleFileRecordRole::Match );
                          };

                    std::vector<uint64_t> matchedIndices;
                    bool needsSort = false;
                    const auto collectMatch = [ & ]( uint64_t matchedIdx, LineLength ) {
                        if ( !matchedIndices.empty() && matchedIdx <= matchedIndices.back() ) {
                            needsSort = true;
                        }
                        matchedIndices.push_back( matchedIdx );
                    };

                    const std::string_view wholeView{ wholeData, static_cast<size_t>( wholeBytes ) };
                    const auto emitExpandedMatches
                        = [ & ]( const klogg::vector<std::string_view>* normalizedLines ) {
                              if ( !hooks.onMatch || matchedIndices.empty() ) {
                                  return;
                              }
                              if ( needsSort ) {
                                  std::sort( matchedIndices.begin(), matchedIndices.end() );
                                  matchedIndices.erase(
                                      std::unique( matchedIndices.begin(), matchedIndices.end() ),
                                      matchedIndices.end() );
                              }
                              size_t matchCursor = 0;
                              expandContextRanges(
                                  matchedIndices, effectiveContext, endOfLines.size(),
                                  [ & ]( uint64_t rangeStart, uint64_t rangeEnd ) {
                                      for ( uint64_t rowIndex = rangeStart; rowIndex < rangeEnd;
                                            ++rowIndex ) {
                                          while ( matchCursor < matchedIndices.size()
                                                  && matchedIndices[ matchCursor ] < rowIndex ) {
                                              ++matchCursor;
                                          }
                                          const bool isMatch
                                              = matchCursor < matchedIndices.size()
                                                && matchedIndices[ matchCursor ] == rowIndex;
                                          LineLength visibleLength = 0_length;
                                          if ( normalizedLines != nullptr ) {
                                              visibleLength = getUntabifiedLength(
                                                  ( *normalizedLines )[ static_cast<size_t>(
                                                      rowIndex ) ] );
                                          }
                                          else {
                                              const qint64 lineEnd = endOfLines[ rowIndex ];
                                              const qint64 lineStart
                                                  = ( rowIndex == 0u )
                                                        ? 0
                                                        : endOfLines[ rowIndex - 1u ];
                                              const qint64 contentLen
                                                  = ( lineEnd > lineStart
                                                      && wholeData[ lineEnd - 1 ] == '\n' )
                                                        ? ( lineEnd - 1 - lineStart )
                                                        : ( lineEnd - lineStart );
                                              const std::string_view rowView(
                                                  wholeData + lineStart,
                                                  static_cast<size_t>(
                                                      std::max<qint64>( contentLen, 0 ) ) );
                                              visibleLength = getUntabifiedLength( rowView );
                                          }
                                          emitRecord( rowIndex, visibleLength,
                                                      isMatch ? SingleFileRecordRole::Match
                                                              : SingleFileRecordRole::Context );
                                      }
                                  } );
                          };

                    if ( canBorrowNormalizedUtf8( wholeView, probe.params,
                                                  options.search.interpretation ) ) {
                        if ( effectiveContext.isEmpty() ) {
                            matchUtf8Block( matcher, wholeView, endOfLines, nullptr,
                                            options.search.useBlockScan, emitDirectMatch );
                        }
                        else {
                            matchUtf8Block( matcher, wholeView, endOfLines, nullptr,
                                            options.search.useBlockScan, collectMatch );
                            emitExpandedMatches( nullptr );
                        }
                    }
                    else {
                        SearchableLogData::RawLines raw;
                        raw.startLine = 0_lnum;
                        raw.buffer.assign( wholeData, wholeData + wholeBytes );
                        raw.endOfLines = endOfLines;
                        if ( wholeData[ wholeBytes - 1 ] != '\n' ) {
                            ++raw.endOfLines.back();
                        }
                        raw.textDecoder
                            = { std::make_unique<QTextDecoder>( probe.codec ), probe.params };
                        raw.setInterpretationPolicy( options.search.interpretation );
                        if ( effectiveContext.isEmpty() ) {
                            matchRawLines( matcher, raw, options.search.useBlockScan,
                                           emitDirectMatch );
                        }
                        else {
                            const auto normalizedBlock = raw.buildUtf8Block();
                            matchUtf8Block( matcher, normalizedBlock.buffer,
                                            normalizedBlock.endOfLines, &normalizedBlock.lines,
                                            options.search.useBlockScan, collectMatch );
                            emitExpandedMatches( &normalizedBlock.lines );
                        }
                    }

                    summary.totalLines = LinesCount( endOfLines.size() );
                    if ( hooks.onRawBytes ) {
                        hooks.onRawBytes( whole );
                    }
                    if ( hooks.onLineEndsBatch ) {
                        for ( size_t first = 0; first < endOfLines.size(); ) {
                            const auto batchCount
                                = std::min( kLineEndBatchSize, endOfLines.size() - first );
                            hooks.onLineEndsBatch( endOfLines.data() + first, batchCount );
                            first += batchCount;
                        }
                    }
                    return summary;
                }
            }
            file.seek( 0 );
        }
    }

    // Streaming per-line scan fallback (multi-byte codecs, boolean/inverse
    // patterns, context capture, or files over fastPathMaxBytes).
    OffsetInFile fileOffset = 0_offset;
    OffsetInFile lineStartAbs = 0_offset;
    LineNumber localLine = 0_lnum;
    QByteArray carry;
    bool firstBlock = true;

    QTextCodec* codec = QTextCodec::codecForName( "UTF-8" );
    EncodingParameters params( codec );

    const int beforeCount = effectiveContext.before;
    const int afterCount = effectiveContext.after;
    struct LineTuple {
        OffsetInFile start;
        OffsetInFile end;
        LineNumber localLine;
        LineLength length;
    };
    std::vector<LineTuple> beforeRing;
    if ( beforeCount > 0 ) {
        beforeRing.reserve( static_cast<size_t>( beforeCount ) );
    }
    int afterRemaining = 0;
    LineNumber lastEmittedLocalLine = 0_lnum;
    bool haveEmittedRow = false;

    std::vector<qint64> pendingLineEnds;
    const auto flushLineEnds = [ & ]() {
        if ( !pendingLineEnds.empty() && hooks.onLineEndsBatch ) {
            hooks.onLineEndsBatch( pendingLineEnds.data(), pendingLineEnds.size() );
        }
        pendingLineEnds.clear();
    };
    const auto retainLineEnd = [ & ]( qint64 endOffset ) {
        if ( !hooks.onLineEndsBatch ) {
            return;
        }
        if ( pendingLineEnds.capacity() == 0 ) {
            pendingLineEnds.reserve( kLineEndBatchSize );
        }
        pendingLineEnds.push_back( endOffset );
        if ( pendingLineEnds.size() == kLineEndBatchSize ) {
            flushLineEnds();
        }
    };

    const auto recordLine = [ & ]( std::string_view lineView, OffsetInFile startByte,
                                   OffsetInFile endByte ) {
        std::optional<SearchableLogData::RawLines> normalized;
        lineView = normalizeRecordToUtf8( lineView, localLine, params,
                                          options.search.interpretation, normalized );
        const bool isMatch = matcher.hasMatch( lineView );
        retainLineEnd( endByte.get() );
        summary.totalLines = LinesCount( localLine.get() + 1 );
        if ( !isMatch && beforeCount == 0 && afterRemaining <= 0 ) {
            return;
        }
        const LineLength visibleLength = getUntabifiedLength( lineView );
        if ( isMatch ) {
            if ( beforeCount > 0 ) {
                for ( const auto& preceding : beforeRing ) {
                    if ( !haveEmittedRow || preceding.localLine > lastEmittedLocalLine ) {
                        if ( hooks.onMatch ) {
                            hooks.onMatch( SingleFileMatchRecord{
                                preceding.localLine, preceding.start, preceding.end,
                                preceding.length, SingleFileRecordRole::Context } );
                        }
                        lastEmittedLocalLine = preceding.localLine;
                        haveEmittedRow = true;
                    }
                }
                beforeRing.clear();
            }
            if ( hooks.onMatch ) {
                hooks.onMatch( SingleFileMatchRecord{ localLine, startByte, endByte, visibleLength,
                                                      SingleFileRecordRole::Match } );
            }
            lastEmittedLocalLine = localLine;
            haveEmittedRow = true;
            afterRemaining = afterCount;
        }
        else {
            if ( beforeCount > 0 ) {
                beforeRing.push_back( LineTuple{ startByte, endByte, localLine, visibleLength } );
                if ( static_cast<int>( beforeRing.size() ) > beforeCount ) {
                    beforeRing.erase( beforeRing.begin() );
                }
            }
            if ( afterRemaining > 0 ) {
                if ( !haveEmittedRow || localLine > lastEmittedLocalLine ) {
                    if ( hooks.onMatch ) {
                        hooks.onMatch( SingleFileMatchRecord{ localLine, startByte, endByte,
                                                              visibleLength,
                                                              SingleFileRecordRole::Context } );
                    }
                    lastEmittedLocalLine = localLine;
                    haveEmittedRow = true;
                }
                --afterRemaining;
            }
        }
    };

    QByteArray block = file.read( effectiveBlockSize );
    while ( !block.isEmpty() ) {
        if ( firstBlock ) {
            firstBlock = false;
            const std::string_view blockSample( block.constData(),
                                                static_cast<size_t>( block.size() ) );
            const auto probe = probeTextSample( blockSample, options.defaultEncodingMib,
                                                options.binaryDetectionWindow );
            if ( probe.isBinary ) {
                summary.skippedBinary = true;
                return summary;
            }
            if ( probe.codec != nullptr ) {
                codec = probe.codec;
                params = probe.params;
                summary.sourceCodec = codec;
                if ( hooks.onCodecDetected ) {
                    hooks.onCodecDetected( codec );
                }
            }
        }

        if ( hooks.onRawBytes ) {
            hooks.onRawBytes( block );
        }
        const char* const blockData = block.constData();
        const auto blockSize = static_cast<int>( block.size() );
        int scanFrom = 0;
        while ( true ) {
            int lineFeedPos = -1;
            if ( params.lineFeedWidth == 1 ) {
                lineFeedPos = static_cast<int>( block.indexOf( '\n', scanFrom ) );
            }
            else {
                if ( !carry.isEmpty() ) {
                    const auto carrySize = static_cast<int>( carry.size() );
                    const int tailLen = std::min<int>( carrySize, params.lineFeedWidth - 1 );
                    const QByteArray seam
                        = carry.right( tailLen ) + block.left( params.lineFeedWidth );
                    const std::string_view seamView( seam.constData(),
                                                     static_cast<size_t>( seam.size() ) );
                    const auto seamFeed
                        = klogg::encoding::findNextMultiByteDelimeter( params, seamView, '\n' );
                    if ( seamFeed != std::string_view::npos
                         && seamFeed < static_cast<size_t>( tailLen ) ) {
                        const int lineFeedInCarry
                            = carrySize - tailLen + static_cast<int>( seamFeed );
                        const int contentEnd = lineFeedInCarry - params.lineFeedIndex;
                        const int feedEnd
                            = lineFeedInCarry + ( params.lineFeedWidth - params.lineFeedIndex );

                        const std::string_view lineView( carry.constData(),
                                                         static_cast<size_t>( contentEnd ) );
                        recordLine( lineView, lineStartAbs,
                                    OffsetInFile( lineStartAbs.get() + feedEnd ) );
                        ++localLine;
                        lineStartAbs = OffsetInFile( lineStartAbs.get() + feedEnd );
                        carry.clear();
                        scanFrom = std::max( feedEnd - carrySize, 0 );
                        if ( isStopped( hooks.shouldStop ) ) {
                            flushLineEnds();
                            return summary;
                        }
                        continue;
                    }
                }

                const std::string_view blockView( blockData + scanFrom,
                                                  static_cast<size_t>( blockSize - scanFrom ) );
                const auto found
                    = klogg::encoding::findNextMultiByteDelimeter( params, blockView, '\n' );
                lineFeedPos
                    = ( found == std::string_view::npos ) ? -1 : scanFrom + static_cast<int>( found );
            }

            if ( lineFeedPos < 0 ) {
                carry += block.mid( scanFrom, blockSize - scanFrom );
                break;
            }

            const int lineContentEnd = lineFeedPos - params.lineFeedIndex;
            const int lineFeedEnd = lineFeedPos + ( params.lineFeedWidth - params.lineFeedIndex );

            std::string_view lineView;
            QByteArray joined;
            if ( carry.isEmpty() ) {
                lineView = std::string_view( blockData + scanFrom,
                                             static_cast<size_t>( lineContentEnd - scanFrom ) );
            }
            else {
                joined = carry
                         + QByteArray::fromRawData( blockData + scanFrom,
                                                    lineContentEnd - scanFrom );
                lineView
                    = std::string_view( joined.constData(), static_cast<size_t>( joined.size() ) );
            }

            recordLine( lineView, lineStartAbs, OffsetInFile( fileOffset.get() + lineFeedEnd ) );
            ++localLine;
            carry.clear();
            lineStartAbs = OffsetInFile( fileOffset.get() + lineFeedEnd );
            scanFrom = lineFeedEnd;

            if ( isStopped( hooks.shouldStop ) ) {
                flushLineEnds();
                return summary;
            }
        }

        fileOffset = OffsetInFile( fileOffset.get() + blockSize );
        if ( isStopped( hooks.shouldStop ) ) {
            flushLineEnds();
            return summary;
        }
        block = file.read( effectiveBlockSize );
    }

    if ( !carry.isEmpty() ) {
        const std::string_view lineView( carry.constData(), static_cast<size_t>( carry.size() ) );
        recordLine( lineView, lineStartAbs, fileOffset );
    }

    if ( file.error() != QFileDevice::NoError ) {
        summary.readError = true;
    }
    flushLineEnds();
    return summary;
}

} // namespace klogg::search
