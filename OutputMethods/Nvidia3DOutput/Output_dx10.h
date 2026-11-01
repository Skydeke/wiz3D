#pragma once

#include "OutputMethod_dx10.h"
#include "..\..\Shared\NvstusbEmitter.h"
#include "..\..\Shared\NvstusbMonitor.h"

namespace DX10Output
{

	class Nvidia3DOutput :
		public OutputMethod
	{
	public:

		Nvidia3DOutput( DWORD nMode_, DWORD nSpanMode_ );
		~Nvidia3DOutput();

		virtual void						Output( bool bLeft_, D3DSwapChain* pSwapChain_, RECT* pDestRect_ );

	private:
		bool								m_bSwapEyes;
		Nvstusb::Emitter					m_emitter;
		Nvstusb::MonitorPublish				m_monitor;
	};
}