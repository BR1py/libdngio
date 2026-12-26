#ifndef LIBDNGIO_OPENCL_H
#define LIBDNGIO_OPENCL_H

#include "libdngio.h"
#include <CL/cl.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dngio_opencl dngio_opencl;

/* Build the kernel once for a caller-provided queue. The library retains the
 * queue until dngio_opencl_free. */
dngio_status dngio_opencl_create(cl_command_queue queue, dngio_opencl **backend);
void dngio_opencl_free(dngio_opencl *backend);

/* Apply the same plan to a ready, writable device buffer and wait for the
 * kernel to finish. The caller manages uploads and downloads. On a device
 * failure the buffer may be incomplete, and applied is only set on success. */
dngio_status dngio_opencl_apply_stage2_u16(const dngio_opencl *backend,
                                         const dngio_stage2_plan *plan, cl_mem samples,
                                         uint32_t *applied);

/* Apply an ordered list to a ready, writable device buffer. The buffer
 * stays on the device. Lists containing an unsupported opcode return
 * DNGIO_UNSUPPORTED before any samples change. A device error may leave
 * the buffer partially corrected. Stride counts samples per pixel. */
dngio_status dngio_opencl_apply_opcodes_u16(const dngio_opencl *backend, const dngio_opcode_plan *plan,
                                           cl_mem samples, uint32_t pixel_stride, uint32_t *applied);
dngio_status dngio_opencl_apply_stage3_f32(const dngio_opencl *backend, const dngio_opcode_plan *plan,
                                          cl_mem samples, uint32_t pixel_stride, uint32_t *applied);

#ifdef __cplusplus
}
#endif
#endif
