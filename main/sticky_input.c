#include "input.h"

#include <stdatomic.h>
#include <string.h>

#include "controller.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gb_emulator.h"
#include "sticky_touch.h"

enum {
    PIN_UP = 5,
    PIN_DOWN = 6,
    PIN_OK = 4,
    BUTTON_COUNT = 3,
    EVENT_CAPACITY = 16,
};

typedef struct {
    bool raw;
    bool stable;
    bool long_sent;
    int64_t changed;
    int64_t pressed;
} button_state_t;

static const int pins[BUTTON_COUNT] = {PIN_UP, PIN_DOWN, PIN_OK};
static button_state_t states[BUTTON_COUNT];
static _Atomic bool gameplay;
static unsigned events[EVENT_CAPACITY];
static _Atomic unsigned event_read;
static _Atomic unsigned event_write;

static void enqueue(unsigned event)
{
    const unsigned write = atomic_load(&event_write);
    if (write - atomic_load(&event_read) < EVENT_CAPACITY) {
        events[write % EVENT_CAPACITY] = event;
        atomic_store(&event_write, write + 1);
    }
}

void input_inject_event(unsigned event)
{
    enqueue(event);
}

uint8_t input_buttons(void)
{
    uint8_t result = controller_raw();
    if (atomic_load(&gameplay)) {
        if (gpio_get_level(PIN_UP) == 0) result |= GB_BTN_UP;
        if (gpio_get_level(PIN_DOWN) == 0) result |= GB_BTN_DOWN;
        if (gpio_get_level(PIN_OK) == 0) result |= GB_BTN_A;
    }
    return result;
}

unsigned input_hardware_event(void)
{
    const unsigned read = atomic_load(&event_read);
    if (read == atomic_load(&event_write)) return INPUT_NONE;
    const unsigned event = events[read % EVENT_CAPACITY];
    atomic_store(&event_read, read + 1);
    return event;
}

void input_clear_events(void)
{
    while (input_hardware_event() != INPUT_NONE) {
    }
}

bool input_is_gameplay(void) { return atomic_load(&gameplay); }

void input_set_gameplay(bool enabled)
{
    atomic_store(&gameplay, enabled);
}

void input_sample_hardware(void)
{
    const int64_t now = esp_timer_get_time();
    for (unsigned i = 0; i < BUTTON_COUNT; ++i) {
        button_state_t *state = &states[i];
        const bool raw = gpio_get_level(pins[i]) == 0;
        if (raw != state->raw) {
            state->raw = raw;
            state->changed = now;
        }
        if (now - state->changed < 30000 || raw == state->stable) continue;
        state->stable = raw;
        if (raw) {
            state->pressed = now;
            state->long_sent = false;
        } else if (!state->long_sent && !atomic_load(&gameplay)) {
            enqueue(i == 0 ? INPUT_PREVIOUS :
                    i == 1 ? INPUT_NEXT : INPUT_SELECT);
        }
    }
    button_state_t *ok = &states[2];
    if (ok->stable && !ok->long_sent && now - ok->pressed >= 900000) {
        enqueue(INPUT_BACK);
        ok->long_sent = true;
    }
}

static void watch_buttons(void *unused)
{
    (void)unused;
    for (;;) {
        input_sample_hardware();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

esp_err_t input_start_hardware_watch(void)
{
    gpio_config_t config = {
        .pin_bit_mask = (1ULL << PIN_UP) | (1ULL << PIN_DOWN) | (1ULL << PIN_OK),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&config), "sticky_input", "configure buttons");
    for (unsigned i = 0; i < BUTTON_COUNT; ++i) {
        const bool down = gpio_get_level(pins[i]) == 0;
        states[i] = (button_state_t){
            .raw = down, .stable = down, .long_sent = true,
        };
    }
    ESP_RETURN_ON_ERROR(sticky_touch_start(), "sticky_input", "start touch");
    return xTaskCreate(watch_buttons, "sticky_buttons", 2048, NULL, 3, NULL) == pdPASS
               ? ESP_OK : ESP_ERR_NO_MEM;
}

void input_load_mapping(nvs_handle_t settings)
{
    (void)settings;
}

bool input_mapping_valid(void)
{
    return true;
}

bool input_calibrate(void)
{
    return true;
}

void input_remap(void)
{
}

bool input_connected(void)
{
    return true;
}

uint32_t input_report_count(void)
{
    return controller_reports();
}

bool input_wait_controller(void)
{
    return true;
}

void input_wait_release(void)
{
    while (input_buttons() ||
           gpio_get_level(PIN_UP) == 0 ||
           gpio_get_level(PIN_DOWN) == 0 ||
           gpio_get_level(PIN_OK) == 0)
        vTaskDelay(pdMS_TO_TICKS(20));
    vTaskDelay(pdMS_TO_TICKS(40));
    input_clear_events();
}
