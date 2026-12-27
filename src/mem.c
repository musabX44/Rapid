#include <stdio.h>
#include <stdlib.h>

void *rapidc_malloc_checked(size_t size) {
    void *p = malloc(size);
    if (!p && size != 0) {
        fprintf(stderr, "rapidc: out of memory (malloc %zu bytes)\n", size);
        exit(1);
    }
    return p;
}

void *rapidc_calloc_checked(size_t nmemb, size_t size) {
    void *p = calloc(nmemb, size);
    if (!p && nmemb != 0 && size != 0) {
        fprintf(stderr, "rapidc: out of memory (calloc %zu x %zu bytes)\n", nmemb, size);
        exit(1);
    }
    return p;
}

void *rapidc_realloc_checked(void *ptr, size_t size) {
    void *p = realloc(ptr, size);
    if (!p && size != 0) {
        fprintf(stderr, "rapidc: out of memory (realloc %zu bytes)\n", size);
        exit(1);
    }
    return p;
}
