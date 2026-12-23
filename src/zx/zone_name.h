#if defined(__linux__) && !defined(__ANDROID__) && !defined(ZX_PORTABLE) &&            \
    defined(__has_include)
#if __has_include(<unicode/udat.h>)
#include <dlfcn.h>
#include <pthread.h>
#include <unicode/udat.h>
#define ZX_ICU_ZONE 1
#include <stdio.h>
#include <string.h>

/* The installed ICU, of any version since 68, which has every operation of
 * locale_data.h but one. The one this file was compiled for comes first. ICU names its
 * C entry points after its version and keeps them compatible. Its caches do not survive
 * an unload, so the library loads once and stays. */
static void *icu_library;
static int icu_version;

static void icu_load(void) {
  for (int i = 100; i >= 68 && !icu_library; i--) {
    char file[32];
    icu_version = i == 100 ? U_ICU_VERSION_MAJOR_NUM : i;
    snprintf(file, sizeof file, "libicui18n.so.%d", icu_version);
    icu_library = dlopen(file, RTLD_NOW | RTLD_LOCAL);
  }
}

static int icu_ready(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, icu_load);
  return icu_library != NULL;
}

/* NAME as the header has it, with the version it was compiled for or none. */
static void *icu_symbol(const char *name) {
  char wanted[96];
  const char *end = strrchr(name, '_');
  if (!icu_ready()) {
    return NULL;
  }
  if (!end || end[1] < '0' || end[1] > '9') {
    return dlsym(icu_library, name);
  }
  snprintf(wanted, sizeof wanted, "%.*s_%d", (int)(end - name), name, icu_version);
  return dlsym(icu_library, wanted);
}

#define ICU_TEXT_(name) #name
#define ICU_TEXT(name) ICU_TEXT_(name)

/* The host timezone database's long name at the instant in question. */
static struct {
  __typeof__(udat_open) *open;
  __typeof__(udat_format) *format;
  __typeof__(udat_close) *close;
} zone_icu;

static void zone_load(void) {
  zone_icu.open = icu_symbol(ICU_TEXT(udat_open));
  zone_icu.format = icu_symbol(ICU_TEXT(udat_format));
  zone_icu.close = icu_symbol(ICU_TEXT(udat_close));
}

/* Gives 0 on a computer without ICU. */
static int zone_long_name(double time, char *out, size_t size) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, zone_load);
  if (!zone_icu.open || !zone_icu.format || !zone_icu.close) {
    return 0;
  }
  UErrorCode error = U_ZERO_ERROR;
  const UChar pattern[] = {'z', 'z', 'z', 'z'};
  UChar name[128];
  UDateFormat *format =
      zone_icu.open(UDAT_PATTERN, UDAT_PATTERN, "en_US", NULL, 0, pattern, 4, &error);
  int length =
      U_SUCCESS(error) ? zone_icu.format(format, time, name, 128, NULL, &error) : 0;
  if (format) {
    zone_icu.close(format);
  }
  if (U_FAILURE(error) || length < 1 || (size_t)length >= size) {
    zx_error("invalid ICU time zone name");
  }
  for (int i = 0; i < length; i++) {
    out[i] = (char)name[i];
  }
  out[length] = 0;
  return 1;
}

#endif
#endif

/* The local zone's name at an instant in milliseconds. */
static void zone_label(double time, const struct tm *local, char *out, size_t size) {
#ifdef ZX_ICU_ZONE
  int named = zone_long_name(time, out, size);
#else
  int named = 0;
  (void)time;
#endif
  if (!named) {
    strftime(out, size, "%Z", local);
  }
  if (!strcmp(out, "UTC") || !strcmp(out, "GMT")) {
    snprintf(out, size, "Coordinated Universal Time");
  }
}
