0 - Default
1 - Swapped eyes

Frame-sequential (page-flip) shutter output for NVIDIA 3D Vision style
shutter glasses. Each eye is presented full-frame in alternating order.

On every Present the output pushes the eye being shown into a shared-memory
ring (`Z:\tmp\nvstusb.shm`) consumed by the Linux host helper
`nvstereo3d` (see the nvstereo3d repo), which anchors the emitter's IR
shuttering to the display's real vblank clock so the glasses lock in master
mode. Start nvstereo3d first, then run the game under Wine/Proton.

DirectX paths
-------------
DX7/8/9 and the DX10 DDI path load this DLL as a classic OutputMethod plugin
(CreateOutputDX9 / CreateOutputDX10) and call Output() once per eye.

DirectX 11 (and the DX10/11 COM-wrap Stereo-Injector, enabled by default) do
NOT instantiate this DLL. The wrapper implements the same frame-sequential
output natively in SwapChain11Proxy: each Present blits one eye full-frame
into the real back buffer and pushes the matching eye into the NVSTUSB ring
(using the shared producer in `Shared/NvstusbEmitter.*`). It is selected by
`<OutputMethodDll Value="Nvidia3DOutput"/>` and forces vsync so the two eyes
land on consecutive vblanks. No plugin changes are needed for DX11.
