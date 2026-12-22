#include "hottub_spa.h"
#include <cstdio>
#include <cstring>

namespace esphome {
namespace hottub_spa {

static const char *const TAG = "hottub_spa";

// Our client hash (sent in the ID request, echoed by the pack in the channel assignment)
static const uint8_t HASH_HI = 0xF1;
static const uint8_t HASH_LO = 0x73;

static const uint32_t CTS_TIMEOUT_MS = 10000;       // bus alive but we are not polled: register again
static const uint32_t HOLD_MS = 4000;               // minimum gap between any two commands we send
static const uint32_t SETTLE_MS = 5000;             // a toggle needs this long before we judge it
static const uint32_t GIVE_UP_MS = 30UL * 60 * 1000;  // stop trying after 30 minutes
static const float MIN_C = 10.0f, MAX_C = 40.0f;

// ---------------------------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------------------------
static bool is_client_type(uint8_t t) {
  // message types only a client sends (so seeing one on our channel means a client transmitted)
  return t == 0x07 || t == 0x11 || t == 0x20 || t == 0x21 || t == 0x22 || t == 0x27;
}

static std::string fault_text(uint8_t c) {
  switch (c) {
    case 15: return "Sensors are out of sync";
    case 16: return "The water flow is low";
    case 17: return "The water flow has failed";
    case 18: return "The settings have been reset";
    case 19: return "Priming Mode";
    case 20: return "The clock has failed";
    case 21: return "The settings have been reset";
    case 22: return "Program memory failure";
    case 26: return "Sensors are out of sync -- Call for service";
    case 27: return "The heater is dry";
    case 28: return "The heater may be dry";
    case 29: return "The water is too hot";
    case 30: return "The heater is too hot";
    case 31: return "Sensor A Fault";
    case 32: return "Sensor B Fault";
    case 34: return "A pump may be stuck on";
    case 35: return "Hot fault";
    case 36: return "The GFCI test failed";
    case 37: return "Standby Mode (Hold Mode)";
    default: break;
  }
  char b[24];
  snprintf(b, sizeof(b), "Unknown fault %u", (unsigned) c);
  return b;
}

static std::string reminder_text(uint8_t c) {
  switch (c) {
    case 0x00: return "None";
    case 0x02: return "Test GFCI";
    case 0x03: return "Change Water";
    case 0x04: return "Clean Filter";
    case 0x09: return "Check Sanitizer";
    case 0x0A: return "Check pH";
    case 0x1E: return "Fault";
    default: break;
  }
  char b[24];
  snprintf(b, sizeof(b), "Unknown (0x%02X)", (unsigned) c);
  return b;
}

uint8_t HotTubSpa::crc_(const uint8_t *data, size_t len) const {
  uint8_t crc = 0x02;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
  }
  return crc ^ 0x02;
}

// ---------------------------------------------------------------------------------------------
// component
// ---------------------------------------------------------------------------------------------
void HotTubSpa::setup() {
  rx_.reserve(80);
  set_status("Starting");
}

void HotTubSpa::dump_config() { ESP_LOGCONFIG(TAG, "Hot tub spa (local component), client hash %02X%02X", HASH_HI, HASH_LO); }

bool HotTubSpa::connected() const {
  return client_id_ != 0 && have_status_ && (millis() - last_status_ms_) < 10000;
}

bool HotTubSpa::pending_any() const {
  return w_mode_.active || w_temp_.active || w_jet_.active || w_light_.active || w_filt_.active || w_time_.active ||
         w_clear_.active;
}

std::string HotTubSpa::filter1_text() const {
  if (!filt_known_) return "--";
  char b[32];
  snprintf(b, sizeof(b), "%02u:%02u for %02u:%02u", (unsigned) f1h_, (unsigned) f1m_, (unsigned) f1dh_, (unsigned) f1dm_);
  return b;
}

void HotTubSpa::set_status(const std::string &s) {
  if (s == status_) return;
  status_ = s;
  ESP_LOGI(TAG, "%s", s.c_str());
}

void HotTubSpa::loop() {
  read_serial_();
  const uint32_t now = millis();

  // The bus is alive but the pack stopped polling our channel: take a new one.
  if (client_id_ != 0 && (now - last_rx_ms_) < 3000 && (now - last_cts_ms_) > CTS_TIMEOUT_MS) {
    ESP_LOGW(TAG, "No clear-to-send for %us on channel %u - registering again", (unsigned) (CTS_TIMEOUT_MS / 1000),
             (unsigned) client_id_);
    drop_client_();
  }

  static uint32_t last_tick = 0;
  if (now - last_tick >= 250) {
    last_tick = now;
    check_wants_();
    if (priming_ && (jet1_ == 0 || now - priming_ms_ > 8UL * 60 * 1000)) {
      priming_ = false;
      set_status("Priming finished - commands are accepted again");
    }
    // Re-read the filter settings hourly, and soon after a filter command
    if (filt_req_ == 2 && now - filt_got_ms_ > 3600UL * 1000) filt_req_ = 0;
    publish_();
  }
}

// ---------------------------------------------------------------------------------------------
// serial reading / framing
// ---------------------------------------------------------------------------------------------
void HotTubSpa::read_serial_() {
  uint8_t b;
  int guard = 0;
  while (available() && guard++ < 512) {
    if (!read_byte(&b)) break;
    last_rx_ms_ = millis();

    if (rx_.empty()) {
      if (b != 0x7E) continue;  // wait for start of frame
    }
    if (rx_.size() == 1 && b == 0x7E) continue;  // doubled start marker

    rx_.push_back(b);

    if (rx_.size() == 2 && (b < 5 || b > 64)) {  // impossible length
      rx_.clear();
      continue;
    }

    if (b == 0x7E && rx_.size() > 2 && rx_.size() >= (size_t) rx_[1] + 2) {
      const uint8_t len = rx_[1];
      const uint8_t calc = crc_(&rx_[1], rx_.size() - 3);
      if (calc != rx_[len]) {
        // cut-short frame: this 0x7E is probably the start of the next one
        rx_.clear();
        rx_.push_back(0x7E);
        continue;
      }
      handle_frame_();
      rx_.clear();
    }
  }
}

void HotTubSpa::handle_frame_() {
  const auto &f = rx_;
  const uint8_t addr = f[2];
  const uint8_t type = f[4];

  if (addr == 0xFF && type == 0x13) {  // status broadcast
    decode_status_();
    if (client_id_ != 0) return;
  }

  if (client_id_ == 0) {
    if (addr == 0xFE && type == 0x00) {  // "any new clients?"
      register_request_();
    } else if (addr == 0xFE && type == 0x02 && f[1] >= 0x08 && f[6] == HASH_HI && f[7] == HASH_LO) {
      client_id_ = f[5] > 0x2F ? 0x2F : f[5];
      ESP_LOGI(TAG, "Registered on channel %u", (unsigned) client_id_);
      register_ack_();
      last_cts_ms_ = millis();
      foreign_frames_ = 0;
    }
    return;
  }

  if (addr != client_id_) return;

  // Our own transmission coming back to us (some RS485 boards echo)?
  if (echo_pending_ && type != 0x06 && f[1] == last_sent_len_ && f[f[1]] == last_sent_crc_) {
    echo_pending_ = false;
    return;
  }

  if (type == 0x06) {
    on_cts_();
  } else if (is_client_type(type)) {
    check_collision_();
  } else if (type == 0x28) {
    decode_fault_();
  } else if (type == 0x23) {
    decode_filters_();
  } else if (type == 0x2E) {
    decode_config_();
  }
}

void HotTubSpa::send_frame_(const std::vector<uint8_t> &payload) {
  std::vector<uint8_t> m;
  m.reserve(payload.size() + 6);
  m.push_back(0x7E);
  m.push_back((uint8_t) (payload.size() + 2 + 2));  // client + 0xBF + payload (+len +crc)
  m.push_back(client_id_);
  m.push_back(0xBF);
  m.insert(m.end(), payload.begin(), payload.end());
  m.push_back(crc_(&m[1], m.size() - 1));
  m.push_back(0x7E);
  last_sent_len_ = m[1];
  last_sent_crc_ = m[m.size() - 2];
  echo_pending_ = true;
  write_array(m.data(), m.size());
  flush();
}

void HotTubSpa::register_request_() {
  // FE BF 01 02 <hash>: "I would like a channel"
  std::vector<uint8_t> m = {0x7E, 0x00, 0xFE, 0xBF, 0x01, 0x02, HASH_HI, HASH_LO};
  m[1] = (uint8_t) (m.size() - 2 + 2);
  m.push_back(crc_(&m[1], m.size() - 1));
  m.push_back(0x7E);
  write_array(m.data(), m.size());
  flush();
}

void HotTubSpa::register_ack_() {
  std::vector<uint8_t> m = {0x7E, 0x05, client_id_, 0xBF, 0x03};
  m.push_back(crc_(&m[1], m.size() - 1));
  m.push_back(0x7E);
  write_array(m.data(), m.size());
  flush();
}

void HotTubSpa::drop_client_() {
  client_id_ = 0;
  echo_pending_ = false;
  foreign_frames_ = 0;
}

void HotTubSpa::check_collision_() {
  // Another client answering our clear-to-send means two clients share the channel.
  const uint32_t now = millis();
  if (foreign_frames_ == 0 || now - foreign_window_ms_ > 10000) {
    foreign_window_ms_ = now;
    foreign_frames_ = 0;
  }
  foreign_frames_++;
  if (foreign_frames_ >= 3) {
    ESP_LOGW(TAG, "Another client is using channel %u - registering again", (unsigned) client_id_);
    drop_client_();
  }
}

// ---------------------------------------------------------------------------------------------
// decoding what the tub tells us
// ---------------------------------------------------------------------------------------------
bool HotTubSpa::accept_current_(float c) {
  // A jump of more than 5C is only believed once it has held for a minute.
  if (std::isnan(cur_baseline_) || std::fabs(c - cur_baseline_) <= 5.0f) {
    cur_baseline_ = c;
    cur_pending_ = NAN;
    return true;
  }
  const uint32_t now = millis();
  if (std::isnan(cur_pending_) || std::fabs(c - cur_pending_) > 0.5f) {
    cur_pending_ = c;
    cur_pending_ms_ = now;
    return false;
  }
  if (now - cur_pending_ms_ < 60000) return false;
  cur_baseline_ = c;
  cur_pending_ = NAN;
  return true;
}

void HotTubSpa::decode_status_() {
  const auto &f = rx_;
  if (f.size() < 28) return;
  const uint32_t now = millis();
  const bool first = !have_status_ || (now - last_status_ms_) > 15000;

  // target temperature (half degrees C)
  const float tgt = f[25] / 2.0f;
  if (tgt >= MIN_C && tgt <= MAX_C) tgt_ = tgt;

  // current temperature: 0xFF = not known yet (the tub only measures with the pump running)
  if (f[7] != 0xFF) {
    const float c = f[7] / 2.0f;
    if (c >= 1.0f && c <= 80.0f && accept_current_(c)) cur_ = c;
  }

  hour_ = f[8];
  minute_ = f[9];
  rest_ = (f[10] == 1);
  heat_ = (f[15] >> 4) & 1;
  high_ = (f[15] >> 2) & 1;
  jet1_ = f[16] & 0x03;
  circ_ = (f[18] >> 1) & 1;
  light_ = (f[19] == 0x03);
  reminder_ = f[6];
  cleanup_ = ((f[24] & 0x0F) == 0x0C);  // clean-up cycle running

  // Raw bytes of interest, for diagnosing (time bytes left out so it only changes with the tub)
  char buf[80];
  snprintf(buf, sizeof(buf), "%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X", (unsigned) f[5], (unsigned) f[6],
           (unsigned) f[10], (unsigned) f[11], (unsigned) f[12], (unsigned) f[13], (unsigned) f[14], (unsigned) f[15],
           (unsigned) f[16], (unsigned) f[17], (unsigned) f[18], (unsigned) f[19]);
  raw_ = buf;

  have_status_ = true;
  last_status_ms_ = now;

  // Just (re)connected with the pump already running: the tub is priming and ignores commands
  if (first && jet1_ != 0) {
    priming_ = true;
    priming_ms_ = now;
    set_status("Tub is priming - commands wait until it finishes (about 5 minutes)");
  }
}

void HotTubSpa::decode_config_() { ESP_LOGD(TAG, "Config frame received (not used)"); }

void HotTubSpa::decode_filters_() {
  const auto &f = rx_;
  if (f.size() < 15) return;  // 7E len dest src type + 8 data + crc + 7E = 15
  f1h_ = f[5];
  f1m_ = f[6];
  f1dh_ = f[7];
  f1dm_ = f[8];
  f2_enable_ = (f[9] & 0x80) ? 1 : 0;
  f2h_ = f[9] & 0x7F;
  f2m_ = f[10];
  f2dh_ = f[11];
  f2dm_ = f[12];
  filt_known_ = true;
  filt_req_ = 2;
  filt_got_ms_ = millis();
  ESP_LOGD(TAG, "Filter 1 %02u:%02u for %02u:%02u", (unsigned) f1h_, (unsigned) f1m_, (unsigned) f1dh_, (unsigned) f1dm_);
}

void HotTubSpa::decode_fault_() {
  const auto &f = rx_;
  if (f.size() < 10) return;
  fault_total_ = f[5];
  fault_code_ = f[7];
  fault_days_ = f[8];  // days since the fault happened
  fault_req_ = 2;
}

// ---------------------------------------------------------------------------------------------
// wanted state: asking for things
// ---------------------------------------------------------------------------------------------
static void start_want(Want &w) {
  if (!w.active) {
    w.active = true;
    w.attempts = 0;
    w.first_ms = millis();
    w.last_sent_ms = 0;
  }
}

void HotTubSpa::want_ready(bool ready) {
  want_ready_ = ready;
  if (!w_mode_.active && satisfied_mode_()) {
    set_status(std::string("Already in ") + (ready ? "Ready" : "Rest") + " mode");
    return;
  }
  start_want(w_mode_);
  set_status(std::string("Accepted: ") + (ready ? "Ready" : "Rest") + " mode");
}

void HotTubSpa::want_temp(float c) {
  if (std::isnan(c) || c < MIN_C || c > MAX_C) {
    set_status("Rejected: temperature must be 10 to 40 C");
    return;
  }
  want_temp_c_ = roundf(c * 2.0f) / 2.0f;
  if (!w_temp_.active && satisfied_temp_()) {
    char b[48];
    snprintf(b, sizeof(b), "Already set to %.1f C", want_temp_c_);
    set_status(b);
    return;
  }
  start_want(w_temp_);
  char b[48];
  snprintf(b, sizeof(b), "Accepted: %.1f C", want_temp_c_);
  set_status(b);
}

static const char *jet_name(uint8_t s) { return s == 0 ? "off" : (s == 1 ? "low" : "high"); }

void HotTubSpa::want_jet1_speed(uint8_t speed) {
  if (speed > 2) return;
  want_jet_ = speed;
  if (!w_jet_.active && satisfied_jet_()) return;
  start_want(w_jet_);
  set_status(std::string("Accepted: Jet 1 ") + jet_name(speed));
}

void HotTubSpa::want_light(bool on) {
  want_light_ = on;
  if (!w_light_.active && satisfied_light_()) return;
  start_want(w_light_);
  set_status(std::string("Accepted: lights ") + (on ? "on" : "off"));
}

bool HotTubSpa::filt_ready_() {
  if (!filt_known_) {
    set_status("Filter settings not read from the tub yet - try again in a few seconds");
    return false;
  }
  return true;
}

void HotTubSpa::prep_filt_() {
  if (w_filt_.active) return;  // keep what is already wanted, and add to it
  want_f1h_ = f1h_;
  want_f1m_ = f1m_;
  want_f1dh_ = f1dh_;
  want_f1dm_ = f1dm_;
  want_f2e_ = f2_enable_;
  want_f2h_ = f2h_;
  want_f2m_ = f2m_;
  want_f2dh_ = f2dh_;
  want_f2dm_ = f2dm_;
}

void HotTubSpa::commit_filt_() {
  if (!w_filt_.active && satisfied_filter_()) return;
  start_want(w_filt_);
  set_status("Accepted: filter schedule");
}

void HotTubSpa::want_filter1(int sh, int sm, int dh, int dm) {
  if (sh < 0 || sh > 23 || sm < 0 || sm > 59 || dh < 0 || dh > 23 || dm < 0 || dm > 59) return;
  if (!filt_ready_()) return;
  prep_filt_();
  want_f1h_ = sh;
  want_f1m_ = sm;
  want_f1dh_ = dh;
  want_f1dm_ = dm;
  commit_filt_();
}

void HotTubSpa::want_f1_start(int h, int m) {
  if (h < 0 || h > 23 || m < 0 || m > 59 || !filt_ready_()) return;
  prep_filt_();
  want_f1h_ = h;
  want_f1m_ = m;
  commit_filt_();
}

void HotTubSpa::want_f1_duration(int h, int m) {
  if (h < 0 || h > 23 || m < 0 || m > 59 || !filt_ready_()) return;
  prep_filt_();
  want_f1dh_ = h;
  want_f1dm_ = m;
  commit_filt_();
}

void HotTubSpa::want_f2_start(int h, int m) {
  if (h < 0 || h > 23 || m < 0 || m > 59 || !filt_ready_()) return;
  prep_filt_();
  want_f2e_ = 1;
  want_f2h_ = h;
  want_f2m_ = m;
  commit_filt_();
}

void HotTubSpa::want_f2_duration(int h, int m) {
  if (h < 0 || h > 23 || m < 0 || m > 59 || !filt_ready_()) return;
  prep_filt_();
  want_f2e_ = 1;
  want_f2dh_ = h;
  want_f2dm_ = m;
  commit_filt_();
}

void HotTubSpa::want_f2_off() {
  if (!filt_ready_()) return;
  prep_filt_();
  want_f2e_ = 0;
  commit_filt_();
}

std::string HotTubSpa::filter2_text() const {
  if (!filt_known_) return "--";
  if (!f2_enable_) return "Off";
  char b[32];
  snprintf(b, sizeof(b), "%02u:%02u for %02u:%02u", (unsigned) f2h_, (unsigned) f2m_, (unsigned) f2dh_, (unsigned) f2dm_);
  return b;
}

void HotTubSpa::want_time(int hour, int minute) {
  if (hour < 0 || hour > 23 || minute < 0 || minute > 59) return;
  want_hour_ = hour;
  want_minute_ = minute;
  start_want(w_time_);
  set_status("Accepted: set tub clock");
}

void HotTubSpa::want_clear_reminder() {
  if (reminder_ == 0) {
    set_status("No reminder to clear");
    return;
  }
  clear_from_ = reminder_;
  start_want(w_clear_);
  set_status("Accepted: clear reminder");
}

// ---------------------------------------------------------------------------------------------
// wanted state: is it true yet?
// ---------------------------------------------------------------------------------------------
bool HotTubSpa::satisfied_mode_() const { return have_status_ && (rest_ == !want_ready_); }
bool HotTubSpa::satisfied_temp_() const { return !std::isnan(tgt_) && std::fabs(tgt_ - want_temp_c_) < 0.05f; }
bool HotTubSpa::jet_blocked_() const { return want_jet_ == 0 && jet1_ == 1 && (cleanup_ || heat_); }
bool HotTubSpa::satisfied_jet_() const { return have_status_ && jet1_ == want_jet_; }
bool HotTubSpa::satisfied_light_() const { return have_status_ && (light_ == want_light_); }
bool HotTubSpa::satisfied_filter_() const {
  if (!filt_known_) return false;
  if (w_filt_.attempts > 0 && filt_got_ms_ <= w_filt_.last_sent_ms) return false;  // not re-read since we sent
  if (f1h_ != want_f1h_ || f1m_ != want_f1m_ || f1dh_ != want_f1dh_ || f1dm_ != want_f1dm_) return false;
  if (f2_enable_ != want_f2e_) return false;
  if (want_f2e_ && (f2h_ != want_f2h_ || f2m_ != want_f2m_ || f2dh_ != want_f2dh_ || f2dm_ != want_f2dm_)) return false;
  return true;
}
bool HotTubSpa::satisfied_time_() const {
  if (!have_status_ || hour_ < 0) return false;
  int d = (hour_ * 60 + minute_) - (want_hour_ * 60 + want_minute_);
  if (d < 0) d = -d;
  if (d > 720) d = 1440 - d;
  return d <= 2;
}
bool HotTubSpa::satisfied_clear_() const { return reminder_ == 0 || reminder_ != clear_from_; }

bool HotTubSpa::due_(const Want &w) const {
  if (w.attempts == 0) return true;
  uint32_t wait = 6000UL * w.attempts;
  if (wait > 60000) wait = 60000;
  return (millis() - w.last_sent_ms) >= wait;
}

bool HotTubSpa::toggles_allowed_() const {
  return have_status_ && (millis() - last_status_ms_) < 4000 && !priming_;
}

void HotTubSpa::sent_(Want &w) {
  w.attempts++;
  w.last_sent_ms = millis();
  last_cmd_ms_ = w.last_sent_ms;
}

std::string HotTubSpa::why_not_(const char *what, const Want &w) const {
  char b[160];
  snprintf(b, sizeof(b), "Retrying (%u): %s", (unsigned) w.attempts, what);
  std::string s = b;
  if (priming_) s += " - tub is priming, will keep trying";
  else if (!std::isnan(want_temp_c_) && &w == &w_temp_ && !high_ && want_temp_c_ > 37.0f) s += " - tub is in low range (max about 37 C)";
  else if (!std::isnan(want_temp_c_) && &w == &w_temp_ && high_ && want_temp_c_ < 26.5f) s += " - tub is in high range (min about 26.5 C)";
  else s += " - tub has not taken it yet";
  return s;
}

void HotTubSpa::finish_(Want &w, const char *what) {
  w.active = false;
  w.attempts = 0;
  set_status(std::string("Confirmed: ") + what);
}

static const char *settled(const Want &w) {
  // a toggle that was sent less than SETTLE_MS ago has not had time to show in the status
  return (w.attempts > 0 && (millis() - w.last_sent_ms) < SETTLE_MS) ? "wait" : nullptr;
}

void HotTubSpa::check_wants_() {
  const uint32_t now = millis();
  char b[64];

  auto expire = [&](Want &w, const char *what) {
    if (w.active && now - w.first_ms > GIVE_UP_MS) {
      w.active = false;
      set_status(std::string("Gave up after 30 minutes: ") + what);
    }
  };

  if (w_mode_.active && !settled(w_mode_)) {
    const char *what = want_ready_ ? "Ready mode" : "Rest mode";
    if (satisfied_mode_()) finish_(w_mode_, what);
    else if (w_mode_.attempts >= 3) set_status(why_not_(what, w_mode_));
    expire(w_mode_, what);
  }
  if (w_temp_.active) {
    snprintf(b, sizeof(b), "%.1f C", want_temp_c_);
    if (satisfied_temp_() && !(w_temp_.attempts > 0 && (now - w_temp_.last_sent_ms) < 1500)) finish_(w_temp_, b);
    else if (w_temp_.attempts >= 3) set_status(why_not_(b, w_temp_));
    expire(w_temp_, b);
  }
  if (w_jet_.active && !settled(w_jet_)) {
    const std::string what_s = std::string("Jet 1 ") + jet_name(want_jet_);
    const char *what = what_s.c_str();
    if (!satisfied_jet_() && jet1_ != jet_at_send_) w_jet_.attempts = 1;  // it moved a step: carry on promptly
    if (satisfied_jet_()) finish_(w_jet_, what);
    else if (jet_blocked_()) {
      // Pump 1 low is running by itself (clean-up cycle or heating): the panel cannot switch it off and
      // pressing the jet button would only push it to high, so stop here rather than flip it about.
      w_jet_.active = false;
      set_status("Jet 1 stays on low: the tub is running it by itself (clean-up cycle or heating) and will stop on its own");
    } else if (want_jet_ == 0 && w_jet_.attempts >= 4) {
      w_jet_.active = false;
      set_status("Gave up switching Jet 1 off: the tub keeps pump 1 running");
    }
    else if (w_jet_.attempts >= 3) set_status(why_not_(what, w_jet_));
    expire(w_jet_, what);
  }
  if (w_light_.active && !settled(w_light_)) {
    const char *what = want_light_ ? "Lights on" : "Lights off";
    if (satisfied_light_()) finish_(w_light_, what);
    else if (w_light_.attempts >= 3) set_status(why_not_(what, w_light_));
    expire(w_light_, what);
  }
  if (w_filt_.active) {
    if (w_filt_.attempts > 0 && filt_req_ == 2 && now - filt_got_ms_ > 3000 && filt_got_ms_ <= w_filt_.last_sent_ms + 3000)
      filt_req_ = 0;  // re-read the filter settings to see if it took
    if (satisfied_filter_()) finish_(w_filt_, "filter schedule");
    else if (w_filt_.attempts >= 3) set_status(why_not_("filter schedule", w_filt_));
    expire(w_filt_, "filter schedule");
  }
  if (w_time_.active && !settled(w_time_)) {
    if (satisfied_time_() && w_time_.attempts > 0) finish_(w_time_, "tub clock");
    else if (satisfied_time_()) { w_time_.active = false; }
    else if (w_time_.attempts >= 3) set_status(why_not_("tub clock", w_time_));
    expire(w_time_, "tub clock");
  }
  if (w_clear_.active && !settled(w_clear_)) {
    if (satisfied_clear_()) finish_(w_clear_, "reminder cleared");
    else if (w_clear_.attempts >= 3) set_status(why_not_("clear reminder", w_clear_));
    expire(w_clear_, "clear reminder");
  }
}

// ---------------------------------------------------------------------------------------------
// our turn on the bus: send at most one message
// ---------------------------------------------------------------------------------------------
void HotTubSpa::on_cts_() {
  last_cts_ms_ = millis();
  echo_pending_ = false;
  std::vector<uint8_t> p;
  pick_command_(p);
  send_frame_(p);
}

bool HotTubSpa::pick_command_(std::vector<uint8_t> &p) {
  check_wants_();  // so we never send something that has already come true
  const uint32_t now = millis();
  const bool gate = (now - last_cmd_ms_) >= HOLD_MS;

  if (gate && toggles_allowed_()) {
    if (w_time_.active && due_(w_time_)) {
      p = {0x21, (uint8_t) (want_hour_ | (clock24_ ? 0x80 : 0x00)), (uint8_t) want_minute_};
      sent_(w_time_);
      return true;
    }
    if (w_temp_.active && due_(w_temp_)) {
      p = {0x20, (uint8_t) lroundf(want_temp_c_ * 2.0f)};
      sent_(w_temp_);
      char b[64];
      snprintf(b, sizeof(b), "Sending: %.1f C (try %u)", want_temp_c_, (unsigned) w_temp_.attempts);
      set_status(b);
      return true;
    }
    if (w_mode_.active && due_(w_mode_) && !satisfied_mode_()) {
      p = {0x11, 0x51, 0x00};
      sent_(w_mode_);
      set_status(std::string("Sending: ") + (want_ready_ ? "Ready" : "Rest") + " mode (try " +
                 std::to_string(w_mode_.attempts) + ")");
      return true;
    }
    if (w_jet_.active && due_(w_jet_) && !satisfied_jet_() && !jet_blocked_()) {
      p = {0x11, 0x04, 0x00};
      sent_(w_jet_);
      jet_at_send_ = jet1_;
      set_status(std::string("Sending: Jet 1 ") + jet_name(want_jet_) + " (try " +
                 std::to_string(w_jet_.attempts) + ")");
      return true;
    }
    if (w_light_.active && due_(w_light_) && !satisfied_light_()) {
      p = {0x11, 0x11, 0x00};
      sent_(w_light_);
      return true;
    }
    if (w_clear_.active && due_(w_clear_) && !satisfied_clear_()) {
      p = {0x11, 0x03, 0x00};
      sent_(w_clear_);
      return true;
    }
    if (w_filt_.active && filt_known_ && due_(w_filt_) && !satisfied_filter_()) {
      p = {0x23,
           want_f1h_,
           want_f1m_,
           want_f1dh_,
           want_f1dm_,
           (uint8_t) (want_f2e_ ? (want_f2h_ | 0x80) : 0x00),
           want_f2m_,
           want_f2dh_,
           want_f2dm_};
      sent_(w_filt_);
      set_status("Sending: filter schedule");
      return true;
    }
  }

  // housekeeping reads: fault log, then filter settings
  if (fault_req_ == 0 || (fault_req_ == 1 && now - fault_req_ms_ > 5000)) {
    p = {0x22, 0x20, 0xFF, 0x00};
    fault_req_ = 1;
    fault_req_ms_ = now;
    return true;
  }
  if (filt_req_ == 0 || (filt_req_ == 1 && now - filt_req_ms_ > 5000)) {
    p = {0x22, 0x01, 0x00, 0x00};
    filt_req_ = 1;
    filt_req_ms_ = now;
    return true;
  }

  p = {0x07};  // nothing to send
  return false;
}

// ---------------------------------------------------------------------------------------------
// publishing (only when something changed)
// ---------------------------------------------------------------------------------------------
void HotTubSpa::publish_() {
  const bool conn = connected();

  if (s_current_ != nullptr && !std::isnan(cur_) && (std::isnan(p_cur_) || cur_ != p_cur_)) {
    s_current_->publish_state(cur_);
    p_cur_ = cur_;
  }
  if (s_target_ != nullptr && !std::isnan(tgt_) && (std::isnan(p_tgt_) || tgt_ != p_tgt_)) {
    s_target_->publish_state(tgt_);
    p_tgt_ = tgt_;
  }
  auto pub_bin = [](binary_sensor::BinarySensor *s, int &last, bool v) {
    if (s != nullptr && last != (int) v) {
      s->publish_state(v);
      last = (int) v;
    }
  };
  pub_bin(b_connected_, p_conn_, conn);
  pub_bin(b_heating_, p_heat_, conn && heat_);
  pub_bin(b_circ_, p_circ_, conn && circ_);
  pub_bin(b_high_, p_high_, conn && high_);
  pub_bin(b_pending_, p_pend_, pending_any());
  pub_bin(b_rest_, p_rest_, conn && rest_);
  pub_bin(b_cleanup_, p_clean_, conn && cleanup_);

  // Controls show what was ASKED FOR while a change is on its way, otherwise the real value
  if (sel_mode_ != nullptr && have_status_) {
    const bool ready = w_mode_.active ? want_ready_ : !rest_;
    const std::string m = ready ? "Ready" : "Rest";
    if (m != p_mode_) {
      sel_mode_->publish_state(m.c_str());
      p_mode_ = m;
    }
  }
  if (n_set_ != nullptr) {
    const float v = w_temp_.active ? want_temp_c_ : tgt_;
    if (!std::isnan(v) && (std::isnan(p_set_) || v != p_set_)) {
      n_set_->publish_state(v);
      p_set_ = v;
    }
  }
  if (sel_jet1_ != nullptr && have_status_) {
    const uint8_t v = w_jet_.active ? want_jet_ : jet1_;
    if (p_jet_ != (int) v) {
      sel_jet1_->publish_state(jet_name(v) == std::string("off") ? "Off" : (v == 1 ? "Low" : "High"));
      p_jet_ = (int) v;
    }
  }
  if (sw_light_ != nullptr && have_status_) {
    const bool v = w_light_.active ? want_light_ : light_;
    if (p_light_ != (int) v) {
      sw_light_->publish_state(v);
      p_light_ = (int) v;
    }
  }

  auto pub_text = [](text_sensor::TextSensor *t, std::string &last, const std::string &v) {
    if (t != nullptr && v != last) {
      t->publish_state(v.c_str());
      last = v;
    }
  };
  pub_text(t_status_, p_status_, status_);
  if (have_status_) {
    char b[12];
    snprintf(b, sizeof(b), "%02d:%02d", hour_, minute_);
    pub_text(t_time_, p_time_, b);
    pub_text(t_reminder_, p_rem_, reminder_text(reminder_));
    pub_text(t_raw_, p_raw_, raw_);
  }
  if (filt_known_) {
    pub_text(t_filter1_, p_f1_, filter1_text());
    pub_text(t_filter2_, p_f2_, filter2_text());
  }
  if (fault_req_ == 2) {
    char b[80];
    const std::string m = fault_text(fault_code_);
    // The tub keeps only its LAST fault as a log entry; it does not clear itself, so show how old it is
    if (fault_days_ == 0) snprintf(b, sizeof(b), "%u: %s (today, logged)", (unsigned) fault_code_, m.c_str());
    else snprintf(b, sizeof(b), "%u: %s (logged %u days ago)", (unsigned) fault_code_, m.c_str(), (unsigned) fault_days_);
    pub_text(t_fault_, p_fault_, b);
  }
}

}  // namespace hottub_spa
}  // namespace esphome
