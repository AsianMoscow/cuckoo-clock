#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "wifi_config.generated.h"

namespace {

TFT_eSPI display;
constexpr uint32_t kReconnectIntervalMs = 15000;
constexpr uint32_t kRefreshIntervalMs = 200;
uint32_t lastReconnectMs = 0;
uint32_t lastRefreshMs = 0;
time_t lastShownTime = 0;
int lastWifiStatus = -1;

bool hasWifiCredentials() {
  return WIFI_SSID[0] != '\0';
}

void drawClock() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  const time_t now = time(nullptr);
  struct tm localTime;
  localtime_r(&now, &localTime);
  const bool timeValid = localTime.tm_year + 1900 >= 2024;

  char timeText[6] = "--:--";
  char secondsText[3] = "--";
  char dateText[11] = "--.--.----";
  if (timeValid) {
    snprintf(timeText, sizeof(timeText), "%02d:%02d", localTime.tm_hour, localTime.tm_min);
    snprintf(secondsText, sizeof(secondsText), "%02d", localTime.tm_sec);
    strftime(dateText, sizeof(dateText), "%d.%m.%Y", &localTime);
  }

  display.setTextDatum(MC_DATUM);
  display.fillRect(0, 80, 240, 160, TFT_BLACK);
  display.setTextColor(TFT_WHITE, TFT_BLACK);
  display.drawString(timeText, 120, 122, 7);
  display.setTextColor(TFT_CYAN, TFT_BLACK);
  display.drawString(secondsText, 120, 181, 4);
  display.setTextColor(TFT_WHITE, TFT_BLACK);
  display.drawString(dateText, 120, 225, 2);

  const char *status = !hasWifiCredentials() ? "SET WIFI"
      : !connected ? "WIFI OFFLINE"
      : !timeValid ? "SYNCING"
      : "WIFI OK";
  display.fillRect(0, 275, 240, 35, TFT_BLACK);
  display.setTextColor(connected ? TFT_GREEN : TFT_YELLOW, TFT_BLACK);
  display.drawString(status, 120, 292, 2);
}

}  // namespace

void setup() {
  display.init();
  display.setRotation(0);  // Вертикально: 240 x 320.
  display.fillScreen(TFT_BLACK);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_CYAN, TFT_BLACK);
  display.drawString("MOSCOW TIME", 120, 42, 4);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (hasWifiCredentials()) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
  // POSIX TZ: знак смещения обратный привычному; MSK-3 означает UTC+3.
  configTime("MSK-3", "pool.ntp.org", "time.google.com");
  drawClock();
}

void loop() {
  const uint32_t now = millis();
  if (hasWifiCredentials() && WiFi.status() != WL_CONNECTED &&
      now - lastReconnectMs >= kReconnectIntervalMs) {
    lastReconnectMs = now;
    WiFi.reconnect();
  }
  if (now - lastRefreshMs >= kRefreshIntervalMs) {
    lastRefreshMs = now;
    const time_t currentTime = time(nullptr);
    const int wifiStatus = WiFi.status();
    if (currentTime != lastShownTime || wifiStatus != lastWifiStatus) {
      lastShownTime = currentTime;
      lastWifiStatus = wifiStatus;
      drawClock();
    }
  }
}
