#pragma once

#include <stdint.h>
#include <time.h>

struct WeatherForecast {
  int temperatureC;
  uint8_t code;
  time_t fetchedAt;
};

// Почасовой прогноз, ближайший к моменту now + 1 час.
bool fetchWeatherForecast(time_t now, WeatherForecast &forecast);
