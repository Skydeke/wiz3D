/*
 * shm.h -- binary contract between wiz3D's Nvidia3DOutput.dll and the Linux
 * host helper `nvstusb-host`.
 *
 * The DLL (running under Wine/Proton) maps a backing file that the host helper
 * also maps.  The DLL is the single producer of eye-swap commands into a
 * lock-free ring; the helper owns the USB IR emitter and consumes the ring,
 * firing the shutter packet each present.  A non-blocking one-byte UDP
 * datagram wakes the helper (the ring is the source of truth, so a dropped
 * wake is harmless).
 *
 * THIS FILE MUST STAY IN SYNC with nvstusb-host/src/shm.rs.  Every field is a
 * fixed-width integer and there are no pointers, so the layout is identical
 * for Win32, x64 and the x86_64 helper.
 */

#ifndef WIZ3D_NVSTUSB_SHM_H
#define WIZ3D_NVSTUSB_SHM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVSTUSB_SHM_MAGIC       0x4E565346u  /* "NVSF" */
#define NVSTUSB_SHM_VERSION     1u
#define NVSTUSB_SHM_RING_CAP    1024u        /* power of two */
#define NVSTUSB_SHM_SLOT_SIZE   8u
#define NVSTUSB_SHM_FILE_SIZE   65536u
#define NVSTUSB_SHM_HDR_SIZE    64u

/* Header field offsets (byte). */
#define NVSTUSB_SHM_OFF_MAGIC       0u
#define NVSTUSB_SHM_OFF_VERSION     4u
#define NVSTUSB_SHM_OFF_CAP         8u
#define NVSTUSB_SHM_OFF_HEAD        12u
#define NVSTUSB_SHM_OFF_TAIL        16u
#define NVSTUSB_SHM_OFF_STATUS      20u
#define NVSTUSB_SHM_OFF_SEQ         24u
#define NVSTUSB_SHM_OFF_RATE_HZ     28u  /* f32 bit pattern */
#define NVSTUSB_SHM_OFF_ALARM_DELAY 32u
#define NVSTUSB_SHM_OFF_FLAGS       36u
/* Display-clock publication (helper -> DLL), additive and optional: the
 * CLOCK_MONOTONIC microsecond timestamp of the most recent kernel-confirmed
 * vblank (split into low/high halves so both sides can use 32-bit atomics)
 * plus the measured period in microseconds.  All zero = the helper has no
 * anchor yet.  Used by Emitter::PaceToNextBoundary to place each eye-Present
 * on a display boundary; see NvstusbEmitter.cpp for the clock-domain notes.
 */
#define NVSTUSB_SHM_OFF_VBLANK_LO   40u
#define NVSTUSB_SHM_OFF_VBLANK_HI   44u
#define NVSTUSB_SHM_OFF_PERIOD_US   48u

/* Emitter state reported by the helper (helper -> DLL). */
#define NVSTUSB_SHM_STATUS_NONE    0u
#define NVSTUSB_SHM_STATUS_OPENING 1u
#define NVSTUSB_SHM_STATUS_READY   2u
#define NVSTUSB_SHM_STATUS_ERROR   3u
#define NVSTUSB_SHM_STATUS_CLOSED  4u

/* flags bits (helper -> DLL). */
#define NVSTUSB_SHM_FLAG_FIRMWARE_LOADED (1u << 0)
#define NVSTUSB_SHM_FLAG_EMITTER_PRESENT (1u << 1)
/* Set BY THE DLL (helper -> ... well, DLL -> helper direction): this build
 * contains the display-clock pacing hooks (Emitter::PaceToNextBoundary +
 * OutputMethod::BeforePresent).  The helper prints whether the connected DLL
 * is pacing-capable, which instantly exposes stale-DLL-not-rebuilt situations
 * (symptom: swaps keep arriving coalesced in pairs at every frame rate). */
#define NVSTUSB_SHM_FLAG_DLL_PACING   (1u << 2)

/* Eye index in a ring slot (DLL -> helper). */
#define NVSTUSB_SHM_EYE_LEFT  0u
#define NVSTUSB_SHM_EYE_RIGHT 1u

/* One ring slot (must match RingSlot in nvstusb-host/src/shm.rs). */
typedef struct NVSTUSB_RING_SLOT {
  uint32_t seq; /* producer sequence (diagnostics) */
  uint8_t  eye; /* NVSTUSB_SHM_EYE_LEFT / NVSTUSB_SHM_EYE_RIGHT */
  uint8_t  pad[3];
} NVSTUSB_RING_SLOT;

/* Default wake UDP port on the host helper. */
#define NVSTUSB_HOST_DEFAULT_PORT 8777u

#ifdef __cplusplus
}
#endif

#endif /* WIZ3D_NVSTUSB_SHM_H */