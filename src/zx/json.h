#ifndef ZIRAN_ZX_JSON_H
#define ZIRAN_ZX_JSON_H
#include "runtime.h"
ZxValue zx_object_keys(ZxRuntime *, ZxValue);
ZxValue zx_object_names(ZxRuntime *, ZxValue, int);
int zx_enumerable(ZxRuntime *, ZxValue, ZxValue);
#endif
