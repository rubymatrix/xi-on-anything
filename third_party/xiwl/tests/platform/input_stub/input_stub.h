// SPDX-License-Identifier: MIT
// What the libogc stand-ins (this directory) answer, set by the test.
#pragma once

#include <ogc/conf.h>
#include <ogc/pad.h>
#include <wiiuse/wpad.h>

typedef struct {
    s32 probe[4];       // WPAD_Probe's result per channel
    u32 probe_type[4];  // and the expansion type it reports
    WPADData data[4];   // WPAD_Data's
    PADStatus pad[4];   // what PAD_Read reports
    int rumble[4];      // the last WPAD_Rumble per channel
    int motor[4];       // the last PAD_ControlMotor per channel
    unsigned rumble_calls;      // WPAD_Rumble calls, all channels
    unsigned motor_calls;       // PAD_ControlMotor calls, all channels
    s32 motor_mode;     // what CONF_GetPadMotorMode reports: 1 on, 0 off, negative unreadable
    s32 sound_mode;     // what CONF_GetSoundMode reports: 0 mono, 1 stereo, 2 surround, negative unreadable
    WPADData queue[4][64]; // the reports libogc has queued per channel, oldest first (WPAD_ReadPending)
    unsigned queue_len[4];
    unsigned read_pending_calls;
    unsigned pad_reads;         // PAD_Read calls
    int irq_depth;              // IRQ_Disable calls not yet restored
    unsigned data_format_calls; // WPAD_SetDataFormat on one channel (a new connection)
    unsigned pad_resets;        // PAD_Reset calls
    u32 pad_reset_mask;         // ...and the ports (PAD_CHANn_BIT) of the last
} InputStub;

extern InputStub g_input_stub;
