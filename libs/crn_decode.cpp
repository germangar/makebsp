/*
crn_decode.cpp - CRN (crunch) transcode wrapper for makebsp.

Vampirized from q3map2's image.cpp LoadCRNBuffer (GetCRNImageSize /
ConvertCRNtoRGBA), but built on the header-only transcoder
(crn_decomp.h, public domain) instead of the full crnlib: the transcoder
emits raw DXTn blocks, and the DXTn -> RGBA decode is done by the
caller with bcdec (same as the KTX path in common/imagelib.c).

Only the FIRST mip level is transcoded - that is all the compiler needs.

Note: crn_decomp.h documents that gcc builds should disable strict
aliasing; scoped to this TU only.
*/
#if defined(__GNUC__)
#pragma GCC optimize("no-strict-aliasing")
#endif

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "crn_decomp.h"
#include "crn_decode.h"

extern "C" int CRN_TranscodeLevel0(const unsigned char *data, unsigned data_size,
                                   unsigned char **out_dxt, unsigned *out_w, unsigned *out_h,
                                   unsigned *out_block_size, int *out_format)
{
    *out_dxt = NULL;
    *out_w = 0;
    *out_h = 0;
    *out_block_size = 0;
    *out_format = (int)cCRNFmtInvalid; /* global enum from crnlib.h */

    if (!data || data_size < 36)
        return 0;

    crnd::crn_texture_info ti;
    ti.m_struct_size = sizeof(ti);
    if (!crnd::crnd_get_texture_info(data, data_size, &ti))
        return 0;
    if (ti.m_width == 0 || ti.m_height == 0)
        return 0;

    crnd::crnd_unpack_context ctx = crnd::crnd_unpack_begin(data, data_size);
    if (!ctx)
        return 0;

    const unsigned blocks_x = (ti.m_width + 3) >> 2;
    const unsigned blocks_y = (ti.m_height + 3) >> 2;
    const unsigned row_pitch = blocks_x * ti.m_bytes_per_block;
    const unsigned dst_size = row_pitch * blocks_y;

    unsigned char *dxt = (unsigned char *)malloc(dst_size);
    if (!dxt)
    {
        crnd::crnd_unpack_end(ctx);
        return 0;
    }

    void *pDst[1] = { dxt };
    if (!crnd::crnd_unpack_level(ctx, pDst, dst_size, row_pitch, 0))
    {
        free(dxt);
        crnd::crnd_unpack_end(ctx);
        return 0;
    }
    crnd::crnd_unpack_end(ctx);

    *out_dxt = dxt;
    *out_w = ti.m_width;
    *out_h = ti.m_height;
    *out_block_size = ti.m_bytes_per_block;
    *out_format = (int)ti.m_format;
    return 1;
}
