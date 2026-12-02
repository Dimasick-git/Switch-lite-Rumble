#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ryz::rumble {
struct Value { float amp_low, freq_low, amp_high, freq_high; };
struct alignas(8) Single { std::uint32_t handle; Value value; std::uint32_t pad; std::uint64_t aruid; };
struct alignas(8) DeviceQuery { std::uint32_t handle, pad; std::uint64_t aruid; };
struct DeviceInfo { std::uint32_t type, position; };
static_assert(sizeof(Value) == 16 && sizeof(Single) == 32 && offsetof(Single, aruid) == 24);
static_assert(sizeof(DeviceQuery) == 16 && sizeof(DeviceInfo) == 8);

inline bool IsVirtual(std::uint32_t handle) {
    const auto style = handle & 0xff;
    const auto player = (handle >> 8) & 0xff;
    const auto side = (handle >> 16) & 0xff;
    return style == 4 && (player == 0x20 || player == 0) && side < 2 && (handle >> 24) == 0;
}
inline unsigned Side(std::uint32_t handle) { return (handle >> 16) & 1; }
// Standard HD-rumble handles that can be played on the Lite speakers. Only
// IsVirtual handles are always consumed; the rest only while no real motor is mounted.
inline bool IsRenderable(std::uint32_t handle) {
    const unsigned style = handle & 0xff, player = (handle >> 8) & 0xff;
    const unsigned side = (handle >> 16) & 0xff;
    const bool supported_style = (style >= 3 && style <= 7) || style == 0x20 || style == 0x21;
    return supported_style && (player < 8 || player == 0x20) &&
        side < 2 && (handle >> 24) == 0 &&
        (style != 6 || side == 0) && (style != 7 || side == 1);
}
inline bool Valid(const Value& v) {
    return std::isfinite(v.amp_low) && std::isfinite(v.amp_high) &&
           std::isfinite(v.freq_low) && std::isfinite(v.freq_high) &&
           v.amp_low >= 0 && v.amp_low <= 1 && v.amp_high >= 0 && v.amp_high <= 1 &&
           v.freq_low >= 0 && v.freq_high >= 0;
}
inline float Amplitude(const Value& v) { return std::max(v.amp_low, v.amp_high); }

struct Levels { float left = 0, right = 0; };

// A real motor keeps the last value until the game sends another one, and the
// system silences it when the game loses focus. We cannot see focus, so:
//  - a value is held until it changes, up to max_hold_ms (0 = no limit);
//  - a game that streams commands (a run of gaps under RunGapMs lasting at
//    least StreamMs) and then goes quiet was suspended: its values stop after
//    max(StreamQuietMs, 8 gaps);
//  - every rise in level is played for at least min_pulse_ms, so an On/Stop
//    pair a few milliseconds apart is still felt (0 = only until the next block).
struct HoldRules {
    unsigned max_hold_ms = 3000;
    unsigned min_pulse_ms = 50;
};

class Mixer {
public:
    static constexpr unsigned MaxClients = 6;
    static constexpr unsigned MaxEntries = 16;
    static constexpr std::uint64_t RunGapMs = 100;
    static constexpr std::uint64_t StreamMs = 1000;
    static constexpr std::uint64_t StreamQuietMs = 250;
    // A pulse the audio never got to (stream still opening) is dropped once
    // it is this late: a blip long after the event is no feedback.
    static constexpr std::uint64_t PulseLateMs = 100;
private:
    struct Entry { std::uint32_t handle = 0; Value value{}; bool render = false; bool used = false; };
    struct Pulse { float level = 0; std::uint64_t until = 0; bool rendered = true; };
    struct Client {
        std::uint64_t process = 0;
        std::uint64_t last = 0;      // time of the last command
        std::uint64_t run_start = 0; // first command of the current run of close commands
        std::uint64_t gap = 0;       // smoothed gap inside the run, 0 outside a run
        Entry entries[MaxEntries]{};
        float level[2]{};
        Pulse pulses[2]{};
        bool used = false;
    };
    std::array<Client, MaxClients> clients{};
    static bool Pending(const Pulse& p, std::uint64_t now) {
        if (p.level <= 0) return false;
        if (now < p.until) return true;
        return !p.rendered && now <= p.until + PulseLateMs;
    }

    Client* Find(std::uint64_t process) {
        for (auto& c : clients) if (c.used && c.process == process) return &c;
        return nullptr;
    }
    const Client* Find(std::uint64_t process) const {
        for (const auto& c : clients) if (c.used && c.process == process) return &c;
        return nullptr;
    }
    Client& Allocate(std::uint64_t process) {
        Client* slot = nullptr;
        for (auto& c : clients) if (!c.used) { slot = &c; break; }
        if (!slot) {
            // Evict the client that has been quiet the longest.
            slot = &clients[0];
            for (auto& c : clients) if (c.last < slot->last) slot = &c;
        }
        *slot = Client{};
        slot->process = process;
        slot->used = true;
        return *slot;
    }
    static Entry* EntryFor(Client& c, std::uint32_t handle) {
        Entry* free_slot = nullptr;
        Entry* silent = nullptr;
        for (auto& e : c.entries) {
            if (e.used && e.handle == handle) return &e;
            if (!e.used && !free_slot) free_slot = &e;
            if (e.used && Amplitude(e.value) == 0 && !silent) silent = &e;
        }
        Entry* e = free_slot ? free_slot : silent ? silent : &c.entries[0];
        *e = Entry{};
        e->handle = handle;
        e->used = true;
        return e;
    }
    static void Recompute(Client& c) {
        c.level[0] = c.level[1] = 0;
        for (const auto& e : c.entries) if (e.used && e.render)
            c.level[Side(e.handle)] = std::max(c.level[Side(e.handle)], Amplitude(e.value));
    }
    static bool Stale(const Client& c, std::uint64_t now, const HoldRules& rules) {
        const std::uint64_t quiet = now > c.last ? now - c.last : 0;
        if (rules.max_hold_ms && quiet > rules.max_hold_ms) return true;
        if (c.gap && c.last - c.run_start >= StreamMs && quiet > std::max<std::uint64_t>(StreamQuietMs, 8 * c.gap)) return true;
        return false;
    }
public:
    // render[i] says whether handle i is played on the speakers (no real motor
    // takes it). The value is stored either way, for GetActual.
    bool Apply(std::uint64_t process, const std::uint32_t* handles, const Value* input, const bool* render,
               std::size_t count, std::uint64_t now, const HoldRules& rules) {
        if (!handles || !input || count == 0 || count > MaxEntries) return false;
        bool any = false;
        for (std::size_t i = 0; i < count; ++i) if (IsRenderable(handles[i])) {
            if (!Valid(input[i])) return false;
            any = true;
        }
        if (!any) return false;
        Client* existing = Find(process);
        Client& c = existing ? *existing : Allocate(process);
        if (existing && now >= c.last && now - c.last <= RunGapMs) {
            const std::uint64_t gap = std::max<std::uint64_t>(now - c.last, 1);
            c.gap = c.gap ? (3 * c.gap + gap + 2) / 4 : gap;
        } else {
            c.run_start = now;
            c.gap = 0;
        }
        c.last = now;
        for (std::size_t i = 0; i < count; ++i) {
            if (!IsRenderable(handles[i])) continue;
            Entry& e = *EntryFor(c, handles[i]);
            const float before = e.render ? Amplitude(e.value) : 0.f;
            e.value = input[i];
            e.render = render ? render[i] : true;
            const float level = e.render ? Amplitude(e.value) : 0.f;
            if (level > before + 0.001f) {
                Pulse& p = c.pulses[Side(handles[i])];
                if (!Pending(p, now)) p = Pulse{};
                p.level = std::max(p.level, level);
                p.until = std::max(p.until, now + rules.min_pulse_ms);
                p.rendered = false;
            }
        }
        Recompute(c);
        return true;
    }
    void StopOwner(std::uint64_t process) {
        if (Client* c = Find(process)) *c = Client{};
    }
    void Clear() { clients.fill(Client{}); }
    Value Actual(std::uint64_t process, std::uint32_t handle) const {
        if (const Client* c = Find(process))
            for (const auto& e : c->entries) if (e.used && e.handle == handle) return e.value;
        return Value{};
    }
    // Held levels only (no pulses), for status and idle decisions.
    Levels Held(std::uint64_t now, const HoldRules& rules) const {
        Levels out;
        for (const auto& c : clients) if (c.used && !Stale(c, now, rules)) {
            out.left = std::max(out.left, c.level[0]);
            out.right = std::max(out.right, c.level[1]);
        }
        return out;
    }
    bool Active(std::uint64_t now, const HoldRules& rules) const {
        const Levels held = Held(now, rules);
        if (held.left > 0 || held.right > 0) return true;
        for (const auto& c : clients) if (c.used)
            for (const auto& p : c.pulses) if (Pending(p, now)) return true;
        return false;
    }
    // Levels for the next audio block. A pulse is played at least once, then
    // until its time runs out.
    Levels Render(std::uint64_t now, const HoldRules& rules) {
        Levels out = Held(now, rules);
        float* channels[] = {&out.left, &out.right};
        for (auto& c : clients) {
            if (!c.used) continue;
            for (unsigned side = 0; side < 2; ++side) {
                Pulse& p = c.pulses[side];
                if (Pending(p, now)) *channels[side] = std::max(*channels[side], p.level);
                p.rendered = true;
                if (now >= p.until) p.level = 0;
            }
        }
        return out;
    }
};

// Fixed-frequency carrier, left and right in antiphase. The phase counts
// samples modulo the sample rate, so any whole frequency is exact.
class Synth {
public:
    static constexpr unsigned SampleRate = 48000;
    static constexpr unsigned TableSize = 1024;
private:
    std::uint32_t phase = 0, hz = 225;
    float left = 0, right = 0;
    static const float* Table() {
        static float table[TableSize + 1];
        static bool ready = false;
        if (!ready) {
            for (unsigned i = 0; i <= TableSize; ++i)
                table[i] = static_cast<float>(std::sin(i * (6.2831853071795864769 / TableSize)));
            ready = true;
        }
        return table;
    }
    static float Slew(float current, float target) {
        constexpr float attack = 1.f / 96.f;   // 2 ms to full scale
        constexpr float release = 1.f / 240.f; // 5 ms to silence
        return current < target ? std::min(target, current + attack) : std::max(target, current - release);
    }
public:
    explicit Synth(unsigned frequency = 225) { SetFrequency(frequency); Table(); }
    void SetFrequency(unsigned frequency) { hz = std::clamp(frequency, 40u, 1000u); }
    unsigned Frequency() const { return hz; }
    bool Silent() const { return left == 0 && right == 0; }
    void Render(std::int16_t* pcm, std::size_t frames, Levels target, unsigned strength) {
        const float* table = Table();
        const float scale = 32767.f * (std::min(strength, 1000u) / 1000.f);
        target.left = std::isfinite(target.left) ? std::clamp(target.left, 0.f, 1.f) : 0.f;
        target.right = std::isfinite(target.right) ? std::clamp(target.right, 0.f, 1.f) : 0.f;
        for (std::size_t i = 0; i < frames; ++i) {
            left = Slew(left, target.left); right = Slew(right, target.right);
            float carrier = 0;
            if (left != 0 || right != 0) {
                const float position = phase * (static_cast<float>(TableSize) / SampleRate);
                const unsigned index = std::min(static_cast<unsigned>(position), TableSize - 1);
                const float fraction = position - index;
                carrier = table[index] + (table[index + 1] - table[index]) * fraction;
            }
            pcm[2 * i] = static_cast<std::int16_t>(std::lround(scale * left * carrier));
            pcm[2 * i + 1] = static_cast<std::int16_t>(std::lround(-scale * right * carrier));
            phase += hz;
            if (phase >= SampleRate) phase -= SampleRate;
        }
    }
};
}
