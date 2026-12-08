#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include "../main/fan_board_config.h"
#if defined(TEST_NATIVE)
#undef FAN_DRIVER_BRIDGE_MODE
#define FAN_DRIVER_BRIDGE_MODE FAN_BRIDGE_NATIVE_HOLD
#endif
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_ERROR_CHECK(x) ((void)(x))
#define GPIO_MODE_OUTPUT 1
#define GPIO_PULLUP_DISABLE 0
#define GPIO_PULLDOWN_ENABLE 1
#define GPIO_INTR_DISABLE 0
typedef int gpio_num_t;
typedef struct { uint64_t pin_bit_mask; int mode; int pull_up_en; int pull_down_en; int intr_type; } gpio_config_t;
static int pulses=0;
static int keylevel=0;
static int gpio_set_level(int gpio, int value) { (void)gpio; if (value && !keylevel) ++pulses; keylevel=value; return 0; }
static int gpio_config(const gpio_config_t *cfg) { (void)cfg; return 0; }
static const char *TAG="TEST";
typedef enum {MODE_ECO, MODE_NORMAL, MODE_BOOST} fan_mode_t;
static struct {bool power_on; fan_mode_t selected_mode;} s={false,MODE_ECO};
typedef enum {
    KEY_IDLE, KEY_WAKE_DOWN, KEY_WAKE_SETTLE, KEY_START_DOWN_1,
    KEY_START_BETWEEN, KEY_START_DOWN_2, KEY_STEP_DOWN,
    KEY_STOP_DOWN, KEY_STOP_GUARD, KEY_SETTLE
} key_phase_t;
typedef struct {
    bool hardware_running; // ESTIMATE, not speed/RPM sensing
    int hardware_mode;     // 0=ECO, 1=NORMAL, 2=BOOST (latched bridge only)
    bool wake_needed;     // assumed sleeping after long idle, not measured
    bool native_holding;
    bool stop_pending;      // Latched on any POWER release after starting; never bypass STOP.
    int64_t power_pressed_ms;
    uint32_t power_generation;
    uint32_t active_generation;
    int64_t last_stopped_ms;
    key_phase_t phase;
    int64_t until_ms;
} original_driver_t;
static original_driver_t driver = {
    .hardware_running = false, .hardware_mode = FAN_DRIVER_START_MODE,
    .wake_needed = true, .native_holding = false, .stop_pending = false,
    .power_pressed_ms = 0, .power_generation = 0, .active_generation = 0,
    .last_stopped_ms = -1, .phase = KEY_IDLE, .until_ms = 0
};
static int64_t last_activity_ms = 0;
static bool last_touch_pressed = false;

static void driver_key_set(bool pressed) {
#if FAN_ENABLE_MOSFET_KEY
    gpio_set_level((gpio_num_t)FAN_DRIVER_KEY_GPIO, pressed ? 1 : 0);
#else
    (void)pressed;
#endif
}
static void driver_key_init(void) {
#if FAN_ENABLE_MOSFET_KEY
    gpio_config_t pin = {
        .pin_bit_mask = 1ULL << FAN_DRIVER_KEY_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&pin));
    driver_key_set(false);
    ESP_LOGW(TAG,"GPIO%d KEY bridge active, mode=%d (1=LATCHED,2=NATIVE_HOLD)",
             FAN_DRIVER_KEY_GPIO,FAN_DRIVER_BRIDGE_MODE);
#else
    ESP_LOGW(TAG,"GPIO KEY bridge disabled: all fan controls are UI-only");
#endif
}
static void driver_change_phase(key_phase_t phase,int64_t now,int interval_ms,bool pressed) {
    driver.phase = phase;
    driver.until_ms = now + interval_ms;
    driver_key_set(pressed);
}
static void driver_check_sleep(int64_t now) {
    if (driver.last_stopped_ms >= 0 && !s.power_on &&
        !driver.hardware_running && !driver.wake_needed &&
        now - driver.last_stopped_ms >= FAN_DRIVER_SLEEP_ASSUME_MS) {
        driver.wake_needed = true;
        ESP_LOGI(TAG,"Driver sleep ASSUMED %d ms after POWER release; next hold sends 3 KEY pulses",
                 FAN_DRIVER_SLEEP_ASSUME_MS);
    }
}
// Requests are serialized. In particular, POWER release must not allow a new
// start to overtake a pending double-click, long STOP, or post-STOP guard.
// "hardware_running" remains an estimate: this one-wire board gives no ACK.
static bool driver_start_in_progress(void) {
    return driver.phase == KEY_START_DOWN_1 ||
           driver.phase == KEY_START_BETWEEN ||
           driver.phase == KEY_START_DOWN_2 ||
           driver.phase == KEY_STEP_DOWN;
}
static void driver_note_power_press(int64_t now) {
    driver_check_sleep(now); // call while POWER still logically OFF
    driver.power_pressed_ms = now;
    driver.power_generation++;
    ESP_LOGI(TAG, "POWER accepted gen=%lu; arm=%dms; phase=%d stop_pending=%d",
             (unsigned long)driver.power_generation, FAN_POWER_ARM_MS,
             (int)driver.phase, driver.stop_pending);
}
static void driver_note_power_release(int64_t now) {
    driver.last_stopped_ms = now; // required: 5s counts from external release
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_LATCHED
    if (driver.hardware_running || driver_start_in_progress()) {
        driver.stop_pending = true;
        ESP_LOGI(TAG, "POWER release queued STOP; phase=%d", (int)driver.phase);
    } else {
        ESP_LOGI(TAG, "POWER release before start: nothing to stop");
    }
#else
    // Native hold is released below immediately on next driver_tick.
    (void)now;
#endif
}
static bool driver_power_armed(int64_t now) {
    return s.power_on && now - driver.power_pressed_ms >= FAN_POWER_ARM_MS;
}
static void driver_tick(int64_t now) {
    driver_check_sleep(now);
#if !FAN_ENABLE_MOSFET_KEY
    (void)now;
    return;
#else
    if (driver.phase != KEY_IDLE) {
        if (now < driver.until_ms) return;
        switch (driver.phase) {
            case KEY_WAKE_DOWN:
                // A started wake pulse completes even if POWER is released mid-pulse.
                ESP_LOGI(TAG, "Wake pulse completed (no hardware ACK)");
                driver_change_phase(KEY_WAKE_SETTLE, now, FAN_DRIVER_WAKE_GUARD_MS, false);
                return;
            case KEY_WAKE_SETTLE:
                // New press while waiting must NOT inherit the old press's start.
                driver.phase = KEY_IDLE;
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_LATCHED
                if (driver_power_armed(now) && !driver.stop_pending &&
                    driver.power_generation == driver.active_generation) {
                    ESP_LOGI(TAG, "Wake guard done -> double-click START same generation");
                    driver_change_phase(KEY_START_DOWN_1, now, FAN_DRIVER_TAP_MS, true);
                } else {
                    ESP_LOGI(TAG, "Wake guard: old POWER request abandoned");
                    driver_key_set(false);
                }
                return;
#else
                // Normal idle logic will resume native hold only for a current press.
                driver_key_set(false);
                return;
#endif
            case KEY_START_DOWN_1:
                // IMPORTANT: once double-click starts, finish BOTH taps atomically.
                // Canceling after one tap can accidentally change mode on a running
                // original board. If POWER was released, STOP will follow.
                driver_change_phase(KEY_START_BETWEEN, now, FAN_DRIVER_DOUBLE_GAP_MS, false);
                return;
            case KEY_START_BETWEEN:
                driver_change_phase(KEY_START_DOWN_2, now, FAN_DRIVER_TAP_MS, true);
                return;
            case KEY_START_DOWN_2:
                driver.hardware_running = true; // only an estimate
                driver.hardware_mode = FAN_DRIVER_START_MODE;
                if (!s.power_on || driver.power_generation != driver.active_generation) {
                    driver.stop_pending = true;
                }
                ESP_LOGI(TAG, "Atomic double-click finished; predicted mode=%d, stop_pending=%d",
                         driver.hardware_mode, driver.stop_pending);
                driver_change_phase(KEY_SETTLE, now, FAN_DRIVER_SETTLE_MS, false);
                return;
            case KEY_STEP_DOWN:
                driver.hardware_mode = (driver.hardware_mode + 1) % 3;
                ESP_LOGI(TAG, "Mode tap done; estimated mode=%d", driver.hardware_mode);
                driver_change_phase(KEY_SETTLE, now, FAN_DRIVER_SETTLE_MS, false);
                return;
            case KEY_STOP_DOWN:
                driver.hardware_running = false; // only an estimate
                driver.hardware_mode = FAN_DRIVER_START_MODE;
                driver.stop_pending = false;
                ESP_LOGI(TAG, "Long STOP finished; enforcing %dms quiet recovery gap",
                         FAN_DRIVER_STOP_RECOVERY_MS);
                driver_change_phase(KEY_STOP_GUARD, now, FAN_DRIVER_STOP_RECOVERY_MS, false);
                return;
            case KEY_STOP_GUARD:
                driver.phase = KEY_IDLE;
                driver_key_set(false);
                ESP_LOGI(TAG, "STOP guard complete; next held POWER may start");
                break;
            case KEY_SETTLE:
                driver.phase = KEY_IDLE;
                driver_key_set(false);
                break;
            default:
                driver.phase = KEY_IDLE;
                driver_key_set(false);
                break;
        }
    }
    if (driver.phase != KEY_IDLE) return;
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_NATIVE_HOLD
    // Direct native hold runs HIGH only, but real KEY release is immediate.
    // Avoid 20-ms accidental presses; only start after arm threshold.
    if (driver.native_holding && !s.power_on) {
        driver.native_holding = false;
        driver.hardware_running = false;
        driver_key_set(false);
        ESP_LOGI(TAG, "Native KEY released on POWER release");
        return;
    }
    if (!driver_power_armed(now) || driver.native_holding) return;
    if (driver.wake_needed) {
        driver.wake_needed = false;
        driver.active_generation = driver.power_generation;
        driver_change_phase(KEY_WAKE_DOWN, now, FAN_DRIVER_TAP_MS, true);
        return;
    }
    driver.native_holding = true;
    driver.hardware_running = true;
    driver.hardware_mode = 2;
    driver_key_set(true);
    ESP_LOGI(TAG, "Native KEY held; physical mode is HIGH only");
#else
    // A release is sticky: it ALWAYS completes STOP before any next START.
    // A new POWER press during a STOP is remembered and starts only afterward.
    if (driver.stop_pending) {
        if (driver.hardware_running) {
            ESP_LOGI(TAG, "Queued STOP -> long KEY hold %dms", FAN_DRIVER_STOP_HOLD_MS);
            driver_change_phase(KEY_STOP_DOWN, now, FAN_DRIVER_STOP_HOLD_MS, true);
            return;
        }
        driver.stop_pending = false;
    }
    if (driver_power_armed(now) && !driver.hardware_running) {
        driver.active_generation = driver.power_generation;
        if (driver.wake_needed) {
            driver.wake_needed = false;
            ESP_LOGI(TAG, "POWER armed -> WAKE + double-click (3 taps)");
            driver_change_phase(KEY_WAKE_DOWN, now, FAN_DRIVER_TAP_MS, true);
        } else {
            ESP_LOGI(TAG, "POWER armed -> double-click (2 taps)");
            driver_change_phase(KEY_START_DOWN_1, now, FAN_DRIVER_TAP_MS, true);
        }
        return;
    }
    if (s.power_on && driver.hardware_running &&
        driver.hardware_mode != (int)s.selected_mode) {
        driver_change_phase(KEY_STEP_DOWN, now, FAN_DRIVER_TAP_MS, true);
    }
#endif
#endif
}

static void reset_driver(void) {
  s.power_on=false; s.selected_mode=MODE_ECO;
  driver=(original_driver_t){.hardware_running=false,.hardware_mode=0,.wake_needed=true,.native_holding=false,
    .stop_pending=false,.power_pressed_ms=0,.power_generation=0,.active_generation=0,.last_stopped_ms=-1,.phase=KEY_IDLE,.until_ms=0};
  pulses=0;keylevel=0;
}
static void hold_press(int64_t t) {assert(!s.power_on); driver_note_power_press(t);s.power_on=true;}
static void hold_release(int64_t t) {assert(s.power_on);s.power_on=false;driver_note_power_release(t);}
static void run(int64_t begin, int64_t end) {for(int64_t t=begin; t<end; ++t)driver_tick(t);}
static void check(bool v,const char*reason){if(!v){fprintf(stderr,"FAIL: %s\n",reason);assert(v);}}
int main(void) {
  reset_driver(); driver_key_init();
  hold_press(0);run(0,90);hold_release(90);run(90,1800);
  check(pulses==0,"sub-150ms POWER tap must not emit MOSFET pulse");
  check(!driver.hardware_running && !keylevel,"short tap must leave KEY off");

  reset_driver();hold_press(0);run(0,720);
#if FAN_DRIVER_BRIDGE_MODE==FAN_BRIDGE_LATCHED
  check(pulses==3 && driver.hardware_running,"initial held POWER does WAKE+2 START");
  hold_release(720);run(720,850);hold_press(850);run(850,1800);
  check(pulses==4,"during STOP_HOLD must not send new START pulse");
  check(driver.hardware_running && keylevel,"STOP_HOLD in progress even when re-pressed");
  run(1800,2900);
  check(driver.hardware_running && pulses==6,"held second press starts only after STOP+guard");
  check(!driver.stop_pending,"stop queue cleared after completing stop");
  hold_release(2900);run(2900,4800);
  check(!driver.hardware_running && !keylevel,"second release completed STOP");

  reset_driver();hold_press(0);run(0,190);hold_release(190);run(190,900);
  check(pulses==1 && !driver.hardware_running,"release during WAKE prevents START");
  hold_press(900);run(900,990);hold_release(990);run(990,1450);
  check(pulses==1,"new too-short POWER during wake guard cannot take over stale generation");

  reset_driver();driver.wake_needed=false;hold_press(0);run(0,180); // first START tap already done, now double-gap
  check(pulses==1,"first of 2 START taps emitted");
  hold_release(180);run(180,2400);
  check(pulses==3,"release mid double-click completes pair then STOP");
  check(!driver.hardware_running && !keylevel,"release mid-start must reach OFF");

  reset_driver();hold_press(0);run(0,740);s.selected_mode=MODE_BOOST;run(740,900);
  check(pulses==5 && driver.hardware_mode==2,"MODE cycles two complete taps to BOOST");
  hold_release(900);run(900,2400);
  check(!driver.hardware_running && driver.hardware_mode==0,"STOP clears estimated speed");
  hold_press(2400);run(2400,2900);check(driver.hardware_running,"second run after STOP should work");

  reset_driver();hold_press(0);run(0,750);hold_release(750);run(750,2400);
  // after >5s since external release, next held POWER starts with 3 pulses
  hold_press(6000);run(6000,6800);
  check(pulses==7,"sleep threshold triples start after previous 3 + stop1");
#else
  check(pulses==2 && driver.hardware_running && keylevel,"native hold uses WAKE pulse followed by continuous hold");
  hold_release(720);run(720,735);
  check(!driver.hardware_running && !keylevel,"native release stops immediately");
#endif
  puts("PASS V9.3 serialized driver state machine");return 0;
}
