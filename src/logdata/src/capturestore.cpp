#include "capturestore.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>

#if defined( Q_OS_WIN )
#include <windows.h>
#else
#include <sys/types.h>
#endif

#include "log.h"
#include "readablesize.h"
#include "securecapturedirectory.h"
#include "stagedoutputfile.h"

namespace {
uint64_t nextCaptureIncarnation()
{
    static std::atomic<uint64_t> next{ 1 };
    auto value = next.load( std::memory_order_relaxed );
    for ( ;; ) {
        if ( value == std::numeric_limits<uint64_t>::max() ) {
            throw klogg::SnapshotError( "Capture identity space exhausted" );
        }
        if ( next.compare_exchange_weak( value, value + 1, std::memory_order_relaxed ) ) {
            return value;
        }
    }
}

QString makeSegmentFileName( qint64 segmentId )
{
    return QString( "segment_%1.log" ).arg( segmentId, 6, 10,
                                             QLatin1Char( '0' ) );
}

std::optional<qint64> segmentIdFromFileName( const QString& fileName )
{
    bool isValid = false;
    const auto numericId
        = QFileInfo( fileName ).baseName().mid( QString( "segment_" ).size() );
    const auto segmentId = numericId.toLongLong( &isValid );
    if ( !isValid || segmentId < 0
         || segmentId == std::numeric_limits<qint64>::max()
         || fileName != makeSegmentFileName( segmentId ) ) {
        return std::nullopt;
    }
    return segmentId;
}

QString decodeUtf8Line( const QByteArray& utf8Line, QTextCodec* codec,
                        const QRegularExpression& prefilterPattern )
{
    auto line = codec ? codec->toUnicode( utf8Line ) : QString::fromUtf8( utf8Line );
    if ( !prefilterPattern.pattern().isEmpty() ) {
        line.remove( prefilterPattern );
    }
    return line;
}

void reserveSegmentMemory( QByteArray& data, qint64 targetBytes, qint64 budgetBytes )
{
    const auto reserveTarget = std::min( targetBytes, budgetBytes );
    if ( reserveTarget <= 0 ) {
        return;
    }

    const auto cappedTarget = std::min<qint64>( reserveTarget, std::numeric_limits<int>::max() );
    data.reserve( type_safe::narrow_cast<int>( cappedTarget ) );
}

// Appended lines always live at the tail of the store. Their first line number
// must be derived from the CURRENT total (after commit + trim) so it stays
// correct when trimming shifts every absolute line number down. Using the
// pre-commit total leaves firstLine stale (too large by the trimmed count).
LineNumber tailFirstLine( qint64 totalLines, LinesCount lineCount )
{
    const auto count = static_cast<qint64>( lineCount.get() );
    auto firstLine = LineNumber{ static_cast<LineNumber::UnderlyingType>(
        totalLines >= count ? totalLines - count : 0 ) };
    return firstLine;
}

// Clamp untrusted limit inputs (session-restore JSON, hand-edited .ini) so the
// rolling window math (rollingMaxFileSize * rollingBackupCount) and the backup
// cleanup loop stay within their integer ranges.
CaptureStore::Limits sanitizeLimits( CaptureStore::Limits limits )
{
    constexpr int kMaxRollingBackupCount = 100000;
    limits.memoryBudgetBytes = qMax<qint64>( 1, limits.memoryBudgetBytes );
    limits.segmentTargetBytes
        = std::clamp<qint64>( limits.segmentTargetBytes, 1, std::numeric_limits<int>::max() );
    limits.ingressBudgetBytes
        = std::clamp<qint64>( limits.ingressBudgetBytes, 1, std::numeric_limits<int>::max() / 4 );
    limits.rollingBackupCount
        = std::clamp( limits.rollingBackupCount, 0, kMaxRollingBackupCount );
    return limits;
}

QString canonicalCaptureRoot( const QString& rootPath )
{
    const QDir rootDirectory( rootPath );
    const auto canonicalRoot = rootDirectory.canonicalPath();
    return QDir::cleanPath( canonicalRoot.isEmpty() ? rootDirectory.absolutePath() : canonicalRoot );
}

bool isSafeCaptureId( const QString& captureId )
{
    if ( captureId.isEmpty() || captureId == QStringLiteral( "." )
         || captureId == QStringLiteral( ".." )
         || QDir::isAbsolutePath( captureId )
         || captureId.endsWith( QLatin1Char( '.' ) )
         || captureId.endsWith( QLatin1Char( ' ' ) ) ) {
        return false;
    }

    for ( const auto character : captureId ) {
        if ( character.unicode() < 0x20
             || QStringLiteral( "/\\:*?\"<>|" ).contains( character ) ) {
            return false;
        }
    }

    const auto deviceName = captureId.section( QLatin1Char( '.' ), 0, 0 ).toUpper();
    static const QSet<QString> reservedDeviceNames{
        QStringLiteral( "CON" ), QStringLiteral( "PRN" ), QStringLiteral( "AUX" ),
        QStringLiteral( "NUL" ), QStringLiteral( "COM1" ), QStringLiteral( "COM2" ),
        QStringLiteral( "COM3" ), QStringLiteral( "COM4" ), QStringLiteral( "COM5" ),
        QStringLiteral( "COM6" ), QStringLiteral( "COM7" ), QStringLiteral( "COM8" ),
        QStringLiteral( "COM9" ), QStringLiteral( "LPT1" ), QStringLiteral( "LPT2" ),
        QStringLiteral( "LPT3" ), QStringLiteral( "LPT4" ), QStringLiteral( "LPT5" ),
        QStringLiteral( "LPT6" ), QStringLiteral( "LPT7" ), QStringLiteral( "LPT8" ),
        QStringLiteral( "LPT9" ),
    };
    return !reservedDeviceNames.contains( deviceName );
}

QString capturePathForId( const QString& rootPath, const QString& captureId )
{
    if ( !isSafeCaptureId( captureId ) ) {
        throw std::invalid_argument( "Capture ID must be a single relative path component" );
    }

    const auto canonicalRoot = canonicalCaptureRoot( rootPath );
    const auto capturePath = QDir::cleanPath( QDir( canonicalRoot ).absoluteFilePath( captureId ) );
    if ( QFileInfo( capturePath ).dir().absolutePath() != canonicalRoot
         || QFileInfo( capturePath ).isSymLink() ) {
        throw std::invalid_argument( "Capture ID escapes the configured capture root" );
    }
    return capturePath;
}

QString lexicalCapturePath( const QString& path )
{
    return QDir::cleanPath( QFileInfo( path ).absoluteFilePath() );
}

QString captureCoordinationStem( const QString& directoryIdentity )
{
    const auto coordinationRoot = captureCoordinationRoot();
    if ( coordinationRoot.isEmpty() ) {
        return {};
    }
    const auto digest = QCryptographicHash::hash( directoryIdentity.toUtf8(),
                                                   QCryptographicHash::Sha256 )
                            .toHex();
    return QDir( coordinationRoot ).filePath(
        QStringLiteral( "capture_%1" ).arg( QString::fromLatin1( digest ) ) );
}

QString directChildName( const QString& filePath )
{
    auto fileName = QFileInfo( filePath ).fileName();
    if ( fileName.isEmpty() || fileName == QStringLiteral( "." )
         || fileName == QStringLiteral( ".." )
         || fileName.contains( QLatin1Char( '/' ) )
         || fileName.contains( QLatin1Char( '\\' ) ) ) {
        return {};
    }
    return fileName;
}

bool isProcessRunning( qint64 processId )
{
    if ( processId <= 0 ) {
        return false;
    }
#if defined( Q_OS_WIN )
    const auto process = OpenProcess(
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
        static_cast<DWORD>( processId ) );
    if ( process == nullptr ) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const auto result = WaitForSingleObject( process, 0 );
    CloseHandle( process );
    return result == WAIT_TIMEOUT;
#else
    const auto result = ::kill( static_cast<pid_t>( processId ), 0 );
    const auto error = errno;
    return result == 0 || error == EPERM;
#endif
}

std::atomic<int> capturePathGateTimeoutMs{ 5000 };
std::atomic<int> capturePathNamespaceTransitionsForTesting{ 0 };

// Observation hook for the configured gate wait path. A functional contract
// such as "deleteCaptureFiles() honours the configured gate timeout instead of
// a hardcoded default" cannot be asserted with a wall-clock bound in CI:
// KLOGG_PERF_GATES is unset there, so a KLOGG_CHECK_PERF_BUDGET expression is
// never evaluated. Recording the timeout that actually reached the gate keeps
// that check deterministic and active on every CI leg.
//
// Explicit overrides are deliberately not recorded: the background retry
// thread probes the gate with lock( 0 ), which would pollute the record with
// values unrelated to the configured timeout. The cap keeps the buffer bounded
// in production processes, where nothing ever clears it; tests clear it before
// the operation they assert on, so they always observe a fresh record.
// Function-local statics keep construction order independent of other
// translation units.
constexpr std::size_t CapturePathGateWaitsCapacity = 256;

std::mutex& capturePathGateWaitsMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::vector<int>& capturePathGateWaits()
{
    static std::vector<int> waits;
    return waits;
}
constexpr int CaptureRetryAttemptLimit = 8;
constexpr auto CaptureRetryInitialDelay = std::chrono::milliseconds( 25 );
constexpr auto CaptureRetryMaximumDelay = std::chrono::milliseconds( 400 );

// acquire() reports an empty state only for the exact Windows delete-pending
// namespace transition, while activate() reports nullopt when a competing
// cleanup retired the acquired generation. Permanently unusable paths still
// throw. Retrying forever on a wedged teardown would hang the streaming worker
// thread, so the retry is bounded and escalates to an exception instead.
constexpr int CaptureActivationMaxAttempts = 100;
constexpr auto CaptureActivationRetryDelay = std::chrono::milliseconds( 10 );

class CapturePathGate {
  public:
    explicit CapturePathGate( QString gatePath )
        : lock_( gatePath )
    {
        lock_.setStaleLockTime( 0 );
    }

    bool lock( int timeoutOverrideMs = -1 )
    {
        const auto timeout
            = timeoutOverrideMs >= 0
                  ? timeoutOverrideMs
                  : capturePathGateTimeoutMs.load( std::memory_order_acquire );
        if ( timeoutOverrideMs < 0 ) {
            const std::lock_guard<std::mutex> observation(
                capturePathGateWaitsMutex() );
            auto& waits = capturePathGateWaits();
            if ( waits.size() < CapturePathGateWaitsCapacity ) {
                waits.push_back( timeout );
            }
        }
        if ( lock_.tryLock( timeout ) ) {
            return true;
        }
        if ( lock_.error() != QLockFile::LockFailedError ) {
            return false;
        }

        qint64 processId = 0;
        QString hostname;
        QString applicationName;
        if ( lock_.getLockInfo( &processId, &hostname,
                                &applicationName )
             && processId != QCoreApplication::applicationPid()
             && !isProcessRunning( processId )
             && lock_.removeStaleLockFile() ) {
            return lock_.tryLock( timeout );
        }
        return false;
    }

  private:
    QLockFile lock_;
};

struct CaptureBackgroundThreadTracker {
    std::mutex mutex;
    std::condition_variable stopped;
    bool stopping = false;
    size_t activeThreads = 0;
};

CaptureBackgroundThreadTracker& captureBackgroundThreadTracker()
{
    static CaptureBackgroundThreadTracker tracker;
    return tracker;
}

void stopCaptureBackgroundThreads()
{
    auto& tracker = captureBackgroundThreadTracker();
    std::unique_lock<std::mutex> lock( tracker.mutex );
    tracker.stopping = true;
    tracker.stopped.wait( lock, [ &tracker ] {
        return tracker.activeThreads == 0;
    } );
}

bool registerCaptureBackgroundThread()
{
    if ( QCoreApplication::instance() == nullptr ) {
        return false;
    }

    static std::once_flag cleanupRegistered;
    std::call_once( cleanupRegistered, [] {
        qAddPostRoutine( stopCaptureBackgroundThreads );
    } );

    auto& tracker = captureBackgroundThreadTracker();
    const std::lock_guard<std::mutex> lock( tracker.mutex );
    if ( tracker.stopping ) {
        return false;
    }
    ++tracker.activeThreads;
    return true;
}

void unregisterCaptureBackgroundThread()
{
    auto& tracker = captureBackgroundThreadTracker();
    const std::lock_guard<std::mutex> lock( tracker.mutex );
    --tracker.activeThreads;
    if ( tracker.activeThreads == 0 ) {
        tracker.stopped.notify_all();
    }
}

bool captureBackgroundThreadsStopping()
{
    auto& tracker = captureBackgroundThreadTracker();
    const std::lock_guard<std::mutex> lock( tracker.mutex );
    return tracker.stopping;
}

class CaptureBackgroundThreadRegistration {
  public:
    CaptureBackgroundThreadRegistration() = default;

    ~CaptureBackgroundThreadRegistration()
    {
        unregisterCaptureBackgroundThread();
    }

    CaptureBackgroundThreadRegistration(
        const CaptureBackgroundThreadRegistration& ) = delete;
    CaptureBackgroundThreadRegistration& operator=(
        const CaptureBackgroundThreadRegistration& ) = delete;
};

} // namespace

QString captureCoordinationRoot()
{
    // Per-user, not the world-shared temp dir: the coordination markers gate
    // capture-path ownership across processes, so another local user must not
    // be able to pre-create or redirect them. GenericCacheLocation never
    // depends on QCoreApplication::applicationName(), which klogg does not set.
    // Tests redirect the root through KLOGG_CAPTURE_COORDINATION_ROOT so that
    // parallel ctest processes never share ownership markers; the override is
    // honored verbatim (already a per-test directory) without the app suffix.
    const auto overrideRoot = qEnvironmentVariable( "KLOGG_CAPTURE_COORDINATION_ROOT" );
    const auto cacheRoot
        = overrideRoot.isEmpty()
              ? QStandardPaths::writableLocation( QStandardPaths::GenericCacheLocation )
              : overrideRoot;
    if ( cacheRoot.isEmpty() ) {
        return {};
    }
    const auto root
        = overrideRoot.isEmpty()
              ? QDir( QDir( cacheRoot ).filePath( QStringLiteral( "klogg" ) ) )
                    .filePath( QStringLiteral( "capture_coordination" ) )
              : QDir( cacheRoot ).absolutePath();
    if ( !QDir{}.mkpath( root ) ) {
        return {};
    }
    const QFileInfo rootInfo( root );
    if ( rootInfo.isSymLink() || !rootInfo.isDir() ) {
        return {};
    }
#if !defined( Q_OS_WIN )
    if ( !QFile::setPermissions( root, QFileDevice::ReadOwner
                                          | QFileDevice::WriteOwner
                                          | QFileDevice::ExeOwner ) ) {
        return {};
    }
#endif
    return QDir::cleanPath( rootInfo.absoluteFilePath() );
}

bool CaptureStore::isValidCaptureId( const QString& captureId )
{
    return isSafeCaptureId( captureId );
}

struct CaptureSegmentIdState {
    std::atomic<qint64> nextSegmentId{ 0 };
};

struct CaptureProcessFileOwnership {
    QHash<QString, QString> ownedFiles;
};

struct CaptureStore::CapturePathState
    : public std::enable_shared_from_this<CapturePathState> {
    struct ActivationResult {
        QSet<QString> inheritedCaptureFiles;
        QByteArray activationToken;
    };

    struct CleanupSnapshot {
        qint64 activityEpoch = 0;
    };

    struct TrackedFile {
        QString name;
        QString identity;
    };

    static QString trackedFileKey( const QString& name,
                                   const QString& identity )
    {
        return QString::number( name.size() ) + QLatin1Char( ':' ) + name
               + identity;
    }

    enum class RetireResult : std::uint8_t {
        Retired,
        Deferred,
        Rejected,
    };

    struct Registry;

    CapturePathState( SecureCaptureDirectory directory, QString registryKey,
                      qint64 registrySlotEpoch,
                      std::shared_ptr<CaptureSegmentIdState> segmentIds,
                      std::shared_ptr<CaptureProcessFileOwnership> processFileOwnership )
        : path_( directory.path() )
        , registryKey_( std::move( registryKey ) )
        , registrySlotEpoch_( registrySlotEpoch )
        , coordinationStem_( captureCoordinationStem( registryKey_ ) )
        , directory_( std::move( directory ) )
        , segmentIds_( std::move( segmentIds ) )
        , processFileOwnership_( std::move( processFileOwnership ) )
    {
        if ( coordinationStem_.isEmpty() ) {
            throw std::runtime_error( "Failed to create capture coordination root" );
        }
    }
    ~CapturePathState();

    static std::shared_ptr<CapturePathState> acquire( const QString& path,
                                                      bool createIfMissing = true );
    static Registry& registry();

    QByteArray processGeneration() const;
    QByteArray advanceProcessGeneration();
    void removeProcessGeneration();

    std::optional<ActivationResult> activate()
    {
        std::function<void()> beforeActivationCallback;
        {
            const std::lock_guard<std::recursive_mutex> lock( mutex_ );
            beforeActivationCallback
                = std::move( beforeActivationCallbackForTesting_ );
            beforeActivationCallbackForTesting_ = {};
        }
        if ( beforeActivationCallback ) {
            beforeActivationCallback();
        }

        CapturePathGate gate( coordinationStem_ + QStringLiteral( ".gate" ) );
        if ( !gate.lock() ) {
            throw std::runtime_error( "Failed to acquire capture activation gate" );
        }
        {
            const std::lock_guard<std::recursive_mutex> lock( mutex_ );
            if ( terminallyRemoved_.load( std::memory_order_acquire ) ) {
                return std::nullopt;
            }
        }
        if ( !directory_.ensureExists() ) {
            return std::nullopt;
        }
        const auto hasSiblingProcess = hasActiveProcessMarker();
        const auto activationGeneration = advanceProcessGeneration();
        if ( activationGeneration.isEmpty() ) {
            throw std::runtime_error( "Failed to publish capture generation" );
        }

        ActivationResult result;
        result.activationToken
            = QUuid::createUuid().toByteArray( QUuid::WithoutBraces );
        {
            const std::lock_guard<std::recursive_mutex> lock( mutex_ );
            const auto mayAdoptExistingFiles
                = activeStoreTokens_.isEmpty() && !hasSiblingProcess;
            if ( activeStoreTokens_.isEmpty() ) {
                if ( QFileInfo::exists( activeMarkerPath() )
                     && !QFile::remove( activeMarkerPath() ) ) {
                    throw std::runtime_error(
                        "Failed to remove stale local capture marker" );
                }
                processMarker_ = std::make_unique<QLockFile>( activeMarkerPath() );
                processMarker_->setStaleLockTime( 0 );
                if ( !processMarker_->tryLock( 0 ) ) {
                    processMarker_.reset();
                    throw std::runtime_error( "Failed to publish active capture marker" );
                }
            }
            if ( mayAdoptExistingFiles ) {
                QHash<QString, QString> currentCaptureFiles;
                const auto captureFiles = directory_.entryList(
                    QDir::Files | QDir::Hidden, QDir::NoSort );
                for ( const auto& fileName : captureFiles ) {
                    const auto fileIdentity = directory_.fileIdentity( fileName );
                    if ( fileIdentity.isEmpty() ) {
                        continue;
                    }
                    currentCaptureFiles.insert( fileName, fileIdentity );
                    result.inheritedCaptureFiles.insert(
                        QDir( path_ ).filePath( fileName ) );
                }
                processFileOwnership_->ownedFiles
                    = std::move( currentCaptureFiles );
            }
            localProcessGeneration_ = activationGeneration;
            activeStoreTokens_.insert( result.activationToken );
            ++activityEpoch_;
            // A replacement is active from construction, even if it never
            // appends a complete line. Do not let a prior generation rmdir it
            // or retire files that the new store may load.
            cancelDirectoryDeletionLocked();
            pendingRetirementRequesters_.clear();
            pendingRetirementFiles_.clear();
        }
        retryRetiredFilesAndReleaseRegistryGateHeld();
        if ( hasRetryableMaintenance() ) {
            scheduleRetry();
        }
        return result;
    }

    void deactivate( const QByteArray& activationToken )
    {
        {
            const std::lock_guard<std::recursive_mutex> lock( mutex_ );
            if ( activeStoreTokens_.remove( activationToken ) ) {
                ++activityEpoch_;
            }
            if ( activeStoreTokens_.isEmpty() ) {
                processMarker_.reset();
                if ( retiredFiles_.isEmpty() && !QDir( path_ ).exists() ) {
                    segmentIds_->nextSegmentId.store( 0,
                                                      std::memory_order_release );
                }
            }
        }

        CapturePathGate gate( coordinationStem_ + QStringLiteral( ".gate" ) );
        if ( !gate.lock() ) {
            scheduleRetry( true );
            return;
        }
        retryRetiredFilesAndReleaseRegistryGateHeld();
        if ( hasRetryableMaintenance() ) {
            scheduleRetry();
        }
    }

    bool isTerminallyRemoved() const
    {
        return terminallyRemoved_.load( std::memory_order_acquire );
    }

    void ensureDirectory( bool startsReplacement )
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        if ( startsReplacement ) {
            cancelDirectoryDeletionLocked();
            pendingRetirementRequesters_.clear();
            pendingRetirementFiles_.clear();
        }
        if ( !directory_.ensureExists() ) {
            throw std::runtime_error( "Capture directory identity changed" );
        }
    }

    void requestDirectoryDeletion( const QByteArray& activationToken )
    {
        {
            const std::lock_guard<std::recursive_mutex> lock( mutex_ );
            if ( localProcessGeneration_.isEmpty()
                 || !activeStoreTokens_.contains( activationToken ) ) {
                return;
            }
            directoryDeletionRequested_ = true;
            directoryDeletionRequesterToken_ = activationToken;
            directoryDeletionGeneration_ = localProcessGeneration_;
        }

        CapturePathGate gate( gatePath() );
        if ( !gate.lock() ) {
            scheduleRetry( true );
            return;
        }
        retryRetiredFilesAndReleaseRegistryGateHeld();
        if ( hasRetryableMaintenance() ) {
            scheduleRetry();
        }
    }

    std::shared_ptr<SpilledSegmentFile> leaseFor(
        const QString& filePath, const QString& expectedIdentity = {} );
    std::shared_ptr<SpilledSegmentFile> leaseForCreatedFile( const QString& filePath );
    void registerCreatedFile( const QString& filePath );
    void transferCreatedFile( const QString& oldPath, const QString& newPath );
    RetireResult tryRetireOwnedFile(
        const QString& filePath, const QString& fileIdentity,
        const QByteArray& activationToken );
    void retireFile( const QString& filePath );
    bool isTombstoned( const QString& filePath ) const;
    QString physicalPath( const QString& filePath ) const;
    std::unique_ptr<QFile> openReadFile(
        const QString& filePath, const QString& fileIdentity ) const;
    void releaseRetiredFile( const QString& filePath,
                             const QString& fileIdentity );

    QString gatePath() const
    {
        return coordinationStem_ + QStringLiteral( ".gate" );
    }

    bool hasActiveProcessMarker() const
    {
        const QFileInfo coordinationInfo( coordinationStem_ );
        markerScansForTesting_.fetch_add( 1, std::memory_order_relaxed );
        const auto markerFiles = coordinationInfo.dir().entryList(
            QStringList{ coordinationInfo.fileName() + QStringLiteral( ".active.*" ) },
            QDir::Files | QDir::Hidden, QDir::Name );
        for ( const auto& markerFile : markerFiles ) {
            const auto markerPath = coordinationInfo.dir().filePath( markerFile );
            bool validProcessId = false;
            const auto processId
                = markerFile.section( QLatin1Char( '.' ), -1 )
                      .toLongLong( &validProcessId );
            if ( !validProcessId ) {
                QFile::remove( markerPath );
                continue;
            }
            if ( processId == QCoreApplication::applicationPid() ) {
                continue;
            }

            QLockFile markerLock( markerPath );
            markerLock.setStaleLockTime( 0 );
            if ( markerLock.tryLock( 0 ) ) {
                markerLock.unlock();
                continue;
            }

            const auto lockError = markerLock.error();
            qint64 lockProcessId = 0;
            QString hostname;
            QString applicationName;
            auto lockInfoAvailable
                = markerLock.getLockInfo( &lockProcessId, &hostname,
                                          &applicationName );
            if ( lockError == QLockFile::LockFailedError
                 && ( !lockInfoAvailable || lockProcessId != processId ) ) {
                // QLockFile creates the marker with O_EXCL and writes the
                // record in a separate step, so a live sibling can briefly
                // own a marker whose record is not readable yet. Re-read
                // through a bounded grace window so that creation window can
                // close; a marker that stays incoherent is an abandoned or
                // forged file and must still be removed — a live filename
                // pid alone is not proof of ownership, since pid reuse is
                // exactly how such leftovers appear.
                constexpr auto MarkerRecordGraceMs = 100;
                constexpr auto MarkerRecordPollMs = 10;
                for ( auto waited = 0;
                      waited < MarkerRecordGraceMs
                      && ( !lockInfoAvailable
                           || lockProcessId != processId );
                      waited += MarkerRecordPollMs ) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds{ MarkerRecordPollMs } );
                    lockProcessId = 0;
                    lockInfoAvailable = markerLock.getLockInfo(
                        &lockProcessId, &hostname, &applicationName );
                }
                if ( !lockInfoAvailable || lockProcessId != processId ) {
                    QFile::remove( markerPath );
                    continue;
                }
            }
            if ( lockError != QLockFile::LockFailedError
                 || !lockInfoAvailable
                 || lockProcessId != processId
                 || !isProcessRunning( lockProcessId ) ) {
                QFile::remove( markerPath );
                continue;
            }
            // A renamed executable or another compatible klogg build can use a
            // different application name while still owning this exact locked
            // marker. Once the lock metadata PID is coherent and live, fail
            // closed rather than deleting a capture that process still uses.
            return true;
        }
        return false;
    }

    void retryRetiredFilesAndReleaseRegistry();
    void retryRetiredFilesAndReleaseRegistryGateHeld();
    void scheduleRetry( bool force = false );
    bool hasRetryableMaintenance() const;
    bool hasPendingGateRetry() const;
    void failNextRetiredFileRemovalForTesting()
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        failNextRetiredFileRemovalForTesting_ = true;
    }

    void failNextCaptureDirectoryRemovalForTesting()
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        failNextCaptureDirectoryRemovalForTesting_ = true;
    }

    void failNextRecursiveDirectoryRemovalForTesting()
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        directory_.failNextRecursiveRemovalForTesting();
    }

    void setBeforeActivationCallbackForTesting(
        std::function<void()> callback )
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        beforeActivationCallbackForTesting_ = std::move( callback );
    }

    void setAfterRecursiveRemovalQuarantineCallbackForTesting(
        std::function<void()> callback )
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        directory_.setAfterRecursiveRemovalQuarantineCallbackForTesting(
            std::move( callback ) );
    }

    MaintenanceOperationsForTesting maintenanceOperationsForTesting() const
    {
        // Independent observations, not a transactional snapshot. Relaxed atomics
        // also count background maintenance without adding state/gate lock ordering.
        return { markerScansForTesting_.load( std::memory_order_relaxed ),
                 retryGateAttemptsForTesting_.load( std::memory_order_relaxed ) };
    }

    MaintenanceRetryForTesting maintenanceRetryForTesting() const
    {
        return { gateRetryRequestEpoch_.load( std::memory_order_acquire ),
                 gateRetryCompletedEpoch_.load( std::memory_order_acquire ),
                 retryScheduled_.load( std::memory_order_acquire ) };
    }

    void setBeforeRetryHandoffCallbackForTesting( std::function<void()> callback )
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        beforeRetryHandoffCallbackForTesting_ = std::move( callback );
    }

    bool hasLocalCoordinationOwnershipForTesting() const
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        return processMarker_ || QFileInfo::exists( processGenerationPath() );
    }

    QString activeMarkerPathForTesting() const
    {
        return activeMarkerPath();
    }

    std::vector<qint64> reserveSegmentIds( qint64 count )
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        if ( count <= 0 ) {
            return {};
        }

        const auto maximumId = std::numeric_limits<qint64>::max();
        auto nextId = segmentIds_->nextSegmentId.load( std::memory_order_acquire );
        while ( true ) {
            if ( nextId < 0 || count > maximumId - nextId ) {
                throw std::overflow_error( "Capture segment id space exhausted" );
            }
            if ( segmentIds_->nextSegmentId.compare_exchange_weak(
                    nextId, nextId + count, std::memory_order_acq_rel,
                    std::memory_order_acquire ) ) {
                std::vector<qint64> segmentIds;
                segmentIds.reserve( static_cast<size_t>( count ) );
                for ( qint64 segmentId = nextId; segmentId < nextId + count;
                      ++segmentId ) {
                    segmentIds.push_back( segmentId );
                }
                return segmentIds;
            }
        }
    }

    void observeSegmentId( qint64 segmentId )
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        if ( segmentId < 0
             || segmentId == std::numeric_limits<qint64>::max() ) {
            return;
        }

        const auto afterId = segmentId + 1;
        auto nextId = segmentIds_->nextSegmentId.load( std::memory_order_acquire );
        while ( nextId < afterId
               && !segmentIds_->nextSegmentId.compare_exchange_weak(
                   nextId, afterId, std::memory_order_acq_rel,
                   std::memory_order_acquire ) ) {
        }
    }

    std::optional<CleanupSnapshot> cleanupSnapshot()
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        pruneExpiredLeases();
        if ( !activeStoreTokens_.isEmpty() || hasProtectedFiles() ) {
            return std::nullopt;
        }
        return CleanupSnapshot{ activityEpoch_ };
    }

    bool mayCleanup( qint64 expectedActivityEpoch )
    {
        pruneExpiredLeases();
        return activeStoreTokens_.isEmpty() && activityEpoch_ == expectedActivityEpoch
               && !hasProtectedFiles();
    }

    mutable std::recursive_mutex mutex_;
    QString path_;
    QString registryKey_;
    qint64 registrySlotEpoch_ = 0;
    QString coordinationStem_;
    SecureCaptureDirectory directory_;

    void finalizeRemovedGenerationGateHeld()
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        finalizeRemovedGenerationGateHeldLocked();
    }

  private:
    static void retainTombstones( const QString& registryKey,
                                  qint64 registrySlotEpoch,
                                  const std::shared_ptr<CapturePathState>& state,
                                  qint64 tombstoneEpoch );
    static void releaseTombstones( const QString& registryKey,
                                   qint64 registrySlotEpoch,
                                   const std::shared_ptr<CapturePathState>& state,
                                   qint64 tombstoneEpoch );

    void pruneExpiredLeases()
    {
        auto lease = fileLeases_.begin();
        while ( lease != fileLeases_.end() ) {
            if ( lease.value().expired() ) {
                lease = fileLeases_.erase( lease );
            } else {
                ++lease;
            }
        }
    }

    bool needsCoordinatedMaintenanceLocked() const
    {
        // This is owner-level work, not the background scheduler's narrower
        // retry policy: a sole active requester may promote retirements or
        // finish directory deletion synchronously.
        return !retiredFiles_.isEmpty() || !pendingRetirementRequesters_.isEmpty()
               || directoryDeletionRequested_ || hasPendingGateRetry();
    }

    qint64 promotePendingRetirementsLocked()
    {
        const auto soleActiveToken
            = activeStoreTokens_.size() == 1
                  ? *activeStoreTokens_.cbegin()
                  : QByteArray{};
        qint64 retainEpoch = 0;
        auto pending = pendingRetirementRequesters_.begin();
        while ( pending != pendingRetirementRequesters_.end() ) {
            const auto mayRetire
                = activeStoreTokens_.isEmpty()
                  || ( !soleActiveToken.isEmpty()
                       && pending.value().contains( soleActiveToken ) );
            if ( !mayRetire ) {
                ++pending;
                continue;
            }
            const auto pendingFile
                = pendingRetirementFiles_.value( pending.key() );
            if ( !pendingFile.identity.isEmpty()
                 && !retiredFiles_.contains( pending.key() ) ) {
                retiredFiles_.insert( pending.key(), pendingFile );
                retainEpoch = ++tombstoneEpoch_;
            }
            pendingRetirementFiles_.remove( pending.key() );
            pending = pendingRetirementRequesters_.erase( pending );
        }
        return retainEpoch;
    }

    bool hasProtectedFiles() const
    {
        if ( !retiredFiles_.isEmpty() ) {
            return true;
        }
        for ( auto lease = fileLeases_.cbegin(); lease != fileLeases_.cend(); ++lease ) {
            if ( !lease.value().expired() ) {
                return true;
            }
        }
        return false;
    }

    QString activeMarkerPath() const
    {
        return coordinationStem_ + QStringLiteral( ".active.%1" )
                                   .arg( QCoreApplication::applicationPid() );
    }

    QString processGenerationPath() const
    {
        return coordinationStem_ + QStringLiteral( ".generation" );
    }

    bool removeRetiredFile( const TrackedFile& file )
    {
        if ( failNextRetiredFileRemovalForTesting_ ) {
            failNextRetiredFileRemovalForTesting_ = false;
            return false;
        }
        return directory_.removeFile( file.name, file.identity );
    }

    void cancelDirectoryDeletionLocked()
    {
        directoryDeletionRequested_ = false;
        directoryDeletionRequesterToken_.clear();
        directoryDeletionGeneration_.clear();
    }

    void finalizeRemovedGenerationGateHeldLocked()
    {
        processMarker_.reset();
        removeProcessGeneration();
        processFileOwnership_->ownedFiles.clear();
        pendingRetirementRequesters_.clear();
        pendingRetirementFiles_.clear();
        retiredFiles_.clear();
        segmentIds_->nextSegmentId.store( 0, std::memory_order_release );
        localProcessGeneration_.clear();
        cancelDirectoryDeletionLocked();
        terminallyRemoved_.store( true, std::memory_order_release );
    }

    void removeDirectoryIfRequestedAndEmptyGateHeld()
    {
        if ( !directoryDeletionRequested_ || !retiredFiles_.isEmpty() ) {
            return;
        }
        if ( directoryDeletionRequesterToken_.isEmpty() ) {
            cancelDirectoryDeletionLocked();
            return;
        }
        const auto requesterIsActive = activeStoreTokens_.contains(
            directoryDeletionRequesterToken_ );
        if ( ( requesterIsActive && activeStoreTokens_.size() != 1 )
             || ( !requesterIsActive && !activeStoreTokens_.isEmpty() )
             || hasActiveProcessMarker() ) {
            return;
        }
        if ( directoryDeletionGeneration_.isEmpty() ) {
            cancelDirectoryDeletionLocked();
            return;
        }
        if ( processGeneration() != directoryDeletionGeneration_ ) {
            // The gate excludes activation and no foreign marker remains, so a
            // different sidecar can only belong to an exited process. Publish a
            // fresh local generation instead of abandoning deletion forever.
            const auto refreshedGeneration = advanceProcessGeneration();
            if ( refreshedGeneration.isEmpty() ) {
                return;
            }
            localProcessGeneration_ = refreshedGeneration;
            directoryDeletionGeneration_ = refreshedGeneration;
        }

        if ( directory_.isRemoved() ) {
            finalizeRemovedGenerationGateHeldLocked();
            return;
        }
        if ( directory_.hasEntries() ) {
            if ( activeStoreTokens_.isEmpty() ) {
                cancelDirectoryDeletionLocked();
            }
            return;
        }
        if ( !failNextCaptureDirectoryRemovalForTesting_ ) {
            const auto directoryRemoved = directory_.removeIfEmpty();
            if ( directoryRemoved || directory_.isRemoved() ) {
                finalizeRemovedGenerationGateHeldLocked();
            }
        }
        failNextCaptureDirectoryRemovalForTesting_ = false;
    }

    qint64 takeTombstoneRegistryReleaseEpochLocked()
    {
        if ( !retiredFiles_.isEmpty() ) {
            return 0;
        }

        const auto releaseEpoch
            = qMax( pendingTombstoneRegistryReleaseEpoch_, tombstoneEpoch_ );
        pendingTombstoneRegistryReleaseEpoch_ = 0;
        return releaseEpoch;
    }

    QSet<QByteArray> activeStoreTokens_;
    qint64 activityEpoch_ = 0;
    bool directoryDeletionRequested_ = false;
    QByteArray localProcessGeneration_;
    QByteArray directoryDeletionRequesterToken_;
    QByteArray directoryDeletionGeneration_;
    std::atomic<bool> terminallyRemoved_{ false };
    std::atomic<bool> retryScheduled_{ false };
    std::atomic<std::uint64_t> gateRetryRequestEpoch_{ 0 };
    std::atomic<std::uint64_t> gateRetryCompletedEpoch_{ 0 };
    mutable std::atomic<std::uint64_t> markerScansForTesting_{ 0 };
    std::atomic<std::uint64_t> retryGateAttemptsForTesting_{ 0 };
    qint64 tombstoneEpoch_ = 0;
    qint64 pendingTombstoneRegistryReleaseEpoch_ = 0;
    bool failNextRetiredFileRemovalForTesting_ = false;
    bool failNextCaptureDirectoryRemovalForTesting_ = false;
    std::function<void()> beforeActivationCallbackForTesting_;
    std::function<void()> beforeRetryHandoffCallbackForTesting_;
    std::unique_ptr<QLockFile> processMarker_;
    std::shared_ptr<CaptureSegmentIdState> segmentIds_;
    QHash<QString, std::weak_ptr<SpilledSegmentFile>> fileLeases_;
    std::shared_ptr<CaptureProcessFileOwnership> processFileOwnership_;
    QHash<QString, QSet<QByteArray>> pendingRetirementRequesters_;
    QHash<QString, TrackedFile> pendingRetirementFiles_;
    QHash<QString, TrackedFile> retiredFiles_;
};

struct CaptureStore::SpilledSegmentFile {
    SpilledSegmentFile( QString path, QString identity,
                        std::shared_ptr<CapturePathState> capturePathState )
        : path_( std::move( path ) )
        , identity_( std::move( identity ) )
        , capturePathState_( std::move( capturePathState ) )
    {
    }

    ~SpilledSegmentFile()
    {
        if ( retired_.load( std::memory_order_acquire )
             || notifyOnRelease_.load( std::memory_order_acquire ) ) {
            try {
                capturePathState_->releaseRetiredFile( path_, identity_ );
            } catch ( ... ) {
                LOG_WARNING << "Failed to release retired capture file";
            }
        }
    }

    void retire( const QByteArray& activationToken )
    {
        bool expected = false;
        if ( !retired_.compare_exchange_strong( expected, true,
                                                std::memory_order_acq_rel ) ) {
            return;
        }
        const auto result = capturePathState_->tryRetireOwnedFile(
            path_, identity_, activationToken );
        if ( result == CapturePathState::RetireResult::Deferred ) {
            notifyOnRelease_.store( true, std::memory_order_release );
        }
        if ( result != CapturePathState::RetireResult::Retired ) {
            retired_.store( false, std::memory_order_release );
        }
    }

    QString path() const
    {
        return capturePathState_->physicalPath( path_ );
    }

    bool isRetired() const
    {
        return retired_.load( std::memory_order_acquire );
    }

    QString identity() const
    {
        return identity_;
    }

    std::unique_ptr<QFile> openForRead() const
    {
        return capturePathState_->openReadFile( path_, identity_ );
    }

  private:
    QString path_;
    QString identity_;
    std::shared_ptr<CapturePathState> capturePathState_;
    std::atomic<bool> retired_{ false };
    std::atomic<bool> notifyOnRelease_{ false };
};

struct CaptureStore::CapturePathState::Registry {
    struct Entry {
        std::weak_ptr<CapturePathState> state;
        std::shared_ptr<CaptureSegmentIdState> segmentIds;
        std::shared_ptr<CaptureProcessFileOwnership> processFileOwnership;
        std::shared_ptr<CapturePathState> tombstoneState;
        qint64 tombstoneEpoch = 0;
        qint64 slotEpoch = 0;
    };

    std::mutex mutex;
    QHash<QString, Entry> entries;
    qint64 nextSlotEpoch = 0;
};

CaptureStore::CapturePathState::Registry& CaptureStore::CapturePathState::registry()
{
    // The registry intentionally outlives Qt and static teardown: path-state
    // destructors may run during process shutdown and still need this mutex.
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static auto* const registry = new Registry;
    return *registry;
}

CaptureStore::CapturePathState::~CapturePathState()
{
    auto& pathRegistry = registry();
    const std::lock_guard<std::mutex> lock( pathRegistry.mutex );
    const auto entry = pathRegistry.entries.find( registryKey_ );
    if ( entry != pathRegistry.entries.end()
         && entry->slotEpoch == registrySlotEpoch_ && entry->state.expired()
         && !entry->tombstoneState
         && ( !entry->processFileOwnership
              || entry->processFileOwnership->ownedFiles.isEmpty() ) ) {
        pathRegistry.entries.erase( entry );
    }
}

QByteArray CaptureStore::CapturePathState::processGeneration() const
{
    QFile generationFile( processGenerationPath() );
    if ( !generationFile.open( QIODevice::ReadOnly ) ) {
        return {};
    }
    return generationFile.readAll();
}

QByteArray CaptureStore::CapturePathState::advanceProcessGeneration()
{
    QSaveFile generationFile( processGenerationPath() );
    generationFile.setDirectWriteFallback( false );
    if ( !generationFile.open( QIODevice::WriteOnly ) ) {
        return {};
    }

    auto generation
        = QUuid::createUuid().toByteArray( QUuid::WithoutBraces );
    if ( generationFile.write( generation ) != generation.size()
         || !generationFile.commit() ) {
        return {};
    }
    return generation;
}

void CaptureStore::CapturePathState::removeProcessGeneration()
{
    QFile::remove( processGenerationPath() );
}

std::shared_ptr<CaptureStore::CapturePathState>
CaptureStore::CapturePathState::acquire( const QString& path, bool createIfMissing )
{
#if !defined( Q_OS_WIN )
    const auto captureRoot = QFileInfo( path ).dir().absolutePath();
    if ( createIfMissing && !QDir{}.mkpath( captureRoot ) ) {
        throw std::runtime_error( "Failed to create capture root" );
    }
#endif

    if ( createIfMissing ) {
        auto pendingTransition
            = capturePathNamespaceTransitionsForTesting.load(
                std::memory_order_acquire );
        while ( pendingTransition > 0
                && !capturePathNamespaceTransitionsForTesting
                        .compare_exchange_weak(
                            pendingTransition, pendingTransition - 1,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire ) ) {
        }
        if ( pendingTransition > 0 ) {
            return {};
        }
    }

    SecureCaptureDirectory directory( path );
    if ( createIfMissing ) {
        const auto ensureResult = directory.ensureExistsResult();
        if ( ensureResult == SecureCaptureDirectory::EnsureResult::NamespaceTransition ) {
            return {};
        }
        if ( ensureResult != SecureCaptureDirectory::EnsureResult::Ready ) {
            throw std::runtime_error( "Failed to bind capture directory" );
        }
    }
    else if ( !directory.bindExisting() ) {
        return {};
    }
    const auto registryKey = directory.identityKey();
    if ( registryKey.isEmpty() ) {
        if ( createIfMissing ) {
            throw std::runtime_error( "Failed to identify capture directory" );
        }
        return {};
    }

    auto& pathRegistry = registry();
    const std::lock_guard<std::mutex> lock( pathRegistry.mutex );
    auto entry = pathRegistry.entries.find( registryKey );
    if ( entry != pathRegistry.entries.end() ) {
        if ( const auto state = entry->state.lock() ) {
            if ( !state->terminallyRemoved_.load( std::memory_order_acquire ) ) {
                return state;
            }
        }
        if ( entry->tombstoneState
             && !entry->tombstoneState->terminallyRemoved_.load(
                 std::memory_order_acquire ) ) {
            entry->state = entry->tombstoneState;
            return entry->tombstoneState;
        }
        if ( !entry->tombstoneState && entry->segmentIds
             && entry->processFileOwnership ) {
            auto state = std::make_shared<CapturePathState>(
                std::move( directory ), registryKey, entry->slotEpoch,
                entry->segmentIds, entry->processFileOwnership );
            entry->state = state;
            return state;
        }
    }

    Registry::Entry newEntry;
    newEntry.segmentIds = std::make_shared<CaptureSegmentIdState>();
    newEntry.processFileOwnership
        = std::make_shared<CaptureProcessFileOwnership>();
    newEntry.slotEpoch = ++pathRegistry.nextSlotEpoch;
    auto state = std::make_shared<CapturePathState>(
        std::move( directory ), registryKey, newEntry.slotEpoch,
        newEntry.segmentIds, newEntry.processFileOwnership );
    newEntry.state = state;
    pathRegistry.entries.insert( registryKey, newEntry );
    return state;
}

void CaptureStore::CapturePathState::retainTombstones(
    const QString& registryKey, qint64 registrySlotEpoch,
    const std::shared_ptr<CapturePathState>& state, qint64 tombstoneEpoch )
{
    auto& pathRegistry = registry();
    const std::lock_guard<std::mutex> lock( pathRegistry.mutex );
    const auto entry = pathRegistry.entries.find( registryKey );
    if ( entry != pathRegistry.entries.end()
         && entry->slotEpoch == registrySlotEpoch
         && ( !entry->tombstoneState
              || entry->tombstoneEpoch <= tombstoneEpoch ) ) {
        entry->tombstoneState = state;
        entry->tombstoneEpoch = tombstoneEpoch;
    }
}

void CaptureStore::CapturePathState::releaseTombstones(
    const QString& registryKey, qint64 registrySlotEpoch,
    const std::shared_ptr<CapturePathState>& state, qint64 tombstoneEpoch )
{
    auto& pathRegistry = registry();
    const std::lock_guard<std::mutex> lock( pathRegistry.mutex );
    const auto entry = pathRegistry.entries.find( registryKey );
    if ( entry != pathRegistry.entries.end()
         && entry->slotEpoch == registrySlotEpoch
         && entry->tombstoneState == state
         && entry->tombstoneEpoch <= tombstoneEpoch ) {
        entry->tombstoneState.reset();
        entry->tombstoneEpoch = 0;
    }
}

std::shared_ptr<CaptureStore::SpilledSegmentFile>
CaptureStore::CapturePathState::leaseFor(
    const QString& filePath, const QString& expectedIdentity )
{
    const auto fileName = directChildName( filePath );
    if ( fileName.isEmpty() ) {
        throw std::invalid_argument( "Capture file must be a direct child" );
    }

    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    const auto fileIdentity
        = expectedIdentity.isEmpty() ? directory_.fileIdentity( fileName ) : expectedIdentity;
    if ( fileIdentity.isEmpty()
         || ( !expectedIdentity.isEmpty()
              && !directory_.openReadFile( fileName, fileIdentity ) ) ) {
        return {};
    }
    // The lease keeps the expected identity, not a fresh path lookup after the
    // descriptor-bound check. Later reads/removal must still match that identity.
    const auto fileKey = trackedFileKey( fileName, fileIdentity );
    if ( const auto retained = fileLeases_.value( fileKey ).lock() ) {
        return retained;
    }

    auto spilledFile = std::make_shared<SpilledSegmentFile>(
        fileName, fileIdentity, shared_from_this() );
    fileLeases_.insert( fileKey, spilledFile );
    return spilledFile;
}

std::shared_ptr<CaptureStore::SpilledSegmentFile>
CaptureStore::CapturePathState::leaseForCreatedFile( const QString& filePath )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    const auto fileIdentity
        = processFileOwnership_->ownedFiles.value( directChildName( filePath ) );
    // An interrupted registration/transfer cannot recover ownership by adopting
    // whatever currently occupies the path, even if its bytes/length match.
    if ( fileIdentity.isEmpty() ) {
        return {};
    }
    return leaseFor( filePath, fileIdentity );
}

void CaptureStore::CapturePathState::registerCreatedFile( const QString& filePath )
{
    const auto fileName = directChildName( filePath );
    if ( fileName.isEmpty() ) {
        return;
    }
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    const auto fileIdentity = directory_.fileIdentity( fileName );
    if ( !fileIdentity.isEmpty() ) {
        processFileOwnership_->ownedFiles.insert( fileName, fileIdentity );
    }
}

void CaptureStore::CapturePathState::transferCreatedFile( const QString& oldPath,
                                                          const QString& newPath )
{
    const auto oldName = directChildName( oldPath );
    const auto newName = directChildName( newPath );
    if ( oldName.isEmpty() || newName.isEmpty() ) {
        return;
    }
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    const auto fileIdentity
        = processFileOwnership_->ownedFiles.take( oldName );
    if ( !fileIdentity.isEmpty() ) {
        processFileOwnership_->ownedFiles.insert( newName, fileIdentity );
    }
}

CaptureStore::CapturePathState::RetireResult
CaptureStore::CapturePathState::tryRetireOwnedFile(
    const QString& filePath, const QString& fileIdentity,
    const QByteArray& activationToken )
{
    const auto fileName = directChildName( filePath );
    if ( fileName.isEmpty() || fileIdentity.isEmpty()
         || activationToken.isEmpty() ) {
        return RetireResult::Rejected;
    }

    const auto fileKey = trackedFileKey( fileName, fileIdentity );
    qint64 tombstoneEpoch = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        if ( processFileOwnership_->ownedFiles.value( fileName )
                 != fileIdentity
             || !activeStoreTokens_.contains( activationToken ) ) {
            return RetireResult::Rejected;
        }
        if ( activeStoreTokens_.size() != 1 ) {
            pendingRetirementRequesters_[ fileKey ].insert(
                activationToken );
            pendingRetirementFiles_.insert(
                fileKey, TrackedFile{ fileName, fileIdentity } );
            return RetireResult::Deferred;
        }
        retiredFiles_.insert(
            fileKey, TrackedFile{ fileName, fileIdentity } );
        tombstoneEpoch = ++tombstoneEpoch_;
    }
    retainTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                      tombstoneEpoch );
    return RetireResult::Retired;
}

void CaptureStore::CapturePathState::retireFile( const QString& filePath )
{
    const auto fileName = directChildName( filePath );
    if ( fileName.isEmpty() ) {
        return;
    }

    const auto fileIdentity = directory_.fileIdentity( fileName );
    if ( fileIdentity.isEmpty() ) {
        return;
    }

    const auto fileKey = trackedFileKey( fileName, fileIdentity );
    qint64 tombstoneEpoch = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        retiredFiles_.insert(
            fileKey, TrackedFile{ fileName, fileIdentity } );
        tombstoneEpoch = ++tombstoneEpoch_;
    }
    retainTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                      tombstoneEpoch );
}

bool CaptureStore::CapturePathState::isTombstoned( const QString& filePath ) const
{
    const auto fileName = directChildName( filePath );
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( fileName.isEmpty() ) {
        return false;
    }
    const auto currentIdentity = directory_.fileIdentity( fileName );
    return !currentIdentity.isEmpty()
           && retiredFiles_.contains(
               trackedFileKey( fileName, currentIdentity ) );
}

QString CaptureStore::CapturePathState::physicalPath( const QString& filePath ) const
{
    const auto fileName = directChildName( filePath );
    return fileName.isEmpty() ? QString{} : QDir( path_ ).filePath( fileName );
}

std::unique_ptr<QFile> CaptureStore::CapturePathState::openReadFile(
    const QString& filePath, const QString& fileIdentity ) const
{
    const auto fileName = directChildName( filePath );
    return fileName.isEmpty()
               ? nullptr
               : directory_.openReadFile( fileName, fileIdentity );
}

void CaptureStore::CapturePathState::releaseRetiredFile(
    const QString& filePath, const QString& fileIdentity )
{
    CapturePathGate gate( gatePath() );
    if ( !gate.lock() ) {
        scheduleRetry( true );
        return;
    }
    const auto foreignProcessActive = hasActiveProcessMarker();

    qint64 retainEpoch = 0;
    qint64 releaseEpoch = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        pruneExpiredLeases();
        retainEpoch = promotePendingRetirementsLocked();
        const auto fileKey = trackedFileKey( filePath, fileIdentity );
        const auto retired = retiredFiles_.find( fileKey );
        if ( retired != retiredFiles_.end() && !foreignProcessActive ) {
            auto removed = removeRetiredFile( retired.value() );
            if ( !removed ) {
                std::this_thread::yield();
                removed = removeRetiredFile( retired.value() );
            }
            if ( removed ) {
                if ( processFileOwnership_->ownedFiles.value( filePath )
                     == fileIdentity ) {
                    processFileOwnership_->ownedFiles.remove( filePath );
                }
                retiredFiles_.erase( retired );
                ++tombstoneEpoch_;
                removeDirectoryIfRequestedAndEmptyGateHeld();
                releaseEpoch = takeTombstoneRegistryReleaseEpochLocked();
            }
        }
    }

    if ( retainEpoch > 0 ) {
        retainTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                          retainEpoch );
    }
    if ( releaseEpoch > 0 ) {
        releaseTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                           releaseEpoch );
    }
    if ( hasRetryableMaintenance() ) {
        scheduleRetry();
    }
}

void CaptureStore::CapturePathState::retryRetiredFilesAndReleaseRegistry()
{
    bool needsCoordination = false;
    qint64 releaseEpoch = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        pruneExpiredLeases();
        needsCoordination = needsCoordinatedMaintenanceLocked();
        if ( !needsCoordination ) {
            releaseEpoch = takeTombstoneRegistryReleaseEpochLocked();
        }
    }
    // Registry updates must stay outside the state mutex. A historical
    // tombstone epoch still qualifies release, but is not filesystem work.
    if ( !needsCoordination ) {
        if ( releaseEpoch > 0 ) {
            releaseTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                               releaseEpoch );
        }
        return;
    }

    // Never wait for the cross-process gate while holding the state mutex.
    // The gate-held entry re-evaluates leases and pending work after acquisition.
    CapturePathGate gate( gatePath() );
    retryGateAttemptsForTesting_.fetch_add( 1, std::memory_order_relaxed );
    if ( !gate.lock() ) {
        scheduleRetry( true );
        return;
    }
    retryRetiredFilesAndReleaseRegistryGateHeld();
    if ( hasRetryableMaintenance() ) {
        scheduleRetry();
    }
}

void CaptureStore::CapturePathState::retryRetiredFilesAndReleaseRegistryGateHeld()
{
    qint64 retainEpoch = 0;
    qint64 releaseEpoch = 0;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        pruneExpiredLeases();
        retainEpoch = promotePendingRetirementsLocked();
        // A pinned tombstone needs local bookkeeping, not a foreign-owner
        // scan. Check markers lazily at the first physical deletion candidate;
        // the gate keeps that observation valid for this deletion pass only.
        bool markersChecked = false;
        for ( auto retired = retiredFiles_.begin();
              retired != retiredFiles_.end(); ) {
            if ( !fileLeases_.value( retired.key() ).expired() ) {
                ++retired;
                continue;
            }
            if ( !markersChecked ) {
                if ( hasActiveProcessMarker() ) {
                    break;
                }
                markersChecked = true;
            }
            if ( removeRetiredFile( retired.value() ) ) {
                const auto& retiredFile = retired.value();
                if ( processFileOwnership_->ownedFiles.value(
                         retiredFile.name )
                     == retiredFile.identity ) {
                    processFileOwnership_->ownedFiles.remove(
                        retiredFile.name );
                }
                retired = retiredFiles_.erase( retired );
                ++tombstoneEpoch_;
            } else {
                ++retired;
            }
        }
        if ( retiredFiles_.isEmpty() ) {
            removeDirectoryIfRequestedAndEmptyGateHeld();
            releaseEpoch = takeTombstoneRegistryReleaseEpochLocked();
        }
    }

    if ( retainEpoch > 0 ) {
        retainTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                          retainEpoch );
    }
    if ( releaseEpoch > 0 ) {
        releaseTombstones( registryKey_, registrySlotEpoch_, shared_from_this(),
                           releaseEpoch );
    }
}

bool CaptureStore::CapturePathState::hasRetryableMaintenance() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    for ( auto retired = retiredFiles_.cbegin();
          retired != retiredFiles_.cend(); ++retired ) {
        if ( fileLeases_.value( retired.key() ).expired() ) {
            return true;
        }
    }
    if ( !pendingRetirementRequesters_.isEmpty()
         && activeStoreTokens_.isEmpty() ) {
        return true;
    }
    return directoryDeletionRequested_ && activeStoreTokens_.isEmpty()
           && retiredFiles_.isEmpty();
}

bool CaptureStore::CapturePathState::hasPendingGateRetry() const
{
    return gateRetryCompletedEpoch_.load( std::memory_order_acquire )
           != gateRetryRequestEpoch_.load( std::memory_order_acquire );
}

void CaptureStore::CapturePathState::scheduleRetry( bool force )
{
    if ( !force && !hasPendingGateRetry() && !hasRetryableMaintenance() ) {
        return;
    }
    gateRetryRequestEpoch_.fetch_add( 1, std::memory_order_acq_rel );

    bool expected = false;
    if ( !retryScheduled_.compare_exchange_strong(
             expected, true, std::memory_order_acq_rel ) ) {
        return;
    }

    if ( !registerCaptureBackgroundThread() ) {
        retryScheduled_.store( false, std::memory_order_release );
        return;
    }

    auto state = shared_from_this();
    try {
        std::thread( [ state = std::move( state ) ]() noexcept {
            CaptureBackgroundThreadRegistration registration;
            auto lastAttemptRequestEpoch = std::uint64_t{ 0 };
            try {
                auto retryDelay = CaptureRetryInitialDelay;
                for ( int attempt = 0;
                      attempt < CaptureRetryAttemptLimit
                      && !captureBackgroundThreadsStopping();
                      ++attempt ) {
                    lastAttemptRequestEpoch
                        = state->gateRetryRequestEpoch_.load(
                            std::memory_order_acquire );
                    {
                        CapturePathGate gate( state->gatePath() );
                        if ( gate.lock( 0 ) ) {
                            state->retryRetiredFilesAndReleaseRegistryGateHeld();
                            state->gateRetryCompletedEpoch_.store(
                                lastAttemptRequestEpoch,
                                std::memory_order_release );
                        }
                    }
                    if ( !state->hasPendingGateRetry()
                         && !state->hasRetryableMaintenance() ) {
                        std::function<void()> beforeHandoff;
                        {
                            const std::lock_guard<std::recursive_mutex> lock(
                                state->mutex_ );
                            beforeHandoff = std::move(
                                state->beforeRetryHandoffCallbackForTesting_ );
                            state->beforeRetryHandoffCallbackForTesting_ = {};
                        }
                        if ( beforeHandoff ) {
                            beforeHandoff();
                        }
                        state->retryScheduled_.store(
                            false, std::memory_order_release );
                        if ( state->hasPendingGateRetry()
                             || state->hasRetryableMaintenance() ) {
                            state->scheduleRetry();
                        }
                        return;
                    }
                    if ( attempt + 1 < CaptureRetryAttemptLimit ) {
                        std::this_thread::sleep_for( retryDelay );
                        retryDelay = std::min( retryDelay * 2,
                                               CaptureRetryMaximumDelay );
                    }
                }
            } catch ( const std::exception& error ) {
                LOG_ERROR << "Capture gate retry worker failed: " << error.what();
            } catch ( ... ) {
                LOG_ERROR << "Capture gate retry worker failed with an unknown error";
            }

            // The epilogue runs outside the retry loop's guard but must still
            // never let an exception escape this detached noexcept thread:
            // scheduleRetry() allocates and can re-enter the registry.
            try {
                state->retryScheduled_.store( false, std::memory_order_release );
                const auto requestEpoch
                    = state->gateRetryRequestEpoch_.load(
                        std::memory_order_acquire );
                const auto newRetryRequestArrived
                    = requestEpoch != lastAttemptRequestEpoch;
                if ( !captureBackgroundThreadsStopping()
                     && newRetryRequestArrived ) {
                    state->scheduleRetry();
                }
            } catch ( const std::exception& error ) {
                LOG_ERROR << "Failed to reschedule capture gate retry worker: "
                          << error.what();
            } catch ( ... ) {
                LOG_ERROR << "Failed to reschedule capture gate retry worker";
            }
        } ).detach();
    } catch ( ... ) {
        unregisterCaptureBackgroundThread();
        retryScheduled_.store( false, std::memory_order_release );
    }
}

QString CaptureStore::defaultRootPath()
{
    return QDir( QDir::tempPath() ).filePath( "klogg_live" );
}

std::vector<CaptureStore::CleanupCandidate> CaptureStore::collectUnusedCaptureCandidates(
    const QSet<QString>& retainCaptureIds, const QString& rootPath,
    int gateTimeoutMs, const std::function<bool()>& shouldStop )
{
    QDir capturesRoot( canonicalCaptureRoot( rootPath.isEmpty() ? defaultRootPath() : rootPath ) );
    if ( !capturesRoot.exists() ) {
        return {};
    }

    QSet<QString> retainedRegistryKeys;
    for ( const auto& retainCaptureId : retainCaptureIds ) {
        if ( !isSafeCaptureId( retainCaptureId ) ) {
            continue;
        }
        const auto retainedPath
            = capturePathForId( capturesRoot.absolutePath(), retainCaptureId );
        if ( const auto retainedState
             = CapturePathState::acquire( retainedPath, false ) ) {
            retainedRegistryKeys.insert( retainedState->registryKey_ );
        }
    }

    const auto entries = capturesRoot.entryInfoList(
        QDir::Dirs | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot );
    std::vector<CleanupCandidate> candidates;
    candidates.reserve( static_cast<size_t>( entries.size() ) );
    for ( const auto& entry : entries ) {
        if ( shouldStop && shouldStop() ) {
            break;
        }
        // Never resolve capture-directory symlinks: their target may be outside
        // the configured root or may alias a retained real capture.
        if ( entry.isSymLink() || retainCaptureIds.contains( entry.fileName() ) ) {
            continue;
        }

        const auto capturePath = lexicalCapturePath( entry.absoluteFilePath() );
        const auto capturePathState = CapturePathState::acquire( capturePath, false );
        if ( !capturePathState
             || retainedRegistryKeys.contains( capturePathState->registryKey_ ) ) {
            continue;
        }
        CapturePathGate gate( capturePathState->gatePath() );
        if ( !gate.lock( gateTimeoutMs )
             || capturePathState->hasActiveProcessMarker() ) {
            continue;
        }
        capturePathState->retryRetiredFilesAndReleaseRegistryGateHeld();
        const auto snapshot = capturePathState->cleanupSnapshot();
        if ( snapshot ) {
            candidates.push_back( CleanupCandidate{
                capturePath, capturePathState, snapshot->activityEpoch,
                capturePathState->processGeneration() } );
        }
    }
    return candidates;
}

QStringList CaptureStore::collectUnusedCapturePaths( const QSet<QString>& retainCaptureIds,
                                                      const QString& rootPath )
{
    const auto candidates = collectUnusedCaptureCandidates( retainCaptureIds, rootPath );
    QStringList capturePaths;
    capturePaths.reserve( static_cast<int>( candidates.size() ) );
    for ( const auto& candidate : candidates ) {
        capturePaths.append( candidate.capturePath );
    }
    return capturePaths;
}

void CaptureStore::cleanupCaptureCandidates(
    const std::vector<CleanupCandidate>& candidates,
    const QDateTime& preserveModifiedAfter,
    const std::function<void( const QString& )>& beforeRemoval,
    int gateTimeoutMs, const std::function<bool()>& shouldStop )
{
    const auto cutoff = preserveModifiedAfter.toUTC();
    for ( const auto& candidate : candidates ) {
        if ( shouldStop && shouldStop() ) {
            break;
        }
        CapturePathGate gate( candidate.capturePathState->gatePath() );
        if ( !gate.lock( gateTimeoutMs )
             || candidate.capturePathState->hasActiveProcessMarker()
             || candidate.capturePathState->processGeneration()
                    != candidate.processGeneration ) {
            continue;
        }

        candidate.capturePathState->retryRetiredFilesAndReleaseRegistryGateHeld();
        // Cleanup is intentionally isolated to the per-path mutex after the
        // cross-process gate has made activation-vs-cleanup deterministic.
        const std::lock_guard<std::recursive_mutex> lock( candidate.capturePathState->mutex_ );
        if ( !candidate.capturePathState->mayCleanup( candidate.activityEpoch ) ) {
            continue;
        }

        if ( !candidate.capturePathState->directory_.isCurrentPath() ) {
            continue;
        }
        const auto latestModification
            = candidate.capturePathState->directory_.latestModificationTime();
        if ( cutoff.isValid() && latestModification > cutoff ) {
            continue;
        }

        if ( beforeRemoval ) {
            beforeRemoval( candidate.capturePath );
        }
        const auto directoryRemoved
            = candidate.capturePathState->directory_.removeRecursively();
        if ( directoryRemoved
             || candidate.capturePathState->directory_.isRemoved() ) {
            candidate.capturePathState->finalizeRemovedGenerationGateHeld();
        }
    }
}

void CaptureStore::cleanupCapturePaths( const QStringList& capturePaths,
                                        const QDateTime& preserveModifiedAfter )
{
    std::vector<CleanupCandidate> candidates;
    candidates.reserve( static_cast<size_t>( capturePaths.size() ) );
    for ( const auto& capturePath : capturePaths ) {
        const QFileInfo entry( capturePath );
        if ( entry.isSymLink() ) {
            continue;
        }
        const auto normalizedPath = lexicalCapturePath( capturePath );
        const auto capturePathState = CapturePathState::acquire( normalizedPath, false );
        if ( !capturePathState ) {
            continue;
        }
        CapturePathGate gate( capturePathState->gatePath() );
        if ( !gate.lock() || capturePathState->hasActiveProcessMarker() ) {
            continue;
        }
        capturePathState->retryRetiredFilesAndReleaseRegistryGateHeld();
        const auto snapshot = capturePathState->cleanupSnapshot();
        if ( snapshot ) {
            candidates.push_back( CleanupCandidate{
                normalizedPath, capturePathState, snapshot->activityEpoch,
                capturePathState->processGeneration() } );
        }
    }
    cleanupCaptureCandidates( candidates, preserveModifiedAfter );
}

void CaptureStore::cleanupUnusedCaptures( const QSet<QString>& retainCaptureIds,
                                          const QString& rootPath,
                                          const QDateTime& preserveModifiedAfter )
{
    cleanupCaptureCandidates( collectUnusedCaptureCandidates( retainCaptureIds, rootPath ),
                              preserveModifiedAfter );
}

void CaptureStore::cleanupUnusedCapturesAsync( const QSet<QString>& retainCaptureIds,
                                               const QString& rootPath,
                                               const QDateTime& preserveModifiedAfter )
{
    const auto cutoff = preserveModifiedAfter.isValid() ? preserveModifiedAfter
                                                        : QDateTime::currentDateTimeUtc();
    if ( QCoreApplication::instance() == nullptr ) {
        cleanupUnusedCaptures( retainCaptureIds, rootPath, cutoff );
        return;
    }
    scheduleCleanupUnusedCaptures( retainCaptureIds, rootPath, cutoff );
}

void CaptureStore::shutdownBackgroundWorkers()
{
    stopCaptureBackgroundThreads();
}

void CaptureStore::scheduleCleanupUnusedCaptures( const QSet<QString>& retainCaptureIds,
                                                  const QString& rootPath,
                                                  const QDateTime& preserveModifiedAfter )
{
    if ( !registerCaptureBackgroundThread() ) {
        return;
    }

    try {
        std::thread( [ retainCaptureIds, rootPath, preserveModifiedAfter ] {
            CaptureBackgroundThreadRegistration registration;
            try {
                const auto shouldStop = [] {
                    return captureBackgroundThreadsStopping();
                };
                const auto captureCandidates
                    = CaptureStore::collectUnusedCaptureCandidates(
                        retainCaptureIds, rootPath, 0, shouldStop );
                if ( !shouldStop() ) {
                    CaptureStore::cleanupCaptureCandidates(
                        captureCandidates, preserveModifiedAfter, {}, 0,
                        shouldStop );
                }
            } catch ( const std::exception& error ) {
                LOG_WARNING << "Asynchronous capture cleanup failed: "
                            << error.what();
            } catch ( ... ) {
                LOG_WARNING << "Asynchronous capture cleanup failed";
            }
        } ).detach();
    } catch ( const std::exception& error ) {
        unregisterCaptureBackgroundThread();
        LOG_WARNING << "Failed to schedule asynchronous capture cleanup: "
                    << error.what();
    } catch ( ... ) {
        unregisterCaptureBackgroundThread();
        LOG_WARNING << "Failed to schedule asynchronous capture cleanup";
    }
}

CaptureStore::CaptureStore( QString captureId, QString rootPath )
    : CaptureStore( std::move( captureId ), std::move( rootPath ), Limits{} )
{
}

CaptureStore::CaptureStore( QString captureId, QString rootPath, Limits limits )
    : captureId_( std::move( captureId ) )
    , rootPath_( rootPath.isEmpty() ? defaultRootPath() : std::move( rootPath ) )
    , capturePath_( capturePathForId( rootPath_, captureId_ ) )
    , limits_( sanitizeLimits( limits ) )
    , incarnation_( nextCaptureIncarnation() )
{
    // Activation precedes every directory operation so cleanup can never remove
    // a just-constructed capture between path resolution and first use. If a
    // competing cleanup wins after acquisition, retry (bounded) against the
    // successor generation.
    auto activePath = activateCapturePathState();
    capturePathState_ = std::move( activePath.state );
    capturePathActivationToken_ = std::move( activePath.activationToken );
    inheritedCaptureFiles_ = std::move( activePath.inheritedCaptureFiles );
    try {
        ensureCaptureDir( false );
        synchronizeSegmentIdsWithDisk();
    } catch ( ... ) {
        capturePathState_->deactivate( capturePathActivationToken_ );
        throw;
    }
}

CaptureStore::~CaptureStore()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( persistBufferedSegmentsOnDestroy_ ) {
        try {
            finishInput();
        } catch ( const std::exception& error ) {
            LOG_ERROR << "Failed to finish capture input during destruction: " << error.what();
        } catch ( ... ) {
            LOG_ERROR << "Failed to finish capture input during destruction";
        }

        try {
            persistBufferedSegments();
        } catch ( const std::exception& error ) {
            LOG_ERROR << "Failed to persist capture segments during destruction: " << error.what();
        } catch ( ... ) {
            LOG_ERROR << "Failed to persist capture segments during destruction";
        }
    }

    try {
        flush();
    } catch ( const std::exception& error ) {
        LOG_ERROR << "Failed to flush capture output during destruction: " << error.what();
    } catch ( ... ) {
        LOG_ERROR << "Failed to flush capture output during destruction";
    }

    // Release store-owned leases before deactivation. deactivate() records the
    // lifecycle transition before its single bounded gate attempt, then retries
    // tombstones under that same gate when acquisition succeeds.
    segments_.clear();
    inheritedCaptureFiles_.clear();

    // Deactivate only after all persistence attempts, preserving the path's
    // active epoch for asynchronous cleanup that was scheduled concurrently.
    // deactivate() performs bounded gate and tombstone filesystem work that can
    // throw; a destructor must never let that escape. A failed deactivation
    // leaves the active marker behind, but it carries this process's pid, so a
    // later activation or cleanup round treats it as stale and removes it.
    try {
        capturePathState_->deactivate( capturePathActivationToken_ );
    } catch ( const std::exception& error ) {
        LOG_ERROR << "Failed to deactivate capture path during destruction: " << error.what();
    } catch ( ... ) {
        LOG_ERROR << "Failed to deactivate capture path during destruction";
    }
}

std::shared_ptr<CaptureStore::SpilledSegmentFile>
CaptureStore::spilledFileLease( const QString& filePath ) const
{
    return capturePathState_->leaseFor( filePath );
}

void CaptureStore::failNextRetiredFileRemovalForTesting()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    capturePathState_->failNextRetiredFileRemovalForTesting();
}

void CaptureStore::failNextCaptureDirectoryRemovalForTesting()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    capturePathState_->failNextCaptureDirectoryRemovalForTesting();
}

void CaptureStore::failNextCandidateRecursiveRemovalForTesting(
    const CleanupCandidate& candidate )
{
    candidate.capturePathState->failNextRecursiveDirectoryRemovalForTesting();
}

void CaptureStore::setBeforeCandidateActivationCallbackForTesting(
    const CleanupCandidate& candidate, std::function<void()> callback )
{
    candidate.capturePathState->setBeforeActivationCallbackForTesting(
        std::move( callback ) );
}

void CaptureStore::setAfterCandidateRecursiveRemovalQuarantineCallbackForTesting(
    const CleanupCandidate& candidate, std::function<void()> callback )
{
    candidate.capturePathState
        ->setAfterRecursiveRemovalQuarantineCallbackForTesting(
            std::move( callback ) );
}

void CaptureStore::failNextSegmentWriteForTesting()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    failNextSegmentWriteForTesting_ = true;
}

void CaptureStore::failNextOutputReplayWriteForTesting()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    failNextOutputReplayWriteForTesting_ = true;
}

void CaptureStore::setAfterCaptureFilesRetiredCallbackForTesting(
    std::function<void()> callback )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    afterCaptureFilesRetiredCallbackForTesting_ = std::move( callback );
}

int CaptureStore::setCapturePathGateTimeoutForTesting( int timeoutMs )
{
    return capturePathGateTimeoutMs.exchange( timeoutMs,
                                              std::memory_order_acq_rel );
}

std::vector<int> CaptureStore::capturePathGateWaitsForTesting()
{
    const std::lock_guard<std::mutex> lock( capturePathGateWaitsMutex() );
    return capturePathGateWaits();
}

void CaptureStore::clearCapturePathGateWaitsForTesting()
{
    const std::lock_guard<std::mutex> lock( capturePathGateWaitsMutex() );
    capturePathGateWaits().clear();
}

void CaptureStore::failNextCapturePathNamespaceTransitionForTesting()
{
    capturePathNamespaceTransitionsForTesting.fetch_add(
        1, std::memory_order_release );
}

CaptureStore::MaintenanceOperationsForTesting
CaptureStore::maintenanceOperationsForTesting() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return capturePathState_->maintenanceOperationsForTesting();
}

CaptureStore::MaintenanceRetryForTesting
CaptureStore::maintenanceRetryForTesting() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return capturePathState_->maintenanceRetryForTesting();
}

void CaptureStore::setBeforeRetryHandoffCallbackForTesting(
    std::function<void()> callback )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    capturePathState_->setBeforeRetryHandoffCallbackForTesting( std::move( callback ) );
}

bool CaptureStore::hasCapturePathCoordinationOwnershipForTesting() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return capturePathState_->hasLocalCoordinationOwnershipForTesting();
}

QString CaptureStore::capturePathActiveMarkerPathForTesting() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return capturePathState_->activeMarkerPathForTesting();
}

bool CaptureStore::holdCapturePathGateForTesting(
    std::function<void()> gateAcquired,
    std::function<void()> waitForRelease )
{
    std::shared_ptr<CapturePathState> capturePathState;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        capturePathState = capturePathState_;
    }
    CapturePathGate gate( capturePathState->gatePath() );
    if ( !gate.lock() ) {
        return false;
    }
    if ( gateAcquired ) {
        gateAcquired();
    }
    if ( waitForRelease ) {
        waitForRelease();
    }
    return true;
}

bool CaptureStore::contendForCapturePathAfterGateForTesting(
    std::function<void()> gateAcquired )
{
    std::shared_ptr<CapturePathState> capturePathState;
    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        capturePathState = capturePathState_;
    }
    CapturePathGate gate( capturePathState->gatePath() );
    if ( !gate.lock() ) {
        return false;
    }
    if ( gateAcquired ) {
        gateAcquired();
    }
    const std::lock_guard<std::recursive_mutex> pathLock(
        capturePathState->mutex_ );
    return true;
}

void CaptureStore::retireSpilledSegment( Segment& segment )
{
    if ( ( !segment.spilled && !segment.publicationPending ) || segment.filePath.isEmpty() ) {
        return;
    }

    if ( !segment.spilledFile ) {
        segment.spilledFile = segment.publicationPending
                                  ? capturePathState_->leaseForCreatedFile( segment.filePath )
                                  : spilledFileLease( segment.filePath );
    }
    if ( segment.spilledFile ) {
        segment.spilledFile->retire( capturePathActivationToken_ );
    }
}

void CaptureStore::synchronizeSegmentIdsWithDisk()
{
    const std::lock_guard<std::recursive_mutex> pathLock( capturePathState_->mutex_ );
    const auto segmentFiles = capturePathState_->directory_.entryList(
        QStringList{ "segment_*.log" }, QDir::Files,
        QDir::Name | QDir::IgnoreCase );
    for ( const auto& fileName : segmentFiles ) {
        if ( const auto segmentId = segmentIdFromFileName( fileName ) ) {
            capturePathState_->observeSegmentId( *segmentId );
        }
    }
}

std::vector<std::shared_ptr<CaptureStore::SpilledSegmentFile>>
CaptureStore::retireCaptureFiles()
{
    std::vector<std::shared_ptr<SpilledSegmentFile>> retiredLeases;
    const std::lock_guard<std::recursive_mutex> pathLock( capturePathState_->mutex_ );
    for ( auto& segment : segments_ ) {
        retireSpilledSegment( segment );
        if ( segment.spilledFile ) {
            retiredLeases.push_back( segment.spilledFile );
        }
    }

    for ( const auto& filePath : inheritedCaptureFiles_ ) {
        auto spilledFile = spilledFileLease( filePath );
        if ( spilledFile ) {
            spilledFile->retire( capturePathActivationToken_ );
            retiredLeases.push_back( std::move( spilledFile ) );
        }
    }
    inheritedCaptureFiles_.clear();

    auto callback = std::move( afterCaptureFilesRetiredCallbackForTesting_ );
    afterCaptureFilesRetiredCallbackForTesting_ = {};
    if ( callback ) {
        callback();
    }
    return retiredLeases;
}

bool CaptureStore::loadFromDisk()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    capturePathState_->retryRetiredFilesAndReleaseRegistry();
    decltype( segments_ ) oldSegments;
    {
        const std::lock_guard<std::recursive_mutex> pathLock(
            capturePathState_->mutex_ );
        ensureCaptureDir( false );

        incarnation_ = nextCaptureIncarnation();
        prefixRevision_ = ++visibleRevision_;
        oldSegments = std::move( segments_ );
        partialLine_.clear();
        reservedSegmentIds_.clear();
        fileSize_ = 0;
        memoryBytes_ = 0;
        pendingPersistenceBytes_ = 0;
        pendingPersistenceSegments_ = 0;
        firstResidentSegment_ = 0;
        persistenceFailure_.reset();
        nextSpillRetryMs_.reset();
        totalLines_ = 0;
        maxLineLength_ = 0;
        lastModified_ = QDateTime{};

        std::vector<std::pair<qint64, QString>> segmentFiles;
        auto fileNames = capturePathState_->directory_.entryList(
            QStringList{ "segment_*.log" }, QDir::Files,
            QDir::NoSort );
        std::sort( fileNames.begin(), fileNames.end() );
        segmentFiles.reserve( static_cast<size_t>( fileNames.size() ) );
        QSet<qint64> observedSegmentIds;
        for ( const auto& fileName : fileNames ) {
            const auto segmentId = segmentIdFromFileName( fileName );
            if ( !segmentId ) {
                LOG_WARNING << "Ignoring capture segment with noncanonical name "
                            << fileName;
                continue;
            }
            if ( observedSegmentIds.contains( *segmentId ) ) {
                LOG_WARNING << "Ignoring capture segment with duplicate id "
                            << fileName;
                continue;
            }
            observedSegmentIds.insert( *segmentId );
            capturePathState_->observeSegmentId( *segmentId );
            segmentFiles.emplace_back( *segmentId, fileName );
        }
        std::sort(
            segmentFiles.begin(), segmentFiles.end(),
            []( const auto& lhs, const auto& rhs ) {
                return lhs.first < rhs.first;
            } );

        for ( const auto& [ segmentId, fileName ] : segmentFiles ) {
            Segment segment;
            segment.id = segmentId;
            segment.filePath = QDir( capturePath_ ).filePath( fileName );
            if ( !capturePathState_->isTombstoned( segment.filePath )
                 && scanSegment( segment ) ) {
                segments_.push_back( std::move( segment ) );
            }
        }

        rebuildCumulativeLineCounts();
        enforceMemoryBudget();
    }
    oldSegments.clear();
    return true;
}

CaptureStore::AppendResult CaptureStore::appendUtf8( const QByteArray& data )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    AppendResult appendResult;
    appendResult.firstLine = LineNumber( static_cast<LineNumber::UnderlyingType>( totalLines_ ) );
    appendResult.pendingPartialBytes = partialLine_.size();
    appendResult.outputFailure = outputFailure_;
    if ( data.isEmpty() ) {
        appendResult.persistence = persistenceState();
        return appendResult;
    }
    // Conservatively include caller ingress, normalized batch, combined partial
    // and pending-tail copies. This is a payload admission bound, not an RSS bound.
    const auto hardLimit
        = limits_.memoryBudgetBytes
                  > ( std::numeric_limits<qint64>::max() - limits_.ingressBudgetBytes ) / 2
              ? std::numeric_limits<qint64>::max()
              : 2 * limits_.memoryBudgetBytes + limits_.ingressBudgetBytes;
    constexpr qint64 NormalizationPayloadCopies = 4;
    const bool containerOverflow
        = data.size() > std::numeric_limits<int>::max() - partialLine_.size();
    const auto inflight = containerOverflow
                              ? std::numeric_limits<qint64>::max()
                              : NormalizationPayloadCopies
                                    * ( static_cast<qint64>( data.size() ) + partialLine_.size() );
    if ( containerOverflow || inflight > hardLimit || memoryBytes_ > hardLimit - inflight ) {
        appendResult.disposition = AppendDisposition::RejectedUnchanged;
        appendResult.failure = CaptureFailure::Capacity;
        appendResult.persistence = persistenceState();
        return appendResult;
    }

    const auto originalPartialBytes = partialLine_.size();
    klogg::vector<qint64> ingressEnds;
    CaptureFailure phase = CaptureFailure::Allocation;
    try {
        appendResult.rawUtf8Lines.reserve( partialLine_.size() + data.size() );
        appendResult.endOfLines.reserve(
            static_cast<size_t>( qMax<qsizetype>( 1, data.size() / 32 ) ) );

        const auto processBuffer
            = [ this, &appendResult, &ingressEnds ]( const QByteArray& buffer ) -> qsizetype {
            qsizetype lineStart = 0;
            const auto* const bufferData = buffer.constData();
            const auto bufferSize = buffer.size();
            klogg::vector<qint64> lineEnds;
            lineEnds.reserve( static_cast<size_t>( qMax<qsizetype>( 1, bufferSize / 32 ) ) );
            bool needsNormalization = false;

            while ( lineStart < bufferSize ) {
                const auto remaining = bufferSize - lineStart;
                const auto* newline = static_cast<const char*>(
                    std::memchr( bufferData + lineStart, '\n', static_cast<size_t>( remaining ) ) );
                if ( newline == nullptr ) {
                    break;
                }

                auto lineLength = static_cast<qsizetype>( newline - ( bufferData + lineStart ) );
                if ( lineLength > 0 && bufferData[ lineStart + lineLength - 1 ] == '\r' ) {
                    needsNormalization = true;
                }
                lineEnds.push_back( static_cast<qint64>( newline - bufferData ) + 1 );
                lineStart = static_cast<qsizetype>( newline - bufferData ) + 1;
            }

            if ( lineEnds.empty() ) {
                return lineStart;
            }

            if ( !needsNormalization ) {
                const auto outputStart = appendResult.rawUtf8Lines.size();
                appendResult.rawUtf8Lines.append( bufferData,
                                                  type_safe::narrow_cast<int>( lineStart ) );
                for ( const auto lineEnd : lineEnds ) {
                    appendResult.endOfLines.push_back( outputStart + lineEnd );
                }
                return lineStart;
            }

            ingressEnds = lineEnds;
            ingressBoundaryCopiesForTesting_ += ingressEnds.size();
            qsizetype normalizedLineStart = 0;
            for ( const auto lineEnd : lineEnds ) {
                auto lineLength = static_cast<qsizetype>( lineEnd ) - normalizedLineStart - 1;
                if ( lineLength > 0
                     && bufferData[ normalizedLineStart + lineLength - 1 ] == '\r' ) {
                    --lineLength;
                }

                appendResult.rawUtf8Lines.append( bufferData + normalizedLineStart,
                                                  type_safe::narrow_cast<int>( lineLength ) );
                appendResult.rawUtf8Lines.append( '\n' );
                appendResult.endOfLines.push_back( appendResult.rawUtf8Lines.size() );
                normalizedLineStart = static_cast<qsizetype>( lineEnd );
            }

            return lineStart;
        };

        QByteArray pendingPartialLine;
        if ( partialLine_.isEmpty() ) {
            const auto consumed = processBuffer( data );
            if ( consumed < data.size() ) {
                pendingPartialLine = data.mid( type_safe::narrow_cast<int>( consumed ) );
            }
        }
        else {
            auto combinedData = partialLine_;
            combinedData.append( data );
            const auto consumed = processBuffer( combinedData );
            if ( consumed < combinedData.size() ) {
                pendingPartialLine = combinedData.mid( type_safe::narrow_cast<int>( consumed ) );
            }
        }

        appendResult.lineCount = LinesCount(
            static_cast<LinesCount::UnderlyingType>( appendResult.endOfLines.size() ) );
        phase = CaptureFailure::Directory;
        ensureSegmentIdsAvailable( appendResult, static_cast<qint64>( pendingPartialLine.size() ) );
        persistBufferedSegmentsOnDestroy_ = true;
        commitLines( appendResult );
        partialLine_ = std::move( pendingPartialLine );
        appendResult.acceptedBytes = data.size();
    } catch ( const std::overflow_error& error ) {
        LOG_WARNING << "Capture append rejected: " << error.what();
        appendResult.failure = CaptureFailure::SegmentIds;
    } catch ( const std::bad_alloc& error ) {
        LOG_ERROR << "Capture append allocation failed: " << error.what();
        appendResult.failure = CaptureFailure::Allocation;
    } catch ( const std::exception& error ) {
        LOG_ERROR << "Capture append failed: " << error.what();
        appendResult.failure = phase;
    } catch ( ... ) {
        LOG_ERROR << "Capture append failed with unknown exception";
        appendResult.failure = CaptureFailure::Unexpected;
        appendResult.disposition = AppendDisposition::PartialUnknown;
    }
    if ( appendResult.failure ) {
        const auto committed = static_cast<size_t>( appendResult.committedLines.get() );
        if ( committed > 0 ) {
            const auto committedIngressEnd = ingressEnds.empty()
                                                ? appendResult.endOfLines[ committed - 1 ]
                                                : ingressEnds[ committed - 1 ];
            appendResult.acceptedBytes
                = qMax<qint64>( 0, committedIngressEnd - originalPartialBytes );
            partialLine_.clear();
        }
        if ( appendResult.disposition != AppendDisposition::PartialUnknown ) {
            appendResult.disposition = committed > 0 ? AppendDisposition::PartialKnown
                                                     : AppendDisposition::RejectedUnchanged;
        }
        appendResult.endOfLines.resize( committed );
        appendResult.rawUtf8Lines.truncate(
            committed == 0 ? 0 : type_safe::narrow_cast<int>( appendResult.endOfLines.back() ) );
    }
    appendResult.lineCount = appendResult.committedLines;
    appendResult.pendingPartialBytes = partialLine_.size();
    const auto outputBefore = outputWrittenBytes_;
    appendResult.outputAttempted = appendResult.lineCount > 0_lcount && rollingOutput_.isValid();
    try {
        if ( appendResult.lineCount > 0_lcount ) {
            lastModified_ = QDateTime::currentDateTime();
            appendOutputBytes( appendResult.rawUtf8Lines,
                               type_safe::narrow_cast<int>(
                                   static_cast<qint64>( appendResult.lineCount.get() ) ) );
        }
        appendResult.outputBytes = outputWrittenBytes_ - outputBefore;
    } catch ( const std::exception& error ) {
        LOG_ERROR << "Capture output exception after commit: " << error.what();
        appendResult.outputBytes.reset();
        outputFailure_ = OutputFailure::Write;
    } catch ( ... ) {
        LOG_ERROR << "Capture output unknown exception after commit";
        appendResult.outputBytes.reset();
        outputFailure_ = OutputFailure::Write;
    }
    if ( outputFailure_ && rollingOutput_.isValid() ) {
        rollingOutput_.close();
        rollingOutput_ = RollingFileManager();
        boundOutputFile_.clear();
    }
    appendResult.outputFailure = outputFailure_;
    try {
        if ( beforeAppendMaintenanceForTesting_ ) {
            beforeAppendMaintenanceForTesting_();
        }
        if ( memoryBytes_ > limits_.memoryBudgetBytes ) {
            enforceMemoryBudget();
        }
        if ( limits_.rollingMaxFileSize > 0 || limits_.maxTotalLines > 0 ) {
            trimToLimits();
        }
    } catch ( const std::exception& error ) {
        LOG_ERROR << "Capture maintenance failed after commit: " << error.what();
        appendResult.failure = CaptureFailure::Unexpected;
        appendResult.disposition = AppendDisposition::PartialUnknown;
    } catch ( ... ) {
        LOG_ERROR << "Capture maintenance failed after commit with unknown exception";
        appendResult.failure = CaptureFailure::Unexpected;
        appendResult.disposition = AppendDisposition::PartialUnknown;
    }
    appendResult.firstLine = tailFirstLine( totalLines_, appendResult.lineCount );
    appendResult.persistence = persistenceState();
    return appendResult;
}

CaptureStore::AppendResult CaptureStore::finishInput()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    AppendResult appendResult;
    appendResult.firstLine = LineNumber( static_cast<LineNumber::UnderlyingType>( totalLines_ ) );
    if ( !partialLine_.isEmpty() ) {
        try {
            auto lineBytes = partialLine_;
            if ( lineBytes.endsWith( '\r' ) ) {
                lineBytes.chop( 1 );
            }
            appendResult.rawUtf8Lines = lineBytes;
            appendResult.rawUtf8Lines.append( '\n' );
            appendResult.endOfLines.push_back( appendResult.rawUtf8Lines.size() );
            appendResult.finalRecordUnterminated = true;
            ensureSegmentIdsAvailable( appendResult, 0 );
            commitLines( appendResult );
            partialLine_.clear();
            lastModified_ = QDateTime::currentDateTime();
        } catch ( const std::overflow_error& error ) {
            LOG_WARNING << "Capture finalization rejected: " << error.what();
            appendResult.failure = CaptureFailure::SegmentIds;
        } catch ( const std::bad_alloc& error ) {
            LOG_ERROR << "Capture finalization allocation failed: " << error.what();
            appendResult.failure = CaptureFailure::Allocation;
        } catch ( const std::exception& error ) {
            LOG_ERROR << "Capture finalization failed: " << error.what();
            appendResult.failure = CaptureFailure::Directory;
        } catch ( ... ) {
            LOG_ERROR << "Capture finalization failed with unknown exception";
            appendResult.failure = CaptureFailure::Unexpected;
            appendResult.disposition = AppendDisposition::PartialUnknown;
        }
        if ( appendResult.failure && appendResult.committedLines == 0_lcount ) {
            if ( appendResult.disposition != AppendDisposition::PartialUnknown ) {
                appendResult.disposition = AppendDisposition::RejectedUnchanged;
            }
            appendResult.rawUtf8Lines.clear();
            appendResult.endOfLines.clear();
            appendResult.finalRecordUnterminated = false;
        }
    }
    appendResult.lineCount = appendResult.committedLines;
    appendResult.pendingPartialBytes = partialLine_.size();
    const auto outputBefore = outputWrittenBytes_;
    appendResult.outputAttempted
        = appendResult.committedLines > 0_lcount && rollingOutput_.isValid();
    try {
        if ( appendResult.committedLines > 0_lcount ) {
            preserveTailDuringTrim_ = true;
            appendOutputBytes( appendResult.rawUtf8Lines.left(
                type_safe::narrow_cast<int>( appendResult.committedBytes ) ) );
            outputNeedsSeparator_ = true;
        }
        appendResult.outputBytes = outputWrittenBytes_ - outputBefore;
    } catch ( const std::exception& error ) {
        LOG_ERROR << "Capture final output exception: " << error.what();
        appendResult.outputBytes.reset();
        outputFailure_ = OutputFailure::Write;
    } catch ( ... ) {
        LOG_ERROR << "Capture final output unknown exception";
        appendResult.outputBytes.reset();
        outputFailure_ = OutputFailure::Write;
    }
    preserveTailDuringTrim_ = false;
    if ( outputFailure_ && rollingOutput_.isValid() ) {
        rollingOutput_.close();
        rollingOutput_ = RollingFileManager();
        boundOutputFile_.clear();
    }
    enforceMemoryBudget();
    appendResult.firstLine = tailFirstLine( totalLines_, appendResult.lineCount );

    // Flush any pending output data
    if ( rollingOutput_.isValid() && unflushedOutputBytes_ > 0 ) {
        if ( !rollingOutput_.flush() ) {
            LOG_WARNING << "Rolling output file flush failed in finishInput, unbinding: "
                        << boundOutputFile_;
            rollingOutput_.close();
            rollingOutput_ = RollingFileManager();
            boundOutputFile_.clear();
            outputFailure_ = OutputFailure::Flush;
        }
        resetOutputFlushCounters();
    }
    appendResult.persistence = persistenceState();
    appendResult.outputFailure = outputFailure_;
    return appendResult;
}

void CaptureStore::flush()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( rollingOutput_.isValid() && unflushedOutputBytes_ > 0 ) {
        if ( !rollingOutput_.flush() ) {
            LOG_WARNING << "Rolling output file flush failed in flush(), unbinding: "
                        << boundOutputFile_;
            rollingOutput_.close();
            rollingOutput_ = RollingFileManager();
            boundOutputFile_.clear();
            outputFailure_ = OutputFailure::Flush;
        }
        resetOutputFlushCounters();
    }
}

void CaptureStore::clear()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    flush();
    capturePathState_->retryRetiredFilesAndReleaseRegistry();

    partialLine_.clear();
    persistenceFailure_.reset();
    nextSpillRetryMs_.reset();
    outputNeedsSeparator_ = false;
    incarnation_ = nextCaptureIncarnation();
    auto retiredLeases = retireCaptureFiles();
    segments_.clear();
    prefixRevision_ = ++visibleRevision_;
    fileSize_ = 0;
    memoryBytes_ = 0;
    pendingPersistenceBytes_ = 0;
    pendingPersistenceSegments_ = 0;
    firstResidentSegment_ = 0;
    totalLines_ = 0;
    maxLineLength_ = 0;
    lastModified_ = QDateTime::currentDateTime();
    lastTrimResult_ = {};

    if ( !boundOutputFile_.isEmpty() ) {
        if ( rollingOutput_.clearIfCurrent() ) {
            outputFailure_.reset();
        }
        else {
            LOG_WARNING << "CaptureStore::clear: output path no longer refers to the active file: "
                        << boundOutputFile_;
            rollingOutput_.close();
            rollingOutput_ = RollingFileManager();
            boundOutputFile_.clear();
            outputFailure_ = OutputFailure::Open;
        }
    }
}

CaptureStore::TrimResult CaptureStore::trimToLimits()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    ++trimChecksForTesting_;
    capturePathState_->retryRetiredFilesAndReleaseRegistry();
    std::vector<std::shared_ptr<SpilledSegmentFile>> retiredLeases;
    TrimResult result;

    if ( segments_.empty()
         || ( segments_.size() == 1
              && ( preserveTailDuringTrim_ || !needsNewSegment() ) ) ) {
        return result;
    }

    // Rolling window: rollingMaxFileSize * rollingBackupCount.
    // backupCount is the number of retained backups; the current file is
    // tracked separately via fileSize_.  Use checked multiplication to guard
    // against overflow from hand-edited or session-restored limits.
    qint64 windowBytes = 0;
    if ( limits_.rollingMaxFileSize > 0 && limits_.rollingBackupCount > 0 ) {
        const auto backupCount = static_cast<qint64>( limits_.rollingBackupCount );
        windowBytes
            = limits_.rollingMaxFileSize > std::numeric_limits<qint64>::max() / backupCount
                  ? std::numeric_limits<qint64>::max()
                  : limits_.rollingMaxFileSize * backupCount;
    }
    const auto exceedsBytes = windowBytes > 0 && fileSize_ > windowBytes;
    const auto exceedsLines = limits_.maxTotalLines > 0 && totalLines_ > limits_.maxTotalLines;

    if ( !exceedsBytes && !exceedsLines ) {
        return result;
    }

    LinesCount::UnderlyingType totalRemovedLines = 0;
    bool removedMaxLine = false;

    // Remove oldest segments (FIFO) until within limits. Preserve the last
    // segment only while it is still mutable; a full/spilled tail is closed and
    // can be trimmed even when it is the sole segment.
    while ( !segments_.empty() ) {
        if ( segments_.size() == 1
              && ( preserveTailDuringTrim_ || !needsNewSegment() ) ) {
            break;
        }
        const auto stillOverBytes = windowBytes > 0 && fileSize_ > windowBytes;
        const auto stillOverLines
            = limits_.maxTotalLines > 0 && totalLines_ > limits_.maxTotalLines;

        if ( !stillOverBytes && !stillOverLines ) {
            break;
        }

        auto& front = segments_.front();
        // A degraded spool must not use retention to hide its only RAM copy.
        // Admission will stop at the hard payload envelope instead.
        if ( persistenceFailure_ && !front.spilled ) {
            break;
        }
        const auto segmentLines = klogg::ssize( *front.lineOffsets );
        const auto segmentBytes = front.byteSize;

        // Segment-local maxima make eviction independent of the number of lines
        // in the segment. Recompute only across remaining segment summaries when
        // the removed segment could have supplied the global maximum.
        removedMaxLine = removedMaxLine || front.maxLineLength == maxLineLength_;

        // Remove the segment from the logical window immediately. A raw-line
        // reader may still hold a lease, in which case physical deletion waits
        // until its unlocked file read completes.
        retireSpilledSegment( front );
        if ( front.spilledFile ) {
            retiredLeases.push_back( front.spilledFile );
        }

        fileSize_ -= segmentBytes;
        if ( !front.spilled && !front.lineOffsets->empty() ) {
            pendingPersistenceBytes_ -= segmentBytes;
            --pendingPersistenceSegments_;
        }
        if ( firstResidentSegment_ > 0 ) {
            --firstResidentSegment_;
        }
        if ( front.memoryData ) {
            memoryBytes_ -= front.memoryData->size();
        }
        totalLines_ -= segmentLines;
        totalRemovedLines += static_cast<LinesCount::UnderlyingType>( segmentLines );

        result.trimmedLines = result.trimmedLines + LinesCount( static_cast<LinesCount::UnderlyingType>( segmentLines ) );
        result.trimmedBytes += segmentBytes;

        segments_.erase( segments_.begin() );
        prefixRevision_ = ++visibleRevision_;
    }

    // O(1) cumulative line count fixup: subtract removed lines from all remaining segments
    if ( totalRemovedLines > 0 ) {
        for ( auto& segment : segments_ ) {
            segment.cumulativeEndLine
                -= static_cast<qint64>( totalRemovedLines );
        }
    }

    // Only recompute maxLineLength if we removed a segment that held it. This
    // visits one integer per segment rather than every retained line.
    if ( removedMaxLine ) {
        maxLineLength_ = 0;
        for ( const auto& segment : segments_ ) {
            maxLineLength_ = qMax( maxLineLength_, segment.maxLineLength );
        }
    }

    if ( result.trimmedLines > 0_lcount ) {
        lastModified_ = QDateTime::currentDateTime();
        lastTrimResult_ = result;

        LOG_INFO << "CaptureStore trimmed " << result.trimmedLines.get() << " lines ("
                 << result.trimmedBytes << " bytes), remaining: " << totalLines_ << " lines, "
                 << fileSize_ << " bytes";
    }

    return result;
}

CaptureStore::TrimResult CaptureStore::lastTrimResult() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return lastTrimResult_;
}

void CaptureStore::clearTrimResult()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    lastTrimResult_ = {};
}

bool CaptureStore::bindOutputFile( const QString& outputPath, bool preserveExisting )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( outputPath.isEmpty() ) {
        rollingOutput_.close();
        rollingOutput_ = RollingFileManager();
        boundOutputFile_.clear();
        outputFailure_.reset();
        resetOutputFlushCounters();
        return true;
    }

    const auto outputDirectory = QFileInfo( outputPath ).absoluteDir();
    QDir().mkpath( outputDirectory.absolutePath() );
    const auto previousOutputFailure = outputFailure_;
    const auto hadCommittedBinding = !boundOutputFile_.isEmpty();
    std::optional<klogg::platform::FileIdentity> suspendedIdentity;
    bool published = false;
    const auto failBinding = [ this, previousOutputFailure, hadCommittedBinding,
                               &suspendedIdentity, &published ]( OutputFailure failure ) {
        if ( suspendedIdentity.has_value() ) {
            if ( !published
                 && restoreOutputAfterFailedReplacement( *suspendedIdentity ) ) {
                outputFailure_ = previousOutputFailure;
            }
            else {
                // Successful publication consumed the old destination. Never
                // reopen it, or leave its closed manager logically active.
                abandonOutputAfterFailedReplacement(
                    published ? failure : OutputFailure::Open );
            }
            return false;
        }
        // Candidate failure does not describe a separate, still-open committed
        // output. Preserve that binding's health and handle without reopening.
        outputFailure_ = hadCommittedBinding
                             ? previousOutputFailure
                             : std::optional<OutputFailure>{ failure };
        return false;
    };
    RollingFileManager candidateOutput( outputPath, limits_.rollingMaxFileSize,
                                        limits_.rollingBackupCount );

    try {
        if ( preserveExisting ) {
            if ( !candidateOutput.openExisting() ) {
                const auto stagedResult = klogg::stagedoutput::publishSibling(
                    outputPath, [ this ]( QIODevice* output ) {
                        return writeCaptureToDevice( output );
                    } );
                std::optional<klogg::platform::FileIdentity> publishedIdentity;
                switch ( stagedResult.result ) {
                case klogg::stagedoutput::Result::Published:
                    publishedIdentity = stagedResult.identity;
                    if ( !publishedIdentity.has_value() ) {
                        return failBinding( OutputFailure::Open );
                    }
                    break;
                case klogg::stagedoutput::Result::DestinationExists:
                    break;
                case klogg::stagedoutput::Result::WriteFailure:
                    return failBinding( OutputFailure::Write );
                case klogg::stagedoutput::Result::FlushFailure:
                    return failBinding( OutputFailure::Flush );
                case klogg::stagedoutput::Result::OpenFailure:
                case klogg::stagedoutput::Result::PublishFailure:
                    return failBinding( OutputFailure::Open );
                }
                candidateOutput = RollingFileManager(
                    outputPath, limits_.rollingMaxFileSize, limits_.rollingBackupCount );
                if ( !candidateOutput.openExisting( publishedIdentity ) ) {
                    return failBinding( OutputFailure::Open );
                }
            }
        }
        else {
            // Replay while the committed writer is still active. Suspend only
            // its matching identity, immediately before atomic publication.
            QSaveFile stagedOutput( outputPath );
            if ( !stagedOutput.open( QIODevice::WriteOnly ) ) {
                return failBinding( OutputFailure::Open );
            }
            if ( !writeCaptureToDevice( &stagedOutput ) ) {
                stagedOutput.cancelWriting();
                return failBinding( OutputFailure::Write );
            }
            const auto publishedIdentity = klogg::platform::fileIdentity( stagedOutput );
            if ( !publishedIdentity.has_value() ) {
                stagedOutput.cancelWriting();
                return failBinding( OutputFailure::Open );
            }
            if ( rollingOutput_.refersToPath( outputPath ) ) {
                suspendedIdentity = suspendOutputForReplacement( outputPath );
                if ( !suspendedIdentity.has_value() ) {
                    stagedOutput.cancelWriting();
                    abandonOutputAfterFailedReplacement( OutputFailure::Flush );
                    return false;
                }
            }
            if ( !stagedOutput.commit() ) {
                return failBinding( OutputFailure::Flush );
            }
            published = true;
            if ( !candidateOutput.openExisting( publishedIdentity ) ) {
                return failBinding( OutputFailure::Open );
            }
        }

        // An exact append boundary requires readable EOF, even for a writable
        // Restore destination. Guessing would either merge records or add a
        // blank line, so an unreadable destination fails closed.
        QFile tail( outputPath );
        if ( !tail.open( QIODevice::ReadOnly ) ) {
            return failBinding( OutputFailure::Open );
        }
        const bool needsSeparator
            = tail.size() > 0 && ( !tail.seek( tail.size() - 1 ) || tail.read( 1 ) != "\n" );
        rollingOutput_ = std::move( candidateOutput );
        outputNeedsSeparator_ = needsSeparator;
        boundOutputFile_ = outputPath;
        outputFailure_.reset();
        resetOutputFlushCounters();
        return true;
    }
    catch ( ... ) {
        return failBinding( published ? OutputFailure::Open : OutputFailure::Write );
    }
}

bool CaptureStore::adoptPublishedOutputFile( RollingFileManager output,
                                             const QString& outputPath,
                                             bool needsSeparator )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( outputPath.isEmpty() || !output.refersToPath( outputPath ) || !output.flush() ) {
        return false;
    }

    rollingOutput_ = std::move( output );
    outputNeedsSeparator_ = needsSeparator;
    boundOutputFile_ = outputPath;
    outputFailure_.reset();
    resetOutputFlushCounters();
    return true;
}

bool CaptureStore::ensureOutputFilePresent()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( boundOutputFile_.isEmpty() || !rollingOutput_.isValid()
         || !rollingOutput_.isDeletedOnDisk() ) {
        return true;
    }

    const auto outputPath = boundOutputFile_;
    // Release the unlinked/delete-pending handle before republishing so NTFS
    // frees the pathname for atomic sibling publication.
    rollingOutput_.close();
    rollingOutput_ = RollingFileManager();
    resetOutputFlushCounters();

    const auto failRecovery = [ this ]( OutputFailure failure ) {
        boundOutputFile_.clear();
        outputFailure_ = failure;
        return false;
    };

    try {
        auto recreated = klogg::stagedoutput::recreateMissingOutput(
            outputPath, limits_.rollingMaxFileSize, limits_.rollingBackupCount,
            [ this ]( QIODevice* output ) { return writeCaptureToDevice( output ); } );
        switch ( recreated.result ) {
        case klogg::stagedoutput::Result::Published:
            break;
        case klogg::stagedoutput::Result::WriteFailure:
            return failRecovery( OutputFailure::Write );
        case klogg::stagedoutput::Result::FlushFailure:
            return failRecovery( OutputFailure::Flush );
        case klogg::stagedoutput::Result::DestinationExists:
        case klogg::stagedoutput::Result::OpenFailure:
        case klogg::stagedoutput::Result::PublishFailure:
            return failRecovery( OutputFailure::Open );
        }
        if ( !adoptPublishedOutputFile( std::move( recreated.output ), outputPath,
                                        finalRecordUnterminated() ) ) {
            return failRecovery( OutputFailure::Open );
        }
        return true;
    }
    catch ( ... ) {
        return failRecovery( OutputFailure::Write );
    }
}

std::optional<klogg::platform::FileIdentity>
CaptureStore::suspendOutputForReplacement( const QString& outputPath )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    const auto identity = rollingOutput_.suspendForReplacement( outputPath );
    if ( identity.has_value() ) {
        resetOutputFlushCounters();
    }
    return identity;
}

bool CaptureStore::restoreOutputAfterFailedReplacement(
    const klogg::platform::FileIdentity& expectedIdentity )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( !rollingOutput_.openExisting( expectedIdentity ) ) {
        abandonOutputAfterFailedReplacement( OutputFailure::Open );
        return false;
    }
    outputFailure_.reset();
    resetOutputFlushCounters();
    return true;
}

void CaptureStore::abandonOutputAfterFailedReplacement( OutputFailure failure )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    rollingOutput_.close();
    rollingOutput_ = RollingFileManager();
    boundOutputFile_.clear();
    outputFailure_ = failure;
    resetOutputFlushCounters();
}

void CaptureStore::setLimits( Limits limits )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    limits_ = sanitizeLimits( std::move( limits ) );
    persistPending( 8, true, true );
    trimToLimits();
}

QString CaptureStore::boundOutputFile() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return boundOutputFile_;
}

bool CaptureStore::outputRefersToPath( const QString& path ) const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return rollingOutput_.refersToPath( path );
}

std::optional<CaptureStore::OutputFailure> CaptureStore::outputFailure() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return outputFailure_;
}

QString CaptureStore::captureId() const
{
    return captureId_;
}

QString CaptureStore::capturePath() const
{
    return capturePath_;
}

QString CaptureStore::rootPath() const
{
    return rootPath_;
}

QString CaptureStore::capturePathIdentity() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return capturePathState_->registryKey_;
}

void CaptureStore::deleteCaptureFiles()
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    flush();
    rollingOutput_.close();
    rollingOutput_ = RollingFileManager();
    // Bind delayed removal to the current cross-process generation before
    // taking the path mutex; every removal path follows gate -> mutex order.
    capturePathState_->requestDirectoryDeletion(
        capturePathActivationToken_ );
    persistBufferedSegmentsOnDestroy_ = false;
    partialLine_.clear();

    incarnation_ = nextCaptureIncarnation();
    auto retiredLeases = retireCaptureFiles();
    segments_.clear();
    prefixRevision_ = ++visibleRevision_;
    fileSize_ = 0;
    memoryBytes_ = 0;
    // A reused store starts an empty persistence queue, just as clear() and
    // loadFromDisk() do. Retaining the old cursor skips the successor's first
    // resident segments; old pending counts and backoff also belong to the
    // deleted generation, not to subsequently accepted data.
    pendingPersistenceBytes_ = 0;
    pendingPersistenceSegments_ = 0;
    firstResidentSegment_ = 0;
    persistenceFailure_.reset();
    nextSpillRetryMs_.reset();
    totalLines_ = 0;
    maxLineLength_ = 0;
    lastModified_ = QDateTime{};
}

SearchableLogData::RawLines CaptureStore::buildRawLines( LineNumber first, LinesCount number,
                                                         QTextCodec* codec,
                                                         const QRegularExpression& prefilterPattern ) const
{
    // Segment-based batch read: identify contiguous byte ranges per segment
    // under the lock, then bulk-copy directly into the output buffer.
    // This avoids per-line QByteArray allocations that dominate the old path.

    struct SegmentRead {
        QByteArray data;
        std::shared_ptr<SpilledSegmentFile> spilledFile;
        qint64 byteStart = 0;
        qint64 byteLength = 0;
        qint64 lineCount = 0;
    };

    LinesCount::UnderlyingType totalRequestedLines = 0;
    std::vector<SegmentRead> segmentReads;
    std::function<void()> beforeRawSnapshotCopyCallback;
    std::function<void()> beforeSpilledSegmentReadCallback;

    {
        const std::lock_guard<std::recursive_mutex> lock( mutex_ );
        beforeRawSnapshotCopyCallback
            = std::move( beforeRawSnapshotCopyCallbackForTesting_ );
        beforeSpilledSegmentReadCallback
            = std::move( beforeSpilledSegmentReadCallbackForTesting_ );
        const auto totalLines = lineCount();
        const auto availableLines = qMax<LineNumber::UnderlyingType>(
            0, totalLines.get() - qMin( first.get(), totalLines.get() ) );
        totalRequestedLines
            = qMin( number.get(), static_cast<LinesCount::UnderlyingType>( availableLines ) );

        if ( totalRequestedLines == 0 ) {
            SearchableLogData::RawLines rawLines;
            rawLines.trailingCrPolicy = SearchableLogData::RawLines::TrailingCrPolicy::Preserve;
            rawLines.startLine = first;
            return rawLines;
        }

        segmentReads.reserve( 4 );

        auto segIt = std::lower_bound(
            segments_.cbegin(), segments_.cend(), first.get(),
            []( const Segment& segment, qint64 value ) {
                return segment.cumulativeEndLine <= value;
            } );

        if ( segIt == segments_.cend() ) {
            SearchableLogData::RawLines rawLines;
            rawLines.trailingCrPolicy = SearchableLogData::RawLines::TrailingCrPolicy::Preserve;
            rawLines.startLine = first;
            return rawLines;
        }

        LinesCount::UnderlyingType linesRemaining = totalRequestedLines;
        auto currentLine = first;

        while ( linesRemaining > 0 && segIt != segments_.cend() ) {
            const auto segIdx
                = static_cast<size_t>( std::distance( segments_.cbegin(), segIt ) );
            const qint64 prevEndLine
                = segIdx == 0 ? 0LL : segments_[ segIdx - 1 ].cumulativeEndLine;

            const auto localStart = static_cast<int>( currentLine.get<qint64>() - prevEndLine );
            const auto linesInThisSegment
                = qMin( linesRemaining,
                        static_cast<LinesCount::UnderlyingType>(
                            klogg::ssize( *segIt->lineOffsets ) - localStart ) );

            if ( linesInThisSegment <= 0 || localStart < 0
                 || localStart >= klogg::ssize( *segIt->lineOffsets ) ) {
                break;
            }

            SegmentRead read;
            read.lineCount = static_cast<qint64>( linesInThisSegment );

            const auto byteStart
                = (*segIt->lineOffsets)[ static_cast<size_t>( localStart ) ];
            const auto lastLocalLine = localStart + static_cast<int>( linesInThisSegment ) - 1;

            qint64 byteLength;
            const auto nextLocalLine = static_cast<size_t>( lastLocalLine ) + 1U;
            if ( nextLocalLine < segIt->lineOffsets->size() ) {
                byteLength = (*segIt->lineOffsets)[ nextLocalLine ] - byteStart;
            } else {
                byteLength = segIt->byteSize - byteStart;
            }

            read.byteStart = byteStart;
            read.byteLength = byteLength;

            // Snapshot mutable memory while protected by mutex_. A shared_ptr
            // copy preserves only the QByteArray object's lifetime; append()
            // could still reallocate its backing storage after unlock.
            if ( segIt->memoryData ) {
                read.data = segIt->memoryData->mid(
                    type_safe::narrow_cast<int>( read.byteStart ),
                    type_safe::narrow_cast<int>( read.byteLength ) );
                // QByteArray::mid() may retain the source allocation when the
                // whole array is selected. Force a deep copy before mutex_ is
                // released so later append() calls cannot mutate this snapshot.
                read.data.detach();
            } else {
                // Spilled files are immutable. Copying the lease pins this exact
                // path across trim/clear/delete while slow file I/O runs unlocked.
                read.spilledFile = segIt->spilledFile;
            }

            segmentReads.push_back( std::move( read ) );

            linesRemaining -= linesInThisSegment;
            currentLine = currentLine + LinesCount( linesInThisSegment );
            ++segIt;
        }
    }
    // mutex released

    for ( auto& read : segmentReads ) {
        if ( !read.spilledFile ) {
            continue;
        }

        if ( beforeSpilledSegmentReadCallback ) {
            auto callback = std::move( beforeSpilledSegmentReadCallback );
            beforeSpilledSegmentReadCallback = {};
            callback();
        }

        if ( auto file = read.spilledFile->openForRead() ) {
            file->seek( read.byteStart );
            read.data = file->read( read.byteLength );
        }
    }

    const auto effectiveCodec = codec ? codec : QTextCodec::codecForName( "UTF-8" );
    const auto sourceEncodingParams = EncodingParameters( effectiveCodec );
    const auto canUseRawUtf8 = sourceEncodingParams.isUtf8Compatible;

    SearchableLogData::RawLines rawLines;
    rawLines.trailingCrPolicy = SearchableLogData::RawLines::TrailingCrPolicy::Preserve;
    rawLines.startLine = first;
    auto* utf8Codec = QTextCodec::codecForName( "UTF-8" );
    rawLines.textDecoder.decoder.reset( utf8Codec->makeDecoder() );
    rawLines.textDecoder.encodingParams = EncodingParameters( utf8Codec );
    rawLines.prefilterPattern = prefilterPattern;

    if ( canUseRawUtf8 ) {
        // Fast path: bulk copy from segments, derive endOfLines from \n scanning.
        // Segment data stores each line as content+\n, so scanning for \n gives
        // exact line boundaries without per-line allocation.
        qint64 totalBytes = 0;
        for ( const auto& read : segmentReads ) {
            totalBytes += read.data.size();
        }
        rawLines.buffer.reserve( static_cast<size_t>( totalBytes ) );
        rawLines.endOfLines.reserve( static_cast<size_t>( totalRequestedLines ) );

        for ( const auto& read : segmentReads ) {
            const auto outputStart = klogg::ssize( rawLines.buffer );

            if ( !read.data.isEmpty() ) {
                const auto* const sourceBegin = read.data.constData();
                const auto* const sourceEnd = sourceBegin + read.data.size();
                if ( beforeRawSnapshotCopyCallback ) {
                    auto callback = std::move( beforeRawSnapshotCopyCallback );
                    beforeRawSnapshotCopyCallback = {};
                    callback();
                }
                rawLines.buffer.insert( rawLines.buffer.end(), sourceBegin, sourceEnd );
            }

            // Scan for \n to compute endOfLines
            const auto* scanStart = rawLines.buffer.data() + outputStart;
            const auto scanLength = klogg::ssize( rawLines.buffer ) - outputStart;
            qint64 linesFound = 0;
            for ( qint64 pos = 0; pos < scanLength && linesFound < read.lineCount; ++pos ) {
                if ( scanStart[ pos ] == '\n' ) {
                    rawLines.endOfLines.push_back( outputStart + pos + 1 );
                    ++linesFound;
                }
            }

            // Handle unterminated last line
            if ( linesFound < read.lineCount ) {
                rawLines.buffer.push_back( '\n' );
                rawLines.endOfLines.push_back( klogg::ssize( rawLines.buffer ) );
            }
        }
    } else {
        // Slow path: codec conversion only. Shared RawLines decoding owns ANSI
        // interpretation followed by exactly one prefilter pass.
        for ( const auto& read : segmentReads ) {
            const auto& segmentData = read.data;

            qint64 lineStart = 0;
            for ( qint64 lineIdx = 0; lineIdx < read.lineCount; ++lineIdx ) {
                const auto remaining = segmentData.size() - static_cast<int>( lineStart );
                if ( remaining < 0
                     || ( remaining == 0 && segmentData.size() != read.byteLength ) ) {
                    break;
                }
                // A complete zero-byte suffix can still be a committed sealed row.
                const auto* nl = static_cast<const char*>(
                    std::memchr( segmentData.constData() + static_cast<int>( lineStart ), '\n',
                                 static_cast<size_t>( remaining ) ) );
                qint64 lineEnd;
                if ( nl ) {
                    lineEnd = nl - segmentData.constData();
                } else {
                    lineEnd = segmentData.size();
                }

                // Ingress already removed the framing CR. Any remaining CR is payload.
                const auto lineLength = lineEnd - lineStart;

                const auto utf8Line = segmentData.mid( static_cast<int>( lineStart ),
                                                       static_cast<int>( lineLength ) );
                const auto lineStr = effectiveCodec->toUnicode( utf8Line );
                const auto lineUtf8 = lineStr.toUtf8();
                rawLines.buffer.insert( rawLines.buffer.end(), lineUtf8.begin(), lineUtf8.end() );
                rawLines.buffer.push_back( '\n' );
                rawLines.endOfLines.push_back( klogg::ssize( rawLines.buffer ) );

                lineStart = lineEnd + 1;
            }
        }
    }

    return rawLines;
}

QString CaptureStore::lineAt( LineNumber line, QTextCodec* codec,
                              const QRegularExpression& prefilterPattern ) const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( line < 0_lnum || line >= lineCount() ) {
        return {};
    }

    const auto segmentIt
        = std::lower_bound( segments_.cbegin(), segments_.cend(), line.get(),
                            []( const Segment& segment, qint64 value ) {
                                return segment.cumulativeEndLine <= value;
                            } );
    if ( segmentIt == segments_.cend() ) {
        return {};
    }

    const auto segmentIndex = static_cast<size_t>( std::distance( segments_.cbegin(), segmentIt ) );
    const qint64 previousEndLine
        = segmentIndex == 0 ? 0LL : segments_[ segmentIndex - 1 ].cumulativeEndLine;
    const auto localLine = static_cast<int>( line.get<qint64>() - previousEndLine );

    const auto utf8Line = readSegmentLine( *segmentIt, localLine );
    return decodeUtf8Line( utf8Line, codec, prefilterPattern );
}

LineLength CaptureStore::lineLength( LineNumber line ) const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( line < 0_lnum || line >= lineCount() ) {
        return 0_length;
    }

    const auto segmentIt
        = std::lower_bound( segments_.cbegin(), segments_.cend(), line.get(),
                            []( const Segment& segment, qint64 value ) {
                                return segment.cumulativeEndLine <= value;
                            } );
    if ( segmentIt == segments_.cend() ) {
        return 0_length;
    }

    const auto segmentIndex = static_cast<size_t>( std::distance( segments_.cbegin(), segmentIt ) );
    const qint64 previousEndLine
        = segmentIndex == 0 ? 0LL : segments_[ segmentIndex - 1 ].cumulativeEndLine;
    const auto localLine = static_cast<int>( line.get<qint64>() - previousEndLine );
    if ( localLine < 0 || localLine >= klogg::isize( segmentIt->lineLengths ) ) {
        return 0_length;
    }
    return LineLength( segmentIt->lineLengths[ static_cast<size_t>( localLine ) ] );
}

LinesCount CaptureStore::lineCount() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return LinesCount( static_cast<LinesCount::UnderlyingType>( totalLines_ ) );
}

LineLength CaptureStore::maxLineLength() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return LineLength( maxLineLength_ );
}

CaptureStore::Stats CaptureStore::stats() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return Stats{ fileSize_, memoryBytes_, totalLines_, maxLineLength_, lastModified_ };
}

void CaptureStore::commitLines( AppendResult& appendResult )
{
    if ( appendResult.endOfLines.empty() ) {
        return;
    }

    size_t lineIndex = 0;
    qint64 rawLineStart = 0;
    const auto lineCount = appendResult.endOfLines.size();

    while ( lineIndex < lineCount ) {
        if ( beforeSegmentMutationForTesting_ ) {
            beforeSegmentMutationForTesting_();
        }
        const auto firstRecordBytes
            = appendResult.endOfLines[ lineIndex ] - rawLineStart
              - ( appendResult.finalRecordUnterminated && lineIndex + 1 == lineCount ? 1 : 0 );
        auto& segment = ensureActiveSegment( firstRecordBytes );
        if ( !segment.memoryData ) {
            segment.memoryData = std::make_shared<QByteArray>();
            reserveSegmentMemory( *segment.memoryData, limits_.segmentTargetBytes,
                                  limits_.memoryBudgetBytes );
        }

        const auto segmentRawStart = rawLineStart;
        const auto firstLineInSegment = lineIndex;
        auto segmentBytes = qint64{ 0 };
        auto segmentMaxLineLength = LineLength::UnderlyingType{ 0 };

        while ( lineIndex < lineCount ) {
            const auto lineEnd = appendResult.endOfLines[ lineIndex ];
            const auto lineBytes = lineEnd - rawLineStart;
            if ( lineIndex > firstLineInSegment
                 && ( segment.byteSize + segmentBytes + lineBytes > limits_.segmentTargetBytes
                      || segmentBytes + lineBytes
                             > segmentByteLimitForTesting_ - segment.byteSize ) ) {
                break;
            }

            if ( lineBytes <= 0 || lineBytes - 1 > std::numeric_limits<int>::max() ) {
                throw std::runtime_error( "Invalid append line length while committing capture batch" );
            }
            const auto visibleWidth = getUntabifiedLength( std::string_view(
                appendResult.rawUtf8Lines.constData() + rawLineStart,
                static_cast<size_t>( lineBytes - 1 ) ) );
            segmentMaxLineLength = qMax( segmentMaxLineLength, visibleWidth.get() );
            segmentBytes += lineBytes;
            rawLineStart = lineEnd;
            ++lineIndex;

            if ( segment.byteSize + segmentBytes >= limits_.segmentTargetBytes ) {
                break;
            }
        }

        const bool startsPendingSegment = segment.lineOffsets->empty();
        const auto segmentOffset = segment.memoryData->size();
        if ( segmentBytes < 0 || segmentBytes > std::numeric_limits<int>::max() ) {
            throw std::runtime_error( "Invalid segment byte count while committing capture batch" );
        }
        const bool sealsSegment = appendResult.finalRecordUnterminated && lineIndex == lineCount;
        const auto storedBytes = segmentBytes - ( sealsSegment ? 1 : 0 );
        // Every potentially allocating operation precedes payload/index publication.
        // Grow the indexes geometrically: reserve(required) on every append makes
        // single-line batches reallocate and copy the full history quadratically.
        const auto requiredIndexEntries
            = segment.lineOffsets->size() + lineIndex - firstLineInSegment;
        const auto reserveIndex = [ this, requiredIndexEntries ]( auto& index ) {
            if ( requiredIndexEntries <= index.capacity() ) {
                return;
            }
            constexpr size_t InitialIndexCapacity = 8u;
            const auto doubled = index.capacity() > std::numeric_limits<size_t>::max() / 2u
                                     ? std::numeric_limits<size_t>::max()
                                     : index.capacity() * 2u;
            index.reserve( std::max( requiredIndexEntries,
                                     std::max( InitialIndexCapacity, doubled ) ) );
            ++commitIndexReservationsForTesting_;
        };
        if ( segment.lineOffsetsPublished ) {
            segment.lineOffsets
                = std::make_shared<klogg::vector<qint64>>( *segment.lineOffsets );
            segment.lineOffsetsPublished = false;
        }
        reserveIndex( *segment.lineOffsets );
        reserveIndex( segment.lineLengths );
        const auto requiredPayloadBytes = type_safe::narrow_cast<int>( segmentOffset + storedBytes );
        if ( requiredPayloadBytes > segment.memoryData->capacity() ) {
            segment.memoryData->reserve( requiredPayloadBytes );
        }
        segment.memoryData->append( appendResult.rawUtf8Lines.constData() + segmentRawStart,
                                    type_safe::narrow_cast<int>( storedBytes ) );

        qint64 localRawStart = segmentRawStart;
        qint64 localOffset = segmentOffset;
        for ( auto metadataIndex = firstLineInSegment; metadataIndex < lineIndex;
              ++metadataIndex ) {
            const auto lineEnd = appendResult.endOfLines[ metadataIndex ];
            const auto lineBytes = lineEnd - localRawStart;
            if ( lineBytes <= 0 || lineBytes - 1 > std::numeric_limits<int>::max() ) {
                throw std::runtime_error( "Invalid metadata line length while committing capture batch" );
            }
            segment.lineOffsets->push_back( localOffset );
            segment.lineLengths.push_back( type_safe::narrow_cast<int>( lineBytes - 1 ) );
            localOffset += lineBytes;
            localRawStart = lineEnd;
        }

        const auto committedLines
            = static_cast<qint64>( lineIndex - firstLineInSegment );
        segment.byteSize = segment.memoryData->size();
        segment.spilled = false;
        segment.cumulativeEndLine += committedLines;

        segment.unterminated = sealsSegment;
        pendingPersistenceBytes_ += storedBytes;
        if ( startsPendingSegment ) {
            ++pendingPersistenceSegments_;
        }
        fileSize_ += storedBytes;
        memoryBytes_ += storedBytes;
        appendResult.committedBytes += storedBytes;
        appendResult.committedLines
            = appendResult.committedLines
              + LinesCount( static_cast<LinesCount::UnderlyingType>( committedLines ) );
        totalLines_ += committedLines;
        ++visibleRevision_;
        segment.maxLineLength = qMax( segment.maxLineLength, segmentMaxLineLength );
        maxLineLength_ = qMax( maxLineLength_, segment.maxLineLength );

    }
}

CaptureStore::ActiveCapturePath CaptureStore::activateCapturePathState()
{
    for ( int attempt = 0; attempt < CaptureActivationMaxAttempts; ++attempt ) {
        auto candidateState = CapturePathState::acquire( capturePath_ );
        if ( !candidateState ) {
            std::this_thread::sleep_for( CaptureActivationRetryDelay );
            continue;
        }
        auto activationResult = candidateState->activate();
        if ( activationResult ) {
            return { std::move( candidateState ),
                     std::move( activationResult->activationToken ),
                     std::move( activationResult->inheritedCaptureFiles ) };
        }
        // A competing cleanup is still tearing down the previous generation;
        // give it time to finalize before retrying against its successor.
        std::this_thread::sleep_for( CaptureActivationRetryDelay );
    }
    throw std::runtime_error( "Capture directory generation was removed" );
}

void CaptureStore::ensureCaptureDir( bool startsReplacement )
{
    if ( capturePathState_->isTerminallyRemoved() ) {
        if ( !startsReplacement ) {
            throw std::runtime_error( "Capture directory generation was removed" );
        }

        auto activePath = activateCapturePathState();
        auto previousState = std::move( capturePathState_ );
        auto previousActivationToken
            = std::move( capturePathActivationToken_ );
        capturePathState_ = std::move( activePath.state );
        capturePathActivationToken_
            = std::move( activePath.activationToken );
        inheritedCaptureFiles_
            = std::move( activePath.inheritedCaptureFiles );
        reservedSegmentIds_.clear();
        previousState->deactivate( previousActivationToken );
    }
    capturePathState_->ensureDirectory( startsReplacement );
}

bool CaptureStore::needsNewSegment( qint64 incomingBytes ) const
{
    return segments_.empty() || segments_.back().byteSize >= limits_.segmentTargetBytes
           || segments_.back().spilled || segments_.back().publicationPending
           || segments_.back().unterminated || !segments_.back().memoryData
           || segments_.back().byteSize > segmentByteLimitForTesting_ - incomingBytes;
}

void CaptureStore::ensureSegmentIdsAvailable( const AppendResult& appendResult,
                                              qint64 pendingPartialBytes )
{
    if ( capturePathState_->isTerminallyRemoved() ) {
        ensureCaptureDir();
    }

    auto requiredIds = qint64{ 0 };
    auto hasActiveSegment = !needsNewSegment();
    auto activeBytes = hasActiveSegment ? segments_.back().byteSize : qint64{ 0 };

    const auto consumeLine = [ & ]( qint64 lineBytes ) {
        if ( hasActiveSegment && activeBytes > segmentByteLimitForTesting_ - lineBytes ) {
            hasActiveSegment = false;
        }
        if ( !hasActiveSegment ) {
            ++requiredIds;
            hasActiveSegment = true;
            activeBytes = 0;
        }
        activeBytes = lineBytes > std::numeric_limits<qint64>::max() - activeBytes
                          ? std::numeric_limits<qint64>::max()
                          : activeBytes + lineBytes;
        if ( activeBytes >= limits_.segmentTargetBytes ) {
            hasActiveSegment = false;
        }
    };

    qint64 previousLineEnd = 0;
    for ( const auto lineEnd : appendResult.endOfLines ) {
        const bool finalRecord
            = appendResult.finalRecordUnterminated && lineEnd == appendResult.endOfLines.back();
        consumeLine( lineEnd - previousLineEnd - ( finalRecord ? 1 : 0 ) );
        previousLineEnd = lineEnd;
    }
    if ( pendingPartialBytes > 0 ) {
        consumeLine( pendingPartialBytes );
    }

    const auto alreadyReserved = static_cast<qint64>( reservedSegmentIds_.size() );
    if ( requiredIds > alreadyReserved ) {
        const auto additionalIds = capturePathState_->reserveSegmentIds(
            requiredIds - alreadyReserved );
        reservedSegmentIds_.insert( reservedSegmentIds_.end(), additionalIds.cbegin(),
                                    additionalIds.cend() );
    }
}

qint64 CaptureStore::takeNextSegmentId()
{
    if ( reservedSegmentIds_.empty() ) {
        const auto ids = capturePathState_->reserveSegmentIds( 1 );
        reservedSegmentIds_.insert( reservedSegmentIds_.end(), ids.cbegin(), ids.cend() );
    }

    const auto segmentId = reservedSegmentIds_.front();
    reservedSegmentIds_.pop_front();
    return segmentId;
}

CaptureStore::Segment& CaptureStore::ensureActiveSegment( qint64 incomingBytes )
{
    if ( needsNewSegment( incomingBytes ) ) {
        // Starting a replacement generation cancels any delayed directory
        // removal from deleteCaptureFiles() before a pinned reader can finish.
        ensureCaptureDir();
        const auto prevCumulative
            = segments_.empty() ? 0LL : segments_.back().cumulativeEndLine;
        Segment segment;
        segment.id = takeNextSegmentId();
        segment.filePath = QDir( capturePath_ ).filePath( makeSegmentFileName( segment.id ) );
        segment.memoryData = std::make_shared<QByteArray>();
        reserveSegmentMemory( *segment.memoryData, limits_.segmentTargetBytes,
                              limits_.memoryBudgetBytes );
        segment.cumulativeEndLine = prevCumulative;
        segments_.push_back( std::move( segment ) );
    }

    return segments_.back();
}

void CaptureStore::rebuildCumulativeLineCounts( bool onlyLast )
{
    if ( onlyLast && !segments_.empty() ) {
        // O(1) fast path: only update the active (last) segment.
        // commitLine() tracks memoryBytes_ incrementally, so we only need to
        // fix up cumulativeEndLine for the last segment.
        auto& last = segments_.back();
        const qint64 prevEnd = segments_.size() > 1
                                   ? segments_[ segments_.size() - 2 ].cumulativeEndLine
                                   : 0;
        last.cumulativeEndLine = prevEnd + klogg::ssize( *last.lineOffsets );
        return;
    }

    // Full rebuild -- used after loadFromDisk(), clear(), etc.
    firstResidentSegment_ = segments_.size();
    for ( size_t index = 0; index < segments_.size(); ++index ) {
        if ( segments_[ index ].memoryData ) {
            firstResidentSegment_ = index;
            break;
        }
    }
    qint64 cumulative = 0;
    memoryBytes_ = 0;
    maxLineLength_ = 0;
    for ( auto& segment : segments_ ) {
        cumulative += klogg::ssize( *segment.lineOffsets );
        segment.cumulativeEndLine = cumulative;
        maxLineLength_ = qMax( maxLineLength_, segment.maxLineLength );
        if ( segment.memoryData ) {
            memoryBytes_ += segment.memoryData->size();
        }
    }
}

void CaptureStore::enforceMemoryBudget()
{
    if ( memoryBytes_ > limits_.memoryBudgetBytes ) {
        persistPending( 8, false, true );
    }
}

bool CaptureStore::scanSegment( Segment& segment )
{
    auto spilledFile = spilledFileLease( segment.filePath );
    if ( !spilledFile || spilledFile->isRetired() ) {
        return false;
    }

    auto file = spilledFile->openForRead();
    if ( !file ) {
        return false;
    }

    segment.spilledFile = std::move( spilledFile );
    segment.byteSize = file->size();
    segment.spilled = true;
    lastModified_ = file->fileTime( QFileDevice::FileModificationTime );

    qint64 offset = 0;
    if ( segment.byteSize == 0 ) {
        segment.lineOffsets->push_back( 0 );
        segment.lineLengths.push_back( 0 );
        segment.unterminated = true;
    }
    while ( !file->atEnd() ) {
        const auto lineBytes = file->readLine();
        if ( lineBytes.isEmpty() ) {
            break;
        }
        segment.unterminated = !lineBytes.endsWith( '\n' );
        // Native segment files contain already-normalized committed payload.
        const auto lineLength = lineBytes.endsWith( '\n' ) ? lineBytes.size() - 1 : lineBytes.size();
        segment.lineOffsets->push_back( offset );
        segment.lineLengths.push_back( type_safe::narrow_cast<int>( lineLength ) );
        const auto visibleWidth = getUntabifiedLength( std::string_view(
            lineBytes.constData(), static_cast<size_t>( lineLength ) ) );
        segment.maxLineLength = qMax( segment.maxLineLength, visibleWidth.get() );
        fileSize_ += lineBytes.size();
        offset += lineBytes.size();
    }
    totalLines_ += klogg::ssize( *segment.lineOffsets );
    return true;
}

bool CaptureStore::spillSegmentToDisk( Segment& segment )
{
    if ( segment.spilled || !segment.memoryData ) {
        return true;
    }
    if ( segment.lineOffsets->empty() ) {
        return true;
    }

    ++spillAttemptsForTesting_;
    bool hasInjectedFailure = false;
    PersistenceFailure injectedFailure = PersistenceFailure::Directory;
    if ( spillFailureForTesting_ ) {
        const auto requestedFailure = spillFailureForTesting_();
        if ( requestedFailure.has_value() ) {
            hasInjectedFailure = true;
            injectedFailure = *requestedFailure;
        }
    }
    const auto injects = [ hasInjectedFailure, injectedFailure ]( PersistenceFailure failure ) {
        return hasInjectedFailure && injectedFailure == failure;
    };
    try {
        ensureCaptureDir();
    } catch ( const std::exception& error ) {
        LOG_WARNING << "Failed to prepare capture spill directory " << capturePath_ << ": "
                    << error.what();
        persistenceFailure_ = PersistenceFailure::Directory;
        return false;
    }
    capturePathState_->retryRetiredFilesAndReleaseRegistry();
    CapturePathGate gate( capturePathState_->gatePath() );
    if ( !gate.lock() ) {
        LOG_WARNING << "Failed to acquire capture spill gate for " << capturePath_;
        persistenceFailure_ = PersistenceFailure::Gate;
        return false;
    }
    const std::lock_guard<std::recursive_mutex> pathLock( capturePathState_->mutex_ );
    try {
        ensureCaptureDir();
    } catch ( const std::exception& error ) {
        LOG_WARNING << "Failed to validate capture spill directory " << capturePath_ << ": "
                    << error.what();
        persistenceFailure_ = PersistenceFailure::Directory;
        return false;
    }

    const auto finishPublication = [ & ] {
        if ( afterSpillPublishForTesting_ ) {
            afterSpillPublishForTesting_();
        }
        // Resume only the originally published identity. Re-registering the
        // current path could adopt a replacement and discard the only RAM copy.
        auto lease = capturePathState_->leaseForCreatedFile( segment.filePath );
        if ( !lease ) {
            persistenceFailure_ = PersistenceFailure::Publish;
            return false;
        }
        segment.spilledFile = std::move( lease );
        segment.spilled = true;
        segment.publicationPending = false;
        pendingPersistenceBytes_ -= segment.byteSize;
        --pendingPersistenceSegments_;
        return true;
    };
    if ( segment.publicationPending ) {
        return finishPublication();
    }

    QString temporaryPath;
    auto temporaryFile = injects( PersistenceFailure::TemporaryCreate )
                             ? std::unique_ptr<QFile>{}
                             : capturePathState_->directory_.createTemporaryFile( temporaryPath );
    if ( !temporaryFile ) {
        LOG_WARNING << "Failed to create temporary capture segment in " << capturePath_;
        persistenceFailure_ = PersistenceFailure::TemporaryCreate;
        return false;
    }
    capturePathState_->registerCreatedFile( temporaryPath );

    const auto expectedBytes
        = static_cast<qint64>( segment.memoryData->size() );
    qint64 writtenBytes = 0;
    if ( failNextSegmentWriteForTesting_ || injects( PersistenceFailure::Write ) ) {
        failNextSegmentWriteForTesting_ = false;
        const auto partialBytes = qMax<qint64>( 0, expectedBytes - 1 );
        writtenBytes = temporaryFile->write( segment.memoryData->constData(), partialBytes );
    }
    else {
        while ( writtenBytes < expectedBytes ) {
            const auto written = temporaryFile->write(
                segment.memoryData->constData() + writtenBytes, expectedBytes - writtenBytes );
            if ( written <= 0 ) {
                break;
            }
            writtenBytes += written;
        }
    }

    const auto flushed = temporaryFile->flush();
    const auto writeSucceeded
        = writtenBytes == expectedBytes && flushed && !injects( PersistenceFailure::Flush );
    if ( !writeSucceeded ) {
        persistenceFailure_
            = writtenBytes != expectedBytes ? PersistenceFailure::Write : PersistenceFailure::Flush;
    }
    temporaryFile->close();
    temporaryFile.reset();
    if ( !writeSucceeded ) {
        LOG_WARNING << "Failed to write temporary capture segment " << temporaryPath;
        capturePathState_->retireFile( temporaryPath );
        capturePathState_->retryRetiredFilesAndReleaseRegistryGateHeld();
        if ( capturePathState_->hasRetryableMaintenance() ) {
            capturePathState_->scheduleRetry();
        }
        return false;
    }

    int publishAttempts = 0;
    while ( true ) {
        const auto publishResult = injects( PersistenceFailure::Publish ) || ++publishAttempts > 16
                                       ? SecureCaptureDirectory::PublishResult::Error
                                       : capturePathState_->directory_.publishTemporaryFile(
                                             temporaryPath, directChildName( segment.filePath ) );
        if ( publishResult == SecureCaptureDirectory::PublishResult::Success ) {
            segment.publicationPending = true;
            break;
        }
        if ( publishResult == SecureCaptureDirectory::PublishResult::AlreadyExists ) {
            capturePathState_->observeSegmentId( segment.id );
            segment.id = takeNextSegmentId();
            segment.filePath
                = QDir( capturePath_ ).filePath( makeSegmentFileName( segment.id ) );
            continue;
        }

        persistenceFailure_ = PersistenceFailure::Publish;
        LOG_WARNING << "Failed to publish capture segment " << segment.filePath;
        capturePathState_->retireFile( temporaryPath );
        capturePathState_->retryRetiredFilesAndReleaseRegistryGateHeld();
        if ( capturePathState_->hasRetryableMaintenance() ) {
            capturePathState_->scheduleRetry();
        }
        return false;
    }

    capturePathState_->transferCreatedFile(
        temporaryPath, directChildName( segment.filePath ) );
    return finishPublication();
}

void CaptureStore::persistBufferedSegments()
{
    const auto result = persistPending( std::numeric_limits<int>::max(), true, false );
    if ( !result.complete() ) {
        LOG_ERROR << "Capture destruction left unpersisted bytes=" << result.pendingBytes
                  << " partial=" << result.pendingPartialBytes;
    }
}

QByteArray CaptureStore::readSegmentLine( const Segment& segment, int localLine ) const
{
    if ( localLine < 0 || localLine >= klogg::isize( *segment.lineOffsets ) ) {
        return {};
    }

    if ( segment.memoryData ) {
        const auto lineOffset = (*segment.lineOffsets)[ static_cast<size_t>( localLine ) ];
        const auto lineLength = segment.lineLengths[ static_cast<size_t>( localLine ) ];
        return segment.memoryData->mid( type_safe::narrow_cast<int>( lineOffset ), lineLength );
    }

    std::unique_ptr<QFile> file;
    if ( segment.spilledFile ) {
        file = segment.spilledFile->openForRead();
    } else {
        file = std::make_unique<QFile>( segment.filePath );
        if ( !file->open( QIODevice::ReadOnly ) ) {
            file.reset();
        }
    }
    if ( !file ) {
        return {};
    }
    const auto lineOffset = (*segment.lineOffsets)[ static_cast<size_t>( localLine ) ];
    const auto lineLength = segment.lineLengths[ static_cast<size_t>( localLine ) ];
    file->seek( lineOffset );
    return file->read( lineLength );
}

bool CaptureStore::finalRecordUnterminated() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return !segments_.empty() && segments_.back().unterminated;
}

bool CaptureStore::writeCaptureToDevice( QIODevice* device )
{
    if ( !device ) {
        return false;
    }
    if ( failNextOutputReplayWriteForTesting_ ) {
        failNextOutputReplayWriteForTesting_ = false;
        device->write( "partial", 7 );
        return false;
    }
    const auto saved = snapshot();
    Snapshot::Cursor cursor;
    while ( true ) {
        const auto chunk = saved.readChunk( cursor );
        if ( chunk.readFailed ) {
            return false;
        }
        qint64 offset = 0;
        while ( offset < chunk.bytes.size() ) {
            const auto written
                = device->write( chunk.bytes.constData() + offset, chunk.bytes.size() - offset );
            if ( written <= 0 ) {
                return false;
            }
            offset += written;
        }
        if ( chunk.complete ) {
            return true;
        }
    }
}

void CaptureStore::appendOutputBytes( const QByteArray& bytes, int lineCount )
{
    if ( !rollingOutput_.isValid() ) {
        return;
    }

    if ( outputNeedsSeparator_ && ( !bytes.isEmpty() || lineCount > 0 ) ) {
        outputNeedsSeparator_ = false;
        appendOutputBytes( QByteArrayLiteral( "\n" ), 0 );
        if ( !rollingOutput_.isValid() ) {
            return;
        }
    }
    const auto written
        = outputWriteForTesting_ ? outputWriteForTesting_( bytes ) : rollingOutput_.write( bytes );
    outputWrittenBytes_ += qMax<qint64>( 0, written );
    if ( written == bytes.size() && !bytes.isEmpty() ) {
        outputNeedsSeparator_ = !bytes.endsWith( '\n' );
    }
    if ( written != bytes.size() ) {
        LOG_WARNING << "Rolling output file write was incomplete, unbinding: " << boundOutputFile_;
        rollingOutput_.close();
        rollingOutput_ = RollingFileManager();
        boundOutputFile_.clear();
        outputFailure_ = OutputFailure::Write;
        return;
    }

    // write() now writes the whole batch across rotations and reports whether it
    // rotated. The previous size-before/after heuristic missed rotations that
    // left the new file at least as large as the old one (e.g. a single write
    // that fills, rotates and writes a large remainder from an empty file),
    // skipping the in-memory window trim on the single-line commit path.
    if ( rollingOutput_.rotated() ) {
        trimToWindowSize();
    }

    unflushedOutputBytes_ += written;
    unflushedOutputLines_ += lineCount;
    flushOutputIfNeeded();
}

void CaptureStore::flushOutputIfNeeded()
{
    if ( !rollingOutput_.isValid() || unflushedOutputBytes_ == 0 ) {
        return;
    }

    if ( unflushedOutputBytes_ >= OutputFlushBytesThreshold
         || unflushedOutputLines_ >= OutputFlushLinesThreshold ) {
        if ( !rollingOutput_.flush() ) {
            LOG_WARNING << "Rolling output file flush failed, unbinding: "
                        << boundOutputFile_;
            rollingOutput_.close();
            rollingOutput_ = RollingFileManager();
            boundOutputFile_.clear();
            outputFailure_ = OutputFailure::Flush;
            resetOutputFlushCounters();
            return;
        }
        resetOutputFlushCounters();
    }
}

void CaptureStore::resetOutputFlushCounters()
{
    unflushedOutputBytes_ = 0;
    unflushedOutputLines_ = 0;
}

void CaptureStore::trimToWindowSize()
{
    // Called when the rolling file rotates. Trim in-memory segments to match the window.
    // trimToLimits() already checks whether any limits are configured and
    // acquires the (recursive) mutex — safe because the caller chain
    // (appendOutputBytes → commitLines → appendUtf8) already holds it.
    trimToLimits();
}

qint64 CaptureStore::spillNowMs() const
{
    if ( spillClockForTesting_ ) {
        return spillClockForTesting_();
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() )
        .count();
}

CaptureStore::PersistenceResult CaptureStore::persistenceState() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    PersistenceResult result;
    result.failure = persistenceFailure_;
    if ( nextSpillRetryMs_ ) {
        result.retryAfterMs = qMax<qint64>( 0, *nextSpillRetryMs_ - spillNowMs() );
    }
    result.pendingPartialBytes = partialLine_.size();
    result.pendingBytes = pendingPersistenceBytes_;
    result.pendingSegments = pendingPersistenceSegments_;
    result.retryableSegments = pendingPersistenceSegments_;
    const auto hasMutableResidentTail
        = !segments_.empty() && segments_.back().memoryData
          && !needsNewSegment();
    if ( hasMutableResidentTail && !persistenceFailure_.has_value()
         && result.retryableSegments > 0 ) {
        --result.retryableSegments;
    }
    return result;
}

CaptureStore::PersistenceResult CaptureStore::persistPending( int maxSegments, bool force,
                                                              bool toBudget )
{
    const auto now = spillNowMs();
    if ( !force && nextSpillRetryMs_ && now < *nextSpillRetryMs_ ) {
        return persistenceState();
    }
    auto remaining = qMax( 0, maxSegments );
    bool attempted = false;
    bool failed = false;
    while ( firstResidentSegment_ < segments_.size() ) {
        if ( remaining <= 0 || ( toBudget && memoryBytes_ <= limits_.memoryBudgetBytes ) ) {
            break;
        }
        const auto isMutableTail
            = firstResidentSegment_ + 1u == segments_.size()
              && !needsNewSegment();
        if ( isMutableTail && !force && !toBudget
             && !persistenceFailure_.has_value() ) {
            // Quiet-time retry persists sealed work, not the appendable tail.
            // Spilling that tail after every sparse append would create one
            // capture file per chunk. Memory pressure and close persistence
            // still force it, and a failed pressure spill remains retryable.
            break;
        }
        ++persistenceVisitsForTesting_;
        auto& segment = segments_[ firstResidentSegment_ ];
        if ( !segment.memoryData ) {
            ++firstResidentSegment_;
            continue;
        }
        if ( !segment.spilled ) {
            --remaining;
            attempted = true;
            try {
                failed = !spillSegmentToDisk( segment );
            } catch ( const std::exception& error ) {
                LOG_ERROR << "Capture persistence exception: " << error.what();
                persistenceFailure_ = PersistenceFailure::Unexpected;
                failed = true;
            } catch ( ... ) {
                LOG_ERROR << "Capture persistence unknown exception";
                persistenceFailure_ = PersistenceFailure::Unexpected;
                failed = true;
            }
            if ( failed ) {
                nextSpillRetryMs_ = now + SpillThrottleMs;
                break; // Never hammer the same failed storage path in a batch.
            }
        }
        memoryBytes_ -= segment.memoryData->size();
        segment.memoryData.reset();
        ++firstResidentSegment_;
    }
    if ( attempted && !failed ) {
        persistenceFailure_.reset();
        nextSpillRetryMs_.reset();
    }
    return persistenceState();
}

CaptureStore::PersistenceResult CaptureStore::persistCapture( int maxSegments )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return persistPending( maxSegments, true, false );
}

CaptureStore::PersistenceResult CaptureStore::retryPersistence( int maxSegments )
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    return persistPending( maxSegments, false, false );
}

CaptureStore::Snapshot CaptureStore::snapshot() const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    Snapshot result;
    result.incarnation_ = incarnation_;
    result.visibleRevision_ = visibleRevision_;
    result.prefixRevision_ = prefixRevision_;
    result.lineCount_ = LinesCount( static_cast<uint64_t>( totalLines_ ) );
    result.byteSize_ = fileSize_;
    result.parts_.reserve( segments_.size() );
    for ( const auto& segment : segments_ ) {
        if ( segment.lineOffsets->empty() ) {
            continue;
        }
        Snapshot::Part part;
        part.lineOffsets = segment.lineOffsets;
        segment.lineOffsetsPublished = true;
        part.segmentId = static_cast<uint64_t>( segment.id );
        part.endLine = static_cast<uint64_t>( segment.cumulativeEndLine );
        part.bytes = segment.byteSize;
        part.unterminated = segment.unterminated;
        if ( segment.memoryData ) {
            // Copy the QByteArray value, not its mutable shared_ptr owner.
            // Qt COW pins immutable payload; future appends detach under mutex_.
            part.memory = *segment.memoryData;
        }
        else {
            part.file = segment.spilledFile;
        }
        result.parts_.push_back( std::move( part ) );
    }
    return result;
}

OptionalLineNumber CaptureStore::rowForIdentity( const klogg::LogRowId& identity ) const
{
    const std::lock_guard<std::recursive_mutex> lock( mutex_ );
    if ( identity.origin != klogg::LogRowId::Origin::Capture
         || identity.incarnation != incarnation_ ) {
        return {};
    }
    const auto segment = std::lower_bound(
        segments_.cbegin(), segments_.cend(), identity.member,
        []( const Segment& part, uint64_t segmentId ) {
            return static_cast<uint64_t>( part.id ) < segmentId;
        } );
    if ( segment == segments_.cend() || static_cast<uint64_t>( segment->id ) != identity.member
         || identity.row >= segment->lineOffsets->size() ) {
        return {};
    }
    return LineNumber( static_cast<uint64_t>( segment->cumulativeEndLine )
                       - segment->lineOffsets->size() + identity.row );
}

klogg::SnapshotRow CaptureStore::Snapshot::row( LineNumber index ) const
{
    if ( index.get() >= lineCount_.get() ) {
        throw klogg::SnapshotError( "Capture row is outside the snapshot" );
    }
    const auto part = std::lower_bound(
        parts_.cbegin(), parts_.cend(), index.get(),
        []( const Part& candidate, uint64_t line ) { return candidate.endLine <= line; } );
    const auto localRow = index.get() - ( part->endLine - part->lineOffsets->size() );
    return { { klogg::LogRowId::Origin::Capture, incarnation_, part->segmentId, localRow },
             LineNumber{ index.get() + 1 }, true, false };
}

uint64_t CaptureStore::Snapshot::sourceBytesForLine( LineNumber index ) const
{
    if ( index >= lineCount_ ) throw klogg::SnapshotError( "Capture row is outside the snapshot" );
    const auto part = std::lower_bound(
        parts_.cbegin(), parts_.cend(), index.get(),
        []( const Part& candidate, uint64_t line ) { return candidate.endLine <= line; } );
    const auto& offsets = *part->lineOffsets;
    const auto local = static_cast<size_t>( index.get() - ( part->endLine - offsets.size() ) );
    const auto start = offsets[ local ];
    const auto end = local + 1 < offsets.size() ? offsets[ local + 1 ] : part->bytes;
    if ( start < 0 || end < start || end > part->bytes )
        throw klogg::SnapshotError( "Capture snapshot has invalid byte offsets" );
    return static_cast<uint64_t>( end - start );
}

OptionalLineNumber
CaptureStore::Snapshot::rowForIdentity( const klogg::LogRowId& identity ) const
{
    if ( identity.origin != klogg::LogRowId::Origin::Capture
         || identity.incarnation != incarnation_ ) {
        return {};
    }
    const auto part = std::lower_bound(
        parts_.cbegin(), parts_.cend(), identity.member,
        []( const Part& candidate, uint64_t segmentId ) { return candidate.segmentId < segmentId; } );
    if ( part == parts_.cend() || part->segmentId != identity.member
         || identity.row >= part->lineOffsets->size() ) {
        return {};
    }
    return LineNumber( part->endLine - part->lineOffsets->size() + identity.row );
}

bool CaptureStore::Snapshot::isAppendOf( const Snapshot& previous ) const
{
    // A committed record is immutable, including an unterminated sealed record.
    // Every non-append membership change advances prefixRevision_ under the same
    // store lock as publication. This proves ancestry without scanning history.
    return incarnation_ != 0 && incarnation_ == previous.incarnation_
           && prefixRevision_ == previous.prefixRevision_
           && visibleRevision_ >= previous.visibleRevision_
           && lineCount_ >= previous.lineCount_;
}

SearchableLogData::RawLines CaptureStore::Snapshot::readRawLines( LineNumber first,
                                                                 LinesCount count ) const
{
    if ( first.get() > lineCount_.get() || count.get() > lineCount_.get() - first.get() ) {
        throw klogg::SnapshotError( "Capture range is outside the snapshot" );
    }
    try {
        SearchableLogData::RawLines result;
        result.trailingCrPolicy = SearchableLogData::RawLines::TrailingCrPolicy::Preserve;
        result.startLine = first;
        result.endOfLines.reserve( static_cast<size_t>( count.get() ) );
        auto part = std::lower_bound(
            parts_.cbegin(), parts_.cend(), first.get(),
            []( const Part& candidate, uint64_t line ) { return candidate.endLine <= line; } );
        auto current = first.get();
        auto remaining = count.get();
        while ( remaining > 0 ) {
            const auto& offsets = *part->lineOffsets;
            const auto local = static_cast<size_t>( current - ( part->endLine - offsets.size() ) );
            const auto rows = static_cast<size_t>( std::min<uint64_t>( remaining, offsets.size() - local ) );
            const auto next = local + rows;
            const auto start = offsets[ local ];
            const auto end = next < offsets.size() ? offsets[ next ] : part->bytes;
            const auto outputStart = klogg::ssize( result.buffer );
            if ( start < 0 || end < start || end > part->bytes ) {
                throw klogg::SnapshotError( "Capture snapshot has invalid byte offsets" );
            }

            // The native shared index gives direct random-row access. Never scan
            // or copy the rest of a large segment to retrieve a small row.
            std::unique_ptr<QFile> file;
            if ( part->file ) {
                file = part->file->openForRead();
                if ( !file || !file->seek( start ) ) {
                    throw klogg::SnapshotError( "Capture snapshot file is unavailable" );
                }
            }
            else if ( end > part->memory.size() ) {
                throw klogg::SnapshotError( "Capture snapshot resident bytes are truncated" );
            }
            for ( auto offset = start; offset < end; ) {
                const auto bytes = std::min<qint64>( end - offset, 64LL * 1024 );
                if ( file ) {
                    const auto chunk = file->read( bytes );
                    if ( chunk.size() != bytes ) {
                        throw klogg::SnapshotError( "Capture snapshot file read failed" );
                    }
                    result.buffer.insert( result.buffer.end(), chunk.constData(),
                                          chunk.constData() + chunk.size() );
                }
                else {
                    const auto begin = part->memory.constData() + offset;
                    result.buffer.insert( result.buffer.end(), begin, begin + bytes );
                }
                offset += bytes;
            }
            // Stored sealed records have no LF, including an empty final record.
            // Explicit row metadata, not scanning bytes, preserves that membership.
            if ( next == offsets.size() && part->unterminated ) {
                result.buffer.push_back( '\n' );
            }
            for ( auto rowIndex = local; rowIndex < next; ++rowIndex ) {
                const auto rowEnd = rowIndex + 1 < offsets.size()
                                        ? offsets[ rowIndex + 1 ]
                                        : part->bytes + ( part->unterminated ? 1 : 0 );
                result.endOfLines.push_back( outputStart + rowEnd - start );
            }
            current += rows;
            remaining -= rows;
            ++part;
        }
        return result;
    }
    catch ( const std::bad_alloc& ) {
        throw klogg::SnapshotError( "Not enough memory to read capture snapshot" );
    }
    catch ( const std::length_error& ) {
        throw klogg::SnapshotError( "Capture snapshot range exceeds buffer capacity" );
    }
}

CaptureStore::Snapshot::Chunk CaptureStore::Snapshot::readChunk( Cursor& cursor,
                                                                 int maxBytes ) const
{
    Chunk result;
    if ( maxBytes <= 0 || cursor.part > parts_.size() || cursor.offset < 0 ) {
        result.readFailed = true;
        return result;
    }
    maxBytes = qMin( maxBytes, 64 * 1024 );
    result.bytes.reserve( maxBytes );
    while ( cursor.part < parts_.size() && result.bytes.size() < maxBytes ) {
        if ( cursor.separatorPending ) {
            result.bytes.append( '\n' );
            cursor.separatorPending = false;
            if ( result.bytes.size() == maxBytes ) {
                break;
            }
        }
        const auto& part = parts_[ cursor.part ];
        const auto count
            = qMin<qint64>( maxBytes - result.bytes.size(), part.bytes - cursor.offset );
        if ( count < 0 ) {
            result.readFailed = true;
            return result;
        }
        if ( count > 0 ) {
            QByteArray bytes;
            if ( part.file ) {
                const auto file = part.file->openForRead();
                if ( !file || !file->seek( cursor.offset ) ) {
                    result.readFailed = true;
                    return result;
                }
                bytes = file->read( count );
            }
            else {
                bytes = part.memory.mid( type_safe::narrow_cast<int>( cursor.offset ),
                                         type_safe::narrow_cast<int>( count ) );
            }
            if ( bytes.size() != count ) {
                result.readFailed = true;
                return result;
            }
            result.bytes.append( bytes );
            cursor.offset += count;
        }
        if ( cursor.offset == part.bytes ) {
            ++cursor.part;
            cursor.offset = 0;
            cursor.separatorPending = part.unterminated && cursor.part < parts_.size();
        }
    }
    result.complete = cursor.part == parts_.size();
    return result;
}
