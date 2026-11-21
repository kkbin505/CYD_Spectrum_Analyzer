#include <Arduino.h>
#include <Wire.h>
#include <driver/i2s.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <cstring>

#include "display.h"
#include "spectrum.h"

// ES3C28P / ES3N28P 2.8" ESP32-S3 display module (CYD branch).
// Microphone path: ES8311 codec (ADC) -> I2S -> ESP32-S3, streamed over native USB CDC.
//
//   ES8311 control (I2C, 0x18)  SDA -> GPIO16, SCL -> GPIO15
//   MCLK  (ESP32 -> ES8311)     GPIO4
//   BCLK  (ESP32 -> ES8311)     GPIO5
//   LRCK  (ESP32 -> ES8311)     GPIO7
//   SDOUT (ES8311 -> ESP32)     GPIO6
//   Speaker amp enable          GPIO1 (active low, held off)
//
// Pin source: doc/ES3C28P_pinout.md in SimpleTrack-Logger.
// The ES8311 is an I2S slave: the ESP32 supplies MCLK, BCLK and LRCK, and the
// codec must be configured over I2C before any audio appears on SDOUT.
//
// The firmware reads 24-bit PCM from the codec in 10 ms blocks, packs it as
// signed little-endian 24-bit samples, and streams "ESDQ" frames (sequence
// number, 64-bit sample counter, status bits, CRC32) to the PC over USB CDC.

constexpr i2s_port_t I2S_PORT = I2S_NUM_0;
constexpr int I2S_MCLK_PIN = 4;
constexpr int I2S_BCLK_PIN = 5;
constexpr int I2S_WS_PIN = 7;
constexpr int I2S_DATA_PIN = 6;
constexpr int AMP_EN_PIN = 1;          // active low
constexpr int CODEC_SDA_PIN = 16;
constexpr int CODEC_SCL_PIN = 15;
constexpr uint8_t ES8311_ADDR = 0x18;
constexpr bool MIC_USE_LEFT_CHANNEL = true; // ES8311 is mono; data on left slot

constexpr uint32_t SAMPLE_RATE_HZ = 48000;
constexpr uint32_t MCLK_MULTIPLE = 256;     // MCLK = 256 * fs = 12.288 MHz
constexpr uint16_t CAPTURE_SAMPLES = 480;   // one USB frame = 10 ms
constexpr uint16_t ANALYSIS_SAMPLES = 2048; // spectrum::pushSamples block (kFftSize / 2)
constexpr uint16_t CHANNELS = 1;

// ES8311 analog mic gain settings. The values come from the ESPHome ES8311
// driver; they have not been checked against the ES8311 datasheet or measured.
constexpr uint8_t ES8311_REG_MIC_PGA = 0x14; // analog MIC, PGA gain
constexpr uint8_t ES8311_MIC_PGA_VAL = 0x1A;
constexpr uint8_t ES8311_REG_MIC_GAIN = 0x16; // ADC mic gain (0 dB assumed)
constexpr uint8_t ES8311_MIC_GAIN_VAL = 0x00;
constexpr uint8_t ES8311_REG_ADC_VOL = 0x17;
constexpr uint8_t ES8311_ADC_VOL_VAL = 0xC8;

// USB frame format ("ESDQ", all fields little-endian):
//   [ 0] 4   magic         "ESDQ"
//   [ 4] u32 seq           +1 per captured 10 ms block since boot (also while
//                          not streaming), so any gap means a dropped frame
//   [ 8] u64 first_sample  index of the first sample since boot (seq * 480)
//   [16] u32 status        STATUS_* bits below
//   [20] u16 n_samples     480
//   [22] u16 format        0 = packed int24 (1 = int32, reserved)
//   [24] payload           n_samples * 3 bytes, signed 24-bit LE
//   [24+N] u32 crc32       zlib/IEEE CRC32 over bytes [0, 24+N)
constexpr uint8_t FRAME_MAGIC[4] = {'E', 'S', 'D', 'Q'};
constexpr uint16_t FRAME_HEADER_SIZE = 24;
constexpr uint16_t FRAME_CRC_SIZE = 4;
constexpr uint16_t FORMAT_INT24 = 0;
constexpr float MIC_FULL_SCALE = 8388608.0f; // 2^23

constexpr uint32_t STATUS_ADC_CLIP = 1u << 0;     // a sample in this frame is near full scale
constexpr uint32_t STATUS_I2S_OVF = 1u << 1;      // I2S DMA RX overflow since the previous frame
constexpr uint32_t STATUS_TX_DROP = 1u << 2;      // device dropped frame(s) since the last one queued
constexpr uint32_t STATUS_STREAM_START = 1u << 3; // first frame after 'S'
constexpr int32_t CLIP_LEVEL = 0x7FFF00;          // |sample| at or above this counts as clipped

// USB streaming is off until the host sends 'S' (see pollUsbCommands). While it
// is off the capture loop does no extra work and the on-screen meter is unchanged.
static volatile bool usb_stream_active = false;
static volatile bool pending_start = false;   // set by 'S', reported once
static volatile bool pending_tx_drop = false; // set on any drop, reported once
static bool pending_i2s_ovf = false;          // capture task only
static uint32_t frame_seq = 0;
static uint64_t sample_counter = 0;
static int32_t sample_buffer[CAPTURE_SAMPLES];

// Frames are built in fixed slots and sent by a separate USB TX task, so a slow
// host never blocks I2S capture. If no slot is free the block is dropped; the
// sequence-number gap and STATUS_TX_DROP tell the host.
constexpr size_t TX_FRAME_BYTES =
    FRAME_HEADER_SIZE + CAPTURE_SAMPLES * 3 + FRAME_CRC_SIZE; // 1468
constexpr uint8_t TX_SLOTS = 16; // 160 ms of buffering
static uint8_t tx_slots[TX_SLOTS][TX_FRAME_BYTES];
static QueueHandle_t tx_free_queue = nullptr; // slot indices available to fill
static QueueHandle_t tx_full_queue = nullptr; // slot indices ready to send
static QueueHandle_t i2s_evt_queue = nullptr; // I2S driver events (overflow detection)
static volatile uint32_t stat_frames_dropped = 0;
static uint32_t stat_clip_frames = 0;
static uint32_t stat_i2s_ovf = 0;

// Capture runs on the Arduino core-1 task so I2S is never starved; the FFT and
// display run on core 0. A one-deep queue means the analyser always works on
// the newest block and simply skips blocks it cannot keep up with. The 10 ms
// capture blocks are collected into ANALYSIS_SAMPLES blocks before queueing.
static QueueHandle_t audio_queue = nullptr;
static int32_t analysis_accum[ANALYSIS_SAMPLES]; // owned by loop()
static uint16_t analysis_fill = 0;
static int32_t analysis_block[ANALYSIS_SAMPLES]; // owned by analysisTask

// Timing instrumentation, printed once every 5 s.
static volatile uint32_t stat_analysis_us = 0;

static void analysisTask(void *) {
  for (;;) {
    display::pollTouch();
    if (xQueueReceive(audio_queue, analysis_block, pdMS_TO_TICKS(20)) != pdTRUE) {
      continue;
    }
    const int64_t t0 = esp_timer_get_time();
    spectrum::pushSamples(analysis_block, ANALYSIS_SAMPLES);
    if (spectrum::hasNewSpectrum()) {
      display::update(spectrum::dbaBins(), spectrum::kBinCount,
                      spectrum::binHz(), spectrum::dba(), spectrum::spl(),
                      spectrum::peakSpl());
    }
    stat_analysis_us = static_cast<uint32_t>(esp_timer_get_time() - t0);
    // Keep the core-0 idle task alive so the task watchdog does not fire.
    vTaskDelay(1);
  }
}

static void packInt24LE(uint8_t *dst, int32_t sample) {
  dst[0] = static_cast<uint8_t>(sample & 0xFF);
  dst[1] = static_cast<uint8_t>((sample >> 8) & 0xFF);
  dst[2] = static_cast<uint8_t>((sample >> 16) & 0xFF);
}

static void putU16(uint8_t *p, uint16_t v) { memcpy(p, &v, sizeof(v)); }
static void putU32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }
static void putU64(uint8_t *p, uint64_t v) { memcpy(p, &v, sizeof(v)); }

// Converts raw I2S words to 24-bit values in place and returns STATUS_ADC_CLIP
// if any sample is near full scale.
static uint32_t convertAndCheckClip(int32_t *samples, uint16_t n) {
  uint32_t status = 0;
  for (uint16_t i = 0; i < n; i++) {
    // The codec sends 24-bit samples left-justified in a 32-bit I2S slot.
    const int32_t v = samples[i] >> 8;
    samples[i] = v;
    if (v >= CLIP_LEVEL || v <= -CLIP_LEVEL) {
      status = STATUS_ADC_CLIP;
    }
  }
  return status;
}

// Fills dst (TX_FRAME_BYTES long) with header, packed 24-bit payload and CRC32.
static void buildFrame(uint8_t *dst, uint32_t seq, uint64_t first_sample,
                       uint32_t status, const int32_t *samples24, uint16_t n_samples) {
  memcpy(&dst[0], FRAME_MAGIC, sizeof(FRAME_MAGIC));
  putU32(&dst[4], seq);
  putU64(&dst[8], first_sample);
  putU32(&dst[16], status);
  putU16(&dst[20], n_samples);
  putU16(&dst[22], FORMAT_INT24);

  uint8_t *out = dst + FRAME_HEADER_SIZE;
  for (uint16_t i = 0; i < n_samples; i++) {
    packInt24LE(&out[i * 3], samples24[i]);
  }
  const size_t crc_off = FRAME_HEADER_SIZE + n_samples * 3;
  // The ROM CRC32 with init 0 matches zlib.crc32 (IEEE 802.3).
  putU32(&dst[crc_off], esp_rom_crc32_le(0, dst, crc_off));
}

// Writes n bytes to the USB CDC port. Gives up after 200 ms so a host that has
// stopped reading cannot wedge the TX task. A partial frame is resynchronised
// by the host on the next magic word.
static bool writeAll(const uint8_t *p, size_t n) {
  size_t off = 0;
  const int64_t deadline = esp_timer_get_time() + 200000;
  while (off < n) {
    if (esp_timer_get_time() > deadline) {
      return false;
    }
    const int avail = Serial.availableForWrite();
    if (avail <= 0) {
      vTaskDelay(1);
      continue;
    }
    size_t chunk = static_cast<size_t>(avail);
    if (chunk > n - off) {
      chunk = n - off;
    }
    off += Serial.write(p + off, chunk);
  }
  return true;
}

// Host protocol (one ASCII byte each, read whenever available):
//   'S'  start binary frame stream
//   'P'  stop binary frame stream
//   'I'  print a '#' info line (only while the stream is stopped)
static void pollUsbCommands() {
  while (Serial.available() > 0) {
    const int c = Serial.read();
    if (c == 'S') {
      if (!usb_stream_active) {
        pending_start = true;
      }
      usb_stream_active = true;
    } else if (c == 'P') {
      usb_stream_active = false;
    } else if (c == 'I' && !usb_stream_active) {
      Serial.printf("# info fs=%u frame=%u channels=%u format=%u fullscale=%.0f magic=ESDQ\n",
                    SAMPLE_RATE_HZ, CAPTURE_SAMPLES, CHANNELS, FORMAT_INT24,
                    MIC_FULL_SCALE);
    }
  }
}

static void usbTxTask(void *) {
  uint8_t slot;
  for (;;) {
    pollUsbCommands();
    if (!usb_stream_active) {
      // Recycle any frames left over from the previous session.
      while (xQueueReceive(tx_full_queue, &slot, 0) == pdTRUE) {
        xQueueSend(tx_free_queue, &slot, 0);
      }
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    if (xQueueReceive(tx_full_queue, &slot, pdMS_TO_TICKS(10)) != pdTRUE) {
      continue;
    }
    if (!writeAll(tx_slots[slot], TX_FRAME_BYTES)) {
      // Possibly a partial frame on the wire; the host resyncs on the magic.
      stat_frames_dropped++;
      pending_tx_drop = true;
    }
    xQueueSend(tx_free_queue, &slot, 0);
  }
}

static bool es8311Write(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(ES8311_ADDR);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

// Register sequence follows the ESPHome ES8311 driver for MCLK = 256 * fs.
// The dividers depend only on the MCLK / fs ratio (256), so the same values
// serve 48 kHz with MCLK = 12.288 MHz. They come from that driver and are not
// confirmed against the datasheet. Verify on hardware.
static bool setupES8311() {
  bool ok = true;

  ok &= es8311Write(0x00, 0x1F); // reset
  delay(20);
  ok &= es8311Write(0x00, 0x00); // release reset

  // Clock: MCLK from the MCLK pin, pre_div = 1, pre_mult = 1, single-speed
  ok &= es8311Write(0x01, 0x3F);
  ok &= es8311Write(0x02, 0x00);
  ok &= es8311Write(0x03, 0x10); // fs_mode = 0, adc_osr
  ok &= es8311Write(0x04, 0x10); // dac_osr
  ok &= es8311Write(0x05, 0x00); // adc_div = 1, dac_div = 1
  ok &= es8311Write(0x06, 0x03); // bclk_div = 4 (BCLK = MCLK / 4 = 64 * fs)
  ok &= es8311Write(0x07, 0x00); // LRCK divider high
  ok &= es8311Write(0x08, 0xFF); // LRCK divider low (256 * fs MCLK)

  // Format: 24-bit in and out, I2S
  ok &= es8311Write(0x09, 0x00);
  ok &= es8311Write(0x0A, 0x00);

  // Analog microphone input
  ok &= es8311Write(ES8311_REG_MIC_PGA, ES8311_MIC_PGA_VAL);
  ok &= es8311Write(ES8311_REG_MIC_GAIN, ES8311_MIC_GAIN_VAL);
  ok &= es8311Write(ES8311_REG_ADC_VOL, ES8311_ADC_VOL_VAL);

  // Power up
  ok &= es8311Write(0x0D, 0x01);
  ok &= es8311Write(0x0E, 0x02);
  ok &= es8311Write(0x12, 0x00);
  ok &= es8311Write(0x13, 0x10);
  ok &= es8311Write(0x1C, 0x6A);
  ok &= es8311Write(0x37, 0x08);
  ok &= es8311Write(0x00, 0x80); // power-on

  return ok;
}

static bool setupI2SMic() {
  i2s_config_t config;
  memset(&config, 0, sizeof(config));
  config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_RX);
  config.sample_rate = SAMPLE_RATE_HZ;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  config.channel_format = MIC_USE_LEFT_CHANNEL ? I2S_CHANNEL_FMT_ONLY_LEFT
                                               : I2S_CHANNEL_FMT_ONLY_RIGHT;
  config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  config.dma_buf_count = 16;
  config.dma_buf_len = 256;
  config.use_apll = true;
  config.tx_desc_auto_clear = false;
  config.fixed_mclk = SAMPLE_RATE_HZ * MCLK_MULTIPLE; // MCLK output for the codec

  i2s_pin_config_t pins;
  memset(&pins, 0, sizeof(pins));
  pins.mck_io_num = I2S_MCLK_PIN;
  pins.bck_io_num = I2S_BCLK_PIN;
  pins.ws_io_num = I2S_WS_PIN;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = I2S_DATA_PIN;

  // The event queue reports I2S_EVENT_RX_Q_OVF when the DMA ring overflows.
  esp_err_t err = i2s_driver_install(I2S_PORT, &config, 16, &i2s_evt_queue);
  if (err != ESP_OK) {
    Serial.printf("# error: i2s_driver_install failed: %d\n", err);
    return false;
  }

  err = i2s_set_pin(I2S_PORT, &pins);
  if (err != ESP_OK) {
    Serial.printf("# error: i2s_set_pin failed: %d\n", err);
    return false;
  }

  i2s_zero_dma_buffer(I2S_PORT);
  return true;
}

static bool readMicFrame(int32_t *dst, size_t n_samples) {
  size_t bytes_needed = n_samples * sizeof(int32_t);
  size_t bytes_read = 0;
  uint8_t *write_ptr = reinterpret_cast<uint8_t *>(dst);

  while (bytes_read < bytes_needed) {
    size_t chunk = 0;
    esp_err_t err = i2s_read(I2S_PORT, write_ptr + bytes_read,
                             bytes_needed - bytes_read, &chunk, portMAX_DELAY);
    if (err != ESP_OK) {
      Serial.printf("# error: i2s_read failed: %d\n", err);
      return false;
    }
    if (chunk == 0) {
      continue;
    }
    bytes_read += chunk;
  }
  return true;
}

// Drains the I2S event queue without blocking; true if an RX overflow was seen.
static bool pollI2SOverflow() {
  bool ovf = false;
  i2s_event_t evt;
  while (i2s_evt_queue != nullptr && xQueueReceive(i2s_evt_queue, &evt, 0) == pdTRUE) {
    if (evt.type == I2S_EVENT_RX_Q_OVF) {
      ovf = true;
    }
  }
  return ovf;
}

// Appends one capture block to the analysis buffer and hands every full
// ANALYSIS_SAMPLES block to the analyser.
static void feedAnalysis(const int32_t *samples24, uint16_t n) {
  while (n > 0) {
    uint16_t take = ANALYSIS_SAMPLES - analysis_fill;
    if (take > n) {
      take = n;
    }
    memcpy(&analysis_accum[analysis_fill], samples24, take * sizeof(int32_t));
    analysis_fill += take;
    samples24 += take;
    n -= take;
    if (analysis_fill == ANALYSIS_SAMPLES) {
      // Overwrite: the analyser always gets the most recent block, and capture
      // never waits for it.
      xQueueOverwrite(audio_queue, analysis_accum);
      analysis_fill = 0;
    }
  }
}

static bool captureFrame() {
  if (!readMicFrame(sample_buffer, CAPTURE_SAMPLES)) {
    delay(10);
    return false;
  }

  // seq and the sample counter advance for every captured block, streaming
  // or not, so a dropped block shows up as a gap on the host.
  const uint32_t seq = frame_seq++;
  const uint64_t first_sample = sample_counter;
  sample_counter += CAPTURE_SAMPLES;

  if (pollI2SOverflow()) {
    stat_i2s_ovf++;
    pending_i2s_ovf = true;
  }
  const uint32_t clip = convertAndCheckClip(sample_buffer, CAPTURE_SAMPLES);
  if (clip) {
    stat_clip_frames++;
  }

  if (usb_stream_active) {
    uint8_t slot;
    if (xQueueReceive(tx_free_queue, &slot, 0) == pdTRUE) {
      uint32_t status = clip;
      if (pending_i2s_ovf) status |= STATUS_I2S_OVF;
      if (pending_tx_drop) status |= STATUS_TX_DROP;
      if (pending_start) status |= STATUS_STREAM_START;
      pending_i2s_ovf = false;
      pending_tx_drop = false;
      pending_start = false;
      buildFrame(tx_slots[slot], seq, first_sample, status, sample_buffer,
                 CAPTURE_SAMPLES);
      xQueueSend(tx_full_queue, &slot, 0);
    } else {
      stat_frames_dropped++;
      pending_tx_drop = true;
    }
  } else {
    // Nothing to report to a host that is not listening.
    pending_i2s_ovf = false;
    pending_tx_drop = false;
  }

  feedAnalysis(sample_buffer, CAPTURE_SAMPLES);
  return true;
}

void setup() {
  pinMode(AMP_EN_PIN, OUTPUT);
  digitalWrite(AMP_EN_PIN, HIGH); // keep the speaker amplifier off

  Serial.begin(2000000);
  delay(1000);
  Serial.println("\n# ESP32-S3 CYD (ES3C28P) ES8311 24-bit / 48kHz stream");
  Serial.printf("# MCLK=%d BCLK=%d WS=%d SD=%d channel=%s\n", I2S_MCLK_PIN,
                I2S_BCLK_PIN, I2S_WS_PIN, I2S_DATA_PIN,
                MIC_USE_LEFT_CHANNEL ? "LEFT" : "RIGHT");
  Serial.printf("# sample_rate=%u frame_samples=%u full_scale=%.0f\n",
                SAMPLE_RATE_HZ, CAPTURE_SAMPLES, MIC_FULL_SCALE);

  Wire.begin(CODEC_SDA_PIN, CODEC_SCL_PIN, 400000);
  if (!setupI2SMic()) {
    Serial.println("# fatal: I2S init failed");
    while (true) {
      delay(1000);
    }
  }

  if (!setupES8311()) {
    Serial.println("# fatal: ES8311 I2C configuration failed (check 0x18 wiring)");
    while (true) {
      delay(1000);
    }
  }
  Serial.println("# ES8311 configured");

  spectrum::begin(SAMPLE_RATE_HZ);
  display::begin();

  audio_queue = xQueueCreate(1, sizeof(analysis_block));
  if (audio_queue == nullptr) {
    Serial.println("# fatal: could not create audio queue");
    while (true) {
      delay(1000);
    }
  }
  tx_free_queue = xQueueCreate(TX_SLOTS, sizeof(uint8_t));
  tx_full_queue = xQueueCreate(TX_SLOTS, sizeof(uint8_t));
  if (tx_free_queue == nullptr || tx_full_queue == nullptr) {
    Serial.println("# fatal: could not create USB TX queues");
    while (true) {
      delay(1000);
    }
  }
  for (uint8_t i = 0; i < TX_SLOTS; i++) {
    xQueueSend(tx_free_queue, &i, 0);
  }
  xTaskCreatePinnedToCore(usbTxTask, "usb_tx", 4096, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(analysisTask, "analysis", 8192, nullptr, 1, nullptr, 0);

  Serial.println("# display ready");
}

void loop() {
  const int64_t t0 = esp_timer_get_time();
  if (!captureFrame()) {
    return;
  }
  const int64_t t1 = esp_timer_get_time();

  // Throughput check: 10 ms per 480-sample block means 100 frames/s.
  static uint32_t frames = 0;
  static uint32_t last_report = 0;
  static uint64_t cap_us = 0;
  ++frames;
  cap_us += static_cast<uint64_t>(t1 - t0);
  const uint32_t now = millis();
  if (now - last_report >= 5000) {
    const float fps = frames * 1000.0f / (now - last_report);
    // Text logs would corrupt the binary stream, so stay quiet while it runs.
    if (!usb_stream_active) {
      Serial.printf("# fps=%.1f capture=%.2fms analysis=%.1fms dba=%.1f spl=%.1f "
                    "dropped=%lu clip=%lu i2s_ovf=%lu\n",
                    fps, cap_us / 1000.0f / frames,
                    stat_analysis_us / 1000.0f, spectrum::dba(),
                    spectrum::spl(), static_cast<unsigned long>(stat_frames_dropped),
                    static_cast<unsigned long>(stat_clip_frames),
                    static_cast<unsigned long>(stat_i2s_ovf));
    }
    frames = 0;
    cap_us = 0;
    last_report = now;
  }
}
