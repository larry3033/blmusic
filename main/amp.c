#include "speaker.h"
#include "tas_biquad.h"
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// TAS5828M, TI SLASEX7C. Public register operations always use Book/Page 0.
enum {
    PDN = GPIO_NUM_19, IO_MS = 50,
    MODE = 0x02, STATE = 0x03, SAP = 0x33, FS_MON = 0x37,
    VOLUME = 0x4c, AGAIN = 0x54, DIE_ID = 0x67, FAULT = 0x70,
    HIZ = 2, PLAY = 3, MUTE = 8, DSP_RESET = 16,
};
static const char *TAG = "tas5828m";
static i2c_master_dev_handle_t dev[2];
static SemaphoreHandle_t lock;
static bool running, muted[2];
static int gain_db[2] = {-12, -12};
// The sub's OUT_B+/- are joined, as are OUT_A+/-. NEVER play it in BTL.
static const uint8_t mode[2] = {0x00, 0x04}; // 384 kHz BD, BTL / PBTL

#define TRY(expr) do { esp_err_t e_ = (expr); if (e_ != ESP_OK) return e_; } while (0)

static void wait_ms(unsigned ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
}

static esp_err_t rd(int ch, uint8_t reg, uint8_t *data, size_t n)
{
    return i2c_master_transmit_receive(dev[ch], &reg, 1, data, n, IO_MS);
}

static esp_err_t wr(int ch, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(dev[ch], data, sizeof(data), IO_MS);
}

static esp_err_t check(int ch, uint8_t reg, uint8_t expected)
{
    uint8_t v;
    TRY(rd(ch, reg, &v, 1));
    if (v == expected) return ESP_OK;
    ESP_LOGE(TAG, "ch%d reg %02x: %02x, expected %02x", ch, reg, v, expected);
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t program(int ch, uint8_t reg, uint8_t value)
{
    TRY(wr(ch, reg, value));
    return check(ch, reg, value);
}

static esp_err_t clocks(int ch)
{
    // 0x37..39: detected Fs, 10-bit BCLK/LRCLK ratio, SCLK missing.
    uint8_t m[3];
    for (int i = 0; i < 6; ++i) {
        TRY(rd(ch, FS_MON, m, sizeof(m)));
        if ((m[0] & 0x0f) && !(m[0] & 0x30) && m[1] == 64 && !(m[2] & 4))
            return ESP_OK;
        wait_ms(2);
    }
    ESP_LOGE(TAG, "ch%d expected 64fs I2S: %02x %02x %02x", ch, m[0], m[1], m[2]);
    return ESP_ERR_TIMEOUT;
}

static esp_err_t healthy(int ch)
{
    uint8_t f[3];
    TRY(rd(ch, FAULT, f, sizeof(f)));
    if (!(f[0] | f[1] | f[2])) return ESP_OK;
    ESP_LOGE(TAG, "ch%d fault 70..72: %02x %02x %02x", ch, f[0], f[1], f[2]);
    return ESP_ERR_INVALID_STATE;
}

// Every write requesting PLAY (even muted) must pass this guard. A chip
// reset restores BTL, so cached mode is never sufficient for the sub.
static esp_err_t play(int ch, bool mute)
{
    TRY(clocks(ch));
    TRY(healthy(ch));
    TRY(check(ch, MODE, mode[ch]));
    return program(ch, STATE, PLAY | (mute ? MUTE : 0));
}

static void shutdown_locked(void)
{
    if (running) {
        for (int i = 0; i < 2; ++i) wr(i, STATE, HIZ | MUTE);
        wait_ms(10); // §7.5.4.2: let the digital ramp finish
    }
    gpio_set_level(PDN, 0);
    running = false;
}

// Called once at boot before launching control tasks. PDN stays low until
// the caller has enabled both I2S streams (continuous silence is fine).
esp_err_t amp_init(void)
{
    if (lock) return ESP_OK;
    const gpio_config_t pin = {.pin_bit_mask = 1ULL << PDN, .mode = GPIO_MODE_OUTPUT};
    TRY(gpio_set_level(PDN, 0));
    TRY(gpio_config(&pin));
    const i2c_master_bus_config_t cfg = {
        .i2c_port = -1, .sda_io_num = GPIO_NUM_21, .scl_io_num = GPIO_NUM_22,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    TRY(i2c_new_master_bus(&cfg, &bus));
    esp_err_t err = ESP_ERR_NO_MEM;
    for (int i = 0; i < 2; ++i) {
        const i2c_device_config_t chip = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x60 + i,
            .scl_speed_hz = 100000,
        };
        err = i2c_master_bus_add_device(bus, &chip, &dev[i]);
        if (err != ESP_OK) goto fail;
    }
    lock = xSemaphoreCreateMutex();
    if (lock) return ESP_OK;
    err = ESP_ERR_NO_MEM;
fail:
    for (int i = 0; i < 2; ++i) {
        if (dev[i]) i2c_master_bus_rm_device(dev[i]);
        dev[i] = NULL;
    }
    i2c_del_master_bus(bus);
    return err;
}

// Only called under lock with BOTH outputs muted in Hi-Z. Never issue a
// normal control write following an unsuccessful book/page restoration.
static esp_err_t select_page(int ch, uint8_t book, uint8_t page)
{
    TRY(wr(ch,0,0));
    TRY(wr(ch,0x7f,book));
    return wr(ch,0,page);
}

static unsigned profile;
static esp_err_t configure_eq(int ch, unsigned hz, unsigned xo, bool hp, bool fresh)
{
    uint8_t buf[21], readback[20], identity[20];
    if (!tas_section(hz,xo,ch==0,profile==EQ_PROBE || !xo || (!ch && !hp),profile==EQ_DIRECT,buf+1)) return ESP_ERR_INVALID_ARG;
    tas_section(hz,0,false,true,false,identity);
    TRY(check(ch,STATE,MUTE|HIZ));
    TRY(check(ch,MODE,mode[ch]));
    // 0x46[4:3]=00 selects input rate; do not assume a fixed 48 kHz DSP.
    uint8_t ctrl;
    TRY(rd(ch,0x46,&ctrl,1));
    if (ctrl&0x18) return ESP_ERR_NOT_SUPPORTED;
    TRY(select_page(ch,0x8c,6));
    TRY(rd(ch,0x5c,readback,8));
    // Require independent EQ and no bypass (SLUUDB4 tables A-2/A-4).
    for (int i=0;i<8;i++) if (readback[i]) return ESP_ERR_NOT_SUPPORTED;
    for (int side=0;side<(ch?1:2);side++) {
        TRY(select_page(ch,0xaa,side?3:1));
        for (int section=0;section<2;section++) {
            if (profile==EQ_PROBE) {
                if (!section) tas_probe(buf+1);
                else memcpy(buf+1,identity,20);
            }
            buf[0]=0x30+20*section;
            if (fresh) {
                TRY(rd(ch,buf[0],readback,20));
                if (memcmp(readback,identity,20)) return ESP_ERR_NOT_SUPPORTED;
            }
            TRY(i2c_master_transmit(dev[ch],buf,sizeof(buf),IO_MS));
            TRY(rd(ch,buf[0],readback,20));
            if (memcmp(readback,buf+1,20)) return ESP_ERR_INVALID_RESPONSE;
        }
    }
    return ESP_OK;
}

static esp_err_t load_eq(unsigned hz,unsigned xo,bool hp,bool fresh)
{
    for (int ch=0;ch<2;ch++) {
        esp_err_t e=configure_eq(ch,hz,xo,hp,fresh);
        TRY(select_page(ch,0,0));
        TRY(check(ch,MODE,mode[ch]));
        if (e!=ESP_OK) {
            ESP_LOGE(TAG,"ch%d EQ profile/readback: %s",ch,esp_err_to_name(e));
            return e;
        }
    }
    return ESP_OK;
}

static esp_err_t start_locked(unsigned hz,unsigned xo,bool hp,bool hardware)
{
    shutdown_locked();
    wait_ms(10);
    TRY(gpio_set_level(PDN, 1));
    wait_ms(10);
    for (int i = 0; i < 2; ++i) {
        // Table 8-36 lists 0x95; TAS5828M silicon also reports 0x98 (TI E2E).
        uint8_t id;
        TRY(rd(i, DIE_ID, &id, 1));
        if (id != 0x95 && id != 0x98) {
            ESP_LOGE(TAG, "ch%d unexpected DIE_ID %02x", i, id);
            return ESP_ERR_INVALID_RESPONSE;
        }
        TRY(program(i, STATE, DSP_RESET | MUTE | HIZ));
        TRY(program(i, MODE, mode[i]));
        TRY(program(i, SAP, 2)); // Philips I2S, 24-bit, PBTL uses left slot
    }
    wait_ms(5);
    for (int i = 0; i < 2; ++i) {
        TRY(clocks(i)); // table 8-5: do not release DSP reset before clocks settle
        TRY(program(i, STATE, MUTE | HIZ));
    }
    wait_ms(10);
    if (hardware) TRY(load_eq(hz,xo,hp,true));
    for (int i = 0; i < 2; ++i) {
        TRY(program(i, AGAIN, -2 * gain_db[i]));
        TRY(program(i, VOLUME, 0xf8)); // -100 dB until explicitly set
        TRY(play(i, true));
        muted[i] = true;
    }
    wait_ms(10);
    TRY(healthy(0));
    TRY(healthy(1));
    running = true;
    return ESP_OK;
}

static esp_err_t finish(esp_err_t err)
{
    if (err != ESP_OK) {
        gpio_set_level(PDN, 0); // fail closed, even if the I2C bus is down
        running = false;
    }
    xSemaphoreGive(lock);
    return err;
}

esp_err_t amp_start(unsigned hz,unsigned xo,bool hp,unsigned selected)
{
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock, portMAX_DELAY);
    profile=selected;
    return finish(start_locked(hz,xo,hp,profile!=EQ_SOFT));
}

static esp_err_t retune_locked(unsigned hz,unsigned xo,bool hp)
{
    if (!running) return ESP_ERR_INVALID_STATE;
    for (int ch=0;ch<2;ch++) TRY(play(ch,true));
    wait_ms(10);
    for (int ch=0;ch<2;ch++) TRY(program(ch,STATE,MUTE|HIZ));
    wait_ms(10);
    TRY(load_eq(hz,xo,hp,false));
    for (int ch=0;ch<2;ch++) {
        TRY(play(ch,true));
        muted[ch]=true;
    }
    return ESP_OK;
}

esp_err_t amp_retune(unsigned hz,unsigned xo,bool hp)
{
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock,portMAX_DELAY);
    return finish(retune_locked(hz,xo,hp));
}

void amp_stop(void)
{
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    shutdown_locked();
    xSemaphoreGive(lock);
}

esp_err_t amp_set(int channel, int db, bool mute)
{
    if ((unsigned)channel >= 2 || db < -100 || db > 0) return ESP_ERR_INVALID_ARG;
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!running) return finish(ESP_ERR_INVALID_STATE);
    esp_err_t err = ESP_OK;
    if (mute && !muted[channel]) err = play(channel, true);
    if (err == ESP_OK) err = program(channel, VOLUME, 0x30 - 2 * db);
    if (err == ESP_OK && !mute && muted[channel]) err = play(channel, false);
    if (err == ESP_OK) muted[channel] = mute;
    return finish(err);
}

static esp_err_t change_gain(int ch, int db)
{
    if (!muted[ch]) TRY(play(ch, true));
    wait_ms(10);
    TRY(program(ch, STATE, MUTE | HIZ));
    wait_ms(10);
    TRY(program(ch, AGAIN, -2 * db));
    TRY(play(ch, true));
    wait_ms(10);
    return muted[ch] ? healthy(ch) : play(ch, false);
}

esp_err_t amp_gain(int channel, int db)
{
    if ((unsigned)channel >= 2 || db < -15 || db > 0) return ESP_ERR_INVALID_ARG;
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (running && gain_db[channel] != db) err = change_gain(channel, db);
    if (err == ESP_OK) gain_db[channel] = db;
    return finish(err);
}

esp_err_t amp_read(int channel, uint8_t reg, uint8_t *value)
{
    if ((unsigned)channel >= 2 || reg > 0x7f || !value) return ESP_ERR_INVALID_ARG;
    if (!lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = running ? rd(channel, reg, value, 1) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(lock);
    return err;
}
