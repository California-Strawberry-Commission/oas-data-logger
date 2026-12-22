#pragma once

#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>

#include <memory>

#include "dlflib/log.h"
#include "dlflib/util/util.h"

namespace dlf::util {

// We must be sure to end the HTTPClient to avoid memory and socket leaks.
// Instead of manually calling HTTPClient::end everywhere, use this RAII guard.
struct HTTPClientGuard {
  HTTPClient& client;
  explicit HTTPClientGuard(HTTPClient& h) : client(h) {}

  HTTPClientGuard(const HTTPClientGuard&) = delete;
  HTTPClientGuard& operator=(const HTTPClientGuard&) = delete;
  HTTPClientGuard(HTTPClientGuard&&) = delete;
  HTTPClientGuard& operator=(HTTPClientGuard&&) = delete;

  ~HTTPClientGuard() { client.end(); }
};

/**
 * WiFiClientSecure that works around an Arduino-ESP32 2.0.x bug where, in
 * ssl_client.cpp, stop_ssl_socket() memsets the sslclient context, resetting
 * socket to 0 instead of -1. Any later stop() (e.g. HTTPClient::end() followed
 * by the destructor) then passes its `socket >= 0` check and calls close(0),
 * closing whatever file currently has file descriptor 0 (e.g. an open SD log
 * file, whose next write then fails with EBADF).
 *
 * Always use this instead of WiFiClientSecure.
 */
class SafeWiFiClientSecure : public WiFiClientSecure {
 public:
  SafeWiFiClientSecure() = default;

  // Runs before ~WiFiClientSecure(), whose stop() call isn't dispatched to
  // this override. That stop() then sees socket == -1 and closes nothing.
  ~SafeWiFiClientSecure() override { stop(); }

  void stop() override {
    WiFiClientSecure::stop();
    sslclient->socket = -1;
  }

  SafeWiFiClientSecure(const SafeWiFiClientSecure&) = delete;
  SafeWiFiClientSecure& operator=(const SafeWiFiClientSecure&) = delete;
};

/**
 * Create a WiFiClient, or a WiFiClientSecure if secure.
 *
 * @param caCert PEM-encoded CA certificate. If nullptr, certificate validation
 * is skipped (insecure).
 */
inline std::unique_ptr<WiFiClient> createWiFiClient(
    bool secure, const char* caCert = nullptr) {
  if (secure) {
    auto secureClient{make_unique<SafeWiFiClientSecure>()};
    if (caCert != nullptr) {
      secureClient->setCACert(caCert);
    } else {
      secureClient->setInsecure();
    }
    return std::unique_ptr<WiFiClient>(secureClient.release());
  }

  return make_unique<WiFiClient>();
}

}  // namespace dlf::util
