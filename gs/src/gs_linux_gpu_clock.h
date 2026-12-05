#pragma once

// Locks the GPU clock to its highest devfreq frequency while the GS runs (Linux boards
// whose GPU has a devfreq node, e.g. the Radxa ZERO 3 Mali-G52 at
// /sys/class/devfreq/fde60000.gpu), and restores the previous minimum on exit.
//
// Why: the simple_ondemand governor drops the GPU to 200-300 MHz when the video pass is
// light, which stretches the frame past one 60 Hz refresh (measured on the Radxa: render
// 21-31 ms at 300 MHz). Raising min_freq keeps it at the top frequency. Thermal throttling
// still wins: the cooling device lowers max_freq, and devfreq clamps to the lower bound.
// The setting is not persistent; a GS that crashes leaves it locked until the next GS
// start restores and relocks it, or until a reboot.
namespace gs::linux_gpu_clock
{

void lockToMaximum();
void restore();

}
