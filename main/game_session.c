#include "game_session.h"
#include "sdkconfig.h"
#include "display_config.h"
#include "fast_display.h"
#include "game_audio.h"
#include "battery.h"
#include "settings_ui.h"
#include "sound.h"
#include "nvs.h"
#include "ssd1681_fast.h"
#include "nes_core.h"
#include "snes_core.h"
#include "sticky_touch.h"
#include "game_storage.h"
#include "gb_emulator.h"
#include "input.h"
#include "latest_frame.h"
#include "menu.h"
#include "player_fps.h"
#include "screen.h"
#include "screen_draw.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <sys/stat.h>

static const char *TAG = "player";

/* TEMP TUNING: e-ink particles move slower in the cold, so give each push more
 * frames when it is chilly (2 = normal 40 ms, 3 below 18 C, 4 below 10 C). */
static void apply_temperature(void)
{
    static int applied = -1;
    const int t = battery_temperature_c10();
    /* NES pictures are busier (more dots change each update), so they get one more
     * frame per push to stop old pictures showing through. */
    const int base = gb_emulator_active_system() >= GB_SYSTEM_NES ? 3 : 2;   /* NES and SNES */
    int frames = base;
    if (settings_extra(EXTRA_TEMP_TUNING) && t > -1000) frames = t < 100 ? base + 2 : t < 180 ? base + 1 : base;
    if (frames == applied) return;
    seeed_epaper_ssd1677_set_custom(frames, -1, -1, -1);
    ESP_LOGI(TAG, "PLAYER_TEMP_TUNING,c10,%d,frames,%d", t, frames);
    applied = frames;
}

/* Remember the last game (WAKE INTO GAME) and the 3 most recent ones (top of GAMES).
 * "recent" holds names separated by newlines, newest first. */
enum { RECENT_MAX = 3 };
static void remember_last(const char *name)
{
    nvs_handle_t h;
    if (nvs_open("gamepad", NVS_READWRITE, &h) != ESP_OK) return;
    (void)nvs_set_str(h, "last_game", name);
    static char old[RECENT_MAX * 260], next[RECENT_MAX * 260];
    size_t len = sizeof old;
    if (nvs_get_str(h, "recent", old, &len) != ESP_OK) old[0] = 0;
    size_t n = (size_t)snprintf(next, sizeof next, "%s", name);
    unsigned kept = 1;
    for (char *save = NULL, *tok = strtok_r(old, "\n", &save); tok && kept < RECENT_MAX; tok = strtok_r(NULL, "\n", &save)) {
        if (!strcmp(tok, name)) continue;
        n += (size_t)snprintf(next + n, sizeof next - n, "\n%s", tok);
        ++kept;
    }
    (void)nvs_set_str(h, "recent", next);
    nvs_commit(h);
    nvs_close(h);
}

/* Move recently played games to the front, newest first; the rest stay A-Z. */
static void recent_first(game_entry_t *list, size_t count)
{
    nvs_handle_t h;
    static char buf[RECENT_MAX * 260];
    size_t len = sizeof buf;
    if (nvs_open("gamepad", NVS_READONLY, &h) != ESP_OK) return;
    const esp_err_t e = nvs_get_str(h, "recent", buf, &len);
    nvs_close(h);
    if (e != ESP_OK) return;
    size_t front = 0;
    for (char *save = NULL, *tok = strtok_r(buf, "\n", &save); tok; tok = strtok_r(NULL, "\n", &save))
        for (size_t i = front; i < count; ++i)
            if (!strcmp(list[i].name, tok)) {
                const game_entry_t g = list[i];
                memmove(&list[front + 1], &list[front], (i - front) * sizeof *list);
                list[front++] = g;
                break;
            }
}
static latest_frame_t completed_frame;
static _Atomic bool publish_completed;
static game_entry_t current_game;
static game_entry_t games[GAME_CATALOG_MAX];
static uint8_t *current_rom;
#define AUTO_SLEEP_US (5LL * 60 * 1000000)
static bool game_ready, state_dirty;
static size_t current_rom_size;
static uint32_t current_rom_crc;
static SemaphoreHandle_t core_lock;
static _Atomic bool paused = true;
static uint32_t emulated_frames;
static size_t save_size;
/* The writer owns this buffer while a save is in flight.  The emulator task
 * only touches it while holding core_lock, then SD I/O runs without that lock. */
static uint8_t *save_worker_buffer;
static size_t save_worker_size;
static bool save_worker_pending;
static SemaphoreHandle_t save_worker_lock;
static TaskHandle_t save_worker_task;
static uint32_t save_worker_issued, save_worker_completed;
static bool save_worker_requested;
static esp_err_t save_worker_result;

static unsigned convert_image(gb_video_t *v, const uint8_t *p, uint8_t *out)
{
    if (display_config_get().mode == DISPLAY_GRAYSCALE) {
        fast_display_set_gray_game(p);
        return gb_video_prepare_gray(v, p, out);
    }
    fast_display_set_gray_game(NULL);
    return gb_video_convert_fast(v, p, out);
}

static void emulate(void *unused)
{
    (void)unused;
    int64_t epoch = esp_timer_get_time(), cpu = 0, last_log = epoch;
    uint32_t session_frames = 0, log_frames = 0, skipped_renders = 0;
    bool io_reported = false, skip_next_render = false;
    int16_t audio_frame[576];
    for (;;) {
        if (screen_failed()) break;
        if (atomic_load(&paused)) {
            vTaskDelay(pdMS_TO_TICKS(5));
            epoch = esp_timer_get_time(); session_frames = 0;
            last_log = epoch; log_frames = 0; cpu = 0;
            io_reported = false;
            continue;
        }
        int64_t start = esp_timer_get_time();
        xSemaphoreTake(core_lock, portMAX_DELAY);
        if (atomic_load(&paused)) { xSemaphoreGive(core_lock); continue; }
        gb_emulator_buttons(input_buttons());
        /* Heavy games (e.g. double-speed Game Boy Color): when a frame used most of its
         * time budget, skip drawing the next one. The screen shows ~12 pictures a second,
         * so drawing every other frame is never visible, and the game keeps full speed. */
        bool ok = gb_emulator_frame(skip_next_render);
        size_t audio_count = ok ? gb_emulator_audio_samples(audio_frame, 576) : 0;
        gb_emulator_diagnostics_t diagnostic = gb_emulator_diagnostics();
        ++emulated_frames;
        if (ok && atomic_load(&publish_completed))
            latest_frame_publish(&completed_frame, gb_emulator_pixels());
        xSemaphoreGive(core_lock);
        if (!ok) {
            ESP_LOGE(TAG, "PLAYER_CORE_ERROR,code,%d,argument,0x%04x,pc,0x%04x",
                     diagnostic.error, diagnostic.error_argument, diagnostic.error_pc);
            screen_fail(); break;
        }
        if (audio_count) game_audio_submit(audio_frame, audio_count);
        if (!io_reported && (diagnostic.ignored_io_reads || diagnostic.ignored_io_writes)) {
            ESP_LOGI(TAG, "PLAYER_UNUSED_IO,address,0x%04x,pc,0x%04x,reads,%" PRIu32
                         ",writes,%" PRIu32,
                     diagnostic.first_ignored_io_address, diagnostic.first_ignored_io_pc,
                     diagnostic.ignored_io_reads, diagnostic.ignored_io_writes);
            io_reported = true;
        }
        const int64_t frame_cpu = esp_timer_get_time()-start;
        skip_next_render = !skip_next_render && frame_cpu > 13000;   /* ~80% of a 16.7 ms frame */
        if (skip_next_render) ++skipped_renders;
        cpu += frame_cpu;
        ++session_frames; ++log_frames;
        int64_t remaining = epoch + (int64_t)gb_frame_time_us(session_frames) - esp_timer_get_time();
        if (remaining > 0) vTaskDelay(pdMS_TO_TICKS((remaining+999)/1000));
        else vTaskDelay(1); /* A slow ROM must still let the idle/watchdog task run. */
        int64_t now = esp_timer_get_time();
        if (now-last_log >= 5000000) {
            ESP_LOGI(TAG, "PLAYER_CLOCK,frames,%" PRIu32 ",elapsed_us,%" PRId64 ",cpu_us,%" PRId64
                          ",total_frames,%" PRIu32 ",reports,%" PRIu32 ",skipped,%" PRIu32,
                          log_frames, now-last_log, cpu, emulated_frames, input_report_count(), skipped_renders);
            last_log = now; log_frames = 0; cpu = 0; skipped_renders = 0;
        }
    }
    ESP_LOGE(TAG, "Emulator stopped, core error %d", gb_emulator_error());
    vTaskDelete(NULL);
}

static void snapshot(void)
{
    uint8_t *const packed = screen_packed_image();
    if (atomic_load(&publish_completed) && !atomic_load(&paused)) {
        latest_frame_copy(&completed_frame, packed);
        return;
    }
    xSemaphoreTake(core_lock, portMAX_DELAY);
    memcpy(packed, gb_emulator_pixels(), GB_PACKED_BYTES);
    xSemaphoreGive(core_lock);
}

static void pause_core(void)
{
    atomic_store(&paused, true);
    game_audio_set_playing(false);
    xSemaphoreTake(core_lock, portMAX_DELAY);
    atomic_store(&publish_completed, false);
    xSemaphoreGive(core_lock);
}

static void start_completed_frames(void)
{
    /* Seed even after a ROM change so no old cartridge image can leak into the first live snapshot. */
    xSemaphoreTake(core_lock, portMAX_DELAY);
    latest_frame_seed(&completed_frame, gb_emulator_pixels());
    atomic_store(&publish_completed, true);
    xSemaphoreGive(core_lock);
}

/* Snapshots battery RAM under core_lock, then writes from its own buffer so slow FAT I/O never
 * blocks the emulator. Failed snapshots stay pending; ROM changes and unmounts drain it first. */
static bool save_worker_claim(uint32_t *sequence)
{
    xSemaphoreTake(save_worker_lock, portMAX_DELAY);
    if (!save_worker_requested) {
        xSemaphoreGive(save_worker_lock);
        return false; /* A coalesced request left a stale task notification. */
    }
    *sequence = save_worker_issued;
    save_worker_requested = false;
    xSemaphoreGive(save_worker_lock);
    return true;
}

static esp_err_t save_worker_process(void)
{
    esp_err_t result = ESP_OK;
    if (save_size && (!save_worker_buffer || save_worker_size != save_size))
        return ESP_ERR_INVALID_STATE;
    if (save_size) {
        xSemaphoreTake(core_lock, portMAX_DELAY);
        if (gb_emulator_save_dirty()) {
            if (gb_emulator_save_copy(save_worker_buffer, save_size)) {
                gb_emulator_save_clean();
                save_worker_pending = true;
            } else result = ESP_FAIL;
        }
        xSemaphoreGive(core_lock);
    }
    if (result == ESP_OK && save_worker_pending) {
        int64_t started = esp_timer_get_time();
        result = game_storage_save(&current_game, save_worker_buffer, save_worker_size);
        if (result == ESP_OK) save_worker_pending = false;
        else ESP_LOGE(TAG, "SAVE_FAILED: retaining snapshot for retry");
        ESP_LOGI(TAG, "SAVE_ASYNC,result,%d,bytes,%zu,elapsed_us,%" PRId64,
                 result, save_worker_size, esp_timer_get_time()-started);
    }
    return result;
}

static void save_worker(void *unused)
{
    (void)unused;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t sequence;
        if (!save_worker_claim(&sequence)) continue;

        esp_err_t result = save_worker_process();
        xSemaphoreTake(save_worker_lock, portMAX_DELAY);
        save_worker_result = result;
        save_worker_completed = sequence;
        xSemaphoreGive(save_worker_lock);
    }
}

static bool save_worker_start(void)
{
    save_worker_lock = xSemaphoreCreateMutex();
    return save_worker_lock &&
        xTaskCreate(save_worker, "game_save", 6144, NULL, 1, &save_worker_task) == pdPASS;
}

/* Called only after ensure_saved() drained the previous game's writer. Takes
 * ownership of the preallocated per-ROM snapshot buffer. */
static void save_worker_configure(uint8_t *buffer, size_t size)
{
    uint8_t *old = save_worker_buffer;
    save_worker_buffer = buffer;
    save_worker_size = size;
    save_worker_pending = false;
    if (old) heap_caps_free(old);
}

static bool save_worker_finished(uint32_t sequence, bool *success)
{
    xSemaphoreTake(save_worker_lock, portMAX_DELAY);
    bool done = save_worker_completed >= sequence;
    if (done) *success = save_worker_result == ESP_OK;
    xSemaphoreGive(save_worker_lock);
    return done;
}

static bool save_worker_request(bool wait)
{
    if (!save_worker_task || !save_worker_lock) return false;
    xSemaphoreTake(save_worker_lock, portMAX_DELAY);
    uint32_t sequence = ++save_worker_issued;
    save_worker_requested = true;
    xSemaphoreGive(save_worker_lock);
    xTaskNotifyGive(save_worker_task);
    if (!wait) return true;
    for (;;) {
        bool success;
        if (save_worker_finished(sequence, &success)) return success;
        vTaskDelay(1);
    }
}

static bool persist(void)
{
    /* Also drain harmless no-battery requests before reusing game/card state. */
    return save_worker_request(true);
}

/* Keep the panel context so returning Home does not clean twice. */
unsigned game_session_play(void)
{
    uint8_t *const panel = screen_panel(), *const packed = screen_packed_image();
    gb_video_t *const video = screen_video();
    const display_config_t config = display_config_get();
    /* IDF main=1, timer=22. Brief CPU work
     * outranks background host work; BUSY waits yield. Restore on every exit. */
    const UBaseType_t caller_priority = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, 20);
    start_completed_frames();
    ssd1681_handle_t d = NULL;
    ssd1681_set_status_title(current_game.name + (current_game.name[0] > 0 && current_game.name[0] < 32));
    ssd1681_set_game_view(true); /* Sticky: 3x game-only layout while playing. */
    ssd1681_set_game_shades(packed); /* Sticky: smooth 4-shade halftone */
    esp_err_t error = ssd1681_create(&d);
    if (!error) error = ssd1681_enable_continuous_play(d);
    unsigned reason = 1, custom = 0, activations = 0, settling_left = 0;
    bool analog_on = false;
    int64_t started = esp_timer_get_time(), last_change = started, last_save = started;
    int64_t next_image = 0;
    screen_draw_hud(panel);
    if (config.show_fps) screen_draw_fps(panel,0);
    memset(video, 0, sizeof(*video));
    snapshot(); convert_image(video, packed, panel);
    if (error == ESP_OK) error = ssd1681_power_on(d);
    if (error == ESP_OK) { error = screen_full_refresh(d); ++activations; }
    player_fps_t fps;
    player_fps_reset(&fps,esp_timer_get_time());
    state_dirty = true;
    game_audio_set_playing(error == ESP_OK);
    input_set_gameplay(true);
    atomic_store(&paused, false);
    int64_t last_activity = esp_timer_get_time(), last_check = 0;
    apply_temperature();
    while (error == ESP_OK && !screen_failed()) {
        if (input_hardware_event()) { reason = 1; break; }
        if (esp_timer_get_time() - last_check > 10000000) {   /* every 10 s */
            last_check = esp_timer_get_time();
            apply_temperature();
            if (settings_extra(EXTRA_LOW_BATTERY_OFF) && battery_critical()) {
                ESP_LOGW(TAG, "PLAYER_LOW_BATTERY_OFF,percent,%d", battery_percent());
                reason = GAME_SESSION_IDLE; break;   /* app saves and powers off */
            }
        }
        /* Auto-sleep: nothing pressed for 5 minutes -> leave so the app can save and power off. */
        if (input_buttons()) last_activity = esp_timer_get_time();
        else if (esp_timer_get_time() - last_activity > AUTO_SLEEP_US) {
            ESP_LOGI(TAG, "PLAYER_AUTO_SLEEP");
            reason = GAME_SESSION_IDLE; break;
        }
        if (!input_connected()) { reason = 3; break; }
        /* Pace electrical work before sampling, so a waiting drive never holds
         * an unnecessarily old snapshot. */
        fast_display_wait_slot(d, next_image);
        int64_t now = esp_timer_get_time();
        if (save_size && now-last_save >= 60000000) {
            /* Queue/coalesce the periodic write; never stall the display loop. */
            if (!save_worker_request(false)) ESP_LOGW(TAG, "SAVE_QUEUE_FAILED");
            last_save = now;
        }
        now = esp_timer_get_time();
        unsigned rows = 0;
        if (now >= next_image) {
            snapshot();
            rows = convert_image(video, packed, panel);
            ESP_LOGI("frame", "PLAYER_%s_SAMPLE,due_us,%" PRId64 ",start_us,%" PRId64 ",ready_us,%" PRId64,
                     fast_display_drive_name(config.mode), next_image, now, esp_timer_get_time());
            next_image = fast_display_next_image(next_image, now);
            ESP_LOGI("frame", "PLAYER_%s_IMAGE,mode,%u,rows,%u,time_us,%" PRId64,
                     fast_display_drive_name(config.mode), config.mode, rows, now);
        }
        bool fps_changed=config.show_fps && player_fps_poll(&fps,esp_timer_get_time());
        if (fps_changed) screen_draw_fps(panel,fps.tenths);
        if (rows || fps_changed) last_change = now;
        /* Pending pixels drive the scheduler. Always submit the latest image:
         * a reversal replaces only its own budget. */
        settling_left = fast_display_pending(d);
        if (rows || fps_changed || settling_left) {
            error = fast_display_update(d, panel);
            unsigned attempts = screen_partial_activations(); activations += attempts; custom += attempts;
            if (error) break;
            if (rows && config.show_fps) player_fps_presented(&fps);
            analog_on = true;
            settling_left = fast_display_pending(d);
            if (!settling_left)
                ESP_LOGI(TAG, "PLAYER_%s_SETTLED,custom_total,%u", fast_display_drive_name(config.mode), custom);
        }
        /* Idle shutdown does not refresh or change the image. Keep both RAM
         * planes and the loaded LUT so motion can resume with analog startup. */
        if (!rows && !settling_left && analog_on && now-last_change >= 750000) {
            ssd1681_timing_t timing;
            error = ssd1681_analog_power(d, false, &timing);
            analog_on = false;
        }
    }
    input_set_gameplay(false);
    pause_core();
    ssd1681_set_game_shades(NULL);
    ssd1681_set_game_view(false); /* Menus go back to the full 2x canvas. */
    if (error == ESP_OK && !screen_failed()) {
        if (screen_take_display(d, activations, analog_on)) d = NULL;
        else error = fast_display_finish(d, panel);
    }
    esp_err_t off = ssd1681_destroy(d);
    if (error == ESP_OK) error = off;
    if (error != ESP_OK) screen_fail();
    ESP_LOGI(TAG, "PLAYER_SESSION_END,reason,%u,custom,%u,activations,%u,error,%d", reason, custom, activations, error);
    vTaskPrioritySet(NULL, caller_priority);
    return reason;
}

/* Checkpoints are copied only while the emulator is paused. SD I/O never holds
 * core_lock. A failed write keeps the live state dirty for a later retry. */
static bool save_checkpoint(void)
{
    if (!game_ready || !state_dirty) return true;
    size_t size = gb_emulator_state_size();
    uint8_t *data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) return false;
    xSemaphoreTake(core_lock, portMAX_DELAY);
    const size_t used = gb_emulator_state_save(data, size);   /* SNES: packed, smaller */
    xSemaphoreGive(core_lock);
    esp_err_t error = used ? game_storage_save_state(&current_game, current_rom_crc,
        current_rom_size, data, used) : ESP_FAIL;
    heap_caps_free(data);
    if (error) { ESP_LOGE(TAG, "STATE_SAVE_FAILED,error,%d", error); return false; }
    state_dirty = false;
    ESP_LOGI(TAG, "STATE_SAVED,game,%s,bytes,%zu", current_game.name, used);
    return true;
}

bool game_session_load_checkpoint(void)
{
    /* A queued battery-RAM snapshot must finish before state restore changes
     * the emulator or a later game/storage operation reuses its identity. */
    if (!persist()) {
        menu_notice("SAVE ERROR", "PROGRESS IS STILL IN MEMORY", "CHECK CARD / RETRY FROM HOME");
        return false;
    }
    size_t size = gb_emulator_state_size();
    uint8_t *data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t got = 0;
    esp_err_t error = data ? game_storage_load_state(&current_game, current_rom_crc,
        current_rom_size, data, size, &got) : ESP_ERR_NO_MEM;
    if (!error) {
        xSemaphoreTake(core_lock, portMAX_DELAY);
        if (!gb_emulator_state_load(data, got)) error = ESP_ERR_INVALID_STATE;
        xSemaphoreGive(core_lock);
    }
    heap_caps_free(data);
    if (error) {
        menu_notice("LOAD ERROR", error == ESP_ERR_NOT_FOUND ? "NO SAVED STATE FOR THIS GAME" :
               "SAVED STATE COULD NOT BE LOADED", "CURRENT GAME KEPT");
        return false;
    }
    state_dirty = false;
    ESP_LOGI(TAG, "STATE_LOADED,game,%s,bytes,%zu", current_game.name, got);
    return true;
}

void game_session_mem_mark(const char *where)
{
    ESP_LOGI(TAG, "MEM_MARK,%s,internal_free,%u,largest,%u", where,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

/* SNES X/Y/L/R: the touch pad. */
static uint8_t snes_extra_buttons(void)
{
    return sticky_touch_snes_extra();
}

bool game_session_ensure_saved(void)
{
    if (!game_ready) return true;
    if (persist() && save_checkpoint()) {
        (void)game_storage_save_to_card(&current_game);   /* best effort: without a card the Sticky's copy is used */
        return true;
    }
    menu_notice("SAVE ERROR", "PROGRESS IS STILL IN MEMORY", "CHECK CARD / CHOOSE AGAIN TO RETRY");
    return false;
}

/* Wi-Fi needs ~70 KB of internal RAM (worked at 81 KB free, failed at 59 KB). A loaded game (a SNES one above all) can leave
 * too little, and Wi-Fi then fails with "out of memory". Save it and close it first. */
bool game_session_unload_if_short(size_t internal_needed)
{
    if (!game_ready && !current_rom) return true;
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= internal_needed) return true;
    if (!game_session_ensure_saved()) return false;
    ESP_LOGW(TAG, "PLAYER_UNLOAD_FOR_WIFI,game,%s,internal_free,%u", current_game.name,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    xSemaphoreTake(core_lock, portMAX_DELAY);
    gb_emulator_shutdown();
    game_ready = false;
    heap_caps_free(current_rom); current_rom = NULL; current_rom_size = 0;
    xSemaphoreGive(core_lock);
    save_worker_configure(NULL, 0); save_size = 0;
    ssd1681_set_nes_source(NULL, NULL, NULL);
    return true;
}

static bool load_game(const game_entry_t *entry)
{
    if (!game_session_ensure_saved()) return false;
    game_session_mem_mark("before_rom_read");
    uint8_t *rom = NULL, *candidate_save = NULL, *candidate_snapshot = NULL;
    size_t rom_size = 0;
    esp_err_t error = game_storage_read(entry, &rom, &rom_size);
    if (error == ESP_ERR_NO_MEM && current_rom) {
        /* Big games (up to 4 MB) may not fit next to the game that is still loaded.
         * It was saved above, so unload it to make room and try once more. */
        ESP_LOGW(TAG, "PLAYER_UNLOAD_FOR_ROOM,previous,%s,largest_psram,%u", current_game.name,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        xSemaphoreTake(core_lock, portMAX_DELAY);
        gb_emulator_shutdown();
        game_ready = false;
        heap_caps_free(current_rom); current_rom = NULL; current_rom_size = 0;
        xSemaphoreGive(core_lock);
        save_worker_configure(NULL, 0); save_size = 0;
        error = game_storage_read(entry, &rom, &rom_size);
    }
    if (error) {
        menu_notice("ROM ERROR", error == ESP_ERR_NOT_SUPPORTED ? "UNSUPPORTED OR INVALID CARTRIDGE" : "CANNOT READ ROM FROM CARD", "GAME BOY / COLOR UP TO 4 MB");
        return false;
    }
    size_t candidate_size = gb_emulator_rom_save_size(rom, rom_size);
    bool have_save = false;
    if (candidate_size) {
        candidate_save = heap_caps_malloc(candidate_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        candidate_snapshot = heap_caps_malloc(candidate_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        error = candidate_save && candidate_snapshot ? game_storage_load_save(entry, candidate_save, candidate_size) : ESP_ERR_NO_MEM;
        have_save = error == ESP_OK;
        if (error && error != ESP_ERR_NOT_FOUND) {
            heap_caps_free(candidate_save); heap_caps_free(candidate_snapshot); heap_caps_free(rom);
            menu_notice("SAVE ERROR", "EXISTING SAVE IS UNREADABLE", "SAVE FILE WAS NOT OVERWRITTEN");
            return false;
        }
    }
    /* ROM/save preflight finished with the previous paused game still intact. */
    xSemaphoreTake(core_lock, portMAX_DELAY);
    bool ok = gb_emulator_init(rom, rom_size);
    if (ok) ESP_LOGI(TAG, "PLAYER_GRAPHICS,ram,%s", esp_ptr_external_ram(gb_emulator_pixels()) ? "external" : "internal");
    if (ok) ok = gb_emulator_save_size() == candidate_size;
    if (ok && have_save) ok = gb_emulator_save_load(candidate_save, candidate_size);
    emulated_frames = 0;
    xSemaphoreGive(core_lock);
    heap_caps_free(current_rom); heap_caps_free(candidate_save);
    current_rom = rom; save_size = candidate_size;
    save_worker_configure(candidate_snapshot, candidate_size);
    current_game = *entry; game_ready = ok;
    current_rom_size = rom_size; current_rom_crc = game_storage_crc32(rom, rom_size);
    state_dirty = false;
    if (!ok) { menu_notice("ROM ERROR", "CARTRIDGE COULD NOT START", "CHOOSE ANOTHER GAME"); return false; }
    ESP_LOGI(TAG, "PLAYER_READY,game,%s,rom_bytes,%zu,save_bytes,%zu", entry->name, rom_size, save_size);
    ssd1681_set_picture_request(gb_emulator_request_picture);
    if (gb_emulator_active_system() == GB_SYSTEM_NES)
        ssd1681_set_nes_source(nes_display_indices(), nes_shades(), nes_picture_counter());
    else if (gb_emulator_active_system() == GB_SYSTEM_SNES)   /* same 256-wide picture path as the NES */
        ssd1681_set_nes_source(snes_display_indices(), snes_shades(), snes_picture_counter());
    else ssd1681_set_nes_source(NULL, NULL, NULL);
    if (gb_emulator_active_system() == GB_SYSTEM_NES) ssd1681_set_nes_lightness(nes_lightness());
    else if (gb_emulator_active_system() == GB_SYSTEM_SNES) ssd1681_set_nes_lightness(snes_lightness());
    else ssd1681_set_nes_lightness(NULL);
    {   /* Super Nintendo: X/Y/A/B diamond plus L and R on the touch screen */
        const bool snes = gb_emulator_active_system() == GB_SYSTEM_SNES;
        ssd1681_set_pad_style(snes);
        sticky_touch_set_snes(snes);
        if (snes) snes_set_extra_source(snes_extra_buttons);
    }
    remember_last(entry->name);
    return true;
}


/* Friendly name for menus: "Donkey Kong Country (USA, Europe) (En,Fr).gbc" -> "Donkey Kong Country". */
static void display_name(const char *file, char *out, size_t size)
{
    size_t n = 0;
    if (*file > 0 && *file < 32) ++file;   /* memory-card marker */
    for (const char *p = file; *p && n + 1 < size; ++p) {
        if (*p == '(' || *p == '[') break;
        if (*p == '.' && (!strcasecmp(p, ".gb") || !strcasecmp(p, ".gbc") || !strcasecmp(p, ".gg") || !strcasecmp(p, ".nes") ||
                          !strcasecmp(p, ".sfc") || !strcasecmp(p, ".smc"))) break;
        out[n++] = *p;
    }
    while (n && out[n - 1] == ' ') --n;
    out[n] = 0;
    if (!n) snprintf(out, size, "%s", file);
}
void game_session_display_name(const char *file, char *out, size_t size)
{
    display_name(file, out, size);
}

/* GAMES list: a system tag in front of the name (marker byte 0x10..0x14, drawn as a
 * small pill by screen_draw_menu): GB, GBC, GG, NES, SNES, from the file type. */
static char system_marker(const char *file)
{
    const char *dot = strrchr(file, '.');
    if (!dot) return 0;
    if (!strcasecmp(dot, ".gb")) return '\x10';
    if (!strcasecmp(dot, ".gbc")) return '\x11';
    if (!strcasecmp(dot, ".gg")) return '\x12';
    if (!strcasecmp(dot, ".nes")) return '\x13';
    if (!strcasecmp(dot, ".sfc") || !strcasecmp(dot, ".smc")) return '\x14';
    return 0;
}
static void tagged_name(const char *file, char *out, size_t size)
{
    const char m = system_marker(file);
    if (!m || size < 3) { display_name(file, out, size); return; }
    out[0] = m;
    display_name(file, out + 1, size - 1);
}

void game_session_forget_if_deleted(void)
{
    if (!game_ready) return;
    if (game_storage_exists(&current_game)) return;
    ESP_LOGI(TAG, "PLAYER_FORGET_DELETED,%s", current_game.name);
    game_ready = false; state_dirty = false;
    memset(&current_game, 0, sizeof current_game);
}

static char display_names[GAME_CATALOG_MAX][48];
static char current_display[48];

/* Sticky: pick a game to delete (not the built-in demo, which comes back on boot). */
static bool delete_game_flow(size_t count)
{
    const char *items[GAME_CATALOG_MAX + 1];
    size_t map[GAME_CATALOG_MAX];
    size_t n = 0;
    items[0] = MENU_BACK;
    for (size_t i = 0; i < count; ++i) {
        map[n] = i; items[++n] = display_names[i];
    }
    if (!n) return false;
    unsigned selected = 1;
    int choice = menu_choose("DELETE GAME", "", items, (unsigned)n + 1, &selected, NULL);
    if (choice <= 0) return false;
    const game_entry_t victim = games[map[choice - 1]];
    char question[40], name[24];
    display_name(victim.name, name, sizeof name);
    snprintf(question, sizeof question, "DELETE %s?", name);
    if (!menu_confirm_labels("DELETE GAME", question, "KEEP GAME", "DELETE")) return false;
    if (game_ready && !strcmp(current_game.name, victim.name)) {
        /* Let pending saves finish, then forget the loaded copy so it can't be resumed
         * or autosaved back into existence. */
        (void)game_session_ensure_saved();
        game_ready = false; state_dirty = false;
        memset(&current_game, 0, sizeof current_game);
    }
    if (game_storage_delete(&victim) != ESP_OK) {
        menu_notice("DELETE FAILED", "THE GAME WAS NOT REMOVED", "");
        return false;
    }
    menu_notice("GAME DELETED", name, "ITS SAVES WERE REMOVED TOO");
    return true;
}

bool game_session_select(void)
{
    size_t count = 0; bool truncated = false;
    game_session_mem_mark("games_list");
    esp_err_t error = game_storage_list(games, GAME_CATALOG_MAX, &count, &truncated);
    if (!error && game_storage_card_no_memory() && current_rom) {
        /* The card could not open: the loaded game left too little
         * internal RAM. Save it, close it, and list again. */
        ESP_LOGW(TAG, "PLAYER_UNLOAD_FOR_CARD,game,%s", current_game.name);
        if (game_session_unload_if_short(SIZE_MAX)) error = game_storage_list(games, GAME_CATALOG_MAX, &count, &truncated);
    }
    if (error || !count) {
        menu_notice(error ? "STORAGE ERROR" : "NO GAMES", "USE ADD GAMES ON THE", "HOME MENU TO ADD SOME");
        return false;
    }
    recent_first(games, count);
    const char *items[GAME_CATALOG_MAX + 2];
    items[0] = MENU_BACK;
    for (size_t i = 0; i < count; ++i) {
        tagged_name(games[i].name, display_names[i], sizeof display_names[i]);
        items[i + 1] = display_names[i];
    }
    items[count + 1] = "DELETE A GAME";
    unsigned selected = 1;
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(current_game.name, games[i].name)) selected = (unsigned)i + 1;
    /* Header: free space on the Sticky and the card (card numbers from this listing). */
    char header[72];
    {
        game_storage_space_t sp;
        game_storage_space(&sp, false);
        char a[24], b[24];
        const uint64_t f1 = sp.sticky_free * 10 / (1024 * 1024);
        snprintf(a, sizeof a, "%u.%uMB", (unsigned)(f1 / 10), (unsigned)(f1 % 10));
        if (sp.card) {
            const uint64_t g = sp.card_free * 10 / (1024ull * 1024 * 1024);
            const uint64_t m = sp.card_free / (1024 * 1024);
            if (g >= 10) snprintf(b, sizeof b, "%u.%uGB", (unsigned)(g / 10), (unsigned)(g % 10));
            else snprintf(b, sizeof b, "%uMB", (unsigned)m);
            snprintf(header, sizeof header, "\x02" "FREE: STICKY %s  CARD %s", a, b);
        } else snprintf(header, sizeof header, "\x02" "FREE: STICKY %s", a);
    }
    for (;;) {
        int choice = menu_choose("GAMES", header, items, count + 2, &selected, NULL);
        if (choice <= 0) return false;
        if (choice == (int)count + 1) {
            if (delete_game_flow(count)) return game_session_select();   /* refreshed list */
            continue;
        }
        if (!input_wait_controller()) return false;
        if (!input_mapping_valid() && !input_calibrate()) return false;
        if (load_game(&games[choice - 1])) {
            bool exists = false;
            error = game_storage_has_state(&current_game, current_rom_crc,
                current_rom_size, gb_emulator_state_size(), &exists);
            if (!error && !exists) return true;
            const char *resume_items[] = {"CONTINUE SAVED", "START NEW", MENU_BACK};
            const char *invalid_items[] = {MENU_BACK, "START NEW"};
            unsigned resume_selected = 0;
            if (error) {
                int action = menu_choose("SAVE UNAVAILABLE", "OLD FILE KEPT UNTIL YOU PLAY",
                                  invalid_items, 2, &resume_selected, NULL);
                return action == 1;
            }
            display_name(current_game.name, current_display, sizeof current_display);
            static uint8_t *cover;
            if (!cover) cover = heap_caps_malloc(COVER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            const bool has_cover = settings_extra(EXTRA_COVERS) && cover &&
                                   game_storage_cover_load(&current_game, cover, COVER_BYTES);
            if (has_cover) ssd1681_set_overlay(cover, COVER_W, COVER_H, (400 - COVER_W) / 2, 14);
            int action = menu_choose("SAVED GAME", has_cover ? "\x03" : current_display, resume_items, 3,
                              &resume_selected, NULL);
            ssd1681_set_overlay(NULL, 0, 0, 0, 0);
            if (action == 0) return game_session_load_checkpoint();
            return action == 1;
        }
        if (screen_failed()) return false;
    }
}

void game_session_save_state(void)
{
    state_dirty = true;
    if (game_session_ensure_saved()) menu_notice("GAME SAVED", "CHECKPOINT SAVED TO FLASH", current_game.name);
}

bool game_session_ready(void) { return game_ready; }
const char *game_session_name(void)
{
    display_name(current_game.name, current_display, sizeof current_display);
    return current_display;
}

bool game_session_start(void)
{
    core_lock = xSemaphoreCreateMutex();
    if (core_lock && save_worker_start() &&
        xTaskCreatePinnedToCore(emulate, "gb_player", 8192, NULL, 4, NULL, 1) == pdPASS) return true;
    ESP_LOGE(TAG, "PLAYER_START_FAILED,internal_free,%u,internal_largest,%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return false;
}

/* WAKE INTO GAME: reopen the last game and its checkpoint. */
bool game_session_resume_last(void)
{
    nvs_handle_t h;
    game_entry_t entry = {0};
    size_t len = sizeof entry.name;
    if (nvs_open("gamepad", NVS_READONLY, &h) != ESP_OK) return false;
    const esp_err_t e = nvs_get_str(h, "last_game", entry.name, &len);
    nvs_close(h);
    if (e != ESP_OK || !entry.name[0]) return false;
    /* Waking skips the GAMES list, which is what normally opens game storage. */
    if (game_storage_mount() != ESP_OK) { ESP_LOGW(TAG, "PLAYER_WAKE_NO_STORAGE"); return false; }
    if (!game_storage_exists(&entry)) return false;
    ESP_LOGI(TAG, "PLAYER_WAKE_INTO_GAME,%s", entry.name);
    if (!input_wait_controller() || !load_game(&entry)) return false;
    bool exists = false;
    if (game_storage_has_state(&current_game, current_rom_crc, current_rom_size,
                               gb_emulator_state_size(), &exists) == ESP_OK && exists)
        return game_session_load_checkpoint();
    return true;
}

/* 2x picture of the last game frame for the sleep screen: each Game Boy pixel
 * becomes 2x2 dots, so 4 shades show as 0..4 black dots. 320x288, 1 = black. */
bool game_session_sleep_picture(uint8_t *bits)
{
    if (!game_ready) return false;
    const uint8_t *p = gb_emulator_pixels();
    if (!p) return false;
    memset(bits, 0, 320 / 8 * 288);
    static const uint8_t dots[4][4] = {{0,0,0,0},{1,0,0,0},{1,0,0,1},{1,1,1,1}};
    for (unsigned y = 0; y < GB_HEIGHT; ++y)
        for (unsigned x = 0; x < GB_WIDTH; ++x) {
            const unsigned shade = (p[y * GB_PACKED_ROW + x / 4] >> ((x & 3) * 2)) & 3;
            for (unsigned k = 0; k < 4; ++k) if (dots[shade][k]) {
                const unsigned X = x * 2 + (k & 1), Y = y * 2 + (k >> 1);
                bits[Y * 40 + X / 8] |= (uint8_t)(0x80u >> (X & 7));
            }
        }
    return true;
}

/* SCREENSHOT: the paused frame as a 160x144 greyscale BMP, on the card if present. */
bool game_session_screenshot(bool *on_card, char *name_out, size_t name_len)
{
    if (!game_ready) return false;
    const uint8_t *p = gb_emulator_pixels();
    const char *dir = game_storage_shot_dir(on_card);
    char base[40], path[200];
    display_name(current_game.name, base, sizeof base);
    for (char *c = base; *c; ++c) if (*c == ' ' || *c == '/' || *c == ':') *c = '_';
    unsigned n = 1;
    struct stat st;
    do snprintf(path, sizeof path, "%s/%s-%03u.bmp", dir, base, n);
    while (stat(path, &st) == 0 && ++n < 1000);
    FILE *f = fopen(path, "wb");
    bool ok = f != NULL;
    if (ok) {
        /* 8-bit BMP, 4-entry grey palette, bottom-up rows of 160 bytes. */
        uint8_t h[54 + 16] = {'B', 'M'};
        const uint32_t data = 160u * 144u, off = 54 + 16, total = off + data;
        #define PUT32(o, v) do { h[o] = (uint8_t)(v); h[o+1] = (uint8_t)((v) >> 8); h[o+2] = (uint8_t)((v) >> 16); h[o+3] = (uint8_t)((v) >> 24); } while (0)
        PUT32(2, total); PUT32(10, off); PUT32(14, 40); PUT32(18, 160); PUT32(22, 144);
        h[26] = 1; h[28] = 8; PUT32(34, data); PUT32(38, 2835); PUT32(42, 2835); PUT32(46, 4); PUT32(50, 4);
        static const uint8_t grey[4] = {0xF0, 0xA8, 0x58, 0x10};   /* white .. black */
        for (unsigned i = 0; i < 4; ++i) { h[54 + i * 4] = h[55 + i * 4] = h[56 + i * 4] = grey[i]; }
        #undef PUT32
        ok = fwrite(h, 1, sizeof h, f) == sizeof h;
        uint8_t row[160];
        for (int y = GB_HEIGHT - 1; ok && y >= 0; --y) {
            for (unsigned x = 0; x < GB_WIDTH; ++x) row[x] = (p[y * GB_PACKED_ROW + x / 4] >> ((x & 3) * 2)) & 3;
            ok = fwrite(row, 1, sizeof row, f) == sizeof row;
        }
        if (fclose(f) != 0) ok = false;
    }
    if (*on_card) game_storage_card_release();
    const char *slash = strrchr(path, '/');
    snprintf(name_out, name_len, "%s", slash ? slash + 1 : path);
    ESP_LOGI(TAG, "PLAYER_SCREENSHOT,%s,card,%d,ok,%d", path, *on_card, ok);
    return ok;
}
