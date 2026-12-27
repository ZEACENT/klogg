#include "controlcli.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <variant>

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMap>
#include <QThread>
#include <QUuid>

#include "controlframing.h"
#include "controlschema.h"
#include "qtcontainerindex.h"

namespace klogg::control {
namespace {
constexpr int DefaultTimeoutMs = 5000;
constexpr int DefaultPollMs = 50;
constexpr int MaxPollMs = 60000;

const char Help[] =
    "Usage: kloggctl [--instance ID] [--timeout-ms MS] COMMAND\n"
    "  --help | -h                         Show this offline help\n"
    "  --version | version                Show offline JSON version\n"
    "  schema [METHOD]                    Show offline method list or JSON Schema\n"
    "  doctor                             Inspect local discovery and shell install\n"
    "  instance list                      List public instance metadata\n"
    "  call METHOD [--params JSON | --params-file PATH|-] [--wait] [--poll-ms MS]\n"
    "  state get\n"
    "  tab get --tab ID [--transaction ID]\n"
    "  label list --tab ID [--transaction ID]\n"
    "  pane get --tab ID --pane main|results\n"
    "  operation wait --operation ID [--transaction ID] [--poll-ms MS]\n"
    "  transaction begin\n"
    "  transaction get|abort --transaction ID\n"
    "  transaction commit --transaction ID [--wait] [--poll-ms MS]\n"
    "\n"
    "Params must be one JSON object, at most 1048576 UTF-8 bytes; the\n"
    "complete request must also fit that limit. --params-file - reads stdin\n"
    "until EOF; other commands do not read stdin. Input is never executed.\n"
    "The transport timeout is a positive decimal millisecond count (default\n"
    "5000, maximum 2147483647); it does not bound the stdin producer.\n"
    "--wait polls only read-only operation.get or transaction.get after an\n"
    "accepted async response; it never retries a write with unknown outcome.\n"
    "An explicit missing instance never falls back. Without --instance,\n"
    "exactly one discovered instance is required. No GUI is launched.\n"
    "Operational stdout is one JSON-RPC result/error object; stderr is for\n"
    "diagnostics. Help alone is text. Large counts/revisions remain strings.\n"
    "Exit: 0 success, 2 invalid arguments/input, 3 unavailable/ambiguous or\n"
    "not sent, 4 server rejection, 5 Outcome unknown. Never automatically\n"
    "retry an unknown outcome: inspect transaction/operation state first.\n";

CliResult jsonResult( CliExit exit, const QJsonObject& object )
{
    return { exit, QJsonDocument( object ).toJson( QJsonDocument::Compact ) + '\n', {} };
}

CliResult success( const QJsonValue& result, const QJsonValue& requestId = QJsonValue::Null )
{
    return jsonResult( CliExit::Success,
        { { "jsonrpc", "2.0" }, { "id", requestId }, { "result", result } } );
}

CliResult failure( CliExit exit, const QString& symbol, const QString& message,
                   const QJsonValue& requestId = QJsonValue::Null, int code = -32000 )
{
    return jsonResult( exit, { { "jsonrpc", "2.0" }, { "id", requestId },
        { "error", QJsonObject{ { "code", code }, { "message", message },
            { "data", QJsonObject{ { "code", symbol } } } } } } );
}

CliResult invalidArguments()
{
    return failure( CliExit::InvalidArguments, "INVALID_ARGUMENTS",
                    "Invalid arguments or input; use --help for the supported syntax", {}, -32602 );
}

enum class CommandKind : std::uint8_t {
    Rpc,
    InstanceList,
    Schema,
    Doctor,
    OperationWait
};

struct Command {
    CommandKind kind = CommandKind::Rpc;
    QString method;
    QString instanceId;
    QJsonObject params;
    int timeoutMs = DefaultTimeoutMs;
    int pollMs = DefaultPollMs;
    bool wait = false;
};

std::optional<int> parsePositiveInt( const QString& value, int maxValue )
{
    if ( value.isEmpty() || !std::all_of( value.cbegin(), value.cend(), []( QChar character ) {
             return character >= QLatin1Char( '0' ) && character <= QLatin1Char( '9' );
         } ) ) {
        return {};
    }
    bool parsed = false;
    const auto parsedValue = value.toULongLong( &parsed );
    if ( !parsed || parsedValue == 0 || parsedValue > static_cast<qulonglong>( maxValue ) ) {
        return {};
    }
    return static_cast<int>( parsedValue );
}

std::optional<QByteArray> readParams( QIODevice& device )
{
    if ( !device.isReadable() ) return {};
    QByteArray bytes;
    char chunk[ 8192 ];
    while ( bytes.size() <= static_cast<ContainerIndex>( MaxFrameBytes ) ) {
        const auto remaining = static_cast<qint64>( MaxFrameBytes ) + 1 - bytes.size();
        const auto size = device.read( chunk, std::min( remaining, static_cast<qint64>( sizeof( chunk ) ) ) );
        if ( size < 0 ) return {};
        if ( size == 0 ) break;
        bytes.append( chunk, static_cast<ContainerIndex>( size ) );
    }
    if ( bytes.size() > static_cast<ContainerIndex>( MaxFrameBytes ) ) return {};
    return bytes;
}

std::optional<Command> parse( const QStringList& arguments, QIODevice& standardInput )
{
    QMap<QString, QString> options;
    bool hasWaitFlag = false;
    QStringList words;
    const QStringList valueOptions{ "--instance", "--timeout-ms", "--params", "--params-file",
                                    "--tab", "--transaction", "--pane", "--operation", "--poll-ms" };
    for ( ContainerIndex index = 0; index < arguments.size(); ++index ) {
        const auto& arg = arguments.at( index );
        if ( arg == QLatin1String( "--wait" ) ) {
            if ( hasWaitFlag ) return {};
            hasWaitFlag = true;
        }
        else if ( arg.startsWith( '-' ) ) {
            if ( !valueOptions.contains( arg ) || options.contains( arg )
                 || index + 1 == arguments.size() ) {
                return {};
            }
            options.insert( arg, arguments.at( ++index ) );
        }
        else {
            words.push_back( arg );
        }
    }
    if ( words.isEmpty() || words.size() > 2 ) return {};

    Command command;
    const bool hasTimeoutOption = options.contains( "--timeout-ms" );
    const bool hasPollOption = options.contains( "--poll-ms" );
    if ( options.contains( "--instance" ) ) {
        command.instanceId = options.take( "--instance" );
        if ( command.instanceId.isEmpty() ) return {};
    }
    if ( hasTimeoutOption ) {
        const auto parsedTimeout = parsePositiveInt(
            options.take( "--timeout-ms" ), std::numeric_limits<int>::max() );
        if ( !parsedTimeout ) return {};
        command.timeoutMs = *parsedTimeout;
    }
    if ( hasPollOption ) {
        const auto parsedPoll = parsePositiveInt( options.take( "--poll-ms" ), MaxPollMs );
        if ( !parsedPoll ) return {};
        command.pollMs = *parsedPoll;
    }

    if ( words.first() == QLatin1String( "schema" ) ) {
        if ( !command.instanceId.isEmpty() || hasWaitFlag || hasPollOption
             || hasTimeoutOption || !options.isEmpty() ) {
            return {};
        }
        command.kind = CommandKind::Schema;
        if ( words.size() == 2 ) {
            command.method = words.at( 1 );
            if ( command.method.isEmpty() ) return {};
        }
        return command;
    }

    if ( words == QStringList{ "doctor" } ) {
        if ( !command.instanceId.isEmpty() || hasWaitFlag || hasPollOption
             || hasTimeoutOption || !options.isEmpty() ) {
            return {};
        }
        command.kind = CommandKind::Doctor;
        return command;
    }

    if ( words.size() != 2 ) return {};

    if ( words == QStringList{ "instance", "list" } ) {
        if ( !command.instanceId.isEmpty() || hasWaitFlag || hasPollOption ) return {};
        command.kind = CommandKind::InstanceList;
    }
    else if ( words == QStringList{ "operation", "wait" } ) {
        if ( hasWaitFlag ) return {};
        const auto operationId = options.take( "--operation" );
        if ( operationId.isEmpty() ) return {};
        command.kind = CommandKind::OperationWait;
        command.method = QStringLiteral( "operation.get" );
        command.params.insert( "operation_id", operationId );
        if ( options.contains( "--transaction" ) ) {
            const auto transactionId = options.take( "--transaction" );
            if ( transactionId.isEmpty() ) return {};
            command.params.insert( "transaction_id", transactionId );
        }
    }
    else if ( words.first() == QLatin1String( "call" ) ) {
        command.method = words.at( 1 );
        command.wait = hasWaitFlag;
        if ( hasPollOption && !command.wait ) return {};
        if ( options.contains( "--params" ) && options.contains( "--params-file" ) ) return {};
        std::optional<QByteArray> bytes = QByteArray( "{}" );
        if ( options.contains( "--params" ) ) {
            const auto value = options.take( "--params" );
            // Reject before allocating UTF-8 for an already oversized argument.
            if ( value.size() > static_cast<ContainerIndex>( MaxFrameBytes ) ) return {};
            bytes = value.toUtf8();
        }
        else if ( options.contains( "--params-file" ) ) {
            const auto path = options.take( "--params-file" );
            if ( path == "-" ) bytes = readParams( standardInput );
            else {
                QFile file( path );
                if ( path.isEmpty() || !file.open( QIODevice::ReadOnly ) ) return {};
                bytes = readParams( file );
                if ( file.error() != QFileDevice::NoError ) return {};
            }
        }
        if ( !bytes || bytes->size() > static_cast<ContainerIndex>( MaxFrameBytes ) ) return {};
        QJsonParseError error;
        const auto document = QJsonDocument::fromJson( *bytes, &error );
        if ( error.error != QJsonParseError::NoError || !document.isObject() ) return {};
        command.params = document.object();
    }
    else {
        command.method = words.join( '.' );
        const bool isCommit = command.method == QLatin1String( "transaction.commit" );
        if ( hasWaitFlag && !isCommit ) return {};
        if ( hasPollOption && !hasWaitFlag ) return {};
        command.wait = hasWaitFlag;

        const bool tabQuery = command.method == "tab.get" || command.method == "label.list";
        const bool paneQuery = command.method == "pane.get";
        if ( paneQuery ) {
            const auto pane = options.take( "--pane" );
            if ( pane != "main" && pane != "results" ) return {};
            command.params.insert( "pane", pane );
        }
        if ( tabQuery || paneQuery ) {
            const auto tab = options.take( "--tab" );
            if ( tab.isEmpty() ) return {};
            command.params.insert( "tab_id", tab );
        }
        else if ( command.method != "state.get" && command.method != "transaction.begin"
                  && command.method != "transaction.get" && !isCommit
                  && command.method != "transaction.abort" ) {
            return {};
        }
        const bool transactionRequired = words.first() == "transaction" && words.at( 1 ) != "begin";
        if ( transactionRequired || ( tabQuery && options.contains( "--transaction" ) ) ) {
            const auto transaction = options.take( "--transaction" );
            if ( transaction.isEmpty() ) return {};
            command.params.insert( "transaction_id", transaction );
        }
    }
    if ( !options.isEmpty() ) return {};
    return command;
}

QString remoteSymbol( const RpcError& error, const QString& token )
{
    auto code = error.data.toObject().value( "code" ).toString();
    // Copy only the machine-readable symbol, never remote messages or payloads.
    if ( code.isEmpty() || code.size() > 64 || ( !token.isEmpty() && code.contains( token ) )
         || !std::all_of( code.cbegin(), code.cend(), []( QChar character ) {
                return ( character >= QLatin1Char( 'A' ) && character <= QLatin1Char( 'Z' ) )
                       || ( character >= QLatin1Char( '0' ) && character <= QLatin1Char( '9' ) )
                       || character == QLatin1Char( '_' );
            } ) ) {
        return QStringLiteral( "REMOTE_REJECTED" );
    }
    return code;
}

QString installStatusName( InstallStatus status )
{
    switch ( status ) {
    case InstallStatus::Available: return QStringLiteral( "available" );
    case InstallStatus::Installed: return QStringLiteral( "installed" );
    case InstallStatus::NotInstalled: return QStringLiteral( "not_installed" );
    case InstallStatus::NeedsRepair: return QStringLiteral( "needs_repair" );
    case InstallStatus::Removed: return QStringLiteral( "removed" );
    case InstallStatus::InvalidInput: return QStringLiteral( "invalid_input" );
    case InstallStatus::UnsafePath: return QStringLiteral( "unsafe_path" );
    case InstallStatus::Collision: return QStringLiteral( "collision" );
    case InstallStatus::ConcurrentChange: return QStringLiteral( "concurrent_change" );
    case InstallStatus::IoError: return QStringLiteral( "io_error" );
    case InstallStatus::Unsupported: return QStringLiteral( "unsupported" );
    case InstallStatus::PartialFailure: return QStringLiteral( "partial_failure" );
    }
    return QStringLiteral( "invalid_input" );
}

QJsonArray publicInstancesJson( const DiscoveryResult& discovery )
{
    QJsonArray instances;
    for ( const auto& instance : discovery.instances ) {
        instances.append( QJsonObject{
            { "instance_id", instance.instanceId },
            { "installation_id", instance.installationId },
            { "profile_id", instance.profileId },
            { "protocol_min", instance.protocolMin },
            { "protocol_max", instance.protocolMax } } );
    }
    return instances;
}

qint64 currentMonotonicMs( const CliServices& services )
{
    if ( services.monotonicMs ) return services.monotonicMs();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch() )
        .count();
}

void pauseForPoll( const CliServices& services, int pauseMs )
{
    if ( pauseMs <= 0 ) return;
    if ( services.sleepMs ) {
        services.sleepMs( pauseMs );
        return;
    }
    QThread::msleep( static_cast<unsigned long>( pauseMs ) );
}

bool validateRequestEnvelope( const RpcRequest& request )
{
    const auto bytes = QJsonDocument( QJsonObject{
        { "jsonrpc", "2.0" }, { "id", request.id },
        { "method", request.method }, { "params", request.params } } )
                           .toJson( QJsonDocument::Compact );
    return std::holds_alternative<RpcRequest>( decodeRequest( bytes ) );
}

CliResult runOfflineSchema( const Command& command )
{
    if ( command.method.isEmpty() ) {
        return success( QJsonObject{
            { "methods", QJsonArray::fromStringList( advertisedMethodNames() ) } } );
    }
    const RpcRequest request{ QStringLiteral( "offline-schema" ), QStringLiteral( "schema.get" ),
                              QJsonObject{ { "method", command.method } } };
    const auto decoded = methodSchema( request );
    if ( const auto* schemaValue = std::get_if<QJsonValue>( &decoded ) ) {
        return success( *schemaValue );
    }
    const auto& error = std::get<RpcError>( decoded );
    return failure( CliExit::Rejected, remoteSymbol( error, {} ), error.message, {}, error.code );
}

CliResult runDoctor( const QString& version, const CliServices& services,
                     const RuntimeOptions& runtime )
{
    const auto executable = services.executablePath ? services.executablePath()
                                                    : QCoreApplication::applicationFilePath();
    const auto discovery = services.discover( runtime );
    const bool discoveryOk = discovery.error.isEmpty();

    InstallResult installStatus;
    if ( services.checkInstall ) {
        installStatus = services.checkInstall( executable );
    }
    else if ( const auto defaults = defaultInstallOptions( executable ) ) {
        installStatus = configureControlInstallation( *defaults, InstallAction::Check );
    }
    else {
        installStatus.status = InstallStatus::Unsupported;
    }

    QJsonObject shellObject{
        { "status", installStatusName( installStatus.status ) },
        { "command_path", installStatus.commandPath },
        { "path_directory", installStatus.pathDirectory },
        { "config_files", QJsonArray::fromStringList( installStatus.configFiles ) },
        { "restart_required", installStatus.restartRequired }
    };

    QJsonObject body{
        { "version", version },
        { "protocol_version", ControlProtocolVersion },
        { "executable", executable },
        { "discovery_ok", discoveryOk },
        { "instance_count", discoveryOk ? static_cast<int>( discovery.instances.size() ) : 0 },
        { "instances", discoveryOk ? publicInstancesJson( discovery ) : QJsonArray{} },
        { "shell_integration", shellObject }
    };
    if ( !discoveryOk ) {
        body.insert( "discovery_error", QStringLiteral( "DISCOVERY_FAILED" ) );
    }
    return success( body );
}

struct DispatchOutcome {
    CliResult cliResult;
    std::optional<QJsonValue> value;
};

DispatchOutcome dispatchOnce( const InstanceDescriptor& target, const RpcRequest& request,
                              int timeoutMs, const CliServices& services )
{
    const auto reply = services.call( target, request, timeoutMs );
    if ( reply.status == ClientStatus::Success && reply.response ) {
        if ( const auto* value = std::get_if<QJsonValue>( &*reply.response ) ) {
            return { success( *value, request.id ), *value };
        }
    }
    if ( reply.status == ClientStatus::Rejected && reply.response ) {
        if ( const auto* error = std::get_if<RpcError>( &*reply.response );
             error && error->remote ) {
            return { failure( CliExit::Rejected, remoteSymbol( *error, target.token ),
                              "The server rejected the request", request.id, error->code ),
                     {} };
        }
    }
    if ( reply.status == ClientStatus::NotSent ) {
        return { failure( CliExit::Unavailable, "NOT_SENT",
                          "The application request was not sent", request.id ),
                 {} };
    }
    return { failure( CliExit::OutcomeUnknown, "OUTCOME_UNKNOWN",
                      "Outcome unknown; do not automatically retry. Inspect transaction or operation state first",
                      request.id ),
             {} };
}

CliResult pollUntilTerminal( const InstanceDescriptor& target, const QString& pollMethod,
                             const QJsonObject& pollParams, const QString& activeStatus,
                             qint64 deadlineMs, int pollMs, const CliServices& services )
{
    while ( true ) {
        const auto remainingMs = deadlineMs - currentMonotonicMs( services );
        if ( remainingMs <= 0 ) {
            return failure( CliExit::OutcomeUnknown, "WAIT_TIMEOUT",
                            "Timed out waiting for terminal operation or transaction state" );
        }
        const auto callBudget = static_cast<int>( std::min<qint64>(
            remainingMs, static_cast<qint64>( std::numeric_limits<int>::max() ) ) );
        const RpcRequest pollRequest{ QUuid::createUuid().toString( QUuid::WithoutBraces ),
                                      pollMethod, pollParams };
        const auto outcome = dispatchOnce( target, pollRequest, callBudget, services );
        if ( !outcome.value ) {
            return outcome.cliResult;
        }
        const auto payload = outcome.value->toObject();
        if ( payload.value( "status" ).toString() != activeStatus ) {
            return outcome.cliResult;
        }
        const auto afterPollRemaining = deadlineMs - currentMonotonicMs( services );
        if ( afterPollRemaining <= 0 ) {
            return failure( CliExit::OutcomeUnknown, "WAIT_TIMEOUT",
                            "Timed out waiting for terminal operation or transaction state",
                            pollRequest.id );
        }
        pauseForPoll( services,
                      static_cast<int>( std::min<qint64>( pollMs, afterPollRemaining ) ) );
    }
}
} // namespace

CliResult runControlCli( const QStringList& arguments, QIODevice& standardInput,
                         const QString& version, const CliServices& services,
                         const RuntimeOptions& runtime )
{
    if ( arguments == QStringList{ "--help" } || arguments == QStringList{ "-h" } )
        return { CliExit::Success, Help, {} };
    if ( arguments == QStringList{ "--version" } || arguments == QStringList{ "version" } )
        return success( QJsonObject{ { "version", version }, { "protocol_version", ControlProtocolVersion } } );

    const auto command = parse( arguments, standardInput );
    if ( !command ) return invalidArguments();

    if ( command->kind == CommandKind::Schema ) {
        return runOfflineSchema( *command );
    }
    if ( command->kind == CommandKind::Doctor ) {
        return runDoctor( version, services, runtime );
    }

    const RpcRequest request{ QUuid::createUuid().toString( QUuid::WithoutBraces ),
                              command->method, command->params };
    if ( command->kind != CommandKind::InstanceList && !validateRequestEnvelope( request ) ) {
        return invalidArguments();
    }

    const auto discovery = services.discover( runtime );
    if ( !discovery.error.isEmpty() )
        return failure( CliExit::Unavailable, "DISCOVERY_FAILED", "Cannot safely discover local instances" );
    if ( command->kind == CommandKind::InstanceList ) {
        return success( QJsonObject{ { "instances", publicInstancesJson( discovery ) } } );
    }

    const InstanceDescriptor* selected = nullptr;
    for ( const auto& instance : discovery.instances ) {
        if ( !command->instanceId.isEmpty() && instance.instanceId != command->instanceId ) continue;
        if ( selected ) return failure( CliExit::Unavailable, "AMBIGUOUS_INSTANCE",
                                       "Select one unambiguous instance with --instance" );
        selected = &instance;
    }
    if ( !selected ) return failure( CliExit::Unavailable, "INSTANCE_NOT_FOUND", "No matching local instance" );

    const auto startMs = currentMonotonicMs( services );
    const auto deadlineMs = startMs + static_cast<qint64>( command->timeoutMs );

    if ( command->kind == CommandKind::OperationWait ) {
        return pollUntilTerminal( *selected, QStringLiteral( "operation.get" ), command->params,
                                  QStringLiteral( "pending" ), deadlineMs, command->pollMs,
                                  services );
    }

    // Exactly one application request. A lost reply must never trigger replay.
    const auto initial = dispatchOnce( *selected, request, command->timeoutMs, services );
    if ( !command->wait || !initial.value ) {
        return initial.cliResult;
    }

    const auto waitAfterInitial = [ & ]( const QString& pollMethod, const QJsonObject& pollParams,
                                         const QString& activeStatus ) {
        const auto afterInitialRemaining = deadlineMs - currentMonotonicMs( services );
        if ( afterInitialRemaining <= 0 ) {
            return failure( CliExit::OutcomeUnknown, "WAIT_TIMEOUT",
                            "Timed out waiting for terminal operation or transaction state",
                            request.id );
        }
        pauseForPoll(
            services,
            static_cast<int>( std::min<qint64>( command->pollMs, afterInitialRemaining ) ) );
        return pollUntilTerminal( *selected, pollMethod, pollParams, activeStatus, deadlineMs,
                                  command->pollMs, services );
    };

    const auto payload = initial.value->toObject();
    const auto statusText = payload.value( "status" ).toString();
    const auto operationId = payload.value( "operation_id" ).toString();
    if ( statusText == QLatin1String( "pending" ) && !operationId.isEmpty() ) {
        QJsonObject pollParams{ { "operation_id", operationId } };
        if ( command->method == QLatin1String( "source.read" )
             && command->params.contains( "transaction_id" ) ) {
            pollParams.insert( "transaction_id", command->params.value( "transaction_id" ) );
        }
        return waitAfterInitial( QStringLiteral( "operation.get" ), pollParams,
                                 QStringLiteral( "pending" ) );
    }

    const auto transactionId = payload.value( "transaction_id" ).toString();
    if ( statusText == QLatin1String( "preparing" ) && !transactionId.isEmpty() ) {
        return waitAfterInitial( QStringLiteral( "transaction.get" ),
                                 QJsonObject{ { "transaction_id", transactionId } },
                                 QStringLiteral( "preparing" ) );
    }

    return initial.cliResult;
}
} // namespace klogg::control
