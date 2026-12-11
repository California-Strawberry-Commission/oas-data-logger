#include <Arduino.h>
#include <FastLED.h>
#include <WiFiManager.h>
#include <WiFiMulti.h>

#include "DeviceAuth.h"
#include "WifiStore.h"
#include "certs/certs.h"
#include "ota_updater/ota_updater.h"

// Serial
const unsigned long SERIAL_BAUD_RATE{115200};

// Input pins
const gpio_num_t PIN_USER_BUTTON{GPIO_NUM_35};

// NeoPixel LED
#define LED_PIN PIN_NEOPIXEL
#define LED_TYPE WS2812
#define LED_COLOR_ORDER GRB
const int NUM_LEDS{1};
const uint8_t LED_BRIGHTNESS{10};

// Security and Provisioning
char deviceUid[13]{0};     // Populated at boot
char deviceSecret[65]{0};  // Populated from NVS at boot

// Backend endpoints
const char* OTA_MANIFEST_ENDPOINT{
    "https://oas-data-logger.vercel.app/api/ota/manifest/%s"};
const char* OTA_FIRMWARE_ENDPOINT{
    "https://oas-data-logger.vercel.app/api/ota/firmware/%s/builds/%d"};

CRGB leds[NUM_LEDS];
const uint32_t WIFI_BOOT_CONNECT_TIMEOUT_MS{15000};

WiFiManager wifiManager;
WiFiMulti wifiMulti;
wifi_store::WifiStore wifiStore;

static bool shouldResetWifi() {
  bool userButtonPressed{!digitalRead(PIN_USER_BUTTON)};
  return userButtonPressed;
}

static void connectWifiWithPortal() {
  wifiManager.setConnectTimeout(
      20);  // seconds. Avoid long stalls on bad credentials
  wifiManager.setCaptivePortalEnable(true);

  if (shouldResetWifi()) {
    Serial.println("[WiFi] Resetting WiFi settings");
    wifiManager.resetSettings();
    wifiStore.clear();
  }

  WiFi.mode(WIFI_STA);
  if (!wifiStore.load()) {
    wifiStore.importLegacyCredential();
  }

  // Try the networks this device already knows before opening the portal.
  for (size_t i = 0; i < wifiStore.count(); i++) {
    const wifi_store::Cred* cred{wifiStore.at(i)};
    if (cred == nullptr) {
      break;
    }
    wifiMulti.addAP(cred->ssid, cred->password[0] ? cred->password : nullptr);
  }
  if (!wifiStore.empty() &&
      wifiMulti.run(WIFI_BOOT_CONNECT_TIMEOUT_MS) == WL_CONNECTED) {
    Serial.println("[WiFi] WiFi connected");
    FastLED.showColor(CRGB::Yellow);
    return;
  }

  // Automatically connect using saved credentials. If there are no existing
  // credentials or connection fails, start an access point. If configuration
  // fails for whatever reason, then restart the device. Note that this blocks
  // until configuration is complete.
  wifi_store::attachPortalFields(wifiManager);
  const bool connected{wifiManager.autoConnect()};

  // Store before any restart, or everything the operator just typed is lost.
  Serial.printf("[WiFi] Saved %u network(s) from config portal\n",
                (unsigned)wifi_store::savePortalFields(wifiManager, wifiStore));

  if (!connected) {
    Serial.println("[WiFi] WiFi failed to connect. Restarting device...");
    ESP.restart();
  } else {
    Serial.println("[WiFi] WiFi connected");
    FastLED.showColor(CRGB::Yellow);
  }
}

static void provisionDevice() {
  // Set device UID
  uint64_t raw = ESP.getEfuseMac();
  snprintf(deviceUid, sizeof(deviceUid), "%012llX", (unsigned long long)raw);

  // Load device secret
  device_auth::DeviceAuth auth(deviceUid);
  auth.loadSecretOrProvision(deviceSecret, sizeof(deviceSecret), true);

  Serial.println("Device provisioning verified.");
}

static void runOtaUpdate() {
  ota::OtaUpdater::Config otaConfig;
  snprintf(otaConfig.manifestEndpoint, sizeof(otaConfig.manifestEndpoint), "%s",
           OTA_MANIFEST_ENDPOINT);
  snprintf(otaConfig.firmwareEndpoint, sizeof(otaConfig.firmwareEndpoint), "%s",
           OTA_FIRMWARE_ENDPOINT);
  snprintf(otaConfig.deviceType, sizeof(otaConfig.deviceType), "%s",
           DEVICE_TYPE);
  otaConfig.currentBuildNumber = FW_BUILD_NUMBER;
  snprintf(otaConfig.deviceId, sizeof(otaConfig.deviceId), "%s", deviceUid);
  snprintf(otaConfig.deviceSecret, sizeof(otaConfig.deviceSecret), "%s",
           deviceSecret);
  otaConfig.caCert = vercel_root_ca_pem_start;
  otaConfig.redirectCaCert = s3_root_ca_pem_start;
  ota::OtaUpdater otaUpdater(otaConfig);
  auto res{otaUpdater.updateIfAvailable(true)};
  if (res.ok) {
    FastLED.showColor(CRGB::Green);
  } else {
    Serial.printf("[OTA] Error when updating firmware: %s\n", res.message);
    FastLED.showColor(CRGB::Orange);
  }
}

void setup() {
  FastLED.addLeds<LED_TYPE, LED_PIN, LED_COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setBrightness(LED_BRIGHTNESS);
  FastLED.showColor(CRGB::Red);

  Serial.begin(SERIAL_BAUD_RATE);

  // Read to indicate whether the user button is pressed
  pinMode(PIN_USER_BUTTON, INPUT_PULLUP);

  // Add delay to give dev some time to connect to Serial Monitor
  vTaskDelay(pdMS_TO_TICKS(1000));

  connectWifiWithPortal();

  Serial.printf("Firmware: version=%s build=%d device=%s channel=%s\n",
                FW_VERSION, FW_BUILD_NUMBER, DEVICE_TYPE, OTA_CHANNEL);

  provisionDevice();
  runOtaUpdate();
}

void loop() { delay(1000); }
