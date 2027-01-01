// SPDX-License-Identifier: MPL-2.0
#include "nbt/frontend/pad_profiles.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nbt/app/log.hpp"

namespace nbt {
namespace frontend {

namespace {

/* Stick and trigger thresholds, with hysteresis so a control resting near
 * one does not chatter. */
const int kStickPress = 16384, kStickRelease = 12000;     /* of 32767 */
const int kTriggerPress = 16384, kTriggerRelease = 13107; /* of 65535: 25% / 20% */
const uint32_t kTapMs = 120;                              /* how long a BACK tap holds its action */

/* One JSON number out of a car-data value: the number after `"key":`.
 * Values are iDrive's own text (at most 200 bytes); strtod reads the
 * number, so "12.5", "-30" and "1" all work, and anything else fails. */
bool car_data_number(const char* value, const char* key, double* out) {
  if (!value || !key || !out) return false;
  char needle[80];
  if (snprintf(needle, sizeof(needle), "\"%s\":", key) >= static_cast<int>(sizeof(needle))) {
    return false;
  }
  const char* at = strstr(value, needle);
  if (!at) return false;
  at += strlen(needle);
  while (*at == ' ' || *at == '\t') ++at;
  char* end = NULL;
  const double number = strtod(at, &end);
  if (end == at) return false;
  *out = number;
  return true;
}

/* A car-data property read once into the poll's collection, by name. */
struct CarDataValue {
  const char* name;
  char text[201];
  uint64_t sequence;
  bool ok;
};

void car_data_collect(app::CarData* reader, CarDataValue* found, size_t* count,
                      const char* name) {
  if (!name || *count >= kMaxCarDataProperties) return;
  for (size_t i = 0; i < *count; ++i) {
    if (!strcmp(found[i].name, name)) return;
  }
  found[*count].name = name;
  found[*count].sequence = 0;
  found[*count].ok = reader->read(name, found[*count].text, sizeof(found[*count].text),
                                  &found[*count].sequence);
  ++(*count);
}

const char* car_data_value(const CarDataValue* found, size_t count, const char* name) {
  for (size_t i = 0; i < count; ++i) {
    if (!strcmp(found[i].name, name)) return found[i].ok ? found[i].text : NULL;
  }
  return NULL;
}

void set_bit(uint32_t (&bits)[16], int action) {
  if (action >= 0 && action <= kMaxAction) {
    bits[action >> 5] |= 1u << (action & 31);
  }
}

bool has_bit(const uint32_t (&bits)[16], int action) {
  return action >= 0 && action <= kMaxAction && (bits[action >> 5] >> (action & 31)) & 1u;
}

/* A stick direction past its threshold, or still held above the lower one. */
bool past(int value, bool held) {
  return held ? value > kStickRelease : value > kStickPress;
}

}  // namespace

PadMapper::PadMapper(const Profiles& profiles)
    : profiles_(profiles),
      family_(-1),
      pad_changed_(false),
      pad_buttons_(0),
      left_trigger_(false),
      right_trigger_(false),
      controller_keys_(0),
      tap_until_(0),
      now_ms_(0),
      pending_(kCommandNone),
      mode_(0),
      car_data_ok_(false),
      warning_on_(false) {
  memset(held_, 0, sizeof(held_));
  pulse_until_[0] = pulse_until_[1] = 0;
  memset(car_last_, 0, sizeof(car_last_));
  memset(car_seen_, 0, sizeof(car_seen_));
  memset(car_pulse_until_, 0, sizeof(car_pulse_until_));
  memset(car_threshold_, 0, sizeof(car_threshold_));
  memset(car_threshold_set_, 0, sizeof(car_threshold_set_));
  memset(turbo_rate_, 0, sizeof(turbo_rate_));
  memset(turbo_since_, 0, sizeof(turbo_since_));
  memset(turbo_active_, 0, sizeof(turbo_active_));
  memset(turbo_on_, 0, sizeof(turbo_on_));
  memset(car_log_sequence_, 0, sizeof(car_log_sequence_));
  memset(car_log_seen_, 0, sizeof(car_log_seen_));
  memset(car_log_ok_, 0, sizeof(car_log_ok_));
  if (profiles_.car_data || profiles_.warning) car_data_ok_ = car_data_.init();
  app::BackGestureConfig config;
  app::back_gesture_defaults(&config);
  back_.configure(config);
}

bool PadMapper::pad_active() const {
  if (!profiles_.mode_setting) return true;
  if (mode_ > 0) return true;
  if (mode_ < 0) return false;
  return family_ >= 0; /* automatic: the pad while one is connected */
}

bool PadMapper::car_data_active() const {
  if (!profiles_.mode_setting) return true;
  if (mode_ < 0) return true;
  if (mode_ > 0) return false;
  return family_ < 0; /* automatic: car data while no pad is connected */
}

void PadMapper::apply_settings(const app::Settings& settings) {
  if (profiles_.mode_setting) {
    const char* mode = settings.get(profiles_.mode_setting);
    mode_ = mode && profiles_.car_data_mode && !strcmp(mode, profiles_.car_data_mode)
                ? -1
                : mode && profiles_.pad_mode && !strcmp(mode, profiles_.pad_mode) ? 1 : 0;
    /* A source the setting just muted lets go at once, and car data
     * forgets its edges so none fires stale when it plays again. */
    uint32_t none[16] = {0};
    if (!pad_active()) set_source(kPad, none);
    if (!car_data_active()) {
      set_source(kCarData, none);
      memset(car_seen_, 0, sizeof(car_seen_));
      memset(car_pulse_until_, 0, sizeof(car_pulse_until_));
    }
  }
  /* Rapid-fire rates: a plain number is presses per second; "off", an
   * absent or non-numeric value, or a rate past one press a frame at
   * 60 fps is off or clamped to that. */
  for (size_t i = 0; i < profiles_.turbo_count && i < kMaxTurboRules; ++i) {
    turbo_rate_[i] = 0;
    const char* text =
        profiles_.turbo[i].rate_setting ? settings.get(profiles_.turbo[i].rate_setting) : NULL;
    if (!text) continue;
    char* end = NULL;
    const long rate = strtol(text, &end, 10);
    if (end == text || *end != '\0' || rate <= 0) continue;
    turbo_rate_[i] = rate > 30 ? 30 : static_cast<int>(rate);
  }
  turbo_poll(now_ms_);
  const CarDataProfile* profile = profiles_.car_data;
  if (!profile) return;
  for (size_t i = 0; i < profile->rule_count && i < kMaxCarDataRules; ++i) {
    const CarDataRule& rule = profile->rules[i];
    car_threshold_set_[i] = false;
    if (!rule.threshold_setting) continue;
    const char* text = settings.get(rule.threshold_setting);
    if (!text) continue;
    char* end = NULL;
    const double value = strtod(text, &end);
    if (end == text || *end != '\0') continue;
    car_threshold_[i] = value * rule.threshold_scale;
    car_threshold_set_[i] = true;
  }
}

const PadProfile* PadMapper::pad_profile() const {
  const PadProfile* p = family_ >= 0 && family_ <= static_cast<int>(NBT_GAMEPAD_FAMILY_MAX)
                            ? profiles_.pad[family_]
                            : NULL;
  return p ? p : profiles_.pad[0];
}

void PadMapper::set_source(Source source, const uint32_t (&next)[16]) {
  for (int word = 0; word < 16; ++word) {
    const uint32_t changed = held_[source][word] ^ next[word];
    for (int bit = 0; changed >> bit && bit < 32; ++bit) {
      if (!((changed >> bit) & 1u)) continue;
      app::InputAction a;
      a.type = (next[word] >> bit) & 1u ? app::InputAction::kKeyDown : app::InputAction::kKeyUp;
      a.value = word * 32 + bit;
      mixer_.action(source, a);
    }
    held_[source][word] = next[word];
  }
  turbo_poll(now_ms_);
}

void PadMapper::hold(Source source, int action, bool on) {
  if (action < 0 || action > kMaxAction) return;
  uint32_t next[16];
  memcpy(next, held_[source], sizeof(next));
  if (on) {
    next[action >> 5] |= 1u << (action & 31);
  } else {
    next[action >> 5] &= ~(1u << (action & 31));
  }
  set_source(source, next);
}

void PadMapper::command(Command c) {
  if (c > pending_) pending_ = c; /* quitting outranks the menu */
}

void PadMapper::gamepad(const nbt_gamepad_wire_state& state, uint64_t now_ms) {
  now_ms_ = now_ms;
  const int family = state.connected ? state.family : -1;
  uint32_t next[16] = {0};
  if (family != family_) {
    family_ = family;
    pad_changed_ = true;
    set_source(kPad, next); /* nothing held under the previous profile stays */
    pad_buttons_ = 0;
    left_trigger_ = right_trigger_ = false;
  }
  const PadProfile* p = pad_profile();
  if (!state.connected || !p) {
    set_source(kPad, next);
    pad_buttons_ = 0;
    return;
  }
  if (!pad_active()) {
    /* Muted by the mode setting: the pad is tracked (family, buttons) so
     * automatic mode and a later unmute start clean, but nothing it does
     * reaches the application, menu chord included. */
    set_source(kPad, next);
    pad_buttons_ = state.buttons;
    left_trigger_ = right_trigger_ = false;
    return;
  }
  for (size_t i = 0; i < p->button_count; ++i) {
    if (state.buttons & p->buttons[i].control) set_bit(next, p->buttons[i].action);
  }
  const uint32_t (&now)[16] = held_[kPad];
  if (past(state.ly, has_bit(now, p->stick_up))) set_bit(next, p->stick_up);
  if (past(-state.ly, has_bit(now, p->stick_down))) set_bit(next, p->stick_down);
  if (past(-state.lx, has_bit(now, p->stick_left))) set_bit(next, p->stick_left);
  if (past(state.lx, has_bit(now, p->stick_right))) set_bit(next, p->stick_right);
  left_trigger_ = left_trigger_ ? state.lt > kTriggerRelease : state.lt > kTriggerPress;
  right_trigger_ = right_trigger_ ? state.rt > kTriggerRelease : state.rt > kTriggerPress;
  if (left_trigger_) set_bit(next, p->left_trigger);
  if (right_trigger_) set_bit(next, p->right_trigger);
  const uint32_t pressed = state.buttons & ~pad_buttons_;
  if ((p->menu_button && (pressed & p->menu_button)) ||
      (p->menu_buttons && (state.buttons & p->menu_buttons) == p->menu_buttons &&
       (pressed & p->menu_buttons))) {
    command(kCommandMenu);
  }
  pad_buttons_ = state.buttons;
  set_source(kPad, next);
}

void PadMapper::controller(const nbt_controller_wire_state& state, const controller::Event& event,
                           uint64_t now_ms) {
  now_ms_ = now_ms;
  const ControllerProfile* p = profiles_.controller;
  if (!p || !state.connected) {
    uint32_t none[16] = {0};
    set_source(kController, none);
    controller_keys_ = 0;
    pulse_until_[0] = pulse_until_[1] = tap_until_ = 0;
    back_.reset();
    return;
  }
  if (event.rotation) {
    const int detents = event.rotation > 0 ? event.rotation : -event.rotation;
    uint64_t& until = pulse_until_[event.rotation > 0 ? 1 : 0];
    const uint64_t from = until > now_ms ? until : now_ms;
    until = from +
            static_cast<uint64_t>(p->pulse_ms) * static_cast<uint64_t>(detents > 8 ? 8 : detents);
  }
  if (event.pressed & p->menu_keys) command(kCommandMenu);
  if (back_.update((state.keys & NBT_CONTROLLER_BACK) != 0, now_ms, false) ==
      app::BackGesture::kTap) {
    tap_until_ = now_ms + kTapMs;
  }
  controller_keys_ = state.keys;
  refresh(now_ms);
}

void PadMapper::host_key(int key, bool down) {
  const KeyboardProfile* p = profiles_.keyboard;
  if (!p) return;
  if (down && key == p->menu_key) command(kCommandMenu);
  for (size_t i = 0; i < p->key_count; ++i) {
    if (static_cast<int>(p->keys[i].control) == key) hold(kKeyboard, p->keys[i].action, down);
  }
}

Command PadMapper::poll(uint64_t now_ms) {
  refresh(now_ms);
  car_data_poll(now_ms);
  turbo_poll(now_ms);
  const Command c = pending_;
  pending_ = kCommandNone;
  return c;
}

void PadMapper::set_car_data(const uint32_t (&next)[16], uint64_t now_ms) {
  if (app::log_debug_enabled() && memcmp(held_[kCarData], next, sizeof(next))) {
    /* The first two words cover actions 0-63, every libretro joypad. */
    app::log_debug("car input t=%llu mask=%08x%08x",
                   static_cast<unsigned long long>(now_ms), next[1], next[0]);
  }
  set_source(kCarData, next);
}

void PadMapper::car_data_poll(uint64_t now_ms) {
  uint32_t next[16] = {0};
  const CarDataProfile* profile = profiles_.car_data;
  if ((!profile && !profiles_.warning) || !car_data_ok_) {
    memset(car_seen_, 0, sizeof(car_seen_));
    memset(car_pulse_until_, 0, sizeof(car_pulse_until_));
    set_car_data(next, now_ms);
    return;
  }
  /* Read each distinct property once: the rules, the gates and the
   * warning share them. The warning is read even while the mode setting
   * mutes car-data input: it warns about the car, not about input. */
  CarDataValue found[kMaxCarDataProperties];
  size_t count = 0;
  if (profile) {
    for (size_t i = 0; i < profile->rule_count; ++i) {
      car_data_collect(&car_data_, found, &count, profile->rules[i].property);
    }
    for (size_t i = 0; i < profile->gate_count; ++i) {
      car_data_collect(&car_data_, found, &count, profile->gates[i].property);
    }
  }
  if (profiles_.warning) {
    car_data_collect(&car_data_, found, &count, profiles_.warning->property);
  }
  /* With the debug log on, each property's raw value as the car gives it,
   * once per sequence, and a line when it goes missing: the measurement a
   * threshold or a flickering gate is set from. */
  if (app::log_debug_enabled()) {
    for (size_t i = 0; i < count; ++i) {
      if (found[i].ok &&
          (!car_log_seen_[i] || !car_log_ok_[i] || car_log_sequence_[i] != found[i].sequence)) {
        app::log_debug("car data t=%llu %s #%llu %s",
                       static_cast<unsigned long long>(now_ms), found[i].name,
                       static_cast<unsigned long long>(found[i].sequence), found[i].text);
      } else if (!found[i].ok && (!car_log_seen_[i] || car_log_ok_[i])) {
        app::log_debug("car data t=%llu %s missing",
                       static_cast<unsigned long long>(now_ms), found[i].name);
      }
      car_log_seen_[i] = true;
      car_log_ok_[i] = found[i].ok;
      car_log_sequence_[i] = found[i].sequence;
    }
  }
  /* The warning latch: on at or past its value, off only at the clear
   * value, unchanged by anything between or by a missing value. */
  if (profiles_.warning) {
    const char* text = car_data_value(found, count, profiles_.warning->property);
    double number = 0;
    if (text && car_data_number(text, profiles_.warning->key, &number)) {
      if (number >= profiles_.warning->show_at_or_above) {
        if (!warning_on_) app::log_info("car warning on: %s", profiles_.warning->text);
        warning_on_ = true;
      } else if (number == profiles_.warning->clear_value) {
        if (warning_on_) app::log_info("car warning off");
        warning_on_ = false;
      }
    }
  }
  if (!profile || !car_data_active() || warning_on_) {
    /* Muted by the mode setting, by the warning latch (in drive, until
     * back in park), or no input profile: nothing held, and
     * the edges forget what they saw, as behind a closed gate. */
    memset(car_seen_, 0, sizeof(car_seen_));
    memset(car_pulse_until_, 0, sizeof(car_pulse_until_));
    set_car_data(next, now_ms);
    return;
  }
  /* The gates first: all must match, and a missing value closes the gate.
   * Closed, the edges forget what they saw, so no stale edge fires when
   * the gate opens again. */
  bool open = true;
  for (size_t i = 0; i < profile->gate_count; ++i) {
    const CarDataGate& gate = profile->gates[i];
    const char* text = car_data_value(found, count, gate.property);
    double number = 0;
    if (!text || !car_data_number(text, gate.key, &number) || number != gate.value) {
      open = false;
      break;
    }
  }
  if (!open) {
    for (size_t i = 0; i < profile->rule_count && i < kMaxCarDataRules; ++i) {
      car_seen_[i] = false;
    }
    set_car_data(next, now_ms);
    return;
  }
  for (size_t i = 0; i < profile->rule_count && i < kMaxCarDataRules; ++i) {
    const CarDataRule& rule = profile->rules[i];
    const char* text = car_data_value(found, count, rule.property);
    double number = 0;
    if (!text || !car_data_number(text, rule.key, &number)) {
      /* No value: nothing held, and the edge forgets what it saw. */
      car_seen_[i] = false;
      continue;
    }
    const double threshold = car_threshold_set_[i] ? car_threshold_[i] : rule.threshold;
    switch (rule.kind) {
      case CarDataRule::kLevelHigh:
        if (number >= threshold) set_bit(next, rule.action);
        break;
      case CarDataRule::kLevelLow:
        if (number <= threshold) set_bit(next, rule.action);
        break;
      case CarDataRule::kLevelEqual:
        if (number == threshold) set_bit(next, rule.action);
        break;
      case CarDataRule::kEdgeUp:
        if (car_seen_[i] && number > car_last_[i]) {
          car_pulse_until_[i] = now_ms + rule.pulse_ms;
        }
        break;
      case CarDataRule::kEdgeDown:
        if (car_seen_[i] && number < car_last_[i]) {
          car_pulse_until_[i] = now_ms + rule.pulse_ms;
        }
        break;
      case CarDataRule::kLogOnly:
      default:
        break;
    }
    if ((rule.kind == CarDataRule::kEdgeUp || rule.kind == CarDataRule::kEdgeDown) &&
        now_ms < car_pulse_until_[i]) {
      set_bit(next, rule.action);
    }
    car_last_[i] = number;
    car_seen_[i] = true;
  }
  set_car_data(next, now_ms);
}

void PadMapper::refresh(uint64_t now_ms) {
  now_ms_ = now_ms;
  const ControllerProfile* p = profiles_.controller;
  if (p) {
    const app::BackGesture::Event e = back_.poll(now_ms);
    if (e == app::BackGesture::kHold) command(kCommandMenu);
    if (e == app::BackGesture::kLongHold) command(kCommandQuit);
    uint32_t next[16] = {0};
    for (size_t i = 0; i < p->key_count; ++i) {
      if (controller_keys_ & p->keys[i].control) set_bit(next, p->keys[i].action);
    }
    if (pulse_until_[0] > now_ms) set_bit(next, p->turn_left);
    if (pulse_until_[1] > now_ms) set_bit(next, p->turn_right);
    if (tap_until_ > now_ms) set_bit(next, p->back_tap);
    set_source(kController, next);
  }
}

bool PadMapper::raw_held(int action) const {
  for (int s = 0; s < kSources; ++s) {
    if (has_bit(held_[s], action)) return true;
  }
  return false;
}

void PadMapper::turbo_poll(uint64_t now_ms) {
  for (size_t i = 0; i < profiles_.turbo_count && i < kMaxTurboRules; ++i) {
    if (turbo_rate_[i] <= 0 || !raw_held(profiles_.turbo[i].action)) {
      turbo_active_[i] = false;
      turbo_on_[i] = false;
      continue;
    }
    if (!turbo_active_[i]) {
      turbo_active_[i] = true;
      turbo_since_[i] = now_ms;
    }
    /* One frame (17 ms) on per period: 30/s every 33 ms, 20 every 50,
     * 15 every 67, 10 every 100, at the 60 fps the host polls. */
    const uint64_t period = static_cast<uint64_t>((1000 + turbo_rate_[i] / 2) / turbo_rate_[i]);
    turbo_on_[i] = period > 0 && (now_ms - turbo_since_[i]) % period < 17;
  }
}

bool PadMapper::held(int action) const {
  if (!raw_held(action)) return false;
  for (size_t i = 0; i < profiles_.turbo_count && i < kMaxTurboRules; ++i) {
    if (profiles_.turbo[i].action == action && turbo_rate_[i] > 0) return turbo_on_[i];
  }
  return true;
}

bool PadMapper::take_pad_change() {
  const bool changed = pad_changed_;
  pad_changed_ = false;
  return changed;
}

void PadMapper::release_all() {
  uint32_t none[16] = {0};
  for (int s = 0; s < kSources; ++s) set_source(static_cast<Source>(s), none);
  /* The pad's buttons stay known: a chord still held does not open the menu again. */
  pulse_until_[0] = pulse_until_[1] = tap_until_ = 0;
  left_trigger_ = right_trigger_ = false;
  memset(car_seen_, 0, sizeof(car_seen_));
  memset(car_pulse_until_, 0, sizeof(car_pulse_until_));
}

}  // namespace frontend
}  // namespace nbt
