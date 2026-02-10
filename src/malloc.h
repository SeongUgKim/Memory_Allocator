#ifndef MALLOC_H
#define MALLOC_H

#include <stddef.h>

/* Core allocation functions */
void* malloc(size_t size);
void free(void* ptr);
void* calloc(size_t nmemb, size_t size);
void* realloc(void* ptr, size_t size);

#endif /* MALLOC_H */