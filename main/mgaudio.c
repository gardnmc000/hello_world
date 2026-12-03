/*
 * mgaudio.c
 *
 *  Created on: 7 Apr 2025
 *      Author: Mike.Gardner
 */
#include "mgaudio.h"
#include "driver/i2s_common.h"
#include "math.h"
#include "storage.h"
#include <stdlib.h>
#include "esp_psram.h"
#include "base.h"
#include "bw_settings.h"
#include "driver/i2s_pdm.h"
#include "esp_heap_caps.h"
#include "freertos/semphr.h"
#include <string.h>


#if MIC_IS_PDM

/*  PDM microphone (IM73D122V01).  At 44.1 kHz the mic clock is 64 x 44.1k = 2.82 MHz.
 *  The S3's converter gives 16-bit PCM, which mic_read() widens to the I2S layout.    */
static i2s_pdm_rx_config_t config = {
    .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(CONFIG_EXAMPLE_SAMPLE_RATE),
    .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
    .gpio_cfg = {
        .clk = CONFIG_I2S_BCK_PIN,
        .din = CONFIG_I2S_DATA_PIN,
        .invert_flags = {
            .clk_inv = false,
        },
    },
};

#else

/*  I2S microphone (ICS-43434)  */
static i2s_std_config_t config = {
    .clk_cfg = {
        .clk_src = I2S_CLK_SRC_DEFAULT,
        .sample_rate_hz = CONFIG_EXAMPLE_SAMPLE_RATE,
        .mclk_multiple = I2S_MCLK_MULTIPLE_256
    },
    .gpio_cfg = {
        .bclk = CONFIG_I2S_BCK_PIN,
        .din = CONFIG_I2S_DATA_PIN,
        .ws = CONFIG_I2S_LRCK_PIN,
        .dout = I2S_PIN_NO_CHANGE,
        .mclk = I2S_PIN_NO_CHANGE,
        .invert_flags = {
            .bclk_inv = false,
            .mclk_inv = false,
            .ws_inv = false ,           
        },
    },
    .slot_cfg = {
        .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
        .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
        .slot_mask = I2S_STD_SLOT_LEFT,
        .slot_mode = I2S_SLOT_MODE_MONO,
        .bit_shift = true,
        .ws_pol = false,
        .ws_width = 32,
        .bit_order_lsb = false,
        
//      .msb_right = false
    }
};

#endif

static const char *TAG = "AUDIO";

/*  Continuous listening (1.6.0).  A capture task reads the microphone without a break into a
 *  ring of blocks in PSRAM.  The sampler task scores every block as it arrives, and on a bird
 *  builds the clip from the ring: pre_roll_ms of audio before the triggering block, then the
 *  trigger and what follows, clip_length_s in all.
 *
 *  Blocks are numbered from 0 as they are captured.  Block n lives in slot n % RING_BLOCKS
 *  and stays there until block n + RING_BLOCKS overwrites it.  The ring holds the longest
 *  clip plus slack, so a clip's first block is still there when its last one arrives.       */

#define BLOCK_MS            ((float) SAMPLE_BUFFER_SIZE * 1000.0f / CONFIG_EXAMPLE_SAMPLE_RATE)
#define CLIP_MAX_BLOCKS     (1 + (BW_MAX_CLIP_LENGTH * CONFIG_EXAMPLE_SAMPLE_RATE / SAMPLE_BUFFER_SIZE) + 1)  /*  109  */
#define RING_SLACK_BLOCKS   32          /*  ~3 s: scoring lag, and time to copy out a clip  */
#define RING_BLOCKS         (CLIP_MAX_BLOCKS + RING_SLACK_BLOCKS)

static int32_t *s_ring = NULL;                  /*  RING_BLOCKS x SAMPLE_BUFFER_SIZE, in PSRAM  */
static bool s_ring_gap[RING_BLOCKS];            /*  Audio lost just before or within this block  */
static volatile uint32_t s_write_seq = 0;       /*  Blocks captured so far: the next block number  */
static SemaphoreHandle_t s_block_ready = NULL;  /*  Given by the capture task after each block  */
static uint16_t *s_clip_buff = NULL;            /*  The 16-bit clip, at the longest clip_length_s  */

/*  Scoring state, used only by the sampler task  */
static uint32_t s_read_seq = 0;                 /*  Next block to score  */
static uint32_t s_trigger_seq = 0;              /*  The block that passed the bird test  */
static uint32_t s_last_clip_end = 0;            /*  A clip never reaches back into the one before  */

/*  DMA buffers the driver dropped because they were not read in time.  With the capture task
 *  reading all the time this should stay at zero; any increase marks a gap in the audio.     */
static volatile uint32_t s_overflows = 0;

static IRAM_ATTR bool on_recv_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx) {
    (void) handle;
    (void) event;
    (void) user_ctx;
    s_overflows++;
    return false;
}

static inline uint32_t write_seq(void) {
    return __atomic_load_n(&s_write_seq, __ATOMIC_ACQUIRE);
}

static inline int32_t *ring_block(uint32_t seq) {
    return s_ring + (size_t) (seq % RING_BLOCKS) * SAMPLE_BUFFER_SIZE;
}

/*  @brief  True while block seq is still in the ring (not yet overwritten, nor being written)  */
static inline bool ring_holds(uint32_t seq) {
    uint32_t w = write_seq();
    return seq < w && (w - seq) < RING_BLOCKS;
}

/*  @brief  Initialise and enable the I2S Channel  */
void i2s_start(i2s_chan_handle_t rx_handle) {
    /* Initialise the channel */
#if MIC_IS_PDM
    config.slot_cfg.slot_mask = MIC_PDM_SLOT;
    esp_err_t err = i2s_channel_init_pdm_rx_mode(rx_handle, &config);
    ESP_LOGI(TAG, "PDM microphone selected: %s", esp_err_to_name(err));
#else
    i2s_channel_init_std_mode(rx_handle, &config);
#endif
    /*  Callbacks can only be registered before the channel is enabled  */
    i2s_event_callbacks_t callbacks = { .on_recv_q_ovf = on_recv_overflow };
    i2s_channel_register_event_callback(rx_handle, &callbacks, NULL);
    /* Before reading data, start the RX channel first */
    i2s_channel_enable(rx_handle);
}

/*  @brief  Reads up to max_samples samples into buf as 32-bit words, whichever microphone is fitted.
 *          The I2S mic's data is used as is.  The PDM mic's 16-bit PCM has its DC offset removed,
 *          as the S3 has no high-pass filter in its converter, and is scaled to the I2S layout.  */
static esp_err_t mic_read(i2s_chan_handle_t rx_handle, int32_t *buf, size_t max_samples,
                          size_t *samples_read, uint32_t millis_to_wait) {
    size_t bytes_read = 0;
#if MIC_IS_PDM
    int16_t *pcm = (int16_t *) buf;
    esp_err_t err = i2s_channel_read(rx_handle, pcm, max_samples * sizeof(int16_t), &bytes_read, millis_to_wait);
    size_t samples = bytes_read / sizeof(int16_t);

    /*  One-pole DC blocker, cut-off ~20 Hz at 44.1 kHz.  Its state runs on between reads  */
    static float x_prev = 0, y_prev = 0;
    const float pole = 0.99715f;
    const float scale = (float) (1u << MIC_PDM_GAIN_SHIFT);

    /*  Widen in place from the top down, so no 16-bit sample is overwritten before it is read,
     *  then filter from the bottom up.                                                       */
    for (size_t i = samples; i-- > 0; ) {
        buf[i] = (int32_t) pcm[i];
    }
    for (size_t i = 0; i < samples; i++) {
        float x = (float) buf[i];
        float y = x - x_prev + pole * y_prev;
        x_prev = x;
        y_prev = y;
        float out = y * scale;
        /*  Clip at full scale; the filter can overshoot a full-scale step slightly  */
        if (out > 2147483520.0f) {
            out = 2147483520.0f;
        } else if (out < -2147483520.0f) {
            out = -2147483520.0f;
        }
        buf[i] = (int32_t) out;
    }
#else
    esp_err_t err = i2s_channel_read(rx_handle, buf, max_samples * sizeof(int32_t), &bytes_read, millis_to_wait);
    size_t samples = bytes_read / sizeof(int32_t);
#endif
    *samples_read = samples;
    return err;
}

/*  @brief  Absolute difference of two samples, computed unsigned so a full-scale swing cannot overflow  */
static inline uint32_t abs_diff_i32(int32_t a, int32_t b) {
    return (a > b) ? (uint32_t) a - (uint32_t) b : (uint32_t) b - (uint32_t) a;
}

/*  @brief  Magnitude of a sample, safe for INT32_MIN  */
static inline uint32_t abs_i32(int32_t a) {
    return (a < 0) ? 0u - (uint32_t) a : (uint32_t) a;
}


/*  @brief  Estimates the RMS slope and the power-weighted frequency of a sample block  */
void analyse_block(const int32_t *buf, uint32_t samples, float *slope_rms, float *freq_hz) {
    float prev = (float) buf[0], sum = 0, sum_sq = 0, diff_sq = 0;
    uint32_t count = samples - 1;

    for (uint32_t i = 1; i < samples; i++) {
        float cur = (float) buf[i];
        float diff = cur - prev;
        diff_sq += diff * diff;
        sum += cur;
        sum_sq += cur * cur;
        prev = cur;
    }

    float mean = sum / count;
    float variance = sum_sq / count - mean * mean;      /*  Excludes the DC offset  */
    *slope_rms = sqrtf(diff_sq / count);

    float ratio = (variance > 0) ? *slope_rms / sqrtf(variance) : 0;
    *freq_hz = (CONFIG_EXAMPLE_SAMPLE_RATE / M_PI) * asinf(fminf(ratio / 2, 1.0f));
}


/*  ------------------------------------------------------------------------------------------
 *  Capture
 *  ------------------------------------------------------------------------------------------  */

/*  @brief  Reads the microphone without a break, one block into each ring slot in turn  */
static void capture_task(void *arg) {
    i2s_chan_handle_t rx_handle = (i2s_chan_handle_t) arg;
    size_t samples_read = 0;
    uint32_t overflows_seen;
    int problems_logged = 0;

    /*  The DMA queue holds stale audio from before this task started (it overflows while
     *  nobody reads), and the modem has only just powered down.  Two blocks flush both.   */
    for (int i = 0; i < 2; i++) {
        mic_read(rx_handle, ring_block(0), SAMPLE_BUFFER_SIZE, &samples_read, BW_I2S_READ_TIMEOUT_MS);
    }
    overflows_seen = s_overflows;
    ESP_LOGI(TAG, "Listening continuously: %d-block ring (%.1f s), %.1f ms per block",
             (int) RING_BLOCKS, RING_BLOCKS * BLOCK_MS / 1000.0f, BLOCK_MS);

    for (;;) {
        uint32_t seq = s_write_seq;
        int32_t *block = ring_block(seq);

        esp_err_t err = mic_read(rx_handle, block, SAMPLE_BUFFER_SIZE, &samples_read, BW_I2S_READ_TIMEOUT_MS);
        bool gap = false;
        if (samples_read < SAMPLE_BUFFER_SIZE) {
            /*  Pad with silence so the block is still whole  */
            memset(block + samples_read, 0, (SAMPLE_BUFFER_SIZE - samples_read) * sizeof(int32_t));
            gap = true;
        }
        uint32_t overflows = s_overflows;
        if (overflows != overflows_seen) {
            gap = true;
            overflows_seen = overflows;
        }
        if (gap && problems_logged < 20) {
            /*  Limited, so a dead microphone cannot flood the log  */
            problems_logged++;
            ESP_LOGW(TAG, "Block %lu: audio lost (%s, %d samples, %lu DMA overflows so far)",
                     (unsigned long) seq, esp_err_to_name(err), (int) samples_read, (unsigned long) overflows);
        }
        s_ring_gap[seq % RING_BLOCKS] = gap;

        /*  Publish the block only once it is complete  */
        __atomic_store_n(&s_write_seq, seq + 1, __ATOMIC_RELEASE);
        xSemaphoreGive(s_block_ready);
    }
}

/*  @brief  Allocates the ring and clip buffers and starts the capture task.  Call once,
 *          from the sampler task, after i2s_start().  False if PSRAM is short.            */
bool audio_capture_start(i2s_chan_handle_t rx_handle) {
    s_ring = heap_caps_malloc((size_t) RING_BLOCKS * SAMPLE_BUFFER_SIZE * sizeof(int32_t), MALLOC_CAP_SPIRAM);
    s_clip_buff = heap_caps_malloc(CLIP_MAX_BLOCKS * SAMPLE_BUFFER_SIZE * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    s_block_ready = xSemaphoreCreateBinary();
    if (s_ring == NULL || s_clip_buff == NULL || s_block_ready == NULL) {
        ESP_LOGE(TAG, "No memory for the audio ring (%u KB) and clip buffer",
                 (unsigned) ((RING_BLOCKS * SAMPLE_BUFFER_SIZE * sizeof(int32_t)) / 1024));
        return false;
    }
    /*  Above the sampler (6) and the reporter (5), so a busy connection cannot starve it  */
    if (xTaskCreate(capture_task, "capture", 4096, rx_handle, 8, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create the capture task");
        return false;
    }
    return true;
}


/*  ------------------------------------------------------------------------------------------
 *  Scoring
 *  ------------------------------------------------------------------------------------------  */

/*  @brief  Scoring resumes with the next block captured, ignoring any not yet scored.
 *          Call after a hold-off or outside the recording window.                        */
void audio_skip_to_now(void) {
    s_read_seq = write_seq();
}

/*  @brief  Scores one block against the tracked background.  True if it passes the bird test  */
static bool score_block(uint32_t seq) {
    /*  Tracked background level.  Zero until the first block has been measured  */
    static float noise_floor = 0;
    /*  For the summary logged every ~10 s  */
    static uint32_t scored = 0;
    static float loudest_rms = 0, loudest_freq = 0;

    /*  The floor rates were tuned when ~1.83 blocks were scored each second (2 per ~1.09 s
     *  burst).  Scoring every block (~10.8 a second), each step is scaled down so the floor
     *  still rises and falls at the same rate per second.                                   */
    static float rise = 0, fall = 0;
    if (rise == 0) {
        float k = BW_FLOOR_RATE_BLOCKS_PER_S / (1000.0f / BLOCK_MS);
        rise = powf(BW_FLOOR_RISE_RATE, k);
        fall = 1.0f - powf(1.0f - BW_FLOOR_FALL_RATE, k);
    }

    float slope_rms, freq_hz;
    analyse_block(ring_block(seq), SAMPLE_BUFFER_SIZE, &slope_rms, &freq_hz);
    if (!ring_holds(seq)) {
        return false;       /*  Overwritten while being scored: the sampler fell far behind  */
    }

    /*  Read once per block, so a change from the server applies at the next block  */
    const float min_floor = g_settings.min_noise_floor;
    if (noise_floor == 0) {
        /*  The minimum applies from the first block, as it does after every update  */
        noise_floor = fmaxf(slope_rms, min_floor);
    }

    /*  A bird stands out from the current background, and is above the range of wind and traffic  */
    bool bird = (slope_rms >= noise_floor * g_settings.bird_level_ratio) && (freq_hz >= g_settings.min_bird_freq_hz);
    if (bird) {
        ESP_LOGI(TAG, "Block %lu: Slope RMS %.0f, Freq %.0f Hz, Floor %.0f, Bird 1",
                 (unsigned long) seq, slope_rms, freq_hz, noise_floor);
    }

    if (slope_rms > loudest_rms) {
        loudest_rms = slope_rms;
        loudest_freq = freq_hz;
    }
    if (++scored >= 108) {
        ESP_LOGI(TAG, "Listening: %lu blocks scored, loudest Slope RMS %.0f at %.0f Hz, Floor %.0f",
                 (unsigned long) scored, loudest_rms, loudest_freq, noise_floor);
        scored = 0;
        loudest_rms = 0;
    }

    /*  Follow the background down quickly, but up slowly so sustained birdsong isn't absorbed  */
    if (slope_rms < noise_floor) {
        noise_floor += (slope_rms - noise_floor) * fall;
    } else {
        noise_floor *= rise;
    }
    if (noise_floor < min_floor) {
        noise_floor = min_floor;
    }
    return bird;
}

/*  @brief  Scores each new block as it is captured, for up to max_wait_ms.
 *          True when a block passes the bird test; audio_record_clip() then builds the clip.  */
bool audio_listen(uint32_t max_wait_ms) {
    TickType_t start = xTaskGetTickCount();
    TickType_t limit = pdMS_TO_TICKS(max_wait_ms);

    for (;;) {
        uint32_t w = write_seq();
        /*  Far behind (only if the sampler was held up): jump to recent audio  */
        if (w - s_read_seq >= RING_BLOCKS - RING_SLACK_BLOCKS / 2) {
            ESP_LOGW(TAG, "Scoring fell %lu blocks behind; skipping to the latest audio",
                     (unsigned long) (w - s_read_seq));
            s_read_seq = w;
        }
        while (s_read_seq < w) {
            uint32_t seq = s_read_seq++;
            if (score_block(seq)) {
                s_trigger_seq = seq;
                return true;
            }
        }
        TickType_t waited = xTaskGetTickCount() - start;
        if (waited >= limit) {
            return false;
        }
        /*  A new block arrives every ~93 ms  */
        xSemaphoreTake(s_block_ready, limit - waited);
    }
}


/*  ------------------------------------------------------------------------------------------
 *  Clips
 *  ------------------------------------------------------------------------------------------  */

/*  @brief  Converts one 32-bit block to 16-bit PCM in out.
 *          (32-bit) b31 : b0  =>  (16-bit)  b15 : b0   note: sign is preserved b31:b23 are lost.
 *          Clips at full scale, as masking a value outside the 16-bit range wraps it to the opposite sign  */
static void convert_block16(const int32_t *in, int shift, uint16_t *out) {
    for (size_t index = 0; index < SAMPLE_BUFFER_SIZE; index++) {
        int32_t sample = in[index] >> shift;
        if (sample > INT16_MAX) {
            sample = INT16_MAX;
        } else if (sample < INT16_MIN) {
            sample = INT16_MIN;
        }
        out[index] = (uint16_t) sample;
    }
}

/*  @brief  The gain for a clip from its loudest sample: the same steps as before 1.6.0,
 *          but measured over the whole clip rather than the two scored blocks.            */
static int clip_right_shift(uint32_t max_volume) {
    if (max_volume >= 0x02000000) {
        return 12;
    } else if (max_volume >= 0x01000000) {
        return 11;
    } else if (max_volume >= 0x00800000) {
        return 10;
    }
    return 9;
}

/*  @brief  Builds the 16-bit wav file for the last trigger: pre_roll_ms of audio before the
 *          triggering block, then the trigger and what follows, clip_length_s in all.
 *          Waits for the rest of the clip to be captured, then saves it.                  */
void audio_record_clip(const char *filespec) {
    /*  Typically 55 blocks (5 s), as before 1.6.0: 1 + 5 / 0.0929 = 54.8, truncated, plus one  */
    float seconds_per_block = BLOCK_MS / 1000.0f;
    size_t clip_blocks = (size_t) (1 + ((float) g_settings.clip_length_s / seconds_per_block)) + 1;
    if (clip_blocks > CLIP_MAX_BLOCKS) {
        clip_blocks = CLIP_MAX_BLOCKS;
    }

    /*  Pre-roll in whole blocks, leaving room for the trigger itself  */
    uint32_t pre_blocks = (uint32_t) ((float) g_settings.pre_roll_ms / BLOCK_MS + 0.5f);
    if (pre_blocks > clip_blocks - 1) {
        pre_blocks = clip_blocks - 1;
    }
    /*  Not before the start of listening, nor back into the previous clip, and only as far
     *  back as the ring still holds                                                          */
    uint32_t start = s_trigger_seq;
    while (pre_blocks > 0 && start > s_last_clip_end && ring_holds(start - 1)) {
        start--;
        pre_blocks--;
    }
    pre_blocks = s_trigger_seq - start;
    uint32_t end = start + clip_blocks;

    /*  Wait for the rest of the clip; allow 2 s beyond its length for a stalled microphone  */
    TickType_t deadline = xTaskGetTickCount() +
                          pdMS_TO_TICKS((uint32_t) (clip_blocks * BLOCK_MS) + 2000);
    while (write_seq() < end && (int32_t) (deadline - xTaskGetTickCount()) > 0) {
        xSemaphoreTake(s_block_ready, pdMS_TO_TICKS(200));
    }

    /*  Whatever was captured in time, and still in the ring, goes into the clip  */
    uint32_t max_volume = 0;
    size_t usable = 0;
    for (uint32_t seq = start; seq < end && ring_holds(seq); seq++) {
        const int32_t *in = ring_block(seq);
        for (size_t i = 0; i < SAMPLE_BUFFER_SIZE; i++) {
            uint32_t v = abs_i32(in[i]);
            if (v > max_volume) {
                max_volume = v;
            }
        }
        usable++;
    }
    int right_shift = clip_right_shift(max_volume);

    int gaps = 0;
    size_t written = 0;
    for (uint32_t seq = start; written < usable; seq++, written++) {
        convert_block16(ring_block(seq), right_shift, s_clip_buff + written * SAMPLE_BUFFER_SIZE);
        /*  A gap flagged on the first block lies before the clip, so does not count  */
        if (seq != start && s_ring_gap[seq % RING_BLOCKS]) {
            gaps++;
        }
    }
    /*  The ring kept every block if the first one is still there after the copy  */
    if (!ring_holds(start) && usable > 0) {
        ESP_LOGW(TAG, "Clip start overwritten while copying; its first blocks may be wrong");
        gaps++;
    }
    /*  A short clip (stalled microphone) is padded to full length with silence  */
    if (written < clip_blocks) {
        memset(s_clip_buff + written * SAMPLE_BUFFER_SIZE, 0,
               (clip_blocks - written) * SAMPLE_BUFFER_SIZE * sizeof(uint16_t));
    }
    s_last_clip_end = end;

    if (gaps == 0 && written == clip_blocks) {
        ESP_LOGI(TAG, "Clip continuous: %lu blocks before the trigger + %lu from it, Max Vol %08lx, Right Shift %d",
                 (unsigned long) pre_blocks, (unsigned long) (clip_blocks - pre_blocks),
                 (unsigned long) max_volume, right_shift);
    } else {
        ESP_LOGW(TAG, "Clip has gaps: %d blocks with lost audio, %d of %d blocks captured (%lu before the trigger)",
                 gaps, (int) written, (int) clip_blocks, (unsigned long) pre_blocks);
    }

    size_t clip_byte_size = clip_blocks * SAMPLE_BUFFER_SIZE * sizeof(uint16_t);
    if (save_recording(filespec, s_clip_buff, clip_byte_size) != 0) {
        ESP_LOGE(TAG, "Failed to save captured clip %s", filespec);
    }
    else {
        ESP_LOGI(TAG, "Captured: %s", filespec);
    }
}
