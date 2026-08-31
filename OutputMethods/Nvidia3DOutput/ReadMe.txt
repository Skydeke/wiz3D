0 - Default
1 - Swapped eyes

Frame-sequential (page-flip) shutter output for NVIDIA 3D Vision style
shutter glasses. Each eye is presented full-frame in alternating order.

On every Present the output pushes the eye being shown into a shared-memory
ring (`Z:\tmp\nvstusb.shm`) consumed by the Linux host helper
`nvstereo3d` (see the nvstereo3d repo), which anchors the emitter's IR
shuttering to the display's real vblank clock so the glasses lock in master
mode. Start nvstereo3d first, then run the game under Wine/Proton.