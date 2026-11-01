/*
 * shm.h -- binary contract between wiz3D's Nvidia3DOutput.dll and the Linux
 * host helper `nvstusb-host`.
 *
 * The DLL (running under Wine/Proton) maps a backing file that the host helper
 * also maps.  The DLL is the single producer of eye-swap commands into a
 * lock-free ring; the helper owns the USB IR emitter and consumes the ring,
 * firing the shutter packet each present (the ring is the source of truth).
 *
 * WIRE VERSIONS
 * -------------
 * The header's VERSION field negotiates the slot layout:
 *
 *   1 = legacy 8-byte slots ({seq, eye, pad}) -- no timestamp.  This host
 *       still reads version-1 regions and falls back to its FIFO+hold
 *       scheduling (the game's eye without a display slot).  An old DLL
 *       that only knows this version keeps working unchanged.
 *   2 = 16-byte stamped slots ({seq, eye, flags, pad, t_us}).  This producer
 *       bumps a region from 1 to 2 (and sets NVSTUSB_SHM_FLAG_SLOT_TIME_US)
 *       when it starts stamping, resetting the ring so no legacy slot is ever
 *       misread as a stamped one.  `t_us` is the CLOCK_MONOTONIC microsecond
 *       submit time of the present, the same timebase the host's DRM vblank
 *       timestamps use, so the host can pin each eye to the exact display
 *       boundary its present scans out on -- eliminating every phase lottery.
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
#define NVSTUSB_SHM_VERSION     1u  /* legacy 8-byte slots (no timestamp) */
#define NVSTUSB_SHM_VERSION_STAMPED 2u  /* 16-byte stamped slots */
#define NVSTUSB_SHM_RING_CAP    1024u        /* power of two */
#define NVSTUSB_SHM_SLOT_SIZE   8u
#define NVSTUSB_SHM_SLOT_SIZE_STAMPED 16u    /* == sizeof(NVSTUSB_RING_SLOT) */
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
/* Display-clock publication (helper -> shared region), retained for layout
 * stability with the host helper: the CLOCK_MONOTONIC microsecond timestamp
 * of the most recent kernel-confirmed vblank (split into low/high halves so
 * both sides can use 32-bit atomics) plus the measured period in
 * microseconds.  All zero = the helper has no anchor yet.  The current DLL
 * does not consume these fields (the pacing hooks that did have been
 * removed); they are kept only so the shared-memory layout stays in sync
 * with nvstusb-host. */
#define NVSTUSB_SHM_OFF_VBLANK_LO   40u
#define NVSTUSB_SHM_OFF_VBLANK_HI   44u
#define NVSTUSB_SHM_OFF_PERIOD_US   48u
/* Window owner -> helper target display (the header's spare bytes, 52..=63).
 * A fixed 12-byte, null-terminated ASCII name of the DRM connector (DP-2,
 * HDMI-A-1, ...) the game window is actually on, written by whoever owns the
 * window whenever it changes heads (the nvstereo-calibrate demo via winit's
 * current_monitor().name(), or this DLL via the target monitor's EDID).  The
 * helper re-anchors its vblank clock to this connector when the value changes.
 * Empty = no signal.  Mirrors OFF_CONNECTOR / CONNECTOR_LEN in shm.rs. */
#define NVSTUSB_SHM_OFF_CONNECTOR  52u
#define NVSTUSB_SHM_CONNECTOR_LEN  12u

/* Emitter state reported by the helper (helper -> DLL). */
#define NVSTUSB_SHM_STATUS_NONE    0u
#define NVSTUSB_SHM_STATUS_OPENING 1u
#define NVSTUSB_SHM_STATUS_READY   2u
#define NVSTUSB_SHM_STATUS_ERROR   3u
#define NVSTUSB_SHM_STATUS_CLOSED  4u

/* flags bits (both directions on the same field; producer ORs its own). */
#define NVSTUSB_SHM_FLAG_FIRMWARE_LOADED (1u << 0)
#define NVSTUSB_SHM_FLAG_EMITTER_PRESENT (1u << 1)
/* Set by the producer when every version-2 slot carries a real t_us.  The
 * host only switches to phase-pinned scheduling when this bit is present on a
 * version-2 region; a legacy producer (version 1 / no bit) gets the FIFO+hold
 * fallback. */
#define NVSTUSB_SHM_FLAG_SLOT_TIME_US   (1u << 2)
/* Host -> DLL control bit: "swap the left/right eye you render AND report to
 * the ring".  The host sets it (e.g. the emitter 3D button in phase-pinned
 * mode) when a polarity fix is needed.  The DLL must satisfy this WITHOUT
 * shifting the glasses' shutter phase -- it inverts its own rendering, so the
 * glasses keep shuttering at their natural cadence and there is no longer
 * dark/black period (the old host-side fix re-pinned the schedule by one
 * period, holding one eye for the extra slot -- visibly uncomfortable).  The
 * DLL polls this bit on every present and applies the swap in `Output()`. */
#define NVSTUSB_SHM_FLAG_INVERT_EYES    (1u << 3)

/* Eye index in a ring slot (DLL -> helper). */
#define NVSTUSB_SHM_EYE_LEFT  0u
#define NVSTUSB_SHM_EYE_RIGHT 1u

/* One ring slot.  Must match RingSlot in nvstusb-host/src/shm.rs.
 *
 * Version 2 (16-byte stamped) layout -- the `eye` byte sits at offset 4, the
 * same offset the legacy 8-byte slot used, so a strided reader can share the
 * raw-byte path.  `t_us` (at offset 8, 8-byte aligned: every 16-byte slot
 * index keeps the page-aligned base offset aligned) is the producer's
 * CLOCK_MONOTONIC microsecond submit time of the present.
 *
 * Version 1 (8-byte) is the same struct WITHOUT `flags`/`pad[2]`/`t_us` (the
 * legacy producer writes {seq(4), eye(1), pad(3)}), chosen via the header
 * version -- never by reading fields a producer did not write. */
typedef struct NVSTUSB_RING_SLOT {
  uint32_t seq;   /* producer sequence (diagnostics) */
  uint8_t  eye;   /* NVSTUSB_SHM_EYE_LEFT / NVSTUSB_SHM_EYE_RIGHT */
  uint8_t  flags; /* reserved, 0 */
  uint8_t  pad[2];
  uint64_t t_us;  /* CLOCK_MONOTONIC us submit time (version-2 regions only) */
} NVSTUSB_RING_SLOT;

#if defined(__cplusplus)
static_assert(sizeof(NVSTUSB_RING_SLOT) == NVSTUSB_SHM_SLOT_SIZE_STAMPED,
              "NVSTUSB_RING_SLOT must stay a 16-byte slot");
static_assert(sizeof(NVSTUSB_RING_SLOT) == 16u,
              "NVSTUSB_RING_SLOT must stay a 16-byte slot");
#endif

#ifdef __cplusplus
}
#endif

#endif /* WIZ3D_NVSTUSB_SHM_H */