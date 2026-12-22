#pragma once

#include <cstdint>

#include "core/transport.h"

void cleanupLinuxSingleInstancePidFile();
bool ensureLinuxSingleInstance();
bool findLinuxRXInterfaces(gs::core::RXDescriptor& rx_descriptor);
uint16_t generateLinuxDeviceId();
