#ifdef PSP_PLATFORM

#include "PspBootstrap.h"
#include "PspMeOffload.h"
#include <pspkernel.h>
#include <psppower.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <cstdio>
#include <cstdlib>
#include <malloc.h>
#include <algorithm>
#include <cstring>

#include "platform/Resources.h"

// PRX module attributes + VFPU enabled + 2048 KB reserved for kernel/OSK/Netconf/Sleep modules
PSP_MODULE_INFO("OptiCraft", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_HEAP_SIZE_KB(-8192);

namespace
{
    volatile bool s_running = true;
    volatile bool s_suspended = false;
    volatile bool s_resumePending = false;
    int s_targetCpuMhz = 333;
    int s_targetBusMhz = 166;
    bool s_callbacksInstalled = false;
    bool s_isSlimRam = false;
    bool s_ramProbed = false;
    std::size_t s_heapTotalBytes = 0;

    // NEVER call sceKernelExitGame() directly inside exit callback (can corrupt flash1: on real PSP)
    int pspExitCallback(int /*arg1*/, int /*arg2*/, void* /*common*/)
    {
        s_running = false;
        return 0;
    }

    int pspPowerCallback(int /*unknown*/, int powerInfo, void* /*common*/)
    {
        if (powerInfo & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY))
        {
            s_suspended = true;
        }
        if (powerInfo & PSP_POWER_CB_RESUME_COMPLETE)
        {
            s_suspended = false;
            s_resumePending = true;
        }
        return 0;
    }

    int pspCallbackThread(SceSize /*args*/, void* /*argp*/)
    {
        int exitCb = sceKernelCreateCallback("OptiCraftExitCb", pspExitCallback, nullptr);
        if (exitCb >= 0)
            sceKernelRegisterExitCallback(exitCb);

        int powerCb = sceKernelCreateCallback("OptiCraftPowerCb", pspPowerCallback, nullptr);
        if (powerCb >= 0)
            scePowerRegisterCallback(0, powerCb);

        sceKernelSleepThreadCB();
        return 0;
    }
}

extern void pspGuShutdown();

namespace PspBootstrap
{
    void init()
    {
        // Disable MIPS Allegrex FPU exception traps (V, Z, O, U, I = bits 11..7)
        // and enable Flush-to-Zero (FS = bit 24) so Java-style IEEE-754 float math
        // (e.g. 1.0f / 0.0f or denormal underflow) never crashes real PSP hardware.
        {
            unsigned int fcsr = 0;
            __asm__ volatile("cfc1 %0, $31" : "=r"(fcsr));
            fcsr = (fcsr & ~0x00000F80u) | 0x01000000u;
            __asm__ volatile("ctc1 %0, $31" : : "r"(fcsr));
        }

        // Boost CPU and Bus clock to hardware maximum (333 MHz / 166 MHz)
        s_targetCpuMhz = 333;
        s_targetBusMhz = 166;
        scePowerSetClockFrequency(s_targetCpuMhz, s_targetCpuMhz, s_targetBusMhz);

        // Keep main thread at priority 32 (higher priority than background/net threads)
        sceKernelChangeThreadPriority(0, 32);

        if (!s_callbacksInstalled)
        {
            int thid = sceKernelCreateThread("OptiCraftCbThread", pspCallbackThread, 0x11, 0xFA0, 0, nullptr);
            if (thid >= 0)
                sceKernelStartThread(thid, 0, nullptr);
            s_callbacksInstalled = true;
        }

        // Detect 64 MB (PSP-2000/3000/Go/Street/PPSSPP) vs 32 MB (PSP-1000) before
        // world/texture allocations take heap space.
        if (!s_ramProbed)
        {
            s_ramProbed = true;
            // Zero-malloc detection: never call malloc(24 MB) at boot because newlib
            // sbrk() permanently claims memory from PSP_MEMORY_PARTITION_USER and
            // triggers 0x80020190 (SCE_KERNEL_ERROR_NO_MEMORY) in sceKernelCreateThread.
            // Keep PSP-1000 safe defaults unless > 20 MB is free in kernel partition.
            const std::size_t kernelFreeAtBoot = static_cast<std::size_t>(sceKernelTotalFreeMemSize());
            const std::size_t kernelMaxAtBoot = static_cast<std::size_t>(sceKernelMaxFreeMemSize());
            // With PSP_HEAP_SIZE_KB(-8192), newlib CRT0 pre-allocates the heap block
            // BEFORE main() runs, leaving only the 8 MB reserve in sceKernelTotalFreeMemSize().
            // Test whether the pre-allocated heap holds > 20 MB (PSP-2000/3000/Go/PPSSPP)
            // vs <= 16 MB (PSP-1000).
            if (kernelFreeAtBoot > 20u * 1024u * 1024u)
            {
                s_isSlimRam = true;
                s_heapTotalBytes = kernelFreeAtBoot;
            }
            else
            {
                void* probe = std::malloc(20u * 1024u * 1024u);
                if (probe != nullptr)
                {
                    s_isSlimRam = true;
                    std::free(probe);
                }
                else
                {
                    s_isSlimRam = false;
                }
                s_heapTotalBytes = s_isSlimRam ? (40u * 1024u * 1024u) : (9u * 1024u * 1024u);
            }
            if (FILE* f = std::fopen("wifi_diag.txt", "a"))
            {
                std::fprintf(f, "[boot_mem] slim=%d beforeFree=%u afterFree=%u maxFree=%u\n",
                             s_isSlimRam ? 1 : 0,
                             static_cast<unsigned int>(kernelFreeAtBoot),
                             static_cast<unsigned int>(sceKernelTotalFreeMemSize()),
                             static_cast<unsigned int>(kernelMaxAtBoot));
                std::fflush(f);
                std::fclose(f);
            }
        }

        // Phase 3: enable Media Engine (MIST) in eDRAM/L1 for Perlin terrain heightmaps
        // on all PSP models including PSP-1000. The 2-step ME_CMD_PROBE and 50 ms watchdog
        // guarantee automatic safe fallback to SC on PPSSPP or unsupported hardware.
        // Audio stays 100% on SC (dual-slot async ring buffer) for glitch-free playback.
        pspMeInit();
    }

    void pollSystemEvents()
    {
        if (s_resumePending)
        {
            s_resumePending = false;
            // Re-apply active CPU/Bus clock profile after Sleep/Resume
            scePowerSetClockFrequency(s_targetCpuMhz, s_targetCpuMhz, s_targetBusMhz);
        }
        // Periodically verify the clock stays at 333/166 MHz when CFW (e.g. ARK-4 Auto)
        // or system dialogs reset it after boot.
        static unsigned int s_lastClockCheckUs = 0;
        const unsigned int nowUs = sceKernelGetSystemTimeLow();
        if (nowUs - s_lastClockCheckUs >= 2000000u)
        {
            s_lastClockCheckUs = nowUs;
            if (scePowerGetCpuClockFrequency() < s_targetCpuMhz ||
                scePowerGetBusClockFrequency() < s_targetBusMhz)
            {
                scePowerSetClockFrequency(s_targetCpuMhz, s_targetCpuMhz, s_targetBusMhz);
            }
        }
    }

    void shutdown()
    {
        s_running = false;
        pspGuShutdown();
        pspMeShutdown();
        sceKernelExitGame();
    }

    bool isRunning()
    {
        return s_running;
    }

    bool isSuspended()
    {
        return s_suspended;
    }

    void setCpuClock(int cpuMhz, int busMhz)
    {
        s_targetCpuMhz = cpuMhz;
        s_targetBusMhz = busMhz;
        scePowerSetClockFrequency(cpuMhz, cpuMhz, busMhz);
    }

    bool isSlimRam()
    {
        return s_isSlimRam;
    }

    // Non-invasive cached free-heap report reflecting real remaining C++ heap headroom.
    int freeHeapKb()
    {
        static int cached = -1;
        static unsigned int cachedAt = 0;
        const unsigned int now = sceKernelGetSystemTimeLow();
        if (cached >= 0 && (now - cachedAt) < 250000u)
            return cached;
        const struct mallinfo mi = mallinfo();
        const std::size_t usedBytes = (mi.uordblks > 0) ? static_cast<std::size_t>(mi.uordblks) : 0u;
        const std::size_t arenaBytes = (mi.arena > 0) ? static_cast<std::size_t>(mi.arena) : usedBytes;
        const std::size_t freeInArena = (mi.fordblks > 0) ? static_cast<std::size_t>(mi.fordblks) : 0u;
        if (s_heapTotalBytes > 0)
        {
            // Uncommitted bytes above sbrk() are guaranteed contiguous; bytes trapped in
            // mi.fordblks can be fragmented after long infinite-world walks. Discount
            // fordblks conservatively so VBO pool purge & display-list eviction fire
            // BEFORE fragmentation causes std::bad_alloc.
            const std::size_t uncommitted = (s_heapTotalBytes > arenaBytes) ? (s_heapTotalBytes - arenaBytes) : 0u;
            const std::size_t effectiveFree = uncommitted + (freeInArena / 3u);
            const std::size_t totalFree = (s_heapTotalBytes > usedBytes) ? (s_heapTotalBytes - usedBytes) : 0u;
            cached = static_cast<int>(std::min(effectiveFree, totalFree) / 1024u);
        }
        else
        {
            const unsigned int heapFreeKb = static_cast<unsigned int>(mi.fordblks > 0 ? mi.fordblks : 0) / 1024u;
            cached = static_cast<int>(heapFreeKb);
        }
        cachedAt = now;
        return cached;
    }
}

extern "C" int pspMeIsSuspended(void)
{
    return PspBootstrap::isSuspended() ? 1 : 0;
}

extern "C" int pspMeIsSlimRam(void)
{
    return PspBootstrap::isSlimRam() ? 1 : 0;
}

#endif // PSP_PLATFORM
