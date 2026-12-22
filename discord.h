#ifndef EASYTOR_DISCORD_H
#define EASYTOR_DISCORD_H

#include <gio/gio.h>

typedef struct {
    const char *id;
    const char *name;
    char *program;
    char *desktop;
    char *record;
    gboolean installed;
} DiscordClient;

/* Lists native clients with launchers or saved integrations, ordered by client. */
GPtrArray *discord_detect(const char *state);
gboolean discord_set_installed(DiscordClient *client, const char *state, const char *easytor,
                               gboolean install, GError **error);
char *discord_bus_name(const char *state);
int discord_launch(const char *id, const char *state, const char *easytor,
                   const char *library, char *const *uris);

#endif
