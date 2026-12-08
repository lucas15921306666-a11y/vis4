#pragma once
// PortableFan V9.3 SERIALIZED MOMENTARY POWER / MODE CYCLE
// Waveshare ESP32-S3-Touch-AMOLED-1.8 V2 (CO5300).
// Control type limitation: ONE KEY line cannot simultaneously provide native
// long-hold instant-off + actual three-mode cycling while held.
// External POWER (A) on GPIO41, external MODE (formerly BOOST, B) on GPIO42.
// The last V7.2 version used IO42 / IO16; V8 uses IO41 / IO42.
// Each external button connects between its assigned GPIO and ESP32 GND.
// GPIO42 may be an onboard audio/I2S signal on some revisions; audio is NOT used
// by this firmware. Verify the IO42 solder pad exists on your exact V2 board.
// If GPIO42 is unavailable, GPIO0 (BOOT, startup caveat) is a fallback only.
#define FAN_BUTTON_A_GPIO 41   // POWER external switch -> IO41 and ESP32 GND
#define FAN_BUTTON_B_GPIO 42   // MODE external switch -> IO42 and ESP32 GND
#define FAN_DRIVER_KEY_GPIO 18 // Ceksezx PWM control via 1k (not motor PWM!)

// User has been testing Ceksezx switching, so enabled in V8.
// Set 0 for display-only safety tests; verify wiring before use.
// 0 = screen + buttons + state machine only; 1 = actual MOSFET KEY pulses.
#define FAN_ENABLE_MOSFET_KEY 1
#define FAN_ENABLE_BUTTON_INPUT 1

// Original one-key controller supports: OFF->wake after sleep (single tap),
// OFF->ON (double tap), ON short tap changes 3 speeds, ON long hold stops,
// OFF long hold = native momentary HIGH, release=stop.
// Pick one ORIGINAL-DRIVER bridge strategy:
// LATCHED: actual 3-mode speed clicks; A release starts a 1100ms stop KEY hold.
// NATIVE_HOLD: A press holds original KEY, release instantly releases KEY;
//              motor physically runs HIGH only, MODE changes UI ONLY.
#define FAN_BRIDGE_LATCHED 1
#define FAN_BRIDGE_NATIVE_HOLD 2
#define FAN_DRIVER_BRIDGE_MODE FAN_BRIDGE_LATCHED

// On initial boot or after this much time since POWER RELEASE, start on THIS SAME hold
// with 3 KEY pulses: 1 wake tap, wait guard, then the ordinary double tap.
// No separate POWER tap/release is required. Hardware sleep cannot be sensed.
// NOTE: this applies to LATCHED bridge; NATIVE_HOLD uses wake + continuous hold.
#define FAN_DRIVER_SLEEP_ASSUME_MS 5000   // 5s after POWER release, start uses 3 pulses
#define FAN_DRIVER_WAKE_GUARD_MS 200      // pause after wake pulse before 2 start pulses

// Initial mode after double-click is assumed ECO (0), not verified.
// All pulse timing must be calibrated to your exact original driver.
#define FAN_DRIVER_START_MODE 0
#define FAN_DRIVER_TAP_MS 20
#define FAN_DRIVER_DOUBLE_GAP_MS 50
#define FAN_DRIVER_STOP_HOLD_MS 1100
#define FAN_DRIVER_SETTLE_MS 20

// V9.3 anti-race measures. Faster than this (after debounce) never sends KEY
// pulses; 150ms avoids accidental double-clicks from a quick POWER tap.
#define FAN_POWER_ARM_MS 150
// The original driver must see a released KEY after the 1100ms long stop before
// another double click; pending POWER press is handled AFTER this guard.
#define FAN_DRIVER_STOP_RECOVERY_MS 400

// Both external keys are active LOW. POWER reacts on press/release,
// MODE cycles on press edge once; debounce is not a long-press threshold.
#define FAN_DEBOUNCE_MS 35

// Display: screen ON initially. ANY touch/A/B wakes. No interaction 60s ->
// bsp_display_brightness_set(0). ESP32, touch, motor logic remain running.
#define FAN_SCREEN_BRIGHTNESS 80
#define FAN_SCREEN_TIMEOUT_MS 60000
#define FAN_TOUCH_POLL_MS 30
#define FAN_UI_PERIOD_MS 125
// 1=original small two-digit artwork shows selected 01 ECO / 02 NORMAL / 03 BOOST.
// 0=preserve old fixed opening digit 01.
#define FAN_UI_MODE_DIGITS 1

// Legacy optional 2S ADC disabled; fan SOC is simulated. If later restored,
// a 100k/47k divider on BMS P+ and P-, + optional 100nF input capacitor.
// GPIO17 MUST NOT be wired to the MOSFET KEY gate in this profile.
#define FAN_ENABLE_BATTERY_ADC 0
#define FAN_BAT_ADC_UNIT ADC_UNIT_2
#define FAN_BAT_ADC_CHANNEL ADC_CHANNEL_6
#define FAN_DIVIDER_R_TOP 100000.0f
#define FAN_DIVIDER_R_BOTTOM 47000.0f
#define FAN_BATTERY_PERIOD_MS 1500
#define FAN_DEMO_BATTERY_PERCENT 99

// ===== V8 Fake fan battery =====
// 99% -> 0% in 180 seconds of continuous selected BOOST while POWER held.
// The UI timer is requested-state based, not actual power feedback.
#define FAN_FAKE_BOOST_EMPTY_MS 180000
#define FAN_FAKE_ECO_FACTOR 0.35f
#define FAN_FAKE_NORMAL_FACTOR 0.65f
#define FAN_FAKE_BOOST_FACTOR 1.00f

// ===== V8 onboard keys =====
// BOOT (GPIO0): short = next fake SOC preset 99->22->10->99.
// BOOT held >= 1500ms: fallback debug enter/exit.
// PWR button: AXP2101 POWERON short-press IRQ = debug enter/exit.
#define FAN_BOOT_GPIO 0
#define FAN_BOOT_HOLD_DEBUG_MS 1500
#define FAN_PMU_POLL_MS 350

// ===== V8 ESP battery telemetry =====
// AXP2101 I2C 0x34 (onboard): raw VBAT, gauge SOC, charge state.
#define FAN_PMU_POLL_BATT_MS 1500
// For 150mAh 1S cell, conservative preliminary charge current limit.
// Verify battery datasheet and actual reading BEFORE battery + USB.
#define FAN_PMU_CHARGE_CURRENT_MA 50

#if FAN_DRIVER_BRIDGE_MODE != FAN_BRIDGE_LATCHED && FAN_DRIVER_BRIDGE_MODE != FAN_BRIDGE_NATIVE_HOLD
#error "Invalid FAN_DRIVER_BRIDGE_MODE"
#endif
