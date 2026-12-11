/**
 * Usage instructions:
 *
 * The device will automatically power up and begin logging a new run whenever
 * power is applied through USB. It will automatically and safely end the
 * current run and enter sleep mode when power is removed.
 *
 * To enter sleep mode (and thus end logging for the current run) at any time,
 * press the SLEEP button. To turn the device on again, press the RESET button.
 *
 * To enter offload mode (which connects to Wi-Fi and uploads available run
 * data, when there is no USB power), press the RESET button.
 */

#include <Arduino.h>
#include <ESP32Time.h>
#include <FS.h>
#include <FastLED.h>
#include <SD.h>
#include <SPI.h>
#include <TinyGPS++.h>
#include <WiFiManager.h>
#include <WiFiMulti.h>
#include <Wire.h>
#include <dlflib/dlf_logger.h>

#include <atomic>

#include "BackendEndpoints.h"
#include "DeviceAuth.h"
#include "EzLog.h"
#include "WifiStore.h"
#include "certs/certs.h"
#include "device_health/device_health.h"
#include "memory_monitor/memory_monitor.h"
#include "ota_updater/ota_background_updater.h"
#include "ota_updater/ota_updater.h"

// Configuration
const unsigned long SERIAL_BAUD_RATE{115200};
// Every X seconds, start a new run. Negative or zero means do not cut a run
// (except when going to sleep).
const int LOGGER_RUN_INTERVAL_S{0};  // <= 0 means disabled
const dlf::components::UploaderComponent::RetentionMode LOGGER_RETENTION_MODE{
    dlf::components::UploaderComponent::RetentionMode::DELETE};
const int LOGGER_PARTIAL_RUN_UPLOAD_INTERVAL_SECS{60};  // <= 0 means disabled
const int WIFI_RECONFIG_BUTTON_HOLD_TIME_MS{3000};
const bool ENABLE_OTA_UPDATE{true};
// Max time to wait in offload mode for a background OTA download to finish
// before sleeping
const int OTA_OFFLOAD_WAIT_SECS{60};
// OTA and heartbeats are deferred until the intial logger upload sync finishes,
// as only one TLS session is active at a time. This is the max time to defer
// OTA and heartbeats.
const uint32_t TLS_DEFERRAL_MAX_WAIT_SECS{5 * 60};
const bool ENABLE_CHUNKED_UPLOAD{true};
const bool ENABLE_WIFI_RECONNECT{true};
const uint32_t WIFI_BACKOFF_SECS[]{60, 120, 300};
const size_t WIFI_BACKOFF_STEPS{sizeof(WIFI_BACKOFF_SECS) /
                                sizeof(WIFI_BACKOFF_SECS[0])};
const uint32_t WIFI_BOOT_CONNECT_TIMEOUT_MS{15000};
const uint32_t WIFI_RETRY_CONNECT_TIMEOUT_MS{8000};
const uint32_t WIFI_RECONNECT_WAIT_MS{4000};
const int HEARTBEAT_INTERVAL_SECS{300};  // <= 0 means disabled

// Testing overrides
const bool WAIT_FOR_VALID_TIME{true};
const bool USE_LEGACY_GPIO_CONFIG{false};
const bool USB_POWER_OVERRIDE{false};
const bool USB_POWER_OVERRIDE_VALUE{false};
const int GPS_PRINT_INTERVAL_SECS{0};         // <= 0 means disabled
const int PRINT_HEAP_USAGE_INTERVAL_SECS{0};  // <= 0 means disabled

// Input pin definitions
// Note: GPIO13 is also shared with the built-in LED (not the NeoPixel LED). The
// built-in LED is used as a USB power indicator.
const gpio_num_t PIN_USB_POWER{GPIO_NUM_13};
const gpio_num_t PIN_SLEEP_BUTTON{GPIO_NUM_35};
// SD (SPI)
const gpio_num_t PIN_SD_SCK{USE_LEGACY_GPIO_CONFIG ? GPIO_NUM_8 : GPIO_NUM_19};
const gpio_num_t PIN_SD_MOSI{USE_LEGACY_GPIO_CONFIG ? GPIO_NUM_33
                                                    : GPIO_NUM_21};
const gpio_num_t PIN_SD_MISO{USE_LEGACY_GPIO_CONFIG ? GPIO_NUM_32
                                                    : GPIO_NUM_22};
const gpio_num_t PIN_SD_CS{GPIO_NUM_14};

// SD
const uint8_t SD_MAX_OPEN_FILES{8};

// GPS
const int I2C_ADDR_GPS{0x10};
const gpio_num_t PIN_GPS_WAKE{GPIO_NUM_32};

// NeoPixel LED
#define LED_PIN PIN_NEOPIXEL
#define LED_TYPE WS2812
#define LED_COLOR_ORDER GRB
const int NUM_LEDS{1};
const uint8_t LED_BRIGHTNESS{10};

// Security and Provisioning
char deviceUid[13]{0};     // Populated at boot
char deviceSecret[65]{0};  // Populated from NVS at boot

// Backend endpoints, composed at boot from the environment this device was
// provisioned onto. See provisionDevice().
backend_env::BackendEndpoints endpoints;

// State Machine States
enum class SystemState {
  INIT,
  WAIT_SD,
  WAIT_WIFI,
  OTA_UPDATE,
  WAIT_GPS,
  WAIT_TIME,
  RUNNING,
  OFFLOAD,
  ERROR,
  SLEEP
};

// Error Types for LED Patterns
enum class ErrorType {
  NONE,
  SD_INIT_FAILED,
  GPS_NOT_RESPONDING,
  WIFI_CONFIG_FAILED,
  LOGGER_INIT_FAILED
};

CRGB leds[NUM_LEDS];
TinyGPSPlus gps;
ESP32Time rtc;
WiFiManager wifiManager;
WiFiMulti wifiMulti;
wifi_store::WifiStore wifiStore;
dlf::DLFLogger logger{SD};
std::atomic<bool> loggerInitialized{false};
// Runtime state
TaskHandle_t gpsTaskHandle{NULL};
dlf::run_handle_t runHandle{0};
bool offloadMode{false};
bool gpsEnabled{false};
unsigned long lastLoggerStartRunMillis{0};
unsigned long lastLedToggleMillis{0};
unsigned long lastGpsPrintMillis{0};
unsigned long lastWifiPollMillis{0};
size_t wifiBackoffStep{0};
bool ledToggleState{false};
// Created on first use and lives for the rest of the session
ota::OtaBackgroundUpdater* otaBackgroundUpdater{nullptr};
// State machine
SystemState currentState{SystemState::INIT};
ErrorType currentError{ErrorType::NONE};
SemaphoreHandle_t stateMutex;

// GPS data structure with mutex protection
struct GpsData {
  double lat;
  double lng;
  double alt;
  uint32_t satellites;
};
GpsData gpsData{0.0, 0.0, 0.0, 0};
SemaphoreHandle_t gpsDataMutex;

// WiFi RSSI data
volatile int wifiRssi{0};  // no mutex needed since on ESP32, 32-bit aligned
                           // reads/writes are atomic at the hardware level

// Function forward declarations
void initializeLed();
void updateLedPattern();
void provisionDevice();
void transitionToState(SystemState newState);
void handleInitState();
void handleWaitSdState();
void handleWaitWifiState();
void handleOtaUpdate();
ota::OtaUpdater::Config buildOtaConfig();
void startBackgroundOta();
bool initialLoggerSyncDone();
void waitForBackgroundOta(uint32_t timeoutMs);
device_health::Config buildHeartbeatConfig();
void handleWaitGpsState();
void handleWaitTimeState();
void handleRunningState();
void handleOffloadState();
void handleErrorState();
void handleSleepState();
bool hasUsbPower();
void enableGps();
void disableGps();
void initializeDLFLogger();
void startLoggerRun();
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info);
void pollWiFiConnection(bool force = false);
void gpsTask(void* args);
void sleepMonitorTask(void* args);
void sleepCleanup();

void setup() {
  Serial.begin(SERIAL_BAUD_RATE);

  // Initialize LED first for status indication
  initializeLed();

  // Delay here to give dev some time to connect to Serial Monitor
  vTaskDelay(pdMS_TO_TICKS(3000));

  // Initialize EzLog
  ezlog::addSerial();
  ezlog::addLittleFS();

  EZLOG_INFO("****System Boot****");
  EZLOG_INFO("Firmware: version=%s build=%d device=%s channel=%s git=%s",
             FW_VERSION, FW_BUILD_NUMBER, DEVICE_TYPE, OTA_CHANNEL,
             FW_GIT_HASH);

  provisionDevice();

  if (HEARTBEAT_INTERVAL_SECS > 0) {
    device_health::begin(buildHeartbeatConfig());
  }

  // Create mutex for GPS data protection
  gpsDataMutex = xSemaphoreCreateMutex();
  if (gpsDataMutex == nullptr) {
    currentError = ErrorType::LOGGER_INIT_FAILED;
    transitionToState(SystemState::ERROR);
    return;
  }

  // Create mutex for state machine protection
  stateMutex = xSemaphoreCreateMutex();
  if (stateMutex == nullptr) {
    currentError = ErrorType::LOGGER_INIT_FAILED;
    transitionToState(SystemState::ERROR);
    return;
  }

  // Configure pins
  // Read to indicate whether USB power is present
  pinMode(PIN_USB_POWER, INPUT_PULLDOWN);
  // Read to indicate whether sleep button is pressed
  pinMode(PIN_SLEEP_BUTTON, INPUT_PULLUP);
  // Write to wake GPS from standby mode
  pinMode(PIN_GPS_WAKE, OUTPUT);

  // Start sleep monitor task to trigger sleep mode when USB power is
  // disconnected, or sleep button is pressed
  xTaskCreate(sleepMonitorTask, "sleep_monitor", 4096, NULL, 5, NULL);

  // If the device was turned on with USB power, enter standard mode.
  // Otherwise, enter offload mode.
  offloadMode = !hasUsbPower();

  // Start state machine
  transitionToState(SystemState::INIT);
}

void loop() {
  const unsigned long now{millis()};

  // Print heap usage if needed
  if (PRINT_HEAP_USAGE_INTERVAL_SECS > 0) {
    static unsigned long lastHeapLoggedMillis{0};
    if (now - lastHeapLoggedMillis >= PRINT_HEAP_USAGE_INTERVAL_SECS * 1000) {
      lastHeapLoggedMillis = now;
      memory_monitor::logHeap("mem");
    }
  }

  // Update WiFi RSSI data
  static unsigned long lastWifiRssiMillis{0};
  if (now - lastWifiRssiMillis >= 5000) {
    lastWifiRssiMillis = now;
    wifiRssi = WiFi.RSSI();
  }

  // Update LED pattern based on current state
  updateLedPattern();

  // State machine logic
  SystemState state;
  if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
    state = currentState;
    xSemaphoreGive(stateMutex);
  } else {
    return;
  }

  switch (state) {
    case SystemState::INIT:
      handleInitState();
      break;
    case SystemState::WAIT_SD:
      handleWaitSdState();
      break;
    case SystemState::WAIT_WIFI:
      handleWaitWifiState();
      break;
    case SystemState::OTA_UPDATE:
      handleOtaUpdate();
      break;
    case SystemState::WAIT_GPS:
      handleWaitGpsState();
      break;
    case SystemState::WAIT_TIME:
      handleWaitTimeState();
      break;
    case SystemState::RUNNING:
      handleRunningState();
      break;
    case SystemState::OFFLOAD:
      handleOffloadState();
      break;
    case SystemState::ERROR:
      handleErrorState();
      break;
    case SystemState::SLEEP:
      handleSleepState();
      break;
  }

  vTaskDelay(pdMS_TO_TICKS(10));
}

void initializeLed() {
  FastLED.addLeds<LED_TYPE, LED_PIN, LED_COLOR_ORDER>(leds, NUM_LEDS);
  FastLED.setBrightness(LED_BRIGHTNESS);
  FastLED.showColor(CRGB::White);
}

void updateLedPattern() {
  unsigned long currentMillis = millis();

  SystemState state;
  if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
    state = currentState;
    xSemaphoreGive(stateMutex);
  } else {
    return;
  }

  switch (state) {
    case SystemState::INIT:
      FastLED.showColor(CRGB::White);
      break;

    case SystemState::WAIT_SD:
    case SystemState::WAIT_WIFI:
    case SystemState::WAIT_GPS:
    case SystemState::WAIT_TIME:
      // Yellow blinking for waiting states
      if (currentMillis - lastLedToggleMillis > 500) {
        lastLedToggleMillis = currentMillis;
        ledToggleState = !ledToggleState;
        FastLED.showColor(ledToggleState ? CRGB::Yellow : CRGB::Black);
      }
      break;

    case SystemState::OTA_UPDATE:
      FastLED.showColor(CRGB::Orange);
      break;

    case SystemState::RUNNING:
      FastLED.showColor(CRGB::Green);
      break;

    case SystemState::OFFLOAD:
      FastLED.showColor(CRGB::Blue);
      break;

    case SystemState::ERROR:
      // Different blink patterns for different errors
      uint32_t blinkInterval;
      switch (currentError) {
        case ErrorType::SD_INIT_FAILED:
          blinkInterval = 200;  // Fast blink
          break;
        case ErrorType::GPS_NOT_RESPONDING:
          blinkInterval = 400;  // Medium blink
          break;
        case ErrorType::WIFI_CONFIG_FAILED:
          blinkInterval = 800;  // Very slow blink
          break;
        default:
          blinkInterval = 1000;  // Default slow blink
          break;
      }

      if (currentMillis - lastLedToggleMillis > blinkInterval) {
        lastLedToggleMillis = currentMillis;
        ledToggleState = !ledToggleState;
        FastLED.showColor(ledToggleState ? CRGB::Red : CRGB::Black);
      }
      break;

    case SystemState::SLEEP:
      FastLED.showColor(CRGB::Black);
      break;
  }
}

void provisionDevice() {
  // Set device UID
  uint64_t raw = ESP.getEfuseMac();
  snprintf(deviceUid, sizeof(deviceUid), "%012llX", (unsigned long long)raw);

  // Load device secret
  device_auth::DeviceAuth auth(deviceUid);
  auth.loadSecretOrProvision(deviceSecret, sizeof(deviceSecret), true);

  // Pick the backend this device talks to. A device stays on the environment
  // it was provisioned onto until it is reprovisioned.
  char deviceEnv[backend_env::ENV_BUF_LEN]{0};
  if (!auth.loadEnv(deviceEnv, sizeof(deviceEnv))) {
    EZLOG_WARN("No known env stored, defaulting to %s", deviceEnv);
  }
  endpoints.resolve(deviceEnv);

  EZLOG_INFO("Device provisioning verified. Env: %s (%s)", endpoints.env(),
             endpoints.baseUrl());
}

void transitionToState(SystemState newState) {
  if (xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE) {
    EZLOG_DEBUG("State transition: %d -> %d", (int)currentState, (int)newState);
    currentState = newState;
    xSemaphoreGive(stateMutex);
  }

  // Reset LED toggle state on transition
  ledToggleState = false;
  lastLedToggleMillis = millis();
}

void handleInitState() { transitionToState(SystemState::WAIT_SD); }

void handleWaitSdState() {
  EZLOG_INFO("Initializing SD...");
  SPI.setFrequency(1000000);
  SPI.setDataMode(SPI_MODE0);
  SPI.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);

  if (SD.begin(PIN_SD_CS, SPI, 4000000, "/sd", SD_MAX_OPEN_FILES)) {
    EZLOG_INFO("SD card connected");
    transitionToState(SystemState::WAIT_WIFI);
    return;
  }

  // SD card not yet connected. Try again after some delay
  vTaskDelay(pdMS_TO_TICKS(100));
}

// WiFiMulti holds its AP list in RAM only; we persist with WifiStore and
// repopulate on every boot.
void loadKnownNetworks() {
  for (size_t i = 0; i < wifiStore.count(); i++) {
    const wifi_store::Cred* cred{wifiStore.at(i)};
    if (cred == nullptr) {
      EZLOG_ERROR("Stored network %u missing; skipping the rest", (unsigned)i);
      break;
    }
    wifiMulti.addAP(cred->ssid, cred->password[0] ? cred->password : nullptr);
    EZLOG_INFO("Known network: %s", cred->ssid);
  }
}

// Reconnects to the strongest stored network in range. Pass force to attempt
// immediately regardless of the current backoff.
void pollWiFiConnection(bool force) {
  if (WiFi.status() == WL_CONNECTED) {
    wifiBackoffStep = 0;
    return;
  }

  const unsigned long now{millis()};
  if (!force &&
      now - lastWifiPollMillis < WIFI_BACKOFF_SECS[wifiBackoffStep] * 1000) {
    return;
  }
  lastWifiPollMillis = now;

  if (wifiBackoffStep == 0) {
    WiFi.reconnect();
    const unsigned long start{millis()};
    while (millis() - start < WIFI_RECONNECT_WAIT_MS) {
      if (WiFi.status() == WL_CONNECTED) {
        return;
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }

  EZLOG_INFO("[pollWiFiConnection] Scanning for known networks...");
  if (wifiMulti.run(WIFI_RETRY_CONNECT_TIMEOUT_MS) == WL_CONNECTED) {
    wifiBackoffStep = 0;
    return;
  }

  if (wifiBackoffStep + 1 < WIFI_BACKOFF_STEPS) {
    wifiBackoffStep++;
  }
  EZLOG_INFO("[pollWiFiConnection] No known network in range; retrying in %us",
             WIFI_BACKOFF_SECS[wifiBackoffStep]);
}

void handleWaitWifiState() {
  EZLOG_INFO("Initializing WiFi...");

  // Set WiFi mode and register event handler
  WiFi.mode(WIFI_STA);
  // Turn off modem sleep as it significantly throttles connection
  WiFi.setSleep(false);
  WiFi.onEvent(onWiFiEvent);
  WiFi.setAutoReconnect(false);  // we'll handle reconnection ourselves

  if (!wifiStore.load() && wifiStore.importLegacyCredential()) {
    EZLOG_INFO("Connecting to saved WiFi: %s", wifiStore.at(0)->ssid);
  }

  if (wifiStore.empty()) {
    EZLOG_INFO("No saved WiFi credentials found. Starting WiFi Manager...");
    wifi_store::attachPortalFields(wifiManager);
    wifiManager.autoConnect();
    EZLOG_INFO("Saved %u network(s) from config portal",
               (unsigned)wifi_store::savePortalFields(wifiManager, wifiStore));
  }

  loadKnownNetworks();

  if (WiFi.status() != WL_CONNECTED && !wifiStore.empty()) {
    EZLOG_INFO("Connecting to the strongest known network...");
    wifiMulti.run(WIFI_BOOT_CONNECT_TIMEOUT_MS);
  }

  if (WiFi.status() == WL_CONNECTED) {
    EZLOG_INFO("WiFi connected successfully: %s", WiFi.SSID().c_str());
  } else {
    EZLOG_INFO("WiFi not connected; continuing without network.");
  }

  if (offloadMode) {
    transitionToState(SystemState::OFFLOAD);
  } else {
    transitionToState(SystemState::OTA_UPDATE);
  }
}

// Logged so a device that keeps dropping its connection can be diagnosed from
// logs. Reconnection itself is handled by pollWiFiConnection().
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      EZLOG_INFO("[WiFi] Connected to %s (%d dBm)", WiFi.SSID().c_str(),
                 WiFi.RSSI());
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      EZLOG_INFO("[WiFi] Disconnected");
      break;
    default:
      break;
  }
}

void handleOtaUpdate() {
  if (!ENABLE_OTA_UPDATE) {
    transitionToState(SystemState::WAIT_GPS);
    return;
  }

  // Download in the background whenever WiFi is available (and installs on the
  // next boot).
  startBackgroundOta();

  transitionToState(SystemState::WAIT_GPS);
}

ota::OtaUpdater::Config buildOtaConfig() {
  ota::OtaUpdater::Config otaConfig{};
  snprintf(otaConfig.manifestEndpoint, sizeof(otaConfig.manifestEndpoint), "%s",
           endpoints.otaManifestEndpointFmt());
  snprintf(otaConfig.firmwareEndpoint, sizeof(otaConfig.firmwareEndpoint), "%s",
           endpoints.otaFirmwareEndpointFmt());
  snprintf(otaConfig.deviceType, sizeof(otaConfig.deviceType), "%s",
           DEVICE_TYPE);
  otaConfig.currentBuildNumber = FW_BUILD_NUMBER;
  snprintf(otaConfig.deviceId, sizeof(otaConfig.deviceId), "%s", deviceUid);
  snprintf(otaConfig.deviceSecret, sizeof(otaConfig.deviceSecret), "%s",
           deviceSecret);
  otaConfig.caCert = vercel_root_ca_pem_start;
  otaConfig.redirectCaCert = s3_root_ca_pem_start;
  return otaConfig;
}

bool initialLoggerSyncDone() {
  return (loggerInitialized && logger.isInitialSyncComplete()) ||
         millis() > TLS_DEFERRAL_MAX_WAIT_SECS * 1000;
}

void startBackgroundOta() {
  if (!ENABLE_OTA_UPDATE || otaBackgroundUpdater) {
    return;
  }

  ota::OtaBackgroundUpdater::Options options;
  options.readyToStart = initialLoggerSyncDone;
  options.onResult = [](const ota::OtaUpdater::UpdateResult& res) {
    if (res.ok && res.updateApplied) {
      EZLOG_INFO("[OTA] Build %d staged and will be installed on next boot.",
                 res.newBuildNumber);
    } else if (res.ok) {
      EZLOG_INFO("[OTA] Background checked: %s", res.message);
    } else {
      EZLOG_ERROR("[OTA] Background update failed: %s", res.message);
    }
  };
  otaBackgroundUpdater =
      new ota::OtaBackgroundUpdater(buildOtaConfig(), options);
  EZLOG_INFO("[OTA] Starting background updater");
  if (!otaBackgroundUpdater->begin()) {
    EZLOG_ERROR("[OTA] Failed to start background updater");
  }
}

// Gives an in-flight or pending background OTA download a chance to finish
// (e.g. before going to sleep).
void waitForBackgroundOta(uint32_t timeoutMs) {
  if (!otaBackgroundUpdater) {
    return;
  }

  const unsigned long start{millis()};
  while (millis() - start < timeoutMs) {
    const bool pendingFirstAttempt{WiFi.status() == WL_CONNECTED &&
                                   !otaBackgroundUpdater->hasAttempted()};
    if (otaBackgroundUpdater->isUpdateStaged() ||
        (!otaBackgroundUpdater->attemptInProgress() && !pendingFirstAttempt)) {
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  EZLOG_INFO("[OTA] Timed out waiting for background update");
}

device_health::Config buildHeartbeatConfig() {
  device_health::Config config{};
  snprintf(config.endpoint, sizeof(config.endpoint), "%s",
           endpoints.heartbeatEndpoint());
  snprintf(config.deviceId, sizeof(config.deviceId), "%s", deviceUid);
  snprintf(config.deviceSecret, sizeof(config.deviceSecret), "%s",
           deviceSecret);
  config.caCert = vercel_root_ca_pem_start;
  config.firmwareBuild = FW_BUILD_NUMBER;
  snprintf(config.deviceType, sizeof(config.deviceType), "%s", DEVICE_TYPE);
  snprintf(config.otaChannel, sizeof(config.otaChannel), "%s", OTA_CHANNEL);
  // Reads currentState without taking stateMutex, since a stale value is
  // harmless here.
  config.state = [] { return static_cast<int>(currentState); };
  config.readyToSend = initialLoggerSyncDone;
  config.intervalMs = HEARTBEAT_INTERVAL_SECS * 1000;
  return config;
}

void handleWaitGpsState() {
  enableGps();

  if (gpsEnabled) {
    transitionToState(SystemState::WAIT_TIME);
    return;
  }
}

void handleWaitTimeState() {
  if (WAIT_FOR_VALID_TIME) {
    // GPS module is the source of epoch time. Ensure that the received time is
    // valid. The PA1010D returns a default/bogus time when there is no valid
    // fix.

    // Request up to 32 bytes of data (enough for a NMEA sentence) from GPS and
    // feed into TinyGPS++
    Wire.requestFrom(I2C_ADDR_GPS, 32);
    while (Wire.available()) {
      char c = Wire.read();
      gps.encode(c);
    }

    // When we receive a time update, only trust it if we also have a location
    // fix and an additional sanity check on the year
    if (gps.date.isUpdated() && gps.date.isValid() && gps.time.isUpdated() &&
        gps.time.isValid() && gps.location.age() < 2000 &&
        gps.date.year() >= 2025) {
      rtc.setTime(gps.time.second(), gps.time.minute(), gps.time.hour(),
                  gps.date.day(), gps.date.month(), gps.date.year());
      EZLOG_INFO("Valid GPS time received");
    } else {
      // If we still don't have a valid GPS time, print waiting status and try
      // again after a delay
      static unsigned long lastPrintTime = 0;
      if (millis() - lastPrintTime > 5000) {
        lastPrintTime = millis();
        EZLOG_INFO("Waiting for valid GPS time...");
      }

      vTaskDelay(pdMS_TO_TICKS(1000));
      return;
    }
  }

  xTaskCreate(gpsTask, "gps", 2560, NULL, 5, &gpsTaskHandle);
  // Initialize logger and start run
  initializeDLFLogger();
  startLoggerRun();
  transitionToState(SystemState::RUNNING);
  return;
}

void handleRunningState() {
  const unsigned long now{millis()};

  // GPS printing logic with enhanced diagnostics
  // Only print if GPS is still enabled (prevents printing during shutdown)
  if (gpsEnabled && GPS_PRINT_INTERVAL_SECS > 0 &&
      now - lastGpsPrintMillis > GPS_PRINT_INTERVAL_SECS * 1000) {
    lastGpsPrintMillis = now;

    // Try to get GPS data with mutex protection
    if (xSemaphoreTake(gpsDataMutex, portMAX_DELAY) == pdTRUE) {
      EZLOG_DEBUG("[GPS] Lat: %.6f, Lng: %.6f, Alt: %.1fm, Sats: %d",
                  gpsData.lat, gpsData.lng, gpsData.alt, gpsData.satellites);
      EZLOG_DEBUG("[DIAG] RunHandle: %d, Uptime: %lu ms", runHandle, now);
      xSemaphoreGive(gpsDataMutex);
    }
  }

  // Run interval logic - only if LOGGER_RUN_INTERVAL_S > 0
  if (runHandle && LOGGER_RUN_INTERVAL_S > 0 &&
      now - lastLoggerStartRunMillis > LOGGER_RUN_INTERVAL_S * 1000) {
    startLoggerRun();
  }

  // pollWiFiConnection() applies its own backoff between attempts.
  if (ENABLE_WIFI_RECONNECT) {
    pollWiFiConnection();
  }
}

void handleOffloadState() {
  // Check for internet connection before offloading.
  pollWiFiConnection(true);
  startBackgroundOta();

  vTaskDelay(
      pdMS_TO_TICKS(15000));  // wait for 15 seconds to allow WiFi radio to
                              // diminish power draw. Required for prevention of
                              // brownout of SD card on USB power.

  logger.waitForSyncCompletion();
  waitForBackgroundOta(OTA_OFFLOAD_WAIT_SECS * 1000);

  // Send final heartbeat
  device_health::sendHeartbeat();

  // After sync completion, either sleep or continue
  transitionToState(SystemState::SLEEP);
}

void handleErrorState() {
  static bool wasInError = false;
  static unsigned long errorStartMillis = 0;

  if (!wasInError) {
    // Just entered the ERROR state. This block should only be run once when we
    // first enter this state
    EZLOG_ERROR("System in ERROR state. Error type: %d", (int)currentError);
    errorStartMillis = millis();
    wasInError = true;
  }

  // Restart after 10 seconds
  if (millis() - errorStartMillis > 10000) {
    device_health::restart(device_health::AppResetReason::ERROR_STATE);
  }
}

void handleSleepState() {
  EZLOG_INFO("Entering deep sleep...");

  // Stop all tasks
  disableGps();

  // Turn off LED
  FastLED.showColor(CRGB::Black);

  // Configure wake on USB power only if unconnected, else wake on reset
  if (!hasUsbPower()) {
    esp_sleep_enable_ext0_wakeup(PIN_USB_POWER, 1);
  } else {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  }

  // Enter deep sleep
  esp_deep_sleep_start();
}

void initializeDLFLogger() {
  EZLOG_INFO("Initializing DLF logger...");

  auto satellitesLogInterval{std::chrono::seconds(5)};
  POLL(logger, gpsData.satellites, satellitesLogInterval, gpsDataMutex);

  auto gpsDataLogInterval{std::chrono::seconds(1)};
  POLL(logger, gpsData.lat, gpsDataLogInterval, gpsDataMutex);
  POLL(logger, gpsData.lng, gpsDataLogInterval, gpsDataMutex);
  POLL(logger, gpsData.alt, gpsDataLogInterval, gpsDataMutex);

  auto wifiRssiLogInterval{std::chrono::seconds(5)};
  // Note: we don't use the POLL macro here since we want make sure the stream
  // id is "wifiRssi" and not "const_cast<int&>(wifiRssi)"
  logger.poll(const_cast<int&>(wifiRssi), "wifiRssi", wifiRssiLogInterval);

  dlf::components::UploaderComponent::Options options;
  options.retentionMode = LOGGER_RETENTION_MODE;
  options.secret = deviceSecret;
  options.caCert = vercel_root_ca_pem_start;
  options.enableChunkedUpload = ENABLE_CHUNKED_UPLOAD;
  options.partialRunUploadIntervalSecs =
      LOGGER_PARTIAL_RUN_UPLOAD_INTERVAL_SECS;
  logger.syncTo(endpoints.uploadEndpointFmt(), deviceUid, options).begin();
  loggerInitialized = true;

  EZLOG_INFO("DLF logger initialized");
}

void startLoggerRun() {
  // Stop existing run (if any) and start a new run
  if (runHandle) {
    logger.stopRun(runHandle);
  }
  double m = 0;
  runHandle = logger.startRun(Encodable(m, "double"));
  lastLoggerStartRunMillis = millis();

  // The SD flushing and WiFi reconnect attempts can end up permanently
  // phase-locked - each WiFi reconnect attempt draws a power spike that can
  // brown out the SD card. In order to avoid that, stagger the WiFi reconnect
  // poll to half a cycle away.
  lastWifiPollMillis = millis() - WIFI_BACKOFF_SECS[wifiBackoffStep] * 1000 / 2;
}

void enableGps() {
  if (gpsEnabled) {
    return;
  }

  EZLOG_INFO("Initializing GPS...");

  // Initialize I2C
  Wire.begin();

  // Activate wake pin to get the GPS module back to full power mode
  digitalWrite(PIN_GPS_WAKE, HIGH);

  // Wait until GPS starts sending NMEA data
  bool gpsResponding{false};
  while (!gpsResponding) {
    Wire.requestFrom(I2C_ADDR_GPS, 32);
    while (Wire.available()) {
      char c = Wire.read();
      gps.encode(c);
      gpsResponding = true;
    }

    if (gpsResponding) {
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }

  digitalWrite(PIN_GPS_WAKE, LOW);
  gpsEnabled = true;
  EZLOG_INFO("GPS enabled");
}

void disableGps() {
  if (!gpsEnabled) {
    return;
  }

  EZLOG_INFO("Disabling GPS...");

  // Delete GPS task if it exists
  if (gpsTaskHandle != nullptr) {
    EZLOG_INFO("Deleting GPS task...");
    vTaskDelete(gpsTaskHandle);
    gpsTaskHandle = nullptr;
  }

  // Put GPS in Backup Mode
  if (!USE_LEGACY_GPIO_CONFIG) {
    Wire.beginTransmission(I2C_ADDR_GPS);
    Wire.write("$PMTK225,4*2F\r\n");
    Wire.endTransmission();
  }

  // Close I2C
  Wire.end();

  gpsEnabled = false;
  EZLOG_INFO("GPS disabled");
}

bool hasUsbPower() {
  if (USB_POWER_OVERRIDE) {
    return USB_POWER_OVERRIDE_VALUE;
  }

  return digitalRead(PIN_USB_POWER);
}

/**
 * Polls GPS data from I2C.
 */
void gpsTask(void* args) {
  while (true) {
    // Request up to 32 bytes of data (enough for a NMEA sentence) from GPS and
    // feed into TinyGPS++
    Wire.requestFrom(I2C_ADDR_GPS, 32);
    while (Wire.available()) {
      char c = Wire.read();
      gps.encode(c);
    }

    if (xSemaphoreTake(gpsDataMutex, portMAX_DELAY) == pdTRUE) {
      if (gps.satellites.isUpdated() && gps.satellites.isValid()) {
        gpsData.satellites = gps.satellites.value();
      }

      if (gps.location.isUpdated() && gps.location.isValid()) {
        gpsData.lat = gps.location.lat();
        gpsData.lng = gps.location.lng();
        gpsData.alt = gps.altitude.meters();
      }

      xSemaphoreGive(gpsDataMutex);
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

/**
 * Monitors for deep sleep conditions. When conditions are met, transitions to
 * OFFLOAD then SLEEP state.
 *
 * Continuously checks for deep sleep conditions. After the sleep button is
 * pressed, if released before the long press duration, consider that a short
 * press. Otherwise, if the sleep button is held down for longer than the long
 * press threshold, consider that a long press.
 * - Short press: go to offload then sleep
 * - Long press: reset WiFi credentials and reboot
 * In addition, if external power is disconnected for more than 2 seconds, go
 * to offload then sleep.
 */
void sleepMonitorTask(void* args) {
  // Avoid going to sleep too soon after device has booted
  vTaskDelay(pdMS_TO_TICKS(5000));

  unsigned long externalPowerLostMs{0};

  // TODO: This task should only call transitionToState; the main loop should
  // handle any additional logic (like sleepCleanup). This will prevent any
  // potential concurrency issues.
  while (true) {
    if (!digitalRead(PIN_SLEEP_BUTTON)) {  // sleep button pressed
      unsigned long pressStart{millis()};
      while (!digitalRead(PIN_SLEEP_BUTTON)) {
        if (millis() - pressStart >= WIFI_RECONFIG_BUTTON_HOLD_TIME_MS) {
          EZLOG_INFO("Sleep button long pressed");

          sleepCleanup();
          vTaskDelay(pdMS_TO_TICKS(100));
          logger.waitForSyncCompletion();
          EZLOG_INFO("Resetting WiFiManager...");
          wifiManager.resetSettings();  // uses vTaskDelay internally
          wifiStore.clear();
          EZLOG_INFO("Rebooting device...");
          device_health::restart(
              device_health::AppResetReason::WIFI_RESET_BUTTON);
          break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
      }

      if (millis() - pressStart < WIFI_RECONFIG_BUTTON_HOLD_TIME_MS) {
        EZLOG_INFO("Sleep button short pressed");
        sleepCleanup();
        transitionToState(SystemState::OFFLOAD);
        break;
      }
    }

    // If device was not booted in offload mode, check for external power
    if (!offloadMode) {
      unsigned long nowMs{millis()};
      if (!hasUsbPower()) {
        // External power disconnected. If still no external power after 2s, go
        // to OFFLOAD
        if (externalPowerLostMs == 0) {
          externalPowerLostMs = nowMs;
        } else if (nowMs - externalPowerLostMs >= 2000) {
          sleepCleanup();
          transitionToState(SystemState::OFFLOAD);
          break;
        }
      } else {
        // External power restored
        externalPowerLostMs = 0;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(20));
  }

  // Task will be deleted when system enters sleep
  vTaskDelete(NULL);
}

void sleepCleanup() {
  disableGps();
  vTaskDelay(pdMS_TO_TICKS(100));
  if (runHandle) {
    logger.stopRun(runHandle);
    runHandle = 0;
  }
}
