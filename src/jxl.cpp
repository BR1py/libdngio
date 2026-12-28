#include "libdngio.h"

#include <algorithm>
#include <exception>
#include <jxl/decode.h>
#include <jxl/resizable_parallel_runner.h>
#include <memory>

namespace
{
bool fits(uint32_t width, uint32_t height, size_t capacity)
{
  return width && height && height <= capacity / width
         && height <= (SIZE_MAX / sizeof(uint16_t)) / width;
}

uint32_t stored_coordinate(uint32_t coordinate, uint32_t extent, uint32_t fields)
{
  const uint32_t field = coordinate % fields;
  const uint32_t extra = extent % fields;
  return field * (extent / fields) + (field < extra ? field : extra) + coordinate / fields;
}
}

static dngio_status decode_jxl_u16(const void *compressed, size_t compressed_bytes,
                                   uint32_t width, uint32_t height,
                                   uint16_t *samples, size_t sample_capacity,
                                   unsigned max_threads, unsigned channels, bool full_range)
{
  if(!compressed || !compressed_bytes || !samples
     || !fits(width, height, std::min(sample_capacity, SIZE_MAX / sizeof(*samples)) / channels))
    return DNGIO_INVALID_ARGUMENT;

  std::unique_ptr<void, decltype(&JxlResizableParallelRunnerDestroy)>
      runner(nullptr, JxlResizableParallelRunnerDestroy);
  const std::unique_ptr<JxlDecoder, decltype(&JxlDecoderDestroy)>
      decoder(JxlDecoderCreate(nullptr), JxlDecoderDestroy);
  if(!decoder) return DNGIO_DECODE_ERROR;
  const auto dec = decoder.get();
  if(max_threads > 1)
  {
    const auto threads = std::min<size_t>(max_threads, JxlResizableParallelRunnerSuggestThreads(width, height));
    if(threads > 1)
    {
      try
      {
        runner.reset(JxlResizableParallelRunnerCreate(nullptr));
        // The calling thread participates alongside the runner's workers.
        if(runner) JxlResizableParallelRunnerSetThreads(runner.get(), threads - 1);
      }
      catch(const std::exception &)
      {
        runner.reset();
      }
      if(runner && JxlDecoderSetParallelRunner(dec, JxlResizableParallelRunner, runner.get()) != JXL_DEC_SUCCESS)
        return DNGIO_DECODE_ERROR;
    }
  }
  if(JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE)
         != JXL_DEC_SUCCESS
     || JxlDecoderSetKeepOrientation(dec, JXL_TRUE) != JXL_DEC_SUCCESS
     || JxlDecoderSetInput(dec, static_cast<const uint8_t *>(compressed), compressed_bytes)
            != JXL_DEC_SUCCESS)
    return DNGIO_DECODE_ERROR;
  JxlDecoderCloseInput(dec);

  if(JxlDecoderProcessInput(dec) != JXL_DEC_BASIC_INFO) return DNGIO_DECODE_ERROR;
  JxlBasicInfo info{};
  if(JxlDecoderGetBasicInfo(dec, &info) != JXL_DEC_SUCCESS
     || info.xsize != width || info.ysize != height)
    return DNGIO_DECODE_ERROR;
  if(info.have_animation || info.num_color_channels != channels || info.num_extra_channels
     || info.exponent_bits_per_sample || info.bits_per_sample < (channels == 1 ? 8u : 9u)
     || info.bits_per_sample > 16)
    return DNGIO_UNSUPPORTED;
  if(JxlDecoderProcessInput(dec) != JXL_DEC_COLOR_ENCODING) return DNGIO_DECODE_ERROR;
  if(channels == 1 && !info.uses_original_profile)
  {
    JxlColorEncoding original{};
    if((!full_range && info.bits_per_sample != 16)
       || JxlDecoderGetColorAsEncodedProfile(dec, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &original)
              != JXL_DEC_SUCCESS
       || (original.transfer_function != JXL_TRANSFER_FUNCTION_LINEAR
           && original.transfer_function != JXL_TRANSFER_FUNCTION_SRGB))
      return DNGIO_UNSUPPORTED;
    // Keep the stored transfer function for DNG opcodes that undo it.
    if(JxlDecoderSetOutputColorProfile(dec, &original, nullptr, 0) != JXL_DEC_SUCCESS)
      return DNGIO_DECODE_ERROR;
  }

  const JxlPixelFormat format{channels, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0};
  const JxlBitDepth depth{full_range ? JXL_BIT_DEPTH_FROM_PIXEL_FORMAT : JXL_BIT_DEPTH_FROM_CODESTREAM, 0, 0};
  const size_t bytes = size_t(width) * height * channels * sizeof(*samples);
  size_t required = 0;
  if(JxlDecoderProcessInput(dec) != JXL_DEC_NEED_IMAGE_OUT_BUFFER
     || JxlDecoderImageOutBufferSize(dec, &format, &required) != JXL_DEC_SUCCESS
     || required != bytes
     || JxlDecoderSetImageOutBuffer(dec, &format, samples, bytes) != JXL_DEC_SUCCESS
     || JxlDecoderSetImageOutBitDepth(dec, &depth) != JXL_DEC_SUCCESS
     || JxlDecoderProcessInput(dec) != JXL_DEC_FULL_IMAGE
     || JxlDecoderProcessInput(dec) != JXL_DEC_SUCCESS)
    return DNGIO_DECODE_ERROR;

  return DNGIO_OK;
}

dngio_status dngio_decode_jxl_u16(const void *compressed, size_t compressed_bytes,
                                  uint32_t width, uint32_t height,
                                  uint16_t *samples, size_t sample_capacity)
{
  return decode_jxl_u16(compressed, compressed_bytes, width, height, samples, sample_capacity, 1, 1, false);
}

dngio_status dngio_decode_jxl_u16_threaded(const void *compressed, size_t compressed_bytes,
                                          uint32_t width, uint32_t height,
                                          uint16_t *samples, size_t sample_capacity,
                                          unsigned max_threads)
{
  return decode_jxl_u16(compressed, compressed_bytes, width, height, samples, sample_capacity, max_threads, 1, false);
}

dngio_status dngio_decode_jxl_full_u16(const void *compressed, size_t compressed_bytes,
                                      uint32_t width, uint32_t height, unsigned channels,
                                      uint16_t *samples, size_t sample_capacity,
                                      unsigned max_threads)
{
  if(channels != 1 && channels != 3) return DNGIO_INVALID_ARGUMENT;
  return decode_jxl_u16(compressed, compressed_bytes, width, height, samples, sample_capacity,
                        max_threads, channels, true);
}

dngio_status dngio_restore_sensor_order_u16(const uint16_t *stored, uint16_t *sensor,
                                                      uint32_t width, uint32_t height,
                                                      uint32_t row_fields, uint32_t column_fields,
                                                      size_t sample_capacity)
{
  if(!stored || !sensor || stored == sensor || !fits(width, height, sample_capacity)
     || !row_fields || row_fields > height || !column_fields || column_fields > width)
    return DNGIO_INVALID_ARGUMENT;

  for(uint32_t y = 0; y < height; ++y)
  {
    const size_t stored_row = size_t(stored_coordinate(y, height, row_fields)) * width;
    for(uint32_t x = 0; x < width; ++x)
      sensor[size_t(y) * width + x] = stored[stored_row + stored_coordinate(x, width, column_fields)];
  }
  return DNGIO_OK;
}
