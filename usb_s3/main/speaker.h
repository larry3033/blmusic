#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

void usb_start(void);
bool usb_read_block(int16_t *lr, bool *primed);
void audio_stream(bool active);
void host_volume(int db, bool mute);
void command(const char *line, char *reply, size_t cap);

esp_err_t output_start(unsigned hz);
void output_stop(void);
esp_err_t output_write(const int16_t *stereo, const int16_t *sub, size_t frames);
esp_err_t amp_init(void);
esp_err_t amp_start(void);
esp_err_t amp_gain(int channel, int db);
esp_err_t amp_set(int channel, int db, bool mute);
esp_err_t amp_read(int channel, uint8_t reg, uint8_t *value);
void amp_stop(void);
