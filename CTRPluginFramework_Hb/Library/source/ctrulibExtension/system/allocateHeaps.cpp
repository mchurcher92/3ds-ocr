#include <3ds.h>
#include "csvc.h"
#include "CTRPluginFramework/System/FwkSettings.hpp"
#include "CTRPluginFrameworkImpl/System/ProcessImpl.hpp"

namespace CTRPluginFramework
{
    extern "C" char *fake_heap_start;
    extern "C" char *fake_heap_end;

    extern "C" u32 __ctru_heap;
    extern "C" u32 __ctru_heap_size;

    static void Fail(u32 res)
    {
        *(u32 *)0xDEADC0DE = res;
        for(;;);
    }

    struct ScreensFramebuffers
    {
        u8  topFramebuffer0[400 * 240 * 2];
        u8  topFramebuffer1[400 * 240 * 2];
        u8  bottomFramebuffer0[320 * 240 * 2];
        u8  bottomFramebuffer1[320 * 240 * 2];
    } PACKED;

    // Heap layout
    /*
    ** ScreensFramebuffer
    ** Newlib heap
    ** hook page
    ** ar shared page
    */
    extern "C" void   __system_allocateHeaps(void);
    void __system_allocateHeaps(void)
    {
        u32 fbSize = (sizeof(ScreensFramebuffers) + 0x1000) & ~0xFFF;

        // Heap params
        __ctru_heap = FwkSettings::Header->heapVA + fbSize;
        __ctru_heap_size = FwkSettings::Header->heapSize - 0x2000 - fbSize;

        // Set up mappable heap
        mappableInit(0x11000000, 0x14000000);

        // Map Hook memory + shared page
        Result res = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, 0x1E80000, CUR_PROCESS_HANDLE, __ctru_heap + __ctru_heap_size, 0x2000, static_cast<MapExFlags>(0));

        if (R_FAILED(res))
            Fail(res);

        // Set up newlib heap
        fake_heap_start = reinterpret_cast<char*>(__ctru_heap);
        fake_heap_end = fake_heap_start + __ctru_heap_size;

        // On 2MiB Universal builds (__ctru_heap_size < 1 MiB), expand newlib heap in SYSTEM RAM
        // (skip O3DS Mode3 extended-memory games where SYSTEM RAM is tight).
        if (__ctru_heap_size < 0x100000)
        {
            const u8 appMemType = *(const volatile u8 *)0x1FF80030;
            // Expand only on New 3DS (appMemType >= 6) so Old 3DS keeps its full RESLIMIT_COMMIT.
            if (appMemType >= 6)
            {
                static const u32 kExtSizes[] = { 0x200000, 0x180000, 0x100000 };
                for (u32 extSize : kExtSizes)
                {
                    u32 extHeap = 0;
                    if (R_SUCCEEDED(svcControlMemoryUnsafe(&extHeap, 0x07D00000, extSize,
                            (MemOp)(MEMOP_REGION_SYSTEM | MEMOP_ALLOC),
                            (MemPerm)(MEMPERM_READ | MEMPERM_WRITE))) && extHeap != 0)
                    {
                        fake_heap_start = reinterpret_cast<char*>(extHeap);
                        fake_heap_end = fake_heap_start + extSize;
                        break;
                    }
                }
            }
        }
    }
}
