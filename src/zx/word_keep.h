/* Machine code that a host keeps between launches of the same image.
 *
 * Most of a short run goes into decoding functions and writing their code. Both come
 * out the same each time, so a host can keep the result and pass it to the next launch.
 * A function that has kept code runs without decoding its body.
 *
 * The code holds two kinds of addresses: functions of words.h, kept as distances from
 * one of them, and steps of its own plan, kept as distances from the plan. The host
 * answers for giving the bytes back unchanged, to the same runner file and image. */

typedef struct {
  char magic[8];
  uint32_t functions, records;
  uint64_t check, size; /* Of the head, and of everything. */
  uint32_t busy, reserved;
  /* For each function the place of its record in units of eight bytes, WORD_REFUSED
     when an earlier launch found that it can have none, or zero. */
  uint32_t at[];
} WordKept;

typedef struct {
  uint64_t check;
  uint32_t function, plan, code, start, fixes, bytes;
  /* The plan, its code and the fixes follow, each at a multiple of eight. */
} WordRecord;

static const char word_kept_magic[8] = "ZXCODE1";

enum { WORD_REFUSED = 1 };

/* Finds bytes that changed on the way. A multiple of eight of them follows CHECK. */
static uint64_t word_check(const uint64_t *check, size_t size) {
  uint64_t sum = size;
  for (size_t i = 1; i < size / 8; i++) {
    sum = (sum ^ check[i]) * UINT64_C(0x9e3779b97f4a7c15);
    sum ^= sum >> 32;
  }
  return sum;
}

static size_t word_eights(size_t n) {
  return (n + 7) & ~(size_t)7;
}

static size_t word_kept_head(uint32_t functions) {
  return word_eights(sizeof(WordKept) + functions * sizeof(uint32_t));
}

static const WordRecord *word_record(const WordKept *kept, uint32_t function) {
  if (!kept || function >= kept->functions || kept->at[function] <= WORD_REFUSED) {
    return NULL;
  }
  return (const WordRecord *)(const void *)((const char *)kept +
                                            (size_t)kept->at[function] * 8);
}

/* A pointer into the plan's own allocation, moved from or to a distance. */
#define WORD_MOVED(field, base)                                                        \
  ((field) = (void *)((char *)(base) + (uintptr_t)(void *)(field)))

/* Takes the kept code of a function. */
static ZxWords *word_adopt(ZxRuntime *r, uint32_t function) {
  const WordRecord *record = word_record(r->steps->kept, function);
  X86Room *room = record ? x86_room(r) : NULL;
  if (!room ||
      record->bytes >
          ((const WordKept *)r->steps->kept)->size -
              (size_t)((const char *)record - (const char *)r->steps->kept) ||
      record->check != word_check(&record->check, record->bytes)) {
    return NULL;
  }
  const char *from = (const char *)(record + 1);
  ZxWords *plan = malloc(record->plan);
  if (!plan) {
    zx_error("out of memory");
  }
  memcpy(plan, from, record->plan);
  from += word_eights(record->plan);
  const uint8_t *code = (const uint8_t *)from;
  from += word_eights(record->code);
  uint8_t *entry =
      x86_publish(room, code, record->code, (const uint32_t *)(const void *)from,
                  record->fixes, plan);
  if (!entry) {
    free(plan);
    return NULL;
  }
  WORD_MOVED(plan->loops, plan);
  WORD_MOVED(plan->boxes, plan);
  WORD_MOVED(plan->lines, plan);
  WORD_MOVED(plan->parameters, plan);
  plan->entry = entry;
  plan->start = entry + record->start;
  for (uint32_t i = 0; i < plan->loop_count; i++) {
    plan->loops[i].code = entry + (uintptr_t)plan->loops[i].code;
  }
  plan->closure = zx_direct_closure(r, function).heap;
  return plan;
}

/* Writes the record of a plan with its new code at TO, which holds zeros. */
static void word_keep(char *to, const ZxWords *plan, const X86Fresh *fresh,
                      size_t bytes) {
  size_t size =
      (size_t)((const char *)plan->parameters + plan->arity - (const char *)plan);
  WordRecord *record = (WordRecord *)(void *)to;
  *record =
      (WordRecord){.function = plan->function,
                   .plan = (uint32_t)size,
                   .code = fresh->size,
                   .start = (uint32_t)((const uint8_t *)plan->start - fresh->code),
                   .fixes = fresh->fix_count,
                   .bytes = (uint32_t)bytes};
  ZxWords *copy = (ZxWords *)(void *)(record + 1);
  memcpy(copy, plan, size);
  ZxWordLoop *loops =
      (ZxWordLoop *)(void *)((char *)copy + ((char *)plan->loops - (const char *)plan));
  for (uint32_t i = 0; i < plan->loop_count; i++) {
    loops[i].code =
        (const void *)(uintptr_t)((const uint8_t *)loops[i].code - fresh->code);
  }
#define WORD_DISTANCE(field)                                                           \
  (copy->field = (void *)(uintptr_t)((const char *)plan->field - (const char *)plan))
  WORD_DISTANCE(loops);
  WORD_DISTANCE(boxes);
  WORD_DISTANCE(lines);
  WORD_DISTANCE(parameters);
#undef WORD_DISTANCE
  copy->turns = 0;
  copy->entry = copy->start = NULL;
  copy->code = NULL;
  copy->closure = NULL;
  uint8_t *code = (uint8_t *)copy + word_eights(size);
  memcpy(code, fresh->code, fresh->size);
  x86_fix(code, fresh->fixes, fresh->fix_count, -(uintptr_t)word_enter,
          -(uintptr_t)plan);
  memcpy(code + word_eights(fresh->size), fresh->fixes,
         fresh->fix_count * sizeof *fresh->fixes);
  record->check = word_check(&record->check, bytes);
}

#undef WORD_MOVED

static size_t word_record_bytes(const ZxWords *plan, const X86Fresh *fresh) {
  return sizeof(WordRecord) +
         word_eights((size_t)((const char *)plan->parameters + plan->arity -
                              (const char *)plan)) +
         word_eights(fresh->size) +
         word_eights(fresh->fix_count * sizeof *fresh->fixes);
}
