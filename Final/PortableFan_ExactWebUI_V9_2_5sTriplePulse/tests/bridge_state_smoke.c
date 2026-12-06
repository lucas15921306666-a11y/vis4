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
#define FAN_DRIVER_SLEEP_ASSUME_MS 5000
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
static int gpio_set_level(int p,int n) {(void)p; if(n && !key_level) pulse_count++; key_level=n;return 0;}
static int gpio_config(const gpio_config_t *p) {(void)p;return 0;}
static const char *TAG="TEST";
typedef enum {MODE_ECO,MODE_NORMAL,MODE_BOOST} fan_mode_t;
static struct {bool power_on; fan_mode_t selected_mode;} s={false,MODE_ECO};
static const char *mode_name(fan_mode_t m){return m==MODE_ECO?"ECO":m==MODE_NORMAL?"NORMAL":"BOOST";}


// ---- Original controller: single KEY MOSFET bridge ----
// The controller has a 5V-pulled-up KEY, and press shorts KEY to GND.
// Never connect its 5V KEY directly to an ESP32 GPIO.
// BRIDGE_LATCHED: if sleeping, wake tap + guard + double start on SAME hold;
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
    bool native_holding;
    int64_t last_stopped_ms;
    key_phase_t phase;
    int64_t until_ms;
} original_driver_t;
static original_driver_t driver = {
    .hardware_running = false, .hardware_mode = FAN_DRIVER_START_MODE,
    .wake_needed = true, .native_holding = false,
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
                ESP_LOGI(TAG,"Original driver wake tap sent (assumed, no ACK)");
                driver_change_phase(KEY_WAKE_SETTLE,now,FAN_DRIVER_WAKE_GUARD_MS,false);
                return;
            case KEY_WAKE_SETTLE:
                // After wake guard, automatically finish the SAME hold's start.
                // If POWER was released, do not send the two start taps.
                if (!s.power_on) {
                    driver.phase = KEY_IDLE;
                    driver_key_set(false);
                    return;
                }
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_LATCHED
                ESP_LOGI(TAG,"Wake guard complete -> sending 2 START taps on same POWER hold");
                driver_change_phase(KEY_START_DOWN_1,now,FAN_DRIVER_TAP_MS,true);
                return;
#else
                // Native hold requires a continuous KEY level, not 2 short taps.
                driver.phase = KEY_IDLE;
                break;
#endif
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
                // OFF timer begins at external POWER release, NOT at completion
                // of the 1100ms simulated long press. Preserve that timestamp.
                if (driver.last_stopped_ms < 0) driver.last_stopped_ms = now;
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
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_NATIVE_HOLD
    // Native hold cannot use triple short-tap latched start. First wake,
    // then automatically hold KEY HIGH on the same POWER hold.
    if (s.power_on && driver.wake_needed) {
        driver.wake_needed = false;
        ESP_LOGI(TAG,"POWER held; native mode sending 1 wake tap then KEY hold");
        driver_change_phase(KEY_WAKE_DOWN,now,FAN_DRIVER_TAP_MS,true);
        return;
    }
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
        if (driver.wake_needed) {
            // First pulse wakes the original board, then start double-clicks
            // automatically after FAN_DRIVER_WAKE_GUARD_MS.
            driver.wake_needed = false;
            ESP_LOGI(TAG,"POWER held -> three-pulse start: WAKE + double-click");
            driver_change_phase(KEY_WAKE_DOWN,now,FAN_DRIVER_TAP_MS,true);
        } else {
            ESP_LOGI(TAG,"POWER held -> two-pulse start (no wake needed)");
            driver_change_phase(KEY_START_DOWN_1,now,FAN_DRIVER_TAP_MS,true);
        }
    } else if (s.power_on && driver.hardware_running &&
               driver.hardware_mode != (int)s.selected_mode) {
        driver_change_phase(KEY_STEP_DOWN,now,FAN_DRIVER_TAP_MS,true);
    }
#endif
#endif
}

static void run_ms(int64_t start,int64_t end) {
    for (int64_t t=start; t<end; t++) driver_tick(t);
}
static void reset_all(void) {
    s.power_on = false;
    s.selected_mode=MODE_ECO;
    driver = (original_driver_t){.hardware_running=false,
        .hardware_mode=FAN_DRIVER_START_MODE, .wake_needed=true,
        .native_holding=false,.last_stopped_ms=-1,.phase=KEY_IDLE,.until_ms=0};
    key_level=0;
    pulse_count=0;
}
int main(void) {
    reset_all();
    s.power_on=true;
    run_ms(0,800); // BOOT/assumed sleeping, SAME hold
#if FAN_DRIVER_BRIDGE_MODE == FAN_BRIDGE_LATCHED
    assert(pulse_count==3);
    assert(driver.hardware_running && key_level==0);
    s.selected_mode=MODE_NORMAL;
    run_ms(800,900);
    assert(driver.hardware_mode==1);
    s.power_on=false;
    driver.last_stopped_ms=900;
    run_ms(900,2300);
    assert(!driver.hardware_running && !key_level);
    int c=pulse_count;
    s.selected_mode=MODE_ECO; // no additional mode-selection tap after startup
    s.power_on=true; // OFF less than 5s
    run_ms(2300,2600);
    assert(pulse_count==c+2);
    assert(driver.hardware_running);
    s.power_on=false;
    driver.last_stopped_ms=2600;
    run_ms(2600,4000);
    assert(!driver.hardware_running);
    int64_t stopped=driver.last_stopped_ms;
    c=pulse_count;
    run_ms(4000,stopped+FAN_DRIVER_SLEEP_ASSUME_MS+30);
    assert(driver.wake_needed);
    s.power_on=true; // OFF greater than 5s -> 3 pulses
    run_ms(stopped+FAN_DRIVER_SLEEP_ASSUME_MS+30,stopped+FAN_DRIVER_SLEEP_ASSUME_MS+850);
    assert(pulse_count==c+3);
    assert(driver.hardware_running);
    // Early release during wake guard must cancel the two START pulses.
    reset_all();
    s.power_on=true;
    run_ms(0,35);
    s.power_on=false;
    driver.last_stopped_ms=35;
    run_ms(35,700);
    assert(pulse_count==1);
    assert(!driver.hardware_running && !key_level);
#else
    assert(pulse_count==2); // wake tap + continuous native hold
    assert(driver.native_holding && driver.hardware_running && key_level);
    s.power_on=false;
    driver.last_stopped_ms=800;
    run_ms(800,805);
    assert(!driver.hardware_running && key_level==0);
    int c=pulse_count;
    s.power_on=true;
    run_ms(805,815);
    assert(pulse_count==c+1); // no wake within 5s
    assert(driver.hardware_running && key_level);
#endif
    puts("state sequence OK");
    return 0;
}
