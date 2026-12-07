// The RGB light (one WS2812 driven by RMT) and the BOOT button.
#include <string.h>

#include "app.h"
#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "usb-bridge";

static rmt_channel_handle_t chan;
static rmt_encoder_handle_t enc;
static volatile int button = -1;
static led_state_t (*get_state)(void);
static void (*hold_cb)(int);

#define BRIGHT 24 // of 255: plenty indoors

static void led_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (chan == NULL) {
        return;
    }
    static uint8_t grb[3];
    grb[0] = g;
    grb[1] = r;
    grb[2] = b;
    rmt_transmit_config_t tc = {.loop_count = 0};
    if (rmt_transmit(chan, enc, grb, sizeof(grb), &tc) == ESP_OK) {
        rmt_tx_wait_all_done(chan, 50);
    }
}

static int led_init(int gpio)
{
    rmt_tx_channel_config_t cc = {
        .gpio_num = gpio,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, // 0.1 us ticks
        .mem_block_symbols = 64,
        .trans_queue_depth = 2,
    };
    if (rmt_new_tx_channel(&cc, &chan) != ESP_OK) {
        chan = NULL;
        return -1;
    }
    // WS2812: 0 is 0.3 us high and 0.9 us low, 1 is 0.9 us high and 0.3 us low.
    rmt_bytes_encoder_config_t bc = {
        .bit0 = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9},
        .bit1 = {.level0 = 1, .duration0 = 9, .level1 = 0, .duration1 = 3},
        .flags.msb_first = 1,
    };
    if (rmt_new_bytes_encoder(&bc, &enc) != ESP_OK || rmt_enable(chan) != ESP_OK) {
        rmt_del_channel(chan);
        chan = NULL;
        return -1;
    }
    return 0;
}

static void show(led_state_t s, int tick)
{
    // tick counts 100 ms steps.
    int b = BRIGHT;
    switch (s) {
    case LED_SETUP: tick % 10 < 5 ? led_rgb(0, 0, b) : led_rgb(0, 0, 0); break;
    case LED_CONNECTING: tick % 5 < 2 ? led_rgb(b, b / 2, 0) : led_rgb(0, 0, 0); break;
    case LED_UNPAIRED: tick % 20 < 10 ? led_rgb(b / 2, b / 2, b / 2) : led_rgb(0, 0, 0); break;
    case LED_IDLE: led_rgb(0, b, 0); break;
    case LED_ATTACHED: led_rgb(0, b, b); break;
    case LED_ERROR: tick % 3 == 0 ? led_rgb(b, 0, 0) : led_rgb(0, 0, 0); break;
    default: led_rgb(0, 0, 0); break;
    }
}

static void run(void *arg)
{
    int tick = 0;
    int64_t pressed_at = 0;
    led_state_t last = LED_OFF;
    for (;;) {
        int64_t now = esp_timer_get_time() / 1000;
        int down = button >= 0 && gpio_get_level(button) == 0;
        if (down && pressed_at == 0) {
            pressed_at = now;
        }
        int held = pressed_at ? (int)((now - pressed_at) / 1000) : 0;
        if (down) {
            // Feedback while held: blue from 3 s (setup mode), white from 10 s
            // (also clears the page password).
            if (held >= 10) {
                led_rgb(BRIGHT, BRIGHT, BRIGHT);
            } else if (held >= 3) {
                led_rgb(0, 0, BRIGHT);
            } else {
                show(last, tick);
            }
        } else {
            if (pressed_at && held >= 3 && hold_cb) {
                ESP_LOGI(TAG, "button held %d s", held);
                hold_cb(held >= 10 ? 10 : 3);
            }
            pressed_at = 0;
            last = get_state ? get_state() : LED_OFF;
            show(last, tick);
        }
        tick++;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

int indicator_button_down(void) { return button >= 0 && gpio_get_level(button) == 0; }

void indicator_button_off(void) { button = -1; }

void indicator_start(int led_gpio, int button_gpio, led_state_t (*state)(void), void (*on_hold)(int seconds))
{
    get_state = state;
    hold_cb = on_hold;
    if (led_gpio >= 0 && led_init(led_gpio) != 0) {
        ESP_LOGW(TAG, "no RGB light on GPIO %d", led_gpio);
    }
    if (button_gpio >= 0) {
        gpio_config_t gc = {
            .pin_bit_mask = 1ULL << button_gpio,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        if (gpio_config(&gc) == ESP_OK) {
            button = button_gpio;
        }
    }
    xTaskCreate(run, "ubled", 3072, NULL, 3, NULL);
}
