#include "bridges.h"
#include <gio/gio.h>
#include <json-glib/json-glib.h>

static gboolean valid_bridge(const char *line)
{
    static GRegex *shape;
    if (!shape)
        shape = g_regex_new("^webtunnel ([0-9.]+|\\[[0-9A-Fa-f:]+\\]):([0-9]{1,5}) [0-9A-Fa-f]{40} url=(https://[^ #\\\\\\\"]+)(?: ver=[0-9]+(?:\\.[0-9]+)*)?$", G_REGEX_OPTIMIZE, 0, NULL);
    g_autoptr(GMatchInfo) match = NULL;
    if (!g_regex_match(shape, line, 0, &match))
        return FALSE;
    g_autofree char *address = g_match_info_fetch(match, 1);
    if (address[0] == '[') {
        address[strlen(address) - 1] = '\0';
        memmove(address, address + 1, strlen(address));
    }
    g_autofree char *port = g_match_info_fetch(match, 2);
    g_autofree char *url = g_match_info_fetch(match, 3);
    g_autoptr(GUri) uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
    guint64 number = g_ascii_strtoull(port, NULL, 10);
    return g_hostname_is_ip_address(address) && number > 0 && number <= 65535 &&
           uri && g_uri_get_host(uri) && *g_uri_get_host(uri) &&
           !g_uri_get_userinfo(uri) && g_uri_get_path(uri) && g_uri_get_path(uri)[0] == '/' &&
           g_uri_get_port(uri) != 0 && g_uri_get_port(uri) <= 65535;
}

static char *parse_lines(const char *text)
{
    if (!text || strlen(text) > 32768 || !g_utf8_validate(text, -1, NULL))
        return NULL;
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    g_autoptr(GString) result = g_string_new(NULL);
    g_autoptr(GHashTable) seen = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; lines[i]; i++) {
        char *line = g_strstrip(lines[i]);
        if (!*line)
            continue;
        g_autoptr(GString) normalized = g_string_new(NULL);
        gboolean space = FALSE;
        for (const char *p = line; *p; p++) {
            if (*p == ' ' || *p == '\t') {
                space = normalized->len > 0;
                continue;
            }
            if (space)
                g_string_append_c(normalized, ' ');
            space = FALSE;
            g_string_append_c(normalized, *p);
        }
        g_free(lines[i]);
        lines[i] = g_string_free(g_steal_pointer(&normalized), FALSE);
        line = lines[i];
        if (g_ascii_strncasecmp(line, "Bridge ", 7) == 0)
            line += 7;
        for (const char *p = line; *p; p++)
            if ((unsigned char)*p < 32 || (unsigned char)*p > 126)
                return NULL;
        if (strlen(line) > 2048 || !valid_bridge(line))
            return NULL;
        if (g_hash_table_add(seen, line)) {
            if (g_hash_table_size(seen) > 16)
                return NULL;
            g_string_append_printf(result, "%s\n", line);
        }
    }
    return result->len ? g_string_free(g_steal_pointer(&result), FALSE) : NULL;
}

char *bridges_parse(const char *text)
{
    if (!text || strlen(text) > 32768 || !g_utf8_validate(text, -1, NULL))
        return NULL;
    if (g_str_has_prefix(text, "\xef\xbb\xbf"))
        text += 3;
    while (g_ascii_isspace(*text))
        text++;
    if (*text != '[')
        return parse_lines(text);
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, text, -1, NULL))
        return NULL;
    JsonNode *root = json_parser_get_root(parser);
    if (!root || !JSON_NODE_HOLDS_ARRAY(root))
        return NULL;
    JsonArray *array = json_node_get_array(root);
    g_autoptr(GString) lines = g_string_new(NULL);
    for (guint i = 0; i < json_array_get_length(array); i++) {
        JsonNode *entry = json_array_get_element(array, i);
        if (!entry || !JSON_NODE_HOLDS_VALUE(entry) || json_node_get_value_type(entry) != G_TYPE_STRING)
            return NULL;
        const char *line = json_node_get_string(entry);
        if (strpbrk(line, "\r\n"))
            return NULL;
        g_string_append_printf(lines, "%s\n", line);
    }
    return parse_lines(lines->str);
}

int bridges_count(const char *bridges)
{
    int count = 0;
    for (const char *p = bridges; p && (p = strchr(p, '\n')); p++)
        count++;
    return count;
}

static JsonNode *member(JsonNode *node, const char *name)
{
    return node && JSON_NODE_HOLDS_OBJECT(node)
        ? json_object_get_member(json_node_get_object(node), name) : NULL;
}

char *bridges_from_moat(const char *json)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json || !json_parser_load_from_data(parser, json, -1, NULL))
        return NULL;
    JsonNode *settings = member(json_parser_get_root(parser), "settings");
    if (!settings || !JSON_NODE_HOLDS_ARRAY(settings))
        return NULL;
    JsonArray *array = json_node_get_array(settings);
    g_autoptr(GString) collected = g_string_new(NULL);
    for (guint i = 0; i < json_array_get_length(array); i++) {
        JsonNode *bridges = member(json_array_get_element(array, i), "bridges");
        JsonNode *type = member(bridges, "type");
        JsonNode *strings = member(bridges, "bridge_strings");
        if (!type || !strings || !JSON_NODE_HOLDS_VALUE(type) || json_node_get_value_type(type) != G_TYPE_STRING ||
            g_strcmp0(json_node_get_string(type), "webtunnel") || !JSON_NODE_HOLDS_ARRAY(strings))
            continue;
        JsonArray *entries = json_node_get_array(strings);
        for (guint j = 0; j < json_array_get_length(entries); j++) {
            JsonNode *entry = json_array_get_element(entries, j);
            if (!entry || !JSON_NODE_HOLDS_VALUE(entry) || json_node_get_value_type(entry) != G_TYPE_STRING)
                return NULL;
            g_string_append_printf(collected, "%s\n", json_node_get_string(entry));
        }
    }
    return bridges_parse(collected->str);
}
