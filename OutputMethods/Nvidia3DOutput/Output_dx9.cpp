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
    : OutputMethod(mode, spanMode), m_bSwapEyes(false) {
  m_OutputMode &= 1;
  m_bSwapEyes = (m_OutputMode == 1);
  /*
   * Drive the NVIDIA 3D Vision emitter directly (well, through the Linux
   * host helper `nvstusb-host`, which owns the USB device) using a
   * shared-memory ring.  The DLL runs under Wine/Proton, so it cannot libusb
   * itself; instead each present pushes the eye being shown into the ring and
   * the helper fires the shutter packet.  There are no per-frame sockets --
   * just an atomic ring push.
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
 * of a pair occupy consecutive slots deterministically.
 */
void Nvidia3DOutput::ModifyPresentParameters(IDirect3D9* /*pd3d*/, UINT /*nAdapter*/,
                                             D3DPRESENT_PARAMETERS* pPresentationParameters) {
  // Diagnostic kill-switch (set WIZ3D_NO_VSYNC_FORCE=1 in the environment):
  // leave the game's own present interval alone.  Isolates forced-vsync
  // interactions (DONOTWAIT polling, FIFO depth) under Wine/DXVK.
  static const int s_disableVsyncForce = getenv("WIZ3D_NO_VSYNC_FORCE") ? 1 : 0;
  if (s_disableVsyncForce)
    return;
  if (pPresentationParameters->PresentationInterval != D3DPRESENT_INTERVAL_ONE) {
    pPresentationParameters->PresentationInterval = D3DPRESENT_INTERVAL_ONE;
  }
}

bool Nvidia3DOutput::WaitForDisplayVBlank() {
  // The host helper publishes the panel's kernel-confirmed vblank clock in the
  // shared region; blocking on it pins each eye present to a scanout boundary,
  // which is what stops the L/R cadence from slowly walking against the panel.
  // false = no anchor (helper absent) -> the swap chain uses its timer pacer.
  return m_emitter.WaitForDisplayVBlank();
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

  // Eye polarity: the static config swap (OutputMode 1 = "Swapped eyes",
  // `m_bSwapEyes`) combined with the host's RUNTIME swap request
  // (`FLAG_INVERT_EYES` on the shared header, set by nvstusb-host's emitter
  // button).  Both invert by swapping which eye surface is presented AND the
  // reported eye together -- the glasses' shutter cadence is untouched, so the
  // fix costs no extra dark/black period (the old host-side fix shifted the
  // whole shutter phase by one slot, holding one eye -- visibly uncomfortable).
  // Polling the flag every present is a cheap relaxed read of the same mapped
  // header the ring lives on.
  if (m_bSwapEyes ^ m_emitter.ShouldInvertEyes())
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

  // Publish the target monitor's EDID base to the shared header (no-op while
  // the window stays on one head) so the host re-anchors the vblank clock to
  // the right DRM connector when the window moves across monitors.
  m_monitor.Refresh(pDestRect, &m_emitter);

  /*
   * For frame sequential output, the surrounding output /
   * presentation code must call this once for the left eye
   * and once for the right eye.
   */
  return m_pd3dDevice->StretchRect(view, viewRect, primary, pDestRect,
                                   D3DTEXF_NONE);
}