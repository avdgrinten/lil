#pragma once

#include <stddef.h>
#include <stdint.h>

#include "intel.h"

#ifdef __cplusplus
extern "C" {
#endif

enum LilLogType {
	ERROR,
	WARNING,
	INFO,
	VERBOSE,
	DEBUG,
	// Not a problem, but worth to be shown by default.
	NOTICE,
};

#ifndef __STDC_HOSTED__

__attribute__((nonnull(1, 2))) void *memcpy(void *dest, const void *src, size_t n);
__attribute__((nonnull(1, 2))) int memcmp(const void *s1, const void *s2, size_t n);
__attribute__((nonnull(1))) void *memset(void *s, int c, size_t n);
__attribute__((nonnull(1, 2))) int strcmp(const char *s1, const char *s2);

#else

#include <string.h>

#endif

__attribute__((nonnull(1))) void lil_pci_writeb(void *device, uint16_t offset, uint8_t val);
__attribute__((nonnull(1))) uint8_t lil_pci_readb(void *device, uint16_t offset);
__attribute__((nonnull(1))) void lil_pci_writew(void *device, uint16_t offset, uint16_t val);
__attribute__((nonnull(1))) uint16_t lil_pci_readw(void *device, uint16_t offset);
__attribute__((nonnull(1))) void lil_pci_writed(void *device, uint16_t offset, uint32_t val);
__attribute__((nonnull(1))) uint32_t lil_pci_readd(void *device, uint16_t offset);

__attribute__((weak)) void lil_outb(uint16_t port, uint8_t value);
__attribute__((weak)) void lil_outw(uint16_t port, uint16_t value);
__attribute__((weak)) void lil_outd(uint16_t port, uint32_t value);
__attribute__((weak)) uint8_t lil_inb(uint16_t port);
__attribute__((weak)) uint16_t lil_inw(uint16_t port);
__attribute__((weak)) uint32_t lil_ind(uint16_t port);

void lil_sleep(uint64_t ms);
void lil_usleep(uint64_t us);
__attribute__((malloc, returns_nonnull)) void *lil_malloc(size_t s);
__attribute__((nonnull(1))) void lil_free(void *p);
__attribute__((nonnull(1, 3, 4))) void
lil_get_bar(void *device, int bar, uintptr_t *obase, uintptr_t *len);
__attribute__((weak, returns_nonnull)) void *lil_map(size_t loc, size_t len);
__attribute__((weak, nonnull(1))) void lil_unmap(void *loc, size_t len);
__attribute__((format(printf, 2, 3), nonnull(2))) void
lil_log(enum LilLogType type, const char *fmt, ...);
__attribute__((noreturn, nonnull(1))) void lil_panic(const char *msg);

// Work items, with which lil waits without blocking the caller, a clock and locks. These imports
// are optional: without them, lil only offers the display. The kernel defines these types; lil only
// passes pointers to them around.
typedef struct LilWq LilWq;
typedef struct LilWork LilWork;
typedef struct LilLock LilLock;

// A work queue (LilWq) calls the functions of its work items, one at a time: calls never overlap or
// nest, and each one sees what the previous ones have written. Those of different queues may run at
// the same time. lil never creates a LilWq: the kernel passes one in along with the objects that
// use it, and may use the same one for several objects.
//
// The functions of work items do not sleep. They may call all imports except for lil_sleep(),
// lil_usleep() and lil_pci_*().

// Returns NULL on failure.
__attribute__((weak, nonnull(1, 2))) LilWork *
lil_create_work(LilWq *wq, void (*fn)(void *data), void *data);
// Frees an item that is not pending. Its own function may be running, and call this.
__attribute__((weak, nonnull(1))) void lil_free_work(LilWork *work);
// Calls the function of the item once at that time of lil_get_time_ns(), or as soon as possible if
// the time has passed. If the item is pending already, it keeps the earlier one of both times. It
// stops being pending before its function is called, which may schedule the item again; this must
// not keep other items or the rest of the kernel from running.
//
// This is called with a LilLock held and from wherever the kernel calls lil. It must neither call
// the function itself nor fail, sleep or allocate memory.
__attribute__((weak, nonnull(1))) void lil_schedule_work(LilWork *work, uint64_t at);

// Monotonic. Can be called like lil_schedule_work().
__attribute__((weak)) uint64_t lil_get_time_ns(void);

// Locks that are only held for a short time and not recursively. While lil holds one, it only calls
// lil_schedule_work() and lil_get_time_ns(). If the kernel calls lil from interrupt handlers,
// taking a lock has to disable interrupts; the state is passed on to lil_unlock().
//
// Returns NULL on failure.
__attribute__((weak)) LilLock *lil_create_lock(void);
__attribute__((weak, nonnull(1))) void lil_free_lock(LilLock *lock);
__attribute__((weak, nonnull(1))) uintptr_t lil_lock(LilLock *lock);
__attribute__((weak, nonnull(1))) void lil_unlock(LilLock *lock, uintptr_t state);

#define lil_assert(x)                                                                              \
	if (!(x)) {                                                                                    \
		lil_log(ERROR, "assertion '%s' failed (%s:%u)\n", #x, __FILE__, __LINE__);                 \
		lil_panic("assertion failed");                                                             \
	}

__attribute__((weak)) const struct vbt_header *lil_vbt_locate(struct LilGpu *gpu);

#ifdef __cplusplus
}
#endif
