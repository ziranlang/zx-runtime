/* Locale data for language modules: tags, patterns, number and date text,
 * comparison, boundaries and normalization. LOCALE takes an operation and the
 * array of its operands. Text goes in and comes out as strings; an operand the
 * locale data rejects gives undefined, so each language reports its own error.
 * ICU supplies the data, or the host through locale_data. zone_name.h finds ICU's
 * versioned C entry points on Linux. No mutable locale setting is
 * process-wide. */
#include "zone_file.h"
#include <ctype.h>

enum {
  LOCALE_HOST,
  LOCALE_TAG,
  LOCALE_PART,
  LOCALE_LIKELY,
  LOCALE_AVAILABLE,
  LOCALE_DEFAULTS,
  LOCALE_VALUES,
  LOCALE_CURRENCY_DIGITS,
  LOCALE_ZONE,
  LOCALE_NUMBER,
  LOCALE_PATTERN,
  LOCALE_STYLE_PATTERN,
  LOCALE_SKELETON,
  LOCALE_DATE,
  LOCALE_DATES,
  LOCALE_LIST,
  LOCALE_RELATIVE,
  LOCALE_PLURAL,
  LOCALE_PLURAL_FORMS,
  LOCALE_NAME,
  LOCALE_COMPARE,
  LOCALE_BOUNDARY,
  LOCALE_NORMALIZE,
  LOCALE_OPERATIONS
};

#include "locale_memo.h"

#if defined(ZX_ICU_ZONE) && U_ICU_VERSION_MAJOR_NUM >= 74
#include <pthread.h>
#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/ucol.h>
#include <unicode/ucurr.h>
#include <unicode/udateintervalformat.h>
#include <unicode/udatpg.h>
#include <unicode/uldnames.h>
#include <unicode/ulistformatter.h>
#include <unicode/ulocbuilder.h>
#include <unicode/unorm2.h>
#include <unicode/unumberformatter.h>
#include <unicode/unumberrangeformatter.h>
#include <unicode/unumsys.h>
#include <unicode/upluralrules.h>
#include <unicode/ureldatefmt.h>
#include <unicode/ures.h>

static void *intl_lookup(const char *name) {
  void *address = icu_symbol(name);
  if (!address) {
    zx_error("missing ICU operation %s", name);
  }
  return address;
}

/* Each use keeps its own address, so a repeated operation looks up nothing. */
#define ICU(name)                                                                      \
  (__extension__({                                                                     \
    static _Atomic(void *) at;                                                         \
    void *found = at;                                                                  \
    if (!found) {                                                                      \
      at = found = intl_lookup(ICU_TEXT(name));                                        \
    }                                                                                  \
    (__typeof__(&name))found;                                                          \
  }))

/* A buffer for text, codes and patterns. ICU's own limit for a locale is 157. */
enum { LOCALE_TEXT = 512 };

typedef struct {
  ZxRuntime *r;
  const ZxValue *args;
  size_t count;
  UErrorCode error;
} LocaleCall;

static ZxValue locale_operand(const LocaleCall *call, size_t i) {
  return i < call->count ? call->args[i] : zx_void();
}

static int locale_given(const LocaleCall *call, size_t i) {
  return locale_operand(call, i).type != ZX_VOID;
}

static double locale_number(const LocaleCall *call, size_t i) {
  ZxValue value = locale_operand(call, i);
  if (value.type != ZX_NUMBER) {
    zx_error("LOCALE needs a number");
  }
  /* ICU writes the sign of a NaN, which no program can see otherwise. */
  return isnan(value.number) ? NAN : value.number;
}

/* A selector with a small range; anything outside is an error of the caller. */
static int locale_choice(const LocaleCall *call, size_t i, int low, int high) {
  double value = locale_number(call, i);
  if (!(value >= low && value <= high) || value != trunc(value)) {
    zx_error("LOCALE selector is out of range");
  }
  return (int)value;
}

static const ZxHeap *locale_string(const LocaleCall *call, size_t i) {
  ZxValue value = locale_operand(call, i);
  if (value.type != ZX_STRING) {
    zx_error("LOCALE needs a string");
  }
  return value.heap;
}

/* Codes are ASCII. Anything else cannot name locale data. */
static int locale_code(LocaleCall *call, size_t i, char out[LOCALE_TEXT]) {
  const ZxHeap *text = locale_string(call, i);
  *out = 0;
  if (text->length >= LOCALE_TEXT) {
    call->error = U_ILLEGAL_ARGUMENT_ERROR;
    return 0;
  }
  for (size_t at = 0; at < text->length; at++) {
    if (!text->text[at] || text->text[at] > 126) {
      call->error = U_ILLEGAL_ARGUMENT_ERROR;
      return 0;
    }
    out[at] = (char)text->text[at];
  }
  out[text->length] = 0;
  return 1;
}

/* The tag in operand I as ICU names it. */
static int locale_id(LocaleCall *call, size_t i, char out[LOCALE_TEXT]) {
  char tag[LOCALE_TEXT];
  int32_t used = 0;
  *out = 0;
  if (!locale_code(call, i, tag)) {
    return 0;
  }
  ICU(uloc_forLanguageTag)(tag, out, LOCALE_TEXT, &used, &call->error);
  if (U_SUCCESS(call->error) && (size_t)used != strlen(tag)) {
    call->error = U_ILLEGAL_ARGUMENT_ERROR;
  }
  return U_SUCCESS(call->error);
}

static ZxValue locale_tag_of(LocaleCall *call, const char *id) {
  char tag[LOCALE_TEXT];
  ICU(uloc_toLanguageTag)(id, tag, sizeof tag, 1, &call->error);
  return U_SUCCESS(call->error) ? zx_utf8(call->r, tag) : zx_void();
}

/* One part of a tag: LOW to HIGH letters, or as many digits when DIGITS says so. */
static int tag_part(const char *text, size_t low, size_t high, size_t digits) {
  size_t length = strlen(text);
  int letters = length >= low && length <= high, numbers = length && length == digits;
  for (size_t i = 0; i < length; i++) {
    letters &= isalpha((unsigned char)text[i]) != 0;
    numbers &= isdigit((unsigned char)text[i]) != 0;
  }
  return letters || numbers;
}

/* TAG for an ICU before 74, whose C interface has no builder for locales. */
static ZxValue old_locale_tag(LocaleCall *call) {
  char text[LOCALE_TEXT], id[LOCALE_TEXT], built[2 * LOCALE_TEXT];
  char parts[4][LOCALE_TEXT];
  UErrorCode *error = &call->error;
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  ICU(uloc_getLanguage)(id, parts[0], LOCALE_TEXT, error);
  ICU(uloc_getScript)(id, parts[1], LOCALE_TEXT, error);
  ICU(uloc_getCountry)(id, parts[2], LOCALE_TEXT, error);
  ICU(uloc_getVariant)(id, parts[3], LOCALE_TEXT, error);
  for (size_t i = 1; i <= 3 && U_SUCCESS(*error); i++) {
    if (locale_given(call, i) && locale_code(call, i, text)) {
      if (!(i == 1   ? tag_part(text, 2, 8, 0) && strlen(text) != 4
            : i == 2 ? tag_part(text, 4, 4, 0)
                     : tag_part(text, 2, 2, 3))) {
        *error = U_ILLEGAL_ARGUMENT_ERROR;
      }
      strcpy(parts[i - 1], text);
    }
  }
  const char *keys = strchr(id, '@');
  int used = snprintf(built, sizeof built, "%s%s%s%s%s%s%s%s", parts[0],
                      *parts[1] ? "_" : "", parts[1], *parts[2] || *parts[3] ? "_" : "",
                      parts[2], *parts[3] ? "_" : "", parts[3], keys ? keys : "");
  if (used < 0 || used >= (int)sizeof built) {
    *error = U_ILLEGAL_ARGUMENT_ERROR;
  }
  ZxValue pairs = locale_operand(call, 4);
  for (size_t i = 0; pairs.type == ZX_ARRAY && i + 1 < pairs.heap->length; i += 2) {
    LocaleCall pair = {call->r, pairs.heap->items + i, 2, U_ZERO_ERROR};
    char key[LOCALE_TEXT];
    const char *name = locale_code(&pair, 0, key) ? ICU(uloc_toLegacyKey)(key) : NULL;
    const char *type =
        name && locale_code(&pair, 1, text) ? ICU(uloc_toLegacyType)(key, text) : NULL;
    if (type) {
      ICU(uloc_setKeywordValue)(name, type, built, sizeof built, error);
    } else {
      *error = U_ILLEGAL_ARGUMENT_ERROR;
    }
  }
  return U_SUCCESS(*error) ? locale_tag_of(call, built) : zx_void();
}

/* TAG text, language?, script?, region?, [key, type, ...]? */
static ZxValue locale_tag(LocaleCall *call) {
  char text[LOCALE_TEXT], id[LOCALE_TEXT];
  if (icu_version < 74) {
    return old_locale_tag(call);
  }
  if (!locale_code(call, 0, text)) {
    return zx_void();
  }
  ULocaleBuilder *builder = ICU(ulocbld_open)();
  ICU(ulocbld_setLanguageTag)(builder, text, -1);
  for (size_t i = 1; i <= 3; i++) {
    if (locale_given(call, i) && locale_code(call, i, text)) {
      if (i == 1) {
        ICU(ulocbld_setLanguage)(builder, text, -1);
      } else if (i == 2) {
        ICU(ulocbld_setScript)(builder, text, -1);
      } else {
        ICU(ulocbld_setRegion)(builder, text, -1);
      }
    }
  }
  ZxValue pairs = locale_operand(call, 4);
  for (size_t i = 0; pairs.type == ZX_ARRAY && i + 1 < pairs.heap->length; i += 2) {
    LocaleCall pair = {call->r, pairs.heap->items + i, 2, U_ZERO_ERROR};
    char key[LOCALE_TEXT];
    if (locale_code(&pair, 0, key) && locale_code(&pair, 1, text)) {
      ICU(ulocbld_setUnicodeLocaleKeyword)(builder, key, -1, text, -1);
    } else {
      call->error = pair.error;
    }
  }
  if (U_SUCCESS(call->error)) {
    ICU(ulocbld_buildLocaleID)(builder, id, sizeof id, &call->error);
  }
  ICU(ulocbld_close)(builder);
  return U_SUCCESS(call->error) ? locale_tag_of(call, id) : zx_void();
}

/* PART tag, 0 base | 1 language | 2 script | 3 region | key */
static ZxValue locale_part(LocaleCall *call) {
  char id[LOCALE_TEXT], text[LOCALE_TEXT], key[LOCALE_TEXT];
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  if (locale_operand(call, 1).type == ZX_STRING) {
    const char *name = locale_code(call, 1, key) ? ICU(uloc_toLegacyKey)(key) : NULL;
    int length =
        name ? ICU(uloc_getKeywordValue)(id, name, text, sizeof text, &call->error) : 0;
    const char *type = length > 0 ? ICU(uloc_toUnicodeLocaleType)(key, text) : NULL;
    return type ? zx_utf8(call->r, type) : zx_void();
  }
  switch (locale_choice(call, 1, 0, 3)) {
  case 0:
    ICU(uloc_getBaseName)(id, text, sizeof text, &call->error);
    return U_SUCCESS(call->error) ? locale_tag_of(call, text) : zx_void();
  case 1:
    ICU(uloc_getLanguage)(id, text, sizeof text, &call->error);
    if (!*text) {
      strcpy(text, "und");
    }
    break;
  case 2:
    ICU(uloc_getScript)(id, text, sizeof text, &call->error);
    break;
  default:
    ICU(uloc_getCountry)(id, text, sizeof text, &call->error);
  }
  return *text ? zx_utf8(call->r, text) : zx_void();
}

/* LIKELY tag, 1 to add subtags | 0 to remove them */
static ZxValue locale_likely(LocaleCall *call) {
  char id[LOCALE_TEXT], result[LOCALE_TEXT];
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  if (locale_choice(call, 1, 0, 1)) {
    ICU(uloc_addLikelySubtags)(id, result, sizeof result, &call->error);
  } else {
    ICU(uloc_minimizeSubtags)(id, result, sizeof result, &call->error);
  }
  return U_SUCCESS(call->error) ? locale_tag_of(call, result) : zx_void();
}

/* AVAILABLE tag [service]: collation (1) and plural rules (2) have
 * narrower sets of locales than the general formatting data (0). */
static ZxValue locale_available(LocaleCall *call) {
  char id[LOCALE_TEXT], current[LOCALE_TEXT], parent[LOCALE_TEXT], likely[LOCALE_TEXT];
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  ICU(uloc_getBaseName)(id, current, sizeof current, &call->error);
  int service = locale_given(call, 1) ? locale_choice(call, 1, 0, 2) : 0;
  if (service == 2) {
    /* ICU's plural data maps locale identifiers to rule sets. A region
     * such as pt_PT can have rules distinct from the base language. */
    UResourceBundle *bundle = ICU(ures_openDirect)(NULL, "plurals", &call->error);
    UResourceBundle *locales =
        ICU(ures_getByKey)(bundle, "locales", NULL, &call->error);
    while (U_SUCCESS(call->error) && *current) {
      UErrorCode status = U_ZERO_ERROR;
      int32_t size;
      if (ICU(ures_getStringByKey)(locales, current, &size, &status) &&
          U_SUCCESS(status)) {
        break;
      }
      ICU(uloc_getParent)(current, parent, sizeof parent, &call->error);
      strcpy(current, parent);
    }
    ICU(ures_close)(locales);
    ICU(ures_close)(bundle);
    return U_SUCCESS(call->error) && *current ? locale_tag_of(call, current)
                                              : zx_void();
  }
  int count = service == 1 ? ICU(ucol_countAvailable)() : ICU(uloc_countAvailable)();
  while (U_SUCCESS(call->error) && *current) {
    /* A region can imply a script, as zh-TW does. Its data is under both. */
    ICU(uloc_addLikelySubtags)(current, likely, sizeof likely, &call->error);
    for (int i = 0; i < count; i++) {
      const char *known =
          service == 1 ? ICU(ucol_getAvailable)(i) : ICU(uloc_getAvailable)(i);
      if (!strcmp(current, known) || (strchr(current, '_') && !strcmp(likely, known))) {
        return locale_tag_of(call, current);
      }
    }
    ICU(uloc_getParent)(current, parent, sizeof parent, &call->error);
    strcpy(current, parent);
  }
  return zx_void();
}

/* DEFAULTS tag?: [tag, digits, calendar] of the locale, or of the host's */
static ZxValue locale_defaults(LocaleCall *call) {
  char id[LOCALE_TEXT];
  ZxValue live[3] = {zx_void(), zx_void(), zx_void()};
  if (locale_given(call, 0)) {
    if (!locale_id(call, 0, id)) {
      return zx_void();
    }
  } else {
    snprintf(id, sizeof id, "%s", ICU(uloc_getDefault)());
    /* The C locale has no region and no language of its own. */
    if (!strcmp(id, "c") || !strncmp(id, "en_US_POSIX", 11)) {
      strcpy(id, "en_US");
    }
  }
  ZxRoots roots = {call->r->roots, live, 3};
  call->r->roots = &roots;
  live[0] = locale_tag_of(call, id);
  UNumberingSystem *digits = ICU(unumsys_open)(id, &call->error);
  if (U_SUCCESS(call->error)) {
    live[1] = zx_utf8(call->r, ICU(unumsys_getName)(digits));
  }
  ICU(unumsys_close)(digits);
  UCalendar *calendar = ICU(ucal_open)(NULL, 0, id, UCAL_DEFAULT, &call->error);
  if (U_SUCCESS(call->error)) {
    const char *type = ICU(ucal_getType)(calendar, &call->error);
    type = ICU(uloc_toUnicodeLocaleType)("ca", type);
    live[2] = type ? zx_utf8(call->r, type) : zx_void();
  }
  ICU(ucal_close)(calendar);
  ZxValue result = zx_array(call->r, live, 3);
  call->r->roots = roots.parent;
  return result;
}

static int locale_order(const void *left, const void *right) {
  const ZxHeap *a = ((const ZxValue *)left)->heap, *b = ((const ZxValue *)right)->heap;
  for (size_t i = 0; i < a->length && i < b->length; i++) {
    if (a->text[i] != b->text[i]) {
      return (int)a->text[i] - b->text[i];
    }
  }
  return (a->length > b->length) - (a->length < b->length);
}

/* VALUES 0 calendars | 1 collations | 2 currencies | 3 zones | 4 digits:
 * every code once, in code unit order. Collations with a tag are its own. */
static ZxValue locale_values(LocaleCall *call) {
  int kind = locale_choice(call, 0, 0, 4);
  UEnumeration *items = NULL;
  UErrorCode *error = &call->error;
  if (kind == 0) {
    items = ICU(ucal_getKeywordValuesForLocale)("calendar", "root", 0, error);
  } else if (kind == 1) {
    items = ICU(ucol_getKeywordValues)("collation", error);
  } else if (kind == 2) {
    items = ICU(ucurr_openISOCurrencies)(UCURR_COMMON | UCURR_NON_DEPRECATED, error);
  } else if (kind == 3) {
    items = ICU(ucal_openTimeZoneIDEnumeration)(UCAL_ZONE_TYPE_CANONICAL_LOCATION, NULL,
                                                NULL, error);
  } else {
    items = ICU(unumsys_openAvailableNames)(error);
  }
  ZxValue result = zx_array(call->r, NULL, 0);
  ZxRoots roots = {call->r->roots, &result, 1};
  call->r->roots = &roots;
  const char *value;
  while (U_SUCCESS(*error) && (value = ICU(uenum_next)(items, NULL, error))) {
    if (kind < 2) {
      value = ICU(uloc_toUnicodeLocaleType)(kind ? "co" : "ca", value);
    }
    if (kind == 4) {
      UNumberingSystem *digits = ICU(unumsys_openByName)(value, error);
      int plain = U_SUCCESS(*error) && !ICU(unumsys_isAlgorithmic)(digits);
      ICU(unumsys_close)(digits);
      if (!plain) {
        continue;
      }
    }
    if (value &&
        !(kind == 1 && (!strcmp(value, "standard") || !strcmp(value, "search")))) {
      zx_set(call->r, result, zx_number(result.heap->length), zx_utf8(call->r, value));
    }
  }
  ICU(uenum_close)(items);
  size_t count = result.heap->length, kept = 0;
  if (count > 1) {
    qsort(result.heap->items, count, sizeof(ZxValue), locale_order);
    for (size_t i = 1; i < count; i++) {
      if (!equal(result.heap->items[kept], result.heap->items[i])) {
        result.heap->items[++kept] = result.heap->items[i];
      }
    }
    result.heap->length = kept + 1;
  }
  call->r->roots = roots.parent;
  return result;
}

/* CURRENCY_DIGITS code: the digits after the decimal separator */
static ZxValue locale_currency_digits(LocaleCall *call) {
  const ZxHeap *code = locale_string(call, 0);
  UChar name[4] = {0};
  if (code->length != 3) {
    return zx_void();
  }
  memcpy(name, code->text, 3 * sizeof *name);
  return zx_number(ICU(ucurr_getDefaultFractionDigits)(name, &call->error));
}

/* ZONE name?: the canonical name of a zone, or of the host's */
static ZxValue locale_zone(LocaleCall *call) {
  UChar name[128], canonical[128];
  int32_t length;
  if (locale_given(call, 0)) {
    const ZxHeap *text = locale_string(call, 0);
    length = text->length < 128 ? (int32_t)text->length : 0;
    memcpy(name, text->text, (size_t)length * sizeof *name);
  } else {
    length = ICU(ucal_getDefaultTimeZone)(name, 128, &call->error);
  }
  UBool system = 0;
  /* Names differ in case only by mistake, so any case finds the zone. */
  UEnumeration *zones =
      locale_given(call, 0) ? ICU(ucal_openTimeZones)(&call->error) : NULL;
  const UChar *known;
  int32_t size;
  while (zones && (known = ICU(uenum_unext)(zones, &size, &call->error))) {
    int32_t i = 0;
    while (size == length && i < size &&
           (known[i] == name[i] || ((known[i] | 32) == (name[i] | 32) &&
                                    (name[i] | 32) >= 'a' && (name[i] | 32) <= 'z'))) {
      i++;
    }
    if (i == length && size == length) {
      memcpy(name, known, (size_t)size * sizeof *name);
      break;
    }
  }
  ICU(uenum_close)(zones);
  length = ICU(ucal_getCanonicalTimeZoneID)(name, length, canonical, 128, &system,
                                            &call->error);
  return U_SUCCESS(call->error) ? zx_string(call->r, canonical, length) : zx_void();
}

/* What a run of formatted text is. The numbers are part of the operation. */
enum {
  FIELD_LITERAL,
  FIELD_NUMBER = 1, /* 1 to 14: UNumberFormatFields + 1 */
  FIELD_PLUS = 15,
  FIELD_INFINITY,
  FIELD_NAN,
  FIELD_ELEMENT,
  FIELD_ERA,
  FIELD_YEAR,
  FIELD_MONTH,
  FIELD_DAY,
  FIELD_WEEKDAY,
  FIELD_HOUR,
  FIELD_MINUTE,
  FIELD_SECOND,
  FIELD_FRACTION,
  FIELD_PERIOD,
  FIELD_ZONE,
  FIELD_RELATED_YEAR,
  FIELD_YEAR_NAME
};

static int locale_date_field(int field) {
  switch (field) {
  case UDAT_ERA_FIELD:
    return FIELD_ERA;
  case UDAT_YEAR_FIELD:
  case UDAT_EXTENDED_YEAR_FIELD:
    return FIELD_YEAR;
  case UDAT_YEAR_NAME_FIELD:
    return FIELD_YEAR_NAME;
  case UDAT_RELATED_YEAR_FIELD:
    return FIELD_RELATED_YEAR;
  case UDAT_MONTH_FIELD:
  case UDAT_STANDALONE_MONTH_FIELD:
    return FIELD_MONTH;
  case UDAT_DATE_FIELD:
    return FIELD_DAY;
  case UDAT_DAY_OF_WEEK_FIELD:
  case UDAT_STANDALONE_DAY_FIELD:
  case UDAT_DOW_LOCAL_FIELD:
    return FIELD_WEEKDAY;
  case UDAT_HOUR_OF_DAY1_FIELD:
  case UDAT_HOUR_OF_DAY0_FIELD:
  case UDAT_HOUR1_FIELD:
  case UDAT_HOUR0_FIELD:
    return FIELD_HOUR;
  case UDAT_MINUTE_FIELD:
    return FIELD_MINUTE;
  case UDAT_SECOND_FIELD:
    return FIELD_SECOND;
  case UDAT_FRACTIONAL_SECOND_FIELD:
    return FIELD_FRACTION;
  case UDAT_AM_PM_FIELD:
  case UDAT_AM_PM_MIDNIGHT_NOON_FIELD:
  case UDAT_FLEXIBLE_DAY_PERIOD_FIELD:
    return FIELD_PERIOD;
  case UDAT_TIMEZONE_FIELD:
  case UDAT_TIMEZONE_RFC_FIELD:
  case UDAT_TIMEZONE_GENERIC_FIELD:
  case UDAT_TIMEZONE_SPECIAL_FIELD:
  case UDAT_TIMEZONE_LOCALIZED_GMT_OFFSET_FIELD:
  case UDAT_TIMEZONE_ISO_FIELD:
  case UDAT_TIMEZONE_ISO_LOCAL_FIELD:
    return FIELD_ZONE;
  default:
    return FIELD_LITERAL;
  }
}

static int locale_field(int category, int field, UChar first) {
  if (category == UFIELD_CATEGORY_DATE) {
    return locale_date_field(field);
  }
  if (category == UFIELD_CATEGORY_LIST) {
    return field == ULISTFMT_ELEMENT_FIELD ? FIELD_ELEMENT : FIELD_LITERAL;
  }
  if (category != UFIELD_CATEGORY_NUMBER) {
    return FIELD_LITERAL;
  }
  if (field == UNUM_SIGN_FIELD && first == '+') {
    return FIELD_PLUS;
  }
  if (field == UNUM_INTEGER_FIELD && first == 0x221e) {
    return FIELD_INFINITY;
  }
  if (field == UNUM_INTEGER_FIELD && first == 'N') {
    return FIELD_NAN;
  }
  return field + FIELD_NUMBER;
}

/* One unit of formatted text: what it is, which side of a range it is from
 * (0 both, 1 start, 2 end) and how long its field is. */
typedef struct {
  int field, source, width;
} LocaleUnit;

/* [text, [end, field, source, ...]]: the text and its runs, in order. */
static ZxValue locale_text_runs(LocaleCall *call, const UChar *text, int32_t length,
                                const LocaleUnit *units) {
  ZxValue live[2] = {zx_string(call->r, text, length), zx_void()};
  ZxRoots roots = {call->r->roots, live, 2};
  call->r->roots = &roots;
  live[1] = zx_array(call->r, NULL, 0);
  for (int32_t start = 0, end; start < length; start = end) {
    end = start + 1;
    while (end < length && units[start].source == units[end].source &&
           units[start].field == units[end].field) {
      end++;
    }
    const int run[] = {end, units[start].field, units[start].source};
    for (int i = 0; i < 3; i++) {
      zx_set(call->r, live[1], zx_number(live[1].heap->length), zx_number(run[i]));
    }
  }
  ZxValue result = zx_array(call->r, live, 2);
  call->r->roots = roots.parent;
  return result;
}

/* Fields overlap, as a grouping separator inside the integer does; the
 * shortest one names a unit. */
static LocaleUnit *locale_units(LocaleCall *call, const UFormattedValue *value,
                                const UChar **text, int32_t *length) {
  UErrorCode *error = &call->error;
  *text = ICU(ufmtval_getString)(value, length, error);
  if (U_FAILURE(*error)) {
    return NULL;
  }
  LocaleUnit *units = allocate(((size_t)*length + 1) * sizeof *units);
  UConstrainedFieldPosition *at = ICU(ucfpos_open)(error);
  while (U_SUCCESS(*error) && ICU(ufmtval_nextPosition)(value, at, error)) {
    int32_t start = 0, end = 0;
    ICU(ucfpos_getIndexes)(at, &start, &end, error);
    if (start < 0 || end > *length || start >= end) {
      continue;
    }
    int category = ICU(ucfpos_getCategory)(at, error);
    int field = ICU(ucfpos_getField)(at, error);
    int span = category == UFIELD_CATEGORY_NUMBER_RANGE_SPAN ||
               category == UFIELD_CATEGORY_DATE_INTERVAL_SPAN;
    int code = locale_field(category, field, (*text)[start]);
    for (int32_t i = start; i < end; i++) {
      if (span) {
        units[i].source = field + 1;
      } else if (code && (!units[i].field || units[i].width > end - start)) {
        units[i].field = code;
        units[i].width = end - start;
      }
    }
  }
  ICU(ucfpos_close)(at);
  return units;
}

static ZxValue locale_formatted(LocaleCall *call, const UFormattedValue *value) {
  const UChar *text = NULL;
  int32_t length = 0;
  LocaleUnit *units =
      U_SUCCESS(call->error) ? locale_units(call, value, &text, &length) : NULL;
  ZxValue result = units && U_SUCCESS(call->error)
                       ? locale_text_runs(call, text, length, units)
                       : zx_void();
  free(units);
  return result;
}

/* A number is a double, or decimal digits in a string for more digits. */
static char *locale_decimal(LocaleCall *call, size_t i) {
  ZxValue value = locale_operand(call, i);
  return value.type == ZX_STRING ? zx_to_utf8(call->r, value) : NULL;
}

/* NUMBER tag, number skeleton, value, end of a range? */
static ZxValue locale_number_text(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  const ZxHeap *skeleton = locale_string(call, 1);
  char *first = locale_decimal(call, 2);
  double start = first ? 0 : locale_number(call, 2);
  ZxValue out;
  if (locale_given(call, 3)) {
    char *last = locale_decimal(call, 3);
    double end = last ? 0 : locale_number(call, 3);
    UNumberRangeFormatter *format =
        ICU(unumrf_openForSkeletonWithCollapseAndIdentityFallback)(
            skeleton->text, (int32_t)skeleton->length, UNUM_RANGE_COLLAPSE_AUTO,
            UNUM_IDENTITY_FALLBACK_APPROXIMATELY, id, NULL, error);
    UFormattedNumberRange *result = ICU(unumrf_openResult)(error);
    if (first || last) {
      char a[32], b[32];
      snprintf(a, sizeof a, "%.17g", start);
      snprintf(b, sizeof b, "%.17g", end);
      ICU(unumrf_formatDecimalRange)(format, first ? first : a, -1, last ? last : b, -1,
                                     result, error);
    } else {
      ICU(unumrf_formatDoubleRange)(format, start, end, result, error);
    }
    out = locale_formatted(call, ICU(unumrf_resultAsValue)(result, error));
    ICU(unumrf_closeResult)(result);
    ICU(unumrf_close)(format);
    free(last);
  } else {
    UNumberFormatter *format = ICU(unumf_openForSkeletonAndLocale)(
        skeleton->text, (int32_t)skeleton->length, id, error);
    UFormattedNumber *result = ICU(unumf_openResult)(error);
    if (first) {
      ICU(unumf_formatDecimal)(format, first, -1, result, error);
    } else {
      ICU(unumf_formatDouble)(format, start, result, error);
    }
    out = locale_formatted(call, ICU(unumf_resultAsValue)(result, error));
    ICU(unumf_closeResult)(result);
    ICU(unumf_close)(format);
  }
  free(first);
  return out;
}

/* PATTERN tag, skeleton: the locale's date pattern with those fields */
static ZxValue locale_pattern(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UChar pattern[LOCALE_TEXT];
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  const ZxHeap *skeleton = locale_string(call, 1);
  UDateTimePatternGenerator *generator = ICU(udatpg_open)(id, &call->error);
  int32_t length = ICU(udatpg_getBestPatternWithOptions)(
      generator, skeleton->text, (int32_t)skeleton->length,
      UDATPG_MATCH_HOUR_FIELD_LENGTH, pattern, LOCALE_TEXT, &call->error);
  ICU(udatpg_close)(generator);
  return U_SUCCESS(call->error) ? zx_string(call->r, pattern, length) : zx_void();
}

/* STYLE_PATTERN tag, date, time: styles from 0 full to 3 short, -1 for none */
static ZxValue locale_style_pattern(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UChar pattern[LOCALE_TEXT];
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  UDateFormat *format = ICU(udat_open)((UDateFormatStyle)locale_choice(call, 2, -1, 3),
                                       (UDateFormatStyle)locale_choice(call, 1, -1, 3),
                                       id, NULL, 0, NULL, 0, &call->error);
  int32_t length =
      U_SUCCESS(call->error)
          ? ICU(udat_toPattern)(format, 0, pattern, LOCALE_TEXT, &call->error)
          : 0;
  ICU(udat_close)(format);
  return U_SUCCESS(call->error) ? zx_string(call->r, pattern, length) : zx_void();
}

/* SKELETON pattern: its fields */
static ZxValue locale_skeleton(LocaleCall *call) {
  const ZxHeap *pattern = locale_string(call, 0);
  UChar skeleton[LOCALE_TEXT];
  int32_t length =
      ICU(udatpg_getSkeleton)(NULL, pattern->text, (int32_t)pattern->length, skeleton,
                              LOCALE_TEXT, &call->error);
  return U_SUCCESS(call->error) ? zx_string(call->r, skeleton, length) : zx_void();
}

/* Dates before the change of calendars use the same rules as later ones. */
static void locale_gregorian(UCalendar *calendar, UErrorCode *error) {
  if (U_SUCCESS(*error) && !strcmp(ICU(ucal_getType)(calendar, error), "gregorian")) {
    ICU(ucal_setGregorianChange)(calendar, -8640000000000000.0, error);
  }
}

/* DATE tag, pattern, zone, milliseconds */
static void close_date_format(void *format) {
  ICU(udat_close)(format);
}

static ZxValue locale_date(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  const ZxHeap *pattern = locale_string(call, 1), *zone = locale_string(call, 2);
  double time = locale_number(call, 3);
  LocaleMemo *memo = locale_memo(call->r);
  uint16_t key[MEMO_UNITS], length_of_key = locale_key(LOCALE_DATE, call->args, 3, key);
  if (!memo->date_format || !locale_key_is(&memo->date, key, length_of_key)) {
    UDateFormat *made = ICU(udat_open)(UDAT_PATTERN, UDAT_PATTERN, id, zone->text,
                                       (int32_t)zone->length, pattern->text,
                                       (int32_t)pattern->length, error);
    if (U_FAILURE(*error)) {
      return zx_void();
    }
    UCalendar *calendar = ICU(ucal_clone)(ICU(udat_getCalendar)(made), error);
    locale_gregorian(calendar, error);
    ICU(udat_setCalendar)(made, calendar);
    ICU(ucal_close)(calendar);
    if (memo->date_format) {
      memo->close_date(memo->date_format);
    }
    memo->date_format = made;
    memo->close_date = close_date_format;
    memcpy(memo->date.key, key, length_of_key * sizeof *key);
    memo->date.key_length = length_of_key;
  }
  UDateFormat *format = memo->date_format;
  UFieldPositionIterator *fields = ICU(ufieldpositer_open)(error);
  UChar text[1024];
  int32_t length = ICU(udat_formatForFields)(format, time, text, 1024, fields, error);
  ZxValue result = zx_void();
  if (U_SUCCESS(*error)) {
    LocaleUnit *units = allocate(((size_t)length + 1) * sizeof *units);
    int32_t start, end;
    int field;
    while ((field = ICU(ufieldpositer_next)(fields, &start, &end)) >= 0) {
      for (int32_t i = start; i < end; i++) {
        units[i].field = locale_date_field(field);
      }
    }
    result = locale_text_runs(call, text, length, units);
    free(units);
  }
  ICU(ufieldpositer_close)(fields);
  return result;
}

/* CLDR 48, common/main/en_GB.xml, Gregorian intervalFormats. Earlier releases
 * inherited compact numeric date intervals from en_001. Write the British
 * separator between the two dates of a range without clock fields. */
static ZxValue locale_british_dates(LocaleCall *call, const UFormattedValue *value) {
  static const UChar separator[] = {0x2009, 0x2013, 0x2009};
  const UChar *text;
  int32_t length;
  LocaleUnit *units = locale_units(call, value, &text, &length);
  if (!units || U_FAILURE(call->error)) {
    free(units);
    return zx_void();
  }
  int32_t from = 0, to;
  while (from < length && !(units[from].source == 0 && !units[from].field && from &&
                            units[from - 1].source == 1)) {
    from++;
  }
  for (to = from; to < length && units[to].source == 0 && !units[to].field; to++) {
  }
  ZxValue result;
  if (to == length || units[to].source != 2) {
    result = locale_text_runs(call, text, length, units);
  } else {
    int32_t total = length - (to - from) + 3;
    UChar *joined = allocate((size_t)total * sizeof *joined);
    LocaleUnit *moved = allocate((size_t)total * sizeof *moved);
    memcpy(joined, text, (size_t)from * sizeof *joined);
    memcpy(joined + from, separator, sizeof separator);
    memcpy(joined + from + 3, text + to, (size_t)(length - to) * sizeof *joined);
    memcpy(moved, units, (size_t)from * sizeof *moved);
    memcpy(moved + from + 3, units + to, (size_t)(length - to) * sizeof *moved);
    result = locale_text_runs(call, joined, total, moved);
    free(joined);
    free(moved);
  }
  free(units);
  return result;
}

/* DATES tag, skeleton, zone, start, end */
static ZxValue locale_dates(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  const ZxHeap *skeleton = locale_string(call, 1), *zone = locale_string(call, 2);
  double start = locale_number(call, 3), end = locale_number(call, 4);
  UDateIntervalFormat *format =
      ICU(udtitvfmt_open)(id, skeleton->text, (int32_t)skeleton->length, zone->text,
                          (int32_t)zone->length, error);
  UFormattedDateInterval *result = ICU(udtitvfmt_openResult)(error);
  UCalendar *days[2] = {NULL, NULL};
  for (int i = 0; i < 2; i++) {
    days[i] =
        ICU(ucal_open)(zone->text, (int32_t)zone->length, id, UCAL_DEFAULT, error);
    if (U_SUCCESS(*error)) {
      locale_gregorian(days[i], error);
      ICU(ucal_setMillis)(days[i], i ? end : start, error);
    }
  }
  if (U_SUCCESS(*error)) {
    ICU(udtitvfmt_formatCalendarToResult)(format, days[0], days[1], result, error);
  }
  int british = icu_version < 78 && !strncmp(id, "en_GB", 5);
  for (size_t i = 0; i < skeleton->length; i++) {
    british &= skeleton->text[i] < 127 && strchr("EGyMd", skeleton->text[i]) != NULL;
  }
  const UFormattedValue *value = ICU(udtitvfmt_resultAsValue)(result, error);
  ZxValue out = U_FAILURE(*error) ? zx_void()
                : british         ? locale_british_dates(call, value)
                                  : locale_formatted(call, value);
  ICU(ucal_close)(days[0]);
  ICU(ucal_close)(days[1]);
  ICU(udtitvfmt_closeResult)(result);
  ICU(udtitvfmt_close)(format);
  return out;
}

/* LIST tag, 0 and | 1 or | 2 units, 0 wide | 1 short | 2 narrow, strings */
static ZxValue locale_list(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  ZxValue input = locale_operand(call, 3);
  if (input.type != ZX_ARRAY) {
    zx_error("LOCALE needs an array of strings");
  }
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  size_t count = input.heap->length;
  for (size_t i = 0; i < count; i++) {
    if (input.heap->items[i].type != ZX_STRING) {
      zx_error("LOCALE needs an array of strings");
    }
  }
  const UChar **items = allocate((count + 1) * sizeof *items);
  int32_t *lengths = allocate((count + 1) * sizeof *lengths);
  for (size_t i = 0; i < count; i++) {
    items[i] = input.heap->items[i].heap->text;
    lengths[i] = (int32_t)input.heap->items[i].heap->length;
  }
  UListFormatter *format = ICU(ulistfmt_openForType)(
      id, (UListFormatterType)locale_choice(call, 1, 0, 2),
      (UListFormatterWidth)locale_choice(call, 2, 0, 2), error);
  UFormattedList *result = ICU(ulistfmt_openResult)(error);
  if (U_SUCCESS(*error)) {
    ICU(ulistfmt_formatStringsToResult)(format, items, lengths, (int32_t)count, result,
                                        error);
  }
  free(items);
  free(lengths);
  ZxValue out = locale_formatted(call, ICU(ulistfmt_resultAsValue)(result, error));
  ICU(ulistfmt_closeResult)(result);
  ICU(ulistfmt_close)(format);
  return out;
}

/* RELATIVE tag, 0 wide | 1 short | 2 narrow, unit from 0 years to 7 seconds,
 * amount, 1 to use words such as "tomorrow" */
static ZxValue locale_relative(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  URelativeDateTimeUnit unit = (URelativeDateTimeUnit)locale_choice(call, 2, 0, 7);
  double amount = locale_number(call, 3);
  URelativeDateTimeFormatter *format = ICU(ureldatefmt_open)(
      id, NULL, (UDateRelativeDateTimeFormatterStyle)locale_choice(call, 1, 0, 2),
      UDISPCTX_CAPITALIZATION_NONE, error);
  UFormattedRelativeDateTime *result = ICU(ureldatefmt_openResult)(error);
  if (U_SUCCESS(*error)) {
    if (locale_choice(call, 4, 0, 1)) {
      ICU(ureldatefmt_formatToResult)(format, amount, unit, result, error);
    } else {
      ICU(ureldatefmt_formatNumericToResult)(format, amount, unit, result, error);
    }
  }
  ZxValue out = locale_formatted(call, ICU(ureldatefmt_resultAsValue)(result, error));
  ICU(ureldatefmt_closeResult)(result);
  ICU(ureldatefmt_close)(format);
  return out;
}

static UPluralRules *locale_plural_rules(LocaleCall *call, char id[LOCALE_TEXT]) {
  return locale_id(call, 0, id)
             ? ICU(uplrules_openForType)(id, (UPluralType)locale_choice(call, 1, 0, 1),
                                         &call->error)
             : NULL;
}

/* PLURAL tag, 0 cardinal | 1 ordinal, number skeleton, value, end of a range? */
static ZxValue locale_plural(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UChar text[32];
  int32_t length = 0;
  UErrorCode *error = &call->error;
  UPluralRules *rules = locale_plural_rules(call, id);
  const ZxHeap *skeleton = locale_string(call, 2);
  if (rules && locale_given(call, 4)) {
    UNumberRangeFormatter *format =
        ICU(unumrf_openForSkeletonWithCollapseAndIdentityFallback)(
            skeleton->text, (int32_t)skeleton->length, UNUM_RANGE_COLLAPSE_AUTO,
            UNUM_IDENTITY_FALLBACK_APPROXIMATELY, id, NULL, error);
    UFormattedNumberRange *result = ICU(unumrf_openResult)(error);
    ICU(unumrf_formatDoubleRange)(format, locale_number(call, 3),
                                  locale_number(call, 4), result, error);
    length = ICU(uplrules_selectForRange)(rules, result, text, 32, error);
    ICU(unumrf_closeResult)(result);
    ICU(unumrf_close)(format);
  } else if (rules) {
    UNumberFormatter *format = ICU(unumf_openForSkeletonAndLocale)(
        skeleton->text, (int32_t)skeleton->length, id, error);
    UFormattedNumber *result = ICU(unumf_openResult)(error);
    ICU(unumf_formatDouble)(format, locale_number(call, 3), result, error);
    length = ICU(uplrules_selectFormatted)(rules, result, text, 32, error);
    ICU(unumf_closeResult)(result);
    ICU(unumf_close)(format);
  }
  ICU(uplrules_close)(rules);
  return U_SUCCESS(*error) ? zx_string(call->r, text, length) : zx_void();
}

/* PLURAL_FORMS tag, 0 cardinal | 1 ordinal: the names PLURAL can give */
static ZxValue locale_plural_forms(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  UPluralRules *rules = locale_plural_rules(call, id);
  UEnumeration *names = rules ? ICU(uplrules_getKeywords)(rules, error) : NULL;
  ZxValue result = zx_array(call->r, NULL, 0);
  ZxRoots roots = {call->r->roots, &result, 1};
  call->r->roots = &roots;
  const char *name;
  while (U_SUCCESS(*error) && (name = ICU(uenum_next)(names, NULL, error))) {
    zx_set(call->r, result, zx_number(result.heap->length), zx_utf8(call->r, name));
  }
  call->r->roots = roots.parent;
  ICU(uenum_close)(names);
  ICU(uplrules_close)(rules);
  return result;
}

/* NAME tag, 0 region | 1 script | 2 language | 3 calendar | 4 currency | 5 date
 * field, code, 0 wide | 1 short | 2 narrow, 1 for the standard form of a
 * language. A code without a name gives itself; field codes are a pattern
 * generator's numbers. */
static ZxValue locale_name(LocaleCall *call) {
  char id[LOCALE_TEXT], code[LOCALE_TEXT];
  UChar text[LOCALE_TEXT];
  int32_t length = 0;
  UErrorCode *error = &call->error;
  int kind = locale_choice(call, 1, 0, 5), width = locale_choice(call, 3, 0, 2);
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  if (kind == 5) {
    UDateTimePatternGenerator *generator = ICU(udatpg_open)(id, error);
    length = ICU(udatpg_getFieldDisplayName)(
        generator,
        (UDateTimePatternField)locale_choice(call, 2, 0, UDATPG_FIELD_COUNT - 1),
        (UDateTimePGDisplayWidth)width, text, LOCALE_TEXT, error);
    ICU(udatpg_close)(generator);
    return U_SUCCESS(*error) ? zx_string(call->r, text, length) : zx_void();
  }
  if (!locale_code(call, 2, code)) {
    return zx_void();
  }
  if (kind == 4) {
    const ZxHeap *name = locale_string(call, 2);
    /* Every width has the same name; the short forms are symbols. */
    UChar currency[4] = {0};
    memcpy(currency, name->text, (name->length < 3 ? name->length : 3) * sizeof(UChar));
    const UChar *found =
        ICU(ucurr_getName)(currency, id, UCURR_LONG_NAME, NULL, &length, error);
    return U_SUCCESS(*error) ? zx_string(call->r, found, length) : zx_void();
  }
  UDisplayContext settings[] = {
      locale_choice(call, 4, 0, 1) ? UDISPCTX_STANDARD_NAMES : UDISPCTX_DIALECT_NAMES,
      width ? UDISPCTX_LENGTH_SHORT : UDISPCTX_LENGTH_FULL, UDISPCTX_SUBSTITUTE};
  ULocaleDisplayNames *names = ICU(uldn_openForContext)(id, settings, 3, error);
  if (U_FAILURE(*error)) {
    return zx_void();
  }
  if (kind == 0) {
    length = ICU(uldn_regionDisplayName)(names, code, text, LOCALE_TEXT, error);
  } else if (kind == 1) {
    length = ICU(uldn_scriptDisplayName)(names, code, text, LOCALE_TEXT, error);
  } else if (kind == 2) {
    char tag[LOCALE_TEXT];
    if (locale_id(call, 2, tag)) {
      length = ICU(uldn_localeDisplayName)(names, tag, text, LOCALE_TEXT, error);
    }
  } else {
    const char *legacy = ICU(uloc_toLegacyType)("calendar", code);
    length = ICU(uldn_keyValueDisplayName)(names, "calendar", legacy ? legacy : code,
                                           text, LOCALE_TEXT, error);
  }
  ICU(uldn_close)(names);
  return U_SUCCESS(*error) ? zx_string(call->r, text, length) : zx_void();
}

/* COMPARE tag, string, string, strength from 0 letters to 2 case (3 letters and
 * case, -1 the locale's), digits as numbers (-1 the locale's), first case (0
 * none, 1 upper, 2 lower, -1 the locale's), 1 to skip punctuation (-1 the
 * locale's): the order as -1, 0 or 1 */
static ZxValue locale_compare(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  if (!locale_id(call, 0, id)) {
    return zx_void();
  }
  const ZxHeap *left = locale_string(call, 1), *right = locale_string(call, 2);
  int strength = locale_choice(call, 3, -1, 3), digits = locale_choice(call, 4, -1, 1);
  int first = locale_choice(call, 5, -1, 2), skip = locale_choice(call, 6, -1, 1);
  UCollator *collator = ICU(ucol_open)(id, error);
  if (U_FAILURE(*error)) {
    return zx_void();
  }
  ICU(ucol_setAttribute)(collator, UCOL_NORMALIZATION_MODE, UCOL_ON, error);
  if (strength >= 0) {
    static const UCollationStrength strengths[] = {UCOL_PRIMARY, UCOL_SECONDARY,
                                                   UCOL_TERTIARY, UCOL_PRIMARY};
    ICU(ucol_setStrength)(collator, strengths[strength]);
    if (strength == 3) {
      ICU(ucol_setAttribute)(collator, UCOL_CASE_LEVEL, UCOL_ON, error);
    }
  }
  if (digits >= 0) {
    ICU(ucol_setAttribute)(collator, UCOL_NUMERIC_COLLATION,
                           digits ? UCOL_ON : UCOL_OFF, error);
  }
  if (first >= 0) {
    static const UColAttributeValue orders[] = {UCOL_OFF, UCOL_UPPER_FIRST,
                                                UCOL_LOWER_FIRST};
    ICU(ucol_setAttribute)(collator, UCOL_CASE_FIRST, orders[first], error);
  }
  if (skip >= 0) {
    ICU(ucol_setAttribute)(collator, UCOL_ALTERNATE_HANDLING,
                           skip ? UCOL_SHIFTED : UCOL_NON_IGNORABLE, error);
  }
  int result = ICU(ucol_strcoll)(collator, left->text, (int32_t)left->length,
                                 right->text, (int32_t)right->length);
  ICU(ucol_close)(collator);
  return U_SUCCESS(*error) ? zx_number(result) : zx_void();
}

/* BOUNDARY tag, 0 characters | 1 words | 2 sentences, string, index:
 * [start, end, 1 for a word of letters or digits] around the index */
static ZxValue locale_boundary(LocaleCall *call) {
  char id[LOCALE_TEXT];
  UErrorCode *error = &call->error;
  int kind = locale_choice(call, 1, 0, 2);
  const ZxHeap *text = locale_string(call, 2);
  double index = locale_number(call, 3);
  if (!(index >= 0 && index < text->length) || !locale_id(call, 0, id)) {
    return zx_void();
  }
  UBreakIterator *it = ICU(ubrk_open)(kind == 0   ? UBRK_CHARACTER
                                      : kind == 1 ? UBRK_WORD
                                                  : UBRK_SENTENCE,
                                      id, text->text, (int32_t)text->length, error);
  if (U_FAILURE(*error)) {
    return zx_void();
  }
  int end = ICU(ubrk_following)(it, (int32_t)index);
  int word = kind == 1 && ICU(ubrk_getRuleStatus)(it) >= UBRK_WORD_NONE_LIMIT;
  int start = ICU(ubrk_previous)(it);
  ICU(ubrk_close)(it);
  ZxValue bounds[] = {zx_number(start), zx_number(end), zx_number(word)};
  return start < 0 || end <= start ? zx_void() : zx_array(call->r, bounds, 3);
}

/* NORMALIZE 0 composed | 1 decomposed | 2, 3 the same with compatibility
 * characters replaced, string */
static ZxValue locale_normalize(LocaleCall *call) {
  UErrorCode *error = &call->error;
  int form = locale_choice(call, 0, 0, 3);
  ZxValue input = locale_operand(call, 1);
  const ZxHeap *text = locale_string(call, 1);
  const UNormalizer2 *normalizer = form == 0   ? ICU(unorm2_getNFCInstance)(error)
                                   : form == 1 ? ICU(unorm2_getNFDInstance)(error)
                                   : form == 2 ? ICU(unorm2_getNFKCInstance)(error)
                                               : ICU(unorm2_getNFKDInstance)(error);
  if (U_SUCCESS(*error) &&
      ICU(unorm2_isNormalized)(normalizer, text->text, (int32_t)text->length, error)) {
    return input;
  }
  int32_t length = ICU(unorm2_normalize)(normalizer, text->text, (int32_t)text->length,
                                         NULL, 0, error);
  if (*error == U_BUFFER_OVERFLOW_ERROR) {
    *error = U_ZERO_ERROR;
  }
  if (U_FAILURE(*error)) {
    return zx_void();
  }
  ZxValue result = allocate_heap(call->r, ZX_STRING, (size_t)length, true);
  ICU(unorm2_normalize)(normalizer, text->text, (int32_t)text->length,
                        result.heap->text, length, error);
  return U_SUCCESS(*error) ? result : zx_void();
}

static ZxValue icu_operation(ZxRuntime *r, int operation, ZxValue operands) {
  static ZxValue (*const table[])(LocaleCall *) = {
      [LOCALE_TAG] = locale_tag,
      [LOCALE_PART] = locale_part,
      [LOCALE_LIKELY] = locale_likely,
      [LOCALE_AVAILABLE] = locale_available,
      [LOCALE_DEFAULTS] = locale_defaults,
      [LOCALE_VALUES] = locale_values,
      [LOCALE_CURRENCY_DIGITS] = locale_currency_digits,
      [LOCALE_ZONE] = locale_zone,
      [LOCALE_NUMBER] = locale_number_text,
      [LOCALE_PATTERN] = locale_pattern,
      [LOCALE_STYLE_PATTERN] = locale_style_pattern,
      [LOCALE_SKELETON] = locale_skeleton,
      [LOCALE_DATE] = locale_date,
      [LOCALE_DATES] = locale_dates,
      [LOCALE_LIST] = locale_list,
      [LOCALE_RELATIVE] = locale_relative,
      [LOCALE_PLURAL] = locale_plural,
      [LOCALE_PLURAL_FORMS] = locale_plural_forms,
      [LOCALE_NAME] = locale_name,
      [LOCALE_COMPARE] = locale_compare,
      [LOCALE_BOUNDARY] = locale_boundary,
      [LOCALE_NORMALIZE] = locale_normalize,
  };
  LocaleCall call = {r, operands.heap->items, operands.heap->length, U_ZERO_ERROR};
  ZxValue result = table[operation](&call);
  return U_SUCCESS(call.error) ? result : zx_void();
}

/* PCRE2 accepts short Unicode categories. Resolve exact Unicode aliases
 * through ICU, including aggregate categories such as Letter and Mark. */
static inline const char *intl_category(const char *name) {
  const char *key = name;
  if (!strncmp(key, "General_Category=", 17)) {
    key += 17;
  } else if (!strncmp(key, "gc=", 3)) {
    key += 3;
  }
  int32_t mask = ICU(u_getPropertyValueEnum)(UCHAR_GENERAL_CATEGORY_MASK, key);
  if (mask == UCHAR_INVALID_CODE) {
    return NULL;
  }
  const char *short_name = ICU(u_getPropertyValueName)(UCHAR_GENERAL_CATEGORY_MASK,
                                                       mask, U_SHORT_PROPERTY_NAME);
  const char *long_name = ICU(u_getPropertyValueName)(UCHAR_GENERAL_CATEGORY_MASK, mask,
                                                      U_LONG_PROPERTY_NAME);
  return (short_name &&
          (!strcmp(short_name, key) || (long_name && !strcmp(long_name, key))))
             ? short_name
             : NULL;
}

#define ZX_INTL_CATEGORY 1
#undef ICU
#endif

/* DATE with the letters y, M, d, H, m and s, in digits: what a computer without locale
 * data can write of a date in a time zone. */
static ZxValue plain_date(ZxRuntime *r, const ZxValue *args) {
  char *zone = zx_to_utf8(r, args[2]);
  double seconds = floor(args[3].number / 1000), offset = 0;
  int known = zone_offset_of(zone, seconds, &offset);
  free(zone);
  double local = seconds + offset, days = floor(local / 86400);
  if (!known || !(fabs(days) < 1e8)) {
    return zx_void();
  }
  int clock = (int)(local - days * 86400);
  /* The day in a year that starts in March, in an era of 400 years. */
  double shifted = days + 719468, era = floor(shifted / 146097);
  int day = (int)(shifted - era * 146097);
  int year = (day - day / 1460 + day / 36524 - day / 146096) / 365;
  int rest = day - (365 * year + year / 4 - year / 100), month = (5 * rest + 2) / 153;
  const char letters[] = "yMdHms";
  double parts[] = {year + era * 400 + (month > 9),
                    month + (month > 9 ? -9 : 3),
                    rest - (153 * month + 2) / 5 + 1.0,
                    clock / 3600,
                    clock / 60 % 60,
                    clock % 60};
  char out[128];
  size_t used = 0;
  const ZxHeap *pattern = args[1].heap;
  for (size_t i = 0; i < pattern->length && used + 24 < sizeof out;) {
    uint16_t unit = pattern->text[i];
    const char *letter = unit && unit < 127 ? strchr(letters, (int)unit) : NULL;
    int width = 1;
    while (i + (size_t)width < pattern->length && letter &&
           pattern->text[i + (size_t)width] == unit) {
      width++;
    }
    if (letter) {
      used += (size_t)snprintf(out + used, sizeof out - used, "%0*.0f",
                               width > 9 ? 9 : width, parts[letter - letters]);
    } else if (unit > 126 || isalpha((int)unit)) {
      return zx_void();
    } else {
      out[used++] = (char)unit;
    }
    i += (size_t)width;
  }
  out[used] = 0;
  return zx_utf8(r, out);
}

/* The defaults are asked first, so without locale data they are undefined. */
static ZxValue locale_missing(ZxRuntime *r, int operation, ZxValue operands) {
  const ZxValue *args = operands.heap->items;
  size_t count = operands.heap->length;
  if (operation == LOCALE_DEFAULTS) {
    return zx_void();
  }
  if (operation == LOCALE_ZONE && count && args[0].type == ZX_STRING) {
    double offset;
    char *zone = zx_to_utf8(r, args[0]);
    int known = zone_offset_of(zone, 0, &offset);
    free(zone);
    return known ? args[0] : zx_void();
  }
  if (operation == LOCALE_DATE && count == 4 && args[1].type == ZX_STRING &&
      args[2].type == ZX_STRING && args[3].type == ZX_NUMBER) {
    return plain_date(r, args);
  }
  property_error(r, "this computer has no locale data (on Linux: ICU 68 or later)");
  return zx_void();
}

static ZxValue locale_ask(ZxRuntime *r, int operation, ZxValue operands) {
  if (r->locale_data) {
    return r->locale_data(r, operation, operands.heap->items, operands.heap->length);
  }
#ifdef ZX_INTL_CATEGORY
  if (icu_ready()) {
    return icu_operation(r, operation, operands);
  }
#endif
  return locale_missing(r, operation, operands);
}

/* HOST gives the host's own formatting object where it has one, as a browser
 * does; this runner has none. */
static ZxValue locale_call(ZxRuntime *r, const ZxValue *args, size_t n) {
  if (n != 2 || args[0].type != ZX_NUMBER || args[1].type != ZX_ARRAY ||
      !(args[0].number >= 0 && args[0].number < LOCALE_OPERATIONS) ||
      args[0].number != trunc(args[0].number)) {
    zx_error("LOCALE takes an operation and the array of its operands");
  }
  int operation = (int)args[0].number;
  if (operation == LOCALE_HOST) {
    return zx_void();
  }
  const ZxHeap *operands = args[1].heap;
  uint16_t key[MEMO_UNITS], length = 0;
  if (locale_steady(operation, operands->length)) {
    length = locale_key(operation, operands->items, operands->length, key);
  }
  if (!length) {
    return locale_ask(r, operation, args[1]);
  }
  LocaleAnswer *answer = locale_answer(r, key, length);
  if (locale_key_is(answer, key, length)) {
    return locale_recall(r, answer);
  }
  ZxValue result = locale_ask(r, operation, args[1]);
  locale_keep(answer, key, length, result);
  return result;
}
