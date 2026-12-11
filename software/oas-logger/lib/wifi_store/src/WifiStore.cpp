#include "WifiStore.h"

#include <Preferences.h>
#include <WiFiManager.h>
#include <esp_wifi.h>
#include <stdio.h>
#include <string.h>

#include "EzLog.h"

namespace wifi_store {

namespace {

constexpr const char* PREF_NAMESPACE{"wifi_aps"};
constexpr const char* KEY_COUNT{"count"};
constexpr size_t KEY_LEN{16};

// NVS caps keys at 15 characters, so we use slot IDs instead of WiFi name
void slotKey(char* out, size_t outLen, const char* prefix, unsigned index) {
  snprintf(out, outLen, "%s%u", prefix, index);
}

// Rendered as form fields in the config portal.
static_assert(MAX_APS == 5, "Portal ids and labels are enumerated for 5 slots");
const char* const SSID_IDS[MAX_APS - 1]{"ssid2", "ssid3", "ssid4", "ssid5"};
const char* const PASS_IDS[MAX_APS - 1]{"pass2", "pass3", "pass4", "pass5"};
const char* const SSID_LABELS[MAX_APS - 1]{"SSID 2", "SSID 3", "SSID 4",
                                           "SSID 5"};
const char* const PASS_LABELS[MAX_APS - 1]{"Password 2", "Password 3",
                                           "Password 4", "Password 5"};

struct PortalFields {
  WiFiManagerParameter ssid[MAX_APS - 1];
  WiFiManagerParameter pass[MAX_APS - 1];
};

// Constructed on first use to avoid the allocation overhead at boot.
PortalFields& portalFields() {
  static PortalFields fields{{{SSID_IDS[0], SSID_LABELS[0], "", SSID_LEN - 1},
                              {SSID_IDS[1], SSID_LABELS[1], "", SSID_LEN - 1},
                              {SSID_IDS[2], SSID_LABELS[2], "", SSID_LEN - 1},
                              {SSID_IDS[3], SSID_LABELS[3], "", SSID_LEN - 1}},
                             {{PASS_IDS[0], PASS_LABELS[0], "", PASS_LEN - 1},
                              {PASS_IDS[1], PASS_LABELS[1], "", PASS_LEN - 1},
                              {PASS_IDS[2], PASS_LABELS[2], "", PASS_LEN - 1},
                              {PASS_IDS[3], PASS_LABELS[3], "", PASS_LEN - 1}}};
  return fields;
}

void copyField(char* dest, size_t destLen, const char* src) {
  memset(dest, 0, destLen);
  if (src != nullptr) {
    strncpy(dest, src, destLen - 1);
  }
}

// Blank fields are skipped silently; anything else that fails is named
bool addOrWarn(WifiStore& store, const char* ssid, const char* password) {
  if (ssid == nullptr || ssid[0] == '\0') {
    return false;
  }
  if (store.add(ssid, password)) {
    return true;
  }
  EZLOG_WARN("Could not store network: %s", ssid);
  return false;
}

}  // namespace

bool WifiStore::add(const char* ssid, const char* password) {
  const size_t ssidLen{ssid == nullptr ? 0 : strnlen(ssid, SSID_LEN)};
  const size_t passLen{password == nullptr ? 0 : strnlen(password, PASS_LEN)};
  if (ssidLen == 0 || ssidLen >= SSID_LEN) {
    return false;
  }
  if (passLen != 0 && (passLen < 8 || passLen >= PASS_LEN)) {
    return false;
  }

  for (size_t i = 0; i < count_; i++) {
    if (strncmp(creds_[i].ssid, ssid, SSID_LEN) == 0) {
      copyField(creds_[i].password, sizeof(creds_[i].password), password);
      return true;
    }
  }
  if (count_ >= MAX_APS) {
    return false;
  }

  copyField(creds_[count_].ssid, sizeof(creds_[count_].ssid), ssid);
  copyField(creds_[count_].password, sizeof(creds_[count_].password), password);
  count_++;
  return true;
}

bool WifiStore::load() {
  count_ = 0;
  memset(creds_, 0, sizeof(creds_));

  Preferences preferences;
  if (!preferences.begin(PREF_NAMESPACE, false)) return false;  // Read-Write

  const size_t stored{preferences.getUInt(KEY_COUNT, 0)};
  for (unsigned i = 0; i < stored && i < MAX_APS; i++) {
    char key[KEY_LEN];
    char ssid[SSID_LEN]{0};
    char password[PASS_LEN]{0};

    slotKey(key, sizeof(key), "ssid", i);
    preferences.getString(key, ssid, sizeof(ssid));
    slotKey(key, sizeof(key), "pass", i);
    preferences.getString(key, password, sizeof(password));

    // Routed through add() so a corrupt record is dropped rather than loaded.
    add(ssid, password);
  }
  preferences.end();
  return !empty();
}

bool WifiStore::save() {
  Preferences preferences;
  if (!preferences.begin(PREF_NAMESPACE, false)) {  // Read-Write
    return false;
  }

  bool ok{true};
  for (unsigned i = 0; i < count_; i++) {
    char key[KEY_LEN];

    slotKey(key, sizeof(key), "ssid", i);
    if (preferences.putString(key, creds_[i].ssid) == 0) {
      ok = false;
    }

    slotKey(key, sizeof(key), "pass", i);
    if (preferences.putString(key, creds_[i].password) == 0) {
      ok = false;
    }
  }

  if (preferences.putUInt(KEY_COUNT, count_) == 0) {
    ok = false;
  }

  preferences.end();
  return ok;
}

bool WifiStore::clear() {
  count_ = 0;
  memset(creds_, 0, sizeof(creds_));

  Preferences preferences;
  if (!preferences.begin(PREF_NAMESPACE, false)) {  // Read-Write
    return false;
  }
  // Erases keys in this namespace.
  const bool ok{preferences.clear()};
  preferences.end();
  return ok;
}

bool WifiStore::importLegacyCredential() {
  if (!empty()) {
    return false;
  }

  wifi_config_t conf;
  if (esp_wifi_get_config(WIFI_IF_STA, &conf) != ESP_OK) {
    return false;
  }

  char ssid[SSID_LEN]{0};
  char password[PASS_LEN]{0};
  strncpy(ssid, reinterpret_cast<const char*>(conf.sta.ssid), sizeof(ssid) - 1);
  strncpy(password, reinterpret_cast<const char*>(conf.sta.password),
          sizeof(password) - 1);

  if (!add(ssid, password)) {
    return false;
  }
  save();
  return true;
}

void attachPortalFields(WiFiManager& manager) {
  static bool attached{false};
  if (attached) {
    return;
  }
  attached = true;

  // Persist credentials even if the network is out of reach.
  manager.setBreakAfterConfig(true);

  PortalFields& fields{portalFields()};
  for (size_t i = 0; i < MAX_APS - 1; i++) {
    manager.addParameter(&fields.ssid[i]);
    manager.addParameter(&fields.pass[i]);
  }
}

size_t savePortalFields(WiFiManager& manager, WifiStore& store) {
  store.clear();
  size_t adopted{0};

  // Picked from the portal's scan list and attempts to connect.
  // setBreakAfterConfig(true) means we store it even on a failed connection.
  if (addOrWarn(store, manager.getWiFiSSID().c_str(),
                manager.getWiFiPass().c_str())) {
    adopted++;
  }

  PortalFields& fields{portalFields()};
  for (size_t i = 0; i < MAX_APS - 1; i++) {
    if (addOrWarn(store, fields.ssid[i].getValue(),
                  fields.pass[i].getValue())) {
      adopted++;
    }
  }

  if (adopted > 0) {
    store.save();
  }
  return adopted;
}

}  // namespace wifi_store
