#pragma once

#include <cstdint>
#include <functional>

namespace rf::shims {

// Gamepad button bitmask (matches ArkTS & native InputBridge)
constexpr uint32_t kPadA     = 1u << 0;
constexpr uint32_t kPadB     = 1u << 1;
constexpr uint32_t kPadX     = 1u << 2;
constexpr uint32_t kPadY     = 1u << 3;
constexpr uint32_t kPadLS    = 1u << 4;
constexpr uint32_t kPadRS    = 1u << 5;
constexpr uint32_t kPadL     = 1u << 6;
constexpr uint32_t kPadR     = 1u << 7;
constexpr uint32_t kPadZL    = 1u << 8;
constexpr uint32_t kPadZR    = 1u << 9;
constexpr uint32_t kPadMenu  = 1u << 10;
constexpr uint32_t kPadBack  = 1u << 11;
constexpr uint32_t kPadLeft  = 1u << 12;
constexpr uint32_t kPadUp    = 1u << 13;
constexpr uint32_t kPadRight = 1u << 14;
constexpr uint32_t kPadDown  = 1u << 15;

using PadCallback = std::function<void(uint32_t buttons, float lx, float ly, float rx, float ry)>;

// Starts HarmonyOS GameControllerKit (libohgame_controller.z.so) monitor for Bluetooth/USB controllers.
void gamepad_ohos_start(PadCallback cb);
void gamepad_ohos_reset();
// 0 = unavailable (ArkUI key fallback), 1 = ready (BT/USB waiting), 2 = controller connected
int gamepad_ohos_state();

} // namespace rf::shims
