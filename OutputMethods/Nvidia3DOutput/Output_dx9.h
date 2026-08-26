/* 
* Project : iZ3D Stereo Driver
* Copyright (C) iZ3D Inc. 2002 - 2010
*/

#pragma once

#include "OutputMethod_dx9.h"
#include "NvstusbEmitter.h"

namespace DX9Output
{

class Nvidia3DOutput :
	public OutputMethod
{
public:
	Nvidia3DOutput(DWORD mode, DWORD spanMode);
	virtual ~Nvidia3DOutput(void);

	virtual HRESULT	Output(bool bLeft, CBaseSwapChain* pSwapChain, RECT* pDestRect);
	virtual int		GetPreferredRefreshRate() const;
	// Forces PresentationInterval = INTERVAL_ONE so every eye-Present blocks
	// to a vblank boundary (see the comment in Output_dx9.cpp).
	virtual void	ModifyPresentParameters(IDirect3D9* pd3d, UINT nAdapter, D3DPRESENT_PARAMETERS* pPresentationParameters);
	// Paces each eye-Present onto a display boundary via the helper-published
	// display clock (Nvstusb::Emitter::PaceToNextBoundary), so the screen
	// shows exactly one eye per refresh slot regardless of whether the
	// underlying Present honors SyncInterval.  No-op while the host helper
	// has no vblank anchor.
	virtual void	BeforePresent(bool bLeft);
	// Called once per SHUTTER_MODE_SIMPLE frame before the eye-present loop:
	// how many times the completed stereo pair must be re-presented to fill
	// every refresh slot since the previous frame (eye repetition for engines
	// slower than half the refresh rate).  Derived from the wall-clock gap
	// between calls and the display period, so it does not depend on any
	// presenter-side refresh-rate bookkeeping.
	virtual int		DesiredEyeRepeats();
private:
	bool	m_bSwapEyes;
	Nvstusb::Emitter	m_emitter;
	LARGE_INTEGER	m_lastPairQpc;	// QPC at the previous DesiredEyeRepeats call
	LONGLONG	m_qpf;				// cached QueryPerformanceFrequency
};

}