// SPDX-License-Identifier: MPL-2.0
#ifndef NBT_FRONTEND_PAD_PROFILES_HPP
#define NBT_FRONTEND_PAD_PROFILES_HPP

#include <stddef.h>
#include <stdint.h>

#include "nbt/app/back_gesture.hpp"
#include "nbt/app/car_data.hpp"
#include "nbt/app/input_mixer.hpp"
#include "nbt/app/settings.hpp"
#include "nbt/controller/input.hpp"
#include "nbt/gamepad_wire.h"

namespace nbt {
namespace frontend {

/* An application's actions are its own numbers, 0 to kMaxAction (a game's
 * keys, a libretro joypad's buttons). */
enum { kNoAction = -1, kMaxAction = 511 };

/* A control (a gamepad's NBT_GAMEPAD_* bit, the iDrive controller's
 * NBT_CONTROLLER_* bit, a host key) and the action it holds. */
struct Binding {
  uint32_t control;
  int action;
};

/* How one family of pads plays. Each application lays out its own, so that
 * a button sits where the original controller has it. */
struct PadProfile {
  const Binding* buttons;
  size_t button_count;
  int stick_up, stick_down, stick_left, stick_right; /* the left stick as directions */
  int left_trigger, right_trigger;                   /* pressed past a quarter */
  uint32_t menu_buttons; /* held together, open the front end's menu (0: none) */
  uint32_t menu_button;  /* alone, opens it (0: none) */
};

/* Car data as input: named iDrive car-data properties driving the
 * application's actions, read from NBT_CDS_DIR each frame the mapper polls.
 * A rule reads one JSON number out of a property's value. Level rules hold
 * their action while the number is past the threshold; edge rules pulse
 * theirs when the number rises or falls. Gates are exact matches that must
 * all hold before any rule acts (a missing value closes the gate). At most
 * 16 distinct properties, the signed bridge-cds list's own limit. */
struct CarDataRule {
  /* kLevelEqual holds its action while the number equals the threshold:
   * a coded state (a turn-signal lever's left/right values, say), which
   * neither level rule alone can pick out of the values either side.
   * kLogOnly reads (and, with the debug log on, logs) the property but
   * never drives its action: how a candidate signal is measured on a car
   * before it is given an input to drive. */
  enum Kind { kLevelHigh = 0, kLevelLow, kEdgeUp, kEdgeDown, kLogOnly, kLevelEqual };
  const char* property; /* CDS name, e.g. "driving.steeringWheel" */
  const char* key;      /* JSON key in the value, e.g. "angle" */
  int kind;
  double threshold;     /* level rules: past this the action holds */
  int action;           /* the application's action */
  uint32_t pulse_ms;    /* edge rules: how long the pulse holds the action */
  /* A level rule's threshold from a numeric manager setting, when set:
   * the setting's value times threshold_scale replaces threshold (a
   * steering pair shares one setting, the low side scaling by -1). The
   * front end applies the settings through PadMapper::apply_settings;
   * an absent or non-numeric value keeps the built-in threshold. */
  const char* threshold_setting;
  double threshold_scale;
};
struct CarDataGate {
  const char* property;
  const char* key;
  double value; /* exact match: the gate opens only then */
};
struct CarDataProfile {
  const CarDataRule* rules;
  size_t rule_count;
  const CarDataGate* gates; /* all must match; none: always open */
  size_t gate_count;
};

enum { kMaxCarDataRules = 32, kMaxCarDataProperties = 16 };

/* Rapid fire for one action, from a numeric manager setting naming the
 * rate in presses per second ("10", "15", "20", "30"); an absent,
 * non-numeric or non-positive value ("off") holds the action as before.
 * While any source holds the action, PadMapper::held shapes it into
 * one-frame pulses at that rate (the front end polls each frame), so the
 * retro host's input state rapid-fires; the sink still sees the plain
 * hold. Each action's phase starts when it is first held. */
struct TurboRule {
  int action;
  const char* rate_setting;
};
enum { kMaxTurboRules = 8 };

/* A latched warning from car data, for the front end to draw over the
 * game: it shows when the number reaches show_at_or_above and stays
 * until the number is exactly clear_value (a gear leaving park for
 * drive, say, through neutral or reverse on the way back). It is read
 * whatever the input mode and gates say: it warns about the car, not
 * about input. A missing value leaves the latch as it is. The text is
 * up to two lines of ASCII for the overlay font. */
struct CarDataWarning {
  const char* property;
  const char* key;
  double show_at_or_above;
  double clear_value;
  const char* text;
  const char* text2; /* NULL: one line */
};

/* How the iDrive controller plays: its keys, the knob's detents (each holds
 * its action for pulse_ms) and BACK: a tap is back_tap's action, a hold the
 * menu, a long hold quits (before NBT Manager's own escape). */
struct ControllerProfile {
  const Binding* keys;
  size_t key_count;
  int turn_left, turn_right;
  uint32_t pulse_ms;
  int back_tap;
  uint32_t menu_keys; /* any of them opens the menu (NBT_CONTROLLER_MENU, say) */
};

/* The desktop keyboard (nbt::app::HostKey values). */
struct KeyboardProfile {
  const Binding* keys;
  size_t key_count;
  int menu_key; /* opens the menu */
};

struct Profiles {
  /* By NBT_GAMEPAD_FAMILY_*; pad[0] serves a pad of unknown family and any
   * family left NULL. */
  const PadProfile* pad[NBT_GAMEPAD_FAMILY_MAX + 1];
  const ControllerProfile* controller;
  const KeyboardProfile* keyboard;
  /* Car data driving actions (NULL: none). */
  const CarDataProfile* car_data;
  /* Choosing between the pad and car data by a manager setting (all NULL:
   * both play at once, as before). When mode_setting names a setting, its
   * value picks the source: car_data_mode's value lets car data play and
   * mutes the pad, pad_mode's value lets the pad play and mutes car data,
   * and any other value (or none) is automatic — the pad while one is
   * connected, car data otherwise. The iDrive controller and the keyboard
   * always play. The front end applies the settings through
   * PadMapper::apply_settings. */
  const char* mode_setting;
  const char* car_data_mode;
  const char* pad_mode;
  /* Rapid fire (NULL/0: none) and the car-data warning (NULL: none). */
  const TurboRule* turbo;
  size_t turbo_count;
  const CarDataWarning* warning;
};

enum Command { kCommandNone = 0, kCommandMenu, kCommandQuit };

/* Turns the pad, the iDrive controller and the keyboard into the
 * application's actions by the profile of the pad in use, chosen by its
 * family as soon as it is plugged in. An action is held while any source
 * holds it; changes go to the sink as InputAction key down and up, with the
 * action as value. */
class PadMapper {
 public:
  enum Source { kPad = 0, kController, kKeyboard, kCarData, kSources };

  explicit PadMapper(const Profiles& profiles);
  void set_sink(app::InputSink* sink) { mixer_.set_sink(sink); }
  /* The manager settings now: a car-data rule naming a threshold_setting
   * takes its threshold from the setting's numeric value, and the
   * Profiles' mode_setting picks the pad or car data (see Profiles).
   * A source the setting mutes releases what it held at once. */
  void apply_settings(const app::Settings& settings);

  void gamepad(const nbt_gamepad_wire_state& state, uint64_t now_ms);
  void controller(const nbt_controller_wire_state& state, const controller::Event& event,
                  uint64_t now_ms);
  void host_key(int key, bool down);
  /* Ends pulses and fires BACK holds; returns a command once. */
  Command poll(uint64_t now_ms);

  /* Whether the action is down now, rapid-fire shaped when a TurboRule
   * rates it (see TurboRule). */
  bool held(int action) const;
  /* The warning to draw now, or NULL (see CarDataWarning). */
  const CarDataWarning* warning() const {
    return warning_on_ ? profiles_.warning : NULL;
  }
  /* The pad in use: its NBT_GAMEPAD_FAMILY_*, or -1 with none connected. */
  int pad_family() const { return family_; }
  /* True once after a pad was connected, changed family or was unplugged. */
  bool take_pad_change();
  /* Releases every action (the menu opened, the screen was lost). */
  void release_all();

 private:
  PadMapper(const PadMapper&);
  PadMapper& operator=(const PadMapper&);

  const PadProfile* pad_profile() const;
  /* Whether each switchable source plays now (Profiles::mode_setting). */
  bool pad_active() const;
  bool car_data_active() const;
  /* The controller's actions now: its keys, the knob's pulses, a BACK tap. */
  void refresh(uint64_t now_ms);
  /* Car data's actions now: the gates, then the rules. */
  void car_data_poll(uint64_t now_ms);
  /* set_source(kCarData, ...), logging the action mask's changes while the
   * debug log is on. */
  void set_car_data(const uint32_t (&next)[16], uint64_t now_ms);
  /* Recomputes each rapid-fire action's pulse at now_ms. */
  void turbo_poll(uint64_t now_ms);
  bool raw_held(int action) const;
  void hold(Source source, int action, bool on);
  void set_source(Source source, const uint32_t (&next)[16]);
  void command(Command c);

  Profiles profiles_;
  app::InputMixer mixer_;
  uint32_t held_[kSources][16]; /* one bit per action */
  int family_;
  bool pad_changed_;
  uint32_t pad_buttons_;
  bool left_trigger_, right_trigger_;
  uint32_t controller_keys_;
  uint64_t pulse_until_[2]; /* turn_left, turn_right */
  uint64_t tap_until_;
  uint64_t now_ms_;
  app::BackGesture back_;
  Command pending_;
  /* The mode setting's choice: -1 car data, 0 automatic, 1 the pad. Only
   * read when Profiles::mode_setting is set. */
  int mode_;
  /* Car data: one value per rule, the pulse each edge rule holds, and the
   * threshold a setting gave the rule (car_threshold_set_). */
  app::CarData car_data_;
  bool car_data_ok_;
  double car_last_[kMaxCarDataRules];
  bool car_seen_[kMaxCarDataRules];
  uint64_t car_pulse_until_[kMaxCarDataRules];
  double car_threshold_[kMaxCarDataRules];
  bool car_threshold_set_[kMaxCarDataRules];
  /* The last car-data value the debug log showed, per distinct property in
   * collection order, so a change is logged once and a value going missing
   * is logged as it happens. */
  /* Rapid fire: the rate each rule's setting gave (0: off), when the
   * action was first held, and whether its pulse is on now. */
  int turbo_rate_[kMaxTurboRules];
  uint64_t turbo_since_[kMaxTurboRules];
  bool turbo_active_[kMaxTurboRules];
  bool turbo_on_[kMaxTurboRules];
  bool warning_on_;
  uint64_t car_log_sequence_[kMaxCarDataProperties];
  bool car_log_seen_[kMaxCarDataProperties];
  bool car_log_ok_[kMaxCarDataProperties];
};

}  // namespace frontend
}  // namespace nbt

#endif /* NBT_FRONTEND_PAD_PROFILES_HPP */
