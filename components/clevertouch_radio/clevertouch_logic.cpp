#include "clevertouch_logic.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace esphome::clevertouch_radio {

const char *const DAYS[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};

// ---------------------------------------------------------------------------
// Units

static bool g_fahrenheit = false;
void set_unit_fahrenheit(bool f) { g_fahrenheit = f; }
bool unit_fahrenheit() { return g_fahrenheit; }

int c_to_f10(float c) {
  int s = (int) lroundf(c * 18.0f) + 320;
  if (fabsf(c - floorf(c) - 0.5f) < 0.01f)
    s += 1;
  return s;
}

float f10_to_c(int f) { return (f / 10.0f - 32.0f) * 5.0f / 9.0f; }
float round_half(float c) { return roundf(c * 2) / 2; }

uint8_t level_of_set(int set) { return (uint8_t) std::max(10, std::min(60, (int) lroundf(f10_to_c(set) * 2))); }

float shown_temp(int f10) { return g_fahrenheit ? roundf(f10 / 10.0f) : round_half(f10_to_c(f10)); }

static bool g_12h = false;
void set_time_12h(bool on) { g_12h = on; }
bool time_12h() { return g_12h; }

std::string format_time(int minute_of_day) {
  char buf[24];
  unsigned md = (unsigned) (((minute_of_day % 1440) + 1440) % 1440);
  unsigned h = md / 60, m = md % 60;
  if (g_12h)
    snprintf(buf, sizeof(buf), "%u:%02u%s", h % 12 == 0 ? 12u : h % 12, m, h < 12 ? "AM" : "PM");
  else
    snprintf(buf, sizeof(buf), "%02u:%02u", h, m);
  return buf;
}
const char *unit_text() { return g_fahrenheit ? "°F" : "°C"; }

// ---------------------------------------------------------------------------
// Frames

uint16_t crc16(const std::vector<uint8_t> &d, size_t from, size_t to) {
  uint16_t c = 0xFFFF;
  for (size_t i = from; i < to; i++) {
    c ^= d[i];
    for (int b = 0; b < 8; b++)
      c = (c & 1) ? (c >> 1) ^ 0xA001 : c >> 1;
  }
  return c;
}

bool report_size_ok(size_t n) { return n == 36 || n == 39 || n == 34 || n == 37; }

bool report_layout_ok(const std::vector<uint8_t> &p) {
  return (p.size() == 36 || p.size() == 34) && p[10] == 0xdf && p[15] == 0x4b && p[18] == 0x8a && p[22] == 0xe1 &&
         p[27] == 0xda;
}

int take_timer_tag(std::vector<uint8_t> &report) {
  if ((report.size() != 39 && report.size() != 37) || report[10] != 0xdf || report[22] != 0x5b)
    return 0;
  int minutes = report[23] << 8 | report[24];
  report.erase(report.begin() + 22, report.begin() + 25);
  return minutes;
}

bool report_window_open(const std::vector<uint8_t> &report) {
  return report.size() > 11 && report[10] == 0xdf && (report[11] & 0x0a) != 0;
}

// From the command byte on: tag + value, the tag's top 2 bits giving the value
// length (1-4 bytes); a 00 tag ends the list. Anything left over is shown as
// hex after '|'.
std::string decode_tags(const std::vector<uint8_t> &p) {
  std::string out;
  char buf[8];
  if (p.size() < 13)
    return out;
  size_t i = 10, end = p.size() - 2;
  while (i < end && p[i] != 0x00) {
    int n = (p[i] >> 6) + 1;
    if (i + 1 + n > end)
      break;
    snprintf(buf, sizeof(buf), "%s%02x=", out.empty() ? "" : " ", p[i]);
    out += buf;
    for (int k = 1; k <= n; k++) {
      snprintf(buf, sizeof(buf), "%02x", p[i + k]);
      out += buf;
    }
    i += 1 + n;
  }
  if (i < end) {
    out += " |";
    for (; i < end; i++) {
      snprintf(buf, sizeof(buf), " %02x", p[i]);
      out += buf;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Schedule: "mon-fri 06:30 comfort 08:00 eco; sat,sun 08:00/21 23:00/17.5"
// Groups separated by ';' or newlines. Each group: days (mon..sun, ranges with
// '-', lists with ',', or "daily"), then "HH:MM temperature" pairs (space or
// '/' between). A temperature is a number, "comfort" / "eco" (or "reduced":
// the preset temperatures) or "off"; it holds until the next switch point,
// across midnight. In HA each weekday has its own text, without the days.
// The same grammar is checked at compile time in __init__.py (schedule()).

static int day_index(const std::string &s) {
  for (int i = 0; i < 7; i++)
    if (s == DAYS[i])
      return i;
  return -1;
}

static std::vector<std::string> split(const std::string &s, const char *seps) {
  std::vector<std::string> out;
  std::string cur;
  for (char ch : s) {
    if (strchr(seps, ch) != nullptr) {
      if (!cur.empty())
        out.push_back(cur);
      cur.clear();
    } else {
      cur += ch;
    }
  }
  if (!cur.empty())
    out.push_back(cur);
  return out;
}

// Like split(), but keeps empty parts ("mon,,tue" -> "mon", "", "tue").
static std::vector<std::string> split_keep(const std::string &s, char sep) {
  std::vector<std::string> out(1);
  for (char ch : s) {
    if (ch == sep)
      out.emplace_back();
    else
      out.back() += ch;
  }
  return out;
}

static bool parse_days(const std::string &spec, bool days[7], std::string &error) {
  for (int i = 0; i < 7; i++)
    days[i] = false;
  for (const auto &part : split_keep(spec, ',')) {
    if (part == "daily" || part == "all") {
      for (int i = 0; i < 7; i++)
        days[i] = true;
      continue;
    }
    size_t dash = part.find('-');
    if (dash == std::string::npos) {
      int d = day_index(part);
      if (d < 0) {
        error = "unknown day '" + part + "'";
        return false;
      }
      days[d] = true;
      continue;
    }
    int a = day_index(part.substr(0, dash)), b = day_index(part.substr(dash + 1));
    if (a < 0 || b < 0) {
      error = "unknown day range '" + part + "'";
      return false;
    }
    for (int d = a;; d = (d + 1) % 7) {
      days[d] = true;
      if (d == b)
        break;
    }
  }
  return true;
}

// "H:MM" or "HH:MM" (00:00-23:59), or with "am" / "pm" attached ("7:00am",
// "06:15pm"; hour 1-12, 12am = midnight, 12pm = noon). Lower case: the
// schedule text is lowered first.
static bool parse_time(std::string s, int &hh, int &mm) {
  int ampm = 0;  // 0 none, 1 am, 2 pm
  if (s.size() > 2 && (s.compare(s.size() - 2, 2, "am") == 0 || s.compare(s.size() - 2, 2, "pm") == 0)) {
    ampm = s[s.size() - 2] == 'a' ? 1 : 2;
    s.resize(s.size() - 2);
  }
  size_t colon = s.find(':');
  if (colon == std::string::npos || colon < 1 || colon > 2 || s.size() != colon + 3)
    return false;
  for (size_t i = 0; i < s.size(); i++)
    if (i != colon && !isdigit((unsigned char) s[i]))
      return false;
  hh = atoi(s.substr(0, colon).c_str());
  mm = atoi(s.substr(colon + 1).c_str());
  if (mm > 59)
    return false;
  if (ampm == 0)
    return hh <= 23;
  if (hh < 1 || hh > 12)
    return false;
  hh = (hh % 12) + (ampm == 2 ? 12 : 0);
  return true;
}

// A plain decimal number: "21", "17.5" (no sign, exponent or hex).
static bool parse_number(const std::string &s, float &v) {
  size_t dot = s.find('.');
  if (s.empty() || s.find('.', dot == std::string::npos ? 0 : dot + 1) != std::string::npos)
    return false;
  for (size_t i = 0; i < s.size(); i++)
    if (i != dot && !isdigit((unsigned char) s[i]))
      return false;
  if (dot == 0 || dot == s.size() - 1)
    return false;
  v = strtof(s.c_str(), nullptr);
  return true;
}

bool parse_schedule(const std::string &text, std::vector<SchedulePoint> &out, std::string &error) {
  out.clear();
  std::string t = text;
  std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return (char) std::tolower(c); });
  for (const auto &group : split(t, ";\n")) {
    auto tok = split(group, " \t\r/");
    if (tok.empty())
      continue;
    bool days[7];
    if (!parse_days(tok[0], days, error))
      return false;
    if (tok.size() < 3 || tok.size() % 2 == 0) {
      error = "'" + tok[0] + "' needs \"HH:MM temperature\" pairs";
      return false;
    }
    for (size_t i = 1; i + 1 < tok.size(); i += 2) {
      int hh, mm;
      if (!parse_time(tok[i], hh, mm)) {
        error = "bad time '" + tok[i] + "'";
        return false;
      }
      const std::string &v = tok[i + 1];
      uint8_t level;
      if (v == "off") {
        level = PT_OFF;
      } else if (v == "comfort") {
        level = PT_COMFORT;
      } else if (v == "reduced" || v == "eco") {
        level = PT_REDUCED;
      } else {
        float c;
        bool ok = parse_number(v, c);
        if (ok && g_fahrenheit)
          c = (c - 32.0f) * 5.0f / 9.0f;  // F typed; kept in 0.5 C steps (0.9 F, so whole F come back exactly)
        if (!ok || c < 4.99f || c > 30.01f) {
          error = "bad temperature '" + v +
                  (g_fahrenheit ? "' (41-86, comfort, eco or off)" : "' (5-30, comfort, eco or off)");
          return false;
        }
        level = (uint8_t) std::max(10L, std::min(60L, lroundf(c * 2)));
      }
      for (int d = 0; d < 7; d++) {
        if (!days[d])
          continue;
        uint16_t minute = d * 1440 + hh * 60 + mm;
        for (const auto &p : out) {
          if (p.minute == minute) {
            error = std::string("two temperatures at ") + DAYS[d] + " " + tok[i];
            return false;
          }
        }
        out.push_back({minute, level});
      }
    }
  }
  if (out.size() > MAX_POINTS) {
    error = "more than " + std::to_string(MAX_POINTS) + " switch points a week";
    return false;
  }
  size_t per_day[7] = {};
  for (const auto &p : out) {
    if (++per_day[p.minute / 1440] > MAX_DAY_POINTS) {
      error = "more than " + std::to_string(MAX_DAY_POINTS) + " switch points a day";
      return false;
    }
  }
  std::sort(out.begin(), out.end(), [](const SchedulePoint &a, const SchedulePoint &b) { return a.minute < b.minute; });
  return true;
}

bool parse_day(const std::string &text, int day, std::vector<SchedulePoint> &out, std::string &error) {
  out.clear();
  if (split(text, " \t\r\n/;").empty())
    return true;  // no switch point this day
  if (text.find(';') != std::string::npos || text.find('\n') != std::string::npos) {
    error = "one day only: \"HH:MM/temperature ...\"";
    return false;
  }
  return parse_schedule(std::string(DAYS[day]) + " " + text, out, error);
}

std::string format_day(const std::vector<SchedulePoint> &points, int day) {
  std::string out;
  char buf[16];
  for (const auto &p : points) {
    if (p.minute / 1440 != day)
      continue;
    if (!out.empty())
      out += ' ';
    out += format_time(p.minute % 1440);
    out += '/';
    switch (p.level) {
      case PT_OFF:
        out += "off";
        break;
      case PT_COMFORT:
        out += "comfort";
        break;
      case PT_REDUCED:
        out += "eco";
        break;
      default:
        if (g_fahrenheit)
          snprintf(buf, sizeof(buf), "%ld", lroundf(p.level / 2.0f * 9.0f / 5.0f + 32.0f));
        else
          snprintf(buf, sizeof(buf), (p.level % 2) ? "%d.5" : "%d", p.level / 2);
        out += buf;
        break;
    }
  }
  return out;
}

// ---------------------------------------------------------------------------
// Temporary changes in Auto

uint16_t next_switch_minute(const std::vector<SchedulePoint> &schedule, uint16_t now_minute) {
  for (const auto &p : schedule)
    if (p.minute > now_minute)
      return p.minute;
  return schedule.front().minute;  // wraps round to next week
}

bool override_expired(int start, int until, uint16_t now_minute) {
  if (start < 0)
    return false;  // not anchored yet (no clock when it was made)
  int span = (until - start + MINUTES_A_WEEK) % MINUTES_A_WEEK;
  if (span == 0)
    span = MINUTES_A_WEEK - 1;  // made at the week's only switch point (a full week would never be reached)
  int elapsed = ((int) now_minute - start + MINUTES_A_WEEK) % MINUTES_A_WEEK;
  // Up to 2 h before the start: the clock was set back (end of daylight saving
  // time), not almost a week gone by.
  static const int CLOCK_BACK = 120;
  if (elapsed >= MINUTES_A_WEEK - CLOCK_BACK && span < MINUTES_A_WEEK - CLOCK_BACK)
    return false;
  return elapsed >= span;
}

// ---------------------------------------------------------------------------
// Several ESPs: SHA-256 (FIPS 180-4) and HMAC (RFC 2104), so that the same code
// runs on the ESP and in the PC tests.

static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t h[8], const uint8_t *b) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t) b[4 * i] << 24 | (uint32_t) b[4 * i + 1] << 16 | (uint32_t) b[4 * i + 2] << 8 | b[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + SHA_K[i] + w[i];
    uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
    hh = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = bb;
    bb = a;
    a = t1 + t2;
  }
  h[0] += a;
  h[1] += bb;
  h[2] += c;
  h[3] += d;
  h[4] += e;
  h[5] += f;
  h[6] += g;
  h[7] += hh;
}

void sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  size_t i = 0;
  for (; i + 64 <= len; i += 64)
    sha256_block(h, data + i);
  uint8_t tail[128] = {0};
  size_t rest = len - i;
  memcpy(tail, data + i, rest);
  tail[rest] = 0x80;
  size_t blocks = rest + 9 <= 64 ? 1 : 2;
  uint64_t bits = (uint64_t) len * 8;
  for (int k = 0; k < 8; k++)
    tail[blocks * 64 - 1 - k] = (uint8_t) (bits >> (8 * k));
  for (size_t k = 0; k < blocks; k++)
    sha256_block(h, tail + 64 * k);
  for (int k = 0; k < 8; k++) {
    out[4 * k] = h[k] >> 24;
    out[4 * k + 1] = h[k] >> 16;
    out[4 * k + 2] = h[k] >> 8;
    out[4 * k + 3] = h[k];
  }
}

void hmac_sha256(const std::string &key, const uint8_t *data, size_t len, uint8_t out[32]) {
  uint8_t k[64] = {0};
  if (key.size() > 64)
    sha256((const uint8_t *) key.data(), key.size(), k);
  else
    memcpy(k, key.data(), key.size());
  std::vector<uint8_t> inner(64 + len);
  for (int i = 0; i < 64; i++)
    inner[i] = k[i] ^ 0x36;
  if (len > 0)
    memcpy(inner.data() + 64, data, len);
  uint8_t ih[32];
  sha256(inner.data(), inner.size(), ih);
  uint8_t outer[96];
  for (int i = 0; i < 64; i++)
    outer[i] = k[i] ^ 0x5c;
  memcpy(outer + 64, ih, 32);
  sha256(outer, sizeof(outer), out);
}

// ---------------------------------------------------------------------------
// Several ESPs: messages

static const size_t NET_HEAD = 16;  // "CT", version, type, sender, boot, seq
static const size_t NET_TAG = 16;
static const uint8_t NET_VERSION = 1;

static void put32(std::vector<uint8_t> &v, uint32_t x) {
  v.push_back(x >> 24);
  v.push_back(x >> 16);
  v.push_back(x >> 8);
  v.push_back(x);
}

static uint32_t get32(const uint8_t *p) {
  return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

std::vector<uint8_t> net_seal(const NetHeader &h, const std::vector<uint8_t> &body, const std::string &key) {
  std::vector<uint8_t> m = {'C', 'T', NET_VERSION, h.type};
  put32(m, h.sender);
  put32(m, h.boot);
  put32(m, h.seq);
  m.insert(m.end(), body.begin(), body.end());
  uint8_t tag[32];
  hmac_sha256(key, m.data(), m.size(), tag);
  m.insert(m.end(), tag, tag + NET_TAG);
  return m;
}

bool net_open(const uint8_t *data, size_t len, const std::string &key, NetHeader &h, std::vector<uint8_t> &body) {
  if (len < NET_HEAD + NET_TAG || data[0] != 'C' || data[1] != 'T' || data[2] != NET_VERSION)
    return false;
  uint8_t tag[32];
  hmac_sha256(key, data, len - NET_TAG, tag);
  uint8_t diff = 0;  // the same time whatever matches, so the tag can't be guessed byte by byte
  for (size_t i = 0; i < NET_TAG; i++)
    diff |= tag[i] ^ data[len - NET_TAG + i];
  if (diff != 0)
    return false;
  h.type = data[3];
  h.sender = get32(data + 4);
  h.boot = get32(data + 8);
  h.seq = get32(data + 12);
  body.assign(data + NET_HEAD, data + len - NET_TAG);
  return true;
}

// ---------------------------------------------------------------------------
// Several ESPs: clock offset and radio choice

void ClockSync::sample(uint32_t t0, uint32_t t1, uint32_t t2) {
  uint32_t rtt = t2 - t0;
  this->last_rtt_ = rtt;
  if (rtt > 2000)
    return;  // too slow to say anything
  this->s_[this->next_] = {(int32_t) (t1 - t0) - (int32_t) (rtt / 2), rtt};
  this->next_ = (this->next_ + 1) % 8;
  if (this->n_ < 8)
    this->n_++;
}

int32_t ClockSync::offset() const {
  int best = 0;
  for (int i = 1; i < this->n_; i++)
    if (this->s_[i].rtt < this->s_[best].rtt)
      best = i;
  return this->s_[best].offset;
}

uint32_t ClockSync::best_rtt() const {
  uint32_t r = UINT32_MAX;
  for (int i = 0; i < this->n_; i++)
    r = std::min(r, this->s_[i].rtt);
  return this->n_ > 0 ? r : 0;
}

int pick_radio(int current, const float *rssi, const bool *usable, size_t n, float hysteresis_db) {
  int best = -1;
  for (size_t i = 0; i < n; i++)
    if (usable[i] && (best < 0 || rssi[i] > rssi[best]))
      best = (int) i;
  if (best < 0)
    return -1;
  if (current >= 0 && (size_t) current < n && usable[current] && rssi[best] < rssi[current] + hysteresis_db)
    return current;
  return best;
}

uint32_t pref_key(uint16_t kind, const std::string &name) {
  uint32_t h = 2166136261u;
  auto add = [&h](const std::string &s) {
    for (char c : s) {
      h *= 16777619u;
      h ^= (uint8_t) c;
    }
  };
  add("clevertouch_radio/" + std::to_string(kind) + "/");
  add(name);
  return h;
}

std::string join_fitting(const std::vector<std::string> &items, size_t max_len) {
  std::string s;
  size_t shown = 0;
  for (const auto &item : items) {
    // Unless this is the last item: room left after it for ", +N more" (9 characters).
    size_t need = s.size() + (s.empty() ? 0 : 2) + item.size() + (shown + 1 < items.size() ? 9 : 0);
    if (need > max_len)
      break;
    s += (s.empty() ? "" : ", ") + item;
    shown++;
  }
  if (shown < items.size()) {
    std::string more = (s.empty() ? "+" : ", +") + std::to_string(items.size() - shown) + " more";
    if (s.size() + more.size() <= max_len)
      s += more;
  }
  return s;
}

}  // namespace esphome::clevertouch_radio
