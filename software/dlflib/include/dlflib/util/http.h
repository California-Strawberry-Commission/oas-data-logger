#pragma once

#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>

#include <memory>

#include "dlflib/log.h"
#include "dlflib/util/util.h"

namespace dlf::util {

/**
 * Process-wide mutex guarding TLS sessions.
 * Inline, so all translation units share the same instance.
 */
inline SemaphoreHandle_t tlsSessionMutex() {
  static SemaphoreHandle_t mutex{xSemaphoreCreateMutex()};
  return mutex;
}

/**
 * RAII lock that allows only one TLS session to exist at a time across all
 * tasks.
 *
 * Each TLS session holds around 44KB of heap (more transiently during the
 * handshake). Concurrent sessions can thus exhaust the heap.
 *
 * Hold this lock for the entire lifetime of the session, from before the
 * handshake until the client is stopped. Declare it BEFORE the WiFiClient,
 * HTTPClient, and HTTPClientGuard so that it is destroyed (released) after
 * them.
 *
 * Does nothing (and is considered acquired) if !secure.
 */
class TlsSessionLock {
 public:
  TlsSessionLock(const char* tag, bool secure, TickType_t timeout) : tag_(tag) {
    if (!secure) {
      acquired_ = true;
      return;
    }

    SemaphoreHandle_t mutex{tlsSessionMutex()};
    if (mutex == nullptr) {
      DLFLIB_LOG_ERROR("[TlsSessionLock][%s] TLS session mutex not created",
                       tag_);
      return;
    }

    // Try without waiting first so that we only log when contended
    if (xSemaphoreTake(mutex, 0) == pdTRUE) {
      held_ = acquired_ = true;
      return;
    }

    DLFLIB_LOG_INFO(
        "[TlsSessionLock][%s] Waiting for another TLS session to end...", tag_);
    const uint32_t startMs{millis()};
    if (xSemaphoreTake(mutex, timeout) == pdTRUE) {
      held_ = acquired_ = true;
      DLFLIB_LOG_INFO("[TlsSessionLock][%s] Acquired after %u ms", tag_,
                      millis() - startMs);
    } else {
      DLFLIB_LOG_WARNING(
          "[TlsSessionLock][%s] Timed out after %u ms waiting for another TLS "
          "session to end",
          tag_, millis() - startMs);
    }
  }

  ~TlsSessionLock() {
    if (held_) {
      xSemaphoreGive(tlsSessionMutex());
    }
  }

  TlsSessionLock(const TlsSessionLock&) = delete;
  TlsSessionLock& operator=(const TlsSessionLock&) = delete;
  TlsSessionLock(TlsSessionLock&&) = delete;
  TlsSessionLock& operator=(TlsSessionLock&&) = delete;

  explicit operator bool() const { return acquired_; }

 private:
  const char* tag_;
  bool acquired_{false};
  bool held_{false};
};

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
