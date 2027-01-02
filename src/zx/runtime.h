#ifndef ZIRAN_ZX_RUNTIME_H
#define ZIRAN_ZX_RUNTIME_H
#include "parts.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/stack.h>
#endif

typedef struct ZxHeap ZxHeap;
typedef struct ZxRuntime ZxRuntime;
typedef struct ZxMethodEntry ZxMethodEntry;
typedef struct ZxFrame ZxFrame;
typedef struct ZxRoots ZxRoots;
typedef struct ZxFunction ZxFunction;
typedef struct ZxModule ZxModule;
typedef struct ZxProgram ZxProgram;

enum { ZX_DECODED_TYPES = 2 };

#include "builtin_ids.h"

#define ZX_ERROR_CONSTRUCTOR(id)                                                       \
  ((id) >= ZX_BUILTIN_ERROR && (id) <= ZX_BUILTIN_SUPPRESSED_ERROR)

/* Fixed numeric inputs, or zero for reductions and non-scalar selectors. */
unsigned zx_fixed_numeric_arity(unsigned id);
/* Hosts outside the engine, such as the browser script runtime, apply typed
 * numeric builtins through the engine's dispatch and numeric core instead of
 * keeping a second math library. The shape is 0 for other IDs, 1 or 2 for
 * fixed operands, or 3 for a fold that starts from zx_numeric_start(id) and
 * applies zx_numeric_apply(id, result, operand) to each operand in order. */
unsigned zx_numeric_shape(unsigned id);
double zx_numeric_start(unsigned id);
double zx_numeric_apply(unsigned id, double x, double y);

/* Builtins have a fixed host ABI; portable callbacks can inspect extra
 * arguments. */
static inline unsigned zx_builtin_arity(unsigned id) {
  if (id >= ZX_BUILTIN_SAME_VALUE && id < ZX_BUILTIN_COUNT) {
    if (id == ZX_BUILTIN_FIBER_RESUME || id == ZX_BUILTIN_HANDLE_CALL ||
        id == ZX_BUILTIN_JOB_ENQUEUE || id == ZX_BUILTIN_DIGITS ||
        id == ZX_BUILTIN_PATTERN_COMPILE || id == ZX_BUILTIN_LOCALE ||
        id == ZX_BUILTIN_INSTANCE || id == ZX_BUILTIN_FIBER_STACK) {
      return 2;
    }
    if (id == ZX_BUILTIN_AWAITABLE_SETTLE) {
      return 3;
    }
    if (id == ZX_BUILTIN_AWAITABLE_REACT) {
      return 4;
    }
    if (id == ZX_BUILTIN_FIBER_CURRENT || id == ZX_BUILTIN_AWAITABLE_NEW) {
      return 0;
    }
    if (id == ZX_BUILTIN_GC_COLLECT || id == ZX_BUILTIN_GC_COUNT) {
      return 0;
    }
    if (id == ZX_BUILTIN_SET_FRAME_LOCAL) {
      return 4;
    }
    if (id == ZX_BUILTIN_SET_CAPTURE || id == ZX_BUILTIN_FRAME_LOCAL) {
      return 3;
    }
    if (id == ZX_BUILTIN_FRAME_AT || id == ZX_BUILTIN_CAPTURE) {
      return 2;
    }
    if (id == ZX_BUILTIN_PROPERTY_SET || id == ZX_BUILTIN_EXOTIC_NEW ||
        id == ZX_BUILTIN_STATE_SET || id == ZX_BUILTIN_RECEIVER_FUNCTION ||
        id == ZX_BUILTIN_PATTERN_MATCH) {
      return 4;
    }
    if (id == ZX_BUILTIN_CALL_WITH_RECEIVER || id == ZX_BUILTIN_PROPERTY_GET ||
        id == ZX_BUILTIN_PROPERTY_DEFINE || id == ZX_BUILTIN_CALL_THIS ||
        id == ZX_BUILTIN_CONSTRUCT || id == ZX_BUILTIN_BIND) {
      return 3;
    }
    if (id == ZX_BUILTIN_PROPERTY_HAS || id == ZX_BUILTIN_PROPERTY_DELETE ||
        id == ZX_BUILTIN_PARENT_SET || id == ZX_BUILTIN_STATE_GET) {
      return 2;
    }
    if (id == ZX_BUILTIN_SAME_VALUE || id == ZX_BUILTIN_INVOKE_VALUES ||
        id == ZX_BUILTIN_PARAMETER_TYPE) {
      return 2;
    }
    return 1;
  }
  if (id == ZX_BUILTIN_TODAY || id == ZX_BUILTIN_NOW || id == ZX_BUILTIN_RANDOM_ID ||
      id == ZX_BUILTIN_VIEWPORT || id == ZX_BUILTIN_DROPPED ||
      id == ZX_BUILTIN_MONITOR_BOUNDS || id == ZX_BUILTIN_REQUEST_CLOSE ||
      id == ZX_BUILTIN_CLOSE || id == ZX_BUILTIN_UI_CAPABILITIES ||
      id == ZX_BUILTIN_HOST_LOCALE || id == ZX_BUILTIN_DOCUMENT ||
      id == ZX_BUILTIN_TASK_AWAITABLE || id == ZX_BUILTIN_RANDOM ||
      id == ZX_BUILTIN_ARRAY_OF || id == ZX_BUILTIN_DOM_PARSER ||
      id == ZX_BUILTIN_C_CLOCK || id == ZX_BUILTIN_CREATE_REALM) {
    return 0;
  }
  if (id == ZX_BUILTIN_WINDOW_BOUNDS || id == ZX_BUILTIN_ASYNC_RUN) {
    return 4;
  }
  if (id == ZX_BUILTIN_ELEMENT || id == ZX_BUILTIN_READ_DATA ||
      id == ZX_BUILTIN_WRITE_DATA || id == ZX_BUILTIN_DYNAMIC_IMPORT) {
    return 3;
  }
  return id == ZX_BUILTIN_C_TERMINATE || id == ZX_BUILTIN_C_STREAM ||
                 id == ZX_BUILTIN_PARSE_INT || zx_fixed_numeric_arity(id) == 2 ||
                 id == ZX_BUILTIN_HYPOT || id == ZX_BUILTIN_BIGINT_AS_INT_N ||
                 id == ZX_BUILTIN_BIGINT_AS_UINT_N
             ? 2
             : 1;
}

enum {
  ZX_VOID,
  ZX_NUMBER,
  ZX_BOOLEAN,
  ZX_STRING,
  ZX_ARRAY,
  ZX_OBJECT,
  ZX_FUNCTION,
  ZX_NULL,
  ZX_CELL,
  ZX_USERDATA,
  ZX_PROMISE = 11
};

/* ZX01 convention 1 accepts an argument pack and can return multiple values.
   Its functions read arguments with ARGUMENT/VARARGS and have no fixed arity.
 */
#define ZX_RESULT_PACK 254
/* ZxFunction.result marks async functions; every call returns a promise. */
#define ZX_RESULT_ASYNC 253

typedef struct {
  int type;

  /* The tag selects the payload. Numbers, booleans and internal scalar
     sentinels never contain pointers. Keep all IEEE-754 bits intact. */
  union {
    double number;
    ZxHeap *heap;
    /* A typed i64 register's bit pattern under an internal scalar tag. */
    uint64_t word;
  };
} ZxValue;

typedef ZxValue (*ZxNative)(ZxRuntime *, ZxValue, const ZxValue *, size_t);
/* Runs a whole small function and answers 1, or does nothing and answers 0. The
   arguments are at least as many as its parameters. It never collects or throws. */
struct ZxNativeContext;
typedef int (*ZxLeaf)(struct ZxNativeContext *, const ZxHeap *closure,
                      const ZxValue *args, ZxValue *result);

/* The field names that records of the same shape share. Nothing changes such a list,
   and the collector frees it after the last of these records. */
typedef struct ZxNames {
  struct ZxNames *next;
  uint32_t count, round;
  ZxValue keys[];
} ZxNames;

typedef struct ZxNumberBatch ZxNumberBatch;
typedef int (*ZxBatchMethod)(const ZxNumberBatch *);
typedef struct ZxRows ZxRows;
typedef int (*ZxRowFunction)(ZxRows *);
/* Peek at one contiguous span of packed results, then commit only the
   results consumed. A provider ignores the generic-for state and control. */
typedef size_t (*ZxIteratorSpan)(ZxRuntime *, const ZxValue **rows, size_t consumed);

/* Describes the C data behind userdata values. The finalizer runs once when
   the collector frees an unreachable value or the runtime is disposed. */
typedef struct {
  const char *name;
  void (*finalize)(void *data);
  void (*trace)(void *data, void (*mark)(ZxValue));
  /* Calls a value of the class. Only for document.all, which a program can call and
     which passes for undefined: it is not true, and its type is "undefined". */
  ZxValue (*call)(ZxRuntime *, ZxValue self, const ZxValue *args, size_t count);
} ZxClass;

typedef struct {
  const char *name;
  ZxNative function;
  ZxValue value;
  ZxBatchMethod batch;
  int writes;
  ZxRowFunction rows;
  ZxIteratorSpan iterator;
} ZxNativeEntry;

typedef struct {
  char *mime;
  unsigned char *bytes;
  size_t length;
  ZxValue value;
} ZxResource;

typedef int (*ZxImageSource)(void *, int, const unsigned char **, size_t *,
                             const char **, int *);

/*
 * A module that supplies `{__ziranImage: n}` images. LOAD resolves handle N
 * to encoded bytes and their media type; RESULT hears whether they decoded.
 * Each provider owns the handles BASE + 1 .. BASE + ZX_IMAGE_SPAN - 1.
 */
typedef struct {
  ZxImageSource load;
  void (*result)(void *, int, int);
  void *host;
} ZxImageProvider;

/* Keep provider namespaces and their exclusive upper bound in signed handles.
 * Composed apps can load many independent image-producing modules. */
enum { ZX_IMAGE_SPAN = 1 << 24, ZX_IMAGE_PROVIDERS = INT32_MAX / ZX_IMAGE_SPAN };

/* How many calls can be active in one execution, as the specification sets it. */
#ifdef __wasm__
enum { ZX_CALL_DEPTH = 512 };
#else
enum { ZX_CALL_DEPTH = 4000 };
#endif

/* Embedded first in a numeric view. Fixed non-shared elements never move,
 * but their owning buffer can still detach between two operations. */
typedef struct {
  unsigned char *data;
  const int *detached;
  int kind;
} ZxViewSpan;

/* The buffer of a text that grows at its end. The text that owns it and every
   longer one share it: each reads its own `length` units from the start, so one
   that is held keeps its contents while others grow. text[length] may therefore
   belong to another text. */
typedef struct {
  ZxHeap *owner;
  uint16_t *units;
  /* Texts use the units from START up to END. */
  size_t start, end, capacity;
} ZxTextRoom;

/* A record whose `builtin` is one of these or more has fields that hold one kind of
   number only. Reading them is nothing special, but a store goes through zx_set. */
enum { ZX_NUMBER_KINDS = 0x7000 };

struct ZxHeap {
  ZxHeap *next;
  uint16_t type;
  int16_t builtin;

  union {
    /* Builtins have no compiled function index. */
    uint32_t pending_statics;
    uint32_t function;
    /* Immutable strings reuse the function slot for indexed property lookup. */
    uint32_t property_hash;
    /* For userdata, nonzero only for typed arrays of numbers whose bytes stay
       where they are: how many elements they have. */
    uint32_t fixed_words;
  };

  size_t length, capacity;

  union {
    uint16_t *text;
    void *data;
  };

  union {
    ZxValue *items;
    /* A long text made by joining, else NULL for a text. */
    ZxTextRoom *room;
  };

  union {
    ZxValue *keys;
    /* Optional static property object in a native function's traced captures.
     */
    ZxValue *function_properties;
    /* Lazily created prototype of a compiled closure. */
    ZxHeap *closure_prototype;
    /* Non-default Array prototype, owned by the allocating realm. */
    ZxHeap *array_prototype;
    const ZxClass *userdata_class;
    ZxHeap *next_weak;
    char *byte_view;
  };

  /* Worklist link during collection. Page-only marks have no link. */
  ZxHeap *mark;
};

typedef struct {
  uint32_t op, count, *args;
} ZxInstruction;

struct ZxFunction {
  uint32_t name, module, arity, captures, locals, registers, length;
  uint32_t source_line;
  unsigned char result;
  /* Decoded operands may share the allocation that owns code. */
  unsigned char packed_operands;
  /* Instructions came from a validated portable typed graph. ZX_DECODED_TYPES: one
     byte for each of them follows the last, the portable type of its result. */
  unsigned char decoded;
  /* Resident functions borrow both immutable type arrays from the image reader. */
  unsigned char shared_signature;
  unsigned char *parameters;
  /* A decoded function whose every value is a bool, integer or float keeps
     its portable parameter types, its result type and then the result type
     of each instruction, else NULL. */
  unsigned char *types;
  /* A decoded function keeps the portable type of each parameter and of its
     result when one is i32, i64 or f32, which tags cannot express, else NULL.
     Linking a decoded image encodes those types again. */
  unsigned char *signature;
  /* Source debug metadata: [first line, last line, capture-name...] string ids,
     plus the entry scope's [line, position, name, slot-flag...] pairs. Both
     are NULL when the function has none. The portable image carries both as
     records; neither is an instruction, so dispatch never sees them. */
  uint32_t *debug_info;
  uint32_t debug_info_count;
  uint32_t *debug_scope;
  uint32_t debug_scope_len;
  ZxInstruction *code;
  /* The line of the source for each instruction, 0 where it is not known, or NULL
     when no line of the function is. */
  uint32_t *code_lines;
  ZxNative native;
  /* The same without a frame, for callers that can go on without it, or NULL. */
  ZxLeaf leaf;
  /* Resident images decode each body on its first call. `body` holds the
     byte offset of the undecoded wire body — 0 once decoded, and a record
     never starts at 0 — while `wire_signature` indexes the retained
     signature table the decode needs. `decode_gate` arbitrates a concurrent
     first call: 0 pending, 1 decoding, 2 decoded. */
  size_t body;
  /* Where the image has the lines of the undecoded body, or 0. SOURCE_LINE is the
     first of them. */
  size_t lines;
  uint32_t wire_signature;
  uint32_t decode_gate;
};

typedef struct {
  uint32_t name, slot;
  unsigned char type;
  /* Language-neutral public type descriptor index, UINT32_MAX when the
     export carries no descriptor. */
  uint32_t descriptor;
} ZxExport;

struct ZxModule {
  uint32_t id, init, slots, export_count;
  ZxExport *exports;
  ZxValue *globals;
  /* Portable type of each slot, or NULL when every slot is dynamic. */
  unsigned char *types;
  /* String index of the module's source identity, for diagnostics. */
  uint32_t source;
};

/* The parent of a whole kind of values: the function that makes it, the kind where a
   search goes on when it does not have a key, and the text keys that it has. FILTER has
   a bit for the hash of each. */
typedef struct {
  uint32_t kind, initializer, base, name_count, *names;
  uint64_t filter;
  int making;
} ZxImageParent;

struct ZxProgram {
  uint32_t string_count, module_count, function_count, root;
  /* Only the initial image resources can borrow payloads. Appends own theirs. */
  uint32_t resource_count, borrowed_resources;
  ZxResource *resources;
  int32_t entry, view;
  ZxValue *strings;
  ZxModule *modules;
  ZxFunction *functions;
  /* Language-neutral public type descriptors for typed exports: a flat
     word table of interned entries, one entry's index being its offset.
     descriptor_strings holds the table word positions that carry string
     indices (UINT32_MAX for no name), so the linker can rebase them. */
  uint32_t descriptor_count, descriptor_words;
  uint32_t *descriptors;
  uint32_t descriptor_string_count;
  uint32_t *descriptor_strings;
  /* Resident image bytes: when set, undecoded function bodies and resource
     payloads read this image in place. A host-owned mapping supplies a release
     callback; memory supplied by an embedder remains borrowed. */
  const unsigned char *mapped;
  size_t mapped_size;
  void (*release_image)(const unsigned char *, size_t);
  struct ZxImageReader *reader;
  /* The kinds below PARENT_LIMIT have their record's number plus one in PARENT_INDEX.
   */
  uint32_t parent_count, parent_limit;
  /* The first kind is not a class: then all parents come from the image. */
  int value_parents;
  ZxImageParent *parents;
  uint16_t *parent_index;
};

typedef struct ZxStackChunk ZxStackChunk;

struct ZxStackChunk {
  ZxStackChunk *next;
  size_t used, capacity;
  ZxValue values[];
};

struct ZxFrame {
  ZxFrame *parent;
  ZxValue closure, *registers, *locals;
  uint32_t nregisters, nlocals, line;
  const uint32_t *debug_scope;
  size_t debug_count;
  ZxStackChunk *stack;
  size_t stack_used;
  /* Set while a native runs directly on this frame: the frame is the
     caller the native sees, not a nested call level. */
  unsigned native;
  uint32_t root_pc; /* One past the interpreted call while its callee runs. */
#ifdef ZX_RESUMABLE
  /* Where the call goes on after the function that it waits for: at an instruction, or
     at a step of PLAN. The C function that runs the call may be gone by then. */
  const void *at;
  void *plan;
  const ZxValue *args;
  size_t argc;
  ZxValue *top;   /* The end of its values on the value stack. */
  ZxValue copied; /* Its own copy of arguments that its caller held. */
  unsigned char entered, waited;
  unsigned char hosted; /* It is in a record of the host that runs translated code. */
#endif
};

#ifdef ZX_RESUMABLE
/* How a frame was entered, unless by a C function that goes on after the call: as the
   last thing its caller's instruction does, or inside the loop over steps. */
enum { ZX_ENTERED_LAST = 1, ZX_ENTERED_STEP };
#endif

/* Where an error came from: the innermost frames, for a report after they are gone. */
enum { ZX_TRACE_FRAMES = 12 };

typedef struct {
  uint32_t count, dropped;

  struct {
    uint32_t function, line;
  } frames[ZX_TRACE_FRAMES];
} ZxTrace;

struct ZxRoots {
  ZxRoots *parent;
  ZxValue *values;
  size_t count;
};

/* One linear C memory per runtime; see memory.h. base and size lead the
   structure so native code can read them with a fixed two-field type. */
typedef struct ZxMemoryRef ZxMemoryRef;

typedef struct {
  /* Compiled code reads the base and the grains and moves the stack itself, so these
     fields stay first and in this order. */
  unsigned char *base;
  /* The running execution's shadow stack, allocated on first use with
     stack_bytes, or the default size when that is zero. */
  uint32_t stack, stack_limit, stack_bytes, size;
  unsigned char *ref_grains; /* Which bytes may hold a dynamic value. */
  ZxValue **globals;         /* The slots of each module, once compiled code runs. */
  uint32_t top;
  uint32_t bins[32];
  ZxMemoryRef *refs;
  uint32_t ref_count, ref_capacity;
  int refused; /* The host had no room for the first page. */
} ZxMemory;

/* What compiled code needs to read a text or change an array in place. */
enum {
  ZX_TEXT_UNIT = 1,
  ZX_TEXT_LETTER = 2,
  ZX_TEXT_AT = 4,
  ZX_TEXT_POINT = 8,
  ZX_LIST_PUSH = 16,
  ZX_LIST_POP = 32,
  ZX_LIST_APPEND = 64, /* An item at the end, by its index. */
  ZX_TEXT_SLICE = 128,
  ZX_TEXT_SPAN = 256,
  ZX_TEXT_CONCAT = 1 << 21,
  ZX_TABLE_DIRECT = 1 << 22 /* The first operation of Map. */
};

/* The operations of Map and Set that need no source language: get, set, add, has and
   delete, in this order. */
enum { ZX_TABLE_OPERATIONS = 5 };

/* Requests private to host_method, outside an image's operation table. */
enum {
  ZX_HOST_ENUMERABLE_KEYS = -1, /* Supply enumerable string keys directly. */
  ZX_HOST_CHECK_ATTACHMENT = -2 /* Throw if the host forbids attaching state. */
};

/* The searches in a text, in the order of the core operations. */
enum {
  ZX_SEARCH_INDEX,
  ZX_SEARCH_LAST_INDEX,
  ZX_SEARCH_INCLUDES,
  ZX_SEARCH_STARTS,
  ZX_SEARCH_ENDS
};

/* Free memory for values of one size: the next one starts at NEXT, unless that is END.
   The values from NEXT to END count as made already. */
typedef struct {
  char *next, *end;
  struct ZxHeapPage *page;
  size_t stride;
} ZxRun;

/* What an operation in compiled code needs for a new record or array: its names and its
   run. It holds for operand NAMES and for WHAT is made while ROUND is that of the
   runner. */
typedef struct {
  const uint32_t *names;
  const ZxValue *keys;
  ZxRun *run;
  uint32_t what, round;
} ZxShape;

enum { ZX_SIZE_CLASSES = 64, ZX_SHAPES = 64 };

/* What else than a record a shape makes. */
enum { ZX_LIST_KIND = -1, ZX_CLOSURE_KIND = -2, ZX_CELL_KIND = -3 };

/* What a shape makes: COUNT values in a record of a class, or in one of the kinds
   above. It is not 0, because an empty record has no shape. */
#define ZX_SHAPE(kind, count) ((uint32_t)(count) << 16 | (uint16_t)(kind))

/* What compiled code reads in place. */
typedef struct {
  /* The operations above whose method is where the runner published it. A call sets
     its bit after it looked, and each change of a parent of the runner clears all. */
  uint32_t methods;
  /* Counts the changes of parents and the collections. */
  uint32_t round;
  /* The texts of one ASCII unit, made when they are first needed. */
  ZxHeap *letters[128];
  ZxRun runs[ZX_SIZE_CLASSES];
  ZxShape shapes[ZX_SHAPES];
  /* The names and functions of the operations of Map and of Set, valid while their
     bit from ZX_TABLE_DIRECT up is set. */
  const ZxHeap *table_names[2][ZX_TABLE_OPERATIONS];
  ZxHeap *table_methods[2][ZX_TABLE_OPERATIONS];
  /* A bit for each search whose method is where the runner published it. */
  uint32_t searches;
} ZxTexts;

struct ZxRuntime {
  ZxProgram program;
  ZxHeap *heap;
  ZxHeap *spare_string;
  struct ZxHeapPool *heap_pool;

  struct {
    ZxHeap *survivor, *recent;
  } interned_bytes[64];

  ZxHeap *short_ascii[128];
  ZxTexts texts;
  ZxValue empty_pack;
  ZxValue direct_functions;
  ZxFrame *frame;
  ZxStackChunk *stack, *stack_base;
  ZxRoots *roots;
  size_t heap_count, next_collection, allocation_bytes, next_collection_bytes;
  ZxValue root, retained, styles, builtins[ZX_BUILTIN_COUNT];
  ZxValue prototypes, chosen_parents, symbol_registry, well_known_symbols;
  /* The methods of plain values that this image has registered. */
  ZxMethodEntry *methods;
  /* The names under which images registered the operations that add to a table, by
   * key and value and by key, and the function that applies them by their names. */
  ZxValue table_adders[2], table_fill;
  size_t method_count, method_capacity;
  ZxValue active_realm;
  ZxValue atomics, atomic_waiters;
  ZxNative function_constructor;
  int (*host_constructor)(ZxNative);
  /* Object operations (ZX_OPERATION_*) of host objects with their own
     property behavior. The arguments are the target and the operation's
     operands; 0 leaves any other target to the engine. */
  int (*host_method)(ZxRuntime *, int operation, const ZxValue *args, size_t n,
                     ZxValue *result);
  void (*promise_rejection)(ZxRuntime *, ZxValue, int handled);
  /* A command-line runner exits with this status after the program and its
     pending work have finished. A host service sets it for the program. */
  int exit_status;
  /* GC_AUTOMATIC(0): safepoints never collect until turned on again. */
  int collection_paused;
  unsigned depth;
  /* A Window agent may not suspend. Workers and command-line agents may. */
  int nonblocking_agent;
  /* The part of the C stack that calls may use, from stack_floor up. Both are 0
     before the first call. stack_extra lowers the floor for a failing program's
     handler. */
  uintptr_t stack_floor;
  size_t stack_room, stack_extra;
  ZxMemory memory;
  int initialized;
  /* Set by zx_trap: this program has ended and none of its code runs again. */
  int trapped;
  void (*write)(void *, const char *, size_t);
  double (*now)(void *);
  void *host;
  int (*random_bytes)(void *, unsigned char *, size_t);
  ZxValue (*read_data)(ZxRuntime *, const char *, const char *, ZxValue);
  void (*write_data)(ZxRuntime *, const char *, const char *, ZxValue);
  void (*close_data)(ZxRuntime *);
  void *data_host;
  ZxValue (*viewport)(ZxRuntime *);
  ZxValue (*monitor_bounds)(ZxRuntime *);
  int (*window_bounds)(ZxRuntime *, int x, int y, int width, int height);
  int (*window_close)(ZxRuntime *, int force);
  /* Set by hosts that move animated views on while the program is busy: stops
   * those of one value until the next picture and returns the frame time they show. */
  double (*hold_motion)(int owner);
  ZxValue (*bounds)(ZxRuntime *, const char *);
  ZxValue (*dropped)(ZxRuntime *);
  void (*focus)(ZxRuntime *, const char *, int caret, int has_caret);
  /* Set while a UI host runs: a readable DESCRIPTOR wakes the UI loop for
     one onFrame pass, where the module that registered it drains it. ON 1
     adds and 0 removes; returns 0, or -1 when the host cannot watch it. */
  int (*wake)(ZxRuntime *, int descriptor, int on);
  /* The name of the local time zone at an instant in milliseconds, for a host that
   * knows more of it than the C library. */
  ZxValue (*zone_name)(ZxRuntime *, double time);
  /* Answers the operations of LOCALE on a host whose locale data is not ICU's. */
  ZxValue (*locale_data)(ZxRuntime *, int operation, const ZxValue *operands,
                         size_t count);
  void *locale_memo; /* The last answers of LOCALE, see locale_memo.h. */
  void (*close_locale)(ZxRuntime *);
  ZxValue (*call_service)(ZxRuntime *, ZxValue name, ZxValue request);
  ZxValue (*call_value_service)(ZxRuntime *, ZxValue name, ZxValue request);
  int explicit_services;
  void (*close_services)(ZxRuntime *);
  void (*flush_services)(ZxRuntime *);
  /* Tells the services that the window is "active" or in the "background", or that its
   * input came ("focus") or went ("blur"). A listener runs before this returns. */
  void (*window_state)(ZxRuntime *, const char *state);
  void *service_host;
  void *apps_host;
  void *live_app;
  ZxImageProvider image_providers[ZX_IMAGE_PROVIDERS];
  int interpreted;
  /* Initial JSX values are valid only through the tree pass that creates them.
   */
  uint32_t jsx_generation;
  ZxNativeEntry *natives;
  size_t native_count, native_capacity;
  /* Named binding sets this host can admit for one embedded guest. */
  struct ZxGuestGrant *guest_grants;
  /* For a guest opened from a file: an open descriptor of the folder that
     image came from, which its granted bindings may read beneath; NULL for
     other runtimes. Owned by the opener. */
  const int *guest_folder;
  /* The runtime owning this guest, accessible only to native bindings. */
  ZxRuntime *guest_parent;
  /* The functions that describe an error nothing catches: an array, or void. */
  ZxValue describers;
  /* The last error that something took, and the frames where it was thrown first. */
  ZxValue thrown;
  ZxTrace thrown_at;
  void *async;
  /* Bounded per-runtime plans. Entries contain no heap references. */
  struct ZxTraceSite *trace_sites[8];
  /* Raw platform locale, owned by the host for this runtime's lifetime.
     A NULL value selects the process locale environment on native hosts. */
  const char *locale;
  /* Borrowed callback table for the lifetime of this runtime. */
  const struct ZxFrontend *frontend;
  /* Repeated functions' second form, built on demand; see execute.c. */
  struct ZxStepTable *steps;
  /* Goes up when a parent that the image names for a kind gets another field, value,
     accessor or parent. A method found through such parents alone stays the one to
     call for a record of that kind, without an own field of its name, while this
     keeps its value. */
  uint64_t parent_changes;

  /* The methods that calls found this way, for each kind and name; emptied by the
     collector. */
  struct ZxKindMethod {
    const ZxHeap *parents, *name;
    uint64_t changes;
    ZxValue method;
    int kind;
  } kind_methods[32];

  /* Keys that no parent of plain records or of a class had, remembered the same way.
     A new field of that name needs no search for a setter. */
  struct ZxFreeKey {
    const ZxHeap *parents, *name;
    uint64_t changes;
    int kind;
  } free_keys[32];

  /* The same for all fields that an operation in compiled code gives a new record. */
  struct ZxFreeLayout {
    const ZxHeap *parents;
    const uint32_t *names;
    uint64_t changes;
    int kind;
    ZxNames *shared;
  } free_layouts[64];

  /* The shared names of all records, and where to find them by their names. A list is
     made when the same names come a second time. */
  ZxNames *names;
  uint32_t names_round;

  struct ZxNameSlot {
    uintptr_t hash;
    ZxNames *names;
  } name_slots[128];

  /* Single-agent hosts with private memory can park until a timeout. Zero
   * checks permission to block. Return zero if the host forbids parking. Only the
   * portable library and hosts without Linux call it, but every build has the field,
   * because a program can link the portable library without its build flags. */
  int (*park_isolated)(double milliseconds);
#ifdef ZX_RESUMABLE
  int last_call; /* See zx_last_call. */
#endif
  struct ZxFiber *fibers; /* Those with a stack of their own; see roots.h. */

  /* What the numbers from 1 name, and the first free one. */
  struct ZxNumberedFiber {
    struct ValueFiber *fiber;
    uint32_t next;
  } *numbered;

  uint32_t numbered_count, numbered_free;

  /* A collection frees in steps while the program runs on. What it has not looked
     at yet is in the two lists here. A mark still tells there what is alive. */
  struct {
    ZxHeap *blocks;
    struct ZxHeapPage *pages;
    size_t allowance;
    int active;
    /* How many values the last collection kept. */
    size_t kept;
  } sweep;

  /* Set by a host that times collections: called with 0 before one marks, with 1
     after that, and with 0 and 2 around each step that frees. */
  void (*collecting)(ZxRuntime *, int stage);

  /* The image's text prefix is immutable. Blobs decoded on demand and
     strings appended by the host are outside this prefix. */
  struct {
    uint32_t count, marked;
    size_t limit;
  } literals;
};

/* Ends the process. A host with threads of its own sets zx_before_exit to stop
   them, because exit() unloads libraries that those threads may still use. */
extern void (*zx_before_exit)(int status);
_Noreturn void zx_exit(int status);
_Noreturn void zx_error(const char *, ...);
/* Ends the program that R runs. No guest handler, finalizer or fiber sees a
   trap: it unwinds to the host's outermost protected call, which reports a
   failure, or exits when the host has none. zx_trap_continue keeps unwinding
   after a stack switch or a host call returned below a trapped program. */
_Noreturn void zx_trap(ZxRuntime *, const char *message);
_Noreturn void zx_trap_continue(ZxRuntime *);
/* The error for a call past the depth limit, or into a trapped program. */
_Noreturn void zx_depth_error(ZxRuntime *);
/* Describe a failed typed unbox: the read's field or index when the caller
   can identify it, the value's real type and the declared type, with the
   module, line and function. code and pc name the site when the interpreter
   has them, else NULL and zero. */
void zx_report_unbox(ZxRuntime *, ZxFrame *, const ZxInstruction *, uint32_t pc,
                     unsigned type, uint32_t source, ZxValue value);
ZxValue zx_apps_service(ZxRuntime *, ZxValue name, ZxValue request);
ZxValue zx_app_export_service(ZxRuntime *, const char *name, ZxValue request);
int zx_app_service_frame(ZxRuntime *, const char *name);
int zx_apps_prepare_ui(ZxRuntime *, const char *id, const char *expected_revision);
int zx_apps_run_request(ZxRuntime *);
int zx_apps_listen(ZxRuntime *);
int zx_apps_listener(ZxRuntime *);
int zx_apps_dispatch(ZxRuntime *);
void zx_apps_dispose(ZxRuntime *);
ZxValue zx_void(void);
ZxValue zx_number(double);
ZxValue zx_bigint_i64(ZxRuntime *, int64_t);
ZxValue zx_number_bits(uint64_t);
void zx_format_number(double, char *, size_t);
ZxValue zx_boolean(int);
ZxValue zx_null(void);
ZxValue zx_string(ZxRuntime *, const uint16_t *, size_t);
ZxValue zx_utf8(ZxRuntime *, const char *);
ZxValue zx_utf8_bytes(ZxRuntime *, const char *, size_t);
#ifdef __ANDROID__
/* Bytes of standard output (1), errors (2) or warnings (3) for the device's log. */
void zx_log_bytes(int stream, const char *, size_t);
#endif
ZxValue zx_byte_string(ZxRuntime *, const char *bytes, size_t length);
/* The code units of LEFT followed by those of RIGHT; both must be strings.
   Two byte strings join to a byte string. No value converts. */
ZxValue zx_join_strings(ZxRuntime *, ZxValue left, ZxValue right);
/* Below, equal to or above zero, by the code units of two strings. */
int zx_string_order(ZxValue left, ZxValue right);
/* Tagged storage equality: unlike tags differ, NaN differs from itself,
   zero signs compare equal, strings compare their code units, and other
   values compare identity. */
int zx_same_value(ZxValue, ZxValue);
char *zx_to_utf8(ZxRuntime *, ZxValue);
char *zx_to_utf8_bytes(ZxRuntime *, ZxValue, size_t *);
/* Borrowed for the lifetime of a rooted byte string. */
const char *zx_byte_view(ZxRuntime *, ZxValue);
ZxValue zx_text(ZxRuntime *, ZxValue);
/* A text in upper or lower case, without the rules of one human language. */
ZxValue zx_text_case(ZxRuntime *, ZxValue text, int upper);
/* Whether a text has no lone surrogates, or with REPAIR a text without them. */
ZxValue zx_well_formed(ZxRuntime *, ZxValue text, int repair);
/* The builtins of pattern.c, for the texts of every language. */
ZxValue zx_pattern_compile(ZxRuntime *, const ZxValue *, size_t);
ZxValue zx_pattern_match(ZxRuntime *, const ZxValue *, size_t);
ZxValue zx_import_request(ZxRuntime *, ZxValue, ZxValue, int *);
int zx_is_symbol(ZxValue);
/* Without items, the caller fills the array before it does anything else. */
ZxValue zx_array(ZxRuntime *, const ZxValue *, size_t);
/* A plain value as tree bytes, and back (value_tree.h). */
int32_t zx_tree_write(ZxRuntime *, ZxValue, unsigned char *, size_t);
ZxValue zx_tree_read(ZxRuntime *, const unsigned char *, size_t);
void zx_array_push(ZxRuntime *, ZxValue array, ZxValue item);
/* The texts of an array's items with SEPARATOR between them. */
ZxValue zx_array_join(ZxRuntime *, ZxValue array, ZxValue separator);
ZxValue zx_view_base64(ZxRuntime *, ZxValue bytes);
int zx_collection_kind(ZxValue);
/* The object carries a STATE_SET value of some module. */
int zx_copy_state(ZxRuntime *, ZxValue source, ZxValue copy);
ZxValue zx_collection_new(ZxRuntime *, int);
void zx_collection_insert(ZxValue, ZxValue, ZxValue);
int zx_collection_next(ZxValue, size_t *, ZxValue *, ZxValue *);
int zx_buffer_attached(ZxValue);
int zx_buffer_transferable(ZxValue);
/* Storage properties are independent of whether the buffer is detached. */
int zx_buffer_fixed_private(ZxValue);
ZxValue zx_linear_buffer(ZxRuntime *, ZxValue previous, size_t bytes, int shared);
void zx_buffer_detach(ZxValue);
ZxValue zx_buffer_copy(ZxRuntime *, ZxValue);
#if defined(__linux__) && !defined(ZX_PORTABLE)
void zx_stop_waiting(ZxRuntime *);
#endif
ZxValue zx_view_storage(ZxValue);
/* A new typed array of KIND (a ZX_TA_* format from numeric_views.h) holding
   a copy of COUNT host-order elements. */
ZxValue zx_numeric_array(ZxRuntime *, int kind, const void *elements, size_t count);
/* The elements of a typed array with its format and length, or NULL for any
   other value. The storage stays valid until the runtime runs again. */
const void *zx_numeric_elements(ZxValue, int *kind, size_t *count);
ZxValue zx_copy_view(ZxRuntime *, ZxValue, ZxValue);
ZxValue zx_object(ZxRuntime *, const ZxValue *, const ZxValue *, size_t);
ZxValue zx_cell(ZxRuntime *, ZxValue);
ZxValue zx_closure(ZxRuntime *, uint32_t, const ZxValue *, size_t);
ZxValue(zx_builtin)(ZxRuntime *, unsigned);
ZxValue zx_string_units(ZxRuntime *, ZxValue text, double first, double limit);
struct tm;
void zx_local_time(double seconds, struct tm *local);
ZxValue zx_service(ZxRuntime *, ZxValue name);
ZxValue zx_value_service(ZxRuntime *, ZxValue name);
void zx_register_native(ZxRuntime *, const char *name, ZxNative function);
void zx_register_rows(ZxRuntime *, ZxNative, ZxRowFunction);
void zx_register_iterator(ZxRuntime *, ZxNative, ZxIteratorSpan);
void zx_register_batch_method(ZxRuntime *, ZxNative function, ZxBatchMethod batch,
                              int writes);
void zx_register_native_with_captures(ZxRuntime *, const char *name, ZxNative function,
                                      const ZxValue *captures, size_t count);
int zx_guest_native_allowed(ZxValue name);
ZxValue zx_guest_native(ZxRuntime *r, ZxValue name);
void zx_link_guest_natives(ZxRuntime *child, ZxRuntime *parent);

/* A grant links each NAME into a guest as FUNCTION, which may be a guest
   variant of the host's own binding; the list ends with a NULL name. */
typedef struct {
  const char *name;
  ZxNative function;
} ZxGuestBinding;

void zx_register_guest_grant(ZxRuntime *, const char *grant,
                             const ZxGuestBinding *bindings);
int zx_guest_grant_known(ZxRuntime *, const char *grant);
/* Whether GRANTS can all be linked into one guest: none links a name the
   reviewed guest list already admits, and no name is linked twice. */
int zx_guest_grants_compatible(ZxRuntime *, char *const *grants, size_t count);
/* Returns 0, without raising, when PARENT has no grant of that name or the
   guest already links one of its names. */
int zx_link_guest_grant(ZxRuntime *child, ZxRuntime *parent, const char *grant);
ZxValue zx_native(ZxRuntime *, ZxValue name);
/* The same for text number NAME of the program, which usually finds it at once. */
ZxValue zx_native_named(ZxRuntime *, uint32_t name);
ZxValue zx_native_closure(ZxRuntime *, ZxNative function, const ZxValue *captures,
                          size_t count);

/* A function in place of a method table handles (receiver, key) reads and
 * (receiver, key, value) writes. Other userdata retain the method-table ABI. */
enum { ZX_USERDATA_ACCESSOR = 1 };

ZxValue zx_userdata(ZxRuntime *, const ZxClass *, void *data, ZxValue methods);
/* An iterator over a host object that has a length and answers by position: over the
 * positions, the items, or with both over pairs of them. */
ZxValue zx_list_iterator(ZxRuntime *, ZxValue list, int positions, int items);
void *zx_userdata_data(ZxValue, const ZxClass *);
const char *zx_type_name(ZxValue);
double zx_check_number(const ZxValue *args, size_t count, size_t index,
                       const char *function);
double zx_optional_number(const ZxValue *args, size_t count, size_t index,
                          double fallback, const char *function);
char *zx_check_string(ZxRuntime *, const ZxValue *args, size_t count, size_t index,
                      size_t *length, const char *function);
void *zx_check_userdata(const ZxValue *args, size_t count, size_t index,
                        const ZxClass *, const char *function);
ZxValue zx_resource(ZxRuntime *, uint32_t);
/* Adds a resource at run time, taking ownership of BYTES; returns its index. */
uint32_t zx_resource_append(ZxRuntime *, const char *mime, unsigned char *bytes,
                            size_t length);
/* Registers an image provider and returns the BASE of its handles. */
int zx_image_provider(ZxRuntime *, ZxImageSource load, void (*result)(void *, int, int),
                      void *host);
/* Removes the provider registered with HOST. */
void zx_image_provider_close(ZxRuntime *, void *host);
/* The provider for handle ID, or NULL. */
const ZxImageProvider *zx_image_provider_for(ZxRuntime *, int id);
ZxValue zx_get(ZxRuntime *, ZxValue, ZxValue);
void zx_set(ZxRuntime *, ZxValue, ZxValue, ZxValue);
int zx_has(ZxRuntime *, ZxValue, ZxValue);
void zx_object_delete(ZxRuntime *, ZxValue, ZxValue);
ZxValue zx_binary(ZxRuntime *, unsigned, ZxValue, ZxValue);
ZxValue zx_unary(ZxRuntime *, unsigned, ZxValue);
int zx_truth(ZxValue);
ZxValue zx_call(ZxRuntime *, ZxValue, const ZxValue *, size_t);
ZxValue zx_call_direct(ZxRuntime *, uint32_t, const ZxValue *, size_t);
ZxValue zx_direct_closure(ZxRuntime *, uint32_t);
ZxValue zx_call_values(ZxRuntime *, ZxValue, const ZxValue *, size_t);
ZxValue zx_call_sync_closure(ZxRuntime *, ZxValue, const ZxValue *, size_t);
ZxValue zx_method(ZxRuntime *, ZxValue, ZxValue, const ZxValue *, size_t);
/* The value of NAME in RECORD, an instance of a class that the image names. */
ZxValue zx_kind_method(ZxRuntime *, ZxValue record, ZxValue name);
/* The closure that takes the receiver as its first argument when FUNCTION is only a
 * wrapper that puts it there, or else undefined. */
ZxValue zx_receiver_body(ZxRuntime *, ZxValue function);
/* The function with a receiver that zx_method would run for RECORD, when an earlier
   call remembered it, or undefined. Runs no program code and allocates nothing. */
ZxValue zx_known_method(ZxRuntime *, ZxValue record, ZxValue name);
ZxValue *zx_list_room(ZxRuntime *, ZxHeap *list, ZxHeap *name, uint32_t bit);
/* A new record of a class, or a plain one for kind 0, with fields named by these text
   numbers. NULL when a field may not simply be added; an instance made the ordinary way
   then tells. NAMES stay where they are for as long as the program runs. The caller
   writes the values at once. Shape SLOT then tells compiled code how to make more. */
ZxHeap *zx_new_record(ZxRuntime *, int kind, const uint32_t *names, size_t count,
                      uint32_t slot);
/* The same for all that a shape makes. FUNCTION is that of a closure. */
ZxHeap *zx_new_value(ZxRuntime *, uint32_t what, const uint32_t *names,
                     uint32_t function, uint32_t slot);

/* How many values count as made without being so. */
static inline size_t zx_runs_unused(const ZxRuntime *r) {
  size_t count = 0;
  for (unsigned i = 0; i < ZX_SIZE_CLASSES; i++) {
    const ZxRun *run = &r->texts.runs[i];
    count += run->stride ? (size_t)(run->end - run->next) / run->stride : 0;
  }
  return count;
}

/* Does OPERATION of a Map or Set, unless its method is or could be another function
   than the runner's, or than CALLEE. VALUE and CALLEE can be NULL. */
int zx_table_call(ZxRuntime *, unsigned operation, ZxValue *out, const ZxValue *table,
                  const ZxValue *key, const ZxValue *value, const ZxValue *callee);
/* LENGTH units of a text from START on, both inside it. */
ZxValue zx_text_part(ZxRuntime *, ZxValue text, size_t start, size_t length);

/* The value at FROM. Compiled code writes the two parts one after the other, and a
   processor waits when they are read back as one. */
static inline ZxValue zx_value_at(const ZxValue *from) {
  return (ZxValue){.type = from->type, .word = from->word};
}

/* The text of VALUE and COUNT texts and numbers, or 0 for any other operand. The WORDS
   say where in REGISTERS they are. */
int zx_text_concat(ZxRuntime *, ZxValue *out, ZxValue value, const ZxValue *registers,
                   const uint32_t *words, size_t count);
/* The part that slice or substring takes, by its bit, under the same condition. */
int zx_text_cut(ZxRuntime *, ZxValue *out, const ZxValue *text, const ZxValue *from,
                const ZxValue *to, uint32_t bit);
/* SEARCH in TEXT for PART, from the place AT unless that is NULL. It returns 0 where
   the method can be another one or an operand has another type. */
int zx_text_search(ZxRuntime *, unsigned search, ZxValue *out, const ZxValue *text,
                   const ZxValue *part, const ZxValue *at);
/* The function of that operation under the same condition, or NULL. */
ZxHeap *zx_table_method(const ZxRuntime *, unsigned operation, const ZxValue *table);

/* A parent has changed: what was found through it no longer holds. */
static inline void zx_parents_changed(ZxRuntime *r) {
  r->texts.methods = r->texts.searches = 0;
  r->texts.round++;
}

void zx_stack_dispose(ZxStackChunk *);
ZxValue *zx_stack_values(ZxRuntime *, size_t count);
/* The same without clearing: the collector must not see them before they are set. */
ZxValue *zx_stack_room(ZxRuntime *, size_t count);
ZxFrame zx_frame(ZxRuntime *, ZxValue, const ZxValue *, size_t);
ZxFrame zx_native_frame(ZxRuntime *, ZxValue, const ZxValue *, size_t, uint32_t);
ZxValue zx_return(ZxRuntime *, ZxFrame *, ZxValue);

/* Install debug-visible local scopes. */
static inline void zx_debug_enter(ZxRuntime *r, ZxFrame *frame, ZxFunction *f) {
  (void)r;
  frame->root_pc = 0;
  frame->debug_scope = f->debug_scope;
  frame->debug_count = f->debug_scope_len;
}

/* The current end of the C stack. In a Wasm engine that is the stack in its memory; the
   one of the browser cannot be read, and ZX_CALL_DEPTH fits it. */
static inline uintptr_t zx_stack_end(void) {
#ifdef __EMSCRIPTEN__
  return emscripten_stack_get_current();
#else
  return (uintptr_t)__builtin_frame_address(0);
#endif
}

/* Whether a call may take more of the C stack below HERE, an address in it. It fails
   on a stack that was not measured yet, such as another thread's. */
static inline int zx_stack_fits(const ZxRuntime *r, const void *here) {
#ifdef __wasm__
  /* The records of calls that can wait are not on the stack. */
  here = (const void *)zx_stack_end();
#endif
  return (uintptr_t)here - r->stack_floor < r->stack_room;
}

/* Whether BYTES of the C stack are left above the floor. */
static inline int zx_stack_spare(const ZxRuntime *r, size_t bytes) {
  uintptr_t here = zx_stack_end();
  return here >= r->stack_floor && here - r->stack_floor >= bytes;
}

/* Measures the current stack, then answers the same question. */
int zx_stack_measure(ZxRuntime *);

static inline void zx_leave_frame(ZxRuntime *r, ZxFrame *frame) {
  r->frame = frame->parent;
  r->depth--;
  r->stack = frame->stack;
  r->stack->used = frame->stack_used;
}

static inline ZxValue zx_debug_return(ZxRuntime *r, ZxFrame *frame, ZxValue value) {
  zx_leave_frame(r, frame);
  return value;
}

ZxValue *zx_register(ZxFrame *, uint32_t);
uint64_t *zx_call_roots(const ZxFunction *, uint32_t pc);
void zx_clear_registers(ZxFrame *, uint32_t first, uint32_t count);
ZxValue *zx_local(ZxFrame *, uint32_t);
ZxValue *zx_capture(ZxFrame *, uint32_t);
ZxValue zx_local_cell(ZxRuntime *, ZxFrame *, uint32_t);
ZxValue zx_capture_cell(ZxValue, uint32_t);
void zx_local_new(ZxRuntime *, ZxFrame *, uint32_t, ZxValue);
ZxValue *zx_global(ZxRuntime *, uint32_t, uint32_t);
void zx_load(ZxRuntime *, const unsigned char *, size_t);
/* Decodes an undecoded resident-image function, or reports why it is invalid. */
void zx_lazy_function(ZxRuntime *, uint32_t index);

/* Call before reading a function's body or frame size. The acquire pairs with
   the release in zx_lazy_function: seeing a decoded body means seeing its code. */
static inline void zx_ready_function(ZxRuntime *r, uint32_t index) {
  if (__atomic_load_n(&r->program.functions[index].body, __ATOMIC_ACQUIRE)) {
    zx_lazy_function(r, index);
  }
}

/* Fibers as values (FIBER_NEW and the other fiber builtins), in fiber.c. */
ZxValue zx_fiber_value_new(ZxRuntime *, ZxValue function);
ZxValue zx_fiber_value_resume(ZxRuntime *, ZxValue fiber, ZxValue value);
ZxValue zx_fiber_value_yield(ZxRuntime *, ZxValue value);
double zx_fiber_value_state(ZxValue fiber);
ZxValue zx_fiber_value_current(void);
ZxValue zx_fiber_value_stack(ZxRuntime *, ZxValue fiber, ZxValue bytes);
/* The frames of FIBER, or NULL for one not started or finished. */
ZxFrame *zx_fiber_value_frames(ZxRuntime *, ZxValue fiber);
/* Marks the running fibers, which hold their resumers' executions. */
void zx_fiber_values_mark(void (*mark)(ZxValue));
int zx_fiber_value_running(void);
/* The raw first-call decode, run under the gate by zx_lazy_function. */
void zx_decode_function(ZxRuntime *, uint32_t);
/* Frees the retained decode tables and releases the resident mapping. */
void zx_image_release(ZxProgram *);
void zx_initialize(ZxRuntime *);
ZxValue zx_export(ZxRuntime *, const char *module_id, const char *name);
ZxValue zx_start(ZxRuntime *);
/* Frees everything that the program cannot reach. */
void zx_collect(ZxRuntime *);
/* What a safepoint does when a limit is reached: the next step of a collection that
   still frees, or a new collection, which then frees most of it in later steps. */
void zx_collect_step(ZxRuntime *);
/* Frees at once what the last collection has yet to free. */
void zx_collect_rest(ZxRuntime *);
void zx_safepoint(ZxRuntime *);
void zx_release_operands(ZxFunction *, uint32_t first, uint32_t end);
void zx_dispose_function(ZxFunction *);
void zx_clear_trace_sites(ZxRuntime *);
int zx_native_trace(ZxRuntime *, ZxFrame *, unsigned, unsigned, const uint8_t *,
                    ZxValue *const *);
void zx_dispose(ZxRuntime *);
/* The same for a process that ends right after it: closes everything, and leaves the
 * memory to the system. */
void zx_finish(ZxRuntime *);
ZxValue zx_interpret(ZxRuntime *, ZxValue, const ZxValue *, size_t);

_Noreturn void zx_throw(ZxRuntime *, ZxValue error);
/* Throws a new built-in error such as ZX_BUILTIN_TYPE_ERROR. */
_Noreturn void zx_throw_error(ZxRuntime *, int constructor, const char *message);
int zx_protected_call(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count,
                      ZxValue *result);
/* The same, with a reserve of calls and stack when it comes close to the limits. */
int zx_reserved_call(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count,
                     ZxValue *result);

/* Calls body and handler through the explicit value convention. A handler
   sees the failing frames and receives one unchanged exception value. */
/* What the engine still does once a protected call has ended. A call that waits goes on
   from here when the C function that began it is gone. */
typedef struct {
  int kind, stage, ok, tag;
  ZxValue value, catcher, finisher;
  ZxValue (*then)(ZxRuntime *, ZxValue);
} ZxRest;

enum { ZX_REST_TRY, ZX_REST_PAIR, ZX_REST_THEN };

/* The part of a try statement that runs. */
enum { ZX_TRY_BODY, ZX_TRY_CATCHER, ZX_TRY_FINISHER };

/* The same for a call that is the last thing its caller does apart from REST. */
int zx_protected_rest(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count,
                      ZxValue handler, ZxRest *rest, ZxValue *result);
/* The function that a try statement runs after a part has ended with OK and VALUE, or
   undefined after the last one. A catcher takes the value in REST. */
ZxValue zx_rest_next(ZxRest *, int ok, ZxValue value);
/* The result of all of it, or the error that leaves it. */
ZxValue zx_rest_end(ZxRuntime *, ZxRest *, int ok, ZxValue value);
int zx_protected_call_handler(ZxRuntime *, ZxValue fn, const ZxValue *args,
                              size_t count, ZxValue handler, ZxValue *result);
int zx_protected_load(ZxRuntime *, const unsigned char *, size_t, char *message,
                      size_t message_size);
/* Trusted resident load: BYTES must stay valid for the runtime's lifetime. */
int zx_protected_load_trusted(ZxRuntime *, const unsigned char *, size_t, char *message,
                              size_t message_size);
/* Decodes one lazy resident-image function under a fresh protection frame so
   a failure releases its decode gate. */
int zx_protected_lazy_decode(ZxRuntime *, uint32_t index);
/* Internal reader scope: caller-owned scratch survives a decode failure so
   the reader can release it before re-raising the pending error. */
int zx_protected_image_decode(ZxRuntime *, void (*decode)(void *), void *state);
/* Re-raises the most recent caught error through the caller's protection. */
void zx_reraise(void);
/* Async functions, promises and awaited values. Calls to functions whose
   result byte is ZX_RESULT_ASYNC run up to their first await immediately.
   Runtime jobs use zx_async_call to queue work at a microtask checkpoint. */
ZxValue zx_promise_builtin(ZxRuntime *, int id, const ZxValue *, size_t);
ZxValue zx_promise_new(ZxRuntime *);
/* Hosts capture this opaque snapshot at registration, then invoke the callback
   with the same bindings even if another task dispatches it. */
ZxValue zx_async_context(ZxRuntime *);
/* Exchanges KEPT with the objects in which modules look up members of awaitables. */
void zx_async_parents_exchange(ZxRuntime *, ZxValue *kept);
/* Makes REALM, a value of active_realm, the active realm again. */
void zx_realm_enter(ZxRuntime *, ZxValue realm);
int zx_context_call(ZxRuntime *, ZxValue context, ZxValue callback, const ZxValue *args,
                    size_t count, ZxValue *result);
#ifndef ZX_NO_ASYNC
extern const ZxClass zx_promise_class;
#endif
/* What CALL_THIS does with a list of N arguments, without making the list. */
ZxValue zx_call_this(ZxRuntime *, ZxValue fn, ZxValue receiver, const ZxValue *args,
                     size_t n);
ZxValue zx_call_receiver(ZxRuntime *, ZxValue fn, ZxValue receiver, const ZxValue *,
                         size_t);

static inline int zx_is_promise(ZxValue value) {
#ifdef ZX_NO_ASYNC
  (void)value;
  return 0;
#else
  return value.type == ZX_USERDATA && value.heap->userdata_class == &zx_promise_class;
#endif
}

ZxValue zx_promise_resolve(ZxRuntime *, ZxValue promise, ZxValue value);
ZxValue zx_promise_reject(ZxRuntime *, ZxValue promise, ZxValue error);
int zx_promise_settled(ZxValue);
ZxValue zx_promise_value(ZxValue);
int zx_promise_rejected(ZxValue);
int zx_promise_notify_unhandled(ZxValue);
/* What the runner does without a promise_rejection hook, for hooks that leave PROMISE
 * to it: if nothing has asked for its error when the queue of jobs is empty, a program
 * without a view ends as after any uncaught error, and one with a view reports it. */
void zx_promise_rejection_default(ZxRuntime *, ZxValue promise);
/* Adds FN to the functions that describe an error nothing catches. */
void zx_error_text_add(ZxRuntime *, ZxValue fn);
/* What the program itself says about ERROR, or ERROR if it says nothing. */
ZxValue zx_error_words(ZxRuntime *, ZxValue error);
/* Reports ERROR, which nothing will catch. ENDS says whether the program ends. */
void zx_report_lost(ZxRuntime *, ZxValue error, const ZxTrace *, int ends);
ZxValue zx_async_start(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count);
ZxValue zx_async_call(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count);
/* Awaitables without any language's rules: AWAITABLE_NEW and the operations
   after it. Settling takes exactly this value; 0 when already settled. */
int zx_awaitable_settle(ZxRuntime *, ZxValue awaitable, ZxValue value, int failed);
void zx_awaitable_react(ZxRuntime *, ZxValue awaitable, ZxValue done, ZxValue failed,
                        ZxValue state);
void zx_awaitable_parent_set(ZxRuntime *, ZxValue parent);
/* Where the running code looks up members of AWAITABLE, or void if no module
   with a setting is running or made it. */
ZxValue zx_awaitable_parent(ZxRuntime *, ZxValue awaitable);
void zx_task_finish(ZxRuntime *, ZxValue function);
#ifdef ZX_NO_ASYNC
ZxValue zx_await_unavailable(ZxRuntime *, ZxValue value);
#else
ZxValue zx_await(ZxRuntime *, ZxValue value);
/* Waits for VALUE and returns what THEN makes of STATE. For a function of the engine
   that is a task's own body. */
ZxValue zx_await_then(ZxRuntime *, ZxValue value, ZxValue (*then)(ZxRuntime *, ZxValue),
                      ZxValue state);
#endif
ZxValue zx_closure_body_call(ZxRuntime *, ZxValue fn, const ZxValue *args,
                             size_t count);
/* FAILED sees an error that leaves the body while its frames are still there. */
int zx_protected_body_call(ZxRuntime *, ZxValue fn, const ZxValue *args, size_t count,
                           void (*failed)(ZxRuntime *, ZxValue), ZxValue *result);

double zx_async_time(void);
double zx_async_delay_ms(ZxRuntime *, double host_delay);
unsigned zx_async_wait_us(ZxRuntime *);
int zx_async_pending(ZxRuntime *);
int zx_async_stuck(ZxRuntime *);
/* The frames of an error that left an async body, or NULL. */
const ZxTrace *zx_async_trace(const ZxRuntime *, ZxValue error);
/* Ends the program with an error when its main body still waits. */
void zx_async_check_root(ZxRuntime *);
/* Runs runnable async tasks and registered advance hooks; returns whether
   any task made progress. Hosts call it between events or while a program's
   root promise is still pending. */
int zx_async_pump(ZxRuntime *);
/* Event loops can bound the number of task resumptions per dispatch. A task
   waiting only on an external promise needs no polling until it wakes. */
int zx_async_ready(ZxRuntime *);
int zx_async_step(ZxRuntime *, size_t limit);

enum { ZX_FRAME_TASK_LIMIT = 64 };

void zx_async_advance(ZxRuntime *, void (*advance)(void *), void *host,
                      void (*dispose)(void *));
void zx_async_dispose(ZxRuntime *);
/* Spread lowering helpers; entries carry their kind in a leading number. */
ZxValue zx_spread_array(ZxRuntime *, const ZxValue *entries, size_t count);
ZxValue zx_spread_object(ZxRuntime *, const ZxValue *entries, size_t count);
ZxValue zx_call_spread(ZxRuntime *, ZxValue fn, const ZxValue *entries, size_t count);
ZxValue zx_method_spread(ZxRuntime *, ZxValue object, ZxValue name,
                         const ZxValue *entries, size_t count);
void zx_promise_then(ZxRuntime *, ZxValue promise,
                     void (*callback)(void *, ZxValue, int ok), void *host);
int zx_try_result(ZxValue array, ZxValue *value);
/* Runs BODY protectively. CATCHER (or void) receives a thrown value; FINISHER
   (or void) runs before an uncaught value propagates. The result is a
   [tag, value, mark] array: 0 normal body value, 1 uncaught error after the
   finisher, 5 caught value; transfer tags 2 return, 3 break and 4 continue
   cross the try boundary through the same protocol. */
ZxValue zx_try_call(ZxRuntime *, ZxValue body, ZxValue catcher, ZxValue finisher);
#endif
