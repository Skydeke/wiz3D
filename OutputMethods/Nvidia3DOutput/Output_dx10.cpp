/* IZ3D_FILE: $Id$ 
*
* Project : iZ3D Stereo Driver
* Copyright (C) iZ3D Inc. 2002 - 2010
*
* $Author$
* $Revision$
* $Date$
* $LastChangedBy$
* $URL$
*/
#include "stdafx.h"
#include "Output_dx10.h"
#include "..\..\S3DWrapper10\Presenter.h"

using namespace DX10Output;

OUTPUT_API void* CALLBACK CreateOutputDX10( DWORD nMode_, DWORD nSpanMode_ )
{
	return new Nvidia3DOutput( nMode_, nSpanMode_ );
}

Nvidia3DOutput::Nvidia3DOutput( DWORD nMode_, DWORD nSpanMode_ )
	:	OutputMethod( nMode_, nSpanMode_ ), m_bSwapEyes( false )
{
	m_OutputMode &= 1;
	m_bSwapEyes = ( m_OutputMode == 1 );
	/*
	 * Drive the NVIDIA 3D Vision emitter through the Linux host helper
	 * `nvstusb-host` via a shared-memory ring (see NvstusbEmitter): each
	 * present pushes the eye being shown; the helper owns the USB device and
	 * fires the shutter packet. No per-frame sockets, just an atomic ring
	 * push. There is no NvAPI handoff --
	 * under Wine/Proton there is no real 3D Vision driver (see Output_dx9).
	 */
	m_emitter.Init();
}

Nvidia3DOutput::~Nvidia3DOutput()
{
	m_emitter.Shutdown();
}

void Nvidia3DOutput::Output( bool bLeft_, D3DSwapChain* pSwapChain_, RECT* pDestRect_ )
{
	D3DDeviceWrapper* pD3DDevice		= pSwapChain_->m_pD3DDeviceWrapper;
	SwapChainResources* pRes			= pSwapChain_->GetCurrentPrimaryResource();
	D3D10DDI_DEVICEFUNCS& GET_ORIG		= pD3DDevice->OriginalDeviceFuncs;
	D3D10DDI_HDEVICE hDevice			= pD3DDevice->hDevice;

	D3D10DDI_HRESOURCE hPrimary			= pSwapChain_->GetPresenerBackBuffer( bLeft_ );
	if ( hPrimary.pDrvPrivate == NULL )
		return;

	// Eye polarity: the static config swap (OutputMode 1 = "Swapped eyes",
	// `m_bSwapEyes`) combined with the host's RUNTIME swap request
	// (`FLAG_INVERT_EYES` on the shared header, set by nvstusb-host's emitter
	// button).  Both invert by picking the opposite eye surface AND reporting
	// the opposite eye to the ring (`EnqueueSwap(!bUseLeft)`) together, so the
	// glasses' shutter cadence is untouched and the fix costs no longer dark
	// period.  A relaxed read of the already-mapped header every present.
	bool bUseLeft		= (m_bSwapEyes ^ m_emitter.ShouldInvertEyes()) ? !bLeft_ : bLeft_;
	// Open the shutter for the surface actually being presented.
	m_emitter.EnqueueSwap( !bUseLeft );
	// Publish the target monitor's EDID base so the Linux host re-anchors the
	// vblank clock when the window moves across heads (no-op while it stays).
	m_monitor.Refresh( pDestRect_, &m_emitter );
	D3D10DDI_HRESOURCE hOutput			= bUseLeft ? pRes->GetMethodResourceLeft() : pRes->GetMethodResourceRight();
	GET_ORIG.pfnResourceCopyRegion( hDevice, hPrimary, 0, 0, 0, 0, hOutput, 0, NULL );
}