#ifdef USE_ESP32_VARIANT_ESP32P4
#include <utility>
#include "mipi_dsi.h"
#include "mipi_dsi_fast_present.h"
#include "mipi_dsi_direct.h"
#include "esphome/core/helpers.h"
#include "esp_cache.h"
#include "hal/axi_icm_ll.h"
#include "esp_heap_caps.h"

namespace esphome::mipi_dsi {

// Internal static storage: the ISR does not dereference an ESPHome component
// that might have been allocated in PSRAM. Only the published panel counts.
static ScanoutBuffers direct_buffers;
static std::atomic<esp_lcd_panel_handle_t> direct_handle{nullptr};
// Given at every completion, so a producer waiting for a buffer, or for the
// panel to take its picture, wakes on that refresh instead of up to a tick
// later. Static storage, in internal RAM, set before direct_handle is published.
static StaticSemaphore_t direct_refresh_storage;
static SemaphoreHandle_t direct_refresh{nullptr};
static bool IRAM_ATTR notify_frame_complete(esp_lcd_panel_handle_t panel,
                                           esp_lcd_dpi_panel_event_data_t *, void *) {
  if (panel != direct_handle.load(std::memory_order_acquire))
    return false;
  direct_buffers.frame_complete();
  BaseType_t need_yield = pdFALSE;
  xSemaphoreGiveFromISR(direct_refresh, &need_yield);
  return need_yield == pdTRUE;
}

// How long a producer may wait for the panel to take the picture it replaces:
// a refresh is 16-20 ms on the panels this drives, so three is a panel that
// stopped, and then the swap goes ahead rather than holding the producer.
static constexpr uint32_t DIRECT_SCANOUT_WAIT_US = 60000;
static constexpr uint32_t DIRECT_REPORT_MS = 5000;

// Waits for the next completion, at most `us` microseconds, at least a tick.
static void wait_for_refresh(uint32_t us) {
  TickType_t ticks = pdMS_TO_TICKS(us / 1000);
  xSemaphoreTake(direct_refresh, ticks > 0 ? ticks : 1);
}

// g_fast_present is an inline variable defined in mipi_dsi_fast_present.h; we
// only populate it in setup() once the DPI framebuffers are known.
static void mipi_dsi_present_trampoline(void *instance, void *fb) {
  static_cast<MipiDsi *>(instance)->present_framebuffer(fb);
}

// Maximum bytes to log for init commands (truncated if larger)
static constexpr size_t MIPI_DSI_MAX_CMD_LOG_BYTES = 64;

static bool notify_refresh_ready(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *edata, void *user_ctx) {
  SemaphoreHandle_t sem = static_cast<SemaphoreHandle_t>(user_ctx);
  BaseType_t need_yield = pdFALSE;
  xSemaphoreGiveFromISR(sem, &need_yield);
  return (need_yield == pdTRUE);
}

void MipiDsi::smark_failed(const LogString *message, esp_err_t err) {
  ESP_LOGE(TAG, "%s: %s", LOG_STR_ARG(message), esp_err_to_name(err));
  this->mark_failed(message);
}

void MipiDsi::setup() {
  ESP_LOGCONFIG(TAG, "Running Setup");

  if (!this->enable_pins_.empty()) {
    for (auto *pin : this->enable_pins_) {
      pin->setup();
      pin->digital_write(true);
    }
    delay(10);
  }

  esp_lcd_dsi_bus_config_t bus_config = {
      .bus_id = 0,  // index from 0, specify the DSI host to use
      .num_data_lanes =
          this->lanes_,  // Number of data lanes to use, can't set a value that exceeds the chip's capability
      .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,  // Clock source for the DPHY
      .lane_bit_rate_mbps = this->lane_bit_rate_,   // Bit rate of the data lanes, in Mbps
  };
  auto err = esp_lcd_new_dsi_bus(&bus_config, &this->bus_handle_);
  if (err != ESP_OK) {
    this->smark_failed(LOG_STR("lcd_new_dsi_bus failed"), err);
    return;
  }
  esp_lcd_dbi_io_config_t dbi_config = {
      .virtual_channel = 0,
      .lcd_cmd_bits = 8,    // according to the LCD spec
      .lcd_param_bits = 8,  // according to the LCD spec
  };
  err = esp_lcd_new_panel_io_dbi(this->bus_handle_, &dbi_config, &this->io_handle_);
  if (err != ESP_OK) {
    this->smark_failed(LOG_STR("new_panel_io_dbi failed"), err);
    return;
  }
  // clang-format off
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
  auto color_format = LCD_COLOR_FMT_RGB565;
  if (this->color_depth_ == display::COLOR_BITNESS_888) {
    color_format = LCD_COLOR_FMT_RGB888;
  }
  esp_lcd_dpi_panel_config_t dpi_config = {.virtual_channel = 0,
                                           .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
                                           .dpi_clock_freq_mhz = this->pclk_frequency_,
                                           .in_color_format = color_format,
#else
  auto pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565;
  if (this->color_depth_ == display::COLOR_BITNESS_888) {
    pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB888;
  }
  esp_lcd_dpi_panel_config_t dpi_config = {.virtual_channel = 0,
                                           .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
                                           .dpi_clock_freq_mhz = this->pclk_frequency_,
                                           .pixel_format = pixel_format,
#endif
                                           .num_fbs = this->num_fbs_,  // number of frame buffers to allocate
                                           .video_timing =
                                               {
                                                   .h_size = this->width_,
                                                   .v_size = this->height_,
                                                   .hsync_pulse_width = this->hsync_pulse_width_,
                                                   .hsync_back_porch = this->hsync_back_porch_,
                                                   .hsync_front_porch = this->hsync_front_porch_,
                                                   .vsync_pulse_width = this->vsync_pulse_width_,
                                                   .vsync_back_porch = this->vsync_back_porch_,
                                                   .vsync_front_porch = this->vsync_front_porch_,
                                               },
                                           .flags = {
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
                                               .use_dma2d = true,
#endif
                                           }};
  // clang-format on
  err = esp_lcd_new_panel_dpi(this->bus_handle_, &dpi_config, &this->handle_);
  if (err != ESP_OK) {
    this->smark_failed(LOG_STR("esp_lcd_new_panel_dpi failed"), err);
    return;
  }
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
  err = esp_lcd_dpi_panel_enable_dma2d(this->handle_);
  if (err != ESP_OK) {
    this->smark_failed(LOG_STR("esp_lcd_dpi_panel_enable_dma2d failed"), err);
    return;
  }
#endif
  if (this->scanout_priority_) {
    // The panel reads its frame buffer from PSRAM through DW-GDMA master port 1
    // (DW_GDMA_LL_MASTER_PORT_MEMORY in ESP-IDF's dw_gdma_ll.h, "gdma_mst2" in
    // the registers); a read that comes too late is an underrun, which ESP-IDF
    // says turns the panel blue. Both registers reset to 0 for every master,
    // and no ESP-IDF driver sets them, so 15 puts this master ahead of the JPEG
    // engine and the PPA (DMA2D), the cache and the CPU. Which of the two the
    // arbiter honours is not documented, so both are set.
    axi_icm_ll_set_dw_gdma_qos_arbiter_prio(1, AXI_ICM.mst_awqos_reg0.reg_gdma_mst2_awqos, 15);
    AXI_ICM.mst_arb_priority_reg0.reg_gdma_mst2_priority = 15;
  }
  if (this->reset_pin_ != nullptr) {
    this->reset_pin_->setup();
    this->reset_pin_->digital_write(true);
    delay(5);
    this->reset_pin_->digital_write(false);
    delay(5);
    this->reset_pin_->digital_write(true);
  } else {
    esp_lcd_panel_io_tx_param(this->io_handle_, SW_RESET_CMD, nullptr, 0);
  }
  // need to know when the display is ready for SLPOUT command - will be 120ms after reset
  auto when = millis() + 120;
  err = esp_lcd_panel_init(this->handle_);
  if (err != ESP_OK) {
    this->smark_failed(LOG_STR("esp_lcd_init failed"), err);
    return;
  }
  // Grab the DPI framebuffer pointers so callers (the LVGL fast path) can
  // render/PPA-rotate straight into a real scan-out buffer and present by swap.
  if (this->num_fbs_ >= 2) {
    esp_err_t fb_err;
    if (this->num_fbs_ >= 3) {
      fb_err = esp_lcd_dpi_panel_get_frame_buffer(this->handle_, 3, &this->framebuffers_[0],
                                                  &this->framebuffers_[1], &this->framebuffers_[2]);
    } else {
      fb_err = esp_lcd_dpi_panel_get_frame_buffer(this->handle_, 2, &this->framebuffers_[0],
                                                  &this->framebuffers_[1]);
    }
    if (fb_err != ESP_OK) {
      ESP_LOGW(TAG, "Could not get DPI framebuffers (%s); zero-copy present disabled",
               esp_err_to_name(fb_err));
      this->num_fbs_ = 1;
      this->framebuffers_[0] = this->framebuffers_[1] = this->framebuffers_[2] = nullptr;
    } else {
      ESP_LOGCONFIG(TAG, "DPI zero-copy present enabled: %u framebuffers (%p, %p)", this->num_fbs_,
                    this->framebuffers_[0], this->framebuffers_[1]);
      // Publish the fast-present ABI for the LVGL flush path.
      g_fast_present.num_fbs = this->num_fbs_;
      g_fast_present.fb[0] = this->framebuffers_[0];
      g_fast_present.fb[1] = this->framebuffers_[1];
      g_fast_present.fb[2] = this->framebuffers_[2];
      g_fast_present.w = static_cast<int>(this->width_);
      g_fast_present.h = static_cast<int>(this->height_);
      g_fast_present.instance = this;
      g_fast_present.present = &mipi_dsi_present_trampoline;
    }
  }
  size_t index = 0;
  auto &vec = this->init_sequence_;
  while (index != vec.size()) {
    if (vec.size() - index < 2) {
      this->mark_failed(LOG_STR("Malformed init sequence"));
      return;
    }
    uint8_t cmd = vec[index++];
    uint8_t x = vec[index++];
    if (x == DELAY_FLAG) {
      ESP_LOGD(TAG, "Delay %dms", cmd);
      delay(cmd);
    } else {
      uint8_t num_args = x & 0x7F;
      if (vec.size() - index < num_args) {
        this->mark_failed(LOG_STR("Malformed init sequence"));
        return;
      }
      if (cmd == SLEEP_OUT) {
        // are we ready, boots?
        int duration = when - millis();
        if (duration > 0) {
          delay(duration);
        }
      }
      const auto *ptr = vec.data() + index;
#if ESPHOME_LOG_LEVEL >= ESPHOME_LOG_LEVEL_VERY_VERBOSE
      char hex_buf[format_hex_pretty_size(MIPI_DSI_MAX_CMD_LOG_BYTES)];
#endif
      ESP_LOGVV(TAG, "Command %02X, length %d, byte(s) %s", cmd, num_args,
                format_hex_pretty_to(hex_buf, ptr, num_args, '.'));
      err = esp_lcd_panel_io_tx_param(this->io_handle_, cmd, ptr, num_args);
      if (err != ESP_OK) {
        this->smark_failed(LOG_STR("lcd_panel_io_tx_param failed"), err);
        return;
      }
      index += num_args;
      if (cmd == SLEEP_OUT)
        delay(10);
    }
  }
  this->io_lock_ = xSemaphoreCreateBinary();
  esp_lcd_dpi_panel_event_callbacks_t cbs = {
      .on_color_trans_done = notify_refresh_ready,
      .on_frame_buf_complete = notify_frame_complete,
  };

  err = (esp_lcd_dpi_panel_register_event_callbacks(this->handle_, &cbs, this->io_lock_));
  if (err != ESP_OK) {
    this->smark_failed(LOG_STR("Failed to register callbacks"), err);
    return;
  }

  if (this->num_fbs_ == 3) {
    direct_buffers.init(this->framebuffers_);
    direct_refresh = xSemaphoreCreateBinaryStatic(&direct_refresh_storage);
    direct_handle.store(this->handle_, std::memory_order_release);
    g_direct_panel = {this, this, static_cast<int>(this->width_), static_cast<int>(this->height_),
                      3 - static_cast<int>(this->color_depth_), this->width_ * this->height_ *
                      (3 - static_cast<int>(this->color_depth_)),
                      [](void *p, uint32_t timeout) { return static_cast<MipiDsi *>(p)->acquire_direct_buffer(timeout); },
                      [](void *p, uint8_t *fb) { return static_cast<MipiDsi *>(p)->present_direct_buffer(fb); },
                      [](void *p, uint8_t *fb) { static_cast<MipiDsi *>(p)->cancel_direct_buffer(fb); }};
  }

  ESP_LOGCONFIG(TAG, "MIPI DSI setup complete");
}

void MipiDsi::update() {
  if (this->auto_clear_enabled_) {
    this->clear();
  }
  if (this->show_test_card_) {
    this->test_card();
  } else if (this->page_ != nullptr) {
    this->page_->get_writer()(*this);
  } else if (this->writer_.has_value()) {
    (*this->writer_)(*this);
  } else {
    this->stop_poller();
  }
  if (this->buffer_ == nullptr || this->x_low_ > this->x_high_ || this->y_low_ > this->y_high_)
    return;
  ESP_LOGV(TAG, "x_low %d, y_low %d, x_high %d, y_high %d", this->x_low_, this->y_low_, this->x_high_, this->y_high_);
  int w = this->x_high_ - this->x_low_ + 1;
  int h = this->y_high_ - this->y_low_ + 1;
  this->write_to_display_(this->x_low_, this->y_low_, w, h, this->buffer_, this->x_low_, this->y_low_,
                          this->width_ - w - this->x_low_);
  // invalidate watermarks
  this->x_low_ = this->width_;
  this->y_low_ = this->height_;
  this->x_high_ = 0;
  this->y_high_ = 0;
}

#if ESPHOME_VERSION_CODE >= VERSION_CODE(2026, 11, 0)
void MipiDsi::draw_pixels_internal(int x_start, int y_start, int w, int h, const uint8_t *ptr,
                                  display::ColorBitness bitness, bool big_endian, int x_offset, int y_offset,
                                  int x_pad) {
#else
void MipiDsi::draw_pixels_at(int x_start, int y_start, int w, int h, const uint8_t *ptr, display::ColorOrder order,
                             display::ColorBitness bitness, bool big_endian, int x_offset, int y_offset, int x_pad) {
#endif
  if (w <= 0 || h <= 0)
    return;
  // if color mapping is required, pass the buck.
  // note that endianness is not considered here - it is assumed to match!
  if (bitness != this->color_depth_) {
#if ESPHOME_VERSION_CODE >= VERSION_CODE(2026, 11, 0)
    display::Display::draw_pixels_internal(x_start, y_start, w, h, ptr, bitness, big_endian, x_offset, y_offset,
                                          x_pad);
#else
    display::Display::draw_pixels_at(x_start, y_start, w, h, ptr, order, bitness, big_endian, x_offset, y_offset,
                                     x_pad);
#endif
    return;
  }
  this->write_to_display_(x_start, y_start, w, h, ptr, x_offset, y_offset, x_pad);
}

void MipiDsi::write_to_display_(int x_start, int y_start, int w, int h, const uint8_t *ptr, int x_offset, int y_offset,
                                int x_pad) {
  esp_err_t err = ESP_OK;
  auto bytes_per_pixel = 3 - this->color_depth_;
  auto stride = (x_offset + w + x_pad) * bytes_per_pixel;
  ptr += y_offset * stride + x_offset * bytes_per_pixel;  // skip to the first pixel
  // A direct swap's color-trans-done is synchronous. Do not let its leftover
  // token make a following DMA rectangle appear complete before it is.
  xSemaphoreTake(this->io_lock_, 0);
  // x_ and y_offset are offsets into the source buffer, unrelated to our own offsets into the display.
  if (x_offset == 0 && x_pad == 0) {
    err = esp_lcd_panel_draw_bitmap(this->handle_, x_start, y_start, x_start + w, y_start + h, ptr);
    if (err == ESP_OK)
      xSemaphoreTake(this->io_lock_, portMAX_DELAY);

  } else {
    // draw line by line
    for (int y = 0; y != h; y++) {
      err = esp_lcd_panel_draw_bitmap(this->handle_, x_start, y + y_start, x_start + w, y + y_start + 1, ptr);
      if (err != ESP_OK)
        break;
      ptr += stride;  // next line
      xSemaphoreTake(this->io_lock_, portMAX_DELAY);
    }
  }
  if (err != ESP_OK)
    ESP_LOGE(TAG, "lcd_lcd_panel_draw_bitmap failed: %s", esp_err_to_name(err));
}

void MipiDsi::present_framebuffer(void *fb) {
  if (fb == nullptr || this->handle_ == nullptr)
    return;
  // Deferred wait: block for the PREVIOUS swap's transfer only now (not right
  // after issuing it), so between two presents the CPU/LVGL/PPA ran in parallel
  // with the DSI transfer instead of stalling on portMAX_DELAY.
  if (this->present_pending_) {
    // Bounded wait: if a trans-done is ever missed we drop the sync rather than
    // hang the LVGL flush task forever.
    xSemaphoreTake(this->io_lock_, pdMS_TO_TICKS(100));
    this->present_pending_ = false;
  }
  // `fb` is a real DPI framebuffer, so this only swaps the scan-out pointer:
  // no pixel copy happens here (unlike write_to_display_'s draw_bitmap).
  esp_err_t err = esp_lcd_panel_draw_bitmap(this->handle_, 0, 0, this->width_, this->height_, fb);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "present_framebuffer draw_bitmap failed: %s", esp_err_to_name(err));
    return;
  }
  this->present_pending_ = true;
}

uint8_t *MipiDsi::acquire_direct_buffer(uint32_t timeout_ms) {
  const uint32_t start = millis();
  while (true) {
    if (void *fb = direct_buffers.acquire()) {
      const size_t size = this->width_ * this->height_ * (3 - this->color_depth_);
#ifdef CONFIG_CACHE_L2_CACHE_LINE_SIZE
      constexpr size_t alignment = CONFIG_CACHE_L2_CACHE_LINE_SIZE;
#else
      constexpr size_t alignment = 128;
#endif
      if (reinterpret_cast<uintptr_t>(fb) % alignment || size % alignment) {
        direct_buffers.cancel(fb);
        return nullptr;
      }
      // The CPU may have cached a prior DMA picture or written a rectangle
      // here. Leave no dirty/stale line to overwrite the JPEG engine's DMA.
      if (esp_cache_msync(fb, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE |
                                   ESP_CACHE_MSYNC_FLAG_UNALIGNED) != ESP_OK) {
        direct_buffers.cancel(fb);
        return nullptr;
      }
      return static_cast<uint8_t *>(fb);
    }
    // A retired buffer frees at a completion: wait for the next one.
    const uint32_t spent = millis() - start;
    if (spent >= timeout_ms)
      return nullptr;
    wait_for_refresh((timeout_ms - spent) * 1000);
  }
}

bool MipiDsi::present_direct_buffer(uint8_t *buffer) {
  if (!direct_buffers.leased(buffer))
    return false;
  // Never replace a picture the panel has not taken yet. A swap is only a
  // change of the NEXT buffer, so two in one refresh throw the first picture
  // away while the producer counts it as drawn. Waiting costs at most the rest
  // of a refresh, which a producer this far ahead has to spend anyway.
  const uint32_t wait_start = micros();
  while (!direct_buffers.current_selected()) {
    const uint32_t spent = micros() - wait_start;
    if (spent >= DIRECT_SCANOUT_WAIT_US)
      break;
    wait_for_refresh(DIRECT_SCANOUT_WAIT_US - spent);
  }
  this->direct_wait_us_ += micros() - wait_start;
  xSemaphoreTake(this->io_lock_, 0);
  const auto err = esp_lcd_panel_draw_bitmap(this->handle_, 0, 0, this->width_, this->height_, buffer);
  // A real panel buffer is not copied; this token says nothing about scan-out.
  xSemaphoreTake(this->io_lock_, 0);
  const bool presented = err == ESP_OK && direct_buffers.presented(buffer);
  if (presented)
    this->direct_presents_++;
  this->report_direct_();
  return presented;
}

// What the glass really does, which the producer cannot see: refreshes, and
// how many of them brought a new picture. Each present is taken by the panel
// before the next one (above), so the presents are the new pictures and the
// rest of the refreshes showed the same one again.
void MipiDsi::report_direct_() {
  const uint32_t now = millis();
  // A window that spans a pause (nothing presented for a while) would count
  // its idle refreshes as repeats: start a fresh one instead of reporting it.
  if (this->direct_report_ms_ == 0 || now - this->direct_report_ms_ > 2 * DIRECT_REPORT_MS) {
    this->direct_report_ms_ = now;
    this->direct_frames_at_ = direct_buffers.frames();
    this->direct_presents_ = this->direct_wait_us_ = 0;
    return;
  }
  const uint32_t elapsed = now - this->direct_report_ms_;
  if (elapsed < DIRECT_REPORT_MS)
    return;
  const uint32_t frames = direct_buffers.frames();
  const uint32_t refreshes = frames - this->direct_frames_at_;
  const uint32_t repeats = refreshes > this->direct_presents_ ? refreshes - this->direct_presents_ : 0;
  ESP_LOGD(TAG, "Direct buffers: %.1f refreshes/s, %.1f new pictures/s on the panel, %.1f repeated, "
           "%u ms/s waiting for the panel to take a picture",
           refreshes * 1000.0f / elapsed, this->direct_presents_ * 1000.0f / elapsed, repeats * 1000.0f / elapsed,
           (unsigned) (this->direct_wait_us_ / elapsed));
  this->direct_report_ms_ = now;
  this->direct_frames_at_ = frames;
  this->direct_presents_ = this->direct_wait_us_ = 0;
}

void MipiDsi::cancel_direct_buffer(uint8_t *buffer) { direct_buffers.cancel(buffer); }

bool MipiDsi::check_buffer_() {
  if (this->is_failed())
    return false;
  if (this->buffer_ != nullptr)
    return true;
  // this is dependent on the enum values.
  auto bytes_per_pixel = 3 - this->color_depth_;
  RAMAllocator<uint8_t> allocator;
  this->buffer_ = allocator.allocate(this->height_ * this->width_ * bytes_per_pixel);
  if (this->buffer_ == nullptr) {
    this->mark_failed(LOG_STR("Could not allocate buffer for display!"));
    return false;
  }
  return true;
}

void MipiDsi::draw_pixel_at(int x, int y, Color color) {
  if (!this->get_clipping().inside(x, y))
    return;

  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_0_DEGREES:
      break;
    case display::DISPLAY_ROTATION_90_DEGREES:
      std::swap(x, y);
      x = this->width_ - x - 1;
      break;
    case display::DISPLAY_ROTATION_180_DEGREES:
      x = this->width_ - x - 1;
      y = this->height_ - y - 1;
      break;
    case display::DISPLAY_ROTATION_270_DEGREES:
      std::swap(x, y);
      y = this->height_ - y - 1;
      break;
  }
  if (x >= this->get_width_internal() || x < 0 || y >= this->get_height_internal() || y < 0) {
    return;
  }
  if (!this->check_buffer_())
    return;
  size_t pos = (y * this->width_) + x;
  switch (this->color_depth_) {
    case display::COLOR_BITNESS_565: {
      auto *ptr_16 = reinterpret_cast<uint16_t *>(this->buffer_);
      uint8_t hi_byte = static_cast<uint8_t>(color.r & 0xF8) | (color.g >> 5);
      uint8_t lo_byte = static_cast<uint8_t>((color.g & 0x1C) << 3) | (color.b >> 3);
      uint16_t new_color = lo_byte | (hi_byte << 8);  // little endian
      if (ptr_16[pos] == new_color)
        return;
      ptr_16[pos] = new_color;
      break;
    }
    case display::COLOR_BITNESS_888:
      if (this->color_mode_ == display::COLOR_ORDER_BGR) {
        this->buffer_[pos * 3] = color.b;
        this->buffer_[pos * 3 + 1] = color.g;
        this->buffer_[pos * 3 + 2] = color.r;
      } else {
        this->buffer_[pos * 3] = color.r;
        this->buffer_[pos * 3 + 1] = color.g;
        this->buffer_[pos * 3 + 2] = color.b;
      }
      break;
    case display::COLOR_BITNESS_332:
      break;
  }
  // low and high watermark may speed up drawing from buffer
  if (x < this->x_low_)
    this->x_low_ = x;
  if (y < this->y_low_)
    this->y_low_ = y;
  if (x > this->x_high_)
    this->x_high_ = x;
  if (y > this->y_high_)
    this->y_high_ = y;
}
void MipiDsi::fill(Color color) {
  if (!this->check_buffer_())
    return;

  // If clipping is active, fall back to base implementation
  if (this->get_clipping().is_set()) {
    Display::fill(color);
    return;
  }

  switch (this->color_depth_) {
    case display::COLOR_BITNESS_565: {
      auto *ptr_16 = reinterpret_cast<uint16_t *>(this->buffer_);
      uint8_t hi_byte = static_cast<uint8_t>(color.r & 0xF8) | (color.g >> 5);
      uint8_t lo_byte = static_cast<uint8_t>((color.g & 0x1C) << 3) | (color.b >> 3);
      uint16_t new_color = lo_byte | (hi_byte << 8);  // little endian
      std::fill_n(ptr_16, this->width_ * this->height_, new_color);
      break;
    }

    case display::COLOR_BITNESS_888:
      if (this->color_mode_ == display::COLOR_ORDER_BGR) {
        for (size_t i = 0; i != this->width_ * this->height_; i++) {
          this->buffer_[i * 3 + 0] = color.b;
          this->buffer_[i * 3 + 1] = color.g;
          this->buffer_[i * 3 + 2] = color.r;
        }
      } else {
        for (size_t i = 0; i != this->width_ * this->height_; i++) {
          this->buffer_[i * 3 + 0] = color.r;
          this->buffer_[i * 3 + 1] = color.g;
          this->buffer_[i * 3 + 2] = color.b;
        }
      }

    default:
      break;
  }
}

int MipiDsi::get_width() {
  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_90_DEGREES:
    case display::DISPLAY_ROTATION_270_DEGREES:
      return this->get_height_internal();
    case display::DISPLAY_ROTATION_0_DEGREES:
    case display::DISPLAY_ROTATION_180_DEGREES:
    default:
      return this->get_width_internal();
  }
}

int MipiDsi::get_height() {
  switch (this->rotation_) {
    case display::DISPLAY_ROTATION_0_DEGREES:
    case display::DISPLAY_ROTATION_180_DEGREES:
      return this->get_height_internal();
    case display::DISPLAY_ROTATION_90_DEGREES:
    case display::DISPLAY_ROTATION_270_DEGREES:
    default:
      return this->get_width_internal();
  }
}

static const uint8_t PIXEL_MODES[] = {0, 16, 18, 24};

void MipiDsi::dump_config() {
  ESP_LOGCONFIG(TAG,
                "MIPI_DSI RGB LCD"
                "\n  Model: %s"
                "\n  Width: %u"
                "\n  Height: %u"
                "\n  Rotation: %d degrees"
                "\n  DSI Lanes: %u"
                "\n  Lane Bit Rate: %.0fMbps"
                "\n  HSync Pulse Width: %u"
                "\n  HSync Back Porch: %u"
                "\n  HSync Front Porch: %u"
                "\n  VSync Pulse Width: %u"
                "\n  VSync Back Porch: %u"
                "\n  VSync Front Porch: %u"
                "\n  Buffer Color Depth: %d bit"
                "\n  Display Pixel Mode: %d bit"
                "\n  Invert Colors: %s"
                "\n  Pixel Clock: %.1fMHz",
                this->model_, this->width_, this->height_, this->rotation_, this->lanes_, this->lane_bit_rate_,
                this->hsync_pulse_width_, this->hsync_back_porch_, this->hsync_front_porch_, this->vsync_pulse_width_,
                this->vsync_back_porch_, this->vsync_front_porch_, (3 - this->color_depth_) * 8, this->pixel_mode_,
                YESNO(this->invert_colors_), this->pclk_frequency_);
  LOG_PIN("  Reset Pin ", this->reset_pin_);
  ESP_LOGCONFIG(TAG,
                "  Memory bus priority, read QoS / arbitration: scan-out %u/%u, DMA2D (JPEG, PPA) %u/%u, "
                "cache %u/%u, CPU %u/%u%s",
                (unsigned) AXI_ICM.mst_arqos_reg0.reg_gdma_mst2_arqos,
                (unsigned) AXI_ICM.mst_arb_priority_reg0.reg_gdma_mst2_priority,
                (unsigned) AXI_ICM.mst_arqos_reg0.reg_dma2d_arqos,
                (unsigned) AXI_ICM.mst_arb_priority_reg0.reg_dma2d_priority,
                (unsigned) AXI_ICM.mst_arqos_reg0.reg_cache_arqos,
                (unsigned) AXI_ICM.mst_arb_priority_reg0.reg_cache_priority,
                (unsigned) AXI_ICM.mst_arqos_reg0.reg_cpu_arqos,
                (unsigned) AXI_ICM.mst_arb_priority_reg0.reg_cpu_priority,
                this->scanout_priority_ ? " (scanout_priority: true)" : "");
}
}  // namespace esphome::mipi_dsi
#endif  // USE_ESP32_VARIANT_ESP32P4
