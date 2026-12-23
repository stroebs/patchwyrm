/*
 * Constants and wire structures shared by the drivers and the bridge.
 * Usable from kernel C, user C and C++.
 */
#ifndef PATCHWYRM_PROTOCOL_H
#define PATCHWYRM_PROTOCOL_H

#define WYRM_PROTOCOL_VERSION 1u

#define WYRM_SAMPLE_RATE 48000
#define WYRM_CHANNELS    2
#define WYRM_AUX_TARGET  960u  /* bridged input is held at 20 ms of buffer */
#define WYRM_GAIN_UNITY  65536 /* Q16 */
#define WYRM_GAIN_MAX    (4 * WYRM_GAIN_UNITY) /* about +12 dB */

/* ---- Windows control device: \\.\Patchwyrm ------------------------------ */
#define WYRM_WIN32_DEVICE_PATH L"\\\\.\\Patchwyrm"
#define WYRM_MAX_PUSH_FRAMES 4096u

#ifdef CTL_CODE
#define WYRM_IOCTL_GET_STATUS CTL_CODE(0x8000u, 0x801, METHOD_BUFFERED, FILE_READ_DATA)
#define WYRM_IOCTL_SET_LEVELS CTL_CODE(0x8000u, 0x802, METHOD_BUFFERED, FILE_WRITE_DATA)
/* In: interleaved stereo s32 frames. Out: wyrm_push_result. One pusher at a time. */
#define WYRM_IOCTL_PUSH_AUX   CTL_CODE(0x8000u, 0x803, METHOD_BUFFERED, FILE_WRITE_DATA)
#endif

typedef struct wyrm_levels_msg {
    int app_gain; /* Q16, 0..WYRM_GAIN_MAX */
    int aux_gain; /* Q16, 0..WYRM_GAIN_MAX */
} wyrm_levels_msg;

typedef struct wyrm_push_result {
    unsigned int accepted;       /* frames */
    unsigned int fill;           /* frames queued after the push */
    unsigned int capture_active; /* 0: nobody is recording, frames were dropped */
} wyrm_push_result;

typedef struct wyrm_status {
    unsigned int version;
    unsigned int render_active;
    unsigned int capture_active;
    unsigned int aux_fill;
    unsigned int aux_underruns;
    int app_gain;
    int aux_gain;
    unsigned int peak_app; /* full scale = 2^31; reset by each read */
    unsigned int peak_aux;
    unsigned int peak_out;
} wyrm_status;

/* ---- macOS HAL plug-in --------------------------------------------------- */
#define WYRM_MAC_DEVICE_UID "PatchwyrmDevice_UID"
#define WYRM_MAC_BUNDLE_ID  "io.patchwyrm.hal"
/* Custom device property holding a CFDictionary with the keys below. */
#define WYRM_MAC_LEVELS_SELECTOR 0x776C766Cu /* 'wlvl' */
#define WYRM_MAC_KEY_APP    "app"    /* linear gain, number */
#define WYRM_MAC_KEY_AUX    "aux"    /* linear gain, number */
#define WYRM_MAC_KEY_BRIDGE "bridge" /* pid whose audio takes the aux gain */

#endif
