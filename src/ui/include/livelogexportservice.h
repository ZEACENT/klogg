/*
 * Copyright (C) 2026
 *
 * This file is part of klogg.
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <QEventLoop>
#include <QObject>
#include <QString>

#include "livestreamfilesink.h"

class QTimer;

namespace klogg::livelog {

enum class LiveLogExportResult : std::uint8_t {
    Succeeded,
    Cancelled,
    Busy,
    TailOverflow,
    PartialUnknown,
    SnapshotReadFailed,
    WriteFailed,
    PublishFailed,
    PublishedReopenFailed,
    PublishedCutoverFailed,
};

class LiveLogExportJob final : public QObject,
                               public std::enable_shared_from_this<LiveLogExportJob> {
    Q_OBJECT

public:
    ~LiveLogExportJob() override;

    void cancel();
    void waitForFinished();
    void onFinished( QObject* context,
                     std::function<void( LiveLogExportResult )> callback );
    bool isFinished() const;
    std::optional<LiveLogExportResult> result() const;
    QString outputPath() const;
    std::thread::id workerThreadId() const;

Q_SIGNALS:
    void progressChanged( qint64 bytesWritten );
    void finished( klogg::livelog::LiveLogExportResult result );

private Q_SLOTS:
    void executeOwnerCalls();
    void scheduleProgressDelivery();
    void deliverProgress();

private:
    friend class LiveLogExportService;
    friend struct LiveLogExportServiceTestAccess;

    LiveLogExportJob( std::shared_ptr<klogg::LiveStreamFileSink> data,
                      klogg::LiveStreamFileSink::ExportCandidate candidate,
                      QString outputPath, std::function<void()> beforeSnapshotWrite,
                      std::function<void()> beforePublication,
                      std::function<void()> afterPublish );
    void start();
    void run();
    void recordProgress( qint64 bytesWritten );
    bool progressIsSuppressed() const;
    void complete( LiveLogExportResult result );
    void cancelCandidate();
    bool invokeOnDataThread( const std::function<void()>& operation );
    klogg::LiveStreamFileSink::ExportTail takeCandidateTail();
    static LiveLogExportResult mapFailure( klogg::LiveStreamFileSink::ExportFailure failure );

    enum class PublicationDecision : std::uint8_t {
        Writing,
        Cancelled,
        Publishing,
    };

    std::shared_ptr<klogg::LiveStreamFileSink> data_;
    klogg::LiveStreamFileSink::ExportCandidate candidate_;
    QString outputPath_;
    std::thread worker_;
    std::function<void()> beforeSnapshotWrite_;
    std::function<void()> beforePublication_;
    std::function<void()> afterPublish_;
    std::function<void( QEventLoop::ProcessEventsFlags, int )> ownerEventPumpForTesting_;
    std::atomic<PublicationDecision> publicationDecision_{ PublicationDecision::Writing };
    std::atomic<qint64> latestProgressBytes_{ 0 };
    std::atomic<bool> progressDispatchPending_{ false };
    std::atomic<bool> progressTerminal_{ false };
    qint64 deliveredProgressBytes_ = 0;
    QTimer* progressTimer_ = nullptr;
    struct OwnerCall;
    std::mutex ownerCallsMutex_;
    std::condition_variable ownerCallsCv_;
    std::deque<std::shared_ptr<OwnerCall>> ownerCalls_;
    mutable std::mutex stateMutex_;
    std::condition_variable finishedCondition_;
    std::optional<LiveLogExportResult> result_;
    std::thread::id workerThreadId_;
    std::thread::id dataAccessThreadId_;
};

class LiveLogExportService final {
public:
    explicit LiveLogExportService( std::shared_ptr<klogg::LiveStreamFileSink> data );
    ~LiveLogExportService();

    std::shared_ptr<LiveLogExportJob>
    start( const QString& outputPath, LiveLogSaveAnsiMode ansiMode,
           qint64 maximumTailBytes = 16LL * 1024 * 1024 );
    std::shared_ptr<LiveLogExportJob> activeJob() const;
    void cancelAndWait() const;

private:
    friend struct LiveLogExportServiceTestAccess;
    std::shared_ptr<klogg::LiveStreamFileSink> data_;
    mutable std::mutex mutex_;
    std::shared_ptr<LiveLogExportJob> activeJob_;
    std::function<void()> beforeSnapshotWriteForTesting_;
    std::function<void()> beforePublicationForTesting_;
    std::function<void()> afterPublishForTesting_;
};

} // namespace klogg::livelog

Q_DECLARE_METATYPE( klogg::livelog::LiveLogExportResult )
