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

#include "boundedlinestorage.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>

#include "encodingutils.h"

namespace klogg {
namespace {
constexpr size_t MinCheckpoints = 4;
constexpr qint64 SparseScanChunkBytes = 64 * 1024;
constexpr uint64_t CompressedBlockLines = 128;

size_t computeMaxCheckpoints( size_t memoryBudget ) noexcept
{
    const size_t raw = memoryBudget / sizeof( OffsetInFile );
    const size_t even = raw & ~size_t{ 1 };
    return std::max( MinCheckpoints, even );
}

size_t computeExactTransitionBytes( size_t memoryBudget ) noexcept
{
    // Leave headroom for CompressedLinePositionStorage's internal vector
    // growth so resident index storage stays within `memoryBudget`.
    return memoryBudget / 2;
}
} // namespace

BoundedLinePositionStorage::BoundedLinePositionStorage( size_t memoryBudget, bool preferCompressed )
    : memoryBudget_( std::max( memoryBudget, MinCheckpoints * sizeof( OffsetInFile ) ) )
    , maxCheckpoints_( computeMaxCheckpoints( memoryBudget_ ) )
    , exactTransitionBytes_( computeExactTransitionBytes( memoryBudget_ ) )
    , mode_( preferCompressed ? Mode::CompressedExact : Mode::UncompressedExact )
{
}

void BoundedLinePositionStorage::pushCheckpoint( OffsetInFile pos )
{
    if ( checkpoints_.size() == checkpoints_.capacity() ) {
        const size_t doubled = checkpoints_.capacity() == 0
                                   ? std::min<size_t>( 16, maxCheckpoints_ )
                                   : ( checkpoints_.capacity() > maxCheckpoints_ / 2
                                           ? maxCheckpoints_
                                           : checkpoints_.capacity() * 2 );
        checkpoints_.reserve( std::min( maxCheckpoints_, std::max( checkpoints_.size() + 1, doubled ) ) );
    }
    checkpoints_.push_back( pos );
}

void BoundedLinePositionStorage::decimate()
{
    size_t writeIdx = 0;
    for ( size_t readIdx = 0; readIdx < checkpoints_.size(); readIdx += 2 ) {
        checkpoints_[ writeIdx++ ] = checkpoints_[ readIdx ];
    }
    checkpoints_.resize( writeIdx );
    stride_ *= 2;
}

void BoundedLinePositionStorage::transitionToSparse()
{
    uint64_t nextStride = 2;
    while ( ( nbLines_.get() / nextStride ) + 1 > maxCheckpoints_ ) {
        nextStride *= 2;
    }

    klogg::vector<OffsetInFile> nextCheckpoints;
    const size_t initialCount = static_cast<size_t>( ( nbLines_.get() / nextStride ) + 1 );
    nextCheckpoints.reserve( std::min( maxCheckpoints_, std::max( initialCount, size_t{ 16 } ) ) );
    nextCheckpoints.push_back( 0_offset );
    if ( mode_ == Mode::CompressedExact ) {
        for ( uint64_t lineIdx = nextStride; lineIdx <= nbLines_.get(); lineIdx += nextStride ) {
            nextCheckpoints.push_back( compressed_.at( LineNumber( lineIdx - 1 ) ) );
        }
        compressed_ = CompressedLinePositionStorage{};
    }
    else if ( mode_ == Mode::UncompressedExact ) {
        for ( uint64_t lineIdx = nextStride; lineIdx <= nbLines_.get(); lineIdx += nextStride ) {
            nextCheckpoints.push_back( uncompressed_[ static_cast<size_t>( lineIdx - 1 ) ] );
        }
        klogg::vector<OffsetInFile>{}.swap( uncompressed_ );
    }

    checkpoints_ = std::move( nextCheckpoints );
    stride_ = nextStride;
    mode_ = Mode::Sparse;
}

void BoundedLinePositionStorage::append( OffsetInFile pos )
{
    if ( nbLines_.get() > 0 && pos <= lastPos_ ) {
        throw std::invalid_argument( "Line end offsets must be strictly increasing" );
    }

    if ( mode_ == Mode::CompressedExact ) {
        const uint64_t indexInBlock = nbLines_.get() % CompressedBlockLines;
        if ( indexInBlock == 0 ) {
            compressedBlockFirstPos_ = pos;
        }
        else {
            const auto delta = pos.get() - compressedBlockFirstPos_.get();
            if ( delta < 0
                 || static_cast<uint64_t>( delta )
                        > static_cast<uint64_t>( std::numeric_limits<uint32_t>::max() ) ) {
                // CompressedLinePositionStorage narrows per-block relative offsets
                // to uint32_t; switch to full-width sparse checkpoints before overflow.
                transitionToSparse();
            }
        }
    }

    if ( mode_ == Mode::CompressedExact ) {
        compressed_.append( pos );
        ++nbLines_;
        lastPos_ = pos;
        if ( ( nbLines_.get() % CompressedBlockLines == 0 || exactTransitionBytes_ < 1024 )
             && compressed_.allocatedSize() > exactTransitionBytes_ ) {
            transitionToSparse();
        }
        return;
    }

    if ( mode_ == Mode::UncompressedExact ) {
        if ( uncompressed_.size() >= maxCheckpoints_ ) {
            transitionToSparse();
        }
        else {
            if ( uncompressed_.size() == uncompressed_.capacity() ) {
                const size_t doubled = uncompressed_.capacity() == 0
                                           ? std::min<size_t>( 16, maxCheckpoints_ )
                                           : ( uncompressed_.capacity() > maxCheckpoints_ / 2
                                                   ? maxCheckpoints_
                                                   : uncompressed_.capacity() * 2 );
                uncompressed_.reserve(
                    std::min( maxCheckpoints_, std::max( uncompressed_.size() + 1, doubled ) ) );
            }
            uncompressed_.push_back( pos );
            ++nbLines_;
            lastPos_ = pos;
            return;
        }
    }

    ++nbLines_;
    lastPos_ = pos;
    if ( ( nbLines_.get() & ( stride_ - 1 ) ) == 0 ) {
        if ( checkpoints_.size() >= maxCheckpoints_ ) {
            decimate();
        }
        pushCheckpoint( pos );
    }
}

void BoundedLinePositionStorage::appendList( const klogg::vector<OffsetInFile>& positions )
{
    for ( const auto pos : positions ) {
        append( pos );
    }
}

size_t BoundedLinePositionStorage::allocatedSize() const noexcept
{
    switch ( mode_ ) {
    case Mode::CompressedExact:
        return compressed_.allocatedSize();
    case Mode::UncompressedExact:
        return uncompressed_.capacity() * sizeof( OffsetInFile );
    case Mode::Sparse:
        return checkpoints_.capacity() * sizeof( OffsetInFile );
    }
    return 0;
}

std::optional<OffsetInFile> BoundedLinePositionStorage::lineEndFromMetadata( LineNumber line ) const
{
    if ( line >= nbLines_ ) {
        return std::nullopt;
    }
    if ( mode_ == Mode::CompressedExact ) {
        return compressed_.at( line );
    }
    if ( mode_ == Mode::UncompressedExact ) {
        return uncompressed_[ static_cast<size_t>( line.get() ) ];
    }
    if ( line.get() + 1 == nbLines_.get() ) {
        return lastPos_;
    }
    if ( ( ( line.get() + 1 ) & ( stride_ - 1 ) ) == 0 ) {
        const size_t cpIdx = static_cast<size_t>( ( line.get() + 1 ) / stride_ );
        if ( cpIdx < checkpoints_.size() ) {
            return checkpoints_[ cpIdx ];
        }
    }
    klogg::vector<OffsetInFile> cached;
    if ( lookupCache( line, 1_lcount, cached ) && !cached.empty() ) {
        return cached.front();
    }
    return std::nullopt;
}

bool BoundedLinePositionStorage::lookupCache( LineNumber first, LinesCount count,
                                              klogg::vector<OffsetInFile>& out ) const
{
    const std::lock_guard<std::mutex> lock( cacheMutex_ );
    for ( auto& slot : windowCache_ ) {
        if ( !slot.ends.empty() && first.get() >= slot.firstLine
             && first.get() + count.get() <= slot.firstLine + slot.ends.size() ) {
            slot.lastUse = ++cacheClock_;
            const auto offset = static_cast<size_t>( first.get() - slot.firstLine );
            out.assign( slot.ends.begin() + static_cast<std::ptrdiff_t>( offset ),
                        slot.ends.begin()
                            + static_cast<std::ptrdiff_t>( offset + static_cast<size_t>( count.get() ) ) );
            return true;
        }
    }
    return false;
}

void BoundedLinePositionStorage::insertCache( uint64_t firstLine,
                                              klogg::vector<OffsetInFile> ends ) const
{
    if ( ends.empty() || ends.size() > MaxCachedWindowLines ) {
        return;
    }
    const std::lock_guard<std::mutex> lock( cacheMutex_ );
    size_t victim = 0;
    uint64_t oldest = std::numeric_limits<uint64_t>::max();
    for ( size_t idx = 0; idx < windowCache_.size(); ++idx ) {
        if ( windowCache_[ idx ].ends.empty() ) {
            victim = idx;
            break;
        }
        if ( windowCache_[ idx ].lastUse < oldest ) {
            oldest = windowCache_[ idx ].lastUse;
            victim = idx;
        }
    }
    windowCache_[ victim ].firstLine = firstLine;
    windowCache_[ victim ].lastUse = ++cacheClock_;
    windowCache_[ victim ].ends = std::move( ends );
}

klogg::vector<OffsetInFile> BoundedLinePositionStorage::resolveSparseWindow(
    uint64_t windowFirst, uint64_t windowCount, const ByteReader& reader,
    const EncodingParameters& encodingParams ) const
{
    if ( !reader ) {
        throw std::runtime_error( "Byte reader is unavailable for sparse line resolution" );
    }
    const uint64_t cpIdx = windowFirst / stride_;
    if ( cpIdx >= checkpoints_.size() ) {
        throw std::out_of_range( "Sparse checkpoint index is out of range" );
    }

    uint64_t currentLine = cpIdx * stride_;
    qint64 scanOffset = checkpoints_[ cpIdx ].get();
    const uint64_t targetEndLine = windowFirst + windowCount;

    // Tight upper byte bound so we never read past the next known checkpoint.
    const uint64_t endCpIdx = ( targetEndLine + stride_ - 1 ) / stride_;
    const qint64 maxByteOffset = endCpIdx < checkpoints_.size()
                                     ? checkpoints_[ endCpIdx ].get()
                                     : lastPos_.get();

    klogg::vector<OffsetInFile> resolved;
    resolved.reserve( static_cast<size_t>( windowCount ) );

    const int lfWidth = std::max( 1, encodingParams.lineFeedWidth );
    const int lfIndex = encodingParams.lineFeedIndex;

    klogg::vector<char> chunkBuf;
    chunkBuf.resize( static_cast<size_t>( SparseScanChunkBytes ) + static_cast<size_t>( lfWidth ) );
    size_t carrySize = 0;

    while ( currentLine < targetEndLine && scanOffset < maxByteOffset ) {
        const qint64 remaining = maxByteOffset - scanOffset;
        const qint64 toRead = std::min( SparseScanChunkBytes, remaining );
        const qint64 bytesRead = reader( scanOffset, chunkBuf.data() + carrySize, toRead );
        if ( bytesRead <= 0 ) {
            throw std::runtime_error( "Cannot read source bytes for sparse line resolution" );
        }

        const qint64 bufStartOffset = scanOffset - static_cast<qint64>( carrySize );
        const size_t totalSize = carrySize + static_cast<size_t>( bytesRead );
        size_t pos = 0;

        while ( currentLine < targetEndLine && pos < totalSize ) {
            const std::string_view view( chunkBuf.data() + pos, totalSize - pos );
            const auto found = lfWidth == 1
                                   ? klogg::encoding::findNextSingleByteDelimeter(
                                         encodingParams, view, '\n' )
                                   : klogg::encoding::findNextMultiByteDelimeter(
                                         encodingParams, view, '\n' );
            if ( found == std::string_view::npos ) {
                break;
            }
            const size_t feedEndInBuf = pos + found + static_cast<size_t>( lfWidth - lfIndex );
            if ( feedEndInBuf > totalSize ) {
                // Multi-byte LF straddles the chunk boundary; carry tail to next read.
                break;
            }
            const qint64 absLineEnd = bufStartOffset + static_cast<qint64>( feedEndInBuf );
            if ( currentLine >= windowFirst ) {
                resolved.emplace_back( absLineEnd );
            }
            ++currentLine;
            pos = feedEndInBuf;
        }

        scanOffset += bytesRead;
        if ( lfWidth > 1 && pos < totalSize ) {
            const size_t keep = std::min( totalSize - pos, static_cast<size_t>( lfWidth - 1 ) );
            std::memmove( chunkBuf.data(), chunkBuf.data() + totalSize - keep, keep );
            carrySize = keep;
        }
        else {
            carrySize = 0;
        }
    }

    if ( resolved.size() != static_cast<size_t>( windowCount ) ) {
        throw std::runtime_error( "Sparse line resolution ended before target line" );
    }
    return resolved;
}

OffsetInFile BoundedLinePositionStorage::at( LineNumber line, const ByteReader& reader,
                                             const EncodingParameters& encodingParams ) const
{
    if ( line >= nbLines_ ) {
        throw std::out_of_range( "Line number not in bounded storage" );
    }
    if ( const auto direct = lineEndFromMetadata( line ) ) {
        return *direct;
    }
    const auto ends = range( line, 1_lcount, reader, encodingParams );
    return ends.front();
}

klogg::vector<OffsetInFile> BoundedLinePositionStorage::range(
    LineNumber first, LinesCount count, const ByteReader& reader,
    const EncodingParameters& encodingParams ) const
{
    if ( first.get() > nbLines_.get() || count.get() > nbLines_.get() - first.get() ) {
        throw std::out_of_range( "Line range not in bounded storage" );
    }
    if ( count == 0_lcount ) {
        return {};
    }
    if ( mode_ == Mode::CompressedExact ) {
        return compressed_.range( first, count );
    }
    if ( mode_ == Mode::UncompressedExact ) {
        const auto startIdx = static_cast<std::ptrdiff_t>( first.get() );
        const auto endIdx = startIdx + static_cast<std::ptrdiff_t>( count.get() );
        return klogg::vector<OffsetInFile>( uncompressed_.begin() + startIdx,
                                            uncompressed_.begin() + endIdx );
    }
    if ( count == 1_lcount ) {
        if ( const auto direct = lineEndFromMetadata( first ) ) {
            return { *direct };
        }
    }

    klogg::vector<OffsetInFile> cached;
    if ( lookupCache( first, count, cached ) ) {
        return cached;
    }

    // For small requests (e.g., viewport painting or single-line lookups),
    // prefetch a bounded window of consecutive line ends into the LRU cache
    // so neighboring reads avoid re-scanning from the checkpoint.
    if ( count.get() <= MaxCachedWindowLines ) {
        const uint64_t cpStart = ( first.get() / stride_ ) * stride_;
        const uint64_t windowFirst
            = ( first.get() - cpStart ) + count.get() <= MaxCachedWindowLines ? cpStart : first.get();
        const uint64_t maxAvailable = nbLines_.get() - windowFirst;
        const uint64_t desiredWindow = std::min<uint64_t>(
            maxAvailable, std::min<uint64_t>( MaxCachedWindowLines,
                                              std::max<uint64_t>( count.get(), std::min<uint64_t>( stride_, 512 ) ) ) );
        const uint64_t windowCount = std::max( desiredWindow, ( first.get() - windowFirst ) + count.get() );
        if ( windowCount <= MaxCachedWindowLines ) {
            auto window = resolveSparseWindow( windowFirst, windowCount, reader, encodingParams );
            const auto sliceOffset = static_cast<std::ptrdiff_t>( first.get() - windowFirst );
            klogg::vector<OffsetInFile> result(
                window.begin() + sliceOffset,
                window.begin() + sliceOffset + static_cast<std::ptrdiff_t>( count.get() ) );
            insertCache( windowFirst, std::move( window ) );
            return result;
        }
    }

    return resolveSparseWindow( first.get(), count.get(), reader, encodingParams );
}

} // namespace klogg
