/* Compare both internal searches with scalar matching at every start position. */
#include "../src/zx/value.c"

int main(void) {
  uint16_t units[90], pattern[10];
  for (size_t width = 1; width <= 10; ++width) {
    for (size_t i = 0; i < width; ++i) {
      pattern[i] = i == 0 || i == width - 1 ? 0xd800 : (uint16_t)(i * 257);
    }
    ZxHeap needle = {.text = pattern, .length = width};
    for (size_t offset = 0; offset < 8; ++offset) {
      ZxHeap text = {.text = units + offset, .length = 73};
      for (size_t pos = 0; pos <= text.length - width; ++pos) {
        /* Include false endpoint matches and a second, later full match. */
        for (size_t i = 0; i < text.length; ++i) {
          text.text[i] = width > 2 ? 0xd800 : 0;
        }
        for (size_t i = 0; i < width; ++i) {
          text.text[pos + i] = pattern[i];
          if (pos + 2 * width <= text.length) {
            text.text[text.length - width + i] = pattern[i];
          }
        }
        for (size_t from = 0; from <= text.length; ++from) {
          size_t first = SIZE_MAX, last = SIZE_MAX;
          for (size_t i = 0; i + width <= text.length; ++i) {
            if (memcmp(text.text + i, pattern, width * sizeof *pattern) == 0) {
              if (i >= from && first == SIZE_MAX) {
                first = i;
              }
              if (i <= from) {
                last = i;
              }
            }
          }
          if (string_find_units(&text, &needle, from) != first ||
              text_last_index(&text, &needle, from) != last) {
            return 1;
          }
        }
      }
    }
  }
  return 0;
}
