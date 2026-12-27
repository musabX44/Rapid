/* mem.h - checked allocation wrappers.
   Include this AFTER <stdlib.h>. It redefines malloc/calloc/realloc as
   macros pointing at rapidc_*_checked, which print a clean error and exit
   instead of returning NULL (and crashing on dereference). */
#ifndef RAPIDC_MEM_H
#define RAPIDC_MEM_H

#include <stdlib.h>

void *rapidc_malloc_checked(size_t size);
void *rapidc_calloc_checked(size_t nmemb, size_t size);
void *rapidc_realloc_checked(void *ptr, size_t size);

#define malloc(s)      rapidc_malloc_checked(s)
#define calloc(n, s)   rapidc_calloc_checked(n, s)
#define realloc(p, s)  rapidc_realloc_checked(p, s)

#endif
