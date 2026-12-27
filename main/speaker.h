#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

void bluetooth_start(void);
const char *bluetooth_codec(void);
void audio_rate(unsigned hz);
void audio_stream(bool active);
void audio_pcm(const uint8_t *data, size_t len);
void phone_volume(uint8_t volume);
void command(const char *line, char *reply, size_t cap);
void voice_link(bool connected);
bool voice_requested(void);
bool voice_mix(int32_t *lr, unsigned frames, unsigned hz, bool enabled);

esp_err_t output_start(unsigned hz);
void output_stop(void);
esp_err_t output_write(const int32_t *stereo, const int32_t *sub, size_t frames);
unsigned output_overflows(void);
esp_err_t amp_init(void);
enum { EQ_SOFT, EQ_MANUAL, EQ_DIRECT, EQ_PROBE };
esp_err_t amp_start(unsigned hz, unsigned xo, bool hp, unsigned profile);
esp_err_t amp_retune(unsigned hz, unsigned xo, bool hp);
esp_err_t amp_gain(int channel, int db);
esp_err_t amp_set(int channel, int db, bool mute);
esp_err_t amp_read(int channel, uint8_t reg, uint8_t *value);
void amp_stop(void);
