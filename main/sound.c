#include "sound.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

/* Buzzer on GPIO48 (Seeed hardware overview). LEDC timer 3 / channel 7 so it never
 * clashes with anything else. Each sound is a few short notes played by a tiny task. */
enum { PIN_BUZZER = 48, DUTY_BITS = 10 };
static bool enabled = true, ready;
static unsigned level = 2;   /* 1 low, 2 medium, 3 high */
static QueueHandle_t queue;

typedef struct { unsigned short hz, ms; } note_t;

static void tone(unsigned hz)
{
    if (!hz) { ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7, 0); ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7); return; }
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_3, hz);
    /* Louder = wider pulses (a piezo is loudest at 50%). */
    static const unsigned duty[4] = {0, 1u << (DUTY_BITS - 7), 1u << (DUTY_BITS - 4), 1u << (DUTY_BITS - 1)};
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7, duty[level & 3]);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7);
}

static void sound_task(void *arg)
{
    (void)arg;
    for (;;) {
        sound_t s;
        if (xQueueReceive(queue, &s, portMAX_DELAY) != pdTRUE) continue;
        static const note_t move[] = {{2600, 8}}, select[] = {{2000, 18}, {3000, 26}}, back[] = {{2400, 14}, {1600, 22}},
            shutter[] = {{3500, 10}, {0, 30}, {2500, 40}}, on[] = {{1500, 60}, {2000, 60}, {3000, 90}},
            off[] = {{3000, 60}, {2000, 60}, {1500, 90}}, warn[] = {{1200, 120}, {0, 80}, {1200, 120}};
        const note_t *n; unsigned count;
        switch (s) {
        case SOUND_MOVE: n = move; count = 1; break;
        case SOUND_SELECT: n = select; count = 2; break;
        case SOUND_BACK: n = back; count = 2; break;
        case SOUND_SHUTTER: n = shutter; count = 3; break;
        case SOUND_ON: n = on; count = 3; break;
        case SOUND_OFF: n = off; count = 3; break;
        default: n = warn; count = 3; break;
        }
        for (unsigned i = 0; i < count; ++i) { tone(n[i].hz); vTaskDelay(pdMS_TO_TICKS(n[i].ms)); }
        tone(0);
    }
}

void sound_init(void)
{
    if (ready) return;
    const ledc_timer_config_t t = {.speed_mode = LEDC_LOW_SPEED_MODE, .timer_num = LEDC_TIMER_3,
                                   .duty_resolution = DUTY_BITS, .freq_hz = 2000, .clk_cfg = LEDC_AUTO_CLK};
    const ledc_channel_config_t c = {.gpio_num = PIN_BUZZER, .speed_mode = LEDC_LOW_SPEED_MODE,
                                     .channel = LEDC_CHANNEL_7, .timer_sel = LEDC_TIMER_3, .duty = 0};
    queue = xQueueCreate(4, sizeof(sound_t));
    if (ledc_timer_config(&t) == ESP_OK && ledc_channel_config(&c) == ESP_OK && queue &&
        xTaskCreate(sound_task, "sound", 2048, NULL, 2, NULL) == pdPASS) ready = true;
    ESP_LOGI("sound", "SOUND_READY,%d", ready);
}

void sound_set_enabled(bool on) { enabled = on; }
void sound_set_level(unsigned l) { level = l > 3 ? 3 : l; enabled = level > 0; }

void sound_play(sound_t s)
{
    if (!enabled || !ready) return;
    (void)xQueueSend(queue, &s, 0);   /* drop if busy: never block the caller */
}
