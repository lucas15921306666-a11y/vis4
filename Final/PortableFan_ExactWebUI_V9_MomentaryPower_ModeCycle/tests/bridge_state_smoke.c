
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#define FAN_ENABLE_MOSFET_KEY 1
#define FAN_DRIVER_KEY_GPIO 18
#define FAN_DRIVER_START_MODE 0
#define FAN_DRIVER_TAP_MS 20
#define FAN_DRIVER_DOUBLE_GAP_MS 50
#define FAN_DRIVER_SETTLE_MS 20
#define FAN_DRIVER_STOP_HOLD_MS 1100
#define FAN_DRIVER_SLEEP_ASSUME_MS 60000
#define FAN_DRIVER_WAKE_GUARD_MS 400
#define FAN_BRIDGE_LATCHED 1
#define FAN_BRIDGE_NATIVE_HOLD 2
#ifndef FAN_DRIVER_BRIDGE_MODE
#define FAN_DRIVER_BRIDGE_MODE FAN_BRIDGE_LATCHED
#endif
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_ERROR_CHECK(x) ((void)0)
#define GPIO_MODE_OUTPUT 1
#define GPIO_PULLUP_DISABLE 0
#define GPIO_PULLDOWN_ENABLE 1
#define GPIO_INTR_DISABLE 0
typedef int gpio_num_t;
typedef struct {uint64_t pin_bit_mask;int mode;int pull_up_en;int pull_down_en;int intr_type;} gpio_config_t;
static int key_level = 0;
static int pulse_count = 0;
static int gpio_set_level(int p,int n) { (void)p; if(n && !key_level) pulse_count++; key_level=n;return 0;}
static int gpio_config(const gpio_config_t *p) {(void)p;return 0;}
static const char *TAG="TEST";
typedef enum {MODE_ECO,MODE_NORMAL,MODE_BOOST} fan_mode_t;
static struct {bool power_on; fan_mode_t selected_mode;} s={false,MODE_ECO};
static const char *mode_name(fan_mode_t m){return m==MODE_ECO?"ECO":m==MODE_NORMAL?"NORMAL":"BOOST";}
// ---- Original controller: single KEY MOSFET bridge ----
// The controller has a 5V-pulled-up KEY, and press shorts KEY to GND.
// Never connect its 5V KEY directly to an ESP32 GPIO.
// BRIDGE_LATCHED: wake press, then double click start; B cycles real modes;
//                 A release requests long-press stop (NOT immediate).
// BRIDGE_NATIVE_HOLD: A hold maps to KEY hold, release to KEY release;
//                     original board runs HIGH only; B changes UI only.

typedef enum {
    KEY_IDLE, KEY_WAKE_DOWN, KEY_WAKE_SETTLE, KEY_START_DOWN_1,
    KEY_START_BETWEEN, KEY_START_DOWN_2, KEY_STEP_DOWN,
    KEY_STOP_DOWN, KEY_SETTLE
} key_phase_t;
typedef struct {
    bool hardware_running; // ESTIMATE, not speed/RPM sensing
    int hardware_mode;     // 0=ECO, 1=NORMAL, 2=BOOST (latched bridge only)
    bool wake_needed;     // assumed sleeping after long idle, not measured
    bool wake_queued;
    bool native_holding;
    int64_t last_stopped_ms;
    key_phase_t phase;
    int64_t until_ms;
} original_driver_t;
static original_driver_t driver = {
    .hardware_running = false, .hardware_mode = FAN_DRIVER_START_MODE,
    .wake_needed = true, .wake_queued = false, .native_holding = false,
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
        ESP_LOGI(TAG,"Original driver sleep ASSUMED after %d ms OFF; next A click is WAKE only",
                 FAN_DRIVER_SLEEP_ASSUME_MS);
    }
}
static void driver_request_wake(void) {
    driver.wake_queued = true;
    driver.wake_needed = false; // requested, NOT verified by feedback
    ESP_LOGI(TAG,"First POWER click -> request wake tap, fan stays OFF");
}
static void driver_tick(int64_t now) {
    driver_check_sleep(now);
#if !FAN_ENABLE_MOSFET_KEY
    (void)now;
    if (driver.wake_queued) driver.wake_queued = false;
    return;
#else
    if (driver.phase != KEY_IDLE) {
        if (now < driver.until_ms) return;
        switch (driver.phase) {
            case KEY_WAKE_DOWN:
                ESP_LOGI(TAG,"Original driver wake tap sent (assumed, no ACK)");
                driver.last_stopped_ms = now;
                driver_change_phase(KEY_WAKE_SETTLE,now,FAN_DRIVER_WAKE_GUARD_MS,false);
                return;
            case KEY_WAKE_SETTLE:
                driver.phase = KEY_IDLE;
                break;
            case KEY_START_DOWN_1:
                // If POWER released early, do not continue to 2nd start click.
                if (!s.power_on) {
                    driver_key_set(false);
                    driver.phase = KEY_IDLE;
                    return;
                }
                driver_change_phase(KEY_START_BETWEEN,now,FAN_DRIVER_DOUBLE_GAP_MS,false);
                return;
            case KEY_START_BETWEEN:
                if (!s.power_on) {
                    driver.phase = KEY_IDLE;
                    driver_key_set(false);
                    return;
                }
                driver_change_phase(KEY_START_DOWN_2,now,FAN_DRIVER_TAP_MS,true);
                return;
            case KEY_START_DOWN_2:
                driver.hardware_running = true;
                driver.hardware_mode = FAN_DRIVER_START_MODE;
                ESP_LOGI(TAG,"Double-click START sent; predicted physical mode %d",driver.hardware_mode);
                driver_change_phase(KEY_SETTLE,now,FAN_DRIVER_SETTLE_MS,false);
                return;
            case KEY_STEP_DOWN:
                driver.hardware_mode=(driver.hardware_mode+1)%3;
                ESP_LOGI(TAG,"Mode tap sent; predicted physical mode %d",driver.hardware_mode);
                driver_change_phase(KEY_SETTLE,now,FAN_DRIVER_SETTLE_MS,false);
                return;
            case KEY_STOP_DOWN:
                driver.hardware_running = false;
                driver.hardware_mode = FAN_DRIVER_START_MODE;
                driver.last_stopped_ms = now;
                ESP_LOGI(TAG,"Long-press STOP sent; physical stop time is NOT immediate");
                driver_change_phase(KEY_SETTLE,now,FAN_DRIVER_SETTLE_MS,false);
                return;
            case KEY_SETTLE:
                driver.phase=KEY_IDLE;
                break;
            default:
                driver_key_set(false);
                driver.phase=KEY_IDLE;
                break;
        }
    }
    if (driver.phase != KEY_IDLE) return;
    if (driver.wake_queued) {
        // A fresh wake pulse is intentionally SEPARATE from the next start press.
        driver.wake_queued = false;
        driver_change_phase(KEY_WAKE_DOWN,now,FAN_DRIVER_TAP_MS,true);
        return;
    }
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_NATIVE_HOLD
    // This reproduces the controller's native OFF-long-hold highest-speed mode.
    // B can only change the REQUESTED UI mode; it cannot short KEY again while
    // the A hold already holds that same electrical node low.
    if (s.power_on != driver.native_holding) {
        driver.native_holding = s.power_on;
        driver.hardware_running = s.power_on; // predicts KEY held, not actual RPM
        driver.hardware_mode = 2;             // physical native-hold = HIGH
        driver_key_set(s.power_on);
        if (!s.power_on) driver.last_stopped_ms = now;
        ESP_LOGI(TAG,"Native KEY hold %s; real mode forced HIGH while held",
                 s.power_on?"DOWN":"RELEASED");
    }
#else
    // LATCHED mode: real 3-speed selection, release must hold KEY to request OFF.
    if (!s.power_on && driver.hardware_running) {
        driver_change_phase(KEY_STOP_DOWN,now,FAN_DRIVER_STOP_HOLD_MS,true);
    } else if (s.power_on && !driver.hardware_running) {
        driver_change_phase(KEY_START_DOWN_1,now,FAN_DRIVER_TAP_MS,true);
    } else if (s.power_on && driver.hardware_running &&
               driver.hardware_mode != (int)s.selected_mode) {
        driver_change_phase(KEY_STEP_DOWN,now,FAN_DRIVER_TAP_MS,true);
    }
#endif
#endif
}
static void motor_apply(void) {
    ESP_LOGI(TAG,"Requested: power_held=%d selected=%s; MOSFET=%d strategy=%d; physical state ESTIMATED",
             s.power_on,mode_name(s.selected_mode),FAN_ENABLE_MOSFET_KEY,FAN_DRIVER_BRIDGE_MODE);
}

int main(void) {
  // First press wakes only.
  driver_request_wake();
  for(int64_t i=0;i<500;i++) driver_tick(i);
  assert(pulse_count==1 && key_level==0);
  assert(driver.phase==KEY_IDLE && !driver.hardware_running);
  // Second press held starts controller or native temporary HIGH.
  s.power_on=true;
  for(int64_t i=500;i<800;i++) driver_tick(i);
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_LATCHED
  assert(driver.hardware_running);
  assert(pulse_count==3); // wake tap + 2 start taps
  // B cycles through 3, held A should allow actual mode clicks.
  s.selected_mode=MODE_NORMAL;
  for(int64_t i=800;i<900;i++) driver_tick(i);
  assert(driver.hardware_mode==1);
  s.selected_mode=MODE_BOOST;
  for(int64_t i=900;i<1000;i++) driver_tick(i);
  assert(driver.hardware_mode==2);
  // Release requests stop, later long press concludes.
  s.power_on=false;
  for(int64_t i=1000;i<2300;i++) driver_tick(i);
  assert(!driver.hardware_running);
  assert(key_level==0);
#else
  assert(driver.hardware_running);
  assert(driver.native_holding && key_level==1);
  s.selected_mode=MODE_NORMAL;
  for(int64_t i=800;i<900;i++) driver_tick(i);
  assert(driver.hardware_mode==2); // unchanged, always HIGH in native
  s.power_on=false;
  driver_tick(900);
  assert(!driver.hardware_running && !key_level);
#endif
  puts("state sequence OK");
  return 0;
}
