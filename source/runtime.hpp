#pragma once
#include <stratosphere.hpp>
#include "rumble_core.hpp"
#include "debug_protocol.hpp"
#include "volume_buttons.hpp"
#include "journal.hpp"

namespace ams::ryzrumble {
bool Enabled();
bool IsLite();
void Initialize();
// Not a Switch Lite: release the services boot2 reserved for us and exit.
void NORETURN StandDown();
void StartAudio();
void MaintainRuntime(); // Control worker only; never the audio/HID path.
void SetOutputTarget(AudioTarget target);
void SessionOpened(u64 process, u64 program, bool application);
void SessionClosed(u64 process);
// render[i]: handle i is played on the speakers (no real motor takes it).
bool Publish(u64 process, u64 program, const u32* handles, const ryz::rumble::Value* values, const bool* render, size_t count);
void ObserveCommand(u64 program, u32 handle);
void ObserveProbe(u32 result);
void ObserveClient(u64 program, bool accepted);
ryz::rumble::ClientStatus GetClientStatus();
ryz::rumble::SignalStatus GetSignalStatus();
ryz::rumble::DebugStatus GetDebugStatus();
ryz::rumble::AudioTransportStatus GetAudioTransportStatus();
void SetMitmResult(u32 result);
ryz::rumble::Value Actual(u64 process, u32 handle);

// Every object this process serves holds one ticket. The server aborts when it
// runs out of sessions, so new clients are left to the native services first.
class SessionTicket {
public:
    SessionTicket();
    ~SessionTicket();
    SessionTicket(const SessionTicket&) = delete;
    SessionTicket& operator=(const SessionTicket&) = delete;
};
constexpr unsigned SessionCapacity = 48;
// New clients keep a reserve for the objects existing clients open later
// (vibration device lists, notification receivers, audctl children).
bool HaveSessionRoom(unsigned reserve = 12);
}
