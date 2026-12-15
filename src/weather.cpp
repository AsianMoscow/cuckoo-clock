#include "weather.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <math.h>

namespace {

// Центр станицы Гостагаевской (Анапский район), не одноимённая ж/д станция.
constexpr char kForecastUrl[] =
    "https://api.open-meteo.com/v1/forecast?"
    "latitude=45.024044&longitude=37.502266"
    "&hourly=temperature_2m,weather_code"
    "&timezone=Europe%2FMoscow&timeformat=unixtime&forecast_days=2";

}  // namespace

bool fetchWeatherForecast(time_t now, WeatherForecast &forecast) {
  BearSSL::WiFiClientSecure client;
  // Запрашиваются только публичные метеоданные; пароль Wi-Fi не передаётся.
  client.setInsecure();
  HTTPClient http;
  http.useHTTP10(true);  // Поток JSON без chunked-кодирования.
  http.setTimeout(10000);
  if (!http.begin(client, kForecastUrl)) {
    Serial.println(F("Weather: begin failed"));
    return false;
  }
  const int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    Serial.printf("Weather: HTTP %d\n", httpCode);
    http.end();
    return false;
  }

  StaticJsonDocument<192> filter;
  filter["hourly"]["time"] = true;
  filter["hourly"]["temperature_2m"] = true;
  filter["hourly"]["weather_code"] = true;
  DynamicJsonDocument data(4096);
  const DeserializationError error = deserializeJson(
      data, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (error) {
    Serial.printf("Weather: JSON %s\n", error.c_str());
    return false;
  }

  JsonArray times = data["hourly"]["time"].as<JsonArray>();
  JsonArray temperatures = data["hourly"]["temperature_2m"].as<JsonArray>();
  JsonArray codes = data["hourly"]["weather_code"].as<JsonArray>();
  if (times.isNull() || temperatures.size() != times.size() || codes.size() != times.size()) {
    Serial.println(F("Weather: invalid hourly data"));
    return false;
  }

  const int64_t target = static_cast<int64_t>(now) + 3600;
  int bestIndex = -1;
  int64_t bestDistance = 3601;
  int64_t bestTime = 0;
  for (size_t i = 0; i < times.size(); ++i) {
    if (times[i].isNull() || temperatures[i].isNull() || codes[i].isNull()) {
      continue;
    }
    const int64_t hour = times[i].as<long>();
    const int64_t offset = hour - target;
    const int64_t distance = offset < 0 ? -offset : offset;
    if (distance < bestDistance || (distance == bestDistance && hour > bestTime)) {
      bestIndex = static_cast<int>(i);
      bestDistance = distance;
      bestTime = hour;
    }
  }
  if (bestIndex < 0 || bestDistance > 3600) {
    Serial.println(F("Weather: no suitable hour"));
    return false;
  }

  forecast.temperatureC = static_cast<int>(roundf(temperatures[bestIndex].as<float>()));
  forecast.code = codes[bestIndex].as<uint8_t>();
  forecast.fetchedAt = time(nullptr);
  return true;
}
