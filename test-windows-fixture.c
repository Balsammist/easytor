#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static FILE *fixture_file(const wchar_t *name, const wchar_t *mode)
{
    const wchar_t *root = _wgetenv(L"MOSTIK_FIXTURE");
    wchar_t path[32768];
    if (!root)
        return NULL;
    int size = swprintf(path, sizeof path / sizeof *path, L"%ls\\%ls", root, name);
    return size > 0 && size < (int)(sizeof path / sizeof *path) ? _wfopen(path, mode) : NULL;
}

static DWORD get_pid(const wchar_t *name)
{
    FILE *file = fixture_file(name, L"r");
    unsigned long pid = 0;
    if (file) {
        if (fscanf(file, "%lu", &pid) != 1)
            pid = 0;
        fclose(file);
    }
    return pid;
}

static int probe(int argc, wchar_t **argv)
{
    static const wchar_t SOCKS[] = L"socks5h://127.0.0.1:";
    bool proxy = false;
    bool ignore_no_proxy = false;
    for (int i = 1; i < argc - 1; i++) {
        if (!wcscmp(argv[i], L"--proxy") && !wcsncmp(argv[i + 1], SOCKS, sizeof SOCKS / sizeof *SOCKS - 1))
            proxy = true;
        if (!wcscmp(argv[i], L"--noproxy") && !*argv[i + 1])
            ignore_no_proxy = true;
    }
    if (!proxy || !ignore_no_proxy || get_pid(L"fail-pid") == get_pid(L"tor-pid"))
        return 28;
    FILE *success = fixture_file(L"probe-passed", L"w");
    if (success)
        fclose(success);
    return fputs("{\"IsTor\":true}", stdout) < 0;
}

static SOCKET listener(unsigned short port)
{
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (fd != INVALID_SOCKET &&
        (bind(fd, (struct sockaddr *)&addr, sizeof addr) || listen(fd, 8))) {
        closesocket(fd);
        return INVALID_SOCKET;
    }
    return fd;
}

static void control_reply(SOCKET client)
{
    const DWORD timeout = 2000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof timeout);
    char line[128];
    for (unsigned length = 0; length < sizeof line - 1;) {
        if (recv(client, line + length, 1, 0) != 1)
            break;
        if (line[length++] != '\n')
            continue;
        line[length] = 0;
        const char *reply = "250 OK\r\n";
        if (!strcmp(line, "SIGNAL NEWNYM\r\n")) {
            FILE *renew = fixture_file(L"renewed", L"w");
            if (renew)
                fclose(renew);
        }
        send(client, reply, (int)strlen(reply), 0);
        length = 0;
    }
}

static int tor(const wchar_t *config)
{
    if (_wgetenv(L"HTTPS_PROXY") || _wgetenv(L"TOR_PT_PROXY"))
        return 2;
    FILE *file = _wfopen(config, L"r");
    if (!file)
        return 2;
    unsigned port = 0;
    char line[2048];
    while (fgets(line, sizeof line, file))
        if (sscanf(line, "SocksPort 127.0.0.1:%u", &port) == 1)
            break;
    fclose(file);
    if (!port || port > 65535)
        return 2;
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock))
        return 2;
    SOCKET socks = listener((unsigned short)port);
    SOCKET control = listener(0);
    struct sockaddr_in address;
    int length = sizeof address;
    if (socks == INVALID_SOCKET || control == INVALID_SOCKET ||
        getsockname(control, (struct sockaddr *)&address, &length))
        return 2;
    file = fixture_file(L"control-port", L"w");
    if (!file)
        return 2;
    fprintf(file, "PORT=127.0.0.1:%u\n", (unsigned)ntohs(address.sin_port));
    fclose(file);
    file = fixture_file(L"control-cookie", L"wb");
    if (!file)
        return 2;
    char cookie[32] = {0};
    fwrite(cookie, 1, sizeof cookie, file);
    fclose(file);
    file = fixture_file(L"tor-pid", L"w");
    if (!file)
        return 2;
    fprintf(file, "%lu\n", (unsigned long)GetCurrentProcessId());
    fclose(file);
    puts("[notice] Bootstrapped 100% (done): Done");
    fflush(stdout);
    for (;;) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(control, &ready);
        FD_SET(socks, &ready);
        if (select(0, &ready, NULL, NULL, NULL) < 0)
            return 2;
        if (FD_ISSET(socks, &ready)) {
            SOCKET client = accept(socks, NULL, NULL);
            if (client != INVALID_SOCKET)
                closesocket(client);
        }
        if (FD_ISSET(control, &ready)) {
            SOCKET client = accept(control, NULL, NULL);
            if (client != INVALID_SOCKET) {
                control_reply(client);
                closesocket(client);
            }
        }
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc > 1 && !wcscmp(argv[1], L"-q"))
        return probe(argc, argv);
    if (argc == 3 && !wcscmp(argv[1], L"-f"))
        return tor(argv[2]);
    return 2;
}
