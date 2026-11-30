#ifndef WEATHER_H
#define WEATHER_H

#include <string>

// Current weather for wherever the board happens to be: the city is detected from the station's
// public address, so a new network is picked up by itself. Refreshed hourly, and immediately when
// that address changes.
void InitializeWeather();

// Returns false until the first successful fetch. Wind is in metres per second.
bool GetWeather(int& temp_c, int& wmo_code, float& wind_mps);

// City name reported by the location service, e.g. «Yekaterinburg»; empty until it is known.
std::string GetWeatherCity();

#endif  // WEATHER_H
