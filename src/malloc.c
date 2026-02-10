#define _DEFAULT_SOURCE

#include <unistd.h>
#include <sys/mman.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

#include "malloc.h"

/* Constants and Macros */

/* 8-byte alignment for x86_64 */
#define ALIGNMENT 8
/* 128KB threshold for mmap */
#define MMAP_THRESHOLD (128 * 1024)
/* Initial heap size: 16KB */
#define INITIAL_HEAP (4096 * 4)
/* Heap growth increment: 16KB */
#define HEAP_INCREMENT (4096 * 4)

/* Alighn size to ALIGNMENT boundary */
#define ALIGN(size) (((size) + (ALIGNMENT - 1)) & ~(ALIGNMENT - 1))

/* Block size encoding: lower bits store flags since size is always aligned */
/* Mask to extract size */
#define SIZE_MASK (~(size_t)0x7) 
/* Bit 0: free flag; 0: allocated, 1: free */
#define FREE_FLAG 0x1
/* Bit 1: mmap flag */
#define MMAP_FLAG 0x2

/* Extract size from header (clear lower 3 bits) */
#define GET_SIZE(header) ((header)->size & SIZE_MASK)

/* Check if block is free */
#define IS_FREE(header) ((header)->size & FREE_FLAG)

/* Check if block was allocated via mmap */
#define IS_MMAP(header) ((header)->size & MMAP_FLAG)

/* Pack size with flags */
#define PACK(size, free, mmap) ((size) | ((free) ? FREE_FLAG : 0) | ((mmap) ? MMAP_FLAG : 0))

/* Debug logging macro */
#define DEBUG_LOG(fmt, ...) \
    do { \
        if (debug_enabled) { \
            fprintf(stderr, "[malloc] " fmt "\n", ##__VA_ARGS__); \
        } \
    } while(0)

/* Block header structure */
typedef struct block_header {
    size_t size;
    struct block_header* next;
    struct block_header* prev;
} block_header_t;

/* Footer is just a size_t containing the same info as header size field */
typedef size_t block_footer_t;

/* Header size aligned to ALIGNMENT */
#define HEADER_SIZE ALIGN(sizeof(block_header_t))
/* Footer size */
#define FOOTER_SIZE ALIGN(sizeof(block_footer_t))
/* Minimum block size: must fit header + minimum payload + footer */
#define MIN_BLOCK_SIZE (HEADER_SIZE + ALIGNMENT + FOOTER_SIZE)

/* Global State */
/* Start of sbrk heap */
static void* heap_start = NULL;
/* End of sbrk heap */
static void* heap_end = NULL;
/* Head of free list */
static block_header_t* free_list = NULL;
/* Initialization flag */
static int initialized = 0;
/* debug_enabled */
static int debug_enabled = 0;

/* Mutex for thread safety */
static pthread_mutex_t malloc_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Statistics */
static size_t total_allocated = 0;
static size_t total_freed = 0;
static size_t current_heap_size = 0;
static size_t num_blocks = 0;

static void init_allocator(void);
static block_header_t* extend_heap(size_t size);
static void set_footer(block_header_t* block);
static void add_to_free_list(block_header_t* block);
static void* mmap_alloc(size_t size);
static void mmap_free(block_header_t* block);
static void remove_from_free_list(block_header_t* block);
static block_header_t* find_free_block(size_t size);
static void split_block(block_header_t* block, size_t size);
static block_header_t* get_next_physical_block(block_header_t* block);
static block_header_t* get_prev_physical_block(block_header_t* block);
static block_header_t* get_block_from_payload(void* ptr);
static void coalesce(block_header_t* block);

/**
 * Initialize the allocator
 * Sets up debug logging and requests initial heap memory
 */
static void init_allocator(void)
{
    if (initialized) {
        return;
    }

    /* Check for debug flag */
    if (getenv("DEBUG_MALLOC")) {
        debug_enabled = 1;
    }

    DEBUG_LOG("Initializing allocator");

    /* Request initial heap memory */
    heap_start = sbrk(0);
    if (heap_start == (void*)-1) {
        DEBUG_LOG("Failed to get initial heap address");
        return;
    }

    heap_end = heap_start;
    initialized = 1;

    DEBUG_LOG("Heap start: %p", heap_start);
}

/**
 * Extend the heap by requesting more memory from the OS
 * Returns a new free block header, or NULL on failure
 */

static block_header_t* extend_heap(size_t size)
{
    /* Calculate total size needed */
    size_t total_size = HEADER_SIZE + size + FOOTER_SIZE;
    if (total_size < HEAP_INCREMENT) {
        total_size = HEAP_INCREMENT;
    } else {
        total_size = ALIGN(total_size);
    }

    DEBUG_LOG("Extending heap by %zu bytes", total_size);

    /* Request memory from OS */
    void* ptr = sbrk(total_size);
    if (ptr == (void*)-1) {
        DEBUG_LOG("sbrk failed");
        errno = ENOMEM;
        return NULL;
    }

    current_heap_size += total_size;
    heap_end = sbrk(0);

    /* Create new block from this memory */
    block_header_t* new_block = (block_header_t*)ptr;
    size_t payload_size = total_size - HEADER_SIZE - FOOTER_SIZE;
    /* Mark as free, not mmap */
    new_block->size = PACK(payload_size, 1, 0);
    new_block->next = NULL;
    new_block->prev = NULL;

    /* Set footer */
    set_footer(new_block);

    /* Add to free list */
    add_to_free_list(new_block);

    num_blocks++;
    DEBUG_LOG("Created new block at %p, size %zu", new_block, payload_size);

    return new_block;
}

/**
 * Allocate a large block using mmap
 * Returns pointer to payload or NULL on failure
 */
static void* mmap_alloc(size_t size)
{
    /* Calculate total size with header and footer, page-aligned */
    size_t total_size = HEADER_SIZE + size + FOOTER_SIZE;
    size_t page_size = getpagesize();
    total_size = (total_size + page_size - 1) & ~(page_size - 1);
    DEBUG_LOG("mmap allocating %zu bytes (requested %zu)", total_size, size);
    void* ptr = mmap(
        NULL,
        total_size,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1, 
        0
    );
    if (ptr == MAP_FAILED) {
        DEBUG_LOG("mmap failed");
        errno = ENOMEM;
        return NULL;
    }

    /* Set up block header */
    block_header_t* block = (block_header_t*)ptr;
    block->size = PACK(total_size - HEADER_SIZE - FOOTER_SIZE , 0, 1); /* Allocated, mmap*/
    block->next = NULL;
    block->prev = NULL;

    /* Set footer */
    set_footer(block);
    total_allocated += size;
    DEBUG_LOG("mmap block at %p, payload at %p", block, (char*)block + HEADER_SIZE);
    return (void*)((char*)block + HEADER_SIZE);
}

/**
 * Free an mmap-allocated block
 */
static void mmap_free(block_header_t* block)
{
    size_t payload_size = GET_SIZE(block);
    size_t total_size = HEADER_SIZE + payload_size + FOOTER_SIZE;
    size_t page_size = getpagesize();
    total_size = (total_size + page_size - 1) & ~(page_size - 1);
    DEBUG_LOG("munmap block at %p, size %zu", block, total_size);
    total_freed += payload_size;
    if (munmap(block, total_size) == -1) {
        DEBUG_LOG("munmap failed");
    }
}

/**
 * Set the footer of a block to match its header
 */
static void set_footer(block_header_t* block)
{
    block_footer_t* footer = (block_footer_t*)((char*)block + HEADER_SIZE + GET_SIZE(block));
    *footer = block->size;
}

/**
 * Add a blcok to the fron tof the free list
 */
static void add_to_free_list(block_header_t* block)
{
    block->next = free_list;
    block->prev = NULL;

    if (free_list != NULL) {
        free_list->prev = block;
    }

    free_list = block;
    DEBUG_LOG("Added block %p to free list", block);
}

/**
 * Remove a block from the free list
 */

static void remove_from_free_list(block_header_t* block)
{
    if (block->prev != NULL) {
        block->prev->next = block->next;
    } else {
        free_list = block->next;
    }

    if (block->next != NULL) {
        block->next->prev = block->prev;
    }

    block->next = NULL;
    block->prev = NULL;
    DEBUG_LOG("Removed block %p from free list", block);
}

/**
 * Find a free block that fits the requested size (first fit)
 * Returns NULL if no suitable block found
 */

static block_header_t* find_free_block(size_t size)
{
    block_header_t* current = free_list;
    while (current != NULL) {
        if (GET_SIZE(current) >= size) {
            DEBUG_LOG("Found free block at %p, size %zu for request %zu", current, GET_SIZE(current), size);
            return current;
        }
        current = current->next;
    }

    return NULL;
}

/**
 * Split a block if it is significantly larger than needed
 * The original block is resized to size and a new free block is created from the remainder
 */
static void split_block(block_header_t* block, size_t size)
{
    size_t current_size = GET_SIZE(block);
    /* Calculate overhead needed for split: first block's footer + second block's header */
    size_t split_overhead = HEADER_SIZE + FOOTER_SIZE;
    /* Check if ther's enough space to split (avoid underflow) */
    if (current_size <= size + split_overhead) {
        DEBUG_LOG("Not splitting: not enough space for overhead");
        return;
    }

    /* Remaining payload for the new block */
    size_t remaining = current_size - size - split_overhead;

    /* Only split if remainder is larger enough for a useful payload (at least ALIGNMENT bytes) */
    if (remaining < ALIGNMENT) {
        DEBUG_LOG("Not splitting: remainder: %zu < ALIGNMENT %d", remaining, ALIGNMENT);
        return;
    }

    DEBUG_LOG("Splitting block %p: %zu -> %zu + %zu", block, current_size, size, remaining);

    block->size = PACK(size, 0, 0);
    set_footer(block);

    block_header_t* new_block = (block_header_t*)((char*)block  + HEADER_SIZE + size + FOOTER_SIZE);
    new_block->size = PACK(remaining, 1, 0);
    new_block->next = NULL;
    new_block->prev = NULL;
    set_footer(new_block);

    add_to_free_list(new_block);
    num_blocks++;
}

/**
 * Get the next physical block in memory(not the next in free list)
 * Returns Null if this is the last block
 */
static block_header_t* get_next_physical_block(block_header_t* block)
{
    char* next_addr = (char*)block + HEADER_SIZE + GET_SIZE(block) + FOOTER_SIZE;
    if ((void*)next_addr >= heap_end) {
        return NULL;
    }

    return (block_header_t*)next_addr;
}

/**
 * Get the previous physical block using the footer
 * Returns NULL if this is the first block
 */
static block_header_t* get_prev_physical_block(block_header_t* block)
{
    if ((void*)block <= heap_start) {
        return NULL;
    }

    block_footer_t* prev_footer = (block_footer_t*)((char*)block - FOOTER_SIZE);
    size_t prev_size = *prev_footer & SIZE_MASK;

    return (block_header_t*)((char*)block - FOOTER_SIZE - prev_size - HEADER_SIZE);
}

/**
 * Get the block header from a payload pointer
 */
static block_header_t* get_block_from_payload(void* ptr)
{
    return (block_header_t*)((char*)ptr - HEADER_SIZE);
}

/**
 * Coalesce a freed block with adjacent free block
 * Implements immediate coalescing with four cases:
 * - Case 1: Neither neighbor free -> just mark block free
 * - Case 2: Next block free -> merge with next
 * - Case 3: Prev block free -> merge with prev
 * - Case 4: Both neighbors free -> merge all three
 * When merging, the new payload size includes:
 *  original_payload + neighbor_payload + neighbor's head + neighbor's footer
 */
static void coalesce(block_header_t* block)
{
    block_header_t* next = get_next_physical_block(block);
    block_header_t* prev = get_prev_physical_block(block);

    int prev_free = (prev != NULL) && IS_FREE(prev) && !IS_MMAP(prev);
    int next_free = (next != NULL) && IS_FREE(next) && !IS_MMAP(next);

    size_t new_size = GET_SIZE(block);
    if (!prev_free && !next_free) {
        /**
         * Case 1: Neither neighbor is free
         * Simply mark this block as free and add to free list
         */    
        DEBUG_LOG("Coalesce case 1: no enighbors free");
        block->size = PACK(new_size, 1, 0);
        set_footer(block);
        add_to_free_list(block);
    } else if (!prev_free && next_free) {
        /**
         * Case 2: Only next block is free - merge forward
         * New size = current + next's payload + next's header/footer overhead
         * [BLOC][NEXT_HDR][NEXT_PAYLOAD][NEXT_FTR] -> [MERGED_BLOCK]
         */
        DEBUG_LOG("Coalesce case 2: merging with next block");
        remove_from_free_list(next);
        new_size += GET_SIZE(next) + HEADER_SIZE + FOOTER_SIZE;
        block->size = PACK(new_size, 1, 0);
        set_footer(block);
        add_to_free_list(block);
        num_blocks--;
    } else if (prev_free && !next_free) {
        /**
         * Case 3: Only previous block is free - merge backward
         * New size = prev's payload + current + current's header/footer overhead
         * [PREV][CURR_HDR][CURR_PAYLOAD][CURR_FTR] -> [MERGED_BLOCK]
         */
        DEBUG_LOG("Coalesce case 3: merging with previous block");
        remove_from_free_list(prev);
        new_size += GET_SIZE(prev) + HEADER_SIZE + FOOTER_SIZE;
        prev->size = PACK(new_size, 1, 0);
        set_footer(prev);
        add_to_free_list(prev);
        num_blocks--;
    } else {
        /**
         * Case 4: Both neighbors are free - merge all three
         * New size = prev + current + next + 2 * (header + footer) overhead
         * [PREV][CURR][NEXT] -> [MERGED_BLOCK]
         */
        DEBUG_LOG("Coalesce case 4: merging with both neighbors");
        remove_from_free_list(prev);
        remove_from_free_list(next);
        new_size += GET_SIZE(prev) + GET_SIZE(next) + 2 * (HEADER_SIZE + FOOTER_SIZE);
        prev->size = PACK(new_size, 1, 0);
        set_footer(prev);
        add_to_free_list(prev);
        num_blocks -= 2;
    }
}


/**
 * Public API: malloc
 */
void* malloc(size_t size)
{
    pthread_mutex_lock(&malloc_mutex);
    /* Initialize if needed */
    if (!initialized) {
        init_allocator();
    }

    /* Handle zero-size allocation */
    if (size == 0) {
        DEBUG_LOG("malloc(0) returning NULL");
        pthread_mutex_unlock(&malloc_mutex);
        return NULL;
    }

    /* Check for overflow */
    if (size > SIZE_MAX - HEADER_SIZE - FOOTER_SIZE - ALIGNMENT) {
        DEBUG_LOG("malloc: size to large, overflow");
        errno = ENOMEM;
        pthread_mutex_unlock(&malloc_mutex);
        return NULL;
    }

    /* Align the requested size*/
    size_t aligned_size = ALIGN(size);
    if (aligned_size < ALIGNMENT) {
        aligned_size = ALIGNMENT;
    }    

    DEBUG_LOG("malloc(%zu) -> aligned to %zu", size, aligned_size);

    /* Use mmap for large allocations */
    if (aligned_size >= MMAP_THRESHOLD) {
        void* ptr = mmap_alloc(aligned_size);
        pthread_mutex_unlock(&malloc_mutex);
        return ptr;
    }

    /* Try to find a suitable free block */
    block_header_t* block = find_free_block(aligned_size);
    if (block == NULL) {
        /* No suitable block found, extend the heap */
        block = extend_heap(aligned_size);
        if (block == NULL) {
            pthread_mutex_unlock(&malloc_mutex);
            return NULL;
        }
    }

    remove_from_free_list(block);
    split_block(block, aligned_size);

    /* Mark block as allocated */
    block->size = PACK(GET_SIZE(block) == 0 ? aligned_size : GET_SIZE(block), 0, 0);
    set_footer(block);

    total_allocated += GET_SIZE(block);
    void* payload = (void*)((char*)block + HEADER_SIZE);
    DEBUG_LOG("malloc returning %p (block %p, size %zu)", payload, block, GET_SIZE(block));
    pthread_mutex_unlock(&malloc_mutex);

    return payload;
}

/**
 * Public API:free
 */
void free(void* ptr)
{
    if (ptr == NULL) {
        return;
    }

    pthread_mutex_lock(&malloc_mutex);
    block_header_t* block = get_block_from_payload(ptr);
    DEBUG_LOG("free(%p) -> block %p, size %zu", ptr, block, GET_SIZE(block));

    /* Check for double free */
    if (IS_FREE(block)) {
        DEBUG_LOG("WARNING: double free detected at %p", ptr);
        return;
    }

    /* Handle mmap-allocated blocks */
    if (IS_MMAP(block)) {
        mmap_free(block);
        pthread_mutex_unlock(&malloc_mutex);
        return;
    }

    total_freed += GET_SIZE(block);
    coalesce(block);
    pthread_mutex_unlock(&malloc_mutex);
}