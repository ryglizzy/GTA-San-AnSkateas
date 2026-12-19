// D-pad focus/edges belong to the adapter; hand/animation eligibility belongs
// to the native graph. A chord or menu may not queue a later gameplay gesture.
#pragma once
#include <cstdint>

namespace gesture_input {
inline bool GameplayState(uint32_t state) {
    return (state >= 100 && state <= 105) || (state >= 200 && state <= 202) ||
           (state >= 400 && state <= 405) || (state >= 500 && state <= 503) ||
           (state >= 600 && state <= 602);
}
struct Input { uint8_t held = 0, pressed = 0; };
class Router {
    uint8_t previous_ = 0, suppressed_ = 0;
public:
    Input Update(uint8_t raw, uint8_t assignments, bool ownsInput) {
        raw &= 15;
        const auto pressed = static_cast<uint8_t>(raw & ~previous_);
        previous_ = raw;
        suppressed_ &= raw;
        if (!ownsInput) suppressed_ |= raw;
        const auto held = static_cast<uint8_t>(raw & assignments & ~suppressed_);
        return ownsInput ? Input{held, static_cast<uint8_t>(pressed & held)} : Input{};
    }
};
}
