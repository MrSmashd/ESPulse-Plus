// ============================================================
//  FAHRZEUGPROFILE  (profiles.h)
//
//  Alle fahrzeugspezifischen Abfragen des ESPulse.
//  Aufbau der Datei - jedes Fahrzeug hat einen eigenen, abgegrenzten Abschnitt:
//
//    0. Grundlagen        Strukturen (Sig, Profile) und Standard-OBD2-Umrechnungen
//    1. VW MEB            gemeinsame Abfragen und Umrechnungen (ID.3, Cupra Born)
//    2. CUPRA BORN        Profil
//    3. VW ID.3           Profil
//    4. VOLVO EX30        Umrechnungen, Abfragen und Profil
//    5. TESLA M3          Platzhalter-Profil
//    6. PROFILES          Liste (Reihenfolge = BOOT-Taste und Nummer fuer "profile=" in config.txt)
//
//  Neues Fahrzeug hinzufuegen:
//    a) Neuen Abschnitt nach dem Muster eines bestehenden anlegen (eigene Umrechnungsfunktionen
//       mit Fahrzeug-Praefix, eigene Signal-Definitionen, ein  #define PROFILE_<NAME> { ... })
//    b) Das Profil in Abschnitt 6 in die Liste PROFILES eintragen
//
//  Je Signal: { Request-Header, Antwort-ID, Befehl, erwarteter Antwort-Prefix, Umrechnung }
//    Header 3-stellig = 11-Bit-CAN, 8-stellig = 29-Bit-CAN, nullptr = Standard (7DF).
//    Umrechnung: static float fXyz(const uint8_t *d), d = Datenbytes direkt nach DID bzw. PID-Byte.
//
//  ACHTUNG: Herstellerspezifische Werte stammen aus Community-Quellen und muessen am
//  Fahrzeug verifiziert werden. Antwortet das Auto nicht, zeigt das Display "--".
// ============================================================
#pragma once
#include <stdint.h>


// ############################################################
// ##  0. GRUNDLAGEN
// ############################################################
typedef float (*ConvFn)(const uint8_t *d);

struct Sig {
  const char *hdr;     // CAN-Request-ID (z.B. "7E5"), nullptr = Standard 7DF
  const char *rx;      // erwartete Antwort-ID (z.B. "7ED"), nullptr = egal
  const char *cmd;     // OBD-Befehl, z.B. "010D"; nullptr = Signal nicht vorhanden
  const char *expect;  // erwarteter Antwort-Prefix, z.B. "410D"
  ConvFn fn;           // Umrechnung der Datenbytes
};

struct Profile {
  const char *name;
  float usableKwh;       // nutzbare Akkukapazitaet (fuer Reichweitenschaetzung)
  float kwhPer100;       // angenommener Verbrauch (kWh/100 km)
  Sig speed, soc, tOut, tBat, tBatAlt;   // tBatAlt: Ersatzabfrage, wenn tBat nicht antwortet
  const char *proto;     // ELM327-Protokollnummer: "6" = CAN 11 Bit/500k, "7" = CAN 29 Bit/500k
  bool meb;              // VW-MEB-Fahrzeug: Kommando-Varianten werden bei Bedarf automatisch durchprobiert
  Sig odo;               // Gesamtkilometer (Kilometerstand); NO_SIGNAL = nicht bekannt (dann per config.txt: odo_did ...)
};

#define NO_SIGNAL { nullptr, nullptr, nullptr, nullptr, nullptr }

// Standard-OBD2 (Mode 01), fahrzeugunabhaengig
static float fSpeed(const uint8_t *d)   { return d[0]; }                   // 010D  Geschwindigkeit km/h
static float fAmbient(const uint8_t *d) { return (float)d[0] - 40.0f; }    // 0146  Aussentemperatur


// ############################################################
// ##  1. VW MEB  (gemeinsame Basis fuer ID.3 und Cupra Born)
// ##  Quelle: evDash CarVWID3.cpp
// ##  Batteriesteuergeraet 17FC007B (Antwort 17FE007B), CAN 29 Bit, Protokoll 7
// ##  Klimasteuergeraet 746 (Antwort 7B0) liegt auf 11-Bit-CAN: der Sketch schaltet dafuer kurz um
// ############################################################
static float fMebSpeed(const uint8_t *d)      { return d[0]; }                                  // 22F40D
static float fMebSocHmi(const uint8_t *d) {                                                     // 22028C: Anzeige-SOC wie im Kombiinstrument
  float v = d[0] * 0.4425f - 6.1947f;
  return v < 0 ? 0 : (v > 100 ? 100 : v);
}
static float fMebOutTemp(const uint8_t *d)    { return d[0] / 2.0f - 50.0f; }                   // 222609 (Klima 746): Aussentemperatur
static float fMebBatTempMax(const uint8_t *d) { return ((d[0] << 8) | d[1]) / 64.0f; }          // 221E0E: hoechste Zelltemperatur
static float fMebBatTemp(const uint8_t *d)    { return d[0] / 2.0f - 40.0f; }                   // 222A0B: Akkutemperatur (Ersatz)

#define MEB_SIGNALS \
  { "17FC007B", "17FE007B", "22F40D", "62F40D", fMebSpeed },        /* Geschwindigkeit km/h */ \
  { "17FC007B", "17FE007B", "22028C", "62028C", fMebSocHmi },       /* SOC (Anzeigewert) */ \
  { "746",      "7B0",      "222609", "622609", fMebOutTemp },      /* Aussentemperatur (11-Bit, Protokollwechsel) */ \
  { "17FC007B", "17FE007B", "221E0E", "621E0E", fMebBatTempMax },   /* Akkutemperatur: hoechste Zelltemperatur (Hauptabfrage) */ \
  { "17FC007B", "17FE007B", "222A0B", "622A0B", fMebBatTemp }       /* Ersatz: Akkutemperatur-DID von evDash */


// ############################################################
// ##  2. CUPRA BORN
// ##  Akku 58 kWh (fuer 77 kWh: battery_kwh=77 in der config.txt)
// ############################################################
#define PROFILE_CUPRA_BORN \
  { "CUPRA BORN", 58.0f, 16.5f, MEB_SIGNALS, "7", true, NO_SIGNAL }   /* Kilometerstand: DID unbekannt -> odo_did in der config.txt */


// ############################################################
// ##  3. VW ID.3
// ############################################################
#define PROFILE_VW_ID3 \
  { "VW ID.3", 58.0f, 16.0f, MEB_SIGNALS, "7", true, NO_SIGNAL }


// ############################################################
// ##  4. VOLVO EX30  (Geely SEA-Plattform)
// ##  Quelle: ifmeidan/ex-30-driver-display, docs/pid_map.md (am Fahrzeug bestaetigt)
// ##  SOC: VCFRONT 1DD01601 (Antwort 1EC02E80); Akkutemperatur: BECM 1DD01635 (Antwort 1EC6AE80)
// ##  CAN 29 Bit, Protokoll 7. Geschwindigkeit und Aussentemperatur sind dort ueber OBD2
// ##  NICHT dokumentiert: hier als Standard-PIDs auf dem 11-Bit-Gateway versucht (VERIFY).
// ##  Akku: 64 kWh nutzbar (Extended Range), Single Motor ca. 49 kWh (battery_kwh=49)
// ############################################################
static float fVolvoSoc(const uint8_t *d)         { return d[0]; }                                              // 22D901: SOC in %
static float fVolvoBatTemp(const uint8_t *d)     { return (float)((d[0] << 8) | d[1]) / 100.0f - 50.0f; }      // 22491B: mittlere Akkutemperatur
static float fVolvoOdo(const uint8_t *d)         { return (float)(((uint32_t)d[0] << 16) | (d[1] << 8) | d[2]); }                // 22DD01 (BECM): Kilometerstand, 3 Byte
static float fVolvoBatTempMax(const uint8_t *d)  { return (float)((d[1] << 8) | d[2]) / 100.0f - 50.0f; }      // 224945: Byte 0 = Sensornummer, dann heisseste Zelle

#define PROFILE_VOLVO_EX30 \
  { "VOLVO EX30", 64.0f, 17.0f, \
    { nullptr,    nullptr,    "010D",   "410D",   fSpeed },              /* VERIFY: Standard-PID auf dem 11-Bit-Gateway (7DF) */ \
    { "1DD01601", "1EC02E80", "22D901", "62D901", fVolvoSoc },           /* SOC in %, VCFRONT */ \
    { nullptr,    nullptr,    "0146",   "4146",   fAmbient },            /* VERIFY: Standard-PID, nicht dokumentiert */ \
    { "1DD01635", "1EC6AE80", "22491B", "62491B", fVolvoBatTemp },       /* mittlere Akkutemperatur, BECM */ \
    { "1DD01635", "1EC6AE80", "224945", "624945", fVolvoBatTempMax },    /* Ersatz: heisseste Zelle, BECM */ \
    "7", false, \
    { "1DD01635", "1EC6AE80", "22DD01", "62DD01", fVolvoOdo } }   /* Kilometerstand (bestaetigt: passt zur Anzeige im Auto) */


// ############################################################
// ##  5. TESLA M3  (Platzhalter)
// ##  Tesla liefert ueber OBD2 keine EV-Daten. Noetig waere ein anderer Weg
// ##  (CAN-Mitlesen am Diagnosestecker, z.B. ID 0x292 = SOC).
// ############################################################
#define PROFILE_TESLA_M3 \
  { "TESLA M3", 57.5f, 14.5f, NO_SIGNAL, NO_SIGNAL, NO_SIGNAL, NO_SIGNAL, NO_SIGNAL, "6", false, NO_SIGNAL }


// ############################################################
// ##  6. PROFILES  -  Liste aller Profile
// ##  Reihenfolge = Reihenfolge der BOOT-Taste und Nummer fuer "profile=" in der config.txt
// ############################################################
const Profile PROFILES[] = {
  PROFILE_CUPRA_BORN,     // 1
  PROFILE_VW_ID3,         // 2
  PROFILE_VOLVO_EX30,     // 3
  PROFILE_TESLA_M3,       // 4
};
const int PROFILE_COUNT = sizeof(PROFILES) / sizeof(PROFILES[0]);
