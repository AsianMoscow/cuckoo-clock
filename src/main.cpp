#include <Arduino.h>
#include <ArduinoOTA.h>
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
constexpr uint32_t kAnimationRefreshMs = 33;
constexpr uint32_t kWeatherRefreshMs = 30UL * 60UL * 1000UL;
constexpr uint32_t kWeatherRetryMs = 60UL * 1000UL;
uint32_t lastReconnectMs = 0;
uint32_t lastRefreshMs = 0;
uint32_t lastWeatherAttemptMs = 0;
time_t lastRenderedMinute = -1;
time_t lastClockSample = 0;
constexpr uint32_t kMinuteTransitionMs = 520;
constexpr uint32_t kMinuteStaggerMs = 25;
bool minuteTransition = false;
uint32_t transitionStartedMs = 0;
int lastRenderedDate = -1;
int lastColonVisible = -1;
bool weatherAttempted = false;
bool lastWeatherSucceeded = false;
bool hasForecast = false;
bool lastForecastAvailable = false;
bool footerDirty = false;
bool wifiLogoVisible = false;
bool otaStarted = false;
WeatherForecast forecast = {};
constexpr int kFaceHeight = 150;
constexpr int kScreenWidth = 320;
constexpr int kScreenHeight = 240;
constexpr uint16_t kBackground = TFT_BLACK;
constexpr uint16_t kIce = 0xD6BF;
constexpr uint16_t kTimeColor = 0x75FF;  // Светло-синий #70BCFF в RGB565.

enum class Effect { FallingDigits, ColonGlitch, Rainbow, Television, None };
constexpr uint32_t kTvCollapseMs = 600;
constexpr uint32_t kTvLineMs = 400;
constexpr uint32_t kTvDotMs = 180;
constexpr uint32_t kTvExpandMs = 720;
constexpr uint32_t kTvDurationMs = kTvCollapseMs + kTvLineMs + kTvDotMs + kTvExpandMs;
constexpr uint32_t kEffectLengths[] = {2500, 2400, 3600, kTvDurationMs};
constexpr int kEffectCount = sizeof(kEffectLengths) / sizeof(kEffectLengths[0]);
constexpr time_t kEffectQuarterSeconds = 15 * 60;
constexpr time_t kEffectEndMarginSeconds = 5;
Effect activeEffect = Effect::None;
int nextDemoEffect = 0;
uint32_t effectStartedMs = 0;
uint32_t demoPauseStartedMs = 0;
time_t scheduledQuarter = -1;
time_t effectDue = 0;
int previousTvHeight = kScreenHeight;
bool tvExpandCleared = false;

bool hasWifiCredentials() {
  return WIFI_SSID[0] != '\0';
}

// Семь сегментов: верх, верхний правый, нижний правый, низ,
// нижний левый, верхний левый, середина.
struct Segment { int x, y, width, height; };
constexpr Segment shapes[] = {
      {8, 8, 48, 13}, {51, 19, 13, 52}, {51, 78, 13, 52},
      {8, 128, 48, 13}, {0, 78, 13, 52}, {0, 19, 13, 52}, {8, 68, 48, 13},
  };
constexpr uint8_t segments[10] = {
      0x3F, 0x06, 0x5B, 0x4F, 0x66,
      0x6D, 0x7D, 0x07, 0x7F, 0x6F,
  };
constexpr int digitX[] = {10, 83, 173, 246};

int digitAt(int minuteOfDay, int position) {
  const int pair = position < 2 ? minuteOfDay / 60 : minuteOfDay % 60;
  return position % 2 == 0 ? pair / 10 : pair % 10;
}

float clamp01(float value) {
  return value < 0 ? 0 : (value > 1 ? 1 : value);
}

float easeInOut(float value) {
  return value * value * (3 - 2 * value);
}

float easeOutCubic(float value) {
  const float inverse = 1 - value;
  return 1 - inverse * inverse * inverse;
}

uint32_t glitchHash(uint32_t step, uint32_t salt) {
  uint32_t value = step * 0x9E3779B1u + salt * 0x85EBCA6Bu;
  value ^= value >> 16;
  value *= 0x7FEB352Du;
  value ^= value >> 15;
  value *= 0x846CA68Bu;
  value ^= value >> 16;
  return value;
}

// Вершины задаются вдоль и поперёк палочки, чтобы при повороте
// сохранялись те же острые концы, что и у неподвижной цифры.
void drawPointedBar(float cx, float cy, float length, float ux, float uy) {
  constexpr float halfWidth = 6;
  const float tip = length / 2 - 1;  // Небольшой отступ между концами сегментов.
  const float shoulder = tip - halfWidth;
  struct Point { int x, y; };
  const auto point = [&](float along, float across) -> Point {
    return {static_cast<int>(lroundf(cx + along * ux - across * uy)),
            static_cast<int>(lroundf(cy + along * uy + across * ux))};
  };
  const Point vertices[] = {
      point(-tip, 0), point(-shoulder, -halfWidth), point(shoulder, -halfWidth),
      point(tip, 0), point(shoulder, halfWidth), point(-shoulder, halfWidth),
  };
  for (int i = 1; i < 5; ++i) {
    face.fillTriangle(vertices[0].x, vertices[0].y, vertices[i].x, vertices[i].y,
                      vertices[i + 1].x, vertices[i + 1].y, TFT_WHITE);
  }
}

void drawSegment(int x, int y, const Segment &segment) {
  const bool vertical = segment.height > segment.width;
  drawPointedBar(x + segment.width / 2.0f, y + segment.height / 2.0f,
                 max(segment.width, segment.height), vertical ? 0 : 1, vertical ? 1 : 0);
}

void drawDigit(int x, int digit, int position, int motionMs) {
  const uint8_t mask = digit < 0 ? 0x40 : segments[digit];
  for (int i = 0; i < 7; ++i) {
    if (mask & (1 << i)) {
      const auto &segment = shapes[i];
      const int staggeredMs = max(0, motionMs - (i * 43 + position * 61) % 270);
      const int fall = staggeredMs * staggeredMs / (6200 + 500 * i);
      const int drift = fall * ((i * 3 + position * 5) % 7 - 3) / 10;
      drawSegment(x + segment.x + drift, segment.y + fall, segment);
    }
  }
}

void renderDigits(const struct tm *localTime, int motionMs = 0, const int *xOffsets = nullptr) {
  face.fillRect(0, 0, kScreenWidth, kFaceHeight, TFT_BLACK);
  for (int i = 0; i < 4; ++i) {
    const int digit = localTime ? digitAt(localTime->tm_hour * 60 + localTime->tm_min, i) : -1;
    drawDigit(digitX[i] + (xOffsets ? xOffsets[i] : 0), digit, i, motionMs);
  }
}

void drawMovingDigit(int x, int oldDigit, int newDigit, float progress) {
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  uint8_t available = oldMask & ~newMask;
  for (int i = 0; i < 7; ++i) {
    if (!(newMask & (1 << i))) continue;
    const Segment &end = shapes[i];
    int startIndex = -1;
    if (oldMask & (1 << i)) {
      startIndex = i;
    } else {
      // Берём ближайшую свободную палочку этой цифры.
      int bestDistance = INT_MAX;
      for (int j = 0; j < 7; ++j) {
        if (!(available & (1 << j))) continue;
        const int dx = end.x - shapes[j].x;
        const int dy = end.y - shapes[j].y;
        const int distance = dx * dx + dy * dy;
        if (distance < bestDistance) {
          bestDistance = distance;
          startIndex = j;
        }
      }
    }
    if (startIndex < 0) {
      const int y = -end.height + (end.y + end.height) * progress * progress;
      drawSegment(x + end.x, y, end);
      continue;
    }
    available &= ~(1 << startIndex);
    const Segment &start = shapes[startIndex];
    if (startIndex == i) {
      drawSegment(x + end.x, end.y, end);
      continue;
    }
    const float eased = easeInOut(progress);
    const float cx = x + (start.x + start.width / 2.0f) * (1 - eased)
                       + (end.x + end.width / 2.0f) * eased;
    const float cy = (start.y + start.height / 2.0f) * (1 - eased)
                       + (end.y + end.height / 2.0f) * eased;
    const float vertical = (start.height > start.width) * (1 - eased)
                         + (end.height > end.width) * eased;
    const float length = max(start.width, start.height) * (1 - eased)
                       + max(end.width, end.height) * eased;
    drawPointedBar(cx, cy, length, cosf(vertical * HALF_PI), sinf(vertical * HALF_PI));
  }
  for (int i = 0; i < 7; ++i) {
    if (!(available & (1 << i))) continue;
    const Segment &start = shapes[i];
    const int y = start.y + (kFaceHeight - start.y) * progress * progress;
    drawSegment(x + start.x, y, start);
  }
}

void pushFaceRows(int y, int sourceY, int height, uint16_t color = kIce) {
  face.setBitmapColor(color, kBackground);
  auto *pixels = static_cast<uint8_t *>(face.getPointer());
  if (pixels) {
    display.pushImage(0, y, kScreenWidth, height, pixels + sourceY * (kScreenWidth / 8), false);
  }
}

void renderFallingDigits(const struct tm *localTime, uint32_t elapsed) {
  constexpr uint32_t kFallMs = 1000;
  constexpr uint32_t kPauseEndMs = 1150;
  constexpr uint32_t kAssembleMs = 1100;
  constexpr uint32_t kAssembleStaggerMs = 150;
  constexpr float kFallDistance = kFaceHeight + 70.0f;
  face.setViewport(0, 0, kScreenWidth, kFaceHeight);
  face.fillRect(0, 0, kScreenWidth, kFaceHeight, TFT_BLACK);
  const int minuteOfDay = localTime->tm_hour * 60 + localTime->tm_min;
  if (elapsed < kPauseEndMs) {
    if (elapsed < kFallMs) {
      constexpr uint32_t kFallStaggerMs = 22;
      for (int position = 0; position < 4; ++position) {
        const uint8_t mask = segments[digitAt(minuteOfDay, position)];
        for (int i = 0; i < 7; ++i) {
          if (!(mask & (1 << i))) continue;
          const uint32_t delay = ((position * 3 + i) % 7) * kFallStaggerMs;
          const float u = clamp01((static_cast<float>(elapsed) - delay) /
                                  static_cast<float>(kFallMs - 6 * kFallStaggerMs));
          const float fall = kFallDistance * u * u;
          const Segment &seg = shapes[i];
          const int drift = static_cast<int>(
              fall * ((position * 3 + i * 5) % 7 - 3) / 10.0f);
          drawSegment(digitX[position] + seg.x + drift,
                      seg.y + static_cast<int>(fall), seg);
        }
      }
    }
  } else {
    const uint32_t rel = elapsed - kPauseEndMs;
    for (int position = 0; position < 4; ++position) {
      const uint8_t mask = segments[digitAt(minuteOfDay, position)];
      for (int i = 0; i < 7; ++i) {
        if (!(mask & (1 << i))) continue;
        const Segment &seg = shapes[i];
        const uint32_t delay = ((position * 2 + i * 3) % 7) * (kAssembleStaggerMs / 6);
        const float u = clamp01((static_cast<float>(rel) - delay) /
                                static_cast<float>(kAssembleMs));
        const float startOffset = -static_cast<float>(seg.y + seg.height + 6);
        const int y = seg.y + static_cast<int>(lroundf(startOffset * (1 - easeOutCubic(u))));
        drawSegment(digitX[position] + seg.x, y, seg);
      }
    }
  }
  face.fillCircle(160, 53, 6, TFT_WHITE);
  face.fillCircle(160, 97, 6, TFT_WHITE);
  face.resetViewport();
  pushFaceRows(0, 0, kFaceHeight, kTimeColor);
}

void drawTime(const struct tm *localTime) {
  renderDigits(localTime);
  pushFaceRows(0, 0, kFaceHeight, kTimeColor);
}

void drawColon(bool visible) {
  colon.fillSprite(TFT_BLACK);
  if (visible) {
    colon.fillCircle(11, 12, 6, TFT_WHITE);
    colon.fillCircle(11, 56, 6, TFT_WHITE);
  }
  colon.setBitmapColor(kTimeColor, kBackground);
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

constexpr int kWeekdayScale = 2;
constexpr int kWeekdayGlyphWidth = 5 * kWeekdayScale;
constexpr int kWeekdayAdvance = 6 * kWeekdayScale;
constexpr int kWeekdayWidth = kWeekdayAdvance + kWeekdayGlyphWidth;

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
  constexpr int scale = kWeekdayScale;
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
  constexpr int weatherIconX = 196;
  constexpr int weatherIconY = 50;
  constexpr int weatherTextX = 223;
  constexpr int weatherTextY = 50;
  constexpr int degreeOffsetY = -11;
  const int dateWidth = face.drawString(text, dateX, dateY);
  if (localTime) {
    constexpr int weatherIconRadius = 13;
    constexpr int gapBeforeIcon = 5;
    const int maxWeekdayX = weatherIconX - weatherIconRadius - gapBeforeIcon - kWeekdayWidth;
    const int weekdayX = min(dateX + dateWidth + 7, maxWeekdayX);
    drawWeekday(weekdayX, dateY, localTime->tm_wday);
  }
  if (forecastAvailable) {
    drawWeatherIcon(weatherIconX, weatherIconY, forecast.code);
    char temperature[5];
    snprintf(temperature, sizeof(temperature), "%+d", forecast.temperatureC);
    face.drawString(temperature, weatherTextX, weatherTextY);
    const int degreeX = weatherTextX + face.textWidth(temperature) + 4;
    face.drawCircle(degreeX, weatherTextY + degreeOffsetY, 3, TFT_WHITE);
    face.drawString("C", degreeX + 6, weatherTextY);
  } else {
    face.drawString("--", weatherTextX + 1, weatherTextY);
  }
  face.resetViewport();
}

void drawFooter(const struct tm *localTime, bool forecastAvailable) {
  renderFooter(localTime, forecastAvailable);
  pushFaceRows(kFaceHeight, kFaceHeight, kScreenHeight - kFaceHeight);
}

void drawRainbow(uint32_t elapsed) {
  static constexpr uint16_t colors[] = {
      TFT_RED, TFT_ORANGE, TFT_YELLOW, TFT_GREEN, TFT_BLUE, TFT_VIOLET,
  };
  constexpr int colorCount = sizeof(colors) / sizeof(colors[0]);
  // Один цвет на полосу монохромного кадра; чёрный фон остаётся на месте.
  constexpr int bandHeight = kFaceHeight / colorCount;
  const int offset = (elapsed / 30) % kFaceHeight;
  for (int y = 0; y < kFaceHeight;) {
    const int position = (y + offset) % kFaceHeight;
    const int height = min(kFaceHeight - y, bandHeight - position % bandHeight);
    pushFaceRows(y, y, height, colors[position / bandHeight]);
    y += height;
  }
}

void pushFaceRowsScaled(int top, int height) {
  constexpr int kChunkRows = 32;
  constexpr int kStride = kScreenWidth / 8;
  static uint8_t chunk[kStride * kChunkRows];
  const auto *source = static_cast<const uint8_t *>(face.getPointer());
  if (!source) return;
  display.setBitmapColor(kTimeColor, kBackground);
  // Сжимаем сохранённый кадр в небольшие пачки строк, чтобы не занимать второй полный буфер.
  for (int startRow = 0; startRow < height; startRow += kChunkRows) {
    const int rows = min(kChunkRows, height - startRow);
    for (int row = 0; row < rows; ++row) {
      const int sourceRow = (startRow + row) * kScreenHeight / height;
      memcpy(chunk + row * kStride, source + sourceRow * kStride, kStride);
    }
    display.pushImage(0, top + startRow, kScreenWidth, rows, chunk, false);
  }
}

void drawTelevision(uint32_t elapsed) {
  constexpr int center = kScreenHeight / 2;
  if (elapsed < kTvCollapseMs) {
    const int height = max(2, kScreenHeight -
        static_cast<int>(elapsed) * kScreenHeight / static_cast<int>(kTvCollapseMs));
    const int top = (kScreenHeight - height) / 2;
    const int previousTop = (kScreenHeight - previousTvHeight) / 2;
    const int previousBottom = previousTop + previousTvHeight;
    const int bottom = top + height;
    if (top > previousTop) {
      display.fillRect(0, previousTop, kScreenWidth, top - previousTop, kBackground);
    }
    if (previousBottom > bottom) {
      display.fillRect(0, bottom, kScreenWidth, previousBottom - bottom, kBackground);
    }
    pushFaceRowsScaled(top, height);
    previousTvHeight = height;
    return;
  }

  if (elapsed < kTvCollapseMs + kTvLineMs) {
    if (previousTvHeight != 0) {
      display.fillScreen(kBackground);
      previousTvHeight = 0;
    }
    const uint32_t lineElapsed = elapsed - kTvCollapseMs;
    const int halfWidth = max(2, static_cast<int>(kTvLineMs - lineElapsed) * 150 /
                                 static_cast<int>(kTvLineMs));
    display.drawFastHLine(0, center, kScreenWidth, kBackground);
    display.drawFastHLine(kScreenWidth / 2 - halfWidth, center, 2 * halfWidth, kTimeColor);
    return;
  }

  if (elapsed < kTvCollapseMs + kTvLineMs + kTvDotMs) {
    display.drawFastHLine(0, center, kScreenWidth, kBackground);
    display.fillCircle(kScreenWidth / 2, center, 2, kTimeColor);
    return;
  }

  if (!tvExpandCleared) {
    display.fillRect(kScreenWidth / 2 - 2, center - 2, 5, 5, kBackground);
    tvExpandCleared = true;
  }
  const uint32_t expandElapsed = elapsed - (kTvCollapseMs + kTvLineMs + kTvDotMs);
  const float progress = clamp01(static_cast<float>(expandElapsed) /
                                 static_cast<float>(kTvExpandMs));
  const int height = 2 + static_cast<int>(
      lroundf((kScreenHeight - 2) * easeOutCubic(progress)));
  pushFaceRowsScaled((kScreenHeight - height) / 2, height);
}

bool randomEffectDue(time_t now) {
  const time_t quarter = now / kEffectQuarterSeconds;
  const time_t quarterEnd = (quarter + 1) * kEffectQuarterSeconds;
  if (quarter > scheduledQuarter) {
    scheduledQuarter = quarter;
    const time_t available = quarterEnd - now - kEffectEndMarginSeconds;
    effectDue = available > 0 ? now + random(available) : 0;
  }
  // Не повторяем эффект при коррекции часов назад и не догоняем пропущенные интервалы.
  if (quarter != scheduledQuarter || effectDue == 0 || now < effectDue) {
    return false;
  }
  effectDue = 0;
  return true;
}

struct GlitchState {
  int digitX[4];
  int topX, topY, bottomX, bottomY;
  bool topVisible, bottomVisible;
};

GlitchState glitchAt(uint32_t elapsed) {
  constexpr uint32_t kStepMs = 110;
  const uint32_t step = elapsed / kStepMs;
  GlitchState state = {};
  for (int i = 0; i < 4; ++i) {
    const uint32_t value = glitchHash(step, 10 + i);
    state.digitX[i] = (value & 7) == 0 ? static_cast<int>((value >> 3) % 7) - 3 : 0;
  }
  const uint32_t top = glitchHash(step, 1);
  const uint32_t bottom = glitchHash(step, 2);
  state.topX = static_cast<int>(top % 5) * 2 - 4;
  state.topY = static_cast<int>((top >> 4) % 5) * 2 - 4;
  state.bottomX = static_cast<int>(bottom % 5) * 2 - 4;
  state.bottomY = static_cast<int>((bottom >> 4) % 5) * 2 - 4;
  state.topVisible = ((top >> 8) % 7) != 0;
  state.bottomVisible = ((bottom >> 8) % 7) != 0;
  return state;
}

bool updateEffect(uint32_t nowMs, time_t now, const struct tm *localTime, bool forecastAvailable) {
  if (activeEffect == Effect::None) {
    const bool ready = CLOCK_EFFECTS_DEMO ? nowMs - demoPauseStartedMs >= 1500
                                        : localTime && randomEffectDue(now);
    if (!ready) {
      return false;
    }
    activeEffect = static_cast<Effect>(CLOCK_EFFECTS_DEMO ? nextDemoEffect : random(kEffectCount));
    nextDemoEffect = (nextDemoEffect + 1) % kEffectCount;
    effectStartedMs = nowMs;
    if (activeEffect == Effect::Television) {
      previousTvHeight = kScreenHeight;
      tvExpandCleared = false;
    }
  }
  const uint32_t elapsed = nowMs - effectStartedMs;
  if (elapsed >= kEffectLengths[static_cast<int>(activeEffect)]) {
    if (activeEffect == Effect::Television) {
      footerDirty = true;
    }
    lastRenderedMinute = -1;
    activeEffect = Effect::None;
    demoPauseStartedMs = nowMs;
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
  if (activeEffect == Effect::FallingDigits) {
    renderFallingDigits(digits, elapsed);
    return true;
  }
  if (activeEffect == Effect::ColonGlitch) {
    const GlitchState glitch = glitchAt(elapsed);
    renderDigits(digits, 0, glitch.digitX);
    if (glitch.topVisible) {
      face.fillCircle(160 + glitch.topX, 53 + glitch.topY, 6, TFT_WHITE);
    }
    if (glitch.bottomVisible) {
      face.fillCircle(160 + glitch.bottomX, 97 + glitch.bottomY, 6, TFT_WHITE);
    }
  } else {
    renderDigits(digits);
    face.fillCircle(160, 53, 6, TFT_WHITE);
    face.fillCircle(160, 97, 6, TFT_WHITE);
  }
  if (activeEffect == Effect::Television) {
    renderFooter(localTime, forecastAvailable);
    pushFaceRows(0, 0, kScreenHeight, kTimeColor);
  } else if (activeEffect == Effect::Rainbow) {
    drawRainbow(elapsed);
  } else {
    pushFaceRows(0, 0, kFaceHeight, kTimeColor);
  }
  return true;
}

void showWifiLogo() {
  if (wifiLogoVisible) return;
  face.fillSprite(TFT_BLACK);
  face.drawCircle(150, 88, 34, TFT_WHITE);
  face.drawCircle(150, 88, 33, TFT_WHITE);
  face.drawWideLine(150, 88, 150, 67, 4, TFT_WHITE, TFT_BLACK);
  face.drawWideLine(150, 88, 165, 95, 4, TFT_WHITE, TFT_BLACK);
  face.fillCircle(150, 88, 3, TFT_WHITE);
  // Дуги над точкой образуют значок Wi-Fi рядом с циферблатом.
  for (int radius : {10, 18, 26}) {
    face.drawArc(191, 71, radius, radius - 2, 135, 225, TFT_WHITE, TFT_BLACK);
  }
  face.fillCircle(191, 71, 3, TFT_WHITE);
  face.setTextDatum(MC_DATUM);
  face.setTextColor(TFT_WHITE, TFT_BLACK);
  face.drawString("Cuckoo Clock", kScreenWidth / 2, 159, 4);
  pushFaceRows(0, 0, kScreenHeight, kTimeColor);
  wifiLogoVisible = true;
}

void updateClock() {
  if (WiFi.status() != WL_CONNECTED) {
    showWifiLogo();
    return;
  }
  const bool restoringClock = wifiLogoVisible;
  if (restoringClock) {
    wifiLogoVisible = false;
    activeEffect = Effect::None;
    minuteTransition = false;
    lastRenderedMinute = -1;
    footerDirty = true;
    demoPauseStartedMs = millis();
  }
  const time_t now = time(nullptr);
  struct tm localTime;
  localtime_r(&now, &localTime);
  const bool valid = localTime.tm_year + 1900 >= 2024;
  const bool forecastAvailable = hasForecast && valid && now >= forecast.fetchedAt &&
                                 now - forecast.fetchedAt < 3600;
  const uint32_t nowMs = millis();
  const bool continuous = now >= lastClockSample && now - lastClockSample <= 1;
  lastClockSample = now;
  if (!restoringClock && updateEffect(nowMs, now, valid ? &localTime : nullptr, forecastAvailable)) {
    minuteTransition = false;
    return;
  }
  const time_t minuteKey = valid ? now / 60 : -2;
  const int dateKey = valid ? (localTime.tm_year + 1900) * 1000 + localTime.tm_yday : -2;

  const bool minuteChanged = minuteKey != lastRenderedMinute;
  if (minuteChanged) {
    minuteTransition = valid && continuous && lastRenderedMinute >= 0 &&
                       minuteKey == lastRenderedMinute + 1;
    transitionStartedMs = nowMs;
    lastRenderedMinute = minuteKey;
  }
  const bool colonVisible = valid && (localTime.tm_sec % 2 == 0);
  const uint32_t elapsed = nowMs - transitionStartedMs;
  if (minuteTransition && continuous && elapsed < kMinuteTransitionMs) {
    const int next = localTime.tm_hour * 60 + localTime.tm_min;
    const int previous = (next + 1439) % 1440;
    const float perDigitMs = kMinuteTransitionMs - 3 * kMinuteStaggerMs;
    face.setViewport(0, 0, kScreenWidth, kFaceHeight);
    face.fillRect(0, 0, kScreenWidth, kFaceHeight, TFT_BLACK);
    for (int i = 0; i < 4; ++i) {
      const int oldDigit = digitAt(previous, i);
      const int newDigit = digitAt(next, i);
      if (oldDigit == newDigit) {
        drawDigit(digitX[i], newDigit, i, 0);
        continue;
      }
      const float progress = clamp01(
          (static_cast<float>(elapsed) - i * kMinuteStaggerMs) / perDigitMs);
      drawMovingDigit(digitX[i], oldDigit, newDigit, progress);
    }
    face.resetViewport();
    if (colonVisible) {
      face.fillCircle(160, 53, 6, TFT_WHITE);
      face.fillCircle(160, 97, 6, TFT_WHITE);
    }
    pushFaceRows(0, 0, kFaceHeight, kTimeColor);
    lastColonVisible = colonVisible;
  } else if (minuteChanged || minuteTransition) {
    minuteTransition = false;
    drawTime(valid ? &localTime : nullptr);
    drawColon(colonVisible);
    lastColonVisible = colonVisible;
  } else if (static_cast<int>(colonVisible) != lastColonVisible) {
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
  struct tm localTime;
  localtime_r(&now, &localTime);
  // Не начинаем блокирующий HTTPS-запрос перед сменой минуты.
  if (localTime.tm_sec >= 45) {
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

void updateOta() {
  if (!otaStarted && WiFi.status() == WL_CONNECTED) {
    ArduinoOTA.setHostname("cuckoo-clock");
    ArduinoOTA.begin();
    otaStarted = true;
  }
  if (otaStarted) {
    ArduinoOTA.handle();
  }
}

}  // namespace

void setup() {
  display.init();
  display.setRotation(3);  // Горизонтально: 320 x 240.
  display.fillScreen(kBackground);
  face.setColorDepth(1);  // Полный кадр для эффекта телевизора занимает 9,6 КБ ОЗУ.
  face.createSprite(kScreenWidth, kScreenHeight);
  colon.setColorDepth(1);
  colon.createSprite(22, 76);  // Буфер двоеточия занимает около 210 байт.
  showWifiLogo();

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (hasWifiCredentials()) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
  // POSIX TZ: знак смещения обратный привычному; MSK-3 означает UTC+3.
  configTime("MSK-3", "pool.ntp.org", "time.google.com");
  randomSeed(ESP.getCycleCount() ^ micros());
  demoPauseStartedMs = millis();
  updateClock();
}

void loop() {
  const uint32_t now = millis();
  updateOta();
  if (hasWifiCredentials() && WiFi.status() != WL_CONNECTED &&
      now - lastReconnectMs >= kReconnectIntervalMs) {
    lastReconnectMs = now;
    WiFi.reconnect();
  }
  const uint32_t refreshInterval =
      (activeEffect != Effect::None || minuteTransition) ? kAnimationRefreshMs : kRefreshIntervalMs;
  if (now - lastRefreshMs >= refreshInterval) {
    lastRefreshMs = now;
    updateClock();
  }
  if (activeEffect == Effect::None && !minuteTransition) {
    updateWeather(now);
  }
}
