/*
 * Copyright (C) 2026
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

#ifndef LIVESTREAMFILESINK_H
#define LIVESTREAMFILESINK_H

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <QByteArray>
#include <QLockFile>
#include <QObject>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QTimer>

#include "indexedcontent.h"
#include "linetypes.h"
#include "livestreamtypes.h"
#include "logdata.h"
#include "platform/platform_files.h"
#include "rollingfilemanager.h"

class QSaveFile;
class SecureCaptureDirectory;

namespace klogg {

// LiveStreamFileSink bridges live log stream producers (ADB, iOS, etc.) onto
// a real append-only log file read directly by LogData.
//
// Architectural invariants:
// 1. Unsaved live sessions write raw stream bytes to
//    <captureRoot>/<captureId>/capture.log, attached to LogData via
//    attachManagedFile().
// 2. Save Live Log As (Preserve ANSI) atomically publishes and rebinds BOTH
//    the writer and LogData directly onto <targetPath>, removing the temporary
//    capture.log (zero double disk usage).
// 3. Save Live Log As (Strip ANSI) keeps raw bytes in
//    <captureRoot>/<captureId>/capture.log (so LogData retains lossless ANSI
//    mode & encoding switching without creating hidden sidecar files in the
//    user's directory) and mirrors ANSI-stripped lines to <targetPath>.
// 4. Rolling rotation (Option A) rotates the active file via RollingFileManager
//    and resets LogData to the fresh active file, identical to Follow Mode on a
//    logrotate-rotated single file.
class LiveStreamFileSink : public QObject {
    Q_OBJECT

  public:
    enum class AppendDisposition : std::uint8_t {
        Complete,
        RejectedUnchanged,
        PartialKnown,
        PartialUnknown,
    };

    enum class CaptureFailure : std::uint8_t {
        Write,
        Directory,
        Unexpected,
    };

    enum class ExportFailure : std::uint8_t {
        Busy,
        Cancelled,
        TailOverflow,
        PartialUnknown,
        SnapshotRead,
        Write,
        Publish,
        PublishedReopen,
        PublishedCutover,
    };

    struct AppendResult {
        AppendDisposition disposition = AppendDisposition::Complete;
        qint64 acceptedBytes = 0;
        qint64 committedBytes = 0;
        LinesCount committedLines = 0_lcount;
        std::optional<qint64> outputBytes = qint64{ 0 };
        std::optional<CaptureFailure> failure;
        std::optional<CaptureOutputError> outputFailure;
        bool rotated = false;
        bool notificationFailed = false;
    };

    struct ExportBatch {
        std::uint64_t sequence = 0;
        QByteArray rawBytes;
    };

    struct ExportCandidate {
        std::uint64_t id = 0;
        std::uint64_t firstTailSequence = 0;
        IndexedContentSnapshot::Ptr snapshot;
        LiveLogSaveAnsiMode ansiMode = LiveLogSaveAnsiMode::Strip;
        QByteArray codecName;
        QString prefilterPattern;
    };

    struct ExportTail {
        std::vector<ExportBatch> batches;
        std::optional<ExportFailure> failure;
    };

    struct ExportEncodingState {
        QByteArray partialLine;
        std::optional<std::uint64_t> nextTailSequence;
    };

    struct ExportActivation {
        bool success = false;
        std::optional<ExportFailure> failure;
    };

    using ExportWrite = std::function<qint64( const QByteArray& )>;
    using ExportCancelled = std::function<bool()>;

    static bool isValidCaptureId( const QString& captureId );
    static QString defaultRootPath();
    static void cleanupUnusedCapturesAsync( const QSet<QString>& retainedCaptureIds,
                                            const QString& captureRoot = {} );
    static void shutdownBackgroundWorkers();

    LiveStreamFileSink( QString captureId, std::shared_ptr<LogData> logData,
                        QString captureRoot = {}, QObject* parent = nullptr );
    ~LiveStreamFileSink() override;

    LiveStreamFileSink( const LiveStreamFileSink& ) = delete;
    LiveStreamFileSink& operator=( const LiveStreamFileSink& ) = delete;

    AppendResult appendUtf8( const QByteArray& data );
    AppendResult finishInput();
    void clear();

    void setRollingLimits( qint64 maxFileSize, int backupCount );
    qint64 rollingMaxFileSize() const;
    int rollingBackupCount() const;

    bool bindOutputFile( const QString& outputPath,
                         LiveLogSaveAnsiMode ansiMode = LiveLogSaveAnsiMode::Strip,
                         OutputBindMode mode = OutputBindMode::FreshSave );
    bool ensureBoundOutputFile();
    QString boundOutputFile() const;
    LiveLogSaveAnsiMode outputAnsiMode() const;
    bool hasActiveOutputBinding( const QString& outputPath, LiveLogSaveAnsiMode ansiMode ) const;
    std::optional<CaptureOutputError> outputError() const;
    std::optional<CaptureOutputError> flushOutputForClose();

    // Async atomic Save Live Log As cutover API.
    std::optional<ExportCandidate> beginOutputExport( LiveLogSaveAnsiMode ansiMode,
                                                      qint64 maximumTailBytes );
    ExportTail takeOutputExportTail( std::uint64_t candidateId );
    void cancelOutputExport( std::uint64_t candidateId );
    ExportActivation publishStagedOutputExport( std::uint64_t candidateId,
                                                const QString& outputPath,
                                                ExportEncodingState encodingState,
                                                QSaveFile& stagedOutput,
                                                const std::function<void()>& afterPublish = {} );
    static bool writeOutputExportSnapshot( const ExportCandidate& candidate,
                                           ExportEncodingState& state, const ExportWrite& write,
                                           const ExportCancelled& cancelled = {} );
    static bool writeOutputExportBatches( const ExportCandidate& candidate,
                                          const std::vector<ExportBatch>& batches,
                                          ExportEncodingState& state, const ExportWrite& write );
    static bool flushOutputExportTrailingPartial( const ExportCandidate& candidate,
                                                  ExportEncodingState& state,
                                                  const ExportWrite& write );
    bool hasPendingOutputExport() const;

    QString captureId() const;
    QString captureDirectory() const;
    QString backingFilePath() const;
    std::shared_ptr<LogData> logData() const;
    void deleteCaptureFiles();

  Q_SIGNALS:
    void outputHealthChanged( bool healthy, CaptureOutputError error );

  private:
    friend struct LiveStreamFileSinkTestAccess;
    friend struct LiveStreamFileSinkCloseTestAccess;
    struct PendingExport {
        std::uint64_t id = 0;
        std::uint64_t firstTailSequence = 0;
        qint64 maximumTailBytes = 0;
        qint64 tailBytes = 0;
        LiveLogSaveAnsiMode ansiMode = LiveLogSaveAnsiMode::Strip;
        QByteArray codecName;
        QString prefilterPattern;
        std::deque<ExportBatch> tail;
        std::optional<ExportFailure> failure;
    };

    bool openBackingFile( const QString& path, bool truncate,
                          const std::optional<klogg::platform::FileIdentity>& expectedIdentity
                          = std::nullopt );
    bool prepareTempRawBacking( RollingFileManager& outTempBacking,
                                std::optional<klogg::platform::FileIdentity>& outTempId );
    IndexedContentSnapshot::Ptr syncedSnapshot();
    void syncTrailingNewlineStateFromFile( const QString& path );
    bool isBoundInPreserveMode() const;
    bool isBoundInStripMode() const;
    bool isOutputActive() const;
    void journalExportBytes( const QByteArray& bytes );
    std::optional<CaptureOutputError> writeStrippedMirrorBytes( const QByteArray& bytes,
                                                                bool flushTrailingPartial,
                                                                qint64& outputBytesWritten );
    bool recreateDeletedPreserveOutput();
    bool recreateDeletedStripOutput();
    void reportOutputError( CaptureOutputError error );
    void clearOutputError();
    void startFlushTimer();
    void stopFlushTimer();
    void onFlushTimer();
    static QByteArray formatStrippedLine( const QByteArray& rawLine, QTextCodec* codec,
                                          const QRegularExpression& prefilter );
    static bool streamSnapshotToDevice( const IndexedContentSnapshot::Ptr& snapshot,
                                        LiveLogSaveAnsiMode ansiMode, QTextCodec* codec,
                                        const QRegularExpression& prefilter,
                                        const ExportWrite& write,
                                        const ExportCancelled& cancelled = {} );

    mutable std::recursive_mutex mutex_;
    QString captureId_;
    QString captureRoot_;
    QString captureDirectory_;
    QString tempCaptureLogPath_;
    QString activeBackingPath_;
    std::unique_ptr<SecureCaptureDirectory> captureDir_;
    std::unique_ptr<QLockFile> processLease_;
    std::shared_ptr<LogData> logData_;

    RollingFileManager backingFile_;
    RollingFileManager stripMirror_;
    QString boundOutputFile_;
    LiveLogSaveAnsiMode outputAnsiMode_ = LiveLogSaveAnsiMode::Strip;
    qint64 rollingMaxFileSize_ = 0;
    int rollingBackupCount_ = 0;

    QByteArray stripPartialLine_;
    bool inputFinished_ = false;
    bool pendingGenerationSeparator_ = false;
    bool lastWrittenByteWasNewline_ = true;
    std::optional<CaptureOutputError> lastOutputError_;
    std::optional<CaptureOutputError> unresolvedOutputLossError_;
    std::optional<CaptureOutputError> closeFlushErrorForTesting_;
    std::optional<CaptureFailure> failNextAppendForTesting_;

    std::uint64_t nextExportId_ = 1;
    std::uint64_t nextExportSequence_ = 1;
    std::optional<PendingExport> pendingExport_;

    QTimer flushTimer_;
};

} // namespace klogg

#endif // LIVESTREAMFILESINK_H
