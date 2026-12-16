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
constexpr uint32_t kWeatherRetryMs = 30UL * 1000UL;
uint32_t lastReconnectMs = 0;
uint32_t lastRefreshMs = 0;
uint32_t lastWeatherAttemptMs = 0;
time_t lastRenderedMinute = -1;
time_t lastClockSample = 0;
constexpr uint32_t kMinuteTransitionMs = 740;
constexpr uint32_t kMinuteStaggerMs = 22;
constexpr uint32_t kMinuteSegmentStaggerMs = 8;
constexpr uint32_t kMinuteFlashMs = 70;
constexpr uint32_t kMinuteMotionMs = kMinuteTransitionMs - 3 * kMinuteStaggerMs -
                                    3 * kMinuteSegmentStaggerMs - kMinuteFlashMs;
enum class MinuteAnimation : uint8_t { Magnetic, Flip, Reel, Scanner, Drops, Elastic };
constexpr int kMinuteAnimationCount = 6;
MinuteAnimation activeMinuteAnimation = MinuteAnimation::Magnetic;
bool minuteAnimationChosen = false;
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
bool otaActive = false;
ota_error_t otaLastError = OTA_AUTH_ERROR;
uint32_t otaReceived = 0;
uint32_t otaTotal = 0;
uint32_t otaShownTotal = 0;
int otaShownPercent = -1;
uint32_t otaLastDrawMs = 0;
uint32_t otaErrorUntilMs = 0;
bool otaErrorPending = false;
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

void chooseMinuteAnimation() {
  if (!minuteAnimationChosen) {
    minuteAnimationChosen = true;
    activeMinuteAnimation = MinuteAnimation::Magnetic;
    return;
  }
  const int current = static_cast<int>(activeMinuteAnimation);
  int next = random(kMinuteAnimationCount - 1);
  if (next >= current) ++next;
  activeMinuteAnimation = static_cast<MinuteAnimation>(next);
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

float easeOutBack(float value) {
  constexpr float kOvershoot = 1.2f;
  const float shifted = value - 1;
  return 1 + (kOvershoot + 1) * shifted * shifted * shifted +
         kOvershoot * shifted * shifted;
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
void drawPointedBar(float cx, float cy, float length, float ux, float uy, float scale = 1.0f,
                    float xScale = 1.0f, float xPivot = 0.0f) {
  if (scale <= 0.06f || fabsf(xScale) <= 0.04f) return;
  const float halfWidth = 6 * scale;
  const float tip = length * 0.5f * scale - scale;  // Небольшой отступ между концами сегментов.
  const float shoulder = tip > halfWidth ? tip - halfWidth : 0.0f;
  struct Point { int x, y; };
  const auto point = [&](float along, float across) -> Point {
    float x = cx + along * ux - across * uy;
    const float y = cy + along * uy + across * ux;
    if (xScale != 1.0f) {
      x = xPivot + (x - xPivot) * xScale;
    }
    return {static_cast<int>(lroundf(x)), static_cast<int>(lroundf(y))};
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

void drawMask(int x, int y, uint8_t mask) {
  for (int i = 0; i < 7; ++i) {
    if (!(mask & (1 << i))) continue;
    const Segment &seg = shapes[i];
    drawSegment(x + seg.x, y + seg.y, seg);
  }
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

void drawMagneticDigit(int x, int oldDigit, int newDigit, int position, float elapsedMs) {
  constexpr float kCoilMs = 80.0f;
  constexpr float kBurstEndMs = 320.0f;
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  const float centerX = x + 32.0f;
  const float centerY = 75.0f;
  for (int i = 0; i < 7; ++i) {
    const bool was = (oldMask & (1 << i)) != 0;
    const bool now = (newMask & (1 << i)) != 0;
    if (!was && !now) continue;
    const Segment &seg = shapes[i];
    const float baseCx = x + seg.x + seg.width / 2.0f;
    const float baseCy = seg.y + seg.height / 2.0f;
    const float baseLen = max(seg.width, seg.height);
    const float finalAngle = seg.height > seg.width ? HALF_PI : 0.0f;
    const uint32_t h = glitchHash(position * 8 + i, 101);
    const float delayMs = static_cast<float>((h >> 24) & 3) * kMinuteSegmentStaggerMs;
    const float t = elapsedMs - delayMs;
    if (t <= 0) {
      if (was) drawPointedBar(baseCx, baseCy, baseLen, cosf(finalAngle), sinf(finalAngle));
      continue;
    }
    const float dx = baseCx - centerX;
    const float dy = baseCy - centerY;
    const float distance = sqrtf(dx * dx + dy * dy);
    const float radialX = distance > 0.001f ? dx / distance : 0.0f;
    const float radialY = distance > 0.001f ? dy / distance : 0.0f;
    const float baseAngle = atan2f(dy, dx);
    const float burstAngle = baseAngle +
        (static_cast<float>((h >> 8) & 15) - 7.5f) * 0.045f - 0.15f;
    const float burstX = cosf(burstAngle);
    const float burstY = sinf(burstAngle);
    const float burstRadius = 52.0f + static_cast<float>(h % 43);
    const float spinDirection = ((h >> 16) & 1) ? 1.0f : -1.0f;
    const float spinAmount = (2.0f + static_cast<float>((h >> 17) & 7) * 0.11f) * spinDirection;
    const float coilX = -radialX * 5.0f;
    const float coilY = -radialY * 5.0f;

    if (t < kCoilMs) {
      if (!was) continue;
      const float coil = easeInOut(t / kCoilMs);
      drawPointedBar(baseCx + coilX * coil, baseCy + coilY * coil, baseLen,
                     cosf(finalAngle), sinf(finalAngle));
      continue;
    }

    if (t < kBurstEndMs) {
      const float burst = easeOutCubic(clamp01((t - kCoilMs) / (kBurstEndMs - kCoilMs)));
      if (was && now) {
        const float bump = 9.0f * burst;
        const float angle = finalAngle + spinDirection * 0.45f * burst;
        drawPointedBar(baseCx + coilX + burstX * bump, baseCy + coilY + burstY * bump,
                       baseLen, cosf(angle), sinf(angle));
      } else if (was) {
        const float radius = burstRadius * burst;
        const float scale = 1.0f - easeInOut(burst);
        const float angle = finalAngle + spinAmount * burst;
        drawPointedBar(baseCx + coilX + burstX * radius, baseCy + coilY + burstY * radius,
                       baseLen, cosf(angle), sinf(angle), scale);
      } else {
        const float radius = burstRadius * burst * 0.55f;
        const float scale = min(1.0f, burst * 1.25f);
        const float angle = finalAngle + spinAmount * burst;
        drawPointedBar(baseCx + burstX * radius, baseCy + burstY * radius, baseLen,
                       cosf(angle), sinf(angle), scale);
      }
      continue;
    }

    if (was && !now) continue;
    const float u = clamp01((t - kBurstEndMs) / (kMinuteMotionMs - kBurstEndMs));
    const float spring = easeOutBack(u);
    if (was && now) {
      const float endOffsetX = coilX + burstX * 9.0f;
      const float endOffsetY = coilY + burstY * 9.0f;
      const float endAngle = finalAngle + spinDirection * 0.45f;
      const float angle = finalAngle + (endAngle - finalAngle) * (1 - spring);
      drawPointedBar(baseCx + endOffsetX * (1 - spring),
                     baseCy + endOffsetY * (1 - spring),
                     baseLen, cosf(angle), sinf(angle));
    } else {
      const float startRadius = burstRadius * 0.55f;
      const float startX = baseCx + burstX * startRadius;
      const float startY = baseCy + burstY * startRadius;
      const float vx = baseCx - startX;
      const float vy = baseCy - startY;
      const float length = sqrtf(vx * vx + vy * vy);
      float nx = 0.0f;
      float ny = 0.0f;
      if (length > 0.001f) {
        nx = -vy / length;
        ny = vx / length;
      }
      const float bend = (26.0f + static_cast<float>(h & 15)) *
                         (((h >> 21) & 1) ? 1.0f : -1.0f);
      const float controlX = (startX + baseCx) * 0.5f + nx * bend;
      const float controlY = (startY + baseCy) * 0.5f + ny * bend;
      const float left = 1 - spring;
      const float cx = left * left * startX + 2 * left * spring * controlX +
                       spring * spring * baseCx;
      const float cy = left * left * startY + 2 * left * spring * controlY +
                       spring * spring * baseCy;
      const float startAngle = finalAngle + spinAmount;
      const float angle = startAngle + (finalAngle - startAngle) * easeOutCubic(u);
      drawPointedBar(cx, cy, baseLen, cosf(angle), sinf(angle));
    }
  }

  // Короткие искры, разлетающиеся от цифры в фазе взрыва.
  constexpr float kSparkEndMs = 390.0f;
  if (elapsedMs > kCoilMs && elapsedMs < kSparkEndMs) {
    const float sparkProgress = (elapsedMs - kCoilMs) / (kSparkEndMs - kCoilMs);
    const float spread = easeOutCubic(sparkProgress);
    for (int k = 0; k < 4; ++k) {
      const uint32_t sparkHash = glitchHash(position * 7 + k, 777);
      const float angle = static_cast<float>(sparkHash & 0xFF) * (2 * PI / 256.0f);
      const float radius = (24.0f + static_cast<float>((sparkHash >> 8) & 31) * 2.0f) * spread;
      const int px = static_cast<int>(lroundf(centerX + cosf(angle) * radius));
      const int py = static_cast<int>(lroundf(centerY - 12.0f + sinf(angle) * radius * 0.85f));
      const int dotRadius = static_cast<int>(lroundf(3.0f * (1 - sparkProgress)));
      if (dotRadius >= 1) {
        face.fillCircle(px, py, dotRadius, TFT_WHITE);
      }
    }
  }
}

void drawScaledXMask(int x, uint8_t mask, float scaleX, float pivotX) {
  for (int i = 0; i < 7; ++i) {
    if (!(mask & (1 << i))) continue;
    const Segment &seg = shapes[i];
    const bool vertical = seg.height > seg.width;
    const float cx = x + seg.x + seg.width / 2.0f;
    const float cy = seg.y + seg.height / 2.0f;
    const float length = max(seg.width, seg.height);
    drawPointedBar(cx, cy, length, vertical ? 0.0f : 1.0f, vertical ? 1.0f : 0.0f,
                   1.0f, scaleX, pivotX);
  }
}

// «Перекидное табло»: каждый разряд переворачивается вокруг вертикальной оси.
void drawFlipDigit(int x, int oldDigit, int newDigit, float elapsedMs) {
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  if (oldDigit == newDigit) {
    drawMask(x, 0, newMask);
    return;
  }
  constexpr float kFlipOutMs = 210.0f;
  constexpr float kFlipInMs = 280.0f;
  const float centerX = x + 32.0f;
  if (elapsedMs <= 0.0f) {
    drawMask(x, 0, oldMask);
    return;
  }
  const auto drawEdge = [&]() {
    face.fillRect(static_cast<int>(lroundf(centerX)) - 1, 8, 2, 134, TFT_WHITE);
  };
  if (elapsedMs < kFlipOutMs) {
    const float scaleX = cosf(easeInOut(elapsedMs / kFlipOutMs) * HALF_PI);
    if (scaleX <= 0.07f) {
      drawEdge();
    } else {
      drawScaledXMask(x, oldMask, scaleX, centerX);
    }
    return;
  }
  if (elapsedMs < kFlipOutMs + kFlipInMs) {
    const float scaleX = easeOutBack((elapsedMs - kFlipOutMs) / kFlipInMs);
    if (scaleX <= 0.07f) {
      drawEdge();
    } else {
      drawScaledXMask(x, newMask, scaleX, centerX);
    }
    return;
  }
  drawMask(x, 0, newMask);
}

// «Барабан»: старые цифры уходят вверх, новые въезжают снизу с отскоком.
void drawReelDigit(int x, int oldDigit, int newDigit, float elapsedMs) {
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  if (oldDigit == newDigit) {
    drawMask(x, 0, newMask);
    return;
  }
  constexpr float kReelMs = 540.0f;
  constexpr float kReelTravel = 166.0f;
  if (elapsedMs <= 0.0f) {
    drawMask(x, 0, oldMask);
    return;
  }
  if (elapsedMs >= kReelMs) {
    drawMask(x, 0, newMask);
    return;
  }
  const float motion = easeOutBack(clamp01(elapsedMs / kReelMs));
  const int oldY = static_cast<int>(lroundf(-kReelTravel * motion));
  const int newY = static_cast<int>(lroundf(kReelTravel * (1.0f - motion)));
  drawMask(x, oldY, oldMask);
  drawMask(x, newY, newMask);
}

constexpr float kScannerSweepMs = 520.0f;

float scannerFrontX(float elapsedMs) {
  const float sweep = easeInOut(clamp01(elapsedMs / kScannerSweepMs));
  return -4.0f + (static_cast<float>(kScreenWidth) + 8.0f) * sweep;
}

void drawScannerBeam(float elapsedMs) {
  if (elapsedMs <= 0.0f || elapsedMs >= kScannerSweepMs) return;
  const int fx = static_cast<int>(lroundf(scannerFrontX(elapsedMs)));
  if (fx < 0 || fx >= kScreenWidth) return;
  for (int y = 8; y < kFaceHeight - 6; y += 16) {
    face.fillRect(fx, y, 2, 7, TFT_WHITE);
  }
}

// «Сканер»: фронт идёт слева направо, старые сегменты остаются справа,
// новые проявляются слева и слегка опускаются на место.
void drawScannerDigit(int x, int oldDigit, int newDigit, float elapsedMs) {
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  if (oldDigit == newDigit || elapsedMs <= 0.0f) {
    face.setViewport(0, 0, kScreenWidth, kFaceHeight);
    drawMask(x, 0, oldMask);
    return;
  }
  const float front = scannerFrontX(elapsedMs);
  const float left = static_cast<float>(x);
  const float right = static_cast<float>(x + 64);
  face.setViewport(0, 0, kScreenWidth, kFaceHeight);
  if (front <= left) {
    drawMask(x, 0, oldMask);
    return;
  }
  if (front >= right) {
    drawMask(x, 0, newMask);
    return;
  }
  const int split = static_cast<int>(floorf(front));
  const int newWidth = max(0, min(64, split - x));
  const int oldStart = split + 1;
  const int oldWidth = max(0, min(64, x + 64 - oldStart));
  const float localProgress = clamp01((front - left) / (right - left));
  const int newOffsetY = static_cast<int>(lroundf(-18.0f * (1.0f - easeOutBack(localProgress))));
  if (newWidth > 0) {
    face.setViewport(x, 0, newWidth, kFaceHeight);
    drawMask(x, newOffsetY, newMask);
  }
  if (oldWidth > 0) {
    face.setViewport(oldStart, 0, oldWidth, kFaceHeight);
    drawMask(x, 0, oldMask);
  }
}

// «Капли»: старые сегменты стекают вниз, новые снова конденсируются сверху.
void drawDropsDigit(int x, int oldDigit, int newDigit, int position, float elapsedMs) {
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  if (oldDigit == newDigit) {
    drawMask(x, 0, newMask);
    return;
  }
  constexpr float kMeltMs = 200.0f;
  constexpr float kPauseMs = 25.0f;
  constexpr float kFallMs = 140.0f;
  constexpr float kFormMs = 170.0f;
  constexpr float kDropsEndMs = 580.0f;
  if (elapsedMs <= 0.0f) {
    drawMask(x, 0, oldMask);
    return;
  }
  if (elapsedMs >= kDropsEndMs) {
    drawMask(x, 0, newMask);
    return;
  }

  if (elapsedMs < kMeltMs) {
    const float u = elapsedMs / kMeltMs;
    const float ease = easeInOut(u);
    for (int i = 0; i < 7; ++i) {
      if (!(oldMask & (1 << i))) continue;
      const Segment &seg = shapes[i];
      const bool vertical = seg.height > seg.width;
      const float cx = x + seg.x + seg.width / 2.0f;
      const float cy = seg.y + seg.height / 2.0f;
      const float length = max(seg.width, seg.height);
      const float angle = vertical ? HALF_PI : 0.0f;
      const float h = static_cast<float>(glitchHash(position * 8 + i, 211) & 0xFF) / 255.0f - 0.5f;
      const float wobble = sinf(u * PI * 2.0f + h * 6.0f) * 3.0f * u;
      const float fall = 46.0f * u * u;
      const float scale = 1.0f - 0.72f * ease;
      drawPointedBar(cx + wobble, cy + fall, length, cosf(angle), sinf(angle), scale);
      if (u > 0.4f) {
        const float drop = (u - 0.4f) / 0.6f;
        face.fillCircle(static_cast<int>(lroundf(cx + wobble)),
                        static_cast<int>(lroundf(cy + fall + 8.0f + 22.0f * drop * drop)),
                        static_cast<int>(lroundf(4.5f - 1.5f * drop)), TFT_WHITE);
      }
    }
    return;
  }

  if (elapsedMs < kMeltMs + kPauseMs) {
    return;
  }

  const float tNew = elapsedMs - kMeltMs - kPauseMs;
  for (int i = 0; i < 7; ++i) {
    if (!(newMask & (1 << i))) continue;
    const uint32_t h = glitchHash(position * 8 + i, 313);
    const float delayMs = static_cast<float>(shapes[i].y) * 0.18f +
                          static_cast<float>((h >> 16) & 3) * 2.5f;
    const float t = tNew - delayMs;
    if (t <= 0.0f) continue;
    const Segment &seg = shapes[i];
    const bool vertical = seg.height > seg.width;
    const float cx = x + seg.x + seg.width / 2.0f;
    const float cy = seg.y + seg.height / 2.0f;
    const float length = max(seg.width, seg.height);
    const float angle = vertical ? HALF_PI : 0.0f;
    const float ux = cosf(angle);
    const float uy = sinf(angle);
    if (t < kFallMs) {
      const float u = t / kFallMs;
      const float startY = max(-10.0f, cy - 58.0f);
      const float y = startY + (cy - startY) * (u * u);
      const float wobble = sinf(u * PI * 2.0f + static_cast<float>(h & 0x0F)) * 2.5f * (1.0f - u);
      const float radius = 4.0f + 1.8f * u;
      const float px = cx + wobble;
      face.fillCircle(static_cast<int>(lroundf(px)), static_cast<int>(lroundf(y)),
                      static_cast<int>(lroundf(radius)), TFT_WHITE);
      const int tailRadius = static_cast<int>(lroundf(radius * 0.55f));
      if (tailRadius >= 1 && u > 0.15f) {
        face.fillCircle(static_cast<int>(lroundf(px)),
                        static_cast<int>(lroundf(y - radius * 1.7f)), tailRadius, TFT_WHITE);
      }
    } else if (t < kFallMs + kFormMs) {
      const float u = (t - kFallMs) / kFormMs;
      const float spring = easeOutBack(u);
      const float scale = 0.3f + 0.7f * spring;
      const float lengthFactor = 0.25f + 0.75f * spring;
      drawPointedBar(cx, cy, length * lengthFactor, ux, uy, scale);
      if (u < 0.35f) {
        const float dropFade = 1.0f - u / 0.35f;
        face.fillCircle(static_cast<int>(lroundf(cx)), static_cast<int>(lroundf(cy)),
                        static_cast<int>(lroundf(2.0f + 3.5f * dropFade)), TFT_WHITE);
      }
    } else {
      drawPointedBar(cx, cy, length, ux, uy);
    }
  }
}

// «Резинка»: сегменты упруго перетекают из старых позиций в новые и фиксируются.
void drawElasticDigit(int x, int oldDigit, int newDigit, int position, float elapsedMs) {
  const uint8_t oldMask = segments[oldDigit];
  const uint8_t newMask = segments[newDigit];
  if (oldDigit == newDigit) {
    drawMask(x, 0, newMask);
    return;
  }
  constexpr float kElasticMs = 540.0f;
  constexpr float kDroopMs = 480.0f;
  if (elapsedMs <= 0.0f) {
    drawMask(x, 0, oldMask);
    return;
  }
  if (elapsedMs >= kElasticMs + 24.0f) {
    drawMask(x, 0, newMask);
    return;
  }
  const uint8_t oldOnly = oldMask & ~newMask;
  const uint8_t newOnly = newMask & ~oldMask;
  const uint8_t shared = oldMask & newMask;

  int sourceForNew[7];
  bool oldUsed[7] = {};
  for (int i = 0; i < 7; ++i) sourceForNew[i] = -1;
  for (int i = 0; i < 7; ++i) {
    if (!(newOnly & (1 << i))) continue;
    int best = -1;
    int bestDistance = INT_MAX;
    const int targetX = shapes[i].x + shapes[i].width / 2;
    const int targetY = shapes[i].y + shapes[i].height / 2;
    for (int j = 0; j < 7; ++j) {
      if (!(oldOnly & (1 << j)) || oldUsed[j]) continue;
      const int dx = targetX - (shapes[j].x + shapes[j].width / 2);
      const int dy = targetY - (shapes[j].y + shapes[j].height / 2);
      const int distance = dx * dx + dy * dy;
      if (distance < bestDistance) {
        bestDistance = distance;
        best = j;
      }
    }
    if (best >= 0) {
      sourceForNew[i] = best;
      oldUsed[best] = true;
    }
  }

  const float digitCenterX = x + 32.0f;
  const float digitCenterY = 75.0f;

  for (int i = 0; i < 7; ++i) {
    if (!(shared & (1 << i))) continue;
    const Segment &seg = shapes[i];
    const float h = static_cast<float>(glitchHash(position * 8 + i, 401) & 0xFF) / 255.0f;
    const float t = elapsedMs - h * 18.0f;
    if (t <= 0.0f) {
      drawSegment(x + seg.x, seg.y, seg);
      continue;
    }
    const float u = clamp01(t / 420.0f);
    const bool vertical = seg.height > seg.width;
    const float cx = x + seg.x + seg.width / 2.0f;
    const float cy = seg.y + seg.height / 2.0f;
    const float length = max(seg.width, seg.height);
    const float angle = vertical ? HALF_PI : 0.0f;
    const float wave = sinf(u * PI * 3.0f) * (1.0f - u) * 3.0f;
    const float scale = 1.0f + 0.08f * sinf(u * PI * 4.0f) * (1.0f - u);
    drawPointedBar(cx + (vertical ? wave : 0.0f), cy + (vertical ? 0.0f : wave),
                   length, cosf(angle), sinf(angle), scale);
  }

  for (int i = 0; i < 7; ++i) {
    if (!(newOnly & (1 << i))) continue;
    const Segment &target = shapes[i];
    const uint32_t h = glitchHash(position * 8 + i, 419);
    const float t = elapsedMs - static_cast<float>((h >> 24) & 3) * 6.0f;
    if (t <= 0.0f) continue;
    const float endCx = x + target.x + target.width / 2.0f;
    const float endCy = target.y + target.height / 2.0f;
    const float endLen = max(target.width, target.height);
    const float endAngle = target.height > target.width ? HALF_PI : 0.0f;
    const int sourceIndex = sourceForNew[i];
    if (sourceIndex >= 0) {
      const Segment &start = shapes[sourceIndex];
      const float startCx = x + start.x + start.width / 2.0f;
      const float startCy = start.y + start.height / 2.0f;
      const float startLen = max(start.width, start.height);
      const float startAngle = start.height > start.width ? HALF_PI : 0.0f;
      const float u = clamp01(t / kElasticMs);
      const float spring = easeOutBack(u);
      const float cx = startCx + (endCx - startCx) * spring;
      const float cy = startCy + (endCy - startCy) * spring;
      const float angle = startAngle + (endAngle - startAngle) * spring;
      const float stretchWave = sinf(u * PI);
      const float length = (startLen + (endLen - startLen) * spring) * (1.0f + 0.38f * stretchWave);
      const float scale = 1.0f - 0.18f * stretchWave;
      const float dx = endCx - startCx;
      const float dy = endCy - startCy;
      const float distance = sqrtf(dx * dx + dy * dy);
      float nx = 0.0f;
      float ny = 0.0f;
      if (distance > 0.001f) {
        nx = -dy / distance;
        ny = dx / distance;
      }
      const float wobble = sinf(u * PI * 3.0f) * (1.0f - u) * 6.0f;
      drawPointedBar(cx + nx * wobble, cy + ny * wobble, length,
                     cosf(angle), sinf(angle), scale);
    } else {
      const float u = clamp01(t / 430.0f);
      const float spring = easeOutBack(u);
      if (spring <= 0.06f) continue;
      const float reached = clamp01(spring);
      const float cx = digitCenterX + (endCx - digitCenterX) * reached;
      const float cy = digitCenterY + (endCy - digitCenterY) * reached;
      const float length = endLen * (0.35f + 0.65f * reached);
      const float scale = 0.35f + 0.65f * min(1.0f, spring);
      drawPointedBar(cx, cy, length, cosf(endAngle), sinf(endAngle), scale);
    }
  }

  for (int i = 0; i < 7; ++i) {
    if (!(oldOnly & (1 << i)) || oldUsed[i]) continue;
    const Segment &seg = shapes[i];
    const uint32_t h = glitchHash(position * 8 + i, 431);
    const float t = elapsedMs - static_cast<float>((h >> 24) & 3) * 6.0f;
    if (t <= 0.0f) {
      drawSegment(x + seg.x, seg.y, seg);
      continue;
    }
    const float u = clamp01(t / kDroopMs);
    const float scale = 1.0f - easeInOut(u);
    if (scale <= 0.06f) continue;
    const bool vertical = seg.height > seg.width;
    const float cx = x + seg.x + seg.width / 2.0f;
    const float cy = seg.y + seg.height / 2.0f + 34.0f * u * u;
    const float angle = vertical ? HALF_PI : 0.0f;
    drawPointedBar(cx, cy, max(seg.width, seg.height), cosf(angle), sinf(angle), scale);
  }
}

void drawMinuteDigit(MinuteAnimation animation, int x, int oldDigit, int newDigit,
                     int position, float elapsedMs) {
  const float staggered = elapsedMs - position * kMinuteStaggerMs;
  switch (animation) {
    case MinuteAnimation::Magnetic:
      drawMagneticDigit(x, oldDigit, newDigit, position, staggered);
      break;
    case MinuteAnimation::Flip:
      drawFlipDigit(x, oldDigit, newDigit, staggered);
      break;
    case MinuteAnimation::Reel:
      drawReelDigit(x, oldDigit, newDigit, staggered);
      break;
    case MinuteAnimation::Scanner:
      drawScannerDigit(x, oldDigit, newDigit, elapsedMs);
      break;
    case MinuteAnimation::Drops:
      drawDropsDigit(x, oldDigit, newDigit, position, staggered);
      break;
    case MinuteAnimation::Elastic:
      drawElasticDigit(x, oldDigit, newDigit, position, staggered);
      break;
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
  constexpr int kColonY[] = {53, 97};
  constexpr uint32_t kColonFallDelayMs[] = {90, 140};
  constexpr uint32_t kColonAssembleDelayMs[] = {50, 110};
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
      for (int k = 0; k < 2; ++k) {
        const float u = clamp01((static_cast<float>(elapsed) - kColonFallDelayMs[k]) /
                                static_cast<float>(kFallMs - 140));
        const float fall = kFallDistance * u * u;
        const int drift = static_cast<int>(fall * (k == 0 ? -0.12f : 0.12f));
        face.fillCircle(160 + drift, kColonY[k] + static_cast<int>(fall), 6, TFT_WHITE);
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
    for (int k = 0; k < 2; ++k) {
      const float u = clamp01((static_cast<float>(rel) - kColonAssembleDelayMs[k]) /
                              static_cast<float>(kAssembleMs));
      const float startOffset = -static_cast<float>(kColonY[k] + 6 + 8);
      const int y = kColonY[k] + static_cast<int>(lroundf(startOffset * (1 - easeOutCubic(u))));
      face.fillCircle(160, y, 6, TFT_WHITE);
    }
  }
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
  constexpr int kChunkRows = 16;
  constexpr int kStride = kScreenWidth / 8;
  uint8_t chunk[kStride * kChunkRows];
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
    if (minuteTransition) {
      chooseMinuteAnimation();
    }
  }
  const bool colonVisible = valid && (localTime.tm_sec % 2 == 0);
  const uint32_t elapsed = nowMs - transitionStartedMs;
  if (minuteTransition && continuous && elapsed < kMinuteTransitionMs) {
    const int next = localTime.tm_hour * 60 + localTime.tm_min;
    const int previous = (next + 1439) % 1440;
    face.setViewport(0, 0, kScreenWidth, kFaceHeight);
    face.fillRect(0, 0, kScreenWidth, kFaceHeight, TFT_BLACK);
    for (int i = 0; i < 4; ++i) {
      if (activeMinuteAnimation == MinuteAnimation::Reel) {
        face.setViewport(digitX[i] - 3, 0, 70, kFaceHeight);
      }
      drawMinuteDigit(activeMinuteAnimation, digitX[i], digitAt(previous, i),
                      digitAt(next, i), i, static_cast<float>(elapsed));
    }
    face.resetViewport();
    if (activeMinuteAnimation == MinuteAnimation::Scanner) {
      drawScannerBeam(static_cast<float>(elapsed));
    }
    if (colonVisible) {
      face.fillCircle(160, 53, 6, TFT_WHITE);
      face.fillCircle(160, 97, 6, TFT_WHITE);
    }
    const uint16_t color =
        elapsed >= kMinuteTransitionMs - kMinuteFlashMs ? TFT_WHITE : kTimeColor;
    pushFaceRows(0, 0, kFaceHeight, color);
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
  Serial.printf("Weather: fetching, heap %u\n", ESP.getFreeHeap());
  WeatherForecast next;
  lastWeatherSucceeded = fetchWeatherForecast(now, next);
  if (lastWeatherSucceeded) {
    forecast = next;
    hasForecast = true;
    footerDirty = true;
    Serial.printf("Weather: %+dC, code %u, heap %u\n", forecast.temperatureC,
                  static_cast<unsigned>(forecast.code), ESP.getFreeHeap());
  } else {
    Serial.printf("Weather: failed, heap %u\n", ESP.getFreeHeap());
  }
  updateClock();
}

constexpr int kOtaBarX = 40;
constexpr int kOtaBarY = 96;
constexpr int kOtaBarW = 240;
constexpr int kOtaBarH = 28;
constexpr int kOtaInnerX = kOtaBarX + 3;
constexpr int kOtaInnerY = kOtaBarY + 3;
constexpr int kOtaInnerW = kOtaBarW - 6;
constexpr int kOtaInnerH = kOtaBarH - 6;
constexpr int kOtaPercentY = 152;
constexpr int kOtaInfoY = 194;

void drawOtaPercent(int percent) {
  char text[8];
  snprintf(text, sizeof(text), "%d%%", percent);
  display.fillRect(80, kOtaPercentY - 18, kScreenWidth - 160, 36, kBackground);
  display.setFreeFont(&FreeSansBold12pt7b);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_WHITE, kBackground);
  display.drawString(text, kScreenWidth / 2, kOtaPercentY);
}

void drawOtaInfoText(const char *text) {
  display.fillRect(30, kOtaInfoY - 12, kScreenWidth - 60, 26, kBackground);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_WHITE, kBackground);
  display.drawString(text, kScreenWidth / 2, kOtaInfoY, 2);
}

void drawOtaStartScreen() {
  display.fillScreen(kBackground);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_WHITE, kBackground);
  display.drawString("OTA UPDATE", kScreenWidth / 2, 62, 4);
  display.drawRect(kOtaBarX, kOtaBarY, kOtaBarW, kOtaBarH, kTimeColor);
  display.drawRect(kOtaBarX + 1, kOtaBarY + 1, kOtaBarW - 2, kOtaBarH - 2, kTimeColor);
  display.setFreeFont(&FreeSansBold12pt7b);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_WHITE, kBackground);
  display.drawString("0%", kScreenWidth / 2, kOtaPercentY);
  drawOtaInfoText("0 KB");
}

void drawOtaProgressUi(uint32_t received, uint32_t total) {
  const uint64_t scaled = total > 0
      ? static_cast<uint64_t>(received) * 100 / total : 0;
  const int percent = scaled > 100 ? 100 : static_cast<int>(scaled);
  const int previous = otaShownPercent;
  const int filled = kOtaInnerW * percent / 100;
  if (previous < 0 || percent < previous) {
    display.fillRect(kOtaInnerX, kOtaInnerY, kOtaInnerW, kOtaInnerH, kBackground);
    if (filled > 0) {
      display.fillRect(kOtaInnerX, kOtaInnerY, filled, kOtaInnerH, kTimeColor);
    }
    drawOtaPercent(percent);
  } else if (percent > previous) {
    const int previousFilled = kOtaInnerW * previous / 100;
    if (filled > previousFilled) {
      display.fillRect(kOtaInnerX + previousFilled, kOtaInnerY,
                       filled - previousFilled, kOtaInnerH, kTimeColor);
    }
    drawOtaPercent(percent);
  }
  char info[32];
  snprintf(info, sizeof(info), "%u / %u KB",
           static_cast<unsigned>((received + 512) / 1024),
           static_cast<unsigned>((total + 512) / 1024));
  drawOtaInfoText(info);
  otaShownPercent = percent;
  otaShownTotal = total;
  otaLastDrawMs = millis();
}

void onOtaStart() {
  otaActive = true;
  otaReceived = 0;
  otaTotal = 0;
  otaShownPercent = 0;
  otaShownTotal = 0;
  otaLastDrawMs = millis();
  activeEffect = Effect::None;
  minuteTransition = false;
  drawOtaStartScreen();
}

void onOtaProgress(unsigned int progress, unsigned int total) {
  if (!otaActive) return;
  otaReceived = progress;
  otaTotal = total;
  const uint32_t now = millis();
  const uint64_t scaled = total > 0
      ? static_cast<uint64_t>(progress) * 100 / total : 0;
  const int percent = scaled > 100 ? 100 : static_cast<int>(scaled);
  const bool totalChanged = total != otaShownTotal;
  const bool percentChanged = percent != otaShownPercent;
  if (!totalChanged && !percentChanged && now - otaLastDrawMs < 500) {
    return;
  }
  if (!totalChanged && now - otaLastDrawMs < 80) {
    return;
  }
  drawOtaProgressUi(progress, total);
}

void onOtaEnd() {
  if (!otaActive) return;
  drawOtaProgressUi(otaTotal, otaTotal);
  drawOtaInfoText("REBOOTING...");
}

void onOtaError(ota_error_t error) {
  otaActive = false;
  otaLastError = error;
  otaErrorPending = true;
  otaErrorUntilMs = millis() + 2500;
  display.fillScreen(kBackground);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_RED, kBackground);
  display.drawString("OTA ERROR", kScreenWidth / 2, 92, 4);
  display.setFreeFont(&FreeSansBold12pt7b);
  display.setTextDatum(MC_DATUM);
  display.setTextColor(TFT_WHITE, kBackground);
  char text[24];
  snprintf(text, sizeof(text), "Code %d", static_cast<int>(error));
  display.drawString(text, kScreenWidth / 2, 136);
  display.drawString("Returning to clock", kScreenWidth / 2, 180, 2);
}

void restoreClockAfterOta() {
  wifiLogoVisible = false;
  activeEffect = Effect::None;
  minuteTransition = false;
  lastRenderedMinute = -1;
  lastRenderedDate = -1;
  lastColonVisible = -1;
  lastClockSample = 0;
  lastForecastAvailable = false;
  footerDirty = true;
  demoPauseStartedMs = millis();
  lastRefreshMs = 0;
  updateClock();
}

void updateOta() {
  if (!otaStarted && WiFi.status() == WL_CONNECTED) {
    ArduinoOTA.setHostname("cuckoo-clock");
    ArduinoOTA.onStart(onOtaStart);
    ArduinoOTA.onProgress(onOtaProgress);
    ArduinoOTA.onEnd(onOtaEnd);
    ArduinoOTA.onError(onOtaError);
    ArduinoOTA.begin();
    otaStarted = true;
  }
  if (otaStarted) {
    ArduinoOTA.handle();
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  Serial.printf("\nCuckoo clock boot, heap %u\n", ESP.getFreeHeap());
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
  if (otaErrorPending) {
    if (static_cast<int32_t>(now - otaErrorUntilMs) < 0) {
      return;
    }
    otaErrorPending = false;
    restoreClockAfterOta();
  }
  if (otaActive) {
    return;
  }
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
