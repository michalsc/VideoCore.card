/*
 * vc7.c - BCM2712 (Raspberry Pi 5 / CM5, VideoCore VII / SCALER6) HVS backend for VideoCore.card
 *
 * Supports both BCM2712 C0 (HVS ver 0x53) and D0 (HVS ver 0x54) steppings,
 * full Picasso96 RTG formats, hardware 32x48 ARGB8888 cursor sprite,
 * Mitchell-Netravali / nearest-neighbour scaling kernels, integer scaling,
 * sprite opacity, and CIA RGB/HDMI switch ToolTypes.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <stdint.h>

#include "boardinfo.h"
#include "emu68-vc4.h"
#include "buddyalloc.h"
#include "vc6.h"
#include "vc7.h"

/* SCALER6 CTL0 bitfields */
#define SCALER6_CTL0_END             (1UL << 31)
#define SCALER6_CTL0_VALID           (1UL << 30)
#define SCALER6_CTL0_NEXT(n)         (((ULONG)(n) & 0x3FUL) << 24)
#define SCALER6_CTL0_ALPHA_FIXED_D0  (3UL << 18)
#define SCALER6_CTL0_UNITY           (1UL << 15)
#define SCALER6_CTL0_ORDER(o)        (((ULONG)(o) & 3UL) << 13)
#define SCALER6_CTL0_FMT(f)          ((ULONG)(f) & 0x1FUL)

#define SCALER6_FMT_RGB555           2UL
#define SCALER6_FMT_RGB565           4UL
#define SCALER6_FMT_RGB888           5UL
#define SCALER6_FMT_RGBA8888         7UL
#define SCALER6_FMT_PALETTE          13UL

#define SCALER6_ORDER_RGBA           0UL
#define SCALER6_ORDER_BGRA           1UL
#define SCALER6_ORDER_ARGB           2UL
#define SCALER6_ORDER_ABGR           3UL

#define SCALER6_POS0_X(x)            ((ULONG)(x) & 0x1FFFUL)
#define SCALER6_POS0_Y(y)            (((ULONG)(y) & 0x1FFFUL) << 16)

#define SCALER6_CTL2_ALPHA_FIXED_C0  (1UL << 30)
#define SCALER6_CTL2_ALPHA_VAL(a)    (((ULONG)(a) & 0xFFFUL) << 4)

#define SCALER6_POS1_W(w)            (((ULONG)((w) ? ((w) - 1UL) : 0UL)) & 0x1FFFUL)
#define SCALER6_POS1_H(h)            ((((ULONG)((h) ? ((h) - 1UL) : 0UL)) & 0x1FFFUL) << 16)
#define SCALER6_POS2_W(w)            (((ULONG)((w) ? ((w) - 1UL) : 0UL)) & 0x1FFFUL)
#define SCALER6_POS2_H(h)            ((((ULONG)((h) ? ((h) - 1UL) : 0UL)) & 0x1FFFUL) << 16)

/* PTR0: UPM_BASE[28:16], UPM_HANDLE[14:10], UPM_BUFF_SIZE[9:8]=0 (2 lines), UPPER_ADDR[7:0] */
#define SCALER6_PTR0(upm_base, handle, phys_hi) \
    ((((ULONG)(upm_base) & 0x1FFFUL) << 16) | (((ULONG)(handle) & 0x1FUL) << 10) | ((ULONG)(phys_hi) & 0xFFUL))

#define SCALER6_PPF_AGC              (1UL << 30)
#define SCALER6_PALETTE_8BIT(idx)    (0xC0000000UL | ((ULONG)(idx) << 2))

static inline ULONG vc7_rd32(ULONG addr)
{
    return LE32(*(volatile ULONG *)addr);
}

static inline void vc7_wr32(ULONG addr, ULONG val)
{
    *(volatile ULONG *)addr = LE32(val);
    asm volatile("nop");
}

static inline void vc7_dlist_wr(struct VC4Base *VC4Base, ULONG word_idx, ULONG val)
{
    vc7_wr32(VC4Base->vc4_VC7DlistBase + word_idx * 4UL, val);
}

static inline void vc7_set_dlist_head(struct VC4Base *VC4Base, ULONG head)
{
    ULONG off = VC4Base->vc4_VC7IsD0 ? VC7_HVS_D0_CH0_DLIST : VC7_HVS_C0_CH0_DLIST;
    vc7_wr32((ULONG)VC4Base->vc4_HVS + off, head);
}

volatile ULONG *VC7_GetStatAddr(struct VC4Base *VC4Base)
{
    ULONG off = VC4Base->vc4_VC7IsD0 ? VC7_HVS_D0_CH0_STAT : VC7_HVS_C0_CH0_STAT;
    return (volatile ULONG *)((ULONG)VC4Base->vc4_HVS + off);
}

static void vc7_apply_cia_switch(struct VC4Base *VC4Base, UWORD enabled)
{
    volatile UBYTE *ciab_pra  = (volatile UBYTE *)0xbfd000;
    volatile UBYTE *ciab_ddra = (volatile UBYTE *)0xbfd200;
    UBYTE mask = 0;

    switch (VC4Base->vc4_SwitchMode) {
        case CTS: mask = (1 << 4); break;
        case DTR: mask = (1 << 7); break;
        case RTS: mask = (1 << 6); break;
        case SEL: mask = (1 << 2); break;
        default: return;
    }

    *ciab_ddra |= mask;
    int active = enabled ? 1 : 0;
    if (VC4Base->vc4_SwitchInverted) active = !active;
    if (active)
        *ciab_pra &= (UBYTE)~mask;
    else
        *ciab_pra |= mask;
}

static ULONG vc7_p96_fmt_to_scaler6(ULONG rgb_fmt, BOOL *is_clut)
{
    *is_clut = FALSE;
    switch (rgb_fmt) {
        case RGBFB_CLUT:
            *is_clut = TRUE;
            return SCALER6_CTL0_FMT(SCALER6_FMT_PALETTE) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ABGR);
        case RGBFB_R5G6B5PC:
        case RGBFB_R5G6B5:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGB565) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ARGB);
        case RGBFB_B5G6R5PC:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGB565) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ABGR);
        case RGBFB_R5G5B5PC:
        case RGBFB_R5G5B5:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGB555) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ARGB);
        case RGBFB_B5G5R5PC:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGB555) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ABGR);
        case RGBFB_R8G8B8:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGB888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ABGR);
        case RGBFB_B8G8R8:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGB888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ARGB);
        case RGBFB_A8R8G8B8:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGBA8888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_RGBA);
        case RGBFB_A8B8G8R8:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGBA8888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_BGRA);
        case RGBFB_B8G8R8A8:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGBA8888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ARGB);
        case RGBFB_R8G8B8A8:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGBA8888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ABGR);
        default:
            return SCALER6_CTL0_FMT(SCALER6_FMT_RGBA8888) | SCALER6_CTL0_ORDER(SCALER6_ORDER_ARGB);
    }
}

static void vc7_update_sprite_dlist(struct VC4Base *VC4Base)
{
    if (!VC4Base->vc4_VC7DlistBase || !VC4Base->vc4_VC7SpriteBuf || !VC4Base->vc4_VC7SpritePos0Idx)
        return;

    LONG disp_w = (LONG)(VC4Base->vc4_DispSize.width  ? VC4Base->vc4_DispSize.width  : 1920U);
    LONG disp_h = (LONG)(VC4Base->vc4_DispSize.height ? VC4Base->vc4_DispSize.height : 1080U);

    if (!VC4Base->vc4_SpriteVisible) {
        vc7_dlist_wr(VC4Base, VC4Base->vc4_VC7SpritePos0Idx, SCALER6_POS0_X(0x1FFFUL) | SCALER6_POS0_Y(0x1FFFUL));
        return;
    }

    LONG sx = (LONG)VC4Base->vc4_MouseX - (LONG)VC4Base->vc4_OffsetX;
    LONG sy = (LONG)VC4Base->vc4_MouseY - (LONG)VC4Base->vc4_OffsetY;
    if (VC4Base->vc4_ScaleX && VC4Base->vc4_ScaleX != 0x10000UL)
        sx = (sx * 0x10000L) / (LONG)VC4Base->vc4_ScaleX;
    if (VC4Base->vc4_ScaleY && VC4Base->vc4_ScaleY != 0x10000UL)
        sy = (sy * 0x10000L) / (LONG)VC4Base->vc4_ScaleY;
    sx += (LONG)VC4Base->vc4_VC7DstX;
    sy += (LONG)VC4Base->vc4_VC7DstY;

    LONG src_x = 0, src_y = 0;
    LONG vis_w = (LONG)MAXSPRITEWIDTH;
    LONG vis_h = (LONG)MAXSPRITEHEIGHT;

    /* Clip against all 4 HDMI display edges */
    if (sx < 0) { src_x = -sx; vis_w -= src_x; sx = 0; }
    if (sy < 0) { src_y = -sy; vis_h -= src_y; sy = 0; }
    if (sx + vis_w > disp_w) vis_w = disp_w - sx;
    if (sy + vis_h > disp_h) vis_h = disp_h - sy;

    if (vis_w <= 0 || vis_h <= 0 || sx >= disp_w || sy >= disp_h) {
        vc7_dlist_wr(VC4Base, VC4Base->vc4_VC7SpritePos0Idx, SCALER6_POS0_X(0x1FFFUL) | SCALER6_POS0_Y(0x1FFFUL));
        return;
    }

    ULONG ptr = (ULONG)VC4Base->vc4_VC7SpriteBuf + ((ULONG)src_y * (ULONG)MAXSPRITEWIDTH + (ULONG)src_x) * 4UL;
    vc7_dlist_wr(VC4Base, VC4Base->vc4_VC7SpritePos0Idx, SCALER6_POS0_X((ULONG)sx) | SCALER6_POS0_Y((ULONG)sy));
    vc7_dlist_wr(VC4Base, VC4Base->vc4_VC7SpritePos2Idx, SCALER6_POS2_W((ULONG)vis_w) | SCALER6_POS2_H((ULONG)vis_h));
    vc7_dlist_wr(VC4Base, VC4Base->vc4_VC7SpritePtr1Idx, ptr);
}

static void vc7_put_kernel(struct VC4Base *VC4Base, ULONG idx)
{
    for (ULONG i = idx; i < idx + 4UL; i++)
        vc7_dlist_wr(VC4Base, i, VC4Base->vc4_VC7Kernel);
}

static void vc7_rebuild_rtg_dlist(struct VC4Base *VC4Base)
{
    struct ExecBase *SysBase = VC4Base->vc4_SysBase;
    if (!VC4Base->vc4_VC7DlistBase || !VC4Base->vc4_VC7FbAddr || !VC4Base->vc4_VC7Width || !VC4Base->vc4_VC7Height)
        return;

    BOOL is_clut = FALSE;
    ULONG fmt_bits = vc7_p96_fmt_to_scaler6(VC4Base->vc4_VC7Fmt, &is_clut);
    ULONG w = VC4Base->vc4_VC7Width;
    ULONG h = VC4Base->vc4_VC7Height;
    ULONG disp_w = VC4Base->vc4_DispSize.width  ? VC4Base->vc4_DispSize.width  : w;
    ULONG disp_h = VC4Base->vc4_DispSize.height ? VC4Base->vc4_DispSize.height : h;

    ULONG dst_w = w, dst_h = h, dst_x = 0, dst_y = 0;
    BOOL unity = TRUE;

    if (w != disp_w || h != disp_h) {
        unity = FALSE;
        if (VC4Base->vc4_IntegerScaler && w <= disp_w && h <= disp_h) {
            ULONG fx = disp_w / w;
            ULONG fy = disp_h / h;
            ULONG f = (fx < fy) ? fx : fy;
            if (f < 1UL) f = 1UL;
            dst_w = w * f;
            dst_h = h * f;
            VC4Base->vc4_ScaleX = 0x10000UL / f;
            VC4Base->vc4_ScaleY = 0x10000UL / f;
            if (f == 1UL) unity = TRUE;
        } else {
            ULONG sx = (w << 16) / disp_w;
            ULONG sy = (h << 16) / disp_h;
            ULONG scale = (sx > sy) ? sx : sy;
            if (scale == 0) scale = 0x10000UL;
            dst_w = (w << 16) / scale;
            dst_h = (h << 16) / scale;
            if (dst_w > disp_w) dst_w = disp_w;
            if (dst_h > disp_h) dst_h = disp_h;
            VC4Base->vc4_ScaleX = scale;
            VC4Base->vc4_ScaleY = scale;
        }
        dst_x = (disp_w - dst_w) >> 1;
        dst_y = (disp_h - dst_h) >> 1;
    } else {
        VC4Base->vc4_ScaleX = 0x10000UL;
        VC4Base->vc4_ScaleY = 0x10000UL;
    }

    VC4Base->vc4_VC7DstX = (UWORD)dst_x;
    VC4Base->vc4_VC7DstY = (UWORD)dst_y;

    ULONG idx = VC7_DLIST_RTG_HEAD;

    /* ---- Plane 0: Main RTG Framebuffer ---- */
    ULONG ctl0 = SCALER6_CTL0_VALID | fmt_bits;
    if (unity) ctl0 |= SCALER6_CTL0_UNITY;
    if (VC4Base->vc4_VC7IsD0) ctl0 |= SCALER6_CTL0_ALPHA_FIXED_D0;

    ULONG ctl2 = SCALER6_CTL2_ALPHA_VAL(0xFFFUL);
    if (!VC4Base->vc4_VC7IsD0) ctl2 |= SCALER6_CTL2_ALPHA_FIXED_C0;

    ULONG p0_start = idx++;
    vc7_dlist_wr(VC4Base, idx++, SCALER6_POS0_X(dst_x) | SCALER6_POS0_Y(dst_y));
    vc7_dlist_wr(VC4Base, idx++, ctl2);
    if (!unity)
        vc7_dlist_wr(VC4Base, idx++, SCALER6_POS1_W(dst_w) | SCALER6_POS1_H(dst_h));
    vc7_dlist_wr(VC4Base, idx++, SCALER6_POS2_W(w) | SCALER6_POS2_H(h));
    vc7_dlist_wr(VC4Base, idx++, 0xc0c0c0c0UL); /* POS3 Context */
    vc7_dlist_wr(VC4Base, idx++, SCALER6_PTR0(VC7_UPM_BASE_RTG, VC7_UPM_HANDLE_RTG, 0UL));
    vc7_dlist_wr(VC4Base, idx++, VC4Base->vc4_VC7FbAddr);
    vc7_dlist_wr(VC4Base, idx++, (ULONG)VC4Base->vc4_VC7Pitch);

    if (is_clut)
        vc7_dlist_wr(VC4Base, idx++, SCALER6_PALETTE_8BIT(VC7_DLIST_CLUT_OFFSET));

    ULONG kernel_idx = 0;
    if (!unity) {
        ULONG ppf_x = SCALER6_PPF_AGC | ((VC4Base->vc4_ScaleX & 0xFFFFFUL) << 8);
        ULONG ppf_y = SCALER6_PPF_AGC | ((VC4Base->vc4_ScaleY & 0xFFFFFUL) << 8);
        vc7_dlist_wr(VC4Base, idx++, 0UL);
        vc7_dlist_wr(VC4Base, idx++, ppf_x);
        vc7_dlist_wr(VC4Base, idx++, ppf_y);
        vc7_dlist_wr(VC4Base, idx++, 0UL);
        kernel_idx = idx;
        vc7_put_kernel(VC4Base, idx);
        idx += 4;
    }

    vc7_dlist_wr(VC4Base, p0_start, ctl0 | SCALER6_CTL0_NEXT(idx - p0_start));

    /* ---- Plane 1: Hardware Cursor Sprite ---- */
    if (VC4Base->vc4_VC7SpriteBuf) {
        ULONG p1_start = idx++;
        ULONG alpha12 = ((ULONG)VC4Base->vc4_SpriteAlpha * 0xFFFUL) / 255UL;

        VC4Base->vc4_VC7SpritePos0Idx = idx++;
        vc7_dlist_wr(VC4Base, idx++, SCALER6_CTL2_ALPHA_VAL(alpha12));
        VC4Base->vc4_VC7SpritePos2Idx = idx++;
        vc7_dlist_wr(VC4Base, idx++, 0xc0c0c0c0UL);
        vc7_dlist_wr(VC4Base, idx++, SCALER6_PTR0(VC7_UPM_BASE_SPRITE, VC7_UPM_HANDLE_SPRITE, 0UL));
        VC4Base->vc4_VC7SpritePtr1Idx = idx++;
        vc7_dlist_wr(VC4Base, idx++, (ULONG)(MAXSPRITEWIDTH * 4U));

        vc7_update_sprite_dlist(VC4Base);

        ULONG sctl0 = SCALER6_CTL0_VALID | SCALER6_CTL0_UNITY |
                      SCALER6_CTL0_FMT(SCALER6_FMT_RGBA8888) |
                      SCALER6_CTL0_ORDER(SCALER6_ORDER_ARGB) |
                      SCALER6_CTL0_NEXT(idx - p1_start);
        vc7_dlist_wr(VC4Base, p1_start, sctl0);
    }

    vc7_dlist_wr(VC4Base, idx, SCALER6_CTL0_END);

    /* VC7_SetKernel() may have run in the message task since the kernel words were written: once more, with the place */
    Forbid();
    VC4Base->vc4_VC7KernelIdx = kernel_idx;
    if (kernel_idx != 0)
        vc7_put_kernel(VC4Base, kernel_idx);
    Permit();

    if (VC4Base->vc4_Enabled)
        vc7_set_dlist_head(VC4Base, VC7_DLIST_RTG_HEAD);
}

static void vc7_render_sprite(struct VC4Base *VC4Base)
{
    struct ExecBase *SysBase = VC4Base->vc4_SysBase;
    if (!VC4Base->vc4_VC7SpriteBuf || !VC4Base->vc4_SpriteShape)
        return;

    ULONG colors[4];
    colors[0] = 0x00000000UL;
    colors[1] = VC4Base->vc4_SpriteColors[0];
    colors[2] = VC4Base->vc4_SpriteColors[1];
    colors[3] = VC4Base->vc4_SpriteColors[2];

    for (ULONG i = 0; i < (ULONG)(MAXSPRITEWIDTH * MAXSPRITEHEIGHT); i++) {
        VC4Base->vc4_VC7SpriteBuf[i] = LE32(colors[VC4Base->vc4_SpriteShape[i] & 3U]);
    }
    CacheClearE(VC4Base->vc4_VC7SpriteBuf, MAXSPRITEWIDTH * MAXSPRITEHEIGHT * 4UL, CACRF_ClearD);
}

void VC7_InitHVS(struct VC4Base *VC4Base)
{
    struct ExecBase *SysBase = VC4Base->vc4_SysBase;
    ULONG hvs_ver = vc7_rd32((ULONG)VC4Base->vc4_HVS + VC7_HVS_VERSION);
    VC4Base->vc4_VC7IsD0 = ((hvs_ver & 0xFFUL) >= 0x54UL) ? 1 : 0;
    VC4Base->vc4_VC7DlistBase = (ULONG)VC4Base->vc4_HVS + VC7_HVS_DLIST_OFFSET;

    /* Read active physical HDMI0 dimensions directly from HVS CH0_CTRL: [28:16]=w-1, [12:0]=h-1 */
    ULONG ctrl_off = VC4Base->vc4_VC7IsD0 ? VC7_HVS_D0_CH0_CTRL : VC7_HVS_C0_CH0_CTRL;
    ULONG ch0_ctrl = vc7_rd32((ULONG)VC4Base->vc4_HVS + ctrl_off);
    UWORD hw_w = (UWORD)(((ch0_ctrl >> 16) & 0x1FFFUL) + 1UL);
    UWORD hw_h = (UWORD)((ch0_ctrl & 0x1FFFUL) + 1UL);
    if (hw_w >= 320 && hw_w <= 4096 && hw_h >= 200 && hw_h <= 2160) {
        VC4Base->vc4_DispSize.width  = hw_w;
        VC4Base->vc4_DispSize.height = hw_h;
    }

    /* Blank display list (END-only) */
    vc7_dlist_wr(VC4Base, VC7_DLIST_BLANK_HEAD, SCALER6_CTL0_END);

    /* Allocate 32x48 ARGB8888 hardware sprite buffer */
    VC4Base->vc4_VC7SpriteBuf = (ULONG *)AllocMem(MAXSPRITEWIDTH * MAXSPRITEHEIGHT * 4UL,
                                                  MEMF_FAST | MEMF_PUBLIC | MEMF_CLEAR);
    VC4Base->vc4_SpriteColors[0] = 0xFFFF0000UL;
    VC4Base->vc4_SpriteColors[1] = 0xFF000000UL;
    VC4Base->vc4_SpriteColors[2] = 0xFFFFFFFFUL;
}

#define VC7_PPF_WORD(c0, c1, c2) \
    ((ULONG)(((ULONG)((c0) & 0x1FF) << 0) | \
             ((ULONG)((c1) & 0x1FF) << 9) | \
             ((ULONG)((c2) & 0x1FF) << 18)))

void VC7_UpdateScalingKernels(struct VC4Base *VC4Base)
{
    volatile uint32_t *dlist = (volatile uint32_t *)VC4Base->vc4_VC7DlistBase;

    /* Official Linux vc4_hvs.c Mitchell-Netravali (B=1/3, C=1/3) 4-tap cubic PPF kernel */
    const ULONG w0 = VC7_PPF_WORD(  0,  -2,  -6);
    const ULONG w1 = VC7_PPF_WORD( -8, -10,  -8);
    const ULONG w2 = VC7_PPF_WORD( -3,   2,  18);
    const ULONG w3 = VC7_PPF_WORD( 50,  82, 119);
    const ULONG w4 = VC7_PPF_WORD(155, 187, 213);
    const ULONG w5 = VC7_PPF_WORD(227, 227,   0);
    ULONG k = VC7_DLIST_KERNEL_OFFSET;
    vc7_dlist_wr(VC4Base, k++, w0);
    vc7_dlist_wr(VC4Base, k++, w1);
    vc7_dlist_wr(VC4Base, k++, w2);
    vc7_dlist_wr(VC4Base, k++, w3);
    vc7_dlist_wr(VC4Base, k++, w4);
    vc7_dlist_wr(VC4Base, k++, w5);
    vc7_dlist_wr(VC4Base, k++, w4);
    vc7_dlist_wr(VC4Base, k++, w3);
    vc7_dlist_wr(VC4Base, k++, w2);
    vc7_dlist_wr(VC4Base, k++, w1);
    vc7_dlist_wr(VC4Base, k++, w0);

    compute_nearest_neighbour_kernel(dlist, VC7_DLIST_NEAREST_OFFSET);

    VC4Base->vc4_VC7Kernel = VC4Base->vc4_UseKernel ? VC7_DLIST_KERNEL_OFFSET : VC7_DLIST_NEAREST_OFFSET;
}

/* VCMD_SET_KERNEL: smooth with the Mitchell-Netravali parameters b and c (FLOAT), or nearest neighbour */
void VC7_SetKernel(struct VC4Base *VC4Base, BOOL smooth, ULONG b, ULONG c)
{
    struct ExecBase *SysBase = VC4Base->vc4_SysBase;
    ULONG old_kernel = VC4Base->vc4_VC7Kernel;
    ULONG new_kernel = VC7_DLIST_NEAREST_OFFSET;    /* written once at the start, never changes */

    if (smooth) {
        new_kernel = (old_kernel == VC7_DLIST_KERNEL_OFFSET) ? VC7_DLIST_KERNEL2_OFFSET : VC7_DLIST_KERNEL_OFFSET;
        compute_scaling_kernel((volatile uint32_t *)VC4Base->vc4_VC7DlistBase, new_kernel, b, c);
    }

    /*
     * rtg.library may be building a list of another form in another task: change the words only where all four old
     * kernels stand. That build puts the new kernel in itself at its end.
     */
    Forbid();
    ULONG idx = VC4Base->vc4_VC7KernelIdx, n = 0;
    VC4Base->vc4_UseKernel = smooth ? 1 : 0;
    VC4Base->vc4_VC7Kernel = new_kernel;
    while (idx != 0 && n < 4UL && vc7_rd32(VC4Base->vc4_VC7DlistBase + (idx + n) * 4UL) == old_kernel)
        n++;
    if (n == 4UL)
        vc7_put_kernel(VC4Base, idx);
    Permit();
}

void VC7_SetDAC(struct BoardInfo *bi asm("a0"), RGBFTYPE format asm("d7"))
{
    struct VC4Base *VC4Base = (struct VC4Base *)bi->CardBase;
    VC4Base->vc4_VC7Fmt = (ULONG)format;
}

void VC7_SetGC(struct BoardInfo *bi asm("a0"), struct ModeInfo *mode_info asm("a1"), BOOL border asm("d0"))
{
    struct VC4Base *VC4Base = (struct VC4Base *)bi->CardBase;
    (void)border;
    bi->ModeInfo = mode_info;
    if (mode_info) {
        VC4Base->vc4_VC7Width  = mode_info->Width;
        VC4Base->vc4_VC7Height = mode_info->Height;
        vc7_rebuild_rtg_dlist(VC4Base);
    }
}

UWORD VC7_SetSwitch(__REGA0(struct BoardInfo *b), __REGD0(UWORD enabled))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    UWORD prev = VC4Base->vc4_Enabled;
    VC4Base->vc4_Enabled = enabled ? 1 : 0;

    vc7_apply_cia_switch(VC4Base, VC4Base->vc4_Enabled);

    if (VC4Base->vc4_HVS) {
        if (VC4Base->vc4_Enabled && VC4Base->vc4_VC7FbAddr)
            vc7_set_dlist_head(VC4Base, VC7_DLIST_RTG_HEAD);
        else
            vc7_set_dlist_head(VC4Base, VC7_DLIST_BLANK_HEAD);
    }
    return prev;
}

void VC7_SetPanning(__REGA0(struct BoardInfo *b), __REGA1(UBYTE *addr), __REGD0(UWORD width),
                    __REGD1(WORD x_offset), __REGD2(WORD y_offset), __REGD7(RGBFTYPE format))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    UWORD pitch = VC6_CalculateBytesPerRow(b, width, format);
    ULONG bpp = (width > 0) ? (ULONG)(pitch / width) : 1UL;

    b->XOffset = x_offset;
    b->YOffset = y_offset;

    VC4Base->vc4_OffsetX = x_offset;
    VC4Base->vc4_OffsetY = y_offset;
    VC4Base->vc4_VC7Pitch = pitch;
    VC4Base->vc4_VC7Fmt   = (ULONG)format;
    VC4Base->vc4_VC7FbAddr = (ULONG)addr + (ULONG)y_offset * (ULONG)pitch + (ULONG)x_offset * bpp;

    VC4Base->vc4_LastPanning.lp_Addr   = addr;
    VC4Base->vc4_LastPanning.lp_Width  = width;
    VC4Base->vc4_LastPanning.lp_X      = x_offset;
    VC4Base->vc4_LastPanning.lp_Y      = y_offset;
    VC4Base->vc4_LastPanning.lp_Format = format;

    if (b->ModeInfo) {
        VC4Base->vc4_VC7Width  = b->ModeInfo->Width;
        VC4Base->vc4_VC7Height = b->ModeInfo->Height;
    } else if (!VC4Base->vc4_VC7Width) {
        VC4Base->vc4_VC7Width  = width;
        VC4Base->vc4_VC7Height = VC4Base->vc4_DispSize.height;
    }

    vc7_rebuild_rtg_dlist(VC4Base);
}

void VC7_SetColorArray(__REGA0(struct BoardInfo *b), __REGD0(UWORD start), __REGD1(UWORD num))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    if (!VC4Base->vc4_VC7DlistBase) return;
    UWORD end = (UWORD)(start + num);
    if (end > 256U) end = 256U;
    for (UWORD i = start; i < end; i++) {
        ULONG argb = 0xFF000000UL |
                     ((ULONG)b->CLUT[i].Red   << 16) |
                     ((ULONG)b->CLUT[i].Green <<  8) |
                     ((ULONG)b->CLUT[i].Blue);
        vc7_dlist_wr(VC4Base, VC7_DLIST_CLUT_OFFSET + i, argb);
    }
}

UWORD VC7_SetDisplay(__REGA0(struct BoardInfo *b), __REGD0(UWORD enabled))
{
    (void)b;
    return enabled;
}

ULONG VC7_GetVBeamPos(struct BoardInfo *b asm("a0"))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    if (!VC4Base->vc4_HVS) return 0UL;
    return LE32(*VC7_GetStatAddr(VC4Base)) & 0x1FFFUL;
}

void VC7_WaitVerticalSync(__REGA0(struct BoardInfo *b), __REGD0(BOOL toggle))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    (void)toggle;
    if (!VC4Base->vc4_HVS) return;

    volatile ULONG *stat = VC7_GetStatAddr(VC4Base);
    ULONG start_fr = (LE32(*stat) >> 16) & 0x3FUL;
    for (ULONG guard = 0; guard < 2000000UL; guard++) {
        if (((LE32(*stat) >> 16) & 0x3FUL) != start_fr)
            break;
    }
}

void VC7_SetSprite(__REGA0(struct BoardInfo *b), __REGD0(BOOL enable), __REGD7(RGBFTYPE format))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    (void)format;
    VC4Base->vc4_SpriteVisible = enable ? 1 : 0;
    vc7_update_sprite_dlist(VC4Base);
}

void VC7_SetSpritePosition(__REGA0(struct BoardInfo *b), __REGD0(WORD x), __REGD1(WORD y), __REGD7(RGBFTYPE format))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    (void)format;
    VC4Base->vc4_MouseX = x;
    VC4Base->vc4_MouseY = y;
    vc7_update_sprite_dlist(VC4Base);
}

void VC7_SetSpriteImage(__REGA0(struct BoardInfo *b), __REGD7(RGBFTYPE format))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    (void)format;
    if (!VC4Base->vc4_VC7SpriteBuf || !VC4Base->vc4_SpriteShape || !b->MouseImage)
        return;

    for (ULONG i = 0; i < (ULONG)(MAXSPRITEWIDTH * MAXSPRITEHEIGHT); i++)
        VC4Base->vc4_SpriteShape[i] = 0;

    ULONG sprite_mode = b->Flags & (BIF_HIRESSPRITE | BIF_BIGSPRITE);
    UWORD height = b->MouseHeight;
    if (height > MAXSPRITEHEIGHT) height = MAXSPRITEHEIGHT;

    if (sprite_mode == 0) {
        UWORD *data = b->MouseImage + 2;
        for (UWORD y = 0; y < height; y++) {
            UWORD p0 = *data++;
            UWORD p1 = *data++;
            UWORD mask = 0x8000U;
            for (UWORD x = 0; x < 16U; x++) {
                UBYTE pix = 0;
                if (p0 & mask) pix |= 1;
                if (p1 & mask) pix |= 2;
                VC4Base->vc4_SpriteShape[y * MAXSPRITEWIDTH + x] = pix;
                mask >>= 1;
            }
        }
    } else if (sprite_mode == BIF_BIGSPRITE) {
        UWORD *data = b->MouseImage + 2;
        UWORD half_h = height >> 1;
        for (UWORD y = 0; y < half_h; y++) {
            UWORD p0 = *data++;
            UWORD p1 = *data++;
            UWORD mask = 0x8000U;
            for (UWORD x = 0; x < 16U; x++) {
                UBYTE pix = 0;
                if (p0 & mask) pix |= 1;
                if (p1 & mask) pix |= 2;
                ULONG r0 = (ULONG)(2U * y) * MAXSPRITEWIDTH + 2U * x;
                ULONG r1 = (ULONG)(2U * y + 1U) * MAXSPRITEWIDTH + 2U * x;
                VC4Base->vc4_SpriteShape[r0]     = pix;
                VC4Base->vc4_SpriteShape[r0 + 1] = pix;
                VC4Base->vc4_SpriteShape[r1]     = pix;
                VC4Base->vc4_SpriteShape[r1 + 1] = pix;
                mask >>= 1;
            }
        }
    } else {
        ULONG *data = ((ULONG *)b->MouseImage) + 2;
        for (UWORD y = 0; y < height; y++) {
            ULONG p0 = *data++;
            ULONG p1 = *data++;
            ULONG mask = 0x80000000UL;
            for (UWORD x = 0; x < 32U; x++) {
                UBYTE pix = 0;
                if (p0 & mask) pix |= 1;
                if (p1 & mask) pix |= 2;
                VC4Base->vc4_SpriteShape[y * MAXSPRITEWIDTH + x] = pix;
                mask >>= 1;
            }
        }
    }

    vc7_render_sprite(VC4Base);
}

void VC7_SetSpriteColor(__REGA0(struct BoardInfo *b), __REGD0(UBYTE idx),
                        __REGD1(UBYTE R), __REGD2(UBYTE G), __REGD3(UBYTE B), __REGD7(RGBFTYPE format))
{
    struct VC4Base *VC4Base = (struct VC4Base *)b->CardBase;
    (void)format;
    if (idx >= 3) return;
    VC4Base->vc4_SpriteColors[idx] = 0xFF000000UL | ((ULONG)R << 16) | ((ULONG)G << 8) | (ULONG)B;
    vc7_render_sprite(VC4Base);
}
