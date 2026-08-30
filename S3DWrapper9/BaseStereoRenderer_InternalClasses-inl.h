/* 
* Project : iZ3D Stereo Driver
* Copyright (C) iZ3D Inc. 2002 - 2010
*/

#pragma once

template <typename T, typename Q>
ShaderPipelineData<T, Q>::ShaderPipelineData()
{
	m_CurrentShader = NULL;
	m_CurrentStereoShader = NULL;
	m_MaxTextures = 0;
	m_StereoTexturesMask = 0;
	m_pShaderFunctionOpCode = NULL;
	m_ShaderFunctionSize = 0;
	m_bShaderDataAvailable = FALSE;
	m_ShaderVersion = 0;
	m_pProfile = NULL;
}

template <typename T, typename Q>
ShaderPipelineData<T, Q>::~ShaderPipelineData()
{
	if (m_pShaderFunctionOpCode)
		delete [] m_pShaderFunctionOpCode;
	m_pShaderFunctionOpCode = NULL;
	m_ShaderFunctionSize = 0;
	m_ShadersList.clear();
	m_TrackedShaders.clear();
	ReleaseCachedShaderData();
}

template <typename T, typename Q>
void ShaderPipelineData<T, Q>::Init(DWORD textures)
{
	m_pShaderFunctionOpCode = NULL;
	m_ShaderFunctionSize = 0;
	ZeroMemory(&m_CurrentShaderData, sizeof(T));
	m_CurrentShaderData.textures = textures;
	m_bShaderDataAvailable = false;
	m_ShaderVersion = 0;
	m_pProfile = NULL;
	ReleaseCachedShaderData();
}

template <typename T, typename Q>
void ShaderPipelineData<T, Q>::Clear()
{
	m_StereoTexturesMask = 0;
	for(DWORD i=0; i< m_MaxTextures; i++)
	{
		m_Texture[i].m_pLeft = NULL;
		m_Texture[i].m_pRight.Release();
		m_Texture[i].m_pWideTexture = NULL;
	}
	if (m_pShaderFunctionOpCode)
		delete [] m_pShaderFunctionOpCode;
	m_pShaderFunctionOpCode = NULL;
	m_ShaderFunctionSize = 0;
	m_CurrentShader = NULL;
	m_CurrentStereoShader = NULL;
	m_pProfile = NULL;
	ReleaseCachedShaderData();
}

template <typename T, typename Q>
void ShaderPipelineData<T, Q>::CacheShaderData(Q* shader, const CachedShaderData& entry)
{
	// Update path: outcome for a cached shader never actually changes once set,
	// but allow refresh without altering our (single) held reference.
	if (m_ShaderDataCache.find(shader) != m_ShaderDataCache.end())
	{
		m_ShaderDataCache[shader] = entry;
		return;
	}
	// FIFO eviction when the cache is full.
	if (m_ShaderDataCache.size() >= kShaderDataCacheMax)
	{
		Q* victim = m_ShaderDataCacheOrder.front();
		m_ShaderDataCacheOrder.pop_front();
		m_ShaderDataCache.erase(victim);
		victim->Release();   // drop our reference; app releases keep it alive if still in use
	}
	// Hold a reference so a freed object's address can't be recycled into this
	// entry (a stale entry for a brand-new shader would be unsafe to use).
	shader->AddRef();
	m_ShaderDataCache[shader] = entry;
	m_ShaderDataCacheOrder.push_back(shader);
}

template <typename T, typename Q>
void ShaderPipelineData<T, Q>::ReleaseCachedShaderData()
{
	for (auto& item : m_ShaderDataCache)
		item.first->Release();
	m_ShaderDataCache.clear();
	m_ShaderDataCacheOrder.clear();
}

template <typename T, typename Q>
bool ShaderPipelineData<T, Q>::IsTextureUsed( int index )
{
	if ((m_CurrentShaderData.textures >> index) & 1)
		return true;
	return false;
}

template <typename T, typename Q>
void ShaderPipelineData<T, Q>::SetMaxTextures( DWORD maxTextures )
{
	_ASSERT(maxTextures <= sizeof(DWORD) * 8);
	m_MaxTextures = maxTextures;
	m_Texture.resize(maxTextures, TexData());
	m_TextureCRCMultiplier.assign(maxTextures, NULL);
}

template <typename T, typename Q>
BOOL ShaderPipelineData<T, Q>::GetShaderPrivateData(Q* shader)
{
	_ASSERT(shader);

	DEBUG_TRACE3(_T("GetShaderPrivateData\n"));

	// ==> Cached outcome (fast path) <==
	// A shader object's metadata verdict never changes, so once we've classified
	// it (recognised / foreign) we replay that result. This avoids the DXVK
	// GetFunction map/unmap syscall pair (~29us each on 32-bit builds, where the
	// bytecode lives in a Win32 file mapping) on every shader set — the hot path
	// is now just a hash lookup + memcpy.
	{
		std::unordered_map<Q*, CachedShaderData>::iterator itC = m_ShaderDataCache.find(shader);
		if (itC != m_ShaderDataCache.end())
		{
			if (itC->second.hit)
			{
				m_CurrentShaderData = itC->second.data;
				m_bShaderDataAvailable = TRUE;
				m_ShaderVersion = itC->second.version;
				return TRUE;
			}
			m_ShaderVersion = 0;
			m_bShaderDataAvailable = FALSE;
			return FALSE;
		}
	}

	// ==> Cold path: read our metadata from the shader bytecode head <==
	// We only ever consume the prefix [version][comment=magic][private data], so
	// one GetFunction into a fixed small buffer is enough — no size probe call,
	// no per-shader realloc. The copy is bounded by *pSizeOfData on every d3d9
	// implementation we target, so the rest of the (larger) bytecode is ignored.
	const UINT prefixBytes = sizeof(T) + 8;
	if (m_ShaderFunctionSize < prefixBytes)
	{
		if (m_pShaderFunctionOpCode)
			delete [] m_pShaderFunctionOpCode;
		m_ShaderFunctionSize = prefixBytes;
		m_pShaderFunctionOpCode = DNew BYTE[m_ShaderFunctionSize];
	}
	DWORD* p = (DWORD*)&m_pShaderFunctionOpCode[0];
	UINT sizeOfData = prefixBytes;

	BOOL bTrusted = FALSE;
	if (SUCCEEDED(shader->GetFunction(p, &sizeOfData)))
	{
		DWORD	dataSizeInDwords = m_CurrentShaderData.GetDataSizeInDwords();
		if (p[1] == ((dataSizeInDwords << 16) | 0xFFFE))
		{
			memcpy(&m_CurrentShaderData, (p+2), sizeof T);

			// Foreign-shader guard: 0xFFFE is the DX9 shader-bytecode COMMENT
			// opcode used by CTAB and other tools, not just our metadata. SR's
			// LeiaSR/Dimenco weaver vertex shader has a CTAB comment whose
			// size happens to match sizeof(SHADER_PRIVATE_DATA)/4, so the
			// magic check above passes but the bytes we memcpy'd are CTAB
			// data, not our struct — the `stereoShader` field becomes a
			// garbage pointer that crashes real d3d9 when SetVertexShader
			// passes it on (Tales of Berseria / FFIX x64, 2026-05-11).
			// Validate stereoShader is actually a wrapper-tracked shader
			// (every shader we create is pushed into m_ShadersList in
			// BaseStereoRenderer_Modified.cpp); if it isn't, this is a
			// coincidental bytecode match — pass through as a foreign shader.
			if (m_CurrentShaderData.stereoShader)
			{
				// O(1) membership check: m_TrackedShaders mirrors m_ShadersList
				// (every wrapper-created shader is inserted at creation), so we
				// avoid the previous O(N) linear scan over the whole per-session
				// shader list — that scan dominated SetVertexShader/SetPixelShader
				// (>50us/call once W2 had streamed thousands of shaders).
				if (m_TrackedShaders.find(m_CurrentShaderData.stereoShader) == m_TrackedShaders.end())
				{
					m_CurrentShaderData.Clear();
					m_ShaderVersion = 0;
					m_bShaderDataAvailable = FALSE;
					CachedShaderData entry = {};
					entry.hit = FALSE;
					CacheShaderData(shader, entry);
					return FALSE;
				}
			}

			bTrusted = TRUE;
		}
	}
	if (bTrusted)
	{
		CachedShaderData entry = {};
		entry.hit = TRUE;
		entry.data = m_CurrentShaderData;
		entry.version = D3DXGetShaderVersion(p);
		CacheShaderData(shader, entry);
		m_bShaderDataAvailable = TRUE;
		m_ShaderVersion = entry.version;
		return TRUE;
	}
	// Foreign shader / no metadata: cache the verdict so we never pay the
	// GetFunction syscall pair for it again.
	{
		CachedShaderData entry = {};
		entry.hit = FALSE;
		CacheShaderData(shader, entry);
	}
	m_ShaderVersion = 0;
	m_bShaderDataAvailable = FALSE;
	return FALSE;
}

template <class T, class Q>
float ShaderPipelineData<T, Q>::GetMultiplayerFromTextures(float& convergenceShift)
{
	float multiplayer = 1.0f;
	for (DWORD i = 0; i < m_MaxTextures; i++) 
	{
		if (m_TextureCRCMultiplier[i])
		{
			if (m_TextureCRCMultiplier[i]->second.m_Multiplier != 1.f)
			{
				multiplayer = m_TextureCRCMultiplier[i]->second.m_Multiplier;
			}
			if (m_TextureCRCMultiplier[i]->second.m_ConvergenceShift != 0.f)
			{
				convergenceShift = m_TextureCRCMultiplier[i]->second.m_ConvergenceShift;
			}
		}
	}
	return multiplayer;
}

template <class T, class Q>
const ShaderProfileData* ShaderPipelineData<T, Q>::FindProfile( ShaderProfileDataMap &map )
{
	if (map.size() > 0) 
	{
		ShaderProfileDataMap::const_iterator i = map.find(m_CurrentShaderData.CRC32);
		if (i != map.end())
		{
			DEBUG_TRACE3(_T("ShaderCRC = 0x%X Multiplier = %f detected\n"), 
				i->first, i->second.m_Multiplier);
			return &i->second;
		}
		else
		{
			i = map.find(0);
			if (i != map.end())
			{
				DEBUG_TRACE3(_T("ShaderCRC = 0x%X Multiplier = %f detected\n"), 
					0, i->second.m_Multiplier);
				return &i->second;
			}
		}
	}
	return NULL;
}

template <class T, class Q>
Q* ShaderPipelineData<T, Q>::SetShader(Q* pShader, BOOL bStereoActive, ShaderProfileDataMap& map, DWORD defTextures)
{
	if (m_CurrentShader == pShader) {
		return m_CurrentStereoShader;
	}

	m_CurrentShader = pShader;
	m_CurrentStereoShader = pShader;
	m_pProfile = NULL;
	if (pShader)
	{
		if (GetShaderPrivateData(pShader))
		{
			m_pProfile = FindProfile(map);

			if (m_CurrentShaderData.stereoShader)
			{
				if (bStereoActive)
					m_CurrentStereoShader = m_CurrentShaderData.stereoShader;
				DEBUG_TRACE3(_T("Using modified shader (CRC 0x%X).\n"), m_CurrentShaderData.CRC32);
			}
		}
	}
	else
		m_bShaderDataAvailable = false;
	
	if (!m_bShaderDataAvailable)
		m_CurrentShaderData.textures = defTextures;
	
	return m_CurrentStereoShader;
}