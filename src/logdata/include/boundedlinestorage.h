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

#ifndef KLOGG_BOUNDEDLINESTORAGE_H
#define KLOGG_BOUNDEDLINESTORAGE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>

#include <QtGlobal>

#include "compressedlinestorage.h"
#include "containers.h"
#include "encodingdetector.h"
#include "linetypes.h"

namespace klogg {

// Bounded-memory line-end offset index.
//
// Starts in exact SIMD-compressed mode (CompressedLinePositionStorage) while
// within its memory budget. Once the budget would be exceeded, transparently
// transitions to an adaptive-stride sparse checkpoint array whose capacity is
// strictly capped at `memoryBudget` (default 16 MiB): whenever the checkpoint
// table fills, even checkpoints are retained in-place and `stride` doubles,
// giving O(1) bounded memory for files of arbitrary size and line count.
//
// In sparse mode, exact line boundaries are resolved on demand by scanning
// forward from the nearest checkpoint via the caller's positional byte reader,
// backed by a small bounded LRU window cache for sequential/viewport reads.
class BoundedLinePositionStorage {
  public:
    static constexpr size_t DefaultMemoryBudget = size_t{ 16 } * 1024 * 1024;
    using ByteReader = std::function<qint64( qint64 offset, char* dst, qint64 maxLength )>;

    explicit BoundedLinePositionStorage( size_t memoryBudget = DefaultMemoryBudget );

    BoundedLinePositionStorage( const BoundedLinePositionStorage& ) = delete;
    BoundedLinePositionStorage& operator=( const BoundedLinePositionStorage& ) = delete;

    // Append one complete newline-terminated line end offset (strictly > previous).
    void append( OffsetInFile pos );
    void appendList( const klogg::vector<OffsetInFile>& positions );

    LinesCount size() const noexcept { return nbLines_; }
    OffsetInFile lastCompleteEnd() const noexcept { return lastPos_; }
    bool isSparse() const noexcept { return sparse_; }
    uint64_t stride() const noexcept { return stride_; }
    size_t memoryBudget() const noexcept { return memoryBudget_; }
    size_t allocatedSize() const noexcept;

    OffsetInFile at( LineNumber line, const ByteReader& reader,
                     const EncodingParameters& encodingParams ) const;
    klogg::vector<OffsetInFile> range( LineNumber first, LinesCount count,
                                       const ByteReader& reader,
                                       const EncodingParameters& encodingParams ) const;

  private:
    static constexpr size_t WindowCacheSlots = 4;
    static constexpr size_t MaxCachedWindowLines = 2048;

    struct WindowCacheEntry {
        uint64_t firstLine = 0;
        uint64_t lastUse = 0;
        klogg::vector<OffsetInFile> ends;
    };

    void transitionToSparse();
    void decimate();
    void pushCheckpoint( OffsetInFile pos );
    bool lookupCache( LineNumber first, LinesCount count,
                      klogg::vector<OffsetInFile>& out ) const;
    void insertCache( uint64_t firstLine, klogg::vector<OffsetInFile> ends ) const;
    klogg::vector<OffsetInFile> resolveSparseWindow( uint64_t windowFirst, uint64_t windowCount,
                                                     const ByteReader& reader,
                                                     const EncodingParameters& encodingParams ) const;

    size_t memoryBudget_;
    size_t maxCheckpoints_;
    size_t exactTransitionBytes_;
    bool sparse_{ false };
    uint64_t stride_{ 1 };
    LinesCount nbLines_{ 0 };
    OffsetInFile lastPos_{ 0 };

    CompressedLinePositionStorage compressed_;
    klogg::vector<OffsetInFile> checkpoints_;

    mutable std::mutex cacheMutex_;
    mutable uint64_t cacheClock_{ 0 };
    mutable std::array<WindowCacheEntry, WindowCacheSlots> windowCache_;
};

} // namespace klogg

#endif // KLOGG_BOUNDEDLINESTORAGE_H
