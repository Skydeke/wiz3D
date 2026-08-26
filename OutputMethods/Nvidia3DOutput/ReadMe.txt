0 - Default
1 - Swapped eyes

Frame-sequential (page-flip) shutter output for NVIDIA 3D Vision style
shutter glasses. Each eye is presented full-frame in alternating order.

On every Present the output sends an 'L'/'R' UDP swap command to
emitterd (127.0.0.1:7777, see ../../emitterd), which drives the RP2040
3D Vision emitter's IR shuttering in phase with the frame on screen.
Start emitterd first, then run the game under Wine/Proton.
