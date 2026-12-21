#include "bridges.h"
#include "tor-control.h"

#define BRIDGE "webtunnel 192.0.2.1:443 0123456789ABCDEF0123456789ABCDEF01234567 url=https://example.com/bridge ver=0.0.1"

static void valid(void)
{
    g_autofree char *value = bridges_parse(" Bridge " BRIDGE "\r\n" BRIDGE "\n");
    g_assert_cmpstr(value, ==, BRIDGE "\n");
    g_autofree char *ipv6 = bridges_parse("webtunnel [2001:db8::1]:443 0123456789ABCDEF0123456789ABCDEF01234567 url=https://example.com/x");
    g_assert_nonnull(ipv6);
}

static void invalid(void)
{
    const char *invalids[] = {
        "", "https://example.com", BRIDGE "\nSocksPort 0.0.0.0:1234",
        BRIDGE " # comment", BRIDGE "\t extra", BRIDGE "\\\n",
        "webtunnel 192.0.2.1:0 0123456789ABCDEF0123456789ABCDEF01234567 url=https://example.com/x",
        "webtunnel 192.0.2.1:443 0123456789ABCDEF0123456789ABCDEF01234567 url=https://a@example.com/x",
        "webtunnel 192.0.2.1:443 0123456789ABCDEF0123456789ABCDEF01234567 url=http://example.com/x"
    };
    for (guint i = 0; i < G_N_ELEMENTS(invalids); i++)
        g_assert_null(bridges_parse(invalids[i]));
}

static void moat(void)
{
    g_autofree char *value = bridges_from_moat(
        "{\"settings\":[{\"bridges\":{\"type\":\"obfs4\",\"bridge_strings\":[\"ignored\"]}},"
        "{\"bridges\":{\"type\":\"webtunnel\",\"bridge_strings\":[\"" BRIDGE "\"]}}]}");
    g_assert_cmpstr(value, ==, BRIDGE "\n");
    g_assert_null(bridges_from_moat("{\"settings\":[null,{\"bridges\":{\"type\":true}}]}"));
    g_assert_null(bridges_from_moat("{\"settings\":[{\"bridges\":{\"type\":\"webtunnel\",\"bridge_strings\":[5]}}]}"));
    g_assert_null(bridges_from_moat("{\"errors\":[{\"status\":404}]}"));
    g_assert_null(bridges_from_moat("{"));
}

static void controller_status(void)
{
    const char *one = "1111111111111111111111111111111111111111";
    const char *two = "2222222222222222222222222222222222222222";
    const char *three = "3333333333333333333333333333333333333333";
    const char *four = "4444444444444444444444444444444444444444";
    g_autofree char *guards = g_strdup_printf("$%s down 2026-01-01\n$%s~bridge up\n$%s never-connected\n",
                                              one, two, three);
    g_autofree char *circuits = g_strdup_printf(
        "1 BUILT $%s,%s PURPOSE=GENERAL\n2 BUILT $%s PURPOSE=HS_CLIENT_INTRO\n3 LAUNCHED $%s PURPOSE=GENERAL\n",
        two, one, three, four);
    g_autoptr(GHashTable) report = bridge_status_parse(guards, circuits);
    g_assert_cmpint(GPOINTER_TO_INT(g_hash_table_lookup(report, one)), ==, BRIDGE_DOWN);
    g_assert_cmpint(GPOINTER_TO_INT(g_hash_table_lookup(report, two)), ==, BRIDGE_CIRCUIT);
    g_assert_false(g_hash_table_contains(report, three));
    g_assert_false(g_hash_table_contains(report, four));
}

#ifdef G_OS_WIN32
#include <glib/gwin32.h>
#endif

int main(int argc, char **argv)
{
#ifdef G_OS_WIN32
    g_auto(GStrv) utf8_argv = g_win32_get_command_line();
    argc = g_strv_length(utf8_argv);
    argv = utf8_argv;
#endif
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/bridges/valid", valid);
    g_test_add_func("/bridges/invalid", invalid);
    g_test_add_func("/bridges/moat", moat);
    g_test_add_func("/bridges/controller-status", controller_status);
    return g_test_run();
}
