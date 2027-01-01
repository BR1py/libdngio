// SPDX-License-Identifier: GPL-3.0-or-later
// This product includes DNG technology under license by Adobe.

#include "export_metadata.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <jxl/encode.h>
#include <jxl/thread_parallel_runner.h>
#include <jpeglib.h>
#include <memory>
#include <new>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace
{
using dngio::Bytes;
using dngio::Tag;

enum TiffType : uint16_t { Byte = 1, Ascii = 2, Short = 3, Long = 4, Rational = 5, SRational = 10, Float = 11 };
constexpr uint32_t file_limit = std::min<uint64_t>(UINT32_MAX, LONG_MAX);
constexpr uint32_t denominator = 1000000;

void append(Bytes &bytes, uint32_t value, unsigned size)
{
  for(unsigned i = 0; i < size; ++i) bytes.push_back(uint8_t(value >> (8 * i)));
}

template<typename Values>
Tag integer_tag(uint16_t id, TiffType type, const Values &values)
{
  Tag tag{id, type, 0, {}};
  const unsigned size = (type == Long || type == Float) ? 4 : type == Short ? 2 : 1;
  for(uint32_t value : values)
  {
    append(tag.data, value, size);
    ++tag.count;
  }
  return tag;
}

Tag integers(uint16_t id, TiffType type, std::initializer_list<uint32_t> values)
{
  return integer_tag(id, type, values);
}

bool valid_camera_name(const char *name)
{
  if(!name || !*name) return false;
  for(const unsigned char *p = reinterpret_cast<const unsigned char *>(name); *p; ++p)
    if(*p < 32 || *p > 126) return false;
  return std::strlen(name) < UINT32_MAX;
}

Tag camera_name(uint16_t id, const char *name)
{
  const auto size = std::strlen(name) + 1;
  return {id, Ascii, uint32_t(size), Bytes(name, name + size)};
}

template<size_t Count>
Tag fractions(uint16_t id, TiffType type, const uint32_t (&numerators)[Count])
{
  Tag tag{id, type, Count, {}};
  for(uint32_t value : numerators)
  {
    append(tag.data, value, 4);
    append(tag.data, denominator, 4);
  }
  return tag;
}

struct Writer
{
  FILE *output;
  uint32_t offset = 0;

  dngio_status write(const void *data, size_t count)
  {
    if(count > file_limit - offset) return DNGIO_UNSUPPORTED;
    if(std::fwrite(data, 1, count, output) != count) return DNGIO_IO_ERROR;
    offset += uint32_t(count);
    return DNGIO_OK;
  }
};

template<typename Write>
dngio_status encode_jpeg_xl(Write write, const uint16_t *samples, uint32_t width,
                           uint32_t rows, unsigned channels, unsigned bits, int effort, float distance, bool single_strip)
{
  std::unique_ptr<void, decltype(&JxlThreadParallelRunnerDestroy)> runner(nullptr, JxlThreadParallelRunnerDestroy);
  std::unique_ptr<JxlEncoder, decltype(&JxlEncoderDestroy)> encoder(JxlEncoderCreate(nullptr), JxlEncoderDestroy);
  if(!encoder) return DNGIO_OUT_OF_MEMORY;
  if(single_strip)
  {
    const auto workers = std::min<size_t>(8, JxlThreadParallelRunnerDefaultNumWorkerThreads());
    if(workers > 1)
    {
      try
      {
        runner.reset(JxlThreadParallelRunnerCreate(nullptr, workers));
      }
      catch(const std::exception &)
      {
        runner.reset();
      }
      if(runner && JxlEncoderSetParallelRunner(encoder.get(), JxlThreadParallelRunner, runner.get()) != JXL_ENC_SUCCESS)
        return DNGIO_ENCODE_ERROR;
    }
  }

  JxlBasicInfo info;
  JxlEncoderInitBasicInfo(&info);
  info.xsize = width;
  info.ysize = rows;
  info.bits_per_sample = bits;
  info.num_color_channels = channels;
  info.uses_original_profile = distance == 0 ? JXL_TRUE : JXL_FALSE;
  JxlColorEncoding color;
  JxlColorEncodingSetToLinearSRGB(&color, channels == 1 ? JXL_TRUE : JXL_FALSE);
  if(JxlEncoderSetBasicInfo(encoder.get(), &info) != JXL_ENC_SUCCESS
     || JxlEncoderSetColorEncoding(encoder.get(), &color) != JXL_ENC_SUCCESS)
    return DNGIO_ENCODE_ERROR;
  const int level = JxlEncoderGetRequiredCodestreamLevel(encoder.get());
  if(level == 10 && JxlEncoderSetCodestreamLevel(encoder.get(), level) != JXL_ENC_SUCCESS)
    return DNGIO_ENCODE_ERROR;
  if(level < 0) return DNGIO_UNSUPPORTED;

  auto *frame = JxlEncoderFrameSettingsCreate(encoder.get(), nullptr);
  const JxlPixelFormat format{channels, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0};
  const JxlBitDepth depth{JXL_BIT_DEPTH_FROM_CODESTREAM, 0, 0};
  if(!frame || (distance == 0 ? JxlEncoderSetFrameLossless(frame, JXL_TRUE)
                              : JxlEncoderSetFrameDistance(frame, distance)) != JXL_ENC_SUCCESS
     || (bits != 16 && JxlEncoderSetFrameBitDepth(frame, &depth) != JXL_ENC_SUCCESS)
     || (effort && JxlEncoderFrameSettingsSetOption(frame, JXL_ENC_FRAME_SETTING_EFFORT, effort) != JXL_ENC_SUCCESS)
     || JxlEncoderAddImageFrame(frame, &format, samples,
                                size_t(width) * rows * channels * sizeof(*samples)) != JXL_ENC_SUCCESS)
    return DNGIO_ENCODE_ERROR;
  JxlEncoderCloseInput(encoder.get());

  std::array<uint8_t, 32768> chunk;
  for(;;)
  {
    uint8_t *next = chunk.data();
    size_t available = chunk.size();
    const auto status = JxlEncoderProcessOutput(encoder.get(), &next, &available);
    if(status != JXL_ENC_SUCCESS && status != JXL_ENC_NEED_MORE_OUTPUT) return DNGIO_ENCODE_ERROR;
    const auto written = write(chunk.data(), chunk.size() - available);
    if(written != DNGIO_OK || status == JXL_ENC_SUCCESS) return written;
  }
}

dngio_status encode_lossless_jpeg(Writer &writer, const uint16_t *samples, uint32_t width,
                                  uint32_t height, size_t stride, unsigned channels, unsigned depth)
{
  // SOF3 with predictor 1. The DC table assigns a five-bit canonical
  // code to each residual category, including 16.
  Bytes header{
    0xff, 0xd8, 0xff, 0xc3, 0, uint8_t(8 + 3 * channels), uint8_t(depth),
    uint8_t(height >> 8), uint8_t(height), uint8_t(width >> 8), uint8_t(width), uint8_t(channels)
  };
  for(unsigned c = 1; c <= channels; ++c) header.insert(header.end(), {uint8_t(c), 0x11, 0});
  header.insert(header.end(), {0xff, 0xc4, 0, 36, 0, 0, 0, 0, 0, 17, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
  for(uint8_t i = 0; i <= 16; ++i) header.push_back(i);
  header.insert(header.end(), {0xff, 0xda, 0, uint8_t(6 + 2 * channels), uint8_t(channels)});
  for(unsigned c = 1; c <= channels; ++c) header.insert(header.end(), {uint8_t(c), 0});
  header.insert(header.end(), {1, 0, 0});
  auto status = writer.write(header.data(), header.size());
  if(status != DNGIO_OK) return status;

  Bytes entropy;
  entropy.reserve(size_t(width) * 6 + 4);
  const int half = 1 << (depth - 1);
  uint32_t bits = 0;
  unsigned used = 0;
  const auto emit = [&](uint32_t value, unsigned count)
  {
    bits = (bits << count) | value;
    used += count;
    while(used >= 8)
    {
      used -= 8;
      const auto byte = uint8_t(bits >> used);
      entropy.push_back(byte);
      if(byte == 0xff) entropy.push_back(0);
    }
  };
  for(uint32_t y = 0; y < height; ++y)
  {
    const auto *row = samples + size_t(y) * stride;
    for(size_t x = 0; x < size_t(width) * channels; ++x)
    {
      const int prediction = x >= channels ? *(row + x - channels)
                           : y ? *(row + x - stride) : half;
      const int difference = int(row[x]) - prediction;
      const int residual = difference > 32767 ? difference - 65536
                           : difference < -32768 ? difference + 65536 : difference;
      unsigned category = 0;
      for(unsigned magnitude = std::abs(residual); magnitude; magnitude >>= 1) ++category;
      emit(category, 5);
      if(category && category < 16)
        emit(uint32_t(residual < 0 ? residual + (1 << category) - 1 : residual), category);
    }
    if(!entropy.empty())
    {
      status = writer.write(entropy.data(), entropy.size());
      if(status != DNGIO_OK) return status;
      entropy.clear();
    }
  }
  if(used)
  {
    const unsigned padding = 8 - used;
    emit((1U << padding) - 1, padding);
  }
  entropy.insert(entropy.end(), {0xff, 0xd9});
  return writer.write(entropy.data(), entropy.size());
}

dngio_status encode_baseline_jpeg(Writer &writer, const uint16_t *samples, uint32_t width,
                                  uint32_t height, size_t stride, int quality)
{
  std::vector<uint8_t> row(size_t(width) * 3);
  jpeg_compress_struct jpeg{};
  jpeg_error_mgr errors{};
  jpeg.err = jpeg_std_error(&errors);
  errors.error_exit = [](j_common_ptr) { throw DNGIO_ENCODE_ERROR; };
  unsigned char *data = nullptr;
  unsigned long length = 0;
  try
  {
    jpeg_create_compress(&jpeg);
    jpeg_mem_dest(&jpeg, &data, &length);
    jpeg.image_width = width;
    jpeg.image_height = height;
    jpeg.input_components = 3;
    jpeg.in_color_space = JCS_RGB;
    jpeg_set_defaults(&jpeg);
    jpeg_set_colorspace(&jpeg, JCS_RGB);
    jpeg_set_quality(&jpeg, quality ? quality : 90, TRUE);
    jpeg_start_compress(&jpeg, TRUE);
    static const auto compand = []
    {
      std::array<uint8_t, 65536> table{};
      for(size_t i = 0; i < table.size(); ++i)
        table[i] = uint8_t(std::lround(255 * std::sqrt(double(i) / UINT16_MAX)));
      return table;
    }();
    while(jpeg.next_scanline < height)
    {
      const auto *source = samples + size_t(jpeg.next_scanline) * stride;
      for(size_t x = 0; x < row.size(); ++x) row[x] = compand[source[x]];
      JSAMPROW output = row.data();
      jpeg_write_scanlines(&jpeg, &output, 1);
    }
    jpeg_finish_compress(&jpeg);
    const auto status = writer.write(data, length);
    jpeg_destroy_compress(&jpeg);
    std::free(data);
    return status;
  }
  catch(dngio_status status)
  {
    jpeg_destroy_compress(&jpeg);
    std::free(data);
    return status;
  }
}

Tag linearize_jpeg(uint32_t width, uint32_t height)
{
  Bytes list;
  const auto be = [&](uint32_t value)
  {
    for(int shift = 24; shift >= 0; shift -= 8) list.push_back(uint8_t(value >> shift));
  };
  // Invert the square-root transfer after the decoder normalizes 8-bit RGB.
  for(uint32_t word : {1U, 8U, 0x01030000U, 0U, 60U, 0U, 0U, height, width,
                       0U, 3U, 1U, 1U, 2U, 0U, 0U, 0U, 0U, 0x3ff00000U, 0U})
    be(word);
  return {51009, 7, uint32_t(list.size()), std::move(list)};
}

// Map a position in the stored even/odd fields back to a sensor coordinate.
uint32_t sensor_coordinate(uint32_t stored, uint32_t encoded_size, uint32_t sensor_size)
{
  const uint32_t even_samples = (encoded_size + 1) / 2;
  const uint32_t sensor = stored < even_samples ? 2 * stored : 2 * (stored - even_samples) + 1;
  // Extend partial tiles with the nearest pixel of the same CFA phase.
  return sensor < sensor_size ? sensor : sensor_size - 2 + ((sensor - sensor_size) & 1);
}

dngio_status write_directory(Writer &writer, std::vector<Tag> &tags, uint32_t &ifd_offset)
{
  const uint8_t zero = 0;
  if(writer.offset % 2)
  {
    const auto status = writer.write(&zero, 1);
    if(status != DNGIO_OK) return status;
  }
  ifd_offset = writer.offset;
  const auto entries_size = 2 + 12 * tags.size() + 4;
  if(tags.size() > UINT16_MAX || entries_size > file_limit - ifd_offset) return DNGIO_UNSUPPORTED;

  std::sort(tags.begin(), tags.end(), [](const Tag &a, const Tag &b) { return a.id < b.id; });
  Bytes entries, overflow;
  append(entries, uint32_t(tags.size()), 2);
  for(const auto &tag : tags)
  {
    append(entries, tag.id, 2);
    append(entries, tag.type, 2);
    append(entries, tag.count, 4);
    if(tag.data.size() <= 4)
    {
      entries.insert(entries.end(), tag.data.begin(), tag.data.end());
      entries.resize(entries.size() + 4 - tag.data.size(), 0);
    }
    else
    {
      const auto offset = ifd_offset + entries_size + overflow.size();
      if(offset > file_limit || tag.data.size() + tag.data.size() % 2 > file_limit - offset)
        return DNGIO_UNSUPPORTED;
      append(entries, uint32_t(offset), 4);
      overflow.insert(overflow.end(), tag.data.begin(), tag.data.end());
      if(overflow.size() % 2) overflow.push_back(0);
    }
  }
  append(entries, 0, 4);
  const auto status = writer.write(entries.data(), entries.size());
  if(status != DNGIO_OK || overflow.empty()) return status;
  return writer.write(overflow.data(), overflow.size());
}

dngio_status jpeg_preview_tags(Writer &writer, const dngio_jpeg_preview &jpeg,
                               unsigned orientation, std::vector<Tag> &tags)
{
  if(!jpeg.data || jpeg.size < 4 || !jpeg.width || !jpeg.height
     || jpeg.data[0] != 0xff || jpeg.data[1] != 0xd8) return DNGIO_INVALID_ARGUMENT;
  const auto offset = writer.offset;
  const auto status = writer.write(jpeg.data, jpeg.size);
  if(status != DNGIO_OK) return status;
  tags = {
    integers(254, Long, {1}), integers(256, Long, {jpeg.width}), integers(257, Long, {jpeg.height}),
    integers(258, Short, {8, 8, 8}), integers(259, Short, {7}), integers(262, Short, {6}),
    integers(273, Long, {offset}), integers(274, Short, {orientation}), integers(277, Short, {3}),
    integers(278, Long, {jpeg.height}), integers(279, Long, {uint32_t(jpeg.size)}),
    integers(284, Short, {1}), integers(50970, Long, {2})
  };
  return DNGIO_OK;
}

void replace_tags(std::vector<Tag> &dst, const std::vector<Tag> &src)
{
  for(const auto &tag : src)
  {
    const auto existing = std::find_if(dst.begin(), dst.end(), [&](const Tag &own) { return own.id == tag.id; });
    if(existing == dst.end()) dst.push_back(tag);
    else *existing = tag;
  }
}

dngio_status write_metadata(Writer &writer, std::vector<Tag> &raw, const dngio_dng_export_options &options,
                            uint32_t width, uint32_t height, unsigned orientation)
{
  const auto *metadata = options.source_metadata;
  if(metadata)
  {
    replace_tags(raw, metadata->calibration);
    if(options.preserve_raw_layout) replace_tags(raw, metadata->raw_layout);
  }
  std::vector<Tag> root;
  if(options.preview.data)
  {
    auto status = jpeg_preview_tags(writer, options.thumbnail.data ? options.thumbnail : options.preview,
                                    orientation, root);
    if(status != DNGIO_OK) return status;
    // Keep camera calibration and file-wide metadata in IFD0.
    const auto shared = [](uint16_t id)
    {
      return id == 271 || id == 272 || (id >= 50706 && id <= 50708)
             || dngio::is_calibration_tag(id) || id == 50827;
    };
    for(const auto &tag : raw)
      if(shared(tag.id)) root.push_back(tag);
    raw.erase(std::remove_if(raw.begin(), raw.end(), [&](const Tag &tag) { return shared(tag.id); }), raw.end());
    uint32_t raw_offset;
    status = write_directory(writer, raw, raw_offset);
    if(status != DNGIO_OK) return status;
    if(options.thumbnail.data)
    {
      std::vector<Tag> preview;
      status = jpeg_preview_tags(writer, options.preview, orientation, preview);
      if(status != DNGIO_OK) return status;
      uint32_t preview_offset;
      status = write_directory(writer, preview, preview_offset);
      if(status != DNGIO_OK) return status;
      root.push_back(integers(330, Long, {raw_offset, preview_offset}));
    }
    else root.push_back(integers(330, Long, {raw_offset}));
  }
  auto &tags = root.empty() ? raw : root;
  if(metadata)
  {
    for(const auto &tag : metadata->image)
      if(std::none_of(tags.begin(), tags.end(), [&](const Tag &own) { return own.id == tag.id; }))
        tags.push_back(tag);

    auto photo = metadata->photo;
    const auto add_directory = [&](std::vector<Tag> directory, std::vector<Tag> &parent, uint16_t id)
    {
      if(directory.empty()) return DNGIO_OK;
      uint32_t offset;
      const auto status = write_directory(writer, directory, offset);
      if(status == DNGIO_OK) parent.push_back(integers(id, Long, {offset}));
      return status;
    };
    auto status = add_directory(metadata->interoperability, photo, 40965);
    if(status != DNGIO_OK) return status;
    if(!photo.empty())
    {
      photo.push_back(integers(40962, Long, {width}));
      photo.push_back(integers(40963, Long, {height}));
    }
    status = add_directory(std::move(photo), tags, 34665);
    if(status != DNGIO_OK) return status;
    status = add_directory(metadata->gps, tags, 34853);
    if(status != DNGIO_OK) return status;
  }
  uint32_t ifd_offset;
  const auto status = write_directory(writer, tags, ifd_offset);
  if(status != DNGIO_OK) return status;
  if(std::fseek(writer.output, 4, SEEK_SET)) return DNGIO_IO_ERROR;
  const uint8_t pointer[] = {uint8_t(ifd_offset), uint8_t(ifd_offset >> 8),
                             uint8_t(ifd_offset >> 16), uint8_t(ifd_offset >> 24)};
  if(std::fwrite(pointer, 1, sizeof(pointer), writer.output) != sizeof(pointer)
     || std::fseek(writer.output, long(writer.offset), SEEK_SET) || std::fflush(writer.output))
    return DNGIO_IO_ERROR;
  return DNGIO_OK;
}
}

static dngio_status write_dng(FILE *output, const uint16_t *samples, size_t capacity,
                                               uint32_t width, uint32_t height, size_t row_stride,
                                               const dngio_bayer_metadata *metadata,
                                               const dngio_dng_export_options *options, bool linear)
{
  capacity = std::min(capacity, SIZE_MAX / sizeof(*samples));
  const unsigned channels = linear ? 3 : 1;
  const size_t row_samples = size_t(width) * channels;
  if(!output || !samples || !metadata || !options
     || width < 2 || height < 2 || width > UINT16_MAX || height > UINT16_MAX
     || row_samples > capacity || row_stride < row_samples || height - 1 > (capacity - row_samples) / row_stride)
    return DNGIO_INVALID_ARGUMENT;
  const auto compression = options->compression;
  // Avoid the libjxl 0.11.1 fast lossless crash on 16-bit grayscale tiles.
  const auto effort = compression == DNGIO_DNG_JXL_LOSSLESS && !linear && options->jxl_effort == 1
                      ? 2 : options->jxl_effort;
  const bool single_strip = compression == DNGIO_DNG_JXL_LOSSY_SINGLE;
  const bool lossy_tiled = compression == DNGIO_DNG_JXL_LOSSY_TILED;
  const bool lossy_mosaic = lossy_tiled || single_strip;
  const bool baseline_jpeg = compression == DNGIO_DNG_JPEG_LOSSY_LINEAR;
  const unsigned bits = options->bits_per_sample ? options->bits_per_sample : baseline_jpeg ? 8 : 16;
  if(baseline_jpeg ? bits != 8 : (bits != 10 && bits != 12 && bits != 14 && bits != 16))
    return DNGIO_INVALID_ARGUMENT;
  const auto max_code = (1U << bits) - 1;
  const bool lossless_jpeg = compression == DNGIO_DNG_JPEG_LOSSLESS;
  const bool lossy = lossy_mosaic || compression == DNGIO_DNG_JXL_LOSSY_LINEAR;
  const bool jxl = lossy || compression == DNGIO_DNG_JXL_LOSSLESS;
  const auto distance = lossy ? options->jxl_distance : 0.0f;
  if((!jxl && !baseline_jpeg && !lossless_jpeg && compression != DNGIO_DNG_UNCOMPRESSED)
     || (linear && lossy_mosaic)
     || (!linear && (baseline_jpeg || compression == DNGIO_DNG_JXL_LOSSY_LINEAR))
     || effort < 0 || effort > 9 || options->jpeg_quality < 0 || options->jpeg_quality > 100
     || (lossy && !(distance > 0 && distance <= 25)))
    return DNGIO_INVALID_ARGUMENT;
  const auto &m = *metadata;
  const bool interleaved = lossy_mosaic || (compression == DNGIO_DNG_JXL_LOSSLESS && !linear && !m.xtrans);
  if(!valid_camera_name(m.unique_camera_model)
     || (m.camera_make && !valid_camera_name(m.camera_make))
     || (m.camera_model && !valid_camera_name(m.camera_model))
     || !m.illuminant || m.orientation > 8 || !std::isfinite(m.baseline_exposure)
     || std::abs(m.baseline_exposure) > 1000)
    return DNGIO_INVALID_ARGUMENT;
  if(!linear)
  {
    if(!m.white_level || m.white_level > max_code || *std::max_element(m.black_level, m.black_level + 4) >= m.white_level)
      return DNGIO_INVALID_ARGUMENT;
    if(bits != 16)
      for(uint32_t y = 0; y < height; ++y)
      {
        const auto *row = samples + size_t(y) * row_stride;
        if(std::any_of(row, row + row_samples, [&](uint16_t v) { return v > max_code; }))
          return DNGIO_INVALID_ARGUMENT;
      }
    if(m.xtrans)
    {
      if(lossy_mosaic) return DNGIO_UNSUPPORTED;
      if(std::any_of(m.xtrans, m.xtrans + 36, [](uint8_t v) { return v > 2; }))
        return DNGIO_INVALID_ARGUMENT;
    }
    else if(std::count(m.cfa, m.cfa + 4, 0) != 1 || std::count(m.cfa, m.cfa + 4, 1) != 2
            || std::count(m.cfa, m.cfa + 4, 2) != 1 || (m.cfa[0] == 1) != (m.cfa[3] == 1))
      return DNGIO_INVALID_ARGUMENT;
  }

  std::array<uint32_t, 4> active{0, 0, height, width};
  if(std::any_of(m.active_area, m.active_area + 4, [](uint32_t x) { return x != 0; }))
    std::copy_n(m.active_area, 4, active.begin());
  if(active[0] >= active[2] || active[1] >= active[3] || active[2] > height || active[3] > width)
    return DNGIO_INVALID_ARGUMENT;
  uint32_t matrix[9], neutral[3];
  double signed_matrix[9];
  for(unsigned i = 0; i < 9; ++i)
  {
    const double value = std::round(m.color_matrix[i] * denominator);
    if(!std::isfinite(value) || value < INT32_MIN || value > INT32_MAX) return DNGIO_INVALID_ARGUMENT;
    signed_matrix[i] = value;
    matrix[i] = uint32_t(int32_t(value));
  }
  const auto *c = signed_matrix;
  if(c[0] * (c[4] * c[8] - c[5] * c[7]) - c[1] * (c[3] * c[8] - c[5] * c[6])
     + c[2] * (c[3] * c[7] - c[4] * c[6]) == 0)
    return DNGIO_INVALID_ARGUMENT;
  for(unsigned i = 0; i < 3; ++i)
  {
    const double value = std::round(m.as_shot_neutral[i] * denominator);
    if(!std::isfinite(value) || value < 1 || value > UINT32_MAX) return DNGIO_INVALID_ARGUMENT;
    neutral[i] = uint32_t(value);
  }

  try
  {
    std::vector<uint16_t> reduced;
    if(linear && bits != 16 && !baseline_jpeg)
    {
      reduced.resize(row_samples * height);
      for(uint32_t y = 0; y < height; ++y)
        std::transform(samples + size_t(y) * row_stride, samples + size_t(y) * row_stride + row_samples,
                       reduced.data() + size_t(y) * row_samples,
                       [=](uint16_t v) { return uint16_t((uint32_t(v) * max_code + 32767) / 65535); });
      samples = reduced.data();
      row_stride = row_samples;
    }
    constexpr uint32_t tile_size = 512;
    constexpr uint32_t field_alignment = 2 * tile_size;
    const uint32_t stored_width = lossy_tiled ? (width + field_alignment - 1) / field_alignment * field_alignment : width;
    const uint32_t stored_height = lossy_tiled ? (height + field_alignment - 1) / field_alignment * field_alignment : height;
    const auto block_width = single_strip ? width : tile_size;
    const auto block_height = single_strip ? height : tile_size;
    const auto block_samples = uint64_t(block_width) * block_height * channels;
    if(stored_width > UINT16_MAX || stored_height > UINT16_MAX
       || block_samples > std::vector<uint16_t>().max_size())
      return DNGIO_UNSUPPORTED;
    const size_t scanline_size = (row_samples * bits + 7) / 8;
    if(!jxl && !baseline_jpeg && !lossless_jpeg && 8 + uint64_t(scanline_size) * height > file_limit)
      return DNGIO_UNSUPPORTED;
    const unsigned phase = (active[0] & 1) * 2 + (active[1] & 1);
    std::array<uint16_t, 4> black;
    const unsigned repeat = m.xtrans ? 6 : 2;
    Bytes pattern(repeat * repeat);
    for(unsigned i = 0; i < 4; ++i)
    {
      black[i] = m.black_level[i ^ phase];
    }
    if(!linear)
    {
      const uint8_t *source_pattern = m.xtrans ? m.xtrans : &m.cfa[0];
      for(unsigned y = 0; y < repeat; ++y)
        for(unsigned x = 0; x < repeat; ++x)
          pattern[y * repeat + x] = source_pattern[((y + active[0]) % repeat) * repeat
                                                   + (x + active[1]) % repeat];
    }

    if(std::fseek(output, 0, SEEK_END)) return DNGIO_IO_ERROR;
    const auto length = std::ftell(output);
    if(length < 0) return DNGIO_IO_ERROR;
    if(length) return DNGIO_INVALID_ARGUMENT;
    Writer writer{output};
    const uint8_t header[] = {'I', 'I', 42, 0, 0, 0, 0, 0};
    if(writer.write(header, sizeof(header)) != DNGIO_OK) return DNGIO_IO_ERROR;
    std::vector<uint32_t> offsets, counts;
    if(jxl)
    {
      const uint32_t tiles_x = (stored_width + block_width - 1) / block_width;
      const uint32_t tile_count = tiles_x * ((stored_height + block_height - 1) / block_height);
      const auto fill_tile = [&](uint32_t index, uint16_t *tile)
      {
        const uint32_t x = (index % tiles_x) * block_width;
        const uint32_t y = (index / tiles_x) * block_height;
        if(interleaved)
        {
          for(uint32_t row = 0; row < block_height; ++row)
          {
            const auto *pixels = samples + size_t(sensor_coordinate(y + row, stored_height, height)) * row_stride;
            for(uint32_t col = 0; col < block_width; ++col)
              tile[size_t(row) * block_width + col] = pixels[sensor_coordinate(x + col, stored_width, width)];
          }
        }
        else
        {
          const auto rows = std::min(block_height, height - y);
          const auto columns = std::min(block_width, width - x);
          if(rows != block_height || columns != block_width) std::fill_n(tile, block_samples, 0);
          for(uint32_t row = 0; row < rows; ++row)
            std::copy_n(samples + size_t(y + row) * row_stride + size_t(x) * channels,
                        size_t(columns) * channels, tile + size_t(row) * block_width * channels);
        }
      };

      int workers = 1;
#ifdef _OPENMP
      if(!single_strip && !omp_in_parallel())
        workers = std::min({8, int(tile_count), omp_get_max_threads(), omp_get_thread_limit()});
#endif
      offsets.reserve(tile_count);
      counts.reserve(tile_count);
      if(workers == 1)
      {
        std::vector<uint16_t> tile(static_cast<size_t>(block_samples));
        const auto write = [&](const uint8_t *data, size_t size) { return writer.write(data, size); };
        for(uint32_t index = 0; index < tile_count; ++index)
        {
          fill_tile(index, tile.data());
          offsets.push_back(writer.offset);
          const auto status = encode_jpeg_xl(write, tile.data(), block_width, block_height, channels, bits,
                                             effort, distance, single_strip);
          if(status != DNGIO_OK) return status;
          counts.push_back(writer.offset - offsets.back());
        }
      }
#ifdef _OPENMP
      else
      {
        struct TileResult
        {
          Bytes bytes;
          dngio_status status;
        };
        // Keep only a bounded batch of encoded tiles and write them in TIFF order.
        const auto batch_size = std::min(tile_count, uint32_t(workers * 4));
        std::vector<TileResult> results(batch_size);
        std::vector<uint16_t> tiles(size_t(workers) * block_samples);
        for(uint32_t first = 0; first < tile_count;)
        {
          const int batch = int(std::min(batch_size, tile_count - first));
#pragma omp parallel for schedule(dynamic, 1) num_threads(workers)
          for(int slot = 0; slot < batch; ++slot)
          {
            auto &result = results[slot];
            result.bytes.clear();
            auto *tile = tiles.data() + size_t(omp_get_thread_num()) * block_samples;
            fill_tile(first + slot, tile);
            const auto write = [&](const uint8_t *data, size_t size)
            {
              result.bytes.insert(result.bytes.end(), data, data + size);
              return DNGIO_OK;
            };
            try
            {
              result.status = encode_jpeg_xl(write, tile, block_width, block_height, channels, bits,
                                              effort, distance, false);
            }
            catch(const std::bad_alloc &)
            {
              result.status = DNGIO_OUT_OF_MEMORY;
            }
          }
          for(int slot = 0; slot < batch; ++slot)
          {
            const auto &result = results[slot];
            if(result.status != DNGIO_OK) return result.status;
            offsets.push_back(writer.offset);
            const auto status = writer.write(result.bytes.data(), result.bytes.size());
            if(status != DNGIO_OK) return status;
            counts.push_back(writer.offset - offsets.back());
          }
          first += batch;
        }
      }
#endif
    }
    else if(baseline_jpeg || lossless_jpeg)
    {
      offsets.push_back(writer.offset);
      const auto status = baseline_jpeg ? encode_baseline_jpeg(writer, samples, width, height, row_stride,
                                                               options->jpeg_quality)
                                        : encode_lossless_jpeg(writer, samples, width, height, row_stride, channels, bits);
      if(status != DNGIO_OK) return status;
      counts.push_back(writer.offset - offsets.back());
    }
    else
    {
      Bytes scanline(scanline_size);
      offsets.push_back(writer.offset);
      for(uint32_t row = 0; row < height; ++row)
      {
        const auto *pixels = samples + size_t(row) * row_stride;
        if(bits == 16)
          for(size_t col = 0; col < row_samples; ++col)
          {
            scanline[2 * col] = uint8_t(pixels[col]);
            scanline[2 * col + 1] = uint8_t(pixels[col] >> 8);
          }
        else
        {
          uint32_t buffer = 0;
          unsigned pending = 0;
          auto dest = scanline.begin();
          for(size_t col = 0; col < row_samples; ++col)
          {
            buffer = (buffer << bits) | pixels[col];
            pending += bits;
            while(pending >= 8)
            {
              pending -= 8;
              *dest++ = uint8_t(buffer >> pending);
            }
          }
          if(pending) *dest = uint8_t(buffer << (8 - pending));
        }
        const auto status = writer.write(scanline.data(), scanline.size());
        if(status != DNGIO_OK) return status;
      }
      counts.push_back(writer.offset - offsets.back());
    }

    const auto *source_metadata = options->source_metadata;
    const bool keep_noise = source_metadata && source_metadata->noise_profile.id
                            && options->preserve_raw_layout && !linear && !lossy;
    const auto backward = jxl ? integers(50707, Byte, {1, 7, 1, 0})
                          : baseline_jpeg ? integers(50707, Byte, {1, 4, 0, 0})
                          : integers(50707, Byte, {1, 1, 0, 0});
    auto version = backward;
    version.id = 50706;
    if(version.data[1] < 3 && keep_noise) version.data[1] = 3;
    else if(version.data[1] < 2 && source_metadata
            && std::any_of(source_metadata->calibration.begin(), source_metadata->calibration.end(),
                           [](const Tag &tag) { return dngio::is_dng12_calibration_tag(tag.id); }))
      version.data[1] = 2;
    std::vector<Tag> tags{
      integers(254, Long, {0}), integers(256, Long, {stored_width}), integers(257, Long, {stored_height}),
      integers(259, Short, {jxl ? 52546U : baseline_jpeg ? 34892U : lossless_jpeg ? 7U : 1U}),
      integers(262, Short, {linear ? 34892U : 32803U}),
      integers(274, Short, {m.orientation ? unsigned(m.orientation) : 1U}), integers(277, Short, {channels}),
      integers(284, Short, {1}),
      version, backward, camera_name(50708, m.unique_camera_model),
      fractions(50721, SRational, matrix), fractions(50728, Rational, neutral),
      integers(50778, Short, {m.illuminant}), integer_tag(50829, Long, active)
    };
    if(keep_noise) tags.push_back(source_metadata->noise_profile);
    if(linear)
    {
      tags.push_back(integers(258, Short, {bits, bits, bits}));
      const unsigned white = (1U << bits) - 1;
      tags.push_back(integers(50717, Long, {white, white, white}));
      if(baseline_jpeg) tags.push_back(linearize_jpeg(width, height));
    }
    else
    {
      tags.push_back(integers(258, Short, {bits}));
      tags.push_back(integers(33421, Short, {repeat, repeat}));
      tags.push_back(integer_tag(33422, Byte, pattern));
      tags.push_back(integers(50710, Byte, {0, 1, 2}));
      tags.push_back(integers(50711, Short, {1}));
      tags.push_back(m.xtrans ? integers(50713, Short, {1, 1}) : integers(50713, Short, {2, 2}));
      tags.push_back(m.xtrans ? integers(50714, Short, {m.black_level[0]}) : integer_tag(50714, Short, black));
      tags.push_back(integers(50717, Long, {m.white_level}));
    }
    tags.push_back(integers(50719, Long, {0, 0}));
    tags.push_back(integers(50720, Long, {active[3] - active[1], active[2] - active[0]}));
    const uint32_t exposure[] = {uint32_t(int32_t(std::lround(m.baseline_exposure * denominator)))};
    tags.push_back(fractions(50730, SRational, exposure));
    if(valid_camera_name(m.original_raw_filename)) tags.push_back(camera_name(50827, m.original_raw_filename));
    if(m.camera_make) tags.push_back(camera_name(271, m.camera_make));
    if(m.camera_model) tags.push_back(camera_name(272, m.camera_model));
    if(jxl && !single_strip)
    {
      tags.push_back(integers(322, Long, {tile_size}));
      tags.push_back(integers(323, Long, {tile_size}));
      tags.push_back(integer_tag(324, Long, offsets));
      tags.push_back(integer_tag(325, Long, counts));
    }
    else
    {
      tags.push_back(integer_tag(273, Long, offsets));
      tags.push_back(integers(278, Long, {height}));
      tags.push_back(integer_tag(279, Long, counts));
    }
    if(jxl)
    {
      uint32_t distance_bits;
      static_assert(sizeof(distance_bits) == sizeof(distance));
      std::memcpy(&distance_bits, &distance, sizeof(distance_bits));
      tags.push_back(integers(52553, Float, {distance_bits}));
      if(effort) tags.push_back(integers(52554, Long, {uint32_t(effort)}));
      if(interleaved)
      {
        tags.push_back(integers(50975, Long, {2}));
        tags.push_back(integers(52547, Long, {2}));
      }
    }
    return write_metadata(writer, tags, *options,
                          active[3] - active[1], active[2] - active[0], m.orientation ? m.orientation : 1);
  }
  catch(const std::bad_alloc &)
  {
    return DNGIO_OUT_OF_MEMORY;
  }
}

dngio_status dngio_write_bayer_dng_with_options(FILE *output, const uint16_t *samples, size_t capacity,
                                               uint32_t width, uint32_t height, size_t row_stride,
                                               const dngio_bayer_metadata *metadata,
                                               const dngio_dng_export_options *options)
{
  if(!options || (options->compression != DNGIO_DNG_JPEG_LOSSY_LINEAR
                  && options->compression != DNGIO_DNG_JXL_LOSSY_LINEAR))
    return write_dng(output, samples, capacity, width, height, row_stride, metadata, options, false);

  const auto pattern = metadata ? (metadata->xtrans ? metadata->xtrans : metadata->cfa) : nullptr;
  const unsigned repeat = metadata && metadata->xtrans ? 6 : 2;
  if(!samples || !pattern || !width || !height || width > UINT16_MAX || height > UINT16_MAX
     || row_stride < width || capacity < width || (height - 1) > (capacity - width) / row_stride
     || std::any_of(pattern, pattern + repeat * repeat, [](uint8_t c) { return c > 2; }))
    return DNGIO_INVALID_ARGUMENT;

  auto m = *metadata;
  const std::array<uint32_t, 4> full{0, 0, height, width};
  if(std::all_of(m.active_area, m.active_area + 4, [](uint32_t v) { return !v; }))
    std::copy(full.begin(), full.end(), m.active_area);
  const auto top = m.active_area[0], left = m.active_area[1];
  if(top >= m.active_area[2] || m.active_area[2] > height
     || left >= m.active_area[3] || m.active_area[3] > width)
    return DNGIO_INVALID_ARGUMENT;
  width = m.active_area[3] - left;
  height = m.active_area[2] - top;
  std::fill_n(m.active_area, 4, 0);
  float normalization[4];
  for(unsigned i = 0; i < 4; ++i)
  {
    if(m.white_level <= m.black_level[i]) return DNGIO_INVALID_ARGUMENT;
    normalization[i] = float(UINT16_MAX) / (m.white_level - m.black_level[i]);
  }
  try
  {
    const auto sample_count = uint64_t(width) * height * 3;
    if(sample_count > std::vector<uint16_t>().max_size()) return DNGIO_UNSUPPORTED;
    std::vector<uint16_t> rgb(static_cast<size_t>(sample_count));
    const int radius = repeat == 6 ? 2 : 1;
    const auto plane_at = [&](unsigned x, unsigned y) { return pattern[y % repeat * repeat + x % repeat]; };
    for(int y = 0; y < int(height); ++y)
      for(int x = 0; x < int(width); ++x)
      {
        const auto center = plane_at(left + x, top + y);
        float sum[3]{};
        unsigned count[3]{};
        for(int dy = std::max(-radius, -y); dy <= std::min(radius, int(height) - 1 - y); ++dy)
          for(int dx = std::max(-radius, -x); dx <= std::min(radius, int(width) - 1 - x); ++dx)
          {
            const unsigned col = left + x + dx, row = top + y + dy;
            const auto plane = plane_at(col, row);
            if(plane == center && (dx || dy)) continue;
            const unsigned site = repeat == 6 ? 0 : (row & 1) * 2 + (col & 1);
            const int value = samples[size_t(row) * row_stride + col] - m.black_level[site];
            sum[plane] += std::clamp(value * normalization[site], 0.0f, float(UINT16_MAX));
            ++count[plane];
          }
        for(unsigned c = 0; c < 3; ++c)
          rgb[(size_t(y) * width + x) * 3 + c] = count[c] ? uint16_t(sum[c] / count[c] + 0.5f) : 0;
      }
    auto linear_options = *options;
    linear_options.preserve_raw_layout = 0;
    return write_dng(output, rgb.data(), rgb.size(), width, height, size_t(width) * 3,
                     &m, &linear_options, true);
  }
  catch(const std::bad_alloc &)
  {
    return DNGIO_OUT_OF_MEMORY;
  }
}

dngio_status dngio_write_linear_dng(FILE *output, const uint16_t *samples, size_t capacity,
                                   uint32_t width, uint32_t height, size_t row_stride,
                                   const dngio_bayer_metadata *metadata,
                                   const dngio_dng_export_options *options)
{
  return write_dng(output, samples, capacity, width, height, row_stride, metadata, options, true);
}

float dngio_jxl_distance_from_quality(float quality)
{
  return JxlEncoderDistanceFromQuality(quality);
}

dngio_status dngio_write_bayer_dng(FILE *output, const uint16_t *samples, size_t capacity,
                                  uint32_t width, uint32_t height, size_t row_stride,
                                  const dngio_bayer_metadata *metadata,
                                  dngio_dng_compression compression, int jxl_effort)
{
  dngio_dng_export_options options{};
  options.compression = compression;
  options.jxl_effort = jxl_effort;
  options.jxl_distance = 1.0f;
  return dngio_write_bayer_dng_with_options(output, samples, capacity, width, height, row_stride,
                                           metadata, &options);
}
