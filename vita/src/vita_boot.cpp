// Vita process bring-up for ReiPan.
//
// ReiPan's own main() (system/os/system.c) is kept; this file only supplies
// what has to be in place before it runs -- heap size, data/user folders --
// and the "where are the game files" step that the desktop build does with
// an RmlUi dialog.

#include <psp2/kernel/clib.h>
#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/power.h>
#include <psp2/apputil.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "reipan/io/reipan_paths.h"

// newlib heap: the emulated EE RAM alone is an 81 MB calloc().  Whatever is
// left after this goes to vitaGL for textures and vertex data.
extern "C" {
int _newlib_heap_size_user = 200 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 1 * 1024 * 1024;
}

#define VITA_ROOT      "ux0:data/zero3chs/"
#define VITA_DATA_DIR  VITA_ROOT "binary/"

static int FileExists(const char *path)
{
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
}

// What the SLPS_255.44 Chinese mount (reipan_slps_data.cpp) insists on.
struct ExpectedFile
{
    const char *name;
    long long size;
};
static const ExpectedFile kExpected[] = {
    {"IMG_BD.BIN", 2731259904LL},   // includes the resources the patch appends
    {"ZERO3.FHD", 276590LL},
    {"SLPS_255.44", 2576344LL},
};

// Writes ux0:data/zero3chs/vita_files.txt: every entry in binary/ with its
// size, then the three files the Chinese data check needs and whether their
// sizes match.  Plain sceIo so it works before anything else is up.
static void WriteDataReport(void)
{
    SceUID out = sceIoOpen(VITA_ROOT "vita_files.txt",
                           SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (out < 0)
    {
        return;
    }
    char line[512];
    int n = snprintf(line, sizeof(line), "contents of %s\n", VITA_DATA_DIR);
    sceIoWrite(out, line, n);

    SceUID dir = sceIoDopen(VITA_DATA_DIR);
    if (dir < 0)
    {
        n = snprintf(line, sizeof(line), "  (cannot open: 0x%08x)\n", (unsigned)dir);
        sceIoWrite(out, line, n);
    }
    else
    {
        SceIoDirent ent;
        memset(&ent, 0, sizeof(ent));
        while (sceIoDread(dir, &ent) > 0)
        {
            n = snprintf(line, sizeof(line), "  %-40s %s %lld\n", ent.d_name,
                         SCE_S_ISDIR(ent.d_stat.st_mode) ? "<dir>" : "     ",
                         (long long)ent.d_stat.st_size);
            sceIoWrite(out, line, n);
            memset(&ent, 0, sizeof(ent));
        }
        sceIoDclose(dir);
    }

    n = snprintf(line, sizeof(line), "\nchecks for the extracted-files route:\n");
    sceIoWrite(out, line, n);
    for (const ExpectedFile &f : kExpected)
    {
        char path[256];
        snprintf(path, sizeof(path), VITA_DATA_DIR "%s", f.name);
        SceIoStat st;
        if (sceIoGetstat(path, &st) < 0)
        {
            n = snprintf(line, sizeof(line), "  %-12s MISSING\n", f.name);
        }
        else
        {
            const long long size = (long long)st.st_size;
            n = snprintf(line, sizeof(line), "  %-12s %lld bytes, expected %lld -> %s\n",
                         f.name, size, f.size,
                         size == f.size ? "OK"
                         : (size < f.size ? "TOO SHORT (truncated extraction?)" : "WRONG SIZE"));
        }
        sceIoWrite(out, line, n);
    }
    n = snprintf(line, sizeof(line),
                 "\nAn .iso in the same folder is used instead when these do not match.\n");
    sceIoWrite(out, line, n);
    sceIoClose(out);
}

// Runs before main(): ReiPan reads these with getenv() the first time it
// resolves a path.
__attribute__((constructor)) static void VitaEarlyInit(void)
{
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceIoMkdir(VITA_ROOT, 0777);
    WriteDataReport();
    setenv("REIPAN_USER_DIR", VITA_ROOT, 1);
    setenv("REIPAN_DATA_DIR", VITA_DATA_DIR, 1);
    // One thread is simpler on the Vita: there is no window to keep pumping,
    // and vitaGL is brought up and used from the same thread.
    setenv("REIPAN_SINGLE_THREAD", "1", 1);
    // GS image transfers are queued and written lazily now (reipan_gs.cpp),
    // so few are swizzled at all; the worker pool's hand-offs stalled the
    // frame for up to 850 ms, so they run inline.
    setenv("REIPAN_GS_UPLOAD_THREADS", "0", 1);
    // Debug: a REIPAN_WARP spec (e.g. "chapter=1") in warp.txt starts a new
    // game there, as the desktop's --warp does.  Leave the file absent for
    // normal play.
    if (FILE *f = fopen(VITA_ROOT "warp.txt", "r"))
    {
        char spec[256] = {};
        if (fgets(spec, sizeof(spec) - 1, f) != nullptr)
        {
            spec[strcspn(spec, "\r\n")] = 0;
            if (spec[0] != 0)
                setenv("REIPAN_WARP", spec, 1);
        }
        fclose(f);
    }
}

// Note: vitasdk's pthread layer (and so std::mutex/std::condition_variable)
// is not safe on SDL_CreateThread() threads -- waits there crashed twice.
// Code that sleeps on another thread uses SDL's primitives on the Vita.

// Pins the calling thread to one user core (0-3).  Core 3 needs CapUnlocker;
// without it the call fails and the thread keeps its default affinity.
extern "C" int VitaPinCurrentThread(int core)
{
    if (core < 0 || core > 3)
    {
        return -1;
    }
    const int rc = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(),
                                                        0x10000 << core);
    sceClibPrintf("ReiPan Vita: thread %08x -> core %d: %08x\n",
                  (unsigned)sceKernelGetThreadId(), core, (unsigned)rc);
    return rc;
}

// Keeps the calling thread off core 0, which belongs to the game thread.
// Threads made with the default affinity (the IOP's, the voice mixer at high
// priority, the EE's, vblank) could be put there and pre-empt it.  They go
// to core 3 or core 1, whichever is free -- core 1 holds only the light GL
// thread -- or to cores 1 and 2 where the console keeps core 3 to itself.
extern "C" void ReiPan_VitaBackgroundThread(const char *what)
{
    static const int kWithCore3 = SCE_KERNEL_CPU_MASK_SYSTEM | SCE_KERNEL_CPU_MASK_USER_1;
    static const int kWithout = SCE_KERNEL_CPU_MASK_USER_1 | SCE_KERNEL_CPU_MASK_USER_2;
    static int s_mask = 0;   // decided by the first caller
    const SceUID self = sceKernelGetThreadId();
    int mask = s_mask;
    int rc;
    if (mask == 0)
    {
        rc = sceKernelChangeThreadCpuAffinityMask(self, kWithCore3);
        mask = rc >= 0 ? kWithCore3 : kWithout;
        if (rc < 0)
            rc = sceKernelChangeThreadCpuAffinityMask(self, kWithout);
        s_mask = mask;
    }
    else
    {
        rc = sceKernelChangeThreadCpuAffinityMask(self, mask);
    }
    sceClibPrintf("ReiPan Vita: %s thread %08x -> mask %08x: %08x\n",
                  what != nullptr ? what : "background", (unsigned)self, (unsigned)mask,
                  (unsigned)rc);
}

// Desktop: an RmlUi screen that asks for the ISO until it is found.
// Vita: the files must already be in ux0:data/zero3chs/binary/.  Either the
// extracted disc (IMG_BD.BIN + ZERO3.FHD ...) or a single .iso works.
extern "C" int ReiPan_RmlGameFilesTick(void)
{
    if (ReiPan_PathHasGameFiles())
    {
        return 0;
    }

    static const char *const kIsoNames[] = {
        VITA_DATA_DIR "zero3.iso",
        VITA_DATA_DIR "ZERO3.iso",
        VITA_DATA_DIR "game.iso",
        VITA_ROOT "zero3.iso",
    };
    for (const char *iso : kIsoNames)
    {
        if (FileExists(iso) && ReiPan_PathUseGameFile(iso) == REIPAN_GAMEFILE_OK)
        {
            return 0;
        }
    }

    sceClibPrintf("ReiPan Vita: game files not found.\n"
                  "Put the extracted SLPS-25544 CHS disc (IMG_BD.BIN, ZERO3.FHD, ...)\n"
                  "or the ISO itself in " VITA_DATA_DIR "\n");
    // Nothing else can run without the data; leave instead of spinning.
    exit(1);
    return 0;
}

extern "C" int ReiPan_RmlGameFilesAsking(void)
{
    return 0;
}
