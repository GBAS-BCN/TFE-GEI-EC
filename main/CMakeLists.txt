idf_component_register(SRCS "main.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES esp_lcd esp_lcd_gc9a01 esp_lcd_touch esp_lcd_touch_cst816s driver esp_timer)
