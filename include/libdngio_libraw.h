#ifndef DNGIO_LIBRAW_H
#define DNGIO_LIBRAW_H

#include <libraw/libraw.h>
#include "libdngio.h"

#define DNGIO_LIBRAW_SKIP_LENS_CORRECTIONS 1

#ifdef __cplusplus
extern "C" {
#endif

/* Call after libraw_open_file or libraw_open_buffer. A supported image can
 * be decoded through the ordinary libraw_unpack entry point. A supported
 * mosaic's Stage 3 GainMap is left for the caller to apply after demosaicing. */
int dngio_libraw_supports_dng(libraw_data_t *raw);

/* After opening a DNG and before preparing or unpacking it, skip optical
 * warp and vignetting opcodes and Stage 3 gain maps. */
dngio_status dngio_libraw_skip_lens_corrections(libraw_data_t *raw);

/* Call after opening a supported mosaic and before libraw_unpack. On
 * success, the caller owns the Stage 3 plan and is responsible for applying
 * it after demosaicing the full Stage 2 active area, before the default crop.
 * Release the plan with dngio_free_opcodes. After skipping lens corrections,
 * a successful call may return a null plan when all Stage 3 opcodes were skipped. */
dngio_status dngio_libraw_prepare_mosaic_stage3(libraw_data_t *raw, dngio_opcode_plan **stage3);

/* After unpacking, demosaic and apply a prepared plan in linear camera RGB.
 * The packed result is stored in raw->image, with four uint16 samples per
 * pixel. Use dngio_opcode_output_bounds for its dimensions and crop offset. */
dngio_status dngio_libraw_render_mosaic_stage3(libraw_data_t *raw, const dngio_opcode_plan *stage3);

#ifdef DNGIO_LIBRAW_OPENCL
struct dngio_opencl;

/* Call after opening the DNG. The backend is borrowed for this call.
 * Eligible GainMap and radial vignette lists run on OpenCL when resources
 * permit. Other compatible lists can share that transfer. The optional
 * offloaded mask contains the opcode lists
 * completed on the device. Returns the LibRaw unpack status. */
int dngio_libraw_unpack_opencl(libraw_data_t *raw, const struct dngio_opencl *backend, uint32_t *offloaded);
#endif

#ifdef __cplusplus
}
#endif
#endif
