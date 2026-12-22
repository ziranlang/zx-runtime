#if defined(__linux__) && !defined(__ANDROID__) && !defined(ZX_PORTABLE) &&            \
    defined(__has_include)
#if __has_include(<unicode/udat.h>)
#include <dlfcn.h>
#include <pthread.h>
#include <unicode/udat.h>
#define ZX_ICU_ZONE 1
#define ZONE_SYMBOL_TEXT(x) #x
#define ZONE_SYMBOL(x) ZONE_SYMBOL_TEXT(x)

/* The host timezone database's long name at the instant in question. ICU
 * renames its C entry points with the library ABI version. Its caches do not
 * survive an unload, so the library loads once and stays. */
static struct {
  __typeof__(udat_open) *open;
  __typeof__(udat_format) *format;
  __typeof__(udat_close) *close;
} zone_icu;

static void zone_load(void) {
  void *library = dlopen("libicui18n.so." U_ICU_VERSION_SHORT, RTLD_NOW | RTLD_LOCAL);
  if (library) {
    zone_icu.open = dlsym(library, ZONE_SYMBOL(udat_open));
    zone_icu.format = dlsym(library, ZONE_SYMBOL(udat_format));
    zone_icu.close = dlsym(library, ZONE_SYMBOL(udat_close));
  }
}

static void zone_long_name(double time, char *out, size_t size) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, zone_load);
  if (!zone_icu.open || !zone_icu.format || !zone_icu.close) {
    zx_error("cannot load ICU time zone data");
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
}

#undef ZONE_SYMBOL
#undef ZONE_SYMBOL_TEXT
#endif
#endif

/* The local zone's name at an instant in milliseconds. */
static void zone_label(double time, const struct tm *local, char *out, size_t size) {
#ifdef ZX_ICU_ZONE
  (void)local;
  zone_long_name(time, out, size);
#else
  (void)time;
  strftime(out, size, "%Z", local);
#endif
  if (!strcmp(out, "UTC") || !strcmp(out, "GMT")) {
    snprintf(out, size, "Coordinated Universal Time");
  }
}
