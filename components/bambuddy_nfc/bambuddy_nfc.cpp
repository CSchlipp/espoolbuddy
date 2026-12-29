#include "bambuddy_nfc.h"
#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
// str_sprintf(); helpers.h stopped including it in ESPHome 2026.11
#include "esphome/core/alloc_helpers.h"

// ESPHome's HMAC-SHA256: mbedTLS on ESP-IDF 5, PSA Crypto on ESP-IDF 6, which
// no longer has mbedtls_md_hmac()
#include "esphome/components/hmac_sha256/hmac_sha256.h"

#include <cstring>
#include <strings.h>
#include <algorithm>
#include <iomanip>
#include <sstream>

namespace esphome {
namespace bambuddy_nfc {

// Render a tag UID as an uppercase hex string (e.g. "04A3B2C1").
static std::string uid_to_hex(const std::vector<uint8_t> &uid) {
  std::ostringstream out;
  for (uint8_t b : uid)
    out << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
        << (int) b;
  return out.str();
}

// ============================================================================
// HMAC-SHA256 wrapper
// ============================================================================

void BambuddyNFCComponent::hmac_sha256(const uint8_t *key, size_t key_len,
                                        const uint8_t *data, size_t data_len,
                                        uint8_t out[32]) {
  esphome::hmac_sha256::HmacSHA256 hmac;
  hmac.init(key, key_len);
  hmac.add(data, data_len);
  hmac.calculate();
  hmac.get_bytes(out);
}

/**
 * HKDF-SHA256 key derivation (RFC 5869).
 *
 * Matches the SpoolBuddy Python daemon's HKDF derivation exactly:
 *   salt    = BAMBU_MASTER_KEY (16 bytes)
 *   IKM     = uid (4 bytes)
 *   context = "RFID-A\0" (7 bytes)
 *   L       = 96 bytes  (16 sectors × 6 bytes each)
 */
void BambuddyNFCComponent::hkdf_derive_keys(const uint8_t *uid, size_t uid_len,
                                             uint8_t okm[96]) {
  // Extract: PRK = HMAC-SHA256(salt=MASTER_KEY, IKM=uid)
  uint8_t prk[32];
  hmac_sha256(BAMBU_MASTER_KEY, sizeof(BAMBU_MASTER_KEY), uid, uid_len, prk);

  // Expand: T(i) = HMAC-SHA256(PRK, T(i-1) || context || counter)
  uint8_t t[32] = {};
  size_t t_len = 0;
  size_t offset = 0;
  uint8_t counter = 1;

  while (offset < 96) {
    // Build HMAC input: T(i-1) || context || counter
    std::vector<uint8_t> hmac_input;
    hmac_input.insert(hmac_input.end(), t, t + t_len);
    hmac_input.insert(hmac_input.end(), BAMBU_CONTEXT,
                      BAMBU_CONTEXT + sizeof(BAMBU_CONTEXT));
    hmac_input.push_back(counter);

    hmac_sha256(prk, 32, hmac_input.data(), hmac_input.size(), t);
    t_len = 32;

    size_t copy = std::min((size_t)32, (size_t)(96 - offset));
    memcpy(okm + offset, t, copy);
    offset += copy;
    counter++;
  }
}

// ============================================================================
// PN532 low-level (bus-independent; bytes move through the transport hooks)
// ============================================================================

bool BambuddyNFCComponent::pn532_wait_ready(uint32_t timeout_ms) {
  // Elapsed-time comparison: stays correct across the millis() wrap (~49.7
  // days), where an absolute deadline would end the wait immediately.
  const uint32_t start = millis();
  if (irq_pin_ != nullptr) {
    // IRQ mode: PN532 pulls the line LOW (active-low open-drain) when it has
    // data ready.  Watching the GPIO avoids all bus traffic while waiting.
    while (millis() - start < timeout_ms) {
      if (!irq_pin_->digital_read()) return true;
      vTaskDelay(pdMS_TO_TICKS(1));  // 1ms resolution, yields to other tasks
    }
    return false;
  }
  // Fallback (no IRQ pin): poll the status byte over the bus
  while (millis() - start < timeout_ms) {
    uint8_t status = 0;
    if (transport_read_status(status) && status == PN532_READY) return true;
    delay(status_poll_delay_ms());
  }
  return false;
}

bool BambuddyNFCComponent::pn532_write_command(
    const std::vector<uint8_t> &cmd) {
  // Frame: PREAMBLE START1 START2 LEN LCS TFI cmd... DCS POSTAMBLE
  uint8_t len = (uint8_t)(cmd.size() + 1);  // +1 for TFI
  uint8_t lcs = (uint8_t)(~len + 1);

  uint8_t dcs = PN532_TFI_HOST;
  for (uint8_t b : cmd) dcs += b;
  dcs = (uint8_t)(~dcs + 1);

  std::vector<uint8_t> frame;
  frame.push_back(PN532_PREAMBLE);
  frame.push_back(PN532_STARTCODE1);
  frame.push_back(PN532_STARTCODE2);
  frame.push_back(len);
  frame.push_back(lcs);
  frame.push_back(PN532_TFI_HOST);
  frame.insert(frame.end(), cmd.begin(), cmd.end());
  frame.push_back(dcs);
  frame.push_back(PN532_POSTAMBLE);

  return transport_write_frame(frame);
}

bool BambuddyNFCComponent::pn532_send_receive(const std::vector<uint8_t> &cmd,
                                               std::vector<uint8_t> &resp,
                                               uint32_t timeout_ms) {
  if (!pn532_write_command(cmd)) {
    note_link_failure();
    return false;
  }
  // Wait for the PN532 to assert the ready flag before reading the ACK.
  // Use 100ms here — 50ms was marginal during cold-boot when the PN532
  // oscillator is still stabilising and the first command takes longer.
  if (!pn532_wait_ready(100)) {
    ESP_LOGD(NFC_TAG, "PN532: no ACK for command 0x%02X", cmd[0]);
    stats_.no_ack++;
    note_link_failure();
    return false;
  }
  // The frame waiting here must be the ACK for *this* command. Anything else
  // (typically a late response to an earlier command) means host and reader
  // are out of step; reading on regardless would pair every following
  // command with the previous one's response.
  uint8_t ack[6] = {};
  if (!transport_read_raw(ack, sizeof(ack)) ||
      memcmp(ack, PN532_ACK_FRAME, sizeof(ack)) != 0) {
    ESP_LOGW(NFC_TAG,
             "PN532: expected ACK for command 0x%02X, got "
             "%02X %02X %02X %02X %02X %02X — resyncing",
             cmd[0], ack[0], ack[1], ack[2], ack[3], ack[4], ack[5]);
    stats_.bad_ack++;
    pn532_flush();
    note_link_failure();
    return false;
  }
  if (!pn532_wait_ready(timeout_ms)) {
    // No response in time: the command is still running. Abort it, or its
    // response turns up later in place of the next command's ACK.
    if (cmd[0] == PN532_CMD_INLISTPASSIVETARGET) {
      // Normal idle poll: with no tag in the field the PN532 keeps searching
      // indefinitely. The link just proved healthy (valid ACK).
      link_failures_ = 0;
    } else {
      // Every other command gets a response even when it fails (e.g. a MIFARE
      // auth/read error comes back as an error status), so silence here means
      // the reader is not working properly.
      stats_.resp_timeout++;
      note_link_failure();
    }
    pn532_abort();
    return false;
  }
  if (!transport_read_response(resp)) {
    // Ready, but the frame could not be read or parsed (bus error, garbage).
    ESP_LOGD(NFC_TAG, "PN532: unreadable response for command 0x%02X", cmd[0]);
    stats_.bad_resp++;
    pn532_flush();
    note_link_failure();
    return false;
  }
  if (resp.empty() || resp[0] != (uint8_t) (cmd[0] + 1)) {
    ESP_LOGW(NFC_TAG, "PN532: response 0x%02X does not match command 0x%02X — resyncing",
             resp.empty() ? 0 : resp[0], cmd[0]);
    stats_.bad_resp++;
    pn532_flush();
    note_link_failure();
    return false;
  }
  // Only a complete exchange (or a healthy idle poll, above) clears the
  // failure count, so failures between two valid ACKs still add up.
  link_failures_ = 0;
  return true;
}

void BambuddyNFCComponent::pn532_abort() {
  std::vector<uint8_t> ack(PN532_ACK_FRAME, PN532_ACK_FRAME + sizeof(PN532_ACK_FRAME));
  transport_write_frame(ack);
  delay(10);  // let the PN532 drop the command before the next one arrives
}

void BambuddyNFCComponent::pn532_flush() {
  uint8_t status = 0;
  if (transport_read_status(status) && status == PN532_READY) {
    uint8_t discard[64];
    transport_read_raw(discard, sizeof(discard));
  }
  pn532_abort();
}

void BambuddyNFCComponent::note_link_failure() {
  if (link_failures_ < 255) link_failures_++;
}

bool BambuddyNFCComponent::pn532_recover() {
  ESP_LOGW(NFC_TAG, "PN532 stopped responding (%u failed exchanges) — re-initialising",
           link_failures_);
  last_recover_ms_ = millis();
  stats_.recoveries++;
  if (api_) api_->set_nfc_ok(false);
  link_failures_ = 0;
  if (!pn532_init()) {
    ESP_LOGE(NFC_TAG, "PN532 re-initialisation failed — retrying in %u s",
             (unsigned) (PN532_RECOVER_RETRY_MS / 1000));
    link_failures_ = PN532_LINK_FAILURE_LIMIT;  // keep recovery armed
    return false;
  }
  link_failures_ = 0;
  if (api_) api_->set_nfc_ok(true);
  ESP_LOGI(NFC_TAG, "PN532 re-initialised — NFC scanning resumed");
  return true;
}

// ============================================================================
// PN532 high-level
// ============================================================================

void BambuddyNFCComponent::pn532_hard_reset() {
  if (reset_pin_ == nullptr || reset_no_effect_) return;
  ESP_LOGD(NFC_TAG, "PN532: pulsing reset line");
  reset_pin_->digital_write(false);
  delay(10);
  reset_pin_->digital_write(true);
  delay(5);
  rf_off_ = false;  // the sleep path must switch the field off again if needed
}

bool BambuddyNFCComponent::pn532_check_reset_line() {
  if (reset_pin_ == nullptr || reset_checked_) return true;
  reset_checked_ = true;

  reset_pin_->digital_write(false);
  delay(5);
  std::vector<uint8_t> cmd = {PN532_CMD_GETFIRMWAREVERSION};
  std::vector<uint8_t> resp;
  const bool answered = pn532_send_receive(cmd, resp, 50);
  reset_pin_->digital_write(true);
  delay(100);
  link_failures_ = 0;  // the silence was the point

  if (answered) {
    reset_no_effect_ = true;
    ESP_LOGW(NFC_TAG,
             "PN532 still answered with reset_pin held low: the line isn't "
             "reaching RSTPDN, so it won't be used. Check the wiring.");
    return true;
  }
  if (!pn532_init()) {
    ESP_LOGE(NFC_TAG, "PN532 did not come back after the reset line check");
    return false;
  }
  ESP_LOGI(NFC_TAG, "PN532 reset line OK");
  return true;
}

bool BambuddyNFCComponent::pn532_init() {
  pn532_hard_reset();

  // Wake the PN532 from H_0 (power-down) or any unknown state after power-on /
  // ESP32 reset — how that is done depends on the host interface.
  transport_wakeup();
  delay(100);  // allow PN532 oscillator startup and internal reset to complete

  // An ESP32-only reset (OTA, crash, restart) leaves the PN532 as it was: a
  // response may be waiting, or a command (typically the idle tag search,
  // which never ends on its own) still running. Discard the one and abort the
  // other, or the next command arrives while it's busy. Without a working
  // reset line nothing else clears this.
  pn532_flush();

  // SAMConfiguration: Normal mode, 500 ms RF timeout, IRQ enabled if wired.
  // Byte 4 (UseIRQ): 0x01 = PN532 asserts IRQ LOW when data ready,
  //                  0x00 = polled via the status byte (no IRQ pin).
  // Retry up to 3 times — the first attempt can fail if the PN532 is still
  // completing its internal initialisation after power-on or wakeup.
  const uint8_t use_irq = (irq_pin_ != nullptr) ? 0x01 : 0x00;
  std::vector<uint8_t> resp;
  bool sam_ok = false;
  for (int attempt = 0; attempt < 3 && !sam_ok; attempt++) {
    if (attempt > 0) {
      // Re-issue the wakeup sequence: if the PN532 lost sync after the failed
      // attempt, a fresh wakeup lets it re-enter the command-receive state.
      // DEBUG only: with no reader attached this runs on every init retry.
      ESP_LOGD(NFC_TAG, "SAMConfiguration attempt %d/3", attempt + 1);
      transport_wakeup();
      delay(50);
    }
    std::vector<uint8_t> cmd = {PN532_CMD_SAMCONFIGURATION, 0x01, 0x0A, use_irq};
    sam_ok = pn532_send_receive(cmd, resp, 200);
  }
  if (!sam_ok) return false;

  // Verify firmware version response
  std::vector<uint8_t> cmd = {PN532_CMD_GETFIRMWAREVERSION};
  if (!pn532_send_receive(cmd, resp, 200)) return false;
  if (resp.size() < 4) return false;

  // resp[0]=CMD+1(0x03), resp[1]=IC, resp[2]=Ver, resp[3]=Rev, resp[4]=Support
  fw_ic_ = resp[1];
  fw_ver_ = resp[2];
  fw_rev_ = resp[3];
  ESP_LOGI(NFC_TAG, "PN532 firmware: IC=0x%02X Ver=%d.%d Rev=%d",
           resp[1], resp[2], resp[3], (resp.size() > 4 ? resp[4] : 0));
  return true;
}

void BambuddyNFCComponent::pn532_rf_off() {
  // RFConfiguration, CfgItem 0x01 (RF field): bit 0 = RF on, bit 1 = AutoRFCA.
  std::vector<uint8_t> cmd = {PN532_CMD_RFCONFIGURATION, 0x01, 0x00};
  std::vector<uint8_t> resp;
  rf_off_ = pn532_send_receive(cmd, resp, 50);
}

bool BambuddyNFCComponent::pn532_detect_tag(std::vector<uint8_t> &uid,
                                             uint8_t &sak) {
  // InListPassiveTarget: max 1 target, 106 kbps ISO14443A. Switches the RF
  // field on by itself if pn532_rf_off() turned it off.
  rf_off_ = false;
  std::vector<uint8_t> cmd = {PN532_CMD_INLISTPASSIVETARGET, 0x01, 0x00};
  std::vector<uint8_t> resp;
  if (!pn532_send_receive(cmd, resp, 500)) return false;

  // Response: CMD+1, NumTg, Tg, ATQA(2), SAK(1), NfcIdLen(1), NfcId...
  if (resp.size() < 7) return false;
  if (resp[0] != (PN532_CMD_INLISTPASSIVETARGET + 1)) return false;
  if (resp[1] == 0) return false;  // no target found

  // resp[2] = target number (usually 1)
  // resp[3..4] = ATQA
  sak = resp[5];
  uint8_t uid_len = resp[6];
  if (resp.size() < (size_t)(7 + uid_len)) return false;

  uid.assign(resp.begin() + 7, resp.begin() + 7 + uid_len);
  return true;
}

// ============================================================================
// MIFARE Classic
// ============================================================================

bool BambuddyNFCComponent::mfc_authenticate(uint8_t target_num, uint8_t block,
                                              const uint8_t *key6,
                                              const uint8_t *uid4) {
  // InDataExchange: MFC_AUTH_KEY_A + block + key6 + uid4
  std::vector<uint8_t> cmd = {PN532_CMD_INDATAEXCHANGE, target_num,
                               MFC_AUTH_KEY_A, block};
  for (int i = 0; i < 6; i++) cmd.push_back(key6[i]);
  for (int i = 0; i < 4; i++) cmd.push_back(uid4[i]);

  std::vector<uint8_t> resp;
  if (!pn532_send_receive(cmd, resp, 300)) return false;
  if (resp.size() < 2) return false;
  // resp[0] = CMD+1, resp[1] = error code (0x00 = success)
  return resp[1] == 0x00;
}

bool BambuddyNFCComponent::mfc_read_block(uint8_t target_num, uint8_t block,
                                           uint8_t data_out[16]) {
  std::vector<uint8_t> cmd = {PN532_CMD_INDATAEXCHANGE, target_num, MFC_READ,
                               block};
  std::vector<uint8_t> resp;
  if (!pn532_send_receive(cmd, resp, 300)) return false;
  if (resp.size() < 18) return false;  // CMD+1 + errcode + 16 bytes
  if (resp[1] != 0x00) return false;
  memcpy(data_out, &resp[2], 16);
  return true;
}

bool BambuddyNFCComponent::read_bambu_blocks(
    uint8_t target_num, const std::vector<uint8_t> &uid,
    std::vector<std::pair<uint8_t, std::array<uint8_t, 16>>> &blocks_out) {
  if (uid.size() < 4) return false;

  // Derive HKDF keys
  uint8_t okm[96];
  hkdf_derive_keys(uid.data(), uid.size(), okm);

  int current_sector = -1;

  for (uint8_t block : BAMBU_BLOCKS) {
    int sector = block / 4;

    if (sector != current_sector) {
      // Sector key: okm[sector*6 .. sector*6+5]
      const uint8_t *key = okm + sector * 6;
      if (!mfc_authenticate(target_num, block, key, uid.data())) {
        if (!bambu_block_is_required(block)) {
          ESP_LOGW(NFC_TAG,
                   "Bambu auth failed for optional block %d (sector %d) - "
                   "skipping it, the scan stands",
                   block, sector);
          continue;
        }
        ESP_LOGW(NFC_TAG, "Bambu auth failed for block %d sector %d", block,
                 sector);
        return false;
      }
      current_sector = sector;
    }

    uint8_t data[16];
    if (!mfc_read_block(target_num, block, data)) {
      if (!bambu_block_is_required(block)) {
        ESP_LOGW(NFC_TAG,
                 "Bambu read failed for optional block %d - skipping it, the "
                 "scan stands",
                 block);
        continue;
      }
      ESP_LOGW(NFC_TAG, "Bambu read failed for block %d", block);
      return false;
    }

    std::array<uint8_t, 16> arr;
    memcpy(arr.data(), data, 16);
    blocks_out.push_back({block, arr});
  }
  return true;
}

// ============================================================================
// NTAG read / write
// ============================================================================

bool BambuddyNFCComponent::ntag_write_page(uint8_t target_num, uint8_t page,
                                            const uint8_t data[4]) {
  std::vector<uint8_t> cmd = {PN532_CMD_INDATAEXCHANGE, target_num, NTAG_WRITE,
                               page};
  for (int i = 0; i < 4; i++) cmd.push_back(data[i]);

  std::vector<uint8_t> resp;
  if (!pn532_send_receive(cmd, resp, 300)) return false;
  if (resp.size() < 2) return false;
  return resp[1] == 0x00;
}

bool BambuddyNFCComponent::ntag_reselect(const std::vector<uint8_t> &uid) {
  delay(BAMBU_RETRY_DELAY_MS);
  std::vector<uint8_t> again_uid;
  uint8_t again_sak = 0;
  if (!pn532_detect_tag(again_uid, again_sak)) {
    ESP_LOGD(NFC_TAG, "NTAG re-select: tag gone");
    return false;
  }
  if (again_uid != uid) {
    ESP_LOGD(NFC_TAG, "NTAG re-select: a different tag is present");
    return false;
  }
  return true;
}

template<typename Op>
bool BambuddyNFCComponent::ntag_retry(const std::vector<uint8_t> &uid, const char *what,
                                      uint8_t page, Op op) {
  for (uint8_t attempt = 1; attempt <= NTAG_IO_ATTEMPTS; attempt++) {
    if (op()) {
      if (attempt > 1) {
        ESP_LOGD(NFC_TAG, "NTAG %s of page %u succeeded on attempt %u", what, page, attempt);
      }
      return true;
    }
    if (attempt == NTAG_IO_ATTEMPTS || !ntag_reselect(uid)) break;
  }
  return false;
}

bool BambuddyNFCComponent::ntag_read_pages_retry(uint8_t target_num,
                                                 const std::vector<uint8_t> &uid,
                                                 uint8_t start_page, uint8_t out[16]) {
  return ntag_retry(uid, "read", start_page,
                    [&] { return ntag_read_pages(target_num, start_page, out); });
}

bool BambuddyNFCComponent::ntag_write_page_retry(uint8_t target_num,
                                                 const std::vector<uint8_t> &uid,
                                                 uint8_t page, const uint8_t data[4]) {
  // Rewriting a page with the same data is harmless, so a write whose ACK was
  // lost can simply be repeated.
  return ntag_retry(uid, "write", page,
                    [&] { return ntag_write_page(target_num, page, data); });
}

bool BambuddyNFCComponent::ntag_get_version(uint8_t target_num, uint8_t out[8]) {
  std::vector<uint8_t> cmd = {PN532_CMD_INDATAEXCHANGE, target_num, NTAG_GET_VERSION};
  std::vector<uint8_t> resp;
  if (!pn532_send_receive(cmd, resp, 300)) return false;
  if (resp.size() < 10 || resp[1] != 0x00) return false;
  memcpy(out, resp.data() + 2, 8);
  return true;
}

bool BambuddyNFCComponent::ntag_format_blank(uint8_t target_num, const std::vector<uint8_t> &uid,
                                             uint8_t cc[4], std::string &err) {
  // Page 3 is one-time programmable (bits can only be set), so it is only
  // written while it reads all zeros, and only with the size GET_VERSION gives.
  uint8_t ver[8];
  if (!ntag_get_version(target_num, ver)) {
    err = "Blank tag of unknown type - format it as NDEF first";
    return false;
  }
  uint8_t size_byte = 0;
  if (ver[2] == 0x04) {  // product type NTAG
    switch (ver[6]) {    // storage size
      case 0x0F: size_byte = 0x12; break;  // NTAG213: 144 bytes
      case 0x11: size_byte = 0x3E; break;  // NTAG215: 496 bytes
      case 0x13: size_byte = 0x6D; break;  // NTAG216: 872 bytes
    }
  }
  if (size_byte == 0) {
    err = str_sprintf("Blank tag is not an NTAG213/215/216 (type %02X, size %02X)", ver[2], ver[6]);
    return false;
  }
  const uint8_t new_cc[4] = {NDEF_CC_MAGIC, 0x10, size_byte, 0x00};
  // GET_VERSION answered, so the tag is still selected. Not retried: a second
  // write to a one-time-programmable page could only add bits.
  uint8_t back[16];
  if (!ntag_write_page(target_num, NTAG_CC_PAGE, new_cc) ||
      !ntag_read_pages_retry(target_num, uid, NTAG_CC_PAGE, back) ||
      memcmp(back, new_cc, 4) != 0) {
    err = "Could not format the blank tag";
    return false;
  }
  ESP_LOGI(NFC_TAG, "Formatted blank tag: CC %02X %02X %02X %02X", new_cc[0], new_cc[1],
           new_cc[2], new_cc[3]);
  memcpy(cc, new_cc, 4);
  return true;
}

bool BambuddyNFCComponent::ntag_capacity(uint8_t target_num, const std::vector<uint8_t> &uid,
                                         size_t &capacity, std::string &err) {
  uint8_t pages[16];  // a READ of page 3 returns pages 3-6
  if (!ntag_read_pages_retry(target_num, uid, NTAG_CC_PAGE, pages)) {
    err = "Could not read the tag - hold it still and retry";
    return false;
  }
  uint8_t cc[4] = {pages[0], pages[1], pages[2], pages[3]};
  const bool blank = !(cc[0] | cc[1] | cc[2] | cc[3]);
  if (blank && !ntag_format_blank(target_num, uid, cc, err)) return false;
  if (cc[0] != NDEF_CC_MAGIC) {
    err = str_sprintf("Tag is not NDEF-formatted (CC %02X %02X %02X %02X)", cc[0], cc[1], cc[2],
                      cc[3]);
    return false;
  }
  if ((cc[3] & 0x0F) != 0) {
    err = "Tag is write-protected";
    return false;
  }
  capacity = (size_t) cc[2] * 8;
  return true;
}

bool BambuddyNFCComponent::ntag_write_data_area(uint8_t target_num,
                                                const std::vector<uint8_t> &uid,
                                                const std::vector<uint8_t> &data,
                                                std::string &err) {
  const unsigned num_pages = data.size() / 4;
  auto write_page = [&](unsigned page, const uint8_t *d) {
    if (ntag_write_page_retry(target_num, uid, (uint8_t) page, d)) {
      delay(2);
      return true;
    }
    ESP_LOGW(NFC_TAG, "NTAG write failed at page %u", page);
    err = str_sprintf("Write failed at page %u - hold the tag still and retry", page);
    return false;
  };
  // Empty message first, real header last: until the final page-4 write the
  // tag reads as an empty NDEF message, never as a length over a partial body.
  if (num_pages > 1) {
    static const uint8_t EMPTY_MSG[4] = {NDEF_TLV_MESSAGE, 0x00, NDEF_TLV_TERMINATOR, 0x00};
    if (!write_page(NTAG_DATA_PAGE, EMPTY_MSG)) return false;
    for (unsigned i = 1; i < num_pages; i++)
      if (!write_page(NTAG_DATA_PAGE + i, data.data() + i * 4)) return false;
  }
  return write_page(NTAG_DATA_PAGE, data.data());
}

bool BambuddyNFCComponent::ntag_verify_data_area(uint8_t target_num,
                                                 const std::vector<uint8_t> &uid,
                                                 const std::vector<uint8_t> &data,
                                                 std::string &err) {
  for (size_t off = 0; off < data.size(); off += 16) {  // 4 pages per READ
    const unsigned page = NTAG_DATA_PAGE + off / 4;
    uint8_t back[16];
    if (!ntag_read_pages_retry(target_num, uid, (uint8_t) page, back)) {
      err = "Could not read the tag back - hold it still and retry";
      return false;
    }
    const size_t n = std::min<size_t>(16, data.size() - off);
    if (memcmp(back, data.data() + off, n) != 0) {
      err = str_sprintf("Tag did not keep the data (pages %u-%u) - retry", page,
                        (unsigned) (page + (n + 3) / 4 - 1));
      return false;
    }
  }
  return true;
}

bool BambuddyNFCComponent::ntag_write_ndef(uint8_t target_num,
                                           const std::vector<uint8_t> &uid,
                                           std::vector<uint8_t> data,
                                           std::vector<uint8_t> data_v2,
                                           bool *wrote_v2, std::string &err) {
  if (data.size() < 3 || data[0] != NDEF_TLV_MESSAGE) {
    err = "Bambuddy sent data that is not an NDEF message";
    return false;
  }
  size_t capacity = 0;
  if (!ntag_capacity(target_num, uid, capacity, err)) return false;
  // OpenTag3D v2 needs an NTAG215/216; an NTAG213 keeps v1, which fits every
  // NTAG (the same choice as Bambuddy's own daemon).
  *wrote_v2 = !data_v2.empty() && data_v2.size() <= capacity;
  if (*wrote_v2) data = std::move(data_v2);
  if (data.size() > capacity) {
    err = str_sprintf("Tag too small: needs %u bytes, holds %u", (unsigned) data.size(),
                      (unsigned) capacity);
    return false;
  }
  // Pad to whole pages. capacity is a multiple of 8, so padding stays inside.
  data.resize(((data.size() + 3) / 4) * 4, 0x00);
  ESP_LOGI(NFC_TAG, "Writing %u pages (%u..%u) of %u bytes capacity",
           (unsigned) (data.size() / 4), (unsigned) NTAG_DATA_PAGE,
           (unsigned) (NTAG_DATA_PAGE + data.size() / 4 - 1), (unsigned) capacity);
  return ntag_write_data_area(target_num, uid, data, err) &&
         ntag_verify_data_area(target_num, uid, data, err);
}

// ============================================================================
// UUID extraction (matches the Python daemon's tray-UUID extraction)
// ============================================================================

bool BambuddyNFCComponent::read_bambu_blocks_retry(
    const std::vector<uint8_t> &uid,
    std::vector<std::pair<uint8_t, std::array<uint8_t, 16>>> &blocks_out) {
  // The whole series must complete while the spool sits still, so its length
  // is worth seeing — it differs by host interface and IRQ/polling mode.
  const uint32_t start_ms = millis();
  for (uint8_t attempt = 1; attempt <= BAMBU_READ_ATTEMPTS; attempt++) {
    blocks_out.clear();
    if (read_bambu_blocks(1, uid, blocks_out)) {
      stats_.bambu_ok++;
      if (attempt > 1) {
        stats_.bambu_retry++;
        ESP_LOGD(NFC_TAG, "Bambu read succeeded on attempt %u/%u", attempt,
                 BAMBU_READ_ATTEMPTS);
      }
      ESP_LOGD(NFC_TAG, "Bambu read took %u ms (%s)",
               (unsigned) (millis() - start_ms), get_connection_type());
      return true;
    }
    if (attempt == BAMBU_READ_ATTEMPTS) break;

    // A failed authentication or read leaves the MIFARE session unusable: the
    // tag must be re-selected with InListPassiveTarget before the next try.
    delay(BAMBU_RETRY_DELAY_MS);
    std::vector<uint8_t> again_uid;
    uint8_t again_sak = 0;
    if (!pn532_detect_tag(again_uid, again_sak)) {
      ESP_LOGD(NFC_TAG, "Bambu read attempt %u failed and the tag is gone (%u ms)",
               attempt, (unsigned) (millis() - start_ms));
      stats_.bambu_fail++;
      return false;
    }
    if (again_uid != uid) {
      ESP_LOGD(NFC_TAG, "Bambu read attempt %u failed and a different tag is present (%u ms)",
               attempt, (unsigned) (millis() - start_ms));
      stats_.bambu_fail++;
      return false;
    }
  }
  ESP_LOGD(NFC_TAG, "Bambu read failed after %u attempts (%u ms)",
           BAMBU_READ_ATTEMPTS, (unsigned) (millis() - start_ms));
  stats_.bambu_fail++;
  return false;
}

// ============================================================================
// Bambu tag payload decoding
//
// Ported from bemble/esphome-bambuddy-reader (MIT), which decodes the same
// block layout.  Kept strictly additive: nothing here influences the tray-UUID
// used for spool matching.
// ============================================================================

namespace {

// Bambu stores short strings NUL- or space-padded inside a 16-byte block.
std::string bambu_trim(const uint8_t *b) {
  std::string out(reinterpret_cast<const char *>(b), 16);
  size_t end = out.find('\0');
  if (end != std::string::npos) out.erase(end);
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  return out;
}

uint16_t bambu_u16(const uint8_t *b, size_t off) {
  return static_cast<uint16_t>(b[off]) | (static_cast<uint16_t>(b[off + 1]) << 8);
}

float bambu_f32(const uint8_t *b, size_t off) {
  float v;
  memcpy(&v, b + off, 4);
  return v;
}

const uint8_t *find_block(
    const std::vector<std::pair<uint8_t, std::array<uint8_t, 16>>> &blocks,
    uint8_t n) {
  for (const auto &b : blocks)
    if (b.first == n) return b.second.data();
  return nullptr;
}

}  // namespace

bambuddy_api::TagFilamentInfo BambuddyNFCComponent::parse_bambu_tag(
    const std::vector<std::pair<uint8_t, std::array<uint8_t, 16>>> &blocks) {
  bambuddy_api::TagFilamentInfo info;

  const uint8_t *b1 = find_block(blocks, 1);
  const uint8_t *b2 = find_block(blocks, 2);
  const uint8_t *b4 = find_block(blocks, 4);
  const uint8_t *b5 = find_block(blocks, 5);
  const uint8_t *b6 = find_block(blocks, 6);

  // Block 2 carries the base material and is what makes the payload usable at
  // all — without it we return an invalid struct and the caller falls back.
  if (b2 == nullptr) return info;
  info.material = bambu_trim(b2);
  if (info.material.empty()) return info;

  // Block 1: variant id (8B) + material id (8B), both NUL-padded ASCII.
  if (b1 != nullptr) {
    std::string variant(reinterpret_cast<const char *>(b1), 8);
    std::string material_id(reinterpret_cast<const char *>(b1) + 8, 8);
    for (std::string *v : {&variant, &material_id}) {
      size_t end = v->find('\0');
      if (end != std::string::npos) v->erase(end);
      while (!v->empty() && v->back() == ' ') v->pop_back();
    }
    info.variant_id  = variant;
    info.material_id = material_id;
  }

  // Block 4: detailed type, e.g. "PLA Matte" -> subtype "Matte".
  if (b4 != nullptr) {
    info.detailed_type = bambu_trim(b4);
    if (info.detailed_type.size() > info.material.size() + 1 &&
        info.detailed_type.compare(0, info.material.size(), info.material) == 0 &&
        info.detailed_type[info.material.size()] == ' ') {
      info.subtype = info.detailed_type.substr(info.material.size() + 1);
    }
  }
  if (info.detailed_type.empty()) info.detailed_type = info.material;

  // Block 5: colour RGBA (4B) + spool weight (2B) + pad (2B) + diameter (4B).
  if (b5 != nullptr) {
    char hex[7];
    snprintf(hex, sizeof(hex), "%02X%02X%02X", b5[0], b5[1], b5[2]);
    info.color_hex = hex;

    const char *name = find_bambu_color_name(info.detailed_type.c_str(), hex);
    if (name != nullptr) {
      std::string cn(name);
      // The table stores names like "Matte Charcoal"; strip the subtype word so
      // the inventory entry reads "Charcoal" next to its "Matte" subtype.
      if (!info.subtype.empty()) {
        if (cn.size() > info.subtype.size() + 1 &&
            cn.compare(0, info.subtype.size() + 1, info.subtype + " ") == 0) {
          cn = cn.substr(info.subtype.size() + 1);
        } else if (cn.size() > info.subtype.size() + 1 &&
                   cn.compare(cn.size() - info.subtype.size() - 1,
                              info.subtype.size() + 1, " " + info.subtype) == 0) {
          cn = cn.substr(0, cn.size() - info.subtype.size() - 1);
        }
      }
      info.color_name = cn;
    } else {
      // Deliberately left empty. The colour value is already carried in
      // color_hex / rgba, so the swatch is correct either way; putting the hex
      // where a colour name belongs only produces inventory entries that read
      // as corrupt ("C0DF16"), and once stored they are indistinguishable from
      // a real name.
      ESP_LOGW(NFC_TAG, "No catalogue colour for %s #%s - leaving the name empty",
               info.detailed_type.c_str(), info.color_hex.c_str());
      info.color_name.clear();
    }

    info.spool_weight = bambu_u16(b5, 4);
    info.diameter     = bambu_f32(b5, 8);
  }

  // Block 6: drying temp (2B) + drying time (2B) + pad (2B) + bed temp (2B)
  //          + hotend max (2B) + hotend min (2B).
  if (b6 != nullptr) {
    info.drying_temp     = bambu_u16(b6, 0);
    info.drying_time     = bambu_u16(b6, 2);
    info.bed_temp        = bambu_u16(b6, 6);
    info.nozzle_temp_max = bambu_u16(b6, 8);
    info.nozzle_temp_min = bambu_u16(b6, 10);
  }

  info.format = "bambu_lab";
  info.brand  = "Bambu Lab";
  info.valid  = true;
  return info;
}

std::string BambuddyNFCComponent::extract_tray_uuid(
    const std::vector<std::pair<uint8_t, std::array<uint8_t, 16>>> &blocks) {
  // Block 9 holds the Bambu tray UID: the identity of the *physical spool*, as
  // opposed to the tag's own card UID. Both tags of a spool carry the same
  // value and different spools carry different ones, which is exactly what
  // inventory matching needs.
  //
  // There is deliberately no fallback. The obvious one - deriving something
  // from blocks 4+5 - produces a value that is identical for every spool of a
  // given filament type, because that is what those blocks hold: the type name
  // and the colour/weight record. A colliding identity is worse than none:
  // it silently merges distinct spools into a single inventory entry, and the
  // entry keeps that wrong identity long after the read that produced it. An
  // empty tray UID simply leaves the tag identified by its own card UID, which
  // is unique per tag; the only thing lost is linking a spool's two tags to
  // each other, and that recovers by itself on the next successful read.
  for (const auto &b : blocks) {
    if (b.first != 9) continue;
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + i * 2, 3, "%02X", b.second[i]);
    hex[32] = '\0';
    std::string uuid(hex);
    if (uuid.find_first_not_of('0') != std::string::npos) {
      ESP_LOGD(NFC_TAG, "Tray UID from block 9: %s", uuid.c_str());
      return uuid;
    }
    ESP_LOGW(NFC_TAG, "Block 9 is all zeros - reporting no tray UID");
    return "";
  }

  ESP_LOGW(NFC_TAG, "Block 9 was not read - reporting no tray UID");
  return "";
}

// ============================================================================
// Component lifecycle
// ============================================================================

void BambuddyNFCComponent::setup() {
  transport_setup();
  if (reset_pin_ != nullptr) {
    reset_pin_->setup();
    reset_pin_->digital_write(true);  // released; the module pulls it high
  }
  if (irq_pin_ != nullptr) {
    irq_pin_->setup();  // configure as input (pull-up set by ESPHome pin schema)
    ESP_LOGI(NFC_TAG, "BambuddyNFC setup (PN532 via %s, IRQ-driven)",
             get_connection_type());
  } else {
    ESP_LOGI(NFC_TAG, "BambuddyNFC setup (PN532 via %s, polling)",
             get_connection_type());
  }
  // Feed WDT then wait for PN532 power-on settle (200 ms covers the PN532's
  // maximum reset/oscillator startup time per the user manual).
  arch_feed_wdt();
  delay(200);

  init_attempts_ = 1;
  last_init_ms_ = millis();
  if (pn532_init() && pn532_check_reset_line()) {
    nfc_ok_ = true;
    if (api_) api_->set_nfc_ok(true);
    ESP_LOGI(NFC_TAG, "PN532 initialized");
  } else {
    // Not fatal: the poll task keeps retrying (PN532_INIT_RETRY_MS), so a
    // reader that powers up late or is plugged in later still comes up
    // without a reboot. This line is usually only visible on the serial
    // console — setup runs before WiFi/API logging — so dump_config() and
    // the retry warnings repeat the state for network log sessions.
    ESP_LOGE(NFC_TAG, "PN532 not responding at boot — will keep retrying every %u s",
             (unsigned) (PN532_INIT_RETRY_MS / 1000));
    nfc_ok_ = false;
    if (api_) api_->set_nfc_ok(false);
  }

  // Spawn the polling task on core 1 (the main loop / LVGL run on core 0), so
  // the PN532's busy-wait handshakes run in parallel and never stall the UI.
  // 8 kB stack: bus paths + mbedTLS HKDF/SHA-256 key derivation (Bambu MIFARE
  // reads) + ESP_LOG formatting + api_ callback std::string building.  6 kB
  // left too little margin: a wild-PC interrupt-WDT crash on core 1 pointed at
  // stack corruption.  The poll loop logs its high-water mark periodically so
  // the remaining headroom stays visible.
  xTaskCreatePinnedToCore(&BambuddyNFCComponent::poll_task_trampoline,
                          "bambuddy_nfc", 8192, this,
                          4 /* priority */, &poll_task_handle_, 1 /* core */);
  ESP_LOGD(NFC_TAG, "NFC polling task started on core 1");
}

// loop() is intentionally empty — polling runs on the dedicated task so the
// PN532's busy-wait handshakes never block the main loop / LVGL.
void BambuddyNFCComponent::loop() {}

void BambuddyNFCComponent::dump_config() {
  ESP_LOGCONFIG(NFC_TAG, "BambuddyNFC (PN532):");
  ESP_LOGCONFIG(NFC_TAG, "  Interface: %s", get_connection_type());
  dump_transport_config();
  if (irq_pin_ != nullptr) {
    log_pin(NFC_TAG, "  IRQ Pin: ", irq_pin_);
  } else {
    ESP_LOGCONFIG(NFC_TAG, "  Ready detection: polling (no IRQ pin), poll interval %u ms",
                  (unsigned) poll_interval_ms_);
  }
  if (reset_pin_ != nullptr) {
    log_pin(NFC_TAG, "  Reset Pin: ", reset_pin_);
    ESP_LOGCONFIG(NFC_TAG, "  Reset line: %s",
                  reset_no_effect_ ? "NO EFFECT, not used (check wiring)"
                                   : (reset_checked_ ? "OK" : "not checked yet"));
  }
  ESP_LOGCONFIG(NFC_TAG, "  Miss threshold: %u", miss_threshold_);
  if (nfc_ok_) {
    ESP_LOGCONFIG(NFC_TAG, "  Reader: OK (IC 0x%02X, firmware %u.%u)", fw_ic_,
                  fw_ver_, fw_rev_);
  } else {
    ESP_LOGCONFIG(NFC_TAG,
                  "  Reader: NOT RESPONDING (%u init attempts) — check wiring, "
                  "power and the mode DIP switches",
                  (unsigned) init_attempts_);
  }
}

void BambuddyNFCComponent::poll_task_trampoline(void *arg) {
  static_cast<BambuddyNFCComponent *>(arg)->poll_task_loop();
}

void BambuddyNFCComponent::poll_task_loop() {
  for (;;) {
    // Scanning disabled (console asleep with "NFC in sleep: Off"): leave the RF
    // field off entirely and idle until scanning is re-enabled on wake.
    if (!scan_enabled_) {
      // The field is still on if the last poll saw a tag — switch it off
      // once so "off" really means no RF (and no RF current).
      if (nfc_ok_ && !rf_off_) pn532_rf_off();
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    // Reader never came up (see setup()): retry the full init periodically.
    if (!nfc_ok_) {
      if (millis() - last_init_ms_ >= PN532_INIT_RETRY_MS) {
        last_init_ms_ = millis();
        init_attempts_++;
        if (pn532_init() && pn532_check_reset_line()) {
          link_failures_ = 0;
          nfc_ok_ = true;
          if (api_) api_->set_nfc_ok(true);
          ESP_LOGI(NFC_TAG, "PN532 found after %u attempts — NFC scanning started",
                   (unsigned) init_attempts_);
        } else if (init_attempts_ == 2 || init_attempts_ % 30 == 0) {
          // Once right after boot (visible to a log session opened late),
          // then every ~5 minutes — not on every 10 s retry.
          ESP_LOGW(NFC_TAG,
                   "PN532 still not responding on %s (%u attempts) — check "
                   "wiring, power and the mode DIP switches",
                   get_connection_type(), (unsigned) init_attempts_);
        }
      }
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    poll_once();
    log_stats_if_due();
    // In IRQ mode the PN532 holds IRQ LOW until we read the response, then
    // de-asserts it.  A 10ms guard prevents hammering the bus if the PN532
    // re-asserts IRQ immediately (e.g. tag still present).
    // In polling mode honour poll_interval_ms_ to give the bus breathing room.
    uint32_t gap_ms = (irq_pin_ != nullptr) ? 10 : poll_interval_ms_;
    // While the console sleeps, widen the gap to ~750 ms so the RF field is
    // energized far less often (big power saving), at the cost of slower
    // tag-detect/wake latency. Reset to the normal gap on wake.
    if (low_power_) gap_ms = 750;
    vTaskDelay(pdMS_TO_TICKS(gap_ms));
  }
}

bool BambuddyNFCComponent::ntag_read_pages(uint8_t target_num,
                                            uint8_t start_page,
                                            uint8_t out[16]) {
  // NTAG READ (0x30) and Mifare READ share the same command byte.
  // The PN532 returns 4 pages (16 bytes) starting at start_page.
  std::vector<uint8_t> cmd = {PN532_CMD_INDATAEXCHANGE, target_num,
                               MFC_READ, start_page};
  std::vector<uint8_t> resp;
  if (!pn532_send_receive(cmd, resp, 300)) return false;
  // resp[0] = CMD+1, resp[1] = error code (0x00 = success), then 16 bytes —
  // same layout as mfc_read_block().
  if (resp.size() < 18 || resp[1] != 0x00) return false;
  memcpy(out, resp.data() + 2, 16);
  return true;
}

std::string BambuddyNFCComponent::ntag_read_ndef(uint8_t target_num,
                                                 const std::vector<uint8_t> &uid,
                                                 bambuddy_api::TagFilamentInfo &info,
                                                 std::vector<uint8_t> *area,
                                                 bool *complete) {
  if (complete != nullptr) *complete = true;
  // NTAG data area starts at page 4; reads come in 16-byte (4-page) chunks.
  // The first chunk is enough to locate the NDEF Message TLV and its length;
  // only then is the rest of the message read, so a blank or tiny tag costs a
  // single read.  Capped at the 872 bytes an NTAG216's CC declares (its user
  // area is 888): the whole message also goes to Bambuddy, which reads JSON
  // formats that can be that long.
  static constexpr size_t MAX_NDEF_AREA = 872;
  std::vector<uint8_t> mem(16);
  if (!ntag_read_pages_retry(target_num, uid, NTAG_DATA_PAGE, mem.data())) {
    ESP_LOGD(NFC_TAG, "NDEF read: page read failed");
    if (complete != nullptr) *complete = false;
    return "";
  }

  // Walk TLV blocks to find the NDEF Message TLV (0x03).
  size_t pos = 0;
  // Tags written by SpoolBuddy (and by this firmware before it removed the
  // CC) carry a copy of the Capability Container at the start of page 4. E1
  // is not a TLV type, so read past it instead of mistaking it for one.
  bool cc_copy = false;
  if (mem[0] == NDEF_CC_MAGIC && mem[4] == NDEF_TLV_MESSAGE) {
    ESP_LOGD(NFC_TAG, "NDEF read: CC copy at page 4 skipped");
    pos = 4;
    cc_copy = true;
  }
  while (true) {
    if (pos >= mem.size()) return "";
    uint8_t tlv_t = mem[pos++];
    if (tlv_t == 0x03) break;     // NDEF Message TLV — found
    if (tlv_t == 0xFE) return ""; // Terminator — no NDEF content
    if (tlv_t == 0x00) continue;  // NULL TLV (padding byte)
    // Any other TLV (lock / memory control): skip length + data
    if (pos >= mem.size()) return "";
    uint8_t tlv_l = mem[pos++];
    if (tlv_l == 0xFF) return "ndef";  // 3-byte length — never seen before 0x03
    pos += tlv_l;
  }

  // NDEF message length: 1 byte, or 0xFF + 2-byte big-endian length.
  if (pos >= mem.size()) return "ndef";
  size_t msg_len = mem[pos++];
  if (msg_len == 0xFF) {
    if (pos + 2 > mem.size()) return "ndef";
    msg_len = (static_cast<size_t>(mem[pos]) << 8) | mem[pos + 1];
    pos += 2;
  }
  // NDEF-formatted but empty: blank, like a tag never written (new NTAGs
  // often come this way, and Unlink + Erase leaves one like it).
  if (msg_len == 0) return "";

  // Read the rest of the message.
  size_t want = std::min(pos + msg_len, MAX_NDEF_AREA);
  while (mem.size() < want) {
    uint8_t chunk[16];
    uint8_t page = static_cast<uint8_t>(4 + mem.size() / 4);
    if (!ntag_read_pages_retry(target_num, uid, page, chunk)) {
      ESP_LOGW(NFC_TAG, "NDEF read: page %u read failed after %u attempts", page,
               (unsigned) NTAG_IO_ATTEMPTS);
      if (complete != nullptr) *complete = false;
      break;  // parse what we have; records past the gap are skipped
    }
    mem.insert(mem.end(), chunk, chunk + 16);
  }
  const size_t end = std::min(pos + msg_len, mem.size());
  if (area != nullptr) area->assign(mem.begin(), mem.begin() + end);

  // Walk the NDEF records.
  std::string fmt = "ndef";
  while (pos < end) {
    uint8_t hdr      = mem[pos++];
    uint8_t tnf      = hdr & 0x07;              // Type Name Format
    bool    me       = (hdr & 0x40) != 0;       // Message End
    bool    sr       = (hdr & 0x10) != 0;       // Short Record
    bool    il       = (hdr & 0x08) != 0;       // ID Length present
    if (pos >= end) break;
    size_t type_len = mem[pos++];
    size_t payload_len = 0;
    if (sr) {
      if (pos >= end) break;
      payload_len = mem[pos++];
    } else {
      if (pos + 4 > end) break;
      payload_len = (static_cast<size_t>(mem[pos]) << 24) |
                    (static_cast<size_t>(mem[pos + 1]) << 16) |
                    (static_cast<size_t>(mem[pos + 2]) << 8) | mem[pos + 3];
      pos += 4;
    }
    size_t id_len = 0;
    if (il) {
      if (pos >= end) break;
      id_len = mem[pos++];
    }
    // Every advance below is checked against what was read *before* it
    // happens (pos <= end holds here, so end - pos cannot underflow).
    if (type_len + id_len > end - pos) break;
    std::string rtype(reinterpret_cast<const char *>(mem.data() + pos), type_len);
    pos += type_len + id_len;
    // payload_len is untrusted (4 bytes from the tag for non-short records):
    // a record that claims more than was read is truncated or corrupt.  Stop
    // here instead of parsing a partial payload or advancing past it — on the
    // 32-bit ESP32 an oversized length would wrap pos and loop forever.
    if (payload_len > end - pos) {
      ESP_LOGW(NFC_TAG, "NDEF record '%s' claims %u payload bytes, only %u read",
               rtype.c_str(), (unsigned) payload_len, (unsigned) (end - pos));
      // Still a filament tag, even if what it says is unknown.
      if (tnf == 0x02 && strcasecmp(rtype.c_str(), "application/opentag3d") == 0)
        fmt = "open_tag_3d";
      break;
    }
    ESP_LOGD(NFC_TAG, "NDEF record: TNF=0x%02X type='%s' payload=%u bytes",
             tnf, rtype.c_str(), (unsigned) payload_len);

    std::string lower = rtype;
    for (char &c : lower) c = (char) tolower((unsigned char) c);
    // The spec'd record: MIME type (TNF=0x02) application/opentag3d.
    if (tnf == 0x02 && lower == "application/opentag3d") {
      info = parse_opentag3d(mem.data() + pos, payload_len);
      info.cc_copy = cc_copy;
      // v1 may be offered an update to v2 where v2 fits, so it needs the
      // tag's size: one more read, of the CC in page 3.
      if (info.version >= 1000 && info.version < 2000) {
        uint8_t cc[16];
        if (ntag_read_pages_retry(target_num, uid, NTAG_CC_PAGE, cc) && cc[0] == NDEF_CC_MAGIC)
          info.capacity = (uint16_t) cc[2] * 8;
      }
      return "open_tag_3d";
    }
    // Older writers used an NFC Forum External Type (TNF=0x04) such as
    // "opentag3d.org:f" — recognised as OpenTag3D, but not decoded.
    if (tnf == 0x04 && lower.find("opentag") != std::string::npos)
      fmt = "open_tag_3d";

    pos += payload_len;
    if (me) break;
  }
  return fmt;
}

// ============================================================================
// OpenTag3D payload decoding (https://opentag3d.info/spec)
//
// Fixed offsets into the record payload; integers are unsigned big-endian,
// strings UTF-8 padded with NUL.  Temperatures are stored in °C / 5.  Bytes
// past the end of a short payload read as 0 (as the spec requires).
// ============================================================================

bambuddy_api::TagFilamentInfo BambuddyNFCComponent::parse_opentag3d(const uint8_t *p,
                                                                  size_t len) {
  bambuddy_api::TagFilamentInfo info;
  auto u8 = [&](size_t off) -> uint8_t { return off < len ? p[off] : 0; };
  auto u16 = [&](size_t off) -> uint16_t {
    return static_cast<uint16_t>((u8(off) << 8) | u8(off + 1));
  };
  // 0xFF = unwritten byte on a factory-fresh tag; treat it as "not set".
  auto temp = [&](size_t off) -> uint16_t {
    uint8_t v = u8(off);
    return v == 0xFF ? 0 : static_cast<uint16_t>(v * 5);
  };
  auto str = [&](size_t off, size_t n) -> std::string {
    std::string out;
    for (size_t i = off; i < off + n && i < len; i++) {
      if (p[i] == 0x00 || p[i] == 0xFF) break;
      out += static_cast<char>(p[i]);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    return out;
  };

  info.format   = "open_tag_3d";
  info.material = str(0x02, 5);    // base material, required
  if (info.material.empty()) {
    ESP_LOGW(NFC_TAG, "OpenTag3D record without a base material — not decoded");
    return info;
  }
  info.subtype       = str(0x07, 5);   // material modifier: "CF", "Silk", ...
  info.detailed_type = info.subtype.empty() ? info.material
                                            : info.material + " " + info.subtype;

  // Tag Version has three implied decimals. 1.000-1.999 use the v1 layout
  // ("core" block, 0x00-0x65), which is what Bambuddy's encoder writes
  // (version 1000, 102 bytes); v2 moved most fields. Anything else, including
  // an unset 0, is read as v2, as before.
  const uint16_t version = u16(0x00);
  info.version = version;
  if (version >= 1000 && version < 2000) {
    info.brand      = str(0x1B, 16);
    info.color_name = str(0x2B, 32);
    if (len >= 0x4B + 3) {
      char hex[7];
      snprintf(hex, sizeof(hex), "%02X%02X%02X", p[0x4B], p[0x4C], p[0x4D]);
      info.color_hex = hex;
    }
    uint16_t dia_um = u16(0x5C);       // µm
    if (dia_um != 0 && dia_um != 0xFFFF) info.diameter = dia_um / 1000.0f;
    uint16_t w = u16(0x5E);            // filament weight, grams
    info.spool_weight = (w == 0xFFFF) ? 0 : w;
    info.nozzle_temp_min = info.nozzle_temp_max = temp(0x60);  // print temp
    info.bed_temp = temp(0x61);
    ESP_LOGD(NFC_TAG, "OpenTag3D v%u.%03u payload (v1 layout)", version / 1000,
             version % 1000);
    info.valid = true;
    return info;
  }

  info.brand         = str(0x0C, 16);  // filament manufacturer
  info.color_name    = str(0x1C, 32);
  if (len >= 0x3C + 3) {
    char hex[7];
    snprintf(hex, sizeof(hex), "%02X%02X%02X", p[0x3C], p[0x3D], p[0x3E]);
    info.color_hex = hex;
  }
  uint16_t dia_um = u16(0x8C);         // µm
  if (dia_um != 0 && dia_um != 0xFFFF) info.diameter = dia_um / 1000.0f;

  uint16_t target = temp(0x90);
  info.nozzle_temp_min = temp(0x91) ? temp(0x91) : target;
  info.nozzle_temp_max = temp(0x92) ? temp(0x92) : target;
  info.bed_temp        = temp(0x94);
  info.drying_temp     = temp(0x9A);
  info.drying_time     = u8(0x9B) == 0xFF ? 0 : u8(0x9B);  // hours

  uint16_t w = u16(0x9E);              // target filament weight, grams
  info.spool_weight = (w == 0xFFFF) ? 0 : w;
  uint16_t core = u16(0xA0);           // empty spool weight, grams
  info.core_weight = (core == 0xFFFF) ? 0 : core;
  ESP_LOGD(NFC_TAG, "OpenTag3D v%u.%03u payload (v2 layout)", version / 1000, version % 1000);

  info.valid = true;
  return info;
}

bool BambuddyNFCComponent::attempt_pending_write(
    const std::vector<uint8_t> &uid, uint8_t sak) {
  if (!api_ || !api_->has_pending_write()) return false;

  // UID hex string for result reporting.
  std::string uid_str = uid_to_hex(uid);

  // Claim the write before touching the tag: from here on a cancel or the
  // timeout no longer applies, and this function reports the outcome.
  std::vector<uint8_t> ndef, ndef_v2;
  int spool_id = 0;
  if (!api_->claim_pending_write(&ndef, &ndef_v2, &spool_id)) return false;

  if (!is_ntag_sak(sak)) {
    ESP_LOGW(NFC_TAG,
             "Pending write, but tag SAK=0x%02X is not an NTAG — cannot write",
             sak);
    api_->on_write_tag_result(
        uid_str, false,
        "Incompatible tag type — place a writable NTAG on the reader");
    return true;
  }

  if (ndef_v2.empty())
    ESP_LOGI(NFC_TAG, "Writing spool %d to NTAG %s (%zu bytes)", spool_id, uid_str.c_str(),
             ndef.size());
  else
    ESP_LOGI(NFC_TAG, "Writing spool %d to NTAG %s (%zu bytes v1, %zu bytes v2)", spool_id,
             uid_str.c_str(), ndef.size(), ndef_v2.size());
  std::string err;
  bool wrote_v2 = false;
  const bool ok = ntag_write_ndef(1, uid, std::move(ndef), std::move(ndef_v2), &wrote_v2, err);
  const std::string msg = !ok ? err : wrote_v2 ? "Write successful (OpenTag3D v2)"
                                               : "Write successful (OpenTag3D v1)";
  ESP_LOGI(NFC_TAG, "NTAG write result: %s", msg.c_str());
  api_->on_write_tag_result(uid_str, ok, msg);
  return true;
}

void BambuddyNFCComponent::expire_pending_erase() {
  std::string uid;
  {
    LockGuard guard(erase_mutex_);
    if (erase_uid_.empty() || millis() - erase_requested_ms_ <= ERASE_WAIT_MS) return;
    uid.swap(erase_uid_);
  }
  if (api_) api_->on_tag_erased(uid, false, "the tag left the reader first");
}

void BambuddyNFCComponent::attempt_pending_erase(const std::vector<uint8_t> &uid, uint8_t sak) {
  const std::string uid_str = uid_to_hex(uid);
  {
    LockGuard guard(erase_mutex_);
    if (erase_uid_ != uid_str) return;  // nothing pending for this tag
    erase_uid_.clear();
  }
  std::string err = "not an NTAG";
  const bool ok = is_ntag_sak(sak) && ntag_erase(1, uid, err);
  ESP_LOGI(NFC_TAG, "NTAG erase %s: %s", uid_str.c_str(), ok ? "done" : err.c_str());
  if (api_) api_->on_tag_erased(uid_str, ok, ok ? "" : err);
}

bool BambuddyNFCComponent::ntag_erase(uint8_t target_num, const std::vector<uint8_t> &uid,
                                      std::string &err) {
  size_t capacity = 0;
  if (!ntag_capacity(target_num, uid, capacity, err)) return false;
  // The first 32 bytes of the data area hold any TLVs before the message
  // (NULL, lock/memory control, or a CC copy written at page 4).
  uint8_t head[32];
  if (!ntag_read_pages_retry(target_num, uid, NTAG_DATA_PAGE, head) ||
      !ntag_read_pages_retry(target_num, uid, NTAG_DATA_PAGE + 4, head + 16)) {
    err = "Could not read the tag - hold it still and retry";
    return false;
  }
  size_t pos = (head[0] == NDEF_CC_MAGIC && head[4] == NDEF_TLV_MESSAGE) ? 4 : 0;
  while (pos + 4 <= sizeof(head) && head[pos] != NDEF_TLV_MESSAGE) {
    if (head[pos] == NDEF_TLV_TERMINATOR) break;
    pos += head[pos] == 0x00 ? 1 : 2 + head[pos + 1];  // NULL, or skip a TLV
  }
  if (pos + 4 > sizeof(head) || head[pos] != NDEF_TLV_MESSAGE) {
    err = "No NDEF message on the tag";
    return false;
  }
  // Clear only the bytes the old message used, up to its terminator: a tag
  // whose CC overstates its size is then never written past its data.
  const bool long_len = head[pos + 1] == 0xFF;
  const size_t len = long_len ? ((size_t) head[pos + 2] << 8 | head[pos + 3]) : head[pos + 1];
  const size_t used = std::min(pos + (long_len ? 4 : 2) + len + 1, capacity);
  // An empty message followed by zeros, written and verified like any write
  // (the empty message goes on first, so the tag never reads half-erased).
  std::vector<uint8_t> data(((used + 3) / 4) * 4, 0x00);
  data[0] = NDEF_TLV_MESSAGE;
  data[2] = NDEF_TLV_TERMINATOR;
  return ntag_write_data_area(target_num, uid, data, err) &&
         ntag_verify_data_area(target_num, uid, data, err);
}

void BambuddyNFCComponent::log_stats_if_due() {
  const uint32_t now = millis();
  if (now - last_stats_ms_ < 60000UL) return;
  last_stats_ms_ = now;
  const Stats s = stats_;
  stats_ = Stats{};
  const uint32_t errors = s.no_ack + s.bad_ack + s.bad_resp + s.resp_timeout +
                          s.bambu_fail + s.recoveries;
  // Quiet when idle and healthy; one line per minute otherwise.
  if (s.tags == 0 && errors == 0) return;
  ESP_LOGD(NFC_TAG,
           "NFC stats (60 s, %s): polls=%u tags=%u bambu ok=%u (retried %u) "
           "failed=%u | no_ack=%u bad_ack=%u bad_resp=%u resp_timeout=%u "
           "recoveries=%u",
           get_connection_type(), (unsigned) s.cycles, (unsigned) s.tags,
           (unsigned) s.bambu_ok, (unsigned) s.bambu_retry,
           (unsigned) s.bambu_fail, (unsigned) s.no_ack, (unsigned) s.bad_ack,
           (unsigned) s.bad_resp, (unsigned) s.resp_timeout,
           (unsigned) s.recoveries);
}

void BambuddyNFCComponent::poll_once() {
  if (!nfc_ok_) return;
  stats_.cycles++;
  expire_pending_erase();

  // Link supervision: a reader that keeps failing exchanges is re-initialised
  // rather than polled forever in a state it will not leave by itself.
  if (link_failures_ >= PN532_LINK_FAILURE_LIMIT) {
    if (state_ == NFCState::TAG_PRESENT) {
      // Nothing can be read while the link is down; report the tag gone
      // instead of leaving it "present" indefinitely. It is re-reported as
      // soon as the reader is back.
      std::string old_uid = uid_to_hex(current_uid_);
      const bool reported = !tag_report_pending_;
      state_ = NFCState::IDLE;
      current_uid_.clear();
      current_sak_ = 0;
      miss_count_ = 0;
      tag_report_pending_ = false;
      if (api_ && reported) api_->on_tag_removed(old_uid);
    }
    if (last_recover_ms_ != 0 &&
        millis() - last_recover_ms_ < PN532_RECOVER_RETRY_MS)
      return;
    if (!pn532_recover()) return;
  }

  std::vector<uint8_t> uid;
  uint8_t sak = 0;
  bool detected = pn532_detect_tag(uid, sak);

  // Diagnostic: surface why a queued write may not be firing.
  if (api_ && api_->has_pending_write()) {
    ESP_LOGD(NFC_TAG,
             "Pending write active: detected=%d sak=0x%02X state=%s",
             detected, detected ? sak : current_sak_,
             state_ == NFCState::TAG_PRESENT ? "PRESENT" : "IDLE");
  }

  if (detected) {
    // Any detection means a tag is on the reader, so the removal counter
    // restarts — including when the tag that arrived is a *different* one.
    miss_count_ = 0;

    // A detection while TAG_PRESENT is not proof that the same tag is still
    // lying there.  Presenting a spool's second tag, or swapping spools,
    // usually happens faster than miss_threshold_ polls, so the reader never
    // sees the gap: it detects the new tag, resets miss_count_, and the old
    // "still present" branch swallows the scan entirely.  On a Bambu spool
    // that is the difference between "either side works" and "only the side
    // I happened to present first works".  Compare the UID and treat a change
    // as removal + arrival, which is what physically happened.
    const bool same_tag =
        (state_ == NFCState::TAG_PRESENT && uid == current_uid_);

    // A tag that was not read completely is read again while it stays (see
    // TAG_READ_WINDOW_MS); it has not been reported yet.
    if (!same_tag || tag_report_pending_) {
      if (state_ == NFCState::TAG_PRESENT && !same_tag) {
        std::string old_uid = uid_to_hex(current_uid_);
        ESP_LOGI(NFC_TAG, "Tag swapped without a gap: %s -> %s",
                 old_uid.c_str(), uid_to_hex(uid).c_str());
        // A tag never reported has nothing to remove
        if (api_ && !tag_report_pending_) api_->on_tag_removed(old_uid);
      }
      if (!same_tag) {
        // New tag detected
        stats_.tags++;
        state_ = NFCState::TAG_PRESENT;
        current_uid_ = uid;
        current_sak_ = sak;
        tag_arrived_ms_ = millis();
        tag_report_pending_ = true;
      }

      // Determine tag type
      std::string tag_type;
      if (is_mifare_classic_sak(sak)) {
        tag_type = "mifare_classic";
      } else if (is_ntag_sak(sak)) {
        tag_type = "ntag";
      } else {
        tag_type = "unknown";
      }

      std::string uid_str = uid_to_hex(uid);

      // Filament payload decoded from the tag: Bambu blocks on MIFARE
      // Classic, an OpenTag3D record on NTAG.
      std::string tray_uuid;
      bambuddy_api::TagFilamentInfo tag_info;
      // For NTAG tags: read the NDEF message to refine the format beyond SAK
      // alone and decode an OpenTag3D record.  Done before on_tag_scanned()
      // (unlike the old 16-byte format probe) so the decoded payload can ride
      // along with the scan, and before attempt_pending_write() so we
      // classify the current content.
      std::string ndef_fmt;
      // The bytes the tag's data came from, for Bambuddy to decode itself
      bambuddy_api::TagRawData raw;
      if (is_ntag_sak(sak)) {
        std::vector<uint8_t> area;
        bool complete = true;
        ndef_fmt = ntag_read_ndef(1, uid, tag_info, &area, &complete);
        if (!complete && !tag_info.valid) {
          // As for a failed Bambu read below: not reported yet, the next poll
          // reads it again.
          const uint32_t waited_ms = millis() - tag_arrived_ms_;
          if (waited_ms < TAG_READ_WINDOW_MS) {
            ESP_LOGD(NFC_TAG, "NDEF read of %s incomplete after %u ms, reading again",
                     uid_str.c_str(), (unsigned) waited_ms);
            return;
          }
          ESP_LOGW(NFC_TAG, "NDEF message of %s not fully read in %u ms, reporting it as it is",
                   uid_str.c_str(), (unsigned) waited_ms);
        }
        raw.ndef_hex = format_hex(area.data(), area.size());
        if (tag_info.valid) {
          ESP_LOGI(NFC_TAG,
                   "OpenTag3D tag decoded: %s %s / %s (#%s) %u g, "
                   "hotend %u-%u C, bed %u C",
                   tag_info.brand.c_str(), tag_info.detailed_type.c_str(),
                   tag_info.color_name.c_str(), tag_info.color_hex.c_str(),
                   tag_info.spool_weight, tag_info.nozzle_temp_min,
                   tag_info.nozzle_temp_max, tag_info.bed_temp);
        }
      }
      // Try to read Bambu tag data for MIFARE Classic
      if (is_mifare_classic_sak(sak)) {
        std::vector<std::pair<uint8_t, std::array<uint8_t, 16>>> blocks;
        const bool read_ok = read_bambu_blocks_retry(uid, blocks);
        const uint32_t waited_ms = millis() - tag_arrived_ms_;
        if (!read_ok && waited_ms < TAG_READ_WINDOW_MS) {
          // Not reported yet: the next poll reads it again. If it leaves
          // first, its removal is not reported either.
          ESP_LOGD(NFC_TAG, "Bambu read of %s failed after %u ms, reading again",
                   uid_str.c_str(), (unsigned) waited_ms);
          return;
        }
        if (!read_ok) {
          ESP_LOGW(NFC_TAG, "No Bambu data read from %s in %u ms, reporting it without",
                   uid_str.c_str(), (unsigned) waited_ms);
        }
        if (read_ok) {
          tray_uuid   = extract_tray_uuid(blocks);
          tag_info  = parse_bambu_tag(blocks);
          raw.raw_blocks = "{";
          for (const auto &b : blocks) {
            if (raw.raw_blocks.size() > 1) raw.raw_blocks += ",";
            raw.raw_blocks += "\"" + std::to_string(b.first) + "\":\"" +
                              format_hex(b.second.data(), b.second.size()) + "\"";
          }
          raw.raw_blocks += "}";
          if (tag_info.valid) {
            ESP_LOGI(NFC_TAG,
                     "Bambu tag decoded: %s / %s / %s (#%s) %u g, "
                     "hotend %u-%u C, bed %u C",
                     tag_info.material.c_str(),
                     tag_info.subtype.empty() ? "-" : tag_info.subtype.c_str(),
                     tag_info.color_name.c_str(), tag_info.color_hex.c_str(),
                     tag_info.spool_weight, tag_info.nozzle_temp_min,
                     tag_info.nozzle_temp_max, tag_info.bed_temp);
          }
        }
      }

      ESP_LOGI(NFC_TAG, "Tag detected: uid=%s sak=0x%02X type=%s tray_uuid=%s",
               uid_str.c_str(), sak, tag_type.c_str(), tray_uuid.c_str());

      if (api_) {
        // The decoded payload rides along with the scan instead of being set
        // afterwards: on a scale device on_tag_scanned() queues the push to the
        // console straight away, so anything set after the call would arrive
        // too late to be forwarded.
        // So does the NDEF read's format, for the same reason.
        if (!ndef_fmt.empty()) {
          ESP_LOGD(NFC_TAG, "NDEF format detected: %s", ndef_fmt.c_str());
        }
        api_->on_tag_scanned(uid_str, tray_uuid, (int)sak, tag_type,
                             tag_info.valid ? &tag_info : nullptr, ndef_fmt, &raw);
      }
      tag_report_pending_ = false;

      // A write command may already be queued (e.g. tag re-placed); try it.
      attempt_pending_write(uid, sak);
      attempt_pending_erase(uid, sak);

    } else {
      // Tag still on the reader from a previous cycle.  The write command
      // usually arrives here, a poll or two after the initial scan, via the
      // backend's heartbeat response.
      attempt_pending_write(current_uid_, current_sak_);
      attempt_pending_erase(current_uid_, current_sak_);
    }

  } else {
    // No tag detected: drop the RF field until the next poll re-enables it,
    // so it is off during the whole inter-poll gap instead of permanently on.
    // Skipped when the poll failed on the link itself — another command would
    // only fail too (link supervision handles that case).
    if (link_failures_ == 0) pn532_rf_off();
    if (state_ == NFCState::TAG_PRESENT) {
      miss_count_++;
      if (miss_count_ >= miss_threshold_) {
        std::string old_uid = uid_to_hex(current_uid_);

        ESP_LOGI(NFC_TAG, "Tag removed: %s", old_uid.c_str());
        const bool reported = !tag_report_pending_;
        state_ = NFCState::IDLE;
        current_uid_.clear();
        current_sak_ = 0;
        miss_count_ = 0;
        tag_report_pending_ = false;

        if (api_ && reported) {
          api_->on_tag_removed(old_uid);
        }
      }
    }
  }
}

}  // namespace bambuddy_nfc
}  // namespace esphome
