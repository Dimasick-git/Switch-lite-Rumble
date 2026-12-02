#include "../source/rumble_core.hpp"
#include "../source/handle_routing.hpp"
#include "../source/client_policy.hpp"
#include <cassert>
#include <cstring>
#include <limits>
#include <vector>

using namespace ryz::rumble;
constexpr std::uint32_t Left = 0x00002004, Right = 0x00012004, Pro = 0x00000003;
const Value on{0.4f, 160.f, 0.2f, 320.f}, off{};
const HoldRules rules{3000, 50};

int main() {
    assert(ShouldHookClient(0x010000000000100DULL, false, true)); // Album HBL host
    assert(ShouldHookClient(0x0100000000001000ULL, false, true)); // UI applet range
    assert(ShouldHookClient(0x0100266019B8C000ULL, false, true)); // observed game
    assert(ShouldHookClient(0x03DB12780BD84000ULL, false, true)); // rejected host in alpha8 log
    assert(!ShouldHookClient(0x03DB12780BD84000ULL, false, false));
    assert(ShouldHookClient(0x3FFFFFFFFFFFFFFFULL, false, true));
    assert(!ShouldHookClient(0x4000000000000000ULL, false, true));
    assert(!ShouldHookClient(0x420000000007E51AULL, false, true)); // observed overlay loader
    assert(!ShouldHookClient(0x690000000000000DULL, false, true));
    assert(!ShouldHookClient(0x0100000000000013ULL, false, true)); // HID core
    assert(!ShouldHookClient(0x0100000000002000ULL, false, true));
    assert(!ShouldHookClient(0x4200000000525652ULL, false, true)); // self
    assert(!ShouldHookClient(0x0100266019B8C000ULL, false, false)); // other models
    assert(ShouldHookClient(1, true, true));
    // Games and homebrew keep the stream warm; the HOME menu and applets do not.
    assert(IsApplicationClient(0x01007EF00011E000ULL, false));
    assert(IsApplicationClient(0x03DB12780BD84000ULL, false));
    assert(IsApplicationClient(0x010000000000100DULL, true));
    assert(!IsApplicationClient(0x0100000000001000ULL, false));
    assert(!IsApplicationClient(0x0100000000001003ULL, false));
    assert(!IsApplicationClient(0x420000000007E51AULL, false));

    // Presence is queried per session and ARUID, never inferred from an error.
    HandleRouting routes;
    Route route = Route::Native;
    assert(routes.Lookup(Left, 1, 0, route) && route == Route::Emulated);
    assert(!routes.Lookup(Pro, 1, 0, route));
    routes.Record(Pro, 1, 100, false);
    assert(routes.Lookup(Pro, 1, 349, route) && route == Route::Emulated);
    assert(!routes.Lookup(Pro, 1, 350, route));
    assert(!routes.Lookup(Pro, 2, 101, route));
    assert(!routes.Lookup(Pro, 1, 99, route));
    routes.Record(Pro, 1, 350, true);
    assert(routes.Lookup(Pro, 1, 351, route) && route == Route::Native);
    for (unsigned i=0;i<100;++i) routes.Record(5, i, 400, false);
    assert(routes.Lookup(5, 99, 401, route) && route == Route::Emulated);
    assert(!routes.Lookup(5, 0, 401, route)); // bounded eviction
    assert(IsVirtual(Left) && IsVirtual(Right));
    assert(!IsVirtual(Pro) && !IsVirtual(0x02002004) && !IsVirtual(0x00022004));

    Mixer mixer;
    std::uint32_t handles[]{Left, Right};
    Value values[]{on, on};
    assert(mixer.Apply(1, handles, values, nullptr, 2, 100, rules));
    auto levels = mixer.Render(100, rules);
    assert(std::abs(levels.left - .4f) < .001 && levels.left == levels.right);
    assert(mixer.Actual(2, Left).amp_low == 0 && mixer.Actual(1, Left).freq_low == 160);
    // Independent stop: stopping the left actuator leaves the right running.
    assert(mixer.Apply(1, handles, &off, nullptr, 1, 110, rules));
    levels = mixer.Render(200, rules);
    assert(levels.left == 0 && levels.right > .39f);
    // A value nobody refreshes is held like a real motor holds it: well past
    // the old 1 s cut-off, up to max_hold_ms.
    assert(mixer.Render(1200, rules).right > .39f);
    assert(mixer.Render(3100, rules).right > .39f);
    assert(mixer.Render(3111, rules).right == 0);
    assert(mixer.Render(9000, {0, 50}).right > .39f); // 0 = hold until changed
    // Invalid batches are atomic; a malformed second entry cannot commit the first.
    values[0] = on; values[1].amp_low = std::numeric_limits<float>::quiet_NaN();
    assert(!mixer.Apply(1, handles, values, nullptr, 2, 200, rules));
    assert(mixer.Actual(1, Left).amp_low == 0);
    values[1] = on; values[0].amp_high = 2;
    assert(!mixer.Apply(1, handles, values, nullptr, 2, 200, rules));
    assert(!mixer.Apply(1, handles, values, nullptr, 17, 200, rules));
    assert(!mixer.Apply(1, nullptr, values, nullptr, 2, 200, rules));
    const std::uint32_t unsupported = 9;
    assert(!mixer.Apply(1, &unsupported, &on, nullptr, 1, 200, rules));

    // Several processes mix by maximum. A HOME-menu applet sending zeros (the
    // controller applet does it hundreds of times a second) no longer wipes
    // the game's vibration.
    {
        Mixer m;
        assert(m.Apply(10, &Left, &on, nullptr, 1, 100, rules));
        for (unsigned t = 101; t < 200; ++t) assert(m.Apply(11, &Left, &off, nullptr, 1, t, rules));
        assert(m.Render(200, rules).left > .39f);
        assert(m.Actual(10, Left).amp_low == on.amp_low && m.Actual(11, Left).amp_low == 0);
        // A new game's first event cannot inherit the previous game's other side.
        assert(m.Apply(12, &Left, &on, nullptr, 1, 300, rules));
        assert(m.Actual(12, Right).amp_low == 0);
        m.StopOwner(10); m.StopOwner(12);
        assert(m.Render(400, rules).left == 0);
        assert(m.Actual(10, Left).amp_low == 0);
    }

    // A game that streams commands (per frame or from a vibration player) and
    // then goes quiet was suspended: its value stops after a short wait.
    {
        Mixer m;
        std::uint64_t t = 1000;
        for (; t <= 2200; t += 16) assert(m.Apply(20, &Left, &on, nullptr, 1, t, rules));
        const std::uint64_t last = t - 16;
        assert(m.Render(last + 200, rules).left > .39f);
        assert(m.Render(last + 260, rules).left == 0);
        // It comes back with its next command.
        assert(m.Apply(20, &Left, &on, nullptr, 1, last + 5000, rules));
        assert(m.Render(last + 5001, rules).left > .39f);
    }
    // A burst shorter than a stream keeps the held value (BOTW sends a few
    // close commands for an effect, then holds).
    {
        Mixer m;
        for (std::uint64_t t = 100; t <= 400; t += 30) assert(m.Apply(21, &Left, &on, nullptr, 1, t, rules));
        assert(m.Render(2400, rules).left > .39f);
    }

    // Mounted controllers play their own commands: stored for GetActual, not
    // doubled on the speakers. The Lite's own handles still play.
    {
        Mixer m;
        const std::uint32_t both[]{Left, Pro};
        const Value pair[]{off, on};
        const bool render[]{true, false};
        assert(m.Apply(30, both, pair, render, 2, 100, rules));
        assert(m.Render(110, rules).left == 0);
        assert(m.Actual(30, Pro).amp_low == on.amp_low);
        const bool emulated[]{true, true};
        assert(m.Apply(30, both, pair, emulated, 2, 200, rules));
        assert(m.Render(210, rules).left > .39f);
    }

    // Every renderable style plays on its side.
    for (unsigned player : {0u, 1u, 7u, 0x20u}) {
        for (unsigned style : {3u, 5u, 6u, 7u, 0x20u, 0x21u}) {
            for (unsigned side = 0; side < 2; ++side) {
                if ((style == 6 && side == 1) || (style == 7 && side == 0)) continue;
                const std::uint32_t handle = style | (player << 8) | (side << 16);
                assert(IsRenderable(handle) && !IsVirtual(handle));
                Mixer native;
                assert(native.Apply(3, &handle, &on, nullptr, 1, 100, rules));
                auto rendered = native.Render(100, rules);
                assert((side ? rendered.right : rendered.left) > .39f);
                assert(native.Apply(3, &handle, &off, nullptr, 1, 200, rules));
                rendered = native.Render(200, rules);
                assert(rendered.left == 0 && rendered.right == 0);
            }
        }
    }
    assert(!IsRenderable(0x00000803) && !IsRenderable(0x00020003));
    assert(!IsRenderable(0x00010006) && !IsRenderable(0x00000007));
    assert(!IsRenderable(0x01000003));
    // Malformed native input also cannot partially overwrite a valid batch.
    Mixer mixed;
    const std::uint32_t mixed_handles[]{Left, Pro};
    Value mixed_values[]{on, on};
    assert(mixed.Apply(4, mixed_handles, mixed_values, nullptr, 2, 100, rules));
    mixed_values[0] = off; mixed_values[1].amp_low = 2;
    assert(!mixed.Apply(4, mixed_handles, mixed_values, nullptr, 2, 110, rules));
    assert(mixed.Actual(4, Left).amp_low == on.amp_low);

    // Independent handles can address the same speaker side. A disconnected
    // Pro stop must not erase an active handheld event in the same batch.
    Mixer aliases;
    const std::uint32_t alias_handles[]{Left, Pro};
    Value alias_values[]{on, off};
    assert(aliases.Apply(5, alias_handles, alias_values, nullptr, 2, 100, rules));
    assert(aliases.Render(100, rules).left > .39f);
    assert(aliases.Apply(5, &Pro, &off, nullptr, 1, 110, rules));
    assert(aliases.Render(160, rules).left > .39f);
    assert(aliases.Apply(5, &Left, &off, nullptr, 1, 170, rules));
    assert(aliases.Render(220, rules).left == 0);
    assert(aliases.Actual(5, Left).amp_low == 0);
    assert(aliases.Actual(5, Pro).amp_low == 0);
    alias_values[0]=off; alias_values[1]=on;
    assert(aliases.Apply(5,alias_handles,alias_values,nullptr,2,300,rules));
    assert(aliases.Render(300,rules).left > .39f);
    assert(aliases.Actual(5, Left).amp_low == 0);
    assert(aliases.Actual(5, Pro).amp_low == on.amp_low);
    assert(aliases.Actual(5, 9).amp_low == 0);

    std::vector<std::int16_t> pcm(48000 * 2);
    Synth synth;
    synth.Render(pcm.data(), 48000, {}, 1000);
    for (auto sample : pcm) assert(sample == 0);
    synth.Render(pcm.data(), 48000, {1,1}, 1000);
    int peak = 0;
    for (std::size_t i = 0; i < 48000; ++i) {
        assert(pcm[2*i] == -pcm[2*i+1]);
        peak = std::max(peak, std::abs(static_cast<int>(pcm[2*i])));
    }
    assert(peak >= 32760 && peak <= 32767);
    unsigned rising = 0;
    for (std::size_t i=1;i<48000;++i) {
        if (pcm[2*(i-1)] <= 0 && pcm[2*i] > 0) ++rising;
        assert(pcm[2*i] != -32768);
    }
    assert(rising == 225); // Selected physical carrier, independent of game frequencies.
    // Slew to zero completes within 5 ms; no recurring tone after Stop.
    synth.Render(pcm.data(), 48000, {}, 1000);
    for (std::size_t i = 480; i < pcm.size(); ++i) assert(pcm[i] == 0);
    assert(synth.Silent());
    // Attack reaches full scale within 2 ms.
    synth.Render(pcm.data(), 96, {1,1}, 1000);
    assert(!synth.Silent());
    synth.Render(pcm.data(), 48000, {1,1}, 0);
    for (auto sample : pcm) assert(sample == 0);
    Synth whole, chunked;
    std::vector<std::int16_t> a(9600*2), b(9600*2);
    whole.Render(a.data(), 9600, {.5f, .8f}, 900);
    for (unsigned i = 0; i < 9600; i += 240) chunked.Render(b.data()+2*i, 240, {.5f,.8f}, 900);
    assert(a == b);

    Synth maximum, clamped;
    maximum.Render(a.data(),9600,{1,1},1000);
    clamped.Render(b.data(),9600,{1,1},2000);
    assert(a==b);
    // Out-of-range levels cannot overflow the PCM.
    Synth wild;
    wild.Render(a.data(), 9600, {5.f, std::numeric_limits<float>::quiet_NaN()}, 1000);
    for (std::size_t i = 0; i < 9600; ++i) { assert(a[2*i] != -32768); assert(a[2*i+1] == 0); }
    // Other carriers are exact too.
    for (unsigned hz : {160u, 200u, 250u, 320u}) {
        Synth tone(hz);
        tone.Render(pcm.data(), 48000, {1, 1}, 1000);
        tone.Render(pcm.data(), 48000, {1, 1}, 1000);
        unsigned edges = 0;
        for (std::size_t i = 1; i < 48000; ++i) if (pcm[2*(i-1)] <= 0 && pcm[2*i] > 0) ++edges;
        assert(edges == hz);
    }
    // Wire ABI fixture matching libnx HID 201, including the 24-byte ARUID offset.
    Single packet{Left, on, 0, 0x1122334455667788ULL};
    unsigned char wire[32]; std::memcpy(wire, &packet, sizeof(wire));
    std::uint64_t aruid; std::memcpy(&aruid, wire+24, 8);
    assert(aruid == packet.aruid);
}
