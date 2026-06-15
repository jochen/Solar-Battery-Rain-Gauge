#pragma once
#include <Arduino.h>

// ===================== Build / Identitaet =====================
#ifndef BUILDTIME
#define BUILDTIME "unknown"
#endif
extern const char *VERSION;
extern const char *BUILDTIME_STR;

#define DEVICE_NAME   "regenmesser"
#define TOPIC_PREFIX  "ohm/garten/regenmesser"
// abgeleitete Topics:
//   TOPIC_PREFIX "/state"   <- Messwerte (JSON), Node-RED rechnet mm/Intensitaet
//   TOPIC_PREFIX "/config"  <- retained Config (JSON), wird beim Connect uebernommen
//   TOPIC_PREFIX "/cmd"     <- Kommandos: "tare", "calibrate:<gramm>"

// ===================== Pinbelegung (WROOM-32 / Adapterboard) =====================
// Batterie: vorhandener Spannungsteiler 1M/1M an IO34 (ADC1) - aus MqttBatteryButtons uebernommen
#define PIN_VBAT        34   // input-only, ADC1_6

// HX711 (Waegezelle)
#define PIN_HX711_DOUT  35   // input-only (ESP liest)
#define PIN_HX711_SCK   32   // Ausgang
#define PIN_HX711_POWER 33   // High-Side-Gate: HX711 + Bruecke nur zum Messen ein

// AHT20 + BMP280 (I2C), eigenes Power-Gate
#define PIN_SENSOR_POWER 26  // Ausgang, versorgt das Sensormodul
#define PIN_I2C_SDA      21
#define PIN_I2C_SCL      22
#define BMP280_I2C_ADDR  0x76
// AHT20 fest auf 0x38

// ===================== Batterie =====================
// VBAT = analogRead/4095 * 2 (Teiler 1:1) * 3.3 (Vref) * 1.1 (Kalibrierfaktor)
#define VBAT_DIVIDER     2.0f
#define VBAT_VREF        3.3f
#define VBAT_CAL         1.1f

// ===================== Adaptive Sleep-Logik (Defaults, per MQTT-Config ueberschreibbar) =====================
struct RainConfig {
  uint32_t dry_interval_s;     // trocken: Messintervall
  uint32_t wet_interval_s;     // bei erkanntem Regen: feines Intervall
  uint32_t heartbeat_s;        // spaetestens nach dieser Zeit senden (Lebenszeichen)
  float    change_threshold_g; // ab dieser Aenderung gilt es als "Regen" -> wet-Modus + senden
  uint16_t wet_hold_cycles;    // so viele Zyklen im wet-Modus bleiben nach letzter Aenderung
  float    cal_factor;         // Waegezellen-Kalibrierfaktor
  uint32_t magic;              // Gueltigkeitsmarker fuer RTC-Cache
};

#define RC_MAGIC 0x52414931u   // "RAI1"

#define DEFAULT_DRY_INTERVAL_S     600    // 10 min
#define DEFAULT_WET_INTERVAL_S     60     // 1 min
#define DEFAULT_HEARTBEAT_S        3600   // 1 h
#define DEFAULT_CHANGE_THRESHOLD_G 3.0f   // ~0.5 mm bei ~64 cm2 Trichter
#define DEFAULT_WET_HOLD_CYCLES    5
#define DEFAULT_CAL_FACTOR         696.0f // Platzhalter bis kalibriert

// Siphon-Erkennung: grosser Negativsprung -> Entleerung, serverseitig Reset + Auto-Tara
#define SIPHON_DROP_G              50.0f

// Anzahl Einzelmessungen fuer den Median (ungerade) - robust gegen Schwingen/Wind-Ausreisser
#define HX711_MEDIAN_SAMPLES       15

// ===================== Kalibrier-/Bench-Modus =====================
// 1 = bleibt wach, interaktive Serial-Schleife (tare/calibrate), kein Deep Sleep.
// 0 = normaler Messzyklus mit Deep Sleep.
#define CALIBRATION_MODE 0

// NVS-Keys (Preferences)
#define NVS_NAMESPACE   "raingauge"
#define NVS_CAL_FACTOR  "cal"
#define NVS_TARE_OFFSET "tare"
