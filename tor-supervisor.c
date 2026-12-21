#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

/* Own the process tree even if Mostik is terminated while Tor is starting. */
int wmain(int argc, wchar_t **argv)
{
    if (argc != 5 || wcschr(argv[2], L'"') || wcschr(argv[3], L'"'))
        return 2;
    wchar_t *end;
    unsigned long pid = wcstoul(argv[1], &end, 10);
    if (!pid || *end)
        return 2;
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!parent)
        return 2;
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    DWORD status = 2;
    size_t capacity = wcslen(argv[2]) + wcslen(argv[3]) + 12;
    wchar_t *command = calloc(capacity, sizeof *command);
    if (!command || !job ||
        !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits))
        goto done;
    swprintf(command, capacity, L"\"%ls\" -f \"%ls\"", argv[2], argv[3]);
    STARTUPINFOW startup = { .cb = sizeof startup, .dwFlags = STARTF_USESTDHANDLES,
        .hStdInput = GetStdHandle(STD_INPUT_HANDLE), .hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE),
        .hStdError = GetStdHandle(STD_ERROR_HANDLE) };
    PROCESS_INFORMATION child;
    if (!CreateProcessW(argv[2], command, NULL, NULL, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, argv[4], &startup, &child))
        goto done;
    if (AssignProcessToJobObject(job, child.hProcess) && ResumeThread(child.hThread) != (DWORD)-1) {
        HANDLE waits[] = { parent, child.hProcess };
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
            GetExitCodeProcess(child.hProcess, &status);
    } else {
        TerminateProcess(child.hProcess, 2);
    }
    TerminateJobObject(job, status);
    WaitForSingleObject(child.hProcess, INFINITE);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
done:
    if (job)
        CloseHandle(job);
    CloseHandle(parent);
    free(command);
    return (int)status;
}
