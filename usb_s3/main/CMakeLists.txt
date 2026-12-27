idf_component_register(SRCS "app.c" "amp.c" "output.c" "usb.c" INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash esp_driver_gpio esp_driver_i2s esp_driver_i2c esp_hw_support esp_timer)
idf_component_get_property(tusb espressif__tinyusb COMPONENT_LIB)
target_include_directories(${tusb} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
