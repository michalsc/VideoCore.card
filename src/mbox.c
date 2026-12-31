/*
    Copyright © 2021 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/


#include <exec/types.h>
#include <exec/execbase.h>
#include <exec/io.h>
#include <exec/errors.h>

#include <proto/exec.h>
#include <proto/expansion.h>
#include <proto/devicetree.h>
#include <proto/mailbox.h>

#include <libraries/configregs.h>
#include <libraries/configvars.h>

#include <stdint.h>

#include "emu68-vc4.h"

/* VideoCore tags used. */

#define VCTAG_GET_ARM_MEMORY     0x00010005
#define VCTAG_GET_CLOCK_RATE     0x00030002
#define VCTAG_GET_DISPLAY_ID     0x00040016
#define VCTAG_SET_DISPLAY_POWER  0x00048019

void get_vc_memory(void **base, uint32_t *size, struct VC4Base * VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    FBReq[0] = 4*8;
    FBReq[1] = 0;
    FBReq[2] = 0x00010006;
    FBReq[3] = 8;
    FBReq[4] = 0;
    FBReq[5] = 0;
    FBReq[6] = 0;
    FBReq[7] = 0;

    MB_RawCommand(FBReq);

    if (base) {
        *base = (void *)(intptr_t)FBReq[5];
    }

    if (size) {
        *size = FBReq[6];
    }
}

struct Size get_display_size_(struct VC4Base * VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    struct Size sz;

    FBReq[0] = 4*8;
    FBReq[1] = 0;
    FBReq[2] = 0x00040003;
    FBReq[3] = 8;
    FBReq[4] = 0;
    FBReq[5] = 0;
    FBReq[6] = 0;
    FBReq[7] = 0;

    MB_RawCommand(FBReq);

    sz.width = FBReq[5];
    sz.height = FBReq[6];

    return sz;
}

struct Size get_display_size(struct VC4Base *VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];
    int c = 1;
    struct Size dimension;

    FBReq[c++] = 0;
    FBReq[c++] = 0x40003;
    FBReq[c++] = 8;
    FBReq[c++] = 0;
    FBReq[c++] = 0;
    FBReq[c++] = 0;
    FBReq[c++] = 0;

    FBReq[0] = c << 2;

    MB_RawCommand(FBReq);

    dimension.width = FBReq[5];
    dimension.height = FBReq[6];

    return dimension;
}

void init_display(struct Size dimensions, uint8_t depth, void **framebuffer, uint32_t *pitch, struct VC4Base * VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[64];

    int c = 1;
    int pos_buffer_base = 0;
    int pos_buffer_pitch = 0;

    FBReq[c++] = 0;                 // Request
    FBReq[c++] = 0x48003;           // SET_RESOLUTION
    FBReq[c++] = 8;
    FBReq[c++] = 0;
    FBReq[c++] = dimensions.width;
    FBReq[c++] = dimensions.height;

    FBReq[c++] = 0x48004;           // Virtual resolution: duplicate physical size...
    FBReq[c++] = 8;
    FBReq[c++] = 0;
    FBReq[c++] = dimensions.width;
    FBReq[c++] = dimensions.height;

    FBReq[c++] = 0x48005;           // Set depth
    FBReq[c++] = 4;
    FBReq[c++] = 0;
    FBReq[c++] = depth;

    FBReq[c++] = 0x40001;           // Allocate buffer
    FBReq[c++] = 8;
    FBReq[c++] = 0;
    pos_buffer_base = c;
    FBReq[c++] = 64;
    FBReq[c++] = 0;

    FBReq[c++] = 0x40008;           // Get pitch
    FBReq[c++] = 4;
    FBReq[c++] = 0;
    pos_buffer_pitch = c;
    FBReq[c++] = 0;

    FBReq[c++] = 0;

    FBReq[0] = c << 2;

    MB_RawCommand(FBReq);

    uint32_t _base = FBReq[pos_buffer_base];
    uint32_t _pitch = FBReq[pos_buffer_pitch];

    if (framebuffer)
        *framebuffer = (void*)(intptr_t)_base;

    if (pitch)
        *pitch = _pitch;
}

int blank_screen(int blank, struct VC4Base *VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    FBReq[0] = 4*7;
    FBReq[1] = 0;
    FBReq[2] = 0x00040003;
    FBReq[3] = 4;
    FBReq[4] = 0;
    FBReq[5] = blank ? 1 : 0;
    FBReq[6] = 0;

    MB_RawCommand(FBReq);

    return FBReq[5] & 1;
}

LONG get_display_id(ULONG display_num, struct VC4Base *VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    FBReq[0] = 4 * 7;
    FBReq[1] = 0;
    FBReq[2] = VCTAG_GET_DISPLAY_ID;
    FBReq[3] = 4;
    FBReq[4] = 0;
    FBReq[5] = display_num;
    FBReq[6] = 0;

    MB_RawCommand(FBReq);

    if ((FBReq[1] == 0x80000000) &&
        (FBReq[4] == 0x80000004)) {
        return (LONG)(FBReq[5]);
    }

    return (LONG)(-1);
}

BOOL set_display_power(LONG display_id, ULONG state, struct VC4Base *VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    FBReq[0] = 4 * 8;
    FBReq[1] = 0;
    FBReq[2] = VCTAG_SET_DISPLAY_POWER;
    FBReq[3] = 8;
    FBReq[4] = 0;
    FBReq[5] = display_id;
    FBReq[6] = state;
    FBReq[7] = 0;

    MB_RawCommand(FBReq);

    return (BOOL)(
        (FBReq[1] == 0x80000000) &&
        (FBReq[4] == 0x80000004));
}

void release_framebuffer(struct VC4Base *VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    /* Release framebuffer */
    FBReq[0] = 4 * 6;
    FBReq[1] = 0;
    FBReq[2] = 0x00048001;
    FBReq[3] = 0;
    FBReq[4] = 0;
    FBReq[5] = 0;

    MB_RawCommand(FBReq);
}

uint32_t upload_code(const void * code, uint32_t code_size, struct VC4Base *VC4Base)
{
    struct ExecBase *SysBase = VC4Base->vc4_SysBase;
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];
    ULONG handle;
    ULONG phys_addr;
    UBYTE *ptr;

    /* Allocate buffer for the code on VC4 */
    FBReq[0] = 4 * 9;
    FBReq[1] = 0;
    FBReq[2] = 0x3000c;
    FBReq[3] = 12;
    FBReq[4] = 0;
    FBReq[5] = code_size;
    FBReq[6] = 4;                   // 4 byte align
    FBReq[7] = (3 << 2) | (1 << 6); // COHERENT | DIRECT | HINT_PERMALOCK
    FBReq[8] = 0;

    MB_RawCommand(FBReq);

    handle = FBReq[5];

    /* Lock the block so that it remains alive all the time */
    FBReq[0] = 4 * 7;
    FBReq[1] = 0;
    FBReq[2] = 0x0003000d;
    FBReq[3] = 4;
    FBReq[4] = 0;
    FBReq[5] = handle;  // 32 bytes
    FBReq[6] = 0;

    MB_RawCommand(FBReq);

    /* Get physical address. This is in VPU's view! */
    phys_addr = FBReq[5];

    /* Convert address to CPU view, upload code there */
    ptr = (UBYTE *)(phys_addr & 0x3fffffff);
    for (int i=0; i < code_size; i++) {
        ptr[i] = ((UBYTE*)code)[i];
    }

    /* Clear caches to make sure code is in VPU's accessible memory */
    CacheClearE(ptr, code_size, CACRF_ClearD);

    /* Return back physical address */
    return phys_addr;
}

ULONG enable_unicam_domain(struct VC4Base *VC4Base)
{
    APTR MailboxBase = VC4Base->vc4_MailBoxBase;
    ULONG FBReq[16];

    FBReq[0] = 4 * 8;       // Length
    FBReq[1] = 0;           // Request
    FBReq[2] = 0x00038030;  // SetClockRate
    FBReq[3] = 8;
    FBReq[4] = 0;
    FBReq[5] = 14; // unicam1
    FBReq[6] = 1;
    FBReq[7] = 0;

    MB_RawCommand(FBReq);

    return FBReq[6];
}
