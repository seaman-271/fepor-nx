// Native THP video decode interface (FFmpeg software THP decoder).
// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef FEPOR_NXTHP_H
#define FEPOR_NXTHP_H

#ifdef __cplusplus
extern "C" {
#endif

// Decode one THP video frame at `file` (FF D8 ... marker stream) into GX_TF_I8
// tiled Y/U/V plane buffers. Returns 0 on success, negative on error.
int nxthp_decode(const void* file, int file_len, void* tileY, void* tileU, void* tileV, int* out_w, int* out_h);
void nxthp_close(void);

#ifdef __cplusplus
}
#endif

#endif
