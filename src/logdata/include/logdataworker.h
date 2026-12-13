/*
 * Copyright (C) 2009, 2010, 2014, 2015 Nicolas Bonnefon and other contributors
 *
 * This file is part of glogg.
 *
 * glogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * glogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with glogg.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Copyright (C) 2016 -- 2019 Anton Filimonov and other contributors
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

#ifndef LOGDATAWORKERTHREAD_H
#define LOGDATAWORKERTHREAD_H

#include "containers.h"
#include "linetypes.h"
#include <cstdint>
#include <optional>
#include <thread>
#include <utility>
#include <variant>

#include <QFile>
#include <QObject>
#include <QTextCodec>

#if !defined( Q_MOC_RUN )
#include <tbb/enumerable_thread_specific.h>
#include <tbb/flow_graph.h>
#include <tbb/task_group.h>
#endif

#include "atomicflag.h"
#include "filedigest.h"
#include "synchronization.h"

#include "encodingdetector.h"
#include "linepositionarray.h"
#include "indexedcontent.h"
#include "loadingstatus.h"
#include "indexingsettings.h"

struct IndexedHash {
    qint64 size = 0;
    quint64 fullDigest = 0;

    qint64 headerSize = 0;
    quint64 headerDigest = 0;

    qint64 tailSize = 0;
    qint64 tailOffset = 0;
    quint64 tailDigest = 0;
    bool tailHashStale = false;
};

template <typename Data, typename LockGuard>
class IndexingDataAccessor {
public:
    IndexingDataAccessor( Data data )
        : data_( data )
        , guard_( data->dataMutex_ )
    {
        // Copy the lease only after guard_ locks. The lease is destroyed after
        // guard_, so clearing the last published snapshot cannot delete a spill
        // file while holding the index mutex.
        IndexedContentSnapshot::Ptr{ data_->contentSnapshot_ }.swap( contentLease_ );
    }

    ~IndexingDataAccessor() = default;

    qint64 getIndexedSize() const
    {
        return data_->getIndexedSize();
    }

    IndexedHash getHash() const
    {
        return data_->getHash();
    }

    IndexedContentSnapshot::Ptr getContentSnapshot() const
    {
        return data_->contentSnapshot_;
    }

    void setContentSnapshot( IndexedContentSnapshot::Ptr snapshot )
    {
        data_->contentSnapshot_ = std::move( snapshot );
    }

    // Get the length of the longest line
    LineLength getMaxLength() const
    {
        return data_->getMaxLength();
    }

    // Get the total number of lines
    LinesCount getNbLines() const
    {
        return data_->getNbLines();
    }

    // Get the guessed encoding for the content.
    QTextCodec* getEncodingGuess() const
    {
        return data_->getEncodingGuess();
    }
    void setEncodingGuess( QTextCodec* codec )
    {
        data_->setEncodingGuess( codec );
    }

    QTextCodec* getForcedEncoding() const
    {
        return data_->getForcedEncoding();
    }
    void forceEncoding( QTextCodec* codec )
    {
        return data_->forceEncoding( codec );
    }

    // Atomically update indexing metadata for a processed block.
    void addAll( const klogg::vector<char>& block, LineLength length, QTextCodec* encoding )
    {
        data_->addAll( block, length, encoding );
    }

    void setHeaderHash( quint64 digest, qint64 size )
    {
        data_->hash_.headerSize = size;
        data_->hash_.headerDigest = digest;
    }

    void setTailHash( quint64 digest, qint64 offset, qint64 size )
    {
        data_->hash_.tailSize = size;
        data_->hash_.tailOffset = offset;
        data_->hash_.tailDigest = digest;
        data_->hash_.tailHashStale = false;
    }

    void markTailHashStale()
    {
        data_->hash_.tailHashStale = true;
    }

    quint64 appendManagedHeaderDigest( const char* data, size_t size, qint64 maxHeaderBytes )
    {
        if ( data_->managedHeaderBytes_ < maxHeaderBytes ) {
            const auto take = std::min<qint64>( static_cast<qint64>( size ),
                                                maxHeaderBytes - data_->managedHeaderBytes_ );
            if ( take > 0 ) {
                data_->managedHeaderDigest_.addData( data, static_cast<size_t>( take ) );
                data_->managedHeaderBytes_ += take;
            }
            data_->hash_.headerSize = data_->managedHeaderBytes_;
            data_->hash_.headerDigest = data_->managedHeaderDigest_.digest();
        }
        return data_->hash_.headerDigest;
    }

    std::optional<LineLength::UnderlyingType> getTrailingAdditionalSpaces() const
    {
        if ( !data_->trailingAdditionalSpacesValid_ ) {
            return std::nullopt;
        }
        return data_->trailingAdditionalSpaces_;
    }

    void setTrailingAdditionalSpaces( LineLength::UnderlyingType spaces )
    {
        data_->trailingAdditionalSpaces_ = spaces;
        data_->trailingAdditionalSpacesValid_ = true;
    }

    void clearTrailingAdditionalSpaces()
    {
        data_->trailingAdditionalSpaces_ = 0;
        data_->trailingAdditionalSpacesValid_ = false;
    }

    void restoreSnapshotState( IndexedContentSnapshot::Ptr snapshot, IndexedHash hash,
                               LineLength maxLength, QTextCodec* encodingGuess )
    {
        data_->contentSnapshot_ = std::move( snapshot );
        data_->hash_ = hash;
        data_->maxLength_ = maxLength;
        data_->encodingGuess_ = encodingGuess;
        data_->trailingAdditionalSpaces_ = 0;
        data_->trailingAdditionalSpacesValid_ = false;
    }

    void commitManagedInitial( const IndexingSettings& settings, QTextCodec* forcedEncoding,
                               QTextCodec* encodingGuess, LineLength maxLength,
                               FileDigest&& fullDigest, FileDigest&& headerDigest,
                               qint64 headerBytes, const IndexedHash& hash,
                               LineLength::UnderlyingType trailingSpaces,
                               IndexedContentSnapshot::Ptr snapshot )
    {
        data_->clear( settings );
        data_->encodingForced_ = forcedEncoding;
        data_->encodingGuess_ = encodingGuess;
        data_->maxLength_ = maxLength;
        data_->hashBuilder_ = std::move( fullDigest );
        data_->managedHeaderDigest_ = std::move( headerDigest );
        data_->managedHeaderBytes_ = headerBytes;
        data_->hash_ = hash;
        data_->trailingAdditionalSpaces_ = trailingSpaces;
        data_->trailingAdditionalSpacesValid_ = true;
        data_->contentSnapshot_ = std::move( snapshot );
        data_->progress_ = 100;
    }

    int getProgress() const
    {
        return data_->getProgress();
    }

    void setProgress( int progress )
    {
        data_->setProgress( progress );
    }

    // Completely clear the indexing data.
    void clear()
    {
        data_->clear();
    }

    void clear( const IndexingSettings& settings )
    {
        data_->clear( settings );
    }

    size_t allocatedSize() const
    {
        return data_->allocatedSize();
    }

private:
    Data data_;
    IndexedContentSnapshot::Ptr contentLease_;
    LockGuard guard_;
};

// This class is a thread-safe set of indexing data.
class IndexingData {
public:
    using ConstAccessor = IndexingDataAccessor<const IndexingData*, SharedLock>;
    using MutateAccessor = IndexingDataAccessor<IndexingData*, UniqueLock>;

private:
    qint64 getIndexedSize() const;

    IndexedHash getHash() const;

    // Get the length of the longest line
    LineLength getMaxLength() const;

    // Get the total number of lines
    LinesCount getNbLines() const;

    // Get the guessed encoding for the content.
    QTextCodec* getEncodingGuess() const;
    void setEncodingGuess( QTextCodec* codec );

    QTextCodec* getForcedEncoding() const;
    void forceEncoding( QTextCodec* codec );

    // Atomically update indexing metadata for a processed block.
    void addAll( const klogg::vector<char>& block, LineLength length, QTextCodec* encoding );

    // Completely clear the indexing data.
    void clear();
    void clear( const IndexingSettings& settings );

    size_t allocatedSize() const;

    int getProgress() const;
    void setProgress( int progress );

private:
    mutable SharedMutex dataMutex_;

    LineLength maxLength_;

    int progress_{};

    FileDigest hashBuilder_;
    FileDigest managedHeaderDigest_;
    qint64 managedHeaderBytes_ = 0;
    IndexedHash hash_;
    IndexedContentSnapshot::Ptr contentSnapshot_;
    LineLength::UnderlyingType trailingAdditionalSpaces_ = 0;
    bool trailingAdditionalSpacesValid_ = false;

    QTextCodec* encodingGuess_{};
    QTextCodec* encodingForced_{};

    bool useFastModificationDetection_ = true;

    friend ConstAccessor;
    friend MutateAccessor;
};

struct IndexingState {

    EncodingParameters encodingParams;
    OffsetInFile::UnderlyingType pos{};
    LineLength::UnderlyingType max_length{};
    LineLength::UnderlyingType additional_spaces{};
    OffsetInFile::UnderlyingType end{};
    OffsetInFile::UnderlyingType file_size{};

    QTextCodec* encodingGuess{};
    QTextCodec* fileTextCodec{};

    FileDigest headerDigest;
    qint64 headerHashedBytes{};
    bool preserveExistingHeaderHash{};
    klogg::vector<char> tailWindow;
    qint64 prefixCarryBytes{};
};

using OperationResult = std::variant<bool, MonitoredFileStatus>;

struct PreparedIndexResult {
    enum class Status : std::uint8_t { Ready, Cancelled, InvalidInput, ReadFailure, ResourceLimit };
    Status status = Status::InvalidInput;
    QString error;
};

class IndexOperation : public QObject {
    Q_OBJECT
public:
    IndexOperation( const QString& fileName, const std::shared_ptr<IndexingData>& indexingData,
                    AtomicFlag& interruptRequest,
                    IndexingSettings settings = IndexingSettings::capture() )
        : fileName_( fileName )
        , indexing_data_( indexingData )
        , interruptRequest_( interruptRequest )
        , settings_( settings )
    {
    }

    // Run the indexing operation, returns true if it has been done
    // and false if it has been cancelled (results not copied)
    virtual OperationResult run() = 0;

Q_SIGNALS:
    void indexingProgressed( int );
    void indexingFinished( bool );
    void indexingTruncated();
    void fileCheckFinished( MonitoredFileStatus );

protected:
    using BlockBuffer = klogg::vector<char>;
    using BlockData = std::pair<OffsetInFile::UnderlyingType, std::shared_ptr<BlockBuffer>>;
    using BlockPrefetcher = tbb::flow::limiter_node<BlockData>;

    // Returns the total size indexed
    // Modify the passed linePosition and maxLength
    void doIndex( OffsetInFile initialPosition );
    void doIndex( QFile& file, OffsetInFile initialPosition,
                  const IndexedContentSnapshot::Ptr& previousContent,
                  std::optional<qint64> extent = std::nullopt,
                  std::optional<LineLength> maximumLineLength = std::nullopt );

    QString fileName_;
    std::shared_ptr<IndexingData> indexing_data_;
    AtomicFlag& interruptRequest_;
    const IndexingSettings settings_;
    bool rebuiltFromStart_ = false;

private:
    void parseDataBlock( OffsetInFile::UnderlyingType blockBeginning,
                         const BlockBuffer& block, IndexingState& state,
                         std::optional<LineLength> maximumLineLength );

    void guessEncoding( const BlockBuffer& block, IndexingData::MutateAccessor& scopedAccessor,
                        IndexingState& state ) const;

    std::chrono::microseconds readFileInBlocks( QFile& file, BlockPrefetcher& blockPrefetcher,
                                              std::optional<qint64> extent );
    void indexNextBlock( IndexingState& state, const BlockData& blockData,
                         std::optional<LineLength> maximumLineLength );
    std::unique_ptr<IndexedContentBuilder> contentBuilder_;
};

class FullIndexOperation : public IndexOperation {
    Q_OBJECT
public:
    FullIndexOperation( const QString& fileName, const std::shared_ptr<IndexingData>& indexingData,
                        AtomicFlag& interruptRequest, QTextCodec* forcedEncoding = nullptr,
                        IndexingSettings settings = IndexingSettings::capture() )
        : IndexOperation( fileName, indexingData, interruptRequest, settings )
        , forcedEncoding_( forcedEncoding )
    {
    }
    OperationResult run() override;
    // Worker-only preparation into a private index, using an already acquired
    // regular source. No path reopening, legacy completion signal or GUI dialog.
    PreparedIndexResult prepare( QFile& source, qint64 extent,
                                 std::optional<LineLength> maximumLineLength = std::nullopt );

private:
    QTextCodec* forcedEncoding_;
};

class PartialIndexOperation : public IndexOperation {
    Q_OBJECT
public:
    PartialIndexOperation( const QString& fileName,
                           const std::shared_ptr<IndexingData>& indexingData,
                           AtomicFlag& interruptRequest,
                           IndexingSettings settings = IndexingSettings::capture() )
        : IndexOperation( fileName, indexingData, interruptRequest, settings )
    {
    }

    OperationResult run() override;
};

class CheckFileChangesOperation : public IndexOperation {
    Q_OBJECT
public:
    CheckFileChangesOperation( const QString& fileName,
                               const std::shared_ptr<IndexingData>& indexingData,
                               AtomicFlag& interruptRequest,
                               IndexingSettings settings = IndexingSettings::capture() )
        : IndexOperation( fileName, indexingData, interruptRequest, settings )
    {
    }

    OperationResult run() override;

private:
    MonitoredFileStatus doCheckFileChanges();
};

class LogDataWorker : public QObject {
    Q_OBJECT

public:
    // Pass a pointer to the IndexingData (initially empty)
    // This object will change it when indexing (IndexingData must be thread safe!)
    explicit LogDataWorker( const std::shared_ptr<IndexingData>& indexing_data );
    ~LogDataWorker() noexcept override;

    LogDataWorker( const LogDataWorker& ) = delete;
    LogDataWorker& operator=( const LogDataWorker&& ) = delete;

    LogDataWorker( LogDataWorker&& ) = delete;
    LogDataWorker& operator=( LogDataWorker&& ) = delete;

    // Attaches to a file on disk. Attaching to a non existant file
    // will work, it will just appear as an empty file.
    void attachFile( const QString& fileName );
    // Instructs the thread to start a new full indexing of the file, sending
    // signals as it progresses.
    void indexAll( QTextCodec* forcedEncoding = nullptr );
    // Instructs the thread to start a partial indexing (starting at
    // the end of the file as indexed).
    void indexAdditionalLines();

    void checkFileChanges();

    // Interrupts the indexing if one is in progress
    void interrupt();

    // Blocks until the current worker operation has fully completed.
    void waitForDone();

Q_SIGNALS:
    // Sent during the indexing process to signal progress
    // percent being the percentage of completion.
    void indexingProgressed( int percent );
    // Sent when indexing is finished, signals the client
    // to copy the new data back.
    void indexingFinished( LoadingStatus status );
    // Sent when an incremental index had to rebuild from offset 0 due to
    // file rotation or truncation detected after the change check.
    void indexingTruncated();

    // Sent when check file is finished, signals the client
    // to copy the new data back.
    void checkFileChangesFinished( MonitoredFileStatus status );

  private Q_SLOTS:
    void onIndexingFinished( bool result );
    void onCheckFileFinished( MonitoredFileStatus result );
    void deliverIndexingProgressed( int percent );
    void deliverIndexingFinished( LoadingStatus status );
    void deliverIndexingTruncated();
    void deliverCheckFileFinished( MonitoredFileStatus status );

  private:
    template <typename Operation, typename... Args>
    void startOperation( Args... args );
    OperationResult connectSignalsAndRun( IndexOperation* operationRequested );
    void emitIndexingProgressedOnOwnerThread( int percent );
    void emitIndexingFinishedOnOwnerThread( LoadingStatus status );
    void emitIndexingTruncatedOnOwnerThread();
    void emitCheckFileFinishedOnOwnerThread( MonitoredFileStatus status );

    // Serializes controller access to fileName_ and opThread_. The background
    // operation uses its captured request and must never take this lock.
    Mutex launchMutex_;
    AtomicFlag interruptRequest_;

    QString fileName_;

    // Pointer to the owner's indexing data (we modify it)
    std::shared_ptr<IndexingData> indexing_data_;

    // Declared last so it is destroyed first.  The destructor body joins this thread
    // before other members are destroyed, guaranteeing the task has fully exited.
    std::thread opThread_;
};

namespace klogg::indexing {

// Synchronously initialize file-backed IndexingData from an already-opened
// file (0 bytes or existing content). Used by managed appendable files (live
// streams) so they reuse the exact same FileBackedIndexedStorage,
// BoundedLinePositionStorage, EncodingDetector, and IndexedHash pipeline.
bool indexManagedFileInitial( IndexingData& indexingData, QFile& file,
                              const IndexingSettings& settings,
                              QTextCodec* forcedEncoding = nullptr );

// Synchronously extend file-backed IndexingData with bytes just written to the
// backing file. Returns false if the existing index does not match the backing
// file's extent/identity (caller should reset/re-index).
bool indexManagedFileAppend( IndexingData& indexingData, const char* data, size_t size,
                             qint64 expectedNewFileSize,
                             const std::optional<klogg::platform::FileIdentity>& identity,
                             const IndexingSettings& settings );

} // namespace klogg::indexing

#endif
