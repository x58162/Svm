#pragma once
#include <Windows.h>
#include <cstdint>
#include <cstddef>

constexpr DWORD MLCAP_MAGIC = 0x4D4C4341;
constexpr DWORD MLCAP_VERSION = 3;
constexpr LONG MLCAP_SLOTS = 256;
constexpr DWORD MLCAP_PAYLOAD = 512;

// Fixed cross-bitness ABI: explicit padding keeps every 64-bit field aligned
// and every event the same size in x86 and x64 builds.
#pragma pack(push, 1)
struct MLCAP_EVENT {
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
    BYTE Data[MLCAP_PAYLOAD];
    DWORD ReservedTail;
};
struct MLCAP_SHARED {
    DWORD Magic;
    DWORD Version;
    volatile LONG Enabled;
    volatile LONG WriteIndex;
    MLCAP_EVENT Events[MLCAP_SLOTS];
};
#pragma pack(pop)

static_assert(sizeof(MLCAP_EVENT) == 568, "MLCAP_EVENT ABI size mismatch");
static_assert(offsetof(MLCAP_SHARED, Events) == 16, "MLCAP_SHARED ABI offset mismatch");
static_assert(sizeof(MLCAP_SHARED) == 145424, "MLCAP_SHARED ABI size mismatch");
