#include "runtime.hpp"
#include "config_value.hpp"
#include "speaker_response.hpp"
#include <atomic>
#include <cstring>

namespace ams::ryzrumble {
namespace {
constexpr unsigned ModuleVersion = 22;
constexpr const char* ConfigPath = "sdmc:/config/ryz-lite-rumble/config.ini";
constexpr const char* RyazhahandConfigPath = "sdmc:/config/ryazhahand/config.ini";

// The stream stays open while an application holds a HID session, and for
// WarmMs after any vibration, so the next command is not delayed by a cold open.
constexpr u64 WarmMs = 5000;
// 4 blocks of 5 ms: 15 ms of audio queued ahead of the block being refilled.
constexpr unsigned BufferCount = 4;
constexpr unsigned Frames = 240;
constexpr u64 BlockMs = 5;

std::atomic<bool> lite{false};
// Settings: config.ini plus Ryzhand's haptic_feedback switch.
std::atomic<bool> enabled{true}, boost_weak_signals{true}, speaker_only{true};
std::atomic<unsigned> gain_percent{200}, tone_hz{225}, max_hold_ms{3000}, min_pulse_ms{50};
std::atomic<bool> output_speaker{true};

constinit os::SdkMutex mixer_mutex;
ryz::rumble::Mixer mixer; // mixer_mutex
struct Client { u64 process = 0; unsigned references = 0; bool application = false; };
Client clients[32];       // mixer_mutex
std::atomic<unsigned> active_clients{0}, application_clients{0};
std::atomic<u64> warm_until{0};
os::EventType wake_event;
std::atomic<bool> audio_started{false}, thread_started{false};
std::atomic<unsigned> live_sessions{0};

// Status counters.
std::atomic<u64> commands{0}, last_program{0};
std::atomic<u64> seen_commands{0}, seen_program{0};
std::atomic<u32> seen_handle{0};
std::atomic<u32> probe_count{0}, last_probe_result{0};
std::atomic<u64> session_program{0};
std::atomic<u64> client_queries{0}, client_accepted{0}, queried_program{0};
std::atomic<u64> signal_program{0}, nonzero_updates{0}, zero_updates{0};
std::atomic<u64> handheld_nonzero{0}, pad_nonzero{0};
std::atomic<u32> last_nonzero_handle{0};
std::atomic<u32> input_peak{0}, pcm_peak{0};
std::atomic<u32> last_audio_error{0}, mitm_result{0xFFFFFFFFu};
std::atomic<u64> submitted_frames{0}, played_frames{0}, slow_refills{0}, recovered_buffers{0};
std::atomic<u32> stream_gain{UINT32_MAX}, process_gain{UINT32_MAX}, first_process_gain{UINT32_MAX};
std::atomic<u32> process_result{UINT32_MAX}, max_refill_ms{0}, wait_timeouts{0};

os::ThreadType audio_thread;
alignas(os::MemoryPageSize) u8 audio_stack[0x4000];
alignas(0x1000) s16 samples[BufferCount][2048];
AudioOutBuffer buffers[BufferCount]{};

u64 Now() { return armTicksToNs(armGetSystemTick()) / 1'000'000ULL; }
void RaisePeak(std::atomic<u32>& target, u32 value) {
    u32 current = target.load();
    while (current < value && !target.compare_exchange_weak(current, value)) {}
}
void MeasurePcm(const s16* pcm, size_t count) {
    u32 peak = 0;
    for (size_t i = 0; i < count; ++i) peak = std::max(peak, static_cast<u32>(std::abs(static_cast<int>(pcm[i]))));
    RaisePeak(pcm_peak, peak);
}
ryz::rumble::HoldRules Rules() { return {max_hold_ms.load(), min_pulse_ms.load()}; }
bool OutputAllowed() { return !speaker_only.load() || output_speaker.load(); }
bool WantStream(u64 now) {
    if (!Enabled() || !OutputAllowed()) return false;
    return application_clients.load() > 0 || now < warm_until.load();
}
void Wake() { os::SignalEvent(std::addressof(wake_event)); }

// Config files are read only when their time stamp changes: an open file
// cannot be saved by Ryzhand at the same moment.
alignas(8) char config_text[16 * 1024];
bool ReadText(const char* path) {
    fs::FileHandle file;
    if (R_FAILED(fs::OpenFile(std::addressof(file), path, fs::OpenMode_Read))) return false;
    size_t size = 0;
    const Result rc = fs::ReadFile(std::addressof(size), file, 0, config_text, sizeof(config_text) - 1);
    fs::CloseFile(file);
    if (R_FAILED(rc)) return false;
    config_text[size] = 0;
    return true;
}
void ReloadConfig() {
    bool on = true, volume_buttons = true, boost = true, speaker = true;
    unsigned gain = 200, hold = 3000, pulse = 50, tone = 225;
    if (ReadText(ConfigPath)) {
        const char* text = config_text;
        on = ryz::rumble::ConfigNumber(text, "rumble", "enabled", 1) != 0;
        volume_buttons = ryz::rumble::ConfigNumber(text, "rumble", "game_volume_buttons", 1) != 0;
        gain = std::min(ryz::rumble::ConfigNumber(text, "rumble", "gain_percent", 200), 400u);
        boost = ryz::rumble::ConfigNumber(text, "rumble", "boost_weak_signals", 1) != 0;
        hold = ryz::rumble::ConfigNumber(text, "rumble", "max_hold_ms", 3000);
        hold = hold ? std::clamp(hold, 100u, 60000u) : 0;
        pulse = std::min(ryz::rumble::ConfigNumber(text, "rumble", "min_pulse_ms", 50), 200u);
        tone = std::clamp(ryz::rumble::ConfigNumber(text, "rumble", "tone_hz", 225), 40u, 1000u);
        speaker = ryz::rumble::ConfigNumber(text, "rumble", "speaker_only", 1) != 0;
    }
    if (ReadText(RyazhahandConfigPath))
        on = on && ryz::rumble::ConfigNumber(config_text, "ryazhahand", "haptic_feedback", 1) != 0;
    gain_percent.store(gain); boost_weak_signals.store(boost);
    max_hold_ms.store(hold); min_pulse_ms.store(pulse); tone_hz.store(tone);
    speaker_only.store(speaker);
    const bool before = enabled.exchange(on);
    Logf("config: haptics=%u gain=%u boost=%u hold=%u pulse=%u tone=%u speaker_only=%u volume_buttons=%u",
        on ? 1u : 0u, gain, boost ? 1u : 0u, hold, pulse, tone, speaker ? 1u : 0u, volume_buttons ? 1u : 0u);
    if (before != on) {
        Log(on ? "haptics enabled; game volume mode allowed" : "haptics disabled; restoring ordinary volume");
        if (!on) { std::scoped_lock lk(mixer_mutex); mixer.Clear(); }
        else Wake();
    }
    SetVolumeButtonsEnabled(volume_buttons);
}
// Time stamp of a config file (fsFsGetFileTimeStampRaw, the file is not
// opened): 0 = missing, -1 = unknown (error, or the file system keeps none).
s64 Stamp(const char* path) {
    fs::FileTimeStamp stamp{};
    const Result rc = fs::GetFileTimeStamp(std::addressof(stamp), path);
    if (R_SUCCEEDED(rc)) return stamp.modify.value > 0 ? stamp.modify.value : -1;
    return fs::ResultPathNotFound::Includes(rc) ? 0 : -1;
}
void MaintainConfig(u64 now) {
    static u64 checked = 0, recheck_at = 0, unknown_read = 0;
    static s64 stamps[2] = {-2, -2};
    if (now - checked < 500) return;
    checked = now;
    const s64 current[2] = {Stamp(ConfigPath), Stamp(RyazhahandConfigPath)};
    bool changed = false, unknown = false;
    for (unsigned i = 0; i < 2; ++i) {
        if (current[i] < 0) unknown = true;
        else if (current[i] != stamps[i]) { stamps[i] = current[i]; changed = true; }
    }
    if (changed) {
        ReloadConfig();
        // FAT keeps the time in 2 s steps: a second save inside one step is
        // caught by reading the files once more.
        recheck_at = now + 2500;
    } else if (recheck_at && now >= recheck_at) {
        ReloadConfig();
        recheck_at = 0;
    } else if (unknown && now - unknown_read >= 2000) {
        unknown_read = now;
        ReloadConfig();
    }
}

ryz::rumble::Levels NextLevels(u64 now) {
    ryz::rumble::Levels raw;
    {
        std::scoped_lock lk(mixer_mutex);
        raw = mixer.Render(now, Rules()); // pulses are consumed even while muted
    }
    if (!Enabled() || !OutputAllowed()) return {};
    const float gain = gain_percent.load() / 100.f;
    raw.left = std::clamp(raw.left * gain, 0.f, 1.f);
    raw.right = std::clamp(raw.right * gain, 0.f, 1.f);
    return ryz::rumble::SpeakerResponse(raw, boost_weak_signals.load());
}
bool MixerActive(u64 now) {
    std::scoped_lock lk(mixer_mutex);
    return mixer.Active(now, Rules());
}

void ReportCommands(u64 now) {
    static u64 previous_queries = 0, client_reported = 0;
    const u64 queries = client_queries.load();
    if (queries != previous_queries && now - client_reported >= 1000) {
        Logf("client queries=%llu accepted=%llu last=%016llX",
            static_cast<unsigned long long>(queries), static_cast<unsigned long long>(client_accepted.load()),
            static_cast<unsigned long long>(queried_program.load()));
        previous_queries = queries; client_reported = now;
    }
    static u64 reported = 0, previous_count = 0, previous_seen = 0;
    const u64 count = commands.load();
    const u64 seen = seen_commands.load();
    if ((count != previous_count || seen != previous_seen) && now - reported >= 1000) {
        Logf("seen=%llu accepted=%llu game=%016llX handle=%08X on=%u nz=%llu zero=%llu amp=%u/1000 pcm=%u audio=%u err=%08X hh=%llu pad=%llu nz_handle=%08X",
            static_cast<unsigned long long>(seen), static_cast<unsigned long long>(count),
            static_cast<unsigned long long>(seen_program.load()), seen_handle.load(), Enabled() ? 1u : 0u,
            static_cast<unsigned long long>(nonzero_updates.load()), static_cast<unsigned long long>(zero_updates.load()),
            input_peak.load(), pcm_peak.load(), audio_started.load() ? 1u : 0u, last_audio_error.load(),
            static_cast<unsigned long long>(handheld_nonzero.load()),
            static_cast<unsigned long long>(pad_nonzero.load()), last_nonzero_handle.load());
        previous_count = count; previous_seen = seen; reported = now;
    }
}
void ReportTransport(u64 now) {
    static u64 reported = 0, previous_sent = 0;
    const u64 sent = submitted_frames.load();
    if (!audio_started.load() || sent == previous_sent || now - reported < 10000) return;
    reported = now; previous_sent = sent;
    Logf("audio transport: sent=%llu played=%llu slow=%llu recovered=%llu gap=%u timeouts=%u stream=%u process=%u first=%u process_rc=%08X",
        static_cast<unsigned long long>(sent), static_cast<unsigned long long>(played_frames.load()),
        static_cast<unsigned long long>(slow_refills.load()), static_cast<unsigned long long>(recovered_buffers.load()),
        max_refill_ms.load(), wait_timeouts.load(), stream_gain.load(), process_gain.load(),
        first_process_gain.load(), process_result.load());
}
// Our own process gain must stay 1.0: RyazhTune turns the game down, not us.
void MaintainProcessGain(u64 now) {
    static u64 checked = 0;
    if (!audio_started.load() || now - checked < 5000) return;
    checked = now;
    ::Result rc = audaInitialize();
    if (R_SUCCEEDED(rc)) {
        u64 pid = 0;
        rc = svcGetProcessId(&pid, CUR_PROCESS_HANDLE);
        float gain = 0;
        if (R_SUCCEEDED(rc)) rc = audaGetAudioOutputProcessMasterVolume(pid, &gain);
        if (R_SUCCEEDED(rc) && (!std::isfinite(gain) || gain < 0 || gain > 4))
            rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (R_SUCCEEDED(rc)) {
            u32 unknown = UINT32_MAX;
            first_process_gain.compare_exchange_strong(unknown, static_cast<u32>(std::lround(gain * 1000)));
            if (Enabled() && std::fabs(gain - 1.f) > .001f)
                rc = audaSetAudioOutputProcessMasterVolume(pid, 0, 1.f);
            if (R_SUCCEEDED(rc)) rc = audaGetAudioOutputProcessMasterVolume(pid, &gain);
            if (R_SUCCEEDED(rc)) {
                if (std::isfinite(gain) && gain >= 0 && gain <= 4)
                    process_gain.store(static_cast<u32>(std::lround(gain * 1000)));
                else rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
            }
        }
        audaExit();
    }
    process_result.store(rc);
}

::Result OpenAudio() {
    const ::Result rc = audoutInitialize();
    if (R_FAILED(rc)) return rc;
    if (audoutGetSampleRate() != 48000 || audoutGetChannelCount() != 2 || audoutGetPcmFormat() != PcmFormat_Int16) {
        audoutExit();
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    // RyazhTune adjusts the foreground game's process volume. This output
    // belongs to our sysmodule and keeps its own unity gain.
    const ::Result volume_rc = audoutSetAudioOutVolume(1.f);
    if (R_FAILED(volume_rc)) { audoutExit(); return volume_rc; }
    float actual = 0;
    const ::Result read_rc = audoutGetAudioOutVolume(&actual);
    stream_gain.store(R_SUCCEEDED(read_rc) && std::isfinite(actual) && actual >= 0 && actual <= 4 ?
        static_cast<u32>(std::lround(actual * 1000)) : UINT32_MAX);
    submitted_frames.store(0); played_frames.store(0); slow_refills.store(0);
    max_refill_ms.store(0); wait_timeouts.store(0);
    return 0;
}
bool Ours(const AudioOutBuffer* buffer) {
    for (const auto& candidate : buffers) if (buffer == &candidate) return true;
    return false;
}
::Result PlayAudio() {
    const ::Result opened = OpenAudio();
    if (R_FAILED(opened)) return opened;
    auto cleanup = SCOPE_GUARD { audio_started.store(false); audoutStopAudioOut(); audoutExit(); };
    ryz::rumble::Synth synth(tone_hz.load());
    const auto fill = [&](AudioOutBuffer& buffer) -> ::Result {
        const u64 now = Now();
        if (synth.Frequency() != tone_hz.load()) synth.SetFrequency(tone_hz.load());
        auto* pcm = static_cast<s16*>(buffer.buffer);
        synth.Render(pcm, Frames, NextLevels(now), 1000);
        MeasurePcm(pcm, Frames * 2);
        armDCacheFlush(pcm, buffer.data_size);
        const ::Result rc = audoutAppendAudioOutBuffer(&buffer);
        if (R_SUCCEEDED(rc)) submitted_frames.fetch_add(Frames);
        return rc;
    };
    for (unsigned i = 0; i < BufferCount; ++i) {
        buffers[i] = {};
        buffers[i].buffer = samples[i];
        buffers[i].buffer_size = sizeof(samples[i]);
        buffers[i].data_size = Frames * 2 * sizeof(s16);
        const ::Result rc = fill(buffers[i]);
        if (R_FAILED(rc)) return rc;
    }
    ::Result rc = audoutStartAudioOut();
    if (R_FAILED(rc)) return rc;
    audio_started.store(true);
    last_audio_error.store(0);
    Logf("audio started: %u Hz, %u x %u frames, antiphase", synth.Frequency(), BufferCount, Frames);
    u64 quiet_since = 0, last_refill = Now(), last_probe = last_refill;
    while (true) {
        AudioOutBuffer* released = nullptr;
        u32 count = 0;
        rc = audoutWaitPlayFinish(&released, &count, 25'000'000ULL);
        const bool timed_out = R_VALUE(rc) == KERNELRESULT(TimedOut);
        if (timed_out) { wait_timeouts.fetch_add(1); released = nullptr; count = 0; }
        else if (R_FAILED(rc)) return rc;
        // One wake can stand for several finished buffers. Take all of them:
        // a buffer left behind never comes back, and once all are left behind
        // the stream goes silent for good.
        unsigned refilled = 0;
        while (true) {
            if (count && released) {
                if (!Ours(released)) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
                rc = fill(*released);
                if (R_FAILED(rc)) return rc;
                ++refilled;
            }
            released = nullptr; count = 0;
            rc = audoutGetReleasedAudioOutBuffer(&released, &count);
            if (R_FAILED(rc)) return rc;
            if (!count) break;
        }
        const u64 now = Now();
        if (refilled) {
            if (refilled > 1) recovered_buffers.fetch_add(refilled - 1);
            const u64 gap = now - last_refill;
            RaisePeak(max_refill_ms, static_cast<u32>(std::min<u64>(gap, UINT32_MAX)));
            if (gap > (BufferCount - 1) * BlockMs) slow_refills.fetch_add(1);
            last_refill = now;
        } else if (now - last_refill > 1000) {
            // Nothing finished for a second: reopen instead of waiting forever.
            return KERNELRESULT(TimedOut);
        } else if (!timed_out) {
            // A wake without a buffer: never spin at this priority.
            os::SleepThread(TimeSpan::FromMilliSeconds(1));
        }
        if (now - last_probe >= 1000) {
            u64 played = 0;
            if (R_SUCCEEDED(audoutGetAudioOutPlayedSampleCount(&played))) played_frames.store(played);
            last_probe = now;
        }
        const bool sounding = Enabled() && OutputAllowed() && MixerActive(now);
        if (!WantStream(now) && !sounding && synth.Silent()) {
            if (!quiet_since) quiet_since = now;
            if (now - quiet_since >= 500) return 0;
        } else {
            quiet_since = 0;
        }
    }
}
void AudioMain(void*) {
    Log("audio thread entered");
    while (true) {
        if (!WantStream(Now())) {
            os::TimedWaitEvent(std::addressof(wake_event), TimeSpan::FromSeconds(1));
            continue;
        }
        const ::Result rc = PlayAudio();
        last_audio_error.store(rc);
        if (R_FAILED(rc)) { Log("audio error", rc); os::SleepThread(TimeSpan::FromMilliSeconds(200)); }
        else Log("audio stream closed: idle");
    }
}
}

SessionTicket::SessionTicket() { live_sessions.fetch_add(1); }
SessionTicket::~SessionTicket() { live_sessions.fetch_sub(1); }
bool HaveSessionRoom(unsigned reserve) {
    static std::atomic<bool> reported{false};
    const bool room = live_sessions.load() + reserve < SessionCapacity;
    if (!room && !reported.exchange(true)) Logf("sessions: %u of %u in use, new clients pass through natively", live_sessions.load(), SessionCapacity);
    return room;
}

void MaintainRuntime() {
    // Called only by the control worker. SD access and per-process mixer
    // requests never run on the audio or HID paths.
    const u64 now = Now();
    MaintainConfig(now);
    MaintainProcessGain(now);
    if (LogEnabled()) {
        static u64 flushed = 0;
        ReportCommands(now);
        ReportTransport(now);
        if (now - flushed >= 500) { flushed = now; FlushLog(); }
    }
}
void SetOutputTarget(AudioTarget target) {
    if (target == AudioTarget_Invalid) return;
    const bool speaker = target == AudioTarget_Speaker;
    if (output_speaker.exchange(speaker) != speaker) {
        Logf("audio output target %u: haptics %s", static_cast<u32>(target),
            speaker || !speaker_only.load() ? "play" : "muted (not the speaker)");
        if (speaker) Wake();
    }
}

bool Enabled() { return lite.load() && enabled.load(); }
bool IsLite() { return lite.load(); }
void ObserveCommand(u64 program, u32 handle) {
    seen_program.store(program); seen_handle.store(handle); seen_commands.fetch_add(1);
}
void ObserveProbe(u32 result) { last_probe_result.store(result); probe_count.fetch_add(1); }
void ObserveClient(u64 program, bool accepted) {
    queried_program.store(program); client_queries.fetch_add(1);
    if (accepted) client_accepted.fetch_add(1);
}
ryz::rumble::ClientStatus GetClientStatus() {
    return {client_queries.load(), client_accepted.load(), queried_program.load(), session_program.load()};
}
ryz::rumble::SignalStatus GetSignalStatus() {
    return {signal_program.load(), nonzero_updates.load(), zero_updates.load(), input_peak.load(), pcm_peak.load()};
}
void SetMitmResult(u32 result) { mitm_result.store(result); }
ryz::rumble::DebugStatus GetDebugStatus() {
    return {seen_commands.load(), commands.load(), seen_program.load(), session_program.load(),
        seen_handle.load(), (IsLite() ? 1u : 0u) | (Enabled() ? 2u : 0u) |
        (audio_started.load() ? 4u : 0u) | (thread_started.load() ? 8u : 0u),
        last_audio_error.load(), mitm_result.load(), active_clients.load(), ModuleVersion,
        {probe_count.load(), last_probe_result.load()}};
}
ryz::rumble::AudioTransportStatus GetAudioTransportStatus() {
    return {submitted_frames.load(), played_frames.load(), slow_refills.load(), stream_gain.load(),
        process_gain.load(), first_process_gain.load(), process_result.load(), max_refill_ms.load(), wait_timeouts.load()};
}
void Initialize() {
    os::InitializeEvent(std::addressof(wake_event), false, os::EventClearMode_AutoClear);
    SetSysProductModel model = SetSysProductModel_Invalid;
    const ::Result rc = setsysGetProductModel(&model);
    setsysExit();
    lite.store(R_SUCCEEDED(rc) && model == SetSysProductModel_Hoag);
    Logf("module %u starting: product model %u, rc %08X, %s", ModuleVersion, static_cast<u32>(model), rc,
        IsLite() ? "Switch Lite" : "not a Switch Lite");
    if (IsLite()) ReloadConfig();
}
void StandDown() {
    // boot2 declared these from mitm.lst before starting us. Until the
    // declaration is cleared every client of the service waits for us.
    for (const char* name : {"audctl", "ovln:rcv"}) {
        const auto service = sm::ServiceName::Encode(name);
        Result rc = sm::WaitService(service);
        if (R_SUCCEEDED(rc)) rc = sm::mitm::ClearFutureMitm(service);
        Logf("%s: future MITM cleared: %08X", name, rc.GetValue());
    }
    Log("no Lite speakers to drive: module exits");
    FlushLog();
    svcExitProcess();
    __builtin_unreachable();
}
void StartAudio() {
    // Above the HID server (kernel 43) and the control worker: a late refill
    // is an audible gap. The thread only renders 5 ms blocks and waits.
    constexpr s32 priority = os::HighestThreadPriority + 10;
    static_assert(priority >= os::HighestThreadPriority && priority <= os::LowestThreadPriority,
        "Stratosphere uses user thread priorities, not Horizon kernel priorities");
    const Result rc = os::CreateThread(&audio_thread, AudioMain, nullptr, audio_stack, sizeof(audio_stack), priority, 3);
    Log("create audio thread", rc.GetValue());
    if (R_SUCCEEDED(rc)) { os::SetThreadNamePointer(&audio_thread, "RyzRumbleAudio"); os::StartThread(&audio_thread); thread_started.store(true); }
    else { enabled.store(false); }
}
void SessionOpened(u64 process, u64 program, bool application) {
    session_program.store(program);
    bool added_application = false;
    {
        std::scoped_lock lk(mixer_mutex);
        Client* slot = nullptr;
        for (auto& client : clients) if (client.references && client.process == process) { slot = &client; break; }
        if (!slot) for (auto& client : clients) if (!client.references) {
            client = {process, 0, application};
            added_application = application;
            slot = &client;
            break;
        }
        if (!slot) return;
        ++slot->references;
    }
    active_clients.fetch_add(1);
    if (added_application) { application_clients.fetch_add(1); Wake(); }
}
void SessionClosed(u64 process) {
    std::scoped_lock lk(mixer_mutex);
    for (auto& client : clients) if (client.references && client.process == process) {
        active_clients.fetch_sub(1);
        if (--client.references == 0) {
            mixer.StopOwner(process);
            if (client.application) application_clients.fetch_sub(1);
            client = {};
        }
        return;
    }
}
bool Publish(u64 process, u64 program, const u32* handles, const ryz::rumble::Value* values, const bool* render, size_t count) {
    const u64 now = Now();
    {
        std::scoped_lock lk(mixer_mutex);
        if (!mixer.Apply(process, handles, values, render, count, now, Rules())) return false;
    }
    if (signal_program.load() != program) {
        signal_program.store(program); nonzero_updates.store(0); zero_updates.store(0);
        input_peak.store(0); pcm_peak.store(0);
        handheld_nonzero.store(0); pad_nonzero.store(0); last_nonzero_handle.store(0);
    }
    bool sounding = false;
    for (size_t i = 0; i < count; ++i) if (ryz::rumble::IsRenderable(handles[i])) {
        const float amplitude = ryz::rumble::Amplitude(values[i]);
        if (amplitude > 0) {
            nonzero_updates.fetch_add(1); last_nonzero_handle.store(handles[i]);
            if (ryz::rumble::IsVirtual(handles[i])) handheld_nonzero.fetch_add(1);
            else pad_nonzero.fetch_add(1);
            if (!render || render[i]) sounding = true;
        } else zero_updates.fetch_add(1);
        RaisePeak(input_peak, static_cast<u32>(std::lround(amplitude * 1000.f)));
    }
    if (sounding) {
        warm_until.store(now + WarmMs);
        if (!audio_started.load()) Wake();
    }
    last_program.store(program); commands.fetch_add(1);
    return true;
}
ryz::rumble::Value Actual(u64 process, u32 handle) {
    std::scoped_lock lk(mixer_mutex);
    return mixer.Actual(process, handle);
}
}
