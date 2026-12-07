/* Force-included into every translation unit of the Vita build, ahead of
 * ReiPan's own pc_prefix.h.
 *
 * The EE ABI has a 64-bit `long`, and ReiPan's scetypes.h defines u_long as
 * uint64_t so the GS/VIF/DMA register bitfields keep their layout.  On the
 * 32-bit Vita, newlib's <sys/types.h> would declare u_long as a 32-bit
 * `unsigned long` -- a conflicting typedef.  newlib skips its own BSD typedefs
 * when these guards are set, so ReiPan's definitions are the only ones. */
#ifndef VITA_PREFIX_H
#define VITA_PREFIX_H

#define __u_char_defined
#define __u_short_defined
#define __u_int_defined
#define __u_long_defined

/* SDL3 reads files with fseeko()/ftello(), and off_t is 32-bit on the Vita:
 * nothing past 2 GB of IMG_BD.BIN could be read.  vita_io.cpp provides the
 * same call on top of sceIo's 64-bit offsets.  Defined before any SDL header
 * is read, so the header's own declaration takes the new name. */
#define SDL_IOFromFile VitaIOFromFile

/* SDL3's directory listing and path queries go through opendir()/stat(),
 * whose 32-bit sizes break on a 3 GB disc image.  Same treatment. */
#define SDL_EnumerateDirectory VitaEnumerateDirectory
#define SDL_GetPathInfo VitaGetPathInfo

#include "pc_prefix.h"

#endif
