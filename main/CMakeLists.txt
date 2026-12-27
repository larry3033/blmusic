idf_component_register(SRCS "app.c" "bluetooth.c" "amp.c" "output.c" "voice.c" INCLUDE_DIRS "."
    EMBED_FILES "voice/boot.pcm" "voice/connected.pcm" "voice/disconnected.pcm"
    PRIV_REQUIRES bt nvs_flash esp_driver_i2s esp_driver_gpio esp_driver_i2c)
