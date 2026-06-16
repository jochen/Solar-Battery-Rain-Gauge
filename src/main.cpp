#include <Arduino.h>
#include <Preferences.h>
#include <Wire.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <HTTPUpdate.h>
#include <HX711_ADC.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_BMP280.h>
#include "esp_sleep.h"
#include "soc/soc.h"            // WRITE_PERI_REG
#include "soc/rtc_cntl_reg.h"   // RTC_CNTL_BROWN_OUT_REG
#include "config.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "secrets.h fehlt - bitte secrets.h.example nach secrets.h kopieren und ausfuellen"
#endif

const char *VERSION = "0.5";
const char *BUILDTIME_STR = BUILDTIME;

#define uS_PER_S 1000000ULL

// ---- Persistenz ueber Deep Sleep (RTC) ----
RTC_DATA_ATTR int      bootCount     = 0;
RTC_DATA_ATTR float    lastGrams     = NAN;  // Gewicht des letzten Wakeups (Aenderungserkennung)
RTC_DATA_ATTR uint16_t wetCounter    = 0;    // Restzyklen im wet-Modus
RTC_DATA_ATTR uint32_t secsSinceSend = 0;    // Sekunden seit letztem WiFi/MQTT-Send (Heartbeat)
RTC_DATA_ATTR RainConfig rtcCfg;             // Config-Cache (per MQTT befuellbar)

// Schneller Reconnect: AP-BSSID + Channel ueber Deep Sleep merken (spart den WiFi-Scan)
RTC_DATA_ATTR uint8_t  rtcBssid[6]   = {0};
RTC_DATA_ATTR uint8_t  rtcChannel    = 0;     // 0 = ungueltig
RTC_DATA_ATTR bool     rtcBssidValid = false;

Preferences prefs;

HX711_ADC LoadCell(PIN_HX711_DOUT, PIN_HX711_SCK);
Adafruit_AHTX0 aht;
Adafruit_BMP280 bmp;
bool haveAht = false;
bool haveBmp = false;

// ---- Messwerte dieses Wakeups ----
float grams = NAN;
float tempC = NAN, humidity = NAN, pressureHpa = NAN;
float vbat = NAN;

// ================== Config ==================
static void loadConfigDefaults() {
  rtcCfg.dry_interval_s     = DEFAULT_DRY_INTERVAL_S;
  rtcCfg.wet_interval_s     = DEFAULT_WET_INTERVAL_S;
  rtcCfg.heartbeat_s        = DEFAULT_HEARTBEAT_S;
  rtcCfg.change_threshold_g = DEFAULT_CHANGE_THRESHOLD_G;
  rtcCfg.wet_hold_cycles    = DEFAULT_WET_HOLD_CYCLES;
  rtcCfg.cal_factor         = DEFAULT_CAL_FACTOR;
  rtcCfg.magic              = RC_MAGIC;
}

// ================== Batterie ==================
static float readBattery() {
  pinMode(PIN_VBAT, INPUT);
  analogSetAttenuation(ADC_11db);
  analogRead(PIN_VBAT);                 // Dummy-Read (ADC einschwingen)
  // Formel aus MqttBatteryButtons: Teiler 1M/1M
  float v = (float)analogRead(PIN_VBAT) / 4095.0f * VBAT_DIVIDER * VBAT_VREF * VBAT_CAL;
  return v;
}

// ================== Sensor (AHT20 + BMP280) ==================
static void sensorPower(bool on) { digitalWrite(PIN_SENSOR_POWER, on ? HIGH : LOW); }

static void readEnvironment() {
  pinMode(PIN_SENSOR_POWER, OUTPUT);
  sensorPower(true);
  delay(20);                            // Modul booten lassen
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);

  haveAht = aht.begin(&Wire);
  if (haveAht) {
    sensors_event_t h, t;
    aht.getEvent(&h, &t);
    tempC = t.temperature;
    humidity = h.relative_humidity;
  }
  haveBmp = bmp.begin(0x76) || bmp.begin(0x77);   // Modul je nach Charge 0x76 oder 0x77
  if (haveBmp) {
    bmp.setSampling(Adafruit_BMP280::MODE_FORCED,
                    Adafruit_BMP280::SAMPLING_X1,
                    Adafruit_BMP280::SAMPLING_X1,
                    Adafruit_BMP280::FILTER_OFF);
    bmp.takeForcedMeasurement();
    pressureHpa = bmp.readPressure() / 100.0f;
    if (isnan(tempC)) tempC = bmp.readTemperature();  // Fallback ohne AHT
  }
  sensorPower(false);
}

// ================== Waegezelle ==================
static void hx711Power(bool on) { digitalWrite(PIN_HX711_POWER, on ? HIGH : LOW); }

// Schaltet HX711 ein, restauriert Cal/Tare aus NVS, misst geglaettet.
static void measureWeight() {
  pinMode(PIN_HX711_POWER, OUTPUT);
  hx711Power(true);
  delay(10);

  float cal = prefs.getFloat(NVS_CAL_FACTOR, rtcCfg.cal_factor);
  long  tare = prefs.getLong(NVS_TARE_OFFSET, 0);

  LoadCell.begin();
  LoadCell.setCalFactor(cal);
  // Settle: HX711 braucht nach Power-On mehrere Samples (~0.4..0.8s @ 10SPS)
  unsigned long stab = 1000;
  LoadCell.start(stab, false);          // false = jetzt NICHT taren (Offset kommt aus NVS)
  if (tare != 0) LoadCell.setTareOffset(tare);

  if (LoadCell.getTareTimeoutFlag() || LoadCell.getSignalTimeoutFlag()) {
    Serial.println(F("HX711: Timeout - Verkabelung/PINs pruefen!"));
    hx711Power(false);
    return;
  }
  // Median ueber mehrere Messungen -> robust gegen Schwingen/Wind-Ausreisser
  // (getData() ist bereits der gleitende Mittelwert der Lib; der Median darueber
  //  verwirft einzelne Schwing-Ausreisser, die den wet-Trigger sonst grenzwertig machten)
  float samples[HX711_MEDIAN_SAMPLES];
  for (int i = 0; i < HX711_MEDIAN_SAMPLES; i++) {
    while (!LoadCell.update());          // auf frische Wandlung warten
    samples[i] = LoadCell.getData();
  }
  // Insertion-Sort (kleines N) und Median nehmen
  for (int i = 1; i < HX711_MEDIAN_SAMPLES; i++) {
    float key = samples[i];
    int j = i - 1;
    while (j >= 0 && samples[j] > key) { samples[j + 1] = samples[j]; j--; }
    samples[j + 1] = key;
  }
  grams = samples[HX711_MEDIAN_SAMPLES / 2];
  hx711Power(false);
}

// ================== WiFi ==================
// Statische IP -> kein DHCP, plus gecachtes BSSID/Channel -> kein Scan = schnellster Connect.
static bool waitWifi(uint32_t timeout_ms) {
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeout_ms) delay(50);
  return WiFi.status() == WL_CONNECTED;
}

static bool connectWifi(uint32_t timeout_ms = 10000) {
  IPAddress ip, gw, sn, dns;
  ip.fromString(WIFI_STATIC_IP);
  gw.fromString(WIFI_GATEWAY);
  sn.fromString(WIFI_SUBNET);
  dns.fromString(WIFI_DNS);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.config(ip, gw, sn, dns);

  bool ok = false;
  // 1) Schnellversuch mit gecachtem BSSID+Channel (ueberspringt den Scan)
  if (rtcBssidValid && rtcChannel > 0) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD, rtcChannel, rtcBssid);
    ok = waitWifi(4000);
    if (!ok) {
      Serial.println(F("WiFi: BSSID-Cache fehlgeschlagen -> voller Scan"));
      WiFi.disconnect(true);
      rtcBssidValid = false;
    }
  }
  // 2) Fallback: normaler Connect mit Scan
  if (!ok) {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    ok = waitWifi(timeout_ms);
  }
  // BSSID/Channel fuer den naechsten Wake merken
  if (ok) {
    memcpy(rtcBssid, WiFi.BSSID(), 6);
    rtcChannel    = WiFi.channel();
    rtcBssidValid = true;
  }
  return ok;
}

static void wifiOff() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

// ================== MQTT ==================
WiFiClient   netClient;
PubSubClient mqtt(netClient);

bool   configReceived = false;
String otaUrl = "", otaVersion = "";
bool   cmdReceived = false;
String cmdStr = "";

static String clientId() {
  return String("regenmesser-") + String((uint32_t)ESP.getEfuseMac(), HEX);
}

// Retained Config (JSON) uebernehmen bzw. cmd (Klartext) entgegennehmen.
static void onMqttMessage(char *topic, byte *payload, unsigned int len) {
  // ---- cmd-Topic: Klartext "tare" / "calibrate:<gramm>" ----
  if (strcmp(topic, TOPIC_PREFIX "/cmd") == 0) {
    if (len == 0) return;                 // leerer retained Payload = bereits abgearbeitet
    cmdStr = "";
    for (unsigned int i = 0; i < len; i++) cmdStr += (char)payload[i];
    cmdStr.trim();
    cmdReceived = (cmdStr.length() > 0);
    return;
  }
  // ---- config-Topic: JSON, nur vorhandene Felder ueberschreiben Defaults/RTC-Cache ----
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;
  rtcCfg.dry_interval_s     = doc["dry_interval_s"]     | rtcCfg.dry_interval_s;
  rtcCfg.wet_interval_s     = doc["wet_interval_s"]     | rtcCfg.wet_interval_s;
  rtcCfg.heartbeat_s        = doc["heartbeat_s"]        | rtcCfg.heartbeat_s;
  rtcCfg.change_threshold_g = doc["change_threshold_g"] | rtcCfg.change_threshold_g;
  rtcCfg.wet_hold_cycles    = doc["wet_hold_cycles"]    | rtcCfg.wet_hold_cycles;
  float newcal = doc["cal_factor"] | NAN;
  if (!isnan(newcal) && newcal != 0) {
    rtcCfg.cal_factor = newcal;
    prefs.putFloat(NVS_CAL_FACTOR, newcal);
  }
  otaVersion = String((const char *)(doc["fw_version"] | ""));
  otaUrl     = String((const char *)(doc["fw_url"]     | ""));
  configReceived = true;
  Serial.println(F("MQTT: retained config uebernommen"));
}

// HTTP-Pull-OTA (rebootet bei Erfolg selbst).
static void doOtaIfRequested() {
  if (otaVersion.length() == 0 || otaUrl.length() == 0) return;
  if (otaVersion == VERSION) return;     // schon aktuell
  Serial.printf("OTA: %s -> %s, lade %s\n", VERSION, otaVersion.c_str(), otaUrl.c_str());
  WiFiClient c;
  httpUpdate.rebootOnUpdate(true);
  t_httpUpdate_return r = httpUpdate.update(c, otaUrl);
  if (r == HTTP_UPDATE_FAILED)
    Serial.printf("OTA: FEHLER %d: %s\n", httpUpdate.getLastError(),
                  httpUpdate.getLastErrorString().c_str());
  else if (r == HTTP_UPDATE_NO_UPDATES)
    Serial.println(F("OTA: keine Updates"));
  // Erfolg -> Reboot durch die Lib (kcommt hier nicht zurueck)
}

// cmd ausfuehren (tare / calibrate:<gramm>). Danach .../cmd retained leeren, damit es
// nicht jeden Wake erneut ausgefuehrt wird, und Ergebnis retained nach .../cmd/result.
// Ablauf zum Kalibrieren: erst "tare" (Zelle leer) senden, naechsten Zyklus bekannte
// Masse auflegen und "calibrate:<gramm>" senden.
static void executeCmd() {
  if (!cmdReceived) return;
  Serial.printf("CMD empfangen: '%s'\n", cmdStr.c_str());

  pinMode(PIN_HX711_POWER, OUTPUT);
  hx711Power(true);
  delay(10);
  float cal  = prefs.getFloat(NVS_CAL_FACTOR, rtcCfg.cal_factor);
  long  tare = prefs.getLong(NVS_TARE_OFFSET, 0);
  LoadCell.begin();
  LoadCell.setCalFactor(cal);
  LoadCell.start(1500, false);
  if (tare != 0) LoadCell.setTareOffset(tare);
  for (int i = 0; i < 16; i++) { while (!LoadCell.update()); }   // einschwingen

  String result;
  if (cmdStr == "tare") {
    LoadCell.tareNoDelay();
    unsigned long s = millis();
    while (!LoadCell.getTareStatus() && (millis() - s) < 3000) LoadCell.update();
    long off = LoadCell.getTareOffset();
    prefs.putLong(NVS_TARE_OFFSET, off);
    result = String("tare ok, offset=") + off;
  } else if (cmdStr.startsWith("calibrate:")) {
    float known = cmdStr.substring(10).toFloat();
    if (known != 0.0f) {
      LoadCell.refreshDataSet();
      float newCal = LoadCell.getNewCalibration(known);
      prefs.putFloat(NVS_CAL_FACTOR, newCal);
      rtcCfg.cal_factor = newCal;
      result = String("calibrate ok @") + String(known, 1) + "g, cal=" + String(newCal, 3);
    } else {
      result = "calibrate ignoriert (gramm=0)";
    }
  } else {
    result = String("unbekanntes cmd: ") + cmdStr;
  }
  hx711Power(false);

  Serial.printf("CMD: %s\n", result.c_str());
  mqtt.publish(TOPIC_PREFIX "/cmd", (const uint8_t *)"", 0, true);   // retained cmd loeschen
  mqtt.publish(TOPIC_PREFIX "/cmd/result", result.c_str(), true);    // Ergebnis retained
  cmdReceived = false;
  cmdStr = "";
}

// Verbinden, retained Config holen, state publizieren, ggf. OTA (laeuft solange WiFi an ist).
static bool mqttCycle() {
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(512);
  mqtt.setCallback(onMqttMessage);
  String cid = clientId();
  bool ok = (strlen(MQTT_USER) > 0)
              ? mqtt.connect(cid.c_str(), MQTT_USER, MQTT_PASSWORD)
              : mqtt.connect(cid.c_str());
  if (!ok) {
    Serial.printf("MQTT: connect fehlgeschlagen (state=%d)\n", mqtt.state());
    return false;
  }

  // retained Config + cmd abholen (Broker liefert sie sofort nach subscribe)
  configReceived = false;
  cmdReceived    = false;
  mqtt.subscribe(TOPIC_PREFIX "/config");
  mqtt.subscribe(TOPIC_PREFIX "/cmd");
  unsigned long s = millis();
  while ((millis() - s) < 800) mqtt.loop();   // Fenster zum Einsammeln beider Topics

  // cmd (tare/calibrate) ausfuehren, danach Gewicht neu messen damit der state stimmt
  if (cmdReceived) {
    executeCmd();
    measureWeight();
  }

  // state publizieren
  JsonDocument doc;
  doc["grams"]        = grams;
  doc["temp_c"]       = tempC;
  doc["humidity"]     = humidity;
  doc["pressure_hpa"] = pressureHpa;
  doc["vbat"]         = vbat;
  doc["rssi"]         = WiFi.RSSI();
  doc["boot"]         = bootCount;
  doc["version"]      = VERSION;
  char buf[256];
  size_t n = serializeJson(doc, buf, sizeof(buf));
  bool pub = mqtt.publish(TOPIC_PREFIX "/state", (const uint8_t *)buf, n, false);
  mqtt.loop();
  mqtt.disconnect();
  Serial.printf("MQTT: publish state -> %s\n       %.*s\n", pub ? "ok" : "FEHLER", (int)n, buf);

  doOtaIfRequested();   // bei Update -> reboot, kehrt nicht zurueck
  return pub;
}

// ================== Ausgabe ==================
static void printReadings(const char *wakeup) {
  Serial.println(F("---- Messung ----"));
  Serial.printf("wakeup=%s boot=%d\n", wakeup, bootCount);
  Serial.printf("grams=%.2f  temp=%.2f C  hum=%.1f %%  press=%.2f hPa  vbat=%.3f V\n",
                grams, tempC, humidity, pressureHpa, vbat);
}

// ================== Interaktive Kalibrierung (Bench) ==================
static void interactiveCalibration() {
  Serial.println(F("\n=== Kalibrier-/Bench-Modus (CALIBRATION_MODE=1) ==="));
  Serial.println(F("Befehle:  t=tare   c=calibrate (bekannte Masse)   p=Cal-Faktor zeigen"));
  pinMode(PIN_HX711_POWER, OUTPUT);
  hx711Power(true);
  delay(10);
  float cal = prefs.getFloat(NVS_CAL_FACTOR, rtcCfg.cal_factor);
  long  tare = prefs.getLong(NVS_TARE_OFFSET, 0);
  LoadCell.begin();
  LoadCell.start(2000, false);
  LoadCell.setCalFactor(cal);
  if (tare != 0) LoadCell.setTareOffset(tare);
  Serial.printf("Cal-Faktor: %.3f   Tare-Offset: %ld\n", cal, tare);

  static unsigned long t = 0;
  for (;;) {
    if (LoadCell.update()) {
      if (millis() > t + 300) {
        Serial.printf("Gewicht: %.2f g\n", LoadCell.getData());
        t = millis();
      }
    }
    if (Serial.available()) {
      char c = Serial.read();
      if (c == 't') {
        LoadCell.tareNoDelay();
      } else if (c == 'p') {
        Serial.printf("Cal-Faktor: %.3f\n", LoadCell.getCalFactor());
      } else if (c == 'c') {
        Serial.println(F("Bekannte Masse aufbringen, dann Gramm-Wert senden (z.B. 100.0):"));
        while (!Serial.available()) { LoadCell.update(); }
        float known = Serial.parseFloat();
        if (known != 0) {
          LoadCell.refreshDataSet();
          float newCal = LoadCell.getNewCalibration(known);
          prefs.putFloat(NVS_CAL_FACTOR, newCal);
          Serial.printf("Neuer Cal-Faktor %.3f in NVS gespeichert.\n", newCal);
        }
      }
    }
    if (LoadCell.getTareStatus()) {
      long off = LoadCell.getTareOffset();
      prefs.putLong(NVS_TARE_OFFSET, off);
      Serial.printf("Tare fertig, Offset %ld in NVS gespeichert.\n", off);
    }
  }
}

// Aenderung gegenueber dem letzten Wakeup? (Trigger fuer wet-Modus UND fuers Senden)
static bool weightChanged() {
  if (isnan(lastGrams) || isnan(grams)) return false;
  return fabsf(grams - lastGrams) >= rtcCfg.change_threshold_g;
}

// ================== Adaptive Sleep-Entscheidung ==================
static uint32_t decideSleepSeconds(bool changed) {
  if (changed) {
    wetCounter = rtcCfg.wet_hold_cycles;   // Regen erkannt -> wet-Modus (neu) laden
    Serial.println(F("Aenderung erkannt -> wet-Modus"));
  } else if (wetCounter > 0) {
    wetCounter--;
  }
  return (wetCounter > 0) ? rtcCfg.wet_interval_s : rtcCfg.dry_interval_s;
}

// ================================================================
void setup() {
  // Brownout-Detektor AUS: die WiFi-Stromspitze zieht mit dem Dual-LDO-Netzteil die
  // Spannung kurz runter -> sonst Brownout-Reset (kein echter Unterspannungsfall).
  // Bewaehrt aus dem MqttBatteryButtons-Vorgaenger (lief so 3 Jahre).
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  Serial.begin(115200);
  delay(50);
  bootCount++;

  if (rtcCfg.magic != RC_MAGIC) loadConfigDefaults();   // erster Boot / RTC verloren
  prefs.begin(NVS_NAMESPACE, false);

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  const char *wakeup = (cause == ESP_SLEEP_WAKEUP_TIMER) ? "timer" : "poweron";

  Serial.printf("\nSolar-Battery-Rain-Gauge v%s (%s)\n", VERSION, BUILDTIME_STR);

#if CALIBRATION_MODE
  vbat = readBattery();
  Serial.printf("vbat=%.3f V\n", vbat);
  interactiveCalibration();   // kehrt nie zurueck
#else
  vbat = readBattery();
  measureWeight();

  bool changed   = weightChanged();
  bool firstBoot = (cause != ESP_SLEEP_WAKEUP_TIMER);          // Power-On / Reset / OTA-Reboot
  bool heartbeat = (secsSinceSend >= rtcCfg.heartbeat_s);
  bool doSend    = changed || firstBoot || heartbeat;

  printReadings(wakeup);
  Serial.printf("send=%s (changed=%d first=%d heartbeat=%d, %us seit letztem Send)\n",
                doSend ? "JA" : "nein", changed, firstBoot, heartbeat, secsSinceSend);

  // ---- WiFi/MQTT nur wenn noetig (Energie sparen) ----
  // Umweltsensor erst hier lesen - spart Strom an reinen Mess-only-Wakes.
  if (doSend) {
    readEnvironment();
    unsigned long tw = millis();
    if (connectWifi()) {
      Serial.printf("WiFi: verbunden  IP=%s  RSSI=%d dBm  connect=%lu ms\n",
                    WiFi.localIP().toString().c_str(), WiFi.RSSI(), millis() - tw);
      if (mqttCycle()) secsSinceSend = 0;   // erst bei erfolgreichem publish zuruecksetzen
    } else {
      Serial.printf("WiFi: FEHLGESCHLAGEN nach %lu ms\n", millis() - tw);
    }
    wifiOff();
  }

  // TODO (weiter): cmd (tare/calibrate) via MQTT; Siphon-Drop (> SIPHON_DROP_G negativ)
  //                -> Auto-Tara auf Basislinie

  lastGrams = grams;                          // Referenz fuer naechste Aenderungserkennung
  uint32_t sleep_s = decideSleepSeconds(changed);
  secsSinceSend += sleep_s;                   // Heartbeat-Uhr ueber Deep Sleep weiterzaehlen
  prefs.end();
  Serial.printf("Deep Sleep fuer %u s\n", sleep_s);
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)sleep_s * uS_PER_S);
  esp_deep_sleep_start();
#endif
}

void loop() {
  // Deep-Sleep-Modell: alles passiert in setup().
}
