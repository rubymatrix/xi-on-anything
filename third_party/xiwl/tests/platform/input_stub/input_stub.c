// SPDX-License-Identifier: MIT
// The libogc calls input_wii.c makes, answering from g_input_stub (input_stub.h).
#include <string.h>

#include "input_stub.h"
#include "wl/platform/sdk_ogc.h"
#include "wl/platform/wii/mem_wii.h"
#include <ogc/conf.h>
#include <ogc/irq.h>
#include <wiikeyboard/keyboard.h>

InputStub g_input_stub;

static s32 g_wpad_state = WPAD_STATE_DISABLED;

s32 WPAD_Init(void) {
    g_wpad_state = WPAD_STATE_ENABLED;
    return 0;
}

s32 WPAD_GetStatus(void) {
    return g_wpad_state;
}

// (mem_wii.c's MEM2 drivers' reserve, mem_wii.h: no arena here)
uint32_t wl_platform_mem_drivers_open(void) {
    return 0x933E0000u;
}

void wl_platform_mem_drivers_check(const char *who, uint32_t hi_before) {
    (void)who;
    (void)hi_before;
}

s32 WPAD_SetDataFormat(s32 chan, s32 fmt) {
    (void)fmt;
    if (chan >= 0) {
        g_input_stub.data_format_calls++;
    }
    return 0;
}

s32 WPAD_SetVRes(s32 chan, u32 xres, u32 yres) {
    (void)chan;
    (void)xres;
    (void)yres;
    return 0;
}

s32 WPAD_Probe(s32 chan, u32 *type) {
    *type = g_input_stub.probe_type[chan];
    return g_input_stub.probe[chan];
}

s32 WPAD_ScanPads(void) {
    return 0;
}

// As libogc's: each queued report becomes the channel's WPAD_Data in turn, and the callback sees it.
s32 WPAD_ReadPending(s32 chan, WPADDataCallback datacb) {
    g_input_stub.read_pending_calls++;
    if (chan < 0 || chan > 3) {
        return -1;
    }
    unsigned n = g_input_stub.queue_len[chan];
    for (unsigned i = 0; i < n; i++) {
        g_input_stub.data[chan] = g_input_stub.queue[chan][i];
        if (datacb != NULL) {
            datacb(chan, &g_input_stub.data[chan]);
        }
    }
    g_input_stub.queue_len[chan] = 0;
    return (s32)n;
}

s32 WPAD_Rumble(s32 chan, int status) {
    g_input_stub.rumble[chan] = status;
    g_input_stub.rumble_calls++;
    return 0;
}

WPADData *WPAD_Data(int chan) {
    return &g_input_stub.data[chan];
}

void WPAD_GForce(int chan, struct gforce_t *gforce) {
    *gforce = g_input_stub.data[chan].gforce;
}

u32 PAD_Init(void) {
    return 1;
}

u32 IRQ_Disable(void) {
    return (u32)g_input_stub.irq_depth++;
}

void IRQ_Restore(u32 level) {
    g_input_stub.irq_depth = (int)level;
}

u32 PAD_Read(PADStatus *status) {
    g_input_stub.pad_reads++;
    memcpy(status, g_input_stub.pad, sizeof g_input_stub.pad);
    return 0;
}

u32 PAD_Reset(u32 mask) {
    g_input_stub.pad_resets++;
    g_input_stub.pad_reset_mask = mask;
    return 1;
}

// (sdk_ogc.c's switch word, without its file reads: the test sets it)
uint32_t wl_sdk_ogc_libogc_bits;
void wl_sdk_ogc_set_libogc(uint32_t areas) {
    wl_sdk_ogc_libogc_bits = areas;
}
bool wl_sdk_ogc_on(WlSdkOgcArea area) {
    return (wl_sdk_ogc_libogc_bits & (uint32_t)area) == 0;
}

void PAD_ControlMotor(s32 chan, u32 cmd) {
    g_input_stub.motor[chan] = (int)cmd;
    g_input_stub.motor_calls++;
}

s32 CONF_Init(void) {
    return 0;
}

s32 CONF_GetPadMotorMode(void) {
    return g_input_stub.motor_mode;
}

s32 CONF_GetSoundMode(void) {
    return g_input_stub.sound_mode;
}

int32_t KEYBOARD_Init(keyPressCallback keypress_cb) {
    (void)keypress_cb;
    return -1; // no USB: input_wii.c carries on without a keyboard
}

int32_t KEYBOARD_Deinit(void) {
    return 0;
}

int32_t KEYBOARD_GetEvent(keyboard_event *event) {
    (void)event;
    return 0;
}
