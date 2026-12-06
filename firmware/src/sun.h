#pragma once
#include <math.h>
// Sunrise/sunset ("Almanac for Computers" algorithm, official zenith 90.833 deg).
// Returns minutes after local midnight, or -1 if the sun doesn't rise/set that day.
static int sunMinutes(int year, int month, int day, double lat, double lon, bool rise, int utcOffsetMin) {
  const double D2R = M_PI / 180.0, R2D = 180.0 / M_PI;
  int N1 = (275 * month) / 9, N2 = (month + 9) / 12, N3 = 1 + (year - 4 * (year / 4) + 2) / 3;
  int N = N1 - (N2 * N3) + day - 30;
  double lngHour = lon / 15.0;
  double t = N + ((rise ? 6.0 : 18.0) - lngHour) / 24.0;
  double M = 0.9856 * t - 3.289;
  double L = M + 1.916 * sin(M * D2R) + 0.020 * sin(2 * M * D2R) + 282.634;
  L = fmod(L + 720.0, 360.0);
  double RA = R2D * atan(0.91764 * tan(L * D2R));
  RA = fmod(RA + 720.0, 360.0);
  RA += floor(L / 90.0) * 90.0 - floor(RA / 90.0) * 90.0;
  RA /= 15.0;
  double sinDec = 0.39782 * sin(L * D2R), cosDec = cos(asin(sinDec));
  double cosH = (cos(90.833 * D2R) - sinDec * sin(lat * D2R)) / (cosDec * cos(lat * D2R));
  if (cosH > 1 || cosH < -1) return -1;
  double H = rise ? 360.0 - R2D * acos(cosH) : R2D * acos(cosH);
  H /= 15.0;
  double T = H + RA - 0.06571 * t - 6.622;
  double UT = fmod(T - lngHour + 48.0, 24.0);
  int mins = (int)lround(UT * 60.0) + utcOffsetMin;
  return ((mins % 1440) + 1440) % 1440;
}
