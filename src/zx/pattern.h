/* PCRE2 patterns over UTF-16 code units, for every language. A language's own
 * pattern syntax, flags, group names and match objects belong to its module. */
#include "../pcre2.h"

/* Bit 4 says the caller ignores groups of an earlier repetition. PCRE2 reports
 * them; a runner over another matcher may not. */
enum { PATTERN_CASELESS = 1, PATTERN_CODE_POINTS = 2 };

enum { PATTERN_AT_START = 1, PATTERN_FROM_ZERO = 2 };

typedef struct {
  pcre2_code *code;
  pcre2_match_data *match;
  uint32_t options, groups;
} Pattern;

static void pattern_free(void *p) {
  Pattern *pattern = p;
  pcre2_match_data_free(pattern->match);
  pcre2_code_free(pattern->code);
  free(pattern);
}

static const ZxClass pattern_class = {"Pattern", pattern_free, NULL};

static int pattern_integer(ZxValue value, double limit) {
  return value.type == ZX_NUMBER && value.number >= 0 && value.number < limit &&
         value.number == trunc(value.number);
}

static ZxValue pattern_compile(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (n != 2 || args[0].type != ZX_STRING || !pattern_integer(args[1], 8)) {
    zx_error("PATTERN_COMPILE takes a text and option bits");
  }
  uint32_t given = (uint32_t)args[1].number, options = PCRE2_NEVER_BACKSLASH_C;
  options |= given & PATTERN_CASELESS ? PCRE2_CASELESS : 0;
  options |= given & PATTERN_CODE_POINTS ? PCRE2_UTF : 0;
  uint32_t extra = 0;
  if (given & PATTERN_CASELESS && !(given & PATTERN_CODE_POINTS)) {
    /* Letters outside ASCII have case over code units too. Classes keep
     * their default meaning. */
    options |= PCRE2_UCP;
    extra = PCRE2_EXTRA_ASCII_BSD | PCRE2_EXTRA_ASCII_BSS | PCRE2_EXTRA_ASCII_BSW |
            PCRE2_EXTRA_ASCII_POSIX;
  }
  pcre2_compile_context *context = pcre2_compile_context_create(NULL);
  if (!context) {
    zx_error("cannot allocate a pattern");
  }
  pcre2_set_newline(context, PCRE2_NEWLINE_LF);
  pcre2_set_compile_extra_options(context, extra);
  int error;
  PCRE2_SIZE at;
  pcre2_code *code = pcre2_compile(args[0].heap->text, args[0].heap->length, options,
                                   &error, &at, context);
  pcre2_compile_context_free(context);
  if (!code) {
    uint16_t reason[256];
    int size = pcre2_get_error_message(error, reason, 256);
    return size < 0 ? zx_utf8(r, "invalid pattern") : zx_string(r, reason, size);
  }
  Pattern *pattern = allocate(sizeof *pattern);
  *pattern =
      (Pattern){code, pcre2_match_data_create_from_pattern(code, NULL), given, 0};
  if (!pattern->match) {
    pattern_free(pattern);
    zx_error("cannot allocate a pattern");
  }
  pcre2_pattern_info(code, PCRE2_INFO_CAPTURECOUNT, &pattern->groups);
  return zx_userdata(r, &pattern_class, pattern, zx_void());
}

typedef struct {
  ZxValue text;
  size_t start;
  int anchored;
} PatternSubject;

/* The decimal number at *AT, which moves past it and one separator. */
static uint32_t pattern_number(const pcre2_callout_block *block, size_t *at) {
  uint32_t value = 0;
  while (*at < block->callout_string_length) {
    unsigned digit = block->callout_string[(*at)++] - '0';
    if (digit > 9) {
      break;
    }
    value = value < 1000000 ? value * 10 + digit : value;
  }
  return value;
}

static int pattern_callout(pcre2_callout_block *block, void *data) {
  const PatternSubject *subject = data;
  const PCRE2_SIZE *pairs = block->offset_vector;
  size_t here = block->current_position, at = 1;
  if (block->callout_number == 1) {
    size_t last = 2 * (size_t)block->capture_last;
    return pairs[last] == pairs[last + 1];
  }
  if (block->callout_number == 2) {
    return here < subject->start || (subject->anchored && here != subject->start);
  }
  if (!block->callout_string_length) {
    return 1;
  }
  uint32_t first = pattern_number(block, &at);
  if (block->callout_string[0] == 'U') {
    uint32_t last = pattern_number(block, &at);
    return here >= subject->text.heap->length ||
           subject->text.heap->text[here] < first ||
           subject->text.heap->text[here] > last;
  }
  if (block->callout_string[0] != 'G') {
    return 1;
  }
  int set = first < block->capture_top && pairs[2 * first] != PCRE2_UNSET;
  while (at < block->callout_string_length) {
    uint32_t other = pattern_number(block, &at);
    if (other < block->capture_top && pairs[2 * other] != PCRE2_UNSET &&
        (!set || pairs[2 * other + 1] > pairs[2 * first + 1])) {
      return 1;
    }
  }
  return 0;
}

static ZxValue pattern_match(ZxRuntime *r, const ZxValue *args, size_t n) {
  Pattern *pattern = n == 4 ? zx_userdata_data(args[0], &pattern_class) : NULL;
  if (!pattern || args[1].type != ZX_STRING ||
      !pattern_integer(args[2], 9007199254740992.) || !pattern_integer(args[3], 4)) {
    zx_error("PATTERN_MATCH takes a pattern, a text, a start and option bits");
  }
  ZxValue text = args[1];
  if (args[2].number > text.heap->length) {
    return zx_null();
  }
  unsigned mode = (unsigned)args[3].number;
  int anchored = mode & PATTERN_AT_START, from_zero = mode & PATTERN_FROM_ZERO;
  PatternSubject subject = {text, (size_t)args[2].number, anchored};
  if (pattern->options & PATTERN_CODE_POINTS) {
    if (subject.start &&
        zx_text_pair_at(text.heap->text, text.heap->length, subject.start - 1)) {
      zx_error("PATTERN_MATCH starts inside a surrogate pair");
    }
    text = well_formed(r, text, 1);
  }
  pcre2_match_context *context = pcre2_match_context_create(NULL);
  if (!context) {
    zx_error("cannot allocate a pattern match");
  }
  pcre2_set_callout(context, pattern_callout, &subject);
  int found = pcre2_match(
      pattern->code, text.heap->text, text.heap->length, from_zero ? 0 : subject.start,
      anchored && !from_zero ? PCRE2_ANCHORED : 0, pattern->match, context);
  pcre2_match_context_free(context);
  if (found == PCRE2_ERROR_NOMATCH) {
    return zx_null();
  }
  if (found < 0) {
    zx_error("pattern match failed (%d)", found);
  }
  const PCRE2_SIZE *pairs = pcre2_get_ovector_pointer(pattern->match);
  size_t count = 2 * ((size_t)pattern->groups + 1);
  ZxValue offsets = heap(r, ZX_ARRAY, count);
  for (size_t i = 0; i < count; i++) {
    offsets.heap->items[i] = zx_number(pairs[i] == PCRE2_UNSET ? -1 : (double)pairs[i]);
  }
  return offsets;
}
