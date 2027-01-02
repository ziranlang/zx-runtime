#ifndef ZX_IMAGE_H
#define ZX_IMAGE_H

#include "wire.h"

/* Optional byte positions from the validating reader. Only inspectors request
 * these tables. The caller owns all three allocated arrays. version is the
 * header revision the image carries (1, or 2 with type descriptors). */
typedef struct {
  uint32_t blocks, values, version;
  char digest[65];
  size_t modules, functions, entries, resources, end;
  size_t *module_offsets, *function_offsets, *resource_payloads;
} ZxImageLayout;

struct ZxRuntime;
struct ZxProgram;

/* Classify a verified image without initializing any guest code. The initializer of its
 * root module must be decoded, see zx_ready_function. */
int zx_image_is_library(const struct ZxRuntime *);

/* Machine code for later launches of the same image by the same runner file. Call
 * zx_code_keep after loading and before running, with what zx_code_kept gave to an
 * earlier launch, or NULL. The bytes must be the same, start at a multiple of eight and
 * stay until disposal. zx_code_kept returns everything worth keeping after a run, for
 * the caller to free, or NULL when fewer than LEAST functions are new. A runtime that
 * writes no machine code ignores the first and returns NULL from the second. */
void zx_code_keep(struct ZxRuntime *, const void *bytes, size_t size);
void *zx_code_kept(struct ZxRuntime *, uint32_t least, size_t *size);

/* Called for each native and service import, and once for each builtin that the image
 * refers to, during validation. The host may record requirements here and bind them
 * after loading succeeds. */
typedef struct {
  void *host;
  void (*visit)(void *, const struct ZxRuntime *, uint32_t opcode, uint32_t id);
} ZxImageBindings;

void zx_load_image(struct ZxRuntime *, const unsigned char *, size_t, ZxImageLayout *,
                   const ZxImageBindings *);
void zx_load_with_layout(struct ZxRuntime *, const unsigned char *, size_t,
                         ZxImageLayout *);

/* Same eager validation and decoding as zx_load. Resource payloads borrow
   immutable image storage that the caller keeps alive through disposal. */
void zx_load_static(struct ZxRuntime *, const unsigned char *, size_t);

/* Loads a resident image: BYTES must stay valid for the runtime's lifetime,
 * typically a file mapping the caller hands over. Function bodies decode on
 * their first call and resource payloads read the image in place, so the
 * runtime releases nothing in BYTES at disposal. */
void zx_load_resident(struct ZxRuntime *, const unsigned char *, size_t,
                      const ZxImageBindings *);

/* Discovery only, for a fully validated image with a function index. Read
   checked metadata and defer every body, including module initializers. Call
   zx_ready_function for each indexed function before inspecting its code.
   Keep the immutable bytes alive. Do not use this mode for library probes. */
void zx_load_indexed_providers(struct ZxRuntime *, const unsigned char *, size_t);

/* For provider discovery on a previously verified resident image. Decode
   initializers and every body with a host binding or builtin, including cold
   paths. Other bodies retain normal first-call checks. Keep BYTES alive. */
void zx_load_providers(struct ZxRuntime *, const unsigned char *, size_t);

/* Check all bodies before returning. The caller keeps the immutable image
   alive through disposal. Only invoked bodies retain decoded storage. */
int zx_protected_load_borrowed(struct ZxRuntime *, const unsigned char *, size_t,
                               char *message, size_t message_size);

/* Trusted resident load: skips the checks of the eager header pass. Only
 * callers that verified the image digest themselves may use it. Function
 * bodies still run their checks when they decode on first call. */
void zx_load_resident_trusted(struct ZxRuntime *, const unsigned char *, size_t,
                              const ZxImageBindings *);

/* Releases the resident image mapping and the retained decode tables. */
void zx_image_release(struct ZxProgram *);

#endif
