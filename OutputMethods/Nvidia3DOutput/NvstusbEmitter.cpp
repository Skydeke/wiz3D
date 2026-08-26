/*
 * NvstusbEmitter.cpp -- producer side of the shared-memory emitter link.
 *
 * Mirrors nvstusb-host/src/shm.rs.  The host helper `nvstusb-host` owns the
 * USB emitter; this DLL is the single producer of eye-swap commands and sends
 * a fire-and-forget one-byte UDP datagram to wake it.  There is no per-frame
 * request/response and no per-frame block -- just the atomic ring push.
 */

#include "stdafx.h"
#include "NvstusbEmitter.h"

#include <cstring>

namespace Nvstusb {

namespace {
// Default shared-memory path as seen from inside Wine (Z:\ is the host root,
// so Z:\tmp\... = /tmp/...).  Overridable with the NVSTUSB_SHM env var (e.g.
// when Wine's drive layout differs).
const char* kDefaultShmPath = "Z:\\tmp\\nvstusb.shm";
const char kHostLoopback[] = "127.0.0.1";
}  // namespace

Emitter::Emitter()
    : m_hFile(INVALID_HANDLE_VALUE),
      m_hMapping(NULL),
      m_base(NULL),
      m_cap(0),
      m_mask(0),
      m_wake(INVALID_SOCKET),
      m_wsInit(false),
      m_lastDeadlineUs(0),
      m_hasLastDeadline(false) {
  InitializeCriticalSection(&m_lock);
  std::memset(&m_wakeAddr, 0, sizeof(m_wakeAddr));
}

Emitter::~Emitter() {
  Shutdown();
  DeleteCriticalSection(&m_lock);
}

std::atomic<std::uint32_t>* Emitter::At(std::uintptr_t off) const {
  // The mapped base is page-aligned; all header offsets are 4-byte aligned,
  // so the reinterpret to std::atomic<uint32_t>* is properly aligned.
  return reinterpret_cast<std::atomic<std::uint32_t>*>(m_base + off);
}

void Emitter::Init() {
  if (!m_wsInit) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
      m_wsInit = true;
    }
  }

  MapRegion();
  if (!m_base) {
    // No region: nothing else to do until the helper (or a later Init) creates
    // it.  EnqueueSwap will keep returning false, which is safe.
    return;
  }

  // Publish the config the helper reads on its next poll.
  SetRate(120.0f);
  SetAlarmDelayUs(0);

  // Advertise that this build contains the display-clock pacing hooks, so
  // the helper can verify at runtime that it is talking to a current DLL
  // (a stale DLL shows up as coalesced swap pairs at every frame rate).
  At(NVSTUSB_SHM_OFF_FLAGS)
      ->fetch_or(NVSTUSB_SHM_FLAG_DLL_PACING, std::memory_order_relaxed);

  // Wake socket -- a single non-blocking datagram per enqueue.  Sendto never
  // blocks here even if the helper is down (UDP, no receiver = dropped).
  if (m_wake == INVALID_SOCKET) {
    m_wake = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_wake != INVALID_SOCKET) {
      u_long one = 1;
      ioctlsocket(m_wake, FIONBIO, &one);  // never block on the wake path
      m_wakeAddr.sin_family = AF_INET;
      m_wakeAddr.sin_port = htons(NVSTUSB_HOST_DEFAULT_PORT);
      m_wakeAddr.sin_addr.s_addr = inet_addr(kHostLoopback);
    }
  }
}

bool Emitter::MapRegion() {
  if (m_base) {
    return true;
  }

  char path[MAX_PATH];
  DWORD n = GetEnvironmentVariableA("NVSTUSB_SHM", path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    strncpy_s(path, MAX_PATH, kDefaultShmPath, _TRUNCATE);
  }

  m_hFile = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
  if (m_hFile == INVALID_HANDLE_VALUE) {
    return false;
  }

  LARGE_INTEGER size;
  size.QuadPart = NVSTUSB_SHM_FILE_SIZE;
  SetFilePointerEx(m_hFile, size, NULL, FILE_BEGIN);
  SetEndOfFile(m_hFile);

  m_hMapping = CreateFileMappingA(m_hFile, NULL, PAGE_READWRITE, 0, 0, NULL);
  if (m_hMapping == NULL) {
    return false;
  }
  m_base = (LPBYTE)MapViewOfFile(m_hMapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
  if (!m_base) {
    return false;
  }

  // Fresh or foreign region? (Re)stamp it, otherwise keep whatever the helper
  // already wrote (including any in-flight ring state).
  if (At(NVSTUSB_SHM_OFF_MAGIC)->load(std::memory_order_relaxed) != NVSTUSB_SHM_MAGIC) {
    At(NVSTUSB_SHM_OFF_MAGIC)->store(NVSTUSB_SHM_MAGIC, std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_VERSION)->store(NVSTUSB_SHM_VERSION, std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_CAP)->store(NVSTUSB_SHM_RING_CAP, std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_HEAD)->store(0, std::memory_order_release);
    At(NVSTUSB_SHM_OFF_TAIL)->store(0, std::memory_order_release);
  }

  m_cap = At(NVSTUSB_SHM_OFF_CAP)->load(std::memory_order_relaxed);
  m_mask = (m_cap == 0) ? 0 : (m_cap - 1);
  return m_cap != 0;
}

bool Emitter::EnqueueSwap(bool bRight) {
  if (!m_base || m_cap == 0) {
    return false;
  }

  EnterCriticalSection(&m_lock);
  std::uint32_t head = At(NVSTUSB_SHM_OFF_HEAD)->load(std::memory_order_relaxed);
  std::uint32_t tail = At(NVSTUSB_SHM_OFF_TAIL)->load(std::memory_order_acquire);
  if (head - tail >= m_cap) {
    // Ring full: drop the pulse (the next frame re-syncs the glasses).
    LeaveCriticalSection(&m_lock);
    return false;
  }

  std::uint32_t idx = head & m_mask;
  std::uint32_t seq = head + 1;
  NVSTUSB_RING_SLOT* slot =
      reinterpret_cast<NVSTUSB_RING_SLOT*>(m_base + NVSTUSB_SHM_HDR_SIZE) + idx;
  // Plain stores; the Release store of HEAD publishes them to the helper's
  // Acquire load, exactly as in nvstusb-host/src/shm.rs.
  slot->seq = seq;
  slot->eye = bRight ? NVSTUSB_SHM_EYE_RIGHT : NVSTUSB_SHM_EYE_LEFT;
  slot->pad[0] = slot->pad[1] = slot->pad[2] = 0;
  At(NVSTUSB_SHM_OFF_HEAD)->store(seq, std::memory_order_release);
  LeaveCriticalSection(&m_lock);

  Wake();
  return true;
}

std::uint64_t Emitter::QueryMonotonicUs() {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return static_cast<std::uint64_t>((t.QuadPart * 1000000LL) / f.QuadPart);
}

bool Emitter::ReadDisplayClock(std::uint64_t* vblank_us,
                               std::uint32_t* period_us) const {
  if (!m_base) { return false; }
  // Tearing-safe read: the helper updates lo/hi/period with relaxed stores,
  // so re-read hi until it is stable across the sample.
  for (int tries = 0; tries < 4; ++tries) {
    std::uint32_t hi1 = At(NVSTUSB_SHM_OFF_VBLANK_HI)->load(std::memory_order_relaxed);
    std::uint32_t lo = At(NVSTUSB_SHM_OFF_VBLANK_LO)->load(std::memory_order_relaxed);
    std::uint32_t per = At(NVSTUSB_SHM_OFF_PERIOD_US)->load(std::memory_order_relaxed);
    std::uint32_t hi2 = At(NVSTUSB_SHM_OFF_VBLANK_HI)->load(std::memory_order_relaxed);
    if (hi1 == hi2 && per != 0) {
      *vblank_us = (static_cast<std::uint64_t>(hi1) << 32) | lo;
      *period_us = per;
      return true;
    }
  }
  return false;
}

std::uint64_t Emitter::PaceToNextBoundary(std::uint64_t submit_lead_us) {
  std::uint64_t vb = 0;
  std::uint32_t per = 0;
  if (!ReadDisplayClock(&vb, &per)) {
    // No anchor (helper not running / DRM anchor not up yet): pacing is a
    // no-op and presents behave exactly as before this feature existed.
    m_hasLastDeadline = false;
    return 0;
  }

  const std::uint64_t now = QueryMonotonicUs();
  std::uint64_t deadline;

  // Wine backs QueryPerformanceCounter with CLOCK_MONOTONIC, the same clock
  // the helper's timestamps use, so the domains are directly comparable.
  // Guard anyway against a stale or future-dated sample (helper wedged,
  // exotic epoch difference): then keep pacing purely locally by stepping
  // the previous deadline one period forward.  That still guarantees the
  // exact one-period-apart cadence -- consecutive calls can never coalesce
  // into the same refresh slot -- even while the absolute grid phase is
  // unknown; the next usable sample re-anchors us to the real boundaries.
  const std::int64_t elapsed =
      static_cast<std::int64_t>(now) - static_cast<std::int64_t>(vb);
  if (elapsed > -static_cast<std::int64_t>(per) &&
      elapsed < 4 * static_cast<std::int64_t>(per)) {
    // Fresh sample: first boundary at least submit_lead_us ahead.  (vb
    // itself already happened; j counts boundaries after it.)
    const std::uint64_t j =
        (static_cast<std::uint64_t>(elapsed) + submit_lead_us) / per + 1;
    deadline = vb + j * per - submit_lead_us;
    m_hasLastDeadline = true;
  } else if (m_hasLastDeadline &&
             static_cast<std::int64_t>(m_lastDeadlineUs) >
                 static_cast<std::int64_t>(now) - static_cast<std::int64_t>(per)) {
    // Unusable sample but our own cadence is alive (the previous deadline is
    // still pending, or fired less than one period ago -- the usual shape of
    // two eye-presents back to back).  Step it one full period forward so
    // consecutive presents stay exactly per apart.
    deadline = m_lastDeadlineUs + per;
  } else {
    // First call without any usable history, or we genuinely fell behind
    // after a stall (the stall itself provided the separation): pace from
    // now so the NEXT call is still spaced one full period out.
    deadline = now + submit_lead_us;
  }
  m_lastDeadlineUs = deadline;

  // Hybrid sleep until `deadline`: coarse Sleep(2) while far out, fine ~1 ms
  // select() naps, spin only over the last millisecond.  (select() keeps this
  // free of a winmm/timeBeginPeriod dependency; ws2_32 is already linked.)
  for (;;) {
    const std::int64_t remaining = static_cast<std::int64_t>(deadline) -
                                   static_cast<std::int64_t>(QueryMonotonicUs());
    if (remaining <= 0) {
      break;
    }
    if (remaining > 6000) {
      Sleep(2);
    } else if (remaining > 1500) {
      fd_set nul;
      FD_ZERO(&nul);
      timeval tv = {0, 900};  // 900 us
      select(0, NULL, NULL, &nul, &tv);
    } else {
      SwitchToThread();
    }
  }

  return deadline;
}

void Emitter::SetRate(float hz) {
  if (!m_base) {
    return;
  }
  std::uint32_t bits;
  std::memcpy(&bits, &hz, 4);
  At(NVSTUSB_SHM_OFF_RATE_HZ)->store(bits, std::memory_order_relaxed);
}

void Emitter::SetAlarmDelayUs(std::uint32_t us) {
  if (!m_base) {
    return;
  }
  At(NVSTUSB_SHM_OFF_ALARM_DELAY)->store(us, std::memory_order_relaxed);
}

bool Emitter::IsReady() const {
  if (!m_base) {
    return false;
  }
  return At(NVSTUSB_SHM_OFF_STATUS)->load(std::memory_order_relaxed) ==
         NVSTUSB_SHM_STATUS_READY;
}

void Emitter::Wake() {
  if (m_wake == INVALID_SOCKET) {
    return;
  }
  const char c = 'W';
  sendto(m_wake, &c, 1, 0, reinterpret_cast<const sockaddr*>(&m_wakeAddr),
         sizeof(m_wakeAddr));
}

void Emitter::Shutdown() {
  if (m_wake != INVALID_SOCKET) {
    closesocket(m_wake);
    m_wake = INVALID_SOCKET;
  }
  if (m_base) {
    UnmapViewOfFile(m_base);
    m_base = NULL;
  }
  if (m_hMapping) {
    CloseHandle(m_hMapping);
    m_hMapping = NULL;
  }
  if (m_hFile != INVALID_HANDLE_VALUE) {
    CloseHandle(m_hFile);
    m_hFile = INVALID_HANDLE_VALUE;
  }
  if (m_wsInit) {
    WSACleanup();
    m_wsInit = false;
  }
  m_cap = 0;
  m_mask = 0;
}

}  // namespace Nvstusb