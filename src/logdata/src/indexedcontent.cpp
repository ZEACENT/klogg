#include "indexedcontent.h"

#include <QDir>
#include <QTemporaryFile>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace {
std::atomic<uint64_t> nextContentIdentity{ 1 };
constexpr qint64 BoundaryWidth = sizeof( qint64 );

void writeAll( QFile& file, const char* bytes, qint64 size )
{
    qint64 written = 0;
    while ( written < size ) {
        const auto count = file.write( bytes + written, size - written );
        if ( count <= 0 ) {
            throw IndexedContentError( "Cannot write indexed content spill: "
                                       + file.errorString().toStdString() );
        }
        written += count;
    }
    if ( !file.flush() ) {
        throw IndexedContentError( "Cannot flush indexed content spill: "
                                   + file.errorString().toStdString() );
    }
}
} // namespace

// Logical content is append-only. Migration and seek-based file IO are guarded
// here, never by IndexingData's mutex. A snapshot freezes the readable prefix.
class IndexedContentStorage {
public:
    IndexedContentStorage( size_t memoryBudget, const QString& temporaryDirectory )
        : memoryBudget_( memoryBudget )
        , temporaryDirectory_( temporaryDirectory )
        , identity_( nextContentIdentity.fetch_add( 1, std::memory_order_relaxed ) )
    {
    }

    uint64_t identity() const { return identity_; }

    void append( qint64 expectedOffset, const char* bytes, qint64 size )
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        if ( expectedOffset != size_ || size < 0
             || size > std::numeric_limits<qint64>::max() - size_ ) {
            throw IndexedContentError( "Indexed content append is not contiguous" );
        }
        if ( size == 0 ) {
            return;
        }
        const auto nextSize = size_ + size;
        if ( !file_ && static_cast<uint64_t>( nextSize ) <= memoryBudget_ ) {
            const auto required = static_cast<size_t>( nextSize );
            if ( required > memory_.capacity() ) {
                // Explicit growth keeps allocated capacity within the budget.
                const auto growth = memory_.capacity() > memoryBudget_ / 2
                                        ? memoryBudget_ : memory_.capacity() * 2;
                memory_.reserve( std::max( required, growth ) );
            }
            memory_.insert( memory_.end(), bytes, bytes + size );
        }
        else if ( !file_ ) {
            const auto directory = temporaryDirectory_.isEmpty() ? QDir::tempPath()
                                                                  : temporaryDirectory_;
            auto spill = std::make_unique<QTemporaryFile>(
                QDir( directory ).filePath( "klogg-indexed-XXXXXX" ) );
            // QTemporaryFile creates an owner-only file and owns its deletion.
            // Keep resident bytes until the migration and new append succeed.
            if ( !spill->open() ) {
                throw IndexedContentError( "Cannot create indexed content spill: "
                                           + spill->errorString().toStdString() );
            }
            writeAll( *spill, memory_.data(), size_ );
            writeAll( *spill, bytes, size );
            file_ = std::move( spill );
            std::vector<char>{}.swap( memory_ );
        }
        else {
            if ( !file_->seek( size_ ) ) {
                throw IndexedContentError( "Cannot seek indexed content spill for append" );
            }
            writeAll( *file_, bytes, size );
        }
        size_ = nextSize;
    }

    QByteArray read( qint64 offset, qint64 length ) const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        if ( offset < 0 || offset > size_ || length < 0 || length > size_ - offset
             || length > std::numeric_limits<int>::max() ) {
            throw IndexedContentError( "Indexed content read is outside retained storage" );
        }
        if ( length == 0 ) {
            return {};
        }
        if ( !file_ ) {
            return { memory_.data() + offset, static_cast<int>( length ) };
        }
        if ( !file_->seek( offset ) ) {
            throw IndexedContentError( "Cannot seek indexed content spill for reading" );
        }
        QByteArray result( static_cast<int>( length ), Qt::Uninitialized );
        qint64 total = 0;
        while ( total < length ) {
            const auto count = file_->read( result.data() + total, length - total );
            if ( count <= 0 ) {
                throw IndexedContentError( "Cannot read retained indexed content: "
                                           + file_->errorString().toStdString() );
            }
            total += count;
        }
        return result;
    }

    qint64 size() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return size_;
    }

    size_t residentBytes() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return memory_.capacity();
    }

    QString spillFileNameForTesting() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        if ( !file_ ) {
            return {};
        }
        // On Linux, Qt may use O_TMPFILE until fileName() explicitly requests
        // a directory entry. Keep that side effect exclusive to test observation.
        auto name = file_->fileName();
        if ( name.isEmpty() ) {
            throw IndexedContentError( "Cannot materialize indexed content spill name: "
                                       + file_->errorString().toStdString() );
        }
        return name;
    }

private:
    mutable std::mutex mutex_;
    size_t memoryBudget_;
    QString temporaryDirectory_;
    uint64_t identity_;
    std::vector<char> memory_;
    std::unique_ptr<QTemporaryFile> file_;
    qint64 size_{};
};

// File-backed append-only storage for single-file indexing: holds a duplicated
// read-only OS handle (no pathname reopen, zero payload copying, zero temp
// spill) and a bounded adaptive line-position index (default 16 MiB cap).
class FileBackedIndexedStorage {
public:
    FileBackedIndexedStorage( std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle,
                              EncodingParameters encodingParams, size_t lineIndexMemoryBudget,
                              bool preferCompressed,
                              std::optional<klogg::platform::FileIdentity> fileIdentity )
        : handle_( std::move( handle ) )
        , encodingParams_( encodingParams )
        , lineIndex_( lineIndexMemoryBudget, preferCompressed )
        , fileIdentity_( fileIdentity )
        , identity_( nextContentIdentity.fetch_add( 1, std::memory_order_relaxed ) )
    {
        if ( !handle_ || !handle_->isValid() ) {
            throw IndexedContentError( "File-backed indexed content requires a valid read-only handle" );
        }
    }

    uint64_t identity() const noexcept { return identity_; }
    std::optional<klogg::platform::FileIdentity> fileIdentity() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return fileIdentity_;
    }

    void rebindHandle( std::shared_ptr<klogg::platform::SharedReadOnlyHandle> newHandle,
                       std::optional<klogg::platform::FileIdentity> newIdentity )
    {
        if ( !newHandle || !newHandle->isValid() ) {
            throw IndexedContentError( "File-backed indexed content requires a valid read-only handle" );
        }
        const std::lock_guard<std::mutex> lock( mutex_ );
        handle_ = std::move( newHandle );
        fileIdentity_ = newIdentity;
    }

    void setEncodingParameters( const EncodingParameters& encodingParams )
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        encodingParams_ = encodingParams;
    }

    void appendLineEnds( LinesCount expectedLines, const OffsetInFile* ends, size_t count )
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        if ( lineIndex_.size() != expectedLines ) {
            throw IndexedContentError( "Indexed content append does not extend the current version" );
        }
        for ( size_t idx = 0; idx < count; ++idx ) {
            lineIndex_.append( ends[ idx ] );
        }
    }

    void advanceByteSize( qint64 expectedOffset, qint64 nextSize )
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        if ( expectedOffset != byteSize_ || nextSize < byteSize_ ) {
            throw IndexedContentError( "Indexed content append is not contiguous" );
        }
        byteSize_ = nextSize;
    }

    qint64 byteSize() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return byteSize_;
    }

    LinesCount completeLines() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return lineIndex_.size();
    }

    size_t residentBytes() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return lineIndex_.allocatedSize();
    }

    bool isSparse() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return lineIndex_.isSparse();
    }

    uint64_t stride() const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return lineIndex_.stride();
    }

    std::optional<OffsetInFile> lineEndFromMetadata( LineNumber line ) const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        return lineIndex_.lineEndFromMetadata( line );
    }

    OffsetInFile lineEnd( LineNumber line ) const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        try {
            return lineIndex_.at( line, makeReader(), encodingParams_ );
        }
        catch ( const std::exception& error ) {
            throw IndexedContentError( error.what() );
        }
    }

    klogg::vector<OffsetInFile> lineEnds( LineNumber first, LinesCount count ) const
    {
        const std::lock_guard<std::mutex> lock( mutex_ );
        try {
            return lineIndex_.range( first, count, makeReader(), encodingParams_ );
        }
        catch ( const std::exception& error ) {
            throw IndexedContentError( error.what() );
        }
    }

    QByteArray readBytes( qint64 offset, qint64 length ) const
    {
        if ( offset < 0 || length < 0 || length > std::numeric_limits<int>::max() ) {
            throw IndexedContentError( "Indexed content read is outside retained storage" );
        }
        if ( length == 0 ) {
            return {};
        }
        QByteArray result( static_cast<int>( length ), Qt::Uninitialized );
        std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle;
        {
            const std::lock_guard<std::mutex> lock( mutex_ );
            handle = handle_;
        }
        QString error;
        const qint64 bytesRead = handle->readAt( offset, result.data(), length, &error );
        if ( bytesRead != length ) {
            throw IndexedContentError( "Cannot read file-backed indexed content: "
                                       + ( error.isEmpty() ? std::string{ "unexpected end of file" }
                                                           : error.toStdString() ) );
        }
        return result;
    }

private:
    klogg::BoundedLinePositionStorage::ByteReader makeReader() const
    {
        return [ handle = handle_ ]( qint64 offset, char* dst, qint64 maxLength ) -> qint64 {
            return handle->readAt( offset, dst, maxLength );
        };
    }

    mutable std::mutex mutex_;
    std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle_;
    EncodingParameters encodingParams_;
    klogg::BoundedLinePositionStorage lineIndex_;
    std::optional<klogg::platform::FileIdentity> fileIdentity_;
    uint64_t identity_;
    qint64 byteSize_{ 0 };
};

LinesCount IndexedContentSnapshot::lineCount() const
{
    // NOLINTNEXTLINE(modernize-return-braced-init-list) -- The strong typedef constructor is explicit.
    return LinesCount( completeLines_.get() + ( fakeFinalLF_ ? 1u : 0u ) );
}

OffsetInFile IndexedContentSnapshot::lineEnd( LineNumber line ) const
{
    if ( line.get() >= lineCount().get() ) {
        throw IndexedContentError( "Line is outside indexed content snapshot" );
    }
    if ( line.get() == completeLines_.get() ) {
        // NOLINTNEXTLINE(modernize-return-braced-init-list) -- The strong typedef constructor is explicit.
        return OffsetInFile( byteSize_ + 1 );
    }
    if ( fileBacked_ ) {
        return fileBacked_->lineEnd( line );
    }
    const auto bytes = boundaries_->read( static_cast<qint64>( line.get() ) * BoundaryWidth,
                                          BoundaryWidth );
    qint64 offset{};
    std::memcpy( &offset, bytes.constData(), sizeof( offset ) );
    // NOLINTNEXTLINE(modernize-return-braced-init-list) -- The strong typedef constructor is explicit.
    return OffsetInFile( offset );
}

klogg::vector<OffsetInFile> IndexedContentSnapshot::lineEnds( LineNumber first,
                                                              LinesCount count ) const
{
    if ( first.get() > lineCount().get() || count.get() > lineCount().get() - first.get()
         || count.get() > static_cast<uint64_t>( std::numeric_limits<int>::max() / BoundaryWidth ) ) {
        throw IndexedContentError( "Line range is outside indexed content snapshot" );
    }
    klogg::vector<OffsetInFile> result;
    result.reserve( static_cast<size_t>( count.get() ) );
    const auto completeCount = first.get() < completeLines_.get()
                                   ? std::min( count.get(), completeLines_.get() - first.get() )
                                   : 0;
    if ( completeCount > 0 ) {
        if ( fileBacked_ ) {
            result = fileBacked_->lineEnds( first, LinesCount( completeCount ) );
        }
        else {
            const auto bytes = boundaries_->read(
                static_cast<qint64>( first.get() ) * BoundaryWidth,
                static_cast<qint64>( completeCount ) * BoundaryWidth );
            for ( uint64_t index = 0; index < completeCount; ++index ) {
                qint64 offset{};
                std::memcpy( &offset, bytes.constData() + index * sizeof( offset ), sizeof( offset ) );
                result.emplace_back( offset );
            }
        }
    }
    if ( completeCount < count.get() ) {
        result.emplace_back( byteSize_ + 1 );
    }
    return result;
}

QByteArray IndexedContentSnapshot::readBytes( qint64 offset, qint64 length ) const
{
    if ( offset < 0 || offset > byteSize_ || length < 0 || length > byteSize_ - offset ) {
        throw IndexedContentError( "Read is outside indexed content snapshot" );
    }
    if ( fileBacked_ ) {
        return fileBacked_->readBytes( offset, length );
    }
    return bytes_->read( offset, length );
}

size_t IndexedContentSnapshot::residentBytes() const
{
    if ( fileBacked_ ) {
        return fileBacked_->residentBytes();
    }
    return bytes_->residentBytes() + boundaries_->residentBytes();
}

bool IndexedContentSnapshot::isSparseLineIndex() const noexcept
{
    return fileBacked_ ? fileBacked_->isSparse() : false;
}

uint64_t IndexedContentSnapshot::lineIndexStride() const noexcept
{
    return fileBacked_ ? fileBacked_->stride() : 1;
}

std::optional<klogg::platform::FileIdentity> IndexedContentSnapshot::fileIdentity() const
{
    return fileBacked_ ? fileBacked_->fileIdentity() : std::nullopt;
}

std::optional<uint64_t> IndexedContentSnapshot::lineBytesFromMetadata( LineNumber line ) const
{
    if ( line.get() >= lineCount().get() ) {
        throw IndexedContentError( "Line is outside indexed content snapshot" );
    }
    const auto resolveEnd = [ this ]( LineNumber target ) -> std::optional<qint64> {
        if ( target.get() == completeLines_.get() ) {
            return byteSize_;
        }
        if ( fileBacked_ ) {
            const auto meta = fileBacked_->lineEndFromMetadata( target );
            if ( !meta ) {
                return std::nullopt;
            }
            return std::min<qint64>( meta->get(), byteSize_ );
        }
        return std::min<qint64>( lineEnd( target ).get(), byteSize_ );
    };

    const auto start = line == 0_lnum ? std::optional<qint64>{ 0 } : resolveEnd( line - 1_lcount );
    if ( !start ) {
        return std::nullopt;
    }
    const auto end = resolveEnd( line );
    if ( !end ) {
        return std::nullopt;
    }
    if ( *start < 0 || *end < *start ) {
        throw IndexedContentError( "Snapshot record extent is invalid" );
    }
    return static_cast<uint64_t>( *end - *start );
}

QStringList IndexedContentSnapshot::spillFileNamesForTesting() const
{
    if ( fileBacked_ ) {
        return {};
    }
    QStringList names;
    for ( const auto& storage : { bytes_, boundaries_ } ) {
        const auto name = storage->spillFileNameForTesting();
        if ( !name.isEmpty() ) {
            names.push_back( name );
        }
    }
    return names;
}

IndexedContentBuilder::IndexedContentBuilder()
    : IndexedContentBuilder( Options{} )
{
}

IndexedContentBuilder::IndexedContentBuilder( const Options& options )
    : bytes_( std::make_shared<IndexedContentStorage>( options.byteMemoryBudget,
                                                       options.temporaryDirectory ) )
    , boundaries_( std::make_shared<IndexedContentStorage>( options.boundaryMemoryBudget,
                                                            options.temporaryDirectory ) )
{
}

IndexedContentBuilder::IndexedContentBuilder( const IndexedContentSnapshot::Ptr& previous )
{
    if ( !previous ) {
        *this = IndexedContentBuilder{};
        return;
    }
    bytes_ = previous->bytes_;
    boundaries_ = previous->boundaries_;
    fileBacked_ = previous->fileBacked_;
    byteSize_ = previous->byteSize_;
    completeLines_ = previous->completeLines_;
    if ( completeLines_.get() > 0 ) {
        lastCompleteEnd_ = previous->lineEnd( LineNumber( completeLines_.get() - 1 ) ).get();
    }
}

IndexedContentBuilder IndexedContentBuilder::createFileBacked(
    std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle,
    EncodingParameters encodingParams, size_t lineIndexMemoryBudget, bool preferCompressed,
    std::optional<klogg::platform::FileIdentity> fileIdentity )
{
    IndexedContentBuilder builder( FileBackedTag{} );
    builder.fileBacked_ = std::make_shared<FileBackedIndexedStorage>(
        std::move( handle ), encodingParams, lineIndexMemoryBudget, preferCompressed,
        fileIdentity );
    return builder;
}

void IndexedContentBuilder::setEncodingParameters( const EncodingParameters& encodingParams )
{
    if ( fileBacked_ ) {
        fileBacked_->setEncodingParameters( encodingParams );
    }
}

void IndexedContentBuilder::rebindFileHandle(
    std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle,
    std::optional<klogg::platform::FileIdentity> fileIdentity )
{
    if ( !fileBacked_ ) {
        throw IndexedContentError( "Rebinding file handle requires a file-backed builder" );
    }
    fileBacked_->rebindHandle( std::move( handle ), fileIdentity );
}

void IndexedContentBuilder::appendFileLineEnds( const OffsetInFile* ends, size_t count,
                                                qint64 blockEndOffset )
{
    if ( !fileBacked_ ) {
        throw IndexedContentError( "Streaming file line ends require a file-backed builder" );
    }
    if ( count == 0 ) {
        return;
    }
    auto previousEnd = lastCompleteEnd_;
    for ( size_t idx = 0; idx < count; ++idx ) {
        const auto end = ends[ idx ].get();
        if ( end <= previousEnd || end > blockEndOffset ) {
            throw IndexedContentError(
                "Indexed content line boundaries are not ordered within its extent" );
        }
        previousEnd = end;
    }
    fileBacked_->appendLineEnds( completeLines_, ends, count );
    completeLines_ = LinesCount( completeLines_.get() + count );
    lastCompleteEnd_ = previousEnd;
}

void IndexedContentBuilder::advanceFileExtent( qint64 offset, size_t size )
{
    if ( !fileBacked_ ) {
        throw IndexedContentError( "Advancing file extent requires a file-backed builder" );
    }
    if ( offset != byteSize_
         || size > static_cast<uint64_t>( std::numeric_limits<qint64>::max() - byteSize_ ) ) {
        throw IndexedContentError( "Indexed content append does not extend the current version" );
    }
    const auto nextSize = byteSize_ + static_cast<qint64>( size );
    fileBacked_->advanceByteSize( offset, nextSize );
    byteSize_ = nextSize;
}

void IndexedContentBuilder::appendBlock( qint64 offset, const char* bytes, size_t size,
                                         const klogg::vector<OffsetInFile>& completeLineEnds )
{
    if ( fileBacked_ ) {
        if ( offset != byteSize_
             || size > static_cast<uint64_t>( std::numeric_limits<qint64>::max() - byteSize_ )
             || fileBacked_->byteSize() != byteSize_
             || fileBacked_->completeLines() != completeLines_ ) {
            throw IndexedContentError(
                "Indexed content append does not extend the current version" );
        }
        const auto nextSize = byteSize_ + static_cast<qint64>( size );
        appendFileLineEnds( completeLineEnds.data(), completeLineEnds.size(), nextSize );
        advanceFileExtent( offset, size );
        return;
    }

    if ( offset != byteSize_
         || size > static_cast<uint64_t>( std::numeric_limits<qint64>::max() - byteSize_ )
         || ( size != 0 && !bytes ) || bytes_->size() != byteSize_
         || boundaries_->size() != static_cast<qint64>( completeLines_.get() ) * BoundaryWidth ) {
        throw IndexedContentError( "Indexed content append does not extend the current version" );
    }
    const auto nextSize = byteSize_ + static_cast<qint64>( size );
    const auto maxBoundaries
        = static_cast<uint64_t>( std::numeric_limits<qint64>::max() / BoundaryWidth );
    if ( completeLineEnds.size() > maxBoundaries - completeLines_.get() ) {
        throw IndexedContentError( "Indexed content has too many line boundaries" );
    }
    auto previousEnd = lastCompleteEnd_;
    for ( const auto end : completeLineEnds ) {
        if ( end.get() <= previousEnd || end.get() > nextSize ) {
            throw IndexedContentError(
                "Indexed content line boundaries are not ordered within its extent" );
        }
        previousEnd = end.get();
    }

    // Bound staging memory even for a block consisting entirely of newlines.
    std::array<qint64, 8192> encoded{};
    size_t copied = 0;
    while ( copied < completeLineEnds.size() ) {
        const auto count = std::min( encoded.size(), completeLineEnds.size() - copied );
        for ( size_t index = 0; index < count; ++index ) {
            encoded[ index ] = completeLineEnds[ copied + index ].get();
        }
        const auto boundaryOffset
            = static_cast<qint64>( completeLines_.get() + copied ) * BoundaryWidth;
        boundaries_->append( boundaryOffset, reinterpret_cast<const char*>( encoded.data() ),
                             static_cast<qint64>( count ) * BoundaryWidth );
        copied += count;
    }
    bytes_->append( offset, bytes, static_cast<qint64>( size ) );
    // Publish counters only when both stores have accepted the complete block.
    byteSize_ = nextSize;
    completeLines_ = LinesCount( completeLines_.get() + completeLineEnds.size() );
    lastCompleteEnd_ = previousEnd;
}

IndexedContentSnapshot::Ptr IndexedContentBuilder::snapshot( const QByteArray& codecName,
                                                             bool fakeFinalLF ) const
{
    const auto hasTail = fakeFinalLF && lastCompleteEnd_ < byteSize_;
    if ( hasTail && byteSize_ == std::numeric_limits<qint64>::max() ) {
        throw IndexedContentError( "Indexed content synthetic boundary overflows" );
    }
    auto result = std::shared_ptr<IndexedContentSnapshot>( new IndexedContentSnapshot );
    result->bytes_ = bytes_;
    result->boundaries_ = boundaries_;
    result->fileBacked_ = fileBacked_;
    result->version_ = nextContentIdentity.fetch_add( 1, std::memory_order_relaxed );
    result->incarnation_ = fileBacked_ ? fileBacked_->identity() : bytes_->identity();
    result->byteSize_ = byteSize_;
    result->completeLines_ = completeLines_;
    result->fakeFinalLF_ = hasTail;
    result->codecName_ = codecName;
    return result;
}
