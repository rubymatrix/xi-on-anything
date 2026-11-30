// SPDX-License-Identifier: MIT
// A fault a checker found, told to its listener (fault_note.h).
#include "wl/platform/fault_note.h"

WlFaultNoteFn wl_fault_note_fn;

void wl_fault_note_set(WlFaultNoteFn fn) {
    __atomic_store_n(&wl_fault_note_fn, fn, __ATOMIC_RELEASE);
}

const char *wl_fault_source_name(WlFaultSource source) {
    static const char *const names[WL_FAULT_SOURCES] = {"geometry", "texture", "GX rule",
                                                        "coherency", "draw watch"};

    return (unsigned)source < WL_FAULT_SOURCES ? names[source] : "?";
}
