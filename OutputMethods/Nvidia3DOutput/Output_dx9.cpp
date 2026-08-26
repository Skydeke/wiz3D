/* IZ3D_FILE: $Id$
 *
 * Project : iZ3D Stereo Driver
 * Copyright (C) iZ3D Inc. 2002 - 2010
 */

#include "stdafx.h"
#include "Output_dx9.h"
#include "S3DWrapper9/BaseSwapChain.h"

using namespace DX9Output;

#ifdef _MANAGED
#pragma managed(push, off)
#endif

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call,
                      LPVOID lpReserved) {
  switch (ul_reason_for_call) {
  case DLL_PROCESS_ATTACH:
  case DLL_THREAD_ATTACH:
  case DLL_THREAD_DETACH:
  case DLL_PROCESS_DETACH:
    break;
  }

  return TRUE;
}

#ifdef _MANAGED
#pragma managed(pop)
#endif

OUTPUT_API void *CALLBACK CreateOutputDX9(DWORD mode, DWORD spanMode) {
  return new Nvidia3DOutput(mode, spanMode);
}

OUTPUT_API DWORD CALLBACK GetOutputCaps() {
  return odShutterMode | odShutterModeSimpleOnly;
}

OUTPUT_API void CALLBACK GetOutputName(char *name, DWORD size) {
  strcpy_s(name, size, "NVIDIA 3D Vision");
}

OUTPUT_API BOOL CALLBACK EnumOutputModes(DWORD num, char *name, DWORD size) {
  switch (num) {
  case 0:
    strcpy_s(name, size, "Default");
    return TRUE;

  case 1:
    strcpy_s(name, size, "Swapped eyes");
    return TRUE;

  default:
    return FALSE;
  }
}

Nvidia3DOutput::Nvidia3DOutput(DWORD mode, DWORD spanMode)
    : OutputMethod(mode, spanMode), m_bSwapEyes(false), m_lastPairQpc(),
      m_qpf(0) {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  m_qpf = f.QuadPart;
  m_OutputMode &= 1;
  m_bSwapEyes = (m_OutputMode == 1);
  /*
   * Drive the NVIDIA 3D Vision emitter directly (well, through the Linux
   * host helper `nvstusb-host`, which owns the USB device) using a
   * shared-memory ring.  The DLL runs under Wine/Proton, so it cannot libusb
   * itself; instead each present pushes the eye being shown into the ring and
   * the helper fires the shutter packet.  There are no per-frame sockets --
   * just an atomic ring push plus a fire-and-forget one-byte datagram wake.
   *
   * There is no NvAPI_Stereo_SetActiveEye handoff: under Wine/Proton there is
   * no real NVIDIA 3D Vision driver to hand off to (nvapi64.dll beside the
   * game is wiz3D's NvApiProxy spoof for the NvDirectMode capture path, not
   * this output).
   */
  m_emitter.Init();
}

Nvidia3DOutput::~Nvidia3DOutput() { m_emitter.Shutdown(); }

/*
 * Frame-sequential shutter needs the display to refresh twice per game
 * frame (one Present per eye, see SHUTTER_MODE_SIMPLE in BaseSwapChain).
 * Without a 2x refresh rate the game's Present rate halves, and games
 * whose internal clock scales with frame rate (e.g. Batman: Arkham
 * Asylum) run at half speed. Ask for the 3D Vision standard 120 Hz so
 * the game still presents at 60 fps. GetShutterRefreshRate() falls back
 * to the highest rate the display actually supports.
 */
int Nvidia3DOutput::GetPreferredRefreshRate() const { return 120; }

/*
 * Frame-sequential shutter needs every eye-Present to land on its own
 * refresh boundary.  Games commonly create their swap chain with
 * PresentationInterval == IMMEDIATE (vsync off), which lets both eye-presents
 * of a stereo pair complete back-to-back mid-slot: the compositor then latches
 * whichever eye arrives last and the L/R cadence on screen dissolves into
 * coalesced pairs (visible in the helper log as "bursty-swaps N x>=2").
 *
 * Forcing INTERVAL_ONE makes each Present block to the next vblank -- the
 * same mechanism the standalone nvstereo3d demo uses ("forcing vsync",
 * 120.00 Hz locked, ~150 us jitter through the compositor) -- so the two eyes
 * of a pair occupy consecutive slots deterministically.  Combined with the
 * eye-repeat loop in CBaseSwapChain::PresentData (SHUTTER_MODE_SIMPLE), every
 * refresh slot carries alternating eye content even when the engine renders
 * slower than half the refresh rate, which is exactly the fill-in work the
 * NVIDIA 3D Vision driver used to do in-kernel.
 */
void Nvidia3DOutput::ModifyPresentParameters(IDirect3D9* /*pd3d*/, UINT /*nAdapter*/,
                                             D3DPRESENT_PARAMETERS* pPresentationParameters) {
  // Diagnostic kill-switch (set WIZ3D_NO_VSYNC_FORCE=1 in the environment):
  // leave the game's own present interval alone.  Isolates forced-vsync
  // interactions (DONOTWAIT polling, FIFO depth) under Wine/DXVK from the
  // rest of the pacing machinery.
  static const int s_disableVsyncForce = getenv("WIZ3D_NO_VSYNC_FORCE") ? 1 : 0;
  if (s_disableVsyncForce)
    return;
  if (pPresentationParameters->PresentationInterval != D3DPRESENT_INTERVAL_ONE) {
    pPresentationParameters->PresentationInterval = D3DPRESENT_INTERVAL_ONE;
  }
}

/*
 * SHUTTER_MODE_SIMPLE calls this immediately before each eye's Output +
 * Present.  Sleeping here until ~3 ms before consecutive display boundaries
 * makes the two presents of every stereo pair land one refresh slot apart:
 *
 *   ... [L submitted before B_k -> latched at B_k] [R before B_{k+1}] ...
 *
 * That is exactly the L,R,L,R screen cadence the host helper's strict
 * alternator fires the shutter at.  Without this, whether both eyes land on
 * distinct boundaries depends entirely on SyncInterval/compositor behavior;
 * at game rates below half the refresh (or with presents that never block)
 * the mapping drifts through every phase and both eyes see both images.
 *
 * The lead also keeps submission ahead of the helper's packet fire for that
 * slot (T-3.3 ms) and of the compositor's latch.  No-op while the helper has
 * no anchor yet (returns 0 immediately).
 */
void Nvidia3DOutput::BeforePresent(bool /*bLeft*/) {
  // Diagnostic kill-switch (set WIZ3D_NO_PACING=1 in the environment):
  // skip the sleep-to-boundary pacing, keep everything else.
  static const int s_disablePacing = getenv("WIZ3D_NO_PACING") ? 1 : 0;
  if (s_disablePacing)
    return;
  static const std::uint64_t kSubmitLeadUs = 3000;
  m_emitter.PaceToNextBoundary(kSubmitLeadUs);
}

/*
 * SHUTTER_MODE_SIMPLE asks once per game frame how often the finished L/R
 * pair must be repeated to fill every refresh slot until the next frame is
 * ready (see the eye-repeat loop in CBaseSwapChain::PresentData).  The count
 * comes from the measured gap between frames divided by the display period:
 * QueryPerformanceFrequency locally, and the period the host helper publishes
 * with its display clock (falling back to 8333 us = 120 Hz), so it works even
 * when the D3D presenter has no refresh-rate information of its own.
 * Rounding ((slots+1)/2) maps content rates to whole pairs:
 *
 *   ~60 fps -> 2 slots -> 1 pair      ~30 fps -> 4 slots -> 2 pairs
 *   ~20 fps -> 6 slots -> 3 pairs     ...  capped at 6 pairs
 *
 * A gap beyond kStallGapUs is NOT a low framerate but a discontinuity
 * (level-transition stall, bink video, window occlusion).  Repeating the
 * stale pair at max count right when the engine resumes is precisely what
 * wedged Batman AA's render-thread handoff; after such a gap we resync the
 * baseline and present exactly one pair.
 */
#define NVIDIA3D_MAX_EYE_REPEATS 6
// 250 ms of steady 120 Hz content would be 30 slots = 15 pairs; anything
// this large cannot be a legitimate measured frame gap.
#define NVIDIA3D_STALL_GAP_US 250000

int Nvidia3DOutput::DesiredEyeRepeats() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  int repeats = 1;
  if (m_lastPairQpc.QuadPart != 0 && m_qpf > 0) {
    std::uint64_t vblank_us = 0;
    std::uint32_t period_us = 0;
    if (!m_emitter.ReadDisplayClock(&vblank_us, &period_us) || period_us == 0) {
      period_us = 8333;  // assume the 3D Vision standard 120 Hz
    }
    const double gap_us =
        static_cast<double>(now.QuadPart - m_lastPairQpc.QuadPart) * 1e6 /
        static_cast<double>(m_qpf);
    if (gap_us > static_cast<double>(NVIDIA3D_STALL_GAP_US)) {
      // Discontinuity, not framerate: resync and drop exactly one pair.
      OutputDebugStringA("[Nvidia3DOutput] present-gap discontinuity, "
                         "resyncing eye-repeat baseline\n");
      m_lastPairQpc = now;
      return 1;
    }
    const double slots = gap_us / static_cast<double>(period_us);
    repeats = static_cast<int>((slots + 1.0) / 2.0);
    if (repeats < 1)
      repeats = 1;
    if (repeats > NVIDIA3D_MAX_EYE_REPEATS)
      repeats = NVIDIA3D_MAX_EYE_REPEATS;
  }
  m_lastPairQpc = now;
  return repeats;
}

HRESULT Nvidia3DOutput::Output(bool bLeft, CBaseSwapChain *pSwapChain,
                               RECT *pDestRect) {
  if (!pSwapChain)
    return E_INVALIDARG;

  /*
   * The swap chain contains two independently rendered eye
   * surfaces. Do NOT use GetViewRT() here. That path belongs
   * to the old iZ3D output architecture.
   *
   * wiz3D's working SBS output accesses the stereo surfaces
   * directly through GetLeftBackBufferRT() /
   * GetRightBackBufferRT().
   */

  bool eye = bLeft;

  if (m_bSwapEyes)
    eye = !eye;

  IDirect3DSurface9 *view = eye ? pSwapChain->GetRightBackBufferRT()
                                : pSwapChain->GetLeftBackBufferRT();

  RECT *viewRect = eye ? pSwapChain->GetRightBackBufferRect()
                       : pSwapChain->GetLeftBackBufferRect();

  IDirect3DSurface9 *primary = pSwapChain->GetPresenterBackBuffer();

  if (!view || !viewRect || !primary)
    return E_FAIL;

  /*
   * Open the shutter for the eye about to hit the screen and copy exactly
   * one eye to the presenter surface.
   *
   * eye == true means the right surface is being presented, so emit the
   * matching swap: the glasses then open/close as this frame becomes visible.
   * The push is non-blocking and best-effort -- a full/dropped pulse just
   * means the next present re-syncs one frame late.
   */
  m_emitter.EnqueueSwap(eye);

  /*
   * For frame sequential output, the surrounding output /
   * presentation code must call this once for the left eye
   * and once for the right eye.
   */
  return m_pd3dDevice->StretchRect(view, viewRect, primary, pDestRect,
                                   D3DTEXF_NONE);
}