// argv, environment and command line. The harness passes fixed arguments and
// sets FX_CORPUS_VAR / FX_CORPUS_OTHER. Exits with 7.
#include <windows.h>
#include <psapi.h>
#include <process.h>
#include <direct.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHILD_LINE L"\"alias program\" --child  \"two words\" \"\""

// Query the main module only once the child's loader has initialized.
static HANDLE child_event(DWORD pid, const char* stage) {
    char name[80];
    snprintf(name, sizeof(name), "Local\\fx_args_env_%lu_%s", pid, stage);
    return CreateEventA(NULL, TRUE, FALSE, name);
}

static void check_child(int ansi) {
    WCHAR exe[MAX_PATH], path[MAX_PATH], line[] = CHILD_LINE;
    char exe_a[MAX_PATH], line_a[] = "\"alias program\" --child  \"two words\" \"\"";
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    GetModuleFileNameA(NULL, exe_a, MAX_PATH);
    STARTUPINFOW si = {sizeof(si)};
    STARTUPINFOA si_a = {sizeof(si_a)};
    PROCESS_INFORMATION pi = {0};
    DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
    BOOL ok = ansi ? CreateProcessA(exe_a, line_a, NULL, NULL, FALSE, flags, NULL, NULL, &si_a, &pi)
                   : CreateProcessW(exe, line, NULL, NULL, FALSE, flags, NULL, NULL, &si, &pi);
    if (!ok) {
        printf("child launch failed %lu\n", GetLastError());
        return;
    }
    HANDLE reopened = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pi.dwProcessId);
    DWORD n = MAX_PATH;
    int image = QueryFullProcessImageNameW(pi.hProcess, 0, path, &n) && !_wcsicmp(path, exe);
    n = MAX_PATH;
    int again = reopened && QueryFullProcessImageNameW(reopened, 0, path, &n) && !_wcsicmp(path, exe);
    int module = GetModuleFileNameExW(pi.hProcess, NULL, path, MAX_PATH) && !_wcsicmp(path, exe);
    WCHAR device[MAX_PATH];
    int nt = GetProcessImageFileNameW(GetCurrentProcess(), device, MAX_PATH) &&
             GetProcessImageFileNameW(pi.hProcess, path, MAX_PATH) && !_wcsicmp(path, device);
    USHORT parent, native, child, machine;
    int arch = IsWow64Process2(GetCurrentProcess(), &parent, &native) &&
               IsWow64Process2(pi.hProcess, &child, &machine) && parent == child && native == machine;
    if (reopened) CloseHandle(reopened);
    HANDLE ready = child_event(pi.dwProcessId, "ready"), done = child_event(pi.dwProcessId, "done");
    HANDLE wait[] = {ready, pi.hProcess};
    ResumeThread(pi.hThread);
    int base = WaitForMultipleObjects(2, wait, FALSE, 15000) == WAIT_OBJECT_0 &&
               GetModuleBaseNameW(pi.hProcess, NULL, path, MAX_PATH) && !_wcsicmp(path, wcsrchr(exe, L'\\') + 1);
    SetEvent(done);
    CloseHandle(ready);
    CloseHandle(done);
    DWORD code = 0;
    if (WaitForSingleObject(pi.hProcess, 15000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    printf("child %c image=%d reopened=%d module=%d device=%d arch=%d base=%d exit=%lu\n",
           ansi ? 'A' : 'W', image, again, module, nt, arch, base, code);
}

static void check_spawn(void) {
    fflush(stdout);
    WCHAR exe[MAX_PATH], pid[16];
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    DWORD parent = GetCurrentProcessId();
    _ultow_s(parent, pid, 16, 10);
    const wchar_t* args[] = {L"alias", L"--spawn", pid, L"\"two words\"", L"\"\"", NULL};
    const wchar_t* env[] = {L"FX_CHILD_TAG=detached", NULL};
    HANDLE ready = child_event(parent, "spawn");
    // The UCRT expects per-drive directory state when packing envp.
    _wchdir(L".");
    intptr_t status = _wspawnve(_P_DETACH, exe, args, env);
    int observed = status == 0 && WaitForSingleObject(ready, 15000) == WAIT_OBJECT_0;
    CloseHandle(ready);
    printf("spawn detached=%d args and environment=%d\n", status == 0, observed);

    // These console children must share the harness's hidden console.
    if (!GetConsoleCP()) {
        printf("missing inherited console\n");
        return;
    }
    char file[MAX_PATH], path[32768];
    GetModuleFileNameA(NULL, file, MAX_PATH);
    char* name = strrchr(file, '\\') + 1;
    name[-1] = 0;
    *strrchr(name, '.') = 0;
    snprintf(path, sizeof(path), "%s;%s", file, getenv("PATH"));
    _putenv_s("PATH", path);
    const char* explicit_env[] = {"FX_CHILD_TAG=list", NULL};
    intptr_t async = _spawnlpe(_P_NOWAIT, name, "alias", "--list", "1", "2", "3", "4", "5",
                               "\"last arg\"", NULL, explicit_env);
    DWORD code = 0;
    int identity = 0;
    if (async != -1) {
        HANDLE process = (HANDLE)async;
        WCHAR image[MAX_PATH];
        DWORD length = MAX_PATH;
        identity = QueryFullProcessImageNameW(process, 0, image, &length) && !_wcsicmp(image, exe);
        if (WaitForSingleObject(process, 15000) == WAIT_OBJECT_0) GetExitCodeProcess(process, &code);
        else TerminateProcess(process, 1);
        CloseHandle(process);
    }
    printf("spawn list image=%d exit=%lu\n", identity, code);
    const wchar_t* wait_args[] = {L"alias", L"--wait", NULL};
    printf("spawn wait exit=%d\n", (int)_wspawnv(_P_WAIT, exe, wait_args));
    const char* cmd_args[] = {"cmd.exe", "/d", "/c", "if %PROCESSOR_ARCHITECTURE%==AMD64 exit 23", NULL};
    printf("spawn native exit=%d\n", (int)_spawnvp(_P_WAIT, "cmd.exe", cmd_args));
    int shell = system("if %PROCESSOR_ARCHITECTURE%==AMD64 exit 24");
    int wide_shell = _wsystem(L"if %PROCESSOR_ARCHITECTURE%==AMD64 exit 25");
    printf("shell exit=%d wide=%d\n", shell, wide_shell);
    errno = 0;
    intptr_t missing = _wspawnv(_P_WAIT, L".\\fx_absent_child.exe", wait_args);
    printf("spawn missing=%d\n", missing == -1 && errno == ENOENT);
    errno = 0;
    missing = _wexecv(L".\\fx_absent_child.exe", wait_args);
    printf("exec missing=%d\n", missing == -1 && errno == ENOENT);

    // A successful _exec exits its caller. Check both the intermediate
    // process's exit status and the final program's arguments/environment.
    ready = child_event(parent, "exec");
    const wchar_t* overlay[] = {L"alias", L"--overlay", pid, NULL};
    status = _wspawnv(_P_WAIT, exe, overlay);
    observed = status == 0 && WaitForSingleObject(ready, 15000) == WAIT_OBJECT_0;
    CloseHandle(ready);
    printf("exec exit=%d args and environment=%d\n", (int)status, observed);
}

static int compare_strings(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static const char* base_name(const char* path) {
    const char* base = path;
    for (const char* p = path; *p; ++p) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    return base;
}

// Skips argv[0] in the raw command line the way the CRT does.
static const char* command_tail(const char* line) {
    if (*line == '"') {
        ++line;
        while (*line && *line != '"') ++line;
        if (*line) ++line;
    } else {
        while (*line && *line != ' ' && *line != '\t') ++line;
    }
    while (*line == ' ' || *line == '\t') ++line;
    return line;
}

int main(int argc, char** argv, char** envp) {
    if (argc == 3 && !strcmp(argv[1], "--overlay")) {
        WCHAR exe[MAX_PATH], pid[16];
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        _ultow_s(strtoul(argv[2], NULL, 10), pid, 16, 10);
        const wchar_t* args[] = {L"alias", L"--replace", pid, NULL};
        _wexecv(exe, args);
        return 31;
    }
    if (argc == 3 && !strcmp(argv[1], "--replace")) {
        char exe[MAX_PATH];
        GetModuleFileNameA(NULL, exe, MAX_PATH);
        const char* env[] = {"FX_CHILD_TAG=exec", NULL};
        _chdir(".");
        _execlpe(base_name(exe), "alias", "--exec", argv[2], "\"two words\"", "\"\"", NULL, env);
        return 32;
    }
    if (argc > 1 && !strcmp(argv[1], "--wait")) return 21;
    if (argc > 1 && !strcmp(argv[1], "--list")) {
        const char* tag = getenv("FX_CHILD_TAG");
        return argc == 8 && !strcmp(argv[7], "last arg") && tag && !strcmp(tag, "list") ? 19 : 16;
    }
    if (argc > 1 && (!strcmp(argv[1], "--spawn") || !strcmp(argv[1], "--exec"))) {
        if (argc != 5 || strcmp(argv[0], "alias") || strcmp(argv[3], "two words") || *argv[4]) return 14;
        const int overlay = !strcmp(argv[1], "--exec");
        const char* tag = getenv("FX_CHILD_TAG");
        if (!tag || strcmp(tag, overlay ? "exec" : "detached")) return 15;
        HANDLE ready = child_event(strtoul(argv[2], NULL, 10), overlay ? "exec" : "spawn");
        SetEvent(ready);
        CloseHandle(ready);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--child")) {
        if (argc != 4 || strcmp(argv[0], "alias program") || strcmp(argv[2], "two words") || *argv[3]) return 11;
        if (wcscmp(GetCommandLineW(), CHILD_LINE)) return 12;
        HANDLE ready = child_event(GetCurrentProcessId(), "ready"), done = child_event(GetCurrentProcessId(), "done");
        SetEvent(ready);
        DWORD status = WaitForSingleObject(done, 15000);
        CloseHandle(ready);
        CloseHandle(done);
        return status == WAIT_OBJECT_0 ? 37 : 13;
    }
    printf("argc=%d\n", argc);
    char name[MAX_PATH];
    strncpy(name, base_name(argv[0]), sizeof name - 1);
    name[sizeof name - 1] = 0;
    for (char* p = name; *p; ++p) *p = (char)tolower((unsigned char)*p);
    printf("argv[0] base=%s\n", name);
    for (int i = 1; i < argc; i++) printf("argv[%d]=[%s] len=%zu\n", i, argv[i], strlen(argv[i]));
    printf("argv[argc]=%s\n", argv[argc] ? "non-null" : "null");
    printf("__argc=%d same-argv=%d\n", __argc, __argv == argv);
    printf("tail=[%s]\n", command_tail(GetCommandLineA()));

    const char* var = getenv("FX_CORPUS_VAR");
    printf("getenv FX_CORPUS_VAR=%s\n", var ? var : "(null)");
    var = getenv("FX_CORPUS_MISSING");
    printf("getenv FX_CORPUS_MISSING=%s\n", var ? var : "(null)");

    const char* found[64];
    int count = 0;
    for (char** e = envp; *e && count < 64; ++e) {
        if (strncmp(*e, "FX_CORPUS_", 10) == 0) found[count++] = *e;
    }
    qsort(found, (size_t)count, sizeof found[0], compare_strings);
    printf("envp FX_CORPUS_* count=%d\n", count);
    for (int i = 0; i < count; i++) printf("  %s\n", found[i]);

    char value[256];
    DWORD len = GetEnvironmentVariableA("FX_CORPUS_OTHER", value, sizeof value);
    printf("GetEnvironmentVariableA FX_CORPUS_OTHER=%s len=%lu\n", len ? value : "(none)", len);
    len = GetEnvironmentVariableA("FX_CORPUS_MISSING", value, sizeof value);
    printf("GetEnvironmentVariableA missing len=%lu error=%lu\n", len, GetLastError());

    _putenv_s("FX_CORPUS_SET", "set-by-guest");
    var = getenv("FX_CORPUS_SET");
    printf("after _putenv_s getenv=%s\n", var ? var : "(null)");
    len = GetEnvironmentVariableA("FX_CORPUS_SET", value, sizeof value);
    printf("after _putenv_s GetEnvironmentVariableA=%s\n", len ? value : "(none)");

    SetEnvironmentVariableA("FX_CORPUS_OS", "os-level");
    len = GetEnvironmentVariableA("FX_CORPUS_OS", value, sizeof value);
    printf("SetEnvironmentVariableA then Get=%s\n", len ? value : "(none)");

    char expanded[256];
    ExpandEnvironmentStringsA("[%FX_CORPUS_VAR%]", expanded, sizeof expanded);
    printf("ExpandEnvironmentStringsA=%s\n", expanded);

    SYSTEM_INFO info;
    GetNativeSystemInfo(&info);
    const char* level = getenv("PROCESSOR_LEVEL");
    const char* revision = getenv("PROCESSOR_REVISION");
    printf("processor level=%d revision=%d\n", level && atoi(level) == info.wProcessorLevel,
           revision && strtoul(revision, NULL, 16) == info.wProcessorRevision);
    USHORT process, native;
    SetLastError(0);
    int current = IsWow64Process2(NULL, &process, &native);
    printf("IsWow64Process2 null ok=%d error=%lu\n", current, GetLastError());
    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    SetLastError(0);
    int ok = IsWow64Process2(event, &process, &native);
    printf("IsWow64Process2 event ok=%d error=%lu\n", ok, GetLastError());
    CloseHandle(event);
    check_child(0);
    check_child(1);
    check_spawn();
    fflush(stdout);
    return 7;
}
