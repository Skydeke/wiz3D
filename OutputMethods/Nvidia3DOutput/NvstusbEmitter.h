/*
 * NvstusbEmitter.h -- direct shutter-glasses drive for wiz3D's Nvidia3DOutput.
 *
 * The DLL runs under Wine/Proton on Linux.  It cannot use the native libusb
 * path (the host helper owns the USB emitter), so instead it talks to the
 * helper `nvstereo3d` through a shared-memory ring: the DLL is the
 * producer of eye-swap commands, the helper fires the shutter packet.  The
 * only per-frame cost is one atomic ring push.
 *
 * The producer side here mirrors nvstereo3d/src/shm.rs exactly.
 */

#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

#include "shm.h"

namespace Nvstusb {

class Emitter {
 public:
  Emitter();
  ~Emitter();

  // Opens/creates the shared region, initialises the header if it is fresh,
  // and publishes the requested config (rate + alarm delay).  Safe to call
  // even if the host helper is not running yet: the DLL just keeps enqueueing
  // (a dropped pulse re-syncs next frame).
  void Init();

  // Producer-side push of one eye-swap command.  Never blocks, returns false
  // if the region is unavailable or the ring is full.
  bool EnqueueSwap(bool bRight);

  // Config the helper picks up on its next poll.  Rate is Hz (default 120),
  // alarm_delay_us 0 = leave the helper/firmware default.
  void SetRate(float hz);
  void SetAlarmDelayUs(std::uint32_t us);

  // Publishes the target DRM connector the game window is on (e.g. "DP-2") or,
  // when the DLL can only identify the monitor by its EDID, the VENDOR_PRODUCT
  // base (e.g. "SAM_707A").  The helper re-anchors its vblank clock and reloads
  // the nvtimings profile when this changes, so moving the window across heads
  // re-aligns the shutter.  Empty string disables the signal.
  void SetConnectorName(const char* name);

  // Whether the helper reports the emitter ready (diagnostics).
  bool IsReady() const;

  // Reads the host -> DLL "swap eyes" control bit (FLAG_INVERT_EYES in the
  // header flags).  When the host needs a polarity fix it sets this instead of
  // shifting the shutter phase; the DLL should satisfy it by swapping the
  // left/right eye it renders AND reports (see Nvidia3DOutput::Output), so the
  // glasses keep shuttering at their natural cadence (no longer dark period).
  // A relaxed read every present is free (same shared page the ring lives on).
  bool ShouldInvertEyes() const;

  void Shutdown();

  // Host CLOCK_MONOTONIC microseconds.  Under Wine/Proton QueryPerformanceCounter
  // reads the host clock directly, so this shares a timebase with the host
  // helper's DRM vblank timestamps -- the property that lets the helper pin each
  // eye to the exact scanout boundary.  Computed via the reported frequency, not
  // a hardcoded divisor (Wine's QPC is 10 MHz today; that is not guaranteed).
  static std::uint64_t NowClockMonotonicUs();

 private:
  std::atomic<std::uint32_t>* At(std::uintptr_t off) const;
  bool MapRegion();

  HANDLE m_hFile;
  HANDLE m_hMapping;
  LPBYTE m_base;             // mapped region base
  CRITICAL_SECTION m_lock;   // guards the producer side (multi-thread-safe enqueue)
  std::uint32_t m_cap;       // ring capacity (power of two)
  std::uint32_t m_mask;
  std::uint32_t m_version;   // negotiated wire version (1 = legacy, 2 = stamped)
  std::uint32_t m_stride;    // slot stride currently in use (8 or 16 bytes)
};

}  // namespace Nvstusb