/*
 * Copyright (C) 2010, 2014 Nicolas Bonnefon and other contributors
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

#ifndef FILEWATCHER_H
#define FILEWATCHER_H

#include <QObject>

#include <cstddef>
#include <memory>
#include <thread>

class EfswFileWatcher;
class SerialExecutor;
class QTimer;

namespace KDToolBox {
class KDGenericSignalThrottler;
}

struct EfswFileWatcherDeleter {
    void operator()( EfswFileWatcher* p ) const;
};

class FileWatcher : public QObject {
    Q_OBJECT
  public:
    FileWatcher( const FileWatcher& ) = delete;
    FileWatcher( FileWatcher&& ) = delete;

    FileWatcher& operator=( const FileWatcher& ) = delete;
    FileWatcher& operator=( FileWatcher&& ) = delete;

    static FileWatcher& getFileWatcher();
    // Drains queued watcher work and joins the background worker thread before
    // process exit so native watcher tasks never race static teardown.
    static void shutdownBackgroundWorkers();

#ifdef KLOGG_TESTS
    static FileWatcher* existingInstanceForTest()
    {
        return existingInstance();
    }
#endif

    // Add an owner's claim on a file. Repeated registration by the same owner
    // is idempotent; different sources retain independent claims. Owner addresses
    // are opaque identities, never dereferenced by the serial watcher worker.
    void addFile( const QString& fileName, const void* owner );

    // Release only this owner's claim; remove the native watch after the last
    // claim is gone. The owner must queue removal before its address is reused.
    void removeFile( const QString& fileName, const void* owner );

    void updateConfiguration();

#ifdef KLOGG_TESTS
    // Event-driven synchronization and resource snapshots for lifecycle tests.
    // Counts are safe to query after waitUntilIdleForTest() returns.
    void waitUntilIdleForTest()
    {
        waitUntilIdle();
    }
    bool isIdleForTest() const
    {
        return isIdle();
    }
    std::size_t watchedFileCountForTest()
    {
        return watchedFileCount();
    }
    std::size_t watchedDirectoryCountForTest()
    {
        return watchedDirectoryCount();
    }
    bool flushPendingNotificationsForTest()
    {
        const auto hadPendingNotifications = !changes_.empty();
        sendChangesNotifications();
        return hadPendingNotifications;
    }
    // Thread that executed the most recent efsw operation, valid once
    // waitUntilIdleForTest() has returned. addFile/updateConfiguration/
    // checkWatches only *dispatch* to the serial worker, so a test asserts this
    // differs from the calling thread -- the host-speed-independent form of the
    // "returns immediately without blocking the caller" contract. A wall-clock
    // bound cannot carry that check into CI: KLOGG_CHECK_PERF_BUDGET never
    // evaluates its expression unless KLOGG_PERF_GATES is set, and CI never
    // sets it.
    std::thread::id efswOperationThreadForTest() const
    {
        return efswOperationThread();
    }
#endif

  public Q_SLOTS:
    void fileChangedOnDisk( const QString& );

  Q_SIGNALS:
    // Sent when the file on disk has changed in any way.
    void fileChanged( const QString& );
    void notifyFileChangedOnDisk();

  private Q_SLOTS:
    void checkWatches();
    void sendChangesNotifications();

  private:
    // Create an empty object
    FileWatcher();
    ~FileWatcher() override; // for complete EfswFileWatcher

    static FileWatcher* existingInstance();
    void waitUntilIdle();
    bool isIdle() const;
    std::size_t watchedFileCount();
    std::size_t watchedDirectoryCount();
    // Unconditional so the definition stays visible to the library
    // translation units; KLOGG_TESTS only gates the header wrapper above.
    std::thread::id efswOperationThread() const;

    QTimer* checkTimer_;
    KDToolBox::KDGenericSignalThrottler* throttler_;
    std::vector<QString> changes_;

    // Dedicated serial executor for efsw operations. A std::thread-backed
    // queue provides sanitizer-visible synchronization while preserving the
    // single-worker ordering required by the native watcher.
    std::unique_ptr<SerialExecutor> worker_;
    std::unique_ptr<EfswFileWatcher, EfswFileWatcherDeleter> efswWatcher_;
};

#endif
