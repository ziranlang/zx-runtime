/* Exhaustive block boundaries, unaligned views and matching bytes in the wrong lane. */
#include "../src/zx/value.c"
#include <assert.h>
#include <stdio.h>

static void searches(void) {
  unsigned char raw[640];
  for (int kind = ZX_TA_I8; kind <= ZX_TA_U32; kind++) {
    unsigned width = kind <= ZX_TA_CLAMPED ? 1 : kind <= ZX_TA_U16 ? 2 : 4;
    int sign = kind == ZX_TA_I8 || kind == ZX_TA_I16 || kind == ZX_TA_I32;
    double key = sign ? -1 : (double)((UINT64_C(1) << (width * 8)) - 1);
    for (unsigned n = 1; n <= 137; n++) {
      unsigned char *b = raw + 1 + n % 13;
      NumericView v = {.span.data = b, .length = n, .width = width, .kind = kind};
      memset(raw, 255, sizeof raw);
      for (unsigned j = 0; j < n; j++) {
        b[j * width + j % width] = 0;
      }
      assert(view_search(&v, key, 0, 1, 0) == -1);
      assert(view_search(&v, key, n - 1, -1, 0) == -1);
      assert(view_search(&v, key, INFINITY, 1, 0) == -1);
      assert(view_search(&v, key, -INFINITY, -1, 0) == -1);
      for (unsigned i = 0; i < n; i++) {
        b[i * width + i % width] = 255;
        assert(view_search(&v, key, i / 2, 1, 0) == i);
        assert(view_search(&v, key, (n + i) / 2, -1, 0) == i);
        assert(view_search(&v, key, i + 1, 1, 0) == -1);
        assert(view_search(&v, key, (int)i - 1, -1, 0) == -1);
        assert(view_search(&v, key + 0.5, 0, 1, 0) == -1);
        assert(view_search(&v, NAN, 0, 1, 1) == -1);
#ifdef ZX_LINUX_TEXT_SSE2
        for (int reverse = 0; reverse < 2; reverse++) {
          size_t length = n * width, at = i * width;
          if (__builtin_cpu_supports("avx2")) {
            assert(view_scan256(b, length, UINT32_MAX, width, reverse) ==
                   ((reverse ? at >= length % 32 : at < length - length % 32)
                        ? at
                        : SIZE_MAX));
          }
          if (__builtin_cpu_supports("avx512bw")) {
            assert(view_scan512(b, length, UINT32_MAX, width, reverse) ==
                   ((reverse ? at >= length % 64 : at < length - length % 64)
                        ? at
                        : SIZE_MAX));
          }
        }
#endif
        b[i * width + i % width] = 0;
      }
      /* Non-repeated bytes check the broadcast order. */
      uint32_t word = 0x12345678;
      memcpy(b + (n - 1) * width, &word, width);
      double expected = width == 4 ? word : width == 2 ? (uint16_t)word : (uint8_t)word;
      assert(view_search(&v, expected, n - 1, -1, 0) == n - 1);
    }
  }
}

static void floating_searches(void) {
  unsigned char raw[1120];
  const double data[] = {0.0, -0.0, 1.0, -INFINITY, INFINITY, NAN, 0x1p-149, -3.5, 1.0};
  const double keys[] = {-0.0,     1.0,  -INFINITY,     INFINITY, NAN,
                         0x1p-149, -3.5, 1.0 + 0x1p-30, 0x1p128,  0x1p-150};
  for (unsigned width = 4; width <= 8; width *= 2) {
    for (int n = 1; n <= 137; n++) {
      unsigned char *b = raw + 1 + n % 13;
      NumericView v = {.span.data = b,
                       .length = n,
                       .width = width,
                       .kind = width == 4 ? ZX_TA_F32 : ZX_TA_F64};
      for (int i = 0; i < n; i++) {
        double d = data[i % 9];
        float f = (float)d;
        if (width == 4) {
          memcpy(b + i * width, &f, width);
        } else {
          memcpy(b + i * width, &d, width);
        }
      }
      /* Exercise each mask bit and partial final vector in both directions. */
      for (int pos = 0; pos < n; pos++) {
        unsigned char *slot = b + pos * width;
        unsigned char saved[8];
        memcpy(saved, slot, width);
        float f = 42.5f;
        double d = 42.5;
        memcpy(slot, width == 4 ? (void *)&f : (void *)&d, width);
        assert(view_search(&v, d, 0, 1, 0) == pos);
        assert(view_search(&v, d, n - 1, -1, 0) == pos);
        memcpy(slot, saved, width);
      }
      for (unsigned k = 0; k < sizeof keys / sizeof *keys; k++) {
        for (int step = -1; step <= 1; step += 2) {
          for (int from = 0; from < n; from++) {
            int expected = -1;
            for (int i = from; i >= 0 && i < n; i += step) {
              if (data[i % 9] == keys[k] || (isnan(keys[k]) && isnan(data[i % 9]))) {
                expected = i;
                break;
              }
            }
            assert(view_search(&v, keys[k], from, step, 1) == expected);
            assert(view_search(&v, keys[k], from, step, 0) ==
                   (isnan(keys[k]) ? -1 : expected));
          }
        }
      }
    }
  }
}

static void reversal(void) {
  unsigned char raw[1100], out[1100], expected[1100];
  for (unsigned width = 1; width <= 8; width *= 2) {
    for (unsigned n = 0; n <= 132; n++) {
      memset(raw, 42, sizeof raw);
      memset(out, 42, sizeof out);
      memset(expected, 42, sizeof expected);
      NumericView v = {.span.data = raw + 3, .width = width, .length = n}, w = v;
      w.span.data = out + 3;
      for (unsigned i = 0; i < n * width; i++) {
        raw[3 + i] = (i * 19 + i / 9) % 256;
      }
      for (unsigned i = 0; i < n; i++) {
        memcpy(expected + 3 + i * width, raw + 3 + (n - 1 - i) * width, width);
      }
      view_reverse(&v, &w);
      assert(!memcmp(out, expected, sizeof out));
      view_reverse(&v, &v);
      assert(!memcmp(raw, expected, sizeof raw));
    }
  }
}

static void live_bounds(void) {
  static ZxRuntime r;
  ZxValue buffer = new_buffer(&r, 8);
  NumericView *fixed = as_view(new_view(&r, ZX_TA_U16, buffer, 2, 2));
  for (unsigned i = 0; i < 16; i++) {
    view_write_converted(fixed, i % 2, zx_number(i));
    assert(view_read(fixed, i % 2).number == i);
    assert(view_read(fixed, 2).type == ZX_VOID);
  }
  unsigned char before[8];
  memcpy(before, as_buffer(buffer)->bytes, sizeof before);
  zx_buffer_detach(buffer);
  view_write_converted(fixed, 0, zx_number(99));
  assert(!memcmp(before, as_buffer(buffer)->bytes, sizeof before));
  assert(view_read(fixed, 0).type == ZX_VOID && !fixed->offset && !fixed->length);

  buffer = allocate_buffer(&r, 8, 16, 1, 0);
  NumericBuffer *storage = as_buffer(buffer);
  fixed = as_view(new_view(&r, ZX_TA_U16, buffer, 2, 2));
  ZxValue source = new_view(&r, ZX_TA_U16, buffer, 2, 3);
  NumericView *tracking = as_view(source);
  tracking->tracking = 1;
  storage->size = 5;
  assert(!refresh_view(fixed) && !fixed->offset && !fixed->length);
  assert(refresh_view(tracking) && tracking->length == 1);
  storage->size = 1;
  assert(!refresh_view(tracking) && !tracking->offset && !tracking->length);
  storage->size = 2;
  assert(refresh_view(tracking) && tracking->offset == 2 && !tracking->length);
  storage->size = 9;
  assert(refresh_view(fixed) && fixed->offset == 2 && fixed->length == 2);
  assert(refresh_view(tracking) && tracking->offset == 2 && tracking->length == 3);
  NumericView *copy = as_view(zx_copy_view(&r, source, new_buffer(&r, 12)));
  assert(copy->length == 5 && copy->offset == 2);

  ZxValue shared = zx_linear_buffer(&r, zx_void(), 8, 1);
  NumericView *old = as_view(new_view(&r, ZX_TA_U8, shared, 2, 6));
  ZxValue grown = zx_linear_buffer(&r, shared, 4096, 1);
  NumericView *current = as_view(new_view(&r, ZX_TA_U8, grown, 0, 4096));
  view_write_converted(current, 7, zx_number(42));
  assert(view_read(old, 5).number == 42 && view_read(old, 6).type == ZX_VOID);
  zx_dispose(&r);
}

int main(void) {
  live_bounds();
  searches();
  floating_searches();
  reversal();
  puts("numeric views ok");
}
