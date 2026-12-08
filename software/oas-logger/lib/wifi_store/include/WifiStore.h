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

  bool load();  // false if nothing was stored
  void save();
  void clear();

  // Adopts the single credential left by firmware predating multi-AP support.
  bool importLegacyCredential();

 private:
  Cred creds_[MAX_APS]{};
  size_t count_{0};
};

void attachPortalFields(WiFiManager& manager);

size_t savePortalFields(WiFiManager& manager, WifiStore& store);

}  // namespace wifi_store
