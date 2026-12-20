#include "bridges.h"
#include <gio/gio.h>
#include <json-glib/json-glib.h>

static gboolean valid_webtunnel(const char *line)
{
    static GRegex *shape;
    if (!shape)
        shape = g_regex_new("^webtunnel ([0-9.]+|\\[[0-9A-Fa-f:.]+\\]):([0-9]{1,5}) [0-9A-Fa-f]{40} url=(https://[^ #\\\\\\\"]+)(?: ver=[0-9]+(?:\\.[0-9]+)*)?$", G_REGEX_OPTIMIZE, 0, NULL);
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

static gboolean fingerprint(const char *value)
{
    return strlen(value) == 40 && strspn(value, "0123456789abcdefABCDEF") == 40;
}

static gboolean valid_endpoint(const char *value)
{
    g_autoptr(GSocketConnectable) endpoint = g_network_address_parse(value, 0, NULL);
    return endpoint &&
        g_hostname_is_ip_address(g_network_address_get_hostname(G_NETWORK_ADDRESS(endpoint))) &&
        g_network_address_get_port(G_NETWORK_ADDRESS(endpoint)) > 0;
}

static gboolean valid_bridge(const char *line)
{
    if (g_str_has_prefix(line, "webtunnel "))
        return valid_webtunnel(line);
    if (strpbrk(line, "#\\\""))
        return FALSE;
    g_auto(GStrv) fields = g_strsplit(line, " ", -1);
    const char *transport = fields[0];
    const gboolean obfs4 = !strcmp(transport, "obfs4");
    if (!obfs4 && strcmp(transport, "snowflake") && strcmp(transport, "meek_lite"))
        return g_strv_length(fields) == 2 && valid_endpoint(fields[0]) && fingerprint(fields[1]);
    if (!fields[1] || !valid_endpoint(fields[1]) || !fields[2])
        return FALSE;
    guint first = fingerprint(fields[2]) ? 3 : 2;
    if (obfs4 && first != 3)
        return FALSE;
    gboolean cert = FALSE, iat = FALSE, url = FALSE;
    for (guint i = first; fields[i]; i++) {
        char *value = strchr(fields[i], '=');
        if (!value || value == fields[i] || !value[1])
            return FALSE;
        *value++ = '\0';
        if (strspn(fields[i], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(fields[i]))
            return FALSE;
        if (!strcmp(fields[i], "cert"))
            cert = strlen(value) == 70 &&
                strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+/") == 70;
        else if (!strcmp(fields[i], "iat-mode"))
            iat = strlen(value) == 1 && strchr("012", value[0]);
        else if (!strcmp(fields[i], "url")) {
            g_autoptr(GUri) uri = g_uri_parse(value, G_URI_FLAGS_ENCODED, NULL);
            url = uri && !g_strcmp0(g_uri_get_scheme(uri), "https") &&
                g_uri_get_host(uri) && *g_uri_get_host(uri) && !g_uri_get_userinfo(uri);
            if (!url)
                return FALSE;
        }
    }
    return obfs4 ? cert && iat : url;
}

static char *parse_lines(const char *text, gboolean strict)
{
    if (!text || strlen(text) > BRIDGE_INPUT_LIMIT || !g_utf8_validate(text, -1, NULL))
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
        gboolean valid = TRUE;
        for (const char *p = line; *p; p++)
            if ((unsigned char)*p < 32 || (unsigned char)*p > 126) {
                valid = FALSE;
                break;
            }
        if (!valid || strlen(line) > 2048 || !valid_bridge(line)) {
            if (strict)
                return NULL;
            continue;
        }
        if (g_hash_table_add(seen, line)) {
            if (g_hash_table_size(seen) > BRIDGE_COUNT_LIMIT)
                return NULL;
            g_string_append_printf(result, "%s\n", line);
        }
    }
    return result->len ? g_string_free(g_steal_pointer(&result), FALSE) : NULL;
}

static char *parse_input(const char *text, gboolean strict)
{
    if (!text || strlen(text) > BRIDGE_INPUT_LIMIT || !g_utf8_validate(text, -1, NULL))
        return NULL;
    if (g_str_has_prefix(text, "\xef\xbb\xbf"))
        text += 3;
    while (g_ascii_isspace(*text))
        text++;
    if (*text != '[')
        return parse_lines(text, strict);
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
        const char *line = entry && JSON_NODE_HOLDS_VALUE(entry) &&
            json_node_get_value_type(entry) == G_TYPE_STRING ? json_node_get_string(entry) : NULL;
        if (!line || strpbrk(line, "\r\n")) {
            if (strict)
                return NULL;
            continue;
        }
        g_string_append_printf(lines, "%s\n", line);
    }
    return parse_lines(lines->str, strict);
}

char *bridges_parse(const char *text)
{
    return parse_input(text, TRUE);
}

char *bridges_from_qr(const char *text)
{
    return parse_input(text, FALSE);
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

static gboolean collect_strings(JsonNode *node, GString *collected)
{
    if (!node || !JSON_NODE_HOLDS_ARRAY(node))
        return FALSE;
    JsonArray *entries = json_node_get_array(node);
    for (guint j = 0; j < json_array_get_length(entries); j++) {
        JsonNode *entry = json_array_get_element(entries, j);
        if (!entry || !JSON_NODE_HOLDS_VALUE(entry) || json_node_get_value_type(entry) != G_TYPE_STRING)
            return FALSE;
        const char *line = json_node_get_string(entry);
        if (strpbrk(line, "\r\n"))
            return FALSE;
        g_string_append_printf(collected, "%s\n", line);
    }
    return TRUE;
}

char *bridges_builtin(const char *json, const char *transport)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json || !json_parser_load_from_data(parser, json, -1, NULL))
        return NULL;
    JsonNode *bridges = member(json_parser_get_root(parser), "bridges");
    g_autoptr(GString) collected = g_string_new(NULL);
    return collect_strings(member(bridges, transport), collected) ? parse_lines(collected->str, TRUE) : NULL;
}

char *bridges_merge(const char *saved, const char *incoming)
{
    g_autofree char *combined = g_strconcat(saved ? saved : "", incoming, NULL);
    return parse_lines(combined, TRUE);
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
        if (!type || !JSON_NODE_HOLDS_VALUE(type) || json_node_get_value_type(type) != G_TYPE_STRING)
            continue;
        const char *transport = json_node_get_string(type);
        const char *supported[] = { "webtunnel", "obfs4", "snowflake", "meek", "meek_lite", "vanilla", NULL };
        if (g_strv_contains(supported, transport)) {
            g_autoptr(GString) batch = g_string_new(NULL);
            if (!collect_strings(strings, batch))
                return NULL;
            g_autofree char *valid = parse_lines(batch->str, FALSE);
            if (valid)
                g_string_append(collected, valid);
        }
    }
    return bridges_parse(collected->str);
}
