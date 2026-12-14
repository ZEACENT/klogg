#ifndef INDEXEDCONTENT_H
#define INDEXEDCONTENT_H

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>

#include "boundedlinestorage.h"
#include "containers.h"
#include "encodingdetector.h"
#include "linetypes.h"
#include "platform/platform_files.h"

class IndexedContentError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class IndexedContentStorage;
class FileBackedIndexedStorage;
class IndexedContentBuilder;

// A version of the bytes actually consumed by the indexer.
//
// Local single-file snapshots are file-backed: they retain an independent
// read-only OS file handle bound to the acquired inode (surviving pathname
// rename/unlink) plus a bounded adaptive line index (default 16 MiB cap),
// avoiding full-file byte copies and temporary disk spill.
//
// In-memory / spill-backed snapshots (constructed via IndexedContentBuilder(Options))
// remain available for scan arenas and synthetic content.
class IndexedContentSnapshot {
public:
    using Ptr = std::shared_ptr<const IndexedContentSnapshot>;

    uint64_t version() const { return version_; }
    uint64_t incarnation() const { return incarnation_; }
    qint64 byteSize() const { return byteSize_; }
    LinesCount lineCount() const;
    OffsetInFile lineEnd( LineNumber line ) const;
    klogg::vector<OffsetInFile> lineEnds( LineNumber first, LinesCount count ) const;
    const QByteArray& codecName() const { return codecName_; }
    QByteArray readBytes( qint64 offset, qint64 length ) const;
    size_t residentBytes() const;
    bool isFileBacked() const noexcept { return fileBacked_ != nullptr; }
    bool isSparseLineIndex() const noexcept;
    uint64_t lineIndexStride() const noexcept;
    std::optional<klogg::platform::FileIdentity> fileIdentity() const;
    // Returns the physical byte length of `line` only if determinable without
    // scanning payload bytes. Returns nullopt for uncached cold sparse lines.
    std::optional<uint64_t> lineBytesFromMetadata( LineNumber line ) const;
    // Explicitly materializes anonymous temporary files for named-file lifetime
    // tests. Normal snapshot reads never request or depend on spill filenames.
    QStringList spillFileNamesForTesting() const;

private:
    friend class IndexedContentBuilder;
    IndexedContentSnapshot() = default;
    std::shared_ptr<IndexedContentStorage> bytes_;
    std::shared_ptr<IndexedContentStorage> boundaries_;
    std::shared_ptr<FileBackedIndexedStorage> fileBacked_;
    uint64_t version_{};
    uint64_t incarnation_{};
    qint64 byteSize_{};
    LinesCount completeLines_{};
    bool fakeFinalLF_{};
    QByteArray codecName_;
};

// One indexer writes; published versions may be read concurrently.
// File-backed builders never copy payload bytes or create temporary spill files.
class IndexedContentBuilder {
public:
    struct Options {
        size_t byteMemoryBudget = size_t{ 8 } * 1024 * 1024;
        size_t boundaryMemoryBudget = size_t{ 1024 } * 1024;
        QString temporaryDirectory;
    };

    IndexedContentBuilder();
    explicit IndexedContentBuilder( const Options& options );
    explicit IndexedContentBuilder( const IndexedContentSnapshot::Ptr& previous );

    static IndexedContentBuilder createFileBacked(
        std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle,
        EncodingParameters encodingParams,
        size_t lineIndexMemoryBudget = klogg::BoundedLinePositionStorage::DefaultMemoryBudget,
        bool preferCompressed = true,
        std::optional<klogg::platform::FileIdentity> fileIdentity = std::nullopt );

    void setEncodingParameters( const EncodingParameters& encodingParams );
    bool isFileBacked() const noexcept { return fileBacked_ != nullptr; }
    qint64 lastCompleteEnd() const noexcept { return lastCompleteEnd_; }
    void rebindFileHandle( std::shared_ptr<klogg::platform::SharedReadOnlyHandle> handle,
                           std::optional<klogg::platform::FileIdentity> fileIdentity );

    void appendBlock( qint64 offset, const char* bytes, size_t size,
                      const klogg::vector<OffsetInFile>& completeLineEnds );
    // Zero-copy streaming helpers for file-backed indexing: append line-end
    // batches directly into the bounded line index without copying payload bytes.
    void appendFileLineEnds( const OffsetInFile* ends, size_t count, qint64 blockEndOffset );
    void advanceFileExtent( qint64 offset, size_t size );

    IndexedContentSnapshot::Ptr snapshot( const QByteArray& codecName,
                                          bool fakeFinalLF = false ) const;

private:
    struct FileBackedTag {};
    explicit IndexedContentBuilder( FileBackedTag ) noexcept {}
    std::shared_ptr<IndexedContentStorage> bytes_;
    std::shared_ptr<IndexedContentStorage> boundaries_;
    std::shared_ptr<FileBackedIndexedStorage> fileBacked_;
    qint64 byteSize_{};
    LinesCount completeLines_{};
    qint64 lastCompleteEnd_{};
};

#endif
