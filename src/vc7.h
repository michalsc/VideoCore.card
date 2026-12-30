#ifndef _VC7_H
#define _VC7_H

#include <stdint.h>
#include "boardinfo.h"
#include "emu68-vc4.h"

/* BCM2712 (VideoCore VII / SCALER6) HVS register & DLIST offsets */
#define VC7_HVS_VERSION              0x0000UL
#define VC7_HVS_DLIST_OFFSET         0x4000UL
#define VC7_HVS_D0_CH0_CTRL          0x0100UL
#define VC7_HVS_D0_CH0_DLIST         0x0110UL
#define VC7_HVS_D0_CH0_STAT          0x0118UL
#define VC7_HVS_C0_CH0_CTRL          0x0030UL
#define VC7_HVS_C0_CH0_DLIST         0x003CUL
#define VC7_HVS_C0_CH0_STAT          0x0044UL

#define VC7_DLIST_RTG_HEAD           0x0200UL
#define VC7_DLIST_BLANK_HEAD         0x0280UL
#define VC7_DLIST_CLUT_OFFSET        0x0300UL
/*
 * Filter kernels, 11 words each. They have places of their own: the memory of BuddyAlloc() (0x000-0x2ff) contains
 * the lists at 0x200 and 0x280, so a kernel from there overwrites the list on the display.
 */
#define VC7_DLIST_KERNEL_OFFSET      0x0420UL
#define VC7_DLIST_KERNEL2_OFFSET     0x0400UL    /* VCMD_SET_KERNEL writes the smooth kernel which is not in use */
#define VC7_DLIST_NEAREST_OFFSET     0x0430UL

#define VC7_UPM_BASE_RTG             0UL
#define VC7_UPM_HANDLE_RTG           0UL
#define VC7_UPM_BASE_SPRITE          256UL
#define VC7_UPM_HANDLE_SPRITE        1UL

void VC7_InitHVS(struct VC4Base *VC4Base);
volatile ULONG *VC7_GetStatAddr(struct VC4Base *VC4Base);
void VC7_UpdateScalingKernels(struct VC4Base *VC4Base);
void VC7_SetKernel(struct VC4Base *VC4Base, BOOL smooth, ULONG b, ULONG c);

void VC7_SetDAC(struct BoardInfo *bi asm("a0"), RGBFTYPE format asm("d7"));
void VC7_SetGC(struct BoardInfo *bi asm("a0"), struct ModeInfo *mode_info asm("a1"), BOOL border asm("d0"));
UWORD VC7_SetSwitch(__REGA0(struct BoardInfo *b), __REGD0(UWORD enabled));
void VC7_SetPanning(__REGA0(struct BoardInfo *b), __REGA1(UBYTE *addr), __REGD0(UWORD width), __REGD1(WORD x_offset), __REGD2(WORD y_offset), __REGD7(RGBFTYPE format));
void VC7_SetColorArray(__REGA0(struct BoardInfo *b), __REGD0(UWORD start), __REGD1(UWORD num));
UWORD VC7_SetDisplay(__REGA0(struct BoardInfo *b), __REGD0(UWORD enabled));
void VC7_WaitVerticalSync(__REGA0(struct BoardInfo *b), __REGD0(BOOL toggle));
ULONG VC7_GetVBeamPos(struct BoardInfo *b asm("a0"));
void VC7_SetSprite(__REGA0(struct BoardInfo *b), __REGD0(BOOL enable), __REGD7(RGBFTYPE format));
void VC7_SetSpritePosition(__REGA0(struct BoardInfo *b), __REGD0(WORD x), __REGD1(WORD y), __REGD7(RGBFTYPE format));
void VC7_SetSpriteImage(__REGA0(struct BoardInfo *b), __REGD7(RGBFTYPE format));
void VC7_SetSpriteColor(__REGA0(struct BoardInfo *b), __REGD0(UBYTE idx), __REGD1(UBYTE R), __REGD2(UBYTE G), __REGD3(UBYTE B), __REGD7(RGBFTYPE format));

#endif /* _VC7_H */
