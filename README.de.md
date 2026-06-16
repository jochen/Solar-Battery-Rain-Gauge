# Solar-Battery-Rain-Gauge

**Wiegender Regenmesser auf ESP32 — eine an einer Wägezelle hängende Flasche misst den Niederschlag über das Gewicht und meldet ihn per MQTT.**

Eine Auffangflasche hängt an einer Bar-Wägezelle (HX711). Steigt der Füllstand
durch Regen, steigt das Gewicht; aus der Gewichtszunahme pro Zeit berechnet die
Auswertung (Node-RED) Niederschlagsmenge und -intensität. Das Gerät läuft
batterie-/solarbetrieben im Garten, schläft die meiste Zeit im Deep Sleep und
wacht adaptiv häufiger auf, wenn es regnet.

> **Sprachkonvention:** `README.de.md` (diese Datei) ist die primäre Fassung; die
> englische `README.md` wird daraus mitgeführt (GitHub-Default). Code- und
> Commit-/PR-Sprache: Englisch.
>
> **Hosting:** Primär auf `gitlab.brokenpipe.de` (Gruppe `platformio`), nach
> GitHub gespiegelt. Voller Konzept-/Entscheidungsstand im MemPalace: Wing
> `regenmesser-rain-gauge` (Rooms `decisions` + `technical`).

## Funktionsweise

Pro Aufwachen läuft ein linearer Zyklus und danach zurück in den Deep Sleep:

1. Wägezelle (HX711) mit Power-Gate einschalten, einschwingen lassen, geglättet messen
2. Umweltsensor AHT20 + BMP280 (Temperatur/Feuchte/Druck) lesen
3. Batteriespannung messen
4. **Nur wenn nötig** (Gewicht geändert · Heartbeat fällig · erster Boot):
   Umweltsensor lesen, WiFi (statische IP + gecachtes BSSID/Channel → schneller
   Connect) + MQTT: retained Config + `cmd` übernehmen, State publizieren, ggf. OTA
5. Nächstes Intervall **adaptiv** wählen und schlafen legen

**Adaptiv:** Solange sich das Gewicht kaum ändert (trocken), wird selten gemessen
(`dry_interval`). Überschreitet die Änderung eine Schwelle (Regen), schaltet das
Gerät für einige Zyklen auf ein feines Intervall (`wet_interval`) um — feine
Auflösung bei Regen, sparsam bei Trockenheit. Der letzte Wert überlebt den Deep
Sleep im RTC-Memory.

**Energie:** Der teuerste Posten ist WiFi. Trockene Wakes ohne Gewichtsänderung
sind daher **reine Mess-Wakes ohne WiFi**; gesendet wird nur bei einer Änderung
(Regen) oder spätestens per **Heartbeat** (`heartbeat_s`), der auch das OTA-Fenster
offen hält. Das Gewicht ist der Median mehrerer Einzelmessungen → robust gegen
Schwingen der Flasche im Wind.

## Hardware

- **MCU:** ESP32-WROOM-32 (bare module) auf einem AI-Thinker-Adapterboard
- **Wägen:** HX711-Modul (XFW-HX711) + Bar-Wägezelle (~5 kg)
- **Umwelt:** AHT20 + BMP280 (I²C-Kombimodul)
- **Versorgung:** 1× LiIon 3,7 V + Solar (geplant); Low-Iq-LDO-Konzept (zwei LDOs
  parallel: Haupt-LDO für Dauerlast, zweiter nur für die WiFi-Stromspitzen, ~1 µA
  Ruhestrom)
- HX711 und Sensor werden über GPIOs **nur zum Messen** mit Strom versorgt
  (Power-Gating gegen Ruhestrom)
- **Brownout-Detektor deaktiviert** (`RTC_CNTL_BROWN_OUT_REG`): die WiFi-Stromspitze
  zieht die Spannung am Dual-LDO kurz unter die Schwelle — das ist kein echter
  Unterspannungsfall, löste sonst aber Resets mitten im Connect aus.

### Pinbelegung

| Funktion | GPIO | Hinweis |
|---|---|---|
| Batteriespannung | IO34 | Teiler 1M/1M, ADC1 |
| HX711 DOUT | IO35 | input-only (ESP liest) |
| HX711 SCK | IO32 | Ausgang |
| HX711 Power-Gate | IO33 | versorgt HX711 + Brücke |
| Sensor Power-Gate | IO26 | versorgt AHT20+BMP280 |
| I²C SDA / SCL | IO21 / IO22 | AHT20 @0x38, BMP280 @0x77 |

## Niederschlagsberechnung

Das Gerät sendet **rohe Gramm** (Source of Truth); mm/Intensität rechnet die
Auswertung (Node-RED → InfluxDB/Grafana), damit ein Trichterwechsel kein Reflashen
erfordert:

```
mm = 10 × Gramm / Trichterfläche[cm²]
```

Eine **Siphon-Entleerung** (geplant, „Pythagoräischer Becher" am Flaschenboden)
erzeugt einen großen Gewichts-Negativsprung → serverseitig als Reset behandeln,
nicht als negativen Regen. Das bekannte Leergewicht nach der Entleerung erlaubt
außerdem eine Auto-Tara zur Drift-Kompensation der Wägezelle.

## MQTT

Topic-Prefix: `ohm/garten/regenmesser`

- **`…/state`** — Messwerte als JSON:
  `{"grams":…,"temp_c":…,"humidity":…,"pressure_hpa":…,"vbat":…,"rssi":…,"boot":…,"version":…}`
- **`…/config`** (retained) — wird beim Connect übernommen und im RTC-Memory
  gecacht, also **live tunebar ohne Reflashen**:
  `dry_interval_s`, `wet_interval_s`, `heartbeat_s`, `change_threshold_g`,
  `wet_hold_cycles`, `cal_factor`, sowie `fw_version` + `fw_url` (siehe OTA)
- **`…/cmd`** (retained senden) — Kommandos als Klartext: `tare` (leere Zelle taren)
  oder `calibrate:<gramm>` (bekannte Masse auflegen). Das Gerät führt das Kommando
  beim nächsten Connect aus, **leert das Topic danach** (retained `""`) und meldet
  das Ergebnis retained auf **`…/cmd/result`**. Kalibrieren ist zweistufig: erst
  `tare`, im nächsten Zyklus mit aufgelegter Masse `calibrate:<gramm>`.

## OTA (drahtloses Update)

HTTP-Pull-OTA, getriggert über die retained Config: setzt man dort `fw_version`
(≠ laufender Version) + `fw_url`, zieht das Gerät beim nächsten Aufwachen die
`.bin` per HTTP, flasht sie und rebootet. Kein BLE, kein MQTT-Chunking.

> **Latenz:** OTA wird nur geprüft, während WiFi an ist. Bei Trockenheit ist das
> erst beim nächsten Heartbeat (`heartbeat_s`, Default 1 h); bei Regen früher.
> Wer schneller updaten will, setzt `heartbeat_s` per Config kurzzeitig herunter.

Das Skript **`ota_deploy.sh`** automatisiert den ganzen Vorgang:

```bash
./ota_deploy.sh --bump   # VERSION +1, bauen, firmware.bin servieren,
                         # retained config pushen, Update bestätigen
```

## Kalibrierung

`CALIBRATION_MODE 1` in `src/config.h` startet eine interaktive Serial-Schleife
(115200 Baud): `t` = Tara (leer), `c` = mit bekannter Masse kalibrieren,
`p` = Cal-Faktor zeigen. Cal-Faktor und Tara-Offset werden in NVS gespeichert.
Im Normalbetrieb (`CALIBRATION_MODE 0`) läuft der Deep-Sleep-Messzyklus.

## Bauen & Flashen

- **Toolchain:** PlatformIO mit pioarduino-Platform (arduino-esp32 3.x auf
  ESP-IDF 5.5) — siehe `platformio.ini`
- **Zugangsdaten:** `secrets.h.example` nach `secrets.h` kopieren und ausfüllen
  (WLAN, statische IP, MQTT). `secrets.h` ist via `.gitignore` ausgeschlossen.

```bash
pio run                 # bauen
pio run -t upload       # flashen (FTDI)
```

**Flashen ohne Auto-Reset:** Ein FTDI Basic hat nur DTR (kein RTS), daher manuell
in den Bootloader: **IO0 halten → Reset tippen → IO0 loslassen**, dann `upload`;
nach dem Flashen einmal Reset für den App-Start. (Nach dem ersten OTA-fähigen
Flash sind weitere Updates drahtlos.)

## Status / Roadmap

**Funktioniert (verifiziert):** HX711-Messung + Kalibrierung, AHT20, BMP280,
Batteriespannung, adaptiver Deep-Sleep, WiFi (statische IP), MQTT-State,
retained-Config-Übernahme, HTTP-Pull-OTA, `ota_deploy.sh`.

**Implementiert (noch am montierten Gerät zu verifizieren):** `cmd`
tare/calibrate via MQTT · energiesparende Sendelogik (WiFi nur bei
Änderung/Heartbeat) · HX711-Median gegen Wind-Rauschen · BSSID/Channel-Caching im
RTC für schnelleren Reconnect.

**Offen:** Siphon-Auto-Tara (braucht montierte Mechanik) · Node-RED-Auswertung
(mm/Intensität, Siphon-Reset) → InfluxDB/Grafana · finale Tara mit montierter
Mechanik.

## Lizenz

MIT — siehe [LICENSE](LICENSE).
