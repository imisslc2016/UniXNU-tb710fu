/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TB710FU_GOP_DISPLAY_LAYOUT_H
#define TB710FU_GOP_DISPLAY_LAYOUT_H

#include <stdint.h>

/* On the built-in 3200x2000 panel, WindowServer in 26C5035r pre-rotates
 * the entire desktop, then requests the same 3068x1917 aperture at 90,
 * 180 and 270 degrees. It survives a mode reset and a change of source
 * density. Let the panel present the whole image. Keep crops, transforms,
 * non-desktop aspect ratios and all other destinations unchanged.
 * Run after the ordinary layer, plane and descriptor validation. */
static inline int tb710fu_gop_desktop_inset(uint32_t width, uint32_t height,
                                             const uint32_t src[4], const uint32_t dst[4],
                                             const uint32_t options[3])
{
    if (width != 3200u || height != 2000u || !src || !dst || !options ||
        dst[2] != 3068u || dst[3] != 1917u || dst[0] > width - dst[2] ||
        dst[1] > height - dst[3] || options[0] || options[1] || options[2] ||
        src[0] || src[1] || !src[2] || !src[3]) return 0;
    /* Only the native and installed 16:10 HiDPI source modes. */
    return (src[2] == 3200u && src[3] == 2000u) ||
           (src[2] == 2048u && src[3] == 1280u) ||
           (src[2] == 1920u && src[3] == 1200u);
}

/* Resolve the byte range occupied by one IOSurface plane in its backing
 * descriptor. IOSurface plane base is relative to the descriptor mapping. */
static inline int tb710fu_gop_plane_span(uint64_t base_offset, uint64_t stride,
                                         uint32_t height, uint64_t descriptor_bytes,
                                         uint64_t *out_offset, uint64_t *out_bytes)
{
    uint64_t span;

    if (height == 0u || stride == 0u || stride > UINT64_MAX / height) return 0;
    span = stride * height;
    if (base_offset > descriptor_bytes || span > descriptor_bytes - base_offset) return 0;
    if (out_offset) *out_offset = base_offset;
    if (out_bytes) *out_bytes = descriptor_bytes - base_offset;
    return 1;
}

/* The direct mapper accepts at most 8192 4 KiB pages per slot.
 * The SSPP stride occupies only the low 16 bits of its register. */
static inline int tb710fu_gop_direct_layout(uint64_t stride, uint64_t descriptor_bytes)
{
    return stride != 0u && stride <= UINT16_MAX &&
           descriptor_bytes != 0u && descriptor_bytes <= 8192ull * 4096u;
}

/* The direct display path maps the complete descriptor and then starts the
 * DPU at the plane base. Keep the narrow hardware address conversion checked. */
static inline int tb710fu_gop_plane_iova(uint64_t iova, uint64_t base_offset,
                                         uint64_t descriptor_bytes, uint32_t *out_address)
{
    if (!out_address || iova == 0u || iova > UINT32_MAX ||
        base_offset >= descriptor_bytes || base_offset > UINT32_MAX - iova) return 0;
    *out_address = (uint32_t)(iova + base_offset);
    return 1;
}

#endif /* TB710FU_GOP_DISPLAY_LAYOUT_H */
