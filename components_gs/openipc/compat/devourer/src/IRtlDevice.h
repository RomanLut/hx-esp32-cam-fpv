#pragma once
// GS compat: PixelPilot's sources were written against devourer bb03774, whose device
// interface was IRtlDevice. The vendored devourer (components_gs/android_shared/devourer)
// names the vendor-neutral contract IRadio, with the same members PixelPilot uses.
// This header stands in for PixelPilot's devourer/src/IRtlDevice.h.
#include <IRadio.h>

using IRtlDevice = IRadio;
