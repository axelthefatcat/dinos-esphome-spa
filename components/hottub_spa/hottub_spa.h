#pragma once
// Local Balboa spa component. See __init__.py for the idea.
//
// Protocol notes (RS485, 115200 8N1). Frame: 7E <len> <payload...> <crc> 7E
//   len = payload bytes + 2 (the length byte and the crc), crc = CRC-8 (poly 0x07, init 0x02,
//   final xor 0x02) over <len> and the payload.
//   The pack polls each client in turn with "clear to send" (<chan> BF 06). A client may answer
//   with ONE message (or "nothing to send", type 0x07). The pack never acknowledges a command:
//   the only proof is the status broadcast (FF AF 13, about once a second).
//   Rest/Ready and jets and lights are TOGGLES, the temperature is an absolute value.
#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/uart/uart.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/number/number.h"
#include "esphome/components/select/select.h"
#include "esphome/components/switch/switch.h"

#include <cmath>
#include <string>
#include <vector>

namespace esphome {
namespace hottub_spa {

// One thing we have been asked to make true (mode, temperature, ...)
struct Want {
  bool active{false};
  uint8_t attempts{0};
  uint32_t first_ms{0};
  uint32_t last_sent_ms{0};
};

class HotTubSpa : public Component, public uart::UARTDevice {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::LATE; }

  // ---- bindings (set from YAML on_boot) --------------------------------------------------
  void bind_current_temp(sensor::Sensor *s) { s_current_ = s; }
  void bind_target_temp(sensor::Sensor *s) { s_target_ = s; }
  void bind_connected(binary_sensor::BinarySensor *b) { b_connected_ = b; }
  void bind_heating(binary_sensor::BinarySensor *b) { b_heating_ = b; }
  void bind_circulation(binary_sensor::BinarySensor *b) { b_circ_ = b; }
  void bind_high_range(binary_sensor::BinarySensor *b) { b_high_ = b; }
  void bind_rest(binary_sensor::BinarySensor *b) { b_rest_ = b; }
  void bind_cleanup(binary_sensor::BinarySensor *b) { b_cleanup_ = b; }
  void bind_pending(binary_sensor::BinarySensor *b) { b_pending_ = b; }
  void bind_status(text_sensor::TextSensor *t) { t_status_ = t; }
  void bind_spa_time(text_sensor::TextSensor *t) { t_time_ = t; }
  void bind_filter1(text_sensor::TextSensor *t) { t_filter1_ = t; }
  void bind_filter2(text_sensor::TextSensor *t) { t_filter2_ = t; }
  void bind_fault(text_sensor::TextSensor *t) { t_fault_ = t; }
  void bind_reminder(text_sensor::TextSensor *t) { t_reminder_ = t; }
  void bind_raw(text_sensor::TextSensor *t) { t_raw_ = t; }
  void bind_mode_select(select::Select *s) { sel_mode_ = s; }
  void bind_set_temp(number::Number *n) { n_set_ = n; }
  void bind_jet1(select::Select *s) { sel_jet1_ = s; }
  void bind_light(switch_::Switch *s) { sw_light_ = s; }

  // ---- what we know about the tub --------------------------------------------------------
  bool connected() const;
  bool have_state() const { return have_status_; }
  float current_temp() const { return cur_; }   // NAN until known
  float target_temp() const { return tgt_; }    // NAN until known
  bool ready_mode() const { return have_status_ && !rest_; }
  bool rest_mode() const { return have_status_ && rest_; }
  bool heating() const { return heat_; }
  bool circulation() const { return circ_; }
  bool high_range() const { return high_; }
  bool jet1_on() const { return jet1_ != 0; }
  uint8_t jet1_speed() const { return jet1_; }
  bool light_on() const { return light_; }
  bool cleanup_cycle() const { return cleanup_; }  // pump 1 low is running by itself (clean-up)
  bool priming() const { return priming_; }
  uint8_t reminder_code() const { return reminder_; }
  int spa_hour() const { return hour_; }
  int spa_minute() const { return minute_; }
  bool pending_any() const;
  std::string filter1_text() const;  // "HH:MM for HH:MM"

  // ---- what we want (fire and forget) ----------------------------------------------------
  void want_ready(bool ready);              // true = Ready, false = Rest
  void want_temp(float celsius);
  void want_jet1(bool on) { want_jet1_speed(on ? 1 : 0); }
  void want_jet1_speed(uint8_t speed);  // 0 = off, 1 = low, 2 = high
  void want_light(bool on);
  void want_filter1(int start_h, int start_m, int dur_h, int dur_m);
  void want_f1_start(int h, int m);
  void want_f1_duration(int h, int m);
  void want_f2_start(int h, int m);     // also switches filter 2 on
  void want_f2_duration(int h, int m);  // also switches filter 2 on
  void want_f2_off();
  std::string filter2_text() const;     // "HH:MM for HH:MM" or "Off"
  void want_time(int hour, int minute);
  void want_clear_reminder();
  void request_filter_refresh() { filt_req_ = 0; }
  void request_fault_refresh() { fault_req_ = 0; }

  void set_status(const std::string &s);

 protected:
  // serial / protocol
  void read_serial_();
  void handle_frame_();
  void on_cts_();
  void send_frame_(const std::vector<uint8_t> &payload);
  uint8_t crc_(const uint8_t *data, size_t len) const;
  void register_request_();
  void register_ack_();
  void check_collision_();
  void drop_client_();
  void decode_status_();
  void decode_config_();
  void decode_filters_();
  void decode_fault_();

  // wanted-state logic
  bool pick_command_(std::vector<uint8_t> &payload);
  bool due_(const Want &w) const;
  bool toggles_allowed_() const;
  bool satisfied_mode_() const;
  bool satisfied_temp_() const;
  bool satisfied_jet_() const;
  bool jet_blocked_() const;
  bool satisfied_light_() const;
  bool satisfied_filter_() const;
  bool filt_ready_();
  void prep_filt_();
  void commit_filt_();
  bool satisfied_time_() const;
  bool satisfied_clear_() const;
  void check_wants_();
  void finish_(Want &w, const char *what);
  void sent_(Want &w);
  std::string why_not_(const char *what, const Want &w) const;
  void publish_();
  bool accept_current_(float c);

  // sensors / controls
  sensor::Sensor *s_current_{nullptr}, *s_target_{nullptr};
  binary_sensor::BinarySensor *b_connected_{nullptr}, *b_heating_{nullptr}, *b_circ_{nullptr}, *b_high_{nullptr},
      *b_pending_{nullptr}, *b_rest_{nullptr}, *b_cleanup_{nullptr};
  text_sensor::TextSensor *t_status_{nullptr}, *t_time_{nullptr}, *t_filter1_{nullptr}, *t_filter2_{nullptr}, *t_fault_{nullptr},
      *t_reminder_{nullptr}, *t_raw_{nullptr};
  select::Select *sel_mode_{nullptr};
  number::Number *n_set_{nullptr};
  select::Select *sel_jet1_{nullptr};
  switch_::Switch *sw_light_{nullptr};

  // bus
  std::vector<uint8_t> rx_;
  uint8_t client_id_{0};
  uint32_t last_rx_ms_{0}, last_cts_ms_{0}, last_status_ms_{0}, last_cmd_ms_{0};
  bool echo_pending_{false};
  uint8_t last_sent_len_{0}, last_sent_crc_{0};
  uint8_t foreign_frames_{0};
  uint32_t foreign_window_ms_{0};

  // tub state
  bool have_status_{false};
  float cur_{NAN}, tgt_{NAN};
  bool cleanup_{false}, rest_{false}, heat_{false}, high_{false}, circ_{false}, light_{false};
  uint8_t jet1_{0};
  uint8_t reminder_{0};
  int hour_{-1}, minute_{-1};
  bool clock24_{true};
  bool scale_c_{true};
  float cur_baseline_{NAN}, cur_pending_{NAN};
  uint32_t cur_pending_ms_{0};
  bool priming_{false};
  uint32_t priming_ms_{0};
  bool was_connected_{false};
  std::string raw_;

  // filters / fault / config reads. req state: 0 = need, 1 = asked, 2 = have it
  uint8_t cfg_req_{0}, fault_req_{0}, filt_req_{0};
  uint32_t cfg_req_ms_{0}, fault_req_ms_{0}, filt_req_ms_{0}, filt_got_ms_{0};
  bool filt_known_{false};
  uint8_t f1h_{0}, f1m_{0}, f1dh_{0}, f1dm_{0}, f2_enable_{0}, f2h_{0}, f2m_{0}, f2dh_{0}, f2dm_{0};
  uint8_t fault_code_{0}, fault_total_{0}, fault_days_{0};

  // wants
  Want w_mode_, w_temp_, w_jet_, w_light_, w_filt_, w_time_, w_clear_;
  bool want_ready_{false};
  float want_temp_c_{NAN};
  uint8_t want_jet_{0};
  uint8_t jet_at_send_{0};
  bool want_light_{false};
  uint8_t want_f1h_{0}, want_f1m_{0}, want_f1dh_{0}, want_f1dm_{0};
  uint8_t want_f2e_{0}, want_f2h_{0}, want_f2m_{0}, want_f2dh_{0}, want_f2dm_{0};
  int want_hour_{0}, want_minute_{0};
  uint8_t clear_from_{0};

  std::string status_;
  uint32_t last_publish_ms_{0};
  // last published values (so we only publish changes)
  float p_cur_{NAN}, p_tgt_{NAN};
  int p_conn_{-1}, p_heat_{-1}, p_circ_{-1}, p_high_{-1}, p_pend_{-1}, p_rest_{-1}, p_clean_{-1}, p_jet_{-1}, p_light_{-1};
  std::string p_status_, p_mode_, p_time_, p_f1_, p_f2_, p_fault_, p_rem_, p_raw_;
  float p_set_{NAN};
};

}  // namespace hottub_spa
}  // namespace esphome
