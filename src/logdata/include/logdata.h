/*
 * Copyright (C) 2009, 2010, 2013, 2014, 2015 Nicolas Bonnefon and other contributors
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

#ifndef LOGDATA_H
#define LOGDATA_H

#include <memory>

#include <QDateTime>
#include <QFile>
#include <QFuture>
#include <QFutureInterface>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QTextCodec>
#include <QTimer>
#include <qregularexpression.h>
#include <qtextcodec.h>
#include <optional>
#include <string_view>
#include <vector>

#include "fileholder.h"
#include "filewatcher.h"
#include "loadingstatus.h"
#include "logdataoperation.h"
#include "logdataworker.h"
#include "platform/platform_files.h"
#include "searchablelogdata.h"

class LogFilteredData;
class PreparedFileSource;

// Thrown when trying to attach an already attached LogData
class CantReattachErr {
};

// Represents a complete set of data to be displayed (ie. a log file content)
// This class is thread-safe.
class LogData : public SearchableLogData {
    Q_OBJECT

  public:
    LogData();
    ~LogData();

    LogData( const LogData& ) = delete;
    LogData& operator=( const LogData&& ) = delete;

    LogData( LogData&& ) = delete;
    LogData& operator=( LogData&& ) = delete;

    // Attaches the LogData to a file on disk
    // It starts the asynchronous indexing and returns (almost) immediately
    // Attaching to a non existant file works and the file is reported
    // to be empty.
    // Reattaching is forbidden and will throw.
    void attachFile( const QString& fileName );
    // Owner-thread construction from a fully quiescent private source. No path
    // acquisition, watcher registration or loading notification occurs here.
    // Success consumes source. Complete loading after binding the private view;
    // activate only at publication to register watching and release its reader.
    static std::unique_ptr<LogData> fromPrepared( std::unique_ptr<PreparedFileSource>& source );
    bool completePreparedLoading();
    bool activatePrepared();
    // Attaches LogData to a file on disk managed by an in-process appending
    // writer (e.g. a live log stream sink). Reuses the full single-file
    // FileBackedIndexedStorage, BoundedLinePositionStorage, EncodingDetector,
    // reload, and FileWatcher stack.
    bool attachManagedFile( const QString& fileName );
    // Synchronously indexes bytes just written to the managed backing file and
    // schedules a coalesced loadingFinished notification.
    bool indexManagedAppend( const char* data, size_t size, qint64 expectedNewFileSize,
                             const std::optional<klogg::platform::FileIdentity>& identity );
    // Atomically transitions the managed file to a new path (e.g. after Save As
    // cutover or deleted-file recovery), preserving the existing index when
    // byte-identical.
    bool rebindManagedFile( const QString& newFileName,
                            const std::optional<klogg::platform::FileIdentity>& expectedIdentity
                            = std::nullopt,
                            bool preserveIndex = true );
    // Resets the managed file index from offset 0 (used on clear or rolling
    // rotation), emitting MonitoredFileStatus::Truncated.
    bool resetManagedFile( const QString& fileName );
    // Reconciles any deferred managed append bytes or in-flight worker work so
    // indexedContentSnapshot() reflects all bytes flushed to disk.
    bool syncManagedFileForSnapshot( qint64 expectedMinimumByteSize = 0 );
    // Synchronously flushes any coalesced loadingFinished timer for managed appends.
    void flushManagedLoadingFinished();
    // Returns the currently attached file path.
    QString attachedFileName() const { return indexingFileName_; }

    // Interrupt the loading and report a null file.
    // Does nothing if no loading in progress.
    void interruptLoading() override;
    // Owner-thread, irreversible quiescence request. Keep the source alive and
    // process owner-thread events until the future finishes; never wait on it
    // synchronously from that thread. Does not retire filtered/search readers.
    QFuture<void> retire();
    // Creates a new filtered data.
    // ownership is passed to the caller
    std::unique_ptr<LogFilteredData> getNewFilteredData() const override;
    // Returns the size if the file in bytes
    qint64 getFileSize() const override;
    // Returns the last modification date for the file.
    // Null if the file is not on disk.
    QDateTime getLastModifiedDate() const override;
    // Throw away all the file data and reload/reindex.
    void reload( QTextCodec* forcedEncoding = nullptr ) override;

    // Get the auto-detected encoding for the indexed text.
    QTextCodec* getDetectedEncoding() const override;

    void setPrefilter( const QString& prefilterPattern ) override;
    void setAnsiProcessingMode( AnsiProcessingMode mode ) override;
    void setInterpretationPolicy( const klogg::LineInterpretationPolicy& policy ) override;
    klogg::LineInterpretationPolicy interpretationPolicy() const;

    RawLines getLinesRaw( LineNumber first, LinesCount number ) const override;

    // Immutable indexed bytes, leased independently of this LogData and its path.
    IndexedContentSnapshot::Ptr indexedContentSnapshot() const;
    ReadSnapshot::Ptr searchableSnapshot() const override;
    klogg::LogSnapshot::Ptr createReadSnapshot( klogg::SnapshotScope scope ) const override;
    OptionalLineNumber rowForIdentity( const klogg::LogRowId& identity ) const override;

  private Q_SLOTS:
    // Consider reloading the file when it changes on disk updated
    void fileChangedOnDisk( const QString& filename );
    // Called when the worker thread signals the current operation ended
    void indexingFinished( LoadingStatus status );
    // Called when a partial index detected rotation/truncation and rebuilt from 0
    void indexingTruncated();
    // Called when the worker thread signals the current operation ended
    void checkFileChangesFinished( MonitoredFileStatus status );

  private:
    friend struct LogDataManagedTimerTestAccess;
    LogData( std::shared_ptr<IndexingData> index, const QString& preparedPath );
    void connectFileWatcher();

    // Implementation of virtual functions
    QString doGetLineString( LineNumber line ) const override;
    QString doGetExpandedLineString( LineNumber line ) const override;
    klogg::vector<AnsiColorSpan> doGetLineAnsiColors( LineNumber line ) const override;
    klogg::vector<QString> doGetLines( LineNumber first, LinesCount number ) const override;
    klogg::vector<QString> doGetExpandedLines( LineNumber first, LinesCount number ) const override;
    LineNumber doGetLineNumber( LineNumber index ) const override;
    LinesCount doGetNbLine() const override;
    LineLength doGetMaxLength() const override;
    LineLength doGetLineLength( LineNumber line ) const override;
    void doSetDisplayEncoding( const char* encoding ) override;
    QTextCodec* doGetDisplayEncoding() const override;
    void doAttachReader() const override;
    void doDetachReader() const override;

    void reOpenFile() const;
    void finishOperation();
    void reconcileDeferredManagedAppend();
    void scheduleManagedLoadingFinished( int delayMs );
    void deliverManagedLoadingFinished();
    void syncDetectedDisplayEncoding( bool allowInterpretationSignal );

    klogg::vector<QString> getLinesFromFile( LineNumber first, LinesCount number,
                                           QString ( *processLine )( QString&& ) ) const;

  private:
    mutable std::shared_ptr<FileHolder> attached_file_;
    std::shared_ptr<FileHolder> activeOperationHolder_;

    // Indexing data, read by us, written by the worker thread
    std::shared_ptr<IndexingData> indexing_data_;

    OperationQueue operationQueue_;

    QString indexingFileName_;
    QString watchedFilePath_;
    // mutable std::unique_ptr<QFile> attached_file_;
    // mutable FileId attached_file_id_;

    bool keepFileClosed_;
    bool displayEncodingExplicit_ = false;
    bool hasCompletedLoad_ = false;
    bool managedFile_ = false;
    bool managedAppendDeferred_ = false;
    bool managedLoadingFinishedQueued_ = false;
    QTimer managedLoadingFinishedTimer_;
    enum class PreparedPhase : uint8_t { Native, Ready, Announced };
    PreparedPhase preparedPhase_ = PreparedPhase::Native;

    QDateTime lastModifiedDate_;

    // Codec to decode text
    TextCodecHolder codec_;
    MonitoredFileStatus fileChangedOnDisk_;

    QString prefilterPattern_;
    AnsiProcessingMode ansiProcessingMode_ = AnsiProcessingMode::Plain;

    QMetaObject::Connection fileWatcherConnection_;
    QMetaObject::Connection workerIndexingProgressConnection_;
    QMetaObject::Connection workerIndexingFinishedConnection_;
    QMetaObject::Connection workerIndexingTruncatedConnection_;
    QMetaObject::Connection workerCheckFileChangesFinishedConnection_;
    bool shuttingDown_{ false };
    bool retiring_{ false };
    QFutureInterface<void> retirementCompletion_;

    // Set when this instance has actually handed its file to the FileWatcher
    // singleton (only on successful indexing). The destructor consults it to
    // deregister exactly the files this instance registered: FileWatcher is a
    // process-wide singleton that outlives every LogData, and in the serial
    // integration-test binary an unbalanced addFile leaves dead temp paths in
    // the watch list, so the 1s polling timer keeps generating cross-test
    // file-changed traffic for files that no longer exist. Calling removeFile
    // for a file that was never added is equally undesirable because
    // EfswFileWatcher logs "The file is not watched" for unknown paths.
    bool fileWatcherRegistered_{ false };
};

#endif
