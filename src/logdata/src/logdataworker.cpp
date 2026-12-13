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

#include <array>
#include <chrono>
#include <cstdio>
#include <exception>
#include <functional>
#include <new>
#include <stdexcept>
#include <qglobal.h>
#include <qthread.h>
#include <string_view>
#include <thread>

#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <tuple>

#include "containers.h"
#include "dispatch_to.h"
#include "encodingdetector.h"
#include "encodingutils.h"
#include "indexedlinelength.h"
#include "issuereporter.h"
#include "linepositionarray.h"
#include "linetypes.h"
#include "log.h"
#include "logdata.h"
#include "memory_info.h"
#include "platform/platform_files.h"
#include "progress.h"
#include "readablesize.h"

#include "logdataworker.h"

constexpr int IndexingBlockSize = 5 * 1024 * 1024;

namespace {
class IndexingLimitError final : public std::runtime_error {
public:
    IndexingLimitError() : std::runtime_error( "Source line exceeds the indexing limit" ) {}
};
}

qint64 IndexingData::getIndexedSize() const
{
    return hash_.size;
}

IndexedHash IndexingData::getHash() const
{
    return hash_;
}

LineLength IndexingData::getMaxLength() const
{
    return maxLength_;
}

LinesCount IndexingData::getNbLines() const
{
    return contentSnapshot_ ? contentSnapshot_->lineCount() : 0_lcount;
}

QTextCodec* IndexingData::getEncodingGuess() const
{
    return encodingGuess_;
}

void IndexingData::setEncodingGuess( QTextCodec* codec )
{
    encodingGuess_ = codec;
}

void IndexingData::forceEncoding( QTextCodec* codec )
{
    encodingForced_ = codec;
}

QTextCodec* IndexingData::getForcedEncoding() const
{
    return encodingForced_;
}

void IndexingData::addAll( const klogg::vector<char>& block, LineLength length,
                           QTextCodec* encoding )
{
    maxLength_ = std::max( maxLength_, length );

    if ( !block.empty() ) {
        hash_.size += klogg::ssize( block );

        if ( !useFastModificationDetection_ ) {
            hashBuilder_.addData( block.data(), block.size() );
            hash_.fullDigest = hashBuilder_.digest();
        }
    }

    encodingGuess_ = encoding;
}

int IndexingData::getProgress() const
{
    return progress_;
}

void IndexingData::setProgress( int progress )
{
    progress_ = progress;
}

void IndexingData::clear()
{
    clear( IndexingSettings::capture() );
}

void IndexingData::clear( const IndexingSettings& settings )
{
    maxLength_ = 0_length;
    hash_ = {};
    hashBuilder_.reset();
    managedHeaderDigest_.reset();
    managedHeaderBytes_ = 0;
    contentSnapshot_.reset();
    trailingAdditionalSpaces_ = 0;
    trailingAdditionalSpacesValid_ = false;
    encodingGuess_ = nullptr;
    encodingForced_ = nullptr;

    progress_ = {};
    useFastModificationDetection_ = settings.fastModificationDetection;
}

size_t IndexingData::allocatedSize() const
{
    return contentSnapshot_ ? contentSnapshot_->residentBytes() : 0;
}

LogDataWorker::LogDataWorker( const std::shared_ptr<IndexingData>& indexing_data )
    : indexing_data_( indexing_data )
{
    qRegisterMetaType<LoadingStatus>( "LoadingStatus" );
    qRegisterMetaType<MonitoredFileStatus>( "MonitoredFileStatus" );
}

LogDataWorker::~LogDataWorker() noexcept
{
    // Signal any running task to stop, then wait for the thread to fully exit
    // before any other members are destroyed.  std::thread::join() guarantees
    // the OS thread has completely exited -- no race with internal Qt thread-pool
    // cleanup (QMutex::lock / QThread::isRunning crashes seen in Qt 5.15/6.9).
    interruptRequest_.set();
    waitForDone();
}

void LogDataWorker::attachFile( const QString& fileName )
{
    ScopedLock locker( launchMutex_ );
    fileName_ = fileName;
}

template <typename Operation, typename... Args>
void LogDataWorker::startOperation( Args... args )
{
    ScopedLock locker( launchMutex_ );
    if ( opThread_.joinable() ) {
        opThread_.join();
    }
    interruptRequest_.clear();

    // std::thread publishes the immutable request to the worker. It never
    // needs the launcher lock, including when it acquires the index lock or
    // queues completion. Interrupts after launch are observed even if the
    // thread has not started running yet.
    opThread_ = std::thread( [this, fileName = fileName_, settings = IndexingSettings::capture(), args...] {
        Operation operation{ fileName, indexing_data_, interruptRequest_, args..., settings };
        connectSignalsAndRun( &operation );
    } );
}

void LogDataWorker::indexAll( QTextCodec* forcedEncoding )
{
    LOG_INFO << "FullIndex requested, forced encoding: "
             << ( forcedEncoding != nullptr ? forcedEncoding->name().toStdString()
                                            : std::string{ "none" } );
    startOperation<FullIndexOperation>( forcedEncoding );
}

void LogDataWorker::indexAdditionalLines()
{
    LOG_INFO << "PartialIndex requested";
    startOperation<PartialIndexOperation>();
}

void LogDataWorker::checkFileChanges()
{
    LOG_INFO << "Check file changes requested";
    startOperation<CheckFileChangesOperation>();
}

OperationResult LogDataWorker::connectSignalsAndRun( IndexOperation* operationRequested )
{
    // IndexOperation is a short-lived QObject created on the std::thread. Avoid
    // queued metacalls targeting LogDataWorker from this transient sender.
    // We connect directly but marshal actual LogDataWorker signal emission back
    // onto the owner's thread to avoid cross-thread QObject signal/disconnect races.
    connect( operationRequested, &IndexOperation::indexingProgressed, this,
             [ this ]( int percent ) { emitIndexingProgressedOnOwnerThread( percent ); },
             Qt::DirectConnection );

    connect( operationRequested, &IndexOperation::indexingFinished, this,
             &LogDataWorker::onIndexingFinished, Qt::DirectConnection );

    connect( operationRequested, &IndexOperation::indexingTruncated, this,
             [ this ] { emitIndexingTruncatedOnOwnerThread(); }, Qt::DirectConnection );

    connect( operationRequested, &IndexOperation::fileCheckFinished, this,
             &LogDataWorker::onCheckFileFinished, Qt::DirectConnection );

    auto result = operationRequested->run();

    return result;
}

void LogDataWorker::interrupt()
{
    LOG_INFO << "Load interrupt requested";
    interruptRequest_.set();
}

void LogDataWorker::waitForDone()
{
    ScopedLock locker( launchMutex_ );
    if ( opThread_.joinable() ) {
        opThread_.join();
    }
}

void LogDataWorker::onIndexingFinished( bool result )
{
    if ( result ) {
        LOG_INFO << "finished indexing in worker thread";
        emitIndexingFinishedOnOwnerThread( LoadingStatus::Successful );
    }
    else {
        LOG_INFO << "indexing interrupted in worker thread";
        emitIndexingFinishedOnOwnerThread( LoadingStatus::Interrupted );
    }
}

void LogDataWorker::onCheckFileFinished( const MonitoredFileStatus result )
{
    LOG_INFO << "checking file finished in worker thread";
    emitCheckFileFinishedOnOwnerThread( result );
}

void LogDataWorker::emitIndexingProgressedOnOwnerThread( int percent )
{
    QMetaObject::invokeMethod( this, "deliverIndexingProgressed", Qt::QueuedConnection,
                               Q_ARG( int, percent ) );
}

void LogDataWorker::emitIndexingFinishedOnOwnerThread( LoadingStatus status )
{
    QMetaObject::invokeMethod( this, "deliverIndexingFinished", Qt::QueuedConnection,
                               Q_ARG( LoadingStatus, status ) );
}

void LogDataWorker::emitIndexingTruncatedOnOwnerThread()
{
    QMetaObject::invokeMethod( this, "deliverIndexingTruncated", Qt::QueuedConnection );
}

void LogDataWorker::emitCheckFileFinishedOnOwnerThread( MonitoredFileStatus status )
{
    QMetaObject::invokeMethod( this, "deliverCheckFileFinished", Qt::QueuedConnection,
                               Q_ARG( MonitoredFileStatus, status ) );
}

void LogDataWorker::deliverIndexingProgressed( int percent )
{
    Q_EMIT indexingProgressed( percent );
}

void LogDataWorker::deliverIndexingFinished( LoadingStatus status )
{
    Q_EMIT indexingFinished( status );
}

void LogDataWorker::deliverIndexingTruncated()
{
    Q_EMIT indexingTruncated();
}

void LogDataWorker::deliverCheckFileFinished( MonitoredFileStatus status )
{
    Q_EMIT checkFileChangesFinished( status );
}

//
// Operations implementation
//
namespace parse_data_block {

// findNextSingleByteDelimeter / findNextMultiByteDelimeter / charOffsetWithinBlock
// were extracted into the shared klogg::encoding namespace (encodingutils.h) so
// folder search can reuse the exact same multi-byte newline handling. Bring
// them into this namespace unqualified so the call sites below are unchanged.
using namespace klogg::encoding;

using FindDelimeter = std::string_view::size_type ( * )( EncodingParameters encodingParams,
                                                         std::string_view, char );

LineLength::UnderlyingType
expandTabsInLine( OffsetInFile::UnderlyingType blockBeginning, const klogg::vector<char>& block,
                  std::string_view blockToExpand, OffsetInFile::UnderlyingType lineStartInFile,
                  EncodingParameters encodingParams, FindDelimeter findNextDelimeter,
                  LineLength::UnderlyingType initialAdditionalSpaces = 0 )
{
    auto additionalSpaces = initialAdditionalSpaces;
    const auto unitWidth = std::max( 1, encodingParams.lineFeedWidth );
    while ( !blockToExpand.empty() ) {
        const auto nextTab = findNextDelimeter( encodingParams, blockToExpand, '\t' );
        if ( nextTab == std::string_view::npos ) {
            break;
        }

        const auto tabPosWithinBlock
            = charOffsetWithinBlock( block.data(), blockToExpand.data() + nextTab, encodingParams );
        const auto tabOffsetBytes = ( blockBeginning + tabPosWithinBlock ) - lineStartInFile;
        const auto tabCharOffset
            = static_cast<int>( std::max<OffsetInFile::UnderlyingType>( 0, tabOffsetBytes )
                                / unitWidth );

        LOG_DEBUG << "Tab at " << tabPosWithinBlock << " logical offset " << tabCharOffset;

        additionalSpaces
            = klogg::indexing::tabSpaces( additionalSpaces, tabCharOffset, TabStop );
        if ( nextTab >= blockToExpand.size() ) {
            break;
        }

        blockToExpand.remove_prefix( nextTab + 1 );
    }

    return additionalSpaces;
}

std::tuple<bool, int, LineLength::UnderlyingType>
findNextLineFeed( OffsetInFile::UnderlyingType blockBeginning, const klogg::vector<char>& block,
                  int posWithinBlock, const IndexingState& state, FindDelimeter findNextDelimeter )
{
    const auto searchStart = block.data() + posWithinBlock;
    const auto searchLineSize = static_cast<size_t>( klogg::ssize( block ) - posWithinBlock );

    const auto blockView = std::string_view( searchStart, searchLineSize );
    const auto nextLineFeed = findNextDelimeter( state.encodingParams, blockView, '\n' );

    const auto isEndOfBlock = nextLineFeed == std::string_view::npos;
    const auto nextLineSize = !isEndOfBlock ? nextLineFeed : searchLineSize;

    const auto additionalSpaces = expandTabsInLine(
        blockBeginning, block, blockView.substr( 0, nextLineSize ), state.pos,
        state.encodingParams, findNextDelimeter, state.additional_spaces );

    posWithinBlock
        = charOffsetWithinBlock( block.data(), searchStart + nextLineSize, state.encodingParams );

    return std::make_tuple( isEndOfBlock, posWithinBlock, additionalSpaces );
}
} // namespace parse_data_block

void IndexOperation::parseDataBlock( OffsetInFile::UnderlyingType blockBeginning,
                                     const klogg::vector<char>& block, IndexingState& state,
                                     std::optional<LineLength> maximumLineLength )
{
    using namespace parse_data_block;

    FindDelimeter findNextDelimeter;
    if ( state.encodingParams.lineFeedWidth == 1 ) {
        findNextDelimeter = findNextSingleByteDelimeter;
    }
    else {
        findNextDelimeter = findNextMultiByteDelimeter;
    }

    bool isEndOfBlock = false;
    const qint64 blockEndOffset = blockBeginning + static_cast<qint64>( block.size() );
    std::array<OffsetInFile, 4096> lineBatch{};
    size_t batchCount = 0;
    const auto flushBatch = [&]() {
        if ( batchCount > 0 ) {
            contentBuilder_->appendFileLineEnds( lineBatch.data(), batchCount, blockEndOffset );
            batchCount = 0;
        }
    };

    while ( !isEndOfBlock ) {
        if ( state.pos > blockBeginning + klogg::ssize( block ) ) {
            LOG_ERROR << "Trying to parse out of block: " << state.pos << " " << blockBeginning
                      << " " << block.size();
            break;
        }

        auto posWithinBlock = type_safe::narrow_cast<int>(
            state.pos >= blockBeginning ? ( state.pos - blockBeginning ) : 0 );

        isEndOfBlock = posWithinBlock == klogg::ssize( block );

        if ( !isEndOfBlock ) {
            std::tie( isEndOfBlock, posWithinBlock, state.additional_spaces )
                = findNextLineFeed( blockBeginning, block, posWithinBlock, state,
                                    findNextDelimeter );
        }

        const auto currentDataEnd = posWithinBlock + blockBeginning;

        const auto length = klogg::indexing::lineLength(
            currentDataEnd - state.pos, state.additional_spaces, state.encodingParams.lineFeedWidth );

        state.max_length = std::max( state.max_length, length );
        if ( maximumLineLength && state.max_length > maximumLineLength->get() ) {
            throw IndexingLimitError{};
        }

        if ( !isEndOfBlock ) {
            state.end = currentDataEnd;
            state.pos = state.end + state.encodingParams.lineFeedWidth;
            state.additional_spaces = 0;
            lineBatch[ batchCount++ ] = OffsetInFile( state.pos );
            if ( batchCount == lineBatch.size() ) {
                flushBatch();
            }
        }
    }

    flushBatch();
}

void IndexOperation::guessEncoding( const klogg::vector<char>& block,
                                    IndexingData::MutateAccessor& scopedAccessor,
                                    IndexingState& state ) const
{
    if ( !state.encodingGuess ) {
        state.encodingGuess = EncodingDetector::getInstance().detectEncoding(
            block, settings_.defaultEncodingMib );
        LOG_INFO << "Encoding guess " << state.encodingGuess->name().toStdString();
    }

    if ( !state.fileTextCodec ) {
        state.fileTextCodec = scopedAccessor.getForcedEncoding();

        if ( !state.fileTextCodec ) {
            state.fileTextCodec = scopedAccessor.getEncodingGuess();
        }

        if ( !state.fileTextCodec ) {
            state.fileTextCodec = state.encodingGuess;
        }
    }

    state.encodingParams = EncodingParameters( state.fileTextCodec );

    LOG_DEBUG << "Encoding " << state.fileTextCodec->name().toStdString() << ", Char width "
              << state.encodingParams.lineFeedWidth;
}

std::chrono::microseconds IndexOperation::readFileInBlocks( QFile& file,
                                                            BlockPrefetcher& blockPrefetcher,
                                                            std::optional<qint64> extent )
{
    using namespace std::chrono;
    using clock = high_resolution_clock;

    LOG_INFO << "Starting IO thread";

    int sentBlocksCount = 0;

    microseconds ioDuration{};
    while ( extent ? file.pos() < *extent : !file.atEnd() ) {

        if ( interruptRequest_ ) {
            break;
        }

        BlockData blockData{ file.pos(), std::make_shared<BlockBuffer>( IndexingBlockSize ) };
        const auto requested = extent
            ? std::min<qint64>( IndexingBlockSize, *extent - file.pos() )
            : static_cast<qint64>( IndexingBlockSize );

        clock::time_point ioT1 = clock::now();
        const auto readBytes = file.read( blockData.second->data(), requested );

        if ( readBytes < 0 ) {
            throw IndexedContentError( "Cannot read block for indexing: "
                                       + file.errorString().toStdString() );
        }

        if ( extent && readBytes == 0 ) {
            throw IndexedContentError( "Source ended before its captured indexing extent" );
        }

        if ( readBytes < klogg::ssize( *blockData.second ) ) {
            blockData.second->resize( static_cast<size_t>( readBytes ) );
        }

        clock::time_point ioT2 = clock::now();

        ioDuration += duration_cast<microseconds>( ioT2 - ioT1 );

        // Avoid polluting OS page cache during sequential multi-gigabyte scans.
        constexpr qint64 AdviseThresholdBytes = qint64{ 64 } * 1024 * 1024;
        if ( blockData.first >= AdviseThresholdBytes && !blockData.second->empty() ) {
            klogg::platform::adviseDontNeed( file, blockData.first,
                                             static_cast<qint64>( blockData.second->size() ) );
        }

        if ( sentBlocksCount % 10 == 0 ) {
            LOG_INFO << "Sending block " << blockData.first << " size " << blockData.second->size();
        }

        while ( !blockPrefetcher.try_put( std::move( blockData ) ) && !interruptRequest_ ) {
            std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
        }
        sentBlocksCount++;
    }

    const BlockData lastBlock{ -1, std::make_shared<BlockBuffer>() };
    while ( !blockPrefetcher.try_put( lastBlock ) && !interruptRequest_ ) {
        std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    }

    LOG_INFO << "IO thread done";
    return ioDuration;
}

void IndexOperation::indexNextBlock( IndexingState& state, const BlockData& blockData,
                                     std::optional<LineLength> maximumLineLength )
{
    const auto& blockBeginning = blockData.first;
    const auto& block = *blockData.second;

    LOG_DEBUG << "Indexing block " << blockBeginning << " start";

    if ( blockBeginning < 0 ) {
        return;
    }

    {
        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
        guessEncoding( block, scopedAccessor, state );
    }

    if ( !block.empty() ) {
        contentBuilder_->setEncodingParameters( state.encodingParams );
        parseDataBlock( blockBeginning, block, state, maximumLineLength );

        const auto carryBytes = std::min<qint64>( state.prefixCarryBytes,
                                                  static_cast<qint64>( block.size() ) );
        state.prefixCarryBytes -= carryBytes;
        const auto newOffset = blockBeginning + carryBytes;
        const auto newSize = block.size() - static_cast<size_t>( carryBytes );
        const auto* newData = block.data() + carryBytes;

        if ( newSize > 0 ) {
            contentBuilder_->advanceFileExtent( newOffset, newSize );

            // Compute change-detection header/tail windows inline from the parsed
            // bytes without rewinding or re-reading the source file.
            const auto bSize = static_cast<qint64>( newSize );
            if ( !state.preserveExistingHeaderHash && state.headerHashedBytes < IndexingBlockSize ) {
                const auto take
                    = std::min<qint64>( bSize, IndexingBlockSize - state.headerHashedBytes );
                state.headerDigest.addData( newData, static_cast<size_t>( take ) );
                state.headerHashedBytes += take;
            }
            if ( bSize >= IndexingBlockSize ) {
                state.tailWindow.assign( newData + ( bSize - IndexingBlockSize ),
                                         newData + bSize );
            }
            else if ( static_cast<qint64>( state.tailWindow.size() ) + bSize <= IndexingBlockSize ) {
                state.tailWindow.insert( state.tailWindow.end(), newData, newData + bSize );
            }
            else {
                const auto drop
                    = static_cast<qint64>( state.tailWindow.size() ) + bSize - IndexingBlockSize;
                state.tailWindow.erase(
                    state.tailWindow.begin(),
                    state.tailWindow.begin() + static_cast<std::ptrdiff_t>( drop ) );
                state.tailWindow.insert( state.tailWindow.end(), newData, newData + bSize );
            }
        }

        const auto snapshot = contentBuilder_->snapshot( state.fileTextCodec->name() );
        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
        auto maxLength = state.max_length;
        if ( maxLength > std::numeric_limits<LineLength::UnderlyingType>::max() ) {
            LOG_ERROR << "Too long lines " << maxLength;
            maxLength = std::numeric_limits<LineLength::UnderlyingType>::max();
        }

        if ( carryBytes == 0 ) {
            scopedAccessor.addAll(
                block, LineLength( type_safe::narrow_cast<LineLength::UnderlyingType>( maxLength ) ),
                state.encodingGuess );
        }
        else if ( newSize > 0 ) {
            klogg::vector<char> appendedSlice( newData, newData + newSize );
            scopedAccessor.addAll(
                appendedSlice,
                LineLength( type_safe::narrow_cast<LineLength::UnderlyingType>( maxLength ) ),
                state.encodingGuess );
        }
        scopedAccessor.setContentSnapshot( snapshot );

        // Update the caller for progress indication
        const auto progress
            = ( state.file_size > 0 ) ? calculateProgress( state.pos, state.file_size ) : 100;

        if ( progress != scopedAccessor.getProgress() ) {
            scopedAccessor.setProgress( progress );
            LOG_DEBUG << "Indexing progress " << progress << ", indexed size " << state.pos;
            Q_EMIT indexingProgressed( progress );
        }
    }
    else {
        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
        scopedAccessor.setEncodingGuess( state.encodingGuess );
    }

    LOG_DEBUG << "Indexing block " << blockBeginning << " done";
}

void IndexOperation::doIndex( OffsetInFile initialPosition )
{
    LOG_INFO << "Indexing file " << fileName_;
    QFile file( fileName_ );
    const auto previousContent
        = IndexingData::ConstAccessor{ indexing_data_.get() }.getContentSnapshot();
    if ( initialPosition.get() != 0 && !previousContent ) {
        throw IndexedContentError( "Indexed bytes are unavailable for append continuation" );
    }
    if ( !( file.isOpen()
            || klogg::platform::openFileSharedForReplacement( file, QIODevice::ReadOnly ) ) ) {
        // TODO: Check that the file is seekable?
        // If the file cannot be open, we do as if it was empty
        LOG_WARNING << "Cannot open file " << fileName_.toStdString();

        IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };

        scopedAccessor.clear( settings_ );
        QTextCodec* fallbackCodec = nullptr;
        const auto defaultEncodingMib = settings_.defaultEncodingMib;
        if ( defaultEncodingMib >= 0 ) {
            fallbackCodec = QTextCodec::codecForMib( defaultEncodingMib );
        }
        if ( !fallbackCodec ) {
            fallbackCodec = QTextCodec::codecForName( "UTF-8" );
        }
        scopedAccessor.setEncodingGuess( fallbackCodec );
        const IndexedContentBuilder emptyContent;
        scopedAccessor.setContentSnapshot( emptyContent.snapshot( fallbackCodec->name() ) );

        scopedAccessor.setProgress( 100 );
        Q_EMIT indexingProgressed( 100 );
        return;
    }

    doIndex( file, initialPosition, previousContent );
}

void IndexOperation::doIndex( QFile& file, OffsetInFile initialPosition,
                             const IndexedContentSnapshot::Ptr& previousContent,
                             std::optional<qint64> extent,
                             std::optional<LineLength> maximumLineLength )
{
    IndexingState state;
    state.pos = initialPosition.get();
    state.file_size = extent ? *extent : file.size();
    LOG_INFO << "Indexing extent " << state.file_size;

    IndexedHash existingHash;
    {
        IndexingData::ConstAccessor scopedAccessor{ indexing_data_.get() };

        existingHash = scopedAccessor.getHash();
        state.fileTextCodec = scopedAccessor.getForcedEncoding();
        if ( !state.fileTextCodec ) {
            state.fileTextCodec = scopedAccessor.getEncodingGuess();
        }

        state.encodingGuess = scopedAccessor.getEncodingGuess();
        LOG_INFO << "Initial encoding "
                 << ( state.fileTextCodec != nullptr ? state.fileTextCodec->name().toStdString()
                                                     : std::string{ "auto" } );
    }

    const auto currentIdentity = klogg::platform::fileIdentity( file );
    const auto previousIdentity = previousContent ? previousContent->fileIdentity() : std::nullopt;
    const bool canContinuePrevious
        = previousContent && state.file_size >= previousContent->byteSize()
          && !( previousContent->isFileBacked() && currentIdentity && previousIdentity
                && *currentIdentity != *previousIdentity );

    qint64 seekPosition = state.pos;
    if ( canContinuePrevious ) {
        contentBuilder_ = std::make_unique<IndexedContentBuilder>( previousContent );
        const auto previousSize = previousContent->byteSize();
        if ( previousSize == 0 ) {
            // An initially empty file had no bytes for encoding detection; let
            // the first real appended block run EncodingDetector.
            IndexingData::ConstAccessor scopedAccessor{ indexing_data_.get() };
            state.encodingGuess = nullptr;
            state.fileTextCodec = scopedAccessor.getForcedEncoding();
        }
        else {
            if ( previousSize >= IndexingBlockSize ) {
                state.preserveExistingHeaderHash = true;
                state.headerHashedBytes = IndexingBlockSize;
            }
            else {
                const auto prevBytes = previousContent->readBytes( 0, previousSize );
                state.headerDigest.addData( prevBytes.constData(),
                                            static_cast<size_t>( prevBytes.size() ) );
                state.headerHashedBytes = prevBytes.size();
                state.tailWindow.assign( prevBytes.constData(),
                                         prevBytes.constData() + prevBytes.size() );
            }

            const auto lastComplete = contentBuilder_->lastCompleteEnd();
            if ( previousSize > lastComplete ) {
                // Re-anchor state.pos and tab expansion to the unterminated
                // trailing line so maxLength and split multi-byte newlines stay
                // exact when the line finishes in the appended bytes.
                const auto trailingBytes = previousSize - lastComplete;
                const EncodingParameters params = state.fileTextCodec
                    ? EncodingParameters( state.fileTextCodec )
                    : EncodingParameters{};
                const auto carryBytes = params.lineFeedWidth > 1
                    ? ( trailingBytes % params.lineFeedWidth )
                    : qint64{ 0 };
                state.pos = lastComplete;
                state.prefixCarryBytes = carryBytes;
                seekPosition = previousSize - carryBytes;

                const auto prefixLength = trailingBytes - carryBytes;
                if ( prefixLength > 0 ) {
                    using namespace parse_data_block;
                    const auto findDelimeter = params.lineFeedWidth == 1
                        ? findNextSingleByteDelimeter
                        : findNextMultiByteDelimeter;
                    auto scanned = qint64{ 0 };
                    while ( scanned < prefixLength ) {
                        const auto chunkLen = std::min<qint64>(
                            prefixLength - scanned, IndexingBlockSize );
                        const auto chunk = previousContent->readBytes(
                            lastComplete + scanned, chunkLen );
                        klogg::vector<char> chunkVec( chunk.constData(),
                                                      chunk.constData() + chunk.size() );
                        state.additional_spaces = expandTabsInLine(
                            lastComplete + scanned, chunkVec,
                            std::string_view( chunkVec.data(), chunkVec.size() ), lastComplete,
                            params, findDelimeter, state.additional_spaces );
                        scanned += chunk.size();
                        if ( chunk.isEmpty() ) break;
                    }
                }
            }
        }
    }
    else {
        if ( previousContent ) {
            // The pathname now points to a different or truncated file object;
            // restart from offset 0 on the newly opened handle instead of
            // extending a stale handle's snapshot.
            LOG_INFO << "Source file object changed; rebuilding index from offset 0";
            rebuiltFromStart_ = true;
            Q_EMIT indexingTruncated();
            state.pos = 0;
            seekPosition = 0;
            IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
            const auto forced = scopedAccessor.getForcedEncoding();
            scopedAccessor.clear( settings_ );
            scopedAccessor.forceEncoding( forced );
            state.fileTextCodec = forced;
            state.encodingGuess = nullptr;
        }
        QString handleError;
        auto readHandle = klogg::platform::SharedReadOnlyHandle::duplicateFrom( file, &handleError );
        if ( !readHandle ) {
            throw IndexedContentError( "Cannot acquire read handle for indexing: "
                                       + handleError.toStdString() );
        }
        const EncodingParameters initialParams
            = state.fileTextCodec ? EncodingParameters( state.fileTextCodec ) : EncodingParameters{};
        contentBuilder_ = std::make_unique<IndexedContentBuilder>(
            IndexedContentBuilder::createFileBacked( std::move( readHandle ), initialParams,
                                                     settings_.lineIndexMemoryBudget,
                                                     settings_.compressedIndex,
                                                     currentIdentity ) );
    }

    const auto prefetchBufferSize = settings_.prefetchBlockCount;

    LOG_INFO << "Prefetch buffer " << readableSize( prefetchBufferSize * IndexingBlockSize );

    using namespace std::chrono;
    using clock = high_resolution_clock;
    microseconds ioDuration{};

    const auto indexingStartTime = clock::now();

    tbb::flow::graph indexingGraph;
    auto blockPrefetcher = tbb::flow::limiter_node<BlockData>( indexingGraph, prefetchBufferSize );
    auto blockQueue = tbb::flow::queue_node<BlockData>( indexingGraph );

    std::exception_ptr indexingError;
    auto blockParser = tbb::flow::function_node<BlockData, tbb::flow::continue_msg>(
        indexingGraph, tbb::flow::serial,
        [ this, &state, &indexingError, maximumLineLength ]( const BlockData& blockData ) {
            if ( !indexingError ) {
                try {
                    indexNextBlock( state, blockData, maximumLineLength );
                } catch ( ... ) {
                    // Unblock the producer before propagating an IO failure.
                    // Throwing through TBB here could strand it at the limiter.
                    indexingError = std::current_exception();
                    interruptRequest_.set();
                }
            }
            return tbb::flow::continue_msg{};
        } );

    tbb::flow::make_edge( blockPrefetcher, blockQueue );
    tbb::flow::make_edge( blockQueue, blockParser );
    tbb::flow::make_edge( blockParser, blockPrefetcher.decrementer() );

    if ( !file.seek( seekPosition ) ) {
        throw IndexedContentError( "Cannot seek source for indexing" );
    }
    try {
        ioDuration = readFileInBlocks( file, blockPrefetcher, extent );
    } catch ( ... ) {
        interruptRequest_.set();
        indexingGraph.wait_for_all();
        throw;
    }
    indexingGraph.wait_for_all();
    if ( indexingError ) {
        std::rethrow_exception( indexingError );
    }
    if ( extent && interruptRequest_ ) {
        IndexingData::MutateAccessor{ indexing_data_.get() }.clear( settings_ );
        contentBuilder_.reset();
        return;
    }

    if ( !state.encodingGuess ) {
        const auto defaultEncodingMib = settings_.defaultEncodingMib;
        state.encodingGuess = defaultEncodingMib >= 0
                                  ? QTextCodec::codecForMib( defaultEncodingMib ) : nullptr;
        if ( !state.encodingGuess ) {
            state.encodingGuess = QTextCodec::codecForName( "UTF-8" );
        }
    }
    if ( !state.fileTextCodec ) {
        state.fileTextCodec = state.encodingGuess;
    }
    const auto finalSnapshot = contentBuilder_->snapshot( state.fileTextCodec->name(), true );
    // Change-detection hashes describe the indexed bytes consumed during this
    // pass without rewinding or re-reading the original QFile.
    const auto hashSize = std::min<qint64>( finalSnapshot->byteSize(), IndexingBlockSize );
    const auto headerHash
        = state.preserveExistingHeaderHash ? existingHash.headerDigest : state.headerDigest.digest();
    const auto tailOffset = finalSnapshot->byteSize() - hashSize;
    quint64 tailHash = headerHash;
    if ( tailOffset > 0 ) {
        FileDigest tailDigest;
        const auto tailWindowSize = static_cast<qint64>( state.tailWindow.size() );
        if ( tailWindowSize < hashSize ) {
            const auto prefixNeeded = hashSize - tailWindowSize;
            const auto prefixBytes = finalSnapshot->readBytes( tailOffset, prefixNeeded );
            tailDigest.addData( prefixBytes.constData(), static_cast<size_t>( prefixBytes.size() ) );
        }
        if ( tailWindowSize > 0 ) {
            const auto offsetInWindow
                = tailWindowSize > hashSize ? static_cast<size_t>( tailWindowSize - hashSize ) : 0u;
            const auto take = static_cast<size_t>( std::min( tailWindowSize, hashSize ) );
            tailDigest.addData( state.tailWindow.data() + offsetInWindow, take );
        }
        tailHash = tailDigest.digest();
    }
    IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };

    LOG_DEBUG << "Indexed up to " << state.pos;

    scopedAccessor.setHeaderHash( headerHash, hashSize );
    scopedAccessor.setTailHash( tailHash, tailOffset, hashSize );

    scopedAccessor.setEncodingGuess( state.encodingGuess );
    scopedAccessor.setContentSnapshot( finalSnapshot );

    const auto indexingEndTime = high_resolution_clock::now();
    const auto duration = duration_cast<microseconds>( indexingEndTime - indexingStartTime );

    LOG_INFO << "Indexing done, took " << duration << ", io " << ioDuration;
    LOG_INFO << "Index size "
             << readableSize( static_cast<uint64_t>( scopedAccessor.allocatedSize() ) );
    LOG_INFO << "Indexed lines " << scopedAccessor.getNbLines();
    LOG_INFO << "Max line " << scopedAccessor.getMaxLength();
    LOG_INFO << "Indexing perf "
             << ( 1000.f * 1000.f * static_cast<float>( state.file_size )
                  / static_cast<float>( duration.count() ) )
                    / ( 1024 * 1024 )
             << " MiB/s";
    LOG_INFO << "Memory usage " << readableSize( usedMemory() );

    if ( interruptRequest_ && !canContinuePrevious ) {
        scopedAccessor.clear( settings_ );
    }

    if ( scopedAccessor.getMaxLength().get()
         == std::numeric_limits<LineLength::UnderlyingType>::max() ) {
        if ( maximumLineLength ) throw IndexingLimitError{};
        dispatchToMainThread( [] {
            QMessageBox::critical( nullptr, "Klogg", "Can't index file: some lines are too long",
                                   QMessageBox::Close );
        } );

        scopedAccessor.clear( settings_ );
    }

    if ( !scopedAccessor.getEncodingGuess() ) {
        QTextCodec* fallbackCodec = nullptr;
        const auto defaultEncodingMib = settings_.defaultEncodingMib;
        if ( defaultEncodingMib >= 0 ) {
            fallbackCodec = QTextCodec::codecForMib( defaultEncodingMib );
        }
        if ( !fallbackCodec ) {
            fallbackCodec = QTextCodec::codecForName( "UTF-8" );
        }
        scopedAccessor.setEncodingGuess( fallbackCodec );
    }
}

PreparedIndexResult FullIndexOperation::prepare( QFile& source, qint64 extent,
                                                 std::optional<LineLength> maximumLineLength )
{
    using Status = PreparedIndexResult::Status;
    PreparedIndexResult failure;
    try {
        {
            IndexingData::MutateAccessor indexed{ indexing_data_.get() };
            indexed.clear( settings_ );
            indexed.forceEncoding( forcedEncoding_ );
        }
        if ( interruptRequest_ ) return { Status::Cancelled, {} };
        if ( !source.isOpen() || !source.isReadable() || source.isSequential()
             || extent < 0 || settings_.prefetchBlockCount == 0 ) {
            return { Status::InvalidInput, QStringLiteral( "Invalid acquired indexing input" ) };
        }
        const auto nativeMaximum = std::numeric_limits<LineLength::UnderlyingType>::max() - 1;
        const LineLength limit{ std::min( nativeMaximum,
            maximumLineLength ? maximumLineLength->get() : nativeMaximum ) };
        doIndex( source, 0_offset, {}, extent, limit );
        if ( interruptRequest_ ) {
            IndexingData::MutateAccessor{ indexing_data_.get() }.clear( settings_ );
            return { Status::Cancelled, {} };
        }
        const auto snapshot = IndexingData::ConstAccessor{ indexing_data_.get() }.getContentSnapshot();
        if ( !snapshot || snapshot->byteSize() != extent ) {
            throw IndexedContentError( "Prepared index does not cover its captured extent" );
        }
        return { Status::Ready, {} };
    } catch ( const IndexingLimitError& ) {
        failure = { Status::ResourceLimit, QStringLiteral( "Source line exceeds the indexing limit" ) };
    } catch ( const std::bad_alloc& ) {
        failure = { Status::ResourceLimit, QStringLiteral( "Insufficient memory for private indexing" ) };
    } catch ( const std::exception& error ) {
        failure = { Status::ReadFailure, QString::fromUtf8( error.what() ) };
    }
    IndexingData::MutateAccessor{ indexing_data_.get() }.clear( settings_ );
    return failure;
}

// Called in the worker thread's context
OperationResult FullIndexOperation::run()
{
    try {
        LOG_INFO << "FullIndexOperation::run(), file " << fileName_.toStdString();

        Q_EMIT indexingProgressed( 0 );

        {
            IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
            scopedAccessor.clear( settings_ );
            scopedAccessor.forceEncoding( forcedEncoding_ );
        }

        doIndex( 0_offset );

        LOG_INFO << "FullIndexOperation: ... finished, interrupt = "
                 << static_cast<bool>( interruptRequest_ );

        const auto result = interruptRequest_ ? false : true;
        Q_EMIT indexingFinished( result );
        return result;
    } catch ( const std::exception& err ) {
        const auto errorString = QString( "FullIndexOperation failed: %1" ).arg( err.what() );
        LOG_ERROR << errorString;
        dispatchToMainThread( [ errorString ]() {
            IssueReporter::askUserAndReportIssue( IssueTemplate::Exception, errorString );
        } );

        // Always clear on full-load failure: full loads have no prior coherent
        // snapshot to preserve, and partial blocks may already have been published.
        {
            IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
            scopedAccessor.clear( settings_ );
        }

        Q_EMIT indexingFinished( false );
        return false;
    }
}

OperationResult PartialIndexOperation::run()
{
    IndexedContentSnapshot::Ptr savedSnapshot;
    IndexedHash savedHash{};
    LineLength savedMaxLength{ 0 };
    QTextCodec* savedGuess = nullptr;
    {
        IndexingData::ConstAccessor constAccessor{ indexing_data_.get() };
        savedSnapshot = constAccessor.getContentSnapshot();
        savedHash = constAccessor.getHash();
        savedMaxLength = constAccessor.getMaxLength();
        savedGuess = constAccessor.getEncodingGuess();
    }

    try {
        LOG_INFO << "PartialIndexOperation::run(), file " << fileName_.toStdString();

        const auto initialPosition = OffsetInFile( savedHash.size );

        LOG_INFO << "PartialIndexOperation: Starting the count at " << initialPosition << " ...";

        Q_EMIT indexingProgressed( 0 );

        doIndex( initialPosition );

        LOG_INFO << "PartialIndexOperation: ... finished counting.";

        const auto result = interruptRequest_ ? false : true;
        Q_EMIT indexingFinished( result );
        return result;
    } catch ( const std::exception& err ) {
        const auto errorString = QString( "PartialIndexOperation failed: %1" ).arg( err.what() );
        LOG_ERROR << errorString;
        dispatchToMainThread( [ errorString ]() {
            IssueReporter::askUserAndReportIssue( IssueTemplate::Exception, errorString );
        } );

        {
            IndexingData::MutateAccessor scopedAccessor{ indexing_data_.get() };
            if ( rebuiltFromStart_ ) {
                scopedAccessor.clear( settings_ );
            }
            else {
                // Restore the pre-operation coherent snapshot, extent, and fast-change
                // digests so a failed mid-stream read never leaves extent ahead of digests.
                scopedAccessor.restoreSnapshotState( savedSnapshot, savedHash, savedMaxLength,
                                                     savedGuess );
            }
        }

        Q_EMIT indexingFinished( false );
        return false;
    }
}

OperationResult CheckFileChangesOperation::run()
{
    try {
        LOG_INFO << "CheckFileChangesOperation::run(), file " << fileName_.toStdString();
        const auto result = doCheckFileChanges();
        Q_EMIT fileCheckFinished( result );
        return result;
    } catch ( const std::exception& err ) {
        const auto errorString
            = QString( "CheckFileChangesOperation failed: %1" ).arg( err.what() );
        LOG_ERROR << errorString;
        dispatchToMainThread( [ errorString ]() {
            IssueReporter::askUserAndReportIssue( IssueTemplate::Exception, errorString );
        } );
        Q_EMIT fileCheckFinished( MonitoredFileStatus::Truncated );
        return MonitoredFileStatus::Truncated;
    }
}

MonitoredFileStatus CheckFileChangesOperation::doCheckFileChanges()
{
    QFileInfo info( fileName_ );
    IndexedHash indexedHash;
    IndexedContentSnapshot::Ptr previousSnapshot;
    {
        IndexingData::ConstAccessor accessor{ indexing_data_.get() };
        indexedHash = accessor.getHash();
        previousSnapshot = accessor.getContentSnapshot();
    }
    const auto realFileSize = info.size();

    if ( realFileSize == 0 || realFileSize < indexedHash.size ) {
        LOG_INFO << "File truncated";
        return MonitoredFileStatus::Truncated;
    }
    else {
        QFile file( fileName_ );

        QByteArray buffer{ IndexingBlockSize, Qt::Uninitialized };

        bool isFileModified = false;

        if ( !file.isOpen()
             && !klogg::platform::openFileSharedForReplacement( file, QIODevice::ReadOnly ) ) {
            LOG_INFO << "File failed to open";
            return MonitoredFileStatus::Truncated;
        }

        const auto openedId = klogg::platform::fileIdentity( file );
        if ( previousSnapshot && previousSnapshot->isFileBacked() ) {
            const auto previousId = previousSnapshot->fileIdentity();
            if ( previousId && openedId && *previousId != *openedId ) {
                LOG_INFO << "File object replaced on disk";
                return MonitoredFileStatus::Truncated;
            }
        }

        const auto getDigest = [ &file, &buffer ]( const qint64 indexedSize ) {
            FileDigest fileDigest;
            auto readSize = 0ll;
            auto totalSize = 0ll;
            do {
                const auto bytesToRead
                    = std::min( static_cast<qint64>( buffer.size() ), indexedSize - totalSize );
                readSize = file.read( buffer.data(), bytesToRead );

                if ( readSize > 0 ) {
                    fileDigest.addData( buffer.data(), static_cast<size_t>( readSize ) );
                    totalSize += readSize;
                }

            } while ( readSize > 0 && totalSize < indexedSize );

            return fileDigest.digest();
        };
        if ( settings_.fastModificationDetection ) {
            const auto headerDigest = getDigest( indexedHash.headerSize );

            LOG_INFO << "indexed header xxhash " << indexedHash.headerDigest;
            LOG_INFO << "current header xxhash " << headerDigest << ", size "
                     << indexedHash.headerSize;

            isFileModified = headerDigest != indexedHash.headerDigest;

            if ( !isFileModified ) {
                if ( indexedHash.tailHashStale && previousSnapshot
                     && previousSnapshot->isFileBacked()
                     && previousSnapshot->byteSize() == indexedHash.size ) {
                    const auto hashSize = std::min<qint64>( indexedHash.size, IndexingBlockSize );
                    const auto tailOffset = indexedHash.size - hashSize;
                    quint64 computedTail = indexedHash.headerDigest;
                    if ( tailOffset > 0 ) {
                        FileDigest snapTailDigest;
                        const auto snapTail = previousSnapshot->readBytes( tailOffset, hashSize );
                        snapTailDigest.addData( snapTail.constData(),
                                                static_cast<size_t>( snapTail.size() ) );
                        computedTail = snapTailDigest.digest();
                    }
                    indexedHash.tailOffset = tailOffset;
                    indexedHash.tailSize = hashSize;
                    indexedHash.tailDigest = computedTail;
                    indexedHash.tailHashStale = false;
                    IndexingData::MutateAccessor mutateAccessor{ indexing_data_.get() };
                    if ( mutateAccessor.getIndexedSize() == indexedHash.size ) {
                        mutateAccessor.setTailHash( computedTail, tailOffset, hashSize );
                    }
                }
                file.seek( indexedHash.tailOffset );
                const auto tailDigest = getDigest( indexedHash.tailSize );

                LOG_INFO << "indexed tail xxhash " << indexedHash.tailDigest;
                LOG_INFO << "current tail xxhash " << tailDigest << ", size "
                         << indexedHash.tailSize;

                isFileModified = tailDigest != indexedHash.tailDigest;
            }
        }
        else {

            const auto realHashDigest = getDigest( indexedHash.size );

            LOG_INFO << "indexed xxhash " << indexedHash.fullDigest;
            LOG_INFO << "current xxhash " << realHashDigest;

            isFileModified = realHashDigest != indexedHash.fullDigest;
        }

        if ( openedId ) {
            const auto pathIdAfterHash = klogg::platform::fileIdentity( fileName_ );
            if ( !pathIdAfterHash || *pathIdAfterHash != *openedId ) {
                LOG_INFO << "File object replaced on disk during modification check";
                return MonitoredFileStatus::Truncated;
            }
        }

        if ( isFileModified ) {
            LOG_INFO << "File changed in indexed range";
            return MonitoredFileStatus::Truncated;
        }
        else if ( realFileSize > indexedHash.size ) {
            LOG_INFO << "New data on disk";
            return MonitoredFileStatus::DataAdded;
        }
        else {
            LOG_INFO << "No change in file";
            return MonitoredFileStatus::Unchanged;
        }
    }
}

namespace klogg::indexing {

namespace {

void parseBlockIntoBuilder( OffsetInFile::UnderlyingType blockBeginning,
                            const klogg::vector<char>& block, IndexingState& state,
                            IndexedContentBuilder& builder )
{
    using namespace parse_data_block;

    FindDelimeter findNextDelimeter = state.encodingParams.lineFeedWidth == 1
        ? findNextSingleByteDelimeter
        : findNextMultiByteDelimeter;

    bool isEndOfBlock = false;
    const qint64 blockEndOffset = blockBeginning + static_cast<qint64>( block.size() );
    std::array<OffsetInFile, 4096> lineBatch{};
    size_t batchCount = 0;
    const auto flushBatch = [&]() {
        if ( batchCount > 0 ) {
            builder.appendFileLineEnds( lineBatch.data(), batchCount, blockEndOffset );
            batchCount = 0;
        }
    };

    while ( !isEndOfBlock ) {
        if ( state.pos > blockBeginning + klogg::ssize( block ) ) {
            break;
        }

        auto posWithinBlock = type_safe::narrow_cast<int>(
            state.pos >= blockBeginning ? ( state.pos - blockBeginning ) : 0 );

        isEndOfBlock = posWithinBlock == klogg::ssize( block );

        if ( !isEndOfBlock ) {
            std::tie( isEndOfBlock, posWithinBlock, state.additional_spaces )
                = findNextLineFeed( blockBeginning, block, posWithinBlock, state,
                                    findNextDelimeter );
        }

        const auto currentDataEnd = posWithinBlock + blockBeginning;
        const auto length = klogg::indexing::lineLength(
            currentDataEnd - state.pos, state.additional_spaces,
            state.encodingParams.lineFeedWidth );
        state.max_length = std::max( state.max_length, length );

        if ( !isEndOfBlock ) {
            state.end = currentDataEnd;
            state.pos = state.end + state.encodingParams.lineFeedWidth;
            state.additional_spaces = 0;
            lineBatch[ batchCount++ ] = OffsetInFile( state.pos );
            if ( batchCount == lineBatch.size() ) {
                flushBatch();
            }
        }
    }

    flushBatch();
}

void updateBlockDigests( IndexingState& state, const char* data, size_t size )
{
    const auto bSize = static_cast<qint64>( size );
    if ( !state.preserveExistingHeaderHash && state.headerHashedBytes < IndexingBlockSize ) {
        const auto take = std::min<qint64>( bSize, IndexingBlockSize - state.headerHashedBytes );
        state.headerDigest.addData( data, static_cast<size_t>( take ) );
        state.headerHashedBytes += take;
    }
    if ( bSize >= IndexingBlockSize ) {
        state.tailWindow.assign( data + ( bSize - IndexingBlockSize ), data + bSize );
    }
    else if ( static_cast<qint64>( state.tailWindow.size() ) + bSize <= IndexingBlockSize ) {
        state.tailWindow.insert( state.tailWindow.end(), data, data + bSize );
    }
    else {
        const auto drop
            = static_cast<qint64>( state.tailWindow.size() ) + bSize - IndexingBlockSize;
        state.tailWindow.erase(
            state.tailWindow.begin(),
            state.tailWindow.begin() + static_cast<std::ptrdiff_t>( drop ) );
        state.tailWindow.insert( state.tailWindow.end(), data, data + bSize );
    }
}

QTextCodec* resolveFallbackCodec( const IndexingSettings& settings )
{
    QTextCodec* fallback = settings.defaultEncodingMib >= 0
        ? QTextCodec::codecForMib( settings.defaultEncodingMib )
        : nullptr;
    return fallback ? fallback : QTextCodec::codecForName( "UTF-8" );
}

} // namespace

bool indexManagedFileInitial( IndexingData& indexingData, QFile& file,
                              const IndexingSettings& settings, QTextCodec* forcedEncoding )
{
    if ( !file.isOpen() || !file.isReadable() ) {
        return false;
    }

    QString handleError;
    auto readHandle = klogg::platform::SharedReadOnlyHandle::duplicateFrom( file, &handleError );
    if ( !readHandle ) {
        LOG_ERROR << "Cannot acquire read handle for managed file: " << handleError;
        return false;
    }

    const auto identity = klogg::platform::fileIdentity( file );
    const auto fileSize = file.size();

    IndexingState state;
    state.file_size = fileSize;
    state.fileTextCodec = forcedEncoding;
    state.encodingGuess = nullptr;

    const EncodingParameters initialParams
        = state.fileTextCodec ? EncodingParameters( state.fileTextCodec ) : EncodingParameters{};
    auto builder = IndexedContentBuilder::createFileBacked(
        std::move( readHandle ), initialParams, settings.lineIndexMemoryBudget,
        settings.compressedIndex, identity );

    if ( !file.seek( 0 ) ) {
        return false;
    }

    FileDigest fullDigest;
    qint64 offset = 0;
    klogg::vector<char> block;
    while ( offset < fileSize ) {
        const auto toRead = std::min<qint64>( IndexingBlockSize, fileSize - offset );
        block.resize( static_cast<size_t>( toRead ) );
        const auto readBytes = file.read( block.data(), toRead );
        if ( readBytes <= 0 ) {
            // File truncated or read error before reaching the captured extent.
            // Abort without mutating indexingData so prior state stays intact.
            LOG_ERROR << "indexManagedFileInitial short read at offset " << offset << " of "
                      << fileSize;
            return false;
        }
        block.resize( static_cast<size_t>( readBytes ) );

        if ( !state.encodingGuess ) {
            state.encodingGuess = EncodingDetector::getInstance().detectEncoding(
                block, settings.defaultEncodingMib );
        }
        if ( !state.fileTextCodec ) {
            state.fileTextCodec = forcedEncoding ? forcedEncoding : state.encodingGuess;
        }
        state.encodingParams = EncodingParameters( state.fileTextCodec );
        builder.setEncodingParameters( state.encodingParams );

        parseBlockIntoBuilder( offset, block, state, builder );
        builder.advanceFileExtent( offset, block.size() );
        updateBlockDigests( state, block.data(), block.size() );
        if ( !settings.fastModificationDetection ) {
            fullDigest.addData( block.data(), block.size() );
        }
        offset += readBytes;
    }

    if ( !state.encodingGuess ) {
        state.encodingGuess = resolveFallbackCodec( settings );
    }
    if ( !state.fileTextCodec ) {
        state.fileTextCodec = state.encodingGuess;
    }

    const auto finalSnapshot = builder.snapshot( state.fileTextCodec->name(), true );
    const auto hashSize = std::min<qint64>( finalSnapshot->byteSize(), IndexingBlockSize );
    const auto headerHash = state.headerDigest.digest();
    const auto tailOffset = finalSnapshot->byteSize() - hashSize;
    quint64 tailHash = headerHash;
    if ( tailOffset > 0 ) {
        FileDigest tailDigest;
        const auto tailWindowSize = static_cast<qint64>( state.tailWindow.size() );
        if ( tailWindowSize < hashSize ) {
            const auto prefixNeeded = hashSize - tailWindowSize;
            const auto prefixBytes = finalSnapshot->readBytes( tailOffset, prefixNeeded );
            tailDigest.addData( prefixBytes.constData(),
                                static_cast<size_t>( prefixBytes.size() ) );
        }
        if ( tailWindowSize > 0 ) {
            const auto offsetInWindow
                = tailWindowSize > hashSize ? static_cast<size_t>( tailWindowSize - hashSize ) : 0u;
            const auto take = static_cast<size_t>( std::min( tailWindowSize, hashSize ) );
            tailDigest.addData( state.tailWindow.data() + offsetInWindow, take );
        }
        tailHash = tailDigest.digest();
    }

    IndexedHash finalHash{};
    finalHash.size = finalSnapshot->byteSize();
    finalHash.fullDigest = settings.fastModificationDetection ? 0 : fullDigest.digest();
    finalHash.headerSize = hashSize;
    finalHash.headerDigest = headerHash;
    finalHash.tailSize = hashSize;
    finalHash.tailOffset = tailOffset;
    finalHash.tailDigest = tailHash;
    finalHash.tailHashStale = false;

    const auto maxLength = std::min<LineLength::UnderlyingType>(
        state.max_length, std::numeric_limits<LineLength::UnderlyingType>::max() );

    IndexingData::MutateAccessor accessor{ &indexingData };
    accessor.commitManagedInitial( settings, forcedEncoding, state.encodingGuess,
                                   LineLength( maxLength ), std::move( fullDigest ),
                                   std::move( state.headerDigest ), state.headerHashedBytes,
                                   finalHash, state.additional_spaces, finalSnapshot );
    return true;
}

bool indexManagedFileAppend( IndexingData& indexingData, const char* data, size_t size,
                             qint64 expectedNewFileSize,
                             const std::optional<klogg::platform::FileIdentity>& identity,
                             const IndexingSettings& settings )
{
    if ( size == 0 ) {
        return true;
    }

    IndexedContentSnapshot::Ptr previousContent;
    QTextCodec* forcedEncoding = nullptr;
    QTextCodec* existingGuess = nullptr;
    LineLength existingMaxLength{ 0 };
    std::optional<LineLength::UnderlyingType> cachedTrailingSpaces;
    {
        IndexingData::ConstAccessor accessor{ &indexingData };
        previousContent = accessor.getContentSnapshot();
        forcedEncoding = accessor.getForcedEncoding();
        existingGuess = accessor.getEncodingGuess();
        existingMaxLength = accessor.getMaxLength();
        cachedTrailingSpaces = accessor.getTrailingAdditionalSpaces();
    }

    if ( !previousContent || !previousContent->isFileBacked() ) {
        return false;
    }
    const auto previousIdentity = previousContent->fileIdentity();
    if ( identity && previousIdentity && *identity != *previousIdentity ) {
        return false;
    }
    const auto previousSize = previousContent->byteSize();
    if ( previousSize == expectedNewFileSize ) {
        // Concurrent reload already indexed through expectedNewFileSize.
        return true;
    }
    if ( previousSize + static_cast<qint64>( size ) != expectedNewFileSize ) {
        return false;
    }

    IndexedContentBuilder builder( previousContent );
    IndexingState state;
    state.pos = previousSize;
    state.file_size = expectedNewFileSize;
    state.max_length = existingMaxLength.get();

    qint64 carryBytes = 0;
    if ( previousSize == 0 ) {
        state.encodingGuess = nullptr;
        state.fileTextCodec = forcedEncoding;
    }
    else {
        state.encodingGuess = existingGuess;
        state.fileTextCodec = forcedEncoding ? forcedEncoding : existingGuess;

        const auto lastComplete = builder.lastCompleteEnd();
        if ( previousSize > lastComplete ) {
            const auto trailingBytes = previousSize - lastComplete;
            const EncodingParameters params = state.fileTextCodec
                ? EncodingParameters( state.fileTextCodec )
                : EncodingParameters{};
            carryBytes = params.lineFeedWidth > 1 ? ( trailingBytes % params.lineFeedWidth )
                                                  : qint64{ 0 };
            state.pos = lastComplete;

            if ( cachedTrailingSpaces.has_value() ) {
                state.additional_spaces = *cachedTrailingSpaces;
            }
            else {
                const auto prefixLength = trailingBytes - carryBytes;
                if ( prefixLength > 0 ) {
                    using namespace parse_data_block;
                    const auto findDelimeter = params.lineFeedWidth == 1
                        ? findNextSingleByteDelimeter
                        : findNextMultiByteDelimeter;
                    auto scanned = qint64{ 0 };
                    while ( scanned < prefixLength ) {
                        const auto chunkLen
                            = std::min<qint64>( prefixLength - scanned, IndexingBlockSize );
                        const auto chunk
                            = previousContent->readBytes( lastComplete + scanned, chunkLen );
                        klogg::vector<char> chunkVec( chunk.constData(),
                                                      chunk.constData() + chunk.size() );
                        state.additional_spaces = expandTabsInLine(
                            lastComplete + scanned, chunkVec,
                            std::string_view( chunkVec.data(), chunkVec.size() ), lastComplete,
                            params, findDelimeter, state.additional_spaces );
                        scanned += chunk.size();
                        if ( chunk.isEmpty() ) break;
                    }
                }
            }
        }
    }

    klogg::vector<char> parseBlock;
    qint64 parseBlockStart = previousSize;
    if ( carryBytes > 0 ) {
        const auto carry = previousContent->readBytes( previousSize - carryBytes, carryBytes );
        parseBlock.reserve( static_cast<size_t>( carry.size() ) + size );
        parseBlock.insert( parseBlock.end(), carry.constData(), carry.constData() + carry.size() );
        parseBlock.insert( parseBlock.end(), data, data + size );
        parseBlockStart = previousSize - carryBytes;
    }
    else {
        parseBlock.assign( data, data + size );
    }

    if ( !state.encodingGuess ) {
        state.encodingGuess = EncodingDetector::getInstance().detectEncoding(
            parseBlock, settings.defaultEncodingMib );
    }
    if ( !state.fileTextCodec ) {
        state.fileTextCodec = forcedEncoding ? forcedEncoding : state.encodingGuess;
    }
    state.encodingParams = EncodingParameters( state.fileTextCodec );
    builder.setEncodingParameters( state.encodingParams );

    parseBlockIntoBuilder( parseBlockStart, parseBlock, state, builder );
    builder.advanceFileExtent( previousSize, size );

    const auto finalSnapshot = builder.snapshot( state.fileTextCodec->name(), true );

    IndexingData::MutateAccessor accessor{ &indexingData };
    const auto maxLength = std::min<LineLength::UnderlyingType>(
        state.max_length, std::numeric_limits<LineLength::UnderlyingType>::max() );
    if ( carryBytes == 0 ) {
        accessor.addAll( parseBlock, LineLength( maxLength ), state.encodingGuess );
    }
    else {
        klogg::vector<char> appendedOnly( data, data + size );
        accessor.addAll( appendedOnly, LineLength( maxLength ), state.encodingGuess );
    }

    const auto headerDigest = accessor.appendManagedHeaderDigest( data, size, IndexingBlockSize );
    if ( expectedNewFileSize <= IndexingBlockSize ) {
        accessor.setTailHash( headerDigest, 0, expectedNewFileSize );
    }
    else {
        accessor.markTailHashStale();
    }
    accessor.setTrailingAdditionalSpaces( state.additional_spaces );
    accessor.setEncodingGuess( state.encodingGuess );
    accessor.setContentSnapshot( finalSnapshot );
    accessor.setProgress( 100 );
    return true;
}

} // namespace klogg::indexing
