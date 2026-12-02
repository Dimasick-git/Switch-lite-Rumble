#pragma once
#include <stratosphere.hpp>

namespace ams::ryzrumble {
// The journal is written only while sdmc:/config/ryazhahand/log.flag exists,
// the one switch shared with Ryzhand, the overlays and sys-quick. The flag is
// checked once per process, without opening it.
bool LogEnabled();
// Lines are queued in memory; nothing here touches the SD card.
void Logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
void Log(const char* message, u32 result = 0);
// Writes the queued lines. Called from the control thread only.
void FlushLog();
}
