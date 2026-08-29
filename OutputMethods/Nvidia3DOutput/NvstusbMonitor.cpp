/*
 * NvstusbMonitor.cpp -- see NvstusbMonitor.h.
 */

#include "stdafx.h"
#include "NvstusbMonitor.h"
#include "NvstusbEmitter.h"

#include <cstdio>
#include <cstring>

namespace Nvstusb {

namespace {

// Decodes the EDID base block's vendor/product identity words into the same
// VENDOR_PRODUCT base key as nvstereo3d/src/edid.rs / NV3D-Lib's
// ParseMonitorEdid: a 3-letter PNP vendor, each letter packed five bits per
// letter in base-5 ("A"-1 = 1 .. "Z"-1 = 26), followed by `_` and the 16-bit
// product id as uppercase zero-padded 4-digit hex.
//
//   vendor_id = (edid[8] << 8) | edid[9]
//   letters   = (id>>10)&0x1F, (id>>5)&0x1F, id&0x1F   each + 'A' - 1
//   product   = (edid[11] << 8) | edid[10]
//
// out must hold at least 16 chars.  Returns false when the block is too short
// to be a valid EDID.
bool EdidVendorProduct(const BYTE* edid, size_t len, char* out) {
  if (!edid || len < 128) {
    return false;
  }
  const unsigned vendor_id = (static_cast<unsigned>(edid[8]) << 8) |
                             static_cast<unsigned>(edid[9]);
  const unsigned product = (static_cast<unsigned>(edid[11]) << 8) |
                           static_cast<unsigned>(edid[10]);
  char letters[4];
  letters[0] = static_cast<char>(((vendor_id >> 10) & 0x1F) + 'A' - 1);
  letters[1] = static_cast<char>(((vendor_id >> 5) & 0x1F) + 'A' - 1);
  letters[2] = static_cast<char>((vendor_id & 0x1F) + 'A' - 1);
  letters[3] = '\0';
  std::sprintf(out, "%s_%04X", letters, product);
  return true;
}

// Reads the raw EDID bytes for a monitor DISPLAY_DEVICE by walking the
// monitor's device key in the registry ("...Enum\DISPLAY\<ven&pid>\...\Device
// Parameters\EDID"), the approach used elsewhere in wiz3D (DiagTool/Info.cpp).
// Fills `edid` and returns its length (<= 256), 0 on failure.
size_t ReadMonitorEdid(const DISPLAY_DEVICEA& mon, BYTE* edid, size_t edidCap,
                       size_t* lenOut) {
  *lenOut = 0;
  if (mon.DeviceID[0] == '\0') {
    return 0;
  }
  // DeviceID looks like: MONITOR\SAM707A\{4d36e96e...}\0000
  const char* ven = std::strchr(mon.DeviceID, '\\');
  if (!ven) {
    return 0;
  }
  ++ven;
  const char* venEnd = std::strchr(ven, '\\');
  if (!venEnd || venEnd == ven) {
    return 0;
  }
  char subkey[MAX_PATH];
  std::snprintf(subkey, sizeof(subkey), "SYSTEM\\CurrentControlSet\\Enum\\DISPLAY\\%.*s",
                static_cast<int>(venEnd - ven), ven);
  const char* devPath = venEnd + 1;
  const char* devEnd = std::strchr(devPath, '\\');
  if (!devEnd) {
    return 0;
  }

  HKEY hTop = NULL;
  if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ, &hTop) !=
      ERROR_SUCCESS) {
    return 0;
  }
  DWORD i = 0;
  DWORD nsize = MAX_PATH;
  char kid[MAX_PATH];
  FILETIME ft;
  size_t foundLen = 0;
  while (RegEnumKeyExA(hTop, i, kid, &nsize, NULL, NULL, NULL, &ft) ==
             ERROR_SUCCESS &&
         foundLen == 0) {
    HKEY hDev = NULL;
    if (RegOpenKeyExA(hTop, kid, 0, KEY_READ, &hDev) == ERROR_SUCCESS) {
      DWORD ds = MAX_PATH;
      char driver[MAX_PATH] = {0};
      if (RegQueryValueExA(hDev, "Driver", NULL, NULL, (LPBYTE)driver, &ds) ==
              ERROR_SUCCESS &&
          std::strcmp(driver, devPath) == 0) {
        HKEY hParams = NULL;
        if (RegOpenKeyExA(hDev, "Device Parameters", 0, KEY_READ, &hParams) ==
            ERROR_SUCCESS) {
          DWORD es = static_cast<DWORD>(edidCap);
          if (RegQueryValueExA(hParams, "EDID", NULL, NULL, edid, &es) ==
              ERROR_SUCCESS) {
            foundLen = es;
          }
          RegCloseKey(hParams);
        }
      }
      RegCloseKey(hDev);
    }
    nsize = MAX_PATH;
    kid[0] = '\0';
    ++i;
  }
  RegCloseKey(hTop);
  *lenOut = foundLen;
  return foundLen;
}

}  // namespace

void MonitorPublish::Refresh(RECT* pDestRect, Emitter* emitter) {
  if (!emitter || !pDestRect) {
    return;
  }
  // Which monitor contains the present's on-screen destination?
  HMONITOR hMon = MonitorFromRect(pDestRect, MONITOR_DEFAULTTONEAREST);
  if (!hMon) {
    return;
  }
  MONITORINFOEXA mi;
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoA(hMon, &mi)) {
    return;
  }

  // No-op if still on the same head we last published.
  if (hMon == m_hLastMonitor &&
      std::strcmp(mi.szDevice, m_lastDeviceName) == 0) {
    return;
  }

  // Find the monitor DISPLAY_DEVICE to read its EDID.  mi.szDevice is the
  // adapter device like "\\.\DISPLAY1"; EnumDisplayDevices(adapter, i, ...)
  // yields the attached monitors.
  size_t baseLen = 0;
  char base[16] = {0};
  DISPLAY_DEVICEA adapter;
  adapter.cb = sizeof(adapter);
  if (EnumDisplayDevicesA(mi.szDevice, 0, &adapter, 0)) {
    DISPLAY_DEVICEA mon;
    mon.cb = sizeof(mon);
    UINT j = 0;
    while (EnumDisplayDevicesA(mi.szDevice, j, &mon, 0)) {
      if ((mon.StateFlags & DISPLAY_DEVICE_ACTIVE) &&
          (mon.StateFlags & DISPLAY_DEVICE_ATTACHED)) {
        BYTE edid[256];
        size_t edidLen = 0;
        if (ReadMonitorEdid(mon, edid, sizeof(edid), &edidLen) && edidLen >= 128) {
          if (EdidVendorProduct(edid, edidLen, base)) {
            baseLen = std::strlen(base);
          }
        }
        break;  // first active attached monitor for this adapter
      }
      mon.cb = sizeof(mon);
      ++j;
    }
  }

  // Publish only when we have a real identity; an empty value disables the
  // signal (the helper keeps its current anchor).
  if (baseLen > 0 && std::strcmp(base, m_lastBase) != 0) {
    std::memcpy(m_lastBase, base, baseLen + 1);
    emitter->SetConnectorName(base);
  }
  m_hLastMonitor = hMon;
  std::memcpy(m_lastDeviceName, mi.szDevice, sizeof(mi.szDevice));
}

}  // namespace Nvstusb
