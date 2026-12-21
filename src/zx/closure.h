#ifndef ZIRAN_ZX_CLOSURE_H
#define ZIRAN_ZX_CLOSURE_H
#include "runtime.h"

/* Function properties in header.data are traced heap objects. */
typedef struct {
  ZxHeap header;
  ZxValue items[];
} ZxClosureHeap;

#endif
