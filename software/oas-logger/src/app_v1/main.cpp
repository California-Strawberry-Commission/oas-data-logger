#include <Arduino.h>
#include <ESP32Time.h>
#include <SD_MMC.h>
#include <SparkFun_u-blox_GNSS_v3.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiMulti.h>
#include <dlflib/dlf_logger.h>
#include <driver/sdmmc_host.h>
#include <esp_log.h>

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

// Rev 2 passive common - anode RGB LED
const gpio_num_t PIN_LED_R{GPIO_NUM_40};
const gpio_num_t PIN_LED_G{GPIO_NUM_38};
const gpio_num_t PIN_LED_B{GPIO_NUM_39};

constexpr int LEDC_CH_R{0};
constexpr int LEDC_CH_G{1};
constexpr int LEDC_CH_B{2};
constexpr int LEDC_FREQ{5000};
constexpr int LEDC_RES{8};
constexpr uint8_t LED_MAX_DUTY{20};

struct LedColor {
  uint8_t r;
  uint8_t g;
  uint8_t b;
};

constexpr LedColor LED_OFF{0, 0, 0};
constexpr LedColor LED_WHITE{255, 255, 255};
constexpr LedColor LED_RED{255, 0, 0};
constexpr LedColor LED_GREEN{0, 255, 0};
constexpr LedColor LED_BLUE{0, 0, 255};
constexpr LedColor LED_YELLOW{255, 255, 0};
constexpr LedColor LED_ORANGE{255, 80, 0};

static bool ledcAttached{false};

static void ledcAttachAll() {
  if (ledcAttached) return;

  ledcSetup(LEDC_CH_R, LEDC_FREQ, LEDC_RES);
  ledcSetup(LEDC_CH_G, LEDC_FREQ, LEDC_RES);
  ledcSetup(LEDC_CH_B, LEDC_FREQ, LEDC_RES);

  ledcAttachPin(PIN_LED_R, LEDC_CH_R);
  ledcAttachPin(PIN_LED_G, LEDC_CH_G);
  ledcAttachPin(PIN_LED_B, LEDC_CH_B);

  ledcAttached = true;
}

static void ledcDetachAll() {
  if (!ledcAttached) return;

  ledcDetachPin(PIN_LED_R);
  ledcDetachPin(PIN_LED_G);
  ledcDetachPin(PIN_LED_B);

  ledcAttached = false;
}

static void setLedColor(LedColor color) {
  static LedColor lastColor = {0, 0, 0};

  if (color.r == lastColor.r && color.g == lastColor.g &&
      color.b == lastColor.b) {
    return;
  }
  lastColor = color;

  if (color.r == 0 && color.g == 0 && color.b == 0) {
    ledcDetachAll();

    pinMode(PIN_LED_R, OUTPUT);
    pinMode(PIN_LED_G, OUTPUT);
    pinMode(PIN_LED_B, OUTPUT);

    digitalWrite(PIN_LED_R, HIGH);
    digitalWrite(PIN_LED_G, HIGH);
    digitalWrite(PIN_LED_B, HIGH);

    return;
  }

  ledcAttachAll();

  const uint16_t r = static_cast<uint16_t>(color.r) * LED_MAX_DUTY / 255;
  const uint16_t g = static_cast<uint16_t>(color.g) * LED_MAX_DUTY / 255;
  const uint16_t b = static_cast<uint16_t>(color.b) * LED_MAX_DUTY / 255;

  // 8-bit common anode LED, 256 = 0 in 8 bit which is off, 255 is full
  // brightness.
  ledcWrite(LEDC_CH_R, 256 - r);
  ledcWrite(LEDC_CH_G, 256 - g);
  ledcWrite(LEDC_CH_B, 256 - b);
}

// Configuration
const int SERIAL_BAUD_RATE{115200};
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
const bool USB_POWER_OVERRIDE{true};
const bool USB_POWER_OVERRIDE_VALUE{true};
const int GPS_PRINT_INTERVAL_SECS{0};         // <= 0 means disabled
const int PRINT_HEAP_USAGE_INTERVAL_SECS{0};  // <= 0 means disabled

// Pin Definitions
const gpio_num_t PIN_USB_POWER{GPIO_NUM_34};
const gpio_num_t PIN_SLEEP_BUTTON{GPIO_NUM_0};
const gpio_num_t PIN_SD_CLK{GPIO_NUM_4};  // Clock
const gpio_num_t PIN_SD_CMD{GPIO_NUM_5};  // Command
const gpio_num_t PIN_SD_D0{GPIO_NUM_2};   // Data 0
const gpio_num_t PIN_SD_D1{GPIO_NUM_1};   // Data 1 (for 4-bit mode)
const gpio_num_t PIN_SD_D2{GPIO_NUM_7};   // Data 2 (for 4-bit mode)
const gpio_num_t PIN_SD_D3{GPIO_NUM_6};   // Data 3 (for 4-bit mode)

// SD Configuration
constexpr uint8_t SD_MAX_OPEN_FILES{8};

// GPS Power and Control Pins (TESTED AND WORKING)
const gpio_num_t PIN_GPS_ENABLE{
    GPIO_NUM_18};  // Power enable for GPS module (same as SD card enable)

// GPS UART Pins (TESTED AND WORKING - RX/TX swapped from schematic)
const gpio_num_t PIN_GPS_TX{GPIO_NUM_42};  // ESP TX -> GPS RX (swapped)
const gpio_num_t PIN_GPS_RX{GPIO_NUM_41};  // ESP RX <- GPS TX (swapped)

// GPS Configuration
const uint32_t GPS_UPDATE_RATE_MS{100};  // 10Hz update rate
#define GPS_SERIAL Serial1               // GPS Serial port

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

// Global Objects
SFE_UBLOX_GNSS_SERIAL myGNSS;  // u-blox GNSS object
ESP32Time rtc;
WiFiManager wifiManager;
WiFiMulti wifiMulti;
wifi_store::WifiStore wifiStore;
dlf::DLFLogger logger{SD_MMC};
std::atomic<bool> loggerInitialized{false};
TaskHandle_t xGPS_Handle{nullptr};

// State Machine Variables
SystemState currentState = SystemState::INIT;
SemaphoreHandle_t stateMutex;
ErrorType currentError = ErrorType::NONE;
bool offloadMode = false;
bool gpsEnabled = false;
dlf::run_handle_t runHandle{0};

// GPS Time tracking (separate from position data)
bool gpsTimeValid = false;
time_t gpsEpoch = 0;
uint8_t gpsFixType = 0;

// Timing Variables
unsigned long lastLoggerStartRunMillis{0};
unsigned long lastLedToggleMillis{0};
unsigned long lastGpsPrintMillis{0};
bool ledToggleState = false;
unsigned long lastWifiPollMillis{0};
size_t wifiBackoffStep{0};

// Created on first use and lives for the rest of the session
ota::OtaBackgroundUpdater* otaBackgroundUpdater{nullptr};

// GPS data structure with mutex protection
struct GpsData {
  double lat;
  double lng;
  double alt;
  uint32_t satellites;
};
GpsData gpsData{0.0, 0.0, 0.0, 0};
SemaphoreHandle_t gpsDataMutex;

// Wifi RSSI data
volatile int wifiRssi{0};  // no mutex needed since on ESP32, 32-bit aligned
                           // reads/writes are atomic at the hardware level

// Function Prototypes
void initializeLed();
void provisionDevice();
void updateLedPattern();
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
void gpsTask(void* args);
void sleepMonitorTask(void* args);
void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info);
void pollWiFiConnection(bool force = false);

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
  pinMode(PIN_USB_POWER, INPUT_PULLDOWN);
  pinMode(PIN_SLEEP_BUTTON, INPUT_PULLUP);
  pinMode(PIN_GPS_ENABLE, OUTPUT);
  digitalWrite(PIN_GPS_ENABLE,
               HIGH);  // Enable power for SD card (shared with GPS)

  vTaskDelay(pdMS_TO_TICKS(500));  // Give SD card time to power up

  // Start sleep monitor task
  xTaskCreate(sleepMonitorTask, "sleep_monitor", 4096, NULL, 5, NULL);

  // Determine initial mode based on USB power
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

// Logged so a device that keeps dropping its connection can be diagnosed later.
// Reconnection itself is handled by pollWiFiConnection().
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

void initializeLed() { setLedColor(LED_WHITE); }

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
      setLedColor(LED_WHITE);
      break;

    case SystemState::WAIT_SD:
    case SystemState::WAIT_WIFI:
    case SystemState::WAIT_GPS:
    case SystemState::WAIT_TIME:
      // Yellow blinking for waiting states
      if (currentMillis - lastLedToggleMillis > 500) {
        lastLedToggleMillis = currentMillis;
        ledToggleState = !ledToggleState;
        setLedColor(ledToggleState ? LED_YELLOW : LED_OFF);
      }
      break;

    case SystemState::OTA_UPDATE:
      setLedColor(LED_ORANGE);
      break;

    case SystemState::RUNNING:
      setLedColor(LED_GREEN);
      break;

    case SystemState::OFFLOAD:
      setLedColor(LED_BLUE);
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
        setLedColor(ledToggleState ? LED_RED : LED_OFF);
      }
      break;

    case SystemState::SLEEP:
      setLedColor(LED_OFF);
      break;
  }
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
  EZLOG_INFO("Initializing SDIO for SD card...");

  // Configure the pins for SDIO
  if (!SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0, PIN_SD_D1, PIN_SD_D2,
                      PIN_SD_D3)) {
    EZLOG_ERROR("Pin configuration failed!");
    currentError = ErrorType::SD_INIT_FAILED;
    transitionToState(SystemState::ERROR);
    return;
  }

  // Try 1-bit mode first (more reliable)
  EZLOG_INFO("Trying 1-bit mode...");
  if (SD_MMC.begin("/sdcard", true, false, BOARD_MAX_SDMMC_FREQ,
                   SD_MAX_OPEN_FILES)) {
    EZLOG_INFO("SD card connected via SDIO (1-bit mode)");

    // Optionally try 4-bit mode
    SD_MMC.end();
    delay(100);
    EZLOG_INFO("Now trying 4-bit mode...");
    if (SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_DEFAULT,
                     SD_MAX_OPEN_FILES)) {
      EZLOG_INFO("SD card connected via SDIO (4-bit mode)");
    } else {
      EZLOG_WARN("4-bit failed, falling back to 1-bit");
      SD_MMC.begin("/sdcard", true, false, BOARD_MAX_SDMMC_FREQ,
                   SD_MAX_OPEN_FILES);
    }
    transitionToState(SystemState::WAIT_WIFI);
  } else {
    EZLOG_ERROR("SD card initialization failed even in 1-bit mode");
    currentError = ErrorType::SD_INIT_FAILED;
    transitionToState(SystemState::ERROR);
  }
}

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

// Connect/Reconnect to the strongest stored network in range. Pass force to
// attempt immediately regardless of the current backoff.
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
  EZLOG_INFO("Initializing WiFi (STA)...");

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
  ota::OtaUpdater::Config otaConfig;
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
    // Start GPS task
    xTaskCreate(gpsTask, "gps", 2560, NULL, 5, &xGPS_Handle);
    transitionToState(SystemState::WAIT_TIME);
  }
}

void handleWaitTimeState() {
  // Read shared GPS time state (which are written to by gpsTask) under the
  // mutex into locals
  bool timeValid = false;
  time_t epoch = 0;
  if (xSemaphoreTake(gpsDataMutex, portMAX_DELAY) == pdTRUE) {
    timeValid = gpsTimeValid;
    epoch = gpsEpoch;
    xSemaphoreGive(gpsDataMutex);
  }

  if (timeValid && epoch >= 1735689600) {  // 2025-01-01 UTC
    // Set system time for TLS operations
    struct timeval tv;
    tv.tv_sec = epoch;
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);

    // Also set the RTC
    rtc.setTime(epoch);

    EZLOG_INFO("Valid GPS time received: %ld", epoch);

    // Initialize logger and start run
    initializeDLFLogger();
    startLoggerRun();
    transitionToState(SystemState::RUNNING);
  } else {
    // Print waiting status every 5 seconds
    static unsigned long lastPrintTimeMillis{0};
    const unsigned long now{millis()};
    if (now - lastPrintTimeMillis > 5000) {
      lastPrintTimeMillis = now;
      EZLOG_INFO("Waiting for valid GPS time...");
    }
  }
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
      EZLOG_DEBUG("[GPS] Lat: %.6f, Lng: %.6f, Alt: %.1fm, Sats: %d, Fix: %d",
                  gpsData.lat, gpsData.lng, gpsData.alt, gpsData.satellites,
                  gpsFixType);
      EZLOG_DEBUG("[DIAG] RunHandle: %d, Uptime: %lu ms\n", runHandle, now);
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
  setLedColor(LED_OFF);

  // Configure wake on USB power only if unconnected, else wake on reset
  if (!hasUsbPower()) {
    esp_sleep_enable_ext0_wakeup(PIN_USB_POWER, 1);
  } else {
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  }

  // Enter deep sleep
  esp_deep_sleep_start();
}

bool hasUsbPower() {
  if (USB_POWER_OVERRIDE) {
    return USB_POWER_OVERRIDE_VALUE;
  }
  return digitalRead(PIN_USB_POWER);
}

void enableGps() {
  if (gpsEnabled) {
    return;
  }

  EZLOG_INFO("Enabling GPS...");

  // Bind UART to the selected pins

  GPS_SERIAL.end();
  GPS_SERIAL.begin(38400, SERIAL_8N1, PIN_GPS_RX, PIN_GPS_TX);
  bool connected = myGNSS.begin(GPS_SERIAL);

  if (!connected) {
    GPS_SERIAL.updateBaudRate(9600);
    connected = myGNSS.begin(GPS_SERIAL);
    if (connected) {
      myGNSS.setSerialRate(38400);
      vTaskDelay(pdMS_TO_TICKS(100));
      GPS_SERIAL.updateBaudRate(38400);
    }
  }
  if (!connected) {
    EZLOG_ERROR("GPS not responding");
    currentError = ErrorType::GPS_NOT_RESPONDING;
    transitionToState(SystemState::ERROR);
    return;
  }

  myGNSS.setUART1Output(COM_TYPE_UBX);
  myGNSS.setNavigationFrequency(10);
  myGNSS.setAutoPVT(true);
  myGNSS.saveConfiguration();

  gpsEnabled = true;
  EZLOG_INFO("GPS enabled");
}

void gpsTask(void* args) {
  EZLOG_INFO("[GPS Task] Started");

  while (true) {
    // Request PVT data - returns true when new data is available
    if (myGNSS.getPVT()) {
      // Update all shared GPS globals under the mutex
      if (xSemaphoreTake(gpsDataMutex, portMAX_DELAY) == pdTRUE) {
        gpsFixType = myGNSS.getFixType();
        gpsData.satellites = myGNSS.getSIV();

        // Only update position if we have a valid fix
        if (gpsFixType >= 2 && !myGNSS.getInvalidLlh()) {
          gpsData.lat =
              myGNSS.getLatitude() / 10000000.0;  // Convert from degrees * 10^7
          gpsData.lng = myGNSS.getLongitude() /
                        10000000.0;  // Convert from degrees * 10^7
          gpsData.alt =
              myGNSS.getAltitudeMSL() / 1000.0;  // Convert from mm to meters
        }

        xSemaphoreGive(gpsDataMutex);
      }

      // Compute epoch outside the mutex as mktime() can be slow.
      // Only consider time valid if we have a fix AND valid date/time.
      if (gpsFixType >= 2 && myGNSS.getDateValid() && myGNSS.getTimeValid() &&
          myGNSS.getYear() >= 2025 && myGNSS.getMonth() >= 1 &&
          myGNSS.getMonth() <= 12 && myGNSS.getDay() >= 1 &&
          myGNSS.getDay() <= 31) {
        struct tm t = {};
        t.tm_year = myGNSS.getYear() - 1900;
        t.tm_mon = myGNSS.getMonth() - 1;
        t.tm_mday = myGNSS.getDay();
        t.tm_hour = myGNSS.getHour();
        t.tm_min = myGNSS.getMinute();
        t.tm_sec = myGNSS.getSecond();

        time_t newEpoch = mktime(&t);

        if (newEpoch >= 1735689600) {  // Additional sanity check that epoch is
                                       // after 2025-01-01 UTC
          // Update shared GPS time state under the mutex
          if (xSemaphoreTake(gpsDataMutex, portMAX_DELAY) == pdTRUE) {
            gpsEpoch = newEpoch;
            gpsTimeValid = true;
            xSemaphoreGive(gpsDataMutex);
          }
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(GPS_UPDATE_RATE_MS));
  }
}

void disableGps() {
  if (!gpsEnabled) {
    return;
  }

  EZLOG_INFO("Disabling GPS...");

  // Delete GPS task if it exists
  if (xGPS_Handle != nullptr) {
    EZLOG_INFO("[GPS] Deleting GPS task...");
    vTaskDelete(xGPS_Handle);
    xGPS_Handle = nullptr;
  }

  // Close UART
  GPS_SERIAL.end();

  gpsEnabled = false;
  EZLOG_INFO("GPS disabled");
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

void sleepCleanup() {
  disableGps();
  vTaskDelay(pdMS_TO_TICKS(100));
  if (runHandle) {
    logger.stopRun(runHandle);
    runHandle = 0;
  }
}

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
