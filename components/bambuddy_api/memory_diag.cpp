#include "memory_diag.h"

#ifdef USE_ESP32
#include "esphome/core/log.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace esphome {
namespace bambuddy_api {
namespace memdiag {

static const char *const TAG = "memory";

// The last failed allocation. In RTC memory that a software reset, a panic
// or a watchdog reset leaves alone, so a failure that led to a restart is
// still there at the next boot; a power cycle fills it with noise, which the
// check word rejects.
struct Record {
  uint32_t magic;
  uint32_t size;
  uint32_t caps;
  uint32_t free_internal;
  uint32_t largest_internal;
  uint32_t uptime_s;
  int64_t epoch;  // 0 before the clock was set
  uint32_t count;
  char task[16];
  uint32_t check;
};
static constexpr uint32_t RECORD_MAGIC = 0x4D454D44;  // "MEMD"
RTC_NOINIT_ATTR static Record rtc_record;

static Record record;  // this run's, copied out of rtc_record under the lock
static portMUX_TYPE record_lock = portMUX_INITIALIZER_UNLOCKED;
static std::atomic<uint32_t> failures{0};
static std::atomic<bool> logging_on{false};

static uint32_t record_check(const Record &r) {
  const uint32_t *w = reinterpret_cast<const uint32_t *>(&r);
  uint32_t sum = 0x5A5A5A5A;
  for (size_t i = 0; i < offsetof(Record, check) / sizeof(uint32_t); i++)
    sum = (sum << 5 | sum >> 27) ^ w[i];
  return sum;
}

static const char *caps_name(uint32_t caps) {
  if (caps & MALLOC_CAP_SPIRAM) return "PSRAM";
  if (caps & MALLOC_CAP_DMA) return "DMA";
  if (caps & MALLOC_CAP_INTERNAL) return "internal";
  return "any";
}

// Runs in the task whose allocation failed, possibly on a small stack and
// with memory short: record and count, nothing else. No allocation, no log.
static void on_alloc_failed(size_t size, uint32_t caps, const char *function) {
  (void) function;
  // Asking for PSRAM on a board without any (the code tries PSRAM first and
  // falls back) is not a shortage.
  if ((caps & MALLOC_CAP_SPIRAM) && heap_caps_get_total_size(MALLOC_CAP_SPIRAM) == 0) return;
  Record r{};
  r.magic = RECORD_MAGIC;
  r.size = size;
  r.caps = caps;
  r.free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  r.largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  r.uptime_s = (uint32_t) (esp_timer_get_time() / 1000000);
  time_t t = time(nullptr);
  r.epoch = t > 1700000000 ? (int64_t) t : 0;
  const char *name = xPortInIsrContext() ? "ISR" : pcTaskGetName(nullptr);
  strncpy(r.task, name ? name : "?", sizeof(r.task) - 1);
  r.count = failures.fetch_add(1) + 1;
  r.check = record_check(r);
  portENTER_CRITICAL_SAFE(&record_lock);
  record = r;
  rtc_record = r;
  portEXIT_CRITICAL_SAFE(&record_lock);
}

static Record snapshot() {
  portENTER_CRITICAL(&record_lock);
  Record r = record;
  portEXIT_CRITICAL(&record_lock);
  return r;
}

// The previous run's last failure, if it restarted after one.
static Record prev_record;
static bool prev_valid = false, prev_logged = false;

void install() {
  Record prev = rtc_record;
  prev_valid = prev.magic == RECORD_MAGIC && prev.check == record_check(prev);
  if (prev_valid) prev_record = prev;
  memset(&rtc_record, 0, sizeof(rtc_record));
  heap_caps_register_failed_alloc_callback(on_alloc_failed);
}

void set_logging(bool on) { logging_on.store(on); }

uint32_t failure_count() { return failures.load(); }

// "6144 B internal in httpd at 14:02"
static std::string describe(const Record &r) {
  char when[24];
  if (r.epoch != 0) {
    time_t t = (time_t) r.epoch;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(when, sizeof(when), "at %H:%M", &tm);
  } else {
    snprintf(when, sizeof(when), "%u s after boot", (unsigned) r.uptime_s);
  }
  char out[96];
  snprintf(out, sizeof(out), "%u B %s in %s %s", (unsigned) r.size, caps_name(r.caps), r.task, when);
  return out;
}

std::string last_failure() {
  if (failures.load() > 0) return describe(snapshot());
  if (prev_valid) return "Before the restart: " + describe(prev_record);
  return "None";
}

// The tasks whose stacks this firmware sizes; the rest are ESP-IDF's.
static const char *const OWN_TASKS[] = {"loopTask", "bambuddy_http", "scale_push", "console_push", "httpd",
                                        "bambuddy_nfc"};
static const char *const SYSTEM_TASKS[] = {"BTU_TASK", "BTC_TASK", "btController", "tiT",   "wifi",
                                           "esp_timer", "sys_evt",  "ipc0",         "ipc1", "IDLE0",
                                           "IDLE1"};

static bool stack_free(const char *name, uint32_t *bytes) {
  TaskHandle_t h = xTaskGetHandle(name);
  if (h == nullptr) return false;
  *bytes = (uint32_t) (uxTaskGetStackHighWaterMark(h) * sizeof(StackType_t));
  return true;
}

uint32_t lowest_stack(std::string *task) {
  uint32_t lowest = UINT32_MAX, bytes;
  const char *which = "";
  for (const char *name : OWN_TASKS) {
    if (stack_free(name, &bytes) && bytes < lowest) lowest = bytes, which = name;
  }
  if (task != nullptr) *task = which;
  return lowest == UINT32_MAX ? 0 : lowest;
}

// One "Stack free:" line per few tasks, so no line outgrows the log buffer.
template<size_t N> static void log_stacks(const char *label, const char *const (&names)[N]) {
  char line[160];
  int len = snprintf(line, sizeof(line), "%s:", label);
  int on_line = 0;
  uint32_t bytes;
  for (const char *name : names) {
    if (!stack_free(name, &bytes)) continue;
    len += snprintf(line + len, sizeof(line) - len, " %s %u,", name, (unsigned) bytes);
    if (++on_line == 6 || len > (int) sizeof(line) - 32) {
      line[len - 1] = '\0';
      ESP_LOGI(TAG, "%s", line);
      len = snprintf(line, sizeof(line), "%s (cont.):", label);
      on_line = 0;
    }
  }
  if (on_line > 0) {
    line[len - 1] = '\0';
    ESP_LOGI(TAG, "%s", line);
  }
}

static void log_heap(const char *label, uint32_t caps) {
  size_t total = heap_caps_get_total_size(caps);
  if (total == 0) return;
  ESP_LOGI(TAG, "%s: %u B free of %u, largest block %u, lowest since boot %u", label,
           (unsigned) heap_caps_get_free_size(caps), (unsigned) total,
           (unsigned) heap_caps_get_largest_free_block(caps), (unsigned) heap_caps_get_minimum_free_size(caps));
}

void dump(const char *why) {
  ESP_LOGI(TAG, "Memory dump (%s); allocation failures since boot: %u", why, (unsigned) failures.load());
  log_heap("Internal RAM", MALLOC_CAP_INTERNAL);
  log_heap("DMA-capable", MALLOC_CAP_DMA);
  log_heap("PSRAM", MALLOC_CAP_SPIRAM);
  log_stacks("Stack free, own tasks", OWN_TASKS);
  log_stacks("Stack free, system tasks", SYSTEM_TASKS);
}

void service(uint32_t now_ms) {
  static uint32_t reported = 0, last_dump_ms = 0, last_stack_ms = 0;
  static bool dumped = false;
  // The previous run's failure, once, whatever the switch says: at boot no
  // log client has connected yet, so wait until one probably has.
  if (prev_valid && !prev_logged && now_ms >= 60000) {
    prev_logged = true;
    ESP_LOGW(TAG, "Before the restart: %s (%u failures); internal RAM then %u B free, largest block %u B",
             describe(prev_record).c_str(), (unsigned) prev_record.count, (unsigned) prev_record.free_internal,
             (unsigned) prev_record.largest_internal);
  }
  uint32_t count = failures.load();
  if (!logging_on.load()) {
    reported = count;  // turning logging on later doesn't replay old failures
    last_stack_ms = now_ms;
    return;
  }
  if (count != reported) {
    ESP_LOGW(TAG, "Allocation failed: %s (%u since boot)", last_failure().c_str(), (unsigned) count);
    reported = count;
    if (!dumped || now_ms - last_dump_ms >= 60000) {
      dumped = true;
      last_dump_ms = now_ms;
      dump("after a failed allocation");
    }
  }
  if (now_ms - last_stack_ms >= 300000) {
    last_stack_ms = now_ms;
    log_stacks("Stack free", OWN_TASKS);
  }
}

}  // namespace memdiag
}  // namespace bambuddy_api
}  // namespace esphome

#else  // desktop simulator: nothing to measure

namespace esphome {
namespace bambuddy_api {
namespace memdiag {
void install() {}
void set_logging(bool) {}
void service(uint32_t) {}
void dump(const char *) {}
uint32_t failure_count() { return 0; }
std::string last_failure() { return "None"; }
uint32_t lowest_stack(std::string *task) {
  if (task != nullptr) task->clear();
  return 0;
}
}  // namespace memdiag
}  // namespace bambuddy_api
}  // namespace esphome

#endif
