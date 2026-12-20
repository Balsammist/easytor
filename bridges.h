#pragma once
#include <glib.h>

G_BEGIN_DECLS
char *bridges_parse(const char *text);
char *bridges_from_moat(const char *json);
int bridges_count(const char *bridges);
G_END_DECLS
