#include "libdngio.h"

#include <jxl/encode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
  if(!(condition)) { fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while(0)

static int check_jxl(uint32_t bits, uint32_t width, uint32_t height, int lossless)
{
  static uint16_t source[1024 * 768], output[1024 * 768];
  static uint8_t compressed[2 * sizeof(source)];
  const size_t samples = (size_t)width * height;
  const size_t bytes = samples * sizeof(*source);
  CHECK(samples <= sizeof(source) / sizeof(*source));
  for(size_t i = 0; i < samples; ++i)
    source[i] = lossless ? (i * 3337 + i / width * 19) & ((1U << bits) - 1)
                         : 4096 + 320 * (i % width) + 128 * (i / width);
  uint8_t *next = compressed;
  size_t available = sizeof(compressed);
  const JxlPixelFormat format = { 1, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0 };
  const JxlBitDepth depth = { JXL_BIT_DEPTH_FROM_CODESTREAM, 0, 0 };

  JxlEncoder *encoder = JxlEncoderCreate(NULL);
  CHECK(encoder);
  JxlBasicInfo info;
  JxlEncoderInitBasicInfo(&info);
  info.xsize = width;
  info.ysize = height;
  info.bits_per_sample = bits;
  info.num_color_channels = 1;
  info.uses_original_profile = lossless ? JXL_TRUE : JXL_FALSE;
  CHECK(JxlEncoderSetBasicInfo(encoder, &info) == JXL_ENC_SUCCESS);
  JxlColorEncoding color;
  JxlColorEncodingSetToSRGB(&color, JXL_TRUE);
  CHECK(JxlEncoderSetColorEncoding(encoder, &color) == JXL_ENC_SUCCESS);
  JxlEncoderFrameSettings *frame = JxlEncoderFrameSettingsCreate(encoder, NULL);
  CHECK(frame);
  CHECK((lossless ? JxlEncoderSetFrameLossless(frame, JXL_TRUE)
                  : JxlEncoderSetFrameDistance(frame, 0.2f)) == JXL_ENC_SUCCESS);
  CHECK(JxlEncoderSetFrameBitDepth(frame, &depth) == JXL_ENC_SUCCESS);
  CHECK(JxlEncoderAddImageFrame(frame, &format, source, bytes) == JXL_ENC_SUCCESS);
  JxlEncoderCloseInput(encoder);
  CHECK(JxlEncoderProcessOutput(encoder, &next, &available) == JXL_ENC_SUCCESS);
  JxlEncoderDestroy(encoder);

  const size_t size = sizeof(compressed) - available;
  CHECK(dngio_decode_jxl_u16(compressed, size, width, height, output, samples) == DNGIO_OK);
  if(!lossless)
  {
    for(size_t i = 0; i < samples; ++i)
      CHECK(abs((int)output[i] - source[i]) < 512);
    return 0;
  }
  CHECK(memcmp(source, output, bytes) == 0);
  memset(output, 0, bytes);
  CHECK(dngio_decode_jxl_u16_threaded(compressed, size, width, height, output, samples, 4) == DNGIO_OK);
  CHECK(memcmp(source, output, bytes) == 0);
  CHECK(dngio_decode_jxl_u16(compressed, size, width, height, output, samples - 1) == DNGIO_INVALID_ARGUMENT);
  CHECK(dngio_decode_jxl_u16(compressed, size, height, width, output, samples) == DNGIO_DECODE_ERROR);
  CHECK(dngio_decode_jxl_u16(compressed, size / 2, width, height, output, samples) == DNGIO_DECODE_ERROR);
  return 0;
}

int main(void)
{
  const uint16_t stored[] = { 0, 2, 4, 1, 3, 10, 12, 14, 11, 13, 5, 7, 9, 6, 8 };
  uint16_t sensor[15];
  CHECK(check_jxl(12, 4, 3, 1) == 0);
  CHECK(check_jxl(16, 1024, 768, 1) == 0);
  CHECK(check_jxl(16, 128, 96, 0) == 0);
  CHECK(dngio_restore_sensor_order_u16(stored, sensor, 5, 3, 2, 2, 15) == DNGIO_OK);
  for(uint16_t i = 0; i < 15; ++i) CHECK(sensor[i] == i);
  CHECK(dngio_restore_sensor_order_u16(stored, sensor, 5, 3, 2, 2, 14) == DNGIO_INVALID_ARGUMENT);
  return 0;
}
