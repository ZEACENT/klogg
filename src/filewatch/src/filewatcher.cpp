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

#include "filewatcher.h"

#include "configuration.h"
#include "log.h"
#include "platform/platform_files.h"
#include "synchronization.h"

#include <KDSignalThrottler.h>
#include <efsw/efsw.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QTimer>

class SerialExecutor {
  public:
    SerialExecutor()
        : thread_( [ this ] { run(); } )
    {
    }

    ~SerialExecutor()
    {
        shutdown();
    }

    void post( std::function<void()> task )
    {
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            if ( stopping_ ) {
                return;
            }
            tasks_.push_back( std::move( task ) );
        }
        taskAvailable_.notify_one();
    }

    void waitUntilIdle()
    {
        std::unique_lock<std::mutex> lock( mutex_ );
        idle_.wait( lock, [ this ] { return tasks_.empty() && !runningTask_; } );
    }

    bool isIdle() const
    {
        std::lock_guard<std::mutex> lock( mutex_ );
        return tasks_.empty() && !runningTask_;
    }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lock( mutex_ );
            if ( stopping_ ) {
                return;
            }
            stopping_ = true;
        }
        taskAvailable_.notify_one();
        if ( thread_.joinable() ) {
            thread_.join();
        }
    }

  private:
    void run()
    {
        while ( true ) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock( mutex_ );
                taskAvailable_.wait( lock, [ this ] { return stopping_ || !tasks_.empty(); } );
                if ( stopping_ && tasks_.empty() ) {
                    return;
                }
                task = std::move( tasks_.front() );
                tasks_.pop_front();
                runningTask_ = true;
            }

            try {
                task();
            } catch ( const std::exception& error ) {
                LOG_ERROR << "Serial file watcher task failed: " << error.what();
            } catch ( ... ) {
                LOG_ERROR << "Serial file watcher task failed";
            }

            {
                std::lock_guard<std::mutex> lock( mutex_ );
                runningTask_ = false;
                if ( tasks_.empty() ) {
                    idle_.notify_all();
                }
            }
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable taskAvailable_;
    std::condition_variable idle_;
    std::deque<std::function<void()>> tasks_;
    bool runningTask_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

namespace {

FileWatcher* fileWatcherInstance = nullptr;

struct WatchedFile {
    std::string name;
    int64_t mTime;
    int64_t size;
    std::optional<klogg::platform::FileIdentity> fileIdentity;
    std::set<const void*> owners;

    bool operator==( const std::string& filename ) const
    {
        return name == filename;
    }

};

struct WatchedDirecotry {
    efsw::WatchID watchId;

    // filenames are in utf8
    std::string name;
    std::vector<WatchedFile> files;
};

bool isOnlyForPolling( const WatchedDirecotry& wd )
{
    return wd.watchId < 0;
}

} // namespace

class EfswFileWatcher final : public efsw::FileWatchListener {
  public:
    explicit EfswFileWatcher( FileWatcher* parent, SerialExecutor* worker )
        : parent_{ parent }
        , worker_{ worker }
    {
    }

    void enableWatch( bool enable )
    {
        ScopedRecursiveLock lock( mutex_ );
        recordOperationThread();

        if ( nativeWatchEnabled_ == enable ) {
            return;
        }

        nativeWatchEnabled_ = enable;

        if ( enable ) {
            for ( auto& dir : watchedPaths_ ) {
                LOG_INFO << "Will reenable watch for " << dir.name;
                dir.watchId = watcher_.addWatch( dir.name, this, false );
            }
        }
        else {
            for ( auto& dir : watchedPaths_ ) {
                LOG_INFO << "Will disable watch for " << dir.name;
                if ( !isOnlyForPolling( dir ) ) {
                    watcher_.removeWatch( dir.watchId );
                    dir.watchId = -111;
                }
            }
        }
    }

    void addFile( const QString& fullFileName, const void* owner )
    {
        ScopedRecursiveLock lock( mutex_ );
        recordOperationThread();

        LOG_DEBUG << fullFileName.toStdString();

        const QFileInfo fileInfo = QFileInfo( fullFileName );
        const auto cleanPath
            = QDir::cleanPath( fileInfo.absolutePath() + QDir::separator() + fileInfo.fileName() );

        auto watchedFile = WatchedFile{ fileInfo.fileName().toStdString(),
                                        fileInfo.lastModified().toMSecsSinceEpoch(),
                                        fileInfo.size(),
                                        klogg::platform::fileIdentity( cleanPath ),
                                        { owner } };

        const auto directory = fileInfo.absolutePath().toStdString();

        const auto wasEmpty = watchedPaths_.empty();

        auto watchedDirectory
            = std::find_if( watchedPaths_.begin(), watchedPaths_.end(),
                            [ &directory ]( const auto& wd ) { return wd.name == directory; } );

        const auto tryWatchDirectory = [ this ]( const std::string& path ) {
            auto watchId = nativeWatchEnabled_ ? watcher_.addWatch( path, this, false ) : -111;

            if ( watchId < 0 ) {
                LOG_WARNING << "failed to add watch " << path << " error " << watchId;
            }

            return watchId;
        };

        if ( watchedDirectory == watchedPaths_.end() ) {
            watchedPaths_.push_back(
                { tryWatchDirectory( directory ), directory, { std::move( watchedFile ) } } );
        }
        else {

            if ( isOnlyForPolling( *watchedDirectory ) ) {
                watchedDirectory->watchId = tryWatchDirectory( directory );
            }

            const auto existing = std::find( watchedDirectory->files.begin(), watchedDirectory->files.end(),
                                             watchedFile.name );
            if ( existing != watchedDirectory->files.end() ) {
                existing->owners.insert( owner );
                LOG_DEBUG << "already watching " << watchedFile.name << " in " << directory;
                return;
            }

            watchedDirectory->files.emplace_back( std::move( watchedFile ) );
        }

        if ( wasEmpty ) {
            watcher_.watch();
        }
    }

    void removeFile( const QString& fullFileName, const void* owner )
    {
        ScopedRecursiveLock lock( mutex_ );
        recordOperationThread();

        LOG_DEBUG << fullFileName.toStdString();

        const QFileInfo fileInfo = QFileInfo( fullFileName );

        const auto directory = fileInfo.absolutePath().toStdString();

        auto watchedDirectory
            = std::find_if( watchedPaths_.begin(), watchedPaths_.end(),
                            [ &directory ]( const auto& wd ) { return wd.name == directory; } );

        if ( watchedDirectory != watchedPaths_.end() ) {
            const auto filename = fileInfo.fileName().toStdString();

            auto& files = watchedDirectory->files;

            auto watchedFile = std::find( files.begin(), files.end(), filename );

            if ( watchedFile != files.end() ) {
                watchedFile->owners.erase( owner );
                if ( watchedFile->owners.empty() ) files.erase( watchedFile );
            }

            if ( files.empty() ) {

                if ( !isOnlyForPolling( *watchedDirectory ) ) {
                    watcher_.removeWatch( watchedDirectory->watchId );
                }

                watchedPaths_.erase( watchedDirectory );
            }
        }
        else {
            LOG_WARNING << "The file is not watched";
        }

        for ( const auto& d : watcher_.directories() ) {
            LOG_INFO << "Directories still watched: " << d;
        }
    }

    void checkWatches()
    {
        {
            ScopedRecursiveLock lock( mutex_ );
            recordOperationThread();
        }

        const auto collectChangedFiles = [ this ]() {
            ScopedRecursiveLock lock( mutex_ );

            std::vector<QString> changedFiles;

            for ( auto& dir : watchedPaths_ ) {
                for ( auto& file : dir.files ) {
                    const auto path
                        = QDir::cleanPath( QString::fromStdString( dir.name ) + QDir::separator()
                                           + QString::fromStdString( file.name ) );

                    const auto fileInfo = QFileInfo{ path };

                    const auto modified = fileInfo.lastModified().toMSecsSinceEpoch();
                    const auto size = fileInfo.size();
                    const auto identity = klogg::platform::fileIdentity( path );
                    if ( file.mTime != modified || file.size != size
                         || file.fileIdentity != identity ) {
                        changedFiles.push_back( path );
                        LOG_INFO << "will notify for " << path;
                    }
                    // Polling updates disk observations, never registration ownership.
                    file.mTime = modified;
                    file.size = size;
                    file.fileIdentity = identity;
                }
            }

            return changedFiles;
        };

        for ( const auto& changedFile : collectChangedFiles() ) {
            QMetaObject::invokeMethod( parent_, "fileChangedOnDisk", Qt::QueuedConnection,
                                       Q_ARG( QString, changedFile ) );
        }
    }

    std::size_t watchedFileCount()
    {
        ScopedRecursiveLock lock( mutex_ );

        std::size_t count = 0;
        for ( const auto& directory : watchedPaths_ ) {
            count += directory.files.size();
        }
        return count;
    }

    std::size_t watchedDirectoryCount()
    {
        ScopedRecursiveLock lock( mutex_ );
        return watcher_.directories().size();
    }

    std::thread::id lastOperationThread()
    {
        ScopedRecursiveLock lock( mutex_ );
        return lastOperationThread_;
    }

    void handleFileAction( efsw::WatchID watchid, const std::string& dir,
                           const std::string& filename, efsw::Action action,
                           std::string oldFilename ) override
    {
        Q_UNUSED( watchid );
        Q_UNUSED( action );

        LOG_DEBUG << "Notification from esfw for " << dir;

        // Dispatch to the dedicated worker thread instead of parent_->thread()
        // to keep all efsw operations serialized on a single thread.
        // This avoids deadlock between the internal efsw lock and our mutex_,
        // and prevents the main thread from blocking on mutex_ when the
        // worker holds it during a blocking addWatch() call (e.g. macOS TCC).
        try {
            // SerialExecutor::run catches task exceptions at the dispatch boundary.
            // NOLINTNEXTLINE(bugprone-exception-escape)
            worker_->post( [ this, dir, filename, oldFilename ] {
                notifyOnFileAction( dir, filename, oldFilename );
            } );
        } catch ( const std::exception& error ) {
            LOG_ERROR << "Failed to queue file notification: " << error.what();
        } catch ( ... ) {
            LOG_ERROR << "Failed to queue file notification";
        }
    }

    void notifyOnFileAction( const std::string& dir, const std::string& filename,
                             const std::string& oldFilename )
    {
        auto qtDir = QString::fromStdString( dir );
        if ( qtDir.endsWith( QDir::separator() ) ) {
            qtDir.chop( 1 );
        }

        const auto& directory = qtDir.toStdString();

        LOG_DEBUG << "fileChangedOnDisk " << directory << " " << filename << ", old name "
                  << oldFilename;

        const auto& fullChangedFilename = findChangedFilename( directory, filename, oldFilename );

        if ( !fullChangedFilename.isEmpty() ) {
            QMetaObject::invokeMethod( parent_, "fileChangedOnDisk", Qt::QueuedConnection,
                                       Q_ARG( QString, fullChangedFilename ) );
        }
    }

    QString findChangedFilename( const std::string& directory, const std::string& filename,
                                 const std::string& oldFilename )
    {
        ScopedRecursiveLock lock( mutex_ );

        auto watchedDirectory
            = std::find_if( watchedPaths_.begin(), watchedPaths_.end(),
                            [ &directory ]( const auto& wd ) { return wd.name == directory; } );

        if ( watchedDirectory != watchedPaths_.end() ) {
            std::string changedFilename;

            const auto isFileWatched
                = std::any_of( watchedDirectory->files.begin(), watchedDirectory->files.end(),
                               [ &filename, &oldFilename, &changedFilename ]( const auto& f ) {
                                   if ( f.name == filename || f.name == oldFilename ) {
                                       changedFilename = f.name;
                                       return true;
                                   }

                                   return false;
                               } );

            if ( isFileWatched ) {
                LOG_DEBUG << "fileChangedOnDisk - will notify for " << filename << ", old name "
                          << oldFilename;

                return QDir::cleanPath( QString::fromStdString( directory ) + QDir::separator()
                                        + QString::fromStdString( changedFilename ) );
            }
            else {
                LOG_DEBUG << "fileChangedOnDisk - call but no file monitored";
            }
        }
        else {
            LOG_DEBUG << "fileChangedOnDisk - call but no dir monitored";
        }

        return QString{};
    }

  private:
    // Records which thread ran the last efsw operation so tests can assert the
    // dispatch-only entry points never execute efsw work on the caller's
    // thread. Guarded by mutex_ like every other mutable member.
    void recordOperationThread()
    {
        lastOperationThread_ = std::this_thread::get_id();
    }

    efsw::FileWatcher watcher_;
    std::vector<WatchedDirecotry> watchedPaths_;
    FileWatcher* parent_;
    SerialExecutor* worker_;

    bool nativeWatchEnabled_ = true;

    RecursiveMutex mutex_;
    std::thread::id lastOperationThread_;
};

void EfswFileWatcherDeleter::operator()( EfswFileWatcher* watcher ) const
{
    // This custom deleter is the ownership boundary for the header's
    // unique_ptr to the intentionally incomplete EfswFileWatcher type.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    delete watcher;
}

FileWatcher::FileWatcher()
    : checkTimer_{ new QTimer( this ) }
    , throttler_{ new KDToolBox::KDSignalThrottler( this ) }
    , worker_{ std::make_unique<SerialExecutor>() }
    , efswWatcher_{ new EfswFileWatcher( this, worker_.get() ) }
{
    Q_ASSERT( fileWatcherInstance == nullptr );
    fileWatcherInstance = this;

    connect( checkTimer_, &QTimer::timeout, this, &FileWatcher::checkWatches );

    throttler_->setTimeout( 250 );
    connect( this, &FileWatcher::notifyFileChangedOnDisk, throttler_,
             &KDToolBox::KDGenericSignalThrottler::throttle );
    connect( throttler_, &KDToolBox::KDGenericSignalThrottler::triggered, this,
             &FileWatcher::sendChangesNotifications );
}

FileWatcher::~FileWatcher()
{
    fileWatcherInstance = nullptr;

    // Close task admission and drain every queued operation while its
    // EfswFileWatcher receiver is still alive. Native callbacks racing with
    // shutdown are then rejected by SerialExecutor::post().
    worker_->shutdown();
    efswWatcher_.reset();
}

FileWatcher& FileWatcher::getFileWatcher()
{
    static auto* const instance = new FileWatcher;
    return *instance;
}

void FileWatcher::shutdownBackgroundWorkers()
{
    if ( auto* instance = fileWatcherInstance; instance != nullptr ) {
        if ( instance->checkTimer_ != nullptr ) {
            instance->checkTimer_->stop();
        }
        if ( instance->throttler_ != nullptr ) {
            instance->throttler_->blockSignals( true );
        }
        if ( instance->worker_ != nullptr ) {
            instance->worker_->shutdown();
        }
        instance->efswWatcher_.reset();
    }
}

FileWatcher* FileWatcher::existingInstance()
{
    return fileWatcherInstance;
}

void FileWatcher::addFile( const QString& fileName, const void* owner )
{
    Q_ASSERT( owner != nullptr );
    if ( !owner || !efswWatcher_ ) return;
    updateConfiguration();
    // Dispatch the efsw watch setup to a worker thread to keep the main
    // thread responsive. On macOS, open() on TCC-protected directories
    // (e.g. ~/Downloads, ~/Desktop, ~/Documents) blocks until the user
    // responds to the system permission dialog.
    // Uses a dedicated worker thread to avoid contention on the global QThreadPool.
    auto* watcher = efswWatcher_.get();
    worker_->post( [ watcher, fileName, owner ] { watcher->addFile( fileName, owner ); } );
}

void FileWatcher::removeFile( const QString& fileName, const void* owner )
{
    Q_ASSERT( owner != nullptr );
    if ( !owner || !efswWatcher_ ) return;
    updateConfiguration();
    // Dispatch to the same dedicated worker pool so that removeFile is
    // serialized with any in-progress addFile on the same worker thread.
    auto* watcher = efswWatcher_.get();
    worker_->post( [ watcher, fileName, owner ] { watcher->removeFile( fileName, owner ); } );
}

void FileWatcher::waitUntilIdle()
{
    if ( worker_ != nullptr ) {
        worker_->waitUntilIdle();
    }
}

bool FileWatcher::isIdle() const
{
    return worker_ == nullptr || worker_->isIdle();
}

std::size_t FileWatcher::watchedFileCount()
{
    return efswWatcher_ != nullptr ? efswWatcher_->watchedFileCount() : 0U;
}

std::size_t FileWatcher::watchedDirectoryCount()
{
    return efswWatcher_ != nullptr ? efswWatcher_->watchedDirectoryCount() : 0U;
}

std::thread::id FileWatcher::efswOperationThread() const
{
    return efswWatcher_ != nullptr ? efswWatcher_->lastOperationThread() : std::thread::id{};
}

void FileWatcher::fileChangedOnDisk( const QString& fileName )
{
    if ( std::find( changes_.begin(), changes_.end(), fileName ) == changes_.end() ) {
        changes_.push_back( fileName );
    }

    Q_EMIT notifyFileChangedOnDisk();
}

void FileWatcher::sendChangesNotifications()
{
    for ( const auto& fileName : changes_ ) {
        Q_EMIT fileChanged( fileName );
    }

    changes_.clear();
}

void FileWatcher::updateConfiguration()
{
    if ( !efswWatcher_ ) {
        return;
    }
    const auto& config = Configuration::get();

    if ( config.pollingEnabled() ) {
        const auto intervalMs = config.pollIntervalMs();
        if ( !checkTimer_->isActive() || checkTimer_->interval() != intervalMs ) {
            LOG_INFO << "Polling files enabled";
            checkTimer_->start( intervalMs );
        }
    }
    else if ( checkTimer_->isActive() ) {
        LOG_INFO << "Polling files disabled";
        checkTimer_->stop();
    }

    // Dispatch enableWatch to the dedicated worker thread so that all
    // efsw operations (addFile, removeFile, enableWatch, checkWatches,
    // notifyOnFileAction) are serialized on a single thread.  This
    // prevents the main thread from blocking on mutex_ when the worker
    // holds it during a blocking addWatch() call (e.g. macOS TCC prompt).
    auto* watcher = efswWatcher_.get();
    const auto nativeEnabled = config.nativeFileWatchEnabled();
    worker_->post( [ watcher, nativeEnabled ] { watcher->enableWatch( nativeEnabled ); } );
}

void FileWatcher::checkWatches()
{
    if ( !efswWatcher_ ) {
        return;
    }
    // Dispatch to the dedicated worker thread so that efsw check
    // operations are serialized with addFile/removeFile/enableWatch
    // and never block the main thread on mutex_.
    auto* watcher = efswWatcher_.get();
    worker_->post( [ watcher ] { watcher->checkWatches(); } );
}
