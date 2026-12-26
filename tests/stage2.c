#include "libdngio.h"

#ifdef DNGIO_TEST_OPENCL
#define CL_TARGET_OPENCL_VERSION 120
#include "libdngio_opencl.h"
#endif

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { \
  if(!(condition)) { fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while(0)

static void put32(uint8_t *bytes, uint32_t value)
{
  for(unsigned i = 0; i < 4; ++i) bytes[i] = (uint8_t)(value >> (24 - 8 * i));
}

#ifdef DNGIO_TEST_OPENCL
#include <math.h>
#include <stdlib.h>

static void put_real(uint8_t *bytes, double value)
{
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  put32(bytes, bits >> 32);
  put32(bytes + 4, bits);
}

static int check_opcodes(dngio_opencl *backend, cl_context context, cl_command_queue queue)
{
  enum { WIDTH = 16, HEIGHT = 12, STRIDE = 4, COUNT = WIDTH * HEIGHT * STRIDE,
         GAIN_SIZE = 92, VIGNETTE_SIZE = 56, LINE_SIZE = 44, TABLE_SIZE = 42,
         LIST_SIZE = 4 + 4 * 16 + GAIN_SIZE + VIGNETTE_SIZE + LINE_SIZE + TABLE_SIZE };
  uint8_t list[LIST_SIZE + 32] = {0};
  put32(list, 4);
  put32(list + 4, 9);
  put32(list + 8, 0x01030000);
  put32(list + 16, GAIN_SIZE);
  uint8_t *params = list + 20;
  const uint32_t area[] = {1, 2, HEIGHT, WIDTH - 1, 0, 3, 2, 3};
  for(unsigned i = 0; i < 8; ++i) put32(params + 4 * i, area[i]);
  put32(params + 32, 2);
  put32(params + 36, 2);
  put_real(params + 40, 0.6);
  put_real(params + 48, 0.56);
  put_real(params + 56, 0.2);
  put_real(params + 64, 0.17);
  put32(params + 72, 1);
  const uint32_t gains[] = {0x3f800000, 0x3fc00000, 0x3f400000, 0x40000000};
  for(unsigned i = 0; i < 4; ++i) put32(params + 76 + 4 * i, gains[i]);
  uint8_t *next = params + GAIN_SIZE;
  put32(next, 3);
  put32(next + 4, 0x01030000);
  put32(next + 12, VIGNETTE_SIZE);
  put_real(next + 16, 0.35);
  put_real(next + 56, 0.43);
  put_real(next + 64, 0.56);
  next += 16 + VIGNETTE_SIZE;
  put32(next, 10);
  put32(next + 4, 0x01030000);
  put32(next + 12, LINE_SIZE);
  const uint32_t line[] = {0, 1, 4, WIDTH, 1, 2, 2, 3, 2, 0x41c80000, 0xc2340000};
  for(unsigned i = 0; i < 11; ++i) put32(next + 16 + i * 4, line[i]);
  next += 16 + LINE_SIZE;
  put32(next, 7);
  put32(next + 4, 0x01030000);
  put32(next + 12, TABLE_SIZE);
  const uint32_t table[] = {2, 1, 5, 6, 2, 1, 2, 2, 3};
  for(unsigned i = 0; i < 9; ++i) put32(next + 16 + i * 4, table[i]);
  next[53] = 100;
  next[55] = 200;
  next[57] = 250;

  dngio_opcode_plan *plan;
  CHECK(dngio_prepare_opcodes_u16(list, LIST_SIZE, 3, WIDTH, HEIGHT, 3, 1.15, &plan) == DNGIO_OK);
  uint16_t source[COUNT], expected[COUNT];
  float linear[COUNT], expected_float[COUNT];
  for(unsigned i = 0; i < COUNT; ++i)
  {
    source[i] = expected[i] = (uint16_t)(i * 97);
    linear[i] = expected_float[i] = 2.5f * source[i] / 65535 - 0.2f;
  }
  cl_int error;
  cl_mem buffer = clCreateBuffer(context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof(source), source, &error);
  CHECK(error == CL_SUCCESS);
  cl_mem rgb = clCreateBuffer(context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof(linear), linear, &error);
  CHECK(error == CL_SUCCESS);
  uint32_t applied = 0;
  CHECK(dngio_opencl_apply_stage3_f32(backend, plan, buffer, STRIDE, &applied) == DNGIO_INVALID_ARGUMENT);
  CHECK(dngio_opencl_apply_opcodes_u16(backend, plan, buffer, STRIDE, &applied) == DNGIO_OK);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_3);
  CHECK(dngio_opencl_apply_opcodes_u16(backend, plan, buffer, STRIDE, &applied) == DNGIO_INVALID_ARGUMENT);
  CHECK(clEnqueueReadBuffer(queue, buffer, CL_TRUE, 0, sizeof(source), source, 0, NULL, NULL) == CL_SUCCESS);
  applied = 0;
  CHECK(dngio_apply_opcodes_u16(plan, expected, COUNT, STRIDE, &applied) == DNGIO_OK);
  for(unsigned i = 0; i < COUNT; ++i)
    CHECK(abs((int)source[i] - expected[i]) <= (i % STRIDE == 3 ? 0 : 1));
  applied = 0;
  CHECK(dngio_opencl_apply_stage3_f32(backend, plan, rgb, STRIDE, &applied) == DNGIO_OK);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_3);
  CHECK(clEnqueueReadBuffer(queue, rgb, CL_TRUE, 0, sizeof(linear), linear, 0, NULL, NULL) == CL_SUCCESS);
  applied = 0;
  CHECK(dngio_apply_stage3_f32(plan, expected_float, COUNT, STRIDE, &applied) == DNGIO_OK);
  for(unsigned i = 0; i < COUNT; ++i)
    CHECK(fabsf(linear[i] - expected_float[i]) <= (i % STRIDE == 3 ? 0 : 0.000002f));
  dngio_free_opcodes(plan);

  put32(list, 5);
  put32(list + LIST_SIZE, 6);
  put32(list + LIST_SIZE + 4, 0x01030000);
  put32(list + LIST_SIZE + 12, 16);
  put32(list + LIST_SIZE + 24, HEIGHT - 1);
  put32(list + LIST_SIZE + 28, WIDTH - 1);
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 3, WIDTH, HEIGHT, 3, 1.15, &plan) == DNGIO_OK);
  applied = 0;
  CHECK(dngio_opencl_apply_stage3_f32(backend, plan, rgb, STRIDE, &applied) == DNGIO_UNSUPPORTED);
  CHECK(!applied);
  CHECK(clEnqueueReadBuffer(queue, rgb, CL_TRUE, 0, sizeof(linear), expected_float, 0, NULL, NULL) == CL_SUCCESS);
  CHECK(memcmp(expected_float, linear, sizeof(linear)) == 0);
  dngio_free_opcodes(plan);
  clReleaseMemObject(rgb);
  clReleaseMemObject(buffer);
  return 0;
}

static int check_opencl(const dngio_stage2_plan *plan, uint16_t *input, const uint16_t *expected,
                        size_t count, const uint8_t *opcodes, size_t opcode_bytes)
{
  cl_uint platforms;
  const cl_int platform_status = clGetPlatformIDs(0, NULL, &platforms);
  if(platform_status != CL_SUCCESS || !platforms) return 77;
  cl_platform_id platform;
  CHECK(clGetPlatformIDs(1, &platform, NULL) == CL_SUCCESS);
  cl_device_id device;
  if(clGetDeviceIDs(platform, CL_DEVICE_TYPE_GPU, 1, &device, NULL) == CL_DEVICE_NOT_FOUND)
    if(clGetDeviceIDs(platform, CL_DEVICE_TYPE_CPU, 1, &device, NULL) != CL_SUCCESS) return 77;
  cl_int error;
  cl_context context = clCreateContext(NULL, 1, &device, NULL, NULL, &error);
  CHECK(error == CL_SUCCESS);
  cl_command_queue_properties properties;
  CHECK(clGetDeviceInfo(device, CL_DEVICE_QUEUE_PROPERTIES, sizeof(properties), &properties, NULL) == CL_SUCCESS);
  cl_command_queue queue = clCreateCommandQueue(context, device,
                             properties & CL_QUEUE_OUT_OF_ORDER_EXEC_MODE_ENABLE, &error);
  CHECK(error == CL_SUCCESS);
  dngio_opencl *backend;
  CHECK(dngio_opencl_create(queue, &backend) == DNGIO_OK);
  const size_t bytes = count * sizeof(*input);
  cl_mem buffer = clCreateBuffer(context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, bytes, input, &error);
  CHECK(error == CL_SUCCESS);
  dngio_opcode_plan *ordered;
  CHECK(dngio_prepare_opcodes_u16(opcodes, opcode_bytes, 2, 5, 4, 1, 1, &ordered) == DNGIO_OK);
  uint32_t applied = 0;
  CHECK(dngio_opencl_apply_opcodes_u16(backend, ordered, buffer, 1, &applied) == DNGIO_OK);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_2);
  uint16_t scanned[20];
  CHECK(clEnqueueReadBuffer(queue, buffer, CL_TRUE, 0, bytes, scanned, 0, NULL, NULL) == CL_SUCCESS);
  CHECK(memcmp(scanned, expected, bytes) == 0);
  CHECK(clEnqueueWriteBuffer(queue, buffer, CL_TRUE, 0, bytes, input, 0, NULL, NULL) == CL_SUCCESS);
  dngio_free_opcodes(ordered);
  applied = 0;
  CHECK(dngio_opencl_apply_stage2_u16(backend, plan, buffer, &applied) == DNGIO_OK);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_2);
  CHECK(dngio_opencl_apply_stage2_u16(backend, plan, buffer, &applied) == DNGIO_INVALID_ARGUMENT);
  CHECK(clEnqueueReadBuffer(queue, buffer, CL_TRUE, 0, bytes, input, 0, NULL, NULL) == CL_SUCCESS);
  CHECK(memcmp(input, expected, bytes) == 0);
  clReleaseMemObject(buffer);
  CHECK(check_opcodes(backend, context, queue) == 0);
  dngio_opencl_free(backend);
  clReleaseCommandQueue(queue);
  clReleaseContext(context);
  return 0;
}
#endif

int main(void)
{
  /* Vary both pitches and leave a border around the correction. */
  const uint32_t fields[] = {1, 8, 0x01030000, 0, 52, 1, 1, 4, 5, 0, 1, 2, 3, 1,
                             0x3ff00000, 0, 0xbff00000, 0};
  uint8_t opcodes[sizeof(fields)];
  for(unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i)
    put32(opcodes + 4 * i, fields[i]);

  dngio_stage2_plan *plan;
  CHECK(dngio_prepare_stage2_u16(opcodes, sizeof(opcodes) - 1, 5, 4, &plan)
        == DNGIO_INVALID_ARGUMENT && !plan);
  put32(opcodes, 2);
  CHECK(dngio_prepare_stage2_u16(opcodes, sizeof(opcodes), 5, 4, &plan)
        == DNGIO_UNSUPPORTED && !plan);
  put32(opcodes, 1);
  CHECK(dngio_prepare_stage2_u16(opcodes, sizeof(opcodes), 5, 4, &plan) == DNGIO_OK);

  uint16_t source[20], corrected[20];
  for(unsigned i = 0; i < 20; ++i) source[i] = corrected[i] = (uint16_t)(4000 * i);
  uint32_t applied = 0;
  CHECK(dngio_apply_stage2_u16(plan, corrected, 19, &applied) == DNGIO_INVALID_ARGUMENT && !applied);
  CHECK(dngio_apply_stage2_u16(plan, corrected, 20, &applied) == DNGIO_OK);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_2);
  CHECK(dngio_apply_stage2_u16(plan, corrected, 20, &applied) == DNGIO_INVALID_ARGUMENT);
  for(unsigned i = 0; i < 20; ++i)
  {
    const unsigned y = i / 5, x = i % 5;
    const int selected = (y == 1 || y == 3) && (x == 1 || x == 4);
    CHECK(corrected[i] == (selected ? 65535 - source[i] : source[i]));
  }
#ifdef DNGIO_TEST_OPENCL
  const int status = check_opencl(plan, source, corrected, 20, opcodes, sizeof(opcodes));
  dngio_free_stage2(plan);
  return status;
#else
  dngio_free_stage2(plan);
  return 0;
#endif
}
