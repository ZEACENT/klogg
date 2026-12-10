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

#include "pagedsearchresults.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <vector>

#include <QDir>
#include <QTemporaryFile>

namespace klogg {
namespace {

constexpr size_t MinBudgetBytes = 4096;
constexpr uint32_t ByteRefreshInterval = 1024;

class SpillPool {
  public:
    explicit SpillPool( QString temporaryDirectory )
        : temporaryDirectory_( std::move( temporaryDirectory ) )
    {
    }

    std::pair<qint64, qint64> writeChunk( const roaring::Roaring& chunk )
    {
        const size_t byteCount = chunk.getSizeInBytes( true );
        std::vector<char> serialized( byteCount );
        const size_t writtenBytes = chunk.write( serialized.data(), true );

        const std::lock_guard<std::mutex> lock( mutex_ );
        ensureOpenLocked();
        if ( !file_->seek( size_ ) ) {
            throw std::runtime_error( "Cannot seek search result spill file for write" );
        }
        const qint64 offset = size_;
        qint64 written = 0;
        const auto target = static_cast<qint64>( writtenBytes );
        while ( written < target ) {
            const auto count = file_->write( serialized.data() + written, target - written );
            if ( count <= 0 ) {
                throw std::runtime_error( "Cannot write search result spill chunk: "
                                          + file_->errorString().toStdString() );
            }
            written += count;
        }
        size_ += target;
        return { offset, target };
    }

    roaring::Roaring readChunk( qint64 offset, qint64 length )
    {
        if ( offset < 0 || length <= 0 ) {
            throw std::runtime_error( "Invalid search result spill chunk bounds" );
        }
        std::vector<char> serialized( static_cast<size_t>( length ) );
        {
            const std::lock_guard<std::mutex> lock( mutex_ );
            if ( !file_ || offset > size_ || length > size_ - offset ) {
                throw std::runtime_error( "Search result spill chunk is outside retained file" );
            }
            if ( !file_->seek( offset ) ) {
                throw std::runtime_error( "Cannot seek search result spill file for read" );
            }
            qint64 total = 0;
            while ( total < length ) {
                const auto count = file_->read( serialized.data() + total, length - total );
                if ( count <= 0 ) {
                    throw std::runtime_error( "Cannot read search result spill chunk: "
                                              + file_->errorString().toStdString() );
                }
                total += count;
            }
        }
        return roaring::Roaring::readSafe( serialized.data(), serialized.size() );
    }

    QString fileNameForTesting() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return file_ ? file_->fileName() : QString{};
    }

  private:
    void ensureOpenLocked()
    {
        if ( file_ ) {
            return;
        }
        const auto directory
            = temporaryDirectory_.isEmpty() ? QDir::tempPath() : temporaryDirectory_;
        auto spill = std::make_unique<QTemporaryFile>(
            QDir( directory ).filePath( QStringLiteral( "klogg-search-XXXXXX" ) ) );
        if ( !spill->open() ) {
            throw std::runtime_error( "Cannot create search result spill file: "
                                      + spill->errorString().toStdString() );
        }
        file_ = std::move( spill );
    }

    QString temporaryDirectory_;
    mutable std::mutex mutex_;
    std::unique_ptr<QTemporaryFile> file_;
    qint64 size_{ 0 };
};

struct ResidentChunk {
    roaring::Roaring bitmap;
    mutable std::atomic<bool> shared{ false };

    ResidentChunk() = default;
    explicit ResidentChunk( roaring::Roaring&& srcBitmap )
        : bitmap( std::move( srcBitmap ) )
    {
    }
    explicit ResidentChunk( const roaring::Roaring& srcBitmap )
        : bitmap( srcBitmap )
    {
    }
};

struct ChunkEntry {
    uint64_t cardinality = 0;
    uint32_t maxLocal = 0;
    mutable size_t serializedBytes = 0;
    mutable bool bytesDirty = false;
    mutable bool optimized = false;
    uint32_t mutationsSinceRefresh = 0;
    mutable std::shared_ptr<ResidentChunk> resident;
    std::shared_ptr<SpillPool> spillPool;
    qint64 spillOffset = -1;
    qint64 spillSize = 0;
    mutable uint64_t lastAccess = 0;

    bool isSpilled() const noexcept { return spillOffset >= 0 && spillPool != nullptr; }
    bool isResident() const noexcept { return resident != nullptr; }
};

} // namespace

struct PagedSearchResultSet::Impl {
    Options options;
    uint64_t totalCardinality = 0;
    mutable size_t totalBytes = 0;
    mutable size_t residentBytes = 0;
    mutable size_t spilledCount = 0;
    mutable std::atomic<bool> hasEverSpilled{ false };
    mutable std::atomic<bool> frozen{ false };
    mutable uint64_t lruClock = 0;
    mutable std::mutex cacheMutex;
    std::shared_ptr<SpillPool> spillPool;
    std::map<uint64_t, ChunkEntry> chunks;

    explicit Impl( Options opts = {} )
        : options( std::move( opts ) )
    {
        options.memoryBudget = std::max( options.memoryBudget, MinBudgetBytes );
    }

    Impl( const Impl& other )
        : Impl( other, std::unique_lock<std::mutex>( other.cacheMutex ) )
    {
    }

    Impl( const Impl& other, std::unique_lock<std::mutex> /*lock*/ )
        : options( ( other.refreshDirtyBytesLocked(), other.options ) )
        , totalCardinality( other.totalCardinality )
        , totalBytes( other.totalBytes )
        , residentBytes( other.residentBytes )
        , spilledCount( other.spilledCount )
        , hasEverSpilled( other.hasEverSpilled.load( std::memory_order_acquire ) )
        , lruClock( other.lruClock )
        , spillPool( other.spillPool )
        , chunks( other.chunks )
    {
        for ( const auto& [ key, entry ] : chunks ) {
            if ( entry.resident ) {
                entry.resident->shared.store( true, std::memory_order_release );
            }
        }
    }

    std::shared_ptr<SpillPool> ensureSpillPoolLocked()
    {
        if ( !spillPool ) {
            spillPool = std::make_shared<SpillPool>( options.temporaryDirectory );
        }
        return spillPool;
    }

    void updateEntryBytesLocked( const ChunkEntry& entry, size_t newBytes ) const
    {
        const size_t oldBytes = entry.serializedBytes;
        if ( newBytes <= oldBytes ) {
            const size_t diff = oldBytes - newBytes;
            totalBytes = totalBytes >= diff ? totalBytes - diff : 0;
            if ( entry.resident ) {
                residentBytes = residentBytes >= diff ? residentBytes - diff : 0;
            }
        }
        else {
            const size_t diff = newBytes - oldBytes;
            totalBytes += diff;
            if ( entry.resident ) {
                residentBytes += diff;
            }
        }
        entry.serializedBytes = newBytes;
        entry.bytesDirty = false;
    }

    void refreshDirtyBytesLocked() const
    {
        for ( const auto& [ key, entry ] : chunks ) {
            if ( entry.bytesDirty && entry.resident ) {
                updateEntryBytesLocked( entry, entry.resident->bitmap.getSizeInBytes( true ) );
            }
        }
    }

    size_t optimizeChunkLocked( const ChunkEntry& entry ) const
    {
        if ( !entry.resident || entry.optimized ) {
            return residentBytes;
        }
        if ( entry.resident->shared.load( std::memory_order_acquire ) ) {
            entry.resident = std::make_shared<ResidentChunk>( entry.resident->bitmap );
        }
        entry.resident->bitmap.runOptimize();
        updateEntryBytesLocked( entry, entry.resident->bitmap.getSizeInBytes( true ) );
        entry.optimized = true;
        return residentBytes;
    }

    void enforceBudgetLocked( uint64_t pinnedChunkKey, bool allowCreateSpill ) const
    {
        refreshDirtyBytesLocked();
        if ( residentBytes <= options.memoryBudget ) {
            return;
        }

        if ( allowCreateSpill ) {
            for ( const auto& [ key, entry ] : chunks ) {
                if ( entry.resident && !entry.optimized
                     && optimizeChunkLocked( entry ) <= options.memoryBudget ) {
                    return;
                }
            }
        }

        while ( residentBytes > options.memoryBudget ) {
            const ChunkEntry* victim = nullptr;
            uint64_t oldestAccess = std::numeric_limits<uint64_t>::max();
            for ( const auto& [ key, entry ] : chunks ) {
                if ( key == pinnedChunkKey || !entry.resident ) {
                    continue;
                }
                if ( !allowCreateSpill && !entry.isSpilled() ) {
                    continue;
                }
                if ( entry.lastAccess < oldestAccess ) {
                    oldestAccess = entry.lastAccess;
                    victim = &entry;
                }
            }
            if ( !victim ) {
                break;
            }
            if ( !victim->isSpilled() ) {
                auto* mutableVictim = const_cast<ChunkEntry*>( victim );
                auto* mutableThis = const_cast<Impl*>( this );
                auto pool = mutableThis->ensureSpillPoolLocked();
                const auto [ offset, length ] = pool->writeChunk( mutableVictim->resident->bitmap );
                mutableVictim->spillPool = std::move( pool );
                mutableVictim->spillOffset = offset;
                mutableVictim->spillSize = length;
            }
            residentBytes
                = residentBytes >= victim->serializedBytes ? residentBytes - victim->serializedBytes : 0;
            victim->resident.reset();
            ++spilledCount;
            hasEverSpilled.store( true, std::memory_order_release );
        }
    }

    std::shared_ptr<const roaring::Roaring> loadChunkLocked( uint64_t key,
                                                             const ChunkEntry& entry ) const
    {
        entry.lastAccess = ++lruClock;
        if ( entry.resident ) {
            return { entry.resident, &entry.resident->bitmap };
        }
        if ( !entry.isSpilled() ) {
            return nullptr;
        }
        auto loaded = std::make_shared<ResidentChunk>(
            entry.spillPool->readChunk( entry.spillOffset, entry.spillSize ) );
        entry.resident = loaded;
        residentBytes += entry.serializedBytes;
        if ( spilledCount > 0 ) {
            --spilledCount;
        }
        enforceBudgetLocked( key, false );
        return { loaded, &loaded->bitmap };
    }

    ChunkEntry& ensureExclusiveResidentChunkLocked( uint64_t key )
    {
        auto iter = chunks.find( key );
        if ( iter == chunks.end() ) {
            ChunkEntry entry;
            entry.resident = std::make_shared<ResidentChunk>();
            entry.lastAccess = ++lruClock;
            iter = chunks.emplace( key, std::move( entry ) ).first;
            return iter->second;
        }
        auto& entry = iter->second;
        entry.lastAccess = ++lruClock;
        if ( !entry.resident ) {
            if ( entry.isSpilled() ) {
                entry.resident = std::make_shared<ResidentChunk>(
                    entry.spillPool->readChunk( entry.spillOffset, entry.spillSize ) );
                residentBytes += entry.serializedBytes;
                if ( spilledCount > 0 ) {
                    --spilledCount;
                }
                enforceBudgetLocked( key, true );
            }
            else {
                entry.resident = std::make_shared<ResidentChunk>();
            }
        }
        else if ( entry.resident->shared.load( std::memory_order_acquire ) ) {
            entry.resident = std::make_shared<ResidentChunk>( entry.resident->bitmap );
        }
        return entry;
    }
};

PagedSearchResultSet::PagedSearchResultSet( const Options& options )
    : impl_( std::make_shared<Impl>( options ) )
{
}

PagedSearchResultSet::PagedSearchResultSet( const PagedSearchResultSet& other )
    : impl_( other.impl_ )
{
    if ( impl_ ) {
        impl_->frozen.store( true, std::memory_order_release );
    }
}

PagedSearchResultSet& PagedSearchResultSet::operator=( const PagedSearchResultSet& other )
{
    if ( this != &other ) {
        if ( other.impl_ ) {
            other.impl_->frozen.store( true, std::memory_order_release );
        }
        impl_ = other.impl_;
    }
    return *this;
}

void PagedSearchResultSet::ensureWritable()
{
    if ( !impl_ ) {
        impl_ = std::make_shared<Impl>();
    }
    else if ( impl_->frozen.load( std::memory_order_acquire ) ) {
        impl_ = std::make_shared<Impl>( *impl_ );
    }
}

std::shared_ptr<const roaring::Roaring> PagedSearchResultSet::loadChunkForRead(
    uint64_t chunkKey ) const
{
    if ( !impl_ ) {
        return nullptr;
    }
    if ( !impl_->hasEverSpilled.load( std::memory_order_acquire ) ) {
        const auto iter = impl_->chunks.find( chunkKey );
        if ( iter == impl_->chunks.end() || !iter->second.resident ) {
            return nullptr;
        }
        return { iter->second.resident, &iter->second.resident->bitmap };
    }
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    const auto iter = impl_->chunks.find( chunkKey );
    if ( iter == impl_->chunks.end() ) {
        return nullptr;
    }
    return impl_->loadChunkLocked( chunkKey, iter->second );
}

size_t PagedSearchResultSet::chunkCount() const noexcept
{
    return impl_ ? impl_->chunks.size() : 0;
}

uint64_t PagedSearchResultSet::chunkKeyAt( size_t index ) const
{
    auto iter = impl_->chunks.begin();
    std::advance( iter, static_cast<std::ptrdiff_t>( index ) );
    return iter->first;
}

void PagedSearchResultSet::add( uint64_t value )
{
    (void)addChecked( value );
}

bool PagedSearchResultSet::addChecked( uint64_t value )
{
    ensureWritable();
    const uint64_t key = value >> ChunkShift;
    const auto local = static_cast<uint32_t>( value & ChunkMask );
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    auto& entry = impl_->ensureExclusiveResidentChunkLocked( key );
    if ( !entry.resident->bitmap.addChecked( local ) ) {
        if ( entry.cardinality == 0 ) {
            impl_->chunks.erase( key );
        }
        return false;
    }
    const bool wasEmpty = entry.cardinality == 0;
    ++entry.cardinality;
    ++impl_->totalCardinality;
    if ( wasEmpty || local > entry.maxLocal ) {
        entry.maxLocal = local;
    }
    entry.optimized = false;
    entry.bytesDirty = true;
    entry.spillPool.reset();
    entry.spillOffset = -1;
    entry.spillSize = 0;
    ++entry.mutationsSinceRefresh;
    if ( wasEmpty || entry.mutationsSinceRefresh >= ByteRefreshInterval ) {
        entry.mutationsSinceRefresh = 0;
        impl_->updateEntryBytesLocked( entry, entry.resident->bitmap.getSizeInBytes( true ) );
        impl_->enforceBudgetLocked( key, true );
    }
    return true;
}

void PagedSearchResultSet::addRange( uint64_t minInclusive, uint64_t maxExclusive )
{
    if ( minInclusive >= maxExclusive ) {
        return;
    }
    ensureWritable();
    uint64_t cursor = minInclusive;
    while ( cursor < maxExclusive ) {
        const uint64_t key = cursor >> ChunkShift;
        const uint64_t chunkBase = key << ChunkShift;
        const uint64_t chunkEnd = chunkBase + ChunkSpan;
        const uint64_t segEnd = std::min( maxExclusive, chunkEnd );
        const auto localStart = static_cast<uint64_t>( cursor - chunkBase );
        const auto localEnd = static_cast<uint64_t>( segEnd - chunkBase );

        const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
        auto& entry = impl_->ensureExclusiveResidentChunkLocked( key );
        entry.resident->bitmap.addRange( localStart, localEnd );
        entry.resident->bitmap.runOptimize();
        const uint64_t newCard = entry.resident->bitmap.cardinality();
        impl_->totalCardinality = impl_->totalCardinality - entry.cardinality + newCard;
        entry.cardinality = newCard;
        entry.maxLocal = entry.resident->bitmap.maximum();
        entry.optimized = true;
        entry.mutationsSinceRefresh = 0;
        entry.spillPool.reset();
        entry.spillOffset = -1;
        entry.spillSize = 0;
        impl_->updateEntryBytesLocked( entry, entry.resident->bitmap.getSizeInBytes( true ) );
        impl_->enforceBudgetLocked( key, true );
        cursor = segEnd;
    }
}

void PagedSearchResultSet::remove( uint64_t value )
{
    (void)removeChecked( value );
}

bool PagedSearchResultSet::removeChecked( uint64_t value )
{
    if ( !contains( value ) ) {
        return false;
    }
    ensureWritable();
    const uint64_t key = value >> ChunkShift;
    const auto local = static_cast<uint32_t>( value & ChunkMask );
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    auto iter = impl_->chunks.find( key );
    if ( iter == impl_->chunks.end() ) {
        return false;
    }
    auto& entry = impl_->ensureExclusiveResidentChunkLocked( key );
    if ( !entry.resident->bitmap.removeChecked( local ) ) {
        return false;
    }
    --entry.cardinality;
    --impl_->totalCardinality;
    if ( entry.cardinality == 0 ) {
        impl_->totalBytes = impl_->totalBytes >= entry.serializedBytes
                                ? impl_->totalBytes - entry.serializedBytes
                                : 0;
        impl_->residentBytes = impl_->residentBytes >= entry.serializedBytes
                                   ? impl_->residentBytes - entry.serializedBytes
                                   : 0;
        impl_->chunks.erase( key );
        return true;
    }
    if ( local == entry.maxLocal ) {
        entry.maxLocal = entry.resident->bitmap.maximum();
    }
    entry.optimized = false;
    entry.bytesDirty = true;
    entry.spillPool.reset();
    entry.spillOffset = -1;
    entry.spillSize = 0;
    ++entry.mutationsSinceRefresh;
    if ( entry.mutationsSinceRefresh >= ByteRefreshInterval ) {
        entry.mutationsSinceRefresh = 0;
        impl_->updateEntryBytesLocked( entry, entry.resident->bitmap.getSizeInBytes( true ) );
    }
    return true;
}

bool PagedSearchResultSet::contains( uint64_t value ) const
{
    if ( !impl_ || impl_->totalCardinality == 0 ) {
        return false;
    }
    const uint64_t key = value >> ChunkShift;
    const auto chunk = loadChunkForRead( key );
    if ( !chunk ) {
        return false;
    }
    return chunk->contains( static_cast<uint32_t>( value & ChunkMask ) );
}

uint64_t PagedSearchResultSet::cardinality() const noexcept
{
    return impl_ ? impl_->totalCardinality : 0;
}

uint64_t PagedSearchResultSet::maximum() const
{
    if ( !impl_ || impl_->chunks.empty() ) {
        return 0;
    }
    const auto& [ key, entry ] = *impl_->chunks.rbegin();
    return ( key << ChunkShift ) | static_cast<uint64_t>( entry.maxLocal );
}

uint64_t PagedSearchResultSet::rank( uint64_t value ) const
{
    if ( !impl_ || impl_->totalCardinality == 0 ) {
        return 0;
    }
    const uint64_t targetKey = value >> ChunkShift;
    const auto local = static_cast<uint32_t>( value & ChunkMask );
    uint64_t total = 0;
    for ( const auto& [ key, entry ] : impl_->chunks ) {
        if ( key < targetKey ) {
            total += entry.cardinality;
        }
        else if ( key == targetKey ) {
            const auto chunk = loadChunkForRead( key );
            if ( chunk ) {
                total += chunk->rank( local );
            }
            break;
        }
        else {
            break;
        }
    }
    return total;
}

bool PagedSearchResultSet::select( uint64_t rankIndex, uint64_t* element ) const
{
    if ( !impl_ || !element || rankIndex >= impl_->totalCardinality ) {
        return false;
    }
    uint64_t remaining = rankIndex;
    for ( const auto& [ key, entry ] : impl_->chunks ) {
        if ( remaining < entry.cardinality ) {
            const auto chunk = loadChunkForRead( key );
            if ( !chunk ) {
                return false;
            }
            uint32_t local = 0;
            if ( !chunk->select( static_cast<uint32_t>( remaining ), &local ) ) {
                return false;
            }
            *element = ( key << ChunkShift ) | static_cast<uint64_t>( local );
            return true;
        }
        remaining -= entry.cardinality;
    }
    return false;
}

bool PagedSearchResultSet::isSubset( const PagedSearchResultSet& other ) const
{
    if ( cardinality() == 0 ) {
        return true;
    }
    if ( cardinality() > other.cardinality() ) {
        return false;
    }
    if ( impl_ == other.impl_ ) {
        return true;
    }
    return std::all_of(
        impl_->chunks.begin(), impl_->chunks.end(), [ this, &other ]( const auto& item ) {
            const auto& [ key, entry ] = item;
            const auto otherIt = other.impl_->chunks.find( key );
            if ( otherIt == other.impl_->chunks.end()
                 || entry.cardinality > otherIt->second.cardinality ) {
                return false;
            }
            const auto lhs = loadChunkForRead( key );
            const auto rhs = other.loadChunkForRead( key );
            if ( !lhs || !rhs ) {
                return false;
            }
            return lhs.get() == rhs.get() || lhs->isSubset( *rhs );
        } );
}

void PagedSearchResultSet::runOptimize()
{
    if ( !impl_ || impl_->chunks.empty() ) {
        return;
    }
    ensureWritable();
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    for ( auto& [ key, entry ] : impl_->chunks ) {
        if ( entry.resident && !entry.optimized ) {
            impl_->optimizeChunkLocked( entry );
        }
    }
    impl_->enforceBudgetLocked( std::numeric_limits<uint64_t>::max(), true );
}

size_t PagedSearchResultSet::getSizeInBytes( bool /*portable*/ ) const noexcept
{
    if ( !impl_ ) {
        return 0;
    }
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    impl_->refreshDirtyBytesLocked();
    return impl_->totalBytes;
}

size_t PagedSearchResultSet::residentBytes() const noexcept
{
    if ( !impl_ ) {
        return 0;
    }
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    impl_->refreshDirtyBytesLocked();
    return impl_->residentBytes;
}

size_t PagedSearchResultSet::spilledChunkCount() const noexcept
{
    if ( !impl_ ) {
        return 0;
    }
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    return impl_->spilledCount;
}

QString PagedSearchResultSet::spillFileNameForTesting() const
{
    if ( !impl_ ) {
        return {};
    }
    const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
    if ( impl_->spillPool ) {
        return impl_->spillPool->fileNameForTesting();
    }
    for ( const auto& [ key, entry ] : impl_->chunks ) {
        if ( entry.spillPool ) {
            const auto name = entry.spillPool->fileNameForTesting();
            if ( !name.isEmpty() ) {
                return name;
            }
        }
    }
    return {};
}

PagedSearchResultSet& PagedSearchResultSet::operator|=( const PagedSearchResultSet& other )
{
    if ( !other.impl_ || other.impl_->totalCardinality == 0 || impl_ == other.impl_ ) {
        return *this;
    }
    if ( !impl_ || impl_->totalCardinality == 0 ) {
        if ( !impl_ ) {
            other.impl_->frozen.store( true, std::memory_order_release );
            impl_ = other.impl_;
            return *this;
        }
        if ( impl_->options.memoryBudget == other.impl_->options.memoryBudget
             && impl_->options.temporaryDirectory == other.impl_->options.temporaryDirectory ) {
            other.impl_->frozen.store( true, std::memory_order_release );
            impl_ = other.impl_;
            return *this;
        }
    }

    ensureWritable();
    {
        const std::lock_guard<std::mutex> otherLock( other.impl_->cacheMutex );
        other.impl_->refreshDirtyBytesLocked();
    }
    for ( const auto& [ key, otherEntry ] : other.impl_->chunks ) {
        const auto existingIt = impl_->chunks.find( key );
        if ( existingIt == impl_->chunks.end() ) {
            ChunkEntry adopted;
            {
                const std::lock_guard<std::mutex> otherLock( other.impl_->cacheMutex );
                if ( otherEntry.resident ) {
                    otherEntry.resident->shared.store( true, std::memory_order_release );
                }
                adopted = otherEntry;
            }
            const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
            adopted.lastAccess = ++impl_->lruClock;
            impl_->totalCardinality += adopted.cardinality;
            impl_->totalBytes += adopted.serializedBytes;
            if ( adopted.resident ) {
                impl_->residentBytes += adopted.serializedBytes;
            }
            else {
                ++impl_->spilledCount;
                impl_->hasEverSpilled.store( true, std::memory_order_release );
            }
            impl_->chunks.emplace( key, std::move( adopted ) );
            impl_->enforceBudgetLocked( key, true );
            continue;
        }

        std::shared_ptr<ResidentChunk> rhsResident;
        {
            const std::lock_guard<std::mutex> otherLock( other.impl_->cacheMutex );
            rhsResident = otherEntry.resident;
        }
        if ( rhsResident ) {
            const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
            if ( existingIt->second.resident == rhsResident ) {
                continue;
            }
        }

        const auto rhsChunk = other.loadChunkForRead( key );
        if ( !rhsChunk ) {
            continue;
        }
        const std::lock_guard<std::mutex> lock( impl_->cacheMutex );
        auto& entry = impl_->ensureExclusiveResidentChunkLocked( key );
        entry.resident->bitmap |= *rhsChunk;
        entry.resident->bitmap.runOptimize();
        const uint64_t newCard = entry.resident->bitmap.cardinality();
        impl_->totalCardinality = impl_->totalCardinality - entry.cardinality + newCard;
        entry.cardinality = newCard;
        entry.maxLocal = entry.resident->bitmap.maximum();
        entry.optimized = true;
        entry.mutationsSinceRefresh = 0;
        entry.spillPool.reset();
        entry.spillOffset = -1;
        entry.spillSize = 0;
        impl_->updateEntryBytesLocked( entry, entry.resident->bitmap.getSizeInBytes( true ) );
        impl_->enforceBudgetLocked( key, true );
    }
    return *this;
}

PagedSearchResultSet PagedSearchResultSet::operator|( const PagedSearchResultSet& other ) const
{
    if ( isEmpty() ) {
        return other;
    }
    if ( other.isEmpty() ) {
        return *this;
    }
    PagedSearchResultSet result( *this );
    result |= other;
    return result;
}

bool PagedSearchResultSet::operator==( const PagedSearchResultSet& other ) const
{
    if ( impl_ == other.impl_ ) {
        return true;
    }
    if ( cardinality() != other.cardinality() ) {
        return false;
    }
    if ( cardinality() == 0 ) {
        return true;
    }
    if ( impl_->chunks.size() != other.impl_->chunks.size() ) {
        return false;
    }
    auto lhsIt = impl_->chunks.begin();
    auto rhsIt = other.impl_->chunks.begin();
    for ( ; lhsIt != impl_->chunks.end(); ++lhsIt, ++rhsIt ) {
        if ( lhsIt->first != rhsIt->first
             || lhsIt->second.cardinality != rhsIt->second.cardinality
             || lhsIt->second.maxLocal != rhsIt->second.maxLocal ) {
            return false;
        }
        const auto lhsChunk = loadChunkForRead( lhsIt->first );
        const auto rhsChunk = other.loadChunkForRead( rhsIt->first );
        if ( !lhsChunk || !rhsChunk ) {
            return false;
        }
        if ( lhsChunk.get() == rhsChunk.get() ) {
            continue;
        }
        if ( !( *lhsChunk == *rhsChunk ) ) {
            return false;
        }
    }
    return true;
}

bool PagedSearchResultSet::iterate( bool ( *iterator )( uint64_t, void* ), void* context ) const
{
    if ( !impl_ || !iterator || impl_->totalCardinality == 0 ) {
        return true;
    }
    struct ChunkCallbackState {
        uint64_t chunkBase;
        bool ( *callback )( uint64_t, void* );
        void* context;
        bool keepGoing;
    };
    for ( const auto& [ key, entry ] : impl_->chunks ) {
        const auto chunk = loadChunkForRead( key );
        if ( !chunk ) {
            continue;
        }
        ChunkCallbackState state{ key << ChunkShift, iterator, context, true };
        chunk->iterate(
            []( uint32_t local, void* ptr ) -> bool {
                auto* callbackState = static_cast<ChunkCallbackState*>( ptr );
                if ( !callbackState->callback(
                         callbackState->chunkBase | static_cast<uint64_t>( local ),
                         callbackState->context ) ) {
                    callbackState->keepGoing = false;
                    return false;
                }
                return true;
            },
            &state );
        if ( !state.keepGoing ) {
            return false;
        }
    }
    return true;
}

PagedSearchResultSet::const_iterator::const_iterator( const PagedSearchResultSet* owner,
                                                      bool atEnd )
    : owner_( owner )
    , atEnd_( atEnd || !owner || owner->isEmpty() )
{
    if ( !atEnd_ ) {
        advanceToNextChunk();
    }
}

void PagedSearchResultSet::const_iterator::advanceToNextChunk()
{
    while ( owner_ && chunkPos_ < owner_->chunkCount() ) {
        chunkKey_ = owner_->chunkKeyAt( chunkPos_ );
        ++chunkPos_;
        pinnedChunk_ = owner_->loadChunkForRead( chunkKey_ );
        if ( pinnedChunk_ && !pinnedChunk_->isEmpty() ) {
            innerIt_.emplace( pinnedChunk_->begin() );
            innerEnd_.emplace( pinnedChunk_->end() );
            if ( *innerIt_ != *innerEnd_ ) {
                currentValue_ = ( chunkKey_ << ChunkShift ) | static_cast<uint64_t>( **innerIt_ );
                atEnd_ = false;
                return;
            }
        }
    }
    innerIt_.reset();
    innerEnd_.reset();
    pinnedChunk_.reset();
    atEnd_ = true;
}

PagedSearchResultSet::const_iterator& PagedSearchResultSet::const_iterator::operator++()
{
    if ( atEnd_ || !innerIt_ || !innerEnd_ ) {
        return *this;
    }
    ++( *innerIt_ );
    if ( *innerIt_ != *innerEnd_ ) {
        currentValue_ = ( chunkKey_ << ChunkShift ) | static_cast<uint64_t>( **innerIt_ );
    }
    else {
        advanceToNextChunk();
    }
    return *this;
}

// NOLINTNEXTLINE(cert-dcl21-cpp) -- Postfix increment returns by non-const value per C++20/readability-const-return-type.
PagedSearchResultSet::const_iterator PagedSearchResultSet::const_iterator::operator++( int )
{
    auto copy = *this;
    ++( *this );
    return copy;
}

bool PagedSearchResultSet::const_iterator::operator==( const const_iterator& other ) const noexcept
{
    if ( atEnd_ && other.atEnd_ ) {
        return true;
    }
    if ( atEnd_ != other.atEnd_ ) {
        return false;
    }
    return owner_ == other.owner_ && currentValue_ == other.currentValue_;
}

} // namespace klogg
