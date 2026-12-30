/* PCRE2 patterns over UTF-16 code units, for every language. A language's own
 * pattern syntax, flags, group names and match objects belong to its module.
 * A program that uses no patterns links pattern_missing.c in place of this file
 * and src/pcre2.c. */
#include "heap.h"
#include "../../modules/text/case.h"
#include "../pcre2.h"

#include <math.h>

/* Bit 4 says the caller ignores groups of an earlier repetition. PCRE2 reports
 * them; a runner over another matcher may not. */
enum { PATTERN_CASELESS = 1, PATTERN_CODE_POINTS = 2 };

enum {
  PATTERN_AT_START = 1,
  PATTERN_FROM_ZERO = 2,
  PATTERN_TEXTS = 4,
  PATTERN_ALL = 8,
  PATTERN_WHETHER = 16,
  PATTERN_WHOLE = 32
};

typedef struct {
  pcre2_code *code;
  pcre2_match_data *match;
  pcre2_match_context *context; /* Only for a pattern with callouts. */
  uint32_t options, groups;
} Pattern;

static int pattern_callout(pcre2_callout_block *, void *);

static int pattern_has_callouts(const ZxHeap *text) {
  for (size_t i = 0; i + 2 < text->length; i++) {
    if (text->text[i] == '(' && text->text[i + 1] == '?' && text->text[i + 2] == 'C') {
      return 1;
    }
  }
  return 0;
}

static void pattern_free(void *p) {
  Pattern *pattern = p;
  pcre2_match_context_free(pattern->context);
  pcre2_match_data_free(pattern->match);
  pcre2_code_free(pattern->code);
  free(pattern);
}

static const ZxClass pattern_class = {"Pattern", pattern_free, NULL, NULL};

static int pattern_integer(ZxValue value, double limit) {
  return value.type == ZX_NUMBER && value.number >= 0 && value.number < limit &&
         value.number == trunc(value.number);
}

ZxValue zx_pattern_compile(ZxRuntime *r, const ZxValue *args, size_t n) {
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
  Pattern *pattern = malloc(sizeof *pattern);
  if (!pattern) {
    pcre2_code_free(code);
    zx_error("cannot allocate a pattern");
  }
  *pattern =
      (Pattern){code, pcre2_match_data_create_from_pattern(code, NULL), NULL, given, 0};
  int callouts = pattern_has_callouts(args[0].heap);
  if (callouts) {
    pattern->context = pcre2_match_context_create(NULL);
  }
  if (!pattern->match || (callouts && !pattern->context)) {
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

/* Finds the next match at or after SUBJECT's start in TEXT: 1, 0 without one, or
 * the engine's error. Its offsets are in the pattern's match data. */
static int pattern_next(Pattern *pattern, ZxValue text, PatternSubject *subject,
                        int from_zero) {
  if (pattern->context) {
    pcre2_set_callout(pattern->context, pattern_callout, subject);
  }
  int found = pcre2_match(pattern->code, text.heap->text, text.heap->length,
                          from_zero ? 0 : subject->start,
                          subject->anchored && !from_zero ? PCRE2_ANCHORED : 0,
                          pattern->match, pattern->context);
  return found == PCRE2_ERROR_NOMATCH ? 0 : found < 0 ? found : 1;
}

/* A long match can take hundreds of megabytes, which PCRE2 keeps for the next one. A
 * program may hold many patterns, so give that back once the match has been read. */
static void pattern_release(Pattern *pattern) {
  if (pcre2_get_match_data_heapframes_size(pattern->match) <= 1 << 20) {
    return;
  }
  pcre2_match_data *match = pcre2_match_data_create_from_pattern(pattern->code, NULL);
  if (match) {
    pcre2_match_data_free(pattern->match);
    pattern->match = match;
  }
}

/* The text of group I of a match, or undefined. */
static ZxValue pattern_text(ZxRuntime *r, const ZxValue *held, const PCRE2_SIZE *pairs,
                            size_t i) {
  PCRE2_SIZE start = pairs[2 * i];
  return start == PCRE2_UNSET
             ? zx_void()
             : zx_string(r, held[0].heap->text + start, pairs[2 * i + 1] - start);
}

static ZxValue pattern_offset(PCRE2_SIZE offset) {
  return zx_number(offset == PCRE2_UNSET ? -1 : (double)offset);
}

/* A new array in PLACE, which the caller keeps alive: the text of each of COUNT groups
 * and then where the match starts. */
static void pattern_texts(ZxRuntime *r, ZxValue *place, const ZxValue *held,
                          const PCRE2_SIZE *pairs, size_t count) {
  *place = zx_array(r, NULL, count + 1);
  for (size_t i = 0; i < count; i++) {
    place->heap->items[i] = zx_void();
  }
  place->heap->items[count] = pattern_offset(pairs[0]);
  for (size_t i = 0; i < count; i++) {
    ZxValue part = pattern_text(r, held, pairs, i);
    place->heap->items[i] = part;
  }
}

/* Every match from SUBJECT's start on, in the form that MODE asks for. HELD has the
 * program's text, a place for the answer and one for a match. */
static ZxValue pattern_all(ZxRuntime *r, Pattern *pattern, ZxValue text,
                           PatternSubject *subject, unsigned mode, ZxValue *held) {
  int from_zero = mode & PATTERN_FROM_ZERO;
  const PCRE2_SIZE *pairs = pcre2_get_ovector_pointer(pattern->match);
  const ZxHeap *units = subject->text.heap;
  size_t count = 2 * ((size_t)pattern->groups + 1), used = 0, capacity = 0;
  PCRE2_SIZE *offsets = NULL;
  int found;
  while ((found = pattern_next(pattern, text, subject, from_zero)) > 0) {
    if (used + count > capacity) {
      capacity = capacity ? 2 * capacity : 16 * count;
      PCRE2_SIZE *more = realloc(offsets, capacity * sizeof *more);
      if (!more) {
        free(offsets);
        zx_error("cannot allocate pattern matches");
      }
      offsets = more;
    }
    memcpy(offsets + used, pairs, count * sizeof *offsets);
    used += count;
    subject->start = pairs[1];
    if (pairs[1] == pairs[0]) {
      /* After an empty match, go on behind the next character. */
      int pair = pattern->options & PATTERN_CODE_POINTS &&
                 zx_text_pair_at(units->text, units->length, pairs[1]);
      subject->start += pair ? 2 : 1;
    }
    if (subject->start > units->length) {
      found = 0;
      break;
    }
  }
  pattern_release(pattern);
  if (found < 0) {
    free(offsets);
    zx_error("pattern match failed (%d)", found);
  }
  int single = mode & PATTERN_WHOLE, texts = mode & PATTERN_TEXTS;
  size_t length = single || texts ? used / count : used;
  held[1] = zx_array(r, NULL, length);
  for (size_t i = 0; i < length; i++) {
    held[1].heap->items[i] = single || texts ? zx_void() : pattern_offset(offsets[i]);
  }
  for (size_t i = 0; (single || texts) && i < length; i++) {
    const PCRE2_SIZE *match = offsets + i * count;
    if (single) {
      held[2] = pattern_text(r, held, match, 0);
    } else {
      pattern_texts(r, &held[2], held, match, count / 2);
    }
    held[1].heap->items[i] = held[2];
  }
  free(offsets);
  return held[1];
}

ZxValue zx_pattern_match(ZxRuntime *r, const ZxValue *args, size_t n) {
  Pattern *pattern = n == 4 ? zx_userdata_data(args[0], &pattern_class) : NULL;
  if (!pattern || args[1].type != ZX_STRING ||
      !pattern_integer(args[2], 9007199254740992.) || !pattern_integer(args[3], 64)) {
    zx_error("PATTERN_MATCH takes a pattern, a text, a start and option bits");
  }
  unsigned mode = (unsigned)args[3].number;
  int from_zero = mode & PATTERN_FROM_ZERO, all = mode & PATTERN_ALL;
  if (args[2].number > args[1].heap->length) {
    return all                      ? zx_array(r, NULL, 0)
           : mode & PATTERN_WHETHER ? zx_boolean(0)
                                    : zx_null();
  }
  PatternSubject subject = {args[1], (size_t)args[2].number, mode & PATTERN_AT_START};
  /* What PCRE2 reads: without lone surrogates for a pattern of code points. */
  ZxValue held[] = {args[1], zx_void(), zx_void(), args[1]};
  int points = pattern->options & PATTERN_CODE_POINTS;
  if (points) {
    if (subject.start &&
        zx_text_pair_at(held[0].heap->text, held[0].heap->length, subject.start - 1)) {
      zx_error("PATTERN_MATCH starts inside a surrogate pair");
    }
    held[3] = zx_well_formed(r, held[0], 1);
  }
  ZxRoots roots = {r->roots, held, 4};
  r->roots = &roots;
  if (all) {
    ZxValue matches = pattern_all(r, pattern, held[3], &subject, mode, held);
    r->roots = roots.parent;
    return matches;
  }
  int found = pattern_next(pattern, held[3], &subject, from_zero);
  if (found < 0) {
    pattern_release(pattern);
    zx_error("pattern match failed (%d)", found);
  }
  const PCRE2_SIZE *pairs = pcre2_get_ovector_pointer(pattern->match);
  size_t groups = (size_t)pattern->groups + 1;
  if (mode & PATTERN_WHETHER) {
    held[1] = zx_boolean(found);
  } else if (!found) {
    held[1] = zx_null();
  } else if (mode & PATTERN_TEXTS) {
    pattern_texts(r, &held[1], held, pairs, groups);
  } else {
    held[1] = zx_array(r, NULL, 2 * groups);
    for (size_t i = 0; i < 2 * groups; i++) {
      held[1].heap->items[i] = pattern_offset(pairs[i]);
    }
  }
  pattern_release(pattern);
  r->roots = roots.parent;
  return held[1];
}
