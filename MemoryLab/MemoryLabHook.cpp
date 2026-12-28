#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <Winsock2.h>
#include <Ws2tcpip.h>
#include <cstdint>
#include <cstddef>
#include <climits>
#include <cstring>
#include <stdio.h>
#pragma comment(lib, "Ws2_32.lib")

namespace {
constexpr LONG kSlots = 256;
constexpr DWORD kPayload = 512;
constexpr DWORD kMagic = 0x4D4C4341; // MLCA
constexpr DWORD kVersion = 3;
enum Api : DWORD { ApiSend = 1, ApiSendTo = 2, ApiWSASend = 3, ApiWSASendTo = 4 };

#pragma pack(push, 1)
struct Event {
    volatile LONG Ready;
    DWORD Reserved0;
    ULONGLONG Tick;
    DWORD ApiId;
    DWORD Reserved1;
    ULONGLONG SocketValue;
    ULONGLONG BufferAddress;
    DWORD Requested;
    LONG Result;
    DWORD Captured;
    BYTE Data[kPayload];
    DWORD ReservedTail;
};
struct Shared {
    DWORD Magic;
    DWORD Version;
    volatile LONG Enabled;
    volatile LONG WriteIndex;
    Event Events[kSlots];
};
#pragma pack(pop)
static_assert(sizeof(Event) == 568, "capture event ABI mismatch");
static_assert(offsetof(Shared, Events) == 16, "capture shared ABI mismatch");
static_assert(sizeof(Shared) == 145424, "capture shared ABI size mismatch");
Shared* gShared = nullptr;
decltype(&::send) gSend = nullptr;
decltype(&::sendto) gSendTo = nullptr;
    decltype(&::WSASend) gWSASend = nullptr;
    decltype(&::WSASendTo) gWSASendTo = nullptr;
HANDLE gStop = nullptr;

void Record(DWORD api, SOCKET s, const char* data, int len, int result, int captureOverride = -1, ULONGLONG bufferAddressOverride = 0) {
    Shared* p = gShared;
    if (!p || p->Magic != kMagic || !p->Enabled || !data || len <= 0) return;
    LONG slot = InterlockedIncrement(&p->WriteIndex) - 1;
    Event& e = p->Events[(DWORD)slot % kSlots];
    InterlockedExchange(&e.Ready, 0);
    e.Tick = GetTickCount64();
    e.ApiId = api;
    e.SocketValue = (ULONGLONG)(ULONG_PTR)s;
    e.BufferAddress = bufferAddressOverride ? bufferAddressOverride : (ULONGLONG)(ULONG_PTR)data;
    e.Requested = (DWORD)len;
    e.Result = result;
    int actual = captureOverride >= 0 ? captureOverride : ((result > 0) ? ((result < len) ? result : len) : 0);
    e.Captured = (DWORD)((actual < (int)kPayload) ? actual : kPayload);
    __try { memcpy(e.Data, data, e.Captured); }
    __except (EXCEPTION_EXECUTE_HANDLER) { e.Captured = 0; }
    MemoryBarrier();
    InterlockedExchange(&e.Ready, slot + 1);
}

int WSAAPI HookSend(SOCKET s, const char* b, int n, int f) {
    int r = gSend ? gSend(s, b, n, f) : SOCKET_ERROR;
    Record(ApiSend, s, b, n, r);
    return r;
}
int WSAAPI HookSendTo(SOCKET s, const char* b, int n, int f, const sockaddr* to, int tolen) {
    int r = gSendTo ? gSendTo(s, b, n, f, to, tolen) : SOCKET_ERROR;
    Record(ApiSendTo, s, b, n, r);
    return r;
}

int WSAAPI HookWSASend(SOCKET s, LPWSABUF bufs, DWORD count, LPDWORD sent, DWORD flags, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cb) {
    char snapshot[kPayload]{};
    DWORD total = 0, copied = 0;
    __try {
        for (DWORD i = 0; i < count && copied < kPayload; ++i) {
            DWORD take = bufs[i].len;
            if (take > kPayload - copied) take = kPayload - copied;
            if (take) memcpy(snapshot + copied, bufs[i].buf, take);
            copied += take;
            if (MAXDWORD - total < bufs[i].len) { total = MAXDWORD; break; }
            total += bufs[i].len;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { copied = 0; }
    int r = gWSASend ? gWSASend(s, bufs, count, sent, flags, ov, cb) : SOCKET_ERROR;
    Record(ApiWSASend, s, snapshot, (int)((total > INT_MAX) ? INT_MAX : total), r, (int)copied, (bufs && count) ? (ULONGLONG)(ULONG_PTR)bufs[0].buf : 0);
    return r;
}
int WSAAPI HookWSASendTo(SOCKET s, LPWSABUF bufs, DWORD count, LPDWORD sent, DWORD flags, const sockaddr* to, int tolen, LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cb) {
    char snapshot[kPayload]{};
    DWORD total = 0, copied = 0;
    __try {
        for (DWORD i = 0; i < count && copied < kPayload; ++i) {
            DWORD take = bufs[i].len;
            if (take > kPayload - copied) take = kPayload - copied;
            if (take) memcpy(snapshot + copied, bufs[i].buf, take);
            copied += take;
            if (MAXDWORD - total < bufs[i].len) { total = MAXDWORD; break; }
            total += bufs[i].len;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { copied = 0; }
    int r = gWSASendTo ? gWSASendTo(s, bufs, count, sent, flags, to, tolen, ov, cb) : SOCKET_ERROR;
    Record(ApiWSASendTo, s, snapshot, (int)((total > INT_MAX) ? INT_MAX : total), r, (int)copied, (bufs && count) ? (ULONG_PTR)bufs[0].buf : 0);
    return r;
}

bool PatchModule(HMODULE mod) {
    if (!mod) return false;
    auto base = reinterpret_cast<BYTE*>(mod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;
    auto desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    bool changed = false;
    HMODULE ws2 = GetModuleHandleW(L"ws2_32.dll");
    if (!gSend && ws2) gSend = reinterpret_cast<decltype(gSend)>(GetProcAddress(ws2, "send"));
    if (!gSendTo && ws2) gSendTo = reinterpret_cast<decltype(gSendTo)>(GetProcAddress(ws2, "sendto"));
    if (!gWSASend && ws2) gWSASend = reinterpret_cast<decltype(gWSASend)>(GetProcAddress(ws2, "WSASend"));
    if (!gWSASendTo && ws2) gWSASendTo = reinterpret_cast<decltype(gWSASendTo)>(GetProcAddress(ws2, "WSASendTo"));
    for (; desc->Name; ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll, "ws2_32.dll") != 0) continue;
        auto names = desc->OriginalFirstThunk ? reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk) : nullptr;
        auto funcs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
        for (; funcs->u1.Function; ++funcs) {
            FARPROC replacement = nullptr;
            if (names) {
                if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) { ++names; continue; }
                auto ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
                if (strcmp(reinterpret_cast<char*>(ibn->Name), "send") == 0) replacement = reinterpret_cast<FARPROC>(&HookSend);
                else if (strcmp(reinterpret_cast<char*>(ibn->Name), "sendto") == 0) replacement = reinterpret_cast<FARPROC>(&HookSendTo);
                else if (strcmp(reinterpret_cast<char*>(ibn->Name), "WSASend") == 0) replacement = reinterpret_cast<FARPROC>(&HookWSASend);
                else if (strcmp(reinterpret_cast<char*>(ibn->Name), "WSASendTo") == 0) replacement = reinterpret_cast<FARPROC>(&HookWSASendTo);
                ++names;
            } else {
                FARPROC current = reinterpret_cast<FARPROC>(funcs->u1.Function);
                if (gSend && current == reinterpret_cast<FARPROC>(gSend)) replacement = reinterpret_cast<FARPROC>(&HookSend);
                else if (gSendTo && current == reinterpret_cast<FARPROC>(gSendTo)) replacement = reinterpret_cast<FARPROC>(&HookSendTo);
                else if (gWSASend && current == reinterpret_cast<FARPROC>(gWSASend)) replacement = reinterpret_cast<FARPROC>(&HookWSASend);
                else if (gWSASendTo && current == reinterpret_cast<FARPROC>(gWSASendTo)) replacement = reinterpret_cast<FARPROC>(&HookWSASendTo);
            }
            if (!replacement || reinterpret_cast<FARPROC>(funcs->u1.Function) == replacement) continue;
            DWORD old = 0;
            if (VirtualProtect(&funcs->u1.Function, sizeof(ULONG_PTR), PAGE_READWRITE, &old)) {
                funcs->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
                DWORD ignored = 0;
                VirtualProtect(&funcs->u1.Function, sizeof(ULONG_PTR), old, &ignored);
                changed = true;
            }
        }
    }
    return changed;
}

DWORD WINAPI Worker(void*) {
    wchar_t name[96]{};
    swprintf_s(name, L"Local\\MemoryLabCapture_%lu", GetCurrentProcessId());
    HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!map) return 0;
    gShared = static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!gShared) { CloseHandle(map); return 0; }
    if (gShared->Magic != kMagic || gShared->Version != kVersion) {
        UnmapViewOfFile(gShared); gShared = nullptr; CloseHandle(map); return 0;
    }
    auto stop = gStop;
    while (WaitForSingleObject(stop, 500) == WAIT_TIMEOUT) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
        if (snap != INVALID_HANDLE_VALUE) {
            MODULEENTRY32W me{}; me.dwSize = sizeof(me);
            if (Module32FirstW(snap, &me)) do { PatchModule(me.hModule); } while (Module32NextW(snap, &me));
            CloseHandle(snap);
        }
    }
    UnmapViewOfFile(gShared); gShared = nullptr; CloseHandle(map);
    return 0;
}
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        gStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (gStop) { HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr); if (t) CloseHandle(t); }
    } else if (reason == DLL_PROCESS_DETACH) {
        if (gStop) { SetEvent(gStop); CloseHandle(gStop); gStop = nullptr; }
    }
    return TRUE;
}