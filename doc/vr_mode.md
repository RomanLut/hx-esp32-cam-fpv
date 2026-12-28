# VR Mode

VR mode allows using the Android, Radxa or RPI GS with phone-based VR goggles or other headset viewers that expect a side-by-side image. It renders the same FPV video and OSD/menu UI into the left and right halves of the screen.

![alt text](/doc/images/vr_mode.jpg  "vr_mode.jpg")

VR mode is configured from the OSD menu:

- ```Menu -> GS Screen -> VR Mode -> VR Mode``` enables or disables side-by-side rendering. 
- ```Menu -> GS Screen -> VR Mode -> Stereo Separation``` adjust horisontal images positions.

On the Raspberry Pi 4 the display makes the two images without the GPU, so VR mode is about as fast as the normal view. Image stabilization still needs the GPU there and is slow. So is lens correction in the Analog mode.
