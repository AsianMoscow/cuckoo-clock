#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "weather.h"
#include "wifi_config.generated.h"

namespace {

TFT_eSPI display;
TFT_eSprite face(&display);
TFT_eSprite colon(&display);
constexpr uint32_t kReconnectIntervalMs = 15000;
constexpr uint32_t kRefreshIntervalMs = 200;
constexpr uint32_t kWeatherRefreshMs = 30UL * 60UL * 1000UL;
constexpr uint32_t kWeatherRetryMs = 60UL * 1000UL;
uint32_t lastReconnectMs = 0;
uint32_t lastRefreshMs = 0;
uint32_t lastWeatherAttemptMs = 0;
time_t lastRenderedMinute = -1;
int lastRenderedDate = -1;
int lastColonVisible = -1;
bool weatherAttempted = false;
bool lastWeatherSucceeded = false;
bool hasForecast = false;
bool lastForecastAvailable = false;
bool footerDirty = false;
WeatherForecast forecast = {};
constexpr int kFaceHeight = 150;
constexpr uint16_t kBackground = TFT_BLACK;
constexpr uint16_t kIce = 0xD6BF;  // Холодный светло-голубой цвет сегментов.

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
  if (mask & 0x01) face.fillRoundRect(x + 8, 8, 48, 13, 5, TFT_WHITE);
  if (mask & 0x02) face.fillRoundRect(x + 51, 19, 13, 52, 5, TFT_WHITE);
  if (mask & 0x04) face.fillRoundRect(x + 51, 78, 13, 52, 5, TFT_WHITE);
  if (mask & 0x08) face.fillRoundRect(x + 8, 128, 48, 13, 5, TFT_WHITE);
  if (mask & 0x10) face.fillRoundRect(x, 78, 13, 52, 5, TFT_WHITE);
  if (mask & 0x20) face.fillRoundRect(x, 19, 13, 52, 5, TFT_WHITE);
  if (mask & 0x40) face.fillRoundRect(x + 8, 68, 48, 13, 5, TFT_WHITE);
}

void drawTime(const struct tm *localTime) {
  face.fillSprite(TFT_BLACK);
  drawDigit(10, localTime ? localTime->tm_hour / 10 : -1);
  drawDigit(83, localTime ? localTime->tm_hour % 10 : -1);
  drawDigit(173, localTime ? localTime->tm_min / 10 : -1);
  drawDigit(246, localTime ? localTime->tm_min % 10 : -1);
  face.setBitmapColor(kIce, kBackground);
  face.pushSprite(0, 0);
}

void drawColon(bool visible) {
  colon.fillSprite(TFT_BLACK);
  if (visible) {
    colon.fillCircle(11, 12, 6, TFT_WHITE);
    colon.fillCircle(11, 56, 6, TFT_WHITE);
  }
  colon.setBitmapColor(kIce, kBackground);
  colon.pushSprite(149, 41);
}

void drawSun(int x, int y) {
  face.drawCircle(x, y, 8, TFT_WHITE);
  face.drawLine(x - 13, y, x - 11, y, TFT_WHITE);
  face.drawLine(x + 11, y, x + 13, y, TFT_WHITE);
  face.drawLine(x, y - 13, x, y - 11, TFT_WHITE);
  face.drawLine(x, y + 11, x, y + 13, TFT_WHITE);
  face.drawLine(x - 10, y - 10, x - 8, y - 8, TFT_WHITE);
  face.drawLine(x + 8, y - 8, x + 10, y - 10, TFT_WHITE);
  face.drawLine(x - 10, y + 10, x - 8, y + 8, TFT_WHITE);
  face.drawLine(x + 8, y + 8, x + 10, y + 10, TFT_WHITE);
}

void drawCloud(int x, int y) {
  face.fillCircle(x - 6, y, 7, TFT_WHITE);
  face.fillCircle(x + 3, y - 4, 9, TFT_WHITE);
  face.fillCircle(x + 11, y + 1, 6, TFT_WHITE);
  face.fillRoundRect(x - 13, y, 30, 8, 3, TFT_WHITE);
}

void drawWeatherIcon(int x, int y, uint8_t code) {
  if (code <= 1) {
    drawSun(x, y);
  } else if (code == 2) {
    drawSun(x - 6, y - 6);
    drawCloud(x + 4, y + 5);
  } else {
    drawCloud(x, y - 3);
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
      face.drawLine(x - 8, y + 9, x - 11, y + 16, TFT_WHITE);
      face.drawLine(x, y + 9, x - 3, y + 16, TFT_WHITE);
      face.drawLine(x + 8, y + 9, x + 5, y + 16, TFT_WHITE);
    } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
      face.fillCircle(x - 8, y + 13, 2, TFT_WHITE);
      face.fillCircle(x, y + 16, 2, TFT_WHITE);
      face.fillCircle(x + 8, y + 13, 2, TFT_WHITE);
    } else if (code >= 95) {
      face.drawLine(x + 2, y + 7, x - 4, y + 16, TFT_WHITE);
      face.drawLine(x - 4, y + 16, x + 1, y + 14, TFT_WHITE);
      face.drawLine(x + 1, y + 14, x - 3, y + 21, TFT_WHITE);
    }
  }
}

void drawWeekday(int x, int centerY, int weekday) {
  enum Glyph { Pe, En, Ve, Te, Es, Er, Che, Be };
  static constexpr uint8_t glyphs[][7] = {
      {31, 17, 17, 17, 17, 17, 17},  // П
      {17, 17, 17, 31, 17, 17, 17},  // Н
      {30, 17, 17, 30, 17, 17, 30},  // В
      {31, 4, 4, 4, 4, 4, 4},       // Т
      {14, 17, 16, 16, 16, 17, 14},  // С
      {30, 17, 17, 30, 16, 16, 16},  // Р
      {17, 17, 17, 15, 1, 1, 1},    // Ч
      {31, 16, 16, 30, 17, 17, 30},  // Б
  };
  // tm_wday начинается с воскресенья.
  static constexpr Glyph weekdays[][2] = {
      {Ve, Es}, {Pe, En}, {Ve, Te}, {Es, Er}, {Che, Te}, {Pe, Te}, {Es, Be},
  };
  constexpr int scale = 2;
  for (Glyph glyph : weekdays[weekday]) {
    for (int row = 0; row < 7; ++row) {
      for (int column = 0; column < 5; ++column) {
        if (glyphs[glyph][row] & (0x10 >> column)) {
          face.fillRect(x + column * scale, centerY + (row - 3) * scale - 1,
                        scale, scale, TFT_WHITE);
        }
      }
    }
    x += 6 * scale;
  }
}

void drawFooter(const struct tm *localTime, bool forecastAvailable) {
  char text[11] = "--/--/----";
  if (localTime) {
    strftime(text, sizeof(text), "%d/%m/%Y", localTime);
  }
  face.fillSprite(TFT_BLACK);
  face.setTextColor(TFT_WHITE, TFT_BLACK);
  face.setFreeFont(&FreeSansBold12pt7b);
  face.setTextDatum(ML_DATUM);
  constexpr int dateX = 8;
  constexpr int dateY = 48;
  const int dateWidth = face.drawString(text, dateX, dateY);
  if (localTime) {
    drawWeekday(dateX + dateWidth + 7, dateY, localTime->tm_wday);
  }
  if (forecastAvailable) {
    drawWeatherIcon(196, 50, forecast.code);
    char temperature[5];
    snprintf(temperature, sizeof(temperature), "%+d", forecast.temperatureC);
    face.drawString(temperature, 223, 50);
    const int degreeX = 223 + face.textWidth(temperature) + 4;
    face.drawCircle(degreeX, 39, 3, TFT_WHITE);
    face.drawString("C", degreeX + 6, 50);
  } else {
    face.drawString("--", 224, 50);
  }
  face.setBitmapColor(kIce, kBackground);
  face.pushSprite(0, 150);
}

void updateClock() {
  const time_t now = time(nullptr);
  struct tm localTime;
  localtime_r(&now, &localTime);
  const bool valid = localTime.tm_year + 1900 >= 2024;
  const time_t minuteKey = valid ? now / 60 : -2;
  const int dateKey = valid ? (localTime.tm_year + 1900) * 1000 + localTime.tm_yday : -2;

  const bool minuteChanged = minuteKey != lastRenderedMinute;
  if (minuteChanged) {
    drawTime(valid ? &localTime : nullptr);
    lastRenderedMinute = minuteKey;
  }
  const bool colonVisible = valid && (localTime.tm_sec % 2 == 0);
  if (minuteChanged || static_cast<int>(colonVisible) != lastColonVisible) {
    drawColon(colonVisible);
    lastColonVisible = colonVisible;
  }
  const bool forecastAvailable = hasForecast && valid && now >= forecast.fetchedAt &&
                                 now - forecast.fetchedAt < 3600;
  if (dateKey != lastRenderedDate || footerDirty ||
      forecastAvailable != lastForecastAvailable) {
    drawFooter(valid ? &localTime : nullptr, forecastAvailable);
    lastRenderedDate = dateKey;
    lastForecastAvailable = forecastAvailable;
    footerDirty = false;
  }
}

void updateWeather(uint32_t nowMs) {
  const time_t now = time(nullptr);
  if (WiFi.status() != WL_CONNECTED || now < 1704067200 ||
      (weatherAttempted &&
       nowMs - lastWeatherAttemptMs < (lastWeatherSucceeded ? kWeatherRefreshMs : kWeatherRetryMs))) {
    return;
  }
  weatherAttempted = true;
  lastWeatherAttemptMs = nowMs;
  WeatherForecast next;
  lastWeatherSucceeded = fetchWeatherForecast(now, next);
  if (lastWeatherSucceeded) {
    forecast = next;
    hasForecast = true;
    footerDirty = true;
  }
  updateClock();
}

}  // namespace

void setup() {
  display.init();
  display.setRotation(1);  // Горизонтально: 320 x 240.
  display.fillScreen(kBackground);
  face.setColorDepth(1);  // Буфер 320 x 150 занимает около 6 КБ ОЗУ.
  face.createSprite(320, kFaceHeight);
  colon.setColorDepth(1);
  colon.createSprite(22, 76);  // Буфер двоеточия занимает около 210 байт.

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
  updateWeather(now);
}
