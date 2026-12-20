#pragma once
#include <glib.h>

G_BEGIN_DECLS
char *bridges_parse(const char *text);
char *bridges_from_qr(const char *text);
char *bridges_from_moat(const char *json);
int bridges_count(const char *bridges);
#define BRIDGE_INPUT_LIMIT (128 * 1024)
#define BRIDGE_COUNT_LIMIT 64
char *bridges_builtin(const char *json, const char *transport);
char *bridges_merge(const char *saved, const char *incoming);
G_END_DECLS
