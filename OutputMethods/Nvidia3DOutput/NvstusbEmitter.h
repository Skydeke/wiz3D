/*
 * NvstusbEmitter.h -- direct shutter-glasses drive for wiz3D's Nvidia3DOutput.
 *
 * The DLL runs under Wine/Proton on Linux.  It cannot use the native libusb
 * path (the host helper owns the USB emitter), so instead it talks to the
 * helper `nvstusb-host` through a shared-memory ring: the DLL is the producer
 * of eye-swap commands, the helper fires the shutter packet.  There are no
 * per-frame sockets -- the only per-frame cost is one atomic ring push plus a
 * non-blocking one-byte datagram used purely to wake the helper.
 *
 * The producer side here mirrors nvstusb-host/src/shm.rs exactly.
 */

#pragma once

#include <winsock2.h>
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
  // (a dropped pulse re-syncs next frame), exactly like the old UDP path.
  void Init();

  // Producer-side push of one eye-swap command.  Never blocks, returns false
  // if the region is unavailable or the ring is full.
  bool EnqueueSwap(bool bRight);

  // Reads the display clock the host helper publishes into the header
  // (CLOCK_MONOTONIC us of the most recent kernel-confirmed vblank plus the
  // measured period).  Returns false while the helper has no anchor yet.
  bool ReadDisplayClock(std::uint64_t* vblank_us, std::uint32_t* period_us) const;

  // Sleeps until shortly before the next display boundary (at least
  // `submit_lead_us` away) and returns the wake deadline it used, in us.
  // Consecutive calls are always spaced one period apart -- anchored to the
  // host's CLOCK_MONOTONIC vblank grid while its samples look sane, and by
  // pure local cadence otherwise -- so two eye-presents can never coalesce
  // into the same refresh slot.  Returns 0 = unpaced (no anchor yet: caller
  // proceeds immediately).  Calling this before EVERY eye-Present spaces the
  // two presents of a stereo pair onto consecutive boundaries, so the screen
  // shows one eye per refresh slot even when the underlying Present would not
  // block (SyncInterval=0) -- the prerequisite for the helper's strict
  // alternator to match content.
  std::uint64_t PaceToNextBoundary(std::uint64_t submit_lead_us);

  // Config the helper picks up on its next poll.  Rate is Hz (default 120),
  // alarm_delay_us 0 = leave the helper/firmware default.
  void SetRate(float hz);
  void SetAlarmDelayUs(std::uint32_t us);

  // Whether the helper reports the emitter ready (diagnostics).
  bool IsReady() const;

  void Shutdown();

  // QueryPerformanceCounter converted to microseconds (our local timing
  // domain; see PaceToNextBoundary for how it relates to the host's).
  static std::uint64_t QueryMonotonicUs();

 private:
  std::atomic<std::uint32_t>* At(std::uintptr_t off) const;
  bool MapRegion();
  void Wake();

  HANDLE m_hFile;
  HANDLE m_hMapping;
  LPBYTE m_base;             // mapped region base
  CRITICAL_SECTION m_lock;   // guards the producer side (multi-thread-safe enqueue)
  std::uint32_t m_cap;       // ring capacity (power of two)
  std::uint32_t m_mask;

  // Wake datagram socket.
  SOCKET m_wake;
  sockaddr_in m_wakeAddr;
  bool m_wsInit;

  // Pacing state (used only from the game's present thread): the last wake
  // deadline handed out by PaceToNextBoundary, kept so the function can
  // preserve an exact one-period-apart cadence by itself whenever the
  // helper's display-clock sample is unusable (epoch mismatch, wedged
  // helper, ...).  Phase may drift until the next usable sample, but
  // coalescing becomes impossible.
  std::uint64_t m_lastDeadlineUs;
  bool m_hasLastDeadline;
};

}  // namespace Nvstusb