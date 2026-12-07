/* ==========================================================================
 *  graphics/graph2d/font.c
 *
 *  FF3-only (see font.h): the font texture packs. Boot phases 1 (Boot_Load)
 *  and PadCheck request the loads; the packs stay resident at their fixed
 *  EE addresses, and the text drawing paths send them to VRAM each time
 *  they need them (other 2D code reuses the same texture pages).
 * ======================================================================== */
#include "graphics/graph2d/font.h"

#include "graphics/graph2d/tim2.h"      // PK4SendVram
#include "reipan/gs/reipan_gs_c.h"      // PC: ReiPan_GsCachedSendBegin / End
#include "reipan/reipan_memory.h"       // PC: ReiPan_GetHostPointer
#include "system/eeiop/cd_file_dat.h"   // FONT_TEX_PK4, FONT_EX_TEX_PK4
#include "system/os/eecdvd.h"           // LoadReq

// FF3 0x001c7c38.
void FontTexLoadReq(void)
{
    LoadReq(FONT_TEX_PK4, ReiPan_GetHostPointer(FONT_TEX_ADRS));
#ifndef REIPAN_SLPS_25544_CHS
    LoadReq(FONT_EX_TEX_PK4, ReiPan_GetHostPointer(FONT_EX_TEX_ADRS));
#endif
}

// FF3 0x001c7c68.
void FontTexSendVram(void)
{
    /* PC: the game sends the whole font pack every frame (all ten pages in
     * the Chinese build) only to put it back where other textures may have
     * been; when none were, skip it -- comparing its bytes alone took ~9 ms a
     * frame on the Vita.  A full send every 30 calls picks up a reloaded pack. */
    static unsigned calls = 0;
    void *pk4 = ReiPan_GetHostPointer(FONT_TEX_ADRS);
    if (ReiPan_GsCachedSendBegin(0, pk4, (++calls % 30u) == 0))
        return;
    PK4SendVram(pk4, 0, -1, -1);
    ReiPan_GsCachedSendEnd(0);
}

#ifdef REIPAN_SLPS_25544_CHS
void FontTexSendVramBank(int bank)
{
    Tim2PackSend(ReiPan_GetHostPointer(FONT_TEX_ADRS), bank, 0, -1, -1);
}
#endif

// FF3 0x001c7c90.
void FontExTexSendVram(void)
{
#ifdef REIPAN_SLPS_25544_CHS
    FontTexSendVram(); // The Chinese pack contains all ten pages.
#else
    PK4SendVram(ReiPan_GetHostPointer(FONT_EX_TEX_ADRS), 0, -1, -1);
#endif
}
