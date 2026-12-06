// Schedules for the Porch Lights relay.
// Stored as text, one schedule per line:
//   enabled|days|type|minutes|offset|label|cmds
//   enabled : 0 or 1
//   days    : bitmask, bit 0 = Sunday ... bit 6 = Saturday
//   type    : 0 = clock time, 1 = sunset, 2 = sunrise
//   minutes : clock time as minutes after midnight (type 0)
//   offset  : minutes before (-) or after (+) sunset/sunrise (types 1, 2)
//   label   : shown in the app
//   cmds    : commands to send, "id:hex;id:hex" (id is 0a or 0b)
#pragma once
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define SCHED_MAX 12
#define SCHED_CMDS_MAX 520

struct Sched {
  bool en;
  uint8_t days;
  uint8_t type;
  int16_t mins;
  int16_t off;
  char label[200];
  char cmds[SCHED_CMDS_MAX];
};

// Parses one line. Returns false if it is malformed.
static bool schedParse(const char* line, Sched& s) {
  char buf[SCHED_CMDS_MAX + 260];
  size_t n = strlen(line);
  if (n == 0 || n >= sizeof(buf)) return false;
  memcpy(buf, line, n + 1);
  char* f[7];
  int k = 0;
  char* p = buf;
  for (; k < 6; k++) {
    char* bar = strchr(p, '|');
    if (!bar) return false;
    *bar = 0; f[k] = p; p = bar + 1;
  }
  f[6] = p;  // cmds: the rest
  s.en = atoi(f[0]) != 0;
  s.days = (uint8_t)(atoi(f[1]) & 0x7F);
  s.type = (uint8_t)atoi(f[2]);
  s.mins = (int16_t)atoi(f[3]);
  s.off = (int16_t)atoi(f[4]);
  if (s.type > 2 || s.mins < 0 || s.mins >= 1440 || s.off < -720 || s.off > 720) return false;
  strncpy(s.label, f[5], sizeof(s.label) - 1); s.label[sizeof(s.label) - 1] = 0;
  if (strlen(f[6]) >= sizeof(s.cmds)) return false;
  strcpy(s.cmds, f[6]);
  return true;
}

// Minutes after midnight the schedule should fire today, or -1 if it can't
// (sun schedule with no location, or no sunset at this latitude).
static int schedTarget(const Sched& s, int sunrise, int sunset) {
  if (s.type == 0) return s.mins;
  int base = s.type == 1 ? sunset : sunrise;
  if (base < 0) return -1;
  return ((base + s.off) % 1440 + 1440) % 1440;
}

static int hexNib(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Calls emit(id, bytes, len) for each command. Returns the number sent, or -1 if malformed.
template <typename F>
static int schedEachCmd(const char* cmds, F emit) {
  int count = 0;
  const char* p = cmds;
  while (*p) {
    if (hexNib(p[0]) < 0 || hexNib(p[1]) < 0 || p[2] != ':') return -1;
    uint8_t id = (uint8_t)((hexNib(p[0]) << 4) | hexNib(p[1]));
    p += 3;
    uint8_t data[200];
    int n = 0;
    while (*p && *p != ';') {
      int a = hexNib(p[0]), b = p[1] ? hexNib(p[1]) : -1;
      if (a < 0 || b < 0 || n >= (int)sizeof(data)) return -1;
      data[n++] = (uint8_t)((a << 4) | b);
      p += 2;
    }
    if (n == 0) return -1;
    emit(id, data, n);
    count++;
    if (*p == ';') p++;
  }
  return count;
}

// Parses many lines into out[]. Returns count, or -1 (and sets *badLine) on error.
static int schedParseAll(const char* text, Sched* out, int max, int* badLine) {
  int count = 0, lineNo = 0;
  const char* p = text;
  while (*p) {
    const char* e = strchr(p, '\n');
    size_t n = e ? (size_t)(e - p) : strlen(p);
    lineNo++;
    if (n > 0 && !(n == 1 && p[0] == '\r')) {
      char line[SCHED_CMDS_MAX + 260];
      if (n >= sizeof(line)) { if (badLine) *badLine = lineNo; return -1; }
      memcpy(line, p, n); line[n] = 0;
      if (line[n - 1] == '\r') line[n - 1] = 0;
      if (count >= max || !schedParse(line, out[count])) { if (badLine) *badLine = lineNo; return -1; }
      if (schedEachCmd(out[count].cmds, [](uint8_t, const uint8_t*, int) {}) < 0) { if (badLine) *badLine = lineNo; return -1; }
      count++;
    }
    if (!e) break;
    p = e + 1;
  }
  return count;
}
