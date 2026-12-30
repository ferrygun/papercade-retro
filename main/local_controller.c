#include "controller.h"

#include "sticky_touch.h"

static bool running;

const char *controller_transport_name(controller_transport_t transport)
{
    (void)transport;
    return "touch";
}

void controller_load(nvs_handle_t settings)
{
    (void)settings;
}

controller_transport_t controller_transport(void)
{
    return CONTROLLER_TOUCH;
}

esp_err_t controller_start(void)
{
    running = true;
    return ESP_OK;
}

esp_err_t controller_select(controller_transport_t transport)
{
    (void)transport;
    running = true;
    return ESP_OK;
}

bool controller_running(void)
{
    return running;
}

bool controller_connected(void)
{
    return running;
}

uint8_t controller_raw(void)
{
    if (!running) return 0;
    return sticky_touch_buttons();
}

uint32_t controller_reports(void)
{
    return sticky_touch_reports();
}

void controller_request_console(void)
{
}

esp_err_t controller_toggle_usb(void)
{
    return ESP_OK;
}

controller_status_t controller_status(void)
{
    return running ? CONTROLLER_TOUCH_CONNECTED : CONTROLLER_TOUCH_OFF;
}
