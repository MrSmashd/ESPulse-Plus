# ESPulse-Plus

Tacho-Ersatz für E-Autos auf dem **Waveshare ESP32-S3-Touch-LCD-3.49** (AXS15231B, 640×172, QSPI).
Die Fahrzeugdaten kommen über einen **BLE-OBD2-Adapter** (ELM327-Protokoll, z. B. Veepeak OBDCheck BLE).

Unterstützte Fahrzeugprofile: Cupra Born, VW ID.3, Volvo EX30, Tesla Model 3 (Platzhalter).

## Projektaufbau

```
ESPulse-Plus/
├── platformio.ini          PlatformIO-Konfiguration (Board, Bibliotheken)
├── OBD_Dashboard/          Sketch-Ordner (auch direkt in der Arduino IDE öffnbar)
│   ├── OBD_Dashboard.ino   Hauptprogramm
│   ├── config.h            Einstellungen (WLAN, AP, OTA, Adapter, Fahrzeug)
│   ├── profiles.h          Fahrzeugprofile (CAN-Header, DIDs, Umrechnungen)
│   ├── lang.h              Sprachauswahl
│   ├── lang_de.h / lang_en.h  Anzeigetexte
│   └── web_pages.h         Weboberfläche (Status, Konsole, Konfiguration)
└── docs/
    └── config.example.txt  Beispiel für die Laufzeit-Konfiguration (Import über /config)
```

## Bauen mit PlatformIO

```bash
pio run                 # kompilieren
pio run -t upload       # flashen (USB)
pio device monitor      # serielle Konsole, 115200 Baud
```

Verwendet wird die Community-Plattform **pioarduino** (Arduino-Core 4.0.0), weil der Sketch Core ≥ 3 voraussetzt.
Bibliotheken (automatisch installiert):

- GFX Library for Arduino (moononournation) v1.7.0
- NimBLE-Arduino (h2zero) 2.6.0 – **2.x erforderlich**, 3.x hat eine geänderte Client-API

## Bauen mit der Arduino IDE

`OBD_Dashboard/OBD_Dashboard.ino` öffnen, Bibliotheken wie oben über den Library Manager installieren.

Board-Einstellungen: **ESP32S3 Dev Module** · PSRAM: **OPI PSRAM** · Flash: **16MB** · USB CDC On Boot: **Enabled**
· Partition Scheme: ein 16MB-Schema mit zwei App-Partitionen (nötig für OTA-Updates).

## Konfiguration

Alle festen Einstellungen stehen in `OBD_Dashboard/config.h`. Einzelne Werte lassen sich zur Laufzeit
über die serielle Konsole (`schluessel=wert`) oder die Weboberfläche (`/config`) überschreiben;
`docs/config.example.txt` zeigt alle Schlüssel.

> **Hinweis:** Wer WLAN- oder OTA-Passwörter in `config.h` einträgt, sollte die Datei nicht in ein
> öffentliches Repository pushen – oder die Werte nur zur Laufzeit über `/config` setzen.

## Bedienung (Kurzfassung)

- **BOOT-Taste:** Fahrzeugprofil wechseln (beim Start: Splash überspringen)
- **Waagerecht wischen:** Seiten Tacho · Verbrauch · Fahrt · Verlauf
- **Senkrecht wischen auf dem Tacho:** Darstellung wechseln
- **Doppel-Tipp auf das Statussymbol:** Verbindungsdetails
- **Glühlampen-Symbol:** Helligkeit

© 2026 Björn Hage
