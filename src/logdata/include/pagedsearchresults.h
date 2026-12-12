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

#ifndef KLOGG_PAGEDSEARCHRESULTS_H
#define KLOGG_PAGEDSEARCHRESULTS_H

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>

#include <QString>

#ifndef Q_MOC_RUN
#include <roaring.hh>
#endif

namespace klogg {

// 64-bit compressed line-number set backed by chunked 2^26-line Roaring
// bitmaps (<= 8 MiB worst-case incompressible chunk) with:
//   - automatic runOptimize() RLE compression for dense/contiguous matches,
//   - copy-on-write sharing across snapshots (O(1) copy, noexcept move),
//   - a bounded resident memory budget (default 64 MiB): zero temporary disk
//     I/O while within budget; cold chunks spill lazily to a private temporary
//     file and reload on demand through an LRU cache if an extreme
//     incompressible search exceeds the budget.
class PagedSearchResultSet {
  public:
    static constexpr size_t DefaultMemoryBudget = size_t{ 64 } * 1024 * 1024;
    static constexpr uint32_t ChunkShift = 26;
    static constexpr uint64_t ChunkSpan = uint64_t{ 1 } << ChunkShift;
    static constexpr uint64_t ChunkMask = ChunkSpan - 1;

    struct Options {
        size_t memoryBudget = DefaultMemoryBudget;
        QString temporaryDirectory;
    };

    class const_iterator {
      public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = uint64_t;
        using difference_type = std::ptrdiff_t;
        using pointer = const uint64_t*;
        using reference = uint64_t;

        const_iterator() = default;
        uint64_t operator*() const { return currentValue_; }
        const_iterator& operator++();
        // NOLINTNEXTLINE(cert-dcl21-cpp) -- Postfix increment returns by non-const value per C++20/readability-const-return-type.
        const_iterator operator++( int );
        bool operator==( const const_iterator& other ) const noexcept;
        bool operator!=( const const_iterator& other ) const noexcept
        {
            return !( *this == other );
        }

      private:
        friend class PagedSearchResultSet;
        const_iterator( const PagedSearchResultSet* owner, bool atEnd );
        void advanceToNextChunk();

        const PagedSearchResultSet* owner_{ nullptr };
        size_t chunkPos_{ 0 };
        uint64_t chunkKey_{ 0 };
        std::shared_ptr<const roaring::Roaring> pinnedChunk_;
        std::optional<roaring::Roaring::const_iterator> innerIt_;
        std::optional<roaring::Roaring::const_iterator> innerEnd_;
        uint64_t currentValue_{ 0 };
        bool atEnd_{ true };
    };

    PagedSearchResultSet() noexcept = default;
    explicit PagedSearchResultSet( const Options& options );
    PagedSearchResultSet( const PagedSearchResultSet& other );
    PagedSearchResultSet& operator=( const PagedSearchResultSet& other );
    PagedSearchResultSet( PagedSearchResultSet&& other ) noexcept = default;
    PagedSearchResultSet& operator=( PagedSearchResultSet&& other ) noexcept = default;
    ~PagedSearchResultSet() = default;

    void add( uint64_t value );
    bool addChecked( uint64_t value );
    void addRange( uint64_t minInclusive, uint64_t maxExclusive );
    void remove( uint64_t value );
    bool removeChecked( uint64_t value );

    bool contains( uint64_t value ) const;
    uint64_t cardinality() const noexcept;
    bool isEmpty() const noexcept { return cardinality() == 0; }
    uint64_t maximum() const;
    uint64_t rank( uint64_t value ) const;
    bool select( uint64_t rankIndex, uint64_t* element ) const;
    bool isSubset( const PagedSearchResultSet& other ) const;

    void runOptimize();
    size_t getSizeInBytes( bool portable = true ) const noexcept;
    size_t residentBytes() const noexcept;
    size_t spilledChunkCount() const noexcept;
    QString spillFileNameForTesting() const;

    PagedSearchResultSet& operator|=( const PagedSearchResultSet& other );
    PagedSearchResultSet operator|( const PagedSearchResultSet& other ) const;
    bool operator==( const PagedSearchResultSet& other ) const;
    bool operator!=( const PagedSearchResultSet& other ) const { return !( *this == other ); }

    bool iterate( bool ( *iterator )( uint64_t, void* ), void* context ) const;

    const_iterator begin() const { return { this, false }; }
    const_iterator end() const { return { this, true }; }

  private:
    struct Impl;
    void ensureWritable();
    std::shared_ptr<const roaring::Roaring> loadChunkForRead( uint64_t chunkKey ) const;
    size_t chunkCount() const noexcept;
    uint64_t chunkKeyAt( size_t index ) const;

    std::shared_ptr<Impl> impl_;
};

} // namespace klogg

#endif // KLOGG_PAGEDSEARCHRESULTS_H
