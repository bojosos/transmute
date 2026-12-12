// Standalone Windows child-policy diagnostic. Build for both x64 and ARM64
// as described in docs/TRANSMUTE_CHILD_POLICY.md. Each run tests one launch.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <userenv.h>

static wchar_t image[MAX_PATH];

static DWORD run_child(wchar_t mode, const wchar_t* args) {
    if (mode == 'H') {
        ULONG_PTR omitted = 0;
        while (*args >= '0' && *args <= '9')
            omitted = omitted * 10 + (*args++ - '0');
        if (!omitted || *args != mode) return 40;
        if (!SetEvent(GetStdHandle(STD_OUTPUT_HANDLE))) return 41;
        // A numeric handle can be reused. The parent checks its own event.
        SetEvent((HANDLE)omitted);
    }
    if (mode == 'G' || mode == 'C' || mode == 'J') {
        PROCESS_MITIGATION_CHILD_PROCESS_POLICY policy;
        if (mode == 'C' && (!GetProcessMitigationPolicy(GetCurrentProcess(),
                ProcessChildProcessPolicy, &policy, sizeof(policy)) ||
                !policy.NoChildProcessCreation)) return 42;
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi;
        wchar_t command[] = L"child B";
        if (CreateProcessW(image, command, NULL, NULL, FALSE, 0,
                           NULL, NULL, &si, &pi)) {
            DWORD status;
            BOOL completed = WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0 &&
                             GetExitCodeProcess(pi.hProcess, &status) && status == 37;
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return mode == 'G' && completed ? 37 : 43;
        }
        DWORD error = GetLastError();
        if (mode == 'J' && error == ERROR_NOT_ENOUGH_QUOTA) return 37;
        if (mode == 'C' && (error == ERROR_ACCESS_DENIED || error == ERROR_CHILD_PROCESS_BLOCKED))
            return 37;
        return 10000 + error;
    }
    return 37; // Distinguish reaching guest code from a launcher exit.
}

static BOOL policy_active(HANDLE process, wchar_t mode, PSID sid, HANDLE job) {
    if (mode == 'J') {
        BOOL member;
        return AssignProcessToJobObject(job, process) &&
               IsProcessInJob(process, job, &member) && member;
    }
    if (mode == 'M') {
        PROCESS_MITIGATION_EXTENSION_POINT_DISABLE_POLICY p;
        return GetProcessMitigationPolicy(process, ProcessExtensionPointDisablePolicy,
                                          &p, sizeof(p)) && p.DisableExtensionPoints;
    }
    if (mode == 'D') {
        PROCESS_MITIGATION_DYNAMIC_CODE_POLICY p;
        return GetProcessMitigationPolicy(process, ProcessDynamicCodePolicy,
                                          &p, sizeof(p)) && p.ProhibitDynamicCode;
    }
    if (mode == 'C') {
        PROCESS_MITIGATION_CHILD_PROCESS_POLICY p;
        return GetProcessMitigationPolicy(process, ProcessChildProcessPolicy,
                                          &p, sizeof(p)) && p.NoChildProcessCreation;
    }
    if (mode == 'A' || mode == 'T') {
        HANDLE token;
        DWORD value, bytes;
        if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return FALSE;
        BOOL ok = GetTokenInformation(token, mode == 'A' ? TokenIsAppContainer : TokenHasRestrictions,
                                      &value, sizeof(value), &bytes) && value;
        if (ok && mode == 'A') {
            union {
                TOKEN_APPCONTAINER_INFORMATION info;
                BYTE buffer[sizeof(TOKEN_APPCONTAINER_INFORMATION) + SECURITY_MAX_SID_SIZE];
            } container;
            ok = GetTokenInformation(token, TokenAppContainerSid, &container,
                                     sizeof(container), &bytes) &&
                 container.info.TokenAppContainer && EqualSid(sid, container.info.TokenAppContainer);
        }
        CloseHandle(token);
        return ok;
    }
    return TRUE;
}

static DWORD run_parent(wchar_t mode, PSID sid) {
    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof(STARTUPINFOW);
    DWORD flags = CREATE_SUSPENDED;
    wchar_t command[32] = L"child ";
    unsigned n = 6;
    HANDLE allowed = NULL, omitted = NULL, restricted = NULL, job = NULL;
    SECURITY_CAPABILITIES caps = {0};
    DWORD child_policy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    DWORD64 mitigation = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON;
    DWORD_PTR attribute = 0;
    void* value = NULL;
    SIZE_T size = 0;
    switch (mode) {
    case 'B':
    case 'G': break;
    case 'J': {
        JOBOBJECT_BASIC_LIMIT_INFORMATION limits = {0};
        limits.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        limits.ActiveProcessLimit = 1;
        job = CreateJobObjectW(NULL, NULL);
        if (!job || !SetInformationJobObject(job, JobObjectBasicLimitInformation,
                                             &limits, sizeof(limits))) return 15;
        break;
    }
    case 'H': {
        allowed = CreateEventW(NULL, TRUE, FALSE, NULL);
        omitted = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!allowed || !omitted ||
            !SetHandleInformation(allowed, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
            !SetHandleInformation(omitted, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) return 3;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdOutput = allowed;
        wchar_t digits[20];
        unsigned count = 0;
        for (ULONG_PTR h = (ULONG_PTR)omitted; h; h /= 10)
            digits[count++] = '0' + h % 10;
        while (count) command[n++] = digits[--count];
        attribute = PROC_THREAD_ATTRIBUTE_HANDLE_LIST;
        value = &allowed;
        size = sizeof(allowed);
        break;
    }
    case 'A':
        caps.AppContainerSid = sid;
        attribute = PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES;
        value = &caps;
        size = sizeof(caps);
        break;
    case 'T': {
        HANDLE token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY |
                              TOKEN_ASSIGN_PRIMARY, &token)) return 5;
        if (!CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, 0, NULL, 0, NULL,
                                   0, NULL, &restricted)) return 6;
        CloseHandle(token);
        break;
    }
    case 'C':
        attribute = PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY;
        value = &child_policy;
        size = sizeof(child_policy);
        break;
    case 'D':
    case 'M':
        if (mode == 'D') mitigation = PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON;
        attribute = PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY;
        value = &mitigation;
        size = sizeof(mitigation);
        break;
    default: return 7;
    }
    command[n++] = mode;
    command[n] = 0;
    __declspec(align(16)) unsigned char storage[1024];
    if (attribute) {
        SIZE_T bytes = sizeof(storage);
        si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)storage;
        si.StartupInfo.cb = sizeof(si);
        flags |= EXTENDED_STARTUPINFO_PRESENT;
        if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) return 8;
        if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, attribute, value, size, NULL, NULL))
            return 10000 + GetLastError();
    }
    PROCESS_INFORMATION pi;
    BOOL ok = restricted
        ? CreateProcessAsUserW(restricted, image, command, NULL, NULL, FALSE, flags,
                               NULL, NULL, &si.StartupInfo, &pi)
        : CreateProcessW(image, command, NULL, NULL, allowed != NULL, flags,
                         NULL, NULL, &si.StartupInfo, &pi);
    DWORD error = GetLastError();
    if (attribute) DeleteProcThreadAttributeList(si.lpAttributeList);
    if (restricted) CloseHandle(restricted);
    if (!ok) return 20000 + error;

    DWORD result = 0, status;
    if (!policy_active(pi.hProcess, mode, sid, job)) result = 9;
    else if (ResumeThread(pi.hThread) == (DWORD)-1) result = 10;
    else if (WaitForSingleObject(pi.hProcess, 15000) != WAIT_OBJECT_0) result = 11;
    if (result) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }
    else if (!GetExitCodeProcess(pi.hProcess, &status)) result = 12;
    else if (status != 37) result = status >= 0x80000000 ? status : 30000 + status;
    else if (allowed && (WaitForSingleObject(allowed, 0) != WAIT_OBJECT_0 ||
                         WaitForSingleObject(omitted, 0) != WAIT_TIMEOUT)) result = 13;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);
    if (allowed) CloseHandle(allowed);
    if (omitted) CloseHandle(omitted);
    return result;
}

DWORD guest_entry(void) {
    DWORD length = GetModuleFileNameW(NULL, image, MAX_PATH);
    if (!length || length >= MAX_PATH) return 1;
    const wchar_t* line = GetCommandLineW();
    const wchar_t* end = line;
    while (*end) ++end;
    if (end != line && end[-1] == '"') --end;
    if (end - line < 2) return 2;
    wchar_t mode = end[-1];
    if (end - line >= 7 && line[0] == 'c' && line[1] == 'h' && line[2] == 'i' &&
        line[3] == 'l' && line[4] == 'd' && line[5] == ' ')
        return run_child(mode, line + 6);
    if (mode != 'A') return run_parent(mode, NULL);

    // Never use or remove an existing profile.
    const wchar_t name[] = L"Transmute.ChildPolicy.Test";
    PSID sid;
    if (FAILED(CreateAppContainerProfile(name, name, name, NULL, 0, &sid))) return 4;
    DWORD result = run_parent(mode, sid);
    FreeSid(sid);
    if (FAILED(DeleteAppContainerProfile(name))) return 14;
    return result;
}
