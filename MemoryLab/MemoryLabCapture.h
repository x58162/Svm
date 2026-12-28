#pragma once
#include <Windows.h>
#include <cstdint>

constexpr DWORD MLCAP_MAGIC = 0x4D4C4341;
constexpr LONG MLCAP_SLOTS = 256;
constexpr DWORD MLCAP_PAYLOAD = 512;

 #pragma pack(push, 8)
struct MLCAP_EVENT {
    volatile LONG Ready;
    ULONGLONG Tick;
    DWORD ApiId;
    ULONGLONG SocketValue;
    ULONGLONG BufferAddress;
    DWORD Requested;
    LONG Result;
    DWORD Captured;
    BYTE Data[MLCAP_PAYLOAD];
};
struct MLCAP_SHARED {
    DWORD Magic;
    DWORD Version;
    volatile LONG Enabled;
    volatile LONG WriteIndex;
    MLCAP_EVENT Events[MLCAP_SLOTS];
};
#pragma pack(pop)