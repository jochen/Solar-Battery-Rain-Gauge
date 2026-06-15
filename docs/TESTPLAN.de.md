# Testplan — nach der Außenmontage

Checkliste zum Verifizieren der Firmware **v0.4** am fertig montierten Gerät
(Median, Low-Power-Sendelogik, `cmd` tare/calibrate, BSSID-Cache).

> Eckdaten: Broker `192.168.7.76`, Dev-Rechner `192.168.7.208`,
> Topic-Prefix `ohm/garten/regenmesser`.

## 0. v0.4 aufs Gerät bringen

Zwei Wege:

- **Kabel** (beim Zusammenbau eh dran): `pio run -t upload`
  (IO0 halten → Reset tippen → IO0 loslassen), danach einmal Reset.
  Saubere Frischinstallation.
- **OTA** (kein Kabel): Gerät läuft noch mit 0.3 (alte Logik → connectet jeden
  Wake). `./ota_deploy.sh` (**ohne** `--bump`, serviert die aktuelle 0.4).
  Da 0.3 mit Default `dry_interval=600 s` schläft, das `TIMEOUT` aber 300 s ist:
  einmal **Reset** tippen, dann zieht es sofort 0.4.

Mithören in einem Terminal:

```bash
mosquitto_sub -h 192.168.7.76 -t 'ohm/garten/regenmesser/#' -v
```

## 1. Sendelogik (A) — der Kern

Zum schnellen Beobachten Intervalle kurzsetzen:

```bash
mosquitto_pub -h 192.168.7.76 -r -t ohm/garten/regenmesser/config \
  -m '{"dry_interval_s":30,"heartbeat_s":120}'
```

Erwartung:

- bei Ruhe (kein Gewichtswechsel) **keine** `state`-Messages, nur alle ~120 s
  ein Heartbeat-`state`;
- dann **Gewicht auf die Flasche** (> `change_threshold_g`, Default 3 g):
  nächster Wake sendet sofort und geht in den wet-Modus (`wet_interval`).

→ bestätigt „WiFi nur bei Änderung/Heartbeat".

## 2. Median (B)

Mit Kabel: im Serial-Log ist `grams` ruhiger. Ohne Kabel: indirekt sichtbar,
weil der wet-Trigger bei Wind nicht mehr fälschlich auslöst (keine
Fehl-Sends bei bewegter Flasche).

## 3. cmd tare/calibrate (C)

Wichtig: `cmd` wird **nur bei einem Connect** abgearbeitet — also `heartbeat_s`
kurz lassen (Schritt 1) oder Connect per Gewichtsänderung/Reset erzwingen.
`cmd` **retained** senden, da das Gerät schläft.

```bash
# leeres montiertes System taren:
mosquitto_pub -h 192.168.7.76 -r -t ohm/garten/regenmesser/cmd -m 'tare'
# -> Ergebnis erscheint auf .../cmd/result, .../cmd wird danach geleert (retained "")

# dann bekannte Masse auflegen (löst auch gleich einen Connect aus):
mosquitto_pub -h 192.168.7.76 -r -t ohm/garten/regenmesser/cmd -m 'calibrate:500'
# -> "calibrate ok @500.0g, cal=..."
```

Reihenfolge merken: erst `tare` abwarten (Topic geleert), dann Masse drauf,
dann `calibrate:<gramm>`.

## 4. BSSID-Cache (D)

Nur mit Serial sichtbar: `connect=…ms` ist ab dem 2. Wake kürzer; bei AP-Wechsel
erscheint „BSSID-Cache fehlgeschlagen → voller Scan" (Fallback greift).
Unkritisch, wenn man's nicht sieht.

## 5. Abschluss

Test-Intervalle wieder auf Produktion zurücksetzen:

```bash
mosquitto_pub -h 192.168.7.76 -r -t ohm/garten/regenmesser/config \
  -m '{"dry_interval_s":600,"wet_interval_s":60,"heartbeat_s":3600}'
```

Und die **finale Tara** am fertig montierten, leeren System per `cmd tare`
(siehe Schritt 3).
