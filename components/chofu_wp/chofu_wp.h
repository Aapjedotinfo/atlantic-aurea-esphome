#pragma once

// ╔═══════════════════════════════════════════════════════════════╗
// ║  chofu_wp - ESPHome external component                        ║
// ║  Atlantic Aurea 5 Hybrid / Chofu 0x19 protocol @ 666 baud     ║
// ╚═══════════════════════════════════════════════════════════════╝
//
// Protocol-laag 1:1 geport uit de WERKENDE ATmega2560-sketch uit het Tweakers-topic
// (oorspronkelijk van WackoH, v1.0 02-03-2025 en 0.1Beta 19-03-2025; JGC's bewerking
// ervan was onze eerste basis). Dat is gereverse-engineerde, op echte hardware bewezen
// code - vandaar dat de frame-opbouw, timing en CRC exact zijn overgenomen. Zie ../../README.md en de memory 'aurea-serieel-protocol'.
//
// De REGELING: "geef me X°C aanvoer" -> deze controller kiest zelf de stand
// (0 t/m max_stand; met stap-modulatie zodat de compressor niet volgas de
// buurman wakker maakt). Waar die X vandaan komt kies je met de modus:
//   auto        - vast setpoint ("Setpoint aanvoer")
//   stooklijn   - uit de buitentemperatuur van de warmtepomp
//   kamertemperatuur - stooklijn, gecorrigeerd met een kamertemperatuur (van
//                 een OpenTherm-thermostaat, Home Assistant of een script)
//   handmatig   - geen regeling, een vaste stand

#include "esphome/core/component.h"
#include "esphome/components/uart/uart.h"

#include <cmath>

namespace esphome {
namespace chofu_wp {

class ChofuWP : public PollingComponent, public uart::UARTDevice {
 public:
  void setup() override;
  void loop() override;    // RX + TX-rotatie (continu, master/slave-timing)
  void update() override;  // Regeling, elke 5s
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  // ── Status (uitgelezen door template sensors in de YAML) ──
  float get_supply() const { return t_supply_; }
  float get_return() const { return t_return_; }
  float get_outside() const { return t_outside_; }
  float get_delta_t() const { return t_supply_ - t_return_; }
  int get_stand() const { return stand_; }             // Wat WIJ commanderen
  int get_max_stand() const { return max_stand_; }
  float get_setpoint() const { return setpoint_; }      // Het vaste setpoint (modus auto)
  int get_wp_speed() const { return wp_speed_; }        // Wat de WP rapporteert (ID3 byte 9: volgt het vermogen, geen stroom)
  // Extra waarden uit de buitenunit, naar de byte-map van WackoH (Tweakers en GitHub issue #1). NAN of -1 tot het bericht binnen is.
  float get_freq() const { return freq_; }               // compressorfrequentie in Hz (ID3 byte 3 x 2/3)
  float get_current() const { return current_; }         // stroom in A (ID3 byte 10 / 10)
  float get_fan_rpm() const { return fan_rpm_; }         // werkelijke ventilator (ID3 byte 4 x 10)
  float get_fan_set_rpm() const { return fan_set_rpm_; } // ventilator-setpoint (ID1 byte 10 x 10)
  float get_eev() const { return eev_; }                 // expansieventiel (ID3 byte 6 x 2 pulsen)
  int get_pump_byte() const { return pump_byte_; }       // ID3 byte 13 (24 uit, 152 aan bij WackoH; op onze units constant 24)
  int get_defrost_flag() const { return defrost_flag_; } // ID1 byte 4: 1 = ontdooien
  int get_run_status() const { return run_status_; }     // ID1 byte 3: 0x50 verwarmen, 0x40 stop/ontdooien, 0 uit
  int get_status8() const { return status8_; }           // ID3 byte 8: bit 0 = ontdooien, bit 6 = 60 min na de eerste start
  float get_t_defrost() const { return t_defrost_; }     // ontdooi-/spoeltemperatuur (ID2 byte 11, raw/2 - 41)
  float get_t_suction() const { return t_suction_; }     // zuigtemperatuur (ID2 byte 12, raw/2 - 41)
  float get_t_discharge() const { return t_discharge_; } // persgastemperatuur (ID2 byte 13, direct in graden)
  float get_t_water() const { return t_water_; }         // temperatuur waterzijde (ID2 byte 14, raw/2 - 41)
  float get_power() const { return wp_power_w_; }       // Vermogen (W), ID3 byte 10 x 25,6
  // Ontdooien, afgeleid zoals de binary sensor "Ontdooien" in de YAML: verwarmen en de
  // aanvoer meer dan 1 °C onder de retour, 30 s aan / 60 s af. Bijgehouden in elke modus.
  bool get_defrost() const { return defrost_; }
  bool get_running() const { return stand_ > 0; }
  bool get_comm_ok() const {
    return last_valid_rx_ms_ != 0 && (millis() - last_valid_rx_ms_) < COMM_TIMEOUT_MS;
  }

  // ── Instellingen (gezet vanuit template numbers/switch/select) ──
  void set_setpoint(float v);
  void set_system_on(bool on);
  // Modus: zie bovenaan dit bestand.
  enum Mode : uint8_t { MODE_AUTO, MODE_CURVE, MODE_ROOM, MODE_MANUAL };
  void set_mode(Mode m);
  Mode get_mode() const { return mode_; }
  void set_auto_mode(bool a) { set_mode(a ? MODE_AUTO : MODE_MANUAL); }
  void set_manual_stand(int s);
  void set_cooling(bool c);                       // Koelbedrijf (modus 0x02)
  bool get_cooling() const { return cooling_; }
  void set_raw_debug(bool b) { raw_debug_ = b; }  // FRAME-hexlog aan/uit (web-toggle)
  void force_step() { last_step_ms_ = 0; }  // Volgende cyclus mag direct schakelen

  // ── Regel-finesse (alle in te stellen vanuit HA; 0 = uit) ──
  // Middeling: de regeling kijkt naar het gemiddelde van aanvoer en retour over
  // zoveel seconden. De aanvoer zaagt bij draaiende compressor ongeveer elke
  // minuut 3-4 °C; één meting op het moment van een stap is dan toeval. Max 200 s.
  void set_avg_window(float seconds) { avg_s_ = seconds; }
  // Vooruitkijken: beoordeel de aanvoer zoals hij over zoveel minuten verwacht
  // wordt (aanvoer + stijging per minuut x deze tijd). Komt hij er vanzelf, dan
  // niet nog een stand erbij; schiet hij ruim door, dan nu al een stand terug.
  // Alleen vanaf stand 2: stoppen (1 -> 0) blijft aan de echte aanvoer hangen.
  void set_lookahead(float minutes) { lookahead_min_ = minutes; }
  // Niet opschakelen zolang de aanvoer in de laatste 5 minuten meer dan zoveel
  // graden gestegen is: de vorige stap werkt dan nog door.
  void set_rise_limit(float c) { rise_limit_ = c; }
  // Terugschakelen boven stand 1 hoeft niet de volle stap-interval te wachten:
  // omlaag is de veilige kant. 0 = dezelfde interval als omhoog.
  void set_down_interval(uint32_t ms) { down_interval_ms_ = ms; }
  void set_deadband(float c) { deadband_ = c; }
  // Vooruitkijken: pas eerder terugschakelen als de verwachte aanvoer zoveel graden boven het
  // doel uitkomt. Nooit kleiner dan de dode zone (anders remt hij binnen de zone).
  void set_brake_overshoot(float c) { brake_overshoot_ = c; }
  // Stand 1 -> 0 met warmtevraag: eerst zo lang achter elkaar willen, en niet voorspeld dat hij terug moet.
  void set_stop_delay(uint32_t ms) { stop_delay_ms_ = ms; }
  // Het doel schuift hooguit zoveel °C per minuut naar MEER vraag toe; minder
  // vraag gaat direct. Een sprong in het doel duwt de unit zo niet meteen naar
  // een hoge stand waar hij doorheen schiet.
  void set_setpoint_slew(float c_per_min) { slew_c_per_min_ = c_per_min; }

  // ── Stooklijn (modus stooklijn en kamertemperatuur) ──
  // Punten: de aanvoer bij -10 °C en bij +15 °C buiten, en optioneel bij 0 en
  // +10 °C (0 = niet gebruikt). Recht tussen de punten, daarbuiten vast. Met
  // beide tussenpunten op 0 is het de oude rechte lijn. Boven de stookgrens is
  // er geen warmtevraag.
  void set_curve_cold(float v) { curve_cold_ = v; }
  void set_curve_warm(float v) { curve_warm_ = v; }
  void set_curve_0(float v) { curve_0_ = v < 0 ? 0 : v; }
  void set_curve_10(float v) { curve_10_ = v < 0 ? 0 : v; }
  // Bovengrens van het aanvoerdoel bij verwarmen ("Maximale aanvoer warmtepomp"),
  // in elke modus behalve handmatig. Het punt bij -10 °C mag erboven liggen
  // (steilere lijn); het doel wordt hier altijd op afgekapt. Standaard setpoint_max.
  void set_supply_max(float v) { supply_max_ = v; }
  float get_supply_max() const { return std::isnan(supply_max_) ? setpoint_max_ : fminf(supply_max_, setpoint_max_); }
  void set_heating_limit(float c) { heat_limit_ = c; }
  float get_curve_supply() const;  // Stooklijn bij de huidige buitentemperatuur

  // ── Kamertemperatuur (modus kamertemperatuur) ──
  // De kamertemperatuur komt van buiten (de YAML zet hem). Elke keer
  // zetten telt als "vers", ook dezelfde waarde. Komt er langer dan de
  // verlooptijd niets, dan gaat de unit uit: zonder kamer geen regeling.
  void set_room_temp(float v);
  void set_room_target(float v) { room_target_ = v; }
  void set_room_timeout(uint32_t ms) { room_timeout_ms_ = ms; }
  // Kamerinvloed: °C aanvoer per °C dat de kamer te koud (of te warm) is.
  void set_room_gain(float k) { room_gain_ = k; }
  // Kamer-nastelling: °C aanvoer die er per minuut per °C fout bijkomt, zodat
  // het doel ook echt gehaald wordt. 0 = uit (alleen kamerinvloed, zoals Anna).
  void set_room_integral(float ki) { room_ki_ = ki; }
  // Uit zodra de kamer room_hyst_off_ boven het doel komt; weer aan als hij
  // room_hyst_on_ eronder zakt (beide standaard 0,2 °C, los instelbaar).
  void set_room_off_when_warm(bool b) { room_off_warm_ = b; }
  void set_room_hyst_off(float k) { room_hyst_off_ = k; }
  void set_room_hyst_on(float k) { room_hyst_on_ = k; }
  // Minimale tijd tussen twee wisselingen van de kamervraag (ms, 0 = uit).
  void set_room_min_hold(uint32_t ms) { room_min_hold_ms_ = ms; }
  // "Bij warme kamer" (alleen met "Uit als de kamer warm is" aan): false = uit,
  // true = minimaal. Minimaal: boven doel + hyst_off op stand 1 blijven draaien,
  // pas uit boven doel + 2x hyst_off (minstens doel + 0,5 °C). Weer gewoon
  // regelen als de kamer hyst_on onder het doel zakt.
  void set_room_warm_minimal(bool b) { room_warm_min_ = b; }
  bool get_room_minimal() const { return room_minimal_; }

  // ── Minder loeien bij de start (alleen modus stooklijn en kamertemperatuur) ──
  // Basisstand per buitentemperatuur: punten bij +10, 0 en -10 °C (i = 0, 1, 2),
  // recht ertussen, daarbuiten vast, afgerond. Alle drie 0 = uit. Vanuit
  // stilstand gaat hij meteen naar de basisstand in plaats van via stand 1.
  void set_base_point(uint8_t i, float v) { if (i < 3) base_pt_[i] = v < 0 ? 0 : v; }
  int get_base_stand() const;
  // Tijdens het ontdooien en zoveel minuten daarna niet opschakelen. 0 = uit.
  void set_defrost_hold_min(float m) { defrost_hold_ms_ = m > 0 ? (uint32_t) (m * 60000.0f) : 0; }
  bool get_room_fresh() const;
  float get_room_temp() const { return room_temp_; }

  // Het doel waar de regeling nu werkelijk op regelt (na stooklijn, kamer en
  // het schuiven). NaN = geen vraag / niet in automatisch bedrijf.
  float get_effective_setpoint() const { return sp_eff_; }
  // Waarom de regeling doet wat hij doet, voor in HA.
  const char *get_reason() const { return reason_; }

  // ── Compile-time config (uit __init__.py) ──
  void set_setpoint_min(float v) { setpoint_min_ = v; }
  void set_setpoint_max(float v) { setpoint_max_ = v; }
  void set_cooling_min_supply(float v) { cooling_min_supply_ = v; }
  void set_dt_low(float v) { dt_low_ = v; }
  void set_dt_high(float v) { dt_high_ = v; }
  void set_max_stand(int v) { max_stand_ = v; }
  void set_step_interval(uint32_t ms) { step_interval_ms_ = ms; }

 protected:
  // ── Protocol ──
  void handle_rx_();
  void finish_frame_();  // Frame compleet: CRC checken + waarden extraheren
  void abort_frame_(const char *reason);  // Frame afgekeurd in de header
  void maybe_send_();
  void build_data2_(uint8_t *out);
  static uint16_t crc_ccitt_(const uint8_t *data, uint8_t len);
  static bool valid_msg_length_(uint8_t len);

  // ── Regeling ──
  void run_control_();

  // Timing-constanten (identiek aan de sketches van WackoH/JGC)
  static const uint32_t SEND_DELAY_MS = 99;           // Zenden 99ms na einde RX
  static const uint32_t SEND_TIMEOUT_MS = 2000;       // Fallback als RX uitblijft
  static const uint32_t MIN_SEND_INTERVAL_MS = 300;   // Min. tijd tussen TX's
  static const uint32_t COMM_TIMEOUT_MS = 60000;      // Geen geldige RX -> fail-safe
  // Harde botsingsbescherming: bij 666 baud duurt één byte ~15 ms, dus 40 ms
  // stilte op de lijn betekent gegarandeerd dat de WP klaar is met zenden.
  static const uint32_t LINE_IDLE_MS = 40;
  // Grenzen van de kamer-nastelling (°C aanvoer).
  static constexpr float ROOM_I_MIN = -8.0f, ROOM_I_MAX = 12.0f;
  // Ondergrens van een doel uit stooklijn of kamertemperatuur: kouder water
  // verwarmt niets meer.
  static constexpr float HEAT_MIN_SUPPLY = 20.0f;

  // ── Config / regelparameters ──
  float setpoint_{35.0f};
  // Volledig technisch bereik uit de Chofu-datasheet (AEYC-0643XU),
  // "Operating Range / Leaving Water Temperature":
  //   verwarmen ~60°C  |  koelen 6.5°C~
  // (Atlantic noemt 55°C, maar dat is hun overdrachtspunt naar de gasketel,
  //  geen hardwarelimiet.)
  float setpoint_min_{6.5f}, setpoint_max_{60.0f};
  // Absolute vorstbeveiliging bij koelen - ligt bewust ONDER de fabrieksgrens
  // van 6.5°C, dus hij zit legitiem bedrijf nooit in de weg.
  float cooling_min_supply_{5.0f};
  float dt_low_{4.0f}, dt_high_{8.0f};  // Gezonde delta-T-band (°C)
  // Instelbaar t/m 10; de default blijft 7.
  // Uit de gedisassembleerde Atlantic-firmware (IC1, "Haddon M1.1") blijkt een
  // vooraf uitgerekende telegramtabel voor stand 1 t/m 10 - alle met geldige
  // CRC-16 - en een interne stand-variabele die tot 40 loopt met index =
  // stand/4. Stand 10 is in het origineel dus echt bereikbaar.
  // NIET bewezen voor elke buitenunit: die tabel zit in de BINNENunit, en
  // Atlantic gebruikt een gedeelde codebasis over meerdere modellen (beide
  // MCU's dragen aantoonbaar dode code van elkaar). JGC gebruikte 6 stappen,
  // wij 7, de tabel heeft er 10. Verhoog daarom stapsgewijs en controleer of
  // de sensoren "Vermogen" en "Toerental" - die de WP zelf rapporteert -
  // daadwerkelijk meestijgen. Blijven die vlak, dan pakt jouw unit de hogere
  // trappen niet op en is de rest tabelvulling voor een groter model.
  uint8_t max_stand_{7};
  uint32_t step_interval_ms_{120000};
  // Uit tot de schakelaar in de YAML iets anders zegt. Er zit een gat tussen
  // het opstarten van dit component en het herstellen van die schakelaar; in
  // dat gat hoort de warmtepomp stil te staan.
  bool system_on_{false};
  Mode mode_{MODE_AUTO};
  bool cooling_{false};  // false = verwarmen, true = koelen (experimenteel)
  uint8_t manual_stand_{1};

  // ── Regel-state ──
  uint8_t stand_{0};        // Gecommandeerde stand, 0 t/m max_stand_
  uint32_t last_step_ms_{0};
  // Historie van aanvoer en retour, elke 10 s een monster: 40 plekken = 400 s.
  static const uint8_t HIST_N = 40;
  float sup_hist_[HIST_N];
  float ret_hist_[HIST_N];
  uint8_t hist_idx_{0}, hist_cnt_{0};
  uint32_t hist_last_ms_{0};
  uint8_t avg_samples_() const;
  float avg_hist_(const float *h, uint8_t from, uint8_t n) const;
  float get_rise_() const;  // Stijging over 5 min; NaN = te weinig historie
  float get_rate_() const;  // Stijging per minuut van de gemiddelde aanvoer
  void update_defrost_(uint32_t now);
  float avg_s_{0.0f};
  float lookahead_min_{0.0f};
  float rise_limit_{0.0f};
  bool rise_holding_{false};
  uint32_t down_interval_ms_{0};
  float deadband_{0.3f};  // Dode zone rond het aanvoer-doel (°C)
  float brake_overshoot_{1.0f};  // Remgrens vooruitkijken (°C boven het doel)
  uint32_t stop_delay_ms_{0};
  uint32_t stop_wish_ms_{0};   // sinds wanneer de regeling onafgebroken naar 0 wil (0 = niet)
  bool stop_hold_{false};      // alleen voor de logregel
  float slew_c_per_min_{0.0f};
  float sp_eff_{NAN};
  uint32_t sp_eff_ms_{0};
  const char *reason_{"opstarten"};
  void set_reason_(const char *r);
  // Doel uit de modus, zonder schuiven. NaN = geen vraag.
  float target_supply_(uint32_t now);

  // ── Stooklijn / kamertemperatuur ──
  float curve_cold_{50.0f}, curve_warm_{30.0f};
  float curve_0_{0.0f}, curve_10_{0.0f};  // tussenpunten, 0 = niet gebruikt
  float supply_max_{NAN};                 // NaN = setpoint_max_
  float heat_limit_{18.0f};
  float room_temp_{NAN};
  uint32_t room_ms_{0};
  uint32_t room_timeout_ms_{30 * 60000};
  float room_target_{20.0f};
  float room_gain_{4.0f};
  float room_ki_{0.0f};
  float room_i_{0.0f};
  uint32_t room_i_ms_{0};
  // Standaard aan: voorbij het kamerdoel geen warmte meer. Een bewaarde schakelaar gaat voor.
  bool room_off_warm_{true};
  bool room_warm_min_{false};
  bool room_minimal_{false};  // nu in "minimaal": warm genoeg, op stand 1
  // Hysterese rond het kamerdoel voor "uit als de kamer warm is": uit boven doel + off, aan onder doel - on.
  float room_hyst_off_{0.2f};
  float room_hyst_on_{0.2f};
  uint32_t room_min_hold_ms_{0};
  uint32_t room_demand_ms_{0};
  bool room_demand_{true};
  bool above_heat_limit_{false};

  // ── Basisstand en ontdooien ──
  float base_pt_[3]{0.0f, 0.0f, 0.0f};  // bij +10, 0, -10 °C
  uint32_t defrost_hold_ms_{600000};
  uint32_t defrost_end_ms_{0};
  uint32_t defrost_cand_ms_{0};          // sinds wanneer de delta-T de andere kant op wijst
  bool defrost_holding_{false};

  // ── Data uit de warmtepomp ──
  float t_supply_{NAN}, t_return_{NAN}, t_outside_{NAN};
  uint8_t wp_speed_{0};
  float freq_{NAN}, current_{NAN}, fan_rpm_{NAN}, fan_set_rpm_{NAN}, eev_{NAN};
  float t_defrost_{NAN}, t_suction_{NAN}, t_discharge_{NAN}, t_water_{NAN};
  int pump_byte_{-1}, defrost_flag_{-1}, run_status_{-1}, status8_{-1};
  float wp_power_w_{0};
  bool defrost_{false};
  uint32_t last_valid_rx_ms_{0};

  // ── TX-rotatie ──
  uint8_t telegram_count_{0};
  uint32_t prev_msg_sent_ms_{0};
  uint32_t prev_msg_in_ended_ms_{0};
  bool is_receiving_{false};

  // ── RX-state machine ──
  enum RxState { WAIT_START, READ_HEADER, READ_PAYLOAD };
  RxState rx_state_{WAIT_START};
  uint8_t rx_hdr_idx_{0};
  uint8_t rx_id_{0};
  uint8_t rx_datalen_{0};
  uint8_t rx_idx_{0};

  // Diagnose: elk compleet frame + CRC hex-loggen. Standaard UIT; aan te
  // zetten via de "Debug frames"-switch in de web-GUI / Home Assistant.
  bool raw_debug_{false};
  uint8_t frame_[40];        // Compleet frame vanaf 0x91
  uint8_t frame_len_{0};
  uint32_t last_byte_ms_{0}; // Tijdstip laatst ontvangen byte (lijn-stiltebewaking)

  // Echo van ons eigen telegram: op de gangbare interfaces leest RX de eigen TX terug.
  // Die bytes mogen nooit als begin van een WP-frame gelden - ook niet een 0x91 in
  // onze CRC (verwarmen stand 7: 19 02 08 01 07 00 33 91).
  uint8_t echo_buf_[16];
  uint8_t echo_len_{0};
  uint8_t echo_idx_{0};
  void send_(const uint8_t *data, uint8_t len);
};

}  // namespace chofu_wp
}  // namespace esphome
