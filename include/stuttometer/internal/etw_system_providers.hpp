#pragma once

#include <cstdint>

namespace stuttometer::etw_sys {

// Pure-C++ mirror of Win32 GUID (zero <windows.h> / <guiddef.h> dependency).
struct RawGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t  data4[8];
};

// Windows 11 (build >= 20348) System Provider GUIDs transcribed from Windows SDK evntrace.h.
// Compile-time static_assert parity checks live in src/etw_session.cpp.

// SystemSchedulerProviderGuid {599a2a76-4d91-4910-9ac7-7d33f2e97a6c}
inline constexpr RawGuid SYSTEM_SCHEDULER_PROVIDER_GUID = {
    0x599a2a76, 0x4d91, 0x4910, { 0x9a, 0xc7, 0x7d, 0x33, 0xf2, 0xe9, 0x7a, 0x6c }
};

// SystemProfileProviderGuid {bfeb0324-1cee-496f-a409-2ac2b48a6322}
inline constexpr RawGuid SYSTEM_PROFILE_PROVIDER_GUID = {
    0xbfeb0324, 0x1cee, 0x496f, { 0xa4, 0x09, 0x2a, 0xc2, 0xb4, 0x8a, 0x63, 0x22 }
};

// SystemIoProviderGuid {3d5c43e3-0f1c-4202-b817-174c0070dc79}
inline constexpr RawGuid SYSTEM_IO_PROVIDER_GUID = {
    0x3d5c43e3, 0x0f1c, 0x4202, { 0xb8, 0x17, 0x17, 0x4c, 0x00, 0x70, 0xdc, 0x79 }
};

// SystemMemoryProviderGuid {82958ca9-b6cd-47f8-a3a8-03ae85a4bc24}
inline constexpr RawGuid SYSTEM_MEMORY_PROVIDER_GUID = {
    0x82958ca9, 0xb6cd, 0x47f8, { 0xa3, 0xa8, 0x03, 0xae, 0x85, 0xa4, 0xbc, 0x24 }
};

// SystemProcessProviderGuid {151f55dc-467d-471f-83b5-5f889d46ff66}
inline constexpr RawGuid SYSTEM_PROCESS_PROVIDER_GUID = {
    0x151f55dc, 0x467d, 0x471f, { 0x83, 0xb5, 0x5f, 0x88, 0x9d, 0x46, 0xff, 0x66 }
};

// SystemInterruptProviderGuid {d4bbee17-b545-4888-858b-744169015b25}
inline constexpr RawGuid SYSTEM_INTERRUPT_PROVIDER_GUID = {
    0xd4bbee17, 0xb545, 0x4888, { 0x85, 0x8b, 0x74, 0x41, 0x69, 0x01, 0x5b, 0x25 }
};

// Exact SDK SYSTEM_*_KW_* keyword bitmasks transcribed from Windows SDK evntrace.h.
inline constexpr uint64_t KW_INTERRUPT_GENERAL      = 0x0000000000000001ULL;
inline constexpr uint64_t KW_INTERRUPT_DPC          = 0x0000000000000004ULL;
inline constexpr uint64_t KW_IO_DISK                = 0x0000000000000001ULL;
inline constexpr uint64_t KW_IO_DISK_INIT           = 0x0000000000000002ULL;
inline constexpr uint64_t KW_MEMORY_HARD_FAULTS     = 0x0000000000000002ULL;
inline constexpr uint64_t KW_MEMORY_VIRTUAL_ALLOC   = 0x0000000000000400ULL;
inline constexpr uint64_t KW_PROCESS_THREAD         = 0x0000000000000800ULL;
inline constexpr uint64_t KW_SCHEDULER_CSWITCH      = 0x0000000000000200ULL;
inline constexpr uint64_t KW_PROFILE_GENERAL        = 0x0000000000000001ULL;

} // namespace stuttometer::etw_sys
