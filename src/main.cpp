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
constexpr uint32_t kRefreshIntervalMs = 50;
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
constexpr int kScreenWidth = 320;
constexpr int kScreenHeight = 240;
constexpr uint16_t kBackground = TFT_BLACK;
constexpr uint16_t kIce = 0xD6BF;  // Холодный светло-голубой цвет сегментов.

enum class Effect { Impact, Fly, FallingDigit, ColonGlitch, Television, None };
constexpr uint32_t kEffectLengths[] = {2700, 3600, 2500, 2400, 2100};
constexpr int kEffectCount = sizeof(kEffectLengths) / sizeof(kEffectLengths[0]);
Effect activeEffect = Effect::None;
int nextDemoEffect = 0;
uint32_t effectStartedMs = 0;
uint32_t effectWaitStartedMs = 0;
uint32_t effectWaitMs = 0;
int previousTvHeight = kScreenHeight;

bool hasWifiCredentials() {
  return WIFI_SSID[0] != '\0';
}

// Семь сегментов: верх, верхний правый, нижний правый, низ,
// нижний левый, верхний левый, середина.
void drawDigit(int x, int digit, int fall = 0) {
  struct Segment { int x, y, width, height; };
  static constexpr Segment shapes[] = {
      {8, 8, 48, 13}, {51, 19, 13, 52}, {51, 78, 13, 52},
      {8, 128, 48, 13}, {0, 78, 13, 52}, {0, 19, 13, 52}, {8, 68, 48, 13},
  };
  static const uint8_t segments[10] = {
      0x3F, 0x06, 0x5B, 0x4F, 0x66,
      0x6D, 0x7D, 0x07, 0x7F, 0x6F,
  };
  const uint8_t mask = digit < 0 ? 0x40 : segments[digit];
  for (int i = 0; i < 7; ++i) {
    if (mask & (1 << i)) {
      const auto &segment = shapes[i];
      face.fillRoundRect(x + segment.x + fall * (i % 3 - 1) / 8,
                        segment.y + fall * (i + 5) / 8,
                        segment.width, segment.height, 5, TFT_WHITE);
    }
  }
}

void renderDigits(const struct tm *localTime, int fall = 0) {
  face.fillRect(0, 0, kScreenWidth, kFaceHeight, TFT_BLACK);
  drawDigit(10, localTime ? localTime->tm_hour / 10 : -1);
  drawDigit(83, localTime ? localTime->tm_hour % 10 : -1);
  drawDigit(173, localTime ? localTime->tm_min / 10 : -1);
  drawDigit(246, localTime ? localTime->tm_min % 10 : -1, fall);
}

void pushFaceRows(int y, int sourceY, int height) {
  face.setBitmapColor(kIce, kBackground);
  auto *pixels = static_cast<uint8_t *>(face.getPointer());
  if (pixels) {
    display.pushImage(0, y, kScreenWidth, height, pixels + sourceY * (kScreenWidth / 8), false);
  }
}

void drawTime(const struct tm *localTime) {
  renderDigits(localTime);
  pushFaceRows(0, 0, kFaceHeight);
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

void renderFooter(const struct tm *localTime, bool forecastAvailable) {
  char text[11] = "--/--/----";
  if (localTime) {
    strftime(text, sizeof(text), "%d/%m/%Y", localTime);
  }
  face.setViewport(0, kFaceHeight, kScreenWidth, kScreenHeight - kFaceHeight);
  face.fillRect(0, 0, kScreenWidth, kScreenHeight - kFaceHeight, TFT_BLACK);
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
  face.resetViewport();
}

void drawFooter(const struct tm *localTime, bool forecastAvailable) {
  renderFooter(localTime, forecastAvailable);
  pushFaceRows(kFaceHeight, kFaceHeight, kScreenHeight - kFaceHeight);
}

void drawImpact(uint32_t elapsed) {
  constexpr int x = 225;
  constexpr int y = 52;
  static constexpr int ends[][2] = {{137, 8}, {255, 0}, {315, 33}, {295, 141}, {166, 133}};
  const int spread = min(elapsed, 420U);
  for (const auto &end : ends) {
    const int dx = (end[0] - x) * spread / 420;
    const int dy = (end[1] - y) * spread / 420;
    const int jointX = x + dx / 2 + dy / 6;
    const int jointY = y + dy / 2 - dx / 6;
    face.drawLine(x, y, jointX, jointY, TFT_WHITE);
    face.drawLine(jointX, jointY, x + dx, y + dy, TFT_WHITE);
    face.drawLine(jointX, jointY, jointX + dx / 5 - dy / 4,
                  jointY + dy / 5 + dx / 4, TFT_WHITE);
  }
  face.fillCircle(x, y, 10, TFT_BLACK);
  face.drawCircle(x, y, 10, TFT_WHITE);
  face.drawCircle(x - 2, y + 1, 5, TFT_WHITE);
}

void drawFly(uint32_t elapsed) {
  int x = 120 + 10 * sinf(elapsed / 110.0f);
  int y = 58 + 5 * sinf(elapsed / 80.0f);
  if (elapsed < 850) {
    x = -15 + 135 * static_cast<int>(elapsed) / 850;
    y = 58 + 22 * sinf(elapsed / 130.0f);
  } else if (elapsed > 2650) {
    x = 120 + 220 * static_cast<int>(elapsed - 2650) / 950;
    y = 58 - static_cast<int>(elapsed - 2650) / 23;
  }
  face.fillCircle(x, y, 12, TFT_BLACK);
  const int wing = elapsed / 50 % 2 == 0 ? 5 : 8;
  face.drawEllipse(x - 5, y - 3, 5, wing, TFT_WHITE);
  face.drawEllipse(x + 5, y - 3, 5, wing, TFT_WHITE);
  face.fillEllipse(x, y + 1, 4, 7, TFT_WHITE);
  face.fillCircle(x, y - 6, 3, TFT_WHITE);
}

void drawTelevision(uint32_t elapsed) {
  constexpr int center = kScreenHeight / 2;
  if (elapsed < 650) {
    const int height = max(2, kScreenHeight - static_cast<int>(elapsed) * kScreenHeight / 650);
    const int top = (kScreenHeight - height) / 2;
    const int previousTop = (kScreenHeight - previousTvHeight) / 2;
    display.startWrite();
    display.fillRect(0, previousTop, kScreenWidth, top - previousTop, kBackground);
    display.fillRect(0, top + height, kScreenWidth,
                     previousTop + previousTvHeight - top - height, kBackground);
    // Сжимаем сохранённый кадр пропуском строк, без второго полноэкранного буфера.
    for (int row = 0; row < height; ++row) {
      pushFaceRows(top + row, row * kScreenHeight / height, 1);
    }
    display.endWrite();
    previousTvHeight = height;
    return;
  }

  if (previousTvHeight != 0) {
    display.fillScreen(kBackground);
    previousTvHeight = 0;
  }
  if (elapsed < 1150) {
    const int halfWidth = max(2, (1150 - static_cast<int>(elapsed)) * 150 / 500);
    display.drawFastHLine(0, center, kScreenWidth / 2 - halfWidth, kBackground);
    display.drawFastHLine(kScreenWidth / 2 - halfWidth, center, 2 * halfWidth, kIce);
    display.drawFastHLine(kScreenWidth / 2 + halfWidth, center,
                          kScreenWidth / 2 - halfWidth, kBackground);
  } else if (elapsed < 1350) {
    display.drawFastHLine(0, center, kScreenWidth, kBackground);
    display.fillCircle(kScreenWidth / 2, center, 2, kIce);
  } else {
    display.fillRect(kScreenWidth / 2 - 2, center - 2, 5, 5, kBackground);
  }
}

void scheduleEffect(uint32_t nowMs) {
  effectWaitStartedMs = nowMs;
  effectWaitMs = CLOCK_EFFECTS_DEMO ? 1500 : random(8L * 3600000, 24L * 3600000);
}

bool updateEffect(uint32_t nowMs, const struct tm *localTime, bool forecastAvailable) {
  if (activeEffect == Effect::None) {
    if ((!CLOCK_EFFECTS_DEMO && !localTime) || nowMs - effectWaitStartedMs < effectWaitMs) {
      return false;
    }
    activeEffect = static_cast<Effect>(CLOCK_EFFECTS_DEMO ? nextDemoEffect : random(kEffectCount));
    nextDemoEffect = (nextDemoEffect + 1) % kEffectCount;
    effectStartedMs = nowMs;
    if (activeEffect == Effect::Television) {
      previousTvHeight = kScreenHeight;
    }
  }
  const uint32_t elapsed = nowMs - effectStartedMs;
  if (elapsed >= kEffectLengths[static_cast<int>(activeEffect)]) {
    if (activeEffect == Effect::Television) {
      footerDirty = true;
    }
    lastRenderedMinute = -1;
    activeEffect = Effect::None;
    scheduleEffect(nowMs);
    return false;
  }

  struct tm demoTime = {};
  demoTime.tm_hour = 12;
  demoTime.tm_min = 38;
  const struct tm *digits = localTime ? localTime : &demoTime;
  if (activeEffect == Effect::Television && elapsed != 0) {
    drawTelevision(elapsed);
    return true;
  }
  int fall = 0;
  if (activeEffect == Effect::FallingDigit) {
    // Сегменты падают с ускорением, затем проходят тот же путь обратно.
    const int motion = min(1050U, elapsed > 1250 ? 2500 - elapsed : elapsed);
    fall = motion * motion / 7200;
  }
  renderDigits(digits, fall);
  if (activeEffect == Effect::Impact) {
    drawImpact(elapsed);
  } else if (activeEffect == Effect::Fly) {
    drawFly(elapsed);
  }
  const int shift = activeEffect == Effect::ColonGlitch
      ? static_cast<int>(7 * sinf(elapsed / 120.0f)) : 0;
  face.fillCircle(160 + shift, 53 + shift, 6, TFT_WHITE);
  face.fillCircle(160 - shift, 97 - shift, 6, TFT_WHITE);
  if (activeEffect == Effect::Television) {
    renderFooter(localTime, forecastAvailable);
    pushFaceRows(0, 0, kScreenHeight);
  } else {
    pushFaceRows(0, 0, kFaceHeight);
  }
  return true;
}

void updateClock() {
  const time_t now = time(nullptr);
  struct tm localTime;
  localtime_r(&now, &localTime);
  const bool valid = localTime.tm_year + 1900 >= 2024;
  const bool forecastAvailable = hasForecast && valid && now >= forecast.fetchedAt &&
                                 now - forecast.fetchedAt < 3600;
  if (updateEffect(millis(), valid ? &localTime : nullptr, forecastAvailable)) {
    return;
  }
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
  face.setColorDepth(1);  // Полный кадр для эффекта телевизора занимает 9,6 КБ ОЗУ.
  face.createSprite(kScreenWidth, kScreenHeight);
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
  randomSeed(ESP.getCycleCount() ^ micros());
  scheduleEffect(millis());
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
  if (activeEffect == Effect::None) {
    updateWeather(now);
  }
}
