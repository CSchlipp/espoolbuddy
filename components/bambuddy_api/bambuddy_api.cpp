#include "bambuddy_api.h"
#include "memory_diag.h"

// Real ESP-IDF implementation. The ESPHome host platform build compiles
// host/bambuddy_api_mock.cpp (a mock with demo data) instead.
#ifdef USE_ESP32
#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"

// ESP-IDF
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_tls.h"
#include "esp_crt_bundle.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_system.h"     // esp_restart()
#include "esp_heap_caps.h"  // heap_caps_malloc() for PSRAM task stack
#include "esp_task_wdt.h"   // esp_task_wdt_add() / reset for HTTP task

#include <cstring>
#include <cmath>
#include <sstream>
#include <algorithm>
#include <iomanip>

namespace esphome {
namespace bambuddy_api {

static std::string json_object_text(const std::string &json, const std::string &key);
static bool valid_raw_blocks(const std::string &obj);

// malloc() above this size prefers PSRAM, see setup().
static constexpr size_t MALLOC_EXTMEM_LIMIT = 4096;

// ---------------------------------------------------------------------------
// External spool slots
// ---------------------------------------------------------------------------
// The console keeps each external spool as its own unit, named by the
// printer's vt_tray id (254, or 255 for a second one) with a single slot 0.
// Bambuddy keys an external slot as AMS 255 with tray 0 (vt 254, Ext-L) or 1
// (vt 255, Ext-R); records from before that used AMS 254. Assignments are
// translated here, both ways, so the rest of the console only sees its own
// unit ids.
static constexpr int EXT_BACKEND_AMS_ID = 255;

static bool is_ext_unit_id(int unit_id) { return unit_id == 254 || unit_id == 255; }

// The console's (unit, slot) as Bambuddy's (ams_id, tray_id).
static void to_backend_slot(int &ams_id, int &tray_id) {
  if (!is_ext_unit_id(ams_id)) return;
  tray_id = ams_id - 254;
  ams_id = EXT_BACKEND_AMS_ID;
}

// Whether Bambuddy's assignment (a_ams, a_tray) is the console's (unit, slot).
static bool assignment_is_slot(int a_ams, int a_tray, int unit_id, int slot) {
  if (!is_ext_unit_id(unit_id)) return a_ams == unit_id && a_tray == slot;
  return (a_ams == EXT_BACKEND_AMS_ID && a_tray == unit_id - 254) || (a_ams == 254 && unit_id == 254);
}

// ---------------------------------------------------------------------------
// HTTP response accumulation buffer used by the ESP-IDF event handler
// ---------------------------------------------------------------------------
struct HttpContext {
  std::string body;
  int status_code = 0;
  // Takes the body of a 2xx answer as it arrives, instead of collecting it.
  const std::function<void(const char *, int)> *on_data = nullptr;
  bool streamed = false;  // on_data was called
};

static esp_err_t http_event_handler(esp_http_client_event_t *evt) {
  auto *ctx = reinterpret_cast<HttpContext *>(evt->user_data);
  switch (evt->event_id) {
    case HTTP_EVENT_ON_DATA:
      if (evt->data_len > 0 && ctx) {
        const int status = esp_http_client_get_status_code(evt->client);
        if (ctx->on_data != nullptr && status >= 200 && status < 300) {
          ctx->streamed = true;
          (*ctx->on_data)(reinterpret_cast<const char *>(evt->data), evt->data_len);
          break;
        }
        ctx->body.append(reinterpret_cast<const char *>(evt->data),
                         evt->data_len);
      }
      break;
    default:
      break;
  }
  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Small shared helpers
// ---------------------------------------------------------------------------

// Escape double-quotes and backslashes for embedding in a JSON string literal.
static std::string esc(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out;
}

// Decode a hex string ("0A1B…") into raw bytes; a trailing odd nibble is ignored.
static std::vector<uint8_t> hex_to_bytes(const std::string &hex) {
  std::vector<uint8_t> out;
  out.reserve(hex.size() / 2);
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back((uint8_t)strtol(hex.substr(i, 2).c_str(), nullptr, 16));
  return out;
}

// OpenTag3D v2 from a write request (ndef_v2_hex, maziggy/bambuddy#3500), or
// nothing when absent or not a well-formed NDEF message: v1 is written then.
static std::vector<uint8_t> ndef_v2_from_hex(const std::string &hex) {
  if (hex.empty()) return {};
  std::vector<uint8_t> out;
  if (hex.size() % 2 == 0 &&
      hex.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
    out = hex_to_bytes(hex);
  if (!is_ndef_message_tlv(out)) {
    ESP_LOGW(TAG, "OpenTag3D v2 from Bambuddy is not an NDEF message - writing v1");
    return {};
  }
  return out;
}

// Send a JSON response on an esp_http_server request.
static esp_err_t send_json(httpd_req_t *req, const char *json) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, json);
  return ESP_OK;
}

// Read the full request body (as declared by Content-Length) into `out`.
// Returns false when there is no body, it is larger than MAX_REQ_BODY, or the
// connection fails before all of it arrived — never a silently truncated
// body: the JSON parser would happily accept a cut-off scale push (its early
// keys intact) and drop the fields near the end.  httpd_req_recv() may
// return fewer bytes than asked for, hence the loop.
static bool read_req_body(httpd_req_t *req, std::string &out) {
  // Largest push: a scale's tag-scanned, ~750 B of decoded payload plus the
  // NTAG data, which a scale keeps under 2,048 B in all so older consoles take
  // it; Bambuddy takes up to 888 bytes (1,776 hex characters, bambuddy#3657).
  static constexpr size_t MAX_REQ_BODY = 4096;
  if (req->content_len == 0) return false;
  if (req->content_len > MAX_REQ_BODY) {
    ESP_LOGW(TAG, "Request body too large: %u bytes (max %u)",
             (unsigned) req->content_len, (unsigned) MAX_REQ_BODY);
    return false;
  }
  out.assign(req->content_len, '\0');
  size_t got = 0;
  int timeouts = 0;
  while (got < out.size()) {
    int r = httpd_req_recv(req, &out[got], out.size() - got);
    if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 3) continue;
    if (r <= 0) {
      out.clear();
      return false;
    }
    got += r;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Component lifecycle
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::setup() {
  start_ms_ = millis();
  memdiag::install();  // first, so it sees every failed allocation after it
  tag_write_.set_scale(satellite());

  // ESPHome builds with SPIRAM_USE_CAPS_ALLOC, so plain malloc() and new never
  // use PSRAM. HTTP response bodies (a spool list can pass 20 KB, growing with
  // the inventory) and their JSON copies then come out of
  // internal RAM. With BLE enabled that left no 32 KB block, and the next body
  // append aborted. Let allocations above MALLOC_EXTMEM_LIMIT prefer PSRAM;
  // smaller ones, and anything that asks for internal or DMA memory, stay put.
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0) {
    heap_caps_malloc_extmem_enable(MALLOC_EXTMEM_LIMIT);
  }

  ensure_device_id();
  display_state_.ip_address = get_ip_address();

  // Always create the state mutex — it guards display_state_ which is accessed
  // by both the main/LVGL task and the HTTP task (or the console receive server).
  state_mutex_ = xSemaphoreCreateMutex();
  job_mutex_   = xSemaphoreCreateMutex();

  // ---- Local load cell ----------------------------------------------------
  // Tare and calibration factor live in NVS on the device that owns the load
  // cell, so they survive reboots without a backend round trip.
  if (!satellite()) load_ot3d_v2_nvs();
  if (scale_source_ == ScaleSource::LOCAL) {
    load_calibration_nvs();
    display_state_.calibration_factor = calibration_factor_;
#ifdef USE_BAMBUDDY_SCALE_SENSOR
    if (scale_sensor_ != nullptr) {
      // Raw (pre-filter) readings track liveness: a delta filter goes quiet
      // while the load is unchanged, but the ADC still delivers readings.
      scale_sensor_->add_on_raw_state_callback([this](float x) {
        if (!std::isnan(x)) last_local_raw_ms_ = millis();
      });
      scale_sensor_->add_on_state_callback([this](float x) { on_local_sample(x); });
    }
#endif
  }

  // ---- Satellite: push to console(s) --------------------------------------
  // A device with console_url forwards weight and NFC events to the console(s)
  // and never contacts Bambuddy itself; the console relays everything under
  // its own device_id.
  if (satellite()) {
    display_state_.status_message = "Pushing to console";
    ESP_LOGI(TAG, "BambuddyAPI satellite: device_id=%s console=%s%s", device_id_.c_str(),
             console_urls_[0].c_str(), console_urls_.size() > 1 ? " (+ secondary consoles)" : "");
    // One sender task per console (see post_to_consoles()). Plain HTTP,
    // no TLS, so 8 kB is plenty.
    constexpr uint32_t WORKER_STACK_BYTES = 8192;
    for (size_t i = 0; i < console_urls_.size(); i++) {
      auto w = std::make_unique<ConsoleWorker>();
      w->self = this;
      w->idx = i;
      w->base = console_urls_[i] + ":8080";
      w->lock = xSemaphoreCreateMutex();
      auto *stack = static_cast<StackType_t *>(
          heap_caps_malloc(WORKER_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
      if (stack == nullptr)
        stack = static_cast<StackType_t *>(
            heap_caps_malloc(WORKER_STACK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
      if (stack != nullptr)
        w->task = xTaskCreateStaticPinnedToCore(
            &BambuddyAPIComponent::console_worker_trampoline, "console_push",
            WORKER_STACK_BYTES / sizeof(StackType_t), w.get(), 5, stack, &w->tcb, 1);
      else
        ESP_LOGW(TAG, "No memory for a sender task for %s — sending from the push task",
                 console_urls_[i].c_str());
      console_workers_.push_back(std::move(w));
    }

    constexpr uint32_t PUSH_STACK_BYTES = 12288;
    auto *push_stack = static_cast<StackType_t *>(
        heap_caps_malloc(PUSH_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (push_stack == nullptr)
      push_stack = static_cast<StackType_t *>(
          heap_caps_malloc(PUSH_STACK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    http_task_handle_ = xTaskCreateStaticPinnedToCore(
        &BambuddyAPIComponent::http_task_trampoline,
        "scale_push",
        PUSH_STACK_BYTES / sizeof(StackType_t),
        this, 5, push_stack, &http_task_tcb_, 1);
    ESP_LOGI(TAG, "Satellite push worker task started on core 1");
    return;  // no Bambuddy communication
  }

  // ---- Console / standard mode ------------------------------------------
  display_state_.status_message = "Registering with Bambuddy...";
  ESP_LOGI(TAG, "BambuddyAPI setup: device_id=%s backend=%s",
           device_id_.c_str(), backend_url_.c_str());
  if (backend_url_.rfind("http://", 0) != 0 &&
      backend_url_.rfind("https://", 0) != 0) {
    ESP_LOGW(TAG,
             "backend_url '%s' does not start with http:// or https:// — "
             "HTTP requests will fail",
             backend_url_.c_str());
  }

  // Start the console HTTP receive server (CONSOLE_PUSH_PORT) so satellites
  // can push weight and NFC events to us.
  start_console_server();

  // Start the background HTTP task (mutexes already created above).
  // ESPHome's main loop (and LVGL) run on core 0 in the esp-idf port.  Pin the
  // HTTP worker to core 1 so its blocking calls and JSON parsing run in true
  // parallel and never stall the UI.
  //
  // Stack lives in PSRAM to reclaim internal SRAM for the LVGL DMA buffer.
  // On ESP32-S3 the PSRAM is cache-mapped so FreeRTOS context-switches and
  // stack accesses work correctly — only the very small StaticTask_t TCB must
  // stay in internal SRAM, which it does as a member variable.
  // Fallback to internal SRAM if PSRAM allocation fails (e.g. early boot).
  // 28 kB budget: mbedTLS ~10–12 kB + esp_http_client ~3 kB + api_get_printers
  // calls api_get_assignments while still on its own frame (two HTTP client
  // lifetimes overlap), plus ostringstream and JSON buffers.  20 kB was too
  // tight once the LINK_TAG ostringstream and printer-status path were added.
  constexpr uint32_t HTTP_STACK_BYTES = 28672;
  auto *http_stack = static_cast<StackType_t *>(
      heap_caps_malloc(HTTP_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (http_stack == nullptr) {
    ESP_LOGW(TAG, "PSRAM stack alloc failed — falling back to internal SRAM");
    http_stack = static_cast<StackType_t *>(
        heap_caps_malloc(HTTP_STACK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  http_task_handle_ = xTaskCreateStaticPinnedToCore(
      &BambuddyAPIComponent::http_task_trampoline,
      "bambuddy_http",
      HTTP_STACK_BYTES / sizeof(StackType_t),  // depth in words, not bytes
      this,
      5 /* priority */,
      http_stack,
      &http_task_tcb_,
      1 /* core */);
  ESP_LOGI(TAG, "BambuddyAPI HTTP worker task started on core 1 (stack in %s)",
           (reinterpret_cast<uintptr_t>(http_stack) >= 0x3C000000 ? "PSRAM" : "SRAM"));
}

// All network I/O runs on the HTTP task so the main loop (LVGL/touch) is never
// blocked. loop() only times the LOCAL source's stability: a delta filter on
// the sensor stops emitting once the load is steady, so "stable" can't be
// edge-detected from the sensor stream — it is the absence of moves for
// local_stable_after_ms_. It also carries out a pending tare/calibrate once the
// reading has settled.
void BambuddyAPIComponent::loop() {
  check_pending_write_timeout();
  save_ot3d_v2_nvs();
  write_calibration_nvs();
  if (scale_source_ != ScaleSource::LOCAL) return;
  if (local_have_value_ && !local_stable_ &&
      millis() - local_change_ms_ >= local_stable_after_ms_) {
    local_stable_ = true;
    on_scale_reading(local_gross_, true);
  }
  run_local_capture();
}

// ---------------------------------------------------------------------------
// Background HTTP task
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::http_task_trampoline(void *arg) {
  static_cast<BambuddyAPIComponent *>(arg)->http_task_loop();
}

void BambuddyAPIComponent::http_task_loop() {
  // Register with the ESP-IDF task WDT only on a console.  On a satellite
  // the push task blocks inside esp_http_client_perform() during mDNS
  // resolution (up to ~30 s when the console is unreachable), which would
  // trigger the TWDT if this task were registered.  The idle tasks always
  // feed their own TWDT slots because FreeRTOS yields to them while our task
  // blocks on the network — so not registering here is safe.
  if (!satellite()) {
    esp_task_wdt_add(NULL);  // NULL = current task
  }
  for (;;) {
    uint32_t now = millis();

    // Feed the task watchdog every iteration. We subscribe this task to the TWDT
    // above but only do network work intermittently; without an unconditional
    // reset here, any stretch with no work (e.g. a long heartbeat/poll interval)
    // could let the 30 s TWDT expire. Resetting per loop ties watchdog health to
    // the loop running, not to how often we hit the backend — so interval/cadence
    // choices can't starve it. (esp_task_wdt_reset only valid for a subscribed
    // task, so guard on the same condition as the esp_task_wdt_add above.)
    if (!satellite()) esp_task_wdt_reset();

    // Wait for a valid IP before any network I/O.
    if (!is_network_ready()) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    // ---- Satellite push (satellite()) ----
    // Heartbeat is sent on a fixed timer; response carries pending commands.
    // Weight is pushed whenever dirty (see below); NFC events are processed
    // one-job-per-tick so a blocked HTTP call never starves the loop.
    if (satellite()) {
      // Heartbeat — use a faster interval when an NFC tag is present so
      // write_tag commands are picked up quickly (~200 ms vs 1 s at idle).
      // The NFC task runs on the main core; reading nfc_state under the lock
      // is a brief, non-blocking check that is safe here.
      {
        lock_state();
        bool tag_present = (display_state_.nfc_state == NFCTagState::PRESENT);
        unlock_state();
        uint32_t hb_interval = tag_present ? SCALE_HEARTBEAT_FAST_MS
                                           : SCALE_HEARTBEAT_INTERVAL_MS;
        uint32_t now_hb = millis();
        if (now_hb - last_heartbeat_push_ms_ >= hb_interval) {
          last_heartbeat_push_ms_ = now_hb;
          api_scale_push_heartbeat();
        }
      }

      // A command one of the consoles' senders picked up from a heartbeat
      // response (see post_to_consoles()).
      {
        std::string cmd_resp;
        xSemaphoreTake(job_mutex_, portMAX_DELAY);
        cmd_resp.swap(console_cmd_resp_);
        xSemaphoreGive(job_mutex_);
        if (!cmd_resp.empty()) handle_scale_command(cmd_resp);
      }

      // Weight push — always sends the CURRENT display_state_ weight/stable,
      // read fresh right here rather than a value captured whenever the dirty
      // flag was set. It only queues the reading: each console's sender
      // (post_to_consoles()) keeps just the newest one and retries a failed
      // send itself, so a slow or offline console never holds this loop up
      // or makes another console miss a reading.
      // Paced to scale_report_interval_ms_: a reading arriving sooner just
      // stays dirty and goes out (as the then-latest value) once it's due.
      if (millis() - last_weight_push_ms_ >= scale_report_interval_ms_ &&
          weight_push_dirty_.exchange(false)) {
        last_weight_push_ms_ = millis();
        lock_state();
        float grams  = display_state_.weight_grams;
        bool  stable = display_state_.weight_stable;
        unlock_state();
        api_scale_push_weight(grams, stable);
        vTaskDelay(pdMS_TO_TICKS(10));
      }

      // Process one queued NFC event per tick.
      HttpJob job;
      if (dequeue_job(job)) {
        switch (job.kind) {
          case HttpJob::SCALE_PUSH_NFC_SCANNED:
            api_scale_push_nfc_scanned(job.s1, job.s2, job.i1, job.s3, job.filament,
                                       job.tag_format, job.raw);
            break;
          case HttpJob::SCALE_PUSH_NFC_REMOVED:
            api_scale_push_nfc_removed(job.s1);
            break;
          case HttpJob::WRITE_RESULT:
            // NFC write completed on scale — relay result to the console.
            api_scale_push_write_result(job.i1, job.s1, job.b1, job.s2);
            break;
          default:
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
      } else {
        vTaskDelay(pdMS_TO_TICKS(50));
      }
      continue;  // skip all console/backend sections below
    }

    // ---- Maintenance: TTL expiry + post-assign clear timer ----
    // Runs every loop iteration (~50 ms idle) so the UI countdown stays accurate
    // and the NFC page clears promptly on TTL expiry or after assign display.
    {
      lock_state();
      // With Bambuddy matching, its "expired" ends the window: a load in the
      // last seconds may not be polled yet, and a DELETE would cancel it. The
      // 5 s grace covers a Bambuddy that stops answering. While it reports a
      // slot loading, the window is seen through.
      uint32_t grace = local_assign_matching() ? 0 : 5000;
      if (pending_assign_spool_id_ > 0 && !pending_load_loading_ &&
          now >= pending_assign_expiry_ms_ + grace) {
        ESP_LOGI(TAG, "Auto-assign TTL expired for spool %d",
                 pending_assign_spool_id_);
        pending_assign_spool_id_ = 0;
        display_state_.spool_assign_expiry_ms = 0;
        display_state_.spool_selected = false;
        display_state_.current_filament = FilamentInfo{};
        display_state_.status_message = "Timed out — rescan to assign";
        // AMS-sourced loads have no physical tag, so nfc_state stays PRESENT
        // (set by activate_spool).  Clear it here so the unlinked panel doesn't
        // flash up after the TTL; real NFC tags are cleared by on_tag_removed().
        if (last_tag_source_ == TagSource::AMS) {
          display_state_.nfc_state = NFCTagState::ABSENT;
          display_state_.last_tag_uid.clear();
        }
      }
      if (assign_note_clear_ms_ > 0 && now >= assign_note_clear_ms_) {
        clear_assign_note_locked();
      }
      if (assign_clear_ms_ > 0 && now >= assign_clear_ms_) {
        display_state_.assign_success = false;
        display_state_.assign_slot_desc.clear();
        display_state_.assign_warn.clear();
        display_state_.spool_selected = false;
        display_state_.current_filament = FilamentInfo{};
        assign_clear_ms_ = 0;
        display_state_.status_message = "Spool assigned";
        // Same cleanup as above: AMS loads must clear nfc_state since no
        // on_tag_removed() callback fires for a synthetic scan.
        if (last_tag_source_ == TagSource::AMS) {
          display_state_.nfc_state = NFCTagState::ABSENT;
          display_state_.last_tag_uid.clear();
        }
      }
      // Unlinked tag sticky TTL: keep nfc_state=PRESENT until the user acts or
      // the timer expires so the unlinked-panel buttons stay reachable.
      if (unlinked_tag_expiry_ms_ > 0 && now >= unlinked_tag_expiry_ms_) {
        unlinked_tag_expiry_ms_ = 0;
        display_state_.unlinked_tag_expiry_ms = 0;
        display_state_.nfc_state = NFCTagState::ABSENT;
        display_state_.last_tag_uid.clear();
        display_state_.current_filament = FilamentInfo{};
        ESP_LOGI(TAG, "Unlinked-tag TTL expired, clearing NFC state");
      }
      // Keep scale_ok in sync with the weight source's liveness.
      // scale_connected() reads millis() at call time — NOT the stale `now`
      // from the loop top — so a concurrent last_scale_push_ms_ /
      // last_local_raw_ms_ update from another task cannot cause an
      // unsigned-subtraction wrap.
      display_state_.scale_ok = scale_connected();
      unlock_state();
    }

    // ---- Registration (retry until success) ----
    if (!registered_) {
      if (now - last_register_ms_ >= 5000) {
        last_register_ms_ = now;
        bool ok = api_register_device();
        lock_state();
        if (ok) {
          registered_ = true;
          display_state_.backend_state = BackendState::REGISTERED;
          display_state_.status_message = "Connected to Bambuddy";
          last_printer_poll_ms_ = 0;  // fetch printers/AMS immediately
        } else {
          display_state_.backend_state = BackendState::ERROR;
          display_state_.status_message = "Registration failed, retrying...";
        }
        unlock_state();
        if (ok) ESP_LOGI(TAG, "Device registered successfully");
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    // ---- Drain pending event jobs first (tag scans, scale, etc.) ----
    HttpJob job;
    bool did_work = false;

    // ---- Inventory backend (Bambuddy's own DB vs Spoolman) ----
    // Every inventory call below branches on which one Bambuddy uses, so learn it
    // before draining any job: right after registration, retrying every 5 s until
    // it works, then re-checking now and then in case it is switched in Bambuddy.
    {
      const bool mode_due = inventory_mode_known_
          ? (now - last_inventory_mode_ms_ >= INVENTORY_MODE_RECHECK_MS)
          : (last_inventory_mode_ms_ == 0 || now - last_inventory_mode_ms_ >= 5000);
      if (mode_due) {
        last_inventory_mode_ms_ = now;
        if (api_get_inventory_mode()) inventory_mode_known_ = true;
        did_work = true;
      }
    }

    while (dequeue_job(job)) {
      did_work = true;
      switch (job.kind) {
        case HttpJob::TAG_SCANNED:
          api_tag_scanned(job.s1, job.s2, job.i1, job.s3, job.raw);
          // Follow immediately with a heartbeat so a pending write_tag command
          // is fetched while the tag is still on the reader.
          api_heartbeat();
          last_heartbeat_ms_ = millis();
          break;
        case HttpJob::TAG_REMOVED:
          api_tag_removed(job.s1);
          break;
        case HttpJob::WRITE_RESULT:
          post_write_result(job);
          break;
        case HttpJob::UPDATE_TARE:
          // Every UPDATE_TARE / UPDATE_CALIBRATION job was queued through
          // enqueue_cal_report_job(); a failed one leaves the backend stale, so
          // re-send on the next good heartbeat instead of letting its
          // calibration sync revert the values.
          if (!api_update_tare(job.f1)) cal_unsynced_ = true;
          cal_report_jobs_--;
          break;
        case HttpJob::CLEAR_ASSIGNMENT: {
          int ams_id   = job.i1;
          int tray_slot = job.i2;
          int spool_id  = job.i3;
          std::string printer_id;
          lock_state();
          printer_id = display_state_.selected_printer_id;
          unlock_state();
          if (api_clear_assignment(printer_id, ams_id, tray_slot, spool_id))
            api_get_assignments(printer_id);
          break;
        }
        case HttpJob::ASSIGN_SPOOL: {
          int spool_id  = job.i1;
          int ams_id    = (job.i2 >> 8) & 0xFFFF;
          int tray_slot = job.i2 & 0xFF;
          std::string printer_id;
          lock_state();
          printer_id = display_state_.selected_printer_id;
          unlock_state();
          // Refresh assignments on success so the slot shows the spool at once.
          if (api_assign_spool(spool_id, printer_id, ams_id, tray_slot))
            api_get_assignments(printer_id);
          break;
        }
        case HttpJob::FETCH_RECENT_SPOOLS:
          api_get_recent_spools();
          break;
        case HttpJob::LINK_TAG_TO_SPOOL:
          api_link_tag(job.i1, job.s1, job.s2, job.s3, job.s4);
          break;
        case HttpJob::CREATE_SPOOL_FROM_TAG:
          api_create_spool_from_tag(job.s1, job.s2, job.filament);
          break;
        case HttpJob::UPDATE_CALIBRATION:
          if (!api_report_calibration_point(job.f1, job.f2)) cal_unsynced_ = true;
          cal_report_jobs_--;
          break;
        case HttpJob::UPDATE_SPOOL_WEIGHT:
          api_update_spool_weight(job.i1, job.f1);
          break;
        case HttpJob::ARCHIVE_SPOOL:
          api_archive_spool(job.i1);
          break;
        case HttpJob::CLEAR_PLATE:
          api_clear_plate(job.s1);
          break;
        case HttpJob::FETCH_LOCATIONS:
          api_get_locations();
          break;
        case HttpJob::REQUEST_TAG_WRITE:
          api_request_tag_write(job.i1);
          break;
        case HttpJob::LOOKUP_SPOOL:
          api_lookup_spool(job.i1);
          break;
        case HttpJob::LINK_LOCATION_TAG:
          api_link_location_tag(job.i1, job.s1);
          break;
        case HttpJob::LINK_LOCATION_TAG_CHECKED:
          api_link_location_tag_checked(job.i1, job.s1, job.s2);
          break;
        case HttpJob::UNLINK_LOCATION_TAG:
          api_link_location_tag(job.i1, "");
          break;
        case HttpJob::SET_SPOOL_LOCATION:
          api_set_spool_location(job.i1, job.i2);
          break;
        case HttpJob::FETCH_LABEL_PNG:
          api_fetch_label_png(job.i1, job.s1, job.s2, job.i2);
          break;
        case HttpJob::FETCH_POWER_PLUG:
          api_get_power_plug();
          break;
        case HttpJob::CONTROL_POWER_PLUG:
          api_control_power_plug(job.i1, job.i2 != 0);
          break;
        case HttpJob::SCALE_PUSH_NFC_SCANNED:
        case HttpJob::SCALE_PUSH_NFC_REMOVED:
          // Satellite-only job kinds — never enqueued here since the
          // satellite() branch above handles them in its own switch and
          // `continue`s before reaching this code. Listed explicitly (rather
          // than a catch-all default) so this switch stays exhaustive and a
          // future new HttpJob::Kind still trips -Wswitch as a reminder.
          break;
      }
    }

    // ---- Pending load (bambuddy#3756) ----
    // Right after the scan that armed it, ahead of the slower polls below: a
    // spool is often loaded within seconds, and Bambuddy only matches slots
    // that are empty when the pending load is made.
    service_pending_load(now);

    // ---- Weight report to Bambuddy ----
    // Sends the CURRENT reading (latest ingest_weight()), not one captured per
    // push, at most once per scale_report_interval_ms_ — except that a change
    // of the stable flag goes out at once (unless the previous attempt failed,
    // so a down backend is retried at the interval, not every loop). Readings
    // within REPORT_THRESHOLD of the last report and with the same stable
    // flag are not worth a POST. Anything not sent yet stays dirty and is
    // re-evaluated next loop, so the final stable value always gets through.
    if (weight_report_dirty_.exchange(false)) {
      lock_state();
      float w   = report_weight_;
      bool  st  = report_stable_;
      int   raw = report_raw_adc_;
      unlock_state();
      bool stable_changed = !last_reported_valid_ || st != last_reported_stable_;
      bool moved = !last_reported_valid_ ||
                   fabsf(w - last_reported_weight_) >= REPORT_THRESHOLD;
      if (moved || stable_changed) {
        bool due = (now - last_weight_report_ms_ >= scale_report_interval_ms_) ||
                   (stable_changed && last_weight_report_ok_);
        if (due) {
          last_weight_report_ms_ = now;
          last_weight_report_ok_ = api_scale_reading(w, st, raw);
          if (last_weight_report_ok_) {
            last_reported_weight_ = w;
            last_reported_stable_ = st;
            last_reported_valid_  = true;
          } else {
            weight_report_dirty_ = true;
          }
          did_work = true;
        } else {
          weight_report_dirty_ = true;
        }
      }
    }

    // ---- NFC wake-from-sleep retry ----
    // When a tag is scanned while WiFi is reconnecting, api_tag_scanned() fails
    // and sets pending_tag_retry_=true instead of clearing tag_resolving. Once
    // the backend registers we re-enqueue the job. Give up after 30 s or if the
    // tag UID changed (user pulled the tag).
    if (pending_tag_retry_) {
      // millis(), not this pass's `now`: the failed POST that armed the retry
      // ran earlier in this same pass, after `now` was read, so `now` would be
      // older than retry_started_ms_ and the unsigned difference would wrap
      // to ~49 days, giving up at once.
      uint32_t elapsed = millis() - retry_started_ms_;
      lock_state();
      bool backend_up   = (display_state_.backend_state == BackendState::REGISTERED);
      bool tag_present  = (display_state_.nfc_state == NFCTagState::PRESENT);
      std::string cur_uid = display_state_.last_tag_uid;
      unlock_state();
      bool same_tag = (cur_uid == retry_uid_);

      if (elapsed > 30000 || !tag_present || (!same_tag && !cur_uid.empty())) {
        // Timed out or tag gone / replaced — give up.
        pending_tag_retry_ = false;
        retry_uid_.clear();
        lock_state();
        display_state_.tag_resolving = false;
        retry_raw_ = TagRawData{};  // up to ~1.8 KB of heap
        unlock_state();
        ESP_LOGW(TAG, "tag-scanned retry: giving up (elapsed=%lums tag_present=%d same_tag=%d)",
                 elapsed, tag_present, same_tag);
      } else if (backend_up) {
        // Backend is up — re-enqueue with the saved params.
        pending_tag_retry_ = false;
        ESP_LOGI(TAG, "tag-scanned retry: backend up — re-enqueueing uid=%s", retry_uid_.c_str());
        HttpJob job;
        job.kind = HttpJob::TAG_SCANNED;
        job.s1   = retry_uid_;
        job.s2   = retry_tray_uuid_;
        job.s3   = retry_tag_type_;
        job.i1   = retry_sak_;
        lock_state();
        job.raw  = std::move(retry_raw_);  // written by on_tag_scanned() on another task
        retry_raw_ = TagRawData{};
        unlock_state();
        enqueue_job(job);
        did_work = true;
      }
    }

    // ---- Scheduled heartbeat ----
    // Not stretched while asleep: Bambuddy marks a device offline after 30 s
    // without a heartbeat, and queued commands wait for the next one.
    if (now - last_heartbeat_ms_ >= heartbeat_interval_ms_) {
      last_heartbeat_ms_ = now;
      lock_state();
      display_state_.uptime_s = (now - start_ms_) / 1000;
      display_state_.ip_address = get_ip_address();
      unlock_state();
      api_heartbeat();
      did_work = true;
    }

    // ---- Printer & AMS polling ----
    // Until the first successful printer fetch, retry quickly (every 5 s) so the
    // UI populates soon after a cold boot — when early connects time out while the
    // network path is still converging — instead of waiting a full poll interval.
    uint32_t poll_due = printers_fetched_ ? printer_poll_interval_ms_ : 5000;
    if (low_power_ && printers_fetched_) poll_due *= low_power_factor_;
    if (now - last_printer_poll_ms_ >= poll_due) {
      last_printer_poll_ms_ = now;
      last_ams_fast_poll_ms_ = now;  // full poll resets the fast-poll clock too
      api_get_printers();
      api_get_settings();
      api_get_ams();
      request_storage_locations();
      request_power_plug();
      {
        lock_state();
        std::string pid = display_state_.selected_printer_id;
        unlock_state();
        if (!pid.empty()) api_get_printer_status(pid);
      }
      did_work = true;
    }

    service_pending_load(now);  // again, if the polls above took a while

    service_location_view(now);

    // Not while Bambuddy reports the slot loading: nothing to watch for then,
    // and every request costs the console a TLS handshake.
    if (pending_assign_spool_id_ > 0 && !(pending_load_loading_ && !local_assign_matching()) &&
               now - last_ams_fast_poll_ms_ >= 5000) {
      // While an auto-assign is pending, poll AMS every 5 s (instead of waiting
      // the full 30 s interval) so slot-load detection fires quickly within the
      // 60 s TTL window (~12 opportunities vs 2 at 30 s), and a spool pulled
      // after the one held replaces it promptly.
      last_ams_fast_poll_ms_ = now;
      api_get_ams();
      did_work = true;
    }

    // Idle delay — short so events are picked up quickly, long enough to
    // yield generously to other tasks when nothing is happening.
    vTaskDelay(pdMS_TO_TICKS(did_work ? 10 : 50));

#if CORE_DEBUG_LEVEL >= 4  // VERBOSE only
    // Log the stack high-water mark every ~30 s so we can verify headroom.
    {
      static uint32_t last_hwm_log_ms = 0;
      if (millis() - last_hwm_log_ms >= 30000) {
        last_hwm_log_ms = millis();
        ESP_LOGV(TAG, "HTTP task stack HWM: %u bytes free",
                 (unsigned) (uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
      }
    }
#endif
  }
}

bool BambuddyAPIComponent::enqueue_job(const HttpJob &job) {
  if (!job_mutex_) return false;
  xSemaphoreTake(job_mutex_, portMAX_DELAY);
  // Cap the queue so a stalled backend can't grow it without bound.
  bool queued = job_queue_.size() < 32;
  if (queued) job_queue_.push_back(job);
  else ESP_LOGW(TAG, "HTTP job queue full — dropping job kind %d", (int) job.kind);
  xSemaphoreGive(job_mutex_);
  return queued;
}

bool BambuddyAPIComponent::dequeue_job(HttpJob &job) {
  if (!job_mutex_) return false;
  bool got = false;
  xSemaphoreTake(job_mutex_, portMAX_DELAY);
  if (!job_queue_.empty()) {
    job = job_queue_.front();
    job_queue_.pop_front();
    got = true;
  }
  xSemaphoreGive(job_mutex_);
  return got;
}

DisplayState BambuddyAPIComponent::snapshot() {
  lock_state();
  update_tag_state_locked();
  DisplayState copy = display_state_;  // deep copy of vectors/strings
  unlock_state();
  // Keep uptime ticking smoothly between heartbeats.
  copy.uptime_s = (millis() - start_ms_) / 1000;
  return copy;
}

// ---------------------------------------------------------------------------
// Gated wrappers — no-op when the corresponding optional hardware isn't
// configured for this device, so callers (YAML lambdas) don't need to know
// whether it exists.
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::set_nfc_scan_enabled(bool enabled) {
  if (nfc_ != nullptr) nfc_->set_scan_enabled(enabled);
}

void BambuddyAPIComponent::set_nfc_low_power(bool low_power) {
  if (nfc_ != nullptr) nfc_->set_low_power(low_power);
}

void BambuddyAPIComponent::play_chime(const std::string &rtttl) {
  if (speaker_ != nullptr) speaker_->play(rtttl);
}

bool BambuddyAPIComponent::chime_playing() const {
  return speaker_ != nullptr && speaker_->is_playing();
}

// ---------------------------------------------------------------------------
// NFC callbacks
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::on_tag_scanned(const std::string &uid,
                                           const std::string &tray_uuid,
                                           int sak,
                                           const std::string &tag_type,
                                           const TagFilamentInfo *filament,
                                           const std::string &ndef_format,
                                           const TagRawData *raw) {
  ESP_LOGI(TAG, "Tag scanned: uid=%s tray_uuid=%s sak=0x%02X type=%s",
           uid.c_str(), tray_uuid.c_str(), sak, tag_type.c_str());

  // Every physical scan gets the "tag scanned" chime, spool or storage
  // location alike — bumped unconditionally, ahead of both branches below.
  lock_state();
  display_state_.scan_chime_generation++;
  unlock_state();

  // ---- Storage-location tag handling ----
  // Checked first, before any of the spool-scan state below is touched, so a
  // location-tag scan never disturbs whatever spool/panel the NFC tab is
  // currently showing.
  int link_pending_id = 0;
  lock_state();
  link_pending_id = display_state_.location_link_pending_id;
  unlock_state();
  if (link_pending_id > 0) {
    // Link mode, armed by a location's tag button on the Storage tab: this
    // scan claims the tag for that location instead of resolving a spool.
    // Guard against the same tag ending up linked to two locations at
    // once (which would make a later scan of it ambiguous) — refuse and
    // tell the user which other location already owns it, rather than
    // silently overwriting the link there client-side while the backend
    // still has that location's identifier pointing at the same tag.
    std::string conflict_name = find_conflicting_location(uid, link_pending_id);
    lock_state();
    display_state_.location_link_pending_id = 0;
    if (!conflict_name.empty()) {
      display_state_.location_link_conflict_msg =
          "This tag is already linked to \"" + conflict_name +
          "\". Unlink it there before linking it here.";
    }
    unlock_state();
    if (!conflict_name.empty()) return;
    // LINK_LOCATION_TAG_CHECKED (rather than a plain LINK_LOCATION_TAG)
    // first looks the uid up in the spool inventory — it must not become
    // a location's identifier while it's already a spool's tag, same
    // symmetry as the reverse direction (link_tag_to_spool() below checks
    // storage_locations before linking a tag to a spool).
    HttpJob job;
    job.kind = HttpJob::LINK_LOCATION_TAG_CHECKED;
    job.i1   = link_pending_id;
    job.s1   = uid;
    job.s2   = tray_uuid;
    enqueue_job(job);
    return;
  }

  StorageLocation matched;
  bool found = false;
  lock_state();
  for (const auto &loc : display_state_.storage_locations) {
    if (!loc.identifier.empty() && loc.identifier == uid) {
      matched = loc;
      found = true;
      break;
    }
  }
  unlock_state();
  if (found) {
    int staged_spool_id = 0;
    lock_state();
    if (display_state_.spool_selected && display_state_.current_filament.spool_id > 0)
      staged_spool_id = display_state_.current_filament.spool_id;
    unlock_state();
    if (staged_spool_id > 0) {
      // A spool is staged (scanned, or ejected from an AMS slot) — assign
      // it to this location without disturbing its staged/TTL state.
      HttpJob job;
      job.kind = HttpJob::SET_SPOOL_LOCATION;
      job.i1   = staged_spool_id;
      job.i2   = matched.id;
      enqueue_job(job);
      set_status("Assigned to " + matched.name);
    } else {
      lock_state();
      display_state_.location_tag_id = matched.id;
      display_state_.location_tag_generation++;
      unlock_state();
      set_status("Location tag: " + matched.name);
    }
    return;
  }

  // Immediate (non-blocking) UI feedback under the state lock.
  // tag_format: what the NDEF read found on an NTAG (passed in with the scan,
  // by the local NFC component or in a scale's push), "bambu_lab" for MIFARE
  // Classic, where SAK is enough.
  std::string initial_format = ndef_format;
  if (tag_type == "mifare_classic") initial_format = "bambu_lab";
  // A decoded payload knows its own format.  This also carries "open_tag_3d"
  // across a push from scale firmware that doesn't send tag_format.
  if (filament != nullptr && filament->valid && !filament->format.empty())
    initial_format = filament->format;
  lock_state();
  display_state_.nfc_state = NFCTagState::PRESENT;
  display_state_.last_tag_uid = uid;
  // Discard any pending assignment TTL from a previous scan so the maintenance
  // loop can't expire it mid-flight while this new tag's HTTP request runs.
  pending_assign_spool_id_              = 0;
  pending_assign_expiry_ms_             = 0;
  display_state_.spool_assign_expiry_ms = 0;
  clear_assign_note_locked();
  display_state_.spool_selected         = false;
  display_state_.current_filament       = FilamentInfo{};
  display_state_.current_filament.tray_uuid  = tray_uuid;
  display_state_.current_filament.tag_type   = tag_type;
  display_state_.current_filament.tag_format = initial_format;
  display_state_.current_filament.sak        = sak;
  // Adopt the payload decoded for *this* tag, or drop whatever was left over
  // from the previous one.  Both the local NFC component and the console's
  // /scale/nfc/tag-scanned handler pass it in here, so a tag scanned on the
  // scale carries exactly the same detail as one scanned on the console.
  display_state_.tag_filament = (filament != nullptr) ? *filament : TagFilamentInfo{};
  display_state_.status_message = "Tag detected: " + uid;
  display_state_.nfc_scan_generation++;  // lets the UI detect new physical scans
  display_state_.propose_archive = false;  // new scan cancels any pending archive proposal
  last_tag_source_ = TagSource::LOCAL;   // overridden to SCALE by console_http_scale_nfc_scanned
  unlock_state();

  // Wrong tag type for a pending write → report failure (queued, non-blocking).
  // A wrong tag type for an armed write is reported by the NFC component that
  // read the tag (attempt_pending_write()). Not here: this also runs for tags
  // the scale forwards, which must not fail a write armed on this console.
  if (has_pending_write()) {
    ESP_LOGI(TAG, "Pending write armed — NFC component will execute");
  }

  // Queue the HTTP work for the background task so this callback returns instantly.
  if (!satellite()) {
    // Console mode: POST tag-scanned to BamBuddy backend.
    // Set tag_resolving so the UI shows "Identifying tag..." instead of the
    // unlinked panel while the HTTP call is in flight.
    lock_state();
    display_state_.tag_resolving = true;
    unlock_state();
    // Save params for a possible retry (e.g. wake-from-sleep where WiFi is
    // still reconnecting when the first attempt runs).
    pending_tag_retry_ = false;
    retry_uid_        = uid;
    retry_tray_uuid_  = tray_uuid;
    retry_tag_type_   = tag_type;
    retry_sak_        = sak;
    lock_state();  // read by the HTTP task's retry
    retry_raw_        = raw != nullptr ? *raw : TagRawData{};
    unlock_state();
    HttpJob job;
    job.kind = HttpJob::TAG_SCANNED;
    job.s1 = uid;
    job.s2 = tray_uuid;
    job.s3 = tag_type;
    job.i1 = sak;
    if (raw != nullptr) job.raw = *raw;
    enqueue_job(job);
  } else {
    // Satellite: forward tag event to the console, decoded filament
    // payload included, so the console can create a fully populated spool
    // instead of a generic placeholder.
    HttpJob job;
    job.kind = HttpJob::SCALE_PUSH_NFC_SCANNED;
    job.s1 = uid;
    job.s2 = tray_uuid;
    job.s3 = tag_type;
    job.i1 = sak;
    if (filament != nullptr) job.filament = *filament;
    job.tag_format = ndef_format;
    if (raw != nullptr) job.raw = *raw;
    enqueue_job(job);
  }
}

void BambuddyAPIComponent::on_tag_removed(const std::string &uid) {
  ESP_LOGI(TAG, "Tag removed: uid=%s", uid.c_str());
  lock_state();
  display_state_.tag_resolving = false;  // cancel any in-flight resolution
  if (display_state_.spool_selected || satellite()) {
    // Linked spool, OR satellite: clear physical presence immediately.
    // On a satellite the console manages its own sticky-TTL once it
    // receives the push event; the scale must mirror physical reality.
    display_state_.nfc_state = NFCTagState::ABSENT;
  } else {
    // Unlinked tag on the console: start a TTL so the user can still tap
    // "Add to inventory" or "Assign spool" after lifting the tag.
    unlinked_tag_expiry_ms_ = millis() + ASSIGN_TTL_MS;
    display_state_.unlinked_tag_expiry_ms = unlinked_tag_expiry_ms_;
    // Keep nfc_state = PRESENT so the unlinked panel stays visible.
    ESP_LOGI(TAG, "Unlinked tag removed — keeping panel for %lu ms", ASSIGN_TTL_MS);
  }
  unlock_state();

  if (!satellite()) {
    // Console mode: POST tag-removed to BamBuddy backend.
    HttpJob job;
    job.kind = HttpJob::TAG_REMOVED;
    job.s1 = uid;
    enqueue_job(job);
  } else {
    // Satellite: forward removal event to the console.
    HttpJob job;
    job.kind = HttpJob::SCALE_PUSH_NFC_REMOVED;
    job.s1 = uid;
    enqueue_job(job);
  }
}

// ---------------------------------------------------------------------------
// Scale callbacks
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::on_local_sample(float gross) {
  if (std::isnan(gross)) return;
  // A move of at least stable_band restarts the stability timer; smaller
  // wobble (when the sensor has no delta filter) only updates the value.
  if (!local_have_value_ || fabsf(gross - local_anchor_) >= local_stable_band_) {
    local_anchor_    = gross;
    local_change_ms_ = millis();
    local_stable_    = false;
  }
  local_have_value_ = true;
  local_gross_      = gross;
  on_scale_reading(gross, local_stable_);
}

void BambuddyAPIComponent::republish_local_reading() {
  if (scale_source_ != ScaleSource::LOCAL || !local_have_value_) return;
  on_scale_reading(local_gross_, local_stable_);
}

void BambuddyAPIComponent::on_scale_reading(float gross, bool stable) {
  if (satellite()) {
    // Satellite: display_state_ keeps the gross reading; the push task applies
    // tare/factor when it sends (api_scale_push_weight()). It reads the
    // freshest display_state_ weight/stable whenever it's ready to send (see
    // http_task_loop()), rather than us capturing a snapshot into a queued
    // job here that could go stale — or be silently dropped — while an
    // earlier push to a slow/multi-console setup is still in flight.
    lock_state();
    display_state_.weight_grams  = gross;
    display_state_.weight_stable = stable;
    display_state_.scale_ok      = true;
    unlock_state();
    weight_push_dirty_ = true;
    return;
  }
  lock_state();
  float net = (gross - tare_offset_) * calibration_factor_;
  unlock_state();
  ingest_weight(net, stable, (int) lroundf(gross));
}

void BambuddyAPIComponent::ingest_weight(float net, bool stable, int raw_adc) {
  lock_state();
  display_state_.weight_grams  = net;
  display_state_.weight_stable = stable;
  display_state_.scale_ok      = true;
  report_weight_  = net;
  report_stable_  = stable;
  report_raw_adc_ = raw_adc;
  unlock_state();
  weight_report_dirty_ = true;
}

// ---------------------------------------------------------------------------
// Sleep / low-power mode
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::set_low_power(bool enable) {
  if (enable == low_power_.load()) return;
  low_power_ = enable;
  if (enable) {
    // Drop WiFi to the most aggressive modem sleep (MAX_MODEM) while idle for
    // maximum battery saving — restored to the awake mode on wake. We stay
    // associated, so scale-pushed wakes still arrive (buffered to the next radio
    // wake). The HA API connection may drop during sleep and reconnect on wake —
    // harmless (api reboot_timeout is 0). Capture the awake mode first so wake
    // restores exactly what was configured.
    if (esp_wifi_get_ps(&awake_ps_mode_) != ESP_OK) awake_ps_mode_ = WIFI_PS_NONE;
    esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
    // Also stretch the printer/AMS poll by low_power_factor_ (http_task_loop) to
    // cut backend traffic while idle.
    ESP_LOGI(TAG, "Sleep: entering low-power mode (WiFi MAX_MODEM, printer poll x%lu)",
             low_power_factor_);
  } else {
    // Restore the awake WiFi power-save mode, then force an immediate heartbeat +
    // printer/AMS poll on the next task tick so the UI is fresh at once.
    esp_wifi_set_ps(awake_ps_mode_);
    last_heartbeat_ms_ = 0;
    last_printer_poll_ms_ = 0;
    ESP_LOGI(TAG, "Sleep: leaving low-power mode (WiFi PS restored), forcing immediate refresh");
  }
}

// ---------------------------------------------------------------------------
// Power Management — CPU frequency scaling + automatic light sleep
// ---------------------------------------------------------------------------
#include "esp_pm.h"

void BambuddyAPIComponent::configure_pm(bool light_sleep) {
#ifdef CONFIG_PM_ENABLE
  esp_pm_config_t cfg = {};
  cfg.max_freq_mhz       = light_sleep ? 80 : 240;
  cfg.min_freq_mhz       = light_sleep ? 40 : 240;
  cfg.light_sleep_enable = light_sleep;
  esp_err_t err = esp_pm_configure(&cfg);
  if (err != ESP_OK)
    ESP_LOGW(TAG, "PM: esp_pm_configure failed: %s", esp_err_to_name(err));
  else
    ESP_LOGI(TAG, "PM: %s (max=%d MHz, light_sleep=%s)",
             light_sleep ? "entering light-sleep profile" : "restoring full-speed profile",
             cfg.max_freq_mhz, light_sleep ? "on" : "off");
#else
  (void)light_sleep;
  ESP_LOGW(TAG, "PM: CONFIG_PM_ENABLE not set — skipping pm_configure");
#endif
}

// ---------------------------------------------------------------------------
// Write-tag result
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::on_write_tag_result(const std::string &uid,
                                                bool success,
                                                const std::string &msg) {
  ESP_LOGI(TAG, "Write tag result: uid=%s success=%d msg=%s",
           uid.c_str(), success, msg.c_str());
  int spool_id = 0;
  if (!tag_write_.finish(success, millis(), &spool_id)) return;
  set_status(success ? "Tag written successfully" : "Tag write failed: " + msg);
  show_tag_write_result(spool_id, uid, success, msg);

  HttpJob job;
  job.kind = HttpJob::WRITE_RESULT;
  job.i1 = spool_id;
  job.s1 = uid.empty() ? WRITE_NO_TAG_UID : uid;
  job.b1 = success;
  job.s2 = msg;
  enqueue_job(job);
}

void BambuddyAPIComponent::arm_pending_write(int spool_id, std::vector<uint8_t> ndef,
                                             std::vector<uint8_t> ndef_v2) {
  switch (tag_write_.arm(spool_id, std::move(ndef), std::move(ndef_v2), millis())) {
    case TagWriteCoordinator::Arm::ARMED:
      set_status("Waiting for NTAG to write spool " + std::to_string(spool_id));
      set_tag_write_stage(TagWriteStage::WAITING, spool_id);
      ESP_LOGI(TAG, "write_tag: spool %d — waiting for NTAG (%u s)", spool_id,
               (unsigned) (WRITE_ARM_TTL_MS / 1000));
      break;
    case TagWriteCoordinator::Arm::REPEAT:
      ESP_LOGV(TAG, "write_tag: spool %d already armed — repeat ignored", spool_id);
      break;
    case TagWriteCoordinator::Arm::BUSY:
      ESP_LOGW(TAG, "write_tag: spool %d arrived while another write runs — deferred", spool_id);
      break;
    case TagWriteCoordinator::Arm::JUST_WRITTEN:
      ESP_LOGD(TAG, "write_tag: spool %d was just written — stale copy ignored", spool_id);
      break;
  }
}

void BambuddyAPIComponent::disarm_pending_write(const char *why) {
  int spool_id = 0;
  if (!tag_write_.disarm(&spool_id)) return;
  ESP_LOGI(TAG, "Tag write for spool %d dropped: %s", spool_id, why);
  set_status("Tag write cancelled");
  set_tag_write_stage(TagWriteStage::NONE);
}

void BambuddyAPIComponent::check_pending_write_timeout() {
  // A write on the scale times out there and reports back. If nothing comes
  // back (scale offline), end it here once the scale's own limit has passed.
  lock_state();
  const auto &ds = display_state_;
  const bool scale_silent =
      ds.tag_write_stage == TagWriteStage::WAITING && ds.tag_write_on_scale &&
      (int32_t) (millis() - ds.tag_write_deadline_ms) > (int32_t) SCALE_WRITE_REPORT_GRACE_MS;
  const int write_spool = ds.tag_write_spool_id;
  // A request that never became a write (Bambuddy's heartbeat didn't bring
  // the write back in a form this console could arm) would otherwise stay on
  // "Asking Bambuddy", with no Cancel, for good.
  const bool request_stuck =
      ds.tag_write_stage == TagWriteStage::REQUESTING &&
      (int32_t) (millis() - tag_write_requested_ms_) > (int32_t) TAG_WRITE_REQUEST_TIMEOUT_MS;
  unlock_state();
  if (scale_silent) {
    end_scale_write(write_spool, "The scale did not report back");
    show_tag_write_result(write_spool, "", false, "The scale did not report back");
  }
  if (request_stuck)
    show_tag_write_result(write_spool, "", false, "Bambuddy did not send the write - try again");

  // Claimed like the NFC task does, so the two can't both end the write.
  if (!tag_write_.claim_expired(millis())) return;
  // Reported as a failure rather than dropped: that clears the command in
  // Bambuddy and shows the reason on its write page.
  char msg[64];
  snprintf(msg, sizeof(msg), "No tag presented within %u s",
           (unsigned) (WRITE_ARM_TTL_MS / 1000));
  on_write_tag_result(WRITE_NO_TAG_UID, false, msg);
}

void BambuddyAPIComponent::on_bambuddy_write_command(const std::string &cmd,
                                                     const std::string &resp) {
  if (cmd != "write_tag") {
    // Bambuddy repeats write_tag until it has a result, so it has stopped
    // asking: the write was cancelled there or replaced by another command,
    // and a result now would link the tag to a spool nobody asked for.
    bool dropped_local = false;
    const int spool_id = tag_write_.on_not_requested(&dropped_local);
    if (spool_id == 0) return;
    lock_state();
    if (pending_scale_cmd_ == "write_tag") {  // not handed to the scale yet
      pending_scale_cmd_.clear();
      pending_scale_cmd_payload_.clear();
    }
    unlock_state();
    ESP_LOGI(TAG, "write_tag for spool %d no longer requested by Bambuddy", spool_id);
    if (dropped_local) set_status("Tag write cancelled");
    // Still waiting in the modal: cancelled from Bambuddy's side.
    lock_state();
    const bool shown = display_state_.tag_write_spool_id == spool_id &&
                       (display_state_.tag_write_stage == TagWriteStage::REQUESTING ||
                        display_state_.tag_write_stage == TagWriteStage::WAITING);
    unlock_state();
    if (shown) set_tag_write_stage(TagWriteStage::NONE);
    return;
  }

  const std::string ndef_hex = parse_json_string(resp, "ndef_data_hex");
  // OpenTag3D v2, for a tag with room for it (maziggy/bambuddy#3500); absent
  // from older releases.
  const std::string ndef_v2_hex = parse_json_string(resp, "ndef_v2_hex");
  const int spool_id = parse_json_int(resp, "spool_id", 0);
  if (ndef_hex.empty() || spool_id <= 0) return;
  // Counted only when usable: otherwise every v1 tag would be offered an
  // upgrade that comes back v1.
  std::vector<uint8_t> ndef_v2 = ndef_v2_from_hex(ndef_v2_hex);
  note_bambuddy_sends_v2(!ndef_v2.empty());
  const auto req = tag_write_.on_requested(spool_id, last_tag_source_ == TagSource::SCALE);
  if (req.stale) {
    ESP_LOGD(TAG, "write_tag: spool %d has a result on its way — repeat ignored", spool_id);
    return;
  }
  if (req.dropped_local)
    ESP_LOGI(TAG, "write_tag: earlier local write dropped for spool %d", spool_id);
  if (!req.to_scale) {
    // Every repeat: arm() ignores one for the write already armed or running,
    // and arms one deferred behind another write or whose result never
    // reached Bambuddy.
    arm_pending_write(spool_id, hex_to_bytes(ndef_hex), std::move(ndef_v2));
    return;
  }
  // Re-sent with every repeat, so a delivery the scale missed is made up; the
  // scale ignores repeats itself.
  lock_state();
  pending_scale_cmd_ = "write_tag";
  // ndef_v2_hex is ignored by a scale from before it: that one writes v1.
  pending_scale_cmd_payload_ = "\"spool_id\":" + std::to_string(spool_id) +
                               ",\"ndef_hex\":\"" + ndef_hex + "\"";
  if (!ndef_v2.empty())
    pending_scale_cmd_payload_ += ",\"ndef_v2_hex\":\"" + ndef_v2_hex + "\"";
  unlock_state();
  if (req.fresh) {
    set_status("Write queued for scale tag");
    set_tag_write_stage(TagWriteStage::WAITING, spool_id, "", true);
    ESP_LOGI(TAG, "write_tag: routing spool %d to the scale's reader (%zu ndef bytes)",
             spool_id, ndef_hex.size() / 2);
  }
}

void BambuddyAPIComponent::post_write_result(const HttpJob &job) {
  const int spool_id = job.i1;
  bool delivered = true;
  if (!tag_write_.result_wanted(spool_id)) {
    // Cancelled, or replaced by another spool's request. Bambuddy would take
    // a success as a request to link the tag anyway, so it is not sent.
    ESP_LOGW(TAG, "Write result for spool %d not sent: Bambuddy no longer waits for it",
             spool_id);
  } else {
    for (uint8_t attempt = 1;; attempt++) {
      int status = 0;
      // Any answer, even an error (Bambuddy returns 502 when it could not
      // link the tag), means Bambuddy has processed the result: sending it
      // again would act on it twice. Only silence is retried.
      if (api_write_tag_result(spool_id, job.s1, job.b1, job.s2, &status) || status != 0)
        break;
      if (attempt == WRITE_RESULT_ATTEMPTS) {
        delivered = false;
        ESP_LOGW(TAG, "Write result for spool %d: no answer from Bambuddy after %u attempts",
                 spool_id, (unsigned) WRITE_RESULT_ATTEMPTS);
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
  }
  tag_write_.result_sent(spool_id, delivered);
}

bool BambuddyAPIComponent::claim_pending_write(std::vector<uint8_t> *ndef,
                                               std::vector<uint8_t> *ndef_v2, int *spool_id) {
  int id = 0;
  if (!tag_write_.claim(ndef, ndef_v2, &id)) return false;
  if (spool_id != nullptr) *spool_id = id;
  set_tag_write_stage(TagWriteStage::WRITING, id);
  return true;
}

void BambuddyAPIComponent::show_tag_write_result(int spool_id, const std::string &uid,
                                                  bool success, const std::string &msg) {
  lock_state();
  auto &ds = display_state_;
  const bool shown = ds.tag_write_stage != TagWriteStage::NONE && ds.tag_write_spool_id == spool_id;
  if (success && ds.last_tag_uid == uid && ds.current_filament.spool_id == spool_id) {
    // The tag shown now carries this spool's OpenTag3D data, and the data read
    // at the scan is out of date. (A write that went to another tag placed
    // instead says nothing about the spool shown for that tag.)
    ds.current_filament.tag_format = "open_tag_3d";
    ds.tag_filament = TagFilamentInfo{};
    tag_written_scan_gen_ = ds.nfc_scan_generation;
    tag_written_spool_id_ = spool_id;
  }
  unlock_state();
  if (shown)
    set_tag_write_stage(success ? TagWriteStage::DONE : TagWriteStage::FAILED, spool_id,
                        success ? "" : msg);
}

void BambuddyAPIComponent::request_tag_write() {
  lock_state();
  const int spool_id = display_state_.current_filament.spool_id;
  unlock_state();
  if (spool_id <= 0) return;
  set_tag_write_stage(TagWriteStage::REQUESTING, spool_id);
  HttpJob job;
  job.kind = HttpJob::REQUEST_TAG_WRITE;
  job.i1 = spool_id;
  enqueue_job(job);
}

void BambuddyAPIComponent::api_request_tag_write(int spool_id) {
  const std::string body = "{\"device_id\":" + json_string(device_id_) +
                           ",\"spool_id\":" + std::to_string(spool_id) + "}";
  std::string resp;
  int status = 0;
  std::string msg;
  if (http_post("/nfc/write-tag", body, resp, &status)) {
    // write_tag comes back in the heartbeat response: fetch it now rather
    // than at the next heartbeat, up to 10 s away.
    api_heartbeat();
    last_heartbeat_ms_ = millis();
    if (tag_write_.result_wanted(spool_id)) {
      ESP_LOGI(TAG, "Tag write for spool %d queued in Bambuddy", spool_id);
      return;
    }
    // Queued, but the heartbeat didn't bring it back (it failed, or Bambuddy
    // holds another command for this device).
    msg = "Bambuddy did not send the write - try again";
  } else {
    // Bambuddy's reasons, by status (its error text isn't kept on failure).
    switch (status) {
      case 0:   msg = "Bambuddy did not answer"; break;
      case 404: msg = "Spool not found in Bambuddy"; break;
      case 409: msg = "This spool is linked to its Bambu tag through the AMS"; break;
      case 503: msg = "Spoolman is unavailable"; break;
      default:  msg = "Bambuddy refused the write (HTTP " + std::to_string(status) + ")"; break;
    }
  }
  ESP_LOGW(TAG, "Tag write for spool %d not started: %s", spool_id, msg.c_str());
  show_tag_write_result(spool_id, "", false, msg);
}

void BambuddyAPIComponent::cancel_tag_write() {
  lock_state();
  const auto &ds = display_state_;
  const int spool_id = ds.tag_write_spool_id;
  const bool waiting = ds.tag_write_stage == TagWriteStage::WAITING && spool_id > 0;
  const bool on_scale = ds.tag_write_on_scale;
  unlock_state();
  if (!waiting) return;
  // Ended as a failed write, the way every write ends: Bambuddy clears its
  // command and shows the reason, and the scale is cancelled with it.
  if (on_scale) {
    end_scale_write(spool_id, "Cancelled on the console");
  } else {
    // Claimed first, so a write the NFC task has just started runs to the end.
    if (!tag_write_.claim()) return;
    on_write_tag_result(WRITE_NO_TAG_UID, false, "Cancelled on the console");
  }
  set_tag_write_stage(TagWriteStage::NONE);
}

void BambuddyAPIComponent::end_scale_write(int spool_id, const char *msg) {
  lock_state();
  if (pending_scale_cmd_ == "write_tag") {  // not handed to the scale yet
    pending_scale_cmd_.clear();
    pending_scale_cmd_payload_.clear();
  }
  unlock_state();
  tag_write_.result_ready(spool_id);
  HttpJob job;
  job.kind = HttpJob::WRITE_RESULT;
  job.i1 = spool_id;
  job.s1 = WRITE_NO_TAG_UID;
  job.b1 = false;
  job.s2 = msg;
  enqueue_job(job);
}

void BambuddyAPIComponent::unlink_and_erase_current_tag() {
  // Unlinked either way; erased only if the tag is still on this reader.
  std::string uid;
  if (current_tag_erasable()) {
    lock_state();
    uid = display_state_.last_tag_uid;
    unlock_state();
  } else {
    ESP_LOGW(TAG, "Unlink + Erase: tag no longer on the reader, unlinking only");
  }
  unlink_current_tag(uid);
}

void BambuddyAPIComponent::on_tag_erased(const std::string &uid, bool success,
                                         const std::string &msg) {
  ESP_LOGI(TAG, "Tag erase: uid=%s success=%d msg=%s", uid.c_str(), success, msg.c_str());
  set_tag_erase_stage(success ? TagWriteStage::DONE : TagWriteStage::FAILED, msg);
  set_status(success ? "Tag erased" : "Tag not erased: " + msg);
}

// ---------------------------------------------------------------------------
// Tare
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::request_tare() {
  if (scale_source_ == ScaleSource::LOCAL) {
    if (!local_live()) {
      set_status("No scale connected");
      ESP_LOGW(TAG, "Tare ignored: load-cell sensor not delivering readings");
      return;
    }
    local_tare();
    return;
  }
  // Remote scale connected — deliver tare via its next heartbeat response.
  if (scale_source_ == ScaleSource::REMOTE && scale_live()) {
    lock_state();
    pending_scale_cmd_    = "tare";
    pending_scale_cmd_ms_ = millis();
    unlock_state();
    set_status("Hold still...");
    return;
  }
  // No scale: post nothing — a tare of whatever happens to be in
  // display_state_ would be stored by Bambuddy as the real zero point.
  set_status("No scale connected");
  ESP_LOGW(TAG, "Tare ignored: no scale connected");
}

void BambuddyAPIComponent::local_tare() {
  if (scale_source_ != ScaleSource::LOCAL) return;
  if (!local_have_value_) {
    set_status("Scale not ready, try again");
    ESP_LOGW(TAG, "Tare ignored: no reading from the load-cell sensor yet");
    report_capture_error(CAPTURE_ERROR_NOT_SETTLED);
    return;
  }
  start_local_capture(LocalCapture::TARE, 0.0f);
}

void BambuddyAPIComponent::start_local_capture(LocalCapture kind, float reference_weight_g) {
  lock_state();
  local_capture_ms_  = millis();
  local_capture_ref_ = reference_weight_g;
  unlock_state();
  local_capture_.store(kind);
  set_status("Hold still...");
}

void BambuddyAPIComponent::run_local_capture() {
  const LocalCapture kind = local_capture_.load();
  if (kind == LocalCapture::NONE) return;
  lock_state();
  const uint32_t started = local_capture_ms_;
  const float reference  = local_capture_ref_;
  unlock_state();
  const uint32_t age = millis() - started;
  // Clear the request only if it's still the one loaded above. Another task
  // can start a new one meanwhile, and a plain store would discard it.
  LocalCapture expected = kind;
  if (age >= LOCAL_CAPTURE_TIMEOUT_MS) {
    if (!local_capture_.compare_exchange_strong(expected, LocalCapture::NONE)) return;
    set_status("Scale not settling, try again");
    report_capture_error(CAPTURE_ERROR_NOT_SETTLED);
    ESP_LOGW(TAG, "%s cancelled: reading did not settle within %lu ms",
             kind == LocalCapture::TARE ? "Tare" : "Calibrate",
             (unsigned long) LOCAL_CAPTURE_TIMEOUT_MS);
    return;
  }
  const uint32_t min_wait = std::max(LOCAL_CAPTURE_MIN_WAIT_MS, local_stable_after_ms_);
  if (age < min_wait || !local_stable_ || !local_live()) return;
  if (!local_capture_.compare_exchange_strong(expected, LocalCapture::NONE)) return;
  if (kind == LocalCapture::TARE) {
    apply_local_tare();
  } else {
    apply_local_calibration(reference);
  }
}

void BambuddyAPIComponent::apply_local_tare() {
  lock_state();
  // Hold off the heartbeat's calibration sync from before the value changes.
  cal_report_jobs_++;
  tare_offset_ = local_gross_;
  unlock_state();
  save_calibration_nvs();
  post_capture_result(true, CAPTURE_ERROR_NONE);
  // Show the zeroed reading at once (and, on a satellite, force a push of it).
  republish_local_reading();
  if (!satellite()) {
    set_status("Tare applied");
    HttpJob job;
    job.kind = HttpJob::UPDATE_TARE;
    job.f1   = tare_offset_;
    enqueue_cal_report_job(job);
  }
  cal_report_jobs_--;
}

void BambuddyAPIComponent::report_capture_error(int error) {
  post_capture_result(false, error);
}

void BambuddyAPIComponent::post_capture_result(bool done, int error) {
  if (!satellite()) return;
  uint32_t seq = ++capture_seq_;
  if (seq == 0) seq = ++capture_seq_;  // 0 means "none"
  uint32_t now = millis();
  for (auto &wp : console_workers_) {
    ConsoleWorker *w = wp.get();
    xSemaphoreTake(w->lock, portMAX_DELAY);
    // A newer result replaces one the console hasn't received yet.
    w->capture_done = done;
    w->capture_error = error;
    w->capture_seq = seq;
    w->capture_ms = now;
    xSemaphoreGive(w->lock);
  }
  weight_push_dirty_ = true;
}

void BambuddyAPIComponent::enqueue_cal_report_job(const HttpJob &job) {
  cal_report_jobs_++;
  if (!enqueue_job(job)) {
    // Dropped, so the backend stays stale: re-send rather than sync from it.
    cal_report_jobs_--;
    cal_unsynced_ = true;
  }
}

void BambuddyAPIComponent::enqueue_factor_report(float factor) {
  if (factor <= 0.0f) return;
  // Bambuddy's set-factor endpoint computes known / (raw - tare) and only takes
  // integer raw readings, so report a synthetic pair that reproduces the factor.
  // 10000 / factor (>= 10000 units for a sensor with at least one unit per gram)
  // keeps the rounding error below 1e-4, well inside the heartbeat sync's
  // threshold, so the echo can't ping-pong.
  HttpJob job;
  job.kind = HttpJob::UPDATE_CALIBRATION;
  job.f1   = 10000.0f;
  job.f2   = 10000.0f / factor;
  enqueue_cal_report_job(job);
}

// ---------------------------------------------------------------------------
// API methods — mirror the SpoolBuddy Python daemon's endpoint structure
// ---------------------------------------------------------------------------

bool BambuddyAPIComponent::api_register_device() {
  std::string hostname = hostname_.empty() ? "SpoolBuddy-ESP" : hostname_;
  std::string ip = get_ip_address();

  std::ostringstream js;
  js << "{"
     << "\"device_id\":" << json_string(device_id_) << ","
     << "\"hostname\":" << json_string(hostname) << ","
     << "\"ip_address\":" << json_string(ip) << ","
     << "\"firmware_version\":" << json_string(FIRMWARE_VERSION) << ","
     // has_scale=true while the weight source delivers readings (local
     // sensor live, or remote scale pushed within its timeout).  Goes false
     // when the scale disconnects so the backend reflects reality.
     << "\"has_nfc\":" << bool_str(nfc_ != nullptr) << ","
     << "\"has_scale\":" << bool_str(scale_source_ == ScaleSource::LOCAL ||
                                       scale_connected()) << ","
     // tare_offset is an integer in the backend schema — see api_update_tare().
     << "\"tare_offset\":" << (int)lroundf(tare_offset_) << ","
     << "\"calibration_factor\":" << calibration_factor_ << ","
     << "\"nfc_reader_type\":" << json_string(nfc_ != nullptr ? "PN532" : "") << ","
     << "\"nfc_connection\":" << json_string(nfc_ != nullptr ? nfc_->connection_type() : "") << ","
     << "\"backend_url\":" << json_string(backend_url_) << ","
     << "\"has_backlight\":" << bool_str(backlight_ != nullptr)
     << "}";

  std::string resp;
  if (!http_post("/devices/register", js.str(), resp)) return false;

  // bambuddy#3756: Bambuddy matches AMS loads when it offers "pending_load".
  backend_pending_load_ = json_list_has(resp, "features", "pending_load");
  ESP_LOGI(TAG, "Slot matching for scan + load: %s",
           backend_pending_load_ ? "Bambuddy's pending load" : "local");

  // Parse server-side calibration if provided
  float cal = parse_json_float(resp, "calibration_factor", calibration_factor_);
  float tare = parse_json_float(resp, "tare_offset", tare_offset_);
  if (scale_source_ == ScaleSource::LOCAL && !local_cal_in_nvs_) {
    // NVS was empty, so the local values are only defaults. Restore the
    // backend's copy instead of overwriting the only calibration left.
    lock_state();
    if (cal > 0.0f) calibration_factor_ = cal;
    tare_offset_ = tare;
    display_state_.calibration_factor = calibration_factor_;
    unlock_state();
    save_calibration_nvs();
    republish_local_reading();
    ESP_LOGI(TAG, "No stored calibration, restored from backend: tare=%.2f factor=%.6f",
             tare_offset_, calibration_factor_);
  } else if (scale_source_ == ScaleSource::LOCAL) {
    // The load cell is ours and its tare/factor come from NVS, which may hold
    // a calibration made while the backend was unreachable. Bring the backend
    // in line instead of adopting its (possibly stale) copy — otherwise the
    // next heartbeat's calibration sync would revert the local values. Same
    // thresholds as that sync, so rounding alone never triggers a POST.
    if (fabsf(tare - tare_offset_) > 0.5f) {
      HttpJob tj;
      tj.kind = HttpJob::UPDATE_TARE;
      tj.f1   = tare_offset_;
      enqueue_cal_report_job(tj);
    }
    if (calibration_factor_ > 0.0f &&
        fabsf(cal - calibration_factor_) > calibration_factor_ * 1e-3f) {
      enqueue_factor_report(calibration_factor_);
    }
  } else if (cal != calibration_factor_ || tare != tare_offset_) {
    calibration_factor_ = cal;
    tare_offset_ = tare;
    lock_state();
    display_state_.calibration_factor = cal;
    unlock_state();
    ESP_LOGI(TAG, "Calibration from backend: tare=%.2f factor=%.6f", tare, cal);
  }

  // ssh_public_key is ignored: ESPHome can't accept SSH, and the Pi daemon
  // doesn't report deploying it either.
  return true;
}

void BambuddyAPIComponent::api_heartbeat() {
  // Read the few state fields needed for the request body under a brief lock.
  lock_state();
  int uptime = display_state_.uptime_s;
  std::string ip = display_state_.ip_address;
  bool nfc_ok = display_state_.nfc_ok;
  // scale_ok: true while the weight source delivers readings (local sensor
  // live, or remote scale pushed within its liveness window).
  bool scale_ok = scale_connected();
  unlock_state();

  // Note: the backend's HeartbeatRequest schema has no tare/calibration
  // fields — tare sync goes through POST /calibration/set-tare instead
  // (api_update_tare), which also advances last_calibrated_at.
  std::ostringstream js;
  js << "{"
     << "\"nfc_ok\":" << bool_str(nfc_ != nullptr && nfc_ok) << ","
     << "\"scale_ok\":" << bool_str(scale_ok) << ","
     << "\"uptime_s\":" << uptime << ","
     << "\"ip_address\":" << json_string(ip) << ","
     << "\"firmware_version\":" << json_string(FIRMWARE_VERSION) << ","
     << "\"nfc_reader_type\":" << json_string(nfc_ != nullptr ? "PN532" : "") << ","
     << "\"nfc_connection\":" << json_string(nfc_ != nullptr ? nfc_->connection_type() : "") << ","
     << "\"backend_url\":" << json_string(backend_url_)
     << "}";

  std::string resp;
  bool ok = http_post("/devices/" + device_id_ + "/heartbeat", js.str(), resp);
  if (!ok) {
    heartbeat_fail_count_++;
    if (heartbeat_fail_count_ < heartbeat_fail_threshold_) {
      ESP_LOGD(TAG, "Heartbeat failed (%u/%u consecutive) — not yet marking backend down",
               heartbeat_fail_count_, heartbeat_fail_threshold_);
      return;
    }
    lock_state();
    display_state_.backend_state = BackendState::ERROR;
    display_state_.status_message = "Lost connection to Bambuddy";
    unlock_state();
    return;
  }

  heartbeat_fail_count_ = 0;
  {
    // A Bambuddy update or downgrade while the console runs.
    bool offered = json_list_has(resp, "features", "pending_load");
    if (offered != backend_pending_load_) {
      backend_pending_load_ = offered;
      ESP_LOGI(TAG, "Slot matching for scan + load: %s",
               offered ? "Bambuddy's pending load" : "local");
    }
  }
  lock_state();
  display_state_.backend_state = BackendState::REGISTERED;
  // nfc_ok is deliberately not touched here: it belongs to the NFC component,
  // which sets it from the actual PN532 state (init result, link recovery).
  // Forcing it from "a reader is configured" would report a configured but
  // disconnected or failed reader as healthy. With no reader configured
  // nothing ever sets it, so it stays false.
  // Do NOT force scale_ok here — it is kept in sync with the weight
  // source's liveness by the maintenance block in http_task_loop().
  unlock_state();

  // Process pending_command
  std::string cmd = parse_json_string(resp, "pending_command");
  on_bambuddy_write_command(cmd, resp);
  if (!cmd.empty()) {
    ESP_LOGD(TAG, "Heartbeat received command: '%s'", cmd.c_str());
    handle_command(cmd, resp, resp);
  } else {
    ESP_LOGD(TAG, "Heartbeat OK — no pending command");
  }

  // Parse printer list if the heartbeat response includes one.
  {
    std::vector<PrinterInfo> hb_printers;
    parse_printer_list(resp, hb_printers);
    if (!hb_printers.empty()) {
      lock_state();
      display_state_.printers = hb_printers;
      if (display_state_.selected_printer_idx >=
          (int)display_state_.printers.size())
        display_state_.selected_printer_idx = 0;
      display_state_.selected_printer_id =
          display_state_.printers[display_state_.selected_printer_idx].id;
      unlock_state();
      ESP_LOGD(TAG, "Heartbeat contained %d printer(s)",
               (int)hb_printers.size());
    }
  }

  // ---- Calibration sync: backend → console (→ remote scale) ----
  // Skip when this same response delivered a tare/calibrate command (its
  // tare/calibration fields predate the command's effect — the Python daemon
  // does the same), while a remote tare ack is still in flight, and while a
  // local tare/calibration has not reached the backend yet, so stale backend
  // values never revert a fresh tare.
  lock_state();
  // A tare/calibrate handed to the scale hasn't reported back yet: the backend's
  // values are about to be replaced, so don't push them to the scale.
  bool tare_in_flight = (tare_ack_pending_ || calibrate_ack_pending_) &&
                        millis() - scale_cmd_delivered_ms_ < PENDING_SCALE_CMD_TTL_MS;
  unlock_state();
  if (cal_unsynced_ && cal_report_jobs_.load() == 0) {
    // An earlier local tare/calibration POST failed; the backend is reachable
    // again (this heartbeat worked), so send the local values once more.
    cal_unsynced_ = false;
    ESP_LOGI(TAG, "Re-sending local calibration to backend");
    HttpJob tj;
    tj.kind = HttpJob::UPDATE_TARE;
    tj.f1   = tare_offset_;
    enqueue_cal_report_job(tj);
    enqueue_factor_report(calibration_factor_);
  }
  if (cmd != "tare" && cmd != "calibrate_with_weight" && !tare_in_flight &&
      !cal_unsynced_ && cal_report_jobs_.load() == 0) {
    float cal  = parse_json_float(resp, "calibration_factor", calibration_factor_);
    float tare = parse_json_float(resp, "tare_offset",        tare_offset_);
    lock_state();
    // Thresholds absorb the backend's integer tare rounding and the
    // set-factor quantisation, so values settled via the scale-report path
    // don't ping-pong between the scale and backend copies.
    bool tare_changed = fabsf(tare - tare_offset_) > 0.5f;
    bool cal_changed  = cal > 0.0f &&
                        fabsf(cal - calibration_factor_) >
                            calibration_factor_ * 1e-3f;
    // Re-check under the lock: a tare or calibration may have started since the
    // check above, and these values predate it.
    bool apply = (tare_changed || cal_changed) && cal_report_jobs_.load() == 0;
    if (apply) {
      if (cal > 0.0f) calibration_factor_ = cal;
      tare_offset_ = tare;
      display_state_.calibration_factor = calibration_factor_;
    }
    unlock_state();
    if (apply) {
      ESP_LOGI(TAG, "Calibration from backend: tare=%.2f factor=%.6f",
               tare_offset_, calibration_factor_);
      if (scale_source_ == ScaleSource::LOCAL) {
        // Our own load cell: persist and show the recalibrated weight.
        save_calibration_nvs();
        republish_local_reading();
      } else if (scale_source_ == ScaleSource::REMOTE && scale_live()) {
        // The remote scale applies tare/factor itself — forward the new
        // values via its next heartbeat response so they take effect on the
        // actual readings and persist in the scale's NVS.
        char pl[64];
        snprintf(pl, sizeof(pl), "\"tare\":%.2f,\"factor\":%.6f",
                 tare_offset_, calibration_factor_);
        lock_state();
        pending_scale_cmd_         = "set_calibration";
        pending_scale_cmd_payload_ = pl;
        pending_scale_cmd_ms_      = millis();
        unlock_state();
        ESP_LOGI(TAG, "Forwarding calibration to scale via heartbeat response");
      }
    }
  }
}

// ---------------------------------------------------------------------------
// activate_spool — unified "spool ready for quick weight" state transition.
// Sets all DisplayState fields that the NFC and AMS-removal paths share:
//   spool_selected, nfc_state=PRESENT, TTL timer, assign state, status message.
// Does NOT increment nfc_scan_generation — callers own that so the timing
// is correct (NFC: on_tag_scanned fires immediately; AMS: after detection).
// ---------------------------------------------------------------------------
void BambuddyAPIComponent::activate_spool(FilamentInfo fi,
                                           const std::string &source_uid,
                                           TagSource source) {
  int spool_id = fi.spool_id;
  uint32_t expiry = spool_id > 0 ? millis() + ASSIGN_TTL_MS : 0;
  lock_state();
  last_tag_source_ = source;
  display_state_.current_filament       = fi;
  display_state_.spool_selected         = true;
  display_state_.tag_resolving          = false;
  display_state_.nfc_state              = NFCTagState::PRESENT;
  display_state_.last_tag_uid           = source_uid;
  display_state_.propose_archive        = false;
  display_state_.assign_success         = false;
  display_state_.assign_slot_desc.clear();
  display_state_.status_message = !fi.spool_name.empty() ? "Spool: " + fi.spool_name
                                : !fi.material_type.empty() ? "Spool: " + fi.material_type
                                : "Spool ready";
  pending_assign_spool_id_              = spool_id;
  pending_assign_expiry_ms_             = expiry;
  display_state_.spool_assign_expiry_ms = expiry;
  pending_assign_gen_++;
  clear_assign_note_locked();
  assign_clear_ms_ = 0;
  if (spool_id > 0) {
    ESP_LOGD(TAG, "activate_spool: spool %d uid='%s' src=%d TTL=%lus",
             spool_id, source_uid.c_str(), (int)source, ASSIGN_TTL_MS / 1000);
  }
  unlock_state();
  if (spool_id > 0)
    api_get_spool(spool_id);
}

bool BambuddyAPIComponent::api_tag_scanned(const std::string &uid,
                                            const std::string &tray_uuid,
                                            int sak,
                                            const std::string &tag_type,
                                            const TagRawData &raw) {
  ESP_LOGD(TAG, "api_tag_scanned: POST uid=%s tray_uuid=%s sak=0x%02X type=%s",
           uid.c_str(), tray_uuid.c_str(), sak, tag_type.c_str());
  std::ostringstream js;
  js << "{"
     << "\"device_id\":" << json_string(device_id_) << ","
     << "\"tag_uid\":" << json_string(uid) << ","
     << "\"tray_uuid\":" << json_string(tray_uuid) << ","
     << "\"sak\":" << sak << ","
     << "\"tag_type\":" << json_string(tag_type);
  // The tag's bytes, for Bambuddy to decode into its Quick Add prefill
  // (bambuddy#2685, #3657).  A backend that doesn't know these keys ignores them.
  const std::string base = js.str();
  const bool has_raw = !raw.ndef_hex.empty() || !raw.raw_blocks.empty();
  std::string body = base;
  if (!raw.ndef_hex.empty()) body += ",\"ndef_hex\":" + json_string(raw.ndef_hex);
  if (!raw.raw_blocks.empty()) body += ",\"raw_blocks\":" + raw.raw_blocks;
  body += "}";
  std::string resp;
  int status = 0;
  bool ok = http_post("/nfc/tag-scanned", body, resp, &status);
  if (!ok && has_raw && status >= 400 && status < 500) {
    // The backend refused the tag bytes (a validator this firmware doesn't
    // match): the scan itself must still go through, so the spool is found.
    ESP_LOGW(TAG, "tag-scanned refused with tag data (HTTP %d) - sending without it", status);
    resp.clear();
    ok = http_post("/nfc/tag-scanned", base + "}", resp);
  }

  // Parse filament info from response (into locals, then publish under lock)
  if (ok) {
    lock_state();
    retry_raw_ = TagRawData{};  // delivered: no retry needs it
    unlock_state();
    FilamentInfo fi;
    fi.tray_uuid     = tray_uuid;
    fi.tag_type      = tag_type;
    fi.sak           = sak;
    fi.material_type = parse_json_string(resp, "material_type");
    fi.color_hex     = parse_json_string(resp, "color_hex");
    fi.spool_name    = parse_json_string(resp, "spool_name");
    fi.spool_id      = parse_json_int(resp, "spool_id", 0);
    fi.min_temp      = parse_json_float(resp, "min_temp", 0.0f);
    fi.max_temp      = parse_json_float(resp, "max_temp", 0.0f);
    // A tag "belongs to a spool" when the backend resolves material or a
    // spool_id.  Such spools become the sticky selection shown on the NFC page.
    bool is_spool = !fi.material_type.empty() || fi.spool_id > 0;
    // Preserve tag_format: set by on_tag_scanned() from the NDEF read, or by a
    // write that finished since.  Reading it here under the lock gives us the
    // most up-to-date value.
    lock_state();
    fi.tag_format = display_state_.current_filament.tag_format;
    std::string scan_uid = display_state_.last_tag_uid;  // set by on_tag_scanned()
    unlock_state();

    ESP_LOGI(TAG, "Tag-scanned response: spool_id=%d material='%s' "
             "color=#%s name='%s' temp=%.0f-%.0f",
             fi.spool_id,
             fi.material_type.empty() ? "-" : fi.material_type.c_str(),
             fi.color_hex.empty()     ? "??????" : fi.color_hex.c_str(),
             fi.spool_name.empty()    ? "-" : fi.spool_name.c_str(),
             fi.min_temp, fi.max_temp);

    if (is_spool) {
      // activate_spool() sets all quick-weight state and calls api_get_spool().
      // last_tag_source_ is already LOCAL or SCALE from on_tag_scanned().
      activate_spool(fi, scan_uid, last_tag_source_);
    } else {
      // Unlinked tag: clear resolving flag and store minimal tag info for the
      // unlinked panel, but do not arm the auto-assign TTL.
      // What Bambuddy decoded from the tag's bytes is merged over the local
      // decode for the panel and "Add to Inventory": it is mapped onto
      // Bambuddy's catalogue (colour names, slicer profile, spool weight) and
      // covers formats this firmware can't read (OpenSpool, FilaMan).  Fields
      // it leaves empty keep the local value.  Without it (older backend,
      // nothing decoded) the local decode stays.
      TagFilamentInfo decoded = parse_backend_tag_data(resp);
      lock_state();
      display_state_.tag_resolving    = false;
      display_state_.current_filament = fi;
      if (decoded.valid && display_state_.last_tag_uid == uid) {  // still the same tag
        merge_tag_filament(decoded, display_state_.tag_filament);
        display_state_.tag_filament = decoded;
      }
      unlock_state();
      if (decoded.valid)
        ESP_LOGI(TAG, "Tag data from Bambuddy (%s): %s %s / %s", decoded.format.c_str(),
                 decoded.brand.c_str(), decoded.material.c_str(), decoded.color_name.c_str());
    }
  } else {
    ESP_LOGW(TAG, "tag-scanned POST failed");
    lock_state();
    bool backend_up = (display_state_.backend_state == BackendState::REGISTERED);
    unlock_state();
    if (!backend_up && !retry_uid_.empty()) {
      // Backend not reachable yet (e.g. WiFi just reconnecting after sleep).
      // Keep tag_resolving=true so the UI stays on "Identifying..." and schedule
      // a retry for when the backend registers.
      pending_tag_retry_    = true;
      retry_started_ms_     = millis();
      ESP_LOGI(TAG, "tag-scanned: backend not up — will retry (uid=%s)", retry_uid_.c_str());
    } else {
      lock_state();
      display_state_.tag_resolving = false;  // backend up but call failed — show unlinked panel
      unlock_state();
      pending_tag_retry_ = false;
    }
  }
  return ok;
}

bool BambuddyAPIComponent::api_get_inventory_mode() {
  std::string resp;
  if (!http_get_api("/spoolman/status", resp)) {
    ESP_LOGW(TAG, "GET /api/v1/spoolman/status failed");
    return false;
  }
  // "connected" is deliberately ignored: with Spoolman down Bambuddy is still
  // in Spoolman mode (its inventory routes just answer 503).
  const bool spoolman = parse_json_bool(resp, "enabled", false) &&
                        !parse_json_string(resp, "url").empty();
  const bool changed = (spoolman_inventory_.exchange(spoolman) != spoolman);
  if (changed || !inventory_mode_known_)
    ESP_LOGI(TAG, "Inventory backend: %s", spoolman ? "Spoolman" : "Bambuddy internal");
  if (!changed) return true;

  // Anything cached so far belongs to the other backend.
  std::string printer_id;
  lock_state();
  cached_assignments_.clear();
  apply_cached_assignments_locked();
  display_state_.recent_spools.clear();
  display_state_.recent_spools_generation++;
  printer_id = display_state_.selected_printer_id;
  unlock_state();
  if (!printer_id.empty()) api_get_assignments(printer_id);
  return true;
}

bool BambuddyAPIComponent::api_fetch_spool(int spool_id, std::string &resp, int *status,
                                           bool quiet) {
  const std::string path =
      std::string(spoolman_inventory_ ? "/spoolman/inventory/spools/" : "/inventory/spools/") +
      std::to_string(spool_id);
  if (http_request(HTTP_METHOD_GET, backend_url_for("/api/v1", path), "", resp, 5000, true,
                   quiet, status))
    return true;
  if (!quiet) ESP_LOGW(TAG, "GET %s failed", path.c_str());
  return false;
}

void BambuddyAPIComponent::api_get_spool(int spool_id, bool check_empty) {
  std::string resp;
  if (!api_fetch_spool(spool_id, resp)) return;

  std::string material   = parse_json_string(resp, "material");
  std::string subtype    = parse_json_string(resp, "subtype");
  std::string color_name = parse_json_string(resp, "color_name");
  std::string rgba       = parse_json_string(resp, "rgba");
  std::string brand      = parse_json_string(resp, "brand");
  std::string slicer     = parse_json_string(resp, "slicer_filament_name");
  float label_w   = parse_json_float(resp, "label_weight", 0.0f);
  float used_w    = parse_json_float(resp, "weight_used", 0.0f);
  float core_w    = parse_json_float(resp, "core_weight", 0.0f);
  float tmin      = parse_json_float(resp, "nozzle_temp_min", 0.0f);
  float tmax      = parse_json_float(resp, "nozzle_temp_max", 0.0f);
  std::string storage_loc = parse_json_string(resp, "storage_location");
  const int location_id   = parse_json_int(resp, "location_id", 0);

  lock_state();
  // The name as in the list of locations: a spool has only the last part of it
  // when its location is inside another one.
  for (const auto &loc : display_state_.storage_locations)
    if (loc.id == location_id) storage_loc = loc.name;
  // Only merge into the still-selected spool (guard against a race where the
  // user dismissed or scanned another tag while this GET was in flight).
  if (display_state_.spool_selected &&
      display_state_.current_filament.spool_id == spool_id) {
    auto &fi = display_state_.current_filament;
    if (!material.empty())   fi.material_type = material;
    fi.subtype    = subtype;
    fi.color_name = color_name;
    fi.brand      = brand;
    fi.location_id = location_id;
    fi.storage_location = storage_loc;
    if (rgba.size() >= 6)    fi.color_hex = rgba.substr(0, 6);
    if (label_w > 0)         fi.label_weight_g = label_w;
    fi.weight_used_g = used_w;
    if (core_w >= 0)         fi.core_weight_g  = core_w;
    if (tmin > 0)            fi.min_temp = tmin;
    if (tmax > 0)            fi.max_temp = tmax;
    if (fi.spool_name.empty() && !slicer.empty()) fi.spool_name = slicer;
    if (check_empty && label_w > 0 && used_w >= label_w) {
      display_state_.propose_archive = true;
    }
  }
  unlock_state();

  ESP_LOGI(TAG, "Spool %d: %s %s '%s' brand=%s rgba=%s %.0f/%.0f g",
           spool_id, material.c_str(), subtype.c_str(), color_name.c_str(),
           brand.c_str(), rgba.c_str(), used_w, label_w);
}

void BambuddyAPIComponent::api_lookup_spool(int spool_id) {
  // Skip an ID the user has already typed past.
  lock_state();
  const bool current = display_state_.spool_lookup.spool_id == spool_id;
  unlock_state();
  if (!current) return;

  std::string resp;
  int status = 0;
  SpoolLookup r;
  r.spool_id = spool_id;
  if (api_fetch_spool(spool_id, resp, &status, true)) {
    r.state      = SpoolLookup::FOUND;
    r.material   = parse_json_string(resp, "material");
    r.subtype    = parse_json_string(resp, "subtype");
    r.brand      = parse_json_string(resp, "brand");
    r.color_name = parse_json_string(resp, "color_name");
    const std::string rgba = parse_json_string(resp, "rgba");
    if (rgba.size() >= 6) r.color_hex = rgba.substr(0, 6);
  } else {
    r.state = status == 404 ? SpoolLookup::NOT_FOUND : SpoolLookup::FAILED;
  }
  lock_state();
  if (display_state_.spool_lookup.spool_id == spool_id) display_state_.spool_lookup = r;
  unlock_state();
}

bool BambuddyAPIComponent::api_tag_removed(const std::string &uid) {
  std::ostringstream js;
  js << "{"
     << "\"device_id\":" << json_string(device_id_) << ","
     << "\"tag_uid\":" << json_string(uid)
     << "}";
  std::string resp;
  return http_post("/nfc/tag-removed", js.str(), resp);
}

bool BambuddyAPIComponent::api_scale_reading(float grams, bool stable,
                                              int raw_adc) {
  std::ostringstream js;
  js << std::fixed << std::setprecision(1);
  js << "{"
     << "\"device_id\":" << json_string(device_id_) << ","
     << "\"weight_grams\":" << grams << ","
     << "\"stable\":" << bool_str(stable) << ","
     << "\"raw_adc\":" << raw_adc
     << "}";
  std::string resp;
  return http_post("/scale/reading", js.str(), resp);
}

bool BambuddyAPIComponent::api_update_tare(float tare_offset) {
  // The backend's SetTareRequest declares tare_offset as an INTEGER (the
  // Python daemon reports a raw ADC count) — a fractional float fails
  // Pydantic validation with a 422, so round to the nearest integer.
  // This POST also advances last_calibrated_at on the backend, which the
  // Bambuddy UI polls to confirm a tare command completed (15 s timeout).
  std::ostringstream js;
  js << "{\"tare_offset\":" << (int)lroundf(tare_offset) << "}";
  std::string resp;
  return http_post("/devices/" + device_id_ + "/calibration/set-tare", js.str(), resp);
}

bool BambuddyAPIComponent::api_report_calibration_point(float reference_weight_g,
                                                         float measured_weight_g) {
  // The backend's only calibration endpoint is POST /calibration/set-factor,
  // which computes factor = known_weight_grams / (raw_adc - tare) from
  // integer raw readings.  measured_weight_g is our tare-adjusted net raw
  // reading, so raw_adc = tare + measured reproduces the right delta.
  std::ostringstream js;
  js << std::fixed << std::setprecision(2);
  js << "{"
     << "\"known_weight_grams\":" << reference_weight_g << ","
     << "\"raw_adc\":" << (int)lroundf(tare_offset_ + measured_weight_g) << ","
     << "\"tare_raw_adc\":" << (int)lroundf(tare_offset_)
     << "}";
  std::string resp;
  bool ok = http_post("/devices/" + device_id_ + "/calibration/set-factor",
                      js.str(), resp);
  if (!ok) {
    set_status("Calibration update failed");
    ESP_LOGW(TAG, "api_report_calibration_point: POST failed");
    return false;
  }

  if (scale_source_ == ScaleSource::LOCAL) {
    // Our own load cell already holds the exact factor (in NVS); the backend's
    // echo is quantised by its integer raw_adc / tare fields — don't adopt it.
    ESP_LOGI(TAG, "Calibration reported to backend: factor=%.6f", calibration_factor_);
    return true;
  }

  // Parse the updated calibration params the backend computed and echo back.
  float new_factor = parse_json_float(resp, "calibration_factor", calibration_factor_);
  float new_tare   = parse_json_float(resp, "tare_offset",        tare_offset_);
  calibration_factor_ = new_factor;
  tare_offset_        = new_tare;
  lock_state();
  display_state_.calibration_factor = new_factor;
  unlock_state();
  char msg[64];
  snprintf(msg, sizeof(msg), "Calibration applied (factor %.4f)", new_factor);
  set_status(msg);
  ESP_LOGI(TAG, "Calibration applied: ref=%.2f g measured=%.2f g → factor=%.6f tare=%.2f",
           reference_weight_g, measured_weight_g, new_factor, new_tare);
  return true;
}

void BambuddyAPIComponent::request_calibration(float reference_weight_g) {
  if (reference_weight_g <= 0.0f) {
    ESP_LOGW(TAG, "request_calibration: reference_weight_g must be > 0");
    return;
  }

  if (scale_source_ == ScaleSource::LOCAL) {
    if (!local_live()) {
      set_status("No scale connected");
      ESP_LOGW(TAG, "Calibrate ignored: load-cell sensor not delivering readings");
      return;
    }
    local_calibrate(reference_weight_g);
    return;
  }

  // Remote scale connected — deliver calibrate cmd via its next heartbeat response.
  if (scale_source_ == ScaleSource::REMOTE && scale_live()) {
    lock_state();
    pending_scale_cmd_       = "calibrate";
    pending_scale_cmd_value_ = reference_weight_g;
    pending_scale_cmd_ms_    = millis();
    unlock_state();
    set_status("Hold still...");
    ESP_LOGI(TAG, "request_calibration (push): ref=%.1f g queued for scale", reference_weight_g);
    return;
  }

  // No scale: post nothing — a measurement of whatever happens to be in
  // display_state_ would make Bambuddy compute and store a garbage factor.
  set_status("No scale connected");
  ESP_LOGW(TAG, "Calibrate ignored: no scale connected");
}

bool BambuddyAPIComponent::local_calibrate(float reference_weight_g) {
  if (scale_source_ != ScaleSource::LOCAL || !local_have_value_) {
    set_status("Scale not ready, try again");
    ESP_LOGW(TAG, "Calibrate ignored: no reading from the load-cell sensor yet");
    report_capture_error(CAPTURE_ERROR_NOT_SETTLED);
    return false;
  }
  start_local_capture(LocalCapture::CALIBRATE, reference_weight_g);
  return true;
}

void BambuddyAPIComponent::apply_local_calibration(float reference_weight_g) {
  lock_state();
  float raw_net = local_gross_ - tare_offset_;
  unlock_state();
  // A net this small is drift or noise on an empty pad, and dividing by it
  // would save a wildly wrong factor. Units match stable_band on any sensor.
  if (raw_net < CALIBRATE_MIN_NET_BANDS * local_stable_band_) {
    set_status("Place the reference weight first");
    ESP_LOGW(TAG, "Calibrate ignored: reading too close to tare (net %.2f)", raw_net);
    report_capture_error(CAPTURE_ERROR_NO_LOAD);
    return;
  }
  lock_state();
  // Hold off the heartbeat's calibration sync from before the value changes.
  cal_report_jobs_++;
  calibration_factor_ = reference_weight_g / raw_net;
  display_state_.calibration_factor = calibration_factor_;
  unlock_state();
  save_calibration_nvs();
  ESP_LOGI(TAG, "Calibrated: ref=%.1f g net=%.2f → factor=%.6f",
           reference_weight_g, raw_net, calibration_factor_);
  post_capture_result(true, CAPTURE_ERROR_NONE);
  republish_local_reading();
  if (!satellite()) {
    char msg[64];
    snprintf(msg, sizeof(msg), "Calibration applied (factor %.4f)", calibration_factor_);
    set_status(msg);
    enqueue_factor_report(calibration_factor_);
  }
  cal_report_jobs_--;
}

bool BambuddyAPIComponent::api_write_tag_result(int spool_id,
                                                 const std::string &uid,
                                                 bool success,
                                                 const std::string &message,
                                                 int *status) {
  std::ostringstream js;
  js << "{"
     << "\"device_id\":" << json_string(device_id_) << ","
     << "\"spool_id\":" << spool_id << ","
     << "\"tag_uid\":" << json_string(uid) << ","
     << "\"success\":" << bool_str(success) << ","
     << "\"message\":" << json_string(message)
     << "}";
  std::string resp;
  return http_post("/nfc/write-result", js.str(), resp, status);
}

bool BambuddyAPIComponent::api_diagnostic_result(
    const std::string &diagnostic, bool success,
    const std::string &output, int exit_code) {
  std::ostringstream js;
  js << "{"
     << "\"diagnostic\":" << json_string(diagnostic) << ","
     << "\"success\":" << bool_str(success) << ","
     << "\"output\":" << json_string(output) << ","
     << "\"exit_code\":" << exit_code
     << "}";
  std::string resp;
  return http_post("/diagnostics/" + device_id_ + "/result", js.str(), resp);
}

bool BambuddyAPIComponent::api_system_command_result(
    const std::string &command, bool success, const std::string &message) {
  std::ostringstream js;
  js << "{"
     << "\"command\":" << json_string(command) << ","
     << "\"success\":" << bool_str(success) << ","
     << "\"message\":" << json_string(message)
     << "}";
  std::string resp;
  return http_post("/devices/" + device_id_ + "/system/command-result",
                   js.str(), resp);
}

// ---------------------------------------------------------------------------
// Command handler (mirrors the Python daemon's heartbeat command handling)
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::handle_command(const std::string &cmd,
                                           const std::string &payload_json,
                                           const std::string & /*response_json*/) {
  ESP_LOGI(TAG, "Received command: %s", cmd.c_str());

  if (cmd == "tare") {
    // Same routing as the UI tare button: local load cell → tare here, remote
    // scale → via its next heartbeat response, no scale → status only.
    request_tare();

  } else if (cmd == "calibrate_with_weight") {
    float ref_g = parse_json_float(payload_json, "reference_weight_grams", 0.0f);
    // Same routing as the UI calibrate button; rejects ref_g <= 0 with a log.
    request_calibration(ref_g);

  } else if (cmd == "write_tag") {
    // Handled for every heartbeat by on_bambuddy_write_command().

  } else if (cmd == "run_nfc_diag") {
    // ESPHome cannot run external scripts; return a mock diagnostic result
    const std::string bus = nfc_ != nullptr ? nfc_->connection_type() : "SPI";
    std::string output =
        "ESPHome SpoolBuddy NFC Diagnostic\n"
        "NFC Reader: PN532 via " + bus + "\n"
        "Status: OK (hardware-level diagnostics not available on ESPHome)\n"
        "Note: PN532 " + bus + " diagnostics are performed at startup.\n";
    api_diagnostic_result("nfc", true, output, 0);
    set_status("NFC diagnostic complete (mocked)");

  } else if (cmd == "run_scale_diag") {
    lock_state();
    float w = display_state_.weight_grams;
    bool st = display_state_.weight_stable;
    unlock_state();
    std::string output =
        "ESPHome SpoolBuddy Scale Diagnostic\n"
        "Scale: HX711 via GPIO\n"
        "Status: OK (hardware-level diagnostics not available on ESPHome)\n"
        "Current weight: " + std::to_string(w) + " g\n"
        "Stable: " + (st ? "yes" : "no") + "\n";
    api_diagnostic_result("scale", true, output, 0);
    set_status("Scale diagnostic complete (mocked)");

  } else if (cmd == "run_read_tag_diag") {
    lock_state();
    std::string uid = display_state_.last_tag_uid;
    std::string tt = display_state_.current_filament.tag_type;
    unlock_state();
    std::string output =
        "ESPHome SpoolBuddy Read-Tag Diagnostic\n"
        "Last tag UID: " + uid + "\n"
        "Tag type: " + tt + "\n"
        "Status: OK (hardware-level diagnostics not available on ESPHome)\n";
    api_diagnostic_result("read_tag", true, output, 0);
    set_status("Read-tag diagnostic complete (mocked)");

  } else if (cmd == "apply_system_config") {
    // Parse backend_url and api_key from payload
    std::string new_url = parse_json_string(payload_json, "backend_url");
    std::string new_key = parse_json_string(payload_json, "api_key");
    if (!new_url.empty()) {
      ESP_LOGI(TAG, "Applying new backend_url: %s", new_url.c_str());
      if (http_client_) {
        esp_http_client_cleanup(http_client_);
        http_client_ = nullptr;
      }
      backend_url_ = new_url;
      if (!new_key.empty()) api_key_ = new_key;
      // Note: changes are in-memory only; persisting requires NVS writes
      api_system_command_result(
          "apply_system_config", true,
          "Config updated in-memory (reboot to persist)");
    } else {
      api_system_command_result("apply_system_config", false,
                                "Missing backend_url payload");
    }

  } else if (cmd == "reboot") {
    api_system_command_result("reboot", true, "Rebooting ESPHome device");
    delay(500);
    esp_restart();

  } else if (cmd == "shutdown") {
    // Cannot shut down ESP32; reboot as best-effort substitute
    api_system_command_result("shutdown", true,
                              "Shutdown not supported on ESPHome; rebooting");
    delay(500);
    esp_restart();

  } else if (cmd == "restart_daemon") {
    api_system_command_result("restart_daemon", true,
                              "Restarting ESPHome firmware");
    delay(500);
    esp_restart();

  } else if (cmd == "restart_browser") {
    // No browser on ESPHome; no-op
    api_system_command_result("restart_browser", true,
                              "No browser process on ESPHome (no-op)");

  } else {
    ESP_LOGW(TAG, "Unknown command: %s", cmd.c_str());
  }
}

// ---------------------------------------------------------------------------
// HTTP helpers
// ---------------------------------------------------------------------------

static const char *method_name(esp_http_client_method_t m) {
  switch (m) {
    case HTTP_METHOD_GET:    return "GET";
    case HTTP_METHOD_POST:   return "POST";
    case HTTP_METHOD_PATCH:  return "PATCH";
    case HTTP_METHOD_DELETE: return "DELETE";
    default:                 return "HTTP";
  }
}

// Shared HTTP transaction core for every helper below.  Performs `method` on
// `url` with an optional JSON body, fills response_body, and returns true on
// a 2xx status.
//   timeout_ms:   5 s for backend calls — a connect/read budget large enough
//                 that cold-boot connects (network path still converging after
//                 reboot) complete instead of being cut off.  HTTP runs on a
//                 core-1 task so a long block never stalls LVGL/touch, and the
//                 WDT is fed per-call (30 s budget).  Scale→console pushes use
//                 a shorter 3 s budget.
//   with_api_key: add the X-API-Key header (backend requests only).
//   quiet:        log failures at DEBUG instead of WARN — for the routine
//                 scale→console pushes that fail whenever the console is off.
//
// A reused persistent backend connection (see is_backend below) can have been
// silently closed by the server's idle/keep-alive timeout between calls —
// e.g. an ASGI server's --timeout-keep-alive shorter than our heartbeat
// interval closes it server-side while esp_http_client still thinks it's
// open, so the next write into it fails even though the backend is perfectly
// reachable. When a request fails on a connection we didn't just create in
// this same call, retry once on a fresh connection before giving up, so a
// mismatched server keep-alive timeout never surfaces as a failed heartbeat.
// A failure on an already-fresh connection is a real connectivity problem
// and is not retried. Nor is one after on_data got a part of the answer.
bool BambuddyAPIComponent::http_request(esp_http_client_method_t method,
                                         const std::string &url,
                                         const std::string &json_body,
                                         std::string &response_body,
                                         int timeout_ms, bool with_api_key,
                                         bool quiet, int *status_out,
                                         const std::function<void(const char *, int)> *on_data) {
  const char *m = method_name(method);
  if (status_out != nullptr) *status_out = 0;  // until an answer arrives

  // All requests rooted at backend_url_ share a persistent TLS connection so
  // the full mbedTLS cert-chain handshake happens once on first connect (or
  // after a dropped connection) rather than on every call.  Direct scale-push
  // calls (http_post_direct) go to a different host and keep per-call cleanup.
  bool is_backend = !backend_url_.empty() && url.rfind(backend_url_, 0) == 0;
  bool reused_connection = is_backend && http_client_ != nullptr;

  for (int attempt = 0; attempt < 2; attempt++) {
    HttpContext ctx;
    ctx.on_data = on_data;
    esp_http_client_handle_t client;

    if (is_backend) {
      if (!http_client_) {
        esp_http_client_config_t cfg = {};
        cfg.url                   = url.c_str();
        cfg.event_handler         = http_event_handler;
        cfg.user_data             = nullptr;   // set per-call via set_user_data below
        cfg.timeout_ms            = timeout_ms;
        cfg.disable_auto_redirect = false;
        cfg.crt_bundle_attach     = esp_crt_bundle_attach;
        cfg.transport_type        = HTTP_TRANSPORT_UNKNOWN;
        cfg.keep_alive_enable     = true;
        http_client_ = esp_http_client_init(&cfg);
        if (!http_client_) {
          ESP_LOGE(TAG, "HTTP client init failed for %s %s", m, url.c_str());
          return false;
        }
        ESP_LOGD(TAG, "Created persistent backend HTTP client");
      }
      client = http_client_;
      esp_http_client_set_url(client, url.c_str());
      esp_http_client_set_method(client, method);
      esp_http_client_set_timeout_ms(client, timeout_ms);
      esp_http_client_set_user_data(client, &ctx);
      if (!json_body.empty()) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, json_body.c_str(), (int)json_body.size());
      } else {
        esp_http_client_delete_header(client, "Content-Type");
        esp_http_client_delete_header(client, "Content-Length");
        esp_http_client_set_post_field(client, nullptr, 0);
      }
      if (with_api_key && !api_key_.empty())
        esp_http_client_set_header(client, "X-API-Key", api_key_.c_str());
      else
        esp_http_client_delete_header(client, "X-API-Key");
    } else {
      esp_http_client_config_t cfg = {};
      cfg.url                   = url.c_str();
      cfg.method                = method;
      cfg.event_handler         = http_event_handler;
      cfg.user_data             = &ctx;
      cfg.timeout_ms            = timeout_ms;
      cfg.disable_auto_redirect = false;
      cfg.crt_bundle_attach     = esp_crt_bundle_attach;
      cfg.transport_type        = HTTP_TRANSPORT_UNKNOWN;
      client = esp_http_client_init(&cfg);
      if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed for %s %s", m, url.c_str());
        return false;
      }
      if (!json_body.empty()) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, json_body.c_str(), (int)json_body.size());
      }
      if (with_api_key && !api_key_.empty())
        esp_http_client_set_header(client, "X-API-Key", api_key_.c_str());
    }

    ESP_LOGD(TAG, "--> %s %s", m, url.c_str());
    if (!json_body.empty()) {
      ESP_LOGD(TAG, "    body: %s", json_body.c_str());
    }

    // Feed the task WDT immediately before the blocking HTTP call — but only in
    // console mode.  The scale-push task is deliberately not subscribed to the
    // TWDT (see http_task_loop), so arch_feed_wdt() -> esp_task_wdt_reset() there
    // just spams "task not found" on every heartbeat.
    if (!satellite()) arch_feed_wdt();
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    if (status_out != nullptr) *status_out = (err == ESP_OK) ? status : 0;

    if (!is_backend) {
      esp_http_client_cleanup(client);
    } else if (err != ESP_OK) {
      // Connection broke — destroy so the retry below (or the next call, if
      // we've already retried) reconnects fresh.
      esp_http_client_cleanup(http_client_);
      http_client_ = nullptr;
    }

    if (err != ESP_OK) {
      if (reused_connection && !ctx.streamed) {
        ESP_LOGD(TAG, "%s %s failed on a reused connection (%s) — retrying fresh",
                 m, url.c_str(), esp_err_to_name(err));
        reused_connection = false;  // at most one retry
        continue;
      }
      if (quiet)
        ESP_LOGD(TAG, "<-- %s %s failed: %s", m, url.c_str(), esp_err_to_name(err));
      else
        ESP_LOGW(TAG, "<-- %s %s failed: %s", m, url.c_str(), esp_err_to_name(err));
      return false;
    }
    ESP_LOGD(TAG, "<-- %d %s %s", status, m, url.c_str());
    ESP_LOGD(TAG, "    resp: %s", ctx.body.c_str());
    if (status < 200 || status >= 300) {
      if (quiet)
        ESP_LOGD(TAG, "%s %s returned %d", m, url.c_str(), status);
      else
        ESP_LOGW(TAG, "HTTP %s %s returned %d", m, url.c_str(), status);
      return false;
    }
    // Move (not copy) the accumulated body out: a large inventory response would
    // otherwise need a second full-size allocation here, which can exhaust the
    // internal heap and abort (exceptions are compiled out on ESP-IDF).
    response_body = std::move(ctx.body);
    return true;
  }
  return false;  // unreachable: every loop path returns or continues
}

std::string BambuddyAPIComponent::backend_url_for(const char *prefix,
                                                   const std::string &path) const {
  std::string url = backend_url_;
  if (!url.empty() && url.back() == '/') url.pop_back();
  url += prefix;
  url += path;
  return url;
}

bool BambuddyAPIComponent::http_post(const std::string &path,
                                      const std::string &json_body,
                                      std::string &response_body, int *status) {
  return http_request(HTTP_METHOD_POST,
                      backend_url_for("/api/v1/spoolbuddy", path), json_body,
                      response_body, 5000, true, false, status);
}

bool BambuddyAPIComponent::http_get_api(const std::string &path,
                                         std::string &response_body) {
  return http_request(HTTP_METHOD_GET, backend_url_for("/api/v1", path), "",
                      response_body, 5000, true, false);
}

bool BambuddyAPIComponent::http_post_api(const std::string &path,
                                          const std::string &json_body,
                                          std::string &response_body) {
  return http_request(HTTP_METHOD_POST, backend_url_for("/api/v1", path),
                      json_body, response_body, 5000, true, false);
}

bool BambuddyAPIComponent::http_patch_api(const std::string &path,
                                           const std::string &json_body,
                                           std::string &response_body) {
  return http_request(HTTP_METHOD_PATCH, backend_url_for("/api/v1", path),
                      json_body, response_body, 5000, true, false);
}

bool BambuddyAPIComponent::http_delete_api(const std::string &path,
                                            std::string &response_body) {
  return http_request(HTTP_METHOD_DELETE, backend_url_for("/api/v1", path), "",
                      response_body, 5000, true, false);
}

bool BambuddyAPIComponent::http_post_direct(const std::string &url,
                                             const std::string &json_body,
                                             std::string &response_body) {
  // Scale→console push: full URL, short timeout, no API key, quiet logging.
  return http_request(HTTP_METHOD_POST, url, json_body, response_body, 3000,
                      false, true);
}

// ---------------------------------------------------------------------------
// Printer & AMS API
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::set_selected_printer(int idx) {
  // Called from the LVGL/main task — guard shared state.
  lock_state();
  if (idx < 0) idx = 0;
  if (!display_state_.printers.empty() &&
      idx >= (int)display_state_.printers.size()) idx = 0;
  // apply_tab re-applies the stored selection on every tab switch, so only react
  // when the printer actually changes — otherwise switching tabs would clear the
  // populated AMS and leave the view empty until the forced re-poll completes.
  bool changed = (idx != display_state_.selected_printer_idx);
  display_state_.selected_printer_idx = idx;
  if (!display_state_.printers.empty())
    display_state_.selected_printer_id = display_state_.printers[idx].id;
  if (changed) {
    // Drop the previous printer's AMS at once so the dynamic view doesn't show
    // stale units until the forced re-poll below completes.
    display_state_.ams_units.clear();
    display_state_.dual_nozzle = false;
    // Same for the plug cache: it was filtered for the previous printer, so
    // until it's re-fetched the Power tile would show — and toggle — that
    // printer's plug. Cleared (and the generation bumped so an open popup
    // drops its rows too) rather than re-filtered, since plugs don't carry
    // their printer id here.
    if (!display_state_.plugs.empty()) {
      display_state_.plugs.clear();
      display_state_.plugs_generation++;
    }
    display_state_.power_plug_id = 0;
  }
  unlock_state();
  if (changed) {
    last_printer_poll_ms_ = 0;  // force a printer/AMS refresh on next task tick
    // Queued right away instead of waiting for that poll, which runs the
    // AMS fetch first.
    request_power_plug();
  }
}

void BambuddyAPIComponent::api_get_printers() {
  std::string resp;
  // Printer list lives at /api/v1/printers/ — NOT under /api/v1/spoolbuddy
  if (!http_get_api("/printers/", resp)) {
    ESP_LOGW(TAG, "GET /api/v1/printers/ failed");
    return;
  }
  ESP_LOGD(TAG, "Printers raw response: %.300s", resp.c_str());

  std::vector<PrinterInfo> printers;
  parse_printer_list(resp, printers);
  if (printers.empty()) {
    ESP_LOGW(TAG, "Printer list empty or unparseable");
    return;
  }

  lock_state();
  display_state_.printers = printers;
  if (display_state_.selected_printer_idx >= (int)printers.size())
    display_state_.selected_printer_idx = 0;
  display_state_.selected_printer_id =
      printers[display_state_.selected_printer_idx].id;
  std::string sel = display_state_.selected_printer_id;
  unlock_state();
  printers_fetched_ = true;  // first good fetch → switch to the slow poll cadence

  ESP_LOGD(TAG, "Printers: %d (selected: %s)", (int)printers.size(),
           sel.c_str());
  for (const auto &p : printers) {
    ESP_LOGD(TAG, "  Printer id=%s name='%s' online=%s",
             p.id.c_str(), p.name.c_str(), p.online ? "yes" : "no");
  }

  // Eagerly fetch assignments so spool IDs are populated before the first
  // AMS poll completes.  The AMS-change detector inside api_get_ams() will
  // re-fetch again on the first AMS response, but that can take several
  // seconds; doing it here gets the data in front of the user immediately.
  if (!sel.empty()) {
    api_get_assignments(sel);
    api_get_ams_labels(sel);  // custom AMS names; cached and re-applied each AMS poll
  }
}

void BambuddyAPIComponent::api_get_settings() {
  std::string resp;
  if (!http_get_api("/settings/ui-preferences", resp)) {
    // Keep the last known values rather than flapping the popup / clock on a
    // transient failure.
    ESP_LOGW(TAG, "GET /api/v1/settings/ui-preferences failed");
    return;
  }
  // Missing key -> false, matching Bambuddy's default for the setting.
  bool required = parse_json_bool(resp, "require_plate_clear", false);
  if (required != require_plate_clear_) {
    ESP_LOGI(TAG, "Bambuddy require_plate_clear=%s", required ? "true" : "false");
  }
  require_plate_clear_ = required;

  // "system" means the browser's locale in Bambuddy's UI; the console has no
  // locale to follow, so only an explicit "12h" switches away from 24-hour.
  bool use_24h = parse_json_string(resp, "time_format") != "12h";
  if (use_24h != clock_24h_) {
    ESP_LOGI(TAG, "Bambuddy time_format -> %s clock", use_24h ? "24h" : "12h");
  }
  clock_24h_ = use_24h;
}

void BambuddyAPIComponent::api_get_printer_status(const std::string &printer_id) {
  std::string resp;
  std::string path = "/printers/" + printer_id + "/status";
  if (!http_get_api(path.c_str(), resp)) {
    ESP_LOGW(TAG, "GET /api/v1%s failed", path.c_str());
    return;
  }
  bool connected = parse_json_bool(resp, "connected", false);
  // BamBuddy raises awaiting_plate_clear after every finished print, but only
  // waits on it when "Require plate-clear confirmation" is on, so mirror that.
  bool awaiting_plate_clear = parse_json_bool(resp, "awaiting_plate_clear", false) &&
                              require_plate_clear_;
  lock_state();
  display_state_.printer_connected = connected;
  display_state_.awaiting_plate_clear = awaiting_plate_clear;
  unlock_state();
  ESP_LOGD(TAG, "Printer %s connected=%s", printer_id.c_str(), connected ? "true" : "false");
}

void BambuddyAPIComponent::api_get_ams() {
  // Copy the selected printer id under lock before doing HTTP.
  lock_state();
  std::string printer_id = display_state_.selected_printer_id;
  unlock_state();
  if (printer_id.empty()) return;

  std::string resp;
  // Printer status (including AMS) lives at /api/v1/printers/{id}/status
  if (!http_get_api("/printers/" + printer_id + "/status", resp)) {
    ESP_LOGW(TAG, "GET /api/v1/printers/%s/status failed", printer_id.c_str());
    return;
  }

  std::vector<AMSUnit> units;
  parse_ams_data(resp, units);

  // Apply ams_extruder_map — top-level dict {"ams_id_str": extruder_id} that tells
  // which nozzle (0=right, 1=left) each AMS unit feeds on dual-nozzle printers.
  // parse_ams_data reads from per-unit JSON objects which don't carry this field;
  // it must be parsed from the top level and stamped onto each unit.
  //
  // AMS-HT global tray ID = unit.id directly (ids 128-135), NOT unit.id*4+slot.
  // Regular AMS:  global_tray_id = unit.id * 4 + slot  (unit ids 0-3)
  // External VT:  global_tray_id = unit.id (254 or 255); nozzle set by id
  //               when ≥2 VT units present: id=254→left(1), id=255→right(0)
  {
    // Extract the ams_extruder_map object so we search only within it (avoids
    // false matches on numeric keys like "0" elsewhere in the response).
    size_t emp = resp.find("\"ams_extruder_map\"");
    if (emp != std::string::npos) {
      size_t ob = resp.find('{', emp);
      if (ob != std::string::npos) {
        size_t cb = ob;
        int dep = 0;
        for (; cb < resp.size(); cb++) {
          if (resp[cb] == '{') dep++;
          else if (resp[cb] == '}' && --dep == 0) { cb++; break; }
        }
        std::string em_json = resp.substr(ob, cb - ob);
        for (auto &u : units) {
          if (u.is_vt) continue;  // VT trays below
          int n = parse_json_int(em_json, std::to_string(u.id), -1);
          if (n == 0 || n == 1) u.nozzle = n;
        }
      }
    }
    // Dual-external (H2D etc.): id=254→left(1), id=255→right(0)
    int vt_count = 0;
    for (const auto &u : units) if (u.is_vt) vt_count++;
    if (vt_count >= 2) {
      for (auto &u : units) {
        if (u.is_vt) u.nozzle = (u.id == 254) ? 1 : 0;
      }
    }
  }

  // Dual-nozzle printers route some AMS to the right nozzle (0) and some to the
  // left (1). If we see both sides assigned, treat the printer as dual-nozzle so
  // the UI can split the AMS view left/right.
  bool has_r = false, has_l = false;
  for (const auto &u : units) {
    if (u.nozzle == 0) has_r = true;
    else if (u.nozzle == 1) has_l = true;
  }
  // Filament track switch ("fila_switch", top-level): when installed,
  // ams_extruder_map is always empty — nozzle routing comes from FTS data.
  //
  // Parse out_extruders to determine whether the FTS itself is dual-nozzle:
  //   All same nozzle  → effectively single-nozzle; suppress dual display.
  //   Both 0 and 1     → FTS dual-nozzle; derive per-unit nozzle from in_slots.
  //
  // in_slots encoding observed on H2C with n3f AMS modules:
  //   in_slots[track] = (ams_id << 8) | slot_within_ams, or -1 = disconnected.
  // This differs from the standard tray_now formula (ams_id*4+slot); this is a
  // firmware-level FTS slot address, not the standard global tray ID.
  bool fila_switch = false;
  bool fts_dual    = false;
  {
    size_t fp = resp.find("\"fila_switch\"");
    if (fp != std::string::npos) {
      size_t ob = resp.find('{', fp);
      if (ob != std::string::npos) {
        int depth = 0; size_t i = ob;
        for (; i < resp.size(); i++) {
          if (resp[i] == '{') depth++;
          else if (resp[i] == '}' && --depth == 0) { i++; break; }
        }
        std::string fs_json = resp.substr(ob, i - ob);
        fila_switch = parse_json_bool(fs_json, "installed", false);

        if (fila_switch) {
          // Inline integer-array parser (no external library).
          std::vector<int> out_ext, in_sl;
          auto parse_int_arr = [&](const std::string &src,
                                   const std::string &key,
                                   std::vector<int> &dst) {
            std::string needle = "\"" + key + "\"";
            size_t kp = src.find(needle);
            if (kp == std::string::npos) return;
            size_t ap = src.find('[', kp);
            if (ap == std::string::npos) return;
            size_t ep = src.find(']', ap);
            if (ep == std::string::npos) return;
            size_t p = ap + 1;
            while (p < ep) {
              while (p < ep && (src[p] == ' ' || src[p] == ',')) p++;
              if (p >= ep) break;
              if (src[p] == '-' || (src[p] >= '0' && src[p] <= '9')) {
                char *end;
                long v = strtol(src.c_str() + p, &end, 10);
                if (end > src.c_str() + p) {
                  dst.push_back((int)v);
                  p = (size_t)(end - src.c_str());
                } else { p++; }
              } else { p++; }
            }
          };
          parse_int_arr(fs_json, "out_extruders", out_ext);
          parse_int_arr(fs_json, "in_slots",      in_sl);

          // Check whether FTS routes to both nozzles.
          bool fts_r = false, fts_l = false;
          for (int e : out_ext) {
            if (e == 0) fts_r = true;
            if (e == 1) fts_l = true;
          }
          fts_dual = fts_r && fts_l;

          if (fts_dual) {
            // Derive per-unit nozzle from FTS track routing.
            // in_slots[t] = (ams_id << 8) | slot_within_ams
            for (int t = 0;
                 t < (int)in_sl.size() && t < (int)out_ext.size(); t++) {
              int slot_enc = in_sl[t];
              if (slot_enc < 0) continue;
              int fts_ams_id = slot_enc >> 8;
              int nozzle = out_ext[t];
              if (nozzle != 0 && nozzle != 1) continue;
              for (auto &u : units)
                if (!u.is_vt && u.id == fts_ams_id) u.nozzle = nozzle;
            }
          }
        }
      }
    }
  }
  // Dual-nozzle: ams_extruder_map maps both sides (non-FTS), OR FTS routes to
  // both nozzles (fts_dual). When FTS is installed but all outputs go to the
  // same nozzle (e.g. H2C/single-nozzle setup), stay in single-nozzle mode.
  bool dual = (has_r && has_l && !fila_switch) || fts_dual;

  // The AMS count is dynamic, so ALWAYS publish the freshly-fetched set. An empty
  // result (printer with no AMS, or every unit removed) must REPLACE the previous
  // units so stale cards disappear — not be skipped. (A transport failure returns
  // earlier, above, and intentionally keeps the last good data through a glitch.)
  // Parse tray_now from the top-level response.
  // 255 = no filament, 254 = external/bypass spool, else ams_id*4+slot_id.
  int tray_now = parse_json_int(resp, "tray_now", 255);

  // Stamp the user's custom AMS names onto the real (non-external) units.
  for (auto &u : units) {
    if (u.is_vt) continue;
    auto it = ams_labels_.find(u.id);
    if (it != ams_labels_.end()) u.custom_name = it->second;
  }

  lock_state();
  display_state_.ams_units  = units;
  display_state_.dual_nozzle = dual;
  display_state_.tray_now   = tray_now;
  // Re-apply cached assignments so spool IDs survive the fresh parse overwrite
  // (parse_ams_data leaves the assignment fields empty); re-stamped on every
  // poll so IDs are stable between api_get_assignments re-fetches.
  apply_cached_assignments_locked();
  unlock_state();

  // Auto-assign: compare new snapshot against previous to find newly loaded slots.
  // prev_ams_units_ is empty on the very first poll — skip that cycle so we
  // establish a clean baseline before reacting to changes.
  if (!prev_ams_units_.empty()) {
    int pending_id = 0;
    uint32_t expiry = 0;
    std::string sel_printer;
    lock_state();
    pending_id = pending_assign_spool_id_;
    expiry = pending_assign_expiry_ms_;
    sel_printer = display_state_.selected_printer_id;
    unlock_state();

    if (pending_id > 0 && millis() < expiry && local_assign_matching()) {
      bool assigned = false;
      for (const auto &unit : units) {
        if (unit.is_vt || assigned) continue;  // skip external bypass trays
        for (const auto &tray : unit.trays) {
          // Only react to slots that are loaded but have no existing assignment.
          if (!tray.present || tray.spool_id != 0 || assigned) continue;
          bool was_present = false;
          for (const auto &punit : prev_ams_units_) {
            if (punit.id != unit.id) continue;
            for (const auto &ptray : punit.trays) {
              if (ptray.slot == tray.slot) {
                was_present = ptray.present;
                break;
              }
            }
            break;
          }
          if (!was_present) {
            ESP_LOGI(TAG, "Newly loaded: AMS%d-T%d — assigning spool %d",
                     unit.id, tray.slot, pending_id);
            assigned = api_assign_spool(pending_id, sel_printer, unit.id, tray.slot);
            if (assigned) {
              lock_state();
              pending_assign_spool_id_ = 0;
              display_state_.spool_assign_expiry_ms = 0;
              display_state_.assign_success = true;
              display_state_.assign_slot_desc = slot_desc(unit.id, tray.slot);
              unlock_state();
              assign_clear_ms_ = millis() + 4000;  // clear NFC page after 4 s
              // Bambuddy does not clear a spool's storage location on its own
              // when it's loaded back into an AMS — do it here if the user
              // opted in via the "Clear Location on AMS Load" setting.
              if (clear_location_on_ams_load_)
                api_set_spool_location(pending_id, 0);
            }
          }
        }
      }
    }
  }
  // Auto-load on AMS removal: when a known spool (spool_id > 0) transitions
  // from present → absent, show it in the NFC tab for immediate quick-weigh.
  // Triggers when the UI is idle (no spool selected, no tag resolving), so an
  // in-progress NFC scan is not interrupted, or when the spool shown was
  // itself pulled from the AMS and is still waiting to be loaded: the spool
  // held is the one pulled last, the one most likely loaded next. Spools
  // pulled between the same two polls can't be told apart, so then none is
  // held and the header asks for a scan.
  if (!prev_ams_units_.empty()) {
    int removed_id = 0;
    int removed_count = 0;
    FilamentInfo removed_fi{};
    lock_state();
    bool sel      = display_state_.spool_selected;
    bool resolving = display_state_.tag_resolving;
    bool held_from_ams = sel && last_tag_source_ == TagSource::AMS && pending_assign_spool_id_ > 0 &&
                         !pending_load_loading_;
    unlock_state();
    if ((!sel || held_from_ams) && !resolving) {
      for (const auto &punit : prev_ams_units_) {
        if (punit.is_vt) continue;
        for (const auto &ptray : punit.trays) {
          if (!ptray.present || ptray.spool_id == 0) continue;
          bool now_gone = true;
          for (const auto &unit : units) {
            if (unit.id != punit.id) continue;
            for (const auto &tray : unit.trays) {
              if (tray.slot == ptray.slot) { now_gone = !tray.present; break; }
            }
            break;
          }
          if (now_gone && ++removed_count == 1) {
            removed_id               = ptray.spool_id;
            removed_fi.spool_id      = ptray.spool_id;
            removed_fi.material_type = ptray.material_type;
            removed_fi.color_hex     = ptray.color_hex;
            removed_fi.color_name    = ptray.color_name;
            removed_fi.brand         = ptray.brand;
            removed_fi.subtype       = ptray.subtype;
            removed_fi.label_weight_g= ptray.label_weight_g;
            removed_fi.min_temp      = (float)ptray.nozzle_temp_min;
            removed_fi.max_temp      = (float)ptray.nozzle_temp_max;
          }
        }
      }
    }
    if (removed_count > 1) {
      ESP_LOGI(TAG, "%d spools removed from AMS at once — holding none", removed_count);
      if (held_from_ams) dismiss_spool();
      lock_state();
      if (held_from_ams) {
        // No tag left the reader, so nothing else clears it (as on a timeout).
        display_state_.nfc_state = NFCTagState::ABSENT;
        display_state_.last_tag_uid.clear();
      }
      display_state_.status_message = std::to_string(removed_count) + " spools pulled: scan the one to load";
      unlock_state();
    } else if (removed_id > 0) {
      ESP_LOGI(TAG, "Spool %d removed from AMS — auto-loading for quick weight", removed_id);
      // Build toast description before activate_spool() takes the lock.
      std::string desc;
      if (!removed_fi.material_type.empty()) desc = removed_fi.material_type;
      if (!removed_fi.subtype.empty()) desc += " " + removed_fi.subtype;
      { char buf[16]; snprintf(buf, sizeof(buf), " #%d", removed_id); desc += buf; }
      desc += " removed - ready for weighing";
      // Treat removal exactly like an NFC scan: set all quick-weight state,
      // arm the auto-assign TTL (for re-insertion detection), call api_get_spool().
      activate_spool(removed_fi, "ams:" + std::to_string(removed_id), TagSource::AMS);
      lock_state();
      display_state_.nfc_scan_generation++;        // audio cue (NFC path does this in on_tag_scanned)
      display_state_.ams_removed_spool_desc      = desc;
      display_state_.ams_removed_toast_expiry_ms = millis() + 5000;
      unlock_state();
    }
  }

  // Detect AMS content changes to decide whether to refresh inventory assignments.
  // Always fetch on the very first poll (prev empty); afterwards only when
  // the set of units, loaded slots, or filament types changes.
  bool ams_changed = prev_ams_units_.empty() || (prev_ams_units_.size() != units.size());
  if (!ams_changed) {
    for (size_t i = 0; i < units.size() && !ams_changed; i++) {
      const auto &a = prev_ams_units_[i];
      const auto &b = units[i];
      if (a.id != b.id || a.trays.size() != b.trays.size()) {
        ams_changed = true;
        break;
      }
      for (size_t j = 0; j < a.trays.size() && !ams_changed; j++) {
        if (a.trays[j].present       != b.trays[j].present ||
            a.trays[j].material_type != b.trays[j].material_type ||
            a.trays[j].color_hex     != b.trays[j].color_hex) {
          ams_changed = true;
        }
      }
    }
  }
  if (ams_changed) {
    api_get_assignments(printer_id);
  }

  // Snapshot the assignment-enriched state, not the raw parse, so the removal
  // detection above can compare spool_id > 0 on the next poll.
  lock_state();
  prev_ams_units_ = display_state_.ams_units;
  unlock_state();

  if (units.empty()) {
    ESP_LOGD(TAG, "AMS: none reported for printer '%s' (cleared)",
             printer_id.c_str());
    return;
  }

  ESP_LOGD(TAG, "AMS: %d unit(s) for printer '%s'%s%s", (int)units.size(),
           printer_id.c_str(), dual ? " (dual-nozzle)" : "",
           fila_switch ? " (track switch installed)" : "");
  for (const auto &unit : units) {
    int present = 0;
    for (const auto &t : unit.trays) if (t.present) present++;
    ESP_LOGD(TAG, "  %s (id %d): %d/%d loaded, %.1f°C %d%%, nozzle=%s",
             unit.name.c_str(), unit.id, present, (int)unit.trays.size(),
             unit.temp, unit.humidity,
             unit.nozzle == 0 ? "R" : unit.nozzle == 1 ? "L" : "-");
    for (const auto &t : unit.trays) {
      if (t.present) {
        ESP_LOGD(TAG, "    Slot %d: %s #%s %d-%d",
                 t.slot,
                 t.material_type.empty() ? "?" : t.material_type.c_str(),
                 t.color_hex.empty()     ? "??????" : t.color_hex.c_str(),
                 t.nozzle_temp_min, t.nozzle_temp_max);
      } else {
        ESP_LOGD(TAG, "    Slot %d: empty", t.slot);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Inventory assignments — populate spool_id in AMS tray slots
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::api_get_assignments(const std::string &printer_id) {
  if (printer_id.empty()) return;

  // The printer_id stored in DisplayState is the string form of the numeric id.
  // Build the query string using that value directly.
  std::string path = spoolman_inventory_
      ? "/spoolman/inventory/slot-assignments/all?printer_id=" + printer_id
      : "/inventory/assignments?printer_id=" + printer_id;
  std::string resp;
  if (!http_get_api(path, resp)) {
    ESP_LOGW(TAG, "GET /api/v1%s failed", path.c_str());
    return;
  }

  // Parse the JSON array: each element is expected to contain at minimum
  //   "ams_id": <int>, "tray_id": <int>, "spool_id": <int>
  // We extract every top-level object and look for those three fields.
  // Unknown fields are ignored so the parser stays forward-compatible.
  std::vector<std::string> objs = json_array_objects(resp);
  if (objs.empty()) {
    ESP_LOGD(TAG, "Assignments: empty or unparseable response for printer %s",
             printer_id.c_str());
    return;
  }

  // Parse each assignment object into the member cache.
  // Replace the whole cache so removed assignments clear automatically.
  cached_assignments_.clear();
  cached_assignments_.reserve(objs.size());
  for (const auto &obj : objs) {
    int   ai  = parse_json_int(obj,   "ams_id",       -1);
    int   ti  = parse_json_int(obj,   "tray_id",      -1);
    int   si  = parse_json_int(obj,   "spool_id",      0);
    // Spoolman's slot-assignments response may key the spool id differently
    // than the internal-mode response; fall back if the primary key is absent.
    if (si <= 0 && spoolman_inventory_)
      si = parse_json_int(obj, "spoolman_spool_id", 0);
    // Internal mode nests the spool in the assignment as a "spool" sub-object.
    // Spoolman's slot-assignments response carries ids only, so fetch each
    // assigned spool instead (a slot keeps no weight/brand/colour if that fails).
    std::string spool_json;
    if (spoolman_inventory_ && ai >= 0 && ti >= 0 && si > 0 &&
        !http_get_api("/spoolman/inventory/spools/" + std::to_string(si), spool_json)) {
      ESP_LOGW(TAG, "Assignments: GET spool %d failed", si);
    }
    const std::string &src = spool_json.empty() ? obj : spool_json;
    // Weight data is read as:
    //   "label_weight": <int grams>   and   "weight_used": <float grams>
    // Our flat extract_value() finds these by key name anywhere in src.
    float lw  = parse_json_float(src,  "label_weight",  0.0f);
    float wu  = parse_json_float(src,  "weight_used",   0.0f);
    std::string mat  = parse_json_string(src, "material");
    std::string rgba = parse_json_string(src, "rgba");
    std::string br   = parse_json_string(src, "brand");
    std::string st   = parse_json_string(src, "subtype");
    std::string cn   = parse_json_string(src, "color_name");
    if (ai >= 0 && ti >= 0 && si > 0) {
      SlotAssignment a;
      a.ams_id         = ai;
      a.tray_id        = ti;
      a.spool_id       = si;
      a.label_weight_g = lw;
      a.remaining_g    = (lw > 0.0f) ? std::max(0.0f, lw - wu) : 0.0f;
      a.material_type  = mat;
      a.color_hex      = (rgba.size() >= 6) ? rgba.substr(0, 6) : rgba;
      a.brand          = br;
      a.subtype        = st;
      a.color_name     = cn;
      cached_assignments_.push_back(a);
    }
  }

  ESP_LOGD(TAG, "Assignments: %d known slot(s) for printer %s",
           (int)cached_assignments_.size(), printer_id.c_str());

  // Merge into display_state_.ams_units immediately.  api_get_ams() re-applies
  // the cache after every poll to keep these values alive.
  lock_state();
  apply_cached_assignments_locked();
  unlock_state();
}

void BambuddyAPIComponent::api_get_ams_labels(const std::string &printer_id) {
  // Refetch into a clean map so a removed/renamed label can't linger, and a
  // failed request just falls back to the default AMS-A / AMS-B names.
  ams_labels_.clear();
  if (printer_id.empty()) return;
  std::string resp;
  if (!http_get_api("/printers/" + printer_id + "/ams-labels", resp)) {
    ESP_LOGD(TAG, "GET /api/v1/printers/%s/ams-labels failed (no custom names)",
             printer_id.c_str());
    return;
  }
  // Response is a flat object {"<ams_id>": "<name>", ...}. Walk "key":"value"
  // string pairs, honouring backslash escapes inside the value.
  size_t i = 0;
  while (true) {
    size_t kq = resp.find('"', i);
    if (kq == std::string::npos) break;
    size_t ke = resp.find('"', kq + 1);
    if (ke == std::string::npos) break;
    std::string key = resp.substr(kq + 1, ke - kq - 1);
    size_t colon = resp.find(':', ke + 1);
    if (colon == std::string::npos) break;
    size_t vq = resp.find('"', colon + 1);
    if (vq == std::string::npos) break;
    std::string val;
    size_t p = vq + 1;
    for (; p < resp.size(); ++p) {
      char c = resp[p];
      if (c == '\\' && p + 1 < resp.size()) { val.push_back(resp[p + 1]); ++p; continue; }
      if (c == '"') break;
      val.push_back(c);
    }
    char *endp = nullptr;
    long id = strtol(key.c_str(), &endp, 10);
    if (endp != key.c_str() && !val.empty()) ams_labels_[(int)id] = val;
    i = p + 1;
  }
  if (!ams_labels_.empty()) {
    ESP_LOGD(TAG, "AMS labels: %d custom name(s) for printer %s",
             (int)ams_labels_.size(), printer_id.c_str());
  }
}

void BambuddyAPIComponent::apply_cached_assignments_locked() {
  for (auto &unit : display_state_.ams_units) {
    for (auto &tray : unit.trays) {
      tray.spool_id       = 0;   // reset first so removed assignments clear too
      tray.label_weight_g = 0.0f;
      tray.remaining_g    = 0.0f;
      tray.brand.clear();
      tray.subtype.clear();
      tray.color_name.clear();
      for (const auto &a : cached_assignments_) {
        if (assignment_is_slot(a.ams_id, a.tray_id, unit.id, tray.slot)) {
          tray.spool_id        = a.spool_id;
          tray.label_weight_g  = a.label_weight_g;
          tray.remaining_g     = a.remaining_g;
          if (!a.material_type.empty()) tray.material_type = a.material_type;
          if (!a.color_hex.empty())     tray.color_hex     = a.color_hex;
          tray.brand           = a.brand;
          tray.subtype         = a.subtype;
          tray.color_name      = a.color_name;
          break;
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// AMS auto-assign
// ---------------------------------------------------------------------------

bool BambuddyAPIComponent::api_assign_spool(int spool_id,
                                             const std::string &printer_id,
                                             int ams_id, int tray_id) {
  if (printer_id.empty()) {
    ESP_LOGW(TAG, "api_assign_spool: no printer selected");
    return false;
  }
  int pid = (int)strtol(printer_id.c_str(), nullptr, 10);
  if (pid <= 0) {
    ESP_LOGW(TAG, "api_assign_spool: invalid printer_id '%s'", printer_id.c_str());
    return false;
  }
  // What the user sees, before the slot becomes Bambuddy's key.
  std::string where = is_ext_unit_id(ams_id) ? "the external spool"
                    : ams_id >= 128            ? "AMS HT"
                    : "AMS " + std::to_string(ams_id + 1) + " slot " + std::to_string(tray_id + 1);
  to_backend_slot(ams_id, tray_id);
  std::ostringstream js;
  js << "{"
     << (spoolman_inventory_ ? "\"spoolman_spool_id\":" : "\"spool_id\":") << spool_id << ","
     << "\"printer_id\":" << pid << ","
     << "\"ams_id\":" << ams_id << ","
     << "\"tray_id\":" << tray_id
     << "}";
  std::string resp;
  bool ok = http_post_api(spoolman_inventory_ ? "/spoolman/inventory/slot-assignments"
                                               : "/inventory/assignments",
                           js.str(), resp);
  if (ok) {
    ESP_LOGI(TAG, "Auto-assigned spool %d -> printer %d AMS%d-T%d",
             spool_id, pid, ams_id, tray_id);
    set_status("Spool assigned to " + where);
  } else {
    ESP_LOGW(TAG, "Auto-assign failed: spool %d -> printer %d AMS%d-T%d",
             spool_id, pid, ams_id, tray_id);
  }
  return ok;
}

// ---------------------------------------------------------------------------
// Pending load (bambuddy#3756): Bambuddy matches the AMS load
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::service_pending_load(uint32_t now) {
  if (!backend_pending_load_) return;
  lock_state();
  int spool_id = pending_assign_spool_id_;
  uint32_t gen = pending_assign_gen_;
  uint32_t expiry = pending_assign_expiry_ms_;
  std::string printer_id = display_state_.selected_printer_id;
  unlock_state();
  const std::string path = "/devices/" + device_id_ + "/pending-load";
  std::string resp;

  if (spool_id == 0) {
    // Done, unlink, a timeout or a new tag: Bambuddy stops waiting too.
    if (pending_load_posted_spool_ != 0) {
      pending_load_posted_spool_ = 0;
      http_request(HTTP_METHOD_DELETE, backend_url_for("/api/v1/spoolbuddy", path), "", resp,
                   5000, true, false);
    }
    return;
  }

  if (gen != pending_load_posted_gen_) {
    int pid = (int) strtol(printer_id.c_str(), nullptr, 10);
    if (pid <= 0) return;  // no printer yet; try again on the next pass
    pending_load_posted_gen_ = gen;
    int timeout_s = expiry > now ? (int) ((expiry - now + 999) / 1000) : 0;
    timeout_s = std::max(10, std::min(600, timeout_s));
    std::ostringstream js;
    js << "{\"spool_id\":" << spool_id << ",\"printer_id\":" << pid << ",\"timeout_s\":" << timeout_s << "}";
    int status = 0;
    if (http_post(path, js.str(), resp, &status)) {
      pending_load_posted_spool_ = spool_id;
      pending_load_fallback_ = false;
      last_pending_load_poll_ms_ = now;
      ESP_LOGI(TAG, "Pending load: spool %d on printer %d for %d s", spool_id, pid, timeout_s);
    } else {
      // Another device's pending load on this printer (409), or Bambuddy
      // refused it: match this arming locally, as before pending_load.
      pending_load_posted_spool_ = 0;
      pending_load_fallback_ = true;
      ESP_LOGW(TAG, "Pending load for spool %d refused (HTTP %d), matching locally", spool_id, status);
    }
    return;
  }

  if (pending_load_posted_spool_ == 0 || now - last_pending_load_poll_ms_ < 3000) return;
  last_pending_load_poll_ms_ = now;
  if (http_request(HTTP_METHOD_GET, backend_url_for("/api/v1/spoolbuddy", path), "", resp, 5000, true,
                   false))
    apply_pending_load_result(resp, gen, now);
}

void BambuddyAPIComponent::apply_pending_load_result(const std::string &resp, uint32_t gen, uint32_t now) {
  ESP_LOGD(TAG, "Pending load: %s", resp.c_str());
  PendingLoadResult r;
  r.state = parse_json_string(resp, "state");
  r.ams_id = parse_json_int(resp, "ams_id", -1);
  r.tray_id = parse_json_int(resp, "tray_id", -1);
  r.configured = parse_json_bool(resp, "configured", true);
  r.printer_offline = parse_json_bool(resp, "printer_offline", false);
  r.reason = parse_json_string(resp, "reason");
  int spool_id = pending_load_posted_spool_;
  if (r.state != "pending") pending_load_posted_spool_ = 0;  // ended: nothing to DELETE
  lock_state();
  // Re-armed or cleared meanwhile: this result is for an earlier pending load.
  bool ours = gen == pending_assign_gen_ && pending_assign_spool_id_ != 0;
  bool assigned = ours && apply_pending_load_locked(r, now);
  unlock_state();
  if (!ours || r.state == "pending") return;
  ESP_LOGI(TAG, "Pending load of spool %d: %s%s%s", spool_id, r.state.c_str(),
           r.reason.empty() ? "" : ", ", r.reason.c_str());
  if (assigned && clear_location_on_ams_load_) api_set_spool_location(spool_id, 0);
}

// ---------------------------------------------------------------------------
// Slot assignment management (called from UI task via enqueue_job)
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::clear_slot_assignment(int ams_id, int tray_slot) {
  // Clear all assignment-derived fields immediately (same set that
  // apply_cached_assignments_locked resets) so the UI renders the empty
  // slot on the very next interval tick without waiting for the HTTP job.
  // Also purge the cache entry so the next AMS poll doesn't re-stamp it.
  // The spool id is captured before clearing because Spoolman's unassign
  // endpoint is keyed by spool id, not by printer/ams/tray.
  int prev_spool_id = 0;
  lock_state();
  for (auto &unit : display_state_.ams_units) {
    if (unit.id != ams_id) continue;
    for (auto &tray : unit.trays) {
      if (tray.slot != tray_slot) continue;
      prev_spool_id        = tray.spool_id;
      tray.spool_id       = 0;
      tray.label_weight_g = 0.0f;
      tray.remaining_g    = 0.0f;
      tray.brand.clear();
      tray.subtype.clear();
      tray.color_name.clear();
      tray.material_type.clear();
      tray.color_hex.clear();
      break;
    }
    break;
  }
  cached_assignments_.erase(
    std::remove_if(cached_assignments_.begin(), cached_assignments_.end(),
      [&](const SlotAssignment &a) {
        return assignment_is_slot(a.ams_id, a.tray_id, ams_id, tray_slot);
      }),
    cached_assignments_.end());
  unlock_state();
  // Async HTTP call — runs on the HTTP task so the UI stays responsive.
  HttpJob job;
  job.kind = HttpJob::CLEAR_ASSIGNMENT;
  job.i1 = ams_id;
  job.i2 = tray_slot;
  job.i3 = prev_spool_id;
  enqueue_job(job);
}

void BambuddyAPIComponent::assign_spool_to_slot(int spool_id, int ams_id,
                                                int tray_slot) {
  if (spool_id <= 0) return;
  set_status("Assigning spool #" + std::to_string(spool_id) + "...");
  HttpJob job;
  job.kind = HttpJob::ASSIGN_SPOOL;
  job.i1 = spool_id;
  job.i2 = (ams_id << 8) | (tray_slot & 0xFF);  // pack ams_id + slot
  enqueue_job(job);
}

bool BambuddyAPIComponent::api_clear_assignment(const std::string &printer_id,
                                                 int ams_id, int tray_slot,
                                                 int spool_id) {
  if (printer_id.empty()) {
    ESP_LOGW(TAG, "api_clear_assignment: no printer selected");
    return false;
  }
  to_backend_slot(ams_id, tray_slot);
  char qpath[128];
  if (spoolman_inventory_) {
    if (spool_id <= 0) {
      ESP_LOGW(TAG, "api_clear_assignment: no spool id for Spoolman unassign "
                    "(printer %s AMS%d-T%d)", printer_id.c_str(), ams_id, tray_slot);
      return false;
    }
    // DELETE /api/v1/spoolman/inventory/slot-assignments/{spool_id}
    snprintf(qpath, sizeof(qpath), "/spoolman/inventory/slot-assignments/%d", spool_id);
  } else {
    // DELETE /api/v1/inventory/assignments/{printer_id}/{ams_id}/{tray_id}
    snprintf(qpath, sizeof(qpath), "/inventory/assignments/%s/%d/%d",
             printer_id.c_str(), ams_id, tray_slot);
  }
  std::string resp;
  bool ok = http_delete_api(qpath, resp);
  if (ok) {
    ESP_LOGI(TAG, "Cleared assignment: printer %s AMS%d-T%d",
             printer_id.c_str(), ams_id, tray_slot);
  } else {
    ESP_LOGW(TAG, "Failed to clear assignment: printer %s AMS%d-T%d",
             printer_id.c_str(), ams_id, tray_slot);
  }
  return ok;
}

// Extract each top-level JSON object from an array: "[{...},{...}]"
std::vector<std::string> BambuddyAPIComponent::json_array_objects(
    const std::string &json) {
  std::vector<std::string> result;
  size_t pos = 0;
  while (pos < json.size() && json[pos] != '[') pos++;
  if (pos >= json.size()) return result;
  pos++;
  while (pos < json.size()) {
    while (pos < json.size() && json[pos] != '{' && json[pos] != ']') pos++;
    if (pos >= json.size() || json[pos] == ']') break;
    int depth = 0;
    size_t start = pos;
    while (pos < json.size()) {
      if (json[pos] == '{') depth++;
      else if (json[pos] == '}') {
        depth--;
        if (depth == 0) {
          result.push_back(json.substr(start, pos - start + 1));
          pos++;
          break;
        }
      }
      pos++;
    }
  }
  return result;
}

void BambuddyAPIComponent::parse_printer_list(const std::string &json,
                                               std::vector<PrinterInfo> &out) {
  out.clear();
  for (const auto &obj : json_array_objects(json)) {
    PrinterInfo p;
    // API returns integer id — store as string for URL construction
    int id_int = parse_json_int(obj, "id", 0);
    if (id_int == 0) continue;
    p.id = std::to_string(id_int);
    p.name = parse_json_string(obj, "name");
    // bambuddy API uses "online"; fall back to "is_active" for older versions
    p.online = parse_json_bool(obj, "online", parse_json_bool(obj, "is_active", false));
    if (!p.name.empty()) out.push_back(p);
  }
}

// ---------------------------------------------------------------------------
// Satellite push — satellite → console
// ---------------------------------------------------------------------------

// Each console has its own sender task (ConsoleWorker); post_to_consoles()
// only queues. See the declaration in bambuddy_api.h.
void BambuddyAPIComponent::console_worker_trampoline(void *arg) {
  auto *w = static_cast<ConsoleWorker *>(arg);
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    w->self->drain_console(w);
  }
}

// Backoff bookkeeping after a send to w. Sender only (drain_console()).
void BambuddyAPIComponent::note_console_result(ConsoleWorker *w, bool ok) {
  const char *url = console_urls_[w->idx].c_str();
  if (ok) {
    if (w->fails >= CONSOLE_BACKOFF_AFTER) {
      ESP_LOGI(TAG, "Console %s reachable again", url);
      // It missed the weight while it was away — send the current one.
      weight_push_dirty_ = true;
    }
    w->fails = 0;
    w->last_ok_ms = millis();
    if (w->idx == 0) {
      // On the first successful push after boot, force-push the current
      // weight so the console immediately has a reading — even if it is 0 or
      // unchanged (the ESPHome delta filter would otherwise suppress
      // on_scale_reading() callbacks until the weight changes by ≥ 0.3 g).
      if (last_push_ok_ms_ == 0) {
        weight_push_dirty_ = true;
        ESP_LOGI(TAG, "First push OK — force-pushing initial weight");
      }
      last_push_ok_ms_ = millis();
    }
    return;
  }
  if (w->fails < 255) w->fails++;
  if (w->fails >= CONSOLE_BACKOFF_AFTER) {
    uint8_t steps = std::min<uint8_t>(w->fails - CONSOLE_BACKOFF_AFTER, 4);
    uint32_t wait = std::min(CONSOLE_BACKOFF_MIN_MS << steps, CONSOLE_BACKOFF_MAX_MS);
    w->retry_at_ms = millis() + wait;
    if (w->fails == CONSOLE_BACKOFF_AFTER)
      ESP_LOGW(TAG, "Console %s unreachable — retrying it every %u-%u s", url,
               (unsigned) (CONSOLE_BACKOFF_MIN_MS / 1000),
               (unsigned) (CONSOLE_BACKOFF_MAX_MS / 1000));
  }
}

// Sends everything queued for w, events first, until its mailbox is empty.
void BambuddyAPIComponent::drain_console(ConsoleWorker *w) {
  for (;;) {
    ConsolePush kind;
    ConsoleMsg m;
    uint32_t sent_capture_seq = 0;
    xSemaphoreTake(w->lock, portMAX_DELAY);
    if (!w->events.empty()) {
      kind = ConsolePush::EVENT;
      m = std::move(w->events.front());
      w->events.pop_front();
    } else if (w->weight_pending) {
      kind = ConsolePush::WEIGHT;
      m = {"/scale/weight", std::move(w->weight_body)};
      w->weight_pending = false;
      sent_capture_seq = w->weight_capture_seq;
    } else if (w->hb_pending) {
      kind = ConsolePush::HEARTBEAT;
      m = {"/scale/heartbeat", std::move(w->hb_body)};
      w->hb_pending = false;
    } else {
      xSemaphoreGive(w->lock);
      return;
    }
    xSemaphoreGive(w->lock);

    // Offline console in backoff: drop instead of waiting out its timeout.
    // The next heartbeat after retry_at_ms probes it again.
    if (w->fails >= CONSOLE_BACKOFF_AFTER && (int32_t) (millis() - w->retry_at_ms) < 0)
      continue;

    std::string resp;
    bool ok = http_post_direct(w->base + m.path, m.body, resp);
    note_console_result(w, ok);
    if (ok && sent_capture_seq != 0) {
      // This console has the capture result now. Clear it, unless a newer
      // one arrived meanwhile (that one goes out with the next push).
      xSemaphoreTake(w->lock, portMAX_DELAY);
      if (w->capture_seq == sent_capture_seq) {
        w->capture_done = false;
        w->capture_error = CAPTURE_ERROR_NONE;
        w->capture_seq = 0;
      }
      xSemaphoreGive(w->lock);
    }
    if (ok) {
      if (kind == ConsolePush::HEARTBEAT &&
          (!parse_json_string(resp, "cmd").empty() ||
           parse_json_bool(resp, "cancel_write", false))) {
        xSemaphoreTake(job_mutex_, portMAX_DELAY);
        if (console_cmd_resp_.empty()) console_cmd_resp_ = std::move(resp);
        xSemaphoreGive(job_mutex_);
      }
    } else if (kind == ConsolePush::EVENT) {
      ESP_LOGW(TAG, "Scale push %s to %s failed", m.path.c_str(),
               console_urls_[w->idx].c_str());
    } else if (kind == ConsolePush::WEIGHT) {
      // Retry it unless a newer reading is already waiting; once the console
      // is in backoff the retry is dropped above, and recovery re-sends.
      xSemaphoreTake(w->lock, portMAX_DELAY);
      if (!w->weight_pending) {
        w->weight_body = std::move(m.body);
        w->weight_pending = true;
        w->weight_capture_seq = sent_capture_seq;
      }
      xSemaphoreGive(w->lock);
    }
  }
}

void BambuddyAPIComponent::post_to_consoles(ConsolePush kind, const char *path,
                                             const std::string &body, uint32_t values_seq) {
  for (auto &wp : console_workers_) {
    ConsoleWorker *w = wp.get();
    xSemaphoreTake(w->lock, portMAX_DELAY);
    switch (kind) {
      case ConsolePush::WEIGHT: {
        // Add this console's own capture result (see ConsoleWorker). It is
        // attached here, when the body is built, not at send time: a body
        // built before the tare/calibrate carries the old values and must
        // not be reported as its result.
        if (w->capture_seq != 0 && millis() - w->capture_ms >= PENDING_SCALE_CMD_TTL_MS) {
          ESP_LOGD(TAG, "Console %s: capture result expired unsent",
                   console_urls_[w->idx].c_str());
          w->capture_done = false;
          w->capture_error = CAPTURE_ERROR_NONE;
          w->capture_seq = 0;
        }
        // A result newer than the body's values waits for the next push.
        const bool attach = w->capture_seq != 0 &&
                            static_cast<int32_t>(w->capture_seq - values_seq) <= 0;
        char fields[64];
        snprintf(fields, sizeof(fields), ",\"capture_done\":%s,\"capture_error\":%d",
                 attach && w->capture_done ? "true" : "false",
                 attach ? w->capture_error : CAPTURE_ERROR_NONE);
        w->weight_body = body;
        w->weight_body.insert(w->weight_body.size() - 1, fields);  // before the closing '}'
        w->weight_capture_seq = attach ? w->capture_seq : 0;
        w->weight_pending = true;
        break;
      }
      case ConsolePush::HEARTBEAT:
        w->hb_body = body;
        w->hb_pending = true;
        break;
      case ConsolePush::EVENT:
        if (w->events.size() >= CONSOLE_EVENT_QUEUE_MAX) {
          ESP_LOGW(TAG, "Console %s queue full — dropping %s",
                   console_urls_[w->idx].c_str(), w->events.front().path.c_str());
          w->events.pop_front();
        }
        w->events.push_back({path, body});
        break;
    }
    xSemaphoreGive(w->lock);
    if (w->task != nullptr)
      xTaskNotifyGive(w->task);
    else
      drain_console(w);  // no sender task — send in turn, as before
  }
}

void BambuddyAPIComponent::api_scale_push_weight(float grams, bool stable) {
  if (console_urls_.empty()) return;

  // Read the capture counter before the values. A tare/calibrate that
  // finishes after this point may not be in them, so post_to_consoles()
  // leaves its result for the next push (which it forces).
  const uint32_t values_seq = capture_seq_.load();
  lock_state();
  const float tare = tare_offset_;
  const float factor = calibration_factor_;
  unlock_state();

  // Apply tare and calibration before pushing so the console receives net grams.
  float net = (grams - tare) * factor;

  // post_to_consoles() adds capture_done (a tare/calibrate finished, and
  // these values are its result) and capture_error (why one was given up on)
  // per console, so each console gets each result exactly once.
  char body[300];
  snprintf(body, sizeof(body),
           "{\"weight_grams\":%.2f,\"stable\":%s,\"hostname\":\"%s\","
           "\"tare_offset\":%.2f,\"calibration_factor\":%.6f}",
           net, stable ? "true" : "false", esc(hostname_).c_str(),
           tare, factor);

  // Queued, not sent: each console's sender retries it on its own.
  post_to_consoles(ConsolePush::WEIGHT, "/scale/weight", body, values_seq);
  // Commands (tare/calibrate/write_tag) are delivered via heartbeat response,
  // not piggybacked here, so weight push stays a pure data channel.
}

void BambuddyAPIComponent::api_scale_push_heartbeat() {
  if (console_urls_.empty()) return;

  // sensor_ok lets the console tell "scale device online but its load cell
  // is dead/unplugged" (or a satellite without a load cell) from a working
  // scale, instead of showing a frozen weight as connected.
  char body[160];
  snprintf(body, sizeof(body), "{\"hostname\":\"%s\",\"sensor_ok\":%s}",
           esc(hostname_).c_str(), bool_str(scale_connected()).c_str());
  post_to_consoles(ConsolePush::HEARTBEAT, "/scale/heartbeat", body);
}

// Runs a tare/calibrate/set_calibration/write_tag command from a console's
// heartbeat response. Push task only (calibration and tare state live there).
void BambuddyAPIComponent::handle_scale_command(const std::string &resp) {
  // Sent as its own flag, alongside (or without) any command.
  if (parse_json_bool(resp, "cancel_write", false)) {
    const int spool_id = tag_write_.scale_cancelled();
    if (spool_id != 0) {
      ESP_LOGI(TAG, "Tag write for spool %d dropped: cancelled by the console", spool_id);
      set_status("Tag write cancelled");
    }
  }
  std::string cmd = parse_json_string(resp, "cmd");
  if (cmd == "tare") {
    ESP_LOGI(TAG, "Scale received tare command via heartbeat");
    local_tare();
  } else if (cmd == "calibrate") {
    float ref = parse_json_float(resp, "value", 0.0f);
    ESP_LOGI(TAG, "Scale received calibrate command via heartbeat (ref=%.1f g)", ref);
    // Once the reading settles, this saves to NVS and force-pushes the
    // recalibrated weight (which also carries the new factor to the console).
    if (ref > 0.0f) local_calibrate(ref);
  } else if (cmd == "set_calibration") {
    // Backend-driven calibration relayed by the console: adopt the values,
    // persist them, and force-push so the recalibrated weight is visible
    // immediately.
    static constexpr float kAbsent = -1e9f;
    float t = parse_json_float(resp, "tare",   kAbsent);
    float f = parse_json_float(resp, "factor", 0.0f);
    lock_state();
    if (t != kAbsent) tare_offset_ = t;
    if (f > 0.0f)     calibration_factor_ = f;
    unlock_state();
    save_calibration_nvs();
    ESP_LOGI(TAG, "Scale received set_calibration via heartbeat: tare=%.2f factor=%.6f",
             tare_offset_, calibration_factor_);
    weight_push_dirty_ = true;
  } else if (cmd == "write_tag") {
    std::string ndef_hex = parse_json_string(resp, "ndef_hex");
    int spool_id = parse_json_int(resp, "spool_id", 0);
    if (!ndef_hex.empty()) {
      ESP_LOGD(TAG, "Scale received write_tag cmd via heartbeat: spool_id=%d", spool_id);
      arm_pending_write(spool_id, hex_to_bytes(ndef_hex),
                        ndef_v2_from_hex(parse_json_string(resp, "ndef_v2_hex")));
    }
  }
}

void BambuddyAPIComponent::api_scale_push_nfc_scanned(const std::string &uid,
                                                        const std::string &tray_uuid,
                                                        int sak,
                                                        const std::string &tag_type,
                                                        const TagFilamentInfo &filament,
                                                        const std::string &tag_format,
                                                        const TagRawData &raw) {
  if (console_urls_.empty()) return;

  // Built as a std::string rather than a fixed char[]: the decoded filament
  // payload adds up to ~400 bytes of names and colours on top of the base
  // fields, which would silently truncate in the old 384-byte buffer.
  std::string body;
  body.reserve(640);
  body  = "{";
  body += "\"uid\":" + json_string(uid) + ",";
  body += "\"tray_uuid\":" + json_string(tray_uuid) + ",";
  body += "\"sak\":" + std::to_string(sak) + ",";
  body += "\"tag_type\":" + json_string(tag_type);
  // What the NDEF read found, so the console can tell a blank NTAG from one
  // holding data (Write vs Overwrite). Left out for a blank tag.
  if (!tag_format.empty()) body += ",\"tag_format\":" + json_string(tag_format);
  std::string filament_fields = tag_filament_json_fields(filament);
  if (!filament_fields.empty()) body += "," + filament_fields;
  // The tag's bytes, so the console can send them on to Bambuddy (#3657).
  // A console from before them takes at most 2,048 bytes and would refuse the
  // whole push, so the NDEF data is left out rather than lose the scan.
  if (!raw.raw_blocks.empty()) body += ",\"raw_blocks\":" + raw.raw_blocks;
  if (!raw.ndef_hex.empty() && body.size() + raw.ndef_hex.size() + 16 <= 2048)
    body += ",\"ndef_hex\":" + json_string(raw.ndef_hex);
  body += "}";

  if (filament.valid)
    ESP_LOGI(TAG, "Scale push nfc-scanned with %s payload: %s %s / %s",
             filament.format.c_str(), filament.material.c_str(),
             filament.subtype.c_str(), filament.color_name.c_str());

  post_to_consoles(ConsolePush::EVENT, "/scale/nfc/tag-scanned", body);
}

void BambuddyAPIComponent::api_scale_push_nfc_removed(const std::string &uid) {
  if (console_urls_.empty()) return;

  char body[128];
  snprintf(body, sizeof(body), "{\"uid\":\"%s\"}", esc(uid).c_str());

  post_to_consoles(ConsolePush::EVENT, "/scale/nfc/tag-removed", body);
}

void BambuddyAPIComponent::api_scale_push_write_result(int spool_id,
                                                         const std::string &uid,
                                                         bool success,
                                                         const std::string &msg) {
  if (console_urls_.empty()) return;

  char body[512];
  snprintf(body, sizeof(body),
           "{\"spool_id\":%d,\"uid\":\"%s\",\"success\":%s,\"message\":\"%s\"}",
           spool_id, esc(uid).c_str(), success ? "true" : "false",
           esc(msg).c_str());

  ESP_LOGI(TAG, "Scale pushing write-result to console: spool=%d uid=%s success=%d",
           spool_id, uid.c_str(), (int)success);
  post_to_consoles(ConsolePush::EVENT, "/scale/nfc/write-result", body);
}

// ---------------------------------------------------------------------------
// Console receive server — accepts pushes from the scale (port CONSOLE_PUSH_PORT)
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::start_console_server() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port      = CONSOLE_PUSH_PORT;
  cfg.stack_size       = 6144;
  cfg.max_uri_handlers = 8;
  // Its stack in PSRAM, like the HTTP task's: the handlers only parse a push
  // and update state, never touch flash, so they don't need internal RAM.
  if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0)
    cfg.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

  httpd_handle_t server = nullptr;
  esp_err_t err = httpd_start(&server, &cfg);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "console httpd_start failed: %s", esp_err_to_name(err));
    return;
  }
  console_server_handle_ = server;

  httpd_uri_t weight_uri  = {"/scale/weight",              HTTP_POST,
                              console_http_scale_weight,            this};
  httpd_uri_t hb_uri      = {"/scale/heartbeat",           HTTP_POST,
                              console_http_scale_heartbeat,         this};
  httpd_uri_t scan_uri    = {"/scale/nfc/tag-scanned",     HTTP_POST,
                              console_http_scale_nfc_scanned,       this};
  httpd_uri_t removed_uri = {"/scale/nfc/tag-removed",     HTTP_POST,
                              console_http_scale_nfc_removed,       this};
  httpd_uri_t wrres_uri   = {"/scale/nfc/write-result",    HTTP_POST,
                              console_http_scale_nfc_write_result,  this};

  httpd_register_uri_handler(server, &weight_uri);
  httpd_register_uri_handler(server, &hb_uri);
  httpd_register_uri_handler(server, &scan_uri);
  httpd_register_uri_handler(server, &removed_uri);
  httpd_register_uri_handler(server, &wrres_uri);

  ESP_LOGI(TAG, "Console receive server started on port %u "
           "(POST /scale/weight, /scale/heartbeat, /scale/nfc/tag-scanned, "
           "/scale/nfc/tag-removed, /scale/nfc/write-result)",
           (unsigned)CONSOLE_PUSH_PORT);
}

esp_err_t BambuddyAPIComponent::console_http_scale_weight(httpd_req_t *req) {
  auto *self = static_cast<BambuddyAPIComponent *>(req->user_ctx);

  std::string json;
  if (!read_req_body(req, json)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    return ESP_OK;
  }
  self->lock_state();
  self->last_scale_push_ms_ = millis();  // any scale→console message counts as "alive"
  self->unlock_state();

  // Weight comes from exactly one source. With a local load cell (or none),
  // a pushing scale's weight is acknowledged and ignored — its NFC events
  // are still accepted by the other handlers.
  if (self->scale_source_ != ScaleSource::REMOTE) {
    if (!self->remote_weight_ignored_logged_) {
      self->remote_weight_ignored_logged_ = true;
      ESP_LOGW(TAG, "Ignoring weight pushed by a scale device: this console's "
                    "scale: block is not type: remote");
    }
    return send_json(req, "{\"ok\":true}");
  }

  float grams   = parse_json_float(json, "weight_grams",       0.0f);
  bool  stable  = parse_json_bool (json, "stable",             false);
  // tare_offset and calibration_factor are sent by the scale on every weight
  // push so the console always has the current values.  Use a large sentinel
  // so a genuine 0.0 tare is still detected.
  static constexpr float kAbsent = -1e9f;
  float new_tare = parse_json_float(json, "tare_offset",       kAbsent);
  float new_cal  = parse_json_float(json, "calibration_factor", kAbsent);

  // Absent on a scale running older firmware, which applied commands at once.
  bool capture_done = parse_json_bool(json, "capture_done", true);
  int capture_error = (int) parse_json_float(json, "capture_error", 0.0f);

  self->lock_state();
  // Hold off the heartbeat's calibration sync until these values are reported.
  self->cal_report_jobs_++;
  // A tare/calibrate command was delivered to the scale and this push carries
  // its result — consume the ack flags. Any other push only carries the old
  // values, and a scale that never answers must not be credited with a result.
  bool ack_tare = false;
  bool ack_calibrate = false;
  const bool ack_expired =
      millis() - self->scale_cmd_delivered_ms_ >= PENDING_SCALE_CMD_TTL_MS;
  if (capture_error != CAPTURE_ERROR_NONE || ack_expired) {
    self->tare_ack_pending_ = false;
    self->calibrate_ack_pending_ = false;
  } else if (capture_done && new_tare != kAbsent) {
    ack_tare = self->tare_ack_pending_;
    ack_calibrate = self->calibrate_ack_pending_;
    self->tare_ack_pending_ = false;
    self->calibrate_ack_pending_ = false;
  }
  self->unlock_state();

  if (capture_error == CAPTURE_ERROR_NOT_SETTLED) {
    self->set_status("Scale not settling, try again");
  } else if (capture_error == CAPTURE_ERROR_NO_LOAD) {
    self->set_status("Place the reference weight first");
  } else if (ack_tare) {
    self->set_status("Tare applied");
  } else if (ack_calibrate) {
    self->set_status("Calibration applied");
  }

  // Sync tare from the scale.  POST set-tare to the backend when the offset
  // changed — or unconditionally right after a tare command (ack_tare): the
  // Bambuddy UI confirms completion by watching last_calibrated_at advance,
  // so even an unchanged offset (taring an already-empty scale) must be
  // reported or the UI times out after 15 s.
  if (new_tare != kAbsent &&
      (ack_tare || fabsf(new_tare - self->tare_offset_) > 0.5f)) {
    self->tare_offset_ = new_tare;
    HttpJob tj;
    tj.kind = HttpJob::UPDATE_TARE;
    tj.f1   = new_tare;
    self->enqueue_cal_report_job(tj);
    ESP_LOGI(TAG, "Console: reporting scale tare_offset %.2f to backend%s",
             new_tare, ack_tare ? " (tare command ack)" : "");
  }
  if (new_cal != kAbsent && new_cal > 0.0f &&
      (ack_calibrate || fabsf(new_cal - self->calibration_factor_) >
                            self->calibration_factor_ * 1e-4f)) {
    self->calibration_factor_ = new_cal;
    self->lock_state();
    self->display_state_.calibration_factor = new_cal;
    self->unlock_state();
    // Report the scale's new factor to the backend so the next heartbeat
    // response doesn't carry the stale value back and revert it on the scale.
    self->enqueue_factor_report(new_cal);
    ESP_LOGI(TAG, "Console: scale calibration_factor changed to %.6f — notifying backend",
             new_cal);
  }
  self->cal_report_jobs_--;

  // Reconstruct the scale's raw (pre-tare, pre-factor) reading so the backend
  // receives a usable raw_adc — its calibration UI computes
  //   factor = known_weight / (raw_adc - tare)
  // and rejects the request when raw_adc is 0 / equals the tare offset.
  //   net = (raw - tare) * factor  →  raw = net / factor + tare
  float eff_tare = (new_tare != kAbsent) ? new_tare : self->tare_offset_;
  float eff_cal  = (new_cal != kAbsent && new_cal > 0.0f)
                       ? new_cal
                       : self->calibration_factor_;
  int raw_adc = (eff_cal > 0.0f)
                    ? (int)lroundf(grams / eff_cal + eff_tare)
                    : 0;

  // Hand the reading to the console's single weight intake (UI + rate
  // limited report to Bambuddy).
  self->ingest_weight(grams, stable, raw_adc);

  // Weight push is data-only — commands are delivered via /scale/heartbeat.
  return send_json(req, "{\"ok\":true}");
}

esp_err_t BambuddyAPIComponent::console_http_scale_heartbeat(httpd_req_t *req) {
  auto *self = static_cast<BambuddyAPIComponent *>(req->user_ctx);

  std::string json;
  read_req_body(req, json);  // hostname is ignored; sensor_ok is used below
  // Older scale firmware doesn't send sensor_ok — treat as healthy.
  bool sensor_ok = parse_json_bool(json, "sensor_ok", true);

  self->lock_state();

  // Update scale presence timestamp + scale_ok flag. scale_ok must be set here
  // (not only in console_http_scale_weight) so the UI shows "scale connected"
  // as soon as the first heartbeat arrives, before any weight data is pushed.
  self->last_scale_push_ms_ = millis();
  self->remote_sensor_ok_   = sensor_ok;
  if (self->scale_source_ == ScaleSource::REMOTE) self->display_state_.scale_ok = sensor_ok;

  // Read and clear any pending console→scale command.
  std::string cmd        = self->pending_scale_cmd_;
  float       cmdval     = self->pending_scale_cmd_value_;
  std::string cmdpayload = self->pending_scale_cmd_payload_;
  uint32_t    cmd_age    = millis() - self->pending_scale_cmd_ms_;
  self->pending_scale_cmd_.clear();
  self->pending_scale_cmd_payload_.clear();
  // A tare/calibrate the Bambuddy UI has already given up on must not be
  // applied now — the platform may hold a spool by then.
  bool expired = (cmd == "tare" || cmd == "calibrate") && cmd_age > PENDING_SCALE_CMD_TTL_MS;
  // Tare handed to the scale: ack to the backend on the next weight push,
  // even if the offset value comes back unchanged (see tare_ack_pending_).
  if (cmd == "tare" && !expired) self->tare_ack_pending_ = true;
  if (cmd == "calibrate" && !expired) self->calibrate_ack_pending_ = true;
  if ((cmd == "tare" || cmd == "calibrate") && !expired) self->scale_cmd_delivered_ms_ = millis();
  self->unlock_state();
  // A cancel for a tag write travels as its own flag next to any command, so
  // a tare or calibration sync in the command slot can't displace it.
  const bool cancel_write = self->tag_write_.take_scale_cancel();
  if (cancel_write) ESP_LOGI(TAG, "Console: delivering cancel_write to scale via heartbeat");

  if (expired) {
    ESP_LOGW(TAG, "Console: dropping %s command queued %lu ms ago (older than %lu ms)",
             cmd.c_str(), (unsigned long) cmd_age, (unsigned long) PENDING_SCALE_CMD_TTL_MS);
    cmd.clear();
  }

  // Respond — include pending command if any.
  // Use std::string for write_tag so large NDEF hex payloads don't truncate.
  std::string out = cancel_write ? "{\"ok\":true,\"cancel_write\":true" : "{\"ok\":true";
  if (cmd == "tare") {
    ESP_LOGI(TAG, "Console: delivering tare command to scale via heartbeat");
    out += ",\"cmd\":\"tare\"";
  } else if (cmd == "calibrate") {
    char buf[48];
    snprintf(buf, sizeof(buf), ",\"cmd\":\"calibrate\",\"value\":%.2f", cmdval);
    ESP_LOGI(TAG, "Console: delivering calibrate command to scale via heartbeat (ref=%.1f g)", cmdval);
    out += buf;
  } else if (cmd == "set_calibration" && !cmdpayload.empty()) {
    ESP_LOGI(TAG, "Console: delivering set_calibration command to scale via heartbeat (%s)",
             cmdpayload.c_str());
    out += ",\"cmd\":\"set_calibration\"," + cmdpayload;
  } else if (cmd == "write_tag" && !cmdpayload.empty()) {
    ESP_LOGI(TAG, "Console: delivering write_tag command to scale via heartbeat (%zu payload bytes)",
             cmdpayload.size());
    out += ",\"cmd\":\"write_tag\"," + cmdpayload;
  }
  out += "}";
  return send_json(req, out.c_str());
}

esp_err_t BambuddyAPIComponent::console_http_scale_nfc_scanned(httpd_req_t *req) {
  auto *self = static_cast<BambuddyAPIComponent *>(req->user_ctx);

  std::string json;
  if (!read_req_body(req, json)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    return ESP_OK;
  }
  std::string uid      = parse_json_string(json, "uid");
  std::string tray_uuid = parse_json_string(json, "tray_uuid");
  int         sak      = parse_json_int(json, "sak", 0);
  std::string tag_type = parse_json_string(json, "tag_type");
  // Optional: the decoded filament payload.  Older scale firmware does not
  // send it — parse_tag_filament_json() then returns an invalid struct and the
  // console falls back to the generic placeholder exactly as before.
  TagFilamentInfo filament = parse_tag_filament_json(json);
  // Optional: what the scale's NDEF read found.  Older scale firmware leaves it
  // out, and the console then treats the tag as blank, as before.  Only the
  // NTAG formats on_tag_scanned() expects are taken.
  std::string tag_format = parse_json_string(json, "tag_format");
  if (tag_format != "ndef" && tag_format != "open_tag_3d") tag_format.clear();
  // Optional: the tag's bytes, passed on to Bambuddy as if read here.  Only
  // hex is taken; anything else is dropped rather than forwarded.
  // Held to what Bambuddy accepts, since a refused field costs the console a
  // second request: ndef_hex at most 888 bytes of hex, raw_blocks at most 16
  // {"<block>":"<32 hex>"} pairs.
  TagRawData raw;
  raw.ndef_hex = parse_json_string(json, "ndef_hex");
  if (raw.ndef_hex.size() > 2 * 888 || raw.ndef_hex.size() % 2 != 0 ||
      raw.ndef_hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
    raw.ndef_hex.clear();
  raw.raw_blocks = json_object_text(json, "raw_blocks");
  if (!valid_raw_blocks(raw.raw_blocks)) raw.raw_blocks.clear();

  if (uid.empty()) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "uid required");
    return ESP_OK;
  }

  ESP_LOGI(TAG, "Console received scale NFC tag-scanned: uid=%s filament=%s",
           uid.c_str(), filament.valid ? filament.detailed_type.c_str() : "-");

  self->lock_state();
  self->last_scale_push_ms_ = millis();
  self->unlock_state();

  // Route through the unified NFC path — identical to a locally-scanned tag.
  self->on_tag_scanned(uid, tray_uuid, sak, tag_type.empty() ? "unknown" : tag_type,
                       filament.valid ? &filament : nullptr, tag_format, &raw);
  // Override source AFTER on_tag_scanned() so write_tag commands are routed back
  // to the scale's PN532 rather than waiting on the console's reader.
  self->lock_state();
  self->last_tag_source_ = TagSource::SCALE;
  self->unlock_state();

  return send_json(req, "{\"ok\":true}");
}

esp_err_t BambuddyAPIComponent::console_http_scale_nfc_removed(httpd_req_t *req) {
  auto *self = static_cast<BambuddyAPIComponent *>(req->user_ctx);

  std::string json;
  if (!read_req_body(req, json)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    return ESP_OK;
  }
  std::string uid = parse_json_string(json, "uid");

  ESP_LOGI(TAG, "Console received scale NFC tag-removed: uid=%s", uid.c_str());

  self->lock_state();
  self->last_scale_push_ms_ = millis();
  self->unlock_state();

  self->on_tag_removed(uid);

  return send_json(req, "{\"ok\":true}");
}

esp_err_t BambuddyAPIComponent::console_http_scale_nfc_write_result(httpd_req_t *req) {
  auto *self = static_cast<BambuddyAPIComponent *>(req->user_ctx);

  std::string json;
  if (!read_req_body(req, json)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
    return ESP_OK;
  }
  int         spool_id = parse_json_int(json, "spool_id", 0);
  std::string uid      = parse_json_string(json, "uid");
  bool        success  = parse_json_bool(json, "success", false);
  std::string msg      = parse_json_string(json, "message");

  ESP_LOGI(TAG, "Console received scale write-result: spool=%d uid=%s success=%d msg=%s",
           spool_id, uid.c_str(), (int)success, msg.c_str());

  // Repeats of write_tag for this spool are stale until Bambuddy has the
  // result, and a copy not yet handed to the scale is taken back.
  self->tag_write_.result_ready(spool_id);
  self->show_tag_write_result(spool_id, uid, success, msg);
  self->lock_state();
  if (self->pending_scale_cmd_ == "write_tag") {
    self->pending_scale_cmd_.clear();
    self->pending_scale_cmd_payload_.clear();
  }
  self->unlock_state();

  // Relay to BamBuddy via the existing WRITE_RESULT path on the console's HTTP task.
  HttpJob job;
  job.kind = HttpJob::WRITE_RESULT;
  job.i1   = spool_id;
  job.s1   = uid;
  job.b1   = success;
  job.s2   = msg;
  self->enqueue_job(job);

  return send_json(req, "{\"ok\":true}");
}

// ---------------------------------------------------------------------------
// NVS calibration persistence (scale: type: local only)
// ---------------------------------------------------------------------------

static const char *NVS_NS      = "spoolbuddy";
static const char *NVS_TARE    = "tare_f";      // float bits (u32); old "tare_offset" (i32) abandoned
static const char *NVS_CAL     = "cal_factor";
static const char *NVS_OT3D_V2 = "ot3d_v2";     // u8: 1 = Bambuddy sends OpenTag3D v2

void BambuddyAPIComponent::load_ot3d_v2_nvs() {
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
  uint8_t v = 0;
  if (nvs_get_u8(h, NVS_OT3D_V2, &v) == ESP_OK) bambuddy_sends_v2_ = v != 0;
  nvs_close(h);
}

void BambuddyAPIComponent::note_bambuddy_sends_v2(bool sends) {
  // Called on the HTTP task, whose stack is in PSRAM: a flash write from there
  // aborts (the cache is off while flash is written), so loop() saves it.
  // Every write_tag repeat lands here; NVS is written only on a change.
  if (bambuddy_sends_v2_.exchange(sends) == sends) return;
  ESP_LOGI(TAG, "Bambuddy %s OpenTag3D v2", sends ? "sends" : "does not send");
  ot3d_v2_dirty_ = true;
}

void BambuddyAPIComponent::save_ot3d_v2_nvs() {
  if (!ot3d_v2_dirty_.exchange(false)) return;
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_u8(h, NVS_OT3D_V2, bambuddy_sends_v2_ ? 1 : 0);
  nvs_commit(h);
  nvs_close(h);
}

void BambuddyAPIComponent::load_calibration_nvs() {
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READONLY, &h);
  if (err == ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGI(TAG, "NVS namespace '%s' not found — using defaults", NVS_NS);
    return;
  }
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "NVS open failed: %s", esp_err_to_name(err));
    return;
  }
  uint32_t tare_bits = 0;
  if (nvs_get_u32(h, NVS_TARE, &tare_bits) == ESP_OK) {
    float f; memcpy(&f, &tare_bits, sizeof(f));
    tare_offset_ = f;
    local_cal_in_nvs_ = true;
  }
  uint32_t cal_bits = 0;
  if (nvs_get_u32(h, NVS_CAL, &cal_bits) == ESP_OK) {
    float f; memcpy(&f, &cal_bits, sizeof(f));
    if (f > 0.0f) calibration_factor_ = f;
    local_cal_in_nvs_ = true;
  }
  nvs_close(h);
  ESP_LOGI(TAG, "Calibration loaded from NVS: tare=%.2f factor=%.6f",
           tare_offset_, calibration_factor_);
}

// Callers include the HTTP task (calibration from the backend at registration
// or in a heartbeat, a tare or calibrate command), whose stack is in PSRAM. A
// flash write from such a task aborts: the cache is off while flash is written.
// So this only marks the values for saving, and loop() writes them.
void BambuddyAPIComponent::save_calibration_nvs() {
  local_cal_in_nvs_ = true;
  cal_nvs_dirty_ = true;
}

void BambuddyAPIComponent::write_calibration_nvs() {
  if (!cal_nvs_dirty_.exchange(false)) return;
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
    ESP_LOGW(TAG, "NVS open (rw) failed");
    return;
  }
  // The HTTP task changes these under the state lock; copy them as a pair.
  lock_state();
  const float tare = tare_offset_;
  const float factor = calibration_factor_;
  unlock_state();
  uint32_t tare_bits; memcpy(&tare_bits, &tare, sizeof(tare_bits));
  nvs_set_u32(h, NVS_TARE, tare_bits);
  uint32_t cal_bits; memcpy(&cal_bits, &factor, sizeof(cal_bits));
  nvs_set_u32(h, NVS_CAL, cal_bits);
  nvs_commit(h);
  nvs_close(h);
  ESP_LOGI(TAG, "Calibration saved to NVS: tare=%.2f factor=%.6f", tare, factor);
}

void BambuddyAPIComponent::parse_ams_data(const std::string &json,
                                           std::vector<AMSUnit> &out) {
  out.clear();
  // Response from GET /api/v1/printers/{id}/status has a top-level "ams" array.
  // Each unit has an "id", optional "temp"/"humidity", and a "tray" array.
  // Tray fields: id (slot), tray_color (RRGGBBAA 8 chars), tray_type, state
  // (see the state legend at the presence check in the tray loop below).
  // top-level tray_now = currently fed tray global ID (ams_id*4+slot), 254=ext, 255=none
  size_t ap = json.find("\"ams\"");
  if (ap == std::string::npos) return;
  ap = json.find('[', ap);
  if (ap == std::string::npos) return;
  size_t ae = ap;
  int d = 0;
  while (ae < json.size()) {
    if (json[ae] == '[') d++;
    else if (json[ae] == ']' && --d == 0) break;
    ae++;
  }
  std::string ams_json = json.substr(ap, ae - ap + 1);
  for (const auto &uobj : json_array_objects(ams_json)) {
    AMSUnit unit;
    unit.id = parse_json_int(uobj, "id", 0);
    unit.temp = parse_json_float(uobj, "temp", 0.0f);
    unit.humidity = parse_json_int(uobj, "humidity", 0);
    // Drying: dry_time is minutes remaining (>0 = timer set). Bambuddy flags
    // dry_countdown_stalled when a timer is set but not ticking (never
    // started / paused), which must not count as drying. dry_status (bits of
    // the firmware info word) is only filled on Bambuddy's websocket, not on
    // this REST payload, so it is still honoured but usually reads 0.
    {
      int dry_status = parse_json_int(uobj, "dry_status", 0);
      unit.drying = !parse_json_bool(uobj, "dry_countdown_stalled", false) &&
                    (parse_json_int(uobj, "dry_time", 0) > 0 ||
                     (dry_status >= 1 && dry_status <= 3));  // Checking/Drying/Cooling
    }
    // Nozzle assignment is NOT in the per-unit JSON object; it comes from the
    // top-level ams_extruder_map dict parsed in api_get_ams() after this call.
    // Default to -1 (unknown); api_get_ams() will overwrite it.
    unit.nozzle = -1;
    // Derive a display name. is_ams_ht marks the single-slot HT dryer.
    unit.is_ht = parse_json_bool(uobj, "is_ams_ht", false);
    if (unit.is_ht) {
      unit.name = "AMS HT";
    } else {
      unit.name = "AMS " + std::to_string(unit.id + 1);
    }
    // Find "tray" array within this unit
    size_t tp = uobj.find("\"tray\"");
    if (tp != std::string::npos) {
      tp = uobj.find('[', tp);
      if (tp != std::string::npos) {
        size_t te = tp;
        int td = 0;
        while (te < uobj.size()) {
          if (uobj[te] == '[') td++;
          else if (uobj[te] == ']' && --td == 0) break;
          te++;
        }
        std::string trays_json = uobj.substr(tp, te - tp + 1);
        for (const auto &tobj : json_array_objects(trays_json)) {
          AMSTray tray;
          tray.slot          = parse_json_int(tobj, "id", 0);
          int state          = parse_json_int(tobj, "state", 0);
          tray.material_type = parse_json_string(tobj, "tray_type");
          // tray_color is RRGGBBAA — take first 6 chars as RGB hex
          std::string color8 = parse_json_string(tobj, "tray_color");
          if (color8.size() >= 6)
            tray.color_hex = color8.substr(0, 6);
          tray.nozzle_temp_min = parse_json_int(tobj, "nozzle_temp_min", 0);
          tray.nozzle_temp_max = parse_json_int(tobj, "nozzle_temp_max", 0);
          tray.spool_id        = parse_json_int(tobj, "spool_id", 0);
          // Bambu AMS tray states — rather than maintaining an allowlist of
          // "present" values, exclude the known "no spool" states and treat
          // everything else as occupied:
          //   0  = empty slot
          //   9  = empty slot (alternate empty state observed in firmware)
          //  11  = loaded / RFID recognised (Bambu-brand spool)
          //  27  = present / staged (spool seated but not the active filament,
          //        or third-party spool without full RFID data)
          // Additional transient states (reading, unloading, …) also indicate
          // a spool is physically present. Fall back to checking material data
          // so any undocumented state with populated fields is caught too.
          bool state_present = (state != 0 && state != 9);
          bool data_present  = !tray.material_type.empty() &&
                               !color8.empty() && color8 != "00000000";
          tray.present = state_present || data_present;
          unit.trays.push_back(tray);
        }
      }
    }
    // Pad to the unit's slot count (HT has a single slot) so the UI can index
    // without bounds checks.
    int want_slots = unit.is_ht ? 1 : 4;
    while ((int)unit.trays.size() < want_slots) {
      AMSTray empty;
      empty.slot = (int)unit.trays.size();
      unit.trays.push_back(empty);
    }
    out.push_back(unit);
  }

  // Parse top-level "vt_tray" array — external/bypass spool holders.
  // Each entry is a single spool slot (not a 4-slot AMS), identified by
  // id 254/255 in Bambu firmware. Named "Ext 1", "Ext 2", …
  {
    size_t vp = json.find("\"vt_tray\"");
    if (vp != std::string::npos) {
      vp = json.find('[', vp);
      if (vp != std::string::npos) {
        size_t ve = vp;
        int vd = 0;
        while (ve < json.size()) {
          if (json[ve] == '[') vd++;
          else if (json[ve] == ']' && --vd == 0) break;
          ve++;
        }
        std::string vt_json = json.substr(vp, ve - vp + 1);
        int vt_idx = 0;
        for (const auto &tobj : json_array_objects(vt_json)) {
          AMSUnit unit;
          unit.is_vt  = true;
          unit.id     = parse_json_int(tobj, "id", 254 + vt_idx);
          unit.nozzle = -1;   // no fixed nozzle assignment for external trays
          unit.name   = "Ext " + std::to_string(vt_idx + 1);
          unit.temp   = 0.0f;
          unit.humidity = 0;

          AMSTray tray;
          tray.slot = 0;
          std::string tray_type = parse_json_string(tobj, "tray_type");
          std::string color8    = parse_json_string(tobj, "tray_color");
          tray.material_type    = tray_type;
          if (color8.size() >= 6)
            tray.color_hex = color8.substr(0, 6);
          tray.nozzle_temp_min  = parse_json_int(tobj, "nozzle_temp_min", 0);
          tray.nozzle_temp_max  = parse_json_int(tobj, "nozzle_temp_max", 0);
          tray.spool_id         = parse_json_int(tobj, "spool_id", 0);
          // Consider the slot occupied when a material type is reported and the
          // colour is not the all-zero placeholder "00000000".
          tray.present = !tray_type.empty() &&
                         !color8.empty() && color8 != "00000000";
          unit.trays.push_back(tray);
          out.push_back(unit);
          vt_idx++;
        }
      }
    }
  }

  // Enforce a stable display order regardless of how the printer reports its
  // units: regular AMS first, then the AMS HT dryer, then external/VT spools.
  // The "ams" JSON array can interleave the HT unit among the regular AMS
  // units; this pins it after them.  stable_sort keeps the existing relative
  // order within each category (AMS 1, AMS 2, …; Ext 1, Ext 2, …).
  auto order_key = [](const AMSUnit &u) -> int {
    if (u.is_vt) return 2;  // external / bypass spools last
    if (u.is_ht) return 1;  // AMS HT dryer in the middle
    return 0;               // regular AMS units first
  };
  std::stable_sort(out.begin(), out.end(),
                   [&](const AMSUnit &a, const AMSUnit &b) {
                     return order_key(a) < order_key(b);
                   });
}

// ---------------------------------------------------------------------------
// Utility helpers
// ---------------------------------------------------------------------------

bool BambuddyAPIComponent::is_network_ready() {
  esp_netif_ip_info_t ip_info;
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (!netif) return false;
  if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) return false;
  return ip_info.ip.addr != 0;
}

void BambuddyAPIComponent::ensure_device_id() {
  if (!device_id_.empty()) return;
  // Derive from WiFi MAC address
  uint8_t mac[6];
  esp_wifi_get_mac(WIFI_IF_STA, mac);
  char id[32];
  snprintf(id, sizeof(id), "sb-%02x%02x%02x%02x%02x%02x",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  device_id_ = id;
  ESP_LOGI(TAG, "Device ID derived from MAC: %s", device_id_.c_str());
}

std::string BambuddyAPIComponent::get_ip_address() {
  esp_netif_ip_info_t ip_info;
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
    char buf[16];
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip_info.ip));
    return std::string(buf);
  }
  return "unknown";
}

// ---------------------------------------------------------------------------
// Minimal JSON helpers (no external library dependency)
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Filament payload transport (scale -> console)
//
// The scale decodes the tag itself; without these two helpers only the UID
// crossed the wire and the console fell back to a generic PLA/1000 g spool.
// Keys are prefixed ("filament_") so they cannot collide with the surrounding
// envelope fields, and every field is optional on the receiving side.  The
// console also accepts the "bambu_*" keys of scales from before OpenTag3D
// decoding; a push from an even older scale (no payload keys at all) gives an
// invalid struct -> unchanged placeholder behaviour.  Note the reverse
// direction: a console older than this build ignores "filament_*" keys, so a
// tag scanned on an updated scale falls back to the placeholder there.
// ---------------------------------------------------------------------------
std::string BambuddyAPIComponent::tag_filament_json_fields(const TagFilamentInfo &tf) {
  if (!tf.valid) return "";
  std::string js;
  js.reserve(400);
  js += "\"filament_valid\":true,";
  js += "\"filament_format\":" + json_string(tf.format) + ",";
  js += "\"filament_brand\":" + json_string(tf.brand) + ",";
  js += "\"filament_material\":" + json_string(tf.material) + ",";
  js += "\"filament_detailed_type\":" + json_string(tf.detailed_type) + ",";
  js += "\"filament_subtype\":" + json_string(tf.subtype) + ",";
  js += "\"filament_variant_id\":" + json_string(tf.variant_id) + ",";
  js += "\"filament_material_id\":" + json_string(tf.material_id) + ",";
  js += "\"filament_color_hex\":" + json_string(tf.color_hex) + ",";
  js += "\"filament_color_name\":" + json_string(tf.color_name) + ",";
  js += "\"filament_spool_weight\":" + std::to_string(tf.spool_weight) + ",";
  js += "\"filament_core_weight\":" + std::to_string(tf.core_weight) + ",";
  char dia[16];
  snprintf(dia, sizeof(dia), "%.2f", tf.diameter);
  js += "\"filament_diameter\":" + std::string(dia) + ",";
  js += "\"filament_nozzle_temp_min\":" + std::to_string(tf.nozzle_temp_min) + ",";
  js += "\"filament_nozzle_temp_max\":" + std::to_string(tf.nozzle_temp_max) + ",";
  js += "\"filament_bed_temp\":" + std::to_string(tf.bed_temp) + ",";
  js += "\"filament_drying_temp\":" + std::to_string(tf.drying_temp) + ",";
  js += "\"filament_drying_time\":" + std::to_string(tf.drying_time);
  return js;
}

TagFilamentInfo BambuddyAPIComponent::parse_tag_filament_json(const std::string &json) {
  TagFilamentInfo tf;
  // Current keys are "filament_*"; scales from before OpenTag3D decoding send
  // the same fields as "bambu_*".  Pick whichever set the push carries.
  std::string pfx;
  if (parse_json_bool(json, "filament_valid", false))   pfx = "filament_";
  else if (parse_json_bool(json, "bambu_valid", false)) pfx = "bambu_";
  else return tf;  // no payload — stays invalid
  auto str = [&](const char *k) { return parse_json_string(json, pfx + k); };
  auto u16 = [&](const char *k) { return (uint16_t) parse_json_int(json, pfx + k, 0); };

  tf.format          = str("format");
  // Older scales only ever decoded (and pushed) Bambu tags.
  if (tf.format.empty()) tf.format = "bambu_lab";
  tf.brand           = str("brand");
  tf.material        = str("material");
  tf.detailed_type   = str("detailed_type");
  tf.subtype         = str("subtype");
  tf.variant_id      = str("variant_id");
  tf.material_id     = str("material_id");
  tf.color_hex       = str("color_hex");
  tf.color_name      = str("color_name");
  tf.spool_weight    = u16("spool_weight");
  tf.core_weight     = u16("core_weight");
  tf.diameter        = parse_json_float(json, pfx + "diameter", 0.0f);
  tf.nozzle_temp_min = u16("nozzle_temp_min");
  tf.nozzle_temp_max = u16("nozzle_temp_max");
  tf.bed_temp        = u16("bed_temp");
  tf.drying_temp     = u16("drying_temp");
  tf.drying_time     = u16("drying_time");
  // A payload without a material is useless downstream: api_create_spool_from_tag()
  // requires it, so refuse it here rather than creating a half-empty spool.
  tf.valid = !tf.material.empty();
  return tf;
}

// The JSON object a key holds, as text ("{...}"), or "" when the key is
// missing or holds anything else.  Braces inside strings are skipped.
static std::string json_object_text(const std::string &json, const std::string &key) {
  std::string needle = "\"" + key + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos) return "";
  pos += needle.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) pos++;
  if (pos >= json.size() || json[pos] != '{') return "";
  int depth = 0;
  bool in_string = false;
  for (size_t i = pos; i < json.size(); i++) {
    char c = json[i];
    if (in_string) {
      if (c == '\\') i++;
      else if (c == '"') in_string = false;
    } else if (c == '"') {
      in_string = true;
    } else if (c == '{') {
      depth++;
    } else if (c == '}' && --depth == 0) {
      return json.substr(pos, i - pos + 1);
    }
  }
  return "";
}

// {"<block 0-63>":"<32 hex>",...} with 1-16 entries, exactly as this firmware
// writes it and Bambuddy's TagScannedRequest accepts it; nothing else.
static bool valid_raw_blocks(const std::string &obj) {
  if (obj.size() < 2 || obj.front() != '{' || obj.back() != '}') return false;
  size_t pos = 1;
  int entries = 0;
  while (pos < obj.size() - 1) {
    if (entries > 0) {
      if (obj[pos] != ',') return false;
      pos++;
    }
    if (obj[pos++] != '"') return false;
    size_t digits = 0;
    int block = 0;
    while (pos < obj.size() && isdigit((unsigned char) obj[pos]) && digits < 2) {
      block = block * 10 + (obj[pos++] - '0');
      digits++;
    }
    if (digits == 0 || block > 63 || pos + 2 > obj.size() || obj.compare(pos, 3, "\":\"") != 0)
      return false;
    pos += 3;
    for (int i = 0; i < 32; i++, pos++)
      if (pos >= obj.size() || !isxdigit((unsigned char) obj[pos])) return false;
    if (pos >= obj.size() || obj[pos++] != '"') return false;
    if (++entries > 16) return false;
  }
  return entries > 0 && pos == obj.size() - 1;
}

TagFilamentInfo BambuddyAPIComponent::parse_backend_tag_data(const std::string &resp) {
  TagFilamentInfo tf;
  const std::string data = json_object_text(resp, "tag_data");
  if (data.empty()) return tf;
  // Bambuddy's tag_format, in this firmware's names where it has one
  const std::string format = parse_json_string(resp, "tag_format");
  if (format == "bambu")                 tf.format = "bambu_lab";
  else if (format == "opentag3d")        tf.format = "open_tag_3d";
  else if (format == "openspool")        tf.format = "openspool";
  else if (format.rfind("filaman", 0) == 0) tf.format = "filaman";
  else return tf;
  auto str = [&](const char *k) { return parse_json_string(data, k); };
  auto u16 = [&](const char *k) {
    int v = parse_json_int(data, k, 0);
    return (uint16_t) (v > 0 && v <= 65535 ? v : 0);
  };
  tf.material      = str("material");
  tf.subtype       = str("subtype");
  tf.detailed_type = tf.subtype.empty() ? tf.material : tf.material + " " + tf.subtype;
  tf.brand         = str("brand");
  tf.color_name    = str("color_name");
  const std::string rgba = str("rgba");
  tf.color_hex     = rgba.size() >= 6 ? rgba.substr(0, 6) : "";
  tf.material_id   = str("slicer_filament");
  tf.variant_id    = str("variant_id");
  tf.spool_weight  = u16("label_weight");
  tf.core_weight   = u16("core_weight");
  tf.diameter      = parse_json_float(data, "diameter", 0.0f);
  tf.nozzle_temp_min = u16("nozzle_temp_min");
  tf.nozzle_temp_max = u16("nozzle_temp_max");
  tf.drying_temp   = u16("drying_temp");
  tf.drying_time   = u16("drying_time");
  tf.slicer_name   = str("slicer_filament_name");
  tf.extra_colors  = str("extra_colors");
  tf.effect_type   = str("effect_type");
  const int catalog_id = parse_json_int(data, "core_weight_catalog_id", 0);
  tf.core_weight_catalog_id = catalog_id > 0 ? catalog_id : 0;
  if (rgba.size() == 8) tf.rgba = rgba;
  tf.valid = !tf.material.empty();
  return tf;
}

void BambuddyAPIComponent::merge_tag_filament(TagFilamentInfo &decoded, const TagFilamentInfo &local) {
  if (!local.valid || local.format != decoded.format) return;
  // The same tag read twice: what Bambuddy left out, this reader may know
  auto keep = [](std::string &to, const std::string &from) { if (to.empty()) to = from; };
  auto keep_n = [](uint16_t &to, uint16_t from) { if (to == 0) to = from; };
  keep(decoded.brand, local.brand);
  keep(decoded.subtype, local.subtype);
  keep(decoded.variant_id, local.variant_id);
  keep(decoded.material_id, local.material_id);
  keep(decoded.color_hex, local.color_hex);
  keep(decoded.color_name, local.color_name);
  keep_n(decoded.spool_weight, local.spool_weight);
  keep_n(decoded.core_weight, local.core_weight);
  keep_n(decoded.nozzle_temp_min, local.nozzle_temp_min);
  keep_n(decoded.nozzle_temp_max, local.nozzle_temp_max);
  keep_n(decoded.bed_temp, local.bed_temp);  // not in Bambuddy's prefill
  keep_n(decoded.drying_temp, local.drying_temp);
  keep_n(decoded.drying_time, local.drying_time);
  if (decoded.diameter <= 0.0f) decoded.diameter = local.diameter;
  if (decoded.detailed_type.empty() || decoded.subtype == local.subtype)
    keep(decoded.detailed_type, local.detailed_type);
  // How the tag was written is only known to the reader that read it
  decoded.version  = local.version;
  decoded.capacity = local.capacity;
  decoded.cc_copy  = local.cc_copy;
}

std::string BambuddyAPIComponent::json_string(const std::string &s) {
  std::string out = "\"";
  for (char c : s) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if ((unsigned char)c < 0x20) {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", (unsigned char)c);
          out += esc;
        } else {
          out += c;
        }
    }
  }
  out += "\"";
  return out;
}

// Flat key-based JSON value extractor: finds the first occurrence of "key"
// anywhere in the input (including nested objects) and returns its raw value.
static std::string extract_value(const std::string &json,
                                 const std::string &key) {
  std::string needle = "\"" + key + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos) return "";
  pos += needle.size();
  // skip whitespace and colon
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':'))
    pos++;
  if (pos >= json.size()) return "";

  if (json[pos] == '"') {
    // string value
    pos++;
    std::string val;
    while (pos < json.size() && json[pos] != '"') {
      if (json[pos] == '\\') pos++;  // skip escape prefix
      if (pos < json.size()) val += json[pos++];
    }
    return val;
  } else if (json[pos] == 't' || json[pos] == 'f') {
    // boolean
    return (json[pos] == 't') ? "true" : "false";
  } else if (json[pos] == 'n') {
    return "null";
  } else {
    // number
    size_t end = pos;
    while (end < json.size() && json[end] != ',' && json[end] != '}' &&
           json[end] != ' ')
      end++;
    return json.substr(pos, end - pos);
  }
}

std::string BambuddyAPIComponent::parse_json_string(const std::string &json,
                                                     const std::string &key) {
  std::string val = extract_value(json, key);
  if (val == "null") return "";
  return val;
}

bool BambuddyAPIComponent::parse_json_bool(const std::string &json,
                                            const std::string &key,
                                            bool default_val) {
  std::string val = extract_value(json, key);
  if (val == "true") return true;
  if (val == "false") return false;
  return default_val;
}

float BambuddyAPIComponent::parse_json_float(const std::string &json,
                                              const std::string &key,
                                              float default_val) {
  std::string val = extract_value(json, key);
  if (val.empty() || val == "null") return default_val;
  return strtof(val.c_str(), nullptr);
}

int BambuddyAPIComponent::parse_json_int(const std::string &json,
                                          const std::string &key,
                                          int default_val) {
  std::string val = extract_value(json, key);
  if (val.empty() || val == "null") return default_val;
  return (int)strtol(val.c_str(), nullptr, 10);
}

// ---------------------------------------------------------------------------
// NFC picker — fetch recent spools, link/unlink tag, create spool from tag
// ---------------------------------------------------------------------------

// The inventory list can be large, so stream the response instead of buffering
// it whole: read the body in chunks and brace-match one top-level spool object at
// a time. Peak memory is one object, regardless of how many spools the backend
// returns. on_object returns true to stop reading early.
bool BambuddyAPIComponent::stream_spool_objects(
    const std::string &path,
    const std::function<bool(const std::string &)> &on_object, bool *complete) {
  if (complete != nullptr) *complete = false;
  // Streaming brace matcher: capture each top-level {...} object, ignoring the
  // enclosing array and any braces inside JSON strings.
  std::string obj;
  int  depth = 0;
  bool in_str = false, esc = false, capturing = false, stop = false;
  bool started = false;
  const std::function<void(const char *, int)> on_data = [&](const char *buf, int len) {
    started = true;
    arch_feed_wdt();
    for (int i = 0; i < len && !stop; i++) {
      char c = buf[i];
      if (in_str) {
        if (capturing) obj.push_back(c);
        if (esc)            esc = false;
        else if (c == '\\') esc = true;
        else if (c == '"')  in_str = false;
        continue;
      }
      if (c == '"') { in_str = true; if (capturing) obj.push_back(c); continue; }
      if (c == '{') {
        if (depth == 0) { capturing = true; obj.clear(); }
        depth++; obj.push_back(c); continue;
      }
      if (c == '}') {
        if (depth > 0) depth--;
        obj.push_back(c);
        if (depth == 0 && capturing) { capturing = false; stop = on_object(obj); obj.clear(); }
        continue;
      }
      if (capturing) obj.push_back(c);
    }
    // Guard against a malformed (never-closing) object growing without bound.
    // A spool is about 1 KB plus 240 bytes for each of its K-profiles.
    if (capturing && obj.size() > 32768) {
      capturing = false; obj.clear(); depth = 0; in_str = false; esc = false;
    }
  };

  // Over the connection the polls keep open: the TLS handshake of a new one
  // takes the ESP32 over a second. After a stop the rest is received and
  // dropped, to keep that connection.
  std::string body;
  const bool ok = http_request(HTTP_METHOD_GET, backend_url_for("/api/v1", path), "", body, 8000,
                               true, false, nullptr, &on_data);
  if (complete != nullptr) *complete = ok && !stop;
  return ok || started;
}

// Streams the list (see stream_spool_objects) and keeps only the 9 highest ids
// that don't have a tag yet, so peak memory stays at the 9 kept summaries.
void BambuddyAPIComponent::api_get_recent_spools() {
  auto finish = [&](std::vector<SpoolSummary> &&result) {
    std::sort(result.begin(), result.end(),
              [](const SpoolSummary &a, const SpoolSummary &b) { return a.id > b.id; });
    ESP_LOGD(TAG, "api_get_recent_spools: %d spool(s) (streamed)", (int)result.size());
    lock_state();
    display_state_.recent_spools_loading = false;
    // Only bump the generation (and so only trigger the picker grid's
    // rebuild) when the fetch actually changed something — a poll landing
    // on an unchanged list is the common case, not the exception.
    if (display_state_.recent_spools != result) {
      display_state_.recent_spools = std::move(result);
      display_state_.recent_spools_generation++;
    }
    unlock_state();
  };

  // Insert into the kept set, replacing the lowest id once we hold 9.
  std::vector<SpoolSummary> top;
  auto consider = [&](const std::string &obj) {
    int id = parse_json_int(obj, "id", 0);
    if (id <= 0) return;
    if (!parse_json_string(obj, "tag_uid").empty()) return;  // skip tagged spools
    // Spoolman keeps a single tag value: a Bambu tag linked with both ids is
    // stored (and read back) as tray_uuid only, leaving tag_uid empty. Locally a
    // spool with only a tray_uuid (AMS RFID) can still take an NFC tag, so this
    // check is Spoolman-only.
    if (spoolman_inventory_ && !parse_json_string(obj, "tray_uuid").empty()) return;
    SpoolSummary ss;
    ss.id       = id;
    ss.material = parse_json_string(obj, "material");
    ss.brand    = parse_json_string(obj, "brand");
    std::string rgba = parse_json_string(obj, "rgba");
    ss.color_hex = (rgba.size() >= 6) ? rgba.substr(0, 6) : "";
    if (top.size() < 9) { top.push_back(std::move(ss)); return; }
    size_t lo = 0;
    for (size_t k = 1; k < top.size(); k++)
      if (top[k].id < top[lo].id) lo = k;
    if (ss.id > top[lo].id) top[lo] = std::move(ss);
  };

  bool ok = stream_spool_objects(
      spoolman_inventory_ ? "/spoolman/inventory/spools" : "/inventory/spools",
      [&](const std::string &obj) { consider(obj); return false; });
  finish(ok ? std::move(top) : std::vector<SpoolSummary>{});
}

// ---------------------------------------------------------------------------
// Storage locations. Locations are few (one per shelf/bin), so unlike the
// spool list above this fetches and parses the whole response in one shot via
// the same json_array_objects() helper used for the (similarly small) printer
// list.
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::api_get_locations() {
  std::string resp;
  if (!http_get_api("/inventory/locations", resp)) {
    ESP_LOGW(TAG, "api_get_locations: GET failed");
    lock_state();
    display_state_.storage_locations_loading = false;
    unlock_state();
    return;
  }
  std::vector<StorageLocation> locations;
  for (const auto &obj : json_array_objects(resp)) {
    StorageLocation loc;
    loc.id          = parse_json_int(obj, "id", 0);
    if (loc.id <= 0) continue;
    // The path of a location inside others ("Garage / Rack 1 / Shelf 2"), else
    // the same as the name. Bambuddy before 1.4.2 doesn't send it.
    loc.name        = parse_json_string(obj, "path");
    if (loc.name.empty()) loc.name = parse_json_string(obj, "name");
    loc.identifier  = parse_json_string(obj, "identifier");
    loc.spool_count = parse_json_int(obj, "spool_count", 0);
    locations.push_back(std::move(loc));
  }
  ESP_LOGD(TAG, "api_get_locations: %d location(s)", (int)locations.size());
  lock_state();
  display_state_.storage_locations_loading = false;
  // Only bump the generation when the fetch actually changed something —
  // the UI (storage_locations_changed) rebuilds the lists on screen on a
  // bump, which is wasted heap churn on a periodic poll (printer/AMS poll
  // cadence) that lands on an unchanged list far more often than not.
  if (display_state_.storage_locations != locations) {
    display_state_.storage_locations = std::move(locations);
    display_state_.storage_locations_generation++;
    // Renamed or moved, or the spool was read before the first list.
    auto &fi = display_state_.current_filament;
    for (const auto &loc : display_state_.storage_locations)
      if (loc.id == fi.location_id) fi.storage_location = loc.name;
  }
  unlock_state();
}

std::string BambuddyAPIComponent::find_conflicting_location(const std::string &uid,
                                                              int exclude_location_id) {
  std::string name;
  lock_state();
  for (const auto &loc : display_state_.storage_locations) {
    if (loc.id == exclude_location_id) continue;
    if (!loc.identifier.empty() && loc.identifier == uid) { name = loc.name; break; }
  }
  unlock_state();
  return name;
}

void BambuddyAPIComponent::api_link_location_tag(int location_id, const std::string &uid) {
  std::ostringstream js;
  js << "{\"identifier\":" << json_string(uid) << "}";
  char path[48];
  snprintf(path, sizeof(path), "/inventory/locations/%d", location_id);
  std::string resp;
  bool ok = http_patch_api(path, js.str(), resp);
  if (!ok) {
    ESP_LOGW(TAG, "api_link_location_tag %d %s: failed", location_id,
             uid.empty() ? "unlink" : "link");
    set_status(uid.empty() ? "Unlink failed" : "Location link failed");
    return;
  }
  set_status(uid.empty() ? "Location unlinked" : "Location linked");
  // Refresh the cache so the Settings list and the scan-time identifier
  // lookup both see the change immediately.
  api_get_locations();
}

void BambuddyAPIComponent::api_link_location_tag_checked(int location_id, const std::string &uid,
                                                          const std::string &tray_uuid) {
  std::string resp;
  bool found = false;
  if (spoolman_inventory_) {
    // Bambuddy's by-tag route only searches its local spool table, so with
    // Spoolman it can never find a spool. Scan the Spoolman list instead. A
    // Spoolman spool holds a single tag value that reads back as either tag_uid
    // or tray_uuid (the latter wins when a Bambu tag was linked), so compare both.
    stream_spool_objects("/spoolman/inventory/spools", [&](const std::string &obj) {
      std::string spool_uid  = parse_json_string(obj, "tag_uid");
      std::string spool_tray = parse_json_string(obj, "tray_uuid");
      if ((!spool_uid.empty() && spool_uid == uid) ||
          (!spool_tray.empty() && spool_tray == tray_uuid)) {
        resp = obj;
        found = true;
      }
      return found;
    });
  } else {
    // GET /inventory/spools/by-tag is a plain read-only inventory lookup — no
    // scan-report side effect on the backend, unlike POST /nfc/tag-scanned —
    // so it's safe to use purely as a "does a spool already own this tag?"
    // check ahead of the location PATCH.
    found = http_get_api("/inventory/spools/by-tag?tag_uid=" + uid, resp);
  }
  if (found) {
    std::string material   = parse_json_string(resp, "material");
    std::string color_name = parse_json_string(resp, "color_name");
    int spool_id = parse_json_int(resp, "id", 0);
    std::string label = material;
    if (!label.empty() && !color_name.empty()) label += " " + color_name;
    if (label.empty() && spool_id > 0) label = "spool #" + std::to_string(spool_id);
    if (label.empty()) label = "a spool";
    ESP_LOGW(TAG, "api_link_location_tag_checked: uid already belongs to %s — refusing "
             "to link location %d", label.c_str(), location_id);
    lock_state();
    display_state_.location_link_conflict_msg =
        "This tag is already linked to " + label + ". Unlink it there before linking it to a location.";
    unlock_state();
    return;
  }
  // Not found (404 = no spool owns this tag) or the lookup itself failed
  // (e.g. a network blip) both return false here — proceed with the link in
  // either case rather than blocking on an inconclusive check. This is the
  // same "best effort against a possibly-stale/unreachable check" tradeoff
  // the location<->location guard above already accepts.
  api_link_location_tag(location_id, uid);
}

void BambuddyAPIComponent::api_set_spool_location(int spool_id, int location_id) {
  std::ostringstream js;
  js << "{\"location_id\":";
  if (location_id > 0) js << location_id; else js << "null";
  js << "}";
  char path[64];
  snprintf(path, sizeof(path),
           spoolman_inventory_ ? "/spoolman/inventory/spools/%d" : "/inventory/spools/%d",
           spool_id);
  std::string resp;
  if (!http_patch_api(path, js.str(), resp)) {
    ESP_LOGW(TAG, "api_set_spool_location spool %d -> location %d: failed",
             spool_id, location_id);
    set_status("Location update failed");
    return;
  }
  // Refresh the displayed spool's storage_location badge if it's still the
  // one currently shown.
  lock_state();
  bool showing = display_state_.spool_selected &&
                 display_state_.current_filament.spool_id == spool_id;
  unlock_state();
  if (showing) api_get_spool(spool_id);
  // The storage view and the counts next to the locations are out of date.
  if (get_location_view().kind != LocationView::CLOSED) {
    api_get_locations();
    location_view_due_ = true;
  }
}

void BambuddyAPIComponent::api_get_power_plug() {
  std::string resp;
  if (!http_get_api("/smart-plugs/", resp)) {
    // Keep the last known list on a failed poll: it's a transient error far
    // more often than not, and dropping the cache would make the Power tile
    // vanish and empty an open popup on every WiFi hiccup. A printer switch
    // clears the cache itself (set_selected_printer), so what's kept here is
    // never another printer's.
    ESP_LOGW(TAG, "api_get_power_plug: GET failed");
    return;
  }
  lock_state();
  std::string sel_pid = display_state_.selected_printer_id;
  unlock_state();

  std::vector<SmartPlug> found;
  int main_id = 0;
  for (const auto &obj : json_array_objects(resp)) {
    std::string pid = parse_json_string(obj, "printer_id");  // "" when null
    if (!pid.empty() && pid != sel_pid) continue;  // assigned to some other printer
    SmartPlug plug;
    plug.id   = parse_json_int(obj, "id", 0);
    plug.name = parse_json_string(obj, "name");
    std::string st = parse_json_string(obj, "last_state");
    plug.on = (st == "ON" || st == "on" || st == "1" || st == "true");
    if (main_id == 0 && !pid.empty() && pid == sel_pid &&
        parse_json_bool(obj, "controls_printer_power", false))
      main_id = plug.id;  // first match, in backend list order, wins
    found.push_back(std::move(plug));
  }
  lock_state();
  // Same "only bump on real change" guard as the storage-locations list —
  // this runs on every printer/AMS poll, and the plug list rarely changes.
  if (display_state_.plugs != found) {
    display_state_.plugs = std::move(found);
    display_state_.plugs_generation++;
  }
  display_state_.power_plug_id = main_id;
  unlock_state();
}

void BambuddyAPIComponent::api_control_power_plug(int plug_id, bool turn_on) {
  char path[48];
  snprintf(path, sizeof(path), "/smart-plugs/%d/control", plug_id);
  std::string body = turn_on ? "{\"action\":\"on\"}" : "{\"action\":\"off\"}";
  std::string resp;
  if (!http_post_api(path, body, resp)) {
    ESP_LOGW(TAG, "api_control_power_plug %d %s: failed", plug_id, turn_on ? "on" : "off");
    set_status("Plug toggle failed");
    // toggle_plug() already flipped this plug's cached `on` optimistically —
    // undo that since the backend never actually applied it. Only revert if
    // nothing else (a printer switch, a periodic poll landing mid-flight)
    // has since re-fetched the list out from under this entry.
    lock_state();
    for (auto &p : display_state_.plugs) {
      if (p.id == plug_id && p.on == turn_on) {
        p.on = !turn_on;
        // The popup only repaints on a generation change (its own row was
        // updated optimistically on tap), so bump it or the row would keep
        // showing the state that never happened.
        display_state_.plugs_generation++;
        break;
      }
    }
    unlock_state();
  }
  // No re-fetch on success — the cached entry already holds the state we
  // just asked for; the next periodic request_power_plug() poll reconciles
  // it against the backend's own last_state regardless.
}

void BambuddyAPIComponent::record_scale_weight(int spool_id, float total_grams) {
  if (spool_id <= 0) {
    ESP_LOGW(TAG, "record_scale_weight: invalid spool_id %d", spool_id);
    return;
  }
  // Optimistic local display update using the same formula as the PATCH.
  lock_state();
  if (display_state_.current_filament.spool_id == spool_id) {
    auto &fi = display_state_.current_filament;
    float remaining = total_grams - fi.core_weight_g;
    float used = (fi.label_weight_g > 0.0f)
                 ? std::max(0.0f, fi.label_weight_g - remaining)
                 : 0.0f;
    fi.weight_used_g = used;
  }
  // Weighing is a mid-flow action, not a completion: restart the auto-assign
  // TTL so the user keeps the full window to load the spool into an AMS slot
  // afterwards (matches the fresh TTL that linking/creating a tag already gives).
  if (pending_assign_spool_id_ > 0 && pending_assign_spool_id_ == spool_id) {
    pending_assign_expiry_ms_ = millis() + ASSIGN_TTL_MS;
    display_state_.spool_assign_expiry_ms = pending_assign_expiry_ms_;
    pending_assign_gen_++;  // a new pending load, which replaces the device's own
    clear_assign_note_locked();
  }
  unlock_state();
  HttpJob job;
  job.kind = HttpJob::UPDATE_SPOOL_WEIGHT;
  job.i1 = spool_id;
  job.f1 = total_grams;
  enqueue_job(job);
}

void BambuddyAPIComponent::api_update_spool_weight(int spool_id, float total_grams) {
  // POST /scale/update-spool-weight: send the raw scale reading (filament + spool
  // body). BamBuddy subtracts core_weight from its database and routes the update
  // to the correct backend (local DB or Spoolman) based on site configuration.
  int weight_int = (int)lroundf(total_grams);
  char body[64];
  snprintf(body, sizeof(body),
           "{\"spool_id\":%d,\"weight_grams\":%d}", spool_id, weight_int);
  std::string resp;
  bool ok = http_post("/scale/update-spool-weight", body, resp);
  if (ok) {
    ESP_LOGI(TAG, "api_update_spool_weight spool %d: %d g OK", spool_id, weight_int);
    set_status("Weight saved");
    // Refresh spool detail; check_empty=true triggers archive proposal if 0g left.
    // Optimistic update in record_scale_weight handles the display until this returns.
    api_get_spool(spool_id, /* check_empty= */ true);
  } else {
    ESP_LOGW(TAG, "api_update_spool_weight spool %d: POST failed", spool_id);
    set_status("Weight save failed");
  }
}

void BambuddyAPIComponent::api_link_tag(int spool_id, const std::string &uid,
                                        const std::string &tray_uuid,
                                        const std::string &tag_type,
                                        const std::string &erase_uid) {
  // uid="" means unlink; otherwise link the tag.
  bool is_unlink = uid.empty();
  std::ostringstream js;
  char path[64];
  if (spoolman_inventory_) {
    if (is_unlink) {
      // The dedicated .../tag endpoint requires tag_uid length >= 8, so it
      // cannot express "clear the tag". Use the general spool PATCH instead.
      js << "{\"tag_uid\":null}";
      snprintf(path, sizeof(path), "/spoolman/inventory/spools/%d", spool_id);
    } else {
      // tray_uuid must be exactly 32 hex characters or absent — an empty string
      // (NTAG tags, or a Bambu tag whose block read failed) is rejected with 422.
      js << "{\"tag_uid\":" << json_string(uid);
      if (!tray_uuid.empty()) js << ",\"tray_uuid\":" << json_string(tray_uuid);
      js << "}";
      snprintf(path, sizeof(path), "/spoolman/inventory/spools/%d/tag", spool_id);
    }
  } else {
    js << "{\"tag_uid\":"    << json_string(uid)
       << ",\"tray_uuid\":"  << json_string(tray_uuid)
       << ",\"tag_type\":"   << json_string(tag_type)
       << ",\"data_origin\":\"espoolbuddy\"}";
    snprintf(path, sizeof(path), "/inventory/spools/%d/link-tag", spool_id);
  }
  std::string resp;
  bool ok = http_patch_api(path, js.str(), resp);
  // Unlink + Erase: the tag (erase_uid) is erased only once the unlink has
  // gone through.
  if (!ok) {
    ESP_LOGW(TAG, "api_link_tag spool %d %s: failed", spool_id,
             is_unlink ? "unlink" : "link");
    set_status(!is_unlink ? "Tag link failed"
               : erase_uid.empty() ? "Unlink failed" : "Unlink failed - tag not erased");
    return;
  }
  ESP_LOGI(TAG, "api_link_tag spool %d %s: ok", spool_id,
           is_unlink ? "unlink" : "link");
  if (is_unlink) {
    // Clear everything and go back to idle.
    lock_state();
    display_state_.spool_selected   = false;
    display_state_.current_filament = FilamentInfo{};
    display_state_.status_message   = erase_uid.empty() ? "Tag unlinked"
                                      : "Tag unlinked - erasing it, keep it on the reader";
    display_state_.nfc_state        = NFCTagState::ABSENT;
    display_state_.spool_assign_expiry_ms = 0;
    unlinked_tag_expiry_ms_ = 0;
    display_state_.unlinked_tag_expiry_ms = 0;
    pending_assign_spool_id_ = 0;
    clear_assign_note_locked();
    unlock_state();
    if (!erase_uid.empty() && nfc_ != nullptr) {
      nfc_->request_erase(erase_uid);
      set_tag_erase_stage(TagWriteStage::WRITING);
    }
  } else {
    // Arm the pending-assign TTL for AMS slot auto-assignment.
    // Seed the spool immediately so the NFC tab stays on the spool view;
    // api_get_spool (called below) fills in the full inventory detail.
    lock_state();
    pending_assign_spool_id_  = spool_id;
    pending_assign_expiry_ms_ = millis() + ASSIGN_TTL_MS;
    display_state_.spool_assign_expiry_ms = pending_assign_expiry_ms_;
    pending_assign_gen_++;
    clear_assign_note_locked();
    unlinked_tag_expiry_ms_   = 0;
    display_state_.unlinked_tag_expiry_ms = 0;
    FilamentInfo seed{};
    seed.spool_id = spool_id;
    if (display_state_.last_tag_uid == uid) {
      // Still the tag on the reader: keep what was read from it.
      seed.tag_type   = display_state_.current_filament.tag_type;
      seed.tag_format = display_state_.current_filament.tag_format;
      seed.sak        = display_state_.current_filament.sak;
    }
    display_state_.current_filament = seed;
    display_state_.spool_selected   = true;
    display_state_.status_message   = "Tag linked to spool #" + std::to_string(spool_id);
    unlock_state();
    api_get_spool(spool_id);
  }
}

void BambuddyAPIComponent::api_create_spool_from_tag(const std::string &uid,
                                                      const std::string &tray_uuid,
                                                      const TagFilamentInfo &tf) {
  std::string resp;
  // Spoolman's create body has no tag, temperature, tag type or data origin
  // field, so those are only sent to the local inventory; the Spoolman tag is
  // linked by a follow-up PATCH .../tag below (two sequential blocking calls on
  // the HTTP task — same pattern used elsewhere for chained jobs).
  const bool local = !spoolman_inventory_;
  // tf and tray_uuid arrive snapshotted from create_spool_from_tag().
  std::string js;
  if (tf.valid && !tf.material.empty()) {
    // Full spool from the tag.  Field names mirror the payload accepted by
    // Bambuddy's POST /api/v1/inventory/spools (spoolman: POST /api/v1/spoolman/inventory/spools).
    uint16_t label_weight = (tf.spool_weight > 0 && tf.spool_weight <= 5000)
                                ? tf.spool_weight
                                : 1000;
    // Older scales push Bambu payloads without a format; parse_tag_filament_json()
    // fills in "bambu_lab" for them.  OpenTag3D, OpenSpool and FilaMan tags
    // carry their own brand and spool weight.
    const bool bambu_fmt = (tf.format == "bambu_lab");
    // Bambuddy's own name for the profile when it decoded the tag; else made up
    std::string slicer_name = tf.slicer_name;
    if (slicer_name.empty()) {
      slicer_name = "Bambu " + tf.material;
      if (!tf.subtype.empty()) slicer_name += " " + tf.subtype;
    }
    // Bambu Lab tags don't name the brand; OpenTag3D ones carry the
    // manufacturer (required by the spec, but don't send an empty one).
    std::string brand = !tf.brand.empty() ? tf.brand
                      : bambu_fmt         ? std::string("Bambu Lab")
                                          : std::string();

    js  = "{";
    js += "\"material\":" + json_string(tf.material) + ",";
    if (!tf.subtype.empty())
      js += "\"subtype\":" + json_string(tf.subtype) + ",";
    if (!tf.color_name.empty())
      js += "\"color_name\":" + json_string(tf.color_name) + ",";
    // The full colour, alpha included (a clear roll is 00000000), when Bambuddy
    // decoded it; this reader only keeps RGB
    if (tf.rgba.size() == 8)
      js += "\"rgba\":" + json_string(tf.rgba) + ",";
    else if (!tf.color_hex.empty())
      js += "\"rgba\":" + json_string(tf.color_hex + "FF") + ",";
    if (!brand.empty())
      js += "\"brand\":" + json_string(brand) + ",";
    js += "\"label_weight\":" + std::to_string(label_weight) + ",";
    // The empty spool's weight: Bambuddy's from its spool catalogue, linked to
    // that row, or the tag's own (OpenTag3D). Without one Bambuddy uses its
    // default (250 g, its Bambu Lab spool).
    if (local && tf.core_weight > 0 && tf.core_weight <= 2000) {
      js += "\"core_weight\":" + std::to_string(tf.core_weight) + ",";
      if (tf.core_weight_catalog_id > 0)
        js += "\"core_weight_catalog_id\":" + std::to_string(tf.core_weight_catalog_id) + ",";
    }
    if (!tf.material_id.empty()) {
      js += "\"slicer_filament\":" + json_string(tf.material_id) + ",";
      js += "\"slicer_filament_name\":" + json_string(slicer_name) + ",";
    }
    if (local) {
      // From Bambuddy's decode only; Spoolman's create body has neither
      if (!tf.extra_colors.empty())
        js += "\"extra_colors\":" + json_string(tf.extra_colors) + ",";
      if (!tf.effect_type.empty())
        js += "\"effect_type\":" + json_string(tf.effect_type) + ",";
      if (tf.nozzle_temp_min > 0)
        js += "\"nozzle_temp_min\":" + std::to_string(tf.nozzle_temp_min) + ",";
      if (tf.nozzle_temp_max > 0)
        js += "\"nozzle_temp_max\":" + std::to_string(tf.nozzle_temp_max) + ",";
      js += "\"tag_uid\":" + json_string(uid) + ",";
      if (!tray_uuid.empty())
        js += "\"tray_uuid\":" + json_string(tray_uuid) + ",";
      // Only Bambu tags have a dedicated type; an OpenTag3D NTAG is sent
      // without one, like the generic placeholder below.
      if (bambu_fmt) js += "\"tag_type\":\"bambulab\",";
    }
    js += "\"note\":\"Created by ESPoolBuddy\"";
    if (local) js += ",\"data_origin\":\"spoolbuddy\"";
    js += "}";
    ESP_LOGI(TAG, "Creating spool from %s tag: %s %s %s / %s (%d g)",
             tf.format.c_str(), brand.c_str(),
             tf.material.c_str(), tf.subtype.c_str(), tf.color_name.c_str(),
             (int) label_weight);
  } else if (local) {
    // No decoded payload (plain NTAG, foreign spool, or decode failed) — keep the
    // original generic placeholder so behaviour is unchanged for those tags.
    js = "{\"material\":\"PLA\",\"label_weight\":1000,"
         "\"tag_uid\":" + json_string(uid) + ","
         "\"note\":\"Created by ESPoolBuddy\","
         "\"data_origin\":\"spoolbuddy\"}";
  } else {
    js = "{\"material\":\"PLA\",\"label_weight\":1000,"
         "\"note\":\"Created by ESPoolBuddy\"}";
  }
  bool ok = http_post_api(local ? "/inventory/spools" : "/spoolman/inventory/spools",
                          js, resp);
  if (!ok) {
    ESP_LOGW(TAG, "api_create_spool_from_tag: failed");
    // Nothing was created — re-arm the button so the user can try again
    // without lifting and re-presenting the tag.
    lock_state();
    create_spool_issued_ = false;
    unlock_state();
    set_status("Create spool failed");
    return;
  }
  int new_id = parse_json_int(resp, "id", 0);
  if (new_id <= 0) {
    ESP_LOGW(TAG, "api_create_spool_from_tag: no id in response");
    lock_state();
    create_spool_issued_ = false;
    unlock_state();
    set_status("Create spool failed (no id)");
    return;
  }
  bool tag_link_failed = false;
  if (spoolman_inventory_) {
    char tag_path[64];
    snprintf(tag_path, sizeof(tag_path), "/spoolman/inventory/spools/%d/tag", new_id);
    // tray_uuid only when non-empty, same as api_link_tag().
    std::string tag_js = "{\"tag_uid\":" + json_string(uid);
    if (!tray_uuid.empty()) tag_js += ",\"tray_uuid\":" + json_string(tray_uuid);
    tag_js += "}";
    std::string tag_resp;
    if (!http_patch_api(tag_path, tag_js, tag_resp)) {
      ESP_LOGW(TAG, "api_create_spool_from_tag: created #%d but tag link failed", new_id);
      // The untagged spool now shows up in the spool picker for a retry.
      tag_link_failed = true;
    }
  }
  ESP_LOGI(TAG, "api_create_spool_from_tag: created spool #%d", new_id);

  // Show the new spool exactly as if its tag had just been scanned: spool
  // details, the auto-assign window for loading it into the AMS, and Quick
  // Weight. Seeded from what was sent, then refreshed from the backend by
  // activate_spool()'s api_get_spool().
  FilamentInfo fi;
  lock_state();
  fi.tag_type   = display_state_.current_filament.tag_type;
  fi.tag_format = display_state_.current_filament.tag_format;
  fi.sak        = display_state_.current_filament.sak;
  unlinked_tag_expiry_ms_ = 0;
  display_state_.unlinked_tag_expiry_ms = 0;
  unlock_state();
  fi.spool_id  = new_id;
  fi.tray_uuid = tray_uuid;
  if (tf.valid && !tf.material.empty()) {
    fi.material_type  = tf.material;
    fi.subtype        = tf.subtype;
    fi.color_name     = tf.color_name;
    fi.color_hex      = tf.color_hex.substr(0, 6);
    fi.brand          = !tf.brand.empty() ? tf.brand
                      : tf.format == "bambu_lab" ? std::string("Bambu Lab") : std::string();
    fi.label_weight_g = (tf.spool_weight > 0 && tf.spool_weight <= 5000) ? tf.spool_weight : 1000;
  } else {
    fi.material_type  = "PLA";
    fi.label_weight_g = 1000;
  }
  activate_spool(fi, uid, last_tag_source_);
  set_status("Created spool #" + std::to_string(new_id) +
             (tag_link_failed ? ", tag link failed" : ""));
}

// ---- Public method implementations ----

void BambuddyAPIComponent::lookup_spool(int spool_id) {
  // Always fetched afresh: the spool may have changed in Bambuddy since.
  lock_state();
  auto &l = display_state_.spool_lookup;
  l = SpoolLookup{};
  l.spool_id = spool_id;
  l.state = spool_id > 0 ? SpoolLookup::LOADING : SpoolLookup::IDLE;
  unlock_state();
  if (spool_id <= 0) return;
  HttpJob job;
  job.kind = HttpJob::LOOKUP_SPOOL;
  job.i1 = spool_id;
  if (enqueue_job(job)) return;
  lock_state();
  if (l.spool_id == spool_id) l.state = SpoolLookup::FAILED;
  unlock_state();
}

void BambuddyAPIComponent::request_recent_spools() {
  lock_state();
  display_state_.recent_spools_loading = true;
  display_state_.recent_spools.clear();
  unlock_state();
  HttpJob job;
  job.kind = HttpJob::FETCH_RECENT_SPOOLS;
  enqueue_job(job);
}

// ---------------------------------------------------------------------------
// Storage view: the spools of a location, read from Bambuddy's list of spools
// (only the ones needed, if it can filter them) a spool at a time.
// ---------------------------------------------------------------------------

void BambuddyAPIComponent::open_location_view(LocationView::Kind kind, int location_id,
                                              const std::string &name) {
  lock_state();
  location_view_.kind        = kind;
  location_view_.state       = LocationView::LOADING;
  location_view_.location_id = location_id;
  location_view_.name        = name;
  location_view_.stale       = false;
  location_view_.total       = 0;
  location_view_.generation++;
  location_spools_.clear();
  location_view_seq_++;
  unlock_state();
  location_view_due_ = true;
}

void BambuddyAPIComponent::close_location_view() {
  lock_state();
  if (location_view_.kind != LocationView::CLOSED) {
    location_view_.kind = LocationView::CLOSED;
    location_view_.generation++;
    std::vector<LocationSpool>().swap(location_spools_);
    location_view_seq_++;
  }
  unlock_state();
}

void BambuddyAPIComponent::refresh_location_view() {
  lock_state();
  if (location_view_.state == LocationView::FAILED) {
    location_view_.state = LocationView::LOADING;
    location_view_.generation++;
  }
  unlock_state();
  location_view_due_ = true;
}

bool BambuddyAPIComponent::job_waiting() {
  if (!job_mutex_) return false;
  xSemaphoreTake(job_mutex_, portMAX_DELAY);
  bool waiting = !job_queue_.empty();
  xSemaphoreGive(job_mutex_);
  return waiting;
}

void BambuddyAPIComponent::service_location_view(uint32_t now) {
  static constexpr uint32_t REFRESH_MS = 5 * 60 * 1000;
  static constexpr uint32_t RETRY_MS   = 30 * 1000;
  if (low_power_) return;  // nobody is looking; due again on wake if it got old

  lock_state();
  if (location_view_.kind == LocationView::CLOSED) {
    unlock_state();
    return;
  }
  // The locations shown, and how many spools Bambuddy counts in them. The
  // names are for a spool that has a location name but no id.
  std::vector<int> ids;
  std::vector<std::string> names;
  int count = 0;
  for (const auto &loc : display_state_.storage_locations) {
    const bool shown = location_in_view(loc, location_view_.kind, location_view_.location_id, location_view_.name);
    if (!shown) continue;
    ids.push_back(loc.id);
    names.push_back(loc.name);
    count += loc.spool_count;
    if (location_view_.kind == LocationView::LOCATION) location_view_.name = loc.name;  // renamed
  }
  const bool unassigned = location_view_.kind == LocationView::UNASSIGNED;
  const bool failed = location_view_.state == LocationView::FAILED || location_view_.stale;
  const uint32_t seq = location_view_seq_;
  unlock_state();

  const uint32_t age = now - location_view_read_ms_;
  if (!location_view_due_.exchange(false) && count == location_view_count_ &&
      age < (failed ? RETRY_MS : REFRESH_MS))
    return;
  if (job_waiting()) {  // the polls just queued some: let them go first
    location_view_due_ = true;
    return;
  }

  // A scan or a tap must not wait for a long list: give way to a queued job
  // and read again after it.
  bool yielded = false;
  auto give_way = [&]() {
    lock_state();
    const bool changed = seq != location_view_seq_;
    unlock_state();
    if (!changed && !job_waiting()) return false;
    yielded = true;
    return true;
  };

  // The order of the list, and which spools are kept if there are too many.
  auto before = [](const LocationSpool &a, const LocationSpool &b) {
    int c = strcasecmp(a.material.c_str(), b.material.c_str());
    if (c == 0) c = strcasecmp(a.color_name.c_str(), b.color_name.c_str());
    return c != 0 ? c < 0 : a.id < b.id;
  };
  // The UI runs on this core too, at priority 1. Share the time with it while
  // reading: at this task's own priority the screen would freeze for up to
  // half a second at a time.
  struct SharePriority {
    UBaseType_t before = uxTaskPriorityGet(nullptr);
    SharePriority() { vTaskPrioritySet(nullptr, 1); }
    ~SharePriority() { vTaskPrioritySet(nullptr, before); }
  } share_priority;

  const uint32_t started = millis();
  int seen = 0, total = 0;
  size_t bytes = 0;
  std::vector<LocationSpool> found;
  bool complete = false;
  // Ask for only these spools. Bambuddy before 1.4.2 ignores that and sends all
  // of them, so they are still checked below. All of them too for more
  // locations than fit in the request (its first line has to fit in 512 bytes).
  const std::string all_spools = spoolman_inventory_ ? "/spoolman/inventory/spools" : "/inventory/spools";
  std::string path = all_spools;
  if (unassigned) path += "?no_location=true";
  for (size_t i = 0; i < ids.size(); i++)
    path += (i == 0 ? "?location_id=" : "&location_id=") + std::to_string(ids[i]);
  if (path.size() > 350) path = all_spools;
  stream_spool_objects(
      path,
      [&](const std::string &obj) {
        if (give_way()) return true;
        seen++;
        bytes += obj.size();
        const int id = parse_json_int(obj, "id", 0);
        if (id <= 0) return false;
        const int loc_id = parse_json_int(obj, "location_id", 0);
        std::string loc_name = parse_json_string(obj, "storage_location");
        bool match;
        if (unassigned)
          match = loc_id <= 0 && loc_name.empty();
        else if (loc_id > 0)
          match = std::find(ids.begin(), ids.end(), loc_id) != ids.end();
        else
          match = !loc_name.empty() && std::find(names.begin(), names.end(), loc_name) != names.end();
        if (!match) return false;
        total++;
        if (loc_id > 0) {  // the name as in the list of locations
          const size_t i = std::find(ids.begin(), ids.end(), loc_id) - ids.begin();
          if (i < names.size()) loc_name = names[i];
        }
        LocationSpool sp;
        sp.id         = id;
        sp.material   = parse_json_string(obj, "material");
        sp.subtype    = parse_json_string(obj, "subtype");
        sp.color_name = parse_json_string(obj, "color_name");
        sp.brand      = parse_json_string(obj, "brand");
        std::string rgba = parse_json_string(obj, "rgba");
        if (rgba.size() >= 6) sp.color_hex = rgba.substr(0, 6);
        sp.location       = std::move(loc_name);
        sp.label_weight_g = parse_json_float(obj, "label_weight", 0.0f);
        sp.remaining_g    = std::max(0.0f, sp.label_weight_g - parse_json_float(obj, "weight_used", 0.0f));
        if (found.size() < LocationView::MAX_SPOOLS) {
          found.push_back(std::move(sp));
        } else {
          auto last = std::max_element(found.begin(), found.end(), before);
          if (before(sp, *last)) *last = std::move(sp);
        }
        return false;
      },
      &complete);

  // Which of them are loaded, and where, in any printer. Without an answer the
  // list is still right, only without that. Over the connection the polls keep
  // open: setting up another one takes longer than the request.
  std::string resp;
  if (complete && !found.empty() && !give_way() &&
      http_get_api(spoolman_inventory_ ? "/spoolman/inventory/slot-assignments/all" : "/inventory/assignments",
                   resp)) {
    for (const auto &obj : json_array_objects(resp)) {
      int id = parse_json_int(obj, "spool_id", 0);
      if (id <= 0 && spoolman_inventory_) id = parse_json_int(obj, "spoolman_spool_id", 0);
      for (auto &sp : found) {
        if (sp.id != id) continue;
        const int ams_id = parse_json_int(obj, "ams_id", -1);
        const int tray_id = parse_json_int(obj, "tray_id", 0);
        const std::string label = parse_json_string(obj, "ams_label");
        sp.printer = parse_json_string(obj, "printer_name");
        if (ams_id == 254 || ams_id == 255) {  // external spool; tray 1 is a second one
          sp.slot = tray_id == 1 ? "Ext-R" : "Ext";
        } else if (ams_id >= 128) {  // AMS HT: one slot
          sp.slot = !label.empty() ? label : std::string("AMS HT-") + (char) ('A' + (ams_id - 128) % 26);
        } else if (ams_id >= 0) {
          sp.slot = (!label.empty() ? label : std::string("AMS-") + (char) ('A' + ams_id % 26)) +
                    " \xC2\xB7 " + std::to_string(tray_id + 1);
        }
      }
    }
  }
  if (yielded) {
    location_view_due_ = true;
    return;
  }
  location_view_read_ms_ = millis();
  location_view_count_   = count;
  std::sort(found.begin(), found.end(), before);
  if (complete)
    ESP_LOGI(TAG, "Storage view: %d of %d spools read, %u KB in %u ms", total, seen,
             (unsigned) (bytes / 1024), (unsigned) (location_view_read_ms_ - started));
  else
    ESP_LOGW(TAG, "Storage view: spool list incomplete after %d spools", seen);

  lock_state();
  if (seq == location_view_seq_) {
    if (complete) {
      if (location_view_.state != LocationView::READY || location_view_.total != total ||
          location_spools_ != found) {
        location_spools_ = std::move(found);
        location_view_.generation++;
      }
      location_view_.state      = LocationView::READY;
      location_view_.stale      = false;
      location_view_.total      = total;
      location_view_.updated_ms = location_view_read_ms_;
    } else if (location_view_.state == LocationView::READY) {
      location_view_.stale = true;  // keep showing what was read before
    } else if (location_view_.state != LocationView::FAILED) {
      location_view_.state = LocationView::FAILED;
      location_view_.generation++;
    }
  }
  unlock_state();
}

void BambuddyAPIComponent::request_storage_locations() {
  lock_state();
  display_state_.storage_locations_loading = true;
  unlock_state();
  HttpJob job;
  job.kind = HttpJob::FETCH_LOCATIONS;
  enqueue_job(job);
}

void BambuddyAPIComponent::begin_link_location_tag(int location_id) {
  if (location_id <= 0) return;
  lock_state();
  display_state_.location_link_pending_id = location_id;
  display_state_.location_link_conflict_msg.clear();
  display_state_.status_message = "Present the tag now...";
  unlock_state();
}

void BambuddyAPIComponent::cancel_link_location_tag() {
  lock_state();
  if (display_state_.location_link_pending_id > 0) {
    display_state_.location_link_pending_id = 0;
    display_state_.status_message = "Link cancelled";
  }
  display_state_.location_link_conflict_msg.clear();
  unlock_state();
}

void BambuddyAPIComponent::unlink_location_tag(int location_id) {
  if (location_id <= 0) return;
  HttpJob job;
  job.kind = HttpJob::UNLINK_LOCATION_TAG;
  job.i1   = location_id;
  enqueue_job(job);
}

void BambuddyAPIComponent::link_scanned_tag_to_location(int location_id) {
  if (location_id <= 0) return;
  lock_state();
  std::string uid       = display_state_.last_tag_uid;
  std::string tray_uuid = display_state_.current_filament.tray_uuid;
  unlock_state();
  if (uid.empty()) return;
  std::string conflict_name = find_conflicting_location(uid, location_id);
  if (!conflict_name.empty()) {
    lock_state();
    display_state_.location_link_conflict_msg =
        "This tag is already linked to \"" + conflict_name +
        "\". Unlink it there before linking it here.";
    unlock_state();
    return;
  }
  // Checks the spool inventory for the tag before it links it.
  HttpJob job;
  job.kind = HttpJob::LINK_LOCATION_TAG_CHECKED;
  job.i1   = location_id;
  job.s1   = uid;
  job.s2   = tray_uuid;
  enqueue_job(job);
}

void BambuddyAPIComponent::set_spool_location(int spool_id, int location_id) {
  if (spool_id <= 0) return;
  std::string name;
  lock_state();
  for (const auto &loc : display_state_.storage_locations)
    if (loc.id == location_id) name = loc.name;
  unlock_state();
  HttpJob job;
  job.kind = HttpJob::SET_SPOOL_LOCATION;
  job.i1   = spool_id;
  job.i2   = location_id;
  enqueue_job(job);
  set_status(location_id > 0 ? "Assigned to " + name : "Location cleared");
}

void BambuddyAPIComponent::request_power_plug() {
  HttpJob job;
  job.kind = HttpJob::FETCH_POWER_PLUG;
  enqueue_job(job);
}

void BambuddyAPIComponent::toggle_plug(int plug_id) {
  if (plug_id <= 0) return;
  bool turn_on = false;
  bool found = false;
  lock_state();
  for (auto &p : display_state_.plugs) {
    if (p.id == plug_id) {
      turn_on = !p.on;
      p.on = turn_on;  // optimistic — see header comment
      found = true;
      break;
    }
  }
  unlock_state();
  if (!found) return;
  HttpJob job;
  job.kind = HttpJob::CONTROL_POWER_PLUG;
  job.i1   = plug_id;
  job.i2   = turn_on ? 1 : 0;
  enqueue_job(job);
}

void BambuddyAPIComponent::toggle_power_plug() {
  int plug_id;
  lock_state();
  plug_id = display_state_.power_plug_id;
  unlock_state();
  toggle_plug(plug_id);
}

void BambuddyAPIComponent::link_tag_to_spool(int spool_id) {
  std::string uid, tray_uuid, tag_type;
  lock_state();
  uid        = display_state_.last_tag_uid;
  tray_uuid  = display_state_.current_filament.tray_uuid;
  tag_type   = display_state_.current_filament.tag_type;
  unlock_state();
  // Defensive backstop: on_tag_scanned() already routes a tag matching a
  // known storage-location identifier away from the unlinked-tag panel
  // entirely (this button wouldn't normally be reachable for one), but the
  // local storage_locations cache can be briefly stale (refreshed on a
  // poll cadence, not pushed) — e.g. right after the tag was linked to a
  // location from Bambuddy's own UI. Re-check here rather than trust that.
  std::string conflict_name = find_conflicting_location(uid);
  if (!conflict_name.empty()) {
    ESP_LOGW(TAG, "link_tag_to_spool: uid already linked to location \"%s\" — refusing",
             conflict_name.c_str());
    set_status("Tag already linked to location \"" + conflict_name + "\"");
    return;
  }
  HttpJob job;
  job.kind = HttpJob::LINK_TAG_TO_SPOOL;
  job.i1   = spool_id;
  job.s1   = uid;        // non-empty = link
  job.s2   = tray_uuid;
  job.s3   = tag_type;
  enqueue_job(job);
}

void BambuddyAPIComponent::unlink_current_tag(const std::string &erase_uid) {
  int spool_id;
  lock_state();
  spool_id = display_state_.current_filament.spool_id;
  unlock_state();
  if (spool_id <= 0) return;
  HttpJob job;
  job.kind = HttpJob::LINK_TAG_TO_SPOOL;
  job.i1   = spool_id;
  job.s1   = "";          // empty = unlink
  job.s4   = erase_uid;   // erased only if this unlink succeeds
  enqueue_job(job);
}

void BambuddyAPIComponent::create_spool_from_tag() {
  // Defensive backstop, same reasoning as link_tag_to_spool(): a tag
  // matching a known storage-location identifier shouldn't normally reach
  // this button at all (on_tag_scanned() routes it away entirely), but the
  // local cache can be briefly stale. Checked ahead of the one-shot
  // create-issued bookkeeping below so a refusal doesn't consume it.
  std::string uid_check;
  lock_state();
  uid_check = display_state_.last_tag_uid;
  unlock_state();
  std::string conflict_name = find_conflicting_location(uid_check);
  if (!conflict_name.empty()) {
    ESP_LOGW(TAG, "create_spool_from_tag: uid already linked to location \"%s\" — refusing",
             conflict_name.c_str());
    set_status("Tag already linked to location \"" + conflict_name + "\"");
    return;
  }
  std::string uid, tray_uuid;
  TagFilamentInfo filament;
  lock_state();
  // One create per physical scan.  Without this, every extra CLICKED event
  // from the touch panel — and every impatient second press while the POST is
  // still in flight — queues another create, and the user ends up with three
  // inventory entries for one spool, stamped within the same second.
  if (create_spool_issued_ &&
      create_spool_issued_gen_ == display_state_.nfc_scan_generation) {
    unlock_state();
    ESP_LOGW(TAG, "Add to Inventory ignored: already creating a spool for this scan");
    return;
  }
  create_spool_issued_     = true;
  create_spool_issued_gen_ = display_state_.nfc_scan_generation;
  uid       = display_state_.last_tag_uid;
  tray_uuid = display_state_.current_filament.tray_uuid;
  filament     = display_state_.tag_filament;
  unlock_state();

  HttpJob job;
  job.kind  = HttpJob::CREATE_SPOOL_FROM_TAG;
  job.s1    = uid;
  job.s2    = tray_uuid;   // snapshot: a re-scan must not change what we send
  job.filament = filament;
  enqueue_job(job);
}

void BambuddyAPIComponent::archive_spool(int spool_id) {
  if (spool_id <= 0) return;
  lock_state();
  display_state_.propose_archive = false;
  unlock_state();
  HttpJob job;
  job.kind = HttpJob::ARCHIVE_SPOOL;
  job.i1   = spool_id;
  enqueue_job(job);
}

void BambuddyAPIComponent::request_label_png(int spool_id, const std::string &tmpl,
                                             const std::string &fields, int dpi) {
  if (spool_id <= 0) return;
  lock_state();
  label_png_.clear();
  label_png_.shrink_to_fit();
  label_png_state_ = LABEL_PENDING;
  label_png_spool_ = spool_id;
  unlock_state();
  HttpJob job;
  job.kind = HttpJob::FETCH_LABEL_PNG;
  job.i1   = spool_id;
  job.i2   = dpi;
  job.s1   = tmpl;
  job.s2   = fields;
  if (!enqueue_job(job)) {
    // The queue is full: say so now rather than after the caller's timeout.
    lock_state();
    if (label_png_spool_ == spool_id && label_png_state_ == LABEL_PENDING) label_png_state_ = LABEL_FAILED;
    unlock_state();
  }
}

void BambuddyAPIComponent::cancel_label_png() {
  // A fetch still in flight finds the spool no longer pending and drops its PNG.
  lock_state();
  label_png_.clear();
  label_png_.shrink_to_fit();
  label_png_state_ = LABEL_NONE;
  label_png_spool_ = 0;
  unlock_state();
}

BambuddyAPIComponent::LabelFetch BambuddyAPIComponent::poll_label_png(std::string &png) {
  lock_state();
  LabelFetch state = label_png_state_;
  if (state == LABEL_READY) {
    png = std::move(label_png_);
    label_png_.clear();
  }
  if (state == LABEL_READY || state == LABEL_FAILED) label_png_state_ = LABEL_NONE;
  unlock_state();
  return state;
}

void BambuddyAPIComponent::api_fetch_label_png(int spool_id, const std::string &tmpl,
                                               const std::string &fields, int dpi) {
  // Monochrome drops the colour swatch, which a thermal head can only print as
  // a grey block, and widens the text instead. One spool on a roll template is
  // one page, so Bambuddy answers with a single PNG at the head's resolution.
  char head[128];
  snprintf(head, sizeof(head),
           "{\"spool_ids\":[%d],\"template\":\"%s\",\"format\":\"png\",\"dpi\":%d,\"monochrome\":true",
           spool_id, esc(tmpl).c_str(), dpi);
  std::string body = head;
  // The lines to print. Without "fields" Bambuddy prints its default set (and
  // a Bambuddy that predates the choice ignores the key and does the same).
  if (!fields.empty()) {
    body += ",\"fields\":[";
    size_t start = 0;
    while (start <= fields.size()) {
      size_t comma = fields.find(',', start);
      if (comma == std::string::npos) comma = fields.size();
      if (comma > start) {
        if (body.back() != '[') body += ',';
        body += '"';
        body += esc(fields.substr(start, comma - start));
        body += '"';
      }
      start = comma + 1;
    }
    body += ']';
  }
  body += '}';
  std::string resp;
  bool ok = http_post_api(spoolman_inventory_ ? "/spoolman/labels" : "/inventory/labels", body.c_str(), resp);
  // Only a PNG counts: a sheet template would come back as a zip.
  static const uint8_t PNG_SIG[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (ok && (resp.size() < 8 || memcmp(resp.data(), PNG_SIG, 8) != 0)) {
    ESP_LOGW(TAG, "Label for spool %d is not a PNG (%u bytes)", spool_id, (unsigned) resp.size());
    ok = false;
  }
  ESP_LOGI(TAG, "Label for spool %d: %s (%u bytes)", spool_id, ok ? "ok" : "failed", (unsigned) resp.size());
  lock_state();
  // A newer request replaces this one; drop the stale answer.
  if (label_png_spool_ == spool_id && label_png_state_ == LABEL_PENDING) {
    if (ok) label_png_ = std::move(resp);
    label_png_state_ = ok ? LABEL_READY : LABEL_FAILED;
  }
  unlock_state();
}

void BambuddyAPIComponent::api_archive_spool(int spool_id) {
  char path[64];
  snprintf(path, sizeof(path),
           spoolman_inventory_ ? "/spoolman/inventory/spools/%d/archive"
                                : "/inventory/spools/%d/archive",
           spool_id);
  std::string resp;
  bool ok = http_post_api(path, "", resp);
  if (ok) {
    ESP_LOGI(TAG, "api_archive_spool %d: ok", spool_id);
    set_status("Spool archived");
    lock_state();
    display_state_.spool_selected   = false;
    display_state_.current_filament = FilamentInfo{};
    display_state_.nfc_state        = NFCTagState::ABSENT;
    display_state_.unlinked_tag_expiry_ms = 0;
    unlinked_tag_expiry_ms_ = 0;
    unlock_state();
  } else {
    ESP_LOGW(TAG, "api_archive_spool %d: failed", spool_id);
    set_status("Archive failed");
  }
}

void BambuddyAPIComponent::confirm_plate_cleared() {
  lock_state();
  std::string printer_id = display_state_.selected_printer_id;
  display_state_.awaiting_plate_clear = false;  // optimistic — popup closes immediately
  unlock_state();
  if (printer_id.empty()) return;
  HttpJob job;
  job.kind = HttpJob::CLEAR_PLATE;
  job.s1   = printer_id;
  enqueue_job(job);
}

void BambuddyAPIComponent::api_clear_plate(const std::string &printer_id) {
  if (printer_id.empty()) return;
  std::string path = "/printers/" + printer_id + "/clear-plate";
  std::string resp;
  bool ok = http_post_api(path, "", resp);
  if (ok) {
    ESP_LOGI(TAG, "api_clear_plate %s: ok", printer_id.c_str());
    set_status("Plate clear confirmed");
  } else {
    ESP_LOGW(TAG, "api_clear_plate %s: failed", printer_id.c_str());
    set_status("Plate clear failed");
  }
}

}  // namespace bambuddy_api
}  // namespace esphome

#endif  // USE_ESP32
