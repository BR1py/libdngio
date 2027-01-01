#include "libdngio_libraw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DNGIO_LIBRAW_OPENCL
#define CL_TARGET_OPENCL_VERSION 120
#include "libdngio_opencl.h"
#endif

static int unpack(libraw_data_t *raw, const char *path, int stage3, int skip_stage3)
{
  dngio_opcode_plan *plan = NULL;
  int result = libraw_open_file(raw, path);
  if(!result && skip_stage3 && dngio_libraw_skip_lens_corrections(raw) != DNGIO_OK)
    result = LIBRAW_FILE_UNSUPPORTED;
  if(!result && (stage3 || skip_stage3) && dngio_libraw_prepare_mosaic_stage3(raw, &plan) != DNGIO_OK)
    result = LIBRAW_FILE_UNSUPPORTED;
  if(!result && !dngio_libraw_supports_dng(raw)) result = LIBRAW_FILE_UNSUPPORTED;
  if(!result) result = libraw_unpack(raw);
  if(!result && ((!raw->rawdata.raw_image && !raw->rawdata.color3_image && !raw->rawdata.color4_image)
                 || (raw->process_warnings & LIBRAW_WARN_DNGSDK_PROCESSED)))
    result = LIBRAW_DATA_ERROR;
  if(!result && stage3 && (dngio_libraw_render_mosaic_stage3(raw, plan) != DNGIO_OK
                           || !(raw->process_warnings & LIBRAW_WARN_DNG_STAGE3_APPLIED)))
    result = LIBRAW_DATA_ERROR;
  // The generated fixture has a defective center pixel and a Stage 3 warp.
  if(!result && skip_stage3 && (plan || (raw->process_warnings & LIBRAW_WARN_DNG_STAGE3_APPLIED)
                               || !raw->rawdata.raw_image || raw->sizes.raw_width != 64
                               || raw->sizes.raw_height != 64 || !raw->rawdata.raw_image[32 * 64 + 32]))
    result = LIBRAW_DATA_ERROR;
  dngio_free_opcodes(plan);
  if(result) fprintf(stderr, "%s: %s\n", path, libraw_strerror(result));
  return result;
}

#ifdef DNGIO_LIBRAW_OPENCL
static const uint16_t *pixels(const libraw_data_t *raw, unsigned *channels)
{
  if(raw->rawdata.raw_image)
  {
    *channels = 1;
    return raw->rawdata.raw_image;
  }
  if(raw->rawdata.color3_image)
  {
    *channels = 3;
    return &raw->rawdata.color3_image[0][0];
  }
  if(raw->rawdata.color4_image)
  {
    *channels = 4;
    return &raw->rawdata.color4_image[0][0];
  }
  return NULL;
}

static int check_opencl(const libraw_data_t *cpu, const char *path)
{
  cl_platform_id platform;
  if(clGetPlatformIDs(1, &platform, NULL) != CL_SUCCESS) return 77;
  cl_device_id device;
  if(clGetDeviceIDs(platform, CL_DEVICE_TYPE_GPU, 1, &device, NULL) != CL_SUCCESS
     && clGetDeviceIDs(platform, CL_DEVICE_TYPE_CPU, 1, &device, NULL) != CL_SUCCESS)
    return 77;
  cl_int error;
  cl_context context = clCreateContext(NULL, 1, &device, NULL, NULL, &error);
  if(error != CL_SUCCESS) return 1;
  cl_command_queue queue = clCreateCommandQueue(context, device, 0, &error);
  dngio_opencl *backend = NULL;
  libraw_data_t *gpu = libraw_init(0);
  uint32_t offloaded = 0;
  int result = 1;
  if(error == CL_SUCCESS && gpu && dngio_opencl_create(queue, &backend) == DNGIO_OK
     && libraw_open_file(gpu, path) == 0 && dngio_libraw_unpack_opencl(gpu, backend, &offloaded) == 0)
  {
    unsigned cpu_channels = 0, gpu_channels = 0;
    const uint16_t *a = pixels(cpu, &cpu_channels), *b = pixels(gpu, &gpu_channels);
    if(a && b && cpu_channels == gpu_channels && cpu->sizes.raw_width == gpu->sizes.raw_width
       && cpu->sizes.raw_height == gpu->sizes.raw_height && cpu->process_warnings == gpu->process_warnings)
    {
      const size_t count = (size_t)cpu->sizes.raw_width * cpu->sizes.raw_height * cpu_channels;
      unsigned largest = 0;
      for(size_t i = 0; i < count; ++i)
      {
        const unsigned delta = abs((int)a[i] - (int)b[i]);
        if(delta > largest) largest = delta;
      }
      printf("OpenCL stage mask %#x, maximum CPU difference %u\n", offloaded, largest);
      result = largest > (offloaded ? 2U : 0U);
    }
  }
  if(gpu) libraw_close(gpu);
  dngio_opencl_free(backend);
  if(queue) clReleaseCommandQueue(queue);
  clReleaseContext(context);
  return result;
}
#endif

int main(int argc, char **argv)
{
  const int opencl = argc == 3 && !strcmp(argv[2], "--opencl");
  const int stage3 = argc == 3 && !strcmp(argv[2], "--stage3");
  const int skip_stage3 = argc == 3 && !strcmp(argv[2], "--skip-stage3");
  if(argc != 2 && !opencl && !stage3 && !skip_stage3) return 2;
  libraw_data_t *raw = libraw_init(0);
  if(!raw) return 2;
  int result = unpack(raw, argv[1], stage3, skip_stage3) != 0;
#ifdef DNGIO_LIBRAW_OPENCL
  if(!result && opencl) result = check_opencl(raw, argv[1]);
#else
  if(opencl) result = 77;
#endif
  libraw_close(raw);
  return result;
}
