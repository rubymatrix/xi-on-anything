// SPDX-License-Identifier: MIT
// Stand-in for libogc 3.1.0's <dvm.h> on the host (tests/platform/test_platform_dvm_cache.c): the disc's types as
// libdvm 2.1.0 has them (sec_t: ogc/disc_io.h's), dvmDiscCacheCreate (wl/platform/wii/dvm_cache_wii.c, compiled
// into the test) and dvm_disc.c's user count, which destroys the disc when its last user leaves.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t sec_t;
typedef struct DvmDisc DvmDisc;
typedef struct DvmDiscIface DvmDiscIface;

struct DvmDisc {
    const DvmDiscIface *vt;
    uint32_t io_type;
    uint16_t features;
    uint8_t num_users;
    uint8_t sector_shift;
    sec_t num_sectors;
};

struct DvmDiscIface {
    void (*destroy)(DvmDisc *self);
    bool (*read_sectors)(DvmDisc *self, void *buffer, sec_t sectors, sec_t num_sectors);
    bool (*write_sectors)(DvmDisc *self, const void *buffer, sec_t sectors, sec_t num_sectors);
    void (*flush)(DvmDisc *self);
};

DvmDisc *dvmDiscCacheCreate(DvmDisc *inner_disc, unsigned cache_pages, unsigned sectors_per_page);

static inline void dvmDiscAddUser(DvmDisc *disc) {
    disc->num_users++;
}

static inline void dvmDiscRemoveUser(DvmDisc *disc) {
    if (--disc->num_users == 0u) {
        disc->vt->destroy(disc);
    }
}

static inline bool dvmDiscReadSectors(DvmDisc *disc, void *buffer, sec_t sectors, sec_t num_sectors) {
    return disc->vt->read_sectors(disc, buffer, sectors, num_sectors);
}

static inline bool dvmDiscWriteSectors(DvmDisc *disc, const void *buffer, sec_t sectors, sec_t num_sectors) {
    return disc->vt->write_sectors(disc, buffer, sectors, num_sectors);
}
