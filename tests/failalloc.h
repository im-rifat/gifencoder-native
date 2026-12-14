// Force-included (-include) into the library sources of the allocation-failure test only.
// Redirects malloc/calloc/realloc/free to a counting allocator that can fail on demand,
// so no production code needs test hooks.

#ifndef GIFENC_FAILALLOC_H
#define GIFENC_FAILALLOC_H

// Declare the real functions before the macros below can rename them.
#include <stdlib.h>
#ifdef __cplusplus
#include <cstdlib>
extern "C" {
#endif

void* failalloc_malloc(size_t size);
void* failalloc_calloc(size_t count, size_t size);
void* failalloc_realloc(void* ptr, size_t size);
void failalloc_free(void* ptr);

#ifdef __cplusplus
}
#endif

#define malloc failalloc_malloc
#define calloc failalloc_calloc
#define realloc failalloc_realloc
#define free failalloc_free

#endif /* GIFENC_FAILALLOC_H */
