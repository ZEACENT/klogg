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

#include <catch2/catch.hpp>

#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QGroupBox>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QSemaphore>
#include <QSettings>
#include <QSpinBox>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QUuid>
#include <QWidget>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <sstream>

#include "adbdevicelistprovider.h"
#include "adblogcatdialog.h"
#include "adblogcatsource.h"
#include "adbprocesstransport.h"
#include "adbsmartsockettransport.h"
#include "commandargumenttokenizer.h"
#include "configuration.h"
#include "highlighterset.h"
#include "ioslogdialog.h"
#include "ioslogprocesstransport.h"
#include "livesourcetransport.h"
#include "livestreamfilesink.h"
#include "logdata.h"
#include "optionsdialog.h"
#include "process_observation.h"
#include "recentfiles.h"
#include "savedsearches.h"
#include "shortcuts.h"
#include "test_utils.h"

namespace {
bool isHeadlessDialogTestEnvironment()
{
    return QGuiApplication::screens().isEmpty()
           || QGuiApplication::platformName().compare( QStringLiteral( "offscreen" ),
                                                       Qt::CaseInsensitive )
                  == 0;
}

bool skipHeadlessOptionsDialogTest()
{
    if ( isHeadlessDialogTestEnvironment() ) {
        WARN( "OptionsDialog UI coverage is skipped on headless/offscreen platforms" );
        return true;
    }

    return false;
}

class ScopedAdbConfigurationGuard {
public:
    ScopedAdbConfigurationGuard()
        : config_( Configuration::getSynced() )
        , ansiOutput_( config_.adbLogcatAnsiOutputEnabled() )
    {
    }

    ~ScopedAdbConfigurationGuard()
    {
        config_.setAdbLogcatAnsiOutputEnabled( ansiOutput_ );
        config_.save();
    }

private:
    Configuration& config_;
    bool ansiOutput_;
};

class ScopedOptionsDialogConfigurationGuard {
public:
    ScopedOptionsDialogConfigurationGuard()
        : config_( Configuration::getSynced() )
        , savedSearches_( SavedSearches::getSynced() )
        , recentFiles_( RecentFiles::getSynced() )
        // OptionsDialog mirrors and (on Apply) persists the color-label match
        // defaults through HighlighterSetCollection, so snapshot it alongside
        // the other non-Configuration persistables the dialog touches.
        , highlighterSets_( HighlighterSetCollection::getSynced() )
    {
        REQUIRE( snapshotDir_.isValid() );
        snapshotPath_ = snapshotDir_.filePath( QStringLiteral( "settings.ini" ) );

        QSettings snapshot( snapshotPath_, QSettings::IniFormat );
        config_.saveToStorage( snapshot );
        savedSearches_.saveToStorage( snapshot );
        recentFiles_.saveToStorage( snapshot );
        highlighterSets_.saveToStorage( snapshot );
        snapshot.sync();
    }

    ~ScopedOptionsDialogConfigurationGuard()
    {
        QSettings snapshot( snapshotPath_, QSettings::IniFormat );
        config_.retrieveFromStorage( snapshot );
        config_.save();

        savedSearches_.retrieveFromStorage( snapshot );
        savedSearches_.save();

        recentFiles_.retrieveFromStorage( snapshot );
        recentFiles_.save();

        highlighterSets_.retrieveFromStorage( snapshot );
        highlighterSets_.save();
    }

private:
    Configuration& config_;
    SavedSearches& savedSearches_;
    RecentFiles& recentFiles_;
    HighlighterSetCollection& highlighterSets_;
    QTemporaryDir snapshotDir_;
    QString snapshotPath_;
};

QString boundedStartupText( const QString& text )
{
    return text.size() > 512 ? text.left( 500 ) + QStringLiteral( "<truncated>" ) : text;
}

struct TransportStartupObservation {
    LiveSourceTransport::Generation generation{ 0 };
    bool completed{ false };
    bool connected{ false };
    bool connectedSeen{ false };
    int transportState{ -1 };
    QString terminalError;
    QString program;
    QElapsedTimer elapsed;
    std::optional<klogg::testing::ProcessSnapshot> process;
    bool started{ false };
    qint64 startedPid{ 0 };
    std::optional<int> errorSignal;
    std::optional<int> exitCode;
    std::optional<int> exitStatus;

    std::string diagnostic() const
    {
        const auto observedNumber = []( const std::optional<int>& value ) {
            return value ? std::to_string( *value ) : std::string{ "unobserved" };
        };
        std::ostringstream message;
        message << "Transport startup diagnostic: generation=" << generation
                << " completed=" << completed << " connected=" << connected
                << " connected_seen=" << connectedSeen << " transport_state=" << transportState
                << " elapsed_ms=" << elapsed.elapsed()
                << " last_error=" << terminalError.toStdString()
                << " program=" << program.toStdString()
                << " started_seen=" << started << " started_reported_pid="
                << ( started ? std::to_string( startedPid ) : "unobserved" )
                << " error_signal=" << observedNumber( errorSignal )
                << " exit_code=" << observedNumber( exitCode )
                << " exit_status=" << observedNumber( exitStatus ) << " "
                << ( process ? process->diagnostic().toStdString() : "process=unobserved" );
        return message.str();
    }
};

template <typename Base>
class GenerationDrivenProcessTransport : public Base {
public:
    using Base::Base;
    using Generation = LiveSourceTransport::Generation;

    bool startAndWait()
    {
        const auto generation = nextGeneration();
        currentGeneration_ = generation;
        const auto observation = std::make_shared<TransportStartupObservation>();
        observation->generation = generation;
        observation->elapsed.start();
        startupObservation_ = observation;
        QEventLoop startLoop;
        QTimer startDeadline;
        startDeadline.setSingleShot( true );
        startDeadline.setTimerType( Qt::PreciseTimer );
        QObject::connect( &startDeadline, &QTimer::timeout, &startLoop, &QEventLoop::quit );
        const auto stateConnection = QObject::connect(
            this, &LiveSourceTransport::stateChanged, this,
            [ this, observation, &startLoop ]( Generation reportedGeneration,
                                               LiveSourceTransport::State state ) {
                if ( reportedGeneration != observation->generation ) {
                    return;
                }
                observation->transportState = static_cast<int>( state );
                if ( state == LiveSourceTransport::State::Connected
                     || state == LiveSourceTransport::State::Error ) {
                    observation->completed = true;
                    observation->connected = state == LiveSourceTransport::State::Connected;
                    observation->connectedSeen |= observation->connected;
                    if ( state == LiveSourceTransport::State::Error ) {
                        observation->terminalError = boundedStartupText( this->lastError() );
                    }
                    startLoop.quit();
                }
            } );
        const auto errorConnection = QObject::connect(
            this, &LiveSourceTransport::errorOccurred, this,
            [ observation ]( Generation reportedGeneration, const QString& error ) {
                if ( reportedGeneration == observation->generation ) {
                    // A reentrant reconnect can already have cleared lastError().
                    observation->terminalError = boundedStartupText( error );
                }
            } );

        this->start( generation );
        startDeadline.start( kAsyncCompletionTimeoutMs );
        if ( !observation->completed ) {
            startLoop.exec();
        }
        QObject::disconnect( stateConnection );
        QObject::disconnect( errorConnection );
        const auto diagnostic = observation->diagnostic();
        INFO( diagnostic );
        REQUIRE( observation->completed );
        // Scoped INFO ends before the caller evaluates REQUIRE(startAndWait()).
        // Emit after the internal assertion, which consumes unscoped messages.
        UNSCOPED_INFO( diagnostic );
        return observation->connected;
    }

    void startAsync()
    {
        startupObservation_.reset();
        const auto generation = nextGeneration();
        currentGeneration_ = generation;
        this->start( generation );
    }

    void stopCurrent()
    {
        const auto generation = currentGeneration_;
        currentGeneration_.reset();
        if ( generation.has_value() ) {
            this->stop( *generation );
        }
    }

protected:
    void startProcessAsync( QProcess& process ) override
    {
        const auto observation = startupObservation_;
        if ( observation && currentGeneration_ == observation->generation ) {
            observation->program = boundedStartupText( process.program() );
            auto* const observedProcess = &process;
            const auto record = [ observation, observedProcess ] {
                observation->process = klogg::testing::ProcessSnapshot::take( *observedProcess );
                observation->process->errorText
                    = boundedStartupText( observation->process->errorText );
            };
            record();
            // The process owns these connections; copied facts survive retirement.
            // No callback refers to the helper stack or the transport's lifetime.
            QObject::connect( &process, &QProcess::stateChanged, &process,
                              [ record ]( QProcess::ProcessState ) { record(); } );
            QObject::connect( &process, &QProcess::started, &process,
                              [ observation, record, observedProcess ] {
                                  observation->started = true;
                                  observation->startedPid = observedProcess->processId();
                                  record();
                              } );
            QObject::connect( &process, &QProcess::errorOccurred, &process,
                              [ observation, record ]( QProcess::ProcessError error ) {
                                  observation->errorSignal = static_cast<int>( error );
                                  record();
                              } );
            QObject::connect( &process,
                              qOverload<int, QProcess::ExitStatus>( &QProcess::finished ), &process,
                              [ observation, record ]( int code, QProcess::ExitStatus status ) {
                                  observation->exitCode = code;
                                  observation->exitStatus = static_cast<int>( status );
                                  record();
                              } );
        }
        Base::startProcessAsync( process );
    }

private:
    Generation nextGeneration()
    {
        return ++generationCounter_;
    }

    Generation generationCounter_{ 0 };
    std::optional<Generation> currentGeneration_;
    std::shared_ptr<TransportStartupObservation> startupObservation_;
};

class TestAdbProcessTransport : public GenerationDrivenProcessTransport<AdbProcessTransport> {
public:
    using TestBase = GenerationDrivenProcessTransport<AdbProcessTransport>;
    using TestBase::TestBase;
    using Command = ProcessLiveSourceTransport::Command;

    Command streamingCommandForTest() const
    {
        return streamingCommand();
    }

    Command clearCommandForTest() const
    {
        return clearCommand();
    }
};

class ImmediateFailureAdbProcessTransport
    : public GenerationDrivenProcessTransport<AdbProcessTransport> {
public:
    ImmediateFailureAdbProcessTransport()
        : GenerationDrivenProcessTransport<AdbProcessTransport>(
              QString{}, QStringLiteral( "serial-123" ), {} )
    {
    }

protected:
    Command streamingCommand() const override
    {
#ifdef Q_OS_WIN
        return Command{ QStringLiteral( "cmd" ),
                        { QStringLiteral( "/c" ),
                          QStringLiteral( "exit" ),
                          QStringLiteral( "/b" ),
                          QStringLiteral( "7" ) } };
#else
        return Command{ QStringLiteral( "/bin/sh" ),
                        { QStringLiteral( "-c" ), QStringLiteral( "exit 7" ) } };
#endif
    }
};

class LegacyLogcatFormatFailureTransport
    : public GenerationDrivenProcessTransport<AdbProcessTransport> {
public:
    explicit LegacyLogcatFormatFailureTransport( bool reportStarted )
        : GenerationDrivenProcessTransport<AdbProcessTransport>(
              QString{}, QStringLiteral( "serial-123" ), {} )
        , reportStarted_( reportStarted )
    {
    }

protected:
    void startProcessAsync( QProcess& process ) override
    {
        // This case owns normalization and terminal notification ordering, not
        // operating-system child scheduling. Real redirected-stderr capture is
        // covered by StartupStderrFailureTransport below.
        QFile stderrCapture( stderrFilePath() );
        REQUIRE( stderrCapture.open( QIODevice::WriteOnly ) );
        const auto rejection = QByteArrayLiteral( "Invalid parameter year to -v\n" );
        REQUIRE( stderrCapture.write( rejection ) == rejection.size() );
        stderrCapture.close();

        const QPointer<QProcess> processGuard( &process );
        REQUIRE( QMetaObject::invokeMethod(
            &process,
            [ processGuard, reportStarted = reportStarted_ ] {
                REQUIRE( processGuard );
                if ( reportStarted ) {
                    REQUIRE( QMetaObject::invokeMethod( processGuard.data(), "started",
                                                        Qt::DirectConnection ) );
                }
                REQUIRE( QMetaObject::invokeMethod(
                    processGuard.data(), "finished", Qt::DirectConnection, Q_ARG( int, 1 ),
                    Q_ARG( QProcess::ExitStatus, QProcess::NormalExit ) ) );
            },
            Qt::QueuedConnection ) );
    }

private:
    bool reportStarted_;
};

class ReentrantReconnectAdbProcessTransport final : public ImmediateFailureAdbProcessTransport {
public:
    QString stderrFilePathForTest() const
    {
        return stderrFilePath();
    }

protected:
    void startProcessAsync( QProcess& ) override
    {
        // Keep the replacement capture alive without starting a second process.
    }
};

class LongRunningAdbProcessTransport final
    : public GenerationDrivenProcessTransport<AdbProcessTransport> {
public:
    LongRunningAdbProcessTransport()
        : GenerationDrivenProcessTransport<AdbProcessTransport>(
              QString{}, QStringLiteral( "serial-123" ), {} )
    {
    }

    QString stderrFilePathForTest() const
    {
        return stderrFilePath();
    }

protected:
    Command streamingCommand() const override
    {
#ifdef Q_OS_WIN
        return Command{ QStringLiteral( "ping" ),
                        { QStringLiteral( "-n" ),
                          QStringLiteral( "30" ),
                          QStringLiteral( "127.0.0.1" ) } };
#else
        return Command{ QStringLiteral( "/bin/sleep" ), { QStringLiteral( "30" ) } };
#endif
    }
};

struct DeviceListTaskState {
    QSemaphore taskEntered;
    QSemaphore allowTaskToFinish;
    QString result = QStringLiteral( "snapshot" );
};

class SnapshotDeviceListProvider final : public DeviceListProviderBase<QString> {
public:
    explicit SnapshotDeviceListProvider( std::shared_ptr<DeviceListTaskState> state )
        : DeviceListProviderBase<QString>( [ state, snapshot = state->result ] {
            state->taskEntered.release();
            if ( !state->allowTaskToFinish.tryAcquire( 1, 3000 ) ) {
                return QList<QString>{};
            }
            return QList<QString>{ snapshot };
        } )
        , state_( std::move( state ) )
    {
    }

protected:
    QList<QString> doListDevices( QString* ) const override
    {
        const auto state = state_;
        state->taskEntered.release();
        if ( !state->allowTaskToFinish.tryAcquire( 1, 3000 ) ) {
            return {};
        }
        return { state->result };
    }

    bool deviceMatches( const QString& device, const QString& deviceId ) const override
    {
        return device == deviceId;
    }

private:
    std::shared_ptr<DeviceListTaskState> state_;
};

class TestIosLogProcessTransport : public GenerationDrivenProcessTransport<IosLogProcessTransport> {
public:
    using TestBase = GenerationDrivenProcessTransport<IosLogProcessTransport>;
    using TestBase::TestBase;
    using Command = ProcessLiveSourceTransport::Command;

    Command streamingCommandForTest() const
    {
        return streamingCommand();
    }

    Command clearCommandForTest() const
    {
        return clearCommand();
    }

    QString stderrFilePathForTest() const
    {
        return stderrFilePath();
    }

    void filterReceivedBytesForTest( QByteArray& data )
    {
        filterReceivedBytes( data );
    }
};

QString makeCaptureId()
{
    return QUuid::createUuid().toString( QUuid::WithoutBraces );
}

std::pair<std::shared_ptr<LogData>, std::shared_ptr<klogg::LiveStreamFileSink>>
makeLiveSink( const QString& captureId, const QString& rootPath )
{
    auto logData = std::make_shared<LogData>();
    auto sink = std::make_shared<klogg::LiveStreamFileSink>( captureId, logData, rootPath );
    return { std::move( logData ), std::move( sink ) };
}

template <typename Predicate>
bool waitForClearFlowCondition( const AdbLogcatSource& source,
                                const std::shared_ptr<LogData>& logData,
                                const LiveSourceTransport* transport,
                                Predicate&& predicate )
{
    if ( predicate() ) {
        return true;
    }
    QEventLoop loop;
    bool satisfied = false;
    const auto evaluate = [ & ] {
        if ( !satisfied && predicate() ) {
            satisfied = true;
            loop.quit();
        }
    };
    const auto sourceStateConn = QObject::connect(
        &source, &AdbLogcatSource::stateChanged, &loop, evaluate, Qt::QueuedConnection );
    const auto clearFailedConn = QObject::connect(
        &source, &AdbLogcatSource::clearFailed, &loop, evaluate, Qt::QueuedConnection );
    const auto loadingFinishedConn = QObject::connect(
        logData.get(), &LogData::loadingFinished, &loop, evaluate, Qt::QueuedConnection );
    QMetaObject::Connection transportStoppedConn;
    if ( transport != nullptr ) {
        transportStoppedConn = QObject::connect(
            transport, &LiveSourceTransport::stopped, &loop, evaluate, Qt::QueuedConnection );
    }
    QTimer deadlockBound;
    deadlockBound.setTimerType( Qt::PreciseTimer );
    deadlockBound.setSingleShot( true );
    QObject::connect( &deadlockBound, &QTimer::timeout, &loop, &QEventLoop::quit );
    deadlockBound.start( 5000 );
    evaluate();
    if ( !satisfied ) {
        loop.exec();
    }
    QObject::disconnect( sourceStateConn );
    QObject::disconnect( clearFailedConn );
    QObject::disconnect( loadingFinishedConn );
    if ( transportStoppedConn ) {
        QObject::disconnect( transportStoppedConn );
    }
    return satisfied;
}

void drainClearFlowShutdown( AdbLogcatSource& source )
{
    source.disconnectSource();
    QCoreApplication::processEvents();
    QCoreApplication::sendPostedEvents( nullptr, QEvent::DeferredDelete );
    QCoreApplication::processEvents();
}

struct ClearFlowConfig {
    QByteArray linePrefix;
    bool disconnectAfterInitialLine = false;
    QString disconnectError;
    bool clearRemoteSucceeds = true;
    QString clearRemoteError;
    QString startError;
};

class ClearFlowTransport final : public LiveSourceTransport {
public:
    explicit ClearFlowTransport( ClearFlowConfig config )
        : config_( std::move( config ) )
    {
    }

    void start( Generation generation ) override
    {
        const int attempt = ++startCount;
        QMetaObject::invokeMethod(
            this,
            [ this, generation, attempt ] {
                if ( failStarts ) {
                    lastError_ = config_.startError;
                    Q_EMIT stateChanged( generation, State::Error );
                    Q_EMIT errorOccurred( generation, lastError_ );
                    Q_EMIT stopped( generation, 0u );
                    return;
                }
                lastError_.clear();
                Q_EMIT stateChanged( generation, State::Connected );
                Q_EMIT bytesReceived(
                    generation, config_.linePrefix + '-' + QByteArray::number( attempt ) + '\n' );
                if ( config_.disconnectAfterInitialLine && attempt == 1 ) {
                    lastError_ = config_.disconnectError;
                    Q_EMIT stateChanged( generation, State::Error );
                    Q_EMIT errorOccurred( generation, lastError_ );
                    Q_EMIT stopped( generation, 0u );
                }
            },
            Qt::QueuedConnection );
    }

    void stop( Generation generation ) override
    {
        ++stopCount;
        QMetaObject::invokeMethod(
            this,
            [ this, generation ] {
                Q_EMIT stateChanged( generation, State::Disconnected );
            },
            Qt::QueuedConnection );
    }

    void clearRemoteAsync( Generation generation, ClearRequestId requestId ) override
    {
        ++clearRemoteCallCount;
        QMetaObject::invokeMethod(
            this,
            [ this, generation, requestId ] {
                Q_EMIT clearRemoteFinished( generation, requestId, config_.clearRemoteSucceeds,
                                            config_.clearRemoteError );
            },
            Qt::QueuedConnection );
    }

    QString lastError() const override
    {
        return lastError_;
    }

    bool failStarts = false;
    int startCount = 0;
    int stopCount = 0;
    int clearRemoteCallCount = 0;

private:
    ClearFlowConfig config_;
    QString lastError_;
};

class ClearFlowTransportFactory final : public LiveSourceTransportFactory {
public:
    explicit ClearFlowTransportFactory( ClearFlowConfig config )
        : config_( std::move( config ) )
    {
    }

    std::unique_ptr<LiveSourceTransport>
    create( const LiveSourceTransportConfig& ) const override
    {
        auto instance = std::make_unique<ClearFlowTransport>( config_ );
        transport = instance.get();
        return instance;
    }

    mutable QPointer<ClearFlowTransport> transport;

private:
    ClearFlowConfig config_;
};

template <typename Predicate>
[[nodiscard]] bool waitForTransportCondition( LiveSourceTransport& transport,
                                              Predicate&& predicate,
                                              int timeoutMs = kAsyncCompletionTimeoutMs )
{
    if ( predicate() ) {
        return true;
    }
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot( true );
    deadline.setTimerType( Qt::PreciseTimer );
    QObject::connect( &deadline, &QTimer::timeout, &loop, &QEventLoop::quit );
    const auto check = [ & ] {
        if ( predicate() ) {
            loop.quit();
        }
    };
    const auto stateConn
        = QObject::connect( &transport, &LiveSourceTransport::stateChanged, &loop, check );
    const auto errorConn
        = QObject::connect( &transport, &LiveSourceTransport::errorOccurred, &loop, check );
    const auto bytesConn
        = QObject::connect( &transport, &LiveSourceTransport::bytesReceived, &loop, check );
    const auto stoppedConn
        = QObject::connect( &transport, &LiveSourceTransport::stopped, &loop, check );
    deadline.start( timeoutMs );
    if ( !predicate() ) {
        loop.exec();
    }
    QObject::disconnect( stateConn );
    QObject::disconnect( errorConn );
    QObject::disconnect( bytesConn );
    QObject::disconnect( stoppedConn );
    return predicate();
}

template <typename Transport>
void stopAndDrainTransport( Transport& transport )
{
    SafeQSignalSpy stoppedSpy( &transport,
                               SIGNAL( stopped( LiveSourceTransport::Generation, quint64 ) ) );
    transport.stopCurrent();
    REQUIRE( stoppedSpy.safeWait( kAsyncCompletionTimeoutMs ) );
    drainDeferredDeletes();
}

bool hasFutureWatcherChild( const QObject& object )
{
    const auto children = object.children();
    return std::any_of( children.cbegin(), children.cend(), []( const QObject* child ) {
        return QString::fromLatin1( child->metaObject()->className() )
            .startsWith( QStringLiteral( "QFutureWatcher" ) );
    } );
}
} // namespace

TEST_CASE( "Default live-source factory selects the explicit ADB backend" )
{
    DefaultLiveSourceTransportFactory factory;
    LiveSourceTransportConfig config;
    config.sourceType = LiveLogSourceType::AdbLogcat;
    config.deviceId = QStringLiteral( "SERIAL-42" );

    // Missing backend configuration is modern and environment-independent.
    auto defaultTransport = factory.create( config );
    REQUIRE( defaultTransport != nullptr );
    CHECK( dynamic_cast<klogg::livecapture::adb::AdbSmartSocketTransport*>( defaultTransport.get() )
           != nullptr );

    // The process compatibility backend is reachable only through an explicit
    // discriminator together with an explicit executable. It never performs
    // lookup on behalf of an incomplete/default config.
    config.adbBackend = AdbTransportBackend::Process;
    CHECK( factory.create( config ) == nullptr );
    config.executable = QStringLiteral( "/explicit/legacy/adb" );
    auto processTransport = factory.create( config );
    REQUIRE( processTransport != nullptr );
    CHECK( dynamic_cast<AdbProcessTransport*>( processTransport.get() ) != nullptr );

    config.adbBackend = AdbTransportBackend::SmartSocket;
    config.executable.clear();
    auto smartSocketTransport = factory.create( config );
    REQUIRE( smartSocketTransport != nullptr );
    CHECK( dynamic_cast<klogg::livecapture::adb::AdbSmartSocketTransport*>(
               smartSocketTransport.get() )
           != nullptr );

    config.sourceType = LiveLogSourceType::IosLogStream;
    config.iosBackend = IosTransportBackend::LegacyProcess;
    CHECK( factory.create( config ) == nullptr );
    config.executable = QStringLiteral( "/explicit/legacy/pymobiledevice3" );
    auto iosTransport = factory.create( config );
    REQUIRE( iosTransport != nullptr );
    CHECK( dynamic_cast<IosLogProcessTransport*>( iosTransport.get() ) != nullptr );
}

TEST_CASE( "AdbProcessTransport owns ordered wall-time modifiers and unchanged clear" )
{
    TestAdbProcessTransport transport(
        QString{}, QStringLiteral( "emulator-5554" ),
        QStringLiteral( "-v threadtime -T \"2026-03-15 12:34:56.000\" *:I" ) );

    const auto streaming = transport.streamingCommandForTest();
    // When no explicit path is configured, the program is either bare "adb"
    // (host has adb on PATH) or the absolute path of an installed adb (resolved
    // from a well-known install location).  The argument decoration is what
    // this test exists to verify.
    REQUIRE_FALSE( streaming.program.isEmpty() );
    // Either bare "adb"/"adb.exe" (host has adb on PATH and findAdbAtKnownLocation()
    // returned empty) or an absolute path resolved from a well-known install
    // location.  Qt normalizes paths to forward slashes on Windows too, so the
    // path-suffix check uses "/adb" / "/adb.exe" on every platform.
    {
        const auto& program = streaming.program;
        const QFileInfo info( program );
        const auto leaf = info.fileName().toLower();
        REQUIRE( ( program == QStringLiteral( "adb" ) || program == QStringLiteral( "adb.exe" )
                   || ( info.isAbsolute()
                        && ( leaf == QStringLiteral( "adb" )
                             || leaf == QStringLiteral( "adb.exe" ) ) ) ) );
    }

    const auto clear = transport.clearCommandForTest();
    REQUIRE( clear.program == streaming.program );
    REQUIRE( clear.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "emulator-5554" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-c" ) } );

    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "emulator-5554" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                             QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                             QStringLiteral( "year" ), QStringLiteral( "-v" ),
                             QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                             QStringLiteral( "usec" ), QStringLiteral( "-T" ),
                             QStringLiteral( "2026-03-15 12:34:56.000" ),
                             QStringLiteral( "*:I" ) } );
}

TEST_CASE( "AdbProcessTransport legacy time format keeps only the threadtime modifier" )
{
    TestAdbProcessTransport transport(
        QString{}, QStringLiteral( "emulator-5554" ), QStringLiteral( "-T 25" ), false,
        klogg::livecapture::adb::LogcatTimeFormat::Legacy );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "emulator-5554" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                             QStringLiteral( "threadtime" ), QStringLiteral( "-T" ),
                             QStringLiteral( "25" ) } );
}

TEST_CASE( "AdbProcessTransport preserves literal backslashes in extra args" )
{
    TestAdbProcessTransport transport(
        QString{}, QStringLiteral( "serial-123" ),
        QStringLiteral( "--path C:\\temp\\log.txt --pattern regex\\d+ --title hello\\ world" ) );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                             QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                             QStringLiteral( "year" ), QStringLiteral( "-v" ),
                             QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                             QStringLiteral( "usec" ), QStringLiteral( "--path" ),
                             QStringLiteral( "C:\\temp\\log.txt" ), QStringLiteral( "--pattern" ),
                             QStringLiteral( "regex\\d+" ), QStringLiteral( "--title" ),
                             QStringLiteral( "hello world" ) } );
}

TEST_CASE( "AdbProcessTransport preserves empty quoted extra args" )
{
    TestAdbProcessTransport transport( QString{}, QStringLiteral( "serial-123" ),
                                       QStringLiteral( "--empty '' --quoted \"\"" ) );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                             QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                             QStringLiteral( "year" ), QStringLiteral( "-v" ),
                             QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                             QStringLiteral( "usec" ), QStringLiteral( "--empty" ), QString{},
                             QStringLiteral( "--quoted" ), QString{} } );
}

TEST_CASE( "AdbProcessTransport appends a repeated color modifier for ANSI" )
{
    TestAdbProcessTransport transport( QString{}, QStringLiteral( "serial-123" ),
                                       QStringLiteral( "-v threadtime *:I" ), true );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                             QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                             QStringLiteral( "year" ), QStringLiteral( "-v" ),
                             QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                             QStringLiteral( "usec" ), QStringLiteral( "-v" ),
                             QStringLiteral( "color" ), QStringLiteral( "*:I" ) } );
}

TEST_CASE( "AdbProcessTransport removes valid format args without reordering other tokens" )
{
    TestAdbProcessTransport transport(
        QString{}, QStringLiteral( "serial-123" ),
        QStringLiteral( "--pid 42 -v raw -b main -vraw -T 10 -v zone ActivityManager:I "
                        "--format epoch *:D --format=epoch" ) );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                             QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                             QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                             QStringLiteral( "year" ), QStringLiteral( "-v" ),
                             QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                             QStringLiteral( "usec" ), QStringLiteral( "--pid" ),
                             QStringLiteral( "42" ), QStringLiteral( "-b" ),
                             QStringLiteral( "main" ), QStringLiteral( "-T" ),
                             QStringLiteral( "10" ), QStringLiteral( "ActivityManager:I" ),
                             QStringLiteral( "*:D" ) } );
}

TEST_CASE( "AdbProcessTransport format sanitizer preserves option boundaries and end-of-options" )
{
    SECTION( "bare format options do not consume a following option" )
    {
        TestAdbProcessTransport transport(
            QString{}, QStringLiteral( "serial-123" ),
            QStringLiteral( "-v --pid 42 --format -b main ActivityManager:I" ) );

        const auto streaming = transport.streamingCommandForTest();
        REQUIRE( streaming.arguments
                 == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                                 QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "year" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "usec" ), QStringLiteral( "--pid" ),
                                 QStringLiteral( "42" ), QStringLiteral( "-b" ),
                                 QStringLiteral( "main" ),
                                 QStringLiteral( "ActivityManager:I" ) } );
    }

    SECTION( "end-of-options preserves every following token" )
    {
        TestAdbProcessTransport transport(
            QString{}, QStringLiteral( "serial-123" ),
            QStringLiteral(
                "--pid 42 -- -v raw --format epoch -v:I --format=epoch ActivityManager:D" ) );

        const auto streaming = transport.streamingCommandForTest();
        REQUIRE( streaming.arguments
                 == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                                 QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "year" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "usec" ), QStringLiteral( "--pid" ),
                                 QStringLiteral( "42" ), QStringLiteral( "--" ),
                                 QStringLiteral( "-v" ), QStringLiteral( "raw" ),
                                 QStringLiteral( "--format" ), QStringLiteral( "epoch" ),
                                 QStringLiteral( "-v:I" ), QStringLiteral( "--format=epoch" ),
                                 QStringLiteral( "ActivityManager:D" ) } );
    }

    SECTION( "empty assigned format is removed without consuming a following option" )
    {
        TestAdbProcessTransport transport(
            QString{}, QStringLiteral( "serial-123" ),
            QStringLiteral( "--format= --pid 42 ActivityManager:I" ) );

        const auto streaming = transport.streamingCommandForTest();
        REQUIRE( streaming.arguments
                 == QStringList{ QStringLiteral( "-s" ), QStringLiteral( "serial-123" ),
                                 QStringLiteral( "logcat" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "threadtime" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "year" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "zone" ), QStringLiteral( "-v" ),
                                 QStringLiteral( "usec" ), QStringLiteral( "--pid" ),
                                 QStringLiteral( "42" ),
                                 QStringLiteral( "ActivityManager:I" ) } );
    }
}

TEST_CASE( "IosLogProcessTransport builds normalized streaming commands" )
{
    TestIosLogProcessTransport transport( QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
                                          QStringLiteral( "00008030-001C195E36D8802E" ),
                                          QStringLiteral( "--match \"process name\"" ) );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.program == QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ) );
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "--no-color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ),
                             QStringLiteral( "--match" ), QStringLiteral( "process name" ) } );
}

TEST_CASE( "ProcessLiveSourceTransport creates unique private stderr capture files" )
{
    TestIosLogProcessTransport first( QStringLiteral( "pymobiledevice3" ),
                                      QStringLiteral( "first-device" ), QString{} );
    TestIosLogProcessTransport second( QStringLiteral( "pymobiledevice3" ),
                                       QStringLiteral( "second-device" ), QString{} );

    const QFileInfo firstFile( first.stderrFilePathForTest() );
    const QFileInfo secondFile( second.stderrFilePathForTest() );
    REQUIRE( firstFile.exists() );
    REQUIRE( secondFile.exists() );
    REQUIRE( firstFile.absoluteFilePath() != secondFile.absoluteFilePath() );
#ifndef Q_OS_WIN
    const auto permissions = firstFile.permissions();
    CHECK_FALSE( permissions.testFlag( QFileDevice::ReadGroup ) );
    CHECK_FALSE( permissions.testFlag( QFileDevice::WriteGroup ) );
    CHECK_FALSE( permissions.testFlag( QFileDevice::ReadOther ) );
    CHECK_FALSE( permissions.testFlag( QFileDevice::WriteOther ) );
#endif
}

TEST_CASE( "ProcessLiveSourceTransport keeps a reentrant reconnect capture alive" )
{
    ReentrantReconnectAdbProcessTransport transport;
    const auto initialPath = transport.stderrFilePathForTest();
    QString failedPath;
    bool reconnected = false;
    QObject::connect( &transport, &LiveSourceTransport::errorOccurred, &transport, [ & ] {
        if ( !reconnected ) {
            failedPath = transport.stderrFilePathForTest();
            reconnected = true;
            transport.startAsync();
        }
    } );

    CHECK_FALSE( transport.startAndWait() );
    REQUIRE( reconnected );
    REQUIRE( failedPath != initialPath );
    REQUIRE( transport.stderrFilePathForTest() != failedPath );
    REQUIRE( QFileInfo::exists( transport.stderrFilePathForTest() ) );

    transport.stopCurrent();
}

TEST_CASE( "ProcessLiveSourceTransport removes detached stderr captures after disconnect" )
{
    LongRunningAdbProcessTransport transport;
    REQUIRE( transport.startAndWait() );

    const auto detachedPath = transport.stderrFilePathForTest();
    REQUIRE( QFileInfo::exists( detachedPath ) );

    SafeQSignalSpy stoppedSpy( &transport,
                               SIGNAL( stopped( LiveSourceTransport::Generation, quint64 ) ) );
    transport.stopCurrent();
    REQUIRE( transport.stderrFilePathForTest() != detachedPath );
    REQUIRE( QFileInfo::exists( transport.stderrFilePathForTest() ) );

    REQUIRE( stoppedSpy.safeWait( kAsyncCompletionTimeoutMs ) );
    drainDeferredDeletes();
    REQUIRE( waitUiState( [ & ] { return !QFileInfo::exists( detachedPath ); } ) );
    CHECK_FALSE( QFileInfo::exists( detachedPath ) );
}

TEST_CASE( "IosLogProcessTransport passes color flags as pymobiledevice3 top-level options" )
{
    TestIosLogProcessTransport colorTransport(
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ), QString{}, true );
    TestIosLogProcessTransport plainTransport(
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ), QString{}, false );

    const auto colorCmd = colorTransport.streamingCommandForTest();
    const auto plainCmd = plainTransport.streamingCommandForTest();

#ifdef Q_OS_MAC
    // Wrapped with /usr/bin/script + a shell that redirects the inner
    // command's stderr to the transport's temp file (outside the PTY) so
    // pymobiledevice3 diagnostics never reach the log view.
    REQUIRE( colorCmd.program == QStringLiteral( "/usr/bin/script" ) );
    REQUIRE( colorCmd.arguments.size() == 12 );
    REQUIRE( colorCmd.arguments[ 0 ] == QStringLiteral( "-q" ) );
    REQUIRE( colorCmd.arguments[ 1 ] == QStringLiteral( "/dev/null" ) );
    REQUIRE( colorCmd.arguments[ 2 ] == QStringLiteral( "/bin/sh" ) );
    REQUIRE( colorCmd.arguments[ 3 ] == QStringLiteral( "-c" ) );
    REQUIRE( colorCmd.arguments[ 4 ] == QStringLiteral( "exec \"$@\" 2>\"$0\"" ) );
    REQUIRE( colorCmd.arguments[ 5 ] == colorTransport.stderrFilePathForTest() );
    REQUIRE( colorCmd.arguments.mid( 6 )
             == QStringList{ QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
                             QStringLiteral( "--color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ) } );
#else
    REQUIRE( colorCmd.arguments
             == QStringList{ QStringLiteral( "--color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ) } );
#endif

    REQUIRE( plainCmd.arguments
             == QStringList{ QStringLiteral( "--no-color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ) } );
}

TEST_CASE( "IosLogProcessTransport preserves empty quoted extra args" )
{
    TestIosLogProcessTransport transport( QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
                                          QStringLiteral( "00008030-001C195E36D8802E" ),
                                          QStringLiteral( "--tunnel '' --match \"\"" ) );

    const auto streaming = transport.streamingCommandForTest();
    REQUIRE( streaming.arguments
             == QStringList{ QStringLiteral( "--no-color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ),
                             QStringLiteral( "--tunnel" ), QString{}, QStringLiteral( "--match" ),
                             QString{} } );
}

TEST_CASE( "IosLogProcessTransport wraps with PTY when ANSI output is enabled" )
{
    // pymobiledevice3 checks isatty() in addition to the --color flag; when
    // QProcess pipes stdout, isatty() is false so ANSI codes are never emitted.
    // The fix: when ansiOutputEnabled is true, wrap the command with
    // /usr/bin/script -q /dev/null so that pymobiledevice3 sees a TTY and
    // actually produces ANSI escape codes.
    TestIosLogProcessTransport colorTransport(
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ), QString{}, true );
    TestIosLogProcessTransport plainTransport(
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ), QString{}, false );

    const auto colorCmd = colorTransport.streamingCommandForTest();
#ifdef Q_OS_MAC
    // On macOS, the command is wrapped with script to allocate a PTY.  The
    // inner command runs via sh -c 'exec "$@" 2>"$0"' so its stderr is
    // redirected to the transport's temp file (outside the PTY) and cannot
    // leak into the log view.
    REQUIRE( colorCmd.program == QStringLiteral( "/usr/bin/script" ) );
    REQUIRE( colorCmd.arguments[ 0 ] == QStringLiteral( "-q" ) );
    REQUIRE( colorCmd.arguments[ 1 ] == QStringLiteral( "/dev/null" ) );
    REQUIRE( colorCmd.arguments[ 2 ] == QStringLiteral( "/bin/sh" ) );
    REQUIRE( colorCmd.arguments[ 3 ] == QStringLiteral( "-c" ) );
    REQUIRE( colorCmd.arguments[ 4 ] == QStringLiteral( "exec \"$@\" 2>\"$0\"" ) );
    REQUIRE( colorCmd.arguments[ 5 ] == colorTransport.stderrFilePathForTest() );
    REQUIRE( colorCmd.arguments.mid( 6 )
             == QStringList{ QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
                             QStringLiteral( "--color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ) } );
#else
    // On non-macOS, script is not available; fall back to bare --color.
    REQUIRE( colorCmd.program == QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ) );
    REQUIRE( colorCmd.arguments
             == QStringList{ QStringLiteral( "--color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ) } );
#endif

    // Without ANSI, no PTY wrapper is needed.
    const auto plainCmd = plainTransport.streamingCommandForTest();
    REQUIRE( plainCmd.program == QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ) );
    REQUIRE( plainCmd.arguments
             == QStringList{ QStringLiteral( "--no-color" ), QStringLiteral( "syslog" ),
                             QStringLiteral( "live" ), QStringLiteral( "--udid" ),
                             QStringLiteral( "00008030-001C195E36D8802E" ) } );
}

TEST_CASE( "IosLogProcessTransport strips script PTY header from received data" )
{
    // macOS script(1) emits a ^D\b\b prefix at the start of its output
    // (the literal bytes 0x5e 0x44 0x08 0x08).  The transport must strip
    // this garbage so it doesn't appear as a spurious first line in the log.
    TestIosLogProcessTransport colorTransport(
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ), QString{}, true );
    TestIosLogProcessTransport plainTransport(
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ), QString{}, false );

    // Case 1: full prefix arrives in one chunk
    QByteArray ptyOutput = QByteArrayLiteral( "^D" ) + QByteArray( 2, '\b' )
                           + QByteArrayLiteral( "Default 12:34:56 App Message\n" );
    colorTransport.filterReceivedBytesForTest( ptyOutput );
#ifdef Q_OS_MAC
    REQUIRE( ptyOutput == QByteArrayLiteral( "Default 12:34:56 App Message\n" ) );
#else
    REQUIRE( ptyOutput.startsWith( QByteArrayLiteral( "^D" ) ) );
#endif

    // Second chunk: no more ^D\b\b to strip.
    QByteArray secondChunk = QByteArrayLiteral( "Warning 12:34:57 App Another\n" );
    colorTransport.filterReceivedBytesForTest( secondChunk );
    REQUIRE( secondChunk == QByteArrayLiteral( "Warning 12:34:57 App Another\n" ) );

    // Plain transport never filters.
    QByteArray plainData = QByteArrayLiteral( "some data\n" );
    plainTransport.filterReceivedBytesForTest( plainData );
    REQUIRE( plainData == QByteArrayLiteral( "some data\n" ) );
}

TEST_CASE( "IosLogProcessTransport handles split PTY prefix across chunks" )
{
#ifdef Q_OS_MAC
    // The ^D\b\b prefix (4 bytes) may arrive split across two reads.
    // The transport must buffer the partial prefix and strip it once
    // the rest arrives, without leaking bytes into the log.
    TestIosLogProcessTransport transport( QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
                                          QStringLiteral( "00008030-001C195E36D8802E" ), QString{},
                                          true );

    // First chunk: only "^D" (2 of 4 bytes of the prefix)
    QByteArray chunk1 = QByteArrayLiteral( "^D" );
    transport.filterReceivedBytesForTest( chunk1 );
    REQUIRE( chunk1.isEmpty() ); // buffered, not emitted

    // Second chunk: remaining "\b\b" + real data
    QByteArray chunk2 = QByteArray( 2, '\b' ) + QByteArrayLiteral( "Default 12:34:56 Msg\n" );
    transport.filterReceivedBytesForTest( chunk2 );
    REQUIRE( chunk2 == QByteArrayLiteral( "Default 12:34:56 Msg\n" ) );

    // Subsequent chunks pass through unchanged.
    QByteArray chunk3 = QByteArrayLiteral( "Next line\n" );
    transport.filterReceivedBytesForTest( chunk3 );
    REQUIRE( chunk3 == QByteArrayLiteral( "Next line\n" ) );
#else
    SUCCEED( "Split-prefix test is macOS-only." );
#endif
}

TEST_CASE( "IosLogProcessTransport PTY wrapper forces ANSI output from script-emulating process" )
{
#ifdef Q_OS_MAC
    // Skip on headless/offscreen CI where /usr/bin/script may not behave.
    if ( isHeadlessDialogTestEnvironment() ) {
        WARN( "PTY integration test skipped on headless/offscreen platforms" );
        return;
    }

    // Create a mock pymobiledevice3 that only emits ANSI codes when stdout is a TTY.
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto scriptPath = tempDir.filePath( QStringLiteral( "pymobiledevice3" ) );
    QFile script( scriptPath );
    REQUIRE( script.open( QIODevice::WriteOnly | QIODevice::Text ) );
    script.write( "#!/bin/sh\n"
                  "if [ -t 1 ]; then\n"
                  "  printf '\\033[31mDefault\\033[0m 12:00:00 App Hello\\n'\n"
                  "else\n"
                  "  echo 'NO_ANSI 12:00:00 App Hello'\n"
                  "fi\n"
                  "echo 'STDERR_LEAK pymobiledevice3 ERROR Device not found' >&2\n"
                  "read _dummy\n" );
    script.close();
    REQUIRE( script.setPermissions( QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner ) );

    // With ANSI enabled (script wrapper), the process should emit ANSI codes.
    {
        TestIosLogProcessTransport colorTransport( scriptPath, QStringLiteral( "DEVICE_UDID" ),
                                                   QString{}, true );
        QByteArray accumulated;
        QObject::connect( &colorTransport, &LiveSourceTransport::bytesReceived,
                          [ &accumulated ]( LiveSourceTransport::Generation,
                                            const QByteArray& chunk ) { accumulated += chunk; } );

        REQUIRE( colorTransport.startAndWait() );
        REQUIRE( waitForTransportCondition( colorTransport,
                                            [ & ] { return accumulated.contains( '\n' ); } ) );

        INFO( "Accumulated bytes: " << accumulated.toStdString() );
        // Must contain the ANSI escape code (0x1b) — proving the PTY wrapper
        // forced the process to see a TTY.
        REQUIRE( accumulated.contains( '\x1b' ) );
        // Must NOT contain the no-TTY fallback text.
        REQUIRE_FALSE( accumulated.contains( QByteArrayLiteral( "NO_ANSI" ) ) );
        // pymobiledevice3's stderr must NOT leak into the log view, even though
        // the PTY (script) merges stdout/stderr — the sh -c wrapper redirects
        // the inner command's stderr to the transport's temp file.
        REQUIRE_FALSE( accumulated.contains( QByteArrayLiteral( "STDERR_LEAK" ) ) );

        stopAndDrainTransport( colorTransport );
    }

    // Without ANSI (no script wrapper), the process should NOT emit ANSI codes.
    {
        TestIosLogProcessTransport plainTransport( scriptPath, QStringLiteral( "DEVICE_UDID" ),
                                                   QString{}, false );
        QByteArray accumulated;
        QObject::connect( &plainTransport, &LiveSourceTransport::bytesReceived,
                          [ &accumulated ]( LiveSourceTransport::Generation,
                                            const QByteArray& chunk ) { accumulated += chunk; } );

        REQUIRE( plainTransport.startAndWait() );
        REQUIRE( waitForTransportCondition( plainTransport,
                                            [ & ] { return accumulated.contains( '\n' ); } ) );

        INFO( "Accumulated bytes: " << accumulated.toStdString() );
        // Must NOT contain ANSI escape codes — plain pipe, no TTY.
        REQUIRE_FALSE( accumulated.contains( '\x1b' ) );
        // Must contain the no-TTY fallback text.
        REQUIRE( accumulated.contains( QByteArrayLiteral( "NO_ANSI" ) ) );
        // Without the PTY wrapper, stderr goes to the temp file too — no leak.
        REQUIRE_FALSE( accumulated.contains( QByteArrayLiteral( "STDERR_LEAK" ) ) );

        stopAndDrainTransport( plainTransport );
    }
#else
    SUCCEED( "PTY wrapper test is macOS-only." );
#endif
}

TEST_CASE( "IosLogProcessTransport clear command is an inert no-op" )
{
    TestIosLogProcessTransport transport( QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
                                          QStringLiteral( "00008030-001C195E36D8802E" ),
                                          QString{} );

    const auto clear = transport.clearCommandForTest();
#ifdef Q_OS_WIN
    REQUIRE( clear.program == QStringLiteral( "cmd" ) );
    REQUIRE(
        clear.arguments
        == QStringList{ QStringLiteral( "/c" ), QStringLiteral( "exit" ), QStringLiteral( "0" ) } );
#else
    REQUIRE( clear.program == QStringLiteral( "true" ) );
    REQUIRE( clear.arguments.isEmpty() );
#endif
}

TEST_CASE( "IosLogProcessTransport lists devices using full JSON output" )
{
#ifdef Q_OS_MAC
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto scriptPath = tempDir.filePath( QStringLiteral( "pymobiledevice3" ) );
    QFile script( scriptPath );
    REQUIRE( script.open( QIODevice::WriteOnly | QIODevice::Text ) );
    script.write( "#!/bin/sh\n"
                  "printf '[{\"Identifier\":\"00008030\",\"DeviceName\":\"Test iPhone\","
                  "\"ProductType\":\"iPhone14,2\",\"ProductVersion\":\"17.0\"}]\\n'\n" );
    script.close();
    REQUIRE( script.setPermissions( QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner ) );

    QString error;
    const auto devices = IosLogProcessTransport::listDevices( scriptPath, &error );
    REQUIRE( error.isEmpty() );
    REQUIRE( devices.size() == 1 );
    CHECK( devices.front().udid == QStringLiteral( "00008030" ) );
    CHECK( devices.front().description == QStringLiteral( "Test iPhone" ) );
    CHECK( devices.front().productType == QStringLiteral( "iPhone14,2" ) );
    CHECK( devices.front().productVersion == QStringLiteral( "17.0" ) );
#else
    SUCCEED( "pymobiledevice3 device listing is macOS-only." );
#endif
}

TEST_CASE( "IosLogProcessTransport falls back to --simple when full listing fails" )
{
#ifdef Q_OS_MAC
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto scriptPath = tempDir.filePath( QStringLiteral( "pymobiledevice3" ) );
    QFile script( scriptPath );
    REQUIRE( script.open( QIODevice::WriteOnly | QIODevice::Text ) );
    // Legacy (full) listing fails; --simple returns UDID-only JSON
    script.write( "#!/bin/sh\n"
                  "case \"$*\" in\n"
                  "  *--simple*) printf '[\"00008030\"]\\n' ;;\n"
                  "  *) echo 'Full listing not supported' >&2; exit 2 ;;\n"
                  "esac\n" );
    script.close();
    REQUIRE( script.setPermissions( QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner ) );

    QString error;
    const auto devices = IosLogProcessTransport::listDevices( scriptPath, &error );
    REQUIRE( error.isEmpty() );
    REQUIRE( devices.size() == 1 );
    CHECK( devices.front().udid == QStringLiteral( "00008030" ) );
#else
    SUCCEED( "pymobiledevice3 device listing is macOS-only." );
#endif
}

TEST_CASE( "IosLogProcessTransport reports unsupported device listing off macOS" )
{
#ifndef Q_OS_MAC
    QString error;
    const auto devices = IosLogProcessTransport::listDevices( QString{}, &error );
    REQUIRE( devices.isEmpty() );
    REQUIRE_FALSE( error.isEmpty() );
#else
    SUCCEED( "iOS device listing is macOS-only and covered by command construction here." );
#endif
}

TEST_CASE( "AdbProcessTransport reports startup failures through the transport interface" )
{
    TestAdbProcessTransport transport( QStringLiteral( "/path/that/does/not/exist/adb" ),
                                       QStringLiteral( "serial" ), {} );
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );

    REQUIRE_FALSE( transport.startAndWait() );
    REQUIRE( errorSpy.safeWait() );
    REQUIRE( stateSpy.count() >= 1 );
    REQUIRE_FALSE( transport.lastError().isEmpty() );
}

TEST_CASE( "AdbProcessTransport listDevices returns an error when adb cannot start" )
{
    QString error;
    const auto devices = AdbProcessTransport::listDevices(
        QStringLiteral( "/path/that/does/not/exist/adb" ), &error );

    REQUIRE( devices.isEmpty() );
    REQUIRE_FALSE( error.isEmpty() );
}

TEST_CASE( "AdbDeviceListProvider returns same results as static listDevices" )
{
    // The provider abstraction should return identical results to the
    // old static method on AdbProcessTransport.
    QString providerError;
    AdbDeviceListProvider provider( QStringLiteral( "/path/that/does/not/exist/adb" ) );
    const auto devices = provider.listDevices( &providerError );

    QString staticError;
    const auto staticDevices = AdbProcessTransport::listDevices(
        QStringLiteral( "/path/that/does/not/exist/adb" ), &staticError );

    REQUIRE( devices.isEmpty() );
    REQUIRE( staticDevices.isEmpty() );
    REQUIRE_FALSE( providerError.isEmpty() );
    REQUIRE_FALSE( staticError.isEmpty() );
}

TEST_CASE( "AdbDeviceListProvider reports unknown availability on discovery error" )
{
    AdbDeviceListProvider provider( QStringLiteral( "/nonexistent/adb" ) );
    const auto result = provider.deviceAvailability( QStringLiteral( "any-serial" ) );

    CHECK( result.availability == DeviceAvailability::Unknown );
    REQUIRE( result.error.has_value() );
    CHECK( result.error->category == klogg::livecapture::ErrorCategory::Configuration );
}

TEST_CASE( "AdbDeviceListProvider listDevicesAsync returns a valid future" )
{
    AdbDeviceListProvider provider( QStringLiteral( "/nonexistent/adb" ) );
    auto future = provider.listDevicesAsync();

    // The future should be valid (has been started).
    // Use isStarted() instead of isValid() for Qt 5 compatibility
    // (isValid() was added in Qt 6.0).
    REQUIRE( future.isStarted() );

    // Wait for it to complete — should resolve to an empty list since
    // the executable doesn't exist.
    future.waitForFinished();
    REQUIRE( future.result().isEmpty() );
}

TEST_CASE( "IosDeviceListProvider reports unknown availability on discovery error" )
{
    IosDeviceListProvider provider( QStringLiteral( "/nonexistent/pymobiledevice3" ) );
    const auto result = provider.deviceAvailability( QStringLiteral( "any-udid" ) );

    CHECK( result.availability == DeviceAvailability::Unknown );
    REQUIRE( result.error.has_value() );
    CHECK( result.error->category == klogg::livecapture::ErrorCategory::Configuration );
}

TEST_CASE( "IosDeviceListProvider listDevicesAsync returns a valid future" )
{
    IosDeviceListProvider provider( QStringLiteral( "/nonexistent/pymobiledevice3" ) );
    auto future = provider.listDevicesAsync();

    // Use isStarted() instead of isValid() for Qt 5 compatibility.
    REQUIRE( future.isStarted() );

    future.waitForFinished();
    // On non-macOS or with nonexistent executable, result should be empty.
    REQUIRE( future.result().isEmpty() );
}

TEST_CASE( "AdbProcessTransport surfaces immediate post-start failures as transport errors" )
{
    ImmediateFailureAdbProcessTransport transport;
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );

    REQUIRE_FALSE( transport.startAndWait() );
    REQUIRE( errorSpy.safeWait() );
    REQUIRE( stateSpy.count() >= 1 );
    REQUIRE_FALSE( transport.lastError().isEmpty() );
}

TEST_CASE( "AdbProcessTransport explains legacy logcat wall-time format rejection" )
{
    const auto reportStarted = GENERATE( false, true );
    CAPTURE( reportStarted );
    LegacyLogcatFormatFailureTransport transport( reportStarted );
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    QString errorAtTerminalState;
    QStringList notifications;
    QObject::connect( &transport, &LiveSourceTransport::stateChanged,
                      [ & ]( LiveSourceTransport::Generation generation,
                             LiveSourceTransport::State state ) {
                          CHECK( generation == 1 );
                          if ( state == LiveSourceTransport::State::Error ) {
                              errorAtTerminalState = transport.lastError();
                              notifications.append( QStringLiteral( "terminal-state" ) );
                          }
                          CHECK( state != LiveSourceTransport::State::Connected );
                      } );
    QObject::connect( &transport, &LiveSourceTransport::errorOccurred,
                      [ & ]( LiveSourceTransport::Generation generation, const QString& error ) {
                          CHECK( generation == 1 );
                          CHECK( error == errorAtTerminalState );
                          notifications.append( QStringLiteral( "error-notification" ) );
                      } );

    REQUIRE_FALSE( transport.startAndWait() );
    CAPTURE( transport.lastError().toStdString() );
    CHECK( transport.lastError().contains( QStringLiteral( "Android 7.0" ) ) );
    CHECK( transport.lastError().contains( QStringLiteral( "source-device wall time" ) ) );
    CHECK( transport.lastError().contains( QStringLiteral( "Invalid parameter year to -v" ) ) );
    CHECK( errorAtTerminalState == transport.lastError() );
    REQUIRE( errorSpy.count() == 1 );
    CHECK( errorSpy.at( 0 ).at( 1 ).toString() == transport.lastError() );
    CHECK( notifications == QStringList{ QStringLiteral( "terminal-state" ),
                                        QStringLiteral( "error-notification" ) } );
}

TEST_CASE( "OptionsDialog exposes no legacy live-source executable or raw-argument controls" )
{
    ScopedOptionsDialogConfigurationGuard configGuard;

    OptionsDialog dialog;

    const QStringList retiredObjectNames{
        QStringLiteral( "adbExecutableLineEdit" ),    QStringLiteral( "adbLogcatArgsLineEdit" ),
        QStringLiteral( "adbDetectButton" ),          QStringLiteral( "adbExecutableLabel" ),
        QStringLiteral( "adbLogcatArgsLabel" ),       QStringLiteral( "adbHelpLabel" ),
        QStringLiteral( "iosLogExecutableLineEdit" ), QStringLiteral( "iosLogArgsLineEdit" ),
        QStringLiteral( "iosLogDetectButton" ),
    };
    for ( const auto& objectName : retiredObjectNames ) {
        INFO( "retired object: " << objectName.toStdString() );
        CHECK( dialog.findChild<QObject*>( objectName ) == nullptr );
    }
    CHECK( dialog.findChildren<QFileDialog*>().isEmpty() );

    auto* backupCount
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceRollingBackupCountSpinBox" ) );
    REQUIRE( backupCount != nullptr );
    CHECK( backupCount->specialValueText() == QStringLiteral( "Keep all" ) );
    CHECK( backupCount->toolTip().contains( QStringLiteral( "keep all" ), Qt::CaseInsensitive ) );
    CHECK_FALSE( backupCount->toolTip().contains( QStringLiteral( "only the current" ),
                                                  Qt::CaseInsensitive ) );

    REQUIRE( QMetaObject::invokeMethod( &dialog, "updateConfigFromDialog", Qt::DirectConnection ) );
}

TEST_CASE( "OptionsDialog default shortcut table keeps Apply and OK enabled" )
{
    if ( skipHeadlessOptionsDialogTest() ) {
        return;
    }

    ScopedOptionsDialogConfigurationGuard configGuard;
    auto& config = Configuration::getSynced();
    config.setShortcuts( {} );
    config.save();

    OptionsDialog dialog;
    auto* buttonBox = dialog.findChild<QDialogButtonBox*>( QStringLiteral( "buttonBox" ) );
    REQUIRE( buttonBox != nullptr );

    auto* okButton = buttonBox->button( QDialogButtonBox::Ok );
    auto* applyButton = buttonBox->button( QDialogButtonBox::Apply );
    REQUIRE( okButton != nullptr );
    REQUIRE( applyButton != nullptr );
    CHECK( okButton->isEnabled() );
    CHECK( applyButton->isEnabled() );
}

TEST_CASE( "OptionsDialog persists changed font size from preferences" )
{
    if ( skipHeadlessOptionsDialogTest() ) {
        return;
    }

    ScopedOptionsDialogConfigurationGuard configGuard;
    auto& config = Configuration::getSynced();
    const auto originalFont = config.mainFont();
    const auto baseSize = originalFont.pointSize() > 0 ? originalFont.pointSize() : 10;
    config.setMainFont( QFont{ originalFont.family(), baseSize } );
    config.save();

    OptionsDialog dialog;
    auto* fontSizeBox = dialog.findChild<QComboBox*>( QStringLiteral( "fontSizeBox" ) );
    REQUIRE( fontSizeBox != nullptr );

    const auto requestedSize = baseSize == 13 ? 14 : 13;
    auto sizeIndex = fontSizeBox->findText( QString::number( requestedSize ) );
    if ( sizeIndex == -1 ) {
        fontSizeBox->addItem( QString::number( requestedSize ) );
        sizeIndex = fontSizeBox->findText( QString::number( requestedSize ) );
    }
    REQUIRE( sizeIndex != -1 );
    fontSizeBox->setCurrentIndex( sizeIndex );

    REQUIRE( QMetaObject::invokeMethod( &dialog, "updateConfigFromDialog", Qt::DirectConnection ) );

    const auto restoredFont = Configuration::getSynced().mainFont();
    CHECK( restoredFont.pointSize() == requestedSize );
}

TEST_CASE( "OptionsDialog reset buttons restore defaults and can be applied" )
{
    if ( skipHeadlessOptionsDialogTest() ) {
        return;
    }

    ScopedOptionsDialogConfigurationGuard configGuard;

    auto& config = Configuration::getSynced();
    config.setVersionCheckingEnabled( false );
    config.setLineSpacingPercent( Configuration::MaxLineSpacingPercent );
    config.setPollIntervalMs( 12345 );
    config.setAdbLogcatAnsiOutputEnabled( true );
    config.setIosLogAnsiOutputEnabled( true );
    config.setUseSearchResultsCache( false );
    config.setShortcuts( { { ShortcutAction::MainWindowOpenFile,
                             QStringList{ QStringLiteral( "Ctrl+Shift+P" ) } } } );
    config.save();

    auto& savedSearches = SavedSearches::getSynced();
    savedSearches.setHistorySize( 7 );
    savedSearches.save();
    auto& recentFiles = RecentFiles::getSynced();
    recentFiles.setFilesHistoryMaxItems( 9 );
    recentFiles.save();

    OptionsDialog dialog;
    const QStringList resetButtons{
        QStringLiteral( "resetGeneralDefaultsButton" ),
        QStringLiteral( "resetViewDefaultsButton" ),
        QStringLiteral( "resetFileDefaultsButton" ),
        QStringLiteral( "resetLiveSourceDefaultsButton" ),
        QStringLiteral( "restoreShortcutsDefaults" ),
        QStringLiteral( "resetAdvancedDefaultsButton" ),
    };

    for ( const auto& objectName : resetButtons ) {
        auto* button = dialog.findChild<QPushButton*>( objectName );
        REQUIRE( button != nullptr );
        button->click();
        QCoreApplication::processEvents();
    }

    REQUIRE( QMetaObject::invokeMethod( &dialog, "updateConfigFromDialog", Qt::DirectConnection ) );

    const Configuration defaults;
    const SavedSearches defaultSavedSearches;
    const RecentFiles defaultRecentFiles;
    const auto& restoredConfig = Configuration::getSynced();

    CHECK( restoredConfig.versionCheckingEnabled() == defaults.versionCheckingEnabled() );
    CHECK( restoredConfig.lineSpacingPercent() == defaults.lineSpacingPercent() );
    CHECK( restoredConfig.pollIntervalMs() == defaults.pollIntervalMs() );
    CHECK( restoredConfig.adbLogcatAnsiOutputEnabled() == defaults.adbLogcatAnsiOutputEnabled() );
    CHECK( restoredConfig.iosLogAnsiOutputEnabled() == defaults.iosLogAnsiOutputEnabled() );
    CHECK( restoredConfig.useSearchResultsCache() == defaults.useSearchResultsCache() );
    CHECK( SavedSearches::getSynced().historySize() == defaultSavedSearches.historySize() );
    CHECK( RecentFiles::getSynced().filesHistoryMaxItems()
           == defaultRecentFiles.filesHistoryMaxItems() );

    const auto restoredOpenFileShortcuts = ShortcutAction::shortcutKeys(
        ShortcutAction::MainWindowOpenFile, restoredConfig.shortcuts() );
    const auto defaultOpenFileShortcuts
        = ShortcutAction::shortcutKeys( ShortcutAction::MainWindowOpenFile, {} );
    CHECK_FALSE(
        restoredOpenFileShortcuts.contains( QKeySequence( QStringLiteral( "Ctrl+Shift+P" ) ) ) );
    for ( const auto& defaultShortcut : defaultOpenFileShortcuts ) {
        CHECK( restoredOpenFileShortcuts.contains( defaultShortcut ) );
    }
}

TEST_CASE( "OptionsDialog File and Live Source tab widgets do not overlap vertically" )
{
    ScopedOptionsDialogConfigurationGuard configGuard;

    OptionsDialog dialog;

    auto* tabWidget = dialog.findChild<QTabWidget*>( QStringLiteral( "tabWidget" ) );
    REQUIRE( tabWidget != nullptr );

    dialog.show();
    QCoreApplication::processEvents();

    // Check each tab for widget overlap at minimum dialog size
    const QStringList tabNames{
        QStringLiteral( "file_watch_tab" ),
        QStringLiteral( "liveSourceTab" ),
    };

    for ( const auto& tabName : tabNames ) {
        auto* tab = dialog.findChild<QWidget*>( tabName );
        REQUIRE( tab != nullptr );
        tabWidget->setCurrentWidget( tab );
        QCoreApplication::processEvents();

        dialog.resize( dialog.minimumSizeHint() );
        QCoreApplication::processEvents();

        auto* layout = tab->layout();
        REQUIRE( layout != nullptr );

        QList<QWidget*> visibleChildren;
        for ( int i = 0; i < layout->count(); ++i ) {
            auto* item = layout->itemAt( i );
            if ( item && item->widget() && item->widget()->isVisible() ) {
                visibleChildren.append( item->widget() );
            }
        }

        REQUIRE( visibleChildren.size() >= 2 );

        for ( int i = 0; i < visibleChildren.size() - 1; ++i ) {
            auto* current = visibleChildren[ i ];
            auto* next = visibleChildren[ i + 1 ];

            const auto currentBottom = current->geometry().bottom();
            const auto nextTop = next->geometry().top();
            const int gap = nextTop - currentBottom;

            INFO( "[" << tabName.toStdString() << "] Widget " << i << ": \""
                      << current->objectName().toStdString() << "\" bottom=" << currentBottom
                      << " vs Widget " << ( i + 1 ) << ": \"" << next->objectName().toStdString()
                      << "\" top=" << nextTop << " gap=" << gap );

            CHECK( gap >= 1 );
        }
    }

    dialog.close();
    QCoreApplication::processEvents();
}

namespace {
// A minimal ProcessLiveSourceTransport subclass that runs a long-lived process
// without ADB-specific argument decoration, for testing disconnect behavior.
class LongRunningTestTransport
    : public GenerationDrivenProcessTransport<ProcessLiveSourceTransport> {
public:
    Command streamingCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "ping" ),
                 { QStringLiteral( "-n" ),
                   QStringLiteral( "60" ),
                   QStringLiteral( "127.0.0.1" ) } };
#else
        return { QStringLiteral( "sleep" ), { QStringLiteral( "60" ) } };
#endif
    }

    Command clearCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ), { QStringLiteral( "/c" ), QStringLiteral( "echo" ) } };
#else
        return { QStringLiteral( "true" ), {} };
#endif
    }
};

class FiniteSuccessfulTestTransport
    : public GenerationDrivenProcessTransport<ProcessLiveSourceTransport> {
public:
    QString stderrFilePathForTest() const
    {
        return stderrFilePath();
    }

    Command streamingCommand() const override
    {
        // Park on stdin EOF so the real OS process stays alive through startup
        // grace, then exits cleanly with code 0 as soon as triggerUnexpectedCleanExit()
        // closes its write channel.
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ),
                 { QStringLiteral( "/c" ), QStringLiteral( "set /p _eof= & exit /b 0" ) } };
#else
        return { QStringLiteral( "/bin/sh" ),
                 { QStringLiteral( "-c" ), QStringLiteral( "read _eof; exit 0" ) } };
#endif
    }

    Command clearCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ), { QStringLiteral( "/c" ), QStringLiteral( "echo" ) } };
#else
        return { QStringLiteral( "true" ), {} };
#endif
    }

    void triggerUnexpectedCleanExit()
    {
        REQUIRE( activeProcess_ != nullptr );
        activeProcess_->closeWriteChannel();
        activeProcess_ = nullptr;
    }

protected:
    void startProcessAsync( QProcess& process ) override
    {
        activeProcess_ = &process;
        GenerationDrivenProcessTransport<ProcessLiveSourceTransport>::startProcessAsync( process );
    }

private:
    QPointer<QProcess> activeProcess_;
};

// Exits during startup after writing a recognizable line to stderr — exercises
// the generation-driven startup-failure error-capture path.
class StartupStderrFailureTransport
    : public GenerationDrivenProcessTransport<ProcessLiveSourceTransport> {
public:
    Command streamingCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ),
                 { QStringLiteral( "/c" ),
                   QStringLiteral( "echo startup-boom 1>&2 & exit /b 13" ) } };
#else
        return { QStringLiteral( "/bin/sh" ),
                 { QStringLiteral( "-c" ), QStringLiteral( "echo startup-boom >&2; exit 13" ) } };
#endif
    }

    Command clearCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ), { QStringLiteral( "/c" ), QStringLiteral( "echo" ) } };
#else
        return { QStringLiteral( "true" ), {} };
#endif
    }
};

class DeferredStartTestTransport
    : public GenerationDrivenProcessTransport<ProcessLiveSourceTransport> {
public:
    enum class Mode { LongRunning, StderrFailure };

    DeferredStartTestTransport( Mode mode, AsyncStartupTiming timing )
        : mode_( mode )
        , timing_( timing )
    {
    }

    Command streamingCommand() const override
    {
        if ( mode_ == Mode::StderrFailure ) {
#ifdef Q_OS_WIN
            return { QStringLiteral( "cmd" ),
                     { QStringLiteral( "/c" ),
                       QStringLiteral( "echo startup-boom 1>&2 & exit /b 13" ) } };
#else
            return { QStringLiteral( "/bin/sh" ),
                     { QStringLiteral( "-c" ),
                       QStringLiteral( "echo startup-boom >&2; exit 13" ) } };
#endif
        }

#ifdef Q_OS_WIN
        return { QStringLiteral( "ping" ),
                 { QStringLiteral( "-n" ),
                   QStringLiteral( "60" ),
                   QStringLiteral( "127.0.0.1" ) } };
#else
        return { QStringLiteral( "sleep" ), { QStringLiteral( "60" ) } };
#endif
    }

    Command clearCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ), { QStringLiteral( "/c" ), QStringLiteral( "echo" ) } };
#else
        return { QStringLiteral( "true" ), {} };
#endif
    }

    bool hasPendingStart() const
    {
        return pendingProcess_ != nullptr;
    }

    QProcess* pendingProcessForTest() const
    {
        return pendingProcess_;
    }

    QString stderrFilePathForTest() const
    {
        return stderrFilePath();
    }

    int startRequestCount() const
    {
        return startRequestCount_;
    }

    void releaseStart()
    {
        REQUIRE( pendingProcess_ != nullptr );
        auto* const process = pendingProcess_;
        pendingProcess_ = nullptr;
        if ( mode_ == Mode::StderrFailure ) {
            // Write directly to the transport's stderr capture file and emit
            // started -> finished(13) deterministically so slow shell startup
            // cannot race the post-start grace window.
            QFile capture( stderrFilePath() );
            REQUIRE( capture.open( QIODevice::WriteOnly | QIODevice::Truncate ) );
            const auto payload = QByteArrayLiteral( "startup-boom\n" );
            REQUIRE( capture.write( payload ) == payload.size() );
            capture.close();
            const QPointer<QProcess> guard( process );
            REQUIRE( QMetaObject::invokeMethod(
                process,
                [ guard ] {
                    if ( !guard ) {
                        return;
                    }
                    REQUIRE( QMetaObject::invokeMethod( guard.data(), "started",
                                                        Qt::DirectConnection ) );
                    REQUIRE( QMetaObject::invokeMethod(
                        guard.data(), "finished", Qt::DirectConnection, Q_ARG( int, 13 ),
                        Q_ARG( QProcess::ExitStatus, QProcess::NormalExit ) ) );
                },
                Qt::QueuedConnection ) );
            return;
        }
        process->start();
    }

protected:
    void startProcessAsync( QProcess& process ) override
    {
        pendingProcess_ = &process;
        ++startRequestCount_;
    }

    AsyncStartupTiming asyncStartupTiming() const override
    {
        return timing_;
    }

private:
    Mode mode_;
    AsyncStartupTiming timing_;
    QProcess* pendingProcess_ = nullptr;
    int startRequestCount_ = 0;
};
} // namespace

namespace {
// Exercise terminal observation and Catch diagnostics without an OS child-start race.
class DiagnosticTerminalTransport : public ProcessLiveSourceTransport {
public:
    explicit DiagnosticTerminalTransport( bool failedToStart )
        : failedToStart_( failedToStart )
    {
    }

protected:
    Command streamingCommand() const override
    {
        return { QStringLiteral( "startup-diagnostic-fixture" ), {} };
    }

    Command clearCommand() const override
    {
        return {};
    }

    void startProcessAsync( QProcess& process ) override
    {
        if ( failedToStart_ ) {
            QFile capture( stderrFilePath() );
            REQUIRE( capture.open( QIODevice::WriteOnly ) );
            const auto error = QByteArrayLiteral( "synthetic-startup-error\n" );
            REQUIRE( capture.write( error ) == error.size() );
        }
        const QPointer<QProcess> guard( &process );
        const QPointer<DiagnosticTerminalTransport> transport( this );
        REQUIRE( QMetaObject::invokeMethod(
            &process,
            [ guard, transport, failedToStart = failedToStart_ ] {
                REQUIRE( guard );
                if ( failedToStart ) {
                    REQUIRE( QMetaObject::invokeMethod(
                        guard.data(), "errorOccurred", Qt::DirectConnection,
                        Q_ARG( QProcess::ProcessError, QProcess::FailedToStart ) ) );
                }
                else {
                    REQUIRE( QMetaObject::invokeMethod(
                        guard.data(), "finished", Qt::DirectConnection, Q_ARG( int, 17 ),
                        Q_ARG( QProcess::ExitStatus, QProcess::NormalExit ) ) );
                }
                REQUIRE( transport );
                // Foreign notifications must not overwrite this attempt's result or cause.
                Q_EMIT transport->stateChanged( Generation{ 99 }, State::Connected );
                Q_EMIT transport->errorOccurred( Generation{ 99 },
                                                 QStringLiteral( "foreign-generation-error" ) );
            },
            Qt::QueuedConnection ) );
    }

private:
    bool failedToStart_;
};
} // namespace

TEST_CASE( "Transport startup diagnostic intentional failure fixture",
           "[.transport-startup-diagnostic]" )
{
    const auto failedToStart = GENERATE( false, true );
    GenerationDrivenProcessTransport<DiagnosticTerminalTransport> transport( failedToStart );
    // Intentionally fails at the caller, after startAndWait's local INFO scope ends.
    REQUIRE( transport.startAndWait() );
}

TEST_CASE( "Transport startup diagnostic text is bounded" )
{
    const auto shortText = QStringLiteral( "known startup error" );
    CHECK( boundedStartupText( shortText ) == shortText );
    const auto bounded = boundedStartupText( QString( 4096, QLatin1Char( 'x' ) ) );
    CHECK( bounded.size() <= 512 );
    CHECK( bounded.endsWith( QStringLiteral( "<truncated>" ) ) );
}

TEST_CASE( "Transport startup terminal diagnostics survive the helper return" )
{
    QTemporaryDir isolated;
    REQUIRE( isolated.isValid() );
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert( QStringLiteral( "KLOGG_PORTABLE_CONFIG_DIR" ),
                        isolated.filePath( QStringLiteral( "config" ) ) );
    environment.insert( QStringLiteral( "KLOGG_CAPTURE_COORDINATION_ROOT" ),
                        isolated.filePath( QStringLiteral( "coordination" ) ) );
    QProcess child;
    child.setProcessEnvironment( environment );
    child.setWorkingDirectory( isolated.path() );
    child.setProcessChannelMode( QProcess::SeparateChannels );
    SafeQSignalSpy finished( &child, qOverload<int, QProcess::ExitStatus>( &QProcess::finished ) );
    child.start( QCoreApplication::applicationFilePath(),
                 { QStringLiteral( "-platform" ), QStringLiteral( "offscreen" ),
                   QStringLiteral( "[.transport-startup-diagnostic]" ),
                   QStringLiteral( "--reporter" ), QStringLiteral( "xml" ) } );
    const auto completed = finished.safeWait( kAsyncCompletionTimeoutMs );
    // XML preserves diagnostic tokens rather than wrapping at hyphens. Separate
    // stderr prevents an unrelated log line from satisfying a diagnostic check.
    const auto output = child.readAllStandardOutput();
    INFO( "Diagnostic child output: " << output.left( 12000 ).toStdString() );
    INFO( "Diagnostic child stderr: " << child.readAllStandardError().left( 4000 ).toStdString() );
    CAPTURE( child.errorString().toStdString(), child.exitCode() );
    REQUIRE( completed );
    REQUIRE( child.exitStatus() == QProcess::NormalExit );
    REQUIRE( child.exitCode() == 2 );
    CHECK( output.count( "Transport startup diagnostic:" ) == 2 );
    CHECK( output.simplified().contains( "last_error=Live source exited unexpectedly (17)" ) );
    CHECK( output.contains( "last_error=synthetic-startup-error" ) );
    CHECK( output.simplified().count( "generation=1 completed=1 connected=0" ) == 2 );
    CHECK( output.count( "program=startup-diagnostic-fixture" ) == 2 );
    CHECK( output.count( "started_reported_pid=unobserved" ) == 2 );
    CHECK( output.contains( "error_signal=0" ) );
    CHECK( output.contains( "exit_code=17" ) );
    CHECK( output.contains( "exit_status=0" ) );
}

TEST_CASE( "ProcessLiveSourceTransport suppresses errorOccurred during intentional disconnect" )
{
    LongRunningTestTransport transport;

    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );

    // Connect -- the long-running process starts successfully
    REQUIRE( transport.startAndWait() );

    // Disconnect detaches the process and removes all transport signal
    // connections before terminating it.
    stopAndDrainTransport( transport );

    // The detached process can no longer report its intentional termination.
    CHECK( errorSpy.count() == 0 );

    // The final state should be Disconnected (not Error)
    REQUIRE( stateSpy.count() >= 1 );
    const auto lastState
        = stateSpy.at( stateSpy.count() - 1 ).at( 1 ).value<LiveSourceTransport::State>();
    CHECK( lastState == LiveSourceTransport::State::Disconnected );
}

TEST_CASE( "ProcessLiveSourceTransport treats unexpected clean process exit as error" )
{
    FiniteSuccessfulTestTransport transport;

    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );
    SafeQSignalSpy stoppedSpy( &transport,
                               SIGNAL( stopped( LiveSourceTransport::Generation, quint64 ) ) );

    REQUIRE( transport.startAndWait() );
    const auto failedCapturePath = transport.stderrFilePathForTest();
    REQUIRE( QFileInfo::exists( failedCapturePath ) );

    transport.triggerUnexpectedCleanExit();

    REQUIRE( errorSpy.safeWait( kAsyncCompletionTimeoutMs ) );
    REQUIRE( stoppedSpy.safeWait( kAsyncCompletionTimeoutMs ) );
    REQUIRE_FALSE( transport.lastError().isEmpty() );
    REQUIRE( transport.stderrFilePathForTest() != failedCapturePath );
    REQUIRE( QFileInfo::exists( transport.stderrFilePathForTest() ) );

    drainDeferredDeletes();
    REQUIRE( waitUiState( [ & ] { return !QFileInfo::exists( failedCapturePath ); } ) );
    CHECK_FALSE( QFileInfo::exists( failedCapturePath ) );

    REQUIRE( stateSpy.count() >= 1 );
    const auto lastState
        = stateSpy.at( stateSpy.count() - 1 ).at( 1 ).value<LiveSourceTransport::State>();
    CHECK( lastState == LiveSourceTransport::State::Error );
}

TEST_CASE( "ProcessLiveSourceTransport async disconnect returns immediately" )
{
    LongRunningTestTransport transport;

    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );
    SafeQSignalSpy stoppedSpy( &transport,
                               SIGNAL( stopped( LiveSourceTransport::Generation, quint64 ) ) );

    REQUIRE( transport.startAndWait() );

    QElapsedTimer timer;
    timer.start();
    transport.stopCurrent();
    const auto elapsed = timer.elapsed();

    // Disconnect transitions synchronously to Disconnected without waiting for
    // OS child exit, then retires the detached process asynchronously.
    REQUIRE( stateSpy.count() >= 1 );
    CHECK( stateSpy.at( stateSpy.count() - 1 ).at( 1 ).value<LiveSourceTransport::State>()
           == LiveSourceTransport::State::Disconnected );

    // Disconnect should complete in well under 100ms (no blocking
    // waitForFinished). Local-only budget: CI covers the non-blocking contract
    // through the synchronous Disconnected state and deferred cleanup drain.
    KLOGG_CHECK_PERF_BUDGET( elapsed < 100 );  // lint-allow: perf-budget -- Local disconnect speed; CI verifies synchronous Disconnected transition and deferred cleanup.

    REQUIRE( stoppedSpy.safeWait( kAsyncCompletionTimeoutMs ) );
    drainDeferredDeletes();
}

// ---------------------------------------------------------------------------
// generation start — non-blocking startup detection (replaces the
// blocking waitForStarted + grace loop for the auto-reconnect path)
// ---------------------------------------------------------------------------

TEST_CASE( "ProcessLiveSourceTransport generation start returns with startup pending" )
{
    DeferredStartTestTransport transport( DeferredStartTestTransport::Mode::LongRunning,
                                          { 3000, 20 } );
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );

    transport.startAsync();

    REQUIRE( transport.startRequestCount() == 1 );
    REQUIRE( transport.hasPendingStart() );
    REQUIRE( stateSpy.count() == 1 );
    CHECK( stateSpy.at( 0 ).at( 1 ).value<LiveSourceTransport::State>()
           == LiveSourceTransport::State::Connecting );
    CHECK( errorSpy.count() == 0 );

    transport.stopCurrent();
}

namespace {
bool spyContainsState( const SafeQSignalSpy& spy, LiveSourceTransport::State target )
{
    for ( int i = 0; i < spy.count(); ++i ) {
        if ( spy.at( i ).at( 1 ).value<LiveSourceTransport::State>() == target ) {
            return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE( "ProcessLiveSourceTransport reports stopped after a pending process is deleted" )
{
    DeferredStartTestTransport transport( DeferredStartTestTransport::Mode::LongRunning,
                                          { 3000, 20 } );
    SafeQSignalSpy stoppedSpy( &transport,
                               SIGNAL( stopped( LiveSourceTransport::Generation, quint64 ) ) );
    transport.startAsync();
    REQUIRE( transport.hasPendingStart() );

    transport.stopCurrent();
    QCoreApplication::sendPostedEvents( nullptr, QEvent::DeferredDelete );
    QCoreApplication::processEvents();

    REQUIRE( stoppedSpy.count() == 1 );
    CHECK( stoppedSpy.at( 0 ).at( 1 ).toULongLong() == 0u );
}

TEST_CASE( "ProcessLiveSourceTransport starts grace only after QProcess started" )
{
    DeferredStartTestTransport transport( DeferredStartTestTransport::Mode::LongRunning,
                                          { 3000, 20 } );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    transport.startAsync();

    const QPointer<QProcess> process( transport.pendingProcessForTest() );
    REQUIRE( process );
    SafeQSignalSpy startedSpy( process.data(), &QProcess::started );
    SafeQSignalSpy processErrorSpy( process.data(), &QProcess::errorOccurred );

    // Hold QProcess in the pre-start phase longer than the post-start grace.
    QTest::qWait( 60 ); // lint-allow: test-timing -- hold pre-start past 20ms grace to verify grace starts only after QProcess::started
    QCoreApplication::processEvents();
    CHECK_FALSE( spyContainsState( stateSpy, LiveSourceTransport::State::Connected ) );
    CHECK_FALSE( spyContainsState( stateSpy, LiveSourceTransport::State::Error ) );
    CHECK( errorSpy.count() == 0 );

    transport.releaseStart();
    QElapsedTimer deadline;
    deadline.start();
    const bool settled = waitForTransportCondition( transport, [ & ] {
        return spyContainsState( stateSpy, LiveSourceTransport::State::Connected )
               || spyContainsState( stateSpy, LiveSourceTransport::State::Error );
    } );
    CAPTURE( settled, deadline.elapsed(), startedSpy.count(), processErrorSpy.count(),
             stateSpy.count(), errorSpy.count(), transport.lastError().toStdString() );
    INFO( "process state: " << ( process ? static_cast<int>( process->state() ) : -1 ) );
    REQUIRE( settled );
    REQUIRE( spyContainsState( stateSpy, LiveSourceTransport::State::Connected ) );

    stopAndDrainTransport( transport );
}

TEST_CASE( "ProcessLiveSourceTransport times out while waiting for QProcess started" )
{
    DeferredStartTestTransport transport( DeferredStartTestTransport::Mode::LongRunning,
                                          { 30, 10 } );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    transport.startAsync();

    REQUIRE( waitForTransportCondition( transport, [ & ] {
        return spyContainsState( stateSpy, LiveSourceTransport::State::Error );
    } ) );
    CHECK_FALSE( spyContainsState( stateSpy, LiveSourceTransport::State::Connected ) );
    REQUIRE( errorSpy.count() == 1 );
    CHECK( transport.lastError().contains( QStringLiteral( "Timed out" ) ) );
}

TEST_CASE( "ProcessLiveSourceTransport retires a timed-out process before reentrant reconnect" )
{
    DeferredStartTestTransport transport( DeferredStartTestTransport::Mode::LongRunning,
                                          { 30, 20 } );
    auto* firstProcess = static_cast<QProcess*>( nullptr );
    auto* secondProcess = static_cast<QProcess*>( nullptr );
    QString firstCapturePath;
    QString secondCapturePath;
    bool reconnected = false;
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );

    QObject::connect( &transport, &LiveSourceTransport::errorOccurred, &transport, [ & ] {
        if ( reconnected ) {
            return;
        }
        reconnected = true;
        transport.startAsync();
        secondProcess = transport.pendingProcessForTest();
        secondCapturePath = transport.stderrFilePathForTest();
    } );

    transport.startAsync();
    firstProcess = transport.pendingProcessForTest();
    firstCapturePath = transport.stderrFilePathForTest();
    REQUIRE( firstProcess != nullptr );
    REQUIRE( QFileInfo::exists( firstCapturePath ) );

    REQUIRE( waitForTransportCondition( transport, [ & ] { return reconnected; } ) );

    REQUIRE( reconnected );
    REQUIRE( secondProcess != nullptr );
    REQUIRE( secondProcess != firstProcess );
    REQUIRE( secondCapturePath != firstCapturePath );
    REQUIRE( QFileInfo::exists( secondCapturePath ) );

    REQUIRE( transport.startRequestCount() == 2 );
    REQUIRE( spyContainsState( stateSpy, LiveSourceTransport::State::Error ) );
    REQUIRE( stateSpy.at( stateSpy.count() - 1 ).at( 1 ).value<LiveSourceTransport::State>()
             == LiveSourceTransport::State::Connecting );

    stopAndDrainTransport( transport );
}

TEST_CASE( "ProcessLiveSourceTransport generation start detects startup failure" )
{
    TestAdbProcessTransport transport( QStringLiteral( "/path/that/does/not/exist/adb" ),
                                       QStringLiteral( "serial" ), {} );

    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );
    transport.startAsync();

    // A non-existent executable triggers errorOccurred(FailedToStart) within
    // the next event loop cycle.
    REQUIRE( waitForTransportCondition( transport, [ & ] {
        return spyContainsState( stateSpy, LiveSourceTransport::State::Error );
    } ) );
    REQUIRE( errorSpy.count() >= 1 );
    REQUIRE_FALSE( transport.lastError().isEmpty() );
}

TEST_CASE( "ProcessLiveSourceTransport preserves stderr during post-start grace" )
{
    DeferredStartTestTransport transport( DeferredStartTestTransport::Mode::StderrFailure,
                                          { 3000, 1000 } );
    SafeQSignalSpy stateSpy( &transport, SIGNAL( stateChanged( LiveSourceTransport::Generation,
                                                               LiveSourceTransport::State ) ) );
    SafeQSignalSpy errorSpy( &transport,
                             SIGNAL( errorOccurred( LiveSourceTransport::Generation, QString ) ) );
    transport.startAsync();

    drainDeferredDeletes();
    CHECK_FALSE( spyContainsState( stateSpy, LiveSourceTransport::State::Error ) );

    transport.releaseStart();
    REQUIRE( waitForTransportCondition( transport, [ & ] {
        return spyContainsState( stateSpy, LiveSourceTransport::State::Error );
    } ) );
    CHECK_FALSE( spyContainsState( stateSpy, LiveSourceTransport::State::Connected ) );
    REQUIRE( errorSpy.count() == 1 );
    REQUIRE( transport.lastError().contains( QStringLiteral( "startup-boom" ) ) );
    CHECK( errorSpy.at( 0 ).at( 1 ).toString().contains( QStringLiteral( "startup-boom" ) ) );

    transport.stopCurrent();
    drainDeferredDeletes();
}

TEST_CASE( "ProcessLiveSourceTransport reconnects immediately after async disconnect" )
{
    LongRunningTestTransport transport;

    REQUIRE( transport.startAndWait() );
    transport.stopCurrent();

    // Immediately reconnect -- should work since createProcess() made a fresh QProcess
    REQUIRE( transport.startAndWait() );

    stopAndDrainTransport( transport );
}

TEST_CASE( "Live-source dialogs expose only typed built-in transport controls" )
{
    ScopedAdbConfigurationGuard configGuard;
    const auto emptyAdbDiscovery = []( klogg::livecapture::Generation generation ) {
        return DeviceDiscoveryResult<AdbDeviceInfo>{ generation, {}, std::nullopt };
    };
    const auto emptyIosDiscovery = []( klogg::livecapture::Generation generation ) {
        return DeviceDiscoveryResult<IosDeviceInfo>{ generation, {}, std::nullopt };
    };

    AdbLogcatDialog adbDialog( emptyAdbDiscovery );
    IosLogDialog iosDialog( emptyIosDiscovery );

    for ( auto* dialog : std::vector<QDialog*>{ &adbDialog, &iosDialog } ) {
        for ( auto* lineEdit : dialog->findChildren<QLineEdit*>() ) {
            INFO( "line edit object: " << lineEdit->objectName().toStdString() );
            CHECK( qobject_cast<QAbstractSpinBox*>( lineEdit->parentWidget() ) != nullptr );
        }
        CHECK( dialog->findChildren<QFileDialog*>().isEmpty() );
        CHECK( dialog->findChild<QObject*>( QStringLiteral( "adbExecutableEdit" ) ) == nullptr );
        CHECK( dialog->findChild<QObject*>( QStringLiteral( "extraArgsEdit" ) ) == nullptr );
        CHECK( dialog->findChild<QObject*>( QStringLiteral( "iosLogExecutableEdit" ) ) == nullptr );

        const auto formLayouts = dialog->findChildren<QFormLayout*>();
        REQUIRE( formLayouts.size() == 1 );
        auto* form = formLayouts.front();
        for ( int row = 0; row < form->rowCount(); ++row ) {
            // QLayoutItem::widget() is non-const on Qt 5; keep the item mutable.
            auto* labelItem = form->itemAt( row, QFormLayout::LabelRole );
            if ( labelItem == nullptr ) {
                continue;
            }
            const auto* label = qobject_cast<QLabel*>( labelItem->widget() );
            REQUIRE( label != nullptr );
            INFO( "row " << row << " label object " << label->objectName().toStdString() );
            CHECK_FALSE( label->text().trimmed().isEmpty() );
        }
    }

    auto* adbDeviceCombo = adbDialog.findChild<QComboBox*>( QStringLiteral( "deviceCombo" ) );
    REQUIRE( adbDeviceCombo != nullptr );
    adbDeviceCombo->addItem( QStringLiteral( "Pixel 8 (ABC123)" ), QStringLiteral( "ABC123" ) );
    adbDeviceCombo->setCurrentIndex( 0 );

    const auto sessionData = adbDialog.sessionData();
    CHECK( sessionData.adbExecutable.isEmpty() );
    CHECK( sessionData.extraArgs.isEmpty() );
    CHECK( sessionData.adbBackend == AdbTransportBackend::SmartSocket );
    CHECK( sessionData.runIntent == klogg::livecapture::RunIntent::Running );
    CHECK( sessionData.deviceSerial == QStringLiteral( "ABC123" ) );
}

TEST_CASE( "Default live-source dialogs fail closed without legacy environment discovery" )
{
    AdbLogcatDialog adbDialog;
    CHECK_FALSE( hasFutureWatcherChild( adbDialog ) );

    IosLogDialog iosDialog;
    REQUIRE( QMetaObject::invokeMethod( &iosDialog, "refreshDevices", Qt::DirectConnection ) );
    CHECK_FALSE( hasFutureWatcherChild( iosDialog ) );
}

TEST_CASE( "iOS log stream session data serializes its source type" )
{
    AdbLogcatSessionData iosSessionData{
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008030-001C195E36D8802E" ),
        QStringLiteral( "iPhone Test" ),
        QStringLiteral( "--network" ),
        QStringLiteral( "ios-capture" ),
        QStringLiteral( "/tmp/ios.log" ),
        LiveLogSourceType::IosLogStream,
        true,
    };
    iosSessionData.iosBackend = IosTransportBackend::LegacyProcess;

    const auto json = QString::fromUtf8(
        QJsonDocument( iosSessionData.toJson() ).toJson( QJsonDocument::Compact ) );
    const auto restored = AdbLogcatSessionData::fromJson( json );

    REQUIRE( restored.sourceType == LiveLogSourceType::IosLogStream );
    REQUIRE( restored.documentId() == QStringLiteral( "ios-log://ios-capture" ) );
    REQUIRE( restored.persistedSourceType() == QStringLiteral( "ios_log_stream" ) );
    REQUIRE( restored.deviceSerial == QStringLiteral( "00008030-001C195E36D8802E" ) );
    REQUIRE( restored.adbExecutable.isEmpty() );
    REQUIRE( restored.extraArgs.isEmpty() );
    REQUIRE_FALSE( QJsonDocument::fromJson( json.toUtf8() )
                       .object()
                       .contains( QStringLiteral( "adbExecutable" ) ) );
    REQUIRE_FALSE( QJsonDocument::fromJson( json.toUtf8() )
                       .object()
                       .contains( QStringLiteral( "extraArgs" ) ) );
    REQUIRE( restored.iosBackend == IosTransportBackend::LegacyProcess );
    REQUIRE( restored.ansiOutputEnabled );
}

TEST_CASE( "Missing or tampered legacy backend fields fail closed to built-in transports" )
{
    const auto missingAndroid = AdbLogcatSessionData::fromJson( QStringLiteral(
        R"json({"sourceType":"adb_logcat","adbExecutable":"adb","deviceSerial":"SERIAL","captureId":"capture-android"})json" ) );
    CHECK( missingAndroid.adbBackend == AdbTransportBackend::SmartSocket );

    const auto tamperedAndroid = AdbLogcatSessionData::fromJson( QStringLiteral(
        R"json({"sourceType":"adb_logcat","adbBackend":"future_backend","adbExecutable":"adb","deviceSerial":"SERIAL","captureId":"capture-android"})json" ) );
    CHECK( tamperedAndroid.adbBackend == AdbTransportBackend::SmartSocket );

    const auto missingIos = AdbLogcatSessionData::fromJson( QStringLiteral(
        R"json({"sourceType":"ios_log_stream","adbExecutable":"pymobiledevice3","deviceSerial":"UDID","captureId":"capture-ios"})json" ) );
    CHECK( missingIos.iosBackend == IosTransportBackend::Native );

    const auto tamperedIos = AdbLogcatSessionData::fromJson( QStringLiteral(
        R"json({"sourceType":"ios_log_stream","iosBackend":"future_backend","adbExecutable":"pymobiledevice3","deviceSerial":"UDID","captureId":"capture-ios"})json" ) );
    CHECK( tamperedIos.iosBackend == IosTransportBackend::Native );

    DefaultLiveSourceTransportFactory factory;
    LiveSourceTransportConfig androidConfig;
    androidConfig.sourceType = missingAndroid.sourceType;
    androidConfig.adbBackend = missingAndroid.adbBackend;
    androidConfig.executable = missingAndroid.adbExecutable;
    androidConfig.deviceId = missingAndroid.deviceSerial;
    const auto transport = factory.create( androidConfig );
    REQUIRE( transport != nullptr );
    CHECK( dynamic_cast<klogg::livecapture::adb::AdbSmartSocketTransport*>( transport.get() )
           != nullptr );
}

TEST_CASE( "Unavailable iOS native transport reports a source-neutral error" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );
    const auto captureId = makeCaptureId();
    auto [ logData, liveSink ] = makeLiveSink( captureId, tempDir.path() );

    AdbLogcatSessionData sessionData;
    sessionData.sourceType = LiveLogSourceType::IosLogStream;
    sessionData.iosBackend = IosTransportBackend::Native;
    sessionData.deviceSerial = QStringLiteral( "native-ios-device" );
    sessionData.captureId = captureId;

    AdbLogcatSource source( sessionData, liveSink );
    REQUIRE_FALSE( source.connectSource() );
    CHECK_FALSE( source.lastError().contains( QStringLiteral( "ADB" ), Qt::CaseInsensitive ) );
    CHECK( source.lastError().contains( QStringLiteral( "live log" ), Qt::CaseInsensitive ) );
}

TEST_CASE( "Sparse live capture persists directly to backing file without deferred spill timers",
           "[livecapture][persistence][sparse-stream][review-red]" )
{
    class IdleTransport final : public LiveSourceTransport {
    public:
        void start( Generation ) override {}
        void stop( Generation ) override {}
        void clearRemoteAsync( Generation, ClearRequestId ) override {}
        QString lastError() const override { return {}; }
    };
    class IdleFactory final : public LiveSourceTransportFactory {
    public:
        std::unique_ptr<LiveSourceTransport>
        create( const LiveSourceTransportConfig& ) const override
        {
            return std::make_unique<IdleTransport>();
        }
    };

    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );
    const auto captureId = makeCaptureId();
    auto [ logData, liveSink ] = makeLiveSink( captureId, tempDir.path() );
    AdbLogcatSessionData sessionData;
    sessionData.captureId = captureId;
    sessionData.deviceSerial = QStringLiteral( "SERIAL" );
    IdleFactory factory;
    AdbLogcatSource source( sessionData, liveSink, factory );
    LiveSourceTransportConfig config;
    config.deviceId = sessionData.deviceSerial;
    constexpr LiveSourceTransport::Generation generation = 41u;
    source.openTransport( generation, config );

    REQUIRE( source.appendTransportBytes(
                         generation, QByteArrayLiteral( "a\n" ) )
                 .disposition
             == klogg::livecapture::DeliveryDisposition::Complete );
    CHECK( logData->getNbLine() == 1_lcount );

    REQUIRE( source.appendTransportBytes(
                         generation, QByteArrayLiteral( "bbbbbb\n" ) )
                 .disposition
             == klogg::livecapture::DeliveryDisposition::Complete );
    CHECK( logData->getNbLine() == 2_lcount );
    QFile backing( liveSink->backingFilePath() );
    REQUIRE( backing.open( QIODevice::ReadOnly ) );
    CHECK( backing.readAll() == QByteArrayLiteral( "a\nbbbbbb\n" ) );
}

TEST_CASE( "Controller-owned manual reconnect never starts a source-local generation" )
{
    class RecordingTransport final : public LiveSourceTransport {
    public:
        void start( Generation generation ) override
        {
            starts.push_back( generation );
        }

        void stop( Generation generation ) override
        {
            stops.push_back( generation );
        }

        void clearRemoteAsync( Generation generation, ClearRequestId requestId ) override
        {
            clearGeneration = generation;
            clearRequestId = requestId;
        }
        QString lastError() const override { return {}; }

        void publishConnected( Generation generation )
        {
            Q_EMIT stateChanged( generation, State::Connected );
        }

        void finishStop( Generation generation )
        {
            REQUIRE( std::find( stops.cbegin(), stops.cend(), generation ) != stops.cend() );
            Q_EMIT stateChanged( generation, State::Disconnected );
        }

        void finishClear()
        {
            REQUIRE( clearGeneration.has_value() );
            REQUIRE( clearRequestId.has_value() );
            Q_EMIT clearRemoteFinished( *clearGeneration, *clearRequestId, true, QString{} );
        }

        std::vector<Generation> starts;
        std::vector<Generation> stops;
        std::optional<Generation> clearGeneration;
        std::optional<ClearRequestId> clearRequestId;
    };

    class RecordingFactory final : public LiveSourceTransportFactory {
    public:
        std::unique_ptr<LiveSourceTransport>
        create( const LiveSourceTransportConfig& config ) const override
        {
            requestedConfigs.push_back( config );
            auto transport = std::make_unique<RecordingTransport>();
            created = transport.get();
            return transport;
        }

        mutable RecordingTransport* created{ nullptr };
        mutable std::vector<LiveSourceTransportConfig> requestedConfigs;
    };

    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );
    auto [ logData, liveSink ] = makeLiveSink( makeCaptureId(), tempDir.path() );
    AdbLogcatSessionData sessionData;
    sessionData.captureId = makeCaptureId();
    sessionData.deviceSerial = QStringLiteral( "SERIAL" );
    RecordingFactory factory;
    AdbLogcatSource source( sessionData, liveSink, factory );
    CHECK( factory.created == nullptr );

    int controllerRestarts = 0;
    source.setControllerCallbacks( {}, {}, {}, {}, [ &controllerRestarts ] {
        ++controllerRestarts;
    } );

    LiveSourceTransportConfig config;
    config.deviceId = sessionData.deviceSerial;
    source.openTransport( 41u, config );
    REQUIRE( factory.created != nullptr );
    factory.created->publishConnected( 41u );
    REQUIRE( source.state() == AdbLogcatSource::State::Connected );
    REQUIRE( factory.created->starts == std::vector<LiveSourceTransport::Generation>{ 41u } );

    REQUIRE( source.reconnectSource() );

    CHECK( controllerRestarts == 1 );
    CHECK( factory.created->starts == std::vector<LiveSourceTransport::Generation>{ 41u } );
    CHECK( factory.created->stops.empty() );

    int controllerStops = 0;
    controllerRestarts = 0;
    source.setControllerCallbacks(
        {}, {}, {},
        [&] {
            ++controllerStops;
            source.cancelTransport( 41u );
        },
        [ &controllerRestarts ] { ++controllerRestarts; } );
    REQUIRE( source.clearAndRestart() );
    REQUIRE( controllerStops == 1 );
    CHECK( factory.created->stops
           == std::vector<LiveSourceTransport::Generation>{ 41u } );
    CHECK_FALSE( factory.created->clearGeneration.has_value() );

    factory.created->finishStop( 41u );
    REQUIRE( factory.created->clearGeneration.has_value() );

    REQUIRE( source.reconnectSource() );
    CHECK( controllerRestarts == 0 );
    CHECK( factory.created->starts == std::vector<LiveSourceTransport::Generation>{ 41u } );

    factory.created->finishClear();
    CHECK( controllerRestarts == 1 );

    auto nextConfig = config;
    nextConfig.ansiOutputEnabled = true;
    nextConfig.androidBuffers = QStringList{ QStringLiteral( "system" ) };
    source.openTransport( 42u, nextConfig );
    REQUIRE( factory.requestedConfigs.size() == 2u );
    CHECK_FALSE( factory.requestedConfigs.front().ansiOutputEnabled );
    CHECK( factory.requestedConfigs.back().ansiOutputEnabled );
    CHECK( factory.requestedConfigs.back().androidBuffers
           == QStringList{ QStringLiteral( "system" ) } );
    REQUIRE( factory.created != nullptr );
    CHECK( factory.created->starts == std::vector<LiveSourceTransport::Generation>{ 42u } );
}

TEST_CASE( "iOS log stream display name defaults to device name only" )
{
    const AdbLogcatSessionData iosSessionData{
        QStringLiteral( "/opt/homebrew/bin/pymobiledevice3" ),
        QStringLiteral( "00008150-001431410C78401C" ),
        QStringLiteral( "ZEACENT's iPhone 00008150-001431410C78401C iPhone18,3 26.5" ),
        QString{},
        QStringLiteral( "ios-capture" ),
        QString{},
        LiveLogSourceType::IosLogStream,
    };

    REQUIRE( iosSessionData.displayName() == QStringLiteral( "ZEACENT's iPhone" ) );
}

TEST_CASE( "AdbLogcatSource clears and restarts iOS log streams without remote clear" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto captureId = makeCaptureId();
    const auto liveCapture = makeLiveSink( captureId, tempDir.path() );
    const auto& logData = liveCapture.first;
    const auto& liveSink = liveCapture.second;
    AdbLogcatSessionData sessionData{
        QString{},
        QStringLiteral( "00008030-001C195E36D8802E" ),
        QStringLiteral( "iPhone Test" ),
        QString{},
        captureId,
        QString{},
        LiveLogSourceType::IosLogStream,
    };

    ClearFlowConfig config;
    config.linePrefix = QByteArrayLiteral( "ios-live-line" );
    ClearFlowTransportFactory factory( std::move( config ) );
    AdbLogcatSource source( sessionData, liveSink, factory );

    REQUIRE( source.connectSource() );
    REQUIRE( factory.transport != nullptr );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return source.state() == AdbLogcatSource::State::Connected
               && logData->getNbLine() == 1_lcount;
    } ) );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "ios-live-line-1" ) );

    REQUIRE( source.clearAndRestart() );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return factory.transport->startCount == 2
               && source.state() == AdbLogcatSource::State::Connected
               && logData->getNbLine() == 1_lcount;
    } ) );
    CHECK( factory.transport->clearRemoteCallCount == 0 );
    CHECK( source.lastError().isEmpty() );
    CHECK( logData->getLineString( 0_lnum ) == QStringLiteral( "ios-live-line-2" ) );

    drainClearFlowShutdown( source );
}

TEST_CASE( "AdbLogcatSource clears disconnected ADB capture without waiting for remote clear" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto captureId = makeCaptureId();
    const auto liveCapture = makeLiveSink( captureId, tempDir.path() );
    const auto& logData = liveCapture.first;
    const auto& liveSink = liveCapture.second;
    const AdbLogcatSessionData sessionData{
        QString{},
        QStringLiteral( "emulator-5554" ),
        QStringLiteral( "Pixel Test" ),
        QString{},
        captureId,
        QString{},
        LiveLogSourceType::AdbLogcat,
    };

    ClearFlowConfig config;
    config.linePrefix = QByteArrayLiteral( "adb-live-line-before-unplug" );
    config.disconnectAfterInitialLine = true;
    config.disconnectError = QStringLiteral( "device disconnected" );
    ClearFlowTransportFactory factory( std::move( config ) );
    AdbLogcatSource source( sessionData, liveSink, factory );

    REQUIRE( source.connectSource() );
    REQUIRE( factory.transport != nullptr );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return source.state() == AdbLogcatSource::State::Error && source.isInputTerminated()
               && logData->getNbLine() == 1_lcount;
    } ) );
    CHECK( source.lastError() == QStringLiteral( "device disconnected" ) );

    REQUIRE( source.clearAndRestart() );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return logData->getNbLine() == 0_lcount;
    } ) );
    QCoreApplication::processEvents();
    CHECK( factory.transport->clearRemoteCallCount == 0 );
    CHECK( factory.transport->startCount == 1 );
    CHECK( source.lastError().isEmpty() );

    drainClearFlowShutdown( source );
}

TEST_CASE( "AdbLogcatSource clears connected ADB capture even when remote clear fails" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto captureId = makeCaptureId();
    const auto liveCapture = makeLiveSink( captureId, tempDir.path() );
    const auto& logData = liveCapture.first;
    const auto& liveSink = liveCapture.second;
    const AdbLogcatSessionData sessionData{
        QString{},
        QStringLiteral( "emulator-5554" ),
        QStringLiteral( "Pixel Test" ),
        QString{},
        captureId,
        QString{},
        LiveLogSourceType::AdbLogcat,
    };

    ClearFlowConfig config;
    config.linePrefix = QByteArrayLiteral( "adb-live-line-before-clear" );
    config.clearRemoteSucceeds = false;
    config.clearRemoteError = QStringLiteral( "device disconnected during clear" );
    ClearFlowTransportFactory factory( std::move( config ) );
    AdbLogcatSource source( sessionData, liveSink, factory );

    REQUIRE( source.connectSource() );
    REQUIRE( factory.transport != nullptr );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return source.state() == AdbLogcatSource::State::Connected
               && logData->getNbLine() == 1_lcount;
    } ) );

    QSignalSpy clearFailedSpy( &source, &AdbLogcatSource::clearFailed );
    REQUIRE( source.clearAndRestart() );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return source.state() == AdbLogcatSource::State::Error
               && logData->getNbLine() == 0_lcount && clearFailedSpy.count() == 1;
    } ) );
    CHECK( factory.transport->clearRemoteCallCount == 1 );
    CHECK( factory.transport->startCount == 1 );
    CHECK( source.lastError().contains( QStringLiteral( "device disconnected during clear" ) ) );

    drainClearFlowShutdown( source );
}

TEST_CASE( "AdbLogcatSource clears iOS log stream capture even when restart cannot reconnect" )
{
    QTemporaryDir tempDir;
    REQUIRE( tempDir.isValid() );

    const auto captureId = makeCaptureId();
    const auto liveCapture = makeLiveSink( captureId, tempDir.path() );
    const auto& logData = liveCapture.first;
    const auto& liveSink = liveCapture.second;
    AdbLogcatSessionData sessionData{
        QString{},
        QStringLiteral( "00008030-001C195E36D8802E" ),
        QStringLiteral( "iPhone Test" ),
        QString{},
        captureId,
        QString{},
        LiveLogSourceType::IosLogStream,
    };

    ClearFlowConfig config;
    config.linePrefix = QByteArrayLiteral( "ios-live-line-before-unplug" );
    config.startError = QStringLiteral( "No iOS device connected" );
    ClearFlowTransportFactory factory( std::move( config ) );
    AdbLogcatSource source( sessionData, liveSink, factory );

    REQUIRE( source.connectSource() );
    REQUIRE( factory.transport != nullptr );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return source.state() == AdbLogcatSource::State::Connected
               && logData->getNbLine() == 1_lcount;
    } ) );

    factory.transport->failStarts = true;

    REQUIRE( source.clearAndRestart() );
    REQUIRE( waitForClearFlowCondition( source, logData, factory.transport, [ & ] {
        return factory.transport->startCount == 2
               && source.state() == AdbLogcatSource::State::Error
               && logData->getNbLine() == 0_lcount;
    } ) );
    CHECK( factory.transport->clearRemoteCallCount == 0 );
    CHECK( source.lastError().contains( QStringLiteral( "No iOS device connected" ) ) );

    drainClearFlowShutdown( source );
}

// ----------------------------------------------------------------------------
// macOS GUI-launch reproduction:
//
// When klogg.app is launched from Finder/Dock/Spotlight, it inherits the
// launchd GUI session environment.  That environment does NOT include
// /usr/local/bin (Homebrew Intel), /opt/homebrew/bin (Homebrew Apple Silicon),
// or ~/Library/Android/sdk/platform-tools (Android SDK default).
// `/etc/paths` is consumed by path_helper(1), which only runs in shell rc
// files -- it has no effect on GUI-spawned processes.
//
// Result: when the user has not configured an explicit adb path, klogg ends
// up calling QProcess::start("adb", ...) with a PATH that does not contain
// adb anywhere, and the process fails to start.  Live streaming never
// connects.  Windows is unaffected because Android Studio/SDK Manager adds
// platform-tools to System PATH, which IS inherited by GUI apps.
//
// The fix: when no explicit adb is configured, probe the well-known install
// locations on disk and use the absolute path of whichever one exists.
// Falling back to bare "adb" only as a last resort preserves Linux/Windows
// behavior on hosts where adb is reachable via PATH.
// ----------------------------------------------------------------------------

TEST_CASE( "AdbProcessTransport preserves a user-configured adb executable verbatim" )
{
    TestAdbProcessTransport transport( QStringLiteral( "/explicit/path/to/adb" ),
                                       QStringLiteral( "serial" ), {} );
    REQUIRE( transport.streamingCommandForTest().program
             == QStringLiteral( "/explicit/path/to/adb" ) );
}

TEST_CASE( "AdbProcessTransport resolves to an absolute path when adb is installed at a "
           "well-known location and the user has not configured one" )
{
    static const QStringList knownAdbInstallLocations{
        QStringLiteral( "/usr/local/bin/adb" ),
        QStringLiteral( "/opt/homebrew/bin/adb" ),
        QDir::homePath() + QStringLiteral( "/Library/Android/sdk/platform-tools/adb" ),
    };

    QString availableLocation;
    for ( const auto& candidate : knownAdbInstallLocations ) {
        if ( QFile::exists( candidate ) && QFileInfo( candidate ).isExecutable() ) {
            availableLocation = candidate;
            break;
        }
    }

    if ( availableLocation.isEmpty() ) {
        WARN( "No adb installed at a well-known location -- skipping GUI-launch repro." );
        return;
    }

    TestAdbProcessTransport transport( QString{}, QStringLiteral( "emulator-5554" ), {} );
    const auto streaming = transport.streamingCommandForTest();

    INFO( "Resolved adb program: " << streaming.program.toStdString() );
    INFO( "Available installed adb at: " << availableLocation.toStdString() );

    // Bare "adb" silently fails when klogg.app is started from Finder/Dock,
    // because the inherited launchd PATH does not contain adb's directory.
    REQUIRE( QFileInfo( streaming.program ).isAbsolute() );
    REQUIRE( QFile::exists( streaming.program ) );
    REQUIRE( QFileInfo( streaming.program ).isExecutable() );
}

namespace {
class StreamingScriptTransport
    : public GenerationDrivenProcessTransport<ProcessLiveSourceTransport> {
public:
    Command streamingCommand() const override
    {
        // Emit five lines then park on stdin EOF until stopCurrent() terminates
        // the child, avoiding sleep/ping timers that can race startup grace.
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ),
                 { QStringLiteral( "/c" ),
                   QStringLiteral( "for /L %i in (1,1,5) do @echo line %i & set /p _eof=" ) } };
#else
        return {
            QStringLiteral( "/bin/sh" ),
            { QStringLiteral( "-c" ),
              QStringLiteral(
                  "for i in 1 2 3 4 5; do printf 'line %s\\n' \"$i\"; done; read _eof" ) }
        };
#endif
    }

    Command clearCommand() const override
    {
#ifdef Q_OS_WIN
        return { QStringLiteral( "cmd" ), { QStringLiteral( "/c" ), QStringLiteral( "echo" ) } };
#else
        return { QStringLiteral( "true" ), {} };
#endif
    }
};
} // namespace

TEST_CASE( "ProcessLiveSourceTransport delivers every line of a slow streaming process via "
           "bytesReceived" )
{
    StreamingScriptTransport transport;
    QByteArray accumulated;
    QObject::connect( &transport, &LiveSourceTransport::bytesReceived,
                      [ &accumulated ]( LiveSourceTransport::Generation, const QByteArray& data ) {
                          accumulated += data;
                      } );

    REQUIRE( transport.startAndWait() );
    REQUIRE( waitForTransportCondition( transport,
                                        [ & ] { return accumulated.count( '\n' ) >= 5; } ) );

    INFO( "Accumulated bytes: " << accumulated.toStdString() );
    CHECK( accumulated.contains( QByteArrayLiteral( "line 1" ) ) );
    CHECK( accumulated.contains( QByteArrayLiteral( "line 5" ) ) );
    CHECK( accumulated.count( '\n' ) == 5 );

    stopAndDrainTransport( transport );
}

TEST_CASE( "expandTildePath expands bare tilde to home directory" )
{
    const auto homeDir = QStandardPaths::writableLocation( QStandardPaths::HomeLocation );
    REQUIRE( ui::internal::expandTildePath( QStringLiteral( "~" ) ) == homeDir );
}

TEST_CASE( "expandTildePath expands tilde-slash paths" )
{
    const auto homeDir = QStandardPaths::writableLocation( QStandardPaths::HomeLocation );
    REQUIRE( ui::internal::expandTildePath( QStringLiteral( "~/bin/tool" ) )
             == homeDir + QStringLiteral( "/bin/tool" ) );
}

TEST_CASE( "expandTildePath does not expand tilde-user syntax" )
{
    const auto input = QStringLiteral( "~otheruser/bin" );
    REQUIRE( ui::internal::expandTildePath( input ) == input );
}

TEST_CASE( "expandTildePath leaves non-tilde paths unchanged" )
{
    REQUIRE( ui::internal::expandTildePath( QStringLiteral( "/opt/homebrew/bin/tool" ) )
             == QStringLiteral( "/opt/homebrew/bin/tool" ) );
    REQUIRE( ui::internal::expandTildePath( QString{} ) == QString{} );
}

TEST_CASE( "IosLogProcessTransport expands tilde in user-configured executable" )
{
    TestIosLogProcessTransport transport(
        QStringLiteral( "~/Library/Python/3.9/bin/pymobiledevice3" ),
        QStringLiteral( "DEVICE_UDID" ), {} );
    const auto streaming = transport.streamingCommandForTest();
    REQUIRE_FALSE( streaming.program.startsWith( QLatin1Char( '~' ) ) );
    REQUIRE(
        streaming.program.contains( QStringLiteral( "Library/Python/3.9/bin/pymobiledevice3" ) ) );
}

TEST_CASE( "AdbProcessTransport expands tilde in user-configured executable" )
{
    TestAdbProcessTransport transport( QStringLiteral( "~/android/sdk/platform-tools/adb" ),
                                       QStringLiteral( "emulator-5554" ), {} );
    const auto streaming = transport.streamingCommandForTest();
    REQUIRE_FALSE( streaming.program.startsWith( QLatin1Char( '~' ) ) );
    REQUIRE( streaming.program.contains( QStringLiteral( "android/sdk/platform-tools/adb" ) ) );
}

// ---------------------------------------------------------------------------
// Live source auto-reconnect and rolling file settings tests
// ---------------------------------------------------------------------------

TEST_CASE( "OptionsDialog loads and persists live source auto-reconnect and rolling file settings" )
{
    if ( isHeadlessDialogTestEnvironment() ) {
        WARN( "OptionsDialog UI coverage is skipped on headless/offscreen platforms" );
        return;
    }

    ScopedOptionsDialogConfigurationGuard configGuard;
    auto& config = Configuration::getSynced();

    // Set non-default values
    config.setLiveAutoReconnectEnabled( true );
    config.setLiveAutoReconnectMaxAttempts( 10 );
    config.setLiveCaptureRollingMaxFileSize( 1048576 ); // 1 MB in bytes
    config.setLiveCaptureRollingBackupCount( 5 );
    config.save();

    OptionsDialog dialog;
    auto* autoReconnectCheckBox
        = dialog.findChild<QCheckBox*>( QStringLiteral( "liveSourceAutoReconnectCheckBox" ) );
    auto* maxAttemptsSpinBox
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceMaxAttemptsSpinBox" ) );
    auto* maxFileSizeSpinBox
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceRollingMaxFileSizeSpinBox" ) );
    auto* backupCountSpinBox
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceRollingBackupCountSpinBox" ) );

    REQUIRE( autoReconnectCheckBox != nullptr );
    REQUIRE( maxAttemptsSpinBox != nullptr );
    REQUIRE( maxFileSizeSpinBox != nullptr );
    REQUIRE( backupCountSpinBox != nullptr );

    // Verify initial values loaded from config
    CHECK( autoReconnectCheckBox->isChecked() );
    CHECK( maxAttemptsSpinBox->value() == 10 );
    // UI stores MB, config stores bytes: 1048576 bytes = 1 MB
    CHECK( maxFileSizeSpinBox->value() == 1 );
    CHECK( backupCountSpinBox->value() == 5 );

    // Edit values
    autoReconnectCheckBox->setChecked( false );
    maxAttemptsSpinBox->setValue( 20 );
    maxFileSizeSpinBox->setValue( 50 ); // 50 MB
    backupCountSpinBox->setValue( 10 );

    REQUIRE( QMetaObject::invokeMethod( &dialog, "updateConfigFromDialog", Qt::DirectConnection ) );

    auto& restoredConfig = Configuration::getSynced();
    CHECK( restoredConfig.liveAutoReconnectEnabled() == false );
    CHECK( restoredConfig.liveAutoReconnectMaxAttempts() == 20 );
    // 50 MB = 52428800 bytes
    CHECK( restoredConfig.liveCaptureRollingMaxFileSize() == 50 * 1024 * 1024 );
    CHECK( restoredConfig.liveCaptureRollingBackupCount() == 10 );
}

TEST_CASE( "OptionsDialog reset restores live source settings to defaults" )
{
    if ( isHeadlessDialogTestEnvironment() ) {
        WARN( "OptionsDialog UI coverage is skipped on headless/offscreen platforms" );
        return;
    }

    ScopedOptionsDialogConfigurationGuard configGuard;
    auto& config = Configuration::getSynced();

    // Set non-default values
    config.setLiveAutoReconnectEnabled( false );
    config.setLiveAutoReconnectMaxAttempts( 99 );
    config.setLiveCaptureRollingMaxFileSize( 999 * 1024 * 1024 );
    config.setLiveCaptureRollingBackupCount( 50 );
    config.save();

    OptionsDialog dialog;
    auto* resetButton
        = dialog.findChild<QPushButton*>( QStringLiteral( "resetFileDefaultsButton" ) );
    REQUIRE( resetButton != nullptr );

    // Click the reset button
    resetButton->click();
    QCoreApplication::processEvents();

    // Verify widgets show defaults
    auto* autoReconnectCheckBox
        = dialog.findChild<QCheckBox*>( QStringLiteral( "liveSourceAutoReconnectCheckBox" ) );
    auto* maxAttemptsSpinBox
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceMaxAttemptsSpinBox" ) );
    auto* maxFileSizeSpinBox
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceRollingMaxFileSizeSpinBox" ) );
    auto* backupCountSpinBox
        = dialog.findChild<QSpinBox*>( QStringLiteral( "liveSourceRollingBackupCountSpinBox" ) );

    REQUIRE( autoReconnectCheckBox != nullptr );
    REQUIRE( maxAttemptsSpinBox != nullptr );
    REQUIRE( maxFileSizeSpinBox != nullptr );
    REQUIRE( backupCountSpinBox != nullptr );

    const Configuration defaults;
    CHECK( autoReconnectCheckBox->isChecked() == defaults.liveAutoReconnectEnabled() );
    CHECK( maxAttemptsSpinBox->value() == defaults.liveAutoReconnectMaxAttempts() );
    CHECK( maxFileSizeSpinBox->value()
           == static_cast<int>( defaults.liveCaptureRollingMaxFileSize() / ( 1024 * 1024 ) ) );
    CHECK( backupCountSpinBox->value() == defaults.liveCaptureRollingBackupCount() );

    // Apply the reset values to config
    REQUIRE( QMetaObject::invokeMethod( &dialog, "updateConfigFromDialog", Qt::DirectConnection ) );

    auto& restoredConfig = Configuration::getSynced();
    CHECK( restoredConfig.liveAutoReconnectEnabled() == defaults.liveAutoReconnectEnabled() );
    CHECK( restoredConfig.liveAutoReconnectMaxAttempts()
           == defaults.liveAutoReconnectMaxAttempts() );
    CHECK( restoredConfig.liveCaptureRollingMaxFileSize()
           == defaults.liveCaptureRollingMaxFileSize() );
    CHECK( restoredConfig.liveCaptureRollingBackupCount()
           == defaults.liveCaptureRollingBackupCount() );
}

TEST_CASE( "ProcessLiveSourceTransport surfaces real stderr on startup failure" )
{
    StartupStderrFailureTransport transport;

    const auto connected = transport.startAndWait();
    CAPTURE( connected, transport.lastError().toStdString() );
    REQUIRE_FALSE( connected );
    // stderr is redirected to a file via setStandardErrorFile(); the startup
    // path must read that file (not readAllStandardError(), which is empty).
    REQUIRE( transport.lastError().contains( QStringLiteral( "startup-boom" ) ) );

    transport.stopCurrent();
    drainDeferredDeletes();
}

TEST_CASE( "DeviceListProvider async enumeration snapshots work before provider destruction" )
{
    auto state = std::make_shared<DeviceListTaskState>();
    auto provider = std::make_unique<SnapshotDeviceListProvider>( state );
    auto future = provider->listDevicesAsync();

    REQUIRE( state->taskEntered.tryAcquire( 1, 3000 ) );
    state->result = QStringLiteral( "changed-after-dispatch" );
    provider.reset();
    state->allowTaskToFinish.release();
    future.waitForFinished();

    REQUIRE( future.resultCount() == 1 );
    REQUIRE( future.result() == QList<QString>{ QStringLiteral( "snapshot" ) } );
}

TEST_CASE( "AdbLogcatSessionData round-trips the bound output file and ANSI save mode",
           "[live-save-restore]" )
{
    AdbLogcatSessionData data;
    data.captureId = QStringLiteral( "cap-1234" );
    data.boundOutputFile = QStringLiteral( "/tmp/saved.log" );
    data.outputAnsiMode = LiveLogSaveAnsiMode::Preserve;

    const auto json
        = QString::fromUtf8( QJsonDocument( data.toJson() ).toJson( QJsonDocument::Compact ) );
    const auto restored = AdbLogcatSessionData::fromJson( json );

    REQUIRE( restored.captureId == QStringLiteral( "cap-1234" ) );
    REQUIRE( restored.boundOutputFile == QStringLiteral( "/tmp/saved.log" ) );
    REQUIRE( restored.outputAnsiMode == LiveLogSaveAnsiMode::Preserve );

    // A session serialized by an older klogg (before the mode was persisted)
    // must default to Strip so restore reopens in the historical default mode.
    const auto legacyJson
        = QStringLiteral( R"({"captureId":"cap-old","boundOutputFile":"/tmp/old.log"})" );
    const auto legacy = AdbLogcatSessionData::fromJson( legacyJson );
    REQUIRE( legacy.boundOutputFile == QStringLiteral( "/tmp/old.log" ) );
    REQUIRE( legacy.outputAnsiMode == LiveLogSaveAnsiMode::Strip );

    REQUIRE( restored.isValid() );
    for ( const auto& malformedCaptureId :
          QStringList{ QString{}, QStringLiteral( "." ), QStringLiteral( ".." ),
                       QStringLiteral( "../outside" ), QStringLiteral( "nested/capture" ),
                       QStringLiteral( "nested\\capture" ), QStringLiteral( "capture:stream" ),
                       QStringLiteral( "CON" ), QStringLiteral( "nul.txt" ),
                       QStringLiteral( "COM1" ), QStringLiteral( "LPT9.log" ),
                       QStringLiteral( "capture." ), QStringLiteral( "capture " ) } ) {
        auto malformed = restored;
        malformed.captureId = malformedCaptureId;
        INFO( "capture id: " << malformedCaptureId.toStdString() );
        REQUIRE_FALSE( malformed.isValid() );
    }
}
