/**
 * Phase 1 hardware validation for the XIAO ESP32-C6 Round Display.
 *
 * This application deliberately uses the native ESP-IDF LCD and touch APIs:
 * - GC9A01: SPI2, MOSI GPIO18, SCLK GPIO19, CS GPIO1, DC GPIO21
 * - CHSC6X: I2C0, SDA GPIO22, SCL GPIO23, INT GPIO17, address 0x2E
 *
 * The display renderer consumes indexed 64x64 sprite frames. Each index is
 * mapped to an RGB565 palette entry and scaled to three physical pixels, so
 * the 192x192 sprite remains comfortably inside the 240x240 round panel.
 */

#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_gc9a01.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"

#include "sprite_frames.h"

static const char *TAG = "XIAO_ROUND_DISPLAY";

constexpr int LCD_WIDTH = 240;
constexpr int LCD_HEIGHT = 240;
constexpr int LCD_BPP = 16;
constexpr int RENDER_BAND_HEIGHT = 20;

constexpr spi_host_device_t LCD_SPI_HOST = SPI2_HOST;
constexpr int LCD_PIXEL_CLOCK_HZ = 40 * 1000 * 1000;
constexpr gpio_num_t LCD_MOSI = GPIO_NUM_18;
constexpr gpio_num_t LCD_SCLK = GPIO_NUM_19;
constexpr gpio_num_t LCD_CS = GPIO_NUM_1;
constexpr gpio_num_t LCD_DC = GPIO_NUM_21;
constexpr gpio_num_t LCD_BACKLIGHT = GPIO_NUM_0;

constexpr i2c_port_num_t TOUCH_I2C_PORT = I2C_NUM_0;
constexpr gpio_num_t TOUCH_SDA = GPIO_NUM_22;
constexpr gpio_num_t TOUCH_SCL = GPIO_NUM_23;
constexpr gpio_num_t TOUCH_INT = GPIO_NUM_17;
constexpr gpio_num_t BATTERY_ADC = GPIO_NUM_10;

constexpr int SPRITE_SIZE = 64;
constexpr int SPRITE_SCALE = 3;
constexpr int SPRITE_SIZE_PIXELS = SPRITE_SIZE * SPRITE_SCALE;
constexpr int SPRITE_ORIGIN = (LCD_WIDTH - SPRITE_SIZE_PIXELS) / 2;
constexpr int IDLE_FRAME_COUNT = 3;
constexpr int TOUCH_FRAME_INDEX = 1;
constexpr TickType_t IDLE_FRAME_PERIOD = pdMS_TO_TICKS(700);

static constexpr uint16_t rgb565(uint8_t red, uint8_t green, uint8_t blue)
{
    return static_cast<uint16_t>(((red & 0xF8) << 8) | ((green & 0xFC) << 3) | (blue >> 3));
}

static const uint16_t PALETTE[] = {
    rgb565(13, 18, 35),    // 0: uniform display background
    rgb565(8, 10, 20),     // 1: outline
    rgb565(35, 205, 176),  // 2: body
    rgb565(255, 255, 255), // 3: highlights
    rgb565(20, 12, 32),    // 4: eyes and mouth
    rgb565(255, 105, 160), // 5: cheeks and tongue
    rgb565(255, 210, 45),  // 6: antenna
    rgb565(75, 120, 255),  // 7: idle accent
};

static SemaphoreHandle_t s_transfer_done;
static i2c_master_dev_handle_t s_touch_device;
static uint16_t *s_band_buffer;

static bool IRAM_ATTR on_transfer_done(esp_lcd_panel_io_handle_t,
                                       esp_lcd_panel_io_event_data_t *,
                                       void *)
{
    BaseType_t higher_priority_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(s_transfer_done, &higher_priority_task_woken);
    return higher_priority_task_woken == pdTRUE;
}

static esp_err_t init_display(esp_lcd_panel_handle_t *panel_out)
{
    s_transfer_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_transfer_done, ESP_ERR_NO_MEM, TAG, "Transfer semaphore allocation failed");

    s_band_buffer = static_cast<uint16_t *>(heap_caps_malloc(
        LCD_WIDTH * RENDER_BAND_HEIGHT * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    ESP_RETURN_ON_FALSE(s_band_buffer, ESP_ERR_NO_MEM, TAG, "DMA buffer allocation failed");

    spi_bus_config_t bus = {};
    bus.mosi_io_num = LCD_MOSI;
    bus.miso_io_num = GPIO_NUM_NC;
    bus.sclk_io_num = LCD_SCLK;
    bus.quadwp_io_num = GPIO_NUM_NC;
    bus.quadhd_io_num = GPIO_NUM_NC;
    bus.data4_io_num = GPIO_NUM_NC;
    bus.data5_io_num = GPIO_NUM_NC;
    bus.data6_io_num = GPIO_NUM_NC;
    bus.data7_io_num = GPIO_NUM_NC;
    bus.max_transfer_sz = LCD_WIDTH * RENDER_BAND_HEIGHT * sizeof(uint16_t);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "SPI init failed");

    esp_lcd_panel_io_spi_config_t io_config = {};
    io_config.cs_gpio_num = LCD_CS;
    io_config.dc_gpio_num = LCD_DC;
    io_config.spi_mode = 0;
    io_config.pclk_hz = LCD_PIXEL_CLOCK_HZ;
    io_config.trans_queue_depth = 10;
    io_config.on_color_trans_done = on_transfer_done;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 8;

    esp_lcd_panel_io_handle_t io = nullptr;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(
                           static_cast<esp_lcd_spi_bus_handle_t>(LCD_SPI_HOST), &io_config, &io),
                       TAG, "LCD SPI IO init failed");

    esp_lcd_panel_dev_config_t panel_config = {};
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    panel_config.rgb_endian = LCD_RGB_ENDIAN_RGB;
#else
    panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_config.data_endian = LCD_RGB_DATA_ENDIAN_BIG;
#endif
    panel_config.bits_per_pixel = LCD_BPP;
    panel_config.reset_gpio_num = GPIO_NUM_NC;

    esp_lcd_panel_handle_t panel = nullptr;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_gc9a01(io, &panel_config, &panel), TAG, "GC9A01 init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "LCD reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "LCD panel init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, false), TAG, "LCD inversion setup failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(panel, true, false), TAG, "LCD orientation setup failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "LCD enable failed");

    gpio_config_t backlight = {};
    backlight.pin_bit_mask = 1ULL << LCD_BACKLIGHT;
    backlight.mode = GPIO_MODE_OUTPUT;
    ESP_RETURN_ON_ERROR(gpio_config(&backlight), TAG, "Backlight GPIO setup failed");
    ESP_RETURN_ON_ERROR(gpio_set_level(LCD_BACKLIGHT, 1), TAG, "Backlight enable failed");

    *panel_out = panel;
    return ESP_OK;
}

static void render_frame(esp_lcd_panel_handle_t panel, int frame_index)
{
    const uint8_t (*frame)[SPRITE_SIZE] = SPRITE_FRAMES[frame_index];
    const uint16_t background = PALETTE[0];
    const uint16_t black = rgb565(0, 0, 0);

    for (int band_y = 0; band_y < LCD_HEIGHT; band_y += RENDER_BAND_HEIGHT) {
        int buffer_index = 0;
        for (int y = band_y; y < band_y + RENDER_BAND_HEIGHT; ++y) {
            for (int x = 0; x < LCD_WIDTH; ++x) {
                const int dx = x - LCD_WIDTH / 2;
                const int dy = y - LCD_HEIGHT / 2;
                const int distance_squared = dx * dx + dy * dy;
                uint16_t color = background;

                if (distance_squared > 119 * 119) {
                    color = black;
                } else if (x >= SPRITE_ORIGIN && x < SPRITE_ORIGIN + SPRITE_SIZE_PIXELS &&
                           y >= SPRITE_ORIGIN && y < SPRITE_ORIGIN + SPRITE_SIZE_PIXELS) {
                    const int sprite_x = (x - SPRITE_ORIGIN) / SPRITE_SCALE;
                    const int sprite_y = (y - SPRITE_ORIGIN) / SPRITE_SCALE;
                    color = PALETTE[frame[sprite_y][sprite_x]];
                }
                s_band_buffer[buffer_index++] = color;
            }
        }

        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(
            panel, 0, band_y, LCD_WIDTH, band_y + RENDER_BAND_HEIGHT, s_band_buffer));
        xSemaphoreTake(s_transfer_done, portMAX_DELAY);
    }
}

static esp_err_t init_touch()
{
    i2c_master_bus_config_t bus_config = {};
    bus_config.i2c_port = TOUCH_I2C_PORT;
    bus_config.sda_io_num = TOUCH_SDA;
    bus_config.scl_io_num = TOUCH_SCL;
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7;
    bus_config.flags.enable_internal_pullup = 1;

    i2c_master_bus_handle_t bus = nullptr;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_config, &bus), TAG, "I2C bus init failed");

    i2c_device_config_t device_config = {};
    device_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device_config.device_address = 0x2E;
    device_config.scl_speed_hz = 100000;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &device_config, &s_touch_device),
                       TAG, "Touch device setup failed");

    gpio_config_t interrupt = {};
    interrupt.pin_bit_mask = 1ULL << TOUCH_INT;
    interrupt.mode = GPIO_MODE_INPUT;
    interrupt.pull_up_en = GPIO_PULLUP_ENABLE;
    interrupt.pull_down_en = GPIO_PULLDOWN_DISABLE;
    interrupt.intr_type = GPIO_INTR_DISABLE;
    ESP_RETURN_ON_ERROR(gpio_config(&interrupt), TAG, "Touch interrupt GPIO setup failed");
    ESP_LOGI(TAG, "Touch ready: polling CHSC6X at address 0x2E");
    return ESP_OK;
}

static bool read_touch(uint16_t *x, uint16_t *y)
{
    uint8_t packet[5] = {};
    if (i2c_master_receive(s_touch_device, packet, sizeof(packet), 50) != ESP_OK) {
        return false;
    }
    // Seeed CHSC6X packet: count at byte 0, X at byte 2, Y at byte 4.
    if (packet[0] != 1) {
        return false;
    }
    *x = packet[2];
    *y = packet[4];
    return *x < LCD_WIDTH && *y < LCD_HEIGHT;
}

static void init_usb_power_mode()
{
    gpio_config_t battery = {};
    battery.pin_bit_mask = 1ULL << BATTERY_ADC;
    battery.mode = GPIO_MODE_INPUT;
    battery.pull_up_en = GPIO_PULLUP_DISABLE;
    battery.pull_down_en = GPIO_PULLDOWN_DISABLE;
    battery.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&battery));
    ESP_LOGI(TAG, "USB-powered validation mode; battery ADC GPIO10 left high impedance");
}

extern "C" void app_main()
{
    init_usb_power_mode();

    esp_lcd_panel_handle_t panel = nullptr;
    ESP_ERROR_CHECK(init_display(&panel));

    ESP_ERROR_CHECK(init_touch());

    int frame = 0;
    TickType_t next_idle_frame = xTaskGetTickCount() + IDLE_FRAME_PERIOD;
    bool touch_was_active = false;
    render_frame(panel, frame);
    ESP_LOGI(TAG, "Ready: idle animation active; touch changes the face to a smile");

    while (true) {
        const TickType_t now = xTaskGetTickCount();
        uint16_t touch_x = 0;
        uint16_t touch_y = 0;
        const bool touched = read_touch(&touch_x, &touch_y);

        if (touched && !touch_was_active) {
            render_frame(panel, TOUCH_FRAME_INDEX);
            ESP_LOGI(TAG, "Touch at (%u,%u): eyes closed until release", touch_x, touch_y);
        } else if (!touched && touch_was_active) {
            frame = 0;
            next_idle_frame = now + IDLE_FRAME_PERIOD;
            render_frame(panel, frame);
            ESP_LOGI(TAG, "Touch released: idle animation resumed");
        }
        touch_was_active = touched;

        if (!touched && now >= next_idle_frame) {
            frame = (frame + 1) % IDLE_FRAME_COUNT;
            next_idle_frame = now + IDLE_FRAME_PERIOD;
            render_frame(panel, frame);
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
