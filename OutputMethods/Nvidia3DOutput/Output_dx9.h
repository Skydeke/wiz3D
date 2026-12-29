/* 
* Project : iZ3D Stereo Driver
* Copyright (C) iZ3D Inc. 2002 - 2010
*/

#pragma once

#include "OutputMethod_dx9.h"
#include "..\..\Shared\NvstusbEmitter.h"
#include "..\..\Shared\NvstusbMonitor.h"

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
	// Blocks until the host helper's published display vblank.  Returns false
	// when the helper has not anchored a clock yet.
	virtual bool	WaitForDisplayVBlank();
private:
	bool	m_bSwapEyes;
	Nvstusb::Emitter	m_emitter;
	Nvstusb::MonitorPublish m_monitor;
};

}