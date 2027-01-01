// SPDX-License-Identifier: GPL-3.0-or-later
// This product includes DNG technology under license by Adobe.

#define LIBRAW_LIBRARY_BUILD
#include "libdngio.h"
#include "libdngio_libraw.h"
#include "stage2.h"
#include "opcodes.h"

#ifdef DNGIO_LIBRAW_OPENCL
#define CL_TARGET_OPENCL_VERSION 120
#include "opencl.h"
#endif

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#ifdef USE_JPEG
#include <jpeglib.h>
#endif

#ifdef _OPENMP
#include <omp.h>
#endif

namespace
{
#ifdef DNGIO_LIBRAW_OPENCL
struct OpenclUnpack;
thread_local OpenclUnpack *current_unpack = nullptr;

struct OpenclUnpack
{
  const LibRaw *owner;
  const dngio_opencl *backend;
  OpenclUnpack *previous = current_unpack;
  uint32_t stages = 0;

  OpenclUnpack(const LibRaw *raw, const dngio_opencl *opencl) : owner(raw), backend(opencl)
  {
    current_unpack = this;
  }
  ~OpenclUnpack() { current_unpack = previous; }
};
#endif

// Legacy LinearRaw stores a baseline JPEG in each TIFF tile or strip.
dngio_status decode_jpeg_rgb(const void *compressed, size_t bytes, uint32_t width,
                             uint32_t height, uint16_t *samples, size_t capacity, unsigned)
{
#ifdef USE_JPEG
  if(!width || !height || capacity / 3 / width < height) return DNGIO_INVALID_ARGUMENT;
  jpeg_decompress_struct jpeg{};
  jpeg_error_mgr errors{};
  jpeg.err = jpeg_std_error(&errors);
  errors.error_exit = [](j_common_ptr) { throw LIBRAW_EXCEPTION_DECODE_JPEG; };
  try
  {
    jpeg_create_decompress(&jpeg);
    jpeg_mem_src(&jpeg, static_cast<const unsigned char *>(compressed), bytes);
    jpeg_read_header(&jpeg, TRUE);
    if(jpeg.image_width != width || jpeg.image_height != height || jpeg.num_components != 3)
    {
      jpeg_destroy_decompress(&jpeg);
      return DNGIO_UNSUPPORTED;
    }
    jpeg.out_color_space = JCS_RGB;
    jpeg_start_decompress(&jpeg);
    const unsigned stride = width * 3;
    auto row = jpeg.mem->alloc_sarray(reinterpret_cast<j_common_ptr>(&jpeg), JPOOL_IMAGE, stride, 1);
    while(jpeg.output_scanline < height)
    {
      auto *out = samples + size_t(jpeg.output_scanline) * stride;
      if(jpeg_read_scanlines(&jpeg, row, 1) != 1) throw LIBRAW_EXCEPTION_DECODE_JPEG;
      std::copy_n(row[0], stride, out);
    }
    jpeg_finish_decompress(&jpeg);
    jpeg_destroy_decompress(&jpeg);
    return DNGIO_OK;
  }
  catch(LibRaw_exceptions)
  {
    jpeg_destroy_decompress(&jpeg);
    return DNGIO_DECODE_ERROR;
  }
#else
  return DNGIO_UNSUPPORTED;
#endif
}

unsigned active_width(const tiff_ifd_t &ifd)
{
  return ifd.t_vwidth ? ifd.t_vwidth : ifd.t_width;
}

unsigned active_height(const tiff_ifd_t &ifd)
{
  return ifd.t_vheight ? ifd.t_vheight : ifd.t_height;
}

struct Corrections
{
  using Plan = std::unique_ptr<dngio_opcode_plan, decltype(&dngio_free_opcodes)>;
  Plan stage1{nullptr, dngio_free_opcodes};
  Plan stage2{nullptr, dngio_free_opcodes};
  Plan stage3{nullptr, dngio_free_opcodes};
  uint32_t stage1_width, stage1_height;
  uint32_t stage2_width, stage2_height;
  uint32_t width, height;
};

enum Stage3Mode : unsigned char { defer_stage3 = 1, skip_lens = 2 };

bool linear_levels(const tiff_ifd_t &ifd, double (&black)[3], double (&white)[3])
{
  const auto &levels = ifd.dng_levels;
  if(ifd.native_complex_black || levels.dng_cblack[4] > 1 || levels.dng_cblack[5] > 1)
    return false;
  for(unsigned plane = 0; plane < 3; ++plane)
  {
    black[plane] = double(levels.dng_fblack) + levels.dng_fcblack[plane];
    white[plane] = (levels.parsedfields & LIBRAW_DNGFM_WHITE)
        ? levels.dng_whitelevel[plane] : (1U << ifd.bps) - 1;
    if(!std::isfinite(black[plane]) || black[plane] >= white[plane]) return false;
  }
  return true;
}

double mosaic_white(const tiff_ifd_t &ifd)
{
  return (ifd.dng_levels.parsedfields & LIBRAW_DNGFM_WHITE)
      ? ifd.dng_levels.dng_whitelevel[0] : (1U << ifd.bps) - 1;
}

bool prepare_corrections(const tiff_ifd_t &ifd, double aspect, Corrections &out,
                         unsigned char stage3_mode = 0)
{
  const auto &levels = ifd.dng_levels;
  const bool linear = ifd.samples == 3;
  out.stage1_width = ifd.t_width;
  out.stage1_height = ifd.t_height;
  out.stage2_width = out.width = active_width(ifd);
  out.stage2_height = out.height = active_height(ifd);
  if(levels.parsedfields & LIBRAW_DNGFM_OPCODE1)
  {
    // Built-in decoders retain sub-16-bit sample values in uint16_t, unless they applied a lookup table.
    const bool builtin = ifd.comp == 1 || ifd.comp == 7;
    if(builtin ? ifd.lineartable_len != 0 : ifd.bps != 16)
      return false;
    const auto &opcodes = levels.rawopcodes[0];
    dngio_opcode_plan *plan = nullptr;
    if(dngio_prepare_opcodes_u16(opcodes.data, opcodes.len, 1, ifd.t_width, ifd.t_height,
                                 ifd.samples, aspect, &plan) != DNGIO_OK)
      return false;
    out.stage1.reset(plan);
    if(!linear && ifd.t_filters < 1000 && dngio_opcodes_require_copy(*out.stage1))
      return false;
    dngio_opcode_output_bounds(plan, nullptr, nullptr, &out.stage1_width, &out.stage1_height);
  }
  const bool trimmed_stage1 = out.stage1_width != unsigned(ifd.t_width)
                              || out.stage1_height != unsigned(ifd.t_height);
  const bool has_stage2 = levels.parsedfields & LIBRAW_DNGFM_OPCODE2;
  const bool has_stage3 = levels.parsedfields & LIBRAW_DNGFM_OPCODE3;
  if(!(has_stage2 || has_stage3 || trimmed_stage1)) return true;
  if(ifd.t_tm < 0 || ifd.t_lm < 0
     || uint64_t(ifd.t_tm) + active_height(ifd) > unsigned(ifd.t_height)
     || uint64_t(ifd.t_lm) + active_width(ifd) > unsigned(ifd.t_width))
    return false;
  // shortcut: mosaic Stage 2 supports a uniform black level on Bayer.
  if((has_stage2 || trimmed_stage1) && !linear
     && (ifd.native_complex_black || levels.dng_cblack[4] > 1 || levels.dng_cblack[5] > 1
         || ifd.t_filters < 1000 || !std::isfinite(levels.dng_fblack)
         || levels.dng_fblack >= mosaic_white(ifd)))
    return false;

  if(has_stage2)
  {
    const auto &opcodes = levels.rawopcodes[1];
    dngio_opcode_plan *plan = nullptr;
    if(dngio_prepare_opcodes_u16(opcodes.data, opcodes.len, 2, active_width(ifd),
                                 active_height(ifd), ifd.samples, aspect, &plan) != DNGIO_OK)
      return false;
    out.stage2.reset(plan);
    dngio_opcode_output_bounds(plan, nullptr, nullptr, &out.stage2_width, &out.stage2_height);
    out.width = out.stage2_width;
    out.height = out.stage2_height;
  }
  if(has_stage3)
  {
    const auto &opcodes = levels.rawopcodes[2];
    dngio_opcode_plan *plan = nullptr;
    if(dngio_prepare_dng_opcodes(opcodes.data, opcodes.len, 3, out.stage2_width,
                                 out.stage2_height, 3, aspect, stage3_mode & skip_lens, &plan) != DNGIO_OK)
      return false;
    out.stage3.reset(plan);
    if((stage3_mode & skip_lens) && out.stage3->ops.empty())
    {
      out.stage3.reset();
      return true;
    }
    if(linear) dngio_opcode_output_bounds(plan, nullptr, nullptr, &out.width, &out.height);
    // CFA Stage 3 belongs after the caller demosaics the returned mosaic.
    if(!linear && !(stage3_mode & defer_stage3)
       && (!dngio_can_defer_mosaic_stage3(*out.stage3)
                   || out.stage2_width != active_width(ifd) || out.stage2_height != active_height(ifd)
                   || levels.default_crop[0] || levels.default_crop[1]
                   || ((levels.parsedfields & LIBRAW_DNGFM_CROPSIZE)
                       && (levels.default_crop[2] != active_width(ifd)
                           || levels.default_crop[3] != active_height(ifd)))))
      return false;
  }
  return true;
}

uint32_t apply_import_opcodes([[maybe_unused]] const LibRaw *owner, const dngio_opcode_plan *first,
                             const dngio_opcode_plan *second, uint16_t *samples, size_t capacity,
                             unsigned stride, [[maybe_unused]] uint64_t host_scratch_limit)
{
  uint32_t applied = 0;
  const dngio_opcode_plan *plans[] = {first, second};
#ifdef DNGIO_LIBRAW_OPENCL
  auto *gpu = current_unpack && current_unpack->owner == owner && current_unpack->backend
                 ? current_unpack : nullptr;
  const auto attempt = [&](const dngio_opcode_plan *a, const dngio_opcode_plan *b)
  {
    uint32_t offloaded = 0;
    const auto status = dngio_opencl_apply_import_u16(gpu->backend, a, b, samples, capacity, stride,
                                                     std::min<uint64_t>(host_scratch_limit, SIZE_MAX),
                                                     &offloaded);
    gpu->stages |= offloaded;
    applied |= offloaded;
    if(status != DNGIO_OK && status != DNGIO_UNSUPPORTED) gpu = nullptr;
    return status == DNGIO_OK;
  };
  if(gpu && first && second && attempt(first, second)) return applied;
#endif
  for(const auto *plan : plans)
  {
    if(!plan) continue;
#ifdef DNGIO_LIBRAW_OPENCL
    if(gpu && attempt(plan, nullptr)) continue;
#endif
    if(dngio_apply_opcodes_u16(plan, samples, capacity, stride, &applied) != DNGIO_OK)
      throw LIBRAW_EXCEPTION_DECODE_RAW;
  }
  return applied;
}

void apply_stage1(const LibRaw *owner, const Corrections &corrections, uint16_t *samples,
                  unsigned width, unsigned height, unsigned stride, uint64_t host_scratch_limit)
{
  const auto capacity = size_t(width) * height * stride;
  apply_import_opcodes(owner, corrections.stage1.get(), nullptr, samples, capacity, stride, host_scratch_limit);
  if(width == corrections.stage1_width && height == corrections.stage1_height) return;

  // Stage 2 keeps the IFD's ActiveArea, even when Stage 1 has been trimmed.
  // Place its rebased pixels in that grid and leave the uncovered area zero.
  const size_t trimmed_row = size_t(corrections.stage1_width) * stride;
  const size_t row = size_t(width) * stride;
  for(unsigned y = corrections.stage1_height; y-- > 0;)
  {
    std::memmove(samples + y * row, samples + y * trimmed_row, trimmed_row * sizeof(*samples));
    std::fill(samples + y * row + trimmed_row, samples + (y + 1) * row, 0);
  }
  std::fill(samples + corrections.stage1_height * row, samples + capacity, 0);
}

void apply_corrections(const LibRaw *owner, const Corrections &corrections, uint16_t *samples, size_t capacity,
                       unsigned stride, bool linear, uint64_t host_scratch_limit, unsigned &warnings)
{
  const auto applied = apply_import_opcodes(owner, corrections.stage2.get(),
                                            linear ? corrections.stage3.get() : nullptr,
                                            samples, capacity, stride, host_scratch_limit);
  if(applied & DNGIO_APPLIED_OPCODE_LIST_2) warnings |= LIBRAW_WARN_DNG_STAGE2_APPLIED;
  if(applied & DNGIO_APPLIED_OPCODE_LIST_3) warnings |= LIBRAW_WARN_DNG_STAGE3_APPLIED;
}

void set_output_size(libraw_image_sizes_t &sizes, unsigned width, unsigned height, unsigned stride)
{
  sizes.raw_width = sizes.width = width;
  sizes.raw_height = sizes.height = height;
  sizes.left_margin = sizes.top_margin = 0;
  sizes.raw_pitch = width * stride * sizeof(uint16_t);
}

void normalize_mosaic(const LibRaw *owner, libraw_data_t &imgdata, const tiff_ifd_t &ifd,
                      const Corrections &corrections, uint64_t scratch_limit)
{
  auto &sizes = imgdata.sizes;
  const unsigned width = sizes.raw_width, height = sizes.raw_height;
  if(!corrections.stage2 && corrections.stage1_width == width && corrections.stage1_height == height) return;
  const unsigned aw = active_width(ifd);
  const unsigned ah = active_height(ifd);
  auto *raw = imgdata.rawdata.raw_image;
  if(aw != width || ah != height)
  {
    for(unsigned row = 0; row < ah; ++row)
      std::memmove(raw + size_t(row) * aw,
                   raw + size_t(ifd.t_tm + row) * width + ifd.t_lm,
                   size_t(aw) * sizeof(*raw));
  }
  const double black = ifd.dng_levels.dng_fblack;
  const double white = mosaic_white(ifd);
  if(black != 0 || white != UINT16_MAX)
  {
    const auto scale = UINT16_MAX / (white - black);
    for(unsigned y = 0; y < ah && y + unsigned(ifd.t_tm) < corrections.stage1_height; ++y)
      for(unsigned x = 0; x < aw && x + unsigned(ifd.t_lm) < corrections.stage1_width; ++x)
      {
        auto &pixel = raw[size_t(y) * aw + x];
        pixel = uint16_t(std::clamp((pixel - black) * scale, 0.0, double(UINT16_MAX)) + 0.5);
      }
  }
  apply_corrections(owner, corrections, raw, size_t(aw) * ah, 1, false, scratch_limit,
                    imgdata.process_warnings);
  set_output_size(sizes, corrections.width, corrections.height, 1);

  // Stage 2 starts at the active area. TrimBounds may then change its CFA phase.
  uint32_t left = 0, top = 0;
  dngio_opcode_output_bounds(corrections.stage2.get(), &left, &top, nullptr, nullptr);
  unsigned filters = 0;
  for(unsigned y = 0; y < 8; ++y)
    for(unsigned x = 0; x < 2; ++x)
    {
      const auto site = 4 * ((y + top) & 7) + 2 * ((x + left) & 1);
      unsigned color = (ifd.t_filters >> site) & 3;
      if(color == 1 || color == 3) color = (y & 1) ? 3 : 1;
      filters |= color << (4 * y + 2 * x);
    }
  imgdata.idata.filters = filters;
  // LibRaw must not measure Stage 1 black levels from the Stage 2 buffer.
  std::memset(sizes.mask, 0, sizeof(sizes.mask));
  auto &color = imgdata.color;
  color.black = 0;
  std::fill_n(color.cblack, LIBRAW_CBLACK_SIZE, 0);
  std::fill_n(color.linear_max, 4, 0);
  color.maximum = UINT16_MAX;
  imgdata.process_warnings |= LIBRAW_WARN_DNG_STAGE2_APPLIED;
}
}

const tiff_ifd_t *LibRaw::native_dng_ifd(bool allow_builtin_mosaic) const
{
  const bool linear = !imgdata.idata.filters;
  const bool lossless_jpeg = (linear || allow_builtin_mosaic) && load_raw == &LibRaw::lossless_dng_load_raw;
  const bool packed = (linear || allow_builtin_mosaic) && load_raw == &LibRaw::packed_dng_load_raw;
  const bool lossy_jpeg =
#ifdef USE_JPEG
      linear && load_raw == &LibRaw::lossy_dng_load_raw;
#else
      false;
#endif
  if((load_raw != &LibRaw::jxl_dng_load_raw_placeholder && !lossless_jpeg && !lossy_jpeg && !packed)
     || !imgdata.idata.dng_version
     || (!linear && imgdata.idata.filters < 1000 && imgdata.idata.filters != 9)
     || imgdata.idata.colors != 3)
    return nullptr;

  const auto &sizes = imgdata.sizes;
  const auto &unpack = libraw_internal_data.unpacker_data;
  const auto compression = packed ? 1 : lossless_jpeg ? 7 : lossy_jpeg ? 34892 : 52546;
  const tiff_ifd_t *raw = nullptr;
  for(unsigned i = 0; i < libraw_internal_data.identify_data.tiff_nifds && i < LIBRAW_IFD_MAXCOUNT; ++i)
  {
    const auto &ifd = tiff_ifd[i];
    if(ifd.offset != unpack.data_offset || ifd.t_width != sizes.raw_width
       || ifd.t_height != sizes.raw_height || ifd.comp != compression
       || ifd.phint != (linear ? 34892 : 32803))
      continue;
    if(raw) return nullptr;
    raw = &ifd;
  }

  const unsigned corrections = linear ? 0 : LIBRAW_DNGFM_LINTABLE;
  if(!raw || raw->native_subtile_blocks || raw->native_planar_configuration > 1
     || raw->extrasamples || raw->sample_format > 1
     || raw->samples != (linear ? 3 : 1)
     || (linear ? raw->bps < (lossy_jpeg ? 8 : 9) || raw->bps > (lossy_jpeg ? 8 : 16)
                : raw->bps < 8 || raw->bps > 16)
     || raw->t_fuji_width || raw->newsubfiletype
     || (raw->dng_levels.parsedfields & corrections)
     || raw->native_tile_width > UINT16_MAX || raw->native_tile_height > UINT16_MAX
     || !sizes.raw_width || !sizes.raw_height
     || raw->native_row_fields > sizes.raw_height || raw->native_column_fields > sizes.raw_width
     || sizes.width + sizes.left_margin > sizes.raw_width
     || sizes.height + sizes.top_margin > sizes.raw_height)
    return nullptr;

  if(linear)
  {
    double black[3], white[3];
    if(raw->native_row_fields > 1 || raw->native_column_fields > 1 || !linear_levels(*raw, black, white)
       || raw->t_tm < 0 || raw->t_lm < 0 || raw->t_tm >= raw->t_height || raw->t_lm >= raw->t_width
       || raw->t_vwidth < 0 || raw->t_vheight < 0
       || (!raw->t_vwidth && raw->t_lm) || (!raw->t_vheight && raw->t_tm)
       || raw->t_vwidth > raw->t_width - raw->t_lm || raw->t_vheight > raw->t_height - raw->t_tm
       || (raw->lineartable_len && (raw->lineartable_len < 0 || raw->lineartable_len > 65536)))
      return nullptr;
    // LibRaw already applies the linearization table for these two codecs.
    if(lossless_jpeg || packed)
    {
      if((packed && raw->bps != 16)
         || raw->t_lm || raw->t_tm || active_width(*raw) != sizes.raw_width
         || active_height(*raw) != sizes.raw_height)
        return nullptr;
      for(unsigned plane = 0; plane < 3; ++plane)
        if(black[plane] != 0 || white[plane] != UINT16_MAX) return nullptr;
    }
  }
  else if(packed || lossless_jpeg)
  {
    // Built-in mosaic decoders need to retain the active-area layout.
    if(sizes.left_margin != raw->t_lm || sizes.top_margin != raw->t_tm
       || sizes.width != active_width(*raw) || sizes.height != active_height(*raw)
       || raw->native_row_fields > 1 || raw->native_column_fields > 1)
      return nullptr;
  }

  if(!raw->native_tile_width && !raw->native_tile_height)
  {
    if(raw->native_tile_offsets || raw->native_tile_bytes) return nullptr;
    const unsigned strips = raw->rows_per_strip
        ? 1U + (sizes.raw_height - 1U) / raw->rows_per_strip : 1U;
    if(raw->native_strip_offsets != strips || raw->native_strip_bytes != strips) return nullptr;
    if(strips > 1 && (!raw->strip_offsets || !raw->strip_byte_counts
                      || unsigned(raw->strip_offsets_count) != strips
                      || unsigned(raw->strip_byte_counts_count) != strips))
      return nullptr;
    if((lossless_jpeg || packed) && strips > 1) return nullptr;
    return raw;
  }
  if(!raw->native_tile_width || !raw->native_tile_height
     || raw->native_strip_offsets || raw->native_strip_bytes)
    return nullptr;

  const auto tiles_x = 1U + (sizes.raw_width - 1U) / raw->native_tile_width;
  const auto tiles_y = 1U + (sizes.raw_height - 1U) / raw->native_tile_height;
  const auto tile_count = uint64_t(tiles_x) * tiles_y;
  return raw->native_tile_offsets == tile_count && raw->native_tile_bytes == tile_count ? raw : nullptr;
}

bool LibRaw::supports_native_dng() const
{
  const auto mode = libraw_internal_data.unpacker_data.native_defer_mosaic_stage3;
  const auto *ifd = native_dng_ifd(true);
  Corrections plan;
  return ifd && (ifd->samples == 3 || ifd->comp == 52546 || mode
                 || (ifd->dng_levels.parsedfields & (LIBRAW_DNGFM_OPCODE1 | LIBRAW_DNGFM_OPCODE2)))
         && prepare_corrections(*ifd, imgdata.sizes.pixel_aspect, plan, mode);
}

int LibRaw::prepare_native_mosaic_stage3(dngio_opcode_plan **stage3)
{
  if(!(imgdata.progress_flags & LIBRAW_PROGRESS_IDENTIFY)
     || (imgdata.progress_flags & LIBRAW_PROGRESS_LOAD_RAW)) return DNGIO_INVALID_ARGUMENT;
  const auto *ifd = native_dng_ifd(true);
  Corrections plan;
  auto &mode = libraw_internal_data.unpacker_data.native_defer_mosaic_stage3;
  if(!ifd || ifd->samples != 1
     || !prepare_corrections(*ifd, imgdata.sizes.pixel_aspect, plan, mode | defer_stage3)
     || (!plan.stage3 && !(mode & skip_lens)))
    return DNGIO_UNSUPPORTED;
  *stage3 = plan.stage3.release();
  mode |= defer_stage3;
  return DNGIO_OK;
}

extern "C" dngio_status dngio_libraw_prepare_mosaic_stage3(libraw_data_t *raw,
                                                          dngio_opcode_plan **stage3)
{
  if(!stage3) return DNGIO_INVALID_ARGUMENT;
  *stage3 = nullptr;
  if(!raw || !raw->parent_class) return DNGIO_INVALID_ARGUMENT;
  return static_cast<dngio_status>(
      static_cast<LibRaw *>(raw->parent_class)->prepare_native_mosaic_stage3(stage3));
}

extern "C" dngio_status dngio_libraw_skip_lens_corrections(libraw_data_t *raw)
{
  if(!raw || !raw->parent_class || !raw->idata.dng_version
     || !(raw->progress_flags & LIBRAW_PROGRESS_IDENTIFY) || (raw->progress_flags & LIBRAW_PROGRESS_LOAD_RAW))
    return DNGIO_INVALID_ARGUMENT;
  auto *decoder = static_cast<LibRaw *>(raw->parent_class);
  decoder->get_internal_data_pointer()->unpacker_data.native_defer_mosaic_stage3 |= skip_lens;
  return DNGIO_OK;
}

extern "C" dngio_status dngio_libraw_render_mosaic_stage3(libraw_data_t *raw,
                                                         const dngio_opcode_plan *stage3)
{
  if(!raw || !stage3 || stage3->stage != 3 || !(raw->progress_flags & LIBRAW_PROGRESS_LOAD_RAW)
     || !raw->rawdata.iparams.filters
     || raw->rawdata.sizes.width != stage3->width || raw->rawdata.sizes.height != stage3->height)
    return DNGIO_INVALID_ARGUMENT;

  // Stage 3 receives linear camera RGB, before white balance and orientation.
  auto saved = raw->params;
  raw->params.output_color = 0;
  raw->params.use_camera_wb = raw->params.use_auto_wb = 0;
  std::fill_n(raw->params.user_mul, 4, 1.0f);
  raw->params.no_auto_bright = 1;
  raw->params.user_flip = raw->params.use_fuji_rotate = 0;
  raw->params.adjust_maximum_thr = 0;
  const int result = libraw_dcraw_process(raw);
  raw->params = saved;
  if(result != LIBRAW_SUCCESS || !raw->image || raw->sizes.iwidth != stage3->width
     || raw->sizes.iheight != stage3->height)
    return DNGIO_DECODE_ERROR;

  uint32_t applied = 0;
  const auto status = dngio_apply_opcodes_u16(stage3, &raw->image[0][0],
                                              size_t(stage3->width) * stage3->height * 4, 4, &applied);
  if(status == DNGIO_OK) raw->process_warnings |= LIBRAW_WARN_DNG_STAGE3_APPLIED;
  return status;
}

extern "C" int dngio_libraw_supports_dng(libraw_data_t *raw)
{
  return raw && raw->parent_class && static_cast<LibRaw *>(raw->parent_class)->supports_native_dng();
}

#ifdef DNGIO_LIBRAW_OPENCL
extern "C" int dngio_libraw_unpack_opencl(libraw_data_t *raw, const dngio_opencl *backend, uint32_t *offloaded)
{
  if(offloaded) *offloaded = 0;
  if(!raw || !raw->parent_class) return LIBRAW_UNSPECIFIED_ERROR;
  OpenclUnpack scope(static_cast<LibRaw *>(raw->parent_class), backend);
  const int result = libraw_unpack(raw);
  if(!result && offloaded) *offloaded = scope.stages;
  return result;
}
#endif

void LibRaw::jxl_dng_load_raw_placeholder()
{
  native_compressed_dng_load_raw();
}

void LibRaw::native_finish_linear_dng()
{
  if(imgdata.process_warnings & LIBRAW_WARN_DNGSDK_PROCESSED) return;
  const auto *ifd = native_dng_ifd(true);
  if(!ifd || (ifd->comp != 1 && ifd->comp != 7)) return;
  Corrections plan;
  if(ifd->samples == 1 && imgdata.rawdata.raw_image)
  {
    if(!(ifd->dng_levels.parsedfields & (LIBRAW_DNGFM_OPCODE1 | LIBRAW_DNGFM_OPCODE2))
       || !prepare_corrections(*ifd, imgdata.sizes.pixel_aspect, plan,
                               libraw_internal_data.unpacker_data.native_defer_mosaic_stage3))
      return;
    const auto &sizes = imgdata.sizes;
    if(sizes.raw_pitch != sizes.raw_width * sizeof(uint16_t))
      throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
    const auto raw_bytes = uint64_t(sizes.raw_width) * sizes.raw_height * sizeof(uint16_t);
    const auto limit = uint64_t(imgdata.rawparams.max_raw_memory_mb) * 1024 * 1024;
    if(plan.stage1 && dngio_opcodes_require_copy(*plan.stage1) && raw_bytes * 2 > limit)
      throw LIBRAW_EXCEPTION_TOOBIG;
    const auto scratch_limit = limit - std::min(limit, raw_bytes);
    apply_stage1(this, plan, imgdata.rawdata.raw_image, sizes.raw_width, sizes.raw_height, 1, scratch_limit);
    normalize_mosaic(this, imgdata, *ifd, plan, scratch_limit);
    return;
  }
  if(!imgdata.rawdata.color4_image) return;
  if(!prepare_corrections(*ifd, imgdata.sizes.pixel_aspect, plan,
                          libraw_internal_data.unpacker_data.native_defer_mosaic_stage3))
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
  if(!(plan.stage1 || plan.stage2 || plan.stage3)) return;
  if(imgdata.sizes.raw_pitch != imgdata.sizes.raw_width * 4U * sizeof(uint16_t))
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
  const auto capacity = size_t(imgdata.sizes.raw_width) * imgdata.sizes.raw_height * 4;
  const auto limit = uint64_t(imgdata.rawparams.max_raw_memory_mb) * 1024 * 1024;
  if(plan.stage3 && dngio_opcodes_require_copy(*plan.stage3)
     && uint64_t(capacity) * 2 * sizeof(uint16_t) > limit)
    throw LIBRAW_EXCEPTION_TOOBIG;
  const auto scratch_limit = limit - std::min(limit, uint64_t(capacity) * sizeof(uint16_t));
  apply_stage1(this, plan, &imgdata.rawdata.color4_image[0][0],
                imgdata.sizes.raw_width, imgdata.sizes.raw_height, 4, scratch_limit);
  apply_corrections(this, plan, &imgdata.rawdata.color4_image[0][0], capacity, 4, true, scratch_limit,
                    imgdata.process_warnings);
  if(plan.width != imgdata.sizes.raw_width || plan.height != imgdata.sizes.raw_height)
    set_output_size(imgdata.sizes, plan.width, plan.height, 4);
}

void LibRaw::native_compressed_dng_load_raw()
{
  const auto *ifd = native_dng_ifd();
  if(!ifd) throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
  const bool linear = ifd->samples == 3;
  Corrections corrections;
  if(!prepare_corrections(*ifd, imgdata.sizes.pixel_aspect, corrections,
                          libraw_internal_data.unpacker_data.native_defer_mosaic_stage3))
    throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;

  auto &sizes = imgdata.sizes;
  const auto width = uint32_t(sizes.raw_width);
  const auto height = uint32_t(sizes.raw_height);
  const bool tiled = ifd->native_tile_width != 0;
  const auto tw = tiled ? ifd->native_tile_width : width;
  const auto th = tiled ? ifd->native_tile_height : ifd->rows_per_strip
      ? std::min(uint32_t(ifd->rows_per_strip), height) : height;
  const auto tiles_x = 1U + (width - 1U) / tw;
  const auto count = tiled ? ifd->native_tile_offsets : ifd->native_strip_offsets;
  const size_t channels = ifd->samples;
  const auto pixels = uint64_t(width) * height;
  const auto samples = pixels * channels;
  const auto tile_samples = uint64_t(tw) * th * channels;
  const auto rows = std::max(1U, ifd->native_row_fields);
  const auto columns = std::max(1U, ifd->native_column_fields);
  const bool interleaved = rows > 1 || columns > 1;
  const auto limit = uint64_t(imgdata.rawparams.max_raw_memory_mb) * 1024 * 1024;
  struct TileInput
  {
    INT64 offset;
    int bytes;
  };
  const auto buffers = (samples + 8ULL * width * channels + (interleaved ? pixels : 0)) * 2
                     + libraw_internal_data.unpacker_data.meta_length
                     + uint64_t(count) * sizeof(TileInput) + 2ULL * ifd->lineartable_len
                     + (corrections.stage1 && dngio_opcodes_require_copy(*corrections.stage1)
                        ? samples * sizeof(uint16_t)
                        : linear && corrections.stage3 && dngio_opcodes_require_copy(*corrections.stage3)
                          ? uint64_t(corrections.stage2_width) * corrections.stage2_height
                            * channels * sizeof(uint16_t) : 0);
  if(buffers > limit || samples > SIZE_MAX / 2 || tile_samples > SIZE_MAX / 2
     || count > SIZE_MAX / sizeof(TileInput))
    throw LIBRAW_EXCEPTION_TOOBIG;

  auto *input = libraw_internal_data.internal_data.input;
  const auto file_size = input->size();
  std::vector<uint16_t> linearization(ifd->lineartable_len);
  if(!linearization.empty())
  {
    if(ifd->lineartable_offset <= 0 || ifd->lineartable_offset > file_size - 2LL * ifd->lineartable_len
       || input->seek(ifd->lineartable_offset, SEEK_SET))
      throw LIBRAW_EXCEPTION_IO_CORRUPT;
    for(auto &value : linearization) value = get2();
  }
  std::vector<TileInput> inputs(count);
  int max_bytes = 0;

  for(unsigned i = 0; i < count; ++i)
  {
    checkCancel();
    INT64 offset = ifd->offset;
    INT64 bytes = ifd->bytes;
    if(!tiled && count > 1)
    {
      offset = ifd->strip_offsets[i];
      bytes = ifd->strip_byte_counts[i];
    }
    else if(count > 1)
    {
      const auto entry = INT64(i) * 4;
      if(offset < 0 || bytes < 0 || offset > file_size - entry - 4
         || bytes > file_size - entry - 4 || input->seek(offset + entry, SEEK_SET))
        throw LIBRAW_EXCEPTION_IO_CORRUPT;
      offset = get4();
      if(input->seek(bytes + entry, SEEK_SET)) throw LIBRAW_EXCEPTION_IO_CORRUPT;
      bytes = get4();
    }
    if(bytes <= 0 || offset <= 0 || offset > file_size || bytes > file_size - offset)
      throw LIBRAW_EXCEPTION_IO_CORRUPT;
    if(bytes > INT_MAX)
      throw LIBRAW_EXCEPTION_TOOBIG;
    inputs[i] = {offset, int(bytes)};
    max_bytes = std::max(max_bytes, int(bytes));
  }

  unsigned threads = 1;
#ifdef _OPENMP
  if(!omp_in_parallel())
    threads = std::min({8, omp_get_max_threads(), omp_get_thread_limit()});
#endif
  const auto scratch_per_worker = tile_samples * sizeof(uint16_t) + max_bytes;
  const auto workers = unsigned(std::min<uint64_t>({count, threads,
                                                   (limit - buffers) / scratch_per_worker,
                                                   SIZE_MAX / scratch_per_worker}));
  if(!workers) throw LIBRAW_EXCEPTION_TOOBIG;

  std::vector<uint16_t> stored(interleaved ? pixels : 0);
  auto *destination = interleaved ? stored.data() : imgdata.rawdata.raw_image;
  if(linear)
  {
    auto &data = imgdata.rawdata;
    data.raw_alloc = std::malloc(size_t(samples) * sizeof(uint16_t));
    data.color3_image = static_cast<ushort (*)[3]>(data.raw_alloc);
    destination = static_cast<uint16_t *>(data.raw_alloc);
  }
  if(!destination) throw LIBRAW_EXCEPTION_ALLOC;
  auto compressed = std::make_unique<uint8_t[]>(size_t(workers) * max_bytes);
  auto tiles = std::make_unique<uint16_t[]>(size_t(workers) * tile_samples);
  const unsigned decoder_threads = count == 1 ? threads : 1;
  const bool baseline_jpeg = ifd->comp == 34892;
  const bool unpack_codes = !baseline_jpeg && ifd->bps < 16;
  const unsigned max_code = (1U << ifd->bps) - 1;

  for(unsigned first = 0; first < count;)
  {
    const auto batch = std::min(workers, count - first);
    // LibRaw's input has a shared seek position. Only decoding runs in parallel.
    for(unsigned slot = 0; slot < batch; ++slot)
    {
      checkCancel();
      const auto &source = inputs[first + slot];
      if(input->seek(source.offset, SEEK_SET)
         || input->read(compressed.get() + size_t(slot) * max_bytes, 1, source.bytes) != source.bytes)
        throw LIBRAW_EXCEPTION_IO_EOF;
    }

    int failed = 0, unsupported = 0;
#ifdef _OPENMP
#pragma omp parallel for if(batch > 1) num_threads(batch) reduction(| : failed, unsupported)
#endif
    for(unsigned slot = 0; slot < batch; ++slot)
    {
      const auto i = first + slot;
      auto *tile = tiles.get() + size_t(slot) * tile_samples;
      const auto x = (i % tiles_x) * tw;
      const auto y = (i / tiles_x) * th;
      const auto copy_height = std::min(th, height - y);
      const auto encoded_height = tiled ? th : copy_height;
      const auto *encoded = compressed.get() + size_t(slot) * max_bytes;
      const auto status = baseline_jpeg
          ? decode_jpeg_rgb(encoded, inputs[i].bytes, tw, encoded_height, tile, tile_samples, decoder_threads)
          : dngio_decode_jxl_full_u16(encoded, inputs[i].bytes, tw, encoded_height, channels,
                                      tile, tile_samples, decoder_threads);
      if(status != DNGIO_OK)
      {
        unsupported |= status == DNGIO_UNSUPPORTED;
        failed |= status != DNGIO_UNSUPPORTED;
        continue;
      }

      // The JPEG XL adapter returns full-range shorts. Restore the stored codes before Stage 1 and level mapping.
      if(unpack_codes)
        for(size_t p = 0; p < size_t(tw) * encoded_height * channels; ++p)
          tile[p] = uint16_t((uint32_t(tile[p]) * max_code + 32767) / 65535);

      for(unsigned row = 0; row < copy_height; ++row)
        std::copy_n(tile + size_t(row) * tw * channels, std::min(tw, width - x) * channels,
                    destination + (size_t(y + row) * width + x) * channels);
    }
    if(failed) throw LIBRAW_EXCEPTION_DECODE_RAW;
    if(unsupported) throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
    checkCancel();
    first += batch;
  }
  compressed.reset();
  tiles.reset();
  const auto scratch_limit = limit - buffers;

  if(interleaved && dngio_restore_sensor_order_u16(stored.data(), imgdata.rawdata.raw_image,
                                                        width, height, rows, columns, pixels)
                      != DNGIO_OK)
    throw LIBRAW_EXCEPTION_DECODE_RAW;
  apply_stage1(this, corrections, linear ? destination : imgdata.rawdata.raw_image,
                width, height, channels, scratch_limit);
  if(linear)
  {
    const unsigned aw = active_width(*ifd);
    const unsigned ah = active_height(*ifd);
    double black[3], white[3];
    if(!linear_levels(*ifd, black, white)) throw LIBRAW_EXCEPTION_UNSUPPORTED_FORMAT;
    for(unsigned row = 0; row < ah; ++row)
      for(unsigned col = 0; col < aw; ++col)
        for(unsigned plane = 0; plane < 3; ++plane)
        {
          const unsigned y = ifd->t_tm + row, x = ifd->t_lm + col;
          auto &pixel = destination[(size_t(row) * aw + col) * 3 + plane];
          if(y >= corrections.stage1_height || x >= corrections.stage1_width)
          {
            pixel = 0;
            continue;
          }
          unsigned value = destination[(size_t(y) * width + x) * 3 + plane];
          if(!linearization.empty()) value = linearization[std::min<size_t>(value, linearization.size() - 1)];
          const double normalized = (value - black[plane]) / (white[plane] - black[plane]);
          pixel = uint16_t(std::clamp(normalized, 0.0, 1.0) * UINT16_MAX + 0.5);
        }
    apply_corrections(this, corrections, destination, size_t(aw) * ah * 3, 3, true, scratch_limit,
                      imgdata.process_warnings);
    set_output_size(sizes, corrections.width, corrections.height, channels);
    auto &color = imgdata.color;
    color.black = 0;
    std::fill_n(color.cblack, LIBRAW_CBLACK_SIZE, 0);
    std::fill_n(color.linear_max, 4, 0);
    color.maximum = UINT16_MAX;
    imgdata.process_warnings |= LIBRAW_WARN_DNG_STAGE2_APPLIED;
  }
  else
    normalize_mosaic(this, imgdata, *ifd, corrections, scratch_limit);
  sizes.raw_pitch = sizes.raw_width * channels * sizeof(uint16_t);
}
