#define CL_TARGET_OPENCL_VERSION 120
#include "opencl.h"
#include "opcodes.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <new>

namespace
{
constexpr char source[] = R"CLC(
__kernel void map_polynomial(__global ushort *samples, __global const ushort *table,
                             uint width, uint top, uint left, uint row_pitch, uint col_pitch)
{
  const size_t y = top + get_global_id(1) * row_pitch;
  const size_t x = left + get_global_id(0) * col_pitch;
  const size_t i = y * width + x;
  samples[i] = table[samples[i]];
}

#pragma OPENCL FP_CONTRACT OFF
typedef struct
{
  uint width, stride, top, left, row_pitch, col_pitch, plane, planes;
  uint operation, floating, first, second;
  float factor;
} Correction;

typedef struct { uint low, high; float fraction; } GridPoint;

__kernel void correct(__global uchar *samples, __global const uchar *data,
                      __global const uchar *coordinates, Correction c)
{
  const size_t row = get_global_id(1), col = get_global_id(0);
  const size_t x = c.left + col * c.col_pitch, y = c.top + row * c.row_pitch;
  const size_t pixel = (y * c.width + x) * c.stride;
  __global const float *factors = (__global const float *)data;
  __global const ushort *table = (__global const ushort *)data;
  __global const GridPoint *grid = (__global const GridPoint *)coordinates;
  float gain = 1.0f, offset = 0.0f;
  if(c.operation == 1) // Vignette
  {
    __global const int *radial = (__global const int *)coordinates;
    const long dx = radial[col], dy = radial[get_global_size(0) + row];
    const long index = min((long)65536, (dx * dx + dy * dy + 32768) / 65536);
    gain = table[index] * c.factor;
  }
  else if(c.operation == 2) // Row or column adjustment
  {
    const float value = factors[c.first ? row : col];
    if(c.second) gain = value;
    else offset = value * c.factor;
  }

  for(uint plane = c.plane; plane < c.plane + c.planes; ++plane)
  {
    const size_t i = pixel + plane;
    __global float *fp = (__global float *)samples;
    __global ushort *up = (__global ushort *)samples;
    const float value = c.floating ? fp[i] : up[i];
    float result;
    if(c.operation == 0) // Lookup table
    {
      if(c.floating && isnan(value)) continue;
      const uint code = c.floating ? (uint)(clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f)
                                   : (uint)value;
      result = table[min(code, c.first)] * c.factor;
    }
    else if(c.operation == 3) // GainMap
    {
      const GridPoint gx = grid[col], gy = grid[get_global_size(0) + row];
      const uint p = min(plane, c.second - 1);
      const size_t t = (size_t)gy.low * c.first, b = (size_t)gy.high * c.first;
      const float tl = factors[(t + gx.low) * c.second + p];
      const float bl = factors[(b + gx.low) * c.second + p];
      const float tr = factors[(t + gx.high) * c.second + p];
      const float br = factors[(b + gx.high) * c.second + p];
      const float left = tl * (1.0f - gy.fraction) + bl * gy.fraction;
      const float right = tr * (1.0f - gy.fraction) + br * gy.fraction;
      result = value * (left * (1.0f - gx.fraction) + right * gx.fraction);
    }
    else
      result = value * gain + offset;
    if(c.floating) fp[i] = result;
    else up[i] = (ushort)(clamp(result, 0.0f, 65535.0f) + 0.5f);
  }
}
)CLC";

using DeviceBuffer = std::unique_ptr<_cl_mem, decltype(&clReleaseMemObject)>;

DeviceBuffer upload(cl_context context, const void *data, size_t size)
{
  return {clCreateBuffer(context, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, size,
                         const_cast<void *>(data), nullptr), clReleaseMemObject};
}

bool valid_buffer(cl_mem samples, cl_context expected, size_t needed)
{
  size_t bytes;
  cl_mem_object_type type;
  cl_mem_flags flags;
  cl_context context;
  return clGetMemObjectInfo(samples, CL_MEM_TYPE, sizeof(type), &type, nullptr) == CL_SUCCESS
      && clGetMemObjectInfo(samples, CL_MEM_FLAGS, sizeof(flags), &flags, nullptr) == CL_SUCCESS
      && clGetMemObjectInfo(samples, CL_MEM_CONTEXT, sizeof(context), &context, nullptr) == CL_SUCCESS
      && clGetMemObjectInfo(samples, CL_MEM_SIZE, sizeof(bytes), &bytes, nullptr) == CL_SUCCESS
      && type == CL_MEM_OBJECT_BUFFER && context == expected
      && !(flags & (CL_MEM_READ_ONLY | CL_MEM_WRITE_ONLY)) && bytes >= needed;
}

struct Correction
{
  cl_uint width, stride, top, left, row_pitch = 1, col_pitch = 1, plane = 0, planes;
  cl_uint operation = 0, floating, first = 0, second = 0;
  cl_float factor = 1;
};
static_assert(sizeof(Correction) == 13 * sizeof(cl_uint));
static_assert(sizeof(dngio::GridPoint) == 3 * sizeof(cl_uint));

struct Pending
{
  std::unique_ptr<_cl_event, decltype(&clReleaseEvent)> event{nullptr, clReleaseEvent};

  cl_int wait()
  {
    const auto last = event.get();
    const auto status = last ? clWaitForEvents(1, &last) : CL_SUCCESS;
    event.reset();
    return status;
  }

  ~Pending() { wait(); }
};

bool supports_list(const dngio_opcode_plan &plan, bool floating)
{
  using namespace dngio;
  return std::none_of(plan.ops.begin(), plan.ops.end(), [floating](const Opcode &opcode)
  {
    return std::holds_alternative<Trim>(opcode) || std::holds_alternative<Warp>(opcode)
           || std::holds_alternative<BadPixels>(opcode)
           || (floating && std::holds_alternative<Polynomial>(opcode));
  });
}

bool benefits_from_upload(const dngio_opcode_plan &plan)
{
  return std::any_of(plan.ops.begin(), plan.ops.end(), [](const dngio::Opcode &opcode)
  {
    return std::holds_alternative<dngio::GainMap>(opcode) || std::holds_alternative<dngio::Vignette>(opcode);
  });
}
}

struct dngio_opencl
{
  cl_command_queue queue;
  cl_context context;
  cl_program program;
};

dngio_status dngio_opencl_create(cl_command_queue queue, dngio_opencl **backend)
{
  if(!backend) return DNGIO_INVALID_ARGUMENT;
  *backend = nullptr;
  if(!queue) return DNGIO_INVALID_ARGUMENT;
  cl_context context;
  cl_device_id device;
  if(clGetCommandQueueInfo(queue, CL_QUEUE_CONTEXT, sizeof(context), &context, nullptr) != CL_SUCCESS
     || clGetCommandQueueInfo(queue, CL_QUEUE_DEVICE, sizeof(device), &device, nullptr) != CL_SUCCESS)
    return DNGIO_OPENCL_ERROR;

  cl_int error;
  const char *code = source;
  std::unique_ptr<_cl_program, decltype(&clReleaseProgram)> program(
      clCreateProgramWithSource(context, 1, &code, nullptr, &error), clReleaseProgram);
  if(error != CL_SUCCESS
     || clBuildProgram(program.get(), 1, &device, "-cl-std=CL1.2", nullptr, nullptr) != CL_SUCCESS)
    return DNGIO_OPENCL_ERROR;

  auto result = std::unique_ptr<dngio_opencl>(new (std::nothrow) dngio_opencl);
  if(!result) return DNGIO_OUT_OF_MEMORY;
  if(clRetainCommandQueue(queue) != CL_SUCCESS) return DNGIO_OPENCL_ERROR;
  *result = {queue, context, program.release()};
  *backend = result.release();
  return DNGIO_OK;
}

void dngio_opencl_free(dngio_opencl *backend)
{
  if(!backend) return;
  clReleaseProgram(backend->program);
  clReleaseCommandQueue(backend->queue);
  delete backend;
}

dngio_status dngio_opencl_apply_stage2_u16(const dngio_opencl *backend,
                                         const dngio_stage2_plan *plan, cl_mem samples,
                                         uint32_t *applied)
{
  if(!backend || !plan || !samples || !applied || (*applied & DNGIO_APPLIED_OPCODE_LIST_2))
    return DNGIO_INVALID_ARGUMENT;
  if(!valid_buffer(samples, backend->context, plan->pixel_count * sizeof(uint16_t)))
    return DNGIO_INVALID_ARGUMENT;

  cl_int error;
  auto table = upload(backend->context, plan->table.data(), sizeof(plan->table));
  if(!table) return DNGIO_OPENCL_ERROR;
  std::unique_ptr<_cl_kernel, decltype(&clReleaseKernel)> kernel(
      clCreateKernel(backend->program, "map_polynomial", &error), clReleaseKernel);
  if(error != CL_SUCCESS) return DNGIO_OPENCL_ERROR;

  const auto lut = table.get();
  const void *args[] = {&samples, &lut, &plan->width, &plan->top, &plan->left,
                        &plan->row_pitch, &plan->col_pitch};
  for(cl_uint i = 0; i < sizeof(args) / sizeof(*args); ++i)
    if(clSetKernelArg(kernel.get(), i, i < 2 ? sizeof(cl_mem) : sizeof(cl_uint), args[i]) != CL_SUCCESS)
      return DNGIO_OPENCL_ERROR;
  const size_t global[] = {plan->columns, plan->rows};
  cl_event event;
  if(clEnqueueNDRangeKernel(backend->queue, kernel.get(), 2, nullptr, global, nullptr, 0, nullptr,
                            &event) != CL_SUCCESS)
    return DNGIO_OPENCL_ERROR;
  error = clWaitForEvents(1, &event);
  clReleaseEvent(event);
  if(error != CL_SUCCESS) return DNGIO_OPENCL_ERROR;

  *applied |= DNGIO_APPLIED_OPCODE_LIST_2;
  return DNGIO_OK;
}

static dngio_status apply_corrections(const dngio_opencl *backend, const dngio_opcode_plan *plan,
                                      cl_mem samples, cl_uint stride, bool floating, uint32_t *applied)
{
  if(!backend || !plan || !samples || !applied || stride < plan->channels
     || (floating && (plan->stage != 3 || plan->channels != 3)))
    return DNGIO_INVALID_ARGUMENT;
  const auto bit = uint32_t(1) << (plan->stage - 1);
  const size_t sample_size = floating ? sizeof(cl_float) : sizeof(cl_ushort);
  if((*applied & bit) || SIZE_MAX / sample_size / stride / plan->width < plan->height
     || !valid_buffer(samples, backend->context, size_t(plan->width) * plan->height * stride * sample_size))
    return DNGIO_INVALID_ARGUMENT;

  if(!supports_list(*plan, floating)) return DNGIO_UNSUPPORTED;

  using namespace dngio;
  try
  {
    std::unique_ptr<_cl_kernel, decltype(&clReleaseKernel)> kernel(
        clCreateKernel(backend->program, "correct", nullptr), clReleaseKernel);
    if(!kernel) return DNGIO_OPENCL_ERROR;
    Pending pending;
    for(const auto &opcode : plan->ops)
    {
      Correction c{plan->width, stride, 0, 0, 1, 1, 0, plan->channels, 0, floating};
      size_t global[] = {plan->width, plan->height};
      DeviceBuffer table(nullptr, clReleaseMemObject), coordinates(nullptr, clReleaseMemObject);
      const auto set_area = [&](const Area &area)
      {
        c.top = area.top;
        c.left = area.left;
        c.row_pitch = area.row_pitch;
        c.col_pitch = area.col_pitch;
        c.plane = area.plane;
        c.planes = area.planes;
        global[0] = 1 + (area.right - 1 - area.left) / area.col_pitch;
        global[1] = 1 + (area.bottom - 1 - area.top) / area.row_pitch;
      };
      if(const auto *poly = std::get_if<Polynomial>(&opcode))
      {
        const auto &p = *poly->values;
        c.top = p.top;
        c.left = p.left;
        c.row_pitch = p.row_pitch;
        c.col_pitch = p.col_pitch;
        c.plane = poly->plane;
        c.planes = poly->planes;
        c.first = UINT16_MAX;
        global[0] = p.columns;
        global[1] = p.rows;
        table = upload(backend->context, p.table.data(), sizeof(p.table));
      }
      else if(const auto *map = std::get_if<MapTable>(&opcode))
      {
        set_area(map->area);
        c.first = cl_uint(map->values.size() - 1);
        c.factor = floating ? 1.0f / UINT16_MAX : 1.0f;
        table = upload(backend->context, map->values.data(), map->values.size() * sizeof(uint16_t));
      }
      else if(const auto *line = std::get_if<LineAdjustment>(&opcode))
      {
        set_area(line->area);
        c.operation = 2;
        c.first = line->rows;
        c.second = line->scale;
        c.factor = floating ? 1.0f / UINT16_MAX : 1.0f;
        table = upload(backend->context, line->values.data(), line->values.size() * sizeof(float));
      }
      else if(const auto *vignette = std::get_if<Vignette>(&opcode))
      {
        c.operation = 1;
        c.factor = std::ldexp(1.0f, -int(vignette->gain_bits));
        std::vector<cl_int> axes;
        axes.reserve(global[0] + global[1]);
        for(size_t x = 0; x < global[0]; ++x)
          axes.push_back(cl_int(std::llround(65536 * (x + 0.5 - vignette->center_x) / vignette->radius)));
        for(size_t y = 0; y < global[1]; ++y)
          axes.push_back(cl_int(std::llround(65536 * ((y + 0.5 - vignette->center_y) / vignette->aspect)
                                          / vignette->radius)));
        table = upload(backend->context, vignette->gains.data(), vignette->gains.size() * sizeof(uint16_t));
        coordinates = upload(backend->context, axes.data(), axes.size() * sizeof(cl_int));
        if(!coordinates) return DNGIO_OPENCL_ERROR;
      }
      else
      {
        const auto &gain = std::get<GainMap>(opcode);
        set_area(gain);
        c.operation = 3;
        c.first = gain.cols;
        c.second = gain.map_planes;
        std::vector<GridPoint> axes;
        axes.reserve(global[0] + global[1]);
        for(size_t x = 0; x < global[0]; ++x)
          axes.push_back(map_point(c.left + x * c.col_pitch, plan->width,
                                   gain.cols, gain.origin_x, gain.spacing_x));
        for(size_t y = 0; y < global[1]; ++y)
          axes.push_back(map_point(c.top + y * c.row_pitch, plan->height,
                                   gain.rows, gain.origin_y, gain.spacing_y));
        table = upload(backend->context, gain.gains.data(), gain.gains.size() * sizeof(float));
        coordinates = upload(backend->context, axes.data(), axes.size() * sizeof(GridPoint));
        if(!coordinates) return DNGIO_OPENCL_ERROR;
      }
      if(!table) return DNGIO_OPENCL_ERROR;
      const auto values = table.get(), axes = coordinates ? coordinates.get() : values;
      if(clSetKernelArg(kernel.get(), 0, sizeof(samples), &samples) != CL_SUCCESS
         || clSetKernelArg(kernel.get(), 1, sizeof(values), &values) != CL_SUCCESS
         || clSetKernelArg(kernel.get(), 2, sizeof(axes), &axes) != CL_SUCCESS
         || clSetKernelArg(kernel.get(), 3, sizeof(c), &c) != CL_SUCCESS)
        return DNGIO_OPENCL_ERROR;
      const auto dependency = pending.event.get();
      cl_event event;
      if(clEnqueueNDRangeKernel(backend->queue, kernel.get(), 2, nullptr, global, nullptr,
                                dependency ? 1 : 0, dependency ? &dependency : nullptr, &event) != CL_SUCCESS)
        return DNGIO_OPENCL_ERROR;
      pending.event.reset(event);
    }
    if(pending.wait() != CL_SUCCESS)
      return DNGIO_OPENCL_ERROR;
  }
  catch(const std::bad_alloc &)
  {
    return DNGIO_OUT_OF_MEMORY;
  }
  *applied |= bit;
  return DNGIO_OK;
}

dngio_status dngio_opencl_apply_opcodes_u16(const dngio_opencl *backend, const dngio_opcode_plan *plan,
                                           cl_mem samples, uint32_t stride, uint32_t *applied)
{
  return apply_corrections(backend, plan, samples, stride, false, applied);
}

dngio_status dngio_opencl_apply_stage3_f32(const dngio_opencl *backend, const dngio_opcode_plan *plan,
                                          cl_mem samples, uint32_t stride, uint32_t *applied)
{
  return apply_corrections(backend, plan, samples, stride, true, applied);
}

dngio_status dngio_opencl_apply_import_u16(const dngio_opencl *backend,
                                          const dngio_opcode_plan *first,
                                          const dngio_opcode_plan *second,
                                          uint16_t *samples, size_t capacity, unsigned stride,
                                          size_t host_scratch_limit, uint32_t *applied)
{
  if(!backend || !first || first->ops.empty() || !supports_list(*first, false)
     || (second && (second->ops.empty() || !supports_list(*second, false)
                    || second->width != first->width || second->height != first->height)))
    return DNGIO_UNSUPPORTED;
  // Host round trips cost more than a standalone LUT or line adjustment.
  if(!benefits_from_upload(*first) && !(second && benefits_from_upload(*second)))
    return DNGIO_UNSUPPORTED;
  if(stride < first->channels || capacity / stride / first->width < first->height
     || SIZE_MAX / sizeof(uint16_t) / stride / first->width < first->height)
    return DNGIO_INVALID_ARGUMENT;
  const size_t count = size_t(first->width) * first->height * stride;
  const size_t bytes = count * sizeof(*samples);
  if(bytes > host_scratch_limit) return DNGIO_UNSUPPORTED;

  auto buffer = DeviceBuffer(clCreateBuffer(backend->context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR,
                                            bytes, samples, nullptr), clReleaseMemObject);
  if(!buffer) return DNGIO_OPENCL_ERROR;
  uint32_t done = *applied;
  auto status = dngio_opencl_apply_opcodes_u16(backend, first, buffer.get(), stride, &done);
  if(status == DNGIO_OK && second)
    status = dngio_opencl_apply_opcodes_u16(backend, second, buffer.get(), stride, &done);
  if(status != DNGIO_OK) return status;

  // Keep the original samples available until the entire device result is ready.
  std::unique_ptr<uint16_t[]> output(new (std::nothrow) uint16_t[count]);
  if(!output) return DNGIO_OUT_OF_MEMORY;
  if(clEnqueueReadBuffer(backend->queue, buffer.get(), CL_TRUE, 0, bytes, output.get(),
                         0, nullptr, nullptr) != CL_SUCCESS)
    return DNGIO_OPENCL_ERROR;
  std::memcpy(samples, output.get(), bytes);
  *applied = done;
  return DNGIO_OK;
}
