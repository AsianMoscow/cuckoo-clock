#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "wifi_config.generated.h"

namespace {

TFT_eSPI display;
TFT_eSprite face(&display);
constexpr uint32_t kReconnectIntervalMs = 15000;
constexpr uint32_t kRefreshIntervalMs = 200;
uint32_t lastReconnectMs = 0;
uint32_t lastRefreshMs = 0;
time_t lastRenderedMinute = -1;
int lastRenderedDate = -1;
constexpr int kFaceHeight = 128;
constexpr uint16_t kInk = TFT_WHITE;

bool hasWifiCredentials() {
  return WIFI_SSID[0] != '\0';
}

// Семь сегментов: верх, верхний правый, нижний правый, низ,
// нижний левый, верхний левый, середина.
void drawDigit(int x, int digit) {
  static const uint8_t segments[10] = {
      0x3F, 0x06, 0x5B, 0x4F, 0x66,
      0x6D, 0x7D, 0x07, 0x7F, 0x6F,
  };
  const uint8_t mask = digit < 0 ? 0x40 : segments[digit];
  if (mask & 0x01) face.fillRoundRect(x + 8, 12, 40, 10, 4, kInk);
  if (mask & 0x02) face.fillRoundRect(x + 47, 19, 9, 41, 4, kInk);
  if (mask & 0x04) face.fillRoundRect(x + 47, 65, 9, 41, 4, kInk);
  if (mask & 0x08) face.fillRoundRect(x + 8, 104, 40, 10, 4, kInk);
  if (mask & 0x10) face.fillRoundRect(x, 65, 9, 41, 4, kInk);
  if (mask & 0x20) face.fillRoundRect(x, 19, 9, 41, 4, kInk);
  if (mask & 0x40) face.fillRoundRect(x + 8, 58, 40, 10, 4, kInk);
}

void drawTime(const struct tm *localTime) {
  face.fillSprite(TFT_BLACK);
  drawDigit(24, localTime ? localTime->tm_hour / 10 : -1);
  drawDigit(90, localTime ? localTime->tm_hour % 10 : -1);
  face.fillCircle(160, 47, 5, kInk);
  face.fillCircle(160, 82, 5, kInk);
  drawDigit(174, localTime ? localTime->tm_min / 10 : -1);
  drawDigit(240, localTime ? localTime->tm_min % 10 : -1);
  face.pushSprite(0, 16);
}

void drawDate(const struct tm *localTime) {
  char text[11] = "-- -- ----";
  if (localTime) {
    strftime(text, sizeof(text), "%d-%m-%Y", localTime);
  }
  face.fillSprite(TFT_BLACK);
  face.setTextDatum(MC_DATUM);
  face.setTextColor(kInk, TFT_BLACK);
  face.drawString(text, 160, 40, 4);
  face.pushSprite(0, 160);
}

void updateClock() {
  const time_t now = time(nullptr);
  struct tm localTime;
  localtime_r(&now, &localTime);
  const bool valid = localTime.tm_year + 1900 >= 2024;
  const time_t minuteKey = valid ? now / 60 : -2;
  const int dateKey = valid ? (localTime.tm_year + 1900) * 1000 + localTime.tm_yday : -2;

  if (minuteKey != lastRenderedMinute) {
    drawTime(valid ? &localTime : nullptr);
    lastRenderedMinute = minuteKey;
  }
  if (dateKey != lastRenderedDate) {
    drawDate(valid ? &localTime : nullptr);
    lastRenderedDate = dateKey;
  }
}

}  // namespace

void setup() {
  display.init();
  display.setRotation(1);  // Горизонтально: 320 x 240.
  display.fillScreen(TFT_BLACK);
  face.setColorDepth(1);  // Буфер 320 x 128 занимает около 5 КБ ОЗУ.
  face.createSprite(320, kFaceHeight);
  face.setBitmapColor(kInk, TFT_BLACK);

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (hasWifiCredentials()) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
  // POSIX TZ: знак смещения обратный привычному; MSK-3 означает UTC+3.
  configTime("MSK-3", "pool.ntp.org", "time.google.com");
  updateClock();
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
    updateClock();
  }
}
