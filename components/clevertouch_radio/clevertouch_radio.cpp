#include "clevertouch_radio.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "esphome/core/alloc_helpers.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#ifdef USE_NETWORK
#include "esphome/components/network/util.h"
#endif

namespace esphome::clevertouch_radio {

static const char *const TAG = "clevertouch_radio";

// Another controller (the E3) must have been silent this long before this firmware transmits.
// (How long it only listens after boot is listen_after_boot, 5 min by default.)
static const uint32_t SILENCE_MS = 300000;
static const uint32_t CHANGE_TIMEOUT_MS = 90000;
static const uint32_t PAIRING_MS = 120000;
// The E3 accepts a join request ~530 ms after it; the radiator then acks and
// reports at once (docs/PROTOCOL.md, Pairing). Accepted after 120 ms, a radiator paired
// but stayed silent until its next regular report.
static const uint32_t ACCEPT_DELAY_MS = 530;
static const uint32_t NOTICE_MS = 60000;
// Front panel temperature limit 90 / 75 / 60 C, sent as the power limit in e1.
static const uint8_t LIMITS[3] = {0x64, 0x46, 0x37};
static const int SET_OFF = 0x140;                 // 0 C, sent with "off"
static const uint32_t TIMEOUT_SLOT = 0x59a10000;  // + radiator: its answer
static const uint32_t POLL_SLOT = 100;            // + radiator: its poll
static const uint32_t ACCEPT_SLOT = 200;
// Radiators being changed at the same time are polled one after the other, a
// few per second, so their reports and the answers don't collide.
static const uint32_t POLL_SPACING_MS = 200;
static const uint32_t POLLS_A_TICK = 5;
// Reports come every 2.5-4 min.
static const uint32_t REPORTING_MS = 1200000;

// Several ESPs.
static const uint32_t RX_HOLD_MS = 50;          // the master waits this long for other radios' copies
static const uint32_t RX_SAME_MS = 250;         // copies of one packet (a radiator's repeat comes after 500)
static const uint32_t ECHO_MS = 5000;           // a frame the system sent, heard back by another radio
static const uint32_t NODE_ALIVE_MS = 20000;    // a node without a pong this long isn't used
static const uint32_t MASTER_LOST_MS = 15000;   // a node without a ping this long looks for the master
static const uint32_t LINK_FRESH_MS = 1800000;  // a radio that hasn't heard a radiator for 30 min isn't its path
static const uint32_t NODE_TX_STALE_MS = 1500;  // a node drops a frame that comes this late
// A warning about the nodes' setup (two with one name, too many) again after 10 min.
static const uint32_t NODE_WARN_AGAIN_MS = 600000;
static const float LINK_HYSTERESIS_DB = 4.0f;
static const uint16_t LAST_OLD_KIND = 0x5108;  // stored state that 1.0 had too, under other keys (open_pref)

// ---------------------------------------------------------------------------
// Helpers

static void append_crc(std::vector<uint8_t> &e) {
  uint16_t c = crc16(e, 0, e.size());
  e.push_back(c & 0xff);
  e.push_back(c >> 8);
}

static void put_u32(std::vector<uint8_t> &v, uint32_t x) {
  v.push_back(x >> 24);
  v.push_back(x >> 16);
  v.push_back(x >> 8);
  v.push_back(x);
}

static uint32_t get_u32(const std::vector<uint8_t> &p, size_t i) {
  return (uint32_t) p[i] << 24 | (uint32_t) p[i + 1] << 16 | (uint32_t) p[i + 2] << 8 | p[i + 3];
}

static const char *const DAY_NAMES[7] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};

static const char *mode_name(uint8_t b) {
  switch (b) {
    case 0x00:
      return "comfort";
    case 0x01:
      return "off";
    case 0x02:
      return "frost protection";
    case 0x03:
      return "reduced";
    case 0x04:
      return "timer";
    case 0x08:
      return "auto (comfort)";
    case 0x0b:
      return "auto (reduced)";
    default:
      return "unknown";
  }
}

static RadMode mode_of_byte(uint8_t b) {
  switch (b) {
    case 0x01:
      return RAD_OFF;
    case 0x02:
      return RAD_FROST;
    case 0x03:
      return RAD_REDUCED;
    case 0x08:
    case 0x0b:
      return RAD_AUTO;
    default:
      return RAD_COMFORT;
  }
}

static uint32_t points_hash(const std::vector<SchedulePoint> &pts) {
  std::string b;
  for (const auto &p : pts) {
    b += (char) (p.minute >> 8);
    b += (char) (p.minute & 0xff);
    b += (char) p.level;
  }
  return fnv1_hash(b);
}

// ---------------------------------------------------------------------------
// Entities

void ClevertouchScheduleText::control(const std::string &value) { this->radiator_->on_day_text(this->day_, value); }
void ClevertouchLimitSelect::control(size_t index) { this->radiator_->on_limit_index(index); }
void ClevertouchTempNumber::control(float value) { this->radiator_->on_temp_number(this->kind_, value); }
void ClevertouchPairSwitch::write_state(bool state) { this->radiator_->on_pair_switch(state); }
void ClevertouchSeqSwitch::write_state(bool state) { this->radiator_->on_seq_switch(state); }
void ClevertouchRecalButton::press_action() { this->hub_->recalibrate(); }
void ClevertouchPollButton::press_action() { this->hub_->poll_all(); }
void ClevertouchPollIntervalNumber::control(float value) { this->hub_->on_poll_interval(value); }

// ---------------------------------------------------------------------------
// Radiator

// Opens one kind of a radiator's stored state and loads it. State stored before
// 1.1 is taken over from its old key, once. Radiators with names that differ
// only in the last character could share such a key; what is there then belongs
// to one of them, and as every kind had its own size, the other doesn't load it.
template<typename T> static bool open_pref(ESPPreferenceObject &pref, uint16_t kind, const char *name, T *out) {
  pref = global_preferences->make_preference<T>(pref_key(kind, name), true);
  if (pref.load(out))
    return true;
  if (kind > LAST_OLD_KIND)
    return false;  // new in 1.1
  auto old = global_preferences->make_preference<T>(fnv1_hash(std::string("yali_radio_") + name) ^ kind, true);
  if (!old.load(out))
    return false;
  pref.save(out);
  return true;
}

void ClevertouchRadiator::setup_radiator() {
  bool loaded = open_pref(this->store_pref_, 0x5101, this->label_, &this->store_);
  if (!loaded || this->store_.valid != 1) {
    uint32_t paired = loaded ? this->store_.radio_id : 0;
    this->store_ = RadiatorStore{};
    this->store_.radio_id = paired;
    this->store_.comfort_set = c_to_f10(this->default_comfort_);
    this->store_.reduced_set = c_to_f10(this->default_reduced_);
    this->store_.frost_set = c_to_f10(this->default_frost_);
    this->store_.mode = RAD_COMFORT;
    this->store_.valid = 0;  // take the radiator's own state from its first report
  }

  // Schedule: the stored points, else the YAML.
  PointsStore ps{};
  if (open_pref(this->points_pref_, 0x5105, this->label_, &ps) && ps.n <= MAX_POINTS) {
    this->schedule_.assign(ps.pts, ps.pts + ps.n);
  } else {
    std::string err;
    if (!parse_schedule(this->default_schedule_, this->schedule_, err)) {
      ESP_LOGW(TAG, "%s: schedule not valid (%s), cleared", this->label_, err.c_str());
      this->schedule_.clear();
    }
    this->save_schedule_();
  }
  this->sched_hash_ = points_hash(this->schedule_);
  this->publish_day_texts_();

  // A temporary change in Auto from before the reboot (dropped once its switch point has passed).
  OverrideStore ov{};
  if (open_pref(this->override_pref_, 0x5104, this->label_, &ov) && ov.valid == 1 &&
      ov.sched_hash == this->sched_hash_ && (ov.byte == 0x08 || ov.byte == 0x0b)) {
    this->override_ = true;
    this->override_level_ = ov.level;
    this->override_byte_ = ov.byte;
    this->override_start_ = ov.start;
    this->override_until_ = ov.until;
  }

  // A timer: a boost, or one set on the radiator (its end is checked in refresh_).
  TimerStore ts{};
  if (open_pref(this->timer_pref_, 0x5108, this->label_, &ts)) {
    this->timer_end_ = ts.end;
    this->timer_level_ = ts.level;
  }

  // The boost preset's temperature and time: as last set, else the YAML's.
  if (!open_pref(this->boost_pref_, 0x5109, this->label_, &this->boost_) || this->boost_.valid != 1 ||
      this->boost_.minutes == 0)
    this->boost_ = BoostStore{(uint16_t) c_to_f10(this->default_boost_), this->default_boost_minutes_, 1};
  this->boost_.set = (uint16_t) this->clamp_set_(this->boost_.set);
  this->save_boost_();

  // The controller it reports to. It only takes frames from that ID, also the
  // polls after boot, and it isn't always this ESP's own (paired with another
  // ESP before).
  if (!open_pref(this->ctrl_pref_, 0x510A, this->label_, &this->ctrl_store_))
    this->ctrl_store_ = CtrlStore{};
  if (this->ctrl_store_.radio_id != 0 && this->ctrl_store_.radio_id == this->radio_id())
    this->ctrl_id_ = this->ctrl_store_.ctrl_id;

  // Energy as a double: a float stops adding small amounts after a few thousand kWh.
  if (!open_pref(this->energy_pref_, 0x5107, this->label_, &this->kwh_) || !std::isfinite(this->kwh_))
    this->kwh_ = 0;
  this->kwh_saved_ = this->kwh_;
  if (this->energy_sensor_ != nullptr)
    this->energy_sensor_->publish_state(this->kwh_);

  // min/max temperature may have changed in the YAML since these were stored.
  this->store_.comfort_set = this->clamp_set_(this->store_.comfort_set);
  this->store_.reduced_set = this->clamp_set_(this->store_.reduced_set);
  this->store_.frost_set = this->clamp_set_(this->store_.frost_set);

  if (!open_pref(this->offset_pref_, 0x5106, this->label_, &this->offset_f10_))
    this->offset_f10_ = 0;
  if (this->offset_number_ != nullptr)
    this->offset_number_->publish_state(unit_fahrenheit() ? this->offset_f10_ / 10.0f
                                                          : roundf(this->offset_f10_ / 1.8f) / 10.0f);

  this->save_();  // publishes the temperature numbers (and stores the defaults on a first boot)

  if (this->limit_select_ != nullptr) {
    for (size_t i = 0; i < 3; i++)
      if (this->store_.limit == LIMITS[i])
        this->limit_select_->publish_state(i);
  }
  if (this->pair_switch_ != nullptr)
    this->pair_switch_->publish_state(false);
  this->publish_radio_id_();
  this->publish_climate_();
}

void ClevertouchRadiator::publish_radio_id_() {
  if (this->radio_id_sensor_ == nullptr)
    return;
  uint32_t id = this->radio_id();
  std::string s = id == 0 ? "not paired" : str_sprintf("%08X", (unsigned) id);
  if (id != 0 && this->config_radio_id_ == 0)
    s += " (paired here, not in the YAML)";
  this->radio_id_sensor_->publish_state(s);
}

int ClevertouchRadiator::clamp_set_(int set) const {
  return std::max(c_to_f10(this->min_c_), std::min(c_to_f10(this->max_c_), set));
}

void ClevertouchRadiator::set_offset_f10_(int16_t f10) {
  if (f10 == this->offset_f10_)
    return;
  this->offset_f10_ = f10;
  this->offset_pref_.save(&this->offset_f10_);
  if (this->offset_number_ != nullptr)
    this->offset_number_->publish_state(unit_fahrenheit() ? f10 / 10.0f : roundf(f10 / 1.8f) / 10.0f);
}

climate::ClimateTraits ClevertouchRadiator::traits() {
  auto traits = climate::ClimateTraits();
  traits.add_feature_flags(climate::CLIMATE_SUPPORTS_CURRENT_TEMPERATURE | climate::CLIMATE_SUPPORTS_ACTION);
  traits.set_supported_modes({climate::CLIMATE_MODE_OFF, climate::CLIMATE_MODE_HEAT, climate::CLIMATE_MODE_AUTO});
  traits.set_supported_presets({climate::CLIMATE_PRESET_COMFORT, climate::CLIMATE_PRESET_ECO,
                                climate::CLIMATE_PRESET_AWAY, climate::CLIMATE_PRESET_BOOST});
  traits.set_visual_min_temperature(this->min_c_);
  traits.set_visual_max_temperature(this->max_c_);
  traits.set_visual_target_temperature_step(0.5f);
  traits.set_visual_current_temperature_step(0.1f);
  return traits;
}

void ClevertouchRadiator::control(const climate::ClimateCall &call) {
  if (this->hub_->e3_active()) {
    ESP_LOGW(TAG, "%s: another controller (the E3) is in charge; change ignored", this->label_);
    this->publish_climate_();
    return;
  }
  uint16_t minute;
  ESPTime t;
  bool time_ok = this->hub_->now_(minute, t);
  auto mode = call.get_mode();
  auto preset = call.get_preset();
  auto temp = call.get_target_temperature();
  bool boost = preset.has_value() && *preset == climate::CLIMATE_PRESET_BOOST;
  if (temp.has_value() && !mode.has_value() && !preset.has_value() && this->timer_end_ != 0) {
    // Only the temperature, during a boost (or a timer set on the radiator):
    // that boost's temperature, and it keeps running.
    float c = std::max(this->min_c_, std::min(this->max_c_, round_half(*temp)));
    this->timer_level_ = level_of_set(c_to_f10(c));
    this->save_timer_();
    ESP_LOGI(TAG, "%s: boost temperature now %.1f C", this->label_, c);
    this->hub_->refresh_(this, time_ok, minute);
    this->publish_climate_();
    return;
  }
  if (boost && !time_ok) {
    ESP_LOGW(TAG, "%s: boost needs the clock; not started", this->label_);
    this->publish_climate_();
    return;
  }
  // Anything else ends a boost (or a timer set on the radiator); preset boost starts a new one.
  this->clear_timer_();
  if (mode.has_value()) {
    switch (*mode) {
      case climate::CLIMATE_MODE_OFF:
        this->store_.mode = RAD_OFF;
        break;
      case climate::CLIMATE_MODE_HEAT:
        // Heat keeps its preset; from off or auto it starts at comfort.
        if (this->store_.mode == RAD_OFF || this->store_.mode == RAD_AUTO)
          this->store_.mode = RAD_COMFORT;
        break;
      case climate::CLIMATE_MODE_AUTO:
        // Also ends a temporary change: back to the schedule.
        this->store_.mode = RAD_AUTO;
        this->clear_override_();
        break;
      default:
        break;
    }
  }
  if (preset.has_value()) {
    // In Auto, comfort / eco hold until the next switch point; away leaves Auto.
    bool in_auto = this->store_.mode == RAD_AUTO;
    switch (*preset) {
      case climate::CLIMATE_PRESET_COMFORT:
        if (in_auto)
          this->set_override_(PT_COMFORT, 0x08, time_ok, minute);
        else
          this->store_.mode = RAD_COMFORT;
        break;
      case climate::CLIMATE_PRESET_ECO:
        if (in_auto)
          this->set_override_(PT_REDUCED, 0x0b, time_ok, minute);
        else
          this->store_.mode = RAD_REDUCED;
        break;
      case climate::CLIMATE_PRESET_AWAY:
        this->store_.mode = RAD_FROST;
        this->clear_override_();
        break;
      default:  // boost: below, on top of the mode (which comes back afterwards)
        break;
    }
  }
  int boost_set = this->boost_.set;
  if (temp.has_value() && boost) {
    // Boost with a temperature: this boost's (the Boost temperature number stays).
    boost_set = c_to_f10(std::max(this->min_c_, std::min(this->max_c_, round_half(*temp))));
  } else if (temp.has_value()) {
    // Like the radiator's buttons: the temperature of the preset in force.
    int s = c_to_f10(std::max(this->min_c_, std::min(this->max_c_, round_half(*temp))));
    switch (this->store_.mode) {
      case RAD_AUTO:
        // Holds until the next switch point of the schedule.
        this->set_override_(level_of_set(s), this->auto_byte_(s), time_ok, minute);
        break;
      case RAD_REDUCED:
        this->store_.reduced_set = s;
        break;
      case RAD_FROST:
        this->store_.frost_set = s;
        break;
      default:  // comfort, and off (shows the comfort temperature)
        this->store_.comfort_set = s;
        break;
    }
  }
  if (boost && this->set_timer_(level_of_set(boost_set), this->boost_.minutes))
    ESP_LOGI(TAG, "%s: boost %.1f C for %u min", this->label_, round_half(f10_to_c(boost_set)),
             (unsigned) this->boost_.minutes);
  this->store_.valid = 1;
  this->save_();
  this->hub_->refresh_(this, time_ok, minute);
  this->publish_climate_();
}

void ClevertouchRadiator::save_() {
  this->store_pref_.save(&this->store_);
  const uint16_t sets[3] = {this->store_.comfort_set, this->store_.reduced_set, this->store_.frost_set};
  for (int i = 0; i < 3; i++) {
    auto *n = this->temp_numbers_[i];
    float c = shown_temp(sets[i]);
    if (n != nullptr && (!n->has_state() || n->state != c))
      n->publish_state(c);
  }
}

void ClevertouchRadiator::set_ctrl_id_(uint32_t id) {
  this->ctrl_id_ = id;
  if (this->ctrl_store_.radio_id == this->radio_id() && this->ctrl_store_.ctrl_id == id)
    return;
  this->ctrl_store_ = CtrlStore{this->radio_id(), id};
  this->ctrl_pref_.save(&this->ctrl_store_);
}

void ClevertouchRadiator::save_boost_() {
  this->boost_pref_.save(&this->boost_);
  auto *n = this->temp_numbers_[TEMP_BOOST];
  float c = shown_temp(this->boost_.set);
  if (n != nullptr && (!n->has_state() || n->state != c))
    n->publish_state(c);
  auto *m = this->boost_time_number_;
  if (m != nullptr && (!m->has_state() || m->state != this->boost_.minutes))
    m->publish_state(this->boost_.minutes);
}

void ClevertouchRadiator::publish_climate_() {
  RadMode m;
  int set;
  if (this->hub_->e3_active() && this->e3_valid_) {
    m = mode_of_byte(this->e3_byte_);
    set = this->e3_set_;
  } else {
    m = (RadMode) this->store_.mode;
    set = this->cur_valid_ ? this->cur_set_ : this->store_.comfort_set;
  }
  auto preset = climate::CLIMATE_PRESET_NONE;
  switch (m) {
    case RAD_OFF:
      this->mode = climate::CLIMATE_MODE_OFF;
      set = this->store_.comfort_set;
      break;
    case RAD_AUTO: {
      // The preset shows the level in force: the temporary change, else the schedule's.
      this->mode = climate::CLIMATE_MODE_AUTO;
      int level = -1;
      uint16_t minute;
      ESPTime t;
      if (this->hub_->e3_active() && this->e3_valid_)
        level = this->e3_byte_ == 0x08 ? PT_COMFORT : PT_REDUCED;
      else if (this->override_)
        level = this->override_level_;
      else if (!this->schedule_.empty() && this->hub_->now_(minute, t))
        level = this->schedule_[this->active_point_(minute)].level;
      if (level == PT_COMFORT)
        preset = climate::CLIMATE_PRESET_COMFORT;
      else if (level == PT_REDUCED)
        preset = climate::CLIMATE_PRESET_ECO;
      break;
    }
    case RAD_REDUCED:
      this->mode = climate::CLIMATE_MODE_HEAT;
      preset = climate::CLIMATE_PRESET_ECO;
      break;
    case RAD_FROST:
      this->mode = climate::CLIMATE_MODE_HEAT;
      preset = climate::CLIMATE_PRESET_AWAY;
      break;
    default:
      this->mode = climate::CLIMATE_MODE_HEAT;
      preset = climate::CLIMATE_PRESET_COMFORT;
      break;
  }
  if (set == SET_OFF)  // a schedule's "off"
    set = this->store_.comfort_set;
  // A boost (or a timer set on the radiator), in any mode (also off): its
  // temperature, preset boost. Also an E3's timer while it is in charge.
  bool e3 = this->hub_->e3_active() && this->e3_valid_;
  bool timer = !e3 && this->timer_end_ != 0;
  if (timer) {
    if (m == RAD_OFF)
      this->mode = climate::CLIMATE_MODE_HEAT;
    set = this->point_set_(this->timer_level_);
  }
  if (timer || (e3 && this->e3_byte_ == 0x04))
    preset = climate::CLIMATE_PRESET_BOOST;
  this->set_preset_(preset);
  this->target_temperature = round_half(f10_to_c(set));
  this->current_temperature = this->room_c_;
  if (m == RAD_OFF && !timer)
    this->action = climate::CLIMATE_ACTION_OFF;
  else
    this->action = this->power_ > 0 ? climate::CLIMATE_ACTION_HEATING : climate::CLIMATE_ACTION_IDLE;
  this->publish_state();
}

int ClevertouchRadiator::active_point_(uint16_t now_minute) const {
  int best = (int) this->schedule_.size() - 1;  // before the week's first point: the last one still holds
  for (size_t i = 0; i < this->schedule_.size(); i++) {
    if (this->schedule_[i].minute > now_minute)
      break;
    best = (int) i;
  }
  return best;
}

int ClevertouchRadiator::point_set_(uint8_t level) const {
  switch (level) {
    case PT_OFF:
      return SET_OFF;
    case PT_COMFORT:
      return this->store_.comfort_set;
    case PT_REDUCED:
      return this->store_.reduced_set;
    default:
      return this->clamp_set_(c_to_f10(level / 2.0f));
  }
}

// The radiator shows a comfort or a reduced symbol in Auto. For a number in
// the schedule (or a temperature set in Auto): comfort for the schedule's
// highest temperature (or warmer), reduced for everything lower.
uint8_t ClevertouchRadiator::auto_byte_(int set) const {
  int hi = INT_MIN;
  for (const auto &p : this->schedule_)
    if (p.level != PT_OFF)
      hi = std::max(hi, this->point_set_(p.level));
  if (hi == INT_MIN)
    return this->cur_byte_ == 0x0b ? 0x0b : 0x08;
  return set >= hi - 1 ? 0x08 : 0x0b;
}

ClevertouchRadiator::Desired ClevertouchRadiator::compute_desired_(bool time_ok, uint16_t now_minute) {
  if (this->timer_end_ != 0)  // in any mode
    return {this->point_set_(this->timer_level_), 0x04};
  switch (this->store_.mode) {
    case RAD_OFF:
      return {SET_OFF, 0x01};
    case RAD_COMFORT:
      return {this->store_.comfort_set, 0x00};
    case RAD_REDUCED:
      return {this->store_.reduced_set, 0x03};
    case RAD_FROST:
      return {this->store_.frost_set, 0x02};
    default:
      break;
  }
  if (this->override_)
    return {this->point_set_(this->override_level_), this->override_byte_};
  if (!this->schedule_.empty() && time_ok) {
    uint8_t level = this->schedule_[this->active_point_(now_minute)].level;
    switch (level) {
      case PT_OFF:
        return {SET_OFF, 0x01};
      case PT_COMFORT:
        return {this->store_.comfort_set, 0x08};
      case PT_REDUCED:
        return {this->store_.reduced_set, 0x0b};
      default: {
        int s = this->point_set_(level);
        return {s, this->auto_byte_(s)};
      }
    }
  }
  // No schedule (or no clock yet): hold what the radiator has (not a timer's temperature).
  if (this->cur_valid_ && this->cur_set_ != SET_OFF && this->cur_byte_ != 0x04)
    return {this->cur_set_, (uint8_t) ((this->cur_byte_ == 0x0b) ? 0x0b : 0x08)};
  return {this->store_.comfort_set, 0x08};
}

void ClevertouchRadiator::adopt_(int set, uint8_t byte, bool local, bool time_ok, uint16_t now_minute,
                                 bool keep_presets, int timer_min) {
  // Kept within min/max; the radiator keeps what it reported (cur_set_ below),
  // so a value outside the limits is pushed back to the limit.
  int raw = set;
  set = this->clamp_set_(set);
  // 0 C with a mode other than off isn't a preset temperature.
  bool learn = !keep_presets && raw != SET_OFF;
  this->clear_timer_();
  if (byte != 0x04)
    this->clear_override_();  // also "auto" chosen again: back to the schedule
  switch (byte) {
    case 0x00:
      this->store_.mode = RAD_COMFORT;
      if (learn)
        this->store_.comfort_set = set;
      break;
    case 0x01:
      this->store_.mode = RAD_OFF;
      break;
    case 0x02:
      this->store_.mode = RAD_FROST;
      if (learn)
        this->store_.frost_set = set;
      break;
    case 0x03:
      this->store_.mode = RAD_REDUCED;
      if (learn)
        this->store_.reduced_set = set;
      break;
    case 0x08:
    case 0x0b:
      this->store_.mode = RAD_AUTO;
      // The E3's auto sends its comfort / reduced temperatures: learn them. (Not
      // after "auto" chosen on the radiator: it reports the last setpoint it took,
      // whatever that was for.)
      if (!local && learn) {
        if (byte == 0x08)
          this->store_.comfort_set = set;
        else
          this->store_.reduced_set = set;
      }
      break;
    case 0x04:
      // Timer: this temperature for that long (1 h to 44 days), then back to the
      // mode before. What a radiator makes of a temperature changed in Auto. "no"
      // there (0 min): no timer, the mode before stays.
      if (timer_min > 0)
        this->set_timer_(level_of_set(set), timer_min);
      break;
    default:
      ESP_LOGW(TAG, "%s: mode %02x (%s) is not supported yet; back to comfort", this->label_, byte, mode_name(byte));
      this->store_.mode = RAD_COMFORT;
      break;
  }
  this->store_.valid = 1;
  this->save_();
  this->cur_valid_ = true;
  this->cur_set_ = raw;
  this->cur_byte_ = byte;
  this->pend_ms_ = 0;
}

void ClevertouchRadiator::add_energy_(float seconds) {
  if (seconds <= 0)
    return;
  this->kwh_ += seconds * this->watts_ / 3.6e6;
  this->save_energy_(false);
  if (this->energy_sensor_ != nullptr)
    this->energy_sensor_->publish_state(this->kwh_);
}

// Flash: once 10 Wh have added up, else 10 min after the last write (checked
// from tick_ too, so nothing waits while the radiator is idle). At a planned
// restart (force) everything, so the total doesn't step back.
void ClevertouchRadiator::save_energy_(bool force) {
  if (this->kwh_ == this->kwh_saved_)
    return;
  uint32_t now = millis();
  if (!force && this->kwh_ - this->kwh_saved_ < 0.01 && now - this->kwh_save_ms_ < 600000)
    return;
  this->energy_pref_.save(&this->kwh_);
  this->kwh_saved_ = this->kwh_;
  this->kwh_save_ms_ = now;
}

void ClevertouchRadiator::on_day_text(int day, const std::string &value) {
  auto *txt = this->day_texts_[day];
  std::vector<SchedulePoint> pts;
  std::string err;
  if (!parse_day(value, day, pts, err)) {
    ESP_LOGW(TAG, "%s: %s schedule not accepted: %s", this->label_, DAYS[day], err.c_str());
    txt->publish_state(format_day(this->schedule_, day));
    return;
  }
  // The rest of the week stays; this day's points are replaced.
  std::vector<SchedulePoint> week;
  std::vector<SchedulePoint> old_day;
  for (const auto &p : this->schedule_)
    (p.minute / 1440 == day ? old_day : week).push_back(p);
  bool same = old_day.size() == pts.size();
  for (size_t i = 0; same && i < pts.size(); i++)
    same = old_day[i].minute == pts[i].minute && old_day[i].level == pts[i].level;
  if (same) {
    // Written again unchanged (e.g. a sync from HA): keep a temporary change.
    txt->publish_state(format_day(this->schedule_, day));
    return;
  }
  if (week.size() + pts.size() > MAX_POINTS) {
    ESP_LOGW(TAG, "%s: %s schedule not accepted: more than %u switch points a week", this->label_, DAYS[day],
             (unsigned) MAX_POINTS);
    txt->publish_state(format_day(this->schedule_, day));
    return;
  }
  week.insert(week.end(), pts.begin(), pts.end());
  std::sort(week.begin(), week.end(),
            [](const SchedulePoint &a, const SchedulePoint &b) { return a.minute < b.minute; });
  this->schedule_ = week;
  this->save_schedule_();
  this->sched_hash_ = points_hash(this->schedule_);
  txt->publish_state(format_day(this->schedule_, day));
  this->clear_override_();
  ESP_LOGI(TAG, "%s: %s schedule set (%u switch points a week)", this->label_, DAYS[day],
           (unsigned) this->schedule_.size());
  uint16_t minute;
  ESPTime t;
  bool time_ok = this->hub_->now_(minute, t);
  this->hub_->refresh_(this, time_ok, minute);
}

void ClevertouchRadiator::on_limit_index(size_t index) {
  if (index >= 3)
    return;
  if (this->hub_->e3_active()) {
    ESP_LOGW(TAG, "%s: another controller (the E3) is in charge; change ignored", this->label_);
    auto ai = this->limit_select_->active_index();
    if (ai.has_value())
      this->limit_select_->publish_state(*ai);
    return;
  }
  this->store_.limit = LIMITS[index];
  this->save_();
  this->limit_select_->publish_state(index);
  if (this->reported_limit_ != this->store_.limit)
    this->pend_ms_ = std::max<uint32_t>(1, millis());
}

void ClevertouchRadiator::on_temp_number(TempKind kind, float value) {
  if (kind == BOOST_TIME || kind == TEMP_BOOST) {
    // For the next boost (a running one keeps its own); nothing is sent, so
    // also while an E3 is in charge.
    if (kind == BOOST_TIME) {
      this->boost_.minutes = (uint16_t) std::max(5L, std::min(1440L, lroundf(value)));
    } else {
      int s = c_to_f10(round_half(unit_fahrenheit() ? (value - 32.0f) * 5.0f / 9.0f : value));
      this->boost_.set = (uint16_t) this->clamp_set_(s);
    }
    this->save_boost_();
    return;
  }
  if (this->hub_->e3_active()) {
    ESP_LOGW(TAG, "%s: another controller (the E3) is in charge; change ignored", this->label_);
    auto *n = kind == TEMP_OFFSET ? this->offset_number_ : this->temp_numbers_[kind];
    n->publish_state(n->state);
    return;
  }
  if (kind == TEMP_OFFSET) {
    // Sent in every answer; push it now (the radiator doesn't echo it).
    this->set_offset_f10_((int16_t) lroundf(value * (unit_fahrenheit() ? 10.0f : 18.0f)));
    ESP_LOGI(TAG, "%s: temperature offset %.1f %s", this->label_, value, unit_fahrenheit() ? "F" : "C");
    this->pend_ms_ = std::max<uint32_t>(1, millis());
    return;
  }
  // In 0.5 C steps, as the radiator keeps it: it would round anything else, and
  // its reports would never match what was sent.
  int s = c_to_f10(round_half(unit_fahrenheit() ? (value - 32.0f) * 5.0f / 9.0f : value));
  s = std::max(c_to_f10(this->min_c_), std::min(c_to_f10(this->max_c_), s));
  switch (kind) {
    case TEMP_COMFORT:
      this->store_.comfort_set = s;
      break;
    case TEMP_REDUCED:
      this->store_.reduced_set = s;
      break;
    default:
      this->store_.frost_set = s;
      break;
  }
  this->save_();
  // Pushed at once if the radiator is in that preset (or at that level of its schedule).
  uint16_t minute;
  ESPTime t;
  bool time_ok = this->hub_->now_(minute, t);
  this->hub_->refresh_(this, time_ok, minute);
  this->publish_climate_();
}

void ClevertouchRadiator::save_schedule_() {
  PointsStore ps{};
  ps.n = (uint8_t) std::min(this->schedule_.size(), MAX_POINTS);
  for (size_t i = 0; i < ps.n; i++)
    ps.pts[i] = this->schedule_[i];
  this->points_pref_.save(&ps);
}

void ClevertouchRadiator::publish_day_texts_() {
  for (int d = 0; d < 7; d++)
    if (this->day_texts_[d] != nullptr)
      this->day_texts_[d]->publish_state(format_day(this->schedule_, d));
}

void ClevertouchRadiator::set_override_(uint8_t level, uint8_t byte, bool time_ok, uint16_t now_minute) {
  this->override_ = true;
  this->override_level_ = level;
  this->override_byte_ = byte;
  this->override_start_ = -1;
  this->override_until_ = -1;
  if (time_ok && !this->schedule_.empty())
    this->anchor_override_(now_minute);
  this->save_override_();
}

void ClevertouchRadiator::anchor_override_(uint16_t now_minute) {
  this->override_start_ = (int16_t) now_minute;
  this->override_until_ = (int16_t) next_switch_minute(this->schedule_, now_minute);
}

bool ClevertouchRadiator::override_expired_(uint16_t now_minute) const {
  return override_expired(this->override_start_, this->override_until_, now_minute);
}

void ClevertouchRadiator::clear_override_() {
  if (!this->override_)
    return;
  this->override_ = false;
  this->save_override_();
}

void ClevertouchRadiator::save_override_() {
  OverrideStore ov{};
  ov.valid = this->override_ ? 1 : 0;
  ov.level = this->override_level_;
  ov.byte = this->override_byte_;
  ov.start = this->override_start_;
  ov.until = this->override_until_;
  ov.sched_hash = this->sched_hash_;
  this->override_pref_.save(&ov);
}

bool ClevertouchRadiator::set_timer_(uint8_t level, int minutes) {
  uint32_t now = this->hub_->utc_();
  if (now == 0)
    return false;  // no clock yet
  this->timer_end_ = now + minutes * 60;
  this->timer_level_ = level;
  this->save_timer_();
  return true;
}

void ClevertouchRadiator::clear_timer_() {
  if (this->timer_end_ == 0)
    return;
  this->timer_end_ = 0;
  this->save_timer_();
}

void ClevertouchRadiator::save_timer_() {
  TimerStore ts{};
  ts.end = this->timer_end_;
  ts.level = this->timer_level_;
  this->timer_pref_.save(&ts);
}

// "boost 17.0 °C until 12:57", "... until Fri 12:57", "... until 2027-01-08 12:57".
std::string ClevertouchRadiator::timer_text_() const {
  ESPTime end = ESPTime::from_epoch_local(this->timer_end_);
  std::string when = format_time(end.hour * 60 + end.minute);
  uint32_t now = this->hub_->utc_();
  ESPTime today = ESPTime::from_epoch_local(now);
  if (now == 0 || this->timer_end_ > now + 6 * 86400)
    when = str_sprintf("%04d-%02d-%02d ", (int) end.year, (int) end.month, (int) end.day_of_month) + when;
  else if (end.day_of_week != today.day_of_week)
    when = std::string(DAY_NAMES[(end.day_of_week + 5) % 7]) + " " + when;
  return "boost " + this->level_text_(this->timer_level_) + " until " + when;
}

std::string ClevertouchRadiator::level_text_(uint8_t level) const {
  char buf[24];
  switch (level) {
    case PT_OFF:
      return "off";
    case PT_COMFORT:
      snprintf(buf, sizeof(buf), unit_fahrenheit() ? "comfort %.0f %s" : "comfort %.1f %s",
               shown_temp(this->store_.comfort_set), unit_text());
      return buf;
    case PT_REDUCED:
      snprintf(buf, sizeof(buf), unit_fahrenheit() ? "eco %.0f %s" : "eco %.1f %s",
               shown_temp(this->store_.reduced_set), unit_text());
      return buf;
    default:
      if (unit_fahrenheit())
        snprintf(buf, sizeof(buf), "%.0f %s", level / 2.0f * 9.0f / 5.0f + 32.0f, unit_text());
      else
        snprintf(buf, sizeof(buf), "%.1f %s", level / 2.0f, unit_text());
      return buf;
  }
}

void ClevertouchRadiator::update_schedule_status_(bool time_ok, uint16_t now_minute) {
  if (this->schedule_status_ == nullptr)
    return;
  std::string s;
  if (this->hub_->e3_active()) {
    s = "E3 in charge";
  } else if (this->timer_end_ != 0) {
    s = this->timer_text_();
  } else {
    switch (this->store_.mode) {
      case RAD_OFF:
        s = "off (manual)";
        break;
      case RAD_COMFORT:
        s = "comfort (manual)";
        break;
      case RAD_REDUCED:
        s = "eco (manual)";
        break;
      case RAD_FROST:
        s = "away (manual)";
        break;
      default:
        if (this->schedule_.empty()) {
          s = this->override_ ? "override " + this->level_text_(this->override_level_) + " (no schedule)"
                              : "auto without a schedule: holding";
        } else if (!time_ok) {
          s = "waiting for the clock";
        } else {
          int a = this->active_point_(now_minute);
          uint16_t next = this->schedule_[(a + 1) % this->schedule_.size()].minute;
          std::string when = format_time(next % 1440);
          if (!(next / 1440 == now_minute / 1440 && next > now_minute))
            when = std::string(DAY_NAMES[next / 1440]) + " " + when;
          s = this->override_ ? "override " + this->level_text_(this->override_level_)
                              : this->level_text_(this->schedule_[a].level);
          s += " until ";
          s += when;
        }
        break;
    }
  }
  if (!this->schedule_status_->has_state() || this->schedule_status_->state != s)
    this->schedule_status_->publish_state(s);
}

void ClevertouchRadiator::on_seq_switch(bool on) {
  if (this->hub_->e3_active()) {
    ESP_LOGW(TAG, "%s: another controller (the E3) is in charge; change ignored", this->label_);
    this->seq_switch_->publish_state(!on);
    return;
  }
  ESP_LOGI(TAG, "%s: sequential control %s", this->label_, on ? "on" : "off");
  this->seq_want_ = on ? 1 : 0;
  this->seq_switch_->publish_state(on);
  this->pend_ms_ = std::max<uint32_t>(1, millis());
}

void ClevertouchRadiator::on_pair_switch(bool on) {
  if (on)
    this->hub_->start_pairing(this);
  else
    this->hub_->cancel_pairing(this);
}

// ---------------------------------------------------------------------------
// Hub

void ClevertouchHub::setup() {
  this->boot_ms_ = millis();
  this->boot_id_ = random_uint32();
  if (this->net_node_) {
    this->self_id_ = std::max<uint32_t>(1, fnv1_hash(App.get_name().c_str()));
    this->nonces_[0] = std::max<uint32_t>(1, random_uint32());
  }
  // "Control radiators" as its restore_mode says (by default: off after a first
  // flash, then the last state); a switch only restores when asked to.
  if (this->control_switch_ != nullptr)
    this->control_switch_->publish_state(this->control_switch_->get_initial_state_with_restore_mode().value_or(false));
  // The stored-state keys keep the component's first name ("yali_radio_..."):
  // changing them would make every existing install forget its frequency
  // correction and controller ID. (The radiators' keys did change, in 1.1: see
  // open_pref.)
  this->cal_pref_ = global_preferences->make_preference<CalStore>(fnv1_hash("yali_radio_cal"), true);
  if (!this->cal_pref_.load(&this->cal_))
    this->cal_ = {0, false};
  // The correction is relative to the cc1101's frequency in the YAML. After a
  // change there (someone trying other frequencies to find radiators that a
  // badly-off module doesn't hear), a calibrated ESP stays where it found the
  // radiators: the same tuning, from the new starting point.
  uint32_t base_khz = (uint32_t) lroundf(this->base_hz_ / 1000.0f);
  uint32_t stored_khz = 0;
  this->base_pref_ = global_preferences->make_preference<uint32_t>(fnv1_hash("yali_radio_base"), true);
  if (!this->base_pref_.load(&stored_khz))
    stored_khz = 868350;  // 1.0.0 stored none: its correction is relative to 868.35 MHz
  if (stored_khz != base_khz) {
    if (this->cal_.ready) {
      float corr = this->cal_.corr + ((float) stored_khz - (float) base_khz) * 1000.0f;
      this->cal_ = fabsf(corr) <= 200e3f ? CalStore{corr, true} : CalStore{0, false};
      this->cal_pref_.save(&this->cal_);
      ESP_LOGW(TAG, "frequency in the YAML changed (%u -> %u kHz): correction now %.1f kHz", (unsigned) stored_khz,
               (unsigned) base_khz, this->cal_.corr / 1000);
    }
    this->base_pref_.save(&base_khz);
  }
  this->scan_base_ = this->cal_.ready ? this->cal_.corr : 0;
  this->ctrl_pref_ = global_preferences->make_preference<uint32_t>(fnv1_hash("yali_radio_ctrl"), true);
  if (!this->ctrl_pref_.load(&this->learned_controller_id_))
    this->learned_controller_id_ = 0;
  // 1.0.0 made its ID from the MAC as F1 + the MAC's last three bytes, which
  // radiators don't pair with, and stored it at the first pairing attempt.
  // Dropped: radiators paired to it (if any) are still answered as the ID they
  // report to, like the E3's.
  uint8_t mac[6];
  get_mac_address_raw(mac);
  uint32_t old_mac_id = 0xf1000000 | (uint32_t) mac[3] << 16 | (uint32_t) mac[4] << 8 | mac[5];
  if (this->learned_controller_id_ == old_mac_id && old_mac_id != this->mac_id_()) {
    ESP_LOGW(TAG, "controller ID %08X (from the MAC by version 1.0.0) dropped: radiators don't pair with it",
             (unsigned) old_mac_id);
    this->learned_controller_id_ = 0;
    this->ctrl_pref_.save(&this->learned_controller_id_);
  }
  this->publish_controller_id_();
  // Poll interval: as last set in Home Assistant, unless the YAML's value has
  // changed since (then the YAML's).
  this->poll_pref_ = global_preferences->make_preference<PollStore>(fnv1_hash("yali_radio_pollint"), true);
  PollStore ps{};
  if (this->poll_pref_.load(&ps) && ps.yaml_seconds == this->poll_interval_yaml_s_) {
    this->poll_interval_s_ = ps.seconds;
  } else {
    this->poll_interval_s_ = this->poll_interval_yaml_s_;
    ps = {(uint16_t) this->poll_interval_s_, (uint16_t) this->poll_interval_yaml_s_};
    this->poll_pref_.save(&ps);
  }
  if (this->poll_interval_number_ != nullptr)
    this->poll_interval_number_->publish_state(this->poll_interval_s_);
  for (auto *r : this->radiators_)
    r->setup_radiator();
  this->radio_->register_listener(this);
  if (this->shadow_ok_sensor_ != nullptr)
    this->shadow_ok_sensor_->publish_state(0);
  if (this->shadow_bad_sensor_ != nullptr)
    this->shadow_bad_sensor_->publish_state(0);
  if (this->missed_sensor_ != nullptr)
    this->missed_sensor_->publish_state(0);
  if (this->freq_sensor_ != nullptr)
    this->freq_sensor_->publish_state(this->cal_.corr / 1000);
  this->set_interval("tick", 1000, [this]() { this->tick_(); });
}

void ClevertouchHub::dump_config() {
  ESP_LOGCONFIG(TAG, "CleverTouch radio:");
  if (this->net_node_) {
    ESP_LOGCONFIG(TAG, "  Radio node (UDP port %u), master %s", (unsigned) this->net_port_,
                  this->master_ip_cfg_ != 0 ? ip_text(this->master_ip_cfg_).c_str() : "found on the network");
    ESP_LOGCONFIG(TAG, "  Frequency: %.3f MHz (from the cc1101 YAML), correction %.1f kHz (%s)", this->base_hz_ / 1e6f,
                  this->cal_.corr / 1000, this->cal_.ready ? "calibrated" : "not calibrated yet");
    return;
  }
  if (this->net_master_)
    ESP_LOGCONFIG(TAG, "  Master of radio nodes (UDP port %u)", (unsigned) this->net_port_);
  ESP_LOGCONFIG(TAG, "  Controller ID: %08X (%s)", (unsigned) this->own_id_(),
                this->config_controller_id_ != 0    ? "from the YAML"
                : this->learned_controller_id_ != 0 ? "learned"
                                                    : "from the MAC, not used yet");
  ESP_LOGCONFIG(TAG, "  Reply delay: %u ms", (unsigned) this->reply_delay_ms_);
  ESP_LOGCONFIG(TAG, "  Frequency: %.3f MHz (from the cc1101 YAML), correction %.1f kHz (%s)", this->base_hz_ / 1e6f,
                this->cal_.corr / 1000, this->cal_.ready ? "calibrated" : "not calibrated yet");
  if (this->poll_interval_s_ > 0)
    ESP_LOGCONFIG(TAG, "  Poll interval: %u s (a radiator not heard for that long is polled)",
                  (unsigned) this->poll_interval_s_);
  if (this->radiators_.empty())
    ESP_LOGCONFIG(TAG, "  No radiators configured: listening only");
  for (auto *r : this->radiators_) {
    ESP_LOGCONFIG(TAG, "  Radiator %s: radio ID %08X, %.0f W, %s panel, %u schedule points", r->label(),
                  (unsigned) r->radio_id(), r->watts_, r->front_share_ < 1.0f ? "double" : "single",
                  (unsigned) r->schedule_.size());
  }
}

// e3_ever_ is cleared once the E3 has been silent for SILENCE_MS (tick_), so the
// unsigned difference can't wrap round to "recent" 49.7 days later.
bool ClevertouchHub::e3_active() const { return this->e3_ever_ && millis() - this->e3_last_ms_ < SILENCE_MS; }

bool ClevertouchHub::may_transmit(bool log_reason) {
  const char *why = nullptr;
  if (this->control_switch_ == nullptr || !this->control_switch_->state)
    why = "control is off";
  else if (this->e3_active())
    why = "another controller (the E3) was heard in the last 5 min";
  else if (this->listening_)
    why = "listening after boot";
  else if (!this->cal_applied_)
    why = "the frequency correction comes in 30 s after boot";
  else if (!this->time_->now().is_valid())
    why = "no clock yet (the answers carry the time)";
  if (why != nullptr && log_reason)
    ESP_LOGW(TAG, "not transmitting: %s", why);
  return why == nullptr;
}

bool ClevertouchHub::now_(uint16_t &minute_of_week, ESPTime &t) {
  t = this->time_->now();
  if (!t.is_valid()) {
    minute_of_week = 0;
    return false;
  }
  int day = (t.day_of_week + 5) % 7;  // ESPTime: 1 = Sunday; here 0 = Monday
  minute_of_week = day * 1440 + t.hour * 60 + t.minute;
  return true;
}

uint32_t ClevertouchHub::utc_() const {
  ESPTime t = this->time_->now();
  return t.is_valid() ? (uint32_t) t.timestamp : 0;
}

uint32_t ClevertouchHub::own_id_() {
  if (this->config_controller_id_ != 0)
    return this->config_controller_id_;
  if (this->learned_controller_id_ != 0)
    return this->learned_controller_id_;
  return this->mac_id_();
}

uint32_t ClevertouchHub::mac_id_() {
  // In the E3's range: radiators don't pair with just any ID (in a test
  // F1686AD8 was ignored, F14F6AD8 taken; the E3 here is F14F8B6C).
  uint8_t mac[6];
  get_mac_address_raw(mac);
  return 0xf14f0000 | (uint32_t) mac[4] << 8 | mac[5];
}

void ClevertouchHub::publish_controller_id_() {
  if (this->controller_id_sensor_ == nullptr)
    return;
  const char *src = this->config_controller_id_ != 0    ? "from the YAML"
                    : this->learned_controller_id_ != 0 ? "learned"
                                                        : "from the MAC, not used yet";
  this->controller_id_sensor_->publish_state(str_sprintf("%08X (%s)", (unsigned) this->own_id_(), src));
}

ClevertouchRadiator *ClevertouchHub::find_(uint32_t radio_id) {
  if (radio_id == 0)
    return nullptr;
  for (auto *r : this->radiators_)
    if (r->radio_id() == radio_id)
      return r;
  return nullptr;
}

void ClevertouchHub::refresh_(ClevertouchRadiator *r, bool time_ok, uint16_t minute) {
  if (this->e3_active() || !r->store_.valid)
    return;  // the E3 decides (mirrored), or the radiator's state isn't known yet
  if (r->timer_end_ != 0 && time_ok && this->utc_() >= r->timer_end_) {
    r->clear_timer_();
    ESP_LOGI(TAG, "%s: boost over", r->label());
  }
  if (r->override_ && time_ok && !r->schedule_.empty()) {
    if (r->override_start_ < 0) {
      // Made before the clock was set: it holds until the next switch point from now.
      r->anchor_override_(minute);
      r->save_override_();
    } else if (r->override_expired_(minute)) {
      r->clear_override_();
      ESP_LOGI(TAG, "%s: next switch point reached, back to the schedule", r->label());
    }
  }
  auto d = r->compute_desired_(time_ok, minute);
  if (r->cur_valid_ && d.set == r->cur_set_ && d.byte == r->cur_byte_)
    return;
  r->cur_valid_ = true;
  r->cur_set_ = d.set;
  r->cur_byte_ = d.byte;
  r->pend_ms_ = std::max<uint32_t>(1, millis());
  ESP_LOGI(TAG, "%s: now %.1f C, %s", r->label(), d.byte == 0x01 ? 0.0f : round_half(f10_to_c(d.set)),
           mode_name(d.byte));
  r->publish_climate_();
}

// Runs before ESPHome's own write of the preferences to flash (shutdown goes
// from the lowest setup priority up).
void ClevertouchHub::on_shutdown() {
  for (auto *r : this->radiators_)
    r->save_energy_(true);
}

void ClevertouchHub::tick_() {
  if (this->net_node_) {
    this->node_tick_();
    return;
  }
  if (this->net_master_)
    this->master_tick_();
  uint32_t now = millis();
  uint16_t minute;
  ESPTime t;
  bool time_ok = this->now_(minute, t);
  // Latched timers (millis() wraps every 49.7 days).
  if (this->listening_ && now - this->boot_ms_ >= this->listen_after_boot_ms_)
    this->listening_ = false;
  if (this->e3_ever_ && now - this->e3_last_ms_ >= SILENCE_MS) {
    this->e3_ever_ = false;
    for (auto *r : this->radiators_)
      r->e3_valid_ = false;
  }
  if (!this->notice_.empty() && (int32_t) (now - this->notice_until_) >= 0)
    this->notice_.clear();
  for (auto *r : this->radiators_)
    r->save_energy_(false);
  bool tx = this->may_transmit();

  // Status, and the climate entities switch between mirroring the E3 and own state.
  std::string st;
  if (this->radio_->is_failed())
    st = "radio not working: check the CC1101 wiring";
  else if (this->pairing_ != nullptr)
    st = std::string("pairing ") + this->pairing_->label() + ": put the radiator in pairing mode";
  else if (!this->notice_.empty())
    st = this->notice_;
  else if (this->radiators_.empty())
    st = "listening only (no radiators configured)";
  else if (this->e3_active())
    st = "E3 active (monitoring)";
  else if (this->control_switch_ == nullptr || !this->control_switch_->state)
    st = "monitoring (control off)";
  else if (this->listening_)
    st = "listening after boot";
  else if (!this->cal_applied_)
    st = "starting (the frequency correction comes in 30 s after boot)";
  else if (!time_ok)
    st = "waiting for the clock";
  else
    st = "controlling";
  if (st != this->last_status_) {
    bool mirror_changed = (this->last_status_ == "E3 active (monitoring)") != (st == "E3 active (monitoring)");
    this->last_status_ = st;
    ESP_LOGI(TAG, "status: %s", st.c_str());
    if (this->status_sensor_ != nullptr)
      this->status_sensor_->publish_state(st);
    if (mirror_changed)
      for (auto *r : this->radiators_)
        r->publish_climate_();
  }

  // Frequency: the stored correction 30 s after boot; if nothing valid is heard
  // for 10 min (radiators report every 2.5-4 min), scan +-150 kHz, 5 min each.
  // Only with a radiator to hear (one with a radio ID) and not while pairing:
  // before the first pairing, without an E3, silence is normal, and a scan
  // would tune away from the radiator about to be paired. With radio nodes, only
  // for radiators this ESP's own radio has heard: the nodes may hear the rest.
  bool expect_rx = false;
  for (auto *r : this->radiators_)
    expect_rx |= r->radio_id() != 0 && (!this->net_master_ || r->heard_here_);
  if (!this->cal_applied_) {
    if (now - this->boot_ms_ > 30000) {
      this->cal_applied_ = true;
      this->last_rx_ms_ = now;
      this->scan_ms_ = now;
      ESP_LOGI(TAG, "frequency correction %.1f kHz (%s)", this->cal_.corr / 1000,
               this->cal_.ready ? "stored" : "not calibrated yet");
      this->retune_(this->base_hz_ + this->cal_.corr);
    }
  } else if (expect_rx && this->pairing_ == nullptr && now - this->last_rx_ms_ > 600000 &&
             now - this->scan_ms_ > 300000) {
    static const float SCAN[5] = {0, -75e3f, 75e3f, -150e3f, 150e3f};
    if (this->cal_.ready)
      this->scan_base_ = this->cal_.corr;  // the stored correction stays in flash until a new one is found
    this->scan_i_ = (this->scan_i_ + 1) % 5;
    this->cal_ = {std::max(-200e3f, std::min(200e3f, this->scan_base_ + SCAN[this->scan_i_])), false};
    this->scan_ms_ = now;
    ESP_LOGW(TAG, "nothing received for %u s, scanning: correction %.0f kHz",
             (unsigned) ((now - this->last_rx_ms_) / 1000), this->cal_.corr / 1000);
    this->retune_(this->base_hz_ + this->cal_.corr);
  }

  // After boot, once the frequency correction is in: poll each radiator not
  // heard yet, one every 2 s, 3 rounds at most, so its values show up in
  // seconds instead of with its next report (2.5-4 min). A poll only makes the
  // radiator report (an E3 would answer it as usual; tested). Not while an E3
  // is heard, and this firmware still doesn't answer while listening after boot.
  size_t boot_polls = 3 * this->radiators_.size();
  if (this->cal_applied_ && this->boot_poll_n_ < boot_polls && now - this->boot_poll_ms_ >= 2000 &&
      this->control_switch_ != nullptr && this->control_switch_->state && !this->e3_active()) {
    while (this->boot_poll_n_ < boot_polls) {
      auto *r = this->radiators_[this->boot_poll_n_++ % this->radiators_.size()];
      if (r->radio_id() != 0 && r->last_df_ms_ == 0) {
        ESP_LOGD(TAG, "%s: polling after boot", r->label());
        this->send_poll_(r, 0);
        this->boot_poll_ms_ = now;
        break;
      }
    }
  }

  // Poll interval: a radiator not heard for that long is polled (its own
  // reports come every 2.5-4 min, so only up to 4 min makes sense). The one
  // waiting longest first, and at most one poll every 4 s in all, which keeps
  // the polls under 0.5 % airtime (the band allows 1 %) with any number of
  // radiators. Only radiators heard in the last 20 min (not one switched off),
  // and not one whose change is being pushed (that polls anyway).
  if (this->poll_interval_s_ > 0 && tx && now - this->interval_poll_ms_ >= 4000) {
    uint32_t iv = this->poll_interval_s_ * 1000;
    ClevertouchRadiator *due = nullptr;
    for (auto *r : this->radiators_) {
      if (r->radio_id() == 0 || r->last_df_ms_ == 0 || r->pend_ms_ != 0 || r->join_ms_ != 0)
        continue;
      if (now - r->last_df_ms_ < iv || (r->interval_poll_ms_ != 0 && now - r->interval_poll_ms_ < iv))
        continue;
      if (due == nullptr || (int32_t) (r->last_df_ms_ - due->last_df_ms_) < 0)
        due = r;
    }
    if (due != nullptr) {
      due->interval_poll_ms_ = std::max<uint32_t>(1, now);
      this->interval_poll_ms_ = now;
      ESP_LOGD(TAG, "%s: polling (no report for %u s)", due->label(), (unsigned) ((now - due->last_df_ms_) / 1000));
      this->send_poll_(due, 0);
    }
  }

  // Desired state per radiator, and the change procedure (as the E3 does it):
  // poll (19) about once a second until the radiator reports (the report is
  // answered with the new state), repeat that answer until the 01 ack, stop
  // when a report shows the new state. Gives up after 90 s; the next regular
  // report is answered with the new state anyway. Only for a radiator heard in
  // the last 20 min: one that is off isn't polled once a second for nothing.
  // Starts with another radiator each second, so one that doesn't answer can't
  // hold up the others.
  uint32_t polls = 0;
  this->tick_n_++;
  for (size_t k = 0; k < this->radiators_.size(); k++) {
    auto *r = this->radiators_[(this->tick_n_ + k) % this->radiators_.size()];
    this->refresh_(r, time_ok, minute);
    r->update_schedule_status_(time_ok, minute);
    // Reporting: heard in the last 20 min. Unknown until a report comes or 20
    // min have passed since boot. Forgotten then, so that it can't look recent
    // again when millis() wraps.
    if (r->last_df_ms_ != 0 && now - r->last_df_ms_ >= REPORTING_MS)
      r->last_df_ms_ = 0;
    if (now - this->boot_ms_ > REPORTING_MS)
      this->reporting_known_ = true;
    if (r->reporting_sensor_ != nullptr && r->radio_id() != 0) {
      bool heard = r->last_df_ms_ != 0;
      if ((heard || this->reporting_known_) &&
          (!r->reporting_sensor_->has_state() || r->reporting_sensor_->state != heard)) {
        if (!heard)
          ESP_LOGW(TAG, "%s: no report for 20 min (out of range, switched off, or no longer paired?)", r->label());
        r->reporting_sensor_->publish_state(heard);
      }
    }
    if (r->join_ms_ != 0) {
      // Just paired: it should report within ~2 s by itself; if not, poll it
      // (like a change, also in the first 5 min after boot).
      if (r->last_df_ms_ != 0 && (int32_t) (r->last_df_ms_ - r->join_ms_) > 0) {
        r->join_ms_ = 0;
      } else if (now - r->join_ms_ > 30000) {
        ESP_LOGW(TAG, "%s: no report since pairing; it shows up with its next regular report (2.5-4 min)", r->label());
        r->join_ms_ = 0;
      } else if (now - r->join_ms_ > 2500 && this->control_switch_ != nullptr && this->control_switch_->state &&
                 !this->e3_active()) {
        this->send_poll_(r, 0);
      }
    }
    if (r->pend_ms_ == 0 || r->radio_id() == 0)
      continue;
    if (!tx) {
      // Listening after boot, control off or an E3 active: the 90 s start when
      // this may transmit.
      r->pend_ms_ = std::max<uint32_t>(1, now);
      continue;
    }
    if (r->last_df_ms_ == 0) {
      // Not heard since boot or in 20 min (switched off, out of range, or
      // paired to an ID our polls don't use yet): polls wouldn't reach it. Its
      // next report is answered with the change; the 90 s start then.
      r->pend_ms_ = std::max<uint32_t>(1, now);
      continue;
    }
    // Signed: a change from the schedule is stamped in refresh_() above, after "now".
    if ((int32_t) (now - r->pend_ms_) > (int32_t) CHANGE_TIMEOUT_MS) {
      ESP_LOGW(TAG, "%s: change not confirmed in 90 s; it goes with the next report", r->label());
      r->pend_ms_ = 0;
      continue;
    }
    if (now - r->last_tx_ms_ < 1000 || now - r->last_df_ms_ < 1000)
      continue;  // a cycle is running
    if (polls >= POLLS_A_TICK)
      continue;  // the others in the next ticks
    uint32_t delay = POLL_SPACING_MS * polls++;
    bool answered = r->last_tx_ms_ != 0 && (int32_t) (r->last_tx_ms_ - r->pend_ms_) >= 0;
    if (answered && !r->acked_ && !r->last_45_.empty()) {
      ESP_LOGD(TAG, "%s: no ack yet, repeating the answer", r->label());
      r->last_tx_ms_ = now;
      this->send_after_(r, r->last_45_, delay);
    } else {
      this->send_poll_(r, delay);
    }
  }

  // Pairing beacon, once a second, alternating the two forms the E3 sends.
  if (this->pairing_ != nullptr) {
    if ((int32_t) (now - this->pairing_until_) > 0) {
      this->stop_pairing_("no radiator joined in 2 min");
    } else if (this->control_switch_ == nullptr || !this->control_switch_->state) {
      this->stop_pairing_("\"Control radiators\" was turned off");
    } else if (this->e3_active()) {
      this->stop_pairing_("another controller (the E3) was heard");
    } else if (this->cal_applied_) {  // not before the frequency correction is in
      uint32_t id = this->own_id_();
      std::vector<uint8_t> e;
      if (this->beacon_n_ & 1) {
        put_u32(e, id);
        e.insert(e.end(), {0xc6, 0xf1, 0x10, 0x00, this->beacon_n_});
      } else {
        put_u32(e, (id & 0x00ffffff) | 0xd0000000);
        e.insert(e.end(), {0xc6, 0xd0, 0x00, 0x00, this->beacon_n_});
      }
      e.insert(e.end(), {0x00, 0x00, 0x03, 0x04});
      append_crc(e);
      // From every radio in turn, 150 ms apart, so the radiator hears one
      // wherever it is (its join request then comes to whichever hears it).
      this->send_(nullptr, e, 0, false);
      uint32_t slot = 1;
      for (size_t k = 1; k <= this->nodes_.size(); k++)
        if (this->radio_usable_(k))
          this->send_at_(k, e, now + 150 * slot++);
      this->beacon_n_ = this->beacon_n_ == 255 ? 1 : this->beacon_n_ + 1;
    }
  }

  // Devices heard that aren't configured: radiators with their setpoint (for
  // finding radio IDs), anything else with its commands (for adding support).
  if (this->unassigned_sensor_ != nullptr && now - this->last_list_ms_ > 60000) {
    this->last_list_ms_ = now;
    std::string s;
    for (auto it = this->unknown_.begin(); it != this->unknown_.end();) {
      const Heard &h = it->second;
      // Not heard for 30 min, or configured since (paired here: the frame it
      // broadcast on entering pairing mode).
      if (now - h.ms > 1800000 || this->find_(it->first) != nullptr) {
        it = this->unknown_.erase(it);
        continue;
      }
      std::string item = str_sprintf("%s%08X ", s.empty() ? "" : ", ", (unsigned) it->first);
      if (h.has_df) {
        item += str_sprintf("%.1f%s %s", shown_temp(h.set), unit_fahrenheit() ? "F" : "C", mode_name(h.byte));
      } else {
        item += "cmd";
        for (uint8_t i = 0; i < h.n_cmds; i++)
          item += str_sprintf("%s%02x", i ? "," : " ", h.cmds[i]);
        if ((h.to & 0x00ffffff) == 0x00ffffff)
          item += " broadcast";
      }
      if (s.size() + item.size() <= 255)
        s += item;
      ++it;
    }
    if (s.empty())
      s = "none";
    if (this->unassigned_sensor_->state != s)
      this->unassigned_sensor_->publish_state(s);
  }
}

void ClevertouchHub::on_packet(const std::vector<uint8_t> &packet, float freq_offset, float rssi, uint8_t lqi) {
  // [len, sender(4), c6, receiver(4), cmd, ..., crc lo, crc hi]
  std::vector<uint8_t> p;
  p.reserve(packet.size() + 1);
  p.push_back((uint8_t) packet.size());
  p.insert(p.end(), packet.begin(), packet.end());
  if (p.size() < 13) {
    ESP_LOGD(TAG, "short %s", format_hex_pretty(p).c_str());
    return;
  }
  uint16_t c = crc16(p, 1, p.size() - 2);
  bool ok = c == (p[p.size() - 2] | p[p.size() - 1] << 8);
  ESP_LOGD(TAG, "%s %s  rssi %.0f lqi %u  foff %.1f kHz", ok ? "rx " : "BAD", format_hex_pretty(p).c_str(), rssi, lqi,
           freq_offset / 1000.0f);
  if (!ok)
    return;
  if (this->net_node_) {
    this->node_forward_(p, rssi, lqi, freq_offset);
    return;
  }
  if (this->net_master_) {
    this->enqueue_rx_(p, 0, millis(), rssi, freq_offset);
    return;
  }
  this->cur_rx_ms_ = millis();
  this->cur_best_radio_ = 0;
  this->process_packet_(p, true, freq_offset, rssi);
}

// Any radiator's reports (report_size_ok) and acknowledgements (16 bytes),
// never a controller's frames (a pairing accept is also cmd 01, but 14 bytes;
// so is the acknowledgement of a radiator without the 0a 47 tag, left out here).
bool ClevertouchHub::radiator_frame_(const std::vector<uint8_t> &p) {
  uint8_t cmd = p[10];
  return p[5] == 0xc6 && ((cmd == 0xdf && report_size_ok(p.size())) || (cmd == 0x01 && p.size() == 16));
}

void ClevertouchHub::process_packet_(const std::vector<uint8_t> &p, bool local, float local_foff, float rssi) {
  if (local && p[5] == 0xc6 && this->cal_applied_)
    this->last_rx_ms_ = millis();

  uint32_t from = get_u32(p, 1), to = get_u32(p, 6);
  uint8_t cmd = p[10];
  if (this->pairing_ != nullptr && p.size() == 14 && cmd == 0x00 && to == this->own_id_()) {
    this->handle_join_(from);
    return;
  }
  ClevertouchRadiator *r = this->find_(from);
  if (r != nullptr) {
    // Radiators are the frequency reference (hearing them, and being heard by
    // them); an E3 or another ESP sits at its own crystal's offset. Ours here,
    // radiators not configured here below. Each radio calibrates from what it
    // heard itself: a node's offset says nothing about this ESP's.
    if (local && p[5] == 0xc6)
      this->calibrate_(local_foff);
    if (this->net_master_)
      this->note_links_(r, this->cur_rssi_);
    this->handle_radiator_(r, to, p, rssi);
    return;
  }
  ClevertouchRadiator *dst = this->find_(to);
  if (dst != nullptr) {
    // Another controller talking to one of our radiators (a radio never hears
    // its own transmissions, and a master drops what its nodes hear of them):
    // an E3, or another ESP configured with the same radiator. It is in
    // charge. Traffic to radiators we don't have is ignored, so several ESPs
    // can each control their own set of radiators.
    this->controller_heard_(from, dst, "heard talking to");
    if (cmd == 0x45 && p.size() == 57 && p[34] == 0x94 && p[38] == 0xe1 && p[51] == 0xb2)
      this->handle_e3_answer_(dst, p);
    return;
  }
  // Not devices: our controller ID (another ESP answering its own radiators,
  // or an E3 talking to radiators we don't have) and its "d0" pairing beacon.
  if (from == this->own_id_() || from == ((this->own_id_() & 0x00ffffff) | 0xd0000000))
    return;
  // Any radiator is a frequency reference, never a controller's frames: an E3
  // or another ESP sits at its own crystal's offset. Before its first pairing a
  // fresh install has no radiator of its own, and uncalibrated its pairing
  // beacon may be too far off to be heard.
  if (local && radiator_frame_(p))
    this->calibrate_(local_foff);
  if (std::find(this->ignored_.begin(), this->ignored_.end(), from) != this->ignored_.end())
    return;
  this->note_unknown_(from, to, p);
}

void ClevertouchHub::controller_heard_(uint32_t id, ClevertouchRadiator *r, const char *how) {
  if (!this->e3_active())
    ESP_LOGI(TAG, "controller %08X %s %s: monitoring only while it is active", (unsigned) id, how, r->label());
  this->e3_last_ms_ = millis();
  this->e3_ever_ = true;
  // It is in charge: drop answers that are still waiting for their reply delay.
  for (size_t i = 0; i < this->radiators_.size(); i++) {
    auto *a = this->radiators_[i];
    if (!a->answer_queued_)
      continue;
    this->cancel_timeout(TIMEOUT_SLOT + i);
    a->answer_queued_ = false;
    a->pending_s_ = a->answered_s_;  // not sent: the other controller's answer counts it
    a->answered_s_ = 0;
    a->acked_ = true;
    a->last_tx_ms_ = 0;
  }
}

void ClevertouchHub::handle_radiator_(ClevertouchRadiator *r, uint32_t to, const std::vector<uint8_t> &frame,
                                      float rssi) {
  uint32_t now = millis();
  std::vector<uint8_t> p = frame;
  int timer_min = take_timer_tag(p);
  if (r->signal_sensor_ != nullptr)
    r->signal_sensor_->publish_state(rssi);
  uint8_t cmd = p[10];
  // 01 = the radiator acknowledges an answer. Ours if we answered just now:
  // its heating seconds count now (it has reset its counters).
  if (cmd == 0x01) {
    if (r->last_tx_ms_ != 0 && now - r->last_tx_ms_ < 3000) {
      r->local_seen_ = false;
      if (!r->acked_) {
        r->acked_ = true;
        r->add_energy_(r->answered_s_);
        r->answered_s_ = 0;
        ESP_LOGD(TAG, "%s: answer acknowledged (%u ms after the report)", r->label(),
                 (unsigned) (now - r->last_tx_ms_));
      }
    } else if ((to & 0x00ffffff) != 0x00ffffff && r->join_ms_ == 0) {
      // Not ours: another controller answered, also if that wasn't heard here.
      // (An unpaired radiator broadcasts an 01, and one follows pairing.)
      // Only shortly after a report (an E3 repeats its answer about once a
      // second until the ack; up to 4 s seen) and not while pairing it: a
      // paired radiator also sends one 01 to its controller when it enters
      // pairing mode, which isn't an answer.
      if (r->last_df_ms_ == 0 || now - r->last_df_ms_ > 10000 || this->pairing_ == r) {
        // Unless its report was only missed here: then the report confirming
        // the answer follows within ~0.1 s (below). After the pairing one, none.
        r->lone_01_ms_ = this->pairing_ == r ? 0 : std::max<uint32_t>(1, now);
        r->lone_01_to_ = to;
        ESP_LOGD(TAG, "%s: 01 to %08X without a report (pairing mode?), not an answer", r->label(), (unsigned) to);
        return;
      }
      this->controller_heard_(to, r, "answered");
      bool reported = r->last_df_ms_ != 0 && now - r->last_df_ms_ < 2000;
      if (reported && (r->last_ans_ms_ == 0 || now - r->last_ans_ms_ > 3000)) {
        r->add_energy_(r->pending_s_);
        r->pending_s_ = 0;
        r->last_ans_ms_ = now;
      }
    }
    return;
  }
  if (cmd != 0xdf)
    return;
  if (r->lone_01_ms_ != 0) {
    // That 01, and now the report that follows an answer: the other controller
    // answered a report that wasn't heard here.
    if (now - r->lone_01_ms_ < 1000 && to == r->lone_01_to_ && this->pairing_ != r)
      this->controller_heard_(to, r, "answered");
    r->lone_01_ms_ = 0;
  }
  // Read by fixed offsets: check the tag layout first (another radiator model
  // could send its tags in another order); never answer what isn't understood.
  if (!report_layout_ok(p)) {
    if (!r->bad_layout_logged_) {
      r->bad_layout_logged_ = true;
      ESP_LOGW(TAG, "%s: report not in the known layout, not answered: %s", r->label(), decode_tags(p).c_str());
    }
    return;
  }
  // The controller this radiator reports to: only from its reports, never from
  // a broadcast (an unpaired radiator announces itself to xxFFFFFF).
  if ((to & 0x00ffffff) != 0x00ffffff) {
    r->set_ctrl_id_(to);
    if (this->config_controller_id_ == 0 && this->learned_controller_id_ == 0) {
      this->learned_controller_id_ = to;
      this->ctrl_pref_.save(&this->learned_controller_id_);
      ESP_LOGI(TAG, "controller ID learned from %s: %08X", r->label(), (unsigned) to);
      this->publish_controller_id_();
    }
  }

  // Status report: df 20 3x 0y 40 | 4b room | 8a set mode | e1 00 limit delivered% asked% | da c1 c2 | 0a 47
  // (some radiators leave out the 0a tag)
  r->last_df_ms_ = now;
  r->last_df_ = p;
  // Its own open-window detection: frost protection by itself, whatever it is
  // sent, until the detection ends (also by itself).
  bool window = report_window_open(p);
  if (window != r->window_open_) {
    r->window_open_ = window;
    ESP_LOGI(
        TAG, "%s: %s", r->label(),
        window ? "open window detected (frost protection until the radiator ends it)" : "open-window detection over");
  }
  if (r->window_sensor_ != nullptr && (!r->window_sensor_->has_state() || r->window_sensor_->state != window))
    r->window_sensor_->publish_state(window);
  float room = f10_to_c(p[16] << 8 | p[17]);
  int set = p[19] << 8 | p[20];
  uint8_t byte = p[21];
  // Heating seconds since the last answered report: counter 1 at the delivered
  // (limited) power, counter 2 at the asked power. A single panel is all front
  // panel; on a double panel the limit throttles only the front panel, so the
  // back panel counts at the asked power. They count once the radiator confirms
  // our answer to this report (it resets them when it gets the answer).
  int c1 = p[28] << 8 | p[29];
  int c2 = p[30] << 8 | p[31];
  if (!r->acked_) {
    if (c1 == 0 && c2 == 0 && r->last_tx_ms_ != 0 && now - r->last_tx_ms_ < 3000) {
      // The confirmation after our answer (counters reset): it arrived, though
      // its 01 wasn't heard here.
      r->acked_ = true;
      r->local_seen_ = false;
      r->add_energy_(r->answered_s_);
    }
    // Otherwise the answer didn't arrive: these counters still include those seconds.
    r->answered_s_ = 0;
  }
  r->pending_s_ = r->front_share_ * c1 + (1.0f - r->front_share_) * c2;
  r->room_c_ = roundf(room * 10) / 10;
  r->power_ = p[25];
  r->reported_limit_ = p[24];
  bool seq = p[23] & 0x01;
  if (r->seq_want_ >= 0 && seq == (r->seq_want_ == 1))
    r->seq_want_ = -1;
  if (r->seq_switch_ != nullptr && r->seq_want_ < 0 && (!r->seq_switch_->has_state() || r->seq_switch_->state != seq))
    r->seq_switch_->publish_state(seq);
  if (r->room_sensor_ != nullptr)
    r->room_sensor_->publish_state(unit_fahrenheit() ? (p[16] << 8 | p[17]) / 10.0f : r->room_c_);
  if (r->power_sensor_ != nullptr)
    r->power_sensor_->publish_state(p[25]);
  if (r->mode_sensor_ != nullptr && r->mode_sensor_->state != mode_name(byte))
    r->mode_sensor_->publish_state(mode_name(byte));
  if (r->limit_select_ != nullptr && r->store_.limit == 0) {
    auto ai = r->limit_select_->active_index();
    for (size_t i = 0; i < 3; i++)
      if (p[24] == LIMITS[i] && (!ai.has_value() || *ai != i))
        r->limit_select_->publish_state(i);
  }
  ESP_LOGI(TAG, "%s: room %.1f C, set %.1f C, %s, power %d %%, heated %d s", r->label(), room, f10_to_c(set),
           mode_name(byte), p[25], c1);

  uint16_t minute;
  ESPTime t;
  bool time_ok = this->now_(minute, t);
  // Bit 0 of df[12]: setpoint/mode changed on the radiator's own buttons. The
  // radiator wins (the E3 does the same).
  bool local = p[12] & 0x01;
  // It repeats that report until it takes an answer (which took some seconds in
  // a test): still the same change, adopted once.
  bool again = local && r->local_seen_ && set == r->local_set_ && byte == r->local_byte_;
  r->local_seen_ = local;
  r->local_set_ = set;
  r->local_byte_ = byte;
  if (local && byte == 0x04 && !time_ok)
    r->local_seen_ = false;  // a timer can't start yet: with its next report
  // A first report during an open-window detection doesn't show the mode it
  // was in: wait for the next one.
  if ((!r->store_.valid && !window) || (local && !again)) {
    if (local)
      ESP_LOGI(TAG, "%s: changed on the radiator itself", r->label());
    // A mode chosen at its buttons comes with the temperature it was last sent
    // for that mode (e.g. a number of the schedule): the preset's own is used.
    // Another one was set there along with the mode.
    int taken = r->taken_set_[mode_of_byte(byte)];
    bool chosen =
        local && r->store_.valid && mode_of_byte(byte) != r->store_.mode && (taken == 0 || abs(set - taken) <= 1);
    // A radiator just paired brings its own default temperatures: the YAML's stay.
    r->adopt_(set, byte, local, time_ok, minute, chosen || (r->new_pairing_ && !local), timer_min);
    // The answer below carries what follows from it (e.g. the schedule's
    // temperature after "auto"), not the radiator's own 0 C.
    if (local)
      this->refresh_(r, time_ok, minute);
  }
  r->new_pairing_ = false;
  // Auto's two levels are comfort's and reduced's on the radiator.
  if (!local && !window && set != SET_OFF && byte != 0x04)
    r->taken_set_[byte == 0x08 ? RAD_COMFORT : byte == 0x0b ? RAD_REDUCED : mode_of_byte(byte)] = set;
  r->publish_climate_();

  // A timer that ran out since the last tick: the state after it, not a timer
  // answered with "120 min" (what is sent when no time is left).
  if (r->timer_end_ != 0)
    this->refresh_(r, time_ok, minute);
  // The radiator rounds the setpoint by 1 (582 -> 581), so allow +-1.
  bool match = abs(set - r->cur_set_) <= 1 && byte == r->cur_byte_ &&
               (r->store_.limit == 0 || p[24] == r->store_.limit) && r->seq_want_ < 0;
  if (!this->may_transmit()) {
    // E.g. listening after boot: the radiator already has the desired state.
    if (match)
      r->pend_ms_ = 0;
    return;
  }
  if (!r->cur_valid_)
    return;  // nothing to send yet (the next tick sets it)
  bool recent = r->last_tx_ms_ != 0 && now - r->last_tx_ms_ < 2000;
  if (match && r->pend_ms_ != 0) {
    ESP_LOGI(TAG, "%s: change confirmed (%.1f s)", r->label(), std::max(0, (int) (now - r->pend_ms_)) / 1000.0f);
    r->pend_ms_ = 0;
  } else if (window && r->pend_ms_ != 0 && r->acked_ && recent && (int32_t) (r->last_tx_ms_ - r->pend_ms_) >= 0) {
    // During the open-window detection its reports keep saying frost
    // protection: an acknowledged answer carrying the change is as far as it
    // gets (no 90 s of polling). It is in every answer, so the radiator takes it
    // when the detection ends.
    ESP_LOGI(TAG, "%s: change acknowledged; the radiator takes it when its open-window detection ends", r->label());
    r->pend_ms_ = 0;
  }
  // Like the E3: answer every report, except the confirmation that follows our
  // own acknowledged answer within ~0.6 s and already shows the desired state;
  // during an open-window detection that confirmation never does, and answering
  // it again would only start another cycle.
  if (recent && (match || window) && !local && r->acked_)
    return;
  this->answer_(r, p, t);
}

void ClevertouchHub::answer_(ClevertouchRadiator *r, const std::vector<uint8_t> &df, const ESPTime &t) {
  uint32_t ctrl = r->ctrl_id_ != 0 ? r->ctrl_id_ : this->own_id_();
  uint8_t limit = r->store_.limit != 0 ? r->store_.limit : df[24];
  uint8_t e1b = df[23];
  if (r->seq_want_ >= 0)
    e1b = (uint8_t) ((e1b & 0xfe) | r->seq_want_);
  int ds = r->cur_set_;
  std::vector<uint8_t> e;
  e.reserve(56);
  put_u32(e, ctrl);
  e.push_back(0xc6);
  put_u32(e, r->radio_id());
  uint16_t off = (uint16_t) r->offset_f10_;
  uint32_t timer = 120;  // minutes: what the E3 sends without a timer, else what is left of it
  uint32_t utc = this->utc_();
  if (r->cur_byte_ == 0x04 && r->timer_end_ > utc)
    timer = std::min<uint32_t>(0xffff, (r->timer_end_ - utc + 59) / 60);
  // One tag per line.
  // clang-format off
  e.insert(e.end(), {0x45, (uint8_t) (off >> 8), (uint8_t) off,                           // temperature offset
                     0x4b, df[16], df[17],                                                // room temperature echo
                     0x3b, 0x00,
                     0x4c, 0x00, 0x00,
                     0x8e, 0x00, 0x00, 0x84,
                     0xcc, 0x00, 0x00, 0x00, 0x00,
                     0x97, df[11], (uint8_t) (df[12] & 0xfe), (uint8_t) (df[13] | 0x04),  // local-change bit cleared
                     0x94, (uint8_t) (ds >> 8), (uint8_t) ds, r->cur_byte_,               // setpoint + mode
                     0xe1, e1b, limit, df[25], df[26],                                    // sequential, limit
                     0xda, 0x00, 0x00, 0x00, 0x00,
                     0x5b, (uint8_t) (timer >> 8), (uint8_t) timer,
                     0xb2, t.hour, t.minute, t.second});                                  // clock
  // clang-format on
  append_crc(e);
  // The radiator resets its counters when it gets this answer; they count
  // once it confirms (01, or a report with reset counters).
  r->answered_s_ = r->pending_s_;
  r->pending_s_ = 0;
  r->acked_ = false;
  r->last_45_ = e;
  r->last_tx_ms_ = millis();
  // reply_delay after the report was heard (a master handles a packet 50 ms
  // after that, once the other radios' copies are in).
  uint32_t at = this->cur_rx_ms_ + this->reply_delay_ms_;
  int radio = this->radio_for_(r);
  if (radio > 0) {
    // Via a node, at that moment in its own clock: the network delay doesn't
    // shift it (as long as the message gets there in time).
    this->send_at_(radio, e, at);
    return;
  }
  int32_t wait = (int32_t) (at - millis());
  if (wait <= 0) {
    this->send_(r, e, 0);
    return;
  }
  // Dropped if another controller answers first (controller_heard_).
  r->answer_queued_ = true;
  this->set_timeout(TIMEOUT_SLOT + this->index_(r), wait, [this, r]() {
    r->answer_queued_ = false;
    this->send_(r, r->last_45_, 0);
  });
}

void ClevertouchHub::send_poll_(ClevertouchRadiator *r, uint32_t delay_ms) {
  std::vector<uint8_t> e;
  put_u32(e, r->ctrl_id_ != 0 ? r->ctrl_id_ : this->own_id_());
  e.push_back(0xc6);
  put_u32(e, r->radio_id());
  e.insert(e.end(), {0x19, 0x00});
  append_crc(e);
  this->send_after_(r, e, delay_ms);
}

// Within the tick; not any more if another controller or a report of this
// radiator came first.
void ClevertouchHub::send_after_(ClevertouchRadiator *r, const std::vector<uint8_t> &frame, uint32_t delay_ms) {
  if (delay_ms == 0) {
    this->send_(r, frame);
    return;
  }
  this->set_timeout(TIMEOUT_SLOT + POLL_SLOT + this->index_(r), delay_ms, [this, r, frame]() {
    if (!this->e3_active() && (r->last_df_ms_ == 0 || millis() - r->last_df_ms_ >= 1000))
      this->send_(r, frame);
  });
}

void ClevertouchHub::send_(ClevertouchRadiator *r, const std::vector<uint8_t> &frame, int radio, bool log) {
  if (this->control_switch_ == nullptr || !this->control_switch_->state)
    return;
  if (radio < 0)
    radio = r != nullptr ? this->radio_for_(r) : 0;
  if (radio > 0) {
    this->send_at_(radio, frame, 0);
    return;
  }
  if (this->net_master_)
    this->remember_sent_(frame);
  auto err = this->radio_->transmit_packet(frame);
  if (err != cc1101::CC1101Error::NONE) {
    ESP_LOGW(TAG, "transmit failed (error %d)", (int) err);
  } else if (log) {
    ESP_LOGD(TAG, "sent %s", format_hex_pretty(frame).c_str());
  }
}

void ClevertouchHub::send_at_(int radio, const std::vector<uint8_t> &frame, uint32_t at_ms) {
  if (this->control_switch_ == nullptr || !this->control_switch_->state)
    return;
  if (radio <= 0 || (size_t) radio > this->nodes_.size())
    return;
  NodeInfo &n = this->nodes_[radio - 1];
  if (n.boot == 0 || !n.sync.valid())
    return;  // not confirmed yet: no clock offset to time it with
  // In the node's clock; 0 there means "now".
  uint32_t node_at = 0;
  if (at_ms != 0) {
    node_at = at_ms + (uint32_t) n.sync.offset();
    if (node_at == 0)
      node_at = 1;
  }
  // tx: the node's boot, its nonce (echoed), when, the frame.
  std::vector<uint8_t> body;
  put_u32(body, n.boot);
  put_u32(body, n.nonce);
  put_u32(body, node_at);
  body.push_back((uint8_t) frame.size());
  body.insert(body.end(), frame.begin(), frame.end());
  this->remember_sent_(frame);
  this->net_send_(n.ip, n.port, NET_TX, body);
  ESP_LOGD(TAG, "sent via %s%s %s", n.name.c_str(),
           at_ms != 0 ? str_sprintf(" (in %d ms)", (int) (at_ms - millis())).c_str() : "",
           format_hex_pretty(frame).c_str());
}

uint32_t ClevertouchHub::index_(ClevertouchRadiator *r) const {
  return std::find(this->radiators_.begin(), this->radiators_.end(), r) - this->radiators_.begin();
}

void ClevertouchHub::handle_e3_answer_(ClevertouchRadiator *r, const std::vector<uint8_t> &p) {
  uint32_t now = millis();
  // While the E3 is in charge its setpoint/mode (94) is the state; carried
  // over so control continues from it once the E3 is gone.
  int eset = p[35] << 8 | p[36];
  uint8_t eb = p[37];
  if (!r->e3_valid_ || r->e3_set_ != eset || r->e3_byte_ != eb) {
    r->e3_valid_ = true;
    r->e3_set_ = eset;
    r->e3_byte_ = eb;
    uint16_t minute;
    ESPTime t;
    bool time_ok = this->now_(minute, t);
    r->adopt_(eset, eb, false, time_ok, minute, false, p[49] << 8 | p[50]);
    r->publish_climate_();
  }
  int16_t eoff = (int16_t) (p[11] << 8 | p[12]);
  if (eoff != r->offset_f10_) {
    ESP_LOGI(TAG, "%s: the E3's temperature offset %.1f C taken over", r->label(), eoff / 18.0f);
    r->set_offset_f10_(eoff);
  }
  if (r->limit_select_ != nullptr && r->store_.limit != p[40]) {
    for (size_t i = 0; i < 3; i++) {
      if (p[40] == LIMITS[i]) {
        r->store_.limit = p[40];
        r->save_();
        r->limit_select_->publish_state(i);
      }
    }
  }

  uint32_t prev = r->last_ans_ms_;
  uint32_t dt = now - prev;
  r->last_ans_ms_ = now;
  bool heard =
      r->last_df_ms_ != 0 && now - r->last_df_ms_ < 2000 && (prev == 0 || (int32_t) (r->last_df_ms_ - prev) > 0);
  if (!heard && prev != 0 && dt < 10000)
    return;  // a repeat, or a confirmation report not heard: nothing lost
  if (!heard) {
    // A cycle's first report, missed here. The radiator resets its counters on
    // this answer, so estimate the heating seconds lost: delivered power %
    // (echoed in this answer's e1) x time since the last answer. Over a night
    // this came within 2-6 % of the counters.
    this->missed_++;
    if (this->missed_sensor_ != nullptr)
      this->missed_sensor_->publish_state(this->missed_);
    if (prev != 0 && dt < 600000 && p[41] > 0) {
      // Delivered % for the front panel, asked % for a double panel's back panel.
      float pct = r->front_share_ * p[41] + (1.0f - r->front_share_) * p[42];
      float est = pct / 100.0f * dt / 1000.0f;
      r->add_energy_(est);
      ESP_LOGI(TAG, "%s: E3 answered a report missed here; estimated %.0f s heating", r->label(), est);
    }
    r->pending_s_ = 0;
    return;
  }
  // The E3 has answered: the report's heating seconds count.
  r->add_energy_(r->pending_s_);
  r->pending_s_ = 0;

  // Shadow check: the answer this firmware would send, against the E3's.
  // Setpoint/mode (94), timer (5b) and clock (b2) are the E3's own decisions.
  const auto &df = r->last_df_;
  if (!report_layout_ok(df))
    return;
  std::vector<uint8_t> e = {0x38};
  put_u32(e, get_u32(p, 1));
  e.push_back(0xc6);
  put_u32(e, r->radio_id());
  uint16_t off = (uint16_t) r->offset_f10_;
  // clang-format off
  e.insert(e.end(), {0x45, (uint8_t) (off >> 8), (uint8_t) off,
                     0x4b, df[16], df[17],
                     0x3b, 0x00,
                     0x4c, 0x00, 0x00,
                     0x8e, 0x00, 0x00, 0x84,
                     0xcc, 0x00, 0x00, 0x00, 0x00,
                     0x97, df[11], (uint8_t) (df[12] & 0xfe), (uint8_t) (df[13] | 0x04),
                     0x94, p[35], p[36], p[37],
                     0xe1, df[23], df[24], df[25], df[26],
                     0xda, 0x00, 0x00, 0x00, 0x00,
                     0x5b, p[49], p[50],
                     0xb2, p[52], p[53], p[54]});
  // clang-format on
  uint16_t ec = crc16(e, 1, e.size());
  e.push_back(ec & 0xff);
  e.push_back(ec >> 8);
  if (e == p) {
    this->shadow_ok_++;
  } else {
    this->shadow_bad_++;
    size_t i = 0;
    while (i < e.size() && e[i] == p[i])
      i++;
    ESP_LOGW(TAG, "shadow mismatch %s at byte %u\n  E3   %s\n  mine %s", r->label(), (unsigned) i,
             format_hex_pretty(p).c_str(), format_hex_pretty(e).c_str());
  }
  if (this->shadow_ok_sensor_ != nullptr)
    this->shadow_ok_sensor_->publish_state(this->shadow_ok_);
  if (this->shadow_bad_sensor_ != nullptr)
    this->shadow_bad_sensor_->publish_state(this->shadow_bad_);
}

void ClevertouchHub::note_unknown_(uint32_t from, uint32_t to, const std::vector<uint8_t> &p) {
  uint8_t cmd = p[10];
  auto it = this->unknown_.find(from);
  bool is_new = it == this->unknown_.end();
  if (is_new && this->unknown_.size() >= 32) {
    // Full: forget the one heard longest ago.
    auto oldest = this->unknown_.begin();
    for (auto i = this->unknown_.begin(); i != this->unknown_.end(); ++i)
      if (millis() - i->second.ms > millis() - oldest->second.ms)
        oldest = i;
    this->unknown_.erase(oldest);
  }
  Heard &h = this->unknown_[from];
  if (is_new)
    h = Heard{};
  h.to = to;
  h.len = p[0];
  h.count++;
  h.ms = millis();
  bool seen = false;
  for (uint8_t i = 0; i < h.n_cmds; i++)
    seen |= h.cmds[i] == cmd;
  if (!seen && h.n_cmds < 4)
    h.cmds[h.n_cmds++] = cmd;
  bool radiator_report = cmd == 0xdf && report_size_ok(p.size());
  if (radiator_report) {
    h.has_df = true;
    h.set = p[19] << 8 | p[20];
    h.byte = p[21];
  }
  if (is_new)
    ESP_LOGI(TAG, "%s %08X (to %08X) is not configured", radiator_report ? "radiator" : "device", (unsigned) from,
             (unsigned) to);
  // For adding support for other devices: the frame in readable form.
  if (!radiator_report) {
    ESP_LOGD(TAG, "unknown device %08X -> %08X, len %02x: %s", (unsigned) from, (unsigned) to, p[0],
             decode_tags(p).c_str());
  }
}

void ClevertouchHub::start_pairing(ClevertouchRadiator *r) {
  const char *refused = nullptr;
  if (this->control_switch_ == nullptr || !this->control_switch_->state)
    refused = "turn \"Control radiators\" on first";
  else if (this->e3_active())
    refused = "another controller (the E3) is active; unplug it and wait 5 min";
  if (refused != nullptr) {
    ESP_LOGW(TAG, "pairing %s: %s", r->label(), refused);
    this->set_notice_(std::string("pairing not started: ") + refused);
    if (r->pair_switch_ != nullptr)
      r->pair_switch_->publish_state(false);
    return;
  }
  if (this->pairing_ != nullptr && this->pairing_ != r)
    this->stop_pairing_((std::string("pairing ") + r->label() + " started").c_str());
  if (this->config_controller_id_ == 0 && this->learned_controller_id_ == 0) {
    this->learned_controller_id_ = this->own_id_();
    this->ctrl_pref_.save(&this->learned_controller_id_);
    this->publish_controller_id_();
  }
  this->pairing_ = r;
  this->pairing_until_ = millis() + PAIRING_MS;
  this->beacon_n_ = 1;
  // Not calibrated yet, but a radiator was heard: on its frequency before the first beacon.
  if (this->cal_applied_ && !this->cal_.ready && this->cal_n_ > 0)
    this->apply_calibration_();
  // A scan (nothing heard for 10 min) has moved the tuning: back to the stored
  // correction (or none) for the beacon and the radiator's frames.
  if (this->cal_applied_ && !this->cal_.ready && this->scan_i_ != 0) {
    if (!this->cal_pref_.load(&this->cal_))
      this->cal_ = {0, false};
    this->scan_i_ = 0;
    this->scan_ms_ = millis();
    ESP_LOGI(TAG, "frequency scan stopped for pairing: correction %.1f kHz", this->cal_.corr / 1000);
    this->retune_(this->base_hz_ + this->cal_.corr);
  }
  if (r->pair_switch_ != nullptr)
    r->pair_switch_->publish_state(true);
  ESP_LOGI(TAG, "pairing %s as controller %08X for 2 min: put the radiator in pairing mode now", r->label(),
           (unsigned) this->own_id_());
}

void ClevertouchHub::cancel_pairing(ClevertouchRadiator *r) {
  if (this->pairing_ == r)
    this->stop_pairing_("switched off");
  else if (r->pair_switch_ != nullptr)
    r->pair_switch_->publish_state(false);
}

void ClevertouchHub::stop_pairing_(const char *why) {
  ClevertouchRadiator *r = this->pairing_;
  if (r == nullptr)
    return;
  this->pairing_ = nullptr;
  ESP_LOGW(TAG, "pairing %s stopped: %s", r->label(), why);
  this->set_notice_(std::string("pairing ") + r->label() + " stopped: " + why);
  if (r->pair_switch_ != nullptr)
    r->pair_switch_->publish_state(false);
}

void ClevertouchHub::set_notice_(const std::string &s) {
  this->notice_ = s;
  this->notice_until_ = millis() + NOTICE_MS;
}

void ClevertouchHub::handle_join_(uint32_t radio_id) {
  ClevertouchRadiator *r = this->pairing_;
  ClevertouchRadiator *other = this->find_(radio_id);
  if (other != nullptr && other != r) {
    this->stop_pairing_(str_sprintf("radiator %08X joined, but it is configured as %s; not accepted",
                                    (unsigned) radio_id, other->label())
                            .c_str());
    return;
  }
  if (r->config_radio_id_ != 0 && r->config_radio_id_ != radio_id) {
    this->stop_pairing_(str_sprintf("radiator %08X joined, but %s has radio_id %08X in the YAML; not accepted",
                                    (unsigned) radio_id, r->label(), (unsigned) r->config_radio_id_)
                            .c_str());
    return;
  }
  this->pairing_ = nullptr;
  uint32_t ctrl = this->own_id_();
  std::vector<uint8_t> e;
  put_u32(e, ctrl);
  e.push_back(0xc6);
  put_u32(e, radio_id);
  e.insert(e.end(), {0x01, 0x00});
  append_crc(e);
  // ACCEPT_DELAY_MS after the join request was heard, from the usable radio
  // that heard it best (a node only with a clock offset to time it with).
  uint32_t at = this->cur_rx_ms_ + ACCEPT_DELAY_MS;
  int radio = 0;
  if (this->net_master_) {
    float best = NAN;
    for (size_t k = 0; k < MAX_RADIOS && k <= this->nodes_.size(); k++)
      if (!std::isnan(this->cur_rssi_[k]) && this->radio_usable_(k) &&
          (std::isnan(best) || this->cur_rssi_[k] > best)) {
        best = this->cur_rssi_[k];
        radio = (int) k;
      }
  }
  if (radio > 0) {
    this->send_at_(radio, e, at);
  } else {
    int32_t wait = std::max<int32_t>(0, (int32_t) (at - millis()));
    this->set_timeout(TIMEOUT_SLOT + ACCEPT_SLOT, wait, [this, e]() { this->send_(nullptr, e, 0); });
  }
  r->store_.radio_id = radio_id;
  if (this->net_master_)
    this->note_links_(r, this->cur_rssi_);
  r->set_ctrl_id_(ctrl);
  r->new_pairing_ = true;
  r->join_ms_ = std::max<uint32_t>(1, millis());
  r->save_();
  if (r->pair_switch_ != nullptr)
    r->pair_switch_->publish_state(false);
  r->publish_radio_id_();
  this->last_list_ms_ = millis() - 60001;  // "Unconfigured devices heard" without it, at the next tick
  this->set_notice_(str_sprintf("paired %s: radio ID %08X", r->label(), (unsigned) radio_id));
  ESP_LOGI(TAG, "paired %08X as %s (add radio_id: %08X to the YAML to keep it on a reflash)", (unsigned) radio_id,
           r->label(), (unsigned) radio_id);
}

void ClevertouchHub::calibrate_(float freq_offset) {
  // From radiators' packets: after 8 packets the first time, then every 32
  // packets if the average is more than 3 kHz off. offset = signal - tuned.
  // Pairing without a calibration: the radiator's one frame on entering pairing
  // mode, as a fresh install in a quiet house may hear nothing else.
  if (!this->cal_applied_)
    return;
  this->cal_sum_ += freq_offset;
  this->cal_n_++;
  if (this->cal_n_ < (this->cal_.ready ? 32 : this->pairing_ != nullptr ? 1 : 8))
    return;
  this->apply_calibration_();
}

void ClevertouchHub::apply_calibration_() {
  int n = this->cal_n_;
  float avg = this->cal_sum_ / n;
  this->cal_sum_ = 0;
  this->cal_n_ = 0;
  if (this->cal_.ready && fabsf(avg) <= 3000)
    return;
  this->cal_.corr = std::max(-200e3f, std::min(200e3f, this->cal_.corr + avg));
  this->cal_.ready = true;
  this->cal_pref_.save(&this->cal_);
  ESP_LOGI(TAG, "frequency correction now %.1f kHz (average offset %.1f kHz over %d packets)", this->cal_.corr / 1000,
           avg / 1000, n);
  this->retune_(this->base_hz_ + this->cal_.corr);
}

void ClevertouchHub::recalibrate() {
  this->cal_ = {0, false};
  this->cal_pref_.save(&this->cal_);
  this->scan_base_ = 0;
  this->scan_i_ = 0;
  this->scan_ms_ = millis();
  ESP_LOGI(TAG, "frequency calibration restarted");
  this->retune_(this->base_hz_);
}

void ClevertouchHub::on_poll_interval(float seconds) {
  // 0 = off, else 60-240 s (a radiator reports by itself every 150-240 s).
  long s = lroundf(seconds);
  s = s <= 0 ? 0 : std::max(60L, std::min(240L, s));
  this->poll_interval_s_ = (uint32_t) s;
  PollStore ps{(uint16_t) s, (uint16_t) this->poll_interval_yaml_s_};
  this->poll_pref_.save(&ps);
  if (this->poll_interval_number_ != nullptr)
    this->poll_interval_number_->publish_state(s);
  if (s == 0)
    ESP_LOGI(TAG, "poll interval off");
  else
    ESP_LOGI(TAG, "poll interval %ld s: a radiator not heard for that long is polled", s);
}

void ClevertouchHub::poll_all() {
  // Like the boot poll: a poll only makes the radiator report, so it is sent
  // while listening after boot too, but never while an E3 is heard.
  const char *why = nullptr;
  if (this->control_switch_ == nullptr || !this->control_switch_->state)
    why = "turn \"Control radiators\" on first";
  else if (this->e3_active())
    why = "another controller (the E3) is active";
  else if (!this->cal_applied_)
    why = "the frequency correction comes in 30 s after boot";
  if (why == nullptr) {
    uint32_t n = 0;
    for (auto *r : this->radiators_)
      if (r->radio_id() != 0)
        this->send_poll_(r, POLL_SPACING_MS * n++);
    if (n > 0) {
      ESP_LOGI(TAG, "polling %u radiators", (unsigned) n);
      return;
    }
    why = "no radiator has a radio ID";
  }
  ESP_LOGW(TAG, "poll not sent: %s", why);
  this->set_notice_(std::string("poll not sent: ") + why);
}

void ClevertouchHub::retune_(float hz) {
  // Once calibrated, the E3's 102 kHz filter (residual offsets are under
  // 10 kHz); before that 203 kHz, which heard a radiator 116 kHz off at a
  // strong signal.
  this->radio_->set_idle();
  this->radio_->set_filter_bandwidth(this->cal_.ready ? 102e3f : 203e3f);
  this->radio_->set_frequency(hz);
  this->radio_->begin_rx();
  this->cal_sum_ = 0;
  this->cal_n_ = 0;
  if (this->freq_sensor_ != nullptr)
    this->freq_sensor_->publish_state(this->cal_.corr / 1000);
}

// ---------------------------------------------------------------------------
// Several ESPs: a master and radio nodes.
//
// A node knows nothing about radiators: it forwards every packet it hears
// (with its own time of hearing and the signal) and transmits what the master
// sends, at a time in its own clock or at once. The master does everything
// else: it merges the radios' copies of a packet, keeps each radio's signal per
// radiator, and transmits to each radiator via the radio that hears it best.
// Its pings give the round trip and each node's clock offset; no clock is ever
// set.

// A message counts once: a higher seq from the same boot, or (where allowed)
// the first from a new boot.
static bool fresh_message(uint32_t &boot, uint32_t &last_seq, const NetHeader &h, bool new_boot_ok) {
  if (h.boot == boot) {
    if (h.seq <= last_seq)
      return false;
    last_seq = h.seq;
    return true;
  }
  if (!new_boot_ok)
    return false;
  boot = h.boot;
  last_seq = h.seq;
  return true;
}

static void put_name(std::vector<uint8_t> &body) {
  std::string name = App.get_name().c_str();
  if (name.size() > 63)
    name.resize(63);
  body.push_back((uint8_t) name.size());
  body.insert(body.end(), name.begin(), name.end());
}

void ClevertouchHub::loop() {
  if (!this->net_master_ && !this->net_node_)
    return;
  this->net_loop_();
  if (this->net_master_)
    this->process_rx_queue_();
  else
    this->node_tx_queue_();
}

void ClevertouchHub::net_loop_() {
  uint32_t now = millis();
  if (!this->sock_.is_open()) {
#ifdef USE_NETWORK
    if (!network::is_connected())
      return;
#else
    return;
#endif
    if (this->sock_try_ms_ != 0 && now - this->sock_try_ms_ < 5000)
      return;
    this->sock_try_ms_ = std::max<uint32_t>(1, now);
    if (!this->sock_.open(this->net_port_)) {
      ESP_LOGW(TAG, "network: UDP port %u can't be opened", (unsigned) this->net_port_);
      return;
    }
    ESP_LOGI(TAG, "network: UDP port %u open", (unsigned) this->net_port_);
    if (this->net_master_)
      this->net_broadcast_(NET_DISCOVER, {});
    else
      this->hello_ms_ = 0;  // hello at the next tick
  }
  uint8_t buf[320];
  for (int i = 0; i < 16; i++) {
    uint32_t ip = 0;
    uint16_t port = 0;
    int n = this->sock_.receive(buf, sizeof(buf), ip, port);
    if (n == 0)
      break;
    if (n < 0) {
      ESP_LOGW(TAG, "network: receive failed; opening the port again");
      this->sock_.close();
      break;
    }
    NetHeader h{};
    std::vector<uint8_t> body;
    if (!net_open(buf, n, this->net_key_, h, body)) {
      if (this->badkey_log_ms_ == 0 || now - this->badkey_log_ms_ >= 60000) {
        this->badkey_log_ms_ = std::max<uint32_t>(1, now);
        ESP_LOGW(TAG, "network: a message from %s not signed with this ESP's key, ignored (a different key there?)",
                 ip_text(ip).c_str());
      }
      continue;
    }
    if (this->net_master_)
      this->master_message_(h, body, ip, port);
    else
      this->node_message_(h, body, ip, port);
  }
}

void ClevertouchHub::net_send_(uint32_t ip, uint16_t port, uint8_t type, const std::vector<uint8_t> &body) {
  if (!this->sock_.is_open() || ip == 0)
    return;
  NetHeader h{type, this->self_id_, this->boot_id_, ++this->tx_seq_};
  this->sock_.send_to(ip, port, net_seal(h, body, this->net_key_));
}

void ClevertouchHub::net_broadcast_(uint8_t type, const std::vector<uint8_t> &body) {
  if (!this->sock_.is_open())
    return;
  NetHeader h{type, this->self_id_, this->boot_id_, ++this->tx_seq_};
  this->sock_.send_broadcast(this->net_port_, net_seal(h, body, this->net_key_));
}

uint32_t ClevertouchHub::node_index_(uint32_t id) {
  for (size_t i = 0; i < this->nodes_.size(); i++)
    if (this->nodes_[i].id == id)
      return i + 1;
  return 0;
}

// ---------------------------------------------------------------------------
// Master side

void ClevertouchHub::master_message_(const NetHeader &h, const std::vector<uint8_t> &b, uint32_t ip, uint16_t port) {
  if (h.sender == 0)
    return;  // a master's message (also our own broadcast)
  uint32_t now = millis();
  if (h.type == NET_HELLO || h.type == NET_PONG) {
    // hello: nonce, name. pong: master boot, t0 (ours, echoed), t1, frequency
    // correction, flags (1 calibrated, 2 transmits), nonce, name.
    bool pong = h.type == NET_PONG;
    if (pong ? (b.size() < 19 || get_u32(b, 0) != this->boot_id_) : b.size() < 4)
      return;  // also a pong to an earlier boot's ping
    uint32_t nonce = get_u32(b, pong ? 15 : 0);
    size_t name_at = pong ? 19 : 4;
    uint32_t t0 = pong ? get_u32(b, 4) : 0;
    bool recent = pong && t0 != 0 && now - t0 < 5000;  // a pong to our own ping of a few seconds ago
    uint32_t k = this->node_index_(h.sender);
    if (k == 0) {
      if (this->nodes_.size() >= MAX_RADIOS - 1) {
        if (this->full_warn_ms_ == 0 || now - this->full_warn_ms_ >= NODE_WARN_AGAIN_MS) {
          this->full_warn_ms_ = std::max<uint32_t>(1, now);
          ESP_LOGW(TAG, "node at %s ignored: at most %u nodes", ip_text(ip).c_str(), (unsigned) (MAX_RADIOS - 1));
        }
        return;
      }
      NodeInfo fresh{};
      fresh.id = h.sender;
      this->nodes_.push_back(fresh);
      k = this->nodes_.size();
    }
    NodeInfo &n = this->nodes_[k - 1];
    // The id is a hash of the node's name: while this node answers, another boot
    // from another address (another ESP with the same name) is ignored, or the
    // two would take turns as "restarted" and neither would work. One that really
    // moved to another address is taken once the old one has been silent for
    // NODE_ALIVE_MS (one that moved without a restart keeps its boot: at once).
    bool alive = n.boot != 0 && n.last_pong_ms != 0 && now - n.last_pong_ms < NODE_ALIVE_MS;
    if (alive && ip != n.ip && h.boot != n.boot) {
      if (ip != n.other_ip) {
        n.other_ip = ip;
        n.other_t0 = 0;
        n.other_after = false;
        n.other_live = false;
      }
      n.other_ms = std::max<uint32_t>(1, now);
      if (pong) {
        // Its pong to our challenge: a second ESP with this name (a recorded
        // message sent again from another address can't answer it).
        if (recent && n.other_t0 != 0 && t0 == n.other_t0 && h.boot == n.other_boot) {
          n.other_live = true;
          if (n.other_after && (n.other_warn_ms == 0 || now - n.other_warn_ms >= 60000)) {
            n.other_warn_ms = std::max<uint32_t>(1, now);
            ESP_LOGW(TAG, "two nodes are named %s: %s is used, %s ignored; give each node its own name", n.name.c_str(),
                     ip_text(n.ip).c_str(), ip_text(ip).c_str());
          }
        }
      } else if (n.other_after && (n.other_t0 == 0 || now - n.other_t0 >= NODE_WARN_AGAIN_MS)) {
        // Challenged only once this one has answered since (not one that
        // restarted at a new address), and again every 10 min (with the warning).
        n.other_boot = h.boot;
        n.other_t0 = std::max<uint32_t>(1, now);
        this->send_ping_(ip, port, h.boot, nonce, n.other_t0, 0xffff);
      }
      return;
    }
    bool was_usable = this->radio_usable_(k);
    uint32_t old_boot = n.boot;
    if (n.boot == 0 || h.boot != n.boot) {
      // A first contact or a new boot counts only through a pong to the ping
      // we send it now (with its nonce): a replayed older message can't move us
      // to an earlier boot.
      if (!(recent && h.boot == n.pending_boot && t0 == n.pending_t0)) {
        n.pending_boot = h.boot;
        n.pending_t0 = std::max<uint32_t>(1, now);
        this->send_ping_(ip, port, h.boot, nonce, n.pending_t0, 0xffff);
        return;
      }
      if (ip != n.ip) {
        n.other_ip = 0;  // the one ignored before (if any) is this one now
        n.other_ms = 0;
      }
      n.boot = h.boot;
      n.last_seq = h.seq;
      n.pending_t0 = 0;
      n.sync.reset();  // a new boot: its clock starts again
    } else if (!fresh_message(n.boot, n.last_seq, h, false) || (pong && !recent)) {
      return;
    }
    n.ip = ip;
    n.port = port;
    n.nonce = nonce;
    if (b.size() > name_at && name_at + 1 + b[name_at] <= b.size())
      n.name.assign(b.begin() + name_at + 1, b.begin() + name_at + 1 + b[name_at]);
    if (n.name.empty())
      n.name = ip_text(ip);
    if (n.boot != old_boot)
      ESP_LOGI(TAG, "node %s (%s) %s", n.name.c_str(), ip_text(ip).c_str(), old_boot == 0 ? "joined" : "restarted");
    if (pong) {
      n.sync.sample(t0, get_u32(b, 8), now);
      n.last_pong_ms = std::max<uint32_t>(1, now);
      n.corr_khz = (int16_t) (b[12] << 8 | b[13]) / 10.0f;
      n.calibrated = b[14] & 0x01;
      n.tx_ready = b[14] & 0x02;
      if (n.other_ms != 0)
        n.other_after = true;
      // A node that just became usable after its boot (it started after this
      // ESP, or restarted): radiators not heard since this ESP's boot are polled
      // again as after boot, also through it, instead of waiting for their own
      // reports (up to 4 min). Once per boot of the node, not each time it comes
      // back from a Wi-Fi gap.
      if (!was_usable && this->radio_usable_(k) && n.polled_boot != n.boot) {
        n.polled_boot = n.boot;
        this->boot_poll_n_ = 0;
      }
    } else {
      // It lost us: ping at once, the pong makes its radio usable again.
      this->send_ping_(n.ip, n.port, n.boot, n.nonce, std::max<uint32_t>(1, now), 0xffff);
    }
    return;
  }
  if (h.type == NET_RX) {
    uint32_t k = this->node_index_(h.sender);
    if (k == 0)
      return;  // it says hello first
    NodeInfo &n = this->nodes_[k - 1];
    if (!fresh_message(n.boot, n.last_seq, h, false) || b.size() < 9 + 13 || b[8] != b.size() - 9)
      return;
    std::vector<uint8_t> p(b.begin() + 9, b.end());
    if (p[0] != p.size() - 1 || crc16(p, 1, p.size() - 2) != (p[p.size() - 2] | p[p.size() - 1] << 8))
      return;
    float rssi = (int8_t) b[4];
    uint32_t heard = now;
    if (n.sync.valid()) {
      heard = get_u32(b, 0) - (uint32_t) n.sync.offset();
      int32_t age = (int32_t) (now - heard);
      if (age < 0) {
        heard = now;  // the offset is a few ms off
      } else if (age > 2000) {
        // Held up on the way (a Wi-Fi stall): too late to answer, and it could
        // be one of our own frames the echo filter no longer remembers.
        ESP_LOGD(TAG, "a copy from %s %d ms old, dropped", n.name.c_str(), (int) age);
        return;
      }
    }
    n.forwarded++;
    if (this->own_echo_(p)) {
      // What this ESP (or another node) just sent, heard by this node: not worth a log line.
      ESP_LOGV(TAG, "own transmission heard by %s", n.name.c_str());
      return;
    }
    ESP_LOGD(TAG, "rx  via %s %s  rssi %.0f  %u ms ago", n.name.c_str(), format_hex_pretty(p).c_str(), rssi,
             (unsigned) (now - heard));
    this->enqueue_rx_(p, (int) k, heard, rssi, NAN);
  }
}

void ClevertouchHub::master_tick_() {
  uint32_t now = millis();
  this->net_tick_n_++;
  for (auto &n : this->nodes_) {
    if (n.last_pong_ms != 0 && now - n.last_pong_ms >= NODE_ALIVE_MS) {
      n.last_pong_ms = 0;  // latched: millis() wraps
      ESP_LOGW(TAG, "node %s not answering; its radio isn't used", n.name.c_str());
    }
    if (n.other_ms != 0 && now - n.other_ms >= 30000) {
      n.other_ip = 0;  // the other one with its name is gone (latched as above)
      n.other_ms = 0;
    }
  }
  if (!this->sock_.is_open())
    return;
  if (this->net_tick_n_ % 60 == 0)
    this->net_broadcast_(NET_DISCOVER, {});  // nodes that lost us (or we them) say hello
  if (this->net_tick_n_ % 5 == 0) {
    for (auto &n : this->nodes_)
      if (n.boot != 0)
        this->send_ping_(n.ip, n.port, n.boot, n.nonce, std::max<uint32_t>(1, millis()),
                         (uint16_t) std::min<uint32_t>(0xffff, n.sync.last_rtt()));
    this->publish_nodes_();
  }
}

// ping: the node's boot, its nonce (echoed), master time, last round trip.
void ClevertouchHub::send_ping_(uint32_t ip, uint16_t port, uint32_t node_boot, uint32_t nonce, uint32_t t0,
                                uint16_t rtt) {
  std::vector<uint8_t> body;
  put_u32(body, node_boot);
  put_u32(body, nonce);
  put_u32(body, t0);
  body.push_back(rtt >> 8);
  body.push_back(rtt);
  this->net_send_(ip, port, NET_PING, body);
}

void ClevertouchHub::enqueue_rx_(const std::vector<uint8_t> &p, int radio, uint32_t heard, float rssi, float foff) {
  if (this->own_echo_(p)) {
    ESP_LOGV(TAG, "own transmission heard by %s", this->radio_name_(radio).c_str());
    return;
  }
  for (auto &e : this->rxq_) {
    if (e.p != p || (uint32_t) abs((int32_t) (heard - e.heard)) >= RX_SAME_MS)
      continue;
    if (std::isnan(e.rssi[radio]) || rssi > e.rssi[radio])
      e.rssi[radio] = rssi;
    if (radio == 0 && !e.has_local) {
      e.has_local = true;
      e.local_foff = foff;
    }
    if (!e.done) {
      if ((int32_t) (heard - e.heard) < 0)
        e.heard = heard;  // this radio heard it first
      return;
    }
    // A copy that came after the packet was handled: its signal still counts,
    // and this ESP's own copy still calibrates.
    ClevertouchRadiator *r = this->find_(get_u32(p, 1));
    if (r != nullptr) {
      float one[MAX_RADIOS];
      std::fill(one, one + MAX_RADIOS, NAN);
      one[radio] = rssi;
      this->note_links_(r, one);
    }
    if (radio == 0 && (r != nullptr ? p[5] == 0xc6 : radiator_frame_(p)))
      this->calibrate_(foff);
    return;
  }
  RxCopy c;
  c.p = p;
  c.heard = heard;
  std::fill(c.rssi, c.rssi + MAX_RADIOS, NAN);
  c.rssi[radio] = rssi;
  c.has_local = radio == 0;
  c.local_foff = foff;
  c.done = false;
  c.done_ms = 0;
  this->rxq_.push_back(c);
}

void ClevertouchHub::process_rx_queue_() {
  uint32_t now = millis();
  while (true) {
    int next = -1;
    for (size_t i = 0; i < this->rxq_.size(); i++) {
      const auto &e = this->rxq_[i];
      if (e.done || (int32_t) (now - e.heard) < (int32_t) RX_HOLD_MS)
        continue;
      if (next < 0 || (int32_t) (e.heard - this->rxq_[next].heard) < 0)
        next = (int) i;
    }
    if (next < 0)
      break;
    RxCopy &e = this->rxq_[next];
    e.done = true;
    e.done_ms = std::max<uint32_t>(1, now);
    this->cur_rx_ms_ = e.heard;
    float best = NAN;
    this->cur_best_radio_ = 0;
    for (size_t k = 0; k < MAX_RADIOS; k++) {
      this->cur_rssi_[k] = e.rssi[k];
      if (!std::isnan(e.rssi[k]) && (std::isnan(best) || e.rssi[k] > best)) {
        best = e.rssi[k];
        this->cur_best_radio_ = (int) k;
      }
    }
    std::vector<uint8_t> p = e.p;  // handling it may add to the queue
    bool local = e.has_local;
    float foff = e.local_foff;
    this->process_packet_(p, local, foff, best);
  }
  this->rxq_.erase(
      std::remove_if(this->rxq_.begin(), this->rxq_.end(),
                     // Handled ones kept 2.5 s: node copies are taken up to 2 s old.
                     [now](const RxCopy &e) { return e.done ? now - e.done_ms > 2500 : now - e.heard > 5000; }),
      this->rxq_.end());
}

void ClevertouchHub::remember_sent_(const std::vector<uint8_t> &frame) {
  uint32_t now = millis();
  this->sent_.erase(std::remove_if(this->sent_.begin(), this->sent_.end(),
                                   [now](const SentFrame &s) { return now - s.ms > ECHO_MS; }),
                    this->sent_.end());
  if (this->sent_.size() >= 32)
    this->sent_.erase(this->sent_.begin());
  this->sent_.push_back({frame, now});
}

bool ClevertouchHub::own_echo_(const std::vector<uint8_t> &p) {
  uint32_t now = millis();
  for (const auto &s : this->sent_)
    if (now - s.ms < ECHO_MS && s.f.size() + 1 == p.size() && std::equal(s.f.begin(), s.f.end(), p.begin() + 1))
      return true;
  return false;
}

void ClevertouchHub::note_links_(ClevertouchRadiator *r, const float *rssi) {
  uint32_t now = std::max<uint32_t>(1, millis());
  size_t n = std::min(MAX_RADIOS, 1 + this->nodes_.size());
  for (size_t k = 0; k < n; k++) {
    if (std::isnan(rssi[k]))
      continue;
    r->link_rssi_[k] = r->link_ms_[k] == 0 ? rssi[k] : 0.7f * r->link_rssi_[k] + 0.3f * rssi[k];
    r->link_ms_[k] = now;
  }
  if (!std::isnan(rssi[0]))
    r->heard_here_ = true;
  this->radio_for_(r);  // the choice (and a log line when it changes)
  this->publish_path_(r);
}

bool ClevertouchHub::radio_usable_(int radio) const {
  if (radio == 0)
    return !this->radio_->is_failed();
  if (radio < 0 || (size_t) radio > this->nodes_.size())
    return false;
  const NodeInfo &n = this->nodes_[radio - 1];
  return n.tx_ready && n.sync.valid() && n.last_pong_ms != 0 && millis() - n.last_pong_ms < NODE_ALIVE_MS;
}

bool ClevertouchHub::name_clash_(int radio) const {
  if (radio <= 0 || (size_t) radio > this->nodes_.size())
    return false;
  const NodeInfo &n = this->nodes_[radio - 1];
  // The other one heard in the last 30 s (an ignored node says hello every 5 s),
  // it answered our challenge, and this one answered after it appeared: two
  // ESPs, not one that moved or an old message sent again.
  return n.other_ms != 0 && n.other_live && n.other_after;
}

int ClevertouchHub::radio_for_(ClevertouchRadiator *r) {
  if (!this->net_master_ || r == nullptr)
    return 0;
  uint32_t now = millis();
  size_t n = std::min(MAX_RADIOS, 1 + this->nodes_.size());
  bool ok[MAX_RADIOS] = {false};
  for (size_t k = 0; k < n; k++) {
    if (r->link_ms_[k] != 0 && now - r->link_ms_[k] >= LINK_FRESH_MS)
      r->link_ms_[k] = 0;  // latched: millis() wraps
    ok[k] = r->link_ms_[k] != 0 && this->radio_usable_(k);
  }
  int k = pick_radio(r->tx_radio_, r->link_rssi_, ok, n, LINK_HYSTERESIS_DB);
  if (k >= 0) {
    if (k != r->tx_radio_) {
      ESP_LOGI(TAG, "%s: transmitting via %s (%.0f dBm)", r->label(), this->radio_name_(k).c_str(), r->link_rssi_[k]);
      r->tx_radio_ = (int8_t) k;
    }
    return k;
  }
  // Not heard by a usable radio (since boot, or for 30 min): each usable one in turn.
  std::vector<int> usable;
  for (size_t i = 0; i < n; i++)
    if (this->radio_usable_(i))
      usable.push_back((int) i);
  if (usable.empty())
    return 0;
  return usable[r->blind_n_++ % usable.size()];
}

std::string ClevertouchHub::radio_name_(int radio) const {
  if (radio == 0)
    return "this ESP";
  if (radio > 0 && (size_t) radio <= this->nodes_.size())
    return this->nodes_[radio - 1].name;
  return "?";
}

void ClevertouchHub::publish_path_(ClevertouchRadiator *r) {
  if (r->path_sensor_ == nullptr)
    return;
  int tx = r->tx_radio_;
  std::string s = tx >= 0 && r->link_ms_[tx] != 0
                      ? str_sprintf("%s %.0f dBm", this->radio_name_(tx).c_str(), r->link_rssi_[tx])
                      : std::string("not heard yet");
  std::string also;
  size_t n = std::min(MAX_RADIOS, 1 + this->nodes_.size());
  for (size_t k = 0; k < n; k++) {
    if ((int) k == tx || r->link_ms_[k] == 0)
      continue;
    also += str_sprintf("%s%s %.0f", also.empty() ? "" : ", ", this->radio_name_(k).c_str(), r->link_rssi_[k]);
  }
  if (!also.empty())
    s += " (also " + also + ")";
  if (s.size() > 255)
    s.resize(255);
  if (!r->path_sensor_->has_state() || r->path_sensor_->state != s)
    r->path_sensor_->publish_state(s);
}

void ClevertouchHub::publish_nodes_() {
  if (this->nodes_sensor_ == nullptr)
    return;
  std::vector<std::string> items;
  for (size_t k = 1; k <= this->nodes_.size(); k++) {
    const NodeInfo &n = this->nodes_[k - 1];
    if (n.boot == 0)
      continue;  // not confirmed yet (no pong to our challenge)
    std::string item = n.name + ": ";
    if (this->radio_usable_(k))
      item += str_sprintf("%u ms", (unsigned) n.sync.best_rtt());
    else
      item += n.last_pong_ms != 0 && !n.tx_ready ? "starting" : "not answering";
    if (this->radio_usable_(k) && !n.calibrated)
      item += " (not calibrated yet)";
    if (this->name_clash_(k))
      item += " (name also used by " + ip_text(n.other_ip) + ")";
    items.push_back(item);
  }
  std::string s = join_fitting(items, 255);
  if (s.empty())
    s = "none yet";
  if (!this->nodes_sensor_->has_state() || this->nodes_sensor_->state != s)
    this->nodes_sensor_->publish_state(s);
}

// ---------------------------------------------------------------------------
// Node side

void ClevertouchHub::node_message_(const NetHeader &h, const std::vector<uint8_t> &b, uint32_t ip, uint16_t port) {
  if (h.sender != 0)
    return;  // only the master talks to nodes (this is another node's hello)
  if (this->master_ip_cfg_ != 0 && ip != this->master_ip_cfg_)
    return;
  uint32_t now = millis();
  switch (h.type) {
    case NET_DISCOVER:
      this->node_send_hello_(ip, port);
      return;
    case NET_PING: {
      // The node's boot and one of its recent nonces, echoed: made for this
      // boot in the last minute or so, so a new master boot in it is real (an
      // older message replayed can't take us back to an earlier one).
      if (b.size() < 14 || get_u32(b, 0) != this->boot_id_ || !this->nonce_ok_(get_u32(b, 4)))
        return;
      if (h.boot == this->master_boot_ && h.seq <= this->master_seq_)
        return;
      this->master_boot_ = h.boot;
      this->master_seq_ = h.seq;
      if (this->master_seen_ms_ == 0)
        ESP_LOGI(TAG, "node: master %s found", ip_text(ip).c_str());
      this->master_ip_ = ip;
      this->master_port_ = port;
      this->master_seen_ms_ = std::max<uint32_t>(1, now);
      std::vector<uint8_t> body;
      put_u32(body, h.boot);
      body.insert(body.end(), b.begin() + 8, b.begin() + 12);  // its time, echoed
      put_u32(body, millis());
      int16_t corr = (int16_t) lroundf(this->cal_.corr / 100.0f);
      body.push_back((uint8_t) (corr >> 8));
      body.push_back((uint8_t) corr);
      body.push_back((this->cal_.ready ? 0x01 : 0x00) | (this->cal_applied_ ? 0x02 : 0x00));
      put_u32(body, this->nonces_[0]);
      put_name(body);
      this->net_send_(ip, port, NET_PONG, body);
      return;
    }
    case NET_TX: {
      if (b.size() < 13 || get_u32(b, 0) != this->boot_id_ || !this->nonce_ok_(get_u32(b, 4)))
        return;
      if (h.boot != this->master_boot_ || h.seq <= this->master_seq_)
        return;
      this->master_seq_ = h.seq;
      uint8_t len = b[12];
      if (b.size() != 13u + len || len < 10)
        return;
      if (!this->cal_applied_) {
        ESP_LOGW(TAG, "node: not transmitting before the frequency correction (30 s after boot)");
        return;
      }
      uint32_t at = get_u32(b, 8);
      if (at != 0 && (int32_t) (at - now) > 10000) {
        ESP_LOGW(TAG, "node: a frame to send %d s from now dropped (the master's estimate of this clock is off)",
                 (int) ((int32_t) (at - now) / 1000));
        return;
      }
      if (this->node_txq_.size() >= 16)
        this->node_txq_.erase(this->node_txq_.begin());
      this->node_txq_.push_back({at == 0 ? now : at, std::vector<uint8_t>(b.begin() + 13, b.end())});
      this->node_tx_queue_();  // one due now goes at once
      return;
    }
    default:
      return;
  }
}

bool ClevertouchHub::nonce_ok_(uint32_t n) const {
  return n != 0 && (n == this->nonces_[0] || n == this->nonces_[1] || n == this->nonces_[2]);
}

// hello: this node's current nonce, its name.
void ClevertouchHub::node_send_hello_(uint32_t ip, uint16_t port) {
  std::vector<uint8_t> body;
  put_u32(body, this->nonces_[0]);
  put_name(body);
  if (ip == 0) {
    this->net_broadcast_(NET_HELLO, body);
  } else {
    this->net_send_(ip, port, NET_HELLO, body);
  }
}

void ClevertouchHub::node_forward_(const std::vector<uint8_t> &p, float rssi, uint8_t lqi, float foff) {
  if (radiator_frame_(p))
    this->calibrate_(foff);  // each radio calibrates itself
  if (this->master_seen_ms_ == 0 || !this->sock_.is_open())
    return;
  std::vector<uint8_t> body;
  put_u32(body, millis());  // when it was heard, in this node's clock
  body.push_back((uint8_t) (int8_t) std::max(-128L, std::min(127L, lroundf(rssi))));
  body.push_back(lqi);
  int16_t f = (int16_t) std::max(-32768L, std::min(32767L, lroundf(foff / 100.0f)));
  body.push_back((uint8_t) (f >> 8));
  body.push_back((uint8_t) f);
  body.push_back((uint8_t) p.size());
  body.insert(body.end(), p.begin(), p.end());
  this->net_send_(this->master_ip_, this->master_port_, NET_RX, body);
  this->forwarded_++;
}

void ClevertouchHub::node_tx_queue_() {
  uint32_t now = millis();
  for (auto it = this->node_txq_.begin(); it != this->node_txq_.end();) {
    int32_t late = (int32_t) (now - it->due);
    if (late < 0) {
      ++it;
      continue;
    }
    if (late > (int32_t) NODE_TX_STALE_MS) {
      ESP_LOGW(TAG, "node: frame came %d ms too late, dropped", (int) late);
    } else {
      auto err = this->radio_->transmit_packet(it->frame);
      if (err != cc1101::CC1101Error::NONE) {
        ESP_LOGW(TAG, "node: transmit failed (error %d)", (int) err);
      } else {
        ESP_LOGD(TAG, "sent for the master%s %s", late > 20 ? str_sprintf(" (%d ms late)", (int) late).c_str() : "",
                 format_hex_pretty(it->frame).c_str());
      }
    }
    it = this->node_txq_.erase(it);
  }
}

void ClevertouchHub::node_tick_() {
  uint32_t now = millis();
  // A new nonce every 30 s; the last three stay valid (the master echoes the
  // latest one it got, from a pong every 5 s).
  if (now - this->nonce_ms_ >= 30000) {
    this->nonce_ms_ = now;
    this->nonces_[2] = this->nonces_[1];
    this->nonces_[1] = this->nonces_[0];
    this->nonces_[0] = std::max<uint32_t>(1, random_uint32());
  }
  // The stored frequency correction 30 s after boot, as on a master.
  if (!this->cal_applied_ && now - this->boot_ms_ > 30000) {
    this->cal_applied_ = true;
    ESP_LOGI(TAG, "frequency correction %.1f kHz (%s)", this->cal_.corr / 1000,
             this->cal_.ready ? "stored" : "not calibrated yet");
    this->retune_(this->base_hz_ + this->cal_.corr);
  }
  if (this->master_seen_ms_ != 0 && now - this->master_seen_ms_ >= MASTER_LOST_MS) {
    this->master_seen_ms_ = 0;  // latched: millis() wraps
    ESP_LOGW(TAG, "node: no ping from the master for %u s", (unsigned) (MASTER_LOST_MS / 1000));
  }
  if (this->master_seen_ms_ == 0 && this->sock_.is_open() && (this->hello_ms_ == 0 || now - this->hello_ms_ >= 5000)) {
    this->hello_ms_ = std::max<uint32_t>(1, now);
    this->node_send_hello_(this->master_ip_cfg_, this->net_port_);  // 0: broadcast
  }
  std::string st;
  if (this->radio_->is_failed())
    st = "radio not working: check the CC1101 wiring";
  else if (!this->sock_.is_open())
    st = "node: waiting for the network";
  else if (this->master_seen_ms_ == 0)
    st = this->master_ip_cfg_ != 0 ? "node: master " + ip_text(this->master_ip_cfg_) + " not answering"
                                   : std::string("node: looking for the master");
  else if (!this->cal_applied_)
    st = "node: starting (the frequency correction comes in 30 s after boot)";
  else
    st = "node of master " + ip_text(this->master_ip_);
  if (st != this->last_status_) {
    this->last_status_ = st;
    ESP_LOGI(TAG, "status: %s", st.c_str());
    if (this->status_sensor_ != nullptr)
      this->status_sensor_->publish_state(st);
  }
}

}  // namespace esphome::clevertouch_radio
