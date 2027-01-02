// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jared Bunting
// Derived from gdolib and konnected-io/konnected-esphome (both GPL-3.0-or-later).

#include "secplus_gdo.h"

#include <cinttypes>
#include <string>

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

namespace esphome {
namespace secplus_gdo {

static const char *const TAG = "secplus_gdo";

// How often loop() polls the credentials and flushes them to NVS when changed.
static const uint32_t CRED_SAVE_INTERVAL_MS = 5000;
// Rolling codes skipped at boot; more than one flash write interval can use up.
static constexpr uint32_t RESTORE_CODE_MARGIN = 60;

// gdolib invokes this from its task; forward to the owning hub instance.
static void gdo_event_callback(const gdo_status_t *status, gdo_cb_event_t event, void *arg) {
  static_cast<GDOHub *>(arg)->handle_event(status, event);
}

// Runs in gdolib's tasks; ESPHome's logger is safe to call from any task.
static void gdo_trace_callback(const char *message, void *arg) {
  ESP_LOGD(TAG, "UART%u %s", static_cast<GDOHub *>(arg)->uart_num(), message);
}

void GDOHub::setup() {
  gdo_config_t conf = {
      .uart_num = static_cast<uart_port_t>(this->uart_num_),
      .obst_from_status = this->obst_from_status_,
      .invert_uart = false,  // per-line flags below are already resolved
      .uart_tx_pin = static_cast<gpio_num_t>(this->tx_pin_),
      .uart_rx_pin = static_cast<gpio_num_t>(this->rx_pin_),
      .obst_in_pin = static_cast<gpio_num_t>(this->obst_pin_),
      .invert_tx = this->invert_tx_,
      .invert_rx = this->invert_rx_,
  };

  esp_err_t err = gdo_init(&conf, &this->gdo_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "gdo_init failed on UART%u: %s", this->uart_num_, esp_err_to_name(err));
    this->mark_failed();
    return;
  }

  if (this->trace_) {
    gdo_set_trace_callback(this->gdo_, gdo_trace_callback, this);
  }

  // Restore persisted credentials (keyed per UART) before start, while the
  // context is still unsynced.
  uint32_t hash = fnv1_hash(std::string("secplus_gdo_creds_") + std::to_string(this->uart_num_));
  this->cred_pref_ = global_preferences->make_preference<GDOCredentials>(hash);
  if (this->cred_pref_.load(&this->saved_creds_)) {
    this->have_saved_creds_ = true;
    // The code is flushed to flash about once a minute, so after a crash or power
    // cut the saved one is behind. The opener ignores commands with an old code;
    // skipping ahead is harmless.
    this->saved_creds_.rolling_code += RESTORE_CODE_MARGIN;
    gdo_set_client_id(this->gdo_, this->saved_creds_.client_id);
    gdo_set_rolling_code(this->gdo_, this->saved_creds_.rolling_code);
    ESP_LOGD(TAG, "Restored client_id=0x%" PRIx32 ", rolling_code=%" PRIu32, this->saved_creds_.client_id,
             this->saved_creds_.rolling_code);
  }

  // Hand the context to the entities before their setup() runs.
  for (auto &listener : this->handle_listeners_) {
    listener(this->gdo_);
  }

  // gdo_start() is deferred to the first loop() so the entity platforms can push
  // their saved settings (protocol, durations, toggle-only) into the context
  // first — those setters must run before the sync handshake.
}

void GDOHub::loop() {
  if (this->gdo_ == nullptr) {
    return;
  }

  if (!this->started_) {
    esp_err_t err = gdo_start(this->gdo_, gdo_event_callback, this);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "gdo_start failed on UART%u: %s", this->uart_num_, esp_err_to_name(err));
      this->mark_failed();
      return;
    }
    this->started_ = true;
    // Spread the hubs' polls over the interval so they don't go out together.
    size_t index = 0;
    while (index < hubs().size() && hubs()[index] != this) {
      index++;
    }
    this->last_poll_ms_ = millis() - this->poll_interval_ms_ / hubs().size() * index;
    ESP_LOGI(TAG, "secplus_gdo started on UART%u", this->uart_num_);
    return;
  }

  // Throttled: flush credentials to NVS when they advance.
  const uint32_t now = millis();
  if (now - this->last_cred_check_ms_ < CRED_SAVE_INTERVAL_MS) {
    return;
  }
  this->last_cred_check_ms_ = now;

  this->poll_status_(now);
  this->report_losses_();

  gdo_status_t status;
  if (gdo_get_status(this->gdo_, &status) == ESP_OK &&
      (status.client_id != this->saved_creds_.client_id || status.rolling_code != this->saved_creds_.rolling_code)) {
    this->saved_creds_.client_id = status.client_id;
    this->saved_creds_.rolling_code = status.rolling_code;
    this->cred_pref_.save(&this->saved_creds_);
  }
}

void GDOHub::poll_status_(uint32_t now) {
  if (this->poll_interval_ms_ == 0 || now - this->last_poll_ms_ < this->poll_interval_ms_) {
    return;
  }
  // Refused while the door moves, a command waits or there is no sync; the next
  // check tries again.
  if (gdo_poll_status(this->gdo_) == ESP_OK) {
    this->last_poll_ms_ = now;
  }
}

void GDOHub::report_losses_() {
  gdo_bus_stats_t stats;
  if (gdo_get_bus_stats(this->gdo_, &stats) != ESP_OK) {
    return;
  }
  if (stats.missed != this->last_stats_.missed) {
    ESP_LOGW(TAG, "UART%u: a status check found a change the opener's messages didn't show (%" PRIu32 " so far)",
             this->uart_num_, stats.missed);
  }
  if (stats.garbled != this->last_stats_.garbled) {
    ESP_LOGW(TAG, "UART%u: received something unreadable (%" PRIu32 " so far)", this->uart_num_, stats.garbled);
  }
  if (stats.echo_lost != this->last_stats_.echo_lost) {
    // Only says how well we hear ourselves; the opener can still have read the command.
    ESP_LOGV(TAG, "UART%u: our own command came back unreadable (%" PRIu32 " so far)", this->uart_num_, stats.echo_lost);
  }
  if (stats.polls_unanswered != this->last_stats_.polls_unanswered) {
    ESP_LOGW(TAG, "UART%u: the opener didn't answer a status check (%" PRIu32 " so far)", this->uart_num_,
             stats.polls_unanswered);
  }
  this->last_stats_ = stats;
}

void GDOHub::on_shutdown() {
  if (this->gdo_ == nullptr) {
    return;
  }
  gdo_status_t status;
  if (gdo_get_status(this->gdo_, &status) == ESP_OK) {
    this->saved_creds_.client_id = status.client_id;
    this->saved_creds_.rolling_code = status.rolling_code;
    this->cred_pref_.save(&this->saved_creds_);
  }
  gdo_deinit(this->gdo_);
  this->gdo_ = nullptr;
}

std::vector<GDOHub *> &GDOHub::hubs() {
  static std::vector<GDOHub *> hubs;
  return hubs;
}

uint32_t GDOHub::highest_rolling_code(uint32_t client_id, uint32_t floor) {
  uint32_t highest = floor;
  for (auto *hub : hubs()) {
    gdo_status_t status;
    if (hub->gdo_ != nullptr && gdo_get_status(hub->gdo_, &status) == ESP_OK && status.client_id == client_id &&
        status.rolling_code > highest) {
      highest = status.rolling_code;
    }
  }
  return highest;
}

void GDOHub::handle_event(const gdo_status_t *status, gdo_cb_event_t event) {
  // Hub-owned logic: rolling-code retry + credential persistence on sync.
  if (event == GDO_CB_EVENT_SYNCED) {
    ESP_LOGI(TAG, "Synced: %s, protocol: %s", status->synced ? "true" : "false",
             gdo_protocol_type_to_string(status->protocol));
    if (!status->synced) {
      // The opener may have seen a higher code than ours and ignore us. Skip
      // ahead and retry. Codes are saved per UART but hubs share gdolib's default
      // client_id, so an opener moved here from another port remembers that
      // port's code: start from the highest one.
      const uint32_t code = highest_rolling_code(status->client_id, status->rolling_code) + 100;
      ESP_LOGD(TAG, "UART%u retrying sync with rolling code %" PRIu32 " (was %" PRIu32 ")", this->uart_num_, code,
               status->rolling_code);
      if (gdo_set_rolling_code(this->gdo_, code) == ESP_OK) {
        gdo_sync(this->gdo_);
      }
    } else {
      this->saved_creds_.client_id = status->client_id;
      this->saved_creds_.rolling_code = status->rolling_code;
      this->cred_pref_.save(&this->saved_creds_);
    }
  }

  // Fan out to the entities, which each filter for the events they consume.
  for (auto &listener : this->event_listeners_) {
    listener(status, event);
  }
}

void GDOHub::dump_config() {
  ESP_LOGCONFIG(TAG, "Security+ GDO hub:");
  ESP_LOGCONFIG(TAG, "  UART port: %u", this->uart_num_);
  ESP_LOGCONFIG(TAG, "  TX pin: GPIO%d", this->tx_pin_);
  ESP_LOGCONFIG(TAG, "  RX pin: GPIO%d", this->rx_pin_);
  if (this->obst_pin_ >= 0) {
    ESP_LOGCONFIG(TAG, "  Obstruction pin: GPIO%d", this->obst_pin_);
  }
  ESP_LOGCONFIG(TAG, "  Obstruction from status: %s", YESNO(this->obst_from_status_));
  ESP_LOGCONFIG(TAG, "  Invert TX: %s", YESNO(this->invert_tx_));
  ESP_LOGCONFIG(TAG, "  Invert RX: %s", YESNO(this->invert_rx_));
}

}  // namespace secplus_gdo
}  // namespace esphome
