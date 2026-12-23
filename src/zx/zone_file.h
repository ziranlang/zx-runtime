/* The system's time zones, for a computer without ICU: the files of the zone database
 * on Linux and the one file that holds them all on Android. Reading them here changes
 * no setting of the process, as TZ would. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__linux__) || defined(__APPLE__)) && !defined(__EMSCRIPTEN__)

static double zone_be(const unsigned char *at, int width) {
  uint64_t value = at[0] & 0x80 ? UINT64_MAX : 0;
  for (int i = 0; i < width; i++) {
    value = value << 8 | at[i];
  }
  return (double)(int64_t)value;
}

/* Letters, digits and signs, in parts between single slashes. */
static int zone_name_valid(const char *name) {
  size_t length = strlen(name);
  if (!length || length > 40 || name[0] == '/' || name[length - 1] == '/' ||
      strstr(name, "//")) {
    return 0;
  }
  return strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
                      "_+-/") == length;
}

/* SIZE bytes of FILE from OFFSET, or all of them when SIZE is 0. */
static unsigned char *zone_read(const char *file, long offset, size_t *size) {
  enum { ZONE_LIMIT = 1 << 20 };

  FILE *in = fopen(file, "rb");
  unsigned char *bytes = NULL;
  if (in && !*size && !fseek(in, 0, SEEK_END)) {
    long end = ftell(in);
    *size = end > 0 ? (size_t)end : 0;
  }
  if (in && *size && *size <= ZONE_LIMIT && !fseek(in, offset, SEEK_SET) &&
      (bytes = malloc(*size + 1))) {
    if (fread(bytes, 1, *size, in) == *size) {
      bytes[*size] = 0;
    } else {
      free(bytes);
      bytes = NULL;
    }
  }
  if (in) {
    fclose(in);
  }
  return bytes;
}

#ifdef __ANDROID__
/* A head of 24 bytes, then entries of 52: the name in 40, its place and its size. */
static unsigned char *zone_bytes(const char *name, size_t *size) {
  static const char *const files[] = {"/apex/com.android.tzdata/etc/tz/tzdata",
                                      "/data/misc/zoneinfo/current/tzdata",
                                      "/system/usr/share/zoneinfo/tzdata"};
  for (size_t i = 0; i < sizeof files / sizeof *files; i++) {
    size_t used = 24;
    unsigned char *head = zone_read(files[i], 0, &used);
    if (!head) {
      continue;
    }
    double index = zone_be(head + 12, 4), data = zone_be(head + 16, 4);
    free(head);
    if (index < 24 || data <= index || data - index > 1 << 20) {
      continue;
    }
    used = (size_t)(data - index);
    unsigned char *list = zone_read(files[i], (long)index, &used), *bytes = NULL;
    for (size_t at = 0; list && at + 52 <= used; at += 52) {
      if (!strncmp((const char *)list + at, name, 40)) {
        double start = zone_be(list + at + 40, 4), length = zone_be(list + at + 44, 4);
        if (start >= 0 && length > 0) {
          *size = (size_t)length;
          bytes = zone_read(files[i], (long)(data + start), size);
        }
        break;
      }
    }
    free(list);
    if (bytes) {
      return bytes;
    }
  }
  return NULL;
}
#else
static unsigned char *zone_bytes(const char *name, size_t *size) {
  static const char *const folders[] = {"/usr/share/zoneinfo", "/usr/lib/zoneinfo",
                                        "/usr/share/lib/zoneinfo", "/etc/zoneinfo"};
  for (size_t i = 0; i < sizeof folders / sizeof *folders; i++) {
    char file[80];
    snprintf(file, sizeof file, "%s/%s", folders[i], name);
    *size = 0;
    unsigned char *bytes = zone_read(file, 0, size);
    if (bytes && *size >= 44 && !memcmp(bytes, "TZif", 4)) {
      return bytes;
    }
    free(bytes);
  }
  return NULL;
}
#endif

/* [+-]H[H][:MM[:SS]] in seconds. */
static double zone_clock(const char **text) {
  int sign = **text == '-' ? -1 : 1;
  double total = 0, unit = 3600;
  *text += **text == '-' || **text == '+';
  while (unit >= 1) {
    char *end;
    total += (double)strtol(*text, &end, 10) * unit;
    unit /= 60;
    *text = end;
    if (*end != ':') {
      break;
    }
    ++*text;
  }
  return sign * total;
}

static double zone_day_of(double year, int month) { /* 1 March of year 0 is day 0. */
  year -= month < 3;
  return 365 * year + floor(year / 4) - floor(year / 100) + floor(year / 400) +
         floor((153.0 * (month + (month > 2 ? -3 : 9)) + 2) / 5);
}

/* ",Mm.w.d/time", ",Jn/time" or ",n/time" of YEAR, in local seconds since 1970. */
static double zone_rule(const char **text, double year) {
  const double epoch = zone_day_of(1970, 1);
  char *end;
  double day;
  *text += **text == ',';
  if (**text == 'M') {
    int month = (int)strtol(*text + 1, &end, 10);
    int week = (int)strtol(end + (*end == '.'), &end, 10);
    int weekday = (int)strtol(end + (*end == '.'), &end, 10);
    double first = zone_day_of(year, month) - epoch;
    double next =
        (month == 12 ? zone_day_of(year + 1, 1) : zone_day_of(year, month + 1)) - epoch;
    day =
        first + fmod(weekday - fmod(fmod(first + 4, 7) + 7, 7) + 7, 7) + 7 * (week - 1);
    day -= day >= next ? 7 : 0;
  } else {
    int julian = **text == 'J', leap = zone_day_of(year, 3) - zone_day_of(year, 2) > 28;
    int n = (int)strtol(*text + julian, &end, 10);
    day = zone_day_of(year, 1) - epoch + n - (julian && !(leap && n >= 60));
  }
  *text = end;
  double at = 7200;
  if (**text == '/') {
    ++*text;
    at = zone_clock(text);
  }
  return day * 86400 + at;
}

static void zone_skip_name(const char **text) {
  int quoted = **text == '<';
  while (**text && (quoted ? **text != '>' : !strchr("+-0123456789,", **text))) {
    ++*text;
  }
  *text += quoted && **text;
}

/* Seconds east of UTC by a rule such as "EST5EDT,M3.2.0,M11.1.0". */
static double zone_by_rule(const char *text, double seconds) {
  zone_skip_name(&text);
  double standard = -zone_clock(&text);
  if (!*text || *text == '\n') {
    return standard;
  }
  zone_skip_name(&text);
  double summer = standard + 3600;
  if (*text && *text != ',') {
    summer = -zone_clock(&text);
  }
  double days = floor((seconds + standard) / 86400);
  double year = floor((days + 0.5) / 365.2425) + 1970;
  while (zone_day_of(year, 1) - zone_day_of(1970, 1) > days) {
    year--;
  }
  while (zone_day_of(year + 1, 1) - zone_day_of(1970, 1) <= days) {
    year++;
  }
  double start = zone_rule(&text, year) - standard;
  double end = zone_rule(&text, year) - summer;
  int in = start < end ? seconds >= start && seconds < end
                       : seconds >= start || seconds < end;
  return in ? summer : standard;
}

static int zone_in_files(const char *name, double seconds, double *offset) {
  size_t size = 0;
  unsigned char *bytes = zone_name_valid(name) ? zone_bytes(name, &size) : NULL;
  if (!bytes) {
    return 0;
  }
  size_t at = 0, counts[6] = {0};
  int width = 4, found = 0;
  /* The second block has times of 8 bytes; a file of version 1 lacks it. */
  for (int block = 0; block < 2; block++) {
    if (at + 44 > size || memcmp(bytes + at, "TZif", 4)) {
      break;
    }
    int more = bytes[at + 4] >= '2' && !block;
    for (int i = 0; i < 6; i++) {
      double count = zone_be(bytes + at + 20 + 4 * i, 4);
      counts[i] = count >= 0 && count < 1 << 20 ? (size_t)count : 1 << 20;
    }
    width = block ? 8 : 4;
    /* isut, isstd, leaps, times, types, letters */
    size_t body = counts[3] * (size_t)(width + 1) + counts[4] * 6 + counts[5] +
                  counts[2] * (size_t)(width + 4) + counts[1] + counts[0];
    at += 44;
    if (at + body > size || !counts[4]) {
      break;
    }
    if (more) {
      at += body;
      continue;
    }
    const unsigned char *times = bytes + at, *kinds = times + counts[3] * (size_t)width;
    const unsigned char *types = kinds + counts[3];
    size_t low = 0, high = counts[3];
    while (low < high) {
      size_t middle = (low + high) / 2;
      if (zone_be(times + middle * (size_t)width, width) <= seconds) {
        low = middle + 1;
      } else {
        high = middle;
      }
    }
    const char *rule = (const char *)bytes + at + body + 1;
    if (low == counts[3] && width == 8 && at + body + 1 < size && *rule &&
        *rule != '\n') {
      *offset = zone_by_rule(rule, seconds);
    } else {
      size_t type = low ? kinds[low - 1] : 0;
      *offset = zone_be(types + (type < counts[4] ? type : 0) * 6, 4);
    }
    found = 1;
    break;
  }
  free(bytes);
  return found;
}
#else
static int zone_in_files(const char *name, double seconds, double *offset) {
  (void)name;
  (void)seconds;
  (void)offset;
  return 0;
}
#endif

/* Finds the seconds east of UTC in zone NAME, which can also be "GMT+05:30". 0 when the
 * system does not know it. */
static int zone_offset_of(const char *name, double seconds, double *offset) {
  int hours, minutes = 0;
  char sign;
  *offset = 0;
  if (!strcmp(name, "UTC") || !strcmp(name, "Etc/UTC") || !strcmp(name, "GMT")) {
    return 1;
  }
  if (sscanf(name, "GMT%c%2d:%2d", &sign, &hours, &minutes) >= 2 &&
      (sign == '+' || sign == '-')) {
    *offset = (sign == '-' ? -60.0 : 60.0) * (hours * 60 + minutes);
    return 1;
  }
  int known = zone_in_files(name, seconds, offset);
  *offset += 0.0; /* never -0 */
  return known;
}
