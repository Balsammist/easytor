#pragma once
#include <gio/gio.h>

typedef enum {
    BRIDGE_UNKNOWN,
    BRIDGE_DOWN,
    BRIDGE_REACHABLE,
    BRIDGE_CIRCUIT
} BridgeStatus;

GHashTable *bridge_status_parse(const char *guards, const char *circuits);
GHashTable *tor_control_query(const char *socket_path, const char *cookie_path,
                             gint64 pid, gboolean renew);
