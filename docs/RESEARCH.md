# Memory Allocator Research

## 1. sbrk(2) System Call

### Overview
`sbrk()`: a system call that manipulates the program break, which defines the end of the process's data segment

### Function Signature
```c
#include <unistd.h>
void* sbrk(intptr_t increment);
```

### Behavior
- Positive Increment: Increases the program break by `increment` bytes, effectively allocating memory
- Zero Increment: Returns the current program break without changing it
- Negative Increment: Decreases the program break, releasing memory back to the system
- Return Value: Returns the previous program break on success or `(void*)-1` on failure

### Key Characteristics
1. Continuous memory: Memory allocated via `sbrk()` is always continous with previously allocated memory
2. Page aligned internally: the kernel rounds up to page boundaries internally, but returns the exact requested amount
3. Not thread safe: Multiple threads calling `sbrk()` concurrently can cause race condition
4. Legacy Interface: Modern systems prefer `mmap()` for new allocations


### Usage Pattern
```c
void* current_break = sbrk(0);
void* new_memory = sbrk(1024);
if (new_memory == (void*)-1) {
    errno = ENOMEM;
}
```

### Limitations
- Cannot release memory from the middle of the heap (only from the top)
- Simple but inflexible for complex allocation patterns
- Maximum heap size is limited by system configuration (`ulimit`)


## 2. mmap(2) System Call

### Overview
`mmap()` creates a new mapping in the virtual address space of the calling process

### Function Signature
```c
#include <sys/mman.h>
void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void* addr, size_t length);
```

### Parameters for Anonymous Memory Allocation
- addr: Hint for starting address (usually NULL to let kernel choose)
- length: Number of bytes to map
- prot: Protection flags (`PROT_READ | PROT_WRITE` for heap memory)
- flags: `MAP_PRIVATE | MAP_ANONYMOUS` for private anonymous mapping
- fd: `-1` for anonymous mappings
- offset: `0` for anonymous mappings

### Key Characteristics
1. Non-contiguous: Each `mmap()` call can return memory anywhere in virtual address space
2. Page-aligned: Returns page-aligned memory (typically 4KB boundaries)
3. Independently releasable: Each mapping can be unmapped independently with `munmap()`
4. Thread-safe: Kernel handles synchronization internally
5. Zero-initialized: Anonymous mappings are initialized to zero

### Usage Pattern
```c
// Allocate 128KB of annymous memory
size_t size = 128 * 1024;
void* ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
if (ptr == MAP_FAILED) {
    errno = ENOMEM;
}

munmap(ptr, size);
```

### Advantage Over sbrk()
- Can release memory from anywhere, not just the top
- Better for large allocations (less fragmentation of virtual address space)
- Thread safe
- Can be backed by files for memory-mapped I/O
