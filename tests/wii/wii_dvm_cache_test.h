/*
 * libdvm's dvm.h types and calls, as libogc 3.1.0 has them, for
 * wii_dvm_cache_test.c (sec_t: ogc/disc_io.h's).
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t sec_t;
typedef uint32_t _LOCK_T;

struct DvmDiscIface;
struct DvmDisc {
	const struct DvmDiscIface *vt;
	uint32_t io_type;
	uint16_t features;
	uint8_t num_users;
	uint8_t sector_shift;
	sec_t num_sectors;
};
struct DvmDiscIface {
	void (*destroy)(struct DvmDisc *self);
	bool (*read_sectors)(struct DvmDisc *self, void *buffer, sec_t sectors,
			     sec_t num_sectors);
	bool (*write_sectors)(struct DvmDisc *self, const void *buffer,
			      sec_t sectors, sec_t num_sectors);
	void (*flush)(struct DvmDisc *self);
};

/* libogc's typedef names, which dvm_cache_fix.c uses */
#define DvmDisc struct DvmDisc
#define DvmDiscIface struct DvmDiscIface

DvmDisc *dvmDiscCacheCreate(DvmDisc *inner_disc, unsigned int cache_pages,
			    unsigned int sectors_per_page);
void dvmDiscAddUser(DvmDisc *disc);
void dvmDiscRemoveUser(DvmDisc *disc);
void __libc_lock_acquire(_LOCK_T *lock);
void __libc_lock_release(_LOCK_T *lock);
void __libc_lock_close(_LOCK_T *lock);
