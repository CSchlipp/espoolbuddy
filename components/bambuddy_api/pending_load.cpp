// What Bambuddy's pending load (bambuddy#3756) shows on the NFC tab. Pure
// logic on display_state_, kept out of bambuddy_api.cpp so the desktop
// simulator, which builds host/bambuddy_api_mock.cpp instead, shows the same
// states. The HTTP side is service_pending_load() in bambuddy_api.cpp.
#include "bambuddy_api.h"
#include <cstdio>

namespace esphome {
namespace bambuddy_api {

// Whether json has "key": [ ... "item" ... ].
bool BambuddyAPIComponent::json_list_has(const std::string &json, const char *key, const char *item) {
  size_t k = json.find(std::string("\"") + key + "\"");
  if (k == std::string::npos) return false;
  size_t open = json.find('[', k);
  size_t close = open == std::string::npos ? std::string::npos : json.find(']', open);
  if (close == std::string::npos) return false;
  return json.substr(open, close - open).find(std::string("\"") + item + "\"") != std::string::npos;
}

// "AMS-B · Slot 2", as the success banner names a slot.
std::string BambuddyAPIComponent::slot_desc(int ams_id, int tray_id) {
  char desc[32];
  if (ams_id >= 128)
    snprintf(desc, sizeof(desc), "AMS HT-%c", 'A' + (char) ((ams_id - 128) % 26));
  else
    snprintf(desc, sizeof(desc), "AMS-%c \xC2\xB7 Slot %d", 'A' + (char) (ams_id % 26), tray_id + 1);
  return desc;
}

bool BambuddyAPIComponent::apply_pending_load_locked(const PendingLoadResult &r, uint32_t now) {
  auto &ds = display_state_;
  if (r.state == "pending") {
    bool loading = r.ams_id >= 0 && r.tray_id >= 0;
    if (loading) {
      // Bambuddy waits for the slot to settle (up to 30 s): say so instead of
      // a countdown stuck at 0.
      std::string desc = slot_desc(r.ams_id, r.tray_id);
      ds.assign_note = "Loading into " + desc + "...";
      ds.assign_note_short = "Loading\n" + desc + "...";
      ds.assign_note_loading = true;
      ds.spool_assign_expiry_ms = 0;
    } else if (pending_load_loading_) {
      // Pulled out again before it settled: back to the countdown.
      ds.assign_note.clear();
      ds.assign_note_short.clear();
      ds.assign_note_loading = false;
      ds.spool_assign_expiry_ms = pending_assign_expiry_ms_;
    }
    pending_load_loading_ = loading;
    return false;
  }

  pending_load_loading_ = false;
  ds.assign_note_loading = false;
  ds.assign_note.clear();
  ds.assign_note_short.clear();
  if (r.state == "assigned") {
    std::string desc = slot_desc(r.ams_id, r.tray_id);
    pending_assign_spool_id_ = 0;
    ds.spool_assign_expiry_ms = 0;
    ds.assign_success = true;
    ds.assign_slot_desc = desc;
    ds.assign_warn = r.configured        ? ""
                     : r.printer_offline ? "Printer offline: sent when it's back"
                                         : "Settings not sent to the printer";
    ds.status_message = "Spool assigned to " + desc;
    assign_clear_ms_ = now + (r.configured ? 4000 : 6000);
    return true;
  }
  if (r.state == "failed") {
    // Two short lines beside Done; the Lite has room for about 12 characters.
    std::string full, lite;
    if (r.reason == "several_slots_loaded") {
      full = "Two slots loaded\nAssign it on the AMS tab", lite = "Two slots\nloaded";
    } else if (r.reason == "slot_has_tag") {
      full = "RFID spool loaded\nAssigned from its tag", lite = "RFID spool:\nby its tag";
    } else if (r.reason == "slot_emptied") {
      full = "Spool pulled out\nRescan to assign", lite = "Pulled out:\nrescan";
    } else if (r.reason == "printing") {
      full = "Printing: slot in use\nNot replaced", lite = "Printing:\nnot replaced";
    } else if (r.reason == "not_loaded") {
      full = "Slot didn't finish loading\nAssign it on the AMS tab", lite = "Didn't\nload";
    } else {
      full = "Couldn't assign\n" + r.reason.substr(0, 30), lite = "Couldn't\nassign";
    }
    pending_assign_spool_id_ = 0;
    ds.spool_assign_expiry_ms = 0;
    ds.assign_note = full;
    ds.assign_note_short = lite;
    ds.status_message = "Not assigned";
    assign_note_clear_ms_ = now + 8000;
    return false;
  }
  // expired, or cancelled: time out as the local countdown does (the
  // maintenance block in http_task_loop(), past its 5 s grace; the
  // simulator's loop).
  pending_assign_expiry_ms_ = now - 5000;
  return false;
}

}  // namespace bambuddy_api
}  // namespace esphome
