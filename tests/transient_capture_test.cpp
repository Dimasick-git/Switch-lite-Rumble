#include "../source/rumble_core.hpp"
#include <cassert>
#include <limits>
using namespace ryz::rumble;
constexpr std::uint32_t Left = 0x2004, Right = 0x12004, Pro = 3;
const Value on{.4f, 160, .2f, 320}, off{};
int main() {
    const HoldRules pulse50{3000, 50}, pulse0{3000, 0};
    // An On/Stop pair a millisecond apart is felt for at least min_pulse_ms.
    for (const auto handle : {Left, Right, Pro}) {
        Mixer m;
        assert(m.Apply(1, &handle, &on, nullptr, 1, 100, pulse50));
        assert(m.Apply(1, &handle, &off, nullptr, 1, 101, pulse50));
        assert(m.Actual(1, handle).amp_low == 0);
        assert(m.Held(110, pulse50).left == 0 && m.Held(110, pulse50).right == 0);
        for (std::uint64_t t = 110; t < 150; t += 5) {
            const auto pulse = m.Render(t, pulse50);
            assert((Side(handle) ? pulse.right : pulse.left) > .39f);
            assert((Side(handle) ? pulse.left : pulse.right) == 0);
        }
        const auto after = m.Render(150, pulse50);
        assert(after.left == 0 && after.right == 0);
        assert(!m.Active(150, pulse50));
    }
    // Without the minimum, the pair still reaches exactly one audio block.
    {
        Mixer m;
        assert(m.Apply(1, &Left, &on, nullptr, 1, 100, pulse0));
        assert(m.Apply(1, &Left, &off, nullptr, 1, 101, pulse0));
        assert(m.Active(105, pulse0));
        assert(m.Render(105, pulse0).left > .39f);
        assert(m.Render(110, pulse0).left == 0);
    }
    // A Pro stop in the same batch does not cancel the handheld pulse.
    {
        Mixer m;
        assert(m.Apply(1, &Left, &on, nullptr, 1, 100, pulse0));
        assert(m.Apply(1, &Pro, &off, nullptr, 1, 101, pulse0));
        assert(m.Render(110, pulse0).left > .39f);
        assert(m.Apply(1, &Left, &off, nullptr, 1, 111, pulse0));
        assert(m.Render(120, pulse0).left == 0);
    }
    // A pulse the audio never reached in time is dropped, not played late.
    {
        Mixer m;
        assert(m.Apply(1, &Left, &on, nullptr, 1, 200, pulse50));
        assert(m.Apply(1, &Left, &off, nullptr, 1, 201, pulse50));
        assert(m.Render(351, pulse50).left == 0);
    }
    // A weaker update cannot revive an old strong pulse.
    {
        Mixer m;
        const Value weaker{.1f, 160, .05f, 320};
        assert(m.Apply(1, &Left, &on, nullptr, 1, 100, pulse50));
        assert(m.Render(100, pulse50).left > .39f);
        assert(m.Apply(1, &Left, &weaker, nullptr, 1, 1200, pulse50));
        assert(m.Render(1200, pulse50).left < .11f);
    }
    // A rise inside an effect is emphasised for the minimum, then the held
    // level returns.
    {
        Mixer m;
        const Value strong{.9f, 160, .1f, 320};
        assert(m.Apply(1, &Left, &on, nullptr, 1, 100, pulse50));
        assert(m.Apply(1, &Left, &strong, nullptr, 1, 400, pulse50));
        assert(m.Apply(1, &Left, &on, nullptr, 1, 402, pulse50));
        assert(m.Render(420, pulse50).left > .89f);
        assert(std::abs(m.Render(460, pulse50).left - .4f) < .001f);
    }
    // Another process's stop cannot cancel a pulse.
    {
        Mixer m;
        assert(m.Apply(1, &Left, &on, nullptr, 1, 1300, pulse0));
        assert(m.Apply(2, &Right, &off, nullptr, 1, 1301, pulse0));
        assert(m.Render(1310, pulse0).left > .39f);
    }
    // Reject a malformed batch before it can leave a pulse behind.
    {
        Mixer m;
        const std::uint32_t handles[]{Left, Right};
        const Value invalid[]{on, {std::numeric_limits<float>::quiet_NaN(), 160, 0, 320}};
        assert(!m.Apply(2, handles, invalid, nullptr, 2, 1400, pulse0));
        assert(m.Render(1410, pulse0).left == 0);
        assert(!m.Active(1410, pulse0));
    }
    // A closed process takes its pulse with it.
    {
        Mixer m;
        assert(m.Apply(2, &Left, &on, nullptr, 1, 1500, pulse50));
        m.StopOwner(2);
        assert(m.Render(1510, pulse50).left == 0);
    }
    // A held effect stays held; the pulse changes neither its level nor Stop.
    {
        Mixer m;
        assert(m.Apply(3, &Left, &on, nullptr, 1, 1600, pulse0));
        assert(m.Render(1610, pulse0).left > .39f);
        assert(m.Render(1620, pulse0).left > .39f);
        assert(m.Apply(3, &Left, &off, nullptr, 1, 1621, pulse0));
        assert(m.Render(1630, pulse0).left == 0);
    }
    // A long effect that stops has no tail beyond the pulse minimum.
    {
        Mixer m;
        assert(m.Apply(4, &Left, &on, nullptr, 1, 100, pulse50));
        for (std::uint64_t t = 100; t < 1000; t += 5) assert(m.Render(t, pulse50).left > .39f);
        assert(m.Apply(4, &Left, &off, nullptr, 1, 1000, pulse50));
        assert(m.Render(1001, pulse50).left == 0);
    }
}
