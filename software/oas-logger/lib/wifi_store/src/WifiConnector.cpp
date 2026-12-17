#include "WifiConnector.h"

#include <Arduino.h>
#include <WiFi.h>

#include "EzLog.h"

namespace wifi_store {

namespace {

// Rendered as form fields in the config portal.
static_assert(MAX_APS == 5, "Portal ids and labels are enumerated for 5 slots");
const char* const SSID_IDS[MAX_APS - 1]{"ssid2", "ssid3", "ssid4", "ssid5"};
const char* const PASS_IDS[MAX_APS - 1]{"pass2", "pass3", "pass4", "pass5"};
const char* const SSID_LABELS[MAX_APS - 1]{"SSID 2", "SSID 3", "SSID 4",
                                           "SSID 5"};
const char* const PASS_LABELS[MAX_APS - 1]{"Password 2", "Password 3",
                                           "Password 4", "Password 5"};

const char* const SSID_ATTRS{"autocorrect='off' autocapitalize='none'"};
const char* const PASS_ATTRS{
    "type='password' autocorrect='off' autocapitalize='none'"};
const char* const SHOW_ALL_PASSWORDS_SCRIPT{
    "<script>function f(){"
    "var t=document.getElementById('showpass').checked?'text':'password';"
    "document.querySelectorAll(\"#p,input[name^='pass']\")"
    ".forEach(function(x){x.type=t;});}</script>"};

struct PortalFields {
  WiFiManagerParameter ssid[MAX_APS - 1];
  WiFiManagerParameter pass[MAX_APS - 1];
};

// Constructed on first use to avoid the allocation overhead at boot.
PortalFields& portalFields() {
  static PortalFields fields{
      {{SSID_IDS[0], SSID_LABELS[0], "", SSID_LEN - 1, SSID_ATTRS},
       {SSID_IDS[1], SSID_LABELS[1], "", SSID_LEN - 1, SSID_ATTRS},
       {SSID_IDS[2], SSID_LABELS[2], "", SSID_LEN - 1, SSID_ATTRS},
       {SSID_IDS[3], SSID_LABELS[3], "", SSID_LEN - 1, SSID_ATTRS}},
      {{PASS_IDS[0], PASS_LABELS[0], "", PASS_LEN - 1, PASS_ATTRS},
       {PASS_IDS[1], PASS_LABELS[1], "", PASS_LEN - 1, PASS_ATTRS},
       {PASS_IDS[2], PASS_LABELS[2], "", PASS_LEN - 1, PASS_ATTRS},
       {PASS_IDS[3], PASS_LABELS[3], "", PASS_LEN - 1, PASS_ATTRS}}};
  return fields;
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

void WifiConnector::attachPortalFields() {
  static bool attached{false};
  if (attached) {
    return;
  }
  attached = true;

  // Persist credentials even if the network is out of reach.
  manager_.setBreakAfterConfig(true);
  manager_.setCustomHeadElement(SHOW_ALL_PASSWORDS_SCRIPT);

  PortalFields& fields{portalFields()};
  for (size_t i = 0; i < MAX_APS - 1; i++) {
    manager_.addParameter(&fields.ssid[i]);
    manager_.addParameter(&fields.pass[i]);
  }
}

size_t WifiConnector::savePortalFields() {
  store_.clear();
  size_t adopted{0};

  // Picked from the portal's scan list and attempts to connect.
  // setBreakAfterConfig(true) means we store it even on a failed connection.
  if (addOrWarn(store_, manager_.getWiFiSSID().c_str(),
                manager_.getWiFiPass().c_str())) {
    adopted++;
  }

  PortalFields& fields{portalFields()};
  for (size_t i = 0; i < MAX_APS - 1; i++) {
    if (addOrWarn(store_, fields.ssid[i].getValue(),
                  fields.pass[i].getValue())) {
      adopted++;
    }
  }

  if (adopted > 0) {
    store_.save();
  }
  return adopted;
}

void WifiConnector::loadKnownNetworks() {
  for (size_t i = 0; const Cred* cred = store_.at(i); i++) {
    if (multi_.addAP(cred->ssid,
                     cred->password[0] ? cred->password : nullptr)) {
      EZLOG_INFO("Known network: %s", cred->ssid);
    } else {
      EZLOG_ERROR("Could not use stored network: %s", cred->ssid);
    }
  }
}

bool WifiConnector::connect(bool portalOnFailure) {
  WiFi.mode(WIFI_STA);
  // Turn off modem sleep as it significantly throttles connection
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(false);  // we handle reconnection ourselves

  manager_.setConnectTimeout(PORTAL_CONNECT_TIMEOUT_SECS);
  manager_.setCaptivePortalEnable(true);

  if (!store_.load() && store_.importLegacyCredential()) {
    EZLOG_INFO("Connecting to saved WiFi: %s", store_.at(0)->ssid);
  }

  const bool startedEmpty{store_.empty()};

  if (!startedEmpty) {
    loadKnownNetworks();
    EZLOG_INFO("Connecting to the strongest known network...");
    multi_.run(BOOT_CONNECT_TIMEOUT_MS);
  }

  if (!isConnected() && (store_.empty() || portalOnFailure)) {
    EZLOG_INFO("No WiFi connection. Starting WiFi Manager...");
    attachPortalFields();
    manager_.autoConnect();
    EZLOG_INFO("Saved %u network(s) from config portal",
               (unsigned)savePortalFields());

    // WiFiMulti cannot drop the list it already holds, so a store replaced by
    // the portal only takes effect after a reboot.
    if (startedEmpty) {
      loadKnownNetworks();
    }
  }

  if (isConnected()) {
    EZLOG_INFO("WiFi connected successfully: %s", WiFi.SSID().c_str());
  } else {
    EZLOG_INFO("WiFi not connected; continuing without network.");
  }
  return isConnected();
}

void WifiConnector::poll(bool force) {
  if (isConnected()) {
    backoffStep_ = 0;
    return;
  }

  const unsigned long now{millis()};
  if (!force && now - lastAttemptMs_ < currentIntervalMs()) {
    return;
  }
  lastAttemptMs_ = now;

  if (backoffStep_ == 0) {
    WiFi.reconnect();
    const unsigned long start{millis()};
    while (millis() - start < RECONNECT_WAIT_MS) {
      if (isConnected()) {
        return;
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }

  EZLOG_INFO("[WifiConnector] Scanning for known networks...");
  if (multi_.run(RETRY_CONNECT_TIMEOUT_MS) == WL_CONNECTED) {
    backoffStep_ = 0;
    return;
  }

  if (backoffStep_ + 1 < BACKOFF_STEPS) {
    backoffStep_++;
  }
  EZLOG_INFO("[WifiConnector] No known network in range; retrying in %us",
             BACKOFF_SECS[backoffStep_]);
}

void WifiConnector::staggerNextAttempt() {
  lastAttemptMs_ = millis() - currentIntervalMs() / 2;
}

bool WifiConnector::clearCredentials() {
  manager_.resetSettings();  // uses vTaskDelay internally
  return store_.clear();
}

bool WifiConnector::isConnected() const {
  return WiFi.status() == WL_CONNECTED;
}

}  // namespace wifi_store
