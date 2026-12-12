// ============================================================================
//  ESPulse - KONFIGURATION (Header-Datei, wird beim Kompilieren eingebunden)
//
//  Hier stehen alle Einstellungen, die du an deine Umgebung anpassen musst.
//  Nach jeder Aenderung neu kompilieren und hochladen. Die Werte sind fest im
//  Programm und gehen bei keinem Neustart verloren.
//
//  Optional koennen einzelne Werte zur Laufzeit ueberschrieben werden (Konsole:
//  "schluessel=wert", oder Weboberflaeche /config). Diese Werte haben Vorrang
//  vor dieser Datei; sie loescht der Konsolenbefehl "x" bzw. die Web-Funktion
//  "Auf config.h zuruecksetzen".
// ============================================================================
#pragma once

// --- Fahrzeug und Sprache ---------------------------------------------------
#define PROFILE_DEFAULT      "CUPRA BORN"   // Fahrzeugprofil beim Start: Name oder Nummer (1 CUPRA BORN, 2 VW ID.3, 3 VOLVO EX30, 4 TESLA M3)
#define LANGUAGE_DEFAULT     "de"           // Anzeigesprache: de oder en (weitere: siehe lang.h)
#define BATTERY_KWH          0              // nutzbare Akkukapazitaet in kWh (0 = Wert aus dem Fahrzeugprofil), z.B. 58 oder 77
#define CONSUMPTION_KWH100   0              // Ersatz-Durchschnittsverbrauch in kWh/100 km (0 = Wert aus dem Fahrzeugprofil)

// --- WLAN (nur 2,4 GHz). Dient dem Zeitabgleich; Netz 2 wird nur genutzt, wenn Netz 1 nicht erreicht wird ---
#define WIFI_SSID            ""             // Name deines Hotspots/WLANs, z.B. "MeinHotspot" (leer = kein WLAN-Client)
#define WIFI_PASS            ""             // Passwort, z.B. "MeinPasswort"
#define WIFI_SSID2           ""
#define WIFI_PASS2           ""
#define WIFI_KEEP            1              // 1 = WLAN-Verbindung dauerhaft halten (Weboberflaeche im WLAN erreichbar), 0 = nur kurz fuer den Zeitabgleich (NTP) verbinden
#define NTP_SERVER           "ptbtime1.ptb.de"   // Zeitserver (leer = kein Zeitabgleich)
#define TIMEZONE             "CET-1CEST,M3.5.0,M10.5.0/3"   // POSIX-Zeitzone, Standard: Mitteleuropa mit Sommerzeit

// --- Eigener Access Point zusaetzlich zur Client-Verbindung (AP+STA) ---
#define AP_ENABLE            0              // 1 = eigenen AP dauerhaft betreiben (sonst nur als Notfall, siehe AP_FALLBACK_TRIES)
#define AP_FALLBACK_TRIES    3              // Notfall-AP nach so vielen erfolglosen Verbindungsrunden (0 = nur, wenn kein WLAN eingetragen ist). Ohne WLAN-Daten startet der AP immer sofort.
#define AP_SSID              "ESPulse"
#define AP_PASS              "espulse1234"  // leer = offen, sonst 8 bis 63 Zeichen
#define AP_CHANNEL           1              // 1..13 (waehrend die Client-Verbindung steht, gilt deren Kanal)

// --- Firmware-Update per WLAN (OTA), Benutzer "admin" ---
#define OTA_ENABLE           0              // 1 = Update-Seite http://192.168.4.1/update freischalten
#define OTA_PASS             ""             // mindestens 4 Zeichen, sonst bleibt OTA gesperrt

// --- OBD2-Adapter (Bluetooth LE) ---
#define OBD_NAME_FILTER      "VEEPEAK,OBD,ELM327,VLINK"   // kommagetrennte Namensteile, der erste Treffer hat Vorrang
#define OBD_MAC_ADDRESS      ""             // optional: feste MAC (klein, mit Doppelpunkten), z.B. "aa:bb:cc:dd:ee:ff"

// --- Start-Demo ---
#define DEMO_DURATION_MS     4500           // Demo-Animation nach dem Start in ms (0 = keine Demo)
#define DEMO_MAX_KMH         220            // Tempo am Demo-Hoechstpunkt

// --- Live-Werte direkt aus dem Fahrzeug (UDS-DID). Leer = nicht nutzen / Ersatzberechnung.
//     Rohwert (LEN Byte, Hochbyte zuerst) * SCALE + OFFSET -> kWh bzw. kWh/100 km bzw. km.
//     Werte hier sind nur Muster und NICHT verifiziert. HDR = Sendeadresse, RX = Antwortadresse des Steuergeraets.
#define ENERGY_DID           ""             // Restenergie in kWh, z.B. "22XXXX"
#define ENERGY_HDR           "17FC007B"
#define ENERGY_RX            "17FE007B"
#define ENERGY_SCALE         1.0f
#define ENERGY_OFFSET        0.0f
#define ENERGY_LEN           2
#define ENERGY_SIGNED        0

#define CONS_DID             ""             // Durchschnittsverbrauch in kWh/100 km
#define CONS_HDR             "17FC007B"
#define CONS_RX              "17FE007B"
#define CONS_SCALE           1.0f
#define CONS_OFFSET          0.0f
#define CONS_LEN             2
#define CONS_SIGNED          0

#define ODO_DID              ""             // Kilometerstand (nur wirksam, wenn das Fahrzeugprofil keinen eigenen hat)
#define ODO_HDR              "17FC007B"
#define ODO_RX               "17FE007B"
#define ODO_SCALE            1.0f
#define ODO_OFFSET           0.0f
#define ODO_LEN              3
#define ODO_SIGNED           0
