/*
crn_decode.h - C interface to the CRN (crunch) transcoder in
crn_decode.cpp. Transcodes level 0 of a .crn file to raw DXTn blocks;
the caller decodes the blocks to RGBA with bcdec (see common/imagelib.c).

Format ids are the crn_format enum values from crnlib.h:
cCRNFmtDXT1 = 0, cCRNFmtDXT3 = 1, cCRNFmtDXT5 = 2, then the swizzled
DXT5 derivatives, DXN_XY/YX, DXT5A, ETC1.
*/
#ifndef CRN_DECODE_H
#define CRN_DECODE_H

#ifdef __cplusplus
extern "C" {
#endif

/* Transcodes mip level 0 of a .crn buffer into a malloc'd DXTn block
   buffer (blocks_x * blocks_y * block_size bytes). Returns 1 on success.
   out_format receives the crn_format enum value. */
int CRN_TranscodeLevel0(const unsigned char *data, unsigned data_size,
                        unsigned char **out_dxt, unsigned *out_w, unsigned *out_h,
                        unsigned *out_block_size, int *out_format);

#ifdef __cplusplus
}
#endif

#endif /* CRN_DECODE_H */
