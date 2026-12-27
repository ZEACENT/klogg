/*
 * Copyright (C) 2026 ZEACENT and other contributors
 *
 * This file is part of klogg.
 *
 * klogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include <catch2/catch.hpp>

#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QHostAddress>
#include <QLockFile>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "adbserversupervisor.h"
#include "livestate.h"
#include "platform/platform_files.h"

namespace {

using namespace std::chrono_literals;
using klogg::livecapture::Generation;
using klogg::livecapture::InfrastructureOwnership;
using klogg::livecapture::InfrastructureStatus;
using klogg::livecapture::LiveSourceError;
using namespace klogg::livecapture::adb;

constexpr Generation FirstGeneration = 101u;
constexpr Generation SecondGeneration = 102u;
constexpr std::uint32_t SupportedAdbProtocolVersion = 0x29u;
constexpr auto BundledAdbPath = "/opt/klogg/libexec/android-platform-tools/adb";
constexpr auto StartupLockPath = "/test-user/state/klogg/adb-server-5037.lock";
constexpr auto FirstIdentity = "adb-server:first";
constexpr auto ReplacementIdentity = "adb-server:replacement";
constexpr int AsyncWaitTimeoutMs = 15000;
constexpr int AsyncPollIntervalMs = 10;
constexpr std::size_t MaximumLaunchDiagnosticBytes = 32u * 1024u;
constexpr auto FatalSocketDiagnostic = "ADB_SERVER_SOCKET must use tcp:<port>";
constexpr auto FatalCrashDiagnostic = "packaged ADB crashed while installing listener";
constexpr auto FatalLargeOutputDiagnostic
    = "packaged ADB listener failed after verbose startup output";

template <typename Predicate>
[[nodiscard]] bool waitForQtCondition( Predicate predicate )
{
    QElapsedTimer timer;
    timer.start();
    // Return the observed success directly: a second read of asynchronous
    // state can otherwise turn an already satisfied condition into a failure.
    while ( timer.elapsed() < AsyncWaitTimeoutMs ) {
        if ( predicate() ) {
            return true;
        }
        QCoreApplication::processEvents( QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents,
                                         AsyncPollIntervalMs );
    }
    return predicate();
}

AdbServerProbeResult absentProbe( std::string diagnostic = "connection refused" )
{
    return AdbServerProbeResult{ AdbServerProbeState::Absent, 0u, {}, {}, std::move( diagnostic ) };
}

AdbServerProbeResult failedProbe( std::string diagnostic )
{
    return AdbServerProbeResult{ AdbServerProbeState::Failed, 0u, {}, {}, std::move( diagnostic ) };
}

AdbServerProbeResult readyProbe( std::string identity = FirstIdentity,
                                 std::uint32_t version = SupportedAdbProtocolVersion,
                                 std::vector<std::string> features = { "shell_v2", "cmd" } )
{
    return AdbServerProbeResult{
        AdbServerProbeState::Ready, version, std::move( features ), std::move( identity ), {}
    };
}

AdbServerSupervisorConfig supervisorConfig()
{
    AdbServerSupervisorConfig config;
    config.endpoint = AdbServerEndpoint{ QHostAddress::LocalHost, 5037 };
    config.packagedServerPath = QString::fromLatin1( BundledAdbPath );
    config.lockPath = QString::fromLatin1( StartupLockPath );
    config.minimumProtocolVersion = SupportedAdbProtocolVersion;
    config.requiredFeatures = { "shell_v2" };
    config.readinessProbeInterval = 25ms;
    config.startupTimeout = 250ms;
    config.healthProbeInterval = 1s;
    config.reconnectBackoff = { 10ms, 20ms, 40ms };
    return config;
}

LiveSourceError missingPackagedServerError()
{
    return LiveSourceError{
        klogg::livecapture::ErrorCategory::Configuration, "adb-packaged-helper-missing",
        klogg::livecapture::ErrorScope::Infrastructure,   klogg::livecapture::RetryPolicy::Never,
        "The packaged ADB helper is unavailable.",        "The packaged ADB helper is missing."
    };
}

class ManualProbe final : public AdbServerProbe {
public:
    struct Request {
        AdbServerToken token{ 0 };
        AdbServerEndpoint endpoint;
        Callback callback;
        bool active{ true };
    };

    AdbServerToken probe( const AdbServerEndpoint& endpoint, Callback callback ) override
    {
        const auto token = ++nextToken_;
        requests.push_back( Request{ token, endpoint, std::move( callback ), true } );
        return token;
    }

    void cancel( AdbServerToken token ) override
    {
        for ( auto& request : requests ) {
            if ( request.token == token ) {
                request.active = false;
            }
        }
    }

    void complete( std::size_t index, AdbServerProbeResult result )
    {
        REQUIRE( index < requests.size() );
        REQUIRE( requests.at( index ).active );
        requests.at( index ).active = false;
        const auto callback = requests.at( index ).callback;
        callback( std::move( result ) );
    }

    void completeEvenIfCancelled( std::size_t index, AdbServerProbeResult result )
    {
        REQUIRE( index < requests.size() );
        const auto callback = requests.at( index ).callback;
        callback( std::move( result ) );
    }

    bool allRequestsUseStandardLoopbackEndpoint() const
    {
        return std::all_of( requests.begin(), requests.end(), []( const Request& request ) {
            return request.endpoint.address == QHostAddress::LocalHost
                   && request.endpoint.port == 5037;
        } );
    }

    std::vector<Request> requests;

private:
    AdbServerToken nextToken_{ 0 };
};

class ManualLauncher final : public AdbServerLauncher {
public:
    struct Launch {
        AdbServerToken token{ 0 };
        AdbServerLaunchRequest request;
        Callback callback;
        bool active{ true };
    };

    AdbServerToken launch( const AdbServerLaunchRequest& request, Callback callback ) override
    {
        const auto token = ++nextToken_;
        launches.push_back( Launch{ token, request, std::move( callback ), true } );
        return token;
    }

    void cleanup( AdbServerToken token ) override
    {
        cleanupTokens.push_back( token );
        for ( auto& launch : launches ) {
            if ( launch.token == token ) {
                launch.active = false;
            }
        }
    }

    void release( AdbServerToken token ) override
    {
        releasedTokens.push_back( token );
        for ( auto& launch : launches ) {
            if ( launch.token == token ) {
                launch.active = false;
            }
        }
    }

    void emitResult( std::size_t index, AdbServerLaunchResult event )
    {
        REQUIRE( index < launches.size() );
        REQUIRE( launches.at( index ).active );
        const auto callback = launches.at( index ).callback;
        callback( std::move( event ) );
    }

    void emitResultEvenIfCleaned( std::size_t index, AdbServerLaunchResult event )
    {
        REQUIRE( index < launches.size() );
        const auto callback = launches.at( index ).callback;
        callback( std::move( event ) );
    }

    bool wasCleaned( std::size_t index ) const
    {
        REQUIRE( index < launches.size() );
        const auto token = launches.at( index ).token;
        return std::find( cleanupTokens.begin(), cleanupTokens.end(), token )
               != cleanupTokens.end();
    }

    bool wasReleased( std::size_t index ) const
    {
        REQUIRE( index < launches.size() );
        const auto token = launches.at( index ).token;
        return std::find( releasedTokens.begin(), releasedTokens.end(), token )
               != releasedTokens.end();
    }

    std::vector<Launch> launches;
    std::vector<AdbServerToken> cleanupTokens;
    std::vector<AdbServerToken> releasedTokens;

private:
    AdbServerToken nextToken_{ 0 };
};

class ManualStartupLock final : public AdbServerStartupLock {
public:
    struct Request {
        AdbServerToken token{ 0 };
        QString lockPath;
        Callback callback;
        bool active{ true };
    };

    AdbServerToken acquire( const QString& lockPath, Callback callback ) override
    {
        const auto token = ++nextToken_;
        requests.push_back( Request{ token, lockPath, std::move( callback ), true } );
        return token;
    }

    void cancel( AdbServerToken token ) override
    {
        for ( auto& request : requests ) {
            if ( request.token == token ) {
                request.active = false;
            }
        }
    }

    void release( AdbServerToken token ) override
    {
        releasedTokens.push_back( token );
    }

    void complete( std::size_t index, bool acquired )
    {
        REQUIRE( index < requests.size() );
        REQUIRE( requests.at( index ).active );
        requests.at( index ).active = false;
        const auto callback = requests.at( index ).callback;
        callback( AdbServerStartupLockResult{
            acquired ? AdbServerStartupLockState::Acquired : AdbServerStartupLockState::Contended,
            acquired ? std::string{} : std::string{ "startup lock is held" },
        } );
    }

    void completeWithFailure( std::size_t index, std::string diagnostic )
    {
        REQUIRE( index < requests.size() );
        REQUIRE( requests.at( index ).active );
        requests.at( index ).active = false;
        const auto callback = requests.at( index ).callback;
        callback( AdbServerStartupLockResult{ AdbServerStartupLockState::Failed,
                                              std::move( diagnostic ) } );
    }

    void completeEvenIfCancelled( std::size_t index, bool acquired )
    {
        REQUIRE( index < requests.size() );
        const auto callback = requests.at( index ).callback;
        callback( AdbServerStartupLockResult{
            acquired ? AdbServerStartupLockState::Acquired : AdbServerStartupLockState::Contended,
            acquired ? std::string{} : std::string{ "startup lock is held" },
        } );
    }

    bool wasReleased( std::size_t index ) const
    {
        REQUIRE( index < requests.size() );
        const auto token = requests.at( index ).token;
        return std::find( releasedTokens.begin(), releasedTokens.end(), token )
               != releasedTokens.end();
    }

    std::vector<Request> requests;
    std::vector<AdbServerToken> releasedTokens;

private:
    AdbServerToken nextToken_{ 0 };
};

class ImmediateStartupLock final : public AdbServerStartupLock {
public:
    AdbServerToken acquire( const QString& lockPath, Callback callback ) override
    {
        acquiredPaths.push_back( lockPath );
        const auto token = ++nextToken_;
        callback( AdbServerStartupLockResult{ AdbServerStartupLockState::Acquired, {} } );
        return token;
    }

    void cancel( AdbServerToken token ) override
    {
        cancelledTokens.push_back( token );
    }

    void release( AdbServerToken token ) override
    {
        releasedTokens.push_back( token );
    }

    std::vector<QString> acquiredPaths;
    std::vector<AdbServerToken> cancelledTokens;
    std::vector<AdbServerToken> releasedTokens;

private:
    AdbServerToken nextToken_{ 0 };
};

class ImmediateOwnedFailureLauncher final : public AdbServerLauncher {
public:
    AdbServerToken launch( const AdbServerLaunchRequest& request, Callback callback ) override
    {
        requests.push_back( request );
        const auto token = ++nextToken_;
        callback( AdbServerLaunchResult{ AdbServerLaunchState::Failed, true,
                                         "synchronous packaged adb launch failure" } );
        return token;
    }

    void cleanup( AdbServerToken token ) override
    {
        cleanupTokens.push_back( token );
    }

    void release( AdbServerToken token ) override
    {
        releasedTokens.push_back( token );
    }

    std::vector<AdbServerLaunchRequest> requests;
    std::vector<AdbServerToken> cleanupTokens;
    std::vector<AdbServerToken> releasedTokens;

private:
    AdbServerToken nextToken_{ 0 };
};

class FakeAdbKeyStore final : public AdbKeyStore {
public:
    AdbServerKeyInspection inspectStandardKey() override
    {
        ++inspectionCount;
        return inspection;
    }

    AdbServerKeyGenerationResult generateStandardKey() override
    {
        ++generationCount;
        if ( generationResult.generated ) {
            inspection = AdbServerKeyInspection{ AdbServerStandardKeyState::Present, {} };
        }
        return generationResult;
    }

    AdbServerKeyInspection inspection{ AdbServerStandardKeyState::Present, {} };
    AdbServerKeyGenerationResult generationResult{ true, {} };
    int inspectionCount{ 0 };
    int generationCount{ 0 };
};

class ImmediateStartupTimeoutScheduler final : public AdbServerScheduler {
public:
    AdbServerToken schedule( AdbServerScheduleKind kind, std::chrono::milliseconds,
                             Callback callback ) override
    {
        const auto token = ++nextToken_;
        callbacks.push_back( callback );
        kinds.push_back( kind );
        if ( kind == AdbServerScheduleKind::StartupTimeout ) {
            callback();
        }
        return token;
    }

    void cancel( AdbServerToken token ) override
    {
        cancelledTokens.push_back( token );
    }

    std::size_t count( AdbServerScheduleKind kind ) const
    {
        return static_cast<std::size_t>( std::count( kinds.begin(), kinds.end(), kind ) );
    }

    std::vector<Callback> callbacks;
    std::vector<AdbServerScheduleKind> kinds;
    std::vector<AdbServerToken> cancelledTokens;

private:
    AdbServerToken nextToken_{ 0 };
};

class ManualScheduler final : public AdbServerScheduler {
public:
    struct Entry {
        AdbServerToken token{ 0 };
        AdbServerScheduleKind kind{ AdbServerScheduleKind::ReadinessProbe };
        std::chrono::milliseconds delay{ 0 };
        Callback callback;
        bool active{ true };
    };

    AdbServerToken schedule( AdbServerScheduleKind kind, std::chrono::milliseconds delay,
                             Callback callback ) override
    {
        const auto token = ++nextToken_;
        entries.push_back( Entry{ token, kind, delay, std::move( callback ), true } );
        return token;
    }

    void cancel( AdbServerToken token ) override
    {
        for ( auto& entry : entries ) {
            if ( entry.token == token ) {
                entry.active = false;
            }
        }
    }

    std::size_t activeCount( AdbServerScheduleKind kind ) const
    {
        return static_cast<std::size_t>(
            std::count_if( entries.begin(), entries.end(), [ kind ]( const Entry& entry ) {
                return entry.active && entry.kind == kind;
            } ) );
    }

    std::chrono::milliseconds lastDelay( AdbServerScheduleKind kind ) const
    {
        const auto found
            = std::find_if( entries.rbegin(), entries.rend(),
                            [ kind ]( const Entry& entry ) { return entry.kind == kind; } );
        REQUIRE( found != entries.rend() );
        return found->delay;
    }

    std::size_t lastIndex( AdbServerScheduleKind kind ) const
    {
        for ( auto index = entries.size(); index > 0; --index ) {
            if ( entries.at( index - 1 ).kind == kind ) {
                return index - 1;
            }
        }
        FAIL( "scheduled callback not found" );
        return 0;
    }

    void fire( AdbServerScheduleKind kind )
    {
        const auto index = lastIndex( kind );
        REQUIRE( entries.at( index ).active );
        entries.at( index ).active = false;
        const auto callback = entries.at( index ).callback;
        callback();
    }

    void fireEvenIfCancelled( std::size_t index )
    {
        REQUIRE( index < entries.size() );
        const auto callback = entries.at( index ).callback;
        callback();
    }

    std::vector<Entry> entries;

private:
    AdbServerToken nextToken_{ 0 };
};

struct SupervisorEventRecorder {
    struct StateEvent {
        Generation generation{ 0 };
        std::uint64_t epoch{ 0 };
        AdbServerSupervisorSnapshot snapshot;
    };
    struct ConsentEvent {
        Generation generation{ 0 };
        std::uint64_t epoch{ 0 };
    };
    struct ErrorEvent {
        Generation generation{ 0 };
        std::uint64_t epoch{ 0 };
        LiveSourceError error;
    };

    explicit SupervisorEventRecorder( AdbServerSupervisor& supervisor )
    {
        QObject::connect( &supervisor, &AdbServerSupervisor::stateChanged,
                          [ this ]( Generation generation, std::uint64_t epoch,
                                    const AdbServerSupervisorSnapshot& snapshot ) {
                              states.push_back( StateEvent{ generation, epoch, snapshot } );
                          } );
        QObject::connect( &supervisor, &AdbServerSupervisor::consentRequired,
                          [ this ]( Generation generation, std::uint64_t epoch ) {
                              consentRequests.push_back( ConsentEvent{ generation, epoch } );
                          } );
        QObject::connect(
            &supervisor, &AdbServerSupervisor::errorOccurred,
            [ this ]( Generation generation, std::uint64_t epoch, const LiveSourceError& error ) {
                errors.push_back( ErrorEvent{ generation, epoch, error } );
            } );
    }

    std::vector<StateEvent> states;
    std::vector<ConsentEvent> consentRequests;
    std::vector<ErrorEvent> errors;
};

const std::string& diagnostic( const AdbServerSupervisorSnapshot& snapshot )
{
    REQUIRE( snapshot.error.has_value() );
    return snapshot.error->nativeDetail;
}

struct SupervisorHarness {
    ManualProbe probe;
    ManualLauncher launcher;
    ManualStartupLock startupLock;
    FakeAdbKeyStore keyStore;
    ManualScheduler scheduler;
    AdbServerSupervisor supervisor;
    SupervisorEventRecorder events;

    explicit SupervisorHarness( AdbServerSupervisorConfig config = supervisorConfig() )
        : supervisor( std::move( config ), probe, launcher, startupLock, keyStore, scheduler )
        , events( supervisor )
    {
    }

    void reachLaunch( bool standardKeyPresent = true, Generation generation = FirstGeneration )
    {
        keyStore.inspection.state = standardKeyPresent ? AdbServerStandardKeyState::Present
                                                       : AdbServerStandardKeyState::Absent;
        supervisor.start( generation );
        probe.complete( 0, absentProbe() );
        REQUIRE( startupLock.requests.size() == 1 );
        startupLock.complete( 0, true );
        REQUIRE( probe.requests.size() == 2 );
        probe.complete( 1, absentProbe() );
        if ( !standardKeyPresent ) {
            REQUIRE( supervisor.snapshot().status
                     == AdbServerSupervisorStatus::AwaitingKeyGenerationConsent );
            supervisor.grantKeyGenerationConsent( generation, true );
        }
        REQUIRE( launcher.launches.size() == 1 );
    }

    void publishAppOwnedReady( std::string identity = FirstIdentity )
    {
        reachLaunch();
        launcher.emitResult( 0, AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );
        REQUIRE( scheduler.activeCount( AdbServerScheduleKind::ReadinessProbe ) == 1 );
        scheduler.fire( AdbServerScheduleKind::ReadinessProbe );
        REQUIRE( probe.requests.size() == 3 );
        probe.complete( 2, readyProbe( std::move( identity ) ) );
        REQUIRE( supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
    }
};

void requireNoEnvironmentChangingWork( const SupervisorHarness& harness )
{
    CHECK( harness.startupLock.requests.empty() );
    CHECK( harness.keyStore.inspectionCount == 0 );
    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.launcher.cleanupTokens.empty() );
    CHECK( harness.launcher.releasedTokens.empty() );
}

class ScopedEnvironmentVariable final {
public:
    ScopedEnvironmentVariable( QByteArray name, const QByteArray& value )
        : name_( std::move( name ) )
        , wasSet_( qEnvironmentVariableIsSet( name_.constData() ) )
        , previous_( qgetenv( name_.constData() ) )
    {
        qputenv( name_.constData(), value );
    }

    ~ScopedEnvironmentVariable()
    {
        if ( wasSet_ ) {
            qputenv( name_.constData(), previous_ );
        }
        else {
            qunsetenv( name_.constData() );
        }
    }

private:
    QByteArray name_;
    bool wasSet_{ false };
    QByteArray previous_;
};

class AdbHelperStopGuard final {
public:
    explicit AdbHelperStopGuard( QString stopPath )
        : stopPath_( std::move( stopPath ) )
    {
        QFile::remove( stopPath_ );
    }

    ~AdbHelperStopGuard()
    {
        QFile stopFile( stopPath_ );
        if ( stopFile.open( QIODevice::WriteOnly ) ) {
            stopFile.write( "stop" );
        }
    }

    void requestStop()
    {
        QFile stopFile( stopPath_ );
        REQUIRE( stopFile.open( QIODevice::WriteOnly ) );
        REQUIRE( stopFile.write( "stop" ) == 4 );
        stopFile.close();
    }

private:
    QString stopPath_;
};

struct HelperFileObservation {
    QByteArray records;
    std::string state{ "missing" };
    std::string error;

    bool failed() const
    {
        return state != "missing" && state != "complete" && state != "partial";
    }
};

HelperFileObservation readHelperRecords( const QString& path, qint64 maximum,
                                        const std::function<void()>& afterFailedOpen = {} )
{
    HelperFileObservation observed;
    QFile file( path );
    const auto opened = klogg::platform::openFileReadOnly( file );
    if ( opened.status != klogg::platform::ReadOnlyFileOpenStatus::Opened ) {
        if ( afterFailedOpen ) {
            afterFailedOpen();
        }
        // A helper may publish between the failed open and this classification.
        // Use that operation's typed result, never the pathname's later state.
        observed.state = opened.status == klogg::platform::ReadOnlyFileOpenStatus::Missing
                             ? "missing" : "open-error";
        observed.error = opened.error.toStdString();
        return observed;
    }
    observed.records = file.read( maximum + 1 );
    if ( file.error() != QFileDevice::NoError ) {
        observed.state = "read-error";
        observed.error = file.errorString().toStdString();
        observed.records.clear();
        return observed;
    }
    if ( observed.records.size() > maximum ) {
        observed.state = "over-budget";
        observed.records.clear();
        return observed;
    }
    observed.state = observed.records.endsWith( '\n' ) ? "complete" : "partial";
    // Only newline-committed records are observations. An in-flight append
    // cannot retract an earlier record or supply a new progress/acknowledgement.
    observed.records.truncate( observed.records.lastIndexOf( '\n' ) + 1 );
    return observed;
}

struct AdbHelperObservation {
    HelperFileObservation progressFile;
    HelperFileObservation statusFile;
    std::uint64_t progress{ 0u };
    std::string phase{ "unobserved" };
    std::string terminal{ "unobserved" };
    bool acknowledged{ false };

    bool failed() const
    {
        return progressFile.failed() || statusFile.failed() || terminal.rfind( "error ", 0u ) == 0u;
    }

    std::string describe() const
    {
        return "progress-read=" + progressFile.state + " progress=" + std::to_string( progress )
               + " progress-error=" + progressFile.error + " status-read=" + statusFile.state
               + " status-error=" + statusFile.error + " phase=" + phase + " terminal=" + terminal
               + " acknowledged=" + ( acknowledged ? "yes" : "no" );
    }
};

AdbHelperObservation readHelperObservation( const QString& progressPath, const QString& statusPath )
{
    AdbHelperObservation observed;
    observed.progressFile = readHelperRecords( progressPath, 64 * 1024 );
    observed.statusFile = readHelperRecords( statusPath, 4096 );
    for ( const auto& record : observed.progressFile.records.split( '\n' ) ) {
        if ( record.isEmpty() ) {
            continue;
        }
        bool parsed = false;
        const auto progress = record.toULongLong( &parsed );
        if ( !parsed || progress != observed.progress + 1u
             || !std::all_of( record.cbegin(), record.cend(),
                              []( char value ) { return value >= '0' && value <= '9'; } ) ) {
            observed.progressFile.state = "invalid-record";
            break;
        }
        observed.progress = progress;
    }
    for ( const auto& record : observed.statusFile.records.split( '\n' ) ) {
        if ( record.isEmpty() ) {
            continue;
        }
        if ( record.contains( '\r' ) ) {
            observed.statusFile.state = "invalid-record";
            break;
        }
        if ( record.startsWith( "phase " ) ) {
            observed.phase = record.mid( 6 ).toStdString();
        }
        else if ( record == "ack after-destruction" ) {
            observed.acknowledged = true;
        }
        else if ( record.startsWith( "terminal " ) ) {
            observed.terminal = record.mid( 9 ).toStdString();
        }
        else {
            observed.statusFile.state = "invalid-record";
            break;
        }
    }
    return observed;
}

AdbServerLaunchRequest testHelperLaunchRequest()
{
    return AdbServerLaunchRequest{
        QString::fromUtf8( KLOGG_ADB_SERVER_TEST_HELPER_PATH ),
        { QStringLiteral( "server" ), QStringLiteral( "nodaemon" ) },
        false,
        AdbServerEndpoint{ QHostAddress::LocalHost, 5037 },
    };
}

struct HelperProcessObservation {
    qint64 pid{ 0 };
    bool finished{ false };
    int exitCode{ 0 };
    QProcess::ExitStatus exitStatus{ QProcess::NormalExit };
};

class AdbProgressFixture final {
public:
    explicit AdbProgressFixture( const QByteArray& mode = QByteArrayLiteral( "progress" ) )
        : progressPath( directory.filePath( QStringLiteral( "heartbeat" ) ) )
        , stopPath( directory.filePath( QStringLiteral( "stop" ) ) )
        , statusPath( directory.filePath( QStringLiteral( "status" ) ) )
        , heartbeatEnvironment_( QByteArrayLiteral( "KLOGG_ADB_HELPER_HEARTBEAT" ),
                                 progressPath.toUtf8() )
        , stopEnvironment_( QByteArrayLiteral( "KLOGG_ADB_HELPER_STOP" ), stopPath.toUtf8() )
        , statusEnvironment_( QByteArrayLiteral( "KLOGG_ADB_HELPER_STOPPED" ), statusPath.toUtf8() )
        , modeEnvironment_( QByteArrayLiteral( "KLOGG_ADB_HELPER_MODE" ), mode )
        , stopGuard_( stopPath )
    {
        REQUIRE( directory.isValid() );
    }

    ~AdbProgressFixture()
    {
        // Assertion unwinding can occur while the released child is blocked in
        // a barrier or a full pipe. Reap only the QProcess this fixture created.
        if ( process_ != nullptr && process_->state() != QProcess::NotRunning ) {
            process_->kill();
            process_->waitForFinished( -1 );
        }
    }

    AdbProgressFixture( const AdbProgressFixture& ) = delete;
    AdbProgressFixture& operator=( const AdbProgressFixture& ) = delete;

    AdbServerToken start( QtAdbServerLauncher& launcher )
    {
        const auto token
            = launcher.launch( testHelperLaunchRequest(), [ this ]( AdbServerLaunchResult event ) {
                  result = std::move( event );
              } );
        auto* const process = launcher.findChild<QProcess*>();
        REQUIRE( process != nullptr );
        process_ = process;
        const auto observation = processObservation;
        observation->pid = process->processId();
        QObject::connect( process, &QProcess::started, process,
                          [ process, observation ] { observation->pid = process->processId(); } );
        // Observe the actual child terminal signal even after release disconnects
        // the launcher's callbacks; never retain a reference to this fixture.
        QObject::connect( process, qOverload<int, QProcess::ExitStatus>( &QProcess::finished ),
                          process, [ observation ]( int code, QProcess::ExitStatus status ) {
                              observation->finished = true;
                              observation->exitCode = code;
                              observation->exitStatus = status;
                          } );
        if ( process->state() == QProcess::NotRunning ) {
            observation->finished = true;
            observation->exitCode = process->exitCode();
            observation->exitStatus = process->exitStatus();
        }
        return token;
    }

    AdbHelperObservation observe() const
    {
        return readHelperObservation( progressPath, statusPath );
    }

    std::string describe() const
    {
        const auto diagnostic = result ? result->diagnostic : std::string{};
        return "pid=" + std::to_string( processObservation->pid )
               + " finished=" + ( processObservation->finished ? "yes" : "no" )
               + " exit-code=" + std::to_string( processObservation->exitCode ) + " exit-status="
               + std::to_string( static_cast<int>( processObservation->exitStatus ) ) + " callback="
               + ( result ? std::to_string( static_cast<int>( result->state ) ) : "absent" )
               + " diagnostic-tail="
               + diagnostic.substr( diagnostic.size() > 512u ? diagnostic.size() - 512u : 0u );
    }

    template <typename Predicate>
    void requireObservation( Predicate predicate )
    {
        AdbHelperObservation observed;
        bool matched = false;
        const auto completed = waitForQtCondition( [ & ] {
            observed = observe();
            matched = predicate( observed );
            return matched || observed.failed() || processObservation->finished;
        } );
        INFO( observed.describe() );
        INFO( describe() );
        REQUIRE( completed );
        REQUIRE_FALSE( observed.failed() );
        REQUIRE( matched );
    }

    void request( const QString& suffix,
                  const QByteArray& contents = QByteArrayLiteral( "continue\n" ) ) const
    {
        QFile file( progressPath + suffix );
        INFO( file.errorString().toStdString() );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( contents ) == contents.size() );
        REQUIRE( file.flush() );
        file.close();
    }

    void requestStop()
    {
        stopGuard_.requestStop();
    }

    void stopAndWait()
    {
        requestStop();
        requireObservation( [ & ]( const auto& observed ) {
            return observed.terminal == "stopped" && processObservation->finished;
        } );
        CHECK( processObservation->exitCode == 0 );
        CHECK( processObservation->exitStatus == QProcess::NormalExit );
    }

    QTemporaryDir directory;
    QString progressPath;
    QString stopPath;
    QString statusPath;
    std::optional<AdbServerLaunchResult> result;
    std::shared_ptr<HelperProcessObservation> processObservation
        = std::make_shared<HelperProcessObservation>();

private:
    QPointer<QProcess> process_;
    ScopedEnvironmentVariable heartbeatEnvironment_;
    ScopedEnvironmentVariable stopEnvironment_;
    ScopedEnvironmentVariable statusEnvironment_;
    ScopedEnvironmentVariable modeEnvironment_;
    AdbHelperStopGuard stopGuard_;
};

AdbServerLaunchResult
waitForTerminalLaunchResult( const std::vector<AdbServerLaunchResult>& results )
{
    REQUIRE( waitForQtCondition( [ &results ] {
        return std::any_of( results.begin(), results.end(), []( const auto& result ) {
            return result.state != AdbServerLaunchState::Started;
        } );
    } ) );
    const auto terminal = std::find_if( results.begin(), results.end(), []( const auto& result ) {
        return result.state != AdbServerLaunchState::Started;
    } );
    REQUIRE( terminal != results.end() );
    return *terminal;
}

QByteArray normalizeTextLineEndings( QByteArray content )
{
    content.replace( "\r\n", "\n" );
    return content;
}

QByteArray readFile( const QString& path )
{
    QFile file( path );
    REQUIRE( file.open( QIODevice::ReadOnly ) );
    return file.readAll();
}

} // namespace

TEST_CASE( "ADB server supervisor validates probe and startup configuration at their boundaries",
           "[livecapture][adb][supervisor][validation]" )
{
    const std::vector<AdbServerEndpoint> invalidEndpoints{
        { QHostAddress( QStringLiteral( "192.0.2.10" ) ), 5037 },
        { QHostAddress::AnyIPv4, 5037 },
        { QHostAddress::LocalHost, 5038 },
        { QHostAddress::LocalHost, 0 },
    };

    for ( const auto& endpoint : invalidEndpoints ) {
        DYNAMIC_SECTION( endpoint.address.toString().toStdString() << ':' << endpoint.port )
        {
            auto config = supervisorConfig();
            config.endpoint = endpoint;
            SupervisorHarness harness( config );

            harness.supervisor.start( FirstGeneration );

            CHECK( harness.supervisor.snapshot().generation == FirstGeneration );
            CHECK( harness.supervisor.snapshot().status
                   == AdbServerSupervisorStatus::InvalidConfiguration );
            REQUIRE( harness.supervisor.snapshot().error.has_value() );
            CHECK_FALSE( diagnostic( harness.supervisor.snapshot() ).empty() );
            CHECK( harness.probe.requests.empty() );
            requireNoEnvironmentChangingWork( harness );
        }
    }

    SECTION( "packaged server is validated only when the endpoint is absent" )
    {
        auto config = supervisorConfig();
        config.packagedServerPath = QStringLiteral( "adb" );
        SupervisorHarness harness( config );

        harness.supervisor.start( FirstGeneration );
        REQUIRE( harness.probe.requests.size() == 1u );
        harness.probe.complete( 0, absentProbe() );

        CHECK( harness.supervisor.snapshot().status
               == AdbServerSupervisorStatus::InvalidConfiguration );
        CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 0u );
        CHECK( harness.startupLock.requests.empty() );
        requireNoEnvironmentChangingWork( harness );
    }
}

TEST_CASE( "packaged startup failure does not block probing and adopting an external server",
           "[livecapture][adb][supervisor][external][startup-capability]" )
{
    auto config = supervisorConfig();
    config.startupCapabilityCheck = [] { return missingPackagedServerError(); };
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    REQUIRE( harness.probe.requests.size() == 1u );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );

    harness.probe.complete( 0, readyProbe() );

    const auto& ready = harness.supervisor.snapshot();
    CHECK( ready.status == AdbServerSupervisorStatus::Ready );
    REQUIRE( ready.infrastructure.ownership.has_value() );
    CHECK( *ready.infrastructure.ownership == InfrastructureOwnership::ExternalShared );
    CHECK_FALSE( ready.error.has_value() );
    requireNoEnvironmentChangingWork( harness );
}

TEST_CASE( "packaged startup failure is reported only after the standard endpoint is absent",
           "[livecapture][adb][supervisor][startup-capability]" )
{
    auto config = supervisorConfig();
    config.startupCapabilityCheck = [] { return missingPackagedServerError(); };
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    REQUIRE( harness.probe.requests.size() == 1u );
    harness.probe.complete( 0, absentProbe() );

    const auto& waiting = harness.supervisor.snapshot();
    CHECK( waiting.status == AdbServerSupervisorStatus::RetryWait );
    REQUIRE( waiting.error.has_value() );
    CHECK( waiting.error->code == "adb-packaged-helper-missing" );
    CHECK( waiting.error->retryPolicy == klogg::livecapture::RetryPolicy::Backoff );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 1u );
    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::StartupRetry ) == 2s );
    CHECK( harness.startupLock.requests.empty() );
    requireNoEnvironmentChangingWork( harness );
}

TEST_CASE( "packaged startup failure keeps probing until an external server appears",
           "[livecapture][adb][supervisor][external][startup-capability][retry]" )
{
    auto config = supervisorConfig();
    config.startupCapabilityCheck = [] { return missingPackagedServerError(); };
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    REQUIRE( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 1u );

    harness.scheduler.fire( AdbServerScheduleKind::StartupRetry );
    REQUIRE( harness.probe.requests.size() == 2u );
    harness.probe.complete( 1, readyProbe() );

    const auto& ready = harness.supervisor.snapshot();
    CHECK( ready.status == AdbServerSupervisorStatus::Ready );
    REQUIRE( ready.infrastructure.ownership.has_value() );
    CHECK( *ready.infrastructure.ownership == InfrastructureOwnership::ExternalShared );
    CHECK_FALSE( ready.error.has_value() );
    requireNoEnvironmentChangingWork( harness );
}

TEST_CASE( "restored startup capability clears its stale diagnostic before lock acquisition",
           "[livecapture][adb][supervisor][startup-capability][recovery]" )
{
    auto config = supervisorConfig();
    bool helperAvailable = false;
    config.startupCapabilityCheck = [ & ] {
        return helperAvailable ? std::optional<LiveSourceError>{}
                               : std::optional<LiveSourceError>{ missingPackagedServerError() };
    };
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    REQUIRE( harness.supervisor.snapshot().error.has_value() );

    helperAvailable = true;
    harness.scheduler.fire( AdbServerScheduleKind::StartupRetry );
    harness.probe.complete( 1, absentProbe() );

    CHECK( harness.supervisor.snapshot().status
           == AdbServerSupervisorStatus::WaitingForStartupLock );
    CHECK_FALSE( harness.supervisor.snapshot().error.has_value() );
    REQUIRE( harness.startupLock.requests.size() == 1u );
}

TEST_CASE( "reentrant startup capability check cannot overwrite a replacement run",
           "[livecapture][adb][supervisor][startup-capability][reentrant]" )
{
    auto config = supervisorConfig();
    AdbServerSupervisor* supervisor = nullptr;
    bool restarted = false;
    config.startupCapabilityCheck = [ & ] {
        if ( !restarted ) {
            restarted = true;
            supervisor->stop( FirstGeneration );
            supervisor->start( SecondGeneration );
        }
        return std::optional<LiveSourceError>{ missingPackagedServerError() };
    };
    SupervisorHarness harness( config );
    supervisor = &harness.supervisor;

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );

    CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 0u );
    REQUIRE( harness.probe.requests.size() == 2u );
    harness.probe.complete( 1, readyProbe( ReplacementIdentity ) );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
}

TEST_CASE(
    "capability failure notification may destroy the supervisor without scheduling stale work",
    "[livecapture][adb][supervisor][startup-capability][lifetime]" )
{
    ManualProbe probe;
    ManualLauncher launcher;
    ManualStartupLock startupLock;
    FakeAdbKeyStore keyStore;
    ManualScheduler scheduler;
    auto config = supervisorConfig();
    config.startupCapabilityCheck = [] { return missingPackagedServerError(); };
    auto supervisor = std::make_unique<AdbServerSupervisor>( config, probe, launcher, startupLock,
                                                             keyStore, scheduler );
    QObject::connect(
        supervisor.get(), &AdbServerSupervisor::stateChanged,
        [ &supervisor ]( Generation, std::uint64_t, const AdbServerSupervisorSnapshot& snapshot ) {
            if ( snapshot.status == AdbServerSupervisorStatus::RetryWait ) {
                supervisor.reset();
            }
        } );

    supervisor->start( FirstGeneration );
    probe.complete( 0, absentProbe() );

    CHECK_FALSE( supervisor );
    CHECK( scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 0u );
}

TEST_CASE( "lost external server reports unavailable packaged startup capability",
           "[livecapture][adb][supervisor][external][startup-capability][reconnect]" )
{
    auto config = supervisorConfig();
    config.startupCapabilityCheck = [] { return missingPackagedServerError(); };
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, readyProbe() );
    REQUIRE( harness.scheduler.activeCount( AdbServerScheduleKind::HealthProbe ) == 1u );
    harness.scheduler.fire( AdbServerScheduleKind::HealthProbe );
    harness.probe.complete( 1, absentProbe( "external server stopped" ) );
    REQUIRE( harness.scheduler.activeCount( AdbServerScheduleKind::ReconnectBackoff ) == 1u );

    harness.scheduler.fire( AdbServerScheduleKind::ReconnectBackoff );
    REQUIRE( harness.probe.requests.size() == 3u );
    harness.probe.complete( 2, absentProbe() );

    const auto& waiting = harness.supervisor.snapshot();
    CHECK( waiting.status == AdbServerSupervisorStatus::RetryWait );
    REQUIRE( waiting.error.has_value() );
    CHECK( waiting.error->code == "adb-packaged-helper-missing" );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 1u );
    CHECK( harness.startupLock.requests.empty() );
}

TEST_CASE( "incompatible external server is diagnosed before packaged startup capability",
           "[livecapture][adb][supervisor][external][startup-capability]" )
{
    auto config = supervisorConfig();
    config.startupCapabilityCheck = [] { return missingPackagedServerError(); };
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    REQUIRE( harness.probe.requests.size() == 1u );
    harness.probe.complete(
        0, readyProbe( FirstIdentity, SupportedAdbProtocolVersion - 1u, { "shell_v2" } ) );

    const auto& incompatible = harness.supervisor.snapshot();
    CHECK( incompatible.status == AdbServerSupervisorStatus::Incompatible );
    REQUIRE( incompatible.error.has_value() );
    CHECK( incompatible.error->code == "incompatible-server" );
    CHECK( harness.startupLock.requests.empty() );
    requireNoEnvironmentChangingWork( harness );
}

TEST_CASE( "compatible server already on the standard endpoint is adopted as external shared",
           "[livecapture][adb][supervisor][external]" )
{
    SupervisorHarness harness;

    harness.supervisor.start( FirstGeneration );
    REQUIRE( harness.probe.requests.size() == 1 );
    CHECK( harness.probe.allRequestsUseStandardLoopbackEndpoint() );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );

    harness.probe.complete( 0, readyProbe() );

    const auto ready = harness.supervisor.snapshot();
    CHECK( ready.generation == FirstGeneration );
    CHECK( ready.status == AdbServerSupervisorStatus::Ready );
    CHECK( ready.infrastructure.status == InfrastructureStatus::Ready );
    REQUIRE( ready.infrastructure.ownership.has_value() );
    CHECK( *ready.infrastructure.ownership == InfrastructureOwnership::ExternalShared );
    CHECK( ready.serverIdentity == FirstIdentity );
    CHECK( ready.protocolVersion == SupportedAdbProtocolVersion );
    CHECK( ready.epoch > 0u );
    REQUIRE_FALSE( harness.events.states.empty() );
    CHECK( harness.events.states.back().generation == FirstGeneration );
    CHECK( harness.events.states.back().epoch == ready.epoch );
    CHECK( harness.events.states.back().snapshot.generation == FirstGeneration );
    requireNoEnvironmentChangingWork( harness );

    harness.supervisor.stop( FirstGeneration );
    CHECK( harness.launcher.cleanupTokens.empty() );
}

TEST_CASE( "absent server uses one per-user lock re-probe consent and the exact bundled executable",
           "[livecapture][adb][supervisor][startup][keys]" )
{
    SupervisorHarness harness;
    harness.keyStore.inspection.state = AdbServerStandardKeyState::Absent;

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    REQUIRE( harness.startupLock.requests.size() == 1 );
    CHECK( harness.startupLock.requests.front().lockPath
           == QString::fromLatin1( StartupLockPath ) );

    harness.startupLock.complete( 0, true );
    REQUIRE( harness.probe.requests.size() == 2 );
    CHECK( harness.launcher.launches.empty() );
    harness.probe.complete( 1, absentProbe( "still absent under lock" ) );

    REQUIRE( harness.supervisor.snapshot().status
             == AdbServerSupervisorStatus::AwaitingKeyGenerationConsent );
    CHECK( harness.supervisor.snapshot().keyConsent == AdbServerKeyConsentState::Required );
    REQUIRE( harness.events.consentRequests.size() == 1 );
    CHECK( harness.events.consentRequests.front().generation == FirstGeneration );
    CHECK( harness.events.consentRequests.front().epoch == harness.supervisor.snapshot().epoch );
    CHECK( harness.keyStore.inspectionCount == 1 );
    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.launcher.launches.empty() );

    harness.supervisor.grantKeyGenerationConsent( FirstGeneration, true );

    CHECK( harness.supervisor.snapshot().keyConsent == AdbServerKeyConsentState::Granted );
    CHECK( harness.keyStore.generationCount == 0 );
    REQUIRE( harness.probe.requests.size() == 3u );
    harness.probe.complete( 2, absentProbe( "still absent after consent" ) );
    CHECK( harness.keyStore.generationCount == 1 );
    REQUIRE( harness.launcher.launches.size() == 1 );
    const auto& request = harness.launcher.launches.front().request;
    CHECK( request.executable == QString::fromLatin1( BundledAdbPath ) );
    CHECK( request.arguments
           == QStringList{ QStringLiteral( "server" ), QStringLiteral( "nodaemon" ) } );
    CHECK_FALSE( request.allowPathLookup );
    CHECK( harness.probe.allRequestsUseStandardLoopbackEndpoint() );

    harness.launcher.emitResult( 0,
                                 AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Starting );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupTimeout ) == 1 );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::ReadinessProbe ) == 1 );
    CHECK( harness.probe.requests.size() == 3 );

    harness.scheduler.fire( AdbServerScheduleKind::ReadinessProbe );
    REQUIRE( harness.probe.requests.size() == 4 );
    harness.probe.complete( 3, readyProbe() );

    const auto ready = harness.supervisor.snapshot();
    CHECK( ready.generation == FirstGeneration );
    CHECK( ready.status == AdbServerSupervisorStatus::Ready );
    CHECK( ready.infrastructure.status == InfrastructureStatus::Ready );
    REQUIRE( ready.infrastructure.ownership.has_value() );
    CHECK( *ready.infrastructure.ownership == InfrastructureOwnership::AppShared );
    CHECK( harness.startupLock.wasReleased( 0 ) );
    CHECK( harness.launcher.cleanupTokens.empty() );

    harness.supervisor.stop( FirstGeneration );
    CHECK( harness.launcher.cleanupTokens.empty() );
}

TEST_CASE( "existing standard adb key needs no consent and is never overwritten or rotated",
           "[livecapture][adb][supervisor][keys]" )
{
    SupervisorHarness harness;
    harness.reachLaunch( true );

    CHECK( harness.keyStore.inspectionCount == 1 );
    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.supervisor.snapshot().keyConsent == AdbServerKeyConsentState::NotRequired );

    harness.launcher.emitResult( 0,
                                 AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );
    harness.scheduler.fire( AdbServerScheduleKind::ReadinessProbe );
    harness.probe.complete( 2, absentProbe( "server not ready yet" ) );
    harness.scheduler.fire( AdbServerScheduleKind::ReadinessProbe );
    harness.probe.complete( 3, readyProbe() );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
    CHECK( harness.keyStore.generationCount == 0 );
}

TEST_CASE( "missing standard adb key requires an explicit decision and denial never launches",
           "[livecapture][adb][supervisor][keys][consent]" )
{
    SupervisorHarness harness;
    harness.keyStore.inspection.state = AdbServerStandardKeyState::Absent;

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    harness.startupLock.complete( 0, true );
    harness.probe.complete( 1, absentProbe() );

    REQUIRE( harness.supervisor.snapshot().status
             == AdbServerSupervisorStatus::AwaitingKeyGenerationConsent );
    CHECK( harness.keyStore.generationCount == 0 );
    harness.supervisor.grantKeyGenerationConsent( FirstGeneration, false );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
    CHECK( harness.supervisor.snapshot().keyConsent == AdbServerKeyConsentState::Denied );
    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.startupLock.wasReleased( 0 ) );
}

TEST_CASE( "startup capability is revalidated before consent changes the environment",
           "[livecapture][adb][supervisor][startup-capability][keys][consent]" )
{
    auto config = supervisorConfig();
    bool helperAvailable = true;
    config.startupCapabilityCheck = [ & ] {
        return helperAvailable ? std::optional<LiveSourceError>{}
                               : std::optional<LiveSourceError>{ missingPackagedServerError() };
    };
    SupervisorHarness harness( config );
    harness.keyStore.inspection.state = AdbServerStandardKeyState::Absent;

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    harness.startupLock.complete( 0, true );
    harness.probe.complete( 1, absentProbe() );
    REQUIRE( harness.supervisor.snapshot().status
             == AdbServerSupervisorStatus::AwaitingKeyGenerationConsent );

    helperAvailable = false;
    harness.supervisor.grantKeyGenerationConsent( FirstGeneration, true );
    REQUIRE( harness.probe.requests.size() == 3u );
    harness.probe.complete( 2, absentProbe() );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::RetryWait );
    REQUIRE( harness.supervisor.snapshot().error.has_value() );
    CHECK( harness.supervisor.snapshot().error->code == "adb-packaged-helper-missing" );
    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.startupLock.wasReleased( 0 ) );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 1u );

    helperAvailable = true;
    harness.scheduler.fire( AdbServerScheduleKind::StartupRetry );
    harness.probe.complete( 3, absentProbe() );
    harness.startupLock.complete( 1, true );
    harness.probe.complete( 4, absentProbe() );

    CHECK( harness.events.consentRequests.size() == 1u );
    CHECK( harness.keyStore.generationCount == 1 );
    CHECK( harness.launcher.launches.size() == 1u );
}

TEST_CASE( "consent completion re-probes and adopts a newly started external server",
           "[livecapture][adb][supervisor][race][keys][consent]" )
{
    SupervisorHarness harness;
    harness.keyStore.inspection.state = AdbServerStandardKeyState::Absent;
    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    harness.startupLock.complete( 0, true );
    harness.probe.complete( 1, absentProbe() );
    REQUIRE( harness.supervisor.snapshot().status
             == AdbServerSupervisorStatus::AwaitingKeyGenerationConsent );

    harness.supervisor.grantKeyGenerationConsent( FirstGeneration, true );

    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.launcher.launches.empty() );
    REQUIRE( harness.probe.requests.size() == 3u );
    harness.probe.complete( 2, readyProbe( ReplacementIdentity ) );

    REQUIRE( harness.supervisor.snapshot().infrastructure.ownership.has_value() );
    CHECK( *harness.supervisor.snapshot().infrastructure.ownership
           == InfrastructureOwnership::ExternalShared );
    CHECK( harness.supervisor.snapshot().keyConsent == AdbServerKeyConsentState::NotRequired );
    CHECK( harness.keyStore.generationCount == 0 );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.startupLock.wasReleased( 0 ) );
}

TEST_CASE( "competing server that wins after lock acquisition is adopted without a launch",
           "[livecapture][adb][supervisor][race]" )
{
    SupervisorHarness harness;

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    harness.startupLock.complete( 0, true );
    REQUIRE( harness.probe.requests.size() == 2 );
    harness.probe.complete( 1, readyProbe( ReplacementIdentity ) );

    const auto ready = harness.supervisor.snapshot();
    CHECK( ready.generation == FirstGeneration );
    CHECK( ready.status == AdbServerSupervisorStatus::Ready );
    CHECK( ready.infrastructure.status == InfrastructureStatus::Ready );
    REQUIRE( ready.infrastructure.ownership.has_value() );
    CHECK( *ready.infrastructure.ownership == InfrastructureOwnership::ExternalShared );
    CHECK( ready.serverIdentity == ReplacementIdentity );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.keyStore.inspectionCount == 0 );
    CHECK( harness.startupLock.wasReleased( 0 ) );
}

TEST_CASE( "concurrent supervisors serialize startup and launch at most once",
           "[livecapture][adb][supervisor][race][lock]" )
{
    ManualStartupLock sharedLock;
    ManualProbe firstProbe;
    ManualProbe secondProbe;
    ManualLauncher firstLauncher;
    ManualLauncher secondLauncher;
    FakeAdbKeyStore firstKeys;
    FakeAdbKeyStore secondKeys;
    ManualScheduler firstScheduler;
    ManualScheduler secondScheduler;
    const auto config = supervisorConfig();
    AdbServerSupervisor first( config, firstProbe, firstLauncher, sharedLock, firstKeys,
                               firstScheduler );
    AdbServerSupervisor second( config, secondProbe, secondLauncher, sharedLock, secondKeys,
                                secondScheduler );

    first.start( FirstGeneration );
    second.start( FirstGeneration );
    firstProbe.complete( 0, absentProbe() );
    secondProbe.complete( 0, absentProbe() );
    REQUIRE( sharedLock.requests.size() == 2 );

    sharedLock.complete( 0, true );
    sharedLock.complete( 1, false );
    firstProbe.complete( 1, absentProbe() );
    REQUIRE( firstLauncher.launches.size() == 1 );
    CHECK( secondLauncher.launches.empty() );
    CHECK( secondScheduler.activeCount( AdbServerScheduleKind::LockRetry ) == 1 );

    firstLauncher.emitResult( 0, AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );
    firstScheduler.fire( AdbServerScheduleKind::ReadinessProbe );
    firstProbe.complete( 2, readyProbe() );
    REQUIRE( first.snapshot().status == AdbServerSupervisorStatus::Ready );

    secondScheduler.fire( AdbServerScheduleKind::LockRetry );
    REQUIRE( secondProbe.requests.size() == 2 );
    secondProbe.complete( 1, readyProbe() );

    CHECK( firstLauncher.launches.size() + secondLauncher.launches.size() == 1 );
    CHECK( second.snapshot().status == AdbServerSupervisorStatus::Ready );
    REQUIRE( second.snapshot().infrastructure.ownership.has_value() );
    CHECK( *second.snapshot().infrastructure.ownership == InfrastructureOwnership::ExternalShared );
}

TEST_CASE( "synchronous startup lock acquisition retains and releases the acquired lease",
           "[livecapture][adb][supervisor][race][lock][reentrant]" )
{
    ManualProbe probe;
    ManualLauncher launcher;
    ImmediateStartupLock startupLock;
    FakeAdbKeyStore keyStore;
    ManualScheduler scheduler;
    AdbServerSupervisor supervisor( supervisorConfig(), probe, launcher, startupLock, keyStore,
                                    scheduler );

    supervisor.start( FirstGeneration );
    probe.complete( 0, absentProbe() );

    REQUIRE( startupLock.acquiredPaths.size() == 1 );
    CHECK( startupLock.acquiredPaths.front() == QString::fromLatin1( StartupLockPath ) );
    REQUIRE( probe.requests.size() == 2 );
    probe.complete( 1, readyProbe( ReplacementIdentity ) );

    CHECK( supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
    CHECK( startupLock.releasedTokens == std::vector<AdbServerToken>{ 1u } );
    CHECK( startupLock.cancelledTokens.empty() );
    CHECK( launcher.launches.empty() );
}

TEST_CASE( "old or feature-incompatible ADB servers are reported without modifying the environment",
           "[livecapture][adb][supervisor][compatibility]" )
{
    const std::vector<AdbServerProbeResult> incompatible{
        readyProbe( FirstIdentity, SupportedAdbProtocolVersion - 1u ),
        readyProbe( FirstIdentity, SupportedAdbProtocolVersion, { "cmd" } ),
    };

    for ( const auto& result : incompatible ) {
        SupervisorHarness harness;
        harness.supervisor.start( FirstGeneration );
        harness.probe.complete( 0, result );

        CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Incompatible );
        CHECK_FALSE( diagnostic( harness.supervisor.snapshot() ).empty() );
        requireNoEnvironmentChangingWork( harness );
    }
}

TEST_CASE( "a synchronous startup timeout cannot arm a readiness probe after failure",
           "[livecapture][adb][supervisor][startup][timeout][reentrant]" )
{
    ManualProbe probe;
    ManualLauncher launcher;
    ManualStartupLock startupLock;
    FakeAdbKeyStore keyStore;
    ImmediateStartupTimeoutScheduler scheduler;
    AdbServerSupervisor supervisor( supervisorConfig(), probe, launcher, startupLock, keyStore,
                                    scheduler );

    supervisor.start( FirstGeneration );
    probe.complete( 0, absentProbe() );
    startupLock.complete( 0, true );
    probe.complete( 1, absentProbe() );
    REQUIRE( launcher.launches.size() == 1 );
    launcher.emitResult( 0, AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );

    CHECK( supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
    REQUIRE( supervisor.snapshot().error.has_value() );
    CHECK( supervisor.snapshot().error->code == "startup-timeout" );
    CHECK( scheduler.count( AdbServerScheduleKind::StartupTimeout ) == 1 );
    CHECK( scheduler.count( AdbServerScheduleKind::ReadinessProbe ) == 0 );
    CHECK( launcher.wasCleaned( 0 ) );
}

TEST_CASE( "launch failure and readiness timeout preserve actionable diagnostics",
           "[livecapture][adb][supervisor][startup][error]" )
{
    SECTION( "launch failure" )
    {
        SupervisorHarness harness;
        harness.reachLaunch();
        harness.launcher.emitResult( 0, AdbServerLaunchResult{ AdbServerLaunchState::Failed, false,
                                                               "codesign rejected bundled adb" } );

        CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
        REQUIRE( harness.supervisor.snapshot().error.has_value() );
        CHECK( harness.supervisor.snapshot().error->retryPolicy
               == klogg::livecapture::RetryPolicy::Backoff );
        CHECK( diagnostic( harness.supervisor.snapshot() ).find( "codesign" )
               != std::string::npos );
        REQUIRE( harness.events.errors.size() == 1 );
        CHECK( harness.events.errors.front().generation == FirstGeneration );
        CHECK( harness.events.errors.front().epoch == harness.supervisor.snapshot().epoch );
        CHECK( harness.events.errors.front().error.nativeDetail.find( "codesign" )
               != std::string::npos );
        CHECK( harness.startupLock.wasReleased( 0 ) );
    }

    SECTION( "timeout retains last probe failure and cleans an owned pre-ready child" )
    {
        SupervisorHarness harness;
        harness.reachLaunch();
        harness.launcher.emitResult(
            0, AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );
        harness.scheduler.fire( AdbServerScheduleKind::ReadinessProbe );
        harness.probe.complete( 2, failedProbe( "protocol handshake truncated" ) );
        REQUIRE( harness.scheduler.activeCount( AdbServerScheduleKind::ReadinessProbe ) == 1 );

        harness.scheduler.fire( AdbServerScheduleKind::StartupTimeout );

        CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
        REQUIRE( harness.supervisor.snapshot().error.has_value() );
        CHECK( harness.supervisor.snapshot().error->retryPolicy
               == klogg::livecapture::RetryPolicy::Backoff );
        CHECK( diagnostic( harness.supervisor.snapshot() ).find( "timed out" )
               != std::string::npos );
        CHECK( diagnostic( harness.supervisor.snapshot() ).find( "handshake truncated" )
               != std::string::npos );
        CHECK( harness.launcher.wasCleaned( 0 ) );
        CHECK( harness.startupLock.wasReleased( 0 ) );
    }
}

TEST_CASE( "repeated packaged launch failures advance the configured startup backoff",
           "[livecapture][adb][supervisor][startup][backoff]" )
{
    SupervisorHarness harness;
    harness.reachLaunch();
    harness.launcher.emitResult(
        0, AdbServerLaunchResult{ AdbServerLaunchState::Failed, false, "first failure" } );
    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::StartupRetry ) == 10ms );

    harness.scheduler.fire( AdbServerScheduleKind::StartupRetry );
    harness.probe.complete( 2, absentProbe() );
    harness.startupLock.complete( 1, true );
    harness.probe.complete( 3, absentProbe() );
    REQUIRE( harness.launcher.launches.size() == 2u );
    harness.launcher.emitResult(
        1, AdbServerLaunchResult{ AdbServerLaunchState::Failed, false, "second failure" } );

    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::StartupRetry ) == 20ms );
}

TEST_CASE( "synchronous owned launch failure is cleaned after the launcher returns its token",
           "[livecapture][adb][supervisor][startup][ownership][reentrant]" )
{
    ManualProbe probe;
    ImmediateOwnedFailureLauncher launcher;
    ManualStartupLock startupLock;
    FakeAdbKeyStore keyStore;
    ManualScheduler scheduler;
    AdbServerSupervisor supervisor( supervisorConfig(), probe, launcher, startupLock, keyStore,
                                    scheduler );

    supervisor.start( FirstGeneration );
    probe.complete( 0, absentProbe() );
    startupLock.complete( 0, true );
    probe.complete( 1, absentProbe() );

    CHECK( supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
    REQUIRE( supervisor.snapshot().error.has_value() );
    CHECK( supervisor.snapshot().error->nativeDetail.find( "synchronous" ) != std::string::npos );
    CHECK( launcher.cleanupTokens == std::vector<AdbServerToken>{ 1u } );
    CHECK( startupLock.wasReleased( 0 ) );
}

TEST_CASE( "pre-ready child exit is cleaned only when launcher ownership permits",
           "[livecapture][adb][supervisor][startup][ownership]" )
{
    for ( const bool cleanupPermitted : { false, true } ) {
        DYNAMIC_SECTION( "cleanup permitted " << cleanupPermitted )
        {
            SupervisorHarness harness;
            harness.reachLaunch();
            harness.launcher.emitResult(
                0, AdbServerLaunchResult{ AdbServerLaunchState::Started, cleanupPermitted, {} } );
            harness.launcher.emitResult(
                0, AdbServerLaunchResult{ AdbServerLaunchState::Exited, cleanupPermitted,
                                          "bundled adb exited with status 7" } );

            CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
            REQUIRE( harness.supervisor.snapshot().error.has_value() );
            CHECK( harness.supervisor.snapshot().error->retryPolicy
                   == klogg::livecapture::RetryPolicy::Backoff );
            CHECK( diagnostic( harness.supervisor.snapshot() ).find( "status 7" )
                   != std::string::npos );
            CHECK( harness.launcher.wasCleaned( 0 ) == cleanupPermitted );
        }
    }
}

TEST_CASE( "published app-owned server is shared and never killed by tab or app shutdown",
           "[livecapture][adb][supervisor][ownership][shutdown]" )
{
    SupervisorHarness harness;
    harness.publishAppOwnedReady();
    const auto publishedEpoch = harness.supervisor.snapshot().epoch;

    harness.supervisor.stop( FirstGeneration );
    harness.supervisor.stop( FirstGeneration );

    CHECK( harness.launcher.cleanupTokens.empty() );
    REQUIRE( harness.launcher.launches.size() == 1 );
    CHECK( harness.launcher.wasReleased( 0 ) );
    CHECK( harness.supervisor.snapshot().epoch == publishedEpoch );
    REQUIRE( harness.supervisor.snapshot().infrastructure.ownership.has_value() );
    CHECK( *harness.supervisor.snapshot().infrastructure.ownership
           == InfrastructureOwnership::AppShared );
}

TEST_CASE( "Qt launcher refuses PATH resolution even when an adb-named executable is available",
           "[livecapture][adb][supervisor][packaged-path][adapter]" )
{
    const QFileInfo helperInfo( QString::fromUtf8( KLOGG_ADB_SERVER_TEST_HELPER_PATH ) );
    REQUIRE( helperInfo.isAbsolute() );
    ScopedEnvironmentVariable pathEnvironment( QByteArrayLiteral( "PATH" ),
                                               helperInfo.absolutePath().toUtf8() );
    QtAdbServerLauncher launcher;
    std::optional<AdbServerLaunchResult> result;
    const AdbServerLaunchRequest request{
        helperInfo.fileName(),
        { QStringLiteral( "server" ), QStringLiteral( "nodaemon" ) },
        false,
        AdbServerEndpoint{ QHostAddress::LocalHost, 5037 },
    };

    launcher.launch( request,
                     [ &result ]( AdbServerLaunchResult event ) { result = std::move( event ); } );

    REQUIRE( waitForQtCondition( [ &result ] { return result.has_value(); } ) );
    CHECK( result->state == AdbServerLaunchState::Failed );
    CHECK_FALSE( result->cleanupPermitted );
    CHECK( result->diagnostic.find( "explicit executable" ) != std::string::npos );
}

TEST_CASE( "ADB launch observations normalize native text line endings",
           "[livecapture][adb][supervisor][startup][environment][adapter]" )
{
    CHECK( normalizeTextLineEndings( QByteArrayLiteral( "first\nsecond\n" ) )
           == QByteArrayLiteral( "first\nsecond\n" ) );
    CHECK( normalizeTextLineEndings( QByteArrayLiteral( "first\r\nsecond\r\n" ) )
           == QByteArrayLiteral( "first\nsecond\n" ) );
}

TEST_CASE( "Qt launcher uses the exact production server invocation and scrubs endpoint overrides",
           "[livecapture][adb][supervisor][startup][environment][adapter]" )
{
    QTemporaryDir temporaryDirectory;
    REQUIRE( temporaryDirectory.isValid() );
    const auto observationPath
        = temporaryDirectory.filePath( QStringLiteral( "adb-launch-observation" ) );
    ScopedEnvironmentVariable modeEnvironment( QByteArrayLiteral( "KLOGG_ADB_HELPER_MODE" ),
                                               QByteArrayLiteral( "inspect-launch" ) );
    ScopedEnvironmentVariable observationEnvironment(
        QByteArrayLiteral( "KLOGG_ADB_HELPER_OBSERVATION" ), observationPath.toUtf8() );
    ScopedEnvironmentVariable socketEnvironment( QByteArrayLiteral( "ADB_SERVER_SOCKET" ),
                                                 QByteArrayLiteral( "tcp:198.51.100.7:7000" ) );
    ScopedEnvironmentVariable portEnvironment( QByteArrayLiteral( "ADB_SERVER_PORT" ),
                                               QByteArrayLiteral( "7001" ) );
    ScopedEnvironmentVariable androidPortEnvironment(
        QByteArrayLiteral( "ANDROID_ADB_SERVER_PORT" ), QByteArrayLiteral( "7002" ) );
    ScopedEnvironmentVariable addressEnvironment( QByteArrayLiteral( "ANDROID_ADB_SERVER_ADDRESS" ),
                                                  QByteArrayLiteral( "198.51.100.8" ) );
    ScopedEnvironmentVariable vendorKeysEnvironment( QByteArrayLiteral( "ADB_VENDOR_KEYS" ),
                                                     QByteArrayLiteral( "/untrusted/adbkey" ) );
    ScopedEnvironmentVariable traceEnvironment( QByteArrayLiteral( "ADB_TRACE" ),
                                                QByteArrayLiteral( "sockets" ) );
    QtAdbServerLauncher launcher;
    std::vector<AdbServerLaunchResult> results;

    launcher.launch( testHelperLaunchRequest(), [ &results ]( AdbServerLaunchResult result ) {
        results.push_back( std::move( result ) );
    } );

    const auto terminal = waitForTerminalLaunchResult( results );
    const auto observation = normalizeTextLineEndings( readFile( observationPath ) );
    CHECK( observation.contains( "argc=2\nargv0=server\nargv1=nodaemon\n" ) );
    CHECK( observation.contains( "ADB_SERVER_SOCKET=tcp:5037\n" ) );
    CHECK_FALSE( observation.contains( "ADB_SERVER_SOCKET=tcp:127.0.0.1:5037\n" ) );
    CHECK( observation.contains( "ADB_SERVER_PORT=<unset>\n" ) );
    CHECK( observation.contains( "ANDROID_ADB_SERVER_PORT=<unset>\n" ) );
    CHECK( observation.contains( "ANDROID_ADB_SERVER_ADDRESS=<unset>\n" ) );
    CHECK( observation.contains( "ADB_VENDOR_KEYS=<unset>\n" ) );
    CHECK( observation.contains( "ADB_TRACE=sockets\n" ) );
    CHECK( terminal.state == AdbServerLaunchState::Exited );
    CHECK( terminal.diagnostic.find( "code 0" ) != std::string::npos );
}

TEST_CASE( "Qt launcher preserves recognizable fatal stderr from early server termination",
           "[livecapture][adb][supervisor][startup][stderr][adapter]" )
{
    const std::vector<std::pair<QByteArray, std::string>> scenarios{
        { QByteArrayLiteral( "fatal-exit" ), FatalSocketDiagnostic },
        { QByteArrayLiteral( "fatal-crash" ), FatalCrashDiagnostic },
    };

    for ( const auto& scenario : scenarios ) {
        DYNAMIC_SECTION( scenario.first.constData() )
        {
            ScopedEnvironmentVariable modeEnvironment( QByteArrayLiteral( "KLOGG_ADB_HELPER_MODE" ),
                                                       scenario.first );
            QtAdbServerLauncher launcher;
            std::vector<AdbServerLaunchResult> results;

            launcher.launch( testHelperLaunchRequest(),
                             [ &results ]( AdbServerLaunchResult result ) {
                                 results.push_back( std::move( result ) );
                             } );

            const auto terminal = waitForTerminalLaunchResult( results );
            CHECK( terminal.state != AdbServerLaunchState::Started );
            CHECK( terminal.diagnostic.find( scenario.second ) != std::string::npos );
            CHECK( terminal.diagnostic.size() <= MaximumLaunchDiagnosticBytes );
        }
    }
}

TEST_CASE( "Qt launcher continuously drains verbose stderr and retains a bounded fatal tail",
           "[livecapture][adb][supervisor][startup][stderr][bounded][adapter]" )
{
    ScopedEnvironmentVariable modeEnvironment( QByteArrayLiteral( "KLOGG_ADB_HELPER_MODE" ),
                                               QByteArrayLiteral( "large-stderr" ) );
    QtAdbServerLauncher launcher;
    std::vector<AdbServerLaunchResult> results;

    launcher.launch( testHelperLaunchRequest(), [ &results ]( AdbServerLaunchResult result ) {
        results.push_back( std::move( result ) );
    } );

    const auto terminal = waitForTerminalLaunchResult( results );
    CHECK( terminal.state != AdbServerLaunchState::Started );
    CHECK( terminal.diagnostic.find( FatalLargeOutputDiagnostic ) != std::string::npos );
    CHECK( terminal.diagnostic.size() <= MaximumLaunchDiagnosticBytes );
}

TEST_CASE( "published Qt launcher process survives launcher destruction and drains output",
           "[livecapture][adb][supervisor][ownership][shutdown][adapter]" )
{
    AdbProgressFixture helper;
    {
        QtAdbServerLauncher launcher;
        const auto token = helper.start( launcher );
        helper.requireObservation( [ & ]( const auto& ) {
            return helper.result && helper.result->state == AdbServerLaunchState::Started;
        } );
        helper.requireObservation( []( const auto& observed ) { return observed.progress > 0u; } );
        CHECK_FALSE( helper.observe().acknowledged );
        launcher.release( token );
    }

    // This request does not exist until AFTER destruction. The acknowledgement
    // follows fresh flooding, so pre-destruction progress cannot satisfy it.
    helper.request( QStringLiteral( ".after-destruction" ),
                    QByteArrayLiteral( "after-destruction\n" ) );
    helper.requireObservation( []( const auto& observed ) { return observed.acknowledged; } );
    helper.stopAndWait();
}

TEST_CASE( "Qt helper keeps committed progress while a partial publication is held",
           "[livecapture][adb][supervisor][progress][adapter]" )
{
    AdbProgressFixture helper( QByteArrayLiteral( "partial-progress" ) );
    QtAdbServerLauncher launcher;
    helper.start( launcher );
    helper.requireObservation( []( const auto& observed ) { return observed.progress == 1u; } );
    helper.request( QStringLiteral( ".begin-partial" ) );
    helper.requireObservation( [ & ]( const auto& ) {
        return readHelperRecords( helper.progressPath + QStringLiteral( ".partial-ready" ), 64 )
                   .records
               == QByteArrayLiteral( "ready\n" );
    } );
    // The child is held after flushing an unterminated record, not by a sleep.
    const auto partial = helper.observe();
    INFO( partial.describe() );
    INFO( helper.describe() );
    CHECK( partial.progress == 1u );
    CHECK( partial.progressFile.state == "partial" );
    CHECK( partial.progressFile.records == QByteArrayLiteral( "1\n" ) );
    CHECK( partial.statusFile.records
           == QByteArrayLiteral( "phase main-entered\nphase streaming\nphase partial-held\n" ) );
    CHECK_FALSE( partial.acknowledged );
    helper.request( QStringLiteral( ".complete-partial" ) );
    helper.requireObservation( []( const auto& observed ) { return observed.progress >= 2u; } );
    helper.stopAndWait();
}

TEST_CASE( "read-only PAL open distinguishes missing and hard failures without losing ownership",
           "[livecapture][adb][supervisor][progress][platform]" )
{
    using klogg::platform::ReadOnlyFileOpenStatus;
    QTemporaryDir directory;
    REQUIRE( directory.isValid() );
    const auto path = directory.filePath( QStringLiteral( "publication" ) );
    QFile missing( path );
    const auto absent = klogg::platform::openFileReadOnly( missing );
    CHECK( absent.status == ReadOnlyFileOpenStatus::Missing );
    CHECK_FALSE( absent.error.isEmpty() );
    CHECK_FALSE( missing.isOpen() );
    CHECK_FALSE( QFileInfo::exists( path ) );
    QFile unnamed;
    const auto invalid = klogg::platform::openFileReadOnly( unnamed );
    CHECK( invalid.status == ReadOnlyFileOpenStatus::Failed );
    CHECK_FALSE( invalid.error.isEmpty() );
    CHECK_FALSE( unnamed.isOpen() );

    QFile writer( path );
    REQUIRE( writer.open( QIODevice::WriteOnly ) );
    REQUIRE( writer.write( "1\n" ) == 2 );
    writer.close();
    const auto opened = klogg::platform::openFileReadOnly( missing );
    REQUIRE( opened.status == ReadOnlyFileOpenStatus::Opened );
    CHECK( opened.error.isEmpty() );
    const auto descriptor = missing.handle();
    REQUIRE( descriptor >= 0 );
    const auto alreadyOpen = klogg::platform::openFileReadOnly( missing );
    CHECK( alreadyOpen.status == ReadOnlyFileOpenStatus::Failed );
    CHECK( missing.isOpen() );
    CHECK( missing.handle() == descriptor );
    CHECK( missing.readAll() == QByteArrayLiteral( "1\n" ) );
    CHECK( missing.error() == QFileDevice::NoError );
    missing.close();
    CHECK_FALSE( missing.isOpen() );
    CHECK( missing.handle() == -1 );

    QFile directoryFile( directory.path() );
    const auto directoryOpen = klogg::platform::openFileReadOnly( directoryFile );
    CHECK( directoryOpen.status != ReadOnlyFileOpenStatus::Missing );
    if ( directoryOpen.status == ReadOnlyFileOpenStatus::Opened ) {
        directoryFile.read( 1 );
        CHECK( directoryFile.error() != QFileDevice::NoError );
    }
    else {
        CHECK_FALSE( directoryOpen.error.isEmpty() );
    }
}

TEST_CASE( "Qt helper missing publication stays pending when created after a failed open",
           "[livecapture][adb][supervisor][progress][startup-race]" )
{
    QTemporaryDir directory;
    REQUIRE( directory.isValid() );
    const std::vector<std::pair<QString, QByteArray>> publications{
        { directory.filePath( QStringLiteral( "heartbeat" ) ), QByteArrayLiteral( "1\n" ) },
        { directory.filePath( QStringLiteral( "status" ) ),
          QByteArrayLiteral( "phase main-entered\n" ) },
    };
    for ( const auto& publication : publications ) {
        DYNAMIC_SECTION( QFileInfo( publication.first ).fileName().toStdString() )
        {
            bool publishedAfterFailure = false;
            const auto observed = readHelperRecords( publication.first, 4096, [ & ] {
                REQUIRE_FALSE( QFileInfo::exists( publication.first ) );
                QFile writer( publication.first );
                REQUIRE( writer.open( QIODevice::WriteOnly ) );
                REQUIRE( writer.write( publication.second ) == publication.second.size() );
                writer.close();
                publishedAfterFailure = true;
                // Classification must retain the failed open's error, not a
                // later operation's errno or the now-existing pathname.
                errno = EACCES;
            } );
            REQUIRE( publishedAfterFailure );
            INFO( "read=" << observed.state << " error=" << observed.error );
            CHECK( observed.state == "missing" );
            CHECK_FALSE( observed.failed() );
            CHECK( observed.records.isEmpty() );
            const auto committed = readHelperRecords( publication.first, 4096 );
            CHECK( committed.state == "complete" );
            CHECK( committed.records == publication.second );
        }
    }
}

TEST_CASE( "Qt helper keeps genuine open failures fatal when the pathname is absent",
           "[livecapture][adb][supervisor][progress][startup-race]" )
{
    QTemporaryDir directory;
    REQUIRE( directory.isValid() );
    // All supported local filesystems reject this oversized single component;
    // unlike a missing publication, it cannot become valid by waiting.
    const auto path = directory.filePath( QString( 1024, QLatin1Char( 'x' ) ) );
    const auto observed = readHelperRecords( path, 64 );
    INFO( "read=" << observed.state << " error=" << observed.error );
    CHECK( observed.state == "open-error" );
    CHECK( observed.failed() );
    CHECK_FALSE( observed.error.empty() );
    CHECK( observed.records.isEmpty() );
}

TEST_CASE( "Qt helper observation reads Unicode paths with unchanged record bounds",
           "[livecapture][adb][supervisor][progress]" )
{
    QTemporaryDir directory;
    REQUIRE( directory.isValid() );
    const auto path = directory.filePath( QStringLiteral( "status-" ) + QChar( 0x4e2d )
                                          + QChar( 0x00e9 ) );
    const auto record = QByteArrayLiteral( "phase main-entered\n" );
    QFile writer( path );
    REQUIRE( writer.open( QIODevice::WriteOnly ) );
    REQUIRE( writer.write( record ) == record.size() );
    writer.close();
    const auto observed = readHelperRecords( path, 4096 );
    CHECK( observed.state == "complete" );
    CHECK( observed.records == record );
    CHECK_FALSE( observed.failed() );
    const auto bounded = readHelperRecords( path, 4 );
    CHECK( bounded.state == "over-budget" );
    CHECK( bounded.records.isEmpty() );
    CHECK( bounded.failed() );
}

TEST_CASE( "Qt helper observations distinguish missing partial invalid and failed publication",
           "[livecapture][adb][supervisor][progress]" )
{
    AdbProgressFixture helper;
    const auto write = []( const QString& path, const QByteArray& bytes ) {
        QFile file( path );
        REQUIRE( file.open( QIODevice::WriteOnly ) );
        REQUIRE( file.write( bytes ) == bytes.size() );
        file.close();
    };
    CHECK( helper.observe().progressFile.state == "missing" );
    CHECK( helper.observe().statusFile.state == "missing" );
    CHECK( helper.observe().phase == "unobserved" );
    write( helper.progressPath, QByteArrayLiteral( "1\n2" ) );
    write( helper.statusPath, QByteArrayLiteral( "phase main-entered\nack after-destruction" ) );
    CHECK( helper.observe().progress == 1u );
    CHECK_FALSE( helper.observe().acknowledged );
    CHECK( helper.observe().statusFile.state == "partial" );
    write( helper.progressPath, QByteArrayLiteral( "1\n2\n" ) );
    write( helper.statusPath, QByteArrayLiteral( "phase main-entered\nack after-destruction\n" ) );
    CHECK( helper.observe().progress == 2u );
    CHECK( helper.observe().acknowledged );
    // The helper and Qt control writers use binary LF framing on every OS.
    // Reject CRLF consistently in phase, acknowledgement and numeric records.
    for ( const auto& record : { QByteArrayLiteral( "phase main-entered\r\n" ),
                                 QByteArrayLiteral( "ack after-destruction\r\n" ) } ) {
        write( helper.statusPath, record );
        CHECK( helper.observe().statusFile.state == "invalid-record" );
    }
    write( helper.progressPath, QByteArrayLiteral( "1\r\n" ) );
    CHECK( helper.observe().progressFile.state == "invalid-record" );
    write( helper.progressPath, QByteArrayLiteral( "1\n1\n" ) );
    CHECK( helper.observe().progressFile.state == "invalid-record" );
    CHECK( helper.observe().failed() );
    write( helper.progressPath, QByteArray( 64 * 1024 + 1, '1' ) );
    CHECK( helper.observe().progressFile.state == "over-budget" );
    write( helper.progressPath, QByteArrayLiteral( "1\n" ) );
    write( helper.statusPath, QByteArrayLiteral( "terminal error progress-write errno=5\n" ) );
    CHECK( helper.observe().failed() );
    CHECK( helper.observe().terminal == "error progress-write errno=5" );
    REQUIRE( QFile::remove( helper.progressPath ) );
    REQUIRE( QDir{}.mkdir( helper.progressPath ) );
    CHECK( helper.observe().progressFile.failed() );
}

TEST_CASE( "Qt helper reports publication and terminal IO failures explicitly",
           "[livecapture][adb][supervisor][progress][adapter]" )
{
    QByteArray mode = QByteArrayLiteral( "progress" );
    std::string expected;
    bool progressDirectory = false;
    bool statusDirectory = false;
    bool stopAfterProgress = false;
    bool invalidRequest = false;
    SECTION( "control framing" )
    {
        mode = "partial-progress";
        invalidRequest = true;
        expected = "control-invalid";
    }
    SECTION( "progress open" )
    {
        progressDirectory = true;
        expected = "progress-open";
    }
    SECTION( "progress write" )
    {
        mode = "fail-progress-write";
        expected = "progress-write";
    }
    SECTION( "status open" )
    {
        statusDirectory = true;
        expected = "status-open";
    }
    SECTION( "terminal write" )
    {
        mode = "fail-terminal-write";
        stopAfterProgress = true;
        expected = "status-write";
    }
    AdbProgressFixture helper( mode );
    if ( progressDirectory ) {
        REQUIRE( QDir{}.mkdir( helper.progressPath ) );
    }
    if ( statusDirectory ) {
        REQUIRE( QDir{}.mkdir( helper.statusPath ) );
    }
    QtAdbServerLauncher launcher;
    helper.start( launcher );
    if ( invalidRequest ) {
        helper.requireObservation( []( const auto& observed ) { return observed.progress == 1u; } );
        helper.request( QStringLiteral( ".begin-partial" ), QByteArrayLiteral( "continue\r\n" ) );
    }
    if ( stopAfterProgress ) {
        helper.requireObservation( []( const auto& observed ) { return observed.progress > 0u; } );
        helper.requestStop();
    }
    const auto finished
        = waitForQtCondition( [ & ] { return helper.processObservation->finished; } );
    INFO( helper.observe().describe() );
    INFO( helper.describe() );
    REQUIRE( finished );
    REQUIRE( helper.result.has_value() );
    CHECK( helper.result->state == AdbServerLaunchState::Exited );
    CHECK( helper.processObservation->exitCode == 4 );
    CHECK( helper.result->diagnostic.find( expected ) != std::string::npos );
    CHECK( helper.observe().failed() );
}

TEST_CASE( "Qt helper fixture reaps a released child held at a publication barrier",
           "[livecapture][adb][supervisor][progress][adapter]" )
{
    std::shared_ptr<HelperProcessObservation> terminal;
    QPointer<QProcess> child;
    {
        AdbProgressFixture helper( QByteArrayLiteral( "partial-progress" ) );
        QtAdbServerLauncher launcher;
        const auto token = helper.start( launcher );
        helper.requireObservation( []( const auto& observed ) { return observed.progress == 1u; } );
        terminal = helper.processObservation;
        child = launcher.findChild<QProcess*>();
        launcher.release( token );
    }
    CHECK( terminal->finished );
    // Rescue only this fixture's own child if the cleanup contract regresses.
    if ( child != nullptr && child->state() != QProcess::NotRunning ) {
        child->kill();
        REQUIRE( child->waitForFinished( -1 ) );
    }
}

TEST_CASE( "server disappearance and replacement advance epoch and use bounded injected backoff",
           "[livecapture][adb][supervisor][reconnect][epoch]" )
{
    SupervisorHarness harness;
    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, readyProbe() );
    const auto firstEpoch = harness.supervisor.snapshot().epoch;
    REQUIRE( harness.scheduler.activeCount( AdbServerScheduleKind::HealthProbe ) == 1 );

    harness.scheduler.fire( AdbServerScheduleKind::HealthProbe );
    harness.probe.complete( 1, absentProbe( "server disappeared" ) );
    CHECK( harness.supervisor.snapshot().epoch == firstEpoch + 1u );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::RetryWait );
    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::ReconnectBackoff ) == 10ms );

    harness.scheduler.fire( AdbServerScheduleKind::ReconnectBackoff );
    harness.probe.complete( 2, failedProbe( "still unavailable" ) );
    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::ReconnectBackoff ) == 20ms );
    harness.scheduler.fire( AdbServerScheduleKind::ReconnectBackoff );
    harness.probe.complete( 3, failedProbe( "still unavailable" ) );
    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::ReconnectBackoff ) == 40ms );
    harness.scheduler.fire( AdbServerScheduleKind::ReconnectBackoff );
    harness.probe.complete( 4, failedProbe( "still unavailable" ) );
    CHECK( harness.scheduler.lastDelay( AdbServerScheduleKind::ReconnectBackoff ) == 40ms );
    harness.scheduler.fire( AdbServerScheduleKind::ReconnectBackoff );
    harness.probe.complete( 5, readyProbe( ReplacementIdentity ) );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
    CHECK( harness.supervisor.snapshot().epoch == firstEpoch + 1u );
    CHECK( harness.supervisor.snapshot().serverIdentity == ReplacementIdentity );
    REQUIRE( harness.supervisor.snapshot().infrastructure.ownership.has_value() );
    CHECK( *harness.supervisor.snapshot().infrastructure.ownership
           == InfrastructureOwnership::ExternalShared );

    harness.scheduler.fire( AdbServerScheduleKind::HealthProbe );
    harness.probe.complete( 6, readyProbe( FirstIdentity ) );
    CHECK( harness.supervisor.snapshot().epoch == firstEpoch + 2u );
    CHECK( harness.supervisor.snapshot().serverIdentity == FirstIdentity );
}

TEST_CASE( "stale probe timer and launch callbacks cannot mutate a newer supervisor run",
           "[livecapture][adb][supervisor][generation][stale]" )
{
    SECTION( "probe callback" )
    {
        SupervisorHarness harness;
        harness.supervisor.start( FirstGeneration );
        harness.supervisor.stop( FirstGeneration );
        harness.supervisor.start( SecondGeneration );
        REQUIRE( harness.probe.requests.size() == 2 );
        const auto stateEventCountBeforeStaleProbe = harness.events.states.size();

        harness.probe.completeEvenIfCancelled( 0, readyProbe( "stale" ) );
        CHECK( harness.events.states.size() == stateEventCountBeforeStaleProbe );
        CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
        CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );
        CHECK( harness.supervisor.snapshot().serverIdentity.empty() );

        harness.probe.complete( 1, readyProbe( "current" ) );
        CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
        CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
        CHECK( harness.supervisor.snapshot().serverIdentity == "current" );
        REQUIRE_FALSE( harness.events.states.empty() );
        CHECK( harness.events.states.back().generation == SecondGeneration );
    }

    SECTION( "readiness timer and launch callback" )
    {
        SupervisorHarness harness;
        harness.reachLaunch();
        harness.launcher.emitResult(
            0, AdbServerLaunchResult{ AdbServerLaunchState::Started, true, {} } );
        const auto staleTimer
            = harness.scheduler.lastIndex( AdbServerScheduleKind::ReadinessProbe );

        harness.supervisor.stop( FirstGeneration );
        REQUIRE( harness.launcher.wasCleaned( 0 ) );
        harness.supervisor.start( SecondGeneration );
        const auto currentProbeCount = harness.probe.requests.size();
        const auto stateEventCountBeforeStaleCallbacks = harness.events.states.size();
        const auto errorBeforeStaleCallbacks = harness.supervisor.snapshot().error;

        harness.scheduler.fireEvenIfCancelled( staleTimer );
        harness.launcher.emitResultEvenIfCleaned(
            0,
            AdbServerLaunchResult{ AdbServerLaunchState::Failed, true, "stale child callback" } );

        CHECK( harness.probe.requests.size() == currentProbeCount );
        CHECK( harness.events.states.size() == stateEventCountBeforeStaleCallbacks );
        CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
        CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );
        CHECK( harness.supervisor.snapshot().error.has_value()
               == errorBeforeStaleCallbacks.has_value() );
        if ( errorBeforeStaleCallbacks.has_value() ) {
            CHECK( harness.supervisor.snapshot().error->nativeDetail
                   == errorBeforeStaleCallbacks->nativeDetail );
        }
        CHECK( harness.events.errors.empty() );
    }
}

TEST_CASE( "health probes preserve the published ready state until a result arrives",
           "[livecapture][adb][supervisor][health][state]" )
{
    SupervisorHarness harness;
    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, readyProbe() );
    const auto readyEpoch = harness.supervisor.snapshot().epoch;
    const auto readyStateCount = harness.events.states.size();

    harness.scheduler.fire( AdbServerScheduleKind::HealthProbe );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
    CHECK( harness.supervisor.snapshot().infrastructure.status == InfrastructureStatus::Ready );
    CHECK( harness.supervisor.snapshot().epoch == readyEpoch );
    CHECK( harness.events.states.size() == readyStateCount );
    REQUIRE( harness.probe.requests.size() == 2 );
    harness.probe.complete( 1, readyProbe() );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
}

TEST_CASE( "an incompatible health response invalidates the previously published server",
           "[livecapture][adb][supervisor][health][compatibility][epoch]" )
{
    SupervisorHarness harness;
    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, readyProbe() );
    const auto readyEpoch = harness.supervisor.snapshot().epoch;

    harness.scheduler.fire( AdbServerScheduleKind::HealthProbe );
    harness.probe.complete( 1,
                            readyProbe( ReplacementIdentity, SupportedAdbProtocolVersion - 1u ) );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Incompatible );
    CHECK( harness.supervisor.snapshot().epoch == readyEpoch + 1u );
    CHECK( harness.supervisor.snapshot().serverIdentity.empty() );
    CHECK( harness.supervisor.snapshot().protocolVersion == 0u );
    CHECK_FALSE( harness.supervisor.snapshot().infrastructure.ownership.has_value() );
}

TEST_CASE( "stopping a launch before its started callback cleans the owned process token",
           "[livecapture][adb][supervisor][startup][ownership][race]" )
{
    SupervisorHarness harness;
    harness.reachLaunch();
    REQUIRE( harness.launcher.launches.size() == 1 );

    harness.supervisor.stop( FirstGeneration );

    CHECK( harness.launcher.wasCleaned( 0 ) );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Stopped );
    harness.launcher.emitResultEvenIfCleaned(
        0, AdbServerLaunchResult{ AdbServerLaunchState::Started, true, "stale start" } );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Stopped );
}

TEST_CASE( "a stale acquired startup lock callback releases the lease after cancellation",
           "[livecapture][adb][supervisor][lock][generation][stale]" )
{
    SupervisorHarness harness;
    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    REQUIRE( harness.startupLock.requests.size() == 1 );

    harness.supervisor.stop( FirstGeneration );
    harness.startupLock.completeEvenIfCancelled( 0, true );

    CHECK( harness.startupLock.wasReleased( 0 ) );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Stopped );
}

TEST_CASE( "a startup lock acquired after supervisor destruction is still released",
           "[livecapture][adb][supervisor][lock][shutdown][stale]" )
{
    ManualProbe probe;
    ManualLauncher launcher;
    ManualStartupLock startupLock;
    FakeAdbKeyStore keyStore;
    ManualScheduler scheduler;
    {
        AdbServerSupervisor supervisor( supervisorConfig(), probe, launcher, startupLock, keyStore,
                                        scheduler );
        supervisor.start( FirstGeneration );
        probe.complete( 0, absentProbe() );
        REQUIRE( startupLock.requests.size() == 1 );
    }

    startupLock.completeEvenIfCancelled( 0, true );

    CHECK( startupLock.wasReleased( 0 ) );
}

TEST_CASE( "permanent startup lock failures stop instead of retrying as contention",
           "[livecapture][adb][supervisor][lock][error]" )
{
    SupervisorHarness harness;
    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    REQUIRE( harness.startupLock.requests.size() == 1 );

    harness.startupLock.completeWithFailure( 0, "permission denied creating lock file" );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Failed );
    REQUIRE( harness.supervisor.snapshot().error.has_value() );
    CHECK( harness.supervisor.snapshot().error->code == "startup-lock-failed" );
    CHECK( harness.supervisor.snapshot().error->nativeDetail.find( "permission denied" )
           != std::string::npos );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::LockRetry ) == 0 );
    CHECK( harness.probe.requests.size() == 1 );
}

TEST_CASE( "reentrant stop from a starting state prevents packaged process creation",
           "[livecapture][adb][supervisor][startup][reentrant]" )
{
    SupervisorHarness harness;
    QObject::connect( &harness.supervisor, &AdbServerSupervisor::stateChanged,
                      [ &harness ]( Generation generation, std::uint64_t,
                                    const AdbServerSupervisorSnapshot& snapshot ) {
                          if ( snapshot.status == AdbServerSupervisorStatus::Starting ) {
                              harness.supervisor.stop( generation );
                          }
                      } );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    harness.startupLock.complete( 0, true );
    harness.probe.complete( 1, absentProbe() );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Stopped );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.startupLock.wasReleased( 0 ) );
}

TEST_CASE( "reentrant stop while requesting key consent suppresses the stale consent signal",
           "[livecapture][adb][supervisor][keys][consent][reentrant]" )
{
    SupervisorHarness harness;
    harness.keyStore.inspection.state = AdbServerStandardKeyState::Absent;
    QObject::connect( &harness.supervisor, &AdbServerSupervisor::stateChanged,
                      [ &harness ]( Generation generation, std::uint64_t,
                                    const AdbServerSupervisorSnapshot& snapshot ) {
                          if ( snapshot.status
                               == AdbServerSupervisorStatus::AwaitingKeyGenerationConsent ) {
                              harness.supervisor.stop( generation );
                          }
                      } );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, absentProbe() );
    harness.startupLock.complete( 0, true );
    harness.probe.complete( 1, absentProbe() );

    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Stopped );
    CHECK( harness.events.consentRequests.empty() );
    CHECK( harness.launcher.launches.empty() );
    CHECK( harness.startupLock.wasReleased( 0 ) );
}

TEST_CASE( "reentrant restart from ready state does not arm a stale health probe",
           "[livecapture][adb][supervisor][health][reentrant][generation]" )
{
    SupervisorHarness harness;
    QObject::connect(
        &harness.supervisor, &AdbServerSupervisor::stateChanged,
        [ &harness ]( Generation, std::uint64_t, const AdbServerSupervisorSnapshot& snapshot ) {
            if ( snapshot.generation == FirstGeneration
                 && snapshot.status == AdbServerSupervisorStatus::Ready ) {
                harness.supervisor.start( SecondGeneration );
            }
        } );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, readyProbe() );

    CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::HealthProbe ) == 0 );
    REQUIRE( harness.probe.requests.size() == 2 );
    harness.probe.complete( 1, readyProbe( ReplacementIdentity ) );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
}

TEST_CASE( "reentrant restart after server loss does not arm a stale reconnect",
           "[livecapture][adb][supervisor][reconnect][reentrant][generation]" )
{
    SupervisorHarness harness;
    QObject::connect(
        &harness.supervisor, &AdbServerSupervisor::stateChanged,
        [ &harness ]( Generation, std::uint64_t, const AdbServerSupervisorSnapshot& snapshot ) {
            if ( snapshot.generation == FirstGeneration
                 && snapshot.status == AdbServerSupervisorStatus::RetryWait ) {
                harness.supervisor.start( SecondGeneration );
            }
        } );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, readyProbe() );
    harness.scheduler.fire( AdbServerScheduleKind::HealthProbe );
    harness.probe.complete( 1, absentProbe( "server disappeared" ) );

    CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::ReconnectBackoff ) == 0 );
    REQUIRE( harness.probe.requests.size() == 3 );
    harness.probe.complete( 2, readyProbe( ReplacementIdentity ) );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
}

TEST_CASE( "reentrant restart from failed state suppresses the stale error signal",
           "[livecapture][adb][supervisor][error][reentrant][generation]" )
{
    SupervisorHarness harness;
    QObject::connect(
        &harness.supervisor, &AdbServerSupervisor::stateChanged,
        [ &harness ]( Generation, std::uint64_t, const AdbServerSupervisorSnapshot& snapshot ) {
            if ( snapshot.generation == FirstGeneration
                 && snapshot.status == AdbServerSupervisorStatus::Failed ) {
                harness.supervisor.start( SecondGeneration );
            }
        } );

    harness.supervisor.start( FirstGeneration );
    harness.probe.complete( 0, failedProbe( "malformed smart-socket response" ) );

    CHECK( harness.supervisor.snapshot().generation == SecondGeneration );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Probing );
    CHECK( harness.events.errors.empty() );
    REQUIRE( harness.probe.requests.size() == 2 );
    harness.probe.complete( 1, readyProbe( ReplacementIdentity ) );
    CHECK( harness.supervisor.snapshot().status == AdbServerSupervisorStatus::Ready );
}

TEST_CASE( "invalid supervisor configuration uses configuration error taxonomy",
           "[livecapture][adb][supervisor][validation][error]" )
{
    auto config = supervisorConfig();
    config.packagedServerPath = QStringLiteral( "adb" );
    SupervisorHarness harness( config );

    harness.supervisor.start( FirstGeneration );
    REQUIRE( harness.probe.requests.size() == 1u );
    harness.probe.complete( 0, absentProbe() );

    CHECK( harness.supervisor.snapshot().status
           == AdbServerSupervisorStatus::InvalidConfiguration );
    REQUIRE( harness.supervisor.snapshot().error.has_value() );
    CHECK( harness.supervisor.snapshot().error->category
           == klogg::livecapture::ErrorCategory::Configuration );
    CHECK( harness.supervisor.snapshot().error->scope
           == klogg::livecapture::ErrorScope::Infrastructure );
    CHECK( harness.supervisor.snapshot().error->retryPolicy
           == klogg::livecapture::RetryPolicy::Never );
    CHECK( harness.scheduler.activeCount( AdbServerScheduleKind::StartupRetry ) == 0u );
}

TEST_CASE( "startup lock never steals an old lease from a live process",
           "[livecapture][adb][supervisor][lock][stale][adapter]" )
{
    QTemporaryDir temporaryDirectory;
    REQUIRE( temporaryDirectory.isValid() );
    const auto lockPath = temporaryDirectory.filePath( QStringLiteral( "adb-server.lock" ) );
    const auto templatePath = temporaryDirectory.filePath( QStringLiteral( "template.lock" ) );
    QLockFile templateLock( templatePath );
    templateLock.setStaleLockTime( 0 );
    REQUIRE( templateLock.tryLock( 0 ) );
    QFile templateFile( templatePath );
    REQUIRE( templateFile.open( QIODevice::ReadOnly ) );
    const auto liveProcessRecord = templateFile.readAll();
    templateFile.close();
    templateLock.unlock();

    QFile lockFile( lockPath );
    REQUIRE( lockFile.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
    REQUIRE( lockFile.write( liveProcessRecord ) == liveProcessRecord.size() );
    REQUIRE( lockFile.setFileTime( QDateTime::currentDateTimeUtc().addSecs( -60 ),
                                   QFileDevice::FileModificationTime ) );
    lockFile.close();

    QtAdbServerStartupLock startupLock;
    std::optional<AdbServerStartupLockResult> result;
    const auto token
        = startupLock.acquire( lockPath, [ &result ]( AdbServerStartupLockResult completed ) {
              result = std::move( completed );
          } );

    REQUIRE( waitForQtCondition( [ &result ] { return result.has_value(); } ) );
    CHECK( result->state == AdbServerStartupLockState::Contended );
    startupLock.cancel( token );
    CHECK( QFile::remove( lockPath ) );
}

TEST_CASE( "startup lock adapter distinguishes permanent path failures from contention",
           "[livecapture][adb][supervisor][lock][error][adapter]" )
{
    QTemporaryDir temporaryDirectory;
    REQUIRE( temporaryDirectory.isValid() );
    const auto blockerPath = temporaryDirectory.filePath( QStringLiteral( "not-a-directory" ) );
    QFile blocker( blockerPath );
    REQUIRE( blocker.open( QIODevice::WriteOnly ) );
    blocker.close();

    QtAdbServerStartupLock startupLock;
    std::optional<AdbServerStartupLockResult> result;
    startupLock.acquire(
        QDir( blockerPath ).filePath( QStringLiteral( "adb-server.lock" ) ),
        [ &result ]( AdbServerStartupLockResult completed ) { result = std::move( completed ); } );

    REQUIRE( waitForQtCondition( [ &result ] { return result.has_value(); } ) );
    CHECK( result->state == AdbServerStartupLockState::Failed );
    CHECK_FALSE( result->diagnostic.empty() );
}

TEST_CASE( "standard ADB private keys are restricted to owner read and write permissions",
           "[livecapture][adb][supervisor][keys][security]" )
{
    QTemporaryDir temporaryDirectory;
    REQUIRE( temporaryDirectory.isValid() );
    const auto keyDirectory = temporaryDirectory.filePath( QStringLiteral( ".android" ) );
    REQUIRE( QDir().mkpath( keyDirectory ) );
    const auto keyPath = QDir( keyDirectory ).filePath( QStringLiteral( "adbkey" ) );
    QFile keyFile( keyPath );
    REQUIRE( keyFile.open( QIODevice::WriteOnly ) );
    REQUIRE( keyFile.write( "private-key-material" ) > 0 );
    keyFile.close();
    REQUIRE( QFile::setPermissions( keyPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                 | QFileDevice::ReadGroup | QFileDevice::WriteGroup
                                                 | QFileDevice::ReadOther ) );

    StandardAdbKeyStore keyStore( keyPath );
    const auto inspection = keyStore.inspectStandardKey();

    CHECK( inspection.state == AdbServerStandardKeyState::Present );
    CHECK( klogg::platform::ownerOnlyAccessIsEnforced( keyDirectory ) );
    CHECK( klogg::platform::ownerOnlyAccessIsEnforced( keyPath ) );
}

TEST_CASE( "standard ADB key generation prepares an owner-only directory",
           "[livecapture][adb][supervisor][keys][security]" )
{
    QTemporaryDir temporaryDirectory;
    REQUIRE( temporaryDirectory.isValid() );
    const auto keyDirectory = temporaryDirectory.filePath( QStringLiteral( ".android" ) );
    const auto keyPath = QDir( keyDirectory ).filePath( QStringLiteral( "adbkey" ) );

    StandardAdbKeyStore keyStore( keyPath );
    const auto generation = keyStore.generateStandardKey();

    REQUIRE( generation.generated );
    CHECK( klogg::platform::ownerOnlyAccessIsEnforced( keyDirectory ) );
}
