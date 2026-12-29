/*
 * NvstusbEmitter.cpp -- producer side of the shared-memory emitter link.
 *
 * Mirrors nvstereo3d/src/shm.rs.  The host helper `nvstereo3d` owns the
 * USB emitter; this DLL is the single producer of eye-swap commands.  There is
 * no per-frame request/response and no per-frame block -- just the atomic ring
 * push.
 */

#include "NvstusbEmitter.h"

#include <cstring>

namespace Nvstusb {

namespace {
// Default shared-memory path as seen from inside Wine (Z:\ is the host root,
// so Z:\tmp\... = /tmp/...).  Overridable with the NVSTUSB_SHM env var (e.g.
// when Wine's drive layout differs).
const char* kDefaultShmPath = "Z:\\tmp\\nvstusb.shm";
}  // namespace

Emitter::Emitter()
    : m_hFile(INVALID_HANDLE_VALUE),
      m_hMapping(NULL),
      m_base(NULL),
      m_cap(0),
      m_mask(0),
      m_version(0),
      m_stride(NVSTUSB_SHM_SLOT_SIZE) {
  InitializeCriticalSection(&m_lock);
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

std::uint64_t Emitter::NowClockMonotonicUs() {
  LARGE_INTEGER freq, counter;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&counter);
  // Under Wine/Proton QPC reads the host CLOCK_MONOTONIC directly, so this
  // shares a timebase with the host helper's DRM vblank timestamps -- the
  // property the helper relies on to pin each eye to its scanout boundary.
  // Scale via the reported frequency so a host that does not run QPC at
  // 10 MHz still gets correct microseconds.
  return static_cast<std::uint64_t>(
      (counter.QuadPart * 1000000LL) / freq.QuadPart);
}

bool Emitter::GetDisplayVBlank(std::uint64_t& lastVblankUs,
                               std::uint32_t& periodUs) const {
  if (!m_base) {
    return false;
  }
  // HI/LO are separate 32-bit atomics.  Read LO, HI, LO and re-read once on a
  // torn pair; for a 60-120 Hz clock a single retry is ample.
  std::uint32_t lo1 = At(NVSTUSB_SHM_OFF_VBLANK_LO)->load(std::memory_order_relaxed);
  std::uint32_t hi = At(NVSTUSB_SHM_OFF_VBLANK_HI)->load(std::memory_order_relaxed);
  std::uint32_t lo2 = At(NVSTUSB_SHM_OFF_VBLANK_LO)->load(std::memory_order_relaxed);
  if (lo1 != lo2) {
    lo1 = lo2;
    hi = At(NVSTUSB_SHM_OFF_VBLANK_HI)->load(std::memory_order_relaxed);
  }
  periodUs = At(NVSTUSB_SHM_OFF_PERIOD_US)->load(std::memory_order_relaxed);
  lastVblankUs = (static_cast<std::uint64_t>(hi) << 32) | lo1;
  return lastVblankUs != 0 && periodUs != 0;
}

bool Emitter::WaitForDisplayVBlank() {
  std::uint64_t last = 0;
  std::uint32_t period = 0;
  if (!GetDisplayVBlank(last, period)) {
    return false;
  }

  const std::uint64_t now0 = NowClockMonotonicUs();
  // A clock mismatch or a dead helper would leave the anchor far in the past.
  // A *live* helper refreshes it every vblank, so anything older than a quarter
  // of a second is stale; reject it and let the caller fall back rather than
  // phase-lock to a clock that is no longer tracking the panel.
  if (now0 <= last || now0 - last > 250000ULL) {
    return false;
  }

  std::uint64_t next = last + period;
  if (next <= now0) {
    const std::uint64_t missed = (now0 - last) / period + 1;
    next = last + missed * period;
  }

  // Spin (yielding) until the boundary.  timeBeginPeriod is deliberately NOT
  // used here: this source is linked into projects that do not pull in winmm,
  // and Sleep(1) without it would overshoot by a whole timer quantum.
  const std::uint64_t budget = static_cast<std::uint64_t>(period) * 4;
  for (;;) {
    const std::uint64_t t = NowClockMonotonicUs();
    if (t >= next) {
      break;
    }
    if (t - now0 > budget) {
      break;  // clock hiccup; don't wedge the present path
    }
    Sleep(0);
  }
  return true;
}

void Emitter::Init() {
  MapRegion();
  if (!m_base) {
    // No region: nothing else to do until the helper (or a later Init) creates
    // it.  EnqueueSwap will keep returning false, which is safe.
    return;
  }

  // Publish the config the helper reads on its next poll.
  SetRate(120.0f);
  SetAlarmDelayUs(0);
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

  // Fresh or foreign region?  This DLL STAMPS -- every slot carries a real
  // CLOCK_MONOTONIC submit time -- so it always negotiates to version 2 (16-byte
  // slots) and advertises NVSTUSB_SHM_FLAG_SLOT_TIME_US.  That flag is exactly
  // the gate shm.rs's `stamped()` uses, so advertising it is what moves the host
  // helper out of the phase-blind FIFO fallback (which loses eye separation) and
  // into the phase-pinned stamped scheduler.
  std::uint32_t magic = At(NVSTUSB_SHM_OFF_MAGIC)->load(std::memory_order_relaxed);
  std::uint32_t version = At(NVSTUSB_SHM_OFF_VERSION)->load(std::memory_order_relaxed);
  if (magic != NVSTUSB_SHM_MAGIC) {
    // Brand-new backing file: lay down a stamped (version-2) region directly.
    At(NVSTUSB_SHM_OFF_MAGIC)->store(NVSTUSB_SHM_MAGIC, std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_VERSION)->store(NVSTUSB_SHM_VERSION_STAMPED,
                                       std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_CAP)->store(NVSTUSB_SHM_RING_CAP, std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_HEAD)->store(0, std::memory_order_release);
    At(NVSTUSB_SHM_OFF_TAIL)->store(0, std::memory_order_release);
  } else if (version == NVSTUSB_SHM_VERSION) {
    // A legacy (version-1) region from an older DLL or a prior helper run that
    // created it before we stamped: bump to version 2 and RESET the ring so no
    // legacy 8-byte slot is ever misread as a stamped 16-byte one (the contract
    // in shm.h).  Only on the 1->2 edge -- never on a re-Init over a region we
    // already stamped, which would clobber in-flight swaps.
    At(NVSTUSB_SHM_OFF_VERSION)->store(NVSTUSB_SHM_VERSION_STAMPED,
                                       std::memory_order_relaxed);
    At(NVSTUSB_SHM_OFF_HEAD)->store(0, std::memory_order_release);
    At(NVSTUSB_SHM_OFF_TAIL)->store(0, std::memory_order_release);
  }
  // Advertise that every version-2 slot this producer writes carries a real t_us.
  At(NVSTUSB_SHM_OFF_FLAGS)
      ->fetch_or(NVSTUSB_SHM_FLAG_SLOT_TIME_US, std::memory_order_relaxed);

  m_cap = At(NVSTUSB_SHM_OFF_CAP)->load(std::memory_order_relaxed);
  m_mask = (m_cap == 0) ? 0 : (m_cap - 1);
  // Negotiate the slot layout from the header: the stride the consumer
  // (nvstusb-host's `drain`) uses is keyed on the SAME gate as shm.rs's
  // `stamped()`, so mirror it here or every eye lands at the wrong offset.
  m_version = At(NVSTUSB_SHM_OFF_VERSION)->load(std::memory_order_relaxed);
  std::uint32_t flags = At(NVSTUSB_SHM_OFF_FLAGS)->load(std::memory_order_relaxed);
  m_stride =
      (m_version == NVSTUSB_SHM_VERSION_STAMPED &&
       (flags & NVSTUSB_SHM_FLAG_SLOT_TIME_US) != 0)
          ? NVSTUSB_SHM_SLOT_SIZE_STAMPED
          : NVSTUSB_SHM_SLOT_SIZE;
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
  // Byte address of this slot at the negotiated stride.  Advancing by the
  // header's stride (never blindly by sizeof(NVSTUSB_RING_SLOT)) is what keeps
  // the `eye` byte where the helper's strided `drain` reads it on this wire
  // version.  The mapping base is page-aligned and HDR_SIZE is a multiple of 8,
  // so every slot start is 8-aligned (odd 8-byte legacy slots sit 8 bytes off),
  // which is fine for the byte stores below.
  LPBYTE slot = m_base + NVSTUSB_SHM_HDR_SIZE + idx * m_stride;
  // Plain stores; the Release store of HEAD publishes them to the helper's
  // Acquire load, exactly as in nvstusb-host/src/shm.rs.
  if (m_stride == NVSTUSB_SHM_SLOT_SIZE_STAMPED) {
    NVSTUSB_RING_SLOT* s = reinterpret_cast<NVSTUSB_RING_SLOT*>(slot);
    s->seq = seq;
    s->eye = bRight ? NVSTUSB_SHM_EYE_RIGHT : NVSTUSB_SHM_EYE_LEFT;
    s->flags = 0;
    s->pad[0] = s->pad[1] = 0;
    s->t_us = NowClockMonotonicUs();
  } else {
    // Legacy 8-byte slot: {seq(4), eye(1), pad(3)}.
    *reinterpret_cast<std::uint32_t*>(slot) = seq;
    slot[4] = bRight ? NVSTUSB_SHM_EYE_RIGHT : NVSTUSB_SHM_EYE_LEFT;
    slot[5] = slot[6] = slot[7] = 0;
  }
  At(NVSTUSB_SHM_OFF_HEAD)->store(seq, std::memory_order_release);
  LeaveCriticalSection(&m_lock);

  return true;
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

void Emitter::SetConnectorName(const char* name) {
  if (!m_base) {
    return;
  }
  // The header's spare 12-byte field (offsets 52..=63).  Write the (possibly
  // truncated) null-terminated ASCII name with a release fence-on-read + plain
  // byte stores, exactly the mirror of shm.rs's set_connector_name/reader.  A
  // cleartext "" disables the signal.
  char* dst = reinterpret_cast<char*>(m_base + NVSTUSB_SHM_OFF_CONNECTOR);
  if (!name) {
    name = "";
  }
  std::size_t i = 0;
  std::size_t n = 0;
  while (name[n] != '\0') {
    ++n;  // source length
  }
  const std::size_t max_len = NVSTUSB_SHM_CONNECTOR_LEN - 1;
  std::size_t write = n < max_len ? n : max_len;
  for (i = 0; i < write; ++i) {
    dst[i] = name[i];  // plain stores
  }
  for (; i < NVSTUSB_SHM_CONNECTOR_LEN; ++i) {
    dst[i] = '\0';  // null-terminate + zero any stale trailing bytes
  }
  std::atomic_thread_fence(std::memory_order_release);
}

bool Emitter::IsReady() const {
  if (!m_base) {
    return false;
  }
  return At(NVSTUSB_SHM_OFF_STATUS)->load(std::memory_order_relaxed) ==
         NVSTUSB_SHM_STATUS_READY;
}

bool Emitter::ShouldInvertEyes() const {
  if (!m_base) {
    return false;
  }
  return (At(NVSTUSB_SHM_OFF_FLAGS)->load(std::memory_order_relaxed) &
          NVSTUSB_SHM_FLAG_INVERT_EYES) != 0;
}

void Emitter::Shutdown() {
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
  m_cap = 0;
  m_mask = 0;
}

}  // namespace Nvstusb