#include "speaker.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_attr.h"

enum { BLOCK_FRAMES = 128, DMA_BLOCKS = 6, WRITE_TIMEOUT_MS = 50 };
static const int32_t silence[BLOCK_FRAMES * 2];

// One audio task owns both channels. Only the overflow flag is shared with ISRs.
static i2s_chan_handle_t tx[2];
static bool running[2];
static DRAM_ATTR unsigned underrun;
static unsigned overflows;
unsigned output_overflows(void) { return __atomic_load_n(&overflows,__ATOMIC_RELAXED); }

static bool IRAM_ATTR queue_full(i2s_chan_handle_t chan, i2s_event_data_t *event, void *ctx)
{
    // IDF discards the oldest free descriptor on overflow. The two free
    // queues can then have different heads even though their clocks agree.
    __atomic_store_n(&underrun, 1, __ATOMIC_RELAXED);
    return false;
}

static esp_err_t configure(int port, unsigned hz)
{
    const bool master = port == I2S_NUM_0;
    i2s_chan_config_t cfg = I2S_CHANNEL_DEFAULT_CONFIG(port,
        master ? I2S_ROLE_MASTER : I2S_ROLE_SLAVE);
    cfg.dma_desc_num = DMA_BLOCKS;
    cfg.dma_frame_num = BLOCK_FRAMES;
    cfg.auto_clear_after_cb = true;
    esp_err_t err = i2s_new_channel(&cfg, &tx[port], NULL);
    if (err != ESP_OK) return err;

    // IDF 6.0.2 routes slave BCLK/WS with gpio_input_enable() and the
    // input matrix only. Do not switch these pads to GPIO_MODE_INPUT:
    // the I2S0 output matrix must keep driving the external clocks too.
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(hz),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_26,
            .ws = GPIO_NUM_25,
            .dout = master ? GPIO_NUM_27 : GPIO_NUM_32,
            .din = I2S_GPIO_UNUSED,
        },
    };
    std.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT; // 24 MSBs, 8 pad bits, 64 fs
    err = i2s_channel_init_std_mode(tx[port], &std);
    if (err != ESP_OK) return err;
    // Read the pad without changing the I2S output routing or direction.
    err = gpio_input_enable(std.gpio_cfg.dout);
    if (err != ESP_OK) return err;
    const i2s_event_callbacks_t cb = { .on_send_q_ovf = queue_full };
    return i2s_channel_register_event_callback(tx[port], &cb, NULL);
}

static esp_err_t halt_pair(void)
{
    for (int i = 0; i < 2; ++i) {
        if (!running[i]) continue;
        esp_err_t err = i2s_channel_disable(tx[i]);
        if (err != ESP_OK) return err;
        running[i] = false;
    }
    return ESP_OK;
}

void output_stop(void)
{
    if (halt_pair() != ESP_OK) return;
    for (int i = 1; i >= 0; --i) {
        if (tx[i] && i2s_del_channel(tx[i]) == ESP_OK) tx[i] = NULL;
    }
}

static esp_err_t prime_pair(void)
{
    // Preload in READY state: a normal write to a slave without clocks
    // cannot wait for a completed descriptor. Fill both rings completely.
    for (int n = 0; n < DMA_BLOCKS; ++n) {
        for (int i = 0; i < 2; ++i) {
            size_t loaded = 0;
            esp_err_t err = i2s_channel_preload_data(tx[i], silence, sizeof(silence), &loaded);
            if (err != ESP_OK) return err;
            if (loaded != sizeof(silence)) return ESP_ERR_INVALID_SIZE;
        }
    }
    __atomic_store_n(&underrun, 0, __ATOMIC_RELAXED);
    // Arm the slave FIFO before the master produces the first clock edge.
    for (int i = 1; i >= 0; --i) {
        esp_err_t err = i2s_channel_enable(tx[i]);
        if (err != ESP_OK) return err;
        running[i] = true;
    }
    return ESP_OK;
}

esp_err_t output_start(unsigned hz)
{
    if (!hz) return ESP_ERR_INVALID_ARG;
    if (tx[0] || tx[1]) return ESP_ERR_INVALID_STATE;
    esp_err_t err = configure(I2S_NUM_0, hz);
    if (err == ESP_OK) err = configure(I2S_NUM_1, hz);
    if (err == ESP_OK) err = prime_pair();
    if (err != ESP_OK) output_stop();
    return err;
}

esp_err_t output_write(const int32_t *stereo, const int32_t *sub, size_t frames)
{
    if (!stereo || !sub || frames != BLOCK_FRAMES) return ESP_ERR_INVALID_ARG;
    if (!running[0] || !running[1]) return ESP_ERR_INVALID_STATE;
    if (__atomic_exchange_n(&underrun,0,__ATOMIC_RELAXED)) {
        // Never interrupt clocks under live amps. Supervisor powers down first.
        __atomic_add_fetch(&overflows,1,__ATOMIC_RELAXED);
        return ESP_ERR_TIMEOUT;
    }
    for (int i = 0; i < 2; ++i) {
        size_t written = 0;
        esp_err_t err = i2s_channel_write(tx[i], i ? sub : stereo, sizeof(silence),
                                          &written, WRITE_TIMEOUT_MS);
        if (err != ESP_OK || written != sizeof(silence)) {
            // Never continue with only one ring advanced.
            __atomic_store_n(&underrun, 1, __ATOMIC_RELAXED);
            return err != ESP_OK ? err : ESP_ERR_INVALID_SIZE;
        }
    }
    return ESP_OK;
}
