/*
 * Win 8.1 compatibility shims for codex.exe.
 * These functions only exist on Windows 10+. Linking these definitions
 * instead of the import-library entries keeps them out of the PE import
 * table, so the exe can start on Windows 8.1. At run time each shim looks
 * the real function up with GetProcAddress and forwards to it when present
 * (Windows 10+); otherwise it returns a "not supported" result.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>

typedef void *HPCON_;

static FARPROC resolve(const char *dll, const char *name) {
    HMODULE m = GetModuleHandleA(dll);
    if (!m) m = LoadLibraryExA(dll, NULL, 0x00000800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    if (!m) m = LoadLibraryA(dll);
    return m ? GetProcAddress(m, name) : NULL;
}

/* kernel32 / ConPTY (Win10 1809+) */
HRESULT WINAPI ResizePseudoConsole(HPCON_ hpc, COORD size) {
    typedef HRESULT (WINAPI *fn_t)(HPCON_, COORD);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("kernel32.dll", "ResizePseudoConsole"); done = 1; }
    return fn ? fn(hpc, size) : E_NOTIMPL;
}

/* kernel32 (Win10) */
HRESULT WINAPI GetDiskSpaceInformationW(LPCWSTR root, void *info) {
    typedef HRESULT (WINAPI *fn_t)(LPCWSTR, void *);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("kernel32.dll", "GetDiskSpaceInformationW"); done = 1; }
    if (fn) return fn(root, info);
    /* Windows 8.1: build DISK_SPACE_INFORMATION from GetDiskFreeSpace(Ex)W */
    struct dsi {
        ULONGLONG ActualTotalAllocationUnits, ActualAvailableAllocationUnits, ActualPoolUnusedAllocationUnits,
            CallerTotalAllocationUnits, CallerAvailableAllocationUnits, CallerPoolUnusedAllocationUnits,
            UsedAllocationUnits, TotalReservedAllocationUnits, VolumeStorageReserveAllocationUnits,
            AvailableCommittedAllocationUnits, PoolAvailableAllocationUnits;
        DWORD SectorsPerAllocationUnit, BytesPerSector;
    } *d = (struct dsi *)info;
    if (!d) return E_INVALIDARG;
    DWORD spc = 0, bps = 0, freec = 0, totc = 0;
    ULARGE_INTEGER avail, total, totfree;
    if (!GetDiskFreeSpaceW(root, &spc, &bps, &freec, &totc)) return HRESULT_FROM_WIN32(GetLastError());
    if (!GetDiskFreeSpaceExW(root, &avail, &total, &totfree)) return HRESULT_FROM_WIN32(GetLastError());
    ULONGLONG unit = (ULONGLONG)spc * bps;
    if (!unit) unit = 4096;
    memset(d, 0, sizeof(*d));
    d->ActualTotalAllocationUnits = total.QuadPart / unit;
    d->ActualAvailableAllocationUnits = totfree.QuadPart / unit;
    d->CallerTotalAllocationUnits = total.QuadPart / unit;
    d->CallerAvailableAllocationUnits = avail.QuadPart / unit;
    d->UsedAllocationUnits = (total.QuadPart - totfree.QuadPart) / unit;
    d->SectorsPerAllocationUnit = spc;
    d->BytesPerSector = bps;
    return S_OK;
}

/* kernel32 (Win10 for desktop apps) -> fall back to the classic APIs */
HANDLE WINAPI CreateFileMappingFromApp(HANDLE hFile, LPSECURITY_ATTRIBUTES sa,
                                       ULONG prot, ULONG64 maxSize, LPCWSTR name) {
    typedef HANDLE (WINAPI *fn_t)(HANDLE, LPSECURITY_ATTRIBUTES, ULONG, ULONG64, LPCWSTR);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("kernel32.dll", "CreateFileMappingFromApp"); done = 1; }
    if (fn) return fn(hFile, sa, prot, maxSize, name);
    return CreateFileMappingW(hFile, sa, prot, (DWORD)(maxSize >> 32), (DWORD)maxSize, name);
}

PVOID WINAPI MapViewOfFileFromApp(HANDLE h, ULONG access, ULONG64 offset, SIZE_T n) {
    typedef PVOID (WINAPI *fn_t)(HANDLE, ULONG, ULONG64, SIZE_T);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("kernel32.dll", "MapViewOfFileFromApp"); done = 1; }
    if (fn) return fn(h, access, offset, n);
    return MapViewOfFile(h, access, (DWORD)(offset >> 32), (DWORD)offset, n);
}

/* api-ms-win-core-apiquery-l2-1-0 (Win10) */
BOOL WINAPI IsApiSetImplemented(PCSTR contract) {
    typedef BOOL (WINAPI *fn_t)(PCSTR);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("api-ms-win-core-apiquery-l2-1-0.dll", "IsApiSetImplemented"); done = 1; }
    if (fn) return fn(contract);
    /* Windows 8.1: an API set is implemented if the loader can resolve it */
    if (!contract) return FALSE;
    HMODULE m = GetModuleHandleA(contract);
    if (m) return TRUE;
    m = LoadLibraryExA(contract, NULL, 0x00000800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    if (!m) return FALSE;
    FreeLibrary(m);
    return TRUE;
}

/* api-ms-win-core-handle-l1-1-0 (Win10) */
BOOL WINAPI CompareObjectHandles(HANDLE a, HANDLE b) {
    typedef BOOL (WINAPI *fn_t)(HANDLE, HANDLE);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("kernelbase.dll", "CompareObjectHandles"); done = 1; }
    if (fn) return fn(a, b);
    if (a == b) return TRUE;
    /* Windows 8.1: same file object <=> same volume serial + file index */
    BY_HANDLE_FILE_INFORMATION fa, fb;
    if (GetFileType(a) == FILE_TYPE_DISK && GetFileType(b) == FILE_TYPE_DISK &&
        GetFileInformationByHandle(a, &fa) && GetFileInformationByHandle(b, &fb))
        return fa.dwVolumeSerialNumber == fb.dwVolumeSerialNumber &&
               fa.nFileIndexHigh == fb.nFileIndexHigh && fa.nFileIndexLow == fb.nFileIndexLow;
    /* other kernel objects: compare the object address from NtQuerySystemInformation is
       too heavy; fall back to "different" (conservative) */
    return FALSE;
}


/* Windows 8.1 implementation of DeriveCapabilitySidsFromName:
 * hash = SHA-256(UTF-16LE(uppercase(name)))
 * capability SID = S-1-15-3-1024-<8 hash dwords>
 * group SID      = S-1-5-32-<8 hash dwords>                              */
static PSID w81_make_sid(BYTE auth5, DWORD first, const DWORD *h) {
    SID_IDENTIFIER_AUTHORITY ia = {{0, 0, 0, 0, 0, auth5}};
    DWORD len = GetSidLengthRequired(9);
    PSID sid = LocalAlloc(LPTR, len);
    if (!sid) return NULL;
    if (!InitializeSid(sid, &ia, 9)) { LocalFree(sid); return NULL; }
    *GetSidSubAuthority(sid, 0) = first;
    for (int i = 0; i < 8; i++) *GetSidSubAuthority(sid, i + 1) = h[i];
    return sid;
}

static BOOL w81_derive_capability_sids(LPCWSTR name, PSID **groupSids, DWORD *groupCount,
                                       PSID **sids, DWORD *count) {
    typedef LONG (WINAPI *open_t)(void **, LPCWSTR, LPCWSTR, ULONG);
    typedef LONG (WINAPI *hash_t)(void *, PUCHAR, ULONG, PUCHAR, ULONG);
    typedef LONG (WINAPI *close_t)(void *, ULONG);
    if (!name || !groupSids || !groupCount || !sids || !count) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    open_t bopen = (open_t)resolve("bcrypt.dll", "BCryptOpenAlgorithmProvider");
    hash_t bhash = (hash_t)resolve("bcrypt.dll", "BCryptHash");
    close_t bclose = (close_t)resolve("bcrypt.dll", "BCryptCloseAlgorithmProvider");
    int n = lstrlenW(name);
    WCHAR *up = (WCHAR *)LocalAlloc(LPTR, (n + 1) * sizeof(WCHAR));
    if (!up) return FALSE;
    if (n) LCMapStringW(0x007F /* LOCALE_INVARIANT */, LCMAP_UPPERCASE, name, n, up, n);
    DWORD h[8];
    void *alg = NULL;
    BOOL ok = FALSE;
    if (bopen && bhash && bclose && bopen(&alg, L"SHA256", NULL, 0) == 0) {
        /* BCryptHash is Windows 10+; fall back to the classic hash object API */
        typedef LONG (WINAPI *create_t)(void *, void **, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
        typedef LONG (WINAPI *data_t)(void *, PUCHAR, ULONG, ULONG);
        typedef LONG (WINAPI *fin_t)(void *, PUCHAR, ULONG, ULONG);
        typedef LONG (WINAPI *destroy_t)(void *);
        create_t bcreate = (create_t)resolve("bcrypt.dll", "BCryptCreateHash");
        data_t bdata = (data_t)resolve("bcrypt.dll", "BCryptHashData");
        fin_t bfin = (fin_t)resolve("bcrypt.dll", "BCryptFinishHash");
        destroy_t bdestroy = (destroy_t)resolve("bcrypt.dll", "BCryptDestroyHash");
        void *hh = NULL;
        if (bcreate && bdata && bfin && bdestroy && bcreate(alg, &hh, NULL, 0, NULL, 0, 0) == 0) {
            ok = bdata(hh, (PUCHAR)up, n * sizeof(WCHAR), 0) == 0 && bfin(hh, (PUCHAR)h, 32, 0) == 0;
            bdestroy(hh);
        }
        bclose(alg, 0);
    } else if (bopen && bclose) {
        (void)bhash;
    }
    LocalFree(up);
    if (!ok) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
    PSID *g = (PSID *)LocalAlloc(LPTR, sizeof(PSID));
    PSID *c = (PSID *)LocalAlloc(LPTR, sizeof(PSID));
    PSID gs = w81_make_sid(5, 32, h), cs = NULL;

    {
        /* capability SID has sub-authorities 3,1024,h0..h7 = 10; build explicitly */
        SID_IDENTIFIER_AUTHORITY ia = {{0, 0, 0, 0, 0, 15}};
        DWORD len = GetSidLengthRequired(10);
        cs = LocalAlloc(LPTR, len);
        if (cs && InitializeSid(cs, &ia, 10)) {
            *GetSidSubAuthority(cs, 0) = 3;
            *GetSidSubAuthority(cs, 1) = 1024;
            for (int i = 0; i < 8; i++) *GetSidSubAuthority(cs, i + 2) = h[i];
        } else if (cs) { LocalFree(cs); cs = NULL; }
    }
    if (!g || !c || !gs || !cs) {
        if (g) LocalFree(g); if (c) LocalFree(c); if (gs) LocalFree(gs); if (cs) LocalFree(cs);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    g[0] = gs; c[0] = cs;
    *groupSids = g; *groupCount = 1; *sids = c; *count = 1;
    return TRUE;
}

/* api-ms-win-security-base-l1-2-2 (Win10) */
BOOL WINAPI DeriveCapabilitySidsFromName(LPCWSTR name, PSID **groupSids, DWORD *groupCount,
                                         PSID **sids, DWORD *count) {
    typedef BOOL (WINAPI *fn_t)(LPCWSTR, PSID **, DWORD *, PSID **, DWORD *);
    static fn_t fn; static int done;
    if (!done) { fn = (fn_t)resolve("kernelbase.dll", "DeriveCapabilitySidsFromName"); done = 1; }
    if (fn) return fn(name, groupSids, groupCount, sids, count);
    return w81_derive_capability_sids(name, groupSids, groupCount, sids, count);
}

/* ------------------------------------------------------------------
 * win81 fix 3: legacy console compatibility + self-locating errors.
 *
 * win81_console_compat_init(simulate, cb) is called first thing in main().
 *  - Probes (with the real API) whether the console accepts
 *    ENABLE_VIRTUAL_TERMINAL_PROCESSING. If it does (Windows 10+) and no
 *    simulation/debug is requested, nothing is changed and 0 is returned.
 *  - Otherwise patches this exe's import table:
 *      SetConsoleMode: on ERROR_INVALID_PARAMETER (87) retry with only the
 *        flags Windows 8.1 knows (input 0x1FF, output 0x3) -> success.
 *      GetLastError: when it returns 87, report it (with the caller's
 *        backtrace, captured by the Rust callback) so any remaining
 *        "os error 87" can be located from the log file.
 *  - simulate=1: emulate an 8.1 console on Win10/Wine (VT bits rejected
 *    with 87, hidden from GetConsoleMode). simulate=2: same, but without
 *    the SetConsoleMode retry (reproduces the original failure).
 * ------------------------------------------------------------------ */
typedef void (*win81_report_cb)(const char *what, unsigned long a, unsigned long b);
typedef BOOL (WINAPI *SetConsoleMode_t)(HANDLE, DWORD);
typedef BOOL (WINAPI *GetConsoleMode_t)(HANDLE, LPDWORD);
typedef DWORD (WINAPI *GetLastError_t)(void);

static SetConsoleMode_t real_SetConsoleMode;
static GetConsoleMode_t real_GetConsoleMode;
static GetLastError_t real_GetLastError;
static win81_report_cb g_cb;
static int g_simulate;
static int g_compat;
static volatile LONG g_reports;
static DWORD g_tls = TLS_OUT_OF_INDEXES;
#define IN_REPORT() (g_tls != TLS_OUT_OF_INDEXES && TlsGetValue(g_tls) != NULL)
#define SET_IN_REPORT(v) do { if (g_tls != TLS_OUT_OF_INDEXES) TlsSetValue(g_tls, (LPVOID)(v)); } while (0)

#define W81_INPUT_VALID  0x1FFu
#define W81_OUTPUT_VALID 0x3u

static int is_output_handle(HANDLE h) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    return GetConsoleScreenBufferInfo(h, &info) != 0;
}

static void report(const char *what, unsigned long a, unsigned long b) {
    if (!g_cb || g_tls == TLS_OUT_OF_INDEXES || IN_REPORT()) return;
    if (InterlockedIncrement(&g_reports) > 2000) return;
    DWORD saved = real_GetLastError ? real_GetLastError() : 0;
    SET_IN_REPORT(1);
    g_cb(what, a, b);
    SET_IN_REPORT(0);
    SetLastError(saved);
}

static BOOL sim_set(HANDLE h, DWORD mode) {
    if (g_simulate) {
        DWORD valid = is_output_handle(h) ? W81_OUTPUT_VALID : W81_INPUT_VALID;
        if (mode & ~valid) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    }
    return real_SetConsoleMode(h, mode);
}

static BOOL WINAPI hook_SetConsoleMode(HANDLE h, DWORD mode) {
    if (sim_set(h, mode)) return TRUE;
    DWORD err = real_GetLastError();
    if (err != ERROR_INVALID_PARAMETER || !g_compat) { SetLastError(err); return FALSE; }
    DWORD valid = is_output_handle(h) ? W81_OUTPUT_VALID : W81_INPUT_VALID;
    DWORD reduced = mode & valid;
    if (reduced != mode && sim_set(h, reduced)) {
        report("SetConsoleMode: dropped flags unsupported on this Windows", mode, reduced);
        return TRUE;
    }
    report("SetConsoleMode: failed even with legacy flags", mode, reduced);
    SetLastError(err);
    return FALSE;
}

static BOOL WINAPI hook_GetConsoleMode(HANDLE h, LPDWORD mode) {
    BOOL ok = real_GetConsoleMode(h, mode);
    if (ok && g_simulate && mode) {
        *mode &= is_output_handle(h) ? W81_OUTPUT_VALID : (W81_INPUT_VALID | 0x80u);
    }
    return ok;
}

static DWORD g_trace[8] = {ERROR_INVALID_PARAMETER};
static int g_ntrace = 1;
static DWORD WINAPI hook_GetLastError(void) {
    DWORD e = real_GetLastError();
    for (int k = 0; k < g_ntrace; k++) {
        if (e == g_trace[k] && e) {
            if (!IN_REPORT()) report("GetLastError returned traced error code", e, 0);
            SetLastError(e);
            break;
        }
    }
    return e;
}

static int patch_iat(const char *name, void *hook) {
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int patched = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA *names = (IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA *funcs = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, funcs++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (lstrcmpA((const char *)ibn->Name, name) != 0) continue;
            DWORD old;
            if (VirtualProtect(&funcs->u1.Function, sizeof(void *), PAGE_READWRITE, &old)) {
                funcs->u1.Function = (ULONG_PTR)hook;
                VirtualProtect(&funcs->u1.Function, sizeof(void *), old, &old);
                patched++;
            }
        }
    }
    return patched;
}

/* returns: bit0 = legacy console (or simulated), bit1 = hooks installed */
int win81_console_compat_init(int simulate, int debug, win81_report_cb cb) {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    real_SetConsoleMode = (SetConsoleMode_t)GetProcAddress(k32, "SetConsoleMode");
    real_GetConsoleMode = (GetConsoleMode_t)GetProcAddress(k32, "GetConsoleMode");
    real_GetLastError = (GetLastError_t)GetProcAddress(k32, "GetLastError");
    if (!real_SetConsoleMode || !real_GetConsoleMode || !real_GetLastError) return 0;

    int legacy = 0;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (out && out != INVALID_HANDLE_VALUE && real_GetConsoleMode(out, &mode)) {
        if (!(mode & 0x4) ) {
            /* win81 fix 4: also read the mode back; only a console that really
               keeps the VT bit counts as able to process ANSI itself */
            DWORD back = 0;
            if (real_SetConsoleMode(out, mode | 0x4)) {
                if (!real_GetConsoleMode(out, &back) || !(back & 0x4)) legacy = 1;
                real_SetConsoleMode(out, mode);
            } else legacy = 1;
        }
    }
    if (simulate) legacy = 1;
    if (!legacy && !debug) return 0;

    g_simulate = simulate ? 1 : 0;
    g_compat = (simulate == 2) ? 0 : 1;
    g_tls = TlsAlloc();
    g_cb = cb;
    patch_iat("SetConsoleMode", (void *)hook_SetConsoleMode);
    patch_iat("GetConsoleMode", (void *)hook_GetConsoleMode);
    {
        /* CODEX_WIN81_TRACE_ERR=87,33 : Win32 error codes to log with a backtrace */
        char v[128];
        DWORD n = GetEnvironmentVariableA("CODEX_WIN81_TRACE_ERR", v, sizeof v);
        if (n > 0 && n < sizeof v) {
            g_ntrace = 0;
            char *p = v;
            while (*p && g_ntrace < 8) {
                DWORD x = 0;
                while (*p >= '0' && *p <= '9') x = x * 10 + (DWORD)(*p++ - '0');
                if (x) g_trace[g_ntrace++] = x;
                while (*p && (*p < '0' || *p > '9')) p++;
            }
        }
    }
    patch_iat("GetLastError", (void *)hook_GetLastError);
    return (legacy ? 1 : 0) | 2;
}

#include "win81_vt.c"
