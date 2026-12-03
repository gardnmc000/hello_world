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
int32_t i2s_buff[SAMPLE_BUFFER_SIZE];
uint8_t right_shift = 10;

/*  A clip starts with the blocks the detector scored, then carries on from the next sample.
 *  The burst blocks are read straight into s_burst_blocks; s_burst_count says how many of
 *  them the next clip may use (0 when the burst was not one continuous stretch of audio).  */
static int32_t *s_burst_blocks = NULL;          /*  HIST_DEPTH blocks, in PSRAM  */
static int s_burst_count = 0;
static uint32_t s_burst_overflow_mark = 0;      /*  s_overflows when the burst began  */

/*  The 16-bit clip, allocated once at the longest clip_length_s so that no allocation
 *  sits between the trigger and the first fresh block.                                    */
static uint16_t *s_clip_buff = NULL;
#define CLIP_MAX_BLOCKS ((size_t) (1 + (BW_MAX_CLIP_LENGTH * (float) CONFIG_EXAMPLE_SAMPLE_RATE / SAMPLE_BUFFER_SIZE)) + 1)

/*  DMA buffers the driver dropped because they were not read in time.  Counting runs all the
 *  time; idling between bursts overflows by design, so only the change across a clip matters.  */
static volatile uint32_t s_overflows = 0;

static IRAM_ATTR bool on_recv_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx) {
    (void) handle;
    (void) event;
    (void) user_ctx;
    s_overflows++;
    return false;
}

/*  @brief  Allocates the burst and clip buffers once.  False if PSRAM is short  */
static bool audio_buffers_ready(void) {
    if (s_burst_blocks == NULL) {
        s_burst_blocks = heap_caps_malloc(HIST_DEPTH * SAMPLE_BUFFER_SIZE * sizeof(int32_t), MALLOC_CAP_SPIRAM);
    }
    if (s_clip_buff == NULL) {
        s_clip_buff = heap_caps_malloc(CLIP_MAX_BLOCKS * SAMPLE_BUFFER_SIZE * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    }
    return s_burst_blocks != NULL && s_clip_buff != NULL;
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
    if (!audio_buffers_ready()) {
        ESP_LOGE(TAG, "No PSRAM for the audio buffers; clips will be allocated as they are made");
    }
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

/*  @brief  Scans the cI2S buffer contents and accumulates the number of high frequency portions of sound  */
uint32_t get_max_slope(i2s_chan_handle_t rx_handle)  {

    size_t samples_read = 0;
    uint32_t slope =0, max_slope = 0, attempt = 0, accum_slope = 0, max_volume = 0;
    int32_t millis_to_wait = BW_I2S_READ_TIMEOUT_MS,  cur_magnitude = 0,  prv_magnitude = 0;
    int  index;
    /*  Tracked background level, kept between calls.  Zero until the first block has been measured  */
    static float noise_floor = 0;
    uint32_t bird_blocks = 0;
    /*  HIST_DEPTH defines the cut-off duration of the high frequency block within the clip  */
    max_volume = 0;
    /*  The first call comes just after the startup connection, and its first block reads up to
     *  ~3M (the modem powering down, and audio queued since boot). Scored, it would either seed
     *  the noise floor far too high or, against the minimum floor, count as a bird. So the
     *  first block after start-up is read and thrown away.                                  */
    static bool first_call = true;
    if (first_call) {
        first_call = false;
        mic_read(rx_handle, i2s_buff, SAMPLE_BUFFER_SIZE, &samples_read, millis_to_wait);
        ESP_LOGI(TAG, "Discarded the first audio block after start-up");
    }
    /*  Idling overflows the DMA queue, leaving an old partial buffer ahead of newer audio.  */
    /*  Discard one DMA buffer so that join is never scored.                                 */
    mic_read(rx_handle, i2s_buff, BW_I2S_DMA_FRAMES, &samples_read, millis_to_wait);

    /*  From here the audio should be continuous: the burst blocks, then the clip if one follows  */
    s_burst_count = 0;
    s_burst_overflow_mark = s_overflows;
    bool burst_whole = (s_burst_blocks != NULL);

    for (attempt = 0; attempt < HIST_DEPTH; attempt ++) {
        max_slope = 0;
        uint32_t peak_index = 0;
        /*  Kept for the start of the clip if this burst triggers one  */
        int32_t *block = burst_whole ? s_burst_blocks + attempt * SAMPLE_BUFFER_SIZE : i2s_buff;
        /*  read the entire contents of the I2S device buffer (typically 4096 32-bit words)  */
        mic_read(rx_handle, block, SAMPLE_BUFFER_SIZE, &samples_read, millis_to_wait);
        if (samples_read != SAMPLE_BUFFER_SIZE) {
            burst_whole = false;
            ESP_LOGW(TAG, "Block %d: short I2S read of %d samples", (int) attempt, (int) samples_read);
        }
        /*  Compare each element in the sample with the previous element in the sample to determine the slope  */
        for (index=1; index < samples_read; index++) {
            cur_magnitude = block[index];
            prv_magnitude = block[index-1];
            slope = abs_diff_i32(cur_magnitude, prv_magnitude);

            /*  Is this slope a record breaker?  */
            if (slope > max_slope) {
                max_slope = slope;
                peak_index = index;
            }

            if (abs_i32(cur_magnitude) > max_volume) {
                max_volume = abs_i32(cur_magnitude);
            }
        }
        /*  Saturate rather than wrap, so the loudest input cannot produce a tiny score  */
        accum_slope = (max_slope > UINT32_MAX - accum_slope) ? UINT32_MAX : accum_slope + max_slope;

        /*  A failed read would otherwise measure as silence and drag the noise floor down  */
        if (samples_read < 2) {
            ESP_LOGE(TAG, "Block %d: Short I2S read of %d samples", (int) attempt, (int) samples_read);
            continue;
        }

        float slope_rms, freq_hz;

        analyse_block(block, samples_read, &slope_rms, &freq_hz);

        /*  Read once per block, so a change from the server applies at the next block  */
        const float min_floor = g_settings.min_noise_floor;
        if (noise_floor == 0) {
            /*  The minimum applies from the first block, as it does after every update  */
            noise_floor = fmaxf(slope_rms, min_floor);
        }

        /*  A bird stands out from the current background, and is above the range of wind and traffic  */
        bool bird = (slope_rms >= noise_floor * g_settings.bird_level_ratio) && (freq_hz >= g_settings.min_bird_freq_hz);
        if (bird) {
            bird_blocks++;
        }

        //ESP_LOGI(TAG, "Block %d: Max Slope %08x, Slope RMS %.0f, Freq %.0f Hz", (int) attempt, (int) max_slope, slope_rms, freq_hz);
        ESP_LOGI(TAG, "Block %d: Max Slope %08x at index %d, Slope RMS %.0f, Freq %.0f Hz, Floor %.0f, Bird %d", (int) attempt, (int) max_slope, (int) peak_index, slope_rms, freq_hz, noise_floor, (int) bird);

        /*  Follow the background down quickly, but up slowly so sustained birdsong isn't absorbed  */
        if (slope_rms < noise_floor) {
            noise_floor += (slope_rms - noise_floor) * BW_FLOOR_FALL_RATE;
        } else {
            noise_floor *= BW_FLOOR_RISE_RATE;
        }
        if (noise_floor < min_floor) {
            noise_floor = min_floor;
        }


        //ESP_LOGI(TAG, "Max Delta:  %d", (int) max_slope);
    }

    /*   007da000, Right Shift: 9  */
    if (max_volume >= 0x02000000) {
        right_shift = 12;
    } else {
        if (max_volume >= 0x01000000) {
            right_shift = 11;
        } else {
            if (max_volume >= 0x00800000) {
                right_shift = 10;
            } else {
                right_shift = 9;
            }
        }
    }
    ESP_LOGI(TAG, "Acc Slope %08x, Bird blocks: %d, Max Vol:  %08x, Right Shift: %d", (int) accum_slope, (int) bird_blocks, (int) max_volume, (int) right_shift);

    /*  A short read leaves a gap, so such a burst is not put in front of the clip  */
    if (burst_whole && (bird_blocks > 0)) {
        s_burst_count = HIST_DEPTH;
    }

    /*  The number of blocks in this burst that passed the bird test  */
    return (bird_blocks);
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


/*  @brief  Converts one 32-bit block to 16-bit PCM in out, padding a short block with silence.
 *          (32-bit) b31 : b0  =>  (16-bit)  b15 : b0   note: sign is preserved b31:b23 are lost.
 *          Clips at full scale, as masking a value outside the 16-bit range wraps it to the opposite sign  */
static void convert_block16(const int32_t *in, size_t samples, uint16_t *out) {
    for (size_t index = 0; index < samples; index++) {
        int32_t sample = in[index] >> right_shift;
        if (sample > INT16_MAX) {
            sample = INT16_MAX;
        } else if (sample < INT16_MIN) {
            sample = INT16_MIN;
        }
        out[index] = (uint16_t) sample;
    }
    if (samples < SAMPLE_BUFFER_SIZE) {
        memset(out + samples, 0, (SAMPLE_BUFFER_SIZE - samples) * sizeof(uint16_t));
    }
}


/*  @brief  Builds an entire 16 bit PCM wav file.  The clip starts with the blocks that the
 *          detector scored, and carries on from the very next sample, so the sound that
 *          triggered it is at the start.  The total length still follows clip_length_s.   */
void build_clip16(i2s_chan_handle_t rx_handle, const char * filespec)  {

    size_t samples_read = 0;
    int32_t millis_to_wait = BW_I2S_READ_TIMEOUT_MS;
    /*  Typically = 4096 / 44100 = 0.0928 seconds per block, or 10.8 blocks per second  */
    float seconds_per_block = (float) SAMPLE_BUFFER_SIZE / CONFIG_EXAMPLE_SAMPLE_RATE;
    /*  Typically 5 seconds; set by the server's clip_length_s  */
    float required_clip_length = (float) g_settings.clip_length_s;
    /*  Typically 55 blocks (5 s), as before: 1 + 5 / 0.0928 = 54.8, truncated, plus one  */
    size_t clip_blocks = (size_t) (1 + (required_clip_length / seconds_per_block)) + 1;
    size_t clip_byte_size = SAMPLE_BUFFER_SIZE * sizeof(int16_t) * clip_blocks;

    /*  Normally the buffer made at start-up; a per-clip allocation only if that failed  */
    uint16_t *out = NULL;
    bool own_buffer = false;
    if (s_clip_buff != NULL && clip_blocks <= CLIP_MAX_BLOCKS) {
        out = s_clip_buff;
    } else {
        out = calloc(clip_byte_size, 1);
        own_buffer = true;
        if (out == NULL) {
            ESP_LOGE(TAG, "Output buffer allocation failed");
            s_burst_count = 0;
            return;
        }
    }

    /*  The audio is one continuous stretch from the start of the burst, if the burst is used  */
    size_t lead_blocks = (s_burst_count <= (int) clip_blocks) ? (size_t) s_burst_count : 0;
    uint32_t overflow_mark = (lead_blocks > 0) ? s_burst_overflow_mark : s_overflows;
    s_burst_count = 0;

    size_t block = 0;
    for (; block < lead_blocks; block++) {
        convert_block16(s_burst_blocks + block * SAMPLE_BUFFER_SIZE, SAMPLE_BUFFER_SIZE,
                        out + block * SAMPLE_BUFFER_SIZE);
    }

    /*  Then the rest of the clip from the I2S interface  */
    int short_reads = 0;
    for (; block < clip_blocks; block++) {
        esp_err_t err = mic_read(rx_handle, i2s_buff, SAMPLE_BUFFER_SIZE, &samples_read, millis_to_wait);
        /*  A failed or short read is padded with silence and recording carries on,
         *  so the clip is always full length                                        */
        if (err != ESP_OK || samples_read != SAMPLE_BUFFER_SIZE) {
            short_reads++;
            ESP_LOGE(TAG, "Block %d: I2S read %s, %d samples", (int) block, esp_err_to_name(err), (int) samples_read);
        }
        convert_block16(i2s_buff, samples_read, out + block * SAMPLE_BUFFER_SIZE);
    }

    /*  Each overflow is a DMA buffer (~23 ms) of audio missing from the clip  */
    uint32_t lost = s_overflows - overflow_mark;
    if (lost == 0 && short_reads == 0) {
        ESP_LOGI(TAG, "Clip continuous: %d trigger blocks + %d new blocks",
                 (int) lead_blocks, (int) (clip_blocks - lead_blocks));
    } else {
        ESP_LOGW(TAG, "Clip has gaps: %lu DMA buffers dropped, %d short reads (%d trigger blocks + %d new blocks)",
                 (unsigned long) lost, short_reads, (int) lead_blocks, (int) (clip_blocks - lead_blocks));
    }

    if (save_recording(filespec, out, clip_byte_size) != 0) {
        ESP_LOGE(TAG, "Failed to save captured clip %s", filespec);
    }
    else {
        ESP_LOGI(TAG, "Captured: %s", filespec);
    }
    if (own_buffer) {
        free(out);
    }
}
