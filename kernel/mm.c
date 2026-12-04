/* Spiral kernel - kernel heap and physical page allocator */
#include "kernel.h"

/* ------------------------------------------------------------------ heap */

#define HEAP_SIZE   (24 * 1024 * 1024)
#define HEAP_MAGIC  0x434F4E434F5244ULL
#define PAGE_COUNT  2048 /* 8 MiB of user/page-table frames */

typedef struct hdr {
    uint64_t magic;
    size_t   size;
    struct hdr *next;
    uint32_t flags;
    uint32_t rsv;
} __attribute__((aligned(16))) hdr_t;

static uint8_t heap_arena[HEAP_SIZE] __attribute__((aligned(16)));
static hdr_t *free_list;
static size_t heap_used, heap_peak;

static inline size_t block_total(const hdr_t *h) { return sizeof(hdr_t) + h->size; }
static inline hdr_t *block_next(hdr_t *h) { return (hdr_t *)((uint8_t *)h + block_total(h)); }

static void heap_init(void) {
    free_list = (hdr_t *)heap_arena;
    free_list->magic = HEAP_MAGIC;
    free_list->size = HEAP_SIZE - sizeof(hdr_t);
    free_list->next = NULL;
    free_list->flags = 1;
    heap_used = heap_peak = 0;
}

void *kmalloc(size_t size) {
    if (size == 0) return NULL;
    size = ALIGN_UP(size, 16);

    hdr_t *prev = NULL, *cur = free_list;
    while (cur) {
        if (cur->size >= size) {
            hdr_t *rest = NULL;
            if (cur->size >= size + sizeof(hdr_t) + 16) {
                rest = (hdr_t *)((uint8_t *)cur + sizeof(hdr_t) + size);
                rest->magic = HEAP_MAGIC;
                rest->size = cur->size - size - sizeof(hdr_t);
                rest->flags = 1;
                rest->next = cur->next;
                cur->size = size;
            }
            if (prev) prev->next = rest ? rest : cur->next;
            else free_list = rest ? rest : cur->next;
            cur->flags = 0;
            cur->next = NULL;
            heap_used += cur->size;
            if (heap_used > heap_peak) heap_peak = heap_used;
            return (uint8_t *)cur + sizeof(hdr_t);
        }
        prev = cur;
        cur = cur->next;
    }
    return NULL;
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *ptr) {
    if (!ptr) return;
    hdr_t *h = (hdr_t *)((uint8_t *)ptr - sizeof(hdr_t));
    if (h->magic != HEAP_MAGIC) kpanic("kfree: bad block magic at %p", ptr);
    if (h->flags & 1) kpanic("kfree: double free at %p", ptr);

    h->flags = 1;
    heap_used -= h->size;

    hdr_t *prev = NULL, *cur = free_list;
    while (cur && (uintptr_t)cur < (uintptr_t)h) {
        prev = cur;
        cur = cur->next;
    }
    h->next = cur;
    if (prev) prev->next = h; else free_list = h;

    if (cur && block_next(h) == cur) {
        h->size += block_total(cur);
        h->next = cur->next;
        cur->magic = 0;
    }
    if (prev && block_next(prev) == h) {
        prev->size += block_total(h);
        prev->next = h->next;
        h->magic = 0;
    }
}

void *krealloc(void *ptr, size_t size) {
    if (!ptr) return kmalloc(size);
    if (!size) { kfree(ptr); return NULL; }
    hdr_t *h = (hdr_t *)((uint8_t *)ptr - sizeof(hdr_t));
    if (h->magic != HEAP_MAGIC) kpanic("krealloc: bad block");
    if (h->size >= size) return ptr;
    void *n = kmalloc(size);
    if (!n) return NULL;
    memcpy(n, ptr, h->size);
    kfree(ptr);
    return n;
}

void heap_stats(uint64_t *used, uint64_t *peak, uint64_t *free_bytes) {
    size_t freeb = 0;
    for (hdr_t *h = free_list; h; h = h->next) freeb += h->size;
    if (used) *used = heap_used;
    if (peak) *peak = heap_peak;
    if (free_bytes) *free_bytes = freeb;
}

int heap_selfcheck(void) {
    int problems = 0;
    uint8_t *p = heap_arena;
    uint8_t *end = heap_arena + HEAP_SIZE;
    size_t walk_free = 0;

    while (p < end) {
        hdr_t *h = (hdr_t *)p;
        if (h->magic != HEAP_MAGIC) { problems++; break; }
        if (h->size > (size_t)(end - p) || block_total(h) > (size_t)(end - p)) { problems++; break; }
        if (h->flags & 1) walk_free++;
        p += block_total(h);
    }
    if (p != end) problems++;

    size_t listed = 0;
    for (hdr_t *h = free_list; h; h = h->next) {
        listed++;
        if (!(h->flags & 1)) problems++;
        if (h->magic != HEAP_MAGIC) problems++;
        if ((uint8_t *)h < heap_arena || (uint8_t *)h >= end) problems++;
    }
    if (listed != walk_free) problems++;
    return problems;
}

/* ------------------------------------------------------- page allocator */

static uint8_t page_arena[PAGE_COUNT * PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
static uint64_t page_bitmap[PAGE_COUNT / 64];
static size_t pages_used;

void *page_alloc(void) {
    for (size_t w = 0; w < ARRAY_LEN(page_bitmap); w++) {
        if (page_bitmap[w] == ~0ULL) continue;
        for (int b = 0; b < 64; b++) {
            uint64_t mask = 1ULL << b;
            if (!(page_bitmap[w] & mask)) {
                page_bitmap[w] |= mask;
                pages_used++;
                uint8_t *p = page_arena + (w * 64 + (size_t)b) * PAGE_SIZE;
                memset(p, 0, PAGE_SIZE);
                return p;
            }
        }
    }
    return NULL;
}

void page_free(void *page) {
    if (!page) return;
    uintptr_t addr = (uintptr_t)page;
    uintptr_t base = (uintptr_t)page_arena;
    if (addr < base || addr >= base + sizeof(page_arena) || (addr - base) % PAGE_SIZE) {
        kpanic("page_free: invalid frame %p", page);
    }
    size_t idx = (addr - base) / PAGE_SIZE;
    uint64_t mask = 1ULL << (idx % 64);
    if (!(page_bitmap[idx / 64] & mask)) kpanic("page_free: double free of frame %p", page);
    page_bitmap[idx / 64] &= ~mask;
    pages_used--;
}

void page_stats(uint64_t *used, uint64_t *total) {
    if (used) *used = pages_used;
    if (total) *total = PAGE_COUNT;
}

void mm_init(void) {
    heap_init();
    memset(page_bitmap, 0, sizeof page_bitmap);
    pages_used = 0;
}
