/*
 * NvstusbMonitor.h -- publishes the game window's target display to the Linux
 * host helper so it can re-anchor the shutter to the right head.
 *
 * The nvstereo-calibrate Linux demo detects its own window's connector perfectly (winit's
 * current_monitor() yields the DRM name, e.g. DP-2).  Under Wine there is no
 * such Linux-side handle, so this DLL does the Windows analogue: it derives
 * the monitor the game window is being presented to and reads that monitor's
 * EDID, formats it into the same VENDOR_PRODUCT base key NV3D-Lib /
 * nvstereo3d's edid.rs use (e.g. "SAM_707A"), and calls
 * Nvstusb::Emitter::SetConnectorName() with it.  The host helper reverse-
 * resolves that base to the DRM connector carrying the same EDID and
 * re-anchors.
 *
 * NOTE: when two connectors share one physical panel/EDID (e.g. DP-1 and
 * DP-2 both report SAM_707A) an EDID base cannot pick between them; the host
 * then uses its connected/first-match tiebreak.  The exact connector name is
 * only auto-resolvable from the Linux windowing layer (the nvstereo-calibrate demo), which
 * is the fully-unambiguous path; this file is the practical Windows-side
 * fallback for the common distinct-monitor case.
 */

#pragma once

#include <windows.h>

namespace Nvstusb {

class Emitter;

// Publishes the VENDOR_PRODUCT base of the monitor containing `pDestRect` (the
// screen-space dest of the present) to the emitter's shared header, but only
// when it changes (cached by monitor handle + name).  Call once per present;
// the per-frame overhead is a monitor lookup plus an in-memory string compare
// once the identity is stable, and the registry EDID read happens only on a
// monitor switch.  Safe to call with a NULL/invalid rect (no-op then).
class MonitorPublish {
 public:
  void Refresh(RECT* pDestRect, Emitter* emitter);

 private:
  // Last monitor handle + device name we published, so a re-present on the
  // same head is a no-op.  Stale handles are re-validated by Windows on use.
  HMONITOR m_hLastMonitor = NULL;
  CHAR m_lastDeviceName[32] = {0};
  CHAR m_lastBase[16] = {0};  // e.g. "SAM_707A" (+ NUL)
};

}  // namespace Nvstusb
