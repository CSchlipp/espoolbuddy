#pragma once
#include <algorithm>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <atomic>
#include <functional>
#include <memory>
#include "esphome/core/component.h"
#include "tag_write.h"
#include "memory_diag.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/core/defines.h"

#ifdef USE_BAMBUDDY_SCALE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif

#ifdef USE_ESP32
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_http_server.h"   // httpd_handle_t (console receive server)
#include "esp_http_client.h"   // esp_http_client_method_t (http_request helper)
#include "esp_wifi_types.h"    // wifi_ps_type_t (dynamic WiFi modem sleep in low-power mode)
#else
// ESPHome host platform (host/espoolbuddy_console_host.yaml): no ESP-IDF, so
// the real implementation in bambuddy_api.cpp is compiled out and
// host/bambuddy_api_mock.cpp provides a mock with demo data instead. These
// stand-ins only exist so the class declaration below compiles unchanged —
// the mock never creates a task, mutex or HTTP handle (state_mutex_ stays
// null, so lock_state()/unlock_state() never reach the semaphore calls).
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
typedef struct {} StaticTask_t;
typedef void *httpd_handle_t;
typedef struct httpd_req httpd_req_t;
typedef void *esp_http_client_handle_t;
typedef int esp_http_client_method_t;
typedef int esp_err_t;
typedef int wifi_ps_type_t;
#define WIFI_PS_NONE 0
#define portMAX_DELAY 0
inline bool xSemaphoreTake(SemaphoreHandle_t, int) { return true; }
inline bool xSemaphoreGive(SemaphoreHandle_t) { return true; }
#endif

namespace esphome {
namespace light {
class LightState;
}  // namespace light
}  // namespace esphome

namespace esphome {
namespace bambuddy_api {

// ---------------------------------------------------------------------------
// Type-erasing adapters for optional NFC/speaker hardware.
//
// bambuddy_api.cpp is always compiled, but bambuddy_nfc/rtttl's sources are
// only copied into the build tree when actually referenced in the device's
// YAML (ESPHome only stages configured components) — so bambuddy_api.cpp
// cannot unconditionally #include their headers. NFCScanControlAdapter<T> /
// ChimePlayerAdapter<T> below are templates: their bodies are only compiled
// where they're instantiated, which is the generated main.cpp (via the
// templated set_nfc_component()/set_speaker_component() setters), where the
// concrete type is already known because that device's YAML configured it.
// bambuddy_api.cpp itself only ever sees the abstract interface.
// ---------------------------------------------------------------------------

class NFCScanControl {
 public:
  virtual ~NFCScanControl() = default;
  virtual void set_scan_enabled(bool enabled) = 0;
  virtual void set_low_power(bool low_power) = 0;
  // Host interface of the reader ("SPI" or "I2C"), reported to the backend.
  virtual const char *connection_type() const = 0;
  // Erase the NTAG with this UID (hex) once it is on the reader; the reader
  // reports back with BambuddyAPIComponent::on_tag_erased().
  virtual void request_erase(const std::string &uid) = 0;
};

template<typename T>
class NFCScanControlAdapter : public NFCScanControl {
 public:
  explicit NFCScanControlAdapter(T *nfc) : nfc_(nfc) {}
  void set_scan_enabled(bool enabled) override { nfc_->set_scan_enabled(enabled); }
  void set_low_power(bool low_power) override { nfc_->set_low_power(low_power); }
  const char *connection_type() const override { return nfc_->get_connection_type(); }
  void request_erase(const std::string &uid) override { nfc_->request_erase(uid); }

 private:
  T *nfc_;
};

class ChimePlayer {
 public:
  virtual ~ChimePlayer() = default;
  virtual void play(const std::string &rtttl) = 0;
  virtual bool is_playing() = 0;
  virtual void set_gain(float gain) = 0;
};

template<typename T>
class ChimePlayerAdapter : public ChimePlayer {
 public:
  explicit ChimePlayerAdapter(T *speaker) : speaker_(speaker) {}
  void play(const std::string &rtttl) override { speaker_->play(rtttl); }
  bool is_playing() override { return speaker_->is_playing(); }
  void set_gain(float gain) override { speaker_->set_gain(gain); }

 private:
  T *speaker_;
};

static const char *const TAG = "bambuddy_api";

// Firmware version reported to Bambuddy backend, built as "espoolbuddy-<version>"
// from esphome.project.version so it matches the version shown on the Settings
// screen (ESPHOME_PROJECT_VERSION). Falls back to a bare tag if no project is set.
#ifdef ESPHOME_PROJECT_VERSION
static const char *const FIRMWARE_VERSION = "espoolbuddy-" ESPHOME_PROJECT_VERSION;
#else
static const char *const FIRMWARE_VERSION = "espoolbuddy";
#endif

// Port the console receive server listens on, and the scale pushes to.
// Kept off port 80 so it does not conflict with ESPHome's captive_portal.
static constexpr uint16_t CONSOLE_PUSH_PORT = 8080;

// How often the scale sends a heartbeat to the console (ms).
// The heartbeat response carries any pending command (tare/calibrate/write_tag).
static constexpr uint32_t SCALE_HEARTBEAT_INTERVAL_MS = 1000;
// Faster heartbeat rate used when an NFC tag is present on the scale — reduces
// write_tag command latency so the write starts within ~200 ms of the command
// arriving at the console (instead of waiting up to 1 s at idle rate).
static constexpr uint32_t SCALE_HEARTBEAT_FAST_MS = 200;
// How long (ms) a tare/calibrate command for a remote scale stays deliverable.
// Matches the Bambuddy UI's own confirmation timeout: a command older than this
// has already been reported as failed there, and applying it later (possibly
// with a spool on the platform) would set a wrong zero point.
static constexpr uint32_t PENDING_SCALE_CMD_TTL_MS = 15000;
// Attempts to deliver a write result to Bambuddy when it doesn't answer at
// all. An answered POST is never repeated: Bambuddy acts on the first one.
static constexpr uint8_t WRITE_RESULT_ATTEMPTS = 3;
// tag_uid reported when a write ends without a tag (timeout). Bambuddy's
// write-result requires 8-30 hex characters.
static constexpr const char *WRITE_NO_TAG_UID = "00000000";
// A write on the scale reports its own timeout. The console waits this much
// longer for that report before ending the write itself (scale offline).
static constexpr uint32_t SCALE_WRITE_REPORT_GRACE_MS = 15000;
// A write request (REQUESTING) that hasn't turned into a write by then ends as
// failed (check_pending_write_timeout()); the request and its heartbeat take
// well under this even with slow HTTP.
static constexpr uint32_t TAG_WRITE_REQUEST_TIMEOUT_MS = 30000;
// Scale push: after CONSOLE_BACKOFF_AFTER consecutive failures a console is
// skipped for CONSOLE_BACKOFF_MIN_MS, doubling per further failure up to
// CONSOLE_BACKOFF_MAX_MS. A single failure (a dropped packet) is not skipped,
// so a console that is online doesn't miss pushes over one hiccup.
static constexpr uint8_t  CONSOLE_BACKOFF_AFTER = 2;
static constexpr uint32_t CONSOLE_BACKOFF_MIN_MS = 5000;
static constexpr uint32_t CONSOLE_BACKOFF_MAX_MS = 60000;
// Scale push: most NFC/write-result events queued per console (oldest dropped).
static constexpr size_t   CONSOLE_EVENT_QUEUE_MAX = 16;
// A tare/calibrate request on a local load cell waits for a settled reading.
// The wait covers the filters' delay before a disturbance shows up in the
// reading at all, so "stable" can't just mean "hasn't noticed yet". It's the
// longer of MIN_WAIT and stable_after, because a slower filter chain also needs
// a longer stable_after. TIMEOUT stays below
// PENDING_SCALE_CMD_TTL_MS, the Bambuddy UI's own limit.
static constexpr uint32_t LOCAL_CAPTURE_MIN_WAIT_MS = 1200;
static constexpr uint32_t LOCAL_CAPTURE_TIMEOUT_MS = 10000;
static constexpr int CAPTURE_ERROR_NONE = 0;
static constexpr int CAPTURE_ERROR_NOT_SETTLED = 1;
static constexpr int CAPTURE_ERROR_NO_LOAD = 2;
// Calibrating needs a net reading of at least this many stable_bands.
static constexpr float CALIBRATE_MIN_NET_BANDS = 10.0f;

// Where a device gets its weight from (bambuddy_api `scale:` block).
//   NONE   — no scale (a satellite that only forwards NFC events).
//   REMOTE — a separate scale device pushes readings to this console.
//   LOCAL  — a load-cell sensor wired to this device (scale device, or a
//            console with a built-in load cell).
enum class ScaleSource : uint8_t { NONE, REMOTE, LOCAL };

// How often the console re-checks which inventory Bambuddy uses (ms), in case
// it is switched in Bambuddy's settings. Each check makes Bambuddy ping Spoolman,
// so this is deliberately much slower than the printer poll.
static constexpr uint32_t INVENTORY_MODE_RECHECK_MS = 300000;

// Remaining-filament bar colour, matching Bambuddy's getFillColor thresholds
// (frontend FilamentHoverCard.tsx). Takes the integer percentage remaining
// (0..100), like Bambuddy: <=15 red, <=30 orange, <=50 yellow, else green.
inline uint32_t remaining_bar_color(int pct) {
  if (pct <= 15) return 0xEF4444;  // red
  if (pct <= 30) return 0xF97316;  // orange
  if (pct <= 50) return 0xEAB308;  // yellow
  return 0x22C55E;                 // green
}

/** State of the backend connection */
enum class BackendState {
  DISCONNECTED,
  CONNECTING,
  REGISTERED,
  ERROR,
};

/** State of the last NFC tag */
enum class NFCTagState {
  ABSENT,
  PRESENT,
};

/** Where the most-recent tag was physically scanned */
enum class TagSource {
  LOCAL,  // console's own PN532
  SCALE,  // scale device, received via push
  AMS,    // synthetic: spool ejected from AMS (no physical NFC tag)
};

/** Filament information decoded from NFC tag / backend response */
// ---------------------------------------------------------------------------
// Filament payload decoded from the tag itself.
//
// Carries both tag formats that store filament data on the tag:
//   * Bambu Lab MIFARE Classic tags — the bambuddy_nfc component already reads
//     the encrypted blocks to derive the tray UUID.  Field layout:
//       block 1 -> variant id (8B) + material id (8B)
//       block 2 -> base material     e.g. "PLA"
//       block 4 -> detailed type     e.g. "PLA Matte"
//       block 5 -> colour RGBA (4B) + spool weight (2B) + pad (2B) + diameter (4B)
//       block 6 -> drying temp/time (4B) + pad (2B) + bed temp (2B) + hotend max/min
//   * OpenTag3D NTAGs — the payload of the first NDEF record of MIME type
//     application/opentag3d (https://opentag3d.info/spec).
// It travels with the scan to the UI (unlinked-tag preview), the scale ->
// console push and "Add to Inventory", so that a fully populated spool is
// created instead of a generic PLA / 1000 g placeholder.
// ---------------------------------------------------------------------------
struct TagFilamentInfo {
  bool valid{false};
  // "bambu_lab" | "open_tag_3d" (same values as FilamentInfo::tag_format), or,
  // for a tag only Bambuddy decoded (bambuddy#3657), "openspool" | "filaman"
  std::string format;
  std::string brand;           // "Bambu Lab", or the OpenTag3D manufacturer
  std::string material;        // "PLA"          -> material
  std::string detailed_type;   // "PLA Matte"
  std::string subtype;         // "Matte"        -> subtype
  std::string variant_id;      // "A00-K0"
  std::string material_id;     // "GFA00"        -> slicer_filament
  std::string color_hex;       // "1A1A1A" (no leading #)
  std::string color_name;      // "Charcoal" (falls back to the hex string)
  uint16_t spool_weight{0};    // grams of filament on a full spool
  uint16_t core_weight{0};     // grams of the empty spool (OpenTag3D only, 0 = unknown)
  float diameter{0.0f};        // mm
  uint16_t nozzle_temp_min{0};
  uint16_t nozzle_temp_max{0};
  uint16_t bed_temp{0};
  uint16_t drying_temp{0};
  uint16_t drying_time{0};
  // OpenTag3D only, from this console's reader (a scale doesn't forward them):
  uint16_t version{0};         // Tag Version, 1000 = 1.000
  uint16_t capacity{0};        // data-area bytes from the tag's CC; 0 = not read
  bool cc_copy{false};         // written with a copy of the CC before the message
                               // (Bambuddy before #3500): other readers see it empty
  // Only from Bambuddy's decode of the tag (bambuddy#3657), for "Add to Inventory":
  std::string slicer_name;     // its name for the slicer profile, e.g. "Bambu PLA Basic"
  std::string rgba;            // RRGGBBAA, alpha included (a clear roll is 00000000)
  std::string extra_colors;    // gradient stops, "ff0000ff,00ff00ff"
  std::string effect_type;     // "silk", "matte", ...
  int core_weight_catalog_id{0};  // its spool-catalogue row for core_weight, 0 = none
};

// The bytes a tag's filament data came from, sent with the scan so Bambuddy can
// decode them itself (bambuddy#2685 for Bambu tags, #3657 for NTAGs): the
// backend maps them onto its catalogue and reads formats this firmware doesn't
// (OpenSpool, FilaMan).  Empty when the read found nothing to send.
struct TagRawData {
  std::string ndef_hex;    // NTAG data area from page 4 to the end of the NDEF message, hex
  std::string raw_blocks;  // Bambu tag blocks as a JSON object, {"1":"<32 hex>",...}
};

struct FilamentInfo {
  std::string tray_uuid;
  std::string material_type;  // "PLA"
  std::string color_hex;      // 6-char RGB
  float min_temp = 0;
  float max_temp = 0;
  std::string tag_type;   // "mifare_classic" | "ntag" | "unknown"
  std::string tag_format; // "bambu_lab" | "open_tag_3d" | "ndef" | "" (unknown/not yet set)
  int sak = 0;
  std::string spool_name;
  int spool_id = 0;

  // Enriched detail from GET /api/v1/inventory/spools/{id}
  // (spoolman: GET /api/v1/spoolman/inventory/spools/{id})
  std::string brand;        // "eSUN"
  std::string subtype;      // "Plus"
  std::string color_name;   // "Bone White"
  float label_weight_g = 0; // full spool filament weight (g)
  float weight_used_g = 0;  // filament consumed (g)
  float core_weight_g = 0;  // empty spool body weight (g)
  int location_id = 0;           // 0 if unassigned, or only known by name
  std::string storage_location;  // as StorageLocation::name, "" if unassigned
};

/** One spool slot inside an AMS unit */
struct AMSTray {
  int slot{0};
  bool present{false};
  std::string material_type;  // e.g. "PLA", "PETG"
  std::string color_hex;      // 6-char hex RGB e.g. "FF0000"
  int nozzle_temp_min{0};
  int nozzle_temp_max{0};
  int spool_id{0};            // Bambuddy inventory spool id (0 = unknown)
  float label_weight_g{0.0f}; // full spool filament weight from inventory (g)
  float remaining_g{0.0f};    // estimated remaining filament (g)
  std::string brand;           // e.g. "eSUN" (from inventory spool.brand)
  std::string subtype;         // e.g. "Matte" (from inventory spool.subtype)
  std::string color_name;      // e.g. "Bone White" (from inventory spool.color_name)
};

/** One physical AMS unit (up to 4 trays) */
struct AMSUnit {
  int id{0};
  std::string name;         // e.g. "AMS 1", "AMS HT"
  std::string custom_name;  // user-set label from /ams-labels (empty if none)
  float temp{0.0f};       // chamber temp °C
  int humidity{0};        // 0..100 % (Bambu reports a 1..5 scale on some units)
  int nozzle{-1};         // -1 unknown, 0 = right (R), 1 = left (L)
  bool is_ht{false};      // true for the single-slot AMS HT (high-temp) dryer
  bool is_vt{false};      // true for an external vt_tray slot (single-spool bypass)
  bool drying{false};     // a drying cycle is running (dry_time > 0, countdown not stalled)
  std::vector<AMSTray> trays;
};

/** A unit's name on the slot card and in the assign dialog: its custom name,
 *  "Ext" for an external spool (Ext-L/Ext-R on a dual-nozzle printer), else
 *  AMS-A, AMS-B... by id. */
inline std::string unit_display_name(const AMSUnit &unit, bool dual_nozzle) {
  if (unit.is_vt) return !dual_nozzle ? "Ext" : unit.nozzle == 1 ? "Ext-L" : unit.nozzle == 0 ? "Ext-R" : "Ext";
  if (!unit.custom_name.empty()) return unit.custom_name;
  return std::string("AMS-") + (char) ('A' + unit.id % 26);
}

/** A printer known to the Bambuddy backend */
struct PrinterInfo {
  std::string id;
  std::string name;
  bool online{false};
};

/** Lightweight summary of a spool for the picker grid (9 most-recent) */
struct SpoolSummary {
  int id{0};
  std::string material;    // "PLA"
  std::string brand;       // "eSUN"
  std::string color_hex;   // 6-char RGB
  // Used to skip a *_generation bump (and the UI rebuild/redraw it triggers)
  // when a re-fetch comes back byte-for-byte identical to what's cached.
  bool operator==(const SpoolSummary &o) const {
    return id == o.id && material == o.material && brand == o.brand && color_hex == o.color_hex;
  }
  bool operator!=(const SpoolSummary &o) const { return !(*this == o); }
};

/** A Bambuddy storage location (shelf/bin), optionally linked to an NFC tag */
struct StorageLocation {
  int id{0};
  std::string name;        // with the locations it is in: "Garage / Shelf 2"
  std::string identifier;  // linked tag UID, "" if unlinked
  int spool_count{0};
  // Same purpose as SpoolSummary's — lets api_get_locations() skip
  // storage_locations_generation (and the row rebuild it triggers) when a
  // re-fetch is unchanged from what's cached.
  bool operator==(const StorageLocation &o) const {
    return id == o.id && name == o.name && identifier == o.identifier && spool_count == o.spool_count;
  }
  bool operator!=(const StorageLocation &o) const { return !(*this == o); }
};

/** One spool in the storage view (LocationView) */
struct LocationSpool {
  int id{0};
  std::string material;
  std::string subtype;
  std::string color_name;
  std::string brand;
  std::string color_hex;  // 6-char RGB, "" if unknown
  std::string location;   // storage location name, "" if none
  float label_weight_g{0.0f};
  float remaining_g{0.0f};
  std::string printer;    // where it is loaded, on any printer: the printer's name
  std::string slot;       // ... and "AMS-A \xC2\xB7 2", "Ext"; "" if not loaded
  bool loaded() const { return !slot.empty(); }
  int remaining_pct() const {
    if (label_weight_g <= 0.0f) return -1;
    int pct = (int) (remaining_g * 100.0f / label_weight_g + 0.5f);
    return pct < 0 ? 0 : pct > 100 ? 100 : pct;
  }
  bool operator==(const LocationSpool &o) const {
    return id == o.id && material == o.material && subtype == o.subtype && color_name == o.color_name &&
           brand == o.brand && color_hex == o.color_hex && location == o.location &&
           label_weight_g == o.label_weight_g && remaining_g == o.remaining_g && printer == o.printer &&
           slot == o.slot;
  }
  bool operator!=(const LocationSpool &o) const { return !(*this == o); }
};

/** What the storage view shows. Its spools are read separately
 *  (get_location_spools()), and none of it is in DisplayState: that is copied
 *  several times a second, and a location can hold a lot of spools. */
struct LocationView {
  enum Kind : uint8_t {
    CLOSED,
    LOCATION,    // one storage location (location_id)
    GROUP,       // every location named `name` or below it (`name / ...`, `name - ...`)
    UNASSIGNED,  // spools without a storage location
  } kind{CLOSED};
  enum State : uint8_t { LOADING, READY, FAILED } state{LOADING};
  int location_id{0};
  std::string name;
  bool stale{false};        // READY, but the last refresh failed
  uint32_t updated_ms{0};   // millis() of the last complete read
  int total{0};             // spools found; more than are kept if above MAX_SPOOLS
  uint32_t generation{0};   // bumped when the spools or the state change
  static constexpr size_t MAX_SPOOLS = 90;
};

// A location name can have levels: "Garage / Shelf 1" or "Garage - Shelf 1".
// Returns where the next separator (3 characters) starts, npos if there is none.
inline size_t location_level_end(const std::string &name, size_t from = 0) {
  return std::min(name.find(" / ", from), name.find(" - ", from));
}

/** A row of the list of storage locations: a location, or a group of them. */
struct LocationRow {
  int indent;
  std::string label;
  int count;  // spools, -1 if unknown
  LocationView::Kind kind;
  int location_id;
  std::string name;
  bool linked{false};  // has an NFC tag
};

// Whether a location name is `prefix` itself or a level below it.
inline bool location_in_group(const std::string &name, const std::string &prefix) {
  return name.compare(0, prefix.size(), prefix) == 0 &&
         (name.size() == prefix.size() || location_level_end(name, prefix.size()) == prefix.size());
}

// Whether a LocationView of this kind (its location_id, name) covers a location.
inline bool location_in_view(const StorageLocation &loc, int kind, int location_id, const std::string &name) {
  return kind == LocationView::LOCATION ? loc.id == location_id
                                        : kind == LocationView::GROUP && location_in_group(loc.name, name);
}

/** A Bambuddy smart plug relevant to the current context (see
 *  DisplayState::plugs) — either assigned to the selected printer, or not
 *  assigned to any printer at all. */
struct SmartPlug {
  int id{0};
  std::string name;
  bool on{false};
  bool operator==(const SmartPlug &o) const {
    return id == o.id && name == o.name && on == o.on;
  }
  bool operator!=(const SmartPlug &o) const { return !(*this == o); }
};

// A tag write as the console shows it (the write-status modal).
enum class TagWriteStage : uint8_t {
  NONE,        // nothing to show
  REQUESTING,  // request_tag_write() is asking Bambuddy to queue the write
  WAITING,     // armed here, or sent to the scale: waiting for a tag
  WRITING,     // the tag is being written
  DONE,
  FAILED,      // tag_write_message says why
};

// What the tag on the reader holds compared with its spool, for the tag chip
// on the spool view (update_tag_state_locked()).
enum class TagState : uint8_t {
  NONE,     // no OpenTag3D data read (blank, other NDEF data, Bambu, AMS): no chip text
  MATCHES,  // OpenTag3D data that agrees with the spool
  DIFFERS,  // OpenTag3D data whose material, brand or colour disagrees
  // The data agrees, but a rewrite would improve the tag (this reader only):
  NEEDS_REWRITE,  // written with a CC copy in the data area (Bambuddy before
                  // maziggy/bambuddy#3500): other readers see it as empty
  OLDER_FORMAT,   // OpenTag3D v1 on an NTAG215/216, and Bambuddy sends v2
};

// A spool looked up by ID for the spool-ID keypad (lookup_spool()).
struct SpoolLookup {
  enum State : uint8_t { IDLE, LOADING, FOUND, NOT_FOUND, FAILED };
  int spool_id{0};      // the ID asked for (0 = none)
  State state{IDLE};    // NOT_FOUND: Bambuddy has no such spool; FAILED: no answer
  std::string material;
  std::string subtype;
  std::string brand;
  std::string color_name;
  std::string color_hex;  // RRGGBB
};

/** Display state shared between the component and LVGL callbacks */
struct DisplayState {
  BackendState backend_state = BackendState::DISCONNECTED;
  NFCTagState nfc_state = NFCTagState::ABSENT;
  std::string last_tag_uid;
  FilamentInfo current_filament;
  float weight_grams = 0.0f;
  bool weight_stable = false;
  std::string status_message;
  bool nfc_ok = false;
  bool scale_ok = false;
  int uptime_s = 0;
  std::string ip_address;
  float calibration_factor{1.0f};  // current scale calibration factor (from backend)

  // Sticky spool selection: once a tag resolves to a spool it stays displayed
  // until the user dismisses it or another spool is scanned (tag removal alone
  // does NOT clear it).
  bool spool_selected = false;

  // Auto-assign TTL: absolute millis() deadline while a spool awaits slot load.
  // 0 = no active pending assignment (spool_id == 0 or already assigned/expired).
  // The UI lambda computes remaining_s = (spool_assign_expiry_ms - millis()) / 1000.
  uint32_t spool_assign_expiry_ms{0};

  // Brief notification after a successful auto-assignment (cleared by component
  // ~4 s later, which also clears spool_selected).
  bool assign_success{false};
  std::string assign_slot_desc;  // e.g. "AMS-B · Slot 2"
  // Assigned, but the slot's settings didn't reach the printer: the reason,
  // shown under "Assigned:" in amber. Empty when they did.
  std::string assign_warn;
  // Bambuddy's pending load (bambuddy#3756): a slot loading ("Loading into
  // AMS-A · Slot 4…", teal) or why nothing was assigned (amber), shown beside
  // Done. assign_note_short is the Console Lite's shorter text.
  std::string assign_note;
  std::string assign_note_short;
  bool assign_note_loading{false};

  // Printer & AMS state
  std::vector<PrinterInfo> printers;
  int selected_printer_idx{0};
  std::string selected_printer_id;
  bool printer_connected{false};
  // True when the backend reports the printer is waiting for the user to
  // physically clear the build plate (awaiting_plate_clear on GET
  // /api/v1/printers/{id}/status) AND BamBuddy's require_plate_clear setting is
  // on (otherwise nothing waits on the confirmation). Drives the
  // almost-full-screen confirm popup.
  bool awaiting_plate_clear{false};


  std::vector<AMSUnit> ams_units;
  bool dual_nozzle{false};  // printer reports two nozzles → split AMS view L/R
  // Currently fed tray (global ID): 254 = external spool, 255 = no filament,
  // otherwise ams_id * 4 + slot_id.
  int tray_now{255};

  // Recent spools for the NFC picker grid (up to 9, sorted by ID descending)
  std::vector<SpoolSummary> recent_spools;
  bool recent_spools_loading{false};
  // Bumped on every completed fetch so the UI repopulates the picker grid even
  // when the spool count is unchanged (e.g. a new spool was added meanwhile).
  uint32_t recent_spools_generation{0};

  // Deadline (millis) for the unlinked-tag sticky panel. Mirrored from the
  // private unlinked_tag_expiry_ms_ so the YAML can show a countdown.
  uint32_t unlinked_tag_expiry_ms{0};

  // Filament payload decoded from the current tag (Bambu Lab or OpenTag3D;
  // valid == false for any other tag).  Shown on the unlinked-tag panel so the user sees what
  // "Add to Inventory" will create, and sent along by create_spool_from_tag().
  // Replaced on every new scan by on_tag_scanned() so a stale payload can
  // never be attached to another tag; survives tag removal so the sticky
  // unlinked panel keeps showing it.
  TagFilamentInfo tag_filament;

  // True while the TAG_SCANNED HTTP call to the backend is in flight.
  // Suppresses the "unlinked tag" panel so it does not flash up before the
  // backend response arrives and resolves the tag to a spool (or confirms it
  // is genuinely unlinked).  Cleared by api_tag_scanned() on both success
  // and failure, and by on_tag_removed() in case the tag leaves mid-flight.
  bool tag_resolving{false};

  // Incremented every time on_tag_scanned() fires for a tag that resolves
  // (or may resolve) to a spool.  The UI lambda tracks this to detect a new
  // physical scan even when nfc_state stays PRESENT (e.g. during the
  // unlinked-tag sticky TTL), and to auto-switch to the NFC tab.  Use case:
  // if the user discards an unlinked tag, removes it, then taps it again,
  // the generation change clears nfc_unlinked_dismissed so the panel
  // re-appears. NOT bumped for a storage-location tag scan — that must not
  // yank the user onto the NFC tab (e.g. mid "Scan to Link" on the Settings
  // screen) — see scan_chime_generation for the cue that does cover those.
  uint32_t nfc_scan_generation{0};

  // Incremented on every physical tag scan, spool or storage-location alike
  // (on_tag_scanned() bumps it unconditionally, before either path runs).
  // Only drives the audio "tag scanned" chime — kept separate from
  // nfc_scan_generation so a location-tag scan still gets a chime without
  // also triggering that generation's tab-switch/panel side effects.
  uint32_t scan_chime_generation{0};

  bool propose_archive{false};  // set when Quick Weight confirms 0g remaining
  // The tag chip: what the tag holds compared with the spool shown, and
  // whether the tag menu can write it (an NTAG linked to the spool, on this
  // console's reader or the scale's, not an AMS tray; it need not be on the
  // reader: the write waits for it). Derived: snapshot() recomputes both.
  TagState tag_state{TagState::NONE};
  bool tag_writable{false};

  // Tag write shown in the write-status modal.
  TagWriteStage tag_write_stage{TagWriteStage::NONE};
  int tag_write_spool_id{0};
  bool tag_write_on_scale{false};      // waiting on the scale's reader
  uint32_t tag_write_deadline_ms{0};   // WAITING: millis() when the write gives up
  std::string tag_write_message;       // FAILED: the reason
  bool tag_write_erase{false};         // the modal shows Unlink + Erase, not a write

  // The spool matching the ID typed on the spool-ID keypad.
  SpoolLookup spool_lookup;

  // AMS removal toast — shown on the AMS tab for 5 s after a spool is ejected
  uint32_t ams_removed_toast_expiry_ms{0};
  std::string ams_removed_spool_desc;

  // Storage locations. Refreshed periodically and when the Storage
  // tab shows the list.
  std::vector<StorageLocation> storage_locations;
  bool storage_locations_loading{false};
  uint32_t storage_locations_generation{0};
  // A location tag was scanned with no spool staged: the UI opens the storage
  // view for location_tag_id each time the generation changes.
  int location_tag_id{0};
  uint32_t location_tag_generation{0};
  // Set by the tag button of a location on the Storage tab; the next
  // NFC scan links that tag's UID to this location instead of resolving it
  // as a spool tag. 0 = not in link mode.
  int location_link_pending_id{0};
  // Set instead of proceeding when a link-mode scan's UID is already linked
  // to a *different* location (guards against one tag silently ending up
  // linked to two locations, which would make scanning it ambiguous).
  // Holds a ready-to-show message naming the other location; "" = no
  // conflict. Cleared by begin_link_location_tag()/cancel_link_location_tag().
  std::string location_link_conflict_msg;

  // Smart plugs relevant to the current context — every plug assigned to
  // the selected printer, plus every plug with no printer assigned at all
  // (printer_id == null). Backs both the quick-settings Power tile and the
  // long-press "all plugs" popup. Refreshed on the same poll cadence as the
  // printer/AMS fetch, and again whenever the popup is opened.
  std::vector<SmartPlug> plugs;
  uint32_t plugs_generation{0};
  // Which entry in `plugs` (by id), if any, is the selected printer's
  // designated power-control plug — the first one (in backend list order)
  // assigned to this printer with controls_printer_power=true. 0 = none
  // (quick-settings tile stays hidden; the popup still lists every plug
  // above regardless).
  int power_plug_id{0};
};

/**
 * BambuddyAPIComponent
 *
 * ESPHome component that implements the SpoolBuddy daemon behaviour targeting
 * the Bambuddy backend API.  It:
 *   - Registers the device on startup (retries until success)
 *   - Sends periodic heartbeats and processes commands from the backend
 *   - Accepts NFC tag-scanned / tag-removed callbacks from BambuddyNFCComponent
 *   - Reads weight from a local load-cell sensor or a remote scale device
 *   - Maintains a DisplayState struct that LVGL lambdas can query
 *   - Ignores the SSH key Bambuddy sends (ESPHome can't accept SSH)
 */
class BambuddyAPIComponent : public Component {
 public:
  // ---- ESPHome lifecycle ----
  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  // ---- Configuration setters (called from generated code) ----
  void set_backend_url(const std::string &url) { backend_url_ = url; }
  void set_api_key(const std::string &key) { api_key_ = key; }
  void set_device_id(const std::string &id) { device_id_ = id; }
  void set_hostname(const std::string &hostname) { hostname_ = hostname; }
  void set_heartbeat_interval(uint32_t ms) { heartbeat_interval_ms_ = ms * 1000; }
  void set_heartbeat_fail_threshold(uint8_t n) { heartbeat_fail_threshold_ = n; }
  void set_scale_report_interval(uint32_t ms) { scale_report_interval_ms_ = ms; }
  void set_printer_poll_interval(uint32_t s) { printer_poll_interval_ms_ = s * 1000; }
  // Weight source (`scale:` block) and its settings.
  void set_scale_source(ScaleSource s) { scale_source_ = s; }
  void set_remote_scale_timeout(uint32_t ms) { remote_scale_timeout_ms_ = ms; }
#ifdef USE_BAMBUDDY_SCALE_SENSOR
  void set_scale_sensor(sensor::Sensor *s) { scale_sensor_ = s; }
#endif
  void set_local_scale_stable_after(uint32_t ms) { local_stable_after_ms_ = ms; }
  void set_local_scale_stable_band(float units) { local_stable_band_ = units; }
  void set_local_scale_timeout(uint32_t ms) { local_timeout_ms_ = ms; }
  // Satellite only: base URL of a console to push data to — no port suffix
  // (e.g. "http://espoolbuddy-console.local").  CONSOLE_PUSH_PORT is appended
  // automatically when building push request URLs and starting the receive server.
  // Called once per configured console_url entry; the first call's console
  // drives connectivity, but every console's commands are still honored
  // (see post_to_consoles()).
  void add_console_url(const std::string &url) { console_urls_.push_back(url); }

  // ---- Optional hardware this device may not have ----
  // When not set (nullptr), the corresponding calls below are no-ops and the
  // backend is told the hardware is absent, instead of the caller needing the
  // hardware to actually exist. Templated so the concrete NFC/speaker type is
  // only resolved at the generated-code call site (see the adapter comment
  // above) — never inside this always-compiled component.
  // set_nfc_component() is called by bambuddy_nfc's own generated code (it
  // registers itself via its api_id), so a configured reader is always wired.
  template<typename T> void set_nfc_component(T *nfc) {
    nfc_owned_.reset(new NFCScanControlAdapter<T>(nfc));
    nfc_ = nfc_owned_.get();
  }
  template<typename T> void set_speaker_component(T *speaker) {
    speaker_owned_.reset(new ChimePlayerAdapter<T>(speaker));
    speaker_ = speaker_owned_.get();
  }
  void set_backlight_component(light::LightState *backlight) { backlight_ = backlight; }
  bool has_nfc() const { return nfc_ != nullptr; }
  bool has_speaker() const { return speaker_ != nullptr; }
  // Chime volume: 0 = Low, 1 = Med, 2 = High. Applies from the next chime.
  // ESPHome maps gain linearly to dB, so these are about 7 dB apart. High is
  // the level the chimes have always played at.
  void set_chime_level(int level) {
    static constexpr float GAINS[3] = {0.40f, 0.55f, 0.70f};
    if (speaker_ != nullptr) speaker_->set_gain(GAINS[clamp(level, 0, 2)]);
  }

  // Gated wrappers — safe to call regardless of whether NFC/speaker hardware
  // is configured; no-op (or a harmless default) when absent.
  void set_nfc_scan_enabled(bool enabled);
  void set_nfc_low_power(bool low_power);
  void play_chime(const std::string &rtttl);
  bool chime_playing() const;
  // Sleep / low-power mode. After sleep_timeout of UI inactivity the YAML sleep
  // state machine turns the backlight off and calls set_low_power(true), which
  // multiplies the printer-poll cadence by sleep_factor to cut backend traffic.
  // The heartbeat keeps its normal cadence, so Bambuddy keeps it online.
  // set_sleep_timeout takes seconds (0 = feature disabled);
  // the UI calls it on every refresh with its Settings value, so the 600 s
  // default below only covers the moments after boot.
  void set_sleep_timeout(uint32_t s) { sleep_timeout_ms_ = s * 1000; }
  void set_sleep_factor(uint32_t f) { low_power_factor_ = (f < 1) ? 1 : f; }
  uint32_t sleep_timeout_ms() const { return sleep_timeout_ms_; }
  // Console only: header clock format. true = 24-hour (14:05), false = 12-hour
  // (2:05 PM). Follows Bambuddy's time_format setting — see api_get_settings().
  bool clock_24h() const { return clock_24h_; }
  // Whether an AMS-loaded spool's storage location should be cleared
  // automatically (Bambuddy itself does not do this). Mirrored at boot and
  // on every toggle from the persisted `clear_location_on_ams_load` global.
  void set_clear_location_on_ams_load(bool v) { clear_location_on_ams_load_ = v; }

  // Called by UI to persist printer selection across reboots
  void set_selected_printer(int idx);

  // Called by the AMS slot detail modal to remove an inventory assignment for
  // a given slot.  Immediately zeroes the local spool_id for visual feedback
  // and enqueues an HTTP DELETE to the backend.
  void clear_slot_assignment(int ams_id, int tray_slot);

  // Directly assign an inventory spool to an (empty) AMS slot — used by the
  // assign-by-id dialog, no tag scan required. Enqueues an HTTP POST; on success
  // the assignment cache is refreshed so the slot shows the spool.
  void assign_spool_to_slot(int spool_id, int ams_id, int tray_slot);

  // NFC picker — fetch up to 9 most-recently-created spools for the picker UI.
  void request_recent_spools();
  // Spool-ID keypad: look up spool_id in Bambuddy, for the line naming the
  // spool under the typed number. 0 clears the lookup.
  void lookup_spool(int spool_id);
  SpoolLookup get_spool_lookup() {
    lock_state();
    SpoolLookup l = display_state_.spool_lookup;
    unlock_state();
    return l;
  }

  // ---- Storage locations ----
  // Fetch the full list of storage locations for the Settings screen and for
  // the tag-scan-time identifier cache. Enqueues FETCH_LOCATIONS.
  void request_storage_locations();
  // Arm "link mode": the next NFC scan links that tag's UID to this location
  // instead of resolving it as a spool tag. No HTTP call happens here.
  void begin_link_location_tag(int location_id);
  // Cancel a pending "link mode" (the modal's Cancel button) without linking
  // anything. No-op if link mode isn't currently armed.
  void cancel_link_location_tag();
  // Clear a location's linked tag (PATCH identifier:"").
  void unlink_location_tag(int location_id);
  // Link the unlinked tag shown (last_tag_uid) to a storage location, replacing
  // the location's tag if it has one. Refused, like "link mode", when the tag
  // already belongs to another location or a spool.
  void link_scanned_tag_to_location(int location_id);
  // Move a spool to a storage location (the location picker), or clear its
  // location with location_id 0. Enqueues SET_SPOOL_LOCATION, the same job a
  // location-tag scan uses.
  void set_spool_location(int spool_id, int location_id);

  // ---- Storage view ----
  // Show the spools of one location (LOCATION, id), of every location below a
  // name (GROUP, name), or without a location (UNASSIGNED). The HTTP task
  // reads the spool list now and keeps it fresh until close_location_view().
  void open_location_view(LocationView::Kind kind, int location_id, const std::string &name);
  void close_location_view();
  void refresh_location_view();  // the Retry button
  LocationView get_location_view() {
    lock_state();
    LocationView v = location_view_;
    unlock_state();
    return v;
  }
  std::vector<LocationSpool> get_location_spools() {
    lock_state();
    std::vector<LocationSpool> v = location_spools_;
    unlock_state();
    return v;
  }

  // ---- Smart plugs ----
  // Fetch the plug list, filter it down to `plugs` (every plug assigned to
  // the selected printer, plus every plug assigned to none), and pick
  // power_plug_id — the first entry (in backend list order) assigned to
  // this printer with controls_printer_power=true. Enqueues FETCH_POWER_PLUG.
  // Called on the same poll cadence as the printer/AMS fetch, and again
  // when the "all plugs" popup opens (its list wants to be fresh).
  void request_power_plug();
  // Flip a plug's state: reads its last-known `on` from the cached `plugs`
  // list and sends the opposite state explicitly ("on"/"off", not
  // "toggle" — so a second tap before the first completes converges on the
  // button's own last requested state instead of an unknown server-side
  // toggle race). Updates that entry's `on` optimistically, under lock,
  // before the HTTP call even starts, so anything reading `plugs` picks up
  // the change on the next ~400ms interval tick instead of waiting on a
  // full network round trip. No-op if plug_id isn't in `plugs`.
  void toggle_plug(int plug_id);
  // Convenience wrapper for the quick-settings tile's short-press, which
  // only ever acts on power_plug_id.
  void toggle_power_plug();

  // Link the current NFC tag (last_tag_uid) to an existing inventory spool.
  // Enqueues LINK_TAG_TO_SPOOL; on success fetches the spool and sets
  // spool_selected = true.
  void link_tag_to_spool(int spool_id);

  // Remove the tag link from the current spool (sends PATCH with tag_uid="").
  // On success sets spool_selected = false so the unlinked panel re-appears.
  // erase_uid (Unlink + Erase): erase this tag once the unlink has succeeded.
  void unlink_current_tag(const std::string &erase_uid = "");
  // Whether the tag on this console's reader is an NTAG holding data that
  // "Unlink + Erase" could clear (not a tag forwarded from the scale).
  bool current_tag_erasable() {
    lock_state();
    const auto &fi = display_state_.current_filament;
    const bool r = nfc_ != nullptr && display_state_.nfc_state == NFCTagState::PRESENT &&
                   last_tag_source_ == TagSource::LOCAL && fi.tag_type == "ntag" &&
                   (fi.tag_format == "open_tag_3d" || fi.tag_format == "ndef");
    unlock_state();
    return r;
  }
  // "Unlink + Erase" in the unlink confirm: unlink, and once Bambuddy has
  // confirmed it, erase the tag (its NDEF message emptied).
  void unlink_and_erase_current_tag();
  // Show an erase in the write-status modal: WRITING while it runs, then
  // DONE or FAILED (msg). It stays up until OK, on whatever tab is showing.
  void set_tag_erase_stage(TagWriteStage stage, const std::string &msg = "") {
    set_tag_write_stage(stage, 0, msg);
    lock_state();
    display_state_.tag_write_erase = true;
    unlock_state();
  }
  // The reader's answer to NFCScanControl::request_erase().
  void on_tag_erased(const std::string &uid, bool success, const std::string &msg);

  // Create a minimal PLA spool in inventory pre-linked to the current tag,
  // then fetch it and set spool_selected = true.
  void create_spool_from_tag();

  // Record the current scale reading (filament + spool body) as the new weight
  // for a spool. Enqueues UPDATE_SPOOL_WEIGHT; the HTTP task POSTs the raw
  // total_grams to POST /scale/update-spool-weight and Bambuddy handles
  // core_weight subtraction and Spoolman routing server-side. The local display
  // is updated optimistically using core_weight_g fetched from the spool detail.
  void record_scale_weight(int spool_id, float total_grams);

  // Archive a spool; dismiss_archive_proposal() cancels without action.
  void archive_spool(int spool_id);

  // Spool label as a PNG drawn by Bambuddy (POST /inventory/labels, or
  // /spoolman/labels), for a label printer module. request_label_png() queues
  // the fetch; poll_label_png() reports its state and, once READY, moves the
  // PNG into `png` and resets to NONE. One label at a time: a new request
  // replaces the one in hand.
  enum LabelFetch : uint8_t { LABEL_NONE, LABEL_PENDING, LABEL_READY, LABEL_FAILED };
  // fields: Bambuddy label field names, comma-separated; empty = Bambuddy's default set.
  void request_label_png(int spool_id, const std::string &tmpl, const std::string &fields, int dpi);
  LabelFetch poll_label_png(std::string &png);
  // Gives up on the fetch (the caller timed out); a late answer is dropped.
  void cancel_label_png();

  // Build-plate-clear confirmation popup (gated by a runtime settings toggle
  // in the YAML). confirm_plate_cleared() optimistically clears the local
  // flag and notifies the backend via POST /api/v1/printers/{id}/clear-plate.
  // dismiss_plate_clear_popup() (the "Discard" button) does NOT touch
  // awaiting_plate_clear — the backend is not notified, so its flag stays
  // true until it's actually cleared some other way. The YAML-side
  // plate_clear_dismissed global (not this flag) is what suppresses the
  // popup from reappearing on the next poll while it's still true.
  // display_state_.awaiting_plate_clear is already gated on Bambuddy's
  // "Require plate-clear confirmation" setting, which is the popup's only
  // on/off switch.
  void confirm_plate_cleared();
  void dismiss_plate_clear_popup() { set_status("Plate clear dismissed"); }
  void dismiss_archive_proposal() {
    lock_state();
    display_state_.propose_archive = false;
    unlock_state();
  }

  // ---- Tag writes started on the console ----
  // "Write" in the tag menu: ask Bambuddy to queue a write of the spool shown on
  // the NFC tab to this console. Bambuddy builds the bytes and sends write_tag
  // back in the next heartbeat, which is sent at once.
  void request_tag_write();
  // The modal's Cancel, while the write waits for a tag: ends it as failed
  // ("Cancelled on the console"), which is how Bambuddy learns of it.
  void cancel_tag_write();
  // The modal's OK on a finished write.
  void dismiss_tag_write() { set_tag_write_stage(TagWriteStage::NONE); }
  // For a UI without the write popup (the Lite): true while a tag write is
  // under way. Once one has ended, puts its result in the status line and
  // clears it, as the popup's OK does, and returns false. Checked and cleared
  // under one lock, so a write started meanwhile isn't dismissed.
  bool tag_write_status_poll() {
    lock_state();
    auto &ds = display_state_;
    const TagWriteStage st = ds.tag_write_stage;
    std::string result;
    if (st == TagWriteStage::DONE || st == TagWriteStage::FAILED) {
      result = st == TagWriteStage::DONE ? (ds.tag_write_erase ? "Tag erased" : "Tag written")
               : (ds.tag_write_erase ? "Tag not erased: " : "Tag write failed: ") + ds.tag_write_message;
      ds.tag_write_stage = TagWriteStage::NONE;
      ds.tag_write_spool_id = 0;
      ds.tag_write_message.clear();
      ds.tag_write_erase = false;
    }
    unlock_state();
    if (!result.empty()) set_status(result);
    return st == TagWriteStage::REQUESTING || st == TagWriteStage::WAITING ||
           st == TagWriteStage::WRITING;
  }

  // Show a tag write in the write-status modal.
  void set_tag_write_stage(TagWriteStage stage, int spool_id = 0, const std::string &msg = "",
                           bool on_scale = false) {
    lock_state();
    auto &ds = display_state_;
    ds.tag_write_stage = stage;
    ds.tag_write_spool_id = stage == TagWriteStage::NONE ? 0 : spool_id;
    ds.tag_write_message = msg;
    ds.tag_write_erase = false;
    if (stage == TagWriteStage::WAITING) {
      ds.tag_write_on_scale = on_scale;
      ds.tag_write_deadline_ms = millis() + WRITE_ARM_TTL_MS;
    }
    if (stage == TagWriteStage::REQUESTING) tag_write_requested_ms_ = millis();
    unlock_state();
  }

  // Attach a decoded filament payload to the tag that was already reported via
  // on_tag_scanned().  Superseded by on_tag_scanned()'s `filament` parameter,
  // which is what the NFC component uses: passing the payload with the scan is
  // the only way it reaches a scale device's push to the console, because that
  // push is queued from inside on_tag_scanned().  Kept for callers that decode
  // a tag out of band.  Runs on the NFC poll task, so keep it brief.
  void set_tag_filament(const TagFilamentInfo &info) {
    lock_state();
    display_state_.tag_filament = info;
    unlock_state();
  }

  // Called by UI to clear the currently displayed (sticky) spool.
  void dismiss_spool() {
    lock_state();
    display_state_.spool_selected = false;
    display_state_.current_filament = FilamentInfo{};
    display_state_.status_message = "Spool dismissed";
    display_state_.spool_assign_expiry_ms = 0;
    display_state_.assign_success = false;
    display_state_.assign_slot_desc.clear();
    clear_assign_note_locked();
    display_state_.propose_archive = false;
    display_state_.unlinked_tag_expiry_ms = 0;
    pending_assign_spool_id_ = 0;
    unlinked_tag_expiry_ms_ = 0;
    unlock_state();
    assign_clear_ms_ = 0;
  }

  // ---- Callbacks from NFC component ----
  // `filament` carries the payload decoded from a Bambu Lab or OpenTag3D tag,
  // or nullptr when the tag carries none / the decode failed.  Passing it in (rather than
  // a separate setter afterwards) keeps the scale push race-free: the value is
  // snapshotted into the queued job while the caller still owns it.
  // ndef_format: what the NFC component's NDEF read found on an NTAG
  // ("open_tag_3d", "ndef", or "" for blank/unread), passed in with the scan
  // so a scale can forward it in the same push.
  // raw: the tag bytes Bambuddy decodes itself (TagRawData), or nullptr.
  void on_tag_scanned(const std::string &uid, const std::string &tray_uuid,
                      int sak, const std::string &tag_type,
                      const TagFilamentInfo *filament = nullptr,
                      const std::string &ndef_format = "",
                      const TagRawData *raw = nullptr);
  void on_tag_removed(const std::string &uid);

#ifdef USE_HOST
  // ---- Desktop simulator only (implemented in host/bambuddy_api_mock.cpp) ----
  // Drive flows that need real hardware or a backend round trip on a device,
  // from the host YAML's "Simulate ..." buttons and the docs screenshot run.
  void sim_ams_insert();      // load the pending spool into the first empty AMS slot
  void sim_assign_timeout();  // expire the pending auto-assignment now
  void sim_scale_reading(float gross, bool stable);  // a reading from the scale
  void sim_scale_offline();   // stop scale pushes (scale_ok = false)
  void sim_location_view(LocationView::State state, bool stale);  // e.g. FAILED: the spools couldn't be read
  void sim_plate_clear();     // printer waits for the build plate to be cleared
  void sim_ams_remove();      // take the first assigned spool out of the AMS
  void sim_tag_write_result(bool success);  // finish the write shown in the modal
  // A pending-load GET result for the waiting spool (bambuddy#3756): "pending"
  // with a slot (loading), "assigned", "failed" with a reason, "expired".
  void sim_pending_load(const char *state, int ams_id = -1, int tray_id = -1, bool configured = true,
                        bool printer_offline = false, const char *reason = "");
#endif

  // ---- Pending NTAG write (see TagWriteCoordinator, tag_write.h) ----
  // True while a write waits for a tag.
  bool has_pending_write() { return tag_write_.armed(); }
  // Take the armed write so this caller alone reports its outcome; copies the
  // NDEF bytes (from page 4 on) and the spool id. False if nothing is armed.
  bool claim_pending_write(std::vector<uint8_t> *ndef, std::vector<uint8_t> *ndef_v2,
                           int *spool_id);
  // Ends the armed or running write and reports it: to Bambuddy in console
  // mode, to the console on a scale. Ignored when no write is active.
  void on_write_tag_result(const std::string &uid, bool success, const std::string &msg);

  // ---- Satellite status (console_url set) ----
  // Number of consoles a push from this device succeeded to within timeout_ms,
  // out of console_count(). Drives the scale's status LED (green = all,
  // blue = some, red = none). Safe to call from any task: console_workers_
  // is only resized in setup(), and the uint32_t reads are atomic.
  size_t console_count() const { return console_workers_.size(); }
  size_t consoles_connected(uint32_t timeout_ms = 5000) const {
    uint32_t now = millis();
    size_t n = 0;
    for (const auto &w : console_workers_)
      if (w->last_ok_ms > 0 && (now - w->last_ok_ms) < timeout_ms) n++;
    return n;
  }

  // Thread-safe copy of the display state for the LVGL render lambda.
  // Takes the state mutex, copies, releases — never blocks on HTTP.
  DisplayState snapshot();

  // Status line accessors for the UI. The generation changes on every
  // set_status(), so a button's feedback can render on the next main-loop
  // iteration, and repeating the same message still counts as new.
  uint32_t status_generation() const { return status_generation_.load(); }
  std::string get_status() {
    lock_state();
    std::string m = display_state_.status_message;
    unlock_state();
    return m;
  }

  // Lightweight scale-only accessor for the on_loop weight display — just 3
  // primitives under the lock, unlike snapshot() which deep-copies the whole
  // DisplayState (printers/AMS vectors included). Cheap enough to call every
  // main-loop iteration so the weight label updates the instant a push lands,
  // instead of waiting on the (slower, heavier) polling interval.
  void get_weight(float &grams, bool &stable, bool &ok) {
    lock_state();
    grams  = display_state_.weight_grams;
    stable = display_state_.weight_stable;
    ok     = display_state_.scale_ok;
    unlock_state();
  }

  // Like get_weight(), but always net grams, for the scale's Home Assistant
  // weight sensor. A satellite keeps the gross reading in display_state_ and
  // applies tare and factor only when it pushes (api_scale_push_weight()), so
  // apply them here the same way. ok follows the weight source's liveness.
  void get_net_weight(float &grams, bool &stable, bool &ok) {
    lock_state();
    grams  = display_state_.weight_grams;
    if (satellite()) grams = (grams - tare_offset_) * calibration_factor_;
    stable = display_state_.weight_stable;
    ok     = scale_connected();
    unlock_state();
  }

  // Thread-safe setter for the NFC health flag (called from the NFC task).
  void set_nfc_ok(bool ok) {
    lock_state();
    display_state_.nfc_ok = ok;
    unlock_state();
  }

  // Health flags for the diagnostic binary sensors (health.yaml,
  // app_scale.yaml): one short lock, no DisplayState copy. printer_ok also
  // requires the backend to be up, because printer_connected keeps its last
  // value once the status poll stops getting through. scale_ok is the weight
  // source's liveness (scale_connected()), false when none is configured.
  void get_health(bool &backend_ok, bool &printer_ok, bool &nfc_ok, bool &scale_ok) {
    lock_state();
    backend_ok = display_state_.backend_state == BackendState::REGISTERED;
    printer_ok = backend_ok && display_state_.printer_connected;
    nfc_ok     = display_state_.nfc_ok;
    scale_ok   = scale_connected();
    unlock_state();
  }
  // True when a weight source (local load cell or remote scale) is configured.
  bool has_scale() const { return scale_source_ != ScaleSource::NONE; }

  // ---- Tare support ----
  // Single tare entry point for both the UI tare button and the backend
  // "tare" command (handle_command).  Routing by weight source: LOCAL →
  // local_tare(); REMOTE scale connected → deliver via its next heartbeat
  // response; otherwise only shows "No scale connected" (nothing is posted
  // to Bambuddy, so its UI times out instead of storing a bogus tare).
  void request_tare();

  // ---- Local tare (scale: type: local only) ----
  // Asks for the next settled gross reading to become the new zero point (see
  // start_local_capture()). It is then saved to NVS and republished so the
  // zeroed weight shows at once (the sensor's delta filter emits nothing while
  // the load is unchanged).  On a console it is also reported to Bambuddy.
  // Called by the scale's Tare button, request_tare() and a
  // heartbeat-delivered tare command, from any task.
  // No-op for any other weight source.
  void local_tare();

  // ---- Calibration support ----
  // Single calibrate entry point for both the UI calibrate button and the
  // backend "calibrate_with_weight" command (handle_command).  Place a known
  // reference weight on the scale, then call this with its value.  LOCAL:
  // factor = reference / settled net reading (see start_local_capture()),
  // saved to NVS and reported to Bambuddy.
  // REMOTE scale connected: delivered via its next heartbeat response.
  // Otherwise only shows "No scale connected".  Rejects values <= 0.
  void request_calibration(float reference_weight_g);

  // ---- Sleep / low-power mode ----
  // Enter/leave low-power mode (called by the UI sleep state machine). Entering
  // stretches the printer-poll interval by sleep_factor. Leaving
  // forces an immediate heartbeat + printer/AMS poll on the next task tick (so
  // the UI refreshes at once on wake) and then resumes the normal cadence.
  void set_low_power(bool enable);

  // Configure the ESP-IDF power-management profile. Call with true when
  // entering sleep (WiFi already disabled) to drop CPU to 80 MHz and enable
  // automatic light sleep between FreeRTOS ticks; false on wake to restore
  // 240 MHz before re-enabling WiFi. No-op when CONFIG_PM_ENABLE is not set.
  void configure_pm(bool light_sleep);

 protected:
  // ---- Weight intake ----
  // Gross (pre-tare) reading from the local sensor path. Satellite: stored for
  // the next push to the console(s). Console: converted to net grams and
  // handed to ingest_weight().
  void on_scale_reading(float gross, bool stable);
  // Console: the single intake point for net weight, whether it comes from
  // the local sensor or a remote scale's push. Updates the UI state and marks
  // the reading for the HTTP task, which reports the latest value to Bambuddy
  // (rate limited — see http_task_loop()). Never queues a job, so weight can't
  // crowd user actions out of the job queue.
  void ingest_weight(float net, bool stable, int raw_adc);
  // LOCAL source: calibrate against a reference weight on the platform, once
  // the reading has settled. Returns false when there is no reading yet. Safe
  // from any task.
  bool local_calibrate(float reference_weight_g);
  // LOCAL source: tare and calibrate don't take the reading at the moment they
  // are asked for. It may still be moving: the sensor's filters lag behind a
  // load that was just changed, and the load itself can take a moment to come
  // to rest. This only records the request, which
  // run_local_capture() carries out on the main loop once the reading settles.
  // A newer request replaces a pending one.
  enum class LocalCapture : uint8_t { NONE, TARE, CALIBRATE };
  void start_local_capture(LocalCapture kind, float reference_weight_g);
  void run_local_capture();
  void apply_local_tare();
  void apply_local_calibration(float reference_weight_g);
  // LOCAL source: re-feed the last reading so a tare/calibration change shows
  // at once.
  void republish_local_reading();
  // LOCAL source: sensor callbacks (main loop).
  void on_local_sample(float gross);
  // True when the configured weight source currently delivers readings.
  bool scale_connected() const {
    switch (scale_source_) {
      // Raw readings can arrive before the sensor's filters publish a value.
      case ScaleSource::LOCAL:  return local_live() && local_have_value_;
      case ScaleSource::REMOTE: return scale_live();
      default:                  return false;
    }
  }
  // LOCAL: the sensor produced a raw reading within local_timeout_ms_.
  bool local_live() const {
    return last_local_raw_ms_ > 0 &&
           (millis() - last_local_raw_ms_) < local_timeout_ms_;
  }
  // Uplink: true when this device pushes to consoles (console_url set)
  // instead of talking to Bambuddy itself.
  bool satellite() const { return !console_urls_.empty(); }

  // Scan generation for which a spool-create was already issued.  "Add to
  // Inventory" is a one-shot per physical scan: a bouncing touch panel, or an
  // impatient second press while the POST is still in flight, must not create
  // a second inventory entry for the same spool.  Reset on failure so a
  // genuine retry still works, and naturally re-armed by the next scan
  // (which increments nfc_scan_generation).
  // A separate flag rather than a sentinel generation value: any sentinel
  // picked out of the uint32 range is a value nfc_scan_generation can itself
  // reach, and on that one scan the button would be dead.
  bool     create_spool_issued_{false};
  uint32_t create_spool_issued_gen_{0};

  // ------------------------------------------------------------------
  // Background HTTP task — keeps all blocking network I/O off the main
  // loop so LVGL / touch stay responsive.
  // ------------------------------------------------------------------
  struct HttpJob {
    enum Kind {
      TAG_SCANNED,
      TAG_REMOVED,
      // (weight is NOT a job kind — see weight_report_dirty_ (console) and
      // weight_push_dirty_ (satellite): one job per reading flooded the
      // capped queue and pushed user actions out of it)
      WRITE_RESULT,
      UPDATE_TARE,
      CLEAR_ASSIGNMENT,      // remove an inventory slot assignment
      ASSIGN_SPOOL,          // POST /inventory/assignments; spoolman: POST /spoolman/inventory/slot-assignments (assign a spool to a slot)
      FETCH_RECENT_SPOOLS,   // GET /inventory/spools; spoolman: GET /spoolman/inventory/spools → fill recent_spools
      LINK_TAG_TO_SPOOL,     // PATCH /inventory/spools/{id}/link-tag; spoolman: PATCH /spoolman/inventory/spools/{id}/tag (or unlink)
      CREATE_SPOOL_FROM_TAG, // POST /inventory/spools with current tag_uid; spoolman: POST /spoolman/inventory/spools, then PATCH …/{id}/tag
      UPDATE_CALIBRATION,      // POST /calibration/set-factor (reference + measured net)
      UPDATE_SPOOL_WEIGHT,     // PATCH /inventory/spools/{id} {"weight_used": X}
      ARCHIVE_SPOOL,           // POST /inventory/spools/{id}/archive; spoolman: POST /spoolman/inventory/spools/{id}/archive
      CLEAR_PLATE,             // POST /api/v1/printers/{id}/clear-plate
      FETCH_LOCATIONS,         // GET /inventory/locations → fill storage_locations
      REQUEST_TAG_WRITE,       // POST /spoolbuddy/nfc/write-tag {device_id, spool_id}
      LOOKUP_SPOOL,            // GET /inventory/spools/{id} → spool_lookup (spoolman: /spoolman/inventory/spools/{id})
      LINK_LOCATION_TAG,       // PATCH /inventory/locations/{id} {"identifier": uid}
      LINK_LOCATION_TAG_CHECKED, // GET spools/by-tag first; spoolman: scan GET /spoolman/inventory/spools; only links if no spool owns the uid
      UNLINK_LOCATION_TAG,     // PATCH /inventory/locations/{id} {"identifier": ""}
      SET_SPOOL_LOCATION,      // PATCH /inventory/spools/{id}; spoolman: PATCH /spoolman/inventory/spools/{id} {"location_id": id|null}
      FETCH_POWER_PLUG,        // GET /smart-plugs/ → find the selected printer's power plug
      CONTROL_POWER_PLUG,      // POST /smart-plugs/{id}/control {"action": "on"|"off"}
      FETCH_LABEL_PNG,         // POST /inventory/labels; spoolman: POST /spoolman/labels → label_png_
      // Satellite push: satellite → console (only processed when satellite())
      // (weight is NOT a job kind — see weight_push_dirty_ — because pushing
      // it as a queued one-shot job could silently drop readings that arrive
      // while an earlier push, possibly to several consoles, is in flight)
      SCALE_PUSH_NFC_SCANNED,  // POST {console_url}/scale/nfc/tag-scanned
      SCALE_PUSH_NFC_REMOVED,  // POST {console_url}/scale/nfc/tag-removed
    } kind;
    std::string s1, s2, s3;  // generic string params
    std::string s4;          // LINK_TAG_TO_SPOOL unlink: the tag to erase once it succeeds
    int i1{0};
    int i2{0};  // second int param (e.g. tray_slot for CLEAR_ASSIGNMENT)
    int i3{0};  // third int param (e.g. spool_id for CLEAR_ASSIGNMENT in Spoolman mode)
    float f1{0.0f};
    float f2{0.0f};  // second float param (e.g. measured_g for UPDATE_CALIBRATION)
    bool b1{false};
    // Decoded filament payload for SCALE_PUSH_NFC_SCANNED and
    // CREATE_SPOOL_FROM_TAG.  Snapshotted at enqueue time so the HTTP task
    // never reads a display_state_.tag_filament that a later scan has already
    // overwritten.
    TagFilamentInfo filament{};
    // SCALE_PUSH_NFC_SCANNED: what the scale's NDEF read found (on_tag_scanned()'s ndef_format).
    std::string tag_format;
    // TAG_SCANNED and SCALE_PUSH_NFC_SCANNED: the tag bytes for Bambuddy to decode.
    TagRawData raw{};
  };

  static void http_task_trampoline(void *arg);
  static void console_worker_trampoline(void *arg);
  void http_task_loop();
  // Returns false when the (capped) queue was full and the job was dropped.
  bool enqueue_job(const HttpJob &job);
  // LOCAL source: queue an UPDATE_TARE / UPDATE_CALIBRATION job and count it
  // in cal_report_jobs_ until the HTTP task has sent it.
  void enqueue_cal_report_job(const HttpJob &job);
  // Same, reporting a calibration factor to Bambuddy.
  void enqueue_factor_report(float factor);
  // Satellite: tell the console why a tare/calibrate failed, in the next push.
  void report_capture_error(int error);
  // Satellite: hand a tare/calibrate result (done, or why it failed) to every
  // console's mailbox; each reports it once in its next weight push.
  void post_capture_result(bool done, int error);
  bool dequeue_job(HttpJob &job);

  // State-mutex helpers (guard all concurrent access to display_state_)
  void lock_state() { if (state_mutex_) xSemaphoreTake(state_mutex_, portMAX_DELAY); }
  void unlock_state() { if (state_mutex_) xSemaphoreGive(state_mutex_); }
  void set_status(const std::string &m) {
    lock_state();
    display_state_.status_message = m;
    unlock_state();
    status_generation_++;
  }

  // ------------------------------------------------------------------
  // Internal helpers
  // ------------------------------------------------------------------
  void ensure_device_id();
  std::string get_ip_address();

  // ------------------------------------------------------------------
  // HTTP helpers — all thin wrappers around http_request(); each returns
  // true and fills response_body on a 2xx status.
  //   http_post          /api/v1/spoolbuddy prefix (daemon endpoints)
  //   http_*_api         /api/v1 prefix (general Bambuddy API)
  //   http_post_direct   full URL (scale→console push: short timeout, no
  //                      API key, failures logged at DEBUG since pushes
  //                      fail routinely while the console is offline)
  //   on_data          — gets the body of a 2xx answer in pieces, as it
  //                      arrives; response_body then stays empty
  // ------------------------------------------------------------------
  bool http_request(esp_http_client_method_t method, const std::string &url,
                    const std::string &json_body, std::string &response_body,
                    int timeout_ms, bool with_api_key, bool quiet,
                    int *status = nullptr,
                    const std::function<void(const char *, int)> *on_data = nullptr);
  // Build <backend_url><prefix><path>, trimming a trailing '/' from backend_url.
  std::string backend_url_for(const char *prefix, const std::string &path) const;
  // status, if given, receives the HTTP status, or 0 when nothing answered.
  bool http_post(const std::string &path, const std::string &json_body,
                 std::string &response_body, int *status = nullptr);
  bool http_get_api(const std::string &path, std::string &response_body);
  bool http_post_api(const std::string &path, const std::string &json_body,
                     std::string &response_body);
  bool http_patch_api(const std::string &path, const std::string &json_body,
                      std::string &response_body);
  bool http_delete_api(const std::string &path, std::string &response_body);
  bool http_post_direct(const std::string &url, const std::string &json_body,
                        std::string &response_body);

  // Network readiness guard — prevents HTTP before IP is assigned
  bool is_network_ready();

  // API calls (mirror api_client.py exactly)
  bool api_register_device();
  void api_heartbeat();
  // Unified spool activation: sets all DisplayState fields for quick-weight mode
  // and queues api_get_spool() for enrichment. Called from api_tag_scanned()
  // (NFC path) and api_get_ams() (AMS-removal path).
  void activate_spool(FilamentInfo fi, const std::string &source_uid, TagSource source);
  bool api_tag_scanned(const std::string &uid, const std::string &tray_uuid,
                       int sak, const std::string &tag_type, const TagRawData &raw);
  bool api_tag_removed(const std::string &uid);
  bool api_scale_reading(float grams, bool stable, int raw_adc);
  bool api_update_tare(float tare_offset);
  // POST /devices/{id}/calibration/set-factor — report a reference/measured
  // pair (translated to the backend's known_weight / raw_adc / tare_raw_adc
  // form) so the backend computes and stores the corrected calibration_factor.
  bool api_report_calibration_point(float reference_weight_g, float measured_weight_g);
  // status receives the HTTP status, or 0 when Bambuddy didn't answer.
  bool api_write_tag_result(int spool_id, const std::string &uid,
                            bool success, const std::string &message, int *status);
  bool api_diagnostic_result(const std::string &diagnostic, bool success,
                             const std::string &output, int exit_code);
  bool api_system_command_result(const std::string &command, bool success,
                                 const std::string &message);
  void api_get_printers();
  void api_get_settings();
  void api_get_ams();
  void api_get_printer_status(const std::string &printer_id);

  // Tare/calibration persistence (scale: type: local only)
  void load_calibration_nvs();
  // Whether Bambuddy sends OpenTag3D v2 with its writes (ndef_v2_hex, since
  // maziggy/bambuddy#3500), learned from each write_tag and kept in NVS. Only
  // then does a v1 tag's chip say it could take the newer format
  // (update_tag_state_locked()).
  void load_ot3d_v2_nvs();
  void note_bambuddy_sends_v2(bool sends);
  std::atomic<bool> bambuddy_sends_v2_{false};
  std::atomic<bool> ot3d_v2_dirty_{false};  // set on the HTTP task, saved by loop()
  void save_ot3d_v2_nvs();
  void save_calibration_nvs();   // any task: marks the values for saving
  void write_calibration_nvs();  // loop(): writes them if marked

  // Console receive server (started on every console, port CONSOLE_PUSH_PORT)
  // Accepts POST requests from satellites and routes them through the same
  // on_tag_scanned / on_tag_removed / ingest_weight paths as local events.
  // Static HTTP handlers: user_ctx in every httpd_req_t points to the
  // BambuddyAPIComponent instance.
  void start_console_server();
  static esp_err_t console_http_scale_weight(httpd_req_t *req);
  static esp_err_t console_http_scale_nfc_scanned(httpd_req_t *req);
  static esp_err_t console_http_scale_nfc_removed(httpd_req_t *req);
  static esp_err_t console_http_scale_nfc_write_result(httpd_req_t *req);
  static esp_err_t console_http_scale_heartbeat(httpd_req_t *req);

  // Satellite push helpers (satellite() only)
  void api_scale_push_weight(float grams, bool stable);
  void api_scale_push_heartbeat();
  void api_scale_push_nfc_scanned(const std::string &uid,
                                   const std::string &tray_uuid,
                                   int sak, const std::string &tag_type,
                                   const TagFilamentInfo &filament,
                                   const std::string &tag_format,
                                   const TagRawData &raw);
  void api_scale_push_nfc_removed(const std::string &uid);
  void api_scale_push_write_result(int spool_id, const std::string &uid,
                                    bool success, const std::string &msg);
  // Queues `body` for every configured console and returns at once; each
  // console has its own ConsoleWorker task that sends it, so consoles never
  // wait for each other and the push task never waits for any of them.
  // WEIGHT and HEARTBEAT are coalesced per console (only the newest is
  // sent); EVENT messages (NFC scanned/removed, write result) are queued in
  // order. A tare/calibrate/write_tag command in ANY console's heartbeat
  // response is handed back via console_cmd_resp_ and run by the push task
  // (handle_scale_command()) — a human can tap Tare on any console, and that
  // single press is never ambiguous.
  enum class ConsolePush { EVENT, WEIGHT, HEARTBEAT };
  struct ConsoleWorker;
  // values_seq: capture_seq_ as read before a weight body's values (WEIGHT only).
  void post_to_consoles(ConsolePush kind, const char *path, const std::string &body,
                        uint32_t values_seq = 0);
  void drain_console(ConsoleWorker *w);
  void note_console_result(ConsoleWorker *w, bool ok);
  void handle_scale_command(const std::string &resp);
  // Fetch inventory assignments for the given printer and populate spool_id
  // fields in display_state_.ams_units.  Called from api_get_ams() only when
  // the AMS content changed, so it does not fire every poll cycle.
  void api_get_assignments(const std::string &printer_id);
  // Fetch the user's custom AMS names from /printers/{id}/ams-labels into
  // ams_labels_; api_get_ams() stamps them onto each non-external unit.
  void api_get_ams_labels(const std::string &printer_id);
  // Merge cached_assignments_ into display_state_.ams_units, resetting every
  // tray's assignment fields first so removed assignments clear too.
  // Caller must hold the state mutex.
  void apply_cached_assignments_locked();
  // Console: true when the scale has pushed any message (heartbeat, weight,
  // NFC event) within remote_scale_timeout_ms_ and its last heartbeat did not
  // report a dead load-cell sensor.  Reads millis() at call time, so a
  // concurrent last_scale_push_ms_ update cannot cause an unsigned wrap.
  bool scale_live() const {
    return last_scale_push_ms_ > 0 &&
           (millis() - last_scale_push_ms_) < remote_scale_timeout_ms_ &&
           remote_sensor_ok_;
  }
  // spool_id is the id that was assigned to the slot (caller looks it up from
  // display_state_ before clearing). Only used in Spoolman mode, where the
  // unassign endpoint is keyed by spool id, not by printer/ams/tray.
  bool api_clear_assignment(const std::string &printer_id, int ams_id, int tray_slot,
                             int spool_id);
  // GET /api/v1/spoolman/status: Bambuddy uses Spoolman when "enabled" is true and
  // a "url" is set (the same rule its own tag-scan and weight routes use). Not
  // "connected" — that only says whether Spoolman answers right now. Returns
  // false if the request failed. When the mode changes, cached assignments and
  // the spool picker list are dropped, since they belong to the other backend.
  bool api_get_inventory_mode();
  // Fetch enriched spool detail and merge it into display_state_.current_filament.
  // Internal mode: GET /api/v1/inventory/spools/{id}.
  // Spoolman mode: GET /api/v1/spoolman/inventory/spools/{id}.
  void api_get_spool(int spool_id, bool check_empty = false);
  void api_lookup_spool(int spool_id);
  // GET one spool from the inventory Bambuddy uses (its own or Spoolman's).
  // quiet: a failure is expected (a typed ID that may not exist), log at DEBUG.
  bool api_fetch_spool(int spool_id, std::string &resp, int *status = nullptr,
                       bool quiet = false);

  // Stream a spool-list response (a JSON array) one top-level object at a time,
  // so a large inventory is never buffered whole. Calls on_object for each
  // object until it returns true. Returns false if the request could not be
  // made or the backend answered non-2xx. complete (optional) says whether the
  // whole response arrived: false after a connection lost part-way, or when
  // on_object stopped the read.
  bool stream_spool_objects(const std::string &path,
                            const std::function<bool(const std::string &)> &on_object,
                            bool *complete = nullptr);

  // Storage view (HTTP task): read the spools again when that is due.
  void service_location_view(uint32_t now);
  bool job_waiting();

  // ---- Pending load (bambuddy#3756) ----
  // With a Bambuddy that lists "pending_load" under features, the console
  // doesn't match AMS loads itself: each arming (pending_assign_gen_ bumped)
  // becomes POST /spoolbuddy/devices/{id}/pending-load, its state is polled,
  // and clearing the spool sends DELETE. Runs on the HTTP task.
  void service_pending_load(uint32_t now);
  void apply_pending_load_result(const std::string &resp, uint32_t gen, uint32_t now);
 public:
  // GET pending-load, parsed.
  struct PendingLoadResult {
    std::string state;  // pending, assigned, expired, cancelled, failed
    int ams_id{-1};     // -1 = absent
    int tray_id{-1};
    bool configured{true};
    bool printer_offline{false};
    std::string reason;
  };
  // What a result shows (pending_load.cpp, shared with the simulator). Caller
  // holds state_mutex_ and has checked the result is for the current arming.
  // Returns true when the spool was assigned.
  bool apply_pending_load_locked(const PendingLoadResult &r, uint32_t now);
 protected:
  // True when this arming is matched by the console itself: an older Bambuddy,
  // or the POST failed.
  bool local_assign_matching() const { return !backend_pending_load_ || pending_load_fallback_; }
  static bool json_list_has(const std::string &json, const char *key, const char *item);
  static std::string slot_desc(int ams_id, int tray_id);
  // Caller holds state_mutex_.
  void clear_assign_note_locked() {
    display_state_.assign_warn.clear();
    display_state_.assign_note.clear();
    display_state_.assign_note_short.clear();
    display_state_.assign_note_loading = false;
    pending_load_loading_ = false;
    assign_note_clear_ms_ = 0;
  }

  // Assign pending spool to a loaded slot.
  // Internal: POST /api/v1/inventory/assignments {spool_id,...}.
  // Spoolman: POST /api/v1/spoolman/inventory/slot-assignments {spoolman_spool_id,...}.
  bool api_assign_spool(int spool_id, const std::string &printer_id,
                        int ams_id, int tray_id);

  // Fetch all active spools, sort by id desc, keep ≤ 9 in recent_spools.
  void api_get_recent_spools();
  // Link/unlink a tag to a spool. Pass uid="" to unlink.
  // Internal: PATCH /inventory/spools/{id}/link-tag (empty uid clears it).
  // Spoolman: PATCH /spoolman/inventory/spools/{id}/tag to link (its tag_uid
  // field requires length ≥ 8, so unlink instead goes through the general
  // PATCH /spoolman/inventory/spools/{id} with tag_uid:null).
  void api_link_tag(int spool_id, const std::string &uid,
                    const std::string &tray_uuid, const std::string &tag_type,
                    const std::string &erase_uid);
  void api_update_spool_weight(int spool_id, float remaining_g);
  void api_archive_spool(int spool_id);
  void api_fetch_label_png(int spool_id, const std::string &tmpl, const std::string &fields, int dpi);
  // Guarded by state_mutex_; see request_label_png().
  std::string label_png_;
  LabelFetch label_png_state_{LABEL_NONE};
  int label_png_spool_{0};
  // POST /api/v1/printers/{id}/clear-plate — notifies the backend the build
  // plate has been physically cleared.
  void api_clear_plate(const std::string &printer_id);
  // POST /spoolbuddy/nfc/write-tag for this device, then a heartbeat to fetch
  // the write_tag it queues.
  void api_request_tag_write(int spool_id);
  // End a write sent to the scale as failed with msg: take back a write_tag
  // not yet handed over and send the result (which also cancels the scale).
  void end_scale_write(int spool_id, const char *msg);
  // Sets display_state_.tag_state and tag_writable from the tag's data and
  // the spool shown. snapshot() calls it, so they always fit the rest of the
  // state. Call with state_mutex_ held. In tag_state.cpp, which the simulator
  // also builds.
  void update_tag_state_locked();
  // The scan and spool whose tag this console wrote: the tag holds that spool
  // now, though the data read at that scan is gone (state_mutex_).
  uint32_t tag_written_scan_gen_{0};
  int tag_written_spool_id_{0};
  // A write ended (here, or relayed from the scale): show the result unless the
  // user has closed the modal or moved on to another write.
  void show_tag_write_result(int spool_id, const std::string &uid, bool success,
                             const std::string &msg);
  // Create a spool from the scanned tag (decoded filament payload when available,
  // otherwise a generic PLA placeholder) and link the tag to it.
  // Internal: single POST /inventory/spools with tag_uid in the body.
  // Spoolman: POST /spoolman/inventory/spools has no tag field, so this does
  // a create POST followed by a PATCH .../tag to link the new spool. The
  // Spoolman body carries material/subtype/brand/colour/label weight/slicer
  // preset; nozzle temperatures, tag type and data origin are not accepted there.
  // uid / tray_uuid / filament are snapshotted when the user presses the button,
  // not re-read here: a re-scan landing between the press and this call would
  // otherwise swap the payload out from under it (observed in the field as a
  // second entry created with an empty tray_uuid).
  void api_create_spool_from_tag(const std::string &uid,
                                  const std::string &tray_uuid,
                                  const TagFilamentInfo &filament);

  // Storage locations.
  // Fetch GET /api/v1/inventory/locations, fill display_state_.storage_locations.
  void api_get_locations();
  // PATCH /api/v1/inventory/locations/{id} {"identifier": uid or ""}.
  void api_link_location_tag(int location_id, const std::string &uid);
  // Guards against linking a tag that's already assigned to a spool. Only
  // calls api_link_location_tag() when no spool owns the tag; otherwise sets
  // display_state_.location_link_conflict_msg naming the spool instead.
  // Internal: GET /api/v1/inventory/spools/by-tag?tag_uid=<uid> (a plain,
  // side-effect-free lookup — unlike POST /nfc/tag-scanned, which reports a real
  // scan event to the backend).
  // Spoolman: by-tag only searches the local table, so the spool list is scanned
  // for a tag_uid or tray_uuid equal to the scanned tag (Spoolman stores one tag
  // value per spool, which reads back as either).
  void api_link_location_tag_checked(int location_id, const std::string &uid,
                                     const std::string &tray_uuid);
  // Internal: PATCH /api/v1/inventory/spools/{id}
  // Spoolman: PATCH /api/v1/spoolman/inventory/spools/{id}
  // Body {"location_id": id, or null when location_id == 0}. Used both for
  // scan-time assignment and the AMS-load auto-clear.
  void api_set_spool_location(int spool_id, int location_id);
  // Returns the name of the cached storage location whose identifier equals
  // uid, or "" if none (excluding exclude_location_id, so re-linking a tag
  // to the same location it's already linked to isn't reported as a
  // conflict with itself). Used both directions: before linking a tag to a
  // location (on_tag_scanned) and before linking a tag to a spool
  // (link_tag_to_spool()/create_spool_from_tag()) — a tag must not end up
  // claimed by both a location and a spool.
  std::string find_conflicting_location(const std::string &uid, int exclude_location_id = 0);

  // Smart plugs. GET /smart-plugs/, keep entries whose printer_id matches
  // selected_printer_id or is null, populate `plugs`, and separately note
  // the first matching entry with controls_printer_power=true as
  // power_plug_id.
  void api_get_power_plug();
  // POST /smart-plugs/{id}/control {"action": "on"|"off"} — the explicit
  // state toggle_plug()/toggle_power_plug() already decided and applied
  // optimistically. On failure, reverts that plug's `on` back (the
  // optimistic flip was wrong). No re-fetch on success: the next periodic
  // request_power_plug() poll reconciles `plugs` with the backend's own
  // last_state anyway.
  void api_control_power_plug(int plug_id, bool turn_on);

  // JSON array / nested-object parsers
  static std::vector<std::string> json_array_objects(const std::string &json);
  static void parse_printer_list(const std::string &json,
                                 std::vector<PrinterInfo> &out);
  static void parse_ams_data(const std::string &json,
                             std::vector<AMSUnit> &out);

  // Command handlers (received in heartbeat response)
  void handle_command(const std::string &cmd, const std::string &payload_json,
                      const std::string &response_json);

  // JSON helpers
  static std::string json_string(const std::string &s);

  // Serialise the decoded filament payload as JSON object members (empty when
  // the payload is invalid) and parse it back on the console side.  Sent as
  // "filament_*" keys; the parser also accepts the older "bambu_*" keys.  Used for the scale -> console tag-scanned push so a
  // tag scanned on the scale reaches the inventory with the same detail as one
  // scanned on the console itself.
  static std::string tag_filament_json_fields(const TagFilamentInfo &tf);
  static TagFilamentInfo parse_tag_filament_json(const std::string &json);
  // The Quick Add prefill Bambuddy returns for an unknown tag ("tag_data", with
  // its "tag_format"), as a TagFilamentInfo; invalid when there is none.
  static TagFilamentInfo parse_backend_tag_data(const std::string &resp);
  // Fill what Bambuddy's decode left empty from this reader's decode of the
  // same tag, and keep what only this reader knows (how the tag was written).
  static void merge_tag_filament(TagFilamentInfo &decoded, const TagFilamentInfo &local);
  static std::string bool_str(bool v) { return v ? "true" : "false"; }
  // Parse a specific string field from a minimal JSON response
  static std::string parse_json_string(const std::string &json,
                                       const std::string &key);
  static bool parse_json_bool(const std::string &json, const std::string &key,
                              bool default_val = false);
  static float parse_json_float(const std::string &json, const std::string &key,
                                float default_val = 0.0f);
  static int parse_json_int(const std::string &json, const std::string &key,
                            int default_val = 0);

  // ------------------------------------------------------------------
  // Configuration
  // ------------------------------------------------------------------
  std::string backend_url_;
  std::string api_key_;
  std::string device_id_;
  std::string hostname_{"SpoolBuddy-ESP"};
  uint32_t heartbeat_interval_ms_{10000};
  uint32_t scale_report_interval_ms_{1000};
  // Which inventory Bambuddy uses: false = its local DB, true = Spoolman. The two
  // expose different endpoint shapes (/inventory/... vs /spoolman/inventory/...)
  // and some different request/response field names, so every inventory call
  // branches on this flag. Learned from GET /api/v1/spoolman/status by
  // api_get_inventory_mode(); atomic because the UI task reads it too.
  std::atomic<bool> spoolman_inventory_{false};
  bool inventory_mode_known_{false};      // HTTP task only
  uint32_t last_inventory_mode_ms_{0};    // HTTP task only
  // Whether an AMS-loaded spool's storage location is cleared automatically.
  // Mirrored from the persisted `clear_location_on_ams_load` global — see
  // set_clear_location_on_ams_load(). Defaults true (clear), matching the
  // toggle's own default.
  bool clear_location_on_ams_load_{true};
  // Persistent HTTPS connection to the backend. Reused across requests so the
  // TLS handshake (full mbedTLS cert chain verification) happens once on first
  // connect and again only after a dropped connection — not on every HTTP call.
  // Only backend_url_ requests use this; direct scale-push calls keep the
  // per-call create/cleanup pattern (different host, short 3 s timeout).
  esp_http_client_handle_t http_client_{nullptr};

  // Sleep / low-power mode
  uint32_t sleep_timeout_ms_{600000};   // UI inactivity before deep sleep (0 = disabled)
  uint32_t low_power_factor_{6};         // printer-poll interval multiplier while asleep
  std::atomic<bool> low_power_{false};   // true while running the reduced sleep cadence
  wifi_ps_type_t awake_ps_mode_{WIFI_PS_NONE};  // awake WiFi PS mode, captured on sleep / restored on wake

  // NFC tag-scan retry after WiFi wake: when api_tag_scanned() fails because
  // the backend is not yet registered (WiFi reconnecting after sleep), we keep
  // tag_resolving=true and re-enqueue the lookup once the backend comes up.
  bool pending_tag_retry_{false};
  uint32_t retry_started_ms_{0};        // millis() when the retry was armed (for timeout)
  std::string retry_uid_;
  std::string retry_tray_uuid_;
  std::string retry_tag_type_;
  int retry_sak_{0};
  TagRawData retry_raw_;

  // ------------------------------------------------------------------
  // Runtime state
  // ------------------------------------------------------------------
  bool registered_{false};
  uint32_t start_ms_{0};
  uint32_t last_heartbeat_ms_{0};
  uint32_t last_register_ms_{0};
  // Debounces backend_state ERROR: only mark the backend down after this many
  // *consecutive* failed heartbeats, so a single transient blip doesn't flash
  // the console's cloud/WiFi icons red. A single success always clears this
  // immediately — recovery is not debounced, only the transition to "down".
  uint8_t heartbeat_fail_count_{0};
  uint8_t heartbeat_fail_threshold_{3};

  // Bambuddy's "Require plate-clear confirmation" setting
  // (GET /api/v1/settings/ui-preferences).
  // Atomic: written by the poll task, read by the LVGL task.
  // Defaults to false like Bambuddy's own setting, so the popup never shows
  // before Bambuddy has confirmed the setting is on. Fetched before the printer
  // status in each full poll, so it's known by the time awaiting_plate_clear is.
  std::atomic<bool> require_plate_clear_{false};
  // Bambuddy's time_format setting (same endpoint): "12h" -> false, "24h" and
  // "system" -> true (the console has no system locale to follow).
  // Atomic for the same reason; defaults to 24-hour until the first fetch.
  std::atomic<bool> clock_24h_{true};

  // Printer / AMS polling
  uint32_t printer_poll_interval_ms_{30000};
  uint32_t last_printer_poll_ms_{0};
  uint32_t last_ams_fast_poll_ms_{0};  // tracks the fast AMS-only poll while assign is pending
  bool printers_fetched_{false};

  // Optional hardware — nullptr when not configured for this device. nfc_/
  // speaker_ point at the *_owned_ adapter (see set_nfc_component() /
  // set_speaker_component() above); backlight_ needs no adapter since it's
  // only ever null-checked, never called into.
  NFCScanControl *nfc_{nullptr};
  std::unique_ptr<NFCScanControl> nfc_owned_;
  ChimePlayer *speaker_{nullptr};
  std::unique_ptr<ChimePlayer> speaker_owned_;
  light::LightState *backlight_{nullptr};

  // Weight source (see ScaleSource).
  ScaleSource scale_source_{ScaleSource::NONE};
  uint32_t remote_scale_timeout_ms_{10000};
  // LOCAL source settings and sample state. Written on the main loop (sensor
  // callbacks, loop()); local_gross_ / last_local_raw_ms_ are also read by
  // the HTTP task (single 32-bit values — atomic on Xtensa).
#ifdef USE_BAMBUDDY_SCALE_SENSOR
  sensor::Sensor *scale_sensor_{nullptr};
#endif
  uint32_t local_stable_after_ms_{750};
  float local_stable_band_{0.3f};
  uint32_t local_timeout_ms_{5000};
  volatile uint32_t last_local_raw_ms_{0};  // last raw (pre-filter) reading — liveness
  float local_gross_{0.0f};                 // last filtered gross reading
  float local_anchor_{0.0f};                // reading the stable timer was last restarted at
  uint32_t local_change_ms_{0};             // when the reading last moved by >= stable_band
  bool local_have_value_{false};
  bool local_stable_{false};
  // Pending tare/calibrate. The kind can be set from any task; the time and
  // reference weight are guarded by state_mutex_ and written first.
  std::atomic<LocalCapture> local_capture_{LocalCapture::NONE};
  // Satellite: numbers each capture result handed to the mailboxes
  // (post_capture_result()), so a sender only clears the one it delivered.
  std::atomic<uint32_t> capture_seq_{0};
  uint32_t local_capture_ms_{0};
  float local_capture_ref_{0.0f};

  // Base URLs of the console(s), no port (satellites only). The first
  // entry drives the initial weight push (last_push_ok_ms_); every entry
  // counts towards the LED (consoles_connected()); commands
  // (tare/calibrate/write_tag) are honored from any console's response —
  // see post_to_consoles() in bambuddy_api.cpp.
  std::vector<std::string> console_urls_;
  // One sender per console, parallel to console_urls_ (satellites).
  // The mailbox (events/weight/hb) is guarded by `lock`; everything else is
  // only touched by drain_console(), which runs on the worker's own task
  // (or on the push task if the worker couldn't be created).
  struct ConsoleMsg {
    std::string path, body;
  };
  struct ConsoleWorker {
    BambuddyAPIComponent *self{nullptr};
    size_t idx{0};
    std::string base;                  // console URL + ":8080"
    TaskHandle_t task{nullptr};
    StaticTask_t tcb{};
    SemaphoreHandle_t lock{nullptr};
    std::deque<ConsoleMsg> events;     // NFC / write-result, sent in order
    std::string weight_body;           // newest weight, if weight_pending
    bool weight_pending{false};
    uint32_t weight_capture_seq{0};    // capture result in weight_body (0 = none)
    // Capture result (tare/calibrate done, or why it failed) this console has
    // not received yet. Added to each weight push queued for it until one is
    // delivered; dropped after PENDING_SCALE_CMD_TTL_MS, when nobody waits for
    // it any more (the console and the Bambuddy UI have given up).
    bool capture_done{false};
    int capture_error{CAPTURE_ERROR_NONE};
    uint32_t capture_seq{0};           // 0 = no result pending
    uint32_t capture_ms{0};            // when the result was produced
    std::string hb_body;               // newest heartbeat, if hb_pending
    bool hb_pending{false};
    uint8_t fails{0};                  // consecutive failed sends
    uint32_t retry_at_ms{0};           // skipped (backoff) until millis() reaches this
    volatile uint32_t last_ok_ms{0};   // last successful send (read by consoles_connected())
  };
  std::vector<std::unique_ptr<ConsoleWorker>> console_workers_;
  // First command-carrying heartbeat response from any console, waiting for
  // the push task (guarded by job_mutex_; empty = none).
  std::string console_cmd_resp_;
  httpd_handle_t console_server_handle_{nullptr};
  // Satellite: millis() of the last successful push to the console.
  // Written by the primary console's sender (drain_console()); only used to
  // force the initial weight push.  Atomic uint32 read — no lock.
  volatile uint32_t last_push_ok_ms_{0};
  uint32_t last_heartbeat_push_ms_{0};  // when the last heartbeat was sent (push task only)
  uint32_t last_weight_push_ms_{0};     // when the last weight push was sent (push task only)

  // Console push receive: millis() of the last message (heartbeat, weight, or
  // NFC event) from the scale.  Written by every console_http_scale_* handler
  // under state_mutex_.  Read by api_heartbeat() / api_register_device() and
  // the scale-liveness maintenance block in http_task_loop().
  uint32_t last_scale_push_ms_{0};
  // Console: the remote scale's last heartbeat reported a working load-cell
  // sensor ("sensor_ok"; absent in older scale firmware → true).
  bool remote_sensor_ok_{true};
  // Console with a non-REMOTE source: a /scale/weight push was already
  // logged as ignored (log once).
  bool remote_weight_ignored_logged_{false};
  // Tare/calibration changes not yet sent to Bambuddy.
  // While non-zero, the heartbeat's calibration sync is skipped — its values
  // predate the local change and would revert it.
  std::atomic<int> cal_report_jobs_{0};
  // A tare/calibration report failed or was dropped, so the backend holds stale
  // values. The next successful heartbeat re-sends the local values instead of
  // syncing from the backend.
  std::atomic<bool> cal_unsynced_{false};
  // LOCAL source: NVS holds a tare or factor. Without one the values are only
  // defaults, and registration restores the backend's copy.
  std::atomic<bool> local_cal_in_nvs_{false};
  // Set by save_calibration_nvs(), cleared when loop() has written NVS.
  std::atomic<bool> cal_nvs_dirty_{false};

  // Pending console→scale command: delivered in the next /scale/heartbeat response.
  // Written by request_tare() / request_calibration() / handle_command() (under state_mutex_).
  // Read and cleared by console_http_scale_heartbeat() (under state_mutex_).
  std::string pending_scale_cmd_;
  // millis() when pending_scale_cmd_ was set — tare/calibrate older than
  // PENDING_SCALE_CMD_TTL_MS are dropped instead of delivered.
  uint32_t pending_scale_cmd_ms_{0};
  // True after a "tare" command was handed to the scale, until the next weight
  // push carrying a tare_offset arrives.  Forces an unconditional set-tare POST
  // to the backend even when the offset value did not change — the Bambuddy UI
  // confirms tare completion by watching last_calibrated_at advance (15 s
  // timeout), which only happens on a set-tare POST.  Guarded by state_mutex_.
  bool tare_ack_pending_{false};
  // Same for a calibrate command, and when the latest of the two was handed
  // over: a scale that never answers must not block the backend sync forever.
  bool calibrate_ack_pending_{false};
  uint32_t scale_cmd_delivered_ms_{0};
  std::atomic<uint32_t> status_generation_{0};
  float pending_scale_cmd_value_{0.0f};
  // Extra JSON key-value pairs for commands that carry a payload (e.g. write_tag).
  // Serialised as a comma-prefixed JSON fragment appended directly to the response object.
  std::string pending_scale_cmd_payload_;

  // Source of the most-recently-scanned NFC tag — LOCAL (console's PN532) or
  // SCALE (pushed from the scale device).  Written by on_tag_scanned() (LOCAL)
  // and console_http_scale_nfc_scanned() (SCALE).  Read by handle_command() to
  // decide where to route write_tag.  Int-sized enum, atomic on Xtensa; no mutex.
  TagSource last_tag_source_{TagSource::LOCAL};

  // Console weight reporting to Bambuddy (HTTP task). ingest_weight() stores
  // the latest reading in report_* (under state_mutex_) and sets
  // weight_report_dirty_; the HTTP task sends the then-current value when the
  // rate limit allows, so the final (stable) reading always gets through.
  float report_weight_{0.0f};
  bool report_stable_{false};
  int report_raw_adc_{0};
  std::atomic<bool> weight_report_dirty_{false};
  uint32_t last_weight_report_ms_{0};      // last attempt (HTTP task only)
  bool last_weight_report_ok_{true};       // outcome of that attempt
  float last_reported_weight_{0.0f};
  bool last_reported_stable_{false};
  bool last_reported_valid_{false};
  static constexpr float REPORT_THRESHOLD = 2.0f;
  static constexpr uint32_t ASSIGN_TTL_MS = 60000;  // ms a pending scan stays valid

  // Tare / calibration state
  float tare_offset_{0.0f};
  float calibration_factor_{1.0f};

  // Pending AMS auto-assign (guarded by state_mutex_)
  // Set when a tag resolves to a known spool; cleared on successful assignment
  // or when the user dismisses the spool.
  int pending_assign_spool_id_{0};
  uint32_t pending_assign_expiry_ms_{0};
  // Bumped on every arming (scan, ID entry, weigh, AMS removal, link), so the
  // HTTP task can tell a new pending load from the one it already posted.
  uint32_t pending_assign_gen_{0};
  // Bambuddy reports a slot loading: the countdown pauses (guarded by state_mutex_).
  bool pending_load_loading_{false};
  // millis() to hide a "not assigned" note; 0 = keep (guarded by state_mutex_).
  uint32_t assign_note_clear_ms_{0};
  // HTTP task only: the backend offers pending_load; the arming last posted;
  // the spool Bambuddy is waiting on (0 = none); this arming is matched
  // locally because the POST failed; when the state was last polled.
  bool backend_pending_load_{false};
  uint32_t pending_load_posted_gen_{0};
  int pending_load_posted_spool_{0};
  bool pending_load_fallback_{false};
  uint32_t last_pending_load_poll_ms_{0};

  // TTL for unlinked tags: keeps nfc_state=PRESENT after the tag is removed so
  // the user has time to tap "Add to inventory" or "Assign spool".  0 = idle.
  uint32_t unlinked_tag_expiry_ms_{0};

  // Millis() timestamp at which to clear the assign-success overlay and spool
  // display (set ~4 s after a successful auto-assignment). 0 = idle.
  // Written by the HTTP task; also cleared by dismiss_spool() from the UI
  // task — uint32 writes are atomic on ESP32, so no mutex is needed.
  uint32_t assign_clear_ms_{0};

  // Previous AMS snapshot used for slot-change detection.
  // Only accessed from the HTTP task — no lock required.
  std::vector<AMSUnit> prev_ams_units_;

  // Cached inventory assignments — re-merged into display_state_ after every
  // api_get_ams() poll so spool IDs survive the fresh parse overwrite.
  // Only accessed from the HTTP task — no lock required.
  struct SlotAssignment {
    int   ams_id{0};
    int   tray_id{0};
    int   spool_id{0};
    float label_weight_g{0.0f};
    float remaining_g{0.0f};
    std::string material_type;
    std::string color_hex;
    std::string brand;
    std::string subtype;
    std::string color_name;
  };
  std::vector<SlotAssignment> cached_assignments_;
  // Custom AMS names (ams_id → label) from /ams-labels, re-stamped onto units on
  // every api_get_ams() poll. Only accessed from the HTTP task — no lock needed.
  std::map<int, std::string> ams_labels_;

  // Satellite: true when display_state_'s weight/stable fields hold a
  // reading that hasn't been pushed to the console(s) yet. Set (idempotent,
  // just a flag write) by on_scale_reading() and the force-push call sites
  // below on core-0/1; cleared by the scale push task right before it reads
  // display_state_ to build the outgoing push. A console can take
  // seconds to answer (see post_to_consoles()), so a
  // "snapshot one job at enqueue time, drop if one's already pending" design
  // was silently losing readings — including stable transitions — that
  // arrived during that window. Reading display_state_ fresh at send time
  // instead means nothing is ever dropped: at worst a reading is coalesced
  // away by a newer one before it's sent.
  std::atomic<bool> weight_push_dirty_{false};

  // Tag writes requested by Bambuddy: the local write and, on a console, the
  // request itself. Thread-safe on its own; the methods below do the I/O.
  TagWriteCoordinator tag_write_;
  // Console, HTTP task: one heartbeat's pending_command (and its payload in
  // resp) as far as tag writes are concerned. Called for every heartbeat.
  void on_bambuddy_write_command(const std::string &cmd, const std::string &resp);
  // Console, HTTP task: send a write result if Bambuddy still waits for it.
  void post_write_result(const HttpJob &job);
  // Arm a write for spool_id (payload as Bambuddy sends it).
  void arm_pending_write(int spool_id, std::vector<uint8_t> ndef,
                         std::vector<uint8_t> ndef_v2 = {});
  // Drop an armed (not yet started) write without reporting it.
  void disarm_pending_write(const char *why);
  // Called from loop(): fail a write armed for WRITE_ARM_TTL_MS.
  void check_pending_write_timeout();
  uint32_t tag_write_requested_ms_{0};  // millis() when the stage went to REQUESTING (under state_mutex_)

  // ------------------------------------------------------------------
  // Threading
  // ------------------------------------------------------------------
  TaskHandle_t  http_task_handle_{nullptr};
  StaticTask_t  http_task_tcb_{};            // TCB for xTaskCreateStaticPinnedToCore (must stay in internal SRAM)
  SemaphoreHandle_t state_mutex_{nullptr};   // guards display_state_
  SemaphoreHandle_t job_mutex_{nullptr};     // guards job_queue_
  std::deque<HttpJob> job_queue_;

  // Storage view. The first three are guarded by state_mutex_.
  LocationView location_view_;
  std::vector<LocationSpool> location_spools_;
  uint32_t location_view_seq_{0};               // bumped by open and close: a read for an older one is dropped
  std::atomic<bool> location_view_due_{false};  // read again now
  uint32_t location_view_read_ms_{0};           // last attempt (HTTP task only)
  int location_view_count_{-1};                 // Bambuddy's spool count at that attempt (HTTP task only)

  // Display / shared state (guarded by state_mutex_)
  DisplayState display_state_;
};

}  // namespace bambuddy_api
}  // namespace esphome
