#ifndef DNGIO_OPENCL_INTERNAL_H
#define DNGIO_OPENCL_INTERNAL_H

#include "libdngio_opencl.h"

dngio_status dngio_opencl_apply_import_u16(const dngio_opencl *backend,
                                          const dngio_opcode_plan *first,
                                          const dngio_opcode_plan *second,
                                          uint16_t *samples, size_t capacity, unsigned stride,
                                          size_t host_scratch_limit, uint32_t *applied);

#endif
