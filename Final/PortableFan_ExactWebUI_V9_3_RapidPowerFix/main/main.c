#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "bsp/esp-bsp.h"
#include "lvgl.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "fan_board_config.h"

#include "web_assets.h"
#if FAN_BUTTON_A_GPIO == FAN_BUTTON_B_GPIO || FAN_BUTTON_A_GPIO == FAN_DRIVER_KEY_GPIO || FAN_BUTTON_B_GPIO == FAN_DRIVER_KEY_GPIO
#error "Button A/B and MOSFET KEY must use distinct GPIOs"
#endif
#if FAN_ENABLE_BATTERY_ADC && (FAN_DRIVER_KEY_GPIO == 17 || FAN_BUTTON_A_GPIO == 17 || FAN_BUTTON_B_GPIO == 17)
#error "GPIO17 is reserved for 2S battery ADC; no button or MOSFET output allowed on GPIO17"
#endif
#if FAN_BUTTON_A_GPIO == 0
#warning "Using GPIO0 for Button A: holding it at reset can enter ROM download mode"
#endif


static const char *TAG = "portable_fan";

static esp_err_t release_v2_panel_reset(void)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = GPIO_NUM_15,
        .scl_io_num = GPIO_NUM_14,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_dev_handle_t chip = NULL;
    esp_err_t err = i2c_new_master_bus(&cfg, &bus);
    if (err != ESP_OK) return err;
    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x20,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_bus_add_device(bus, &dev, &chip);
    if (err != ESP_OK) goto finish;

    uint8_t out = 0xFF, dir = 0xFF;
    uint8_t reg = 0x01;
    err = i2c_master_transmit_receive(chip, &reg, 1, &out, 1, 500);
    if (err != ESP_OK) goto finish;
    reg = 0x03;
    err = i2c_master_transmit_receive(chip, &reg, 1, &dir, 1, 500);
    if (err != ESP_OK) goto finish;
    ESP_LOGI(TAG, "TCA9554 before: output=0x%02X config=0x%02X", out, dir);

    uint8_t bytes[2] = {0x03, (uint8_t)(dir & ~0x07)};
    err = i2c_master_transmit(chip, bytes, 2, 500);
    if (err != ESP_OK) goto finish;
    // Preserve unrelated expander outputs and make P0/P1/P2 output.
    bytes[0] = 0x01;
    bytes[1] = out | 0x07;
    err = i2c_master_transmit(chip, bytes, 2, 500);
    if (err != ESP_OK) goto finish;
    vTaskDelay(pdMS_TO_TICKS(100));
    bytes[1] = out & (uint8_t)~0x07;
    err = i2c_master_transmit(chip, bytes, 2, 500);
    if (err != ESP_OK) goto finish;
    vTaskDelay(pdMS_TO_TICKS(300));
    bytes[1] = out | 0x07;
    err = i2c_master_transmit(chip, bytes, 2, 500);
    if (err != ESP_OK) goto finish;
    ESP_LOGI(TAG, "V2 TCA9554 reset done: P0/P1/P2 HIGH-LOW-HIGH");

finish:
    if (chip) i2c_master_bus_rm_device(chip);
    if (bus) i2c_del_master_bus(bus);
    return err;
}


#define UI_SIZE 240
#define LCD_W 368
#define LCD_H 448
#define UI_X ((LCD_W-UI_SIZE)/2)
#define UI_Y ((LCD_H-UI_SIZE)/2)
#define INK 0x0000
// V9: POWER is momentary; MODE button cycles ECO -> NORMAL -> BOOST.
// Both names describe REQUESTED logical mode. The original one-key controller
// has no RPM feedback, so a hardware mode match cannot be guaranteed.
typedef enum { MODE_ECO, MODE_NORMAL, MODE_BOOST } fan_mode_t;
typedef struct {
    bool power_on;      // POWER held, auto wake+start in same press
    bool screen_awake;
    fan_mode_t selected_mode;
    int battery_percent;
    float battery_voltage;
} fan_state_t;
static fan_state_t s = {
    .power_on = false, .screen_awake = true, .selected_mode = MODE_ECO,
#if FAN_ENABLE_BATTERY_ADC
    .battery_percent = -1,
#else
    .battery_percent = FAN_DEMO_BATTERY_PERCENT,
#endif
    .battery_voltage = 0
};

// Fake main-fan battery is independent from the AXP2101 1S ESP32 battery.
static float fake_fan_soc = 99.0f;
static int fake_preset_index = 0;
static int64_t fake_last_ms = -1;
static bool debug_mode = false;

static const char *mode_name(fan_mode_t m) {
    return m == MODE_ECO ? "ECO" : (m == MODE_NORMAL ? "NORMAL" : "BOOST");
}
static void fake_set_soc(int value) {
    fake_fan_soc = (float)value;
    s.battery_percent = value;
    ESP_LOGI(TAG, "FAKE FAN SOC RESET = %d%% (not a battery measurement)", value);
}
static float fake_drain_factor(void) {
    if (s.selected_mode == MODE_BOOST) return FAN_FAKE_BOOST_FACTOR;
    if (s.selected_mode == MODE_NORMAL) return FAN_FAKE_NORMAL_FACTOR;
    return FAN_FAKE_ECO_FACTOR;
}
static void fake_battery_tick(int64_t now) {
    if (fake_last_ms < 0) { fake_last_ms = now; return; }
    int64_t elapsed = now - fake_last_ms;
    fake_last_ms = now;
    if (!s.power_on || elapsed <= 0 || fake_fan_soc <= 0.0f) return;
    fake_fan_soc -= (99.0f * (float)elapsed / (float)FAN_FAKE_BOOST_EMPTY_MS) * fake_drain_factor();
    if (fake_fan_soc < 0.0f) fake_fan_soc = 0.0f;
    int pct = (int)ceilf(fake_fan_soc - 0.00001f);
    if (pct < 0) pct = 0;
    if (pct > 99) pct = 99;
    s.battery_percent = pct;
}
static fan_mode_t effective_mode(void) {
    return s.selected_mode;
}
static uint32_t mode_duty_pct(void) {
    if (!s.power_on || s.battery_percent == 0) return 0;
    if (s.selected_mode == MODE_BOOST) return 95;
    if (s.selected_mode == MODE_NORMAL) return 58;
    return 28;
}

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
static void motor_apply(void) {
    ESP_LOGI(TAG,"Requested: power_held=%d selected=%s; MOSFET=%d strategy=%d; physical state ESTIMATED",
             s.power_on,mode_name(s.selected_mode),FAN_ENABLE_MOSFET_KEY,FAN_DRIVER_BRIDGE_MODE);
}
static void screen_activity(int64_t now) {
    last_activity_ms = now;
    if (!s.screen_awake) {
        s.screen_awake = true;
        esp_err_t err = bsp_display_brightness_set(FAN_SCREEN_BRIGHTNESS);
        if (err != ESP_OK) ESP_LOGW(TAG, "Wake brightness: %s", esp_err_to_name(err));
        ESP_LOGI(TAG, "Display wake by user input");
    }
}
static void screen_idle_tick(int64_t now) {
    if (s.screen_awake && now - last_activity_ms >= FAN_SCREEN_TIMEOUT_MS) {
        s.screen_awake = false;
        esp_err_t err = bsp_display_brightness_set(0);
        if (err != ESP_OK) ESP_LOGW(TAG, "Sleep brightness: %s", esp_err_to_name(err));
        ESP_LOGI(TAG, "Display dimmed after 60s idle; motor state unchanged");
    }
}
// LVGL keeps running while brightness is zero, so the built-in capacitive
// controller can still provide pressed/released state for tap-to-wake.
static void poll_touch(int64_t now) {
    bool pressed = false;
    if (!bsp_display_lock(10)) return;
    lv_indev_t *indev = NULL;
    while ((indev = lv_indev_get_next(indev)) != NULL) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER &&
            lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
            pressed = true;
            break;
        }
    }
    bsp_display_unlock();
    if (pressed) {
        if (!last_touch_pressed) screen_activity(now);
        last_activity_ms = now; // continuous touch counts as ongoing interaction
    }
    last_touch_pressed = pressed;
}

#if FAN_ENABLE_BUTTON_INPUT
typedef struct {
    gpio_num_t gpio;
    bool stable_pressed;
    bool last_raw;
    int64_t last_change_ms;
    int64_t press_start_ms;
} physical_button_t;
static physical_button_t key_a = {.gpio=(gpio_num_t)FAN_BUTTON_A_GPIO};
static physical_button_t key_b = {.gpio=(gpio_num_t)FAN_BUTTON_B_GPIO};

static void init_buttons(void) {
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << FAN_BUTTON_A_GPIO) | (1ULL << FAN_BUTTON_B_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    ESP_LOGI(TAG, "EXTERNAL BUTTONS: A GPIO%d, B GPIO%d; active LOW, internal 3.3V pull-ups", FAN_BUTTON_A_GPIO, FAN_BUTTON_B_GPIO);
    ESP_LOGI(TAG, "Initial levels: A=%d, B=%d (released should read 1)",
             gpio_get_level((gpio_num_t)FAN_BUTTON_A_GPIO),
             gpio_get_level((gpio_num_t)FAN_BUTTON_B_GPIO));
}
static bool update_button(physical_button_t *b, int64_t now) {
    bool raw = gpio_get_level(b->gpio) == 0;
    if (raw != b->last_raw) {
        b->last_raw = raw;
        b->last_change_ms = now;
    }
    if (raw != b->stable_pressed && now - b->last_change_ms >= FAN_DEBOUNCE_MS) {
        b->stable_pressed = raw;
        if (raw) {
            b->press_start_ms = now;
        }
        return true;
    }
    return false;
}
static void poll_buttons(int64_t now) {
    bool change_a = update_button(&key_a,now);
    bool change_b = update_button(&key_b,now);
    if (change_a) {
        ESP_LOGI(TAG,"EXTERNAL POWER GPIO%d -> %s",FAN_BUTTON_A_GPIO,
                 key_a.stable_pressed ? "PRESSED" : "RELEASED");
        screen_activity(now);
        if (key_a.stable_pressed) {
            driver_note_power_press(now);
            s.power_on = true;
            ESP_LOGI(TAG,"POWER held -> REQUEST ON in %s; assumed wake needed=%d",
                     mode_name(s.selected_mode), driver.wake_needed);
        } else {
            // Use the external POWER release as the beginning of the 5s OFF timer.
            // The latched original driver still needs a LONG KEY hold to stop;
            // do not reset this timer when that hold eventually finishes.
            s.power_on = false;
            driver_note_power_release(now);
            ESP_LOGI(TAG,"POWER released -> REQUEST OFF; queued STOP cannot be bypassed by re-press");
        }
        motor_apply();
    }
    if (change_b) {
        ESP_LOGI(TAG,"EXTERNAL MODE GPIO%d -> %s",FAN_BUTTON_B_GPIO,
                 key_b.stable_pressed ? "PRESSED" : "RELEASED");
        if (key_b.stable_pressed) {
            screen_activity(now);
            s.selected_mode = (fan_mode_t)(((int)s.selected_mode+1)%3);
            ESP_LOGI(TAG,"MODE short press -> %s (works as preset while OFF)",mode_name(s.selected_mode));
            motor_apply();
        }
    }
    if (key_a.stable_pressed || key_b.stable_pressed) last_activity_ms = now;
}
#endif // FAN_ENABLE_BUTTON_INPUT

#if FAN_ENABLE_BATTERY_ADC
// ADC2 / 2S protected pack readout (OCV approximation, not coulomb counting).
static adc_oneshot_unit_handle_t adc_unit;
static adc_cali_handle_t adc_cal;
static bool adc_cal_ok = false;
static float filtered_voltage = -1.0f;
static int64_t last_invalid_adc_log_ms = -100000;
static void init_battery_adc(void) {
    adc_oneshot_unit_init_cfg_t u = { .unit_id=FAN_BAT_ADC_UNIT };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&u,&adc_unit));
    adc_oneshot_chan_cfg_t chan = { .bitwidth=ADC_BITWIDTH_12, .atten=ADC_ATTEN_DB_12 };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_unit,FAN_BAT_ADC_CHANNEL,&chan));
    adc_cali_curve_fitting_config_t cfg = {
       .unit_id=FAN_BAT_ADC_UNIT, .chan=FAN_BAT_ADC_CHANNEL, .atten=ADC_ATTEN_DB_12,
       .bitwidth=ADC_BITWIDTH_12 };
    esp_err_t result=adc_cali_create_scheme_curve_fitting(&cfg,&adc_cal);
    adc_cal_ok=(result==ESP_OK);
    if (!adc_cal_ok) ESP_LOGW(TAG,"ADC eFuse curve fitting unavailable; voltage reading disabled until calibration is configured");
    else ESP_LOGI(TAG,"Battery ADC configured: ADC2_CH6 (GPIO17), divider %.0f / %.0f ohms", (double)FAN_DIVIDER_R_TOP, (double)FAN_DIVIDER_R_BOTTOM);
}
static int voltage_to_percent(float v) {
    // Illustrative 2S Li-ion open-circuit approximation. Calibrate with exact cells.
    static const float voltage[] = {6.00f,6.40f,6.60f,6.80f,7.00f,7.20f,7.40f,7.60f,7.80f,8.00f,8.20f,8.40f};
    static const int pct[]       = {0,    5,    10,   18,   30,   45,   58,   70,   80,   90,   96,   99};
    if (v<=voltage[0]) return 0;
    for (int i=1; i<12; i++) if (v<=voltage[i]) {
        float u=(v-voltage[i-1])/(voltage[i]-voltage[i-1]);
        return (int)lroundf(pct[i-1]+u*(pct[i]-pct[i-1]));
    }
    return 99;
}
static void measure_battery(void) {
    if (!adc_cal_ok) { s.battery_percent=-1; return; }
    int total_mv=0, count=0;
    for (int i=0;i<16;i++) {
       int raw=0,mv=0;
       if (adc_oneshot_read(adc_unit,FAN_BAT_ADC_CHANNEL,&raw)==ESP_OK &&
           adc_cali_raw_to_voltage(adc_cal,raw,&mv)==ESP_OK) {
            total_mv+=mv; count++;
       }
    }
    if (!count) { s.battery_percent=-1; return; }
    float pin_voltage=(total_mv/(float)count)/1000.0f;
    // Reconstruct pack voltage from protection-board P+ to P-.
    float pack_voltage=pin_voltage * (FAN_DIVIDER_R_TOP+FAN_DIVIDER_R_BOTTOM)/FAN_DIVIDER_R_BOTTOM;
    // Open/disconnected divider is not a valid battery measurement.
    if (pin_voltage < 0.15f || pin_voltage > 3.0f || pack_voltage < 4.0f || pack_voltage > 8.65f) {
        int64_t now = esp_timer_get_time()/1000;
        if (now - last_invalid_adc_log_ms > 4000) {
            ESP_LOGW(TAG,"Invalid/disconnected battery sense: pin %.3f V, pack %.3f V; battery display hidden", pin_voltage, pack_voltage);
            last_invalid_adc_log_ms = now;
        }
        s.battery_percent=-1;
        filtered_voltage=-1.0f;
        return;
    }
    if (filtered_voltage<0) filtered_voltage=pack_voltage;
    else filtered_voltage=0.85f*filtered_voltage+0.15f*pack_voltage;
    s.battery_voltage=filtered_voltage;
    int prev=s.battery_percent;
    s.battery_percent=voltage_to_percent(filtered_voltage);
    ESP_LOGI(TAG,"Battery ADC pin %.3f V, pack %.2f V, estimated %d%%", pin_voltage, s.battery_voltage, s.battery_percent);
    (void)prev; // Battery SOC is an estimate, never a substitute for BMS protection.
}

#endif // FAN_ENABLE_BATTERY_ADC

// ---- Exact 240x240 webpage canvas raster port ----
// Original: src/rendering/canvasEngine.js, assets under public/assets/.
// All coordinates and sprite sizes match the web Canvas implementation.
// Pixel unit = 1 native AMOLED pixel; no stretching or font antialiasing.
static uint16_t *framebuffer = NULL;
static lv_obj_t *canvas = NULL;
static int last_battery = -99;
static int battery_tiles = 224;
static int last_opening = -1;
static int degree_pixels = 1600;
static int web_opening = 1; // Mechanical opening retired; retain original visual widget at 01.
static float fan_angle = 0.0f;
static int64_t last_render_ms = -1;
static const uint16_t WEB_BLACK = 0x0000;
static const uint16_t WEB_GREEN = 0xCFEA; // overwritten by exact SVG background raster

static bool bit_read(const uint8_t *bitmap, int width, int x, int y) {
    int i = y * width + x;
    return (bitmap[i >> 3] & (0x80U >> (i & 7))) != 0;
}
static void web_pixel(int x, int y, uint16_t color) {
    if ((unsigned)x < UI_SIZE && (unsigned)y < UI_SIZE)
       framebuffer[y*UI_SIZE+x] = color;
}
static void web_fill(int x,int y,int w,int h,uint16_t color) {
    for(int yy=y;yy<y+h;yy++) for(int xx=x;xx<x+w;xx++) web_pixel(xx,yy,color);
}
static void web_restore_frame(void) {
    unsigned idx=0;
    for(unsigned run=0;run<WEB_FRAME_RUN_COUNT;run++) {
        unsigned len=web_frame_runs[run][1];
        uint16_t rgb=web_frame_runs[run][0];
        while(len-- && idx<UI_SIZE*UI_SIZE) framebuffer[idx++]=rgb;
    }
    while(idx<UI_SIZE*UI_SIZE) framebuffer[idx++]=WEB_GREEN;
}
static void web_battery_digit(int digit,int dest_x,int dest_y,int tile_limit,int which) {
    // Source PNG/SVG strip: 890x140, JS uses 90px cell and draws 80x140.
    if(digit<0 || digit>9) return;
    for(int y=0;y<140;y++) for(int x=0;x<80;x++) {
        if(tile_limit<224) {
            int tile=which*112+(y/10)*8+x/10;
            if(tile>=tile_limit)continue;
        }
        if(bit_read(web_battery_bits,890,digit*90+x,y))web_pixel(dest_x+x,dest_y+y,WEB_BLACK);
    }
}
static void web_draw_battery(int percent,int tile_limit) {
    if(percent<0) return; // ADC missing: no fake battery percentage.
    if(percent>99)percent=99;
    web_battery_digit(percent/10,60,55,tile_limit,0);
    web_battery_digit(percent%10,150,55,tile_limit,1);
}
static const uint8_t *web_deg_bitmap(int idx) {
    switch(idx) {
        case 0:return web_degree_1_bits;case 1:return web_degree_2_bits;
        case 2:return web_degree_3_bits;case 3:return web_degree_4_bits;
        case 4:return web_degree_5_bits;default:return web_degree_6_bits;
    }
}
static void web_draw_degree(int opening,int limit) {
    // Source degree-1..6 SVG is 40x30, drawn at (10,65).
    int idx=(opening-1)/15;
    if (idx < 0) { idx = 0; }
    if (idx > 5) { idx = 5; }
    const uint8_t *bm=web_deg_bitmap(idx);
    for(int y=0;y<30;y++)for(int x=0;x<40;x++){
        if(y*40+x>=limit)continue;
        if(bit_read(bm,40,x,y))web_pixel(10+x,65+y,WEB_BLACK);
    }
    // Opening digit strip: cell 8, drawn each at 6x10: (13,30),(21,30) local.
    const int v[2]={opening/10,opening%10};
    for(int d=0;d<2;d++)for(int y=0;y<10;y++)for(int x=0;x<6;x++){
        int gx=13+d*8+x,gy=30+y;
        if(gy*40+gx>=limit)continue;
        if(bit_read(web_opening_bits,78,v[d]*8+x,y)) web_pixel(10+gx,65+gy,WEB_BLACK);
    }
}
static void web_draw_fan(float angle) {
    // Original 40x40 fan.svg, rotation around its center, nearest-neighbor sampling.
    // Same clipping rectangle: (10,135) to (49,174).
    float cs=cosf(angle),sn=sinf(angle);
    for(int y=0;y<40;y++) for(int x=0;x<40;x++) {
        float dx=(x+0.5f)-20.0f,dy=(y+0.5f)-20.0f;
        int sx=(int)floorf(cs*dx+sn*dy+20.0f);
        int sy=(int)floorf(-sn*dx+cs*dy+20.0f);
        if((unsigned)sx<40 && (unsigned)sy<40 && bit_read(web_fan_bits,40,sx,sy))
          web_pixel(10+x,135+y,WEB_BLACK);
    }
}
// Exact pixelFont.js 5x7 glyph shapes; black, top-left (10,10).
static const struct {char ch;const char *rows[7];} font[] = {
    {'A',{"01110","10001","10001","11111","10001","10001","10001"}},
    {'B',{"11110","10001","10001","11110","10001","10001","11110"}},
    {'C',{"01111","10000","10000","10000","10000","10000","01111"}},
    {'D',{"11110","10001","10001","10001","10001","10001","11110"}},
    {'E',{"11111","10000","10000","11110","10000","10000","11111"}},
    {'F',{"11111","10000","10000","11110","10000","10000","10000"}},
    {'G',{"01111","10000","10000","10111","10001","10001","01111"}},
    {'H',{"10001","10001","10001","11111","10001","10001","10001"}},
    {'I',{"11111","00100","00100","00100","00100","00100","11111"}},
    {'J',{"00111","00010","00010","00010","00010","10010","01100"}},
    {'K',{"10001","10010","10100","11000","10100","10010","10001"}},
    {'L',{"10000","10000","10000","10000","10000","10000","11111"}},
    {'M',{"10001","11011","10101","10101","10001","10001","10001"}},
    {'N',{"10001","11001","10101","10011","10001","10001","10001"}},
    {'O',{"01110","10001","10001","10001","10001","10001","01110"}},
    {'P',{"11110","10001","10001","11110","10000","10000","10000"}},
    {'Q',{"01110","10001","10001","10001","10101","10010","01101"}},
    {'R',{"11110","10001","10001","11110","10100","10010","10001"}},
    {'S',{"01111","10000","10000","01110","00001","00001","11110"}},
    {'T',{"11111","00100","00100","00100","00100","00100","00100"}},
    {'U',{"10001","10001","10001","10001","10001","10001","01110"}},
    {'V',{"10001","10001","10001","10001","10001","01010","00100"}},
    {'W',{"10001","10001","10001","10101","10101","10101","01010"}},
    {'X',{"10001","10001","01010","00100","01010","10001","10001"}},
    {'Y',{"10001","10001","01010","00100","00100","00100","00100"}},
    {'Z',{"11111","00001","00010","00100","01000","10000","11111"}},
    {':',{"00000","00100","00100","00000","00100","00100","00000"}},
    {'/',{"00001","00010","00010","00100","01000","01000","10000"}},
    {' ',{"00000","00000","00000","00000","00000","00000","00000"}},
};
static void web_text(const char *s,int x,int y) {
    for(int i=0;s[i];i++){
       const char * const *glyph=NULL;
       for(unsigned k=0;k<sizeof(font)/sizeof(font[0]);k++)if(font[k].ch==s[i]){
           glyph=font[k].rows;break;
       }
       if(!glyph)continue;
       for(int gy=0;gy<7;gy++)for(int gx=0;gx<5;gx++)
          if(glyph[gy][gx]=='1')web_pixel(x+i*6+gx,y+gy,WEB_BLACK);
    }
}
static void web_battery_bar(int battery) {
    // (59,215) 171x8. JS uses black fill from (60,216) 0..169x6.
    if(battery<0)return;
    if(battery>99)battery=99;
    int width=(169*battery+49)/99;
    web_fill(60,216,width,6,WEB_BLACK);
}
static int actual_speed(void) {
    if (!s.power_on) return 0;
    if (s.selected_mode == MODE_BOOST) return 95;
    return s.selected_mode == MODE_NORMAL ? 58 : 28;
}
static void render_ui(int64_t ms) {
    if(!canvas || !framebuffer)return;
    { // Frame remains prepared even when display brightness is zero; touch is alive.
       web_restore_frame();
       int b=s.battery_percent;
       if(b!=last_battery){battery_tiles=(last_battery==-99)?224:0;last_battery=b;}
#if FAN_UI_MODE_DIGITS
       // Keep the exact original digit sprite and its coordinates, while
       // reusing obsolete opening-value digits to identify 01/02/03 speed.
       int o = (int)s.selected_mode + 1; // 01 ECO / 02 NORMAL / 03 BOOST, even OFF
#else
       int o = web_opening;
#endif
       if(o!=last_opening){degree_pixels=(last_opening==-1)?1600:0;last_opening=o;}
       if(battery_tiles<224){battery_tiles+=28;if(battery_tiles>224)battery_tiles=224;}
       if(degree_pixels<1600){degree_pixels+=800;if(degree_pixels>1600)degree_pixels=1600;}
       web_draw_battery(b,battery_tiles);
       web_draw_degree(o,degree_pixels);
       int speed=actual_speed();
       int64_t dt = (last_render_ms<0)?0:(ms-last_render_ms);
       if (dt > 100) { dt = 100; }
       if (dt < 0) { dt = 0; }
       if(!speed)fan_angle=0.0f;
       else fan_angle=fmodf(fan_angle+(dt/1000.f)*3.14159265359f*4.f*speed/100.f,6.28318530718f);
       web_draw_fan(fan_angle);
       web_battery_bar(b);
       // Exact web status from utils/format.js, without introducing mode labels.
       const char *status;
       if(speed>0)status = "STATE: RUN";
       else if(b>=0 && b<=20)status="STATE: LOW BATTERY";
       else status="STATE: READY";
       web_text(status,10,10);
    }
    last_render_ms=ms;
    lv_obj_invalidate(canvas);
}
// ====== V8 AXP2101 shared-BSP I2C battery / power button telemetry ======
// The 1S 3.7V battery is read through the board PMIC, NOT via the external 2S ADC.
// This code never overwrites PMU power rail registers.
static i2c_master_dev_handle_t pmu_dev = NULL;
static bool pmu_ok = false;
static int pmu_soc = -1;
static int pmu_vbat_mv = -1;
static bool pmu_battery_present = false;
static bool pmu_usb_present = false;
static int pmu_charge_direction = -1; // 0 standby, 1 charge, 2 discharge
static int pmu_charge_limit_ma = -1;
static int64_t pmu_last_key_ms = -10000;
static int64_t pmu_last_log_ms = 0;

static esp_err_t pmu_read(uint8_t reg, uint8_t *value) {
    if (!pmu_dev) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(pmu_dev, &reg, 1, value, 1, 150);
}
static esp_err_t pmu_write(uint8_t reg, uint8_t value) {
    if (!pmu_dev) return ESP_ERR_INVALID_STATE;
    const uint8_t data[2] = {reg, value};
    return i2c_master_transmit(pmu_dev, data, 2, 150);
}
static esp_err_t pmu_update_bits(uint8_t reg, uint8_t mask, uint8_t value) {
    uint8_t prev = 0;
    esp_err_t e = pmu_read(reg, &prev);
    return (e == ESP_OK) ? pmu_write(reg, (uint8_t)((prev & ~mask) | (value & mask))) : e;
}
static void pmu_init(void) {
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) { ESP_LOGW(TAG, "BSP I2C handle unavailable; ESP battery telemetry N/A"); return; }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length=I2C_ADDR_BIT_LEN_7,
        .device_address=0x34,
        .scl_speed_hz=100000,
    };
    esp_err_t e = i2c_master_bus_add_device(bus, &dev_cfg, &pmu_dev);
    if (e != ESP_OK) { ESP_LOGW(TAG,"AXP2101 add-device failed: %s",esp_err_to_name(e)); return; }
    uint8_t id=0;
    if (pmu_read(0x03, &id) != ESP_OK || id != 0x4A) {
        ESP_LOGW(TAG,"AXP2101 not verified (reg0x03=0x%02X); disabled", id);
        i2c_master_bus_rm_device(pmu_dev);
        pmu_dev=NULL;
        return;
    }
    pmu_ok=true;
    ESP_LOGI(TAG,"AXP2101 detected, ID=0x%02X, I2C=0x34", id);
    // Enable POWERON short-press interrupt (INTEN2 bit 3), leave other IRQ enables unchanged.
    e = pmu_update_bits(0x41, 0x08, 0x08);
    if (e != ESP_OK) ESP_LOGW(TAG,"PMU power-key IRQ setup: %s",esp_err_to_name(e));
    // Clear the old short-press latch only, W1C.
    (void)pmu_write(0x49, 0x08);
    // Enable VBAT ADC channel (bit0), preserving others.
    e = pmu_update_bits(0x30, 0x01, 0x01);
    if (e != ESP_OK) ESP_LOGW(TAG,"PMU VBAT ADC enable: %s",esp_err_to_name(e));
    // 150mAh pouch cell: configure conservative charging current BEFORE USB + BAT test.
    // Fast-charge 50mA, precharge 25mA, termination 25mA. Not a battery safety guarantee.
    e = pmu_update_bits(0x61, 0x0F, 0x01); // precharge 25mA
    if (e == ESP_OK) e = pmu_update_bits(0x62, 0x1F, 0x02); // 50mA (25mA per LSB)
    if (e == ESP_OK) e = pmu_update_bits(0x63, 0x0F, 0x01); // termination 25mA
    if (e != ESP_OK) ESP_LOGE(TAG,"Charging-current limit write failed: %s",esp_err_to_name(e));
    uint8_t icc=0;
    if (pmu_read(0x62,&icc)==ESP_OK) {
        int code=icc & 0x1F;
        pmu_charge_limit_ma = code<=8 ? code*25 : (200 + (code-8)*100);
        if (pmu_charge_limit_ma != FAN_PMU_CHARGE_CURRENT_MA)
            ESP_LOGE(TAG,"PMU charger current verification FAILED: %dmA",pmu_charge_limit_ma);
        else ESP_LOGI(TAG,"PMU charge-current setting verified: %dmA",pmu_charge_limit_ma);
    }
}
static const char *pmu_charge_text(void) {
    if (!pmu_ok || !pmu_battery_present || pmu_charge_direction < 0) return "N/A";
    if (pmu_charge_direction == 1) return "CHARGING";
    if (pmu_charge_direction == 2) return "DISCHARGING";
    return "STANDBY";
}
static void pmu_poll_battery(int64_t ms) {
    if (!pmu_ok) return;
    uint8_t stat0=0,stat1=0,soc=0,high=0,low=0;
    if (pmu_read(0x00,&stat0)!=ESP_OK || pmu_read(0x01,&stat1)!=ESP_OK) return;
    pmu_battery_present = (stat0 & 0x08) != 0;
    pmu_usb_present = (stat0 & 0x20) != 0;
    pmu_charge_direction = (stat1 >> 5) & 0x03;
    if (pmu_battery_present && pmu_read(0xA4,&soc)==ESP_OK && soc<=100) pmu_soc=(int)soc;
    else pmu_soc=-1;
    if (pmu_battery_present && pmu_read(0x34,&high)==ESP_OK && pmu_read(0x35,&low)==ESP_OK) {
        const int mv = ((int)(high & 0x3F) << 8) | low;
        pmu_vbat_mv = mv>=2500 && mv<=4600 ? mv : -1;
    } else pmu_vbat_mv=-1;
    if(ms-pmu_last_log_ms>=6000) {
        pmu_last_log_ms=ms;
        ESP_LOGI(TAG,"ESP BAT (AXP): present=%d VBAT=%dmV SOC=%d%% usb=%d charge=%s",
                 pmu_battery_present,pmu_vbat_mv,pmu_soc,pmu_usb_present,pmu_charge_text());
    }
}

// ====== V8 on-board BOOT button and PWR short-press via PMU IRQ ======
static bool boot_raw=false,boot_stable=false,boot_long_fired=false;
static int64_t boot_change_ms=0,boot_press_ms=0;
static void debug_toggle(int64_t ms);
static void boot_poll(int64_t ms) {
    bool raw=(gpio_get_level((gpio_num_t)FAN_BOOT_GPIO)==0);
    if (raw!=boot_raw) {boot_raw=raw;boot_change_ms=ms;}
    if (raw!=boot_stable && ms-boot_change_ms>=FAN_DEBOUNCE_MS) {
        boot_stable=raw;
        if(raw) { boot_press_ms=ms;boot_long_fired=false;screen_activity(ms); }
        else if(!boot_long_fired) {
            fake_preset_index=(fake_preset_index+1)%3;
            const int presets[]={99,22,10};
            fake_set_soc(presets[fake_preset_index]);
            screen_activity(ms);
        }
    }
    if (boot_stable && !boot_long_fired && ms-boot_press_ms>=FAN_BOOT_HOLD_DEBUG_MS) {
        boot_long_fired=true;
        debug_toggle(ms); // fallback if the board's PWR short IRQ is unavailable
    }
}
static void pwr_key_poll(int64_t ms) {
    if (!pmu_ok) return;
    uint8_t irq=0;
    if (pmu_read(0x49,&irq)!=ESP_OK) return;
    if((irq&0x08)!=0) {
        (void)pmu_write(0x49,0x08); // W1C bit3 only
        if(ms-pmu_last_key_ms>=350) {
            pmu_last_key_ms=ms;
            ESP_LOGI(TAG,"ONBOARD PWR short-press event -> debug page toggle");
            debug_toggle(ms);
        }
    }
}

static lv_obj_t *debug_layer = NULL;
static lv_obj_t *debug_label = NULL;
static void make_debug_ui(lv_obj_t *root) {
    debug_layer=lv_obj_create(root);
    lv_obj_set_size(debug_layer,LCD_W,LCD_H);
    lv_obj_set_pos(debug_layer,0,0);
    lv_obj_set_style_radius(debug_layer,0,0);
    lv_obj_set_style_border_width(debug_layer,0,0);
    lv_obj_set_style_pad_all(debug_layer,0,0);
    lv_obj_set_style_bg_color(debug_layer,lv_color_hex(0x080A09),0);
    lv_obj_set_style_bg_opa(debug_layer,LV_OPA_COVER,0);
    lv_obj_clear_flag(debug_layer,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *header=lv_label_create(debug_layer);
    lv_label_set_text(header,"PORTABLE FAN / DEBUG");
    lv_obj_set_pos(header,13,14);
    lv_obj_set_style_text_color(header,lv_color_hex(0xCFFB50),0);
    debug_label=lv_label_create(debug_layer);
    lv_label_set_long_mode(debug_label,LV_LABEL_LONG_WRAP);
    lv_obj_set_width(debug_label,LCD_W-24);
    lv_obj_set_pos(debug_label,12,51);
    lv_obj_set_style_text_color(debug_label,lv_color_hex(0xF0F5E7),0);
    lv_obj_set_style_text_line_space(debug_label,1,0);
    lv_label_set_text(debug_label,"PMU telemetry starting...");
    lv_obj_t *footer=lv_label_create(debug_layer);
    lv_label_set_text(footer,"PWR: BACK | BOOT: FAKE 99/22/10");
    lv_obj_set_pos(footer,13,LCD_H-26);
    lv_obj_set_style_text_color(footer,lv_color_hex(0xCFFB50),0);
    lv_obj_add_flag(debug_layer,LV_OBJ_FLAG_HIDDEN);
}
static void debug_toggle(int64_t ms) {
    debug_mode=!debug_mode;
    if(canvas && debug_layer && bsp_display_lock(100)) {
        if(debug_mode) {lv_obj_add_flag(canvas,LV_OBJ_FLAG_HIDDEN);lv_obj_remove_flag(debug_layer,LV_OBJ_FLAG_HIDDEN);}
        else {lv_obj_add_flag(debug_layer,LV_OBJ_FLAG_HIDDEN);lv_obj_remove_flag(canvas,LV_OBJ_FLAG_HIDDEN);}
        lv_obj_invalidate(lv_screen_active());
        bsp_display_unlock();
    }
    screen_activity(ms);
    ESP_LOGI(TAG,"DEBUG PAGE %s", debug_mode?"OPEN":"CLOSED");
}
static const char *key_phase_name(key_phase_t p) {
    switch (p) {
        case KEY_IDLE:return "IDLE";
        case KEY_WAKE_DOWN:return "WAKE";
        case KEY_WAKE_SETTLE:return "WAKE_GAP";
        case KEY_START_DOWN_1:return "START_1";
        case KEY_START_BETWEEN:return "DBL_GAP";
        case KEY_START_DOWN_2:return "START_2";
        case KEY_STEP_DOWN:return "STEP";
        case KEY_STOP_DOWN:return "STOP_HOLD";
        case KEY_STOP_GUARD:return "STOP_GUARD";
        case KEY_SETTLE:return "SETTLE";
        default:return "?";
    }
}
static void debug_update(int64_t ms) {
    if (!debug_label) return;
    char buf[880];
    const float left_boost_sec=fake_fan_soc * (float)FAN_FAKE_BOOST_EMPTY_MS / 99000.0f;
    char soc_buf[12],vbat_buf[16];
    if(pmu_soc<0) snprintf(soc_buf,sizeof(soc_buf),"N/A");
    else snprintf(soc_buf,sizeof(soc_buf),"%d%%",pmu_soc);
    if(pmu_vbat_mv<0) snprintf(vbat_buf,sizeof(vbat_buf),"N/A");
    else snprintf(vbat_buf,sizeof(vbat_buf),"%.3fV",(double)(pmu_vbat_mv/1000.0f));
    snprintf(buf,sizeof(buf),
      "INPUT / CONTROL\n"
      "POWER/MODE    %s / %s\n"
      "A/B pins      %s / %s\n"
      "Wake needed   %s (est.)\n"
      "Driver est.   %s stage %d\n"
      "Bridge/KEY    %s / %s\n"
      "KEY phase     %s\n"
      "Stop queued   %s\n"
      "Tap/Gap/Set   %d/%d/%dms\n"
      "Power arm     %dms\n"
      "Stop hold     %dms\n"
      "Stop guard    %dms\n"
      "\n"
      "FAN BATTERY / FAKE\n"
      "Displayed     %d%%\n"
      "BOOST left    %.0f sec eq.\n"
      "\n"
      "ESP BATTERY / REAL PMU\n"
      "AXP / Cell    %s / %s\n"
      "Voltage       %s\n"
      "SOC est.      %s\n"
      "Charging      %s\n"
      "USB / VBUS    %s\n"
      "Charge limit  %d mA\n"
      "Uptime        %ld sec",
      s.power_on?"HELD":"UP",mode_name(s.selected_mode),
      key_a.stable_pressed?"DOWN":"UP",key_b.stable_pressed?"DOWN":"UP",
      driver.wake_needed?"YES":"NO",
      driver.hardware_running?"ON":"OFF",driver.hardware_mode,
      FAN_DRIVER_BRIDGE_MODE==FAN_BRIDGE_NATIVE_HOLD?"NATIVE":"LATCHED",
      FAN_ENABLE_MOSFET_KEY?"EN":"OFF",key_phase_name(driver.phase),
      driver.stop_pending?"YES":"NO",
      FAN_DRIVER_TAP_MS,FAN_DRIVER_DOUBLE_GAP_MS,FAN_DRIVER_SETTLE_MS,
      FAN_POWER_ARM_MS, FAN_DRIVER_STOP_HOLD_MS, FAN_DRIVER_STOP_RECOVERY_MS,
      s.battery_percent,(double)left_boost_sec,
      pmu_ok?"OK":"N/A",pmu_battery_present?"YES":"NO",
      vbat_buf,soc_buf,pmu_charge_text(),pmu_usb_present?"YES":"NO",
      pmu_charge_limit_ma,(long)(ms/1000));
    lv_label_set_text(debug_label,buf);
}

static void init_display_ui(void) {
    ESP_LOGI(TAG,"Starting known-working Waveshare V2 BSP + TCA9554 reset sequence");
    lv_display_t *display=bsp_display_start();
    ESP_ERROR_CHECK(display ? ESP_OK : ESP_FAIL);
    ESP_LOGI(TAG,"Panel resolution %ld x %ld",(long)lv_display_get_horizontal_resolution(display),
        (long)lv_display_get_vertical_resolution(display));
    ESP_ERROR_CHECK(bsp_display_brightness_set(FAN_SCREEN_BRIGHTNESS));
    framebuffer=heap_caps_malloc(UI_SIZE*UI_SIZE*sizeof(uint16_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    ESP_ERROR_CHECK(framebuffer ? ESP_OK : ESP_ERR_NO_MEM);
    memset(framebuffer,0,UI_SIZE*UI_SIZE*2);
    if(bsp_display_lock(2000)) {
        lv_obj_t *root=lv_screen_active();
        lv_obj_set_style_bg_color(root,lv_color_black(),0);
        lv_obj_set_style_bg_opa(root,LV_OPA_COVER,0);
        lv_obj_clear_flag(root,LV_OBJ_FLAG_SCROLLABLE);
        canvas=lv_canvas_create(root);
        lv_canvas_set_buffer(canvas,framebuffer,UI_SIZE,UI_SIZE,LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(canvas,UI_X,UI_Y);
        lv_obj_clear_flag(canvas,LV_OBJ_FLAG_SCROLLABLE);
        make_debug_ui(root);
        render_ui(0);
        lv_obj_invalidate(root);
        bsp_display_unlock();
        ESP_LOGI(TAG,"Exact Web UI ready: 240x240 at (64,104)");
    } else ESP_LOGE(TAG,"Could not lock LVGL display");
}
void app_main(void) {
    ESP_LOGI(TAG,"Exact Web UI V9.3: SERIALIZED POWER / MODE CYCLE / SAFE RESTART + FAKE SOC + AXP");
    esp_err_t e=release_v2_panel_reset();
    if(e!=ESP_OK)ESP_LOGE(TAG,"Panel reset failed: %s",esp_err_to_name(e));
#if FAN_ENABLE_BUTTON_INPUT
    init_buttons();
#endif
    driver_key_init();
    gpio_config_t boot_cfg={
        .pin_bit_mask=(1ULL<<FAN_BOOT_GPIO),
        .mode=GPIO_MODE_INPUT,
        .pull_up_en=GPIO_PULLUP_ENABLE,
        .pull_down_en=GPIO_PULLDOWN_DISABLE,
        .intr_type=GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&boot_cfg));
    fake_set_soc(99);
#if FAN_ENABLE_BATTERY_ADC
    init_battery_adc();
#endif
#if !FAN_ENABLE_BATTERY_ADC
    ESP_LOGI(TAG,"Main FAN battery is FAKE, BOOST baseline 180 sec; ESP cell uses real AXP2101");
#endif
    init_display_ui();
    pmu_init();
#if FAN_ENABLE_BATTERY_ADC
    int64_t last_bat=-(int64_t)FAN_BATTERY_PERIOD_MS;
#endif
    int64_t last_ui = 0;
    int64_t last_touch = 0;
    int64_t last_pmu_bat = -FAN_PMU_POLL_BATT_MS;
    int64_t last_pmu_key = 0;
    last_activity_ms = esp_timer_get_time() / 1000;
    motor_apply();
    while(true){
        int64_t ms=esp_timer_get_time()/1000;
#if FAN_ENABLE_BUTTON_INPUT
        poll_buttons(ms);
#endif
        boot_poll(ms);
        fake_battery_tick(ms);
        driver_tick(ms);
        if (ms - last_pmu_key >= FAN_PMU_POLL_MS) {
            last_pmu_key=ms;
            pwr_key_poll(ms);
        }
        if (ms - last_pmu_bat >= FAN_PMU_POLL_BATT_MS) {
            last_pmu_bat=ms;
            pmu_poll_battery(ms);
        }
        if (ms - last_touch >= FAN_TOUCH_POLL_MS) {
            last_touch = ms;
            poll_touch(ms);
        }
        screen_idle_tick(ms);
#if FAN_ENABLE_BATTERY_ADC
        if(ms-last_bat>=FAN_BATTERY_PERIOD_MS){last_bat=ms;measure_battery();}
#endif
        if(ms-last_ui>=FAN_UI_PERIOD_MS){
            last_ui=ms;
            if(s.screen_awake && bsp_display_lock(50)){
                if (debug_mode) debug_update(ms);
                else render_ui(ms);
                bsp_display_unlock();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
