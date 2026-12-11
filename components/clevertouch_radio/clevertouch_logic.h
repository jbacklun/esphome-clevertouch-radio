#pragma once

// The component's pure logic: schedules, units, frame helpers. No ESPHome
// dependencies, so tests/ can compile and test it on a PC.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::clevertouch_radio {

// One switch point of a week schedule.
struct SchedulePoint {
  uint16_t minute;  // minute of the week, Monday 00:00 = 0
  uint8_t level;    // temperature in 0.5 C steps, or PT_OFF / PT_COMFORT / PT_REDUCED
};
static const uint8_t PT_OFF = 0;
static const uint8_t PT_COMFORT = 254;  // the radiator's comfort temperature
static const uint8_t PT_REDUCED = 255;  // the radiator's reduced temperature

static const size_t MAX_POINTS = 84;      // switch points a week per radiator (12 a day on average)
static const size_t MAX_DAY_POINTS = 16;  // a day: its text must fit in Home Assistant's 255 characters
static const int MINUTES_A_WEEK = 7 * 1440;

extern const char *const DAYS[7];  // "mon" .. "sun"

// "mon-fri 06:30 comfort 08:00 eco; sat,sun 08:00/21 23:00/17.5" -> sorted points.
bool parse_schedule(const std::string &text, std::vector<SchedulePoint> &out, std::string &error);
// One day's text ("07:00/eco 21:00/comfort", empty = no switch that day) -> that day's points.
bool parse_day(const std::string &text, int day, std::vector<SchedulePoint> &out, std::string &error);
// That day's points of a schedule as text, "07:00/eco 21:00/comfort".
std::string format_day(const std::vector<SchedulePoint> &points, int day);

// Unit of the temperatures people read and type: schedule texts, "Schedule
// status", the temperature numbers and the room sensor. Internally always
// 0.1 F (setpoints, as on the radio) and 0.5 C steps (schedule points).
void set_unit_fahrenheit(bool f);
bool unit_fahrenheit();
// A setpoint (0.1 F) as shown in the configured unit: C to 0.5 degrees, F to whole ones.
float shown_temp(int f10);
const char *unit_text();  // "°C" / "°F"

// Times in the schedule texts and "Schedule status": 24-hour ("18:15", the
// default) or 12-hour ("6:15PM"). Both are always accepted as input.
void set_time_12h(bool on);
bool time_12h();
// A minute of the day as shown: "07:00" / "18:15", or "7:00AM" / "6:15PM".
std::string format_time(int minute_of_day);

// C -> 0.1 F the way the E3 does it: half degrees come out one higher
// (14.5 -> 582, 18.5 -> 654; whole degrees exact: 16 -> 608).
int c_to_f10(float c);
float f10_to_c(int f);
float round_half(float c);
// Setpoint (0.1 F) -> schedule level (0.5 C steps, 5-30 C).
uint8_t level_of_set(int set);

// CRC-16/MODBUS over d[from, to).
uint16_t crc16(const std::vector<uint8_t> &d, size_t from, size_t to);
// A radiator's report of a timer set on it has one more tag, 5b = minutes: taken
// out (the report then has the usual layout) and returned; 0 without it.
int take_timer_tag(std::vector<uint8_t> &report);

// A radiator's status report by its size: 36 bytes, 39 with a timer tag; 34 and
// 37 from radiators that leave out the 0a 47 tag at the end.
bool report_size_ok(size_t n);

// A status report (after take_timer_tag) in the layout this firmware reads by
// fixed offsets: df, 4b, 8a, e1 and da tags, then 0a 47 or nothing more.
bool report_layout_ok(const std::vector<uint8_t> &report);
// A radiator's report (df) during its own open-window detection: bits 1 and 3
// of the df tag's first byte (df 2a ... instead of df 20 ...). Seen only then.
bool report_window_open(const std::vector<uint8_t> &report);
// A frame's payload as tags, "45=0009 4b=02c0 ...", for logging unknown devices.
std::string decode_tags(const std::vector<uint8_t> &p);

// Minute of the week of the first switch point strictly after now_minute
// (with one point a week: that point, a week later). The schedule must not be empty.
uint16_t next_switch_minute(const std::vector<SchedulePoint> &schedule, uint16_t now_minute);
// A temporary change made at minute start, lasting until minute until (both of
// the week; until == start means a whole week): has it ended at now_minute?
bool override_expired(int start, int until, uint16_t now_minute);

// ---------------------------------------------------------------------------
// Several ESPs: a master (all the logic, the radiators, Home Assistant) and radio
// nodes that forward every packet they hear and transmit what the master sends.
// Messages go over UDP, signed with a key shared by all of them.

static const uint16_t NET_PORT = 52868;
static const size_t MAX_RADIOS = 8;  // the master's own radio and up to 7 nodes

void sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void hmac_sha256(const std::string &key, const uint8_t *data, size_t len, uint8_t out[32]);

enum NetType : uint8_t {
  NET_DISCOVER = 1,  // master -> broadcast: nodes, say hello
  NET_HELLO = 2,     // node -> master (or broadcast while it has none): name
  NET_PING = 3,      // master -> node: master time, for the round trip and clock offset
  NET_PONG = 4,      // node -> master: that time echoed, node time, frequency correction, name
  NET_RX = 5,        // node -> master: a packet heard (node time, signal, bytes)
  NET_TX = 6,        // master -> node: transmit these bytes (at a node time, or now)
};

struct NetHeader {
  uint8_t type;
  uint32_t sender;  // the sender's ID (a node: a hash of its name; the master: 0)
  uint32_t boot;    // random at the sender's boot
  uint32_t seq;     // counts up from 1 at boot: a replayed message is refused
};

// "CT" | version | type | sender | boot | seq | body | first 16 bytes of
// HMAC-SHA256(key, everything before). Not encrypted: signed, so that nothing
// else on the network can make an ESP transmit or feed it packets.
std::vector<uint8_t> net_seal(const NetHeader &h, const std::vector<uint8_t> &body, const std::string &key);
// False if it isn't one of ours, or the signature doesn't match.
bool net_open(const uint8_t *data, size_t len, const std::string &key, NetHeader &h, std::vector<uint8_t> &body);

// A node's clock against the master's, from ping/pong round trips: node time =
// master time + offset. Taken from the fastest of the last 8 round trips (a slow
// one, e.g. a Wi-Fi retry, says least about the offset). The clocks themselves
// are never changed.
class ClockSync {
 public:
  // t0: master sends the ping, t1: node time in the pong, t2: master gets the pong.
  void sample(uint32_t t0, uint32_t t1, uint32_t t2);
  bool valid() const { return this->n_ > 0; }
  int32_t offset() const;     // node - master, ms
  uint32_t best_rtt() const;  // ms, of the sample the offset comes from
  uint32_t last_rtt() const { return this->last_rtt_; }
  void reset() {
    this->n_ = 0;
    this->next_ = 0;  // samples are kept in s_[0 .. n_-1]: start again at 0
    this->last_rtt_ = 0;
  }

 private:
  struct Sample {
    int32_t offset;
    uint32_t rtt;
  };
  Sample s_[8]{};
  int n_{0};
  int next_{0};
  uint32_t last_rtt_{0};
};

// Which radio transmits to a radiator: the one that hears it best (average
// signal) among the usable ones; a different one only when it is at least
// hysteresis_db better than the current. -1 if none is usable.
int pick_radio(int current, const float *rssi, const bool *usable, size_t n, float hysteresis_db);

// The flash key of one kind of a radiator's stored state. The kind comes before
// the name: FNV-1 ends with an XOR of the last character, so names that differ
// only there get hashes a few bits apart, and a kind XORed in after the name
// (as before 1.1) made two radiators share keys.
uint32_t pref_key(uint16_t kind, const std::string &name);

// Items joined with ", " in at most max_len characters (a text sensor's state
// is 255 at most): the ones that don't fit are counted as "+N more" at the end.
std::string join_fitting(const std::vector<std::string> &items, size_t max_len);

}  // namespace esphome::clevertouch_radio
