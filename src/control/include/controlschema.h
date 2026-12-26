#ifndef KLOGG_CONTROLSCHEMA_H
#define KLOGG_CONTROLSCHEMA_H

#include <QStringList>

#include "controlrpc.h"

namespace klogg::control {
// Return the sorted list of all advertised method names without application state.
QStringList advertisedMethodNames();
// Describe one advertised method without resolving IDs or accessing application state.
DecodedResponse methodSchema( const RpcRequest& request );
} // namespace klogg::control

#endif
