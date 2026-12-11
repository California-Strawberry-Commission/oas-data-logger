#pragma once

#include <stddef.h>

class WiFiManager;

namespace wifi_store {

constexpr size_t MAX_APS{5};
constexpr size_t SSID_LEN{33};
constexpr size_t PASS_LEN{64};

struct Cred {
  char ssid[SSID_LEN];
  char password[PASS_LEN];
};

// WiFi credentials for the locations a device visits, persisted in NVS.
class WifiStore {
 public:
  size_t count() const { return count_; }
  bool empty() const { return count_ == 0; }

  const Cred* at(size_t index) const {
    return index < count_ ? &creds_[index] : nullptr;
  }

  // Adds a network, or replaces the password of one already stored. Returns
  // false if malformed or if the store is full
  bool add(const char* ssid, const char* password);

  bool load();   // false if nothing was stored
  bool save();   // false if the write to NVS failed
  bool clear();  // false if the erase failed; memory is cleared either way

  // Adopts the single credential left by firmware predating multi-AP support.
  bool importLegacyCredential();

 private:
  Cred creds_[MAX_APS]{};
  size_t count_{0};
};

// Appends SSID/password fields for the remaining slots to the config portal,
// so every network can be entered in one session.
// Sets manager.setBreakAfterConfig(true), so the portal keeps what was entered
// even when it cannot reach the network in the main form.
void attachPortalFields(WiFiManager& manager);

// Reads the portal's own form plus the fields added by attachPortalFields(),
// into the store and persists it. Blank fields are skipped, and malformed ones
// are rejected by WifiStore::add(). Returns how many networks were added or
// updated
size_t savePortalFields(WiFiManager& manager, WifiStore& store);

}  // namespace wifi_store
