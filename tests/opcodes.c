#include "libdngio.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { \
  if(!(condition)) { fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while(0)

static void put32(uint8_t *p, uint32_t v)
{
  p[0] = v >> 24;
  p[1] = v >> 16;
  p[2] = v >> 8;
  p[3] = v;
}

static void put_double(uint8_t *p, double value)
{
  uint64_t bits;
  memcpy(&bits, &value, sizeof(bits));
  put32(p, bits >> 32);
  put32(p + 4, bits);
}

static void put_float(uint8_t *p, float value)
{
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  put32(p, bits);
}

static void put_entry(uint8_t *p, unsigned id, unsigned bytes)
{
  put32(p, id);
  put32(p + 4, 0x01030000);
  put32(p + 12, bytes);
}

static int test_tables(void)
{
  uint8_t list[62 + 4 * 60] = {0};
  put32(list, 5);
  put_entry(list + 4, 7, 42);
  const uint32_t region[] = {0, 0, 2, 2, 0, 1, 1, 1};
  for(unsigned i = 0; i < 8; ++i) put32(list + 20 + i * 4, region[i]);
  put32(list + 52, 3);
  list[57] = 100;
  list[59] = 200;
  list[60] = 1;
  list[61] = 44;
  const float factors[][2] = {{25, -25}, {-5, 5}, {2, 1}, {1, 3}};
  for(unsigned i = 0; i < 4; ++i)
  {
    uint8_t *entry = list + 62 + i * 60;
    put_entry(entry, 10 + i, 44);
    for(unsigned j = 0; j < 8; ++j) put32(entry + 16 + j * 4, region[j]);
    put32(entry + 48, 2);
    for(unsigned j = 0; j < 2; ++j) put_float(entry + 52 + j * 4, factors[i][j]);
  }
  dngio_opcode_plan *plan = NULL;
  uint32_t applied = 0;
  uint16_t rgb[] = {1, 10, 20, 2, 30, 40, 30, 50, 60, 0, 70, 80};
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 2, 2, 2, 3, 1, &plan) == DNGIO_OK);
  CHECK(dngio_apply_opcodes_u16(plan, rgb, 12, 3, &applied) == DNGIO_OK);
  CHECK(rgb[0] == 440 && rgb[3] == 1980 && rgb[6] == 270 && rgb[9] == 240);
  CHECK(rgb[1] == 10 && rgb[11] == 80);
  dngio_free_opcodes(plan);
  float linear[] = {1.0f / 65535, 2, 3, 2.0f / 65535, 2, 3, 40, 2, 3, 0, 2, 3};
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 3, 2, 2, 3, 1, &plan) == DNGIO_OK);
  CHECK(dngio_apply_stage3_f32(plan, linear, 12, 3, &applied) == DNGIO_OK);
  CHECK((unsigned)(linear[3] * 65535 + 0.5f) == 1980 && linear[4] == 2);
  dngio_free_opcodes(plan);
  put32(list + 62 + 48, 1);
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 2, 2, 2, 3, 1, &plan) == DNGIO_INVALID_ARGUMENT);
  return 0;
}

static int test_bad_pixels(void)
{
  uint8_t list[80] = {0};
  put32(list, 2);
  put_entry(list + 4, 4, 8);
  put_entry(list + 28, 5, 36);
  put32(list + 44, 1);
  put32(list + 48, 1);
  put32(list + 52, 1);
  const uint32_t point_and_rect[] = {2, 1, 1, 2, 8, 8};
  for(unsigned i = 0; i < 6; ++i) put32(list + 56 + i * 4, point_and_rect[i]);
  uint16_t samples[100];
  for(unsigned y = 0; y < 10; ++y)
    for(unsigned x = 0; x < 10; ++x)
      samples[10 * y + x] = ((x + y) & 1) ? 200 : (y & 1) ? 300 : 100;
  samples[90] = 0; // Bayer green on the image edge.
  samples[21] = 65000;
  for(unsigned y = 1; y < 8; ++y)
    for(unsigned x = 2; x < 8; ++x) samples[y * 10 + x] = 65000;
  dngio_opcode_plan *plan = NULL;
  uint32_t applied = 0;
  // Both Bayer repair opcodes use phase 1.
  put32(list + 24, 1);
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 1, 10, 10, 1, 1, &plan) == DNGIO_OK);
  CHECK(dngio_apply_opcodes_u16(plan, samples, 100, 1, &applied) == DNGIO_OK);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_1);
  for(unsigned y = 0; y < 10; ++y)
    for(unsigned x = 0; x < 10; ++x)
      CHECK(samples[10 * y + x] == (((x + y) & 1) ? 200 : (y & 1) ? 300 : 100));
  dngio_free_opcodes(plan);
  put32(list + 76, 11);
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 1, 10, 10, 1, 1, &plan) == DNGIO_INVALID_ARGUMENT);
  return 0;
}

int main(void)
{
  CHECK(test_tables() == 0);
  CHECK(test_bad_pixels() == 0);
  uint8_t list[112] = {0};
  put32(list, 1);
  put32(list + 4, 9);
  put32(list + 8, 0x01030000);
  put32(list + 16, 92);
  uint8_t *payload = list + 20;
  const uint32_t area[] = {0, 1, 2, 4, 0, 3, 1, 2, 2, 2};
  for(unsigned i = 0; i < 10; ++i) put32(payload + i * 4, area[i]);
  put_double(payload + 40, 0.5);
  put_double(payload + 48, 0.5);
  put_double(payload + 56, 0.25);
  put_double(payload + 64, 0.25);
  put32(payload + 72, 1);
  for(unsigned i = 0; i < 4; ++i)
  {
    float gain = i + 1;
    uint32_t bits;
    memcpy(&bits, &gain, sizeof(bits));
    put32(payload + 76 + i * 4, bits);
  }

  uint16_t rgb[32];
  for(unsigned i = 0; i < 32; ++i) rgb[i] = i % 4 == 3 ? 123 : 1000;
  dngio_opcode_plan *plan = NULL;
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 2, 4, 2, 3, 1, &plan) == DNGIO_OK);
  uint32_t applied = 0;
  CHECK(dngio_apply_opcodes_u16(plan, rgb, 31, 4, &applied) == DNGIO_INVALID_ARGUMENT);
  CHECK(dngio_apply_opcodes_u16(plan, rgb, 32, 4, &applied) == DNGIO_OK);
  CHECK(dngio_apply_opcodes_u16(plan, rgb, 32, 4, &applied) == DNGIO_INVALID_ARGUMENT);
  CHECK(applied == DNGIO_APPLIED_OPCODE_LIST_2);
  const unsigned expected[] = {1000, 1250, 1000, 2000, 1000, 3250, 1000, 4000};
  for(unsigned i = 0; i < 32; ++i) CHECK(rgb[i] == (i % 4 == 3 ? 123 : expected[i / 4]));
  dngio_free_opcodes(plan);
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list) - 1, 3, 4, 2, 3, 1, &plan)
        == DNGIO_INVALID_ARGUMENT);
  CHECK(!plan);
  put32(list + 4, 127);
  CHECK(dngio_prepare_opcodes_u16(list, sizeof(list), 3, 4, 2, 3, 1, &plan) == DNGIO_UNSUPPORTED);
  CHECK(!plan);
  uint8_t polynomial[72] = {0};
  put32(polynomial, 1);
  put32(polynomial + 4, 8);
  put32(polynomial + 8, 0x01030000);
  put32(polynomial + 16, 52);
  const uint32_t region[] = {0, 0, 1, 1, 0, 3, 1, 1, 1};
  for(unsigned i = 0; i < 9; ++i) put32(polynomial + 20 + i * 4, region[i]);
  put_double(polynomial + 56, 17);
  put_double(polynomial + 64, 2);
  uint16_t pixel[] = {100, 200, 300, 123};
  CHECK(dngio_prepare_opcodes_u16(polynomial, sizeof(polynomial), 1, 1, 1, 3, 1, &plan)
        == DNGIO_OK);
  CHECK(dngio_apply_opcodes_u16(plan, pixel, 4, 4, &applied) == DNGIO_OK);
  CHECK(applied == (DNGIO_APPLIED_OPCODE_LIST_1 | DNGIO_APPLIED_OPCODE_LIST_2));
  CHECK(pixel[0] == 217 && pixel[1] == 417 && pixel[2] == 617 && pixel[3] == 123);
  dngio_free_opcodes(plan);

  // The GainMap uses the dimensions and coordinates after TrimBounds.
  uint8_t trimmed[sizeof(list) + 32] = {0};
  put32(trimmed, 2);
  put32(trimmed + 4, 6);
  put32(trimmed + 8, 0x01030000);
  put32(trimmed + 16, 16);
  put32(trimmed + 20, 1);
  put32(trimmed + 24, 1);
  put32(trimmed + 28, 3);
  put32(trimmed + 32, 5);
  put32(list + 4, 9);
  memcpy(trimmed + 36, list + 4, sizeof(list) - 4);
  CHECK(dngio_prepare_opcodes_u16(trimmed, sizeof(trimmed), 3, 5, 3, 3, 1, &plan) == DNGIO_OK);
  uint32_t left = 0, top = 0, width = 0, height = 0;
  dngio_opcode_output_bounds(plan, &left, &top, &width, &height);
  CHECK(left == 1 && top == 1 && width == 4 && height == 2);
  float demosaiced[60];
  for(unsigned i = 0; i < 60; ++i) demosaiced[i] = i % 4 == 3 ? (float)(i / 4) : 2.0f;
  CHECK(dngio_apply_stage3_f32(plan, demosaiced, 59, 4, &applied) == DNGIO_INVALID_ARGUMENT);
  CHECK(dngio_apply_stage3_f32(plan, demosaiced, 60, 4, &applied) == DNGIO_OK);
  CHECK(applied & DNGIO_APPLIED_OPCODE_LIST_3);
  CHECK(demosaiced[4] == 2.5f && demosaiced[15] == 9.0f);
  CHECK(demosaiced[28] == 8.0f && demosaiced[31] == 14.0f);
  dngio_free_opcodes(plan);
  put32(trimmed + 24, 5);
  CHECK(dngio_prepare_opcodes_u16(trimmed, sizeof(trimmed), 3, 5, 3, 3, 1, &plan)
        == DNGIO_INVALID_ARGUMENT);
  return 0;
}
