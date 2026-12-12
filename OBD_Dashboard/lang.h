// ============================================================
//  SPRACHEN  -  alle Anzeigetexte des ESPulse
//
//  Neue Sprache hinzufuegen:
//   1. lang_en.h kopieren, z.B. nach lang_fr.h, Texte uebersetzen
//      (Variablenname aendern: TXT_EN -> TXT_FR)
//   2. unten  #include "lang_fr.h"  ergaenzen und in LANGS eintragen
//   3. In config.txt:  language=fr   (oder LANGUAGE_DEFAULT im Sketch aendern)
//
//  Regeln fuer die Texte:
//   - Der Zeichensatz der Anzeige kennt nur ASCII, "ß" und "°".
//     Umlaute/Akzente ausschreiben (ae, oe, ue ...).
//   - Wochentage: genau 2 Zeichen (Reihenfolge Sonntag ... Samstag).
//   - Texte mit %-Platzhaltern: Platzhalter und Reihenfolge unveraendert lassen.
//   - Die Reihenfolge der Felder in struct Texts darf nicht geaendert werden.
//  Die Textausgaben der seriellen Konsole (Debug) bleiben deutsch.
// ============================================================
#pragma once
#include <string.h>
#include <strings.h>

struct Texts {
  const char *code;            // Sprachkuerzel fuer config.txt (language=...)
  // Hauptanzeige
  const char *kmh;             // Einheit Geschwindigkeit
  const char *battery;         // Titel Batteriekarte
  const char *range;           // Titel Reichweitekarte
  const char *kmUnit;          // Einheit Reichweite
  const char *tempOut;         // Titel Aussentemperatur
  const char *tempBat;         // Titel Akkutemperatur
  const char *weekday[7];      // Sonntag ... Samstag, je 2 Zeichen
  const char *state[5];        // Status: Suche, Verbinde, Init, Live, Demo
  const char *styleName[6];    // Namen der Tacho-Ansichten (kurz eingeblendet beim Wischen)
  const char *pageName[4];     // Seiten (waagerecht wischen): Tacho, Verbrauch, Fahrt, Verlauf
  const char *pgAvg;           // Seite Verbrauch / Fahrt / Verlauf: Beschriftungen (ASCII)
  const char *pgNow;
  const char *pgEnergy;
  const char *pgBelow;
  const char *pgAbove;
  const char *pgDist;
  const char *pgTime;
  const char *pgSpeed;
  const char *pgSpeedUnit;
  const char *pgCons;
  const char *pgSoc;
  const char *pgNowWord;
  const char *pgCollect;
  const char *otaTitle;        // Firmware-Update (OTA): Titel, Erfolg, Fehler
  const char *otaDone;
  const char *otaFail;
  // Start-Animation
  const char *splashTitle;     // Titel (Buchstabe fuer Buchstabe)
  const char *versionWord;     // "VERSION" vor der Versionsnummer
  const char *profileLabel;    // Titel der Profil-Einblendung beim Umschalten (BOOT-Taste)
  // Statusfenster (Doppel-Tipp)
  const char *stTitle;         // Fenstertitel
  const char *stSignal;        // %d = dBm
  const char *stNotConnected;
  const char *stElm;           // %s = ELM-Version, %s = Bordspannung
  const char *stCan;           // %s = 29/11, %d = Variante
  const char *stRequests;      // %lu = erfolgreiche Anfragen, %d = Prozent
  const char *stSince;         // %02lu:%02lu = Verbindungsdauer, %lu = Versuch
  const char *stAttempt;       // %lu = Versuch
  const char *stWifiOn;        // %s = WLAN-Name, Adapter/Zeitabgleich gerade verbunden
  const char *stWifiOff;       // %s = zuletzt genutztes WLAN, derzeit nicht verbunden
  const char *stWifiNone;      // noch kein WLAN verbunden
  const char *stSpeed, *stSoc, *stOutside, *stBattTemp, *stEnergy, *stCons;
  const char *stOk, *stFail;
  const char *stFooter;        // %s = Quelle, %.0f kWh, %.1f kWh/100km, %.40s = letzter Fehler
  const char *stRangeVehicle;  // Reichweite aus Fahrzeugwerten (mit Ersatz)
  const char *stRangeCalc;     // Reichweite berechnet
  // Kurze Fehlertexte (letzter Fehler im Statusfenster)
  const char *errTimeout, *errNoData, *errCan, *errUnknownCmd, *errNegative, *errUnexpected;
};

#include "lang_de.h"
#include "lang_en.h"

static const Texts *const LANGS[] = { &TXT_DE, &TXT_EN };
static const int LANG_COUNT = sizeof(LANGS) / sizeof(LANGS[0]);

#ifndef LANGUAGE_DEFAULT
#define LANGUAGE_DEFAULT "de"
#endif

static const Texts *L = &TXT_DE;     // aktive Sprache

// Sprache per Kuerzel waehlen; false, wenn unbekannt (dann bleibt die bisherige Sprache)
static bool setLanguage(const char *code) {
  for (int i = 0; i < LANG_COUNT; i++)
    if (strcasecmp(LANGS[i]->code, code) == 0) { L = LANGS[i]; return true; }
  return false;
}
