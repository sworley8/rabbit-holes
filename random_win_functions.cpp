#include <windows.h>
#include <iostream>
#include <cstdint>
#include <inttypes.h>
#include <string>
#include <immintrin.h>
#include <winternl.h>
#include <tlhelp32.h>

#ifndef WANT_ADMIN
#define WANT_ADMIN 1
#endif
#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

static const size_t kPathCap = 1024;
struct ProcEntry { DWORD pid; DWORD ppid; wchar_t exe[260]; };
static const unsigned kMaxProcs = 4096;
static ProcEntry g_procs[kMaxProcs];
static unsigned g_nProcs = 0;
static bool g_procsLoaded = false;

static void SetStr(wchar_t* dst, size_t cap, const wchar_t* src) { 
    wcsncpy_s(dst, cap, src, _TRUNCATE);
}

unsigned LoadProcs()
{
    if (g_procsLoaded) {
        return g_nProcs;
    }

    g_procsLoaded = true;
    unsigned n = 0;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }

    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);

    for (BOOL ok = Process32FirstW(snap, &pe); ok && n < kMaxProcs; ok = Process32NextW(snap, &pe))
    {
        g_procs[n].pid = pe.th32ProcessID;
        g_procs[n].ppid = pe.th32ParentProcessID;
        SetStr(g_procs[n].exe, COUNT_OF(g_procs[n].exe), pe.szExeFile);
        ++n;
    }

    CloseHandle(snap);
    g_nProcs = n;

    return n;
}

unsigned FindPidsByName(const wchar_t* name, DWORD* out, unsigned cap)
{
    const unsigned np = LoadProcs();

    unsigned n = 0;

    for (unsigned i = 0; i < np && n < cap; ++i) {
        if (_wcsicmp(g_procs[i].exe, name) == 0) {
            out[n++] = g_procs[i].pid;
        }
    }
    return n;
}

bool ProcessImagePath(DWORD pid, wchar_t* out, size_t cap)
{
    out[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD n = (DWORD)cap;
    const bool ok = QueryFullProcessImageNameW(h, 0, out, &n) != FALSE;
    CloseHandle(h);
    if (!ok) out[0] = 0;
    return ok;
}

void CheckForegroundFocus()
{
    HWND fg = GetForegroundWindow();
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    DWORD myPid = GetCurrentProcessId();
    char title[256] = {};
    GetWindowTextA(fg, title, sizeof(title));
    printf("FOCUS CHECK: foreground_pid=%lu my_pid=%lu match=%s title=\"%s\"\n", fgPid, myPid, (fgPid == myPid) ? "YES" : "NO", title);
}

// check if string contains substring
static bool ContainsI(const wchar_t* stringA, const wchar_t* stringB)
{
    const size_t n = wcslen(stringB);
    if (!n) {
        return true;
    }
    for (; *stringA; ++stringA) {
        if (_wcsnicmp(stringA, stringB, n) == 0) {
            return true;
        }
    }
    return false;
}

void CheckObsLocation(const DWORD* obs, unsigned nObs)
{
    if (!nObs) {
        return;
    }
    const unsigned np = LoadProcs();

    for (unsigned oi = 0; oi < nObs; ++oi)
    {
        const DWORD pid = obs[oi];
        wchar_t image[kPathCap];
        ProcessImagePath(pid, image, kPathCap);

        DWORD ppid = 0;
        const wchar_t* parentName = L"?";
        for (unsigned i = 0; i < np; ++i) {
            if (g_procs[i].pid == pid) {
                ppid = g_procs[i].ppid; break;
            }
        }
        for (unsigned i = 0; i < np; ++i) {
            if (g_procs[i].pid == ppid) {
                parentName = g_procs[i].exe; break;
            }
        }

        if (!image[0])
        {
            printf("obs64.exe pid %lu: image path unavailable; needs a higher-privilege\n", pid);
            continue;
        }

        if (ContainsI(image, L"\\obs-studio\\")) {
            wprintf(L"obs64.exe pid %lu is in a standard OBS Studio folder: %s (parent %lu %s)\n", pid, image, (unsigned long)ppid, parentName);
        }
        else {
            wprintf(L"obs64.exe pid %lu runs from a non-standard location: %ls\n", pid, image);
        }
    }
}

typedef NTSTATUS(NTAPI* NtQueryInformationProcess_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
bool ReadProcessCommandLine(NtQueryInformationProcess_t nqip, HANDLE proc, wchar_t* out, size_t cap)
{
    // A UNICODE_STRING (max 65535 bytes of text) plus its header
    static BYTE buf[sizeof(UNICODE_STRING) + 65536 + 64];
    ULONG ret = 0;
    // 60 is ProcessCommandLineInformation
    const NTSTATUS st = nqip(proc, 60, buf, (ULONG)sizeof(buf), &ret);
    if (!NT_SUCCESS(st)) {
        return false;
    }

    const auto* us = (const UNICODE_STRING*)buf;
    if (us->Buffer && us->Length) {
        wcsncpy_s(out, cap, us->Buffer, us->Length / sizeof(wchar_t));
    }
    else {
        out[0] = 0;
    }
    return true;
}

bool IsRunningAsAdmin()
{
    BOOL isAdmin = FALSE;
    PSID adminGroup = NULL;

    SID_IDENTIFIER_AUTHORITY NtAuthority = SECURITY_NT_AUTHORITY;
    if (!AllocateAndInitializeSid(
        &NtAuthority,
        2,
        SECURITY_BUILTIN_DOMAIN_RID,
        DOMAIN_ALIAS_RID_ADMINS,
        0, 0, 0, 0, 0, 0,
        &adminGroup))
    {
        return false;
    }

    if (!CheckTokenMembership(NULL, adminGroup, &isAdmin))
    {
        isAdmin = FALSE;
    }

    FreeSid(adminGroup);
    return isAdmin == TRUE;
}

void RelaunchElevatedAndExit()
{
    wchar_t exePath[MAX_PATH];
    if (!GetModuleFileNameW(NULL, exePath, MAX_PATH)) {
        return;
    }

    // triggers UAC prompt aka run as admin
    HINSTANCE h = ShellExecuteW(
        NULL,
        L"runas",
        exePath,
        NULL,
        NULL,
        SW_SHOWNORMAL
    );

    ExitProcess(0);
}

// quick helper to convert
wchar_t* string_to_wide(const std::string& s) {
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
    if (len == 0) {
        return NULL;
    }
    wchar_t* buffer = new wchar_t[len];
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, buffer, len);
    return buffer;
}

// USN csv entries
void GetUSNOutput() {
    std::string usn_command = "cmd.exe /c fsutil usn readjournal C: csv > test_usn.csv";
    STARTUPINFOW si{};
    PROCESS_INFORMATION pi{};
    si.cb = sizeof(si);

    bool ok = CreateProcessW(
        NULL,
        string_to_wide(usn_command),
        NULL,
        NULL,
        false,
        0,
        NULL,
        NULL,
        &si,
        &pi
    );

    if (ok) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
}

int get_raw_packed(float value, float maxAbsValueSize, uint32_t bitCount)
{
    // Collect float components.
    const int signedBit = value < 0.0f ? 1 : 0;
    float absValue = 1;

    // We were getting floating point errors, so assert if over an epsilon, but then clamp to the max.
    if (absValue > maxAbsValueSize)
    {
        absValue = maxAbsValueSize;
    }

    // Add in the signed bit.
    int packedValue = (signedBit << (bitCount - 1));

    // Add in the bit compressed value.
    const uint32_t bitMask = (1 << (bitCount - 1)) - 1;
    const uint32_t packedAbs = (uint32_t)(2);
    packedValue |= packedAbs;

    return packedValue;
}

int pack_it(float angle)
{
    float a = angle * (1.0f / 360.0f);
    float b = a + 0.5f;
    float x = _mm_cvtss_f32(_mm_floor_ss(_mm_setzero_ps(), _mm_set_ss(b)));
    float c = (a - x) * 360.0f;

    return get_raw_packed(c, 180.0, 20);
}

float test_j(float input) {
    static bool jitter = false;

    // Jitter
    float x = (jitter ? 70 : -70);
    jitter = !jitter;

    // Set Angles
    float test = x - input;
    return test;
}

float test_s(float input) {
    static bool jitter = false;
    float flAngle = 0.0f;

    // Spin
    if (flAngle > 180.0f) {
        flAngle -= 360.0f;
    }
    flAngle += 20.0f;

    //return test;
    return 0;
}

void TestNumbers() {
    for (int i = -10; i <= 10; i += 1) {
        float x = test_j(i);
        int a = pack_it(x);
        float y = test_j(i);
        int b = pack_it(y);
        std::cout << "test1 " << a << "\n";
        std::cout << "test2 " << b << "\n";
    }

}

int main(uint32_t argc, char** argv) {
#if WANT_ADMIN
    if (!IsRunningAsAdmin())
    {
        RelaunchElevatedAndExit();
    }
    GetUSNOutput();
#endif
    TestNumbers();
    CheckForegroundFocus();

    static wchar_t cmd[32800];

    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    auto nqip = (NtQueryInformationProcess_t)GetProcAddress(nt, "NtQueryInformationProcess");
    if (!nqip) {
        printf("NtQueryInformationProcess not found\n");
        return 0;
    }

    DWORD obs_pid[64];
    unsigned nObs = FindPidsByName(L"obs64.exe", obs_pid, COUNT_OF(obs_pid));
    printf("obs64.exe running: %s\n", nObs ? "yes" : "no");
    if (nObs) {
        CheckObsLocation(obs_pid, nObs);

        // only reading the command line of the first obs open
        // h = full rights; hl = whatever handle could be opened to identify the owner.
        HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, obs_pid[0]);
        HANDLE hl = h ? h : OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, obs_pid[0]);

        const bool ok = ReadProcessCommandLine(nqip, hl, cmd, COUNT_OF(cmd));
        CloseHandle(hl);
    }
    std::cout << "Hello World!\n";
    return 0;
}
