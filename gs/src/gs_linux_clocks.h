#pragma once

// Locks the clocks of the GPU and of the memory to their highest devfreq frequency while the GS runs, on the Linux boards
// that have such nodes in /sys/class/devfreq (Radxa ZERO 3: fde60000.gpu and dmc), and gives them back on exit.
//
// Why the GPU: the simple_ondemand governor drops it to 200-300 MHz when the video pass is light, which stretches the frame
// past one 60 Hz refresh (measured on the Radxa: render 21-31 ms at 300 MHz).
//
// Why the memory: the decoders wait for it. Analog needs 319 % of a core at 528 MHz, 271 % at 780 MHz and 248 % at 1056 MHz,
// and the governor stays at 780 MHz for minutes. Each change of the clock also holds up the display, see the commit lead in
// linux_kms_video_layer.cpp.
//
// Only min_freq is raised. Thermal throttling still wins: the cooling device lowers max_freq, and devfreq clamps to the lower
// bound. The setting is not persistent; a GS that crashes leaves it locked until the next GS start restores and relocks it, or
// until a reboot.
namespace gs::linux_clocks
{

void lockToMaximum();
void restore();

}
