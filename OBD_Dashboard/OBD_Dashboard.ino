/*
 * ESPulse - Tacho-Ersatz für E-Autos
 * Hardware : Waveshare ESP32-S3-Touch-LCD-3.49 (AXS15231B, 172x640, QSPI)
 * Adapter  : BLE-OBD2-Adapter (ELM327-Protokoll), Verbindung per Bluetooth LE
 *
 * Bibliotheken (Library Manager):
 *   - "GFX Library for Arduino" (moononournation)
 *   - "NimBLE-Arduino" ab Version 2.x (h2zero)
 *
 * Board-Einstellungen:
 *   Board: ESP32S3 Dev Module | PSRAM: OPI PSRAM | Flash: 16MB
 *   USB CDC On Boot: Enabled
 *
 * Bedienung: BOOT-Taste (GPIO0) wechselt das Fahrzeugprofil.
 *
 * Beim Einschalten läuft eine Start-Animation mit Copyright (SPLASH_DURATION_MS),
 * dann einmalig eine kurze Demo (DEMO_DURATION_MS), danach die echten OBD-Daten.
 */

#include "config.h"        // Konfiguration (WLAN, AP, OTA, Adapter, ...) - hier anpassen
#include "lang.h"          // alle Anzeigetexte (lang_de.h, lang_en.h, ...)
#include <Arduino_GFX_Library.h>
#include <NimBLEDevice.h>
#include <math.h>
#include <stdarg.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <Wire.h>
#include <Preferences.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <esp_partition.h>
#include <time.h>

#include "profiles.h"      // Fahrzeugprofile (Header, DIDs, Umrechnungen): muss vor allen Funktionen stehen (Arduino erzeugt Prototypen am Dateianfang)
struct DemoVals { float speed, soc, tOut, tBat; };   // muss vor allen Funktionen stehen (Arduino-Prototypen)

// ============================================================
//  KONSOLE (seriell UND im Web)
//  Alle Ausgaben laufen ueber "ConsoleSerial": sie gehen an den USB-Monitor und in einen Ringpuffer fuer die Web-Konsole.
//  Eingaben aus dem Web werden wie Tastatureingaben des Serial Monitors behandelt (gleiche Befehle, gleicher Einfuegemodus).
//  Ab hier steht "Serial" im Code fuer diese Klasse (Makro am Ende des Blocks).
// ============================================================
class ConsoleIO : public Print {
 public:
  static const size_t OUT_SZ = 8192, IN_SZ = 8192;
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t *buf, size_t n) override {
    Serial.write(buf, n);                        // echter USB-Monitor (mit Sendetimeout 0 blockiert das nicht)
    ring(buf, n);
    return n;
  }
  void begin(unsigned long baud) { Serial.begin(baud); }
  void flush() { Serial.flush(); }
  size_t setRxBufferSize(size_t n) { return Serial.setRxBufferSize(n); }
#if ARDUINO_USB_CDC_ON_BOOT
  size_t setTxBufferSize(size_t n) { return Serial.setTxBufferSize(n); }
  void setTxTimeoutMs(uint32_t t) { Serial.setTxTimeoutMs(t); }
#endif
  operator bool() const { return (bool)Serial; }
  int available() {
    int a = Serial.available();
    portENTER_CRITICAL(&mux); a += (int)inCnt; portEXIT_CRITICAL(&mux);
    return a;
  }
  int read() {
    if (Serial.available()) return Serial.read();
    int r = -1;
    portENTER_CRITICAL(&mux);
    if (inCnt) { r = inBuf[inTail]; inTail = (inTail + 1) % IN_SZ; inCnt--; }
    portEXIT_CRITICAL(&mux);
    return r;
  }
  // Web -> Konsole: Text als Eingabe einreihen (false = Puffer voll)
  bool pushInput(const String &t) {
    size_t n = t.length() + 1;
    bool ok = false;
    portENTER_CRITICAL(&mux);
    if (IN_SZ - inCnt >= n) {
      for (size_t i = 0; i < t.length(); i++) { inBuf[(inTail + inCnt) % IN_SZ] = (uint8_t)t[i]; inCnt++; }
      inBuf[(inTail + inCnt) % IN_SZ] = '\n'; inCnt++;
      ok = true;
    }
    portEXIT_CRITICAL(&mux);
    return ok;
  }
  // Ausgabe ab Position "from" holen (Position zaehlt Bytes seit dem Start); liefert Bytes, next = neue Position
  size_t readOut(uint32_t from, uint8_t *dst, size_t maxn, uint32_t &next) {
    portENTER_CRITICAL(&mux);
    uint32_t total = outTotal, oldest = total > OUT_SZ ? total - OUT_SZ : 0;
    if (from > total || from < oldest) from = oldest;
    size_t n = total - from; if (n > maxn) n = maxn;
    for (size_t i = 0; i < n; i++) dst[i] = outBuf[(from + i) % OUT_SZ];
    next = from + (uint32_t)n;
    portEXIT_CRITICAL(&mux);
    return n;
  }
  void echo(const String &t) {                   // eingegebene Zeile in der Web-Ausgabe zeigen
    String e = String("> ") + t + "\n";
    ring((const uint8_t *)e.c_str(), e.length());
  }
 private:
  void ring(const uint8_t *b, size_t n) {
    while (n) {
      size_t k = n > 128 ? 128 : n;
      portENTER_CRITICAL(&mux);
      for (size_t i = 0; i < k; i++) outBuf[(outTotal + i) % OUT_SZ] = b[i];
      outTotal += (uint32_t)k;
      portEXIT_CRITICAL(&mux);
      b += k; n -= k;
    }
  }
  uint8_t outBuf[OUT_SZ], inBuf[IN_SZ];
  uint32_t outTotal = 0;                       // nur innerhalb der kritischen Abschnitte (mux) benutzt, daher kein volatile noetig
  size_t inTail = 0, inCnt = 0;
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
};
static ConsoleIO ConsoleSerial;
#ifdef Serial
#undef Serial                    // der Arduino-Kern definiert Serial je nach USB-Einstellung selbst als Makro
#endif
#define Serial ConsoleSerial

// ============================================================
//  KONFIGURATION
// ============================================================
static char FW_VERSION[12] = "00.00.0";   // Programmversion JJ.WW.TT (Jahr, ISO-Kalenderwoche, Wochentag 01=Mo..07=So) - wird beim Start aus dem Kompilierdatum berechnet
#define SPLASH_DURATION_MS 3600     // Start-Animation mit Copyright (ms), 0 = aus. BOOT-Taste überspringt sie
#define COPYRIGHT_POST   "2026 by Björn Hage"   // Copyright-Zeile unter dem Strich: Copyright-Zeichen + dieser Text (Umlaute ä ö ü Ä Ö Ü möglich)
// (DEMO_DURATION_MS, OBD_NAME_FILTER, OBD_MAC_ADDRESS und alle WLAN-/AP-/OTA-Einstellungen stehen in config.h)
#define MAX_SPEED_KMH    220.0f     // Skalenende des Tacho-Rings

// Querformat 640x172. Steht das Bild auf dem Kopf (180° gedreht): FLIP_180 auf 1 setzen.
#define FLIP_180         0

// --- Board-Version: 2 = V2 (Standard; ab 08.06.2026 ausgeliefert, Platine "Rev1.1" / Gehaeuse "V2"):
//     Backlight GPIO42 (invertiert, 50 kHz PWM) + Freigabe am Expander, Panel-Reset und Systemspannung am Expander.
//     1 = V1 (Backlight GPIO8, Panel-Reset GPIO21). Der V2-Pfad ist noch NICHT am Geraet getestet.
#define BOARD_VERSION    2

// --- Touch / Helligkeit ---
#define TOUCH_INVERT     0          // 1, wenn die waagerechte Touch-Richtung vertauscht ist (links<->rechts)
#define TOUCH_AXIS       0          // waagerechte Touch-Achse: 0 = automatisch erkennen, 1 = Touch-X, 2 = Touch-Y

// --- Doppel-Tipp auf den Status: zeigt die Adapter-Verbindung gross an (schliesst per Tipp auf das Display) ---
// --- Senkrechtes Wischen auf der Geschwindigkeit: wechselt die Darstellung (hoch = naechste, runter = vorherige; 5 Ansichten) ---
#define SPEED_TAP_X0     236        // waagerechter Bereich (Pixel) um den Tacho
#define SPEED_TAP_X1     404
#define SPEED_STYLE_COUNT 6         // 0 = Farbverlauf, 1 = einfarbig blau, 2 = duenne Segmente, 3 = ohne Ring, 4 = ohne Ring, ohne Akku-/Temperaturkarten, 5 = Weiss-Matrix (Punktmatrix)
#define STATUS_SYM_X     22         // Statussymbol (nur Punkt, ohne Schrift): Mittelpunkt links unten
#define STATUS_SYM_Y     161
#define STATUS_TAP_X0    0          // waagerechter Bereich des Doppel-Tipps (Pixel): um das Statussymbol herum
#define STATUS_TAP_X1    70
#define TAP_MIRROR_Y     1          // 1 = senkrechte Wischrichtung auf dem Tacho umkehren (hoch <-> runter), falls sie vertauscht ist
#define SPEED_SWIPE_PX   30         // Mindestweg (Pixel) des senkrechten Wischens auf dem Tacho
#define TAP_MIRROR_X     1          // 1 = waagerechte Position der Doppel-Tipps spiegeln (Statuspille links unten, falls sie sonst rechts reagiert)
#define STATUS_TAP_Y0    120
#define TOUCH_INVERT_Y   0          // 1, wenn "unten" beim Doppel-Tipp vertauscht ist
// --- Helligkeit: Gluehlampen-Symbol unten rechts; Tippen oeffnet einen Dialog mit Schieberegler (schliesst 2 s nach dem Loslassen) ---
#define BULB_X           618        // Mittelpunkt des Symbols
#define BULB_Y           161
#define BULB_TAP_X0      590        // waagerechter Tipp-Bereich (Pixel, wie beim Status-Doppel-Tipp inkl. TAP_MIRROR_X)
#define BULB_TAP_X1      639
#define BULB_TAP_Y0      110        // nur im unteren Displaybereich (nur mit Touch-Kalibrierung, sonst ist die senkrechte Richtung unbekannt)
#define DIM_CLOSE_MS     2000       // Dialog schliesst so lange nach dem Loslassen
#define DIM_BOX_X        90         // Dialog (modal): Position und Groesse
#define DIM_BOX_Y        36
#define DIM_BOX_W        460
#define DIM_BOX_H        100
#define DIM_SL_X0        170        // Schieberegler: Anfang/Ende der Bahn (Pixel) und Hoehe
#define DIM_SL_X1        440
#define DIM_SL_Y         86
#define DIM_HIT_TOL      16         // Toleranz (Pixel) rund um den Regler: nur dort greift eine Beruehrung (Hoehe nur mit Touch-Kalibrierung)
#define BRIGHT_STEP_PCT  5          // Helligkeit springt in diesen Schritten (Raster 5, 10, ... 100 %)
#define PAGE_COUNT       4          // Seiten (waagerecht wischen): 0 Tacho, 1 Verbrauch, 2 Fahrt, 3 Verlauf
#define PAGE_SWIPE_PX    70         // Mindestweg (Pixel) des waagerechten Wischens
#define HIST_STEP_MS     30000      // Verlauf: ein Messpunkt alle 30 s, 60 Punkte = 30 min
#define FROST_WARN_C     4.0f       // Frostwarnung (Eiskristall) bei Aussentemperatur <= diesem Wert in Grad C
#define BL_MIN_PCT       5          // niedrigste einstellbare Helligkeit in % (nie 0)
#define BL_MIN_DUTY      105        // kleinster PWM-Wert (0..255) = linkes Ende des Reglers. Darunter schaltet das V2-Backlight ab (gemessen: unter 55 % der alten Kennlinie = Wert ~105). Niedriger testen: z.B. 90, 80 ...

// --- Akku-Messung (Waveshare: ADC1 Kanal 3 = GPIO4, Spannungsteiler VBAT/3) ---
#define BAT_ADC_PIN      4
#define BAT_DIVIDER      3.0f
#define BAT_MIN_VALID_V  2.5f       // darunter: kein Akku erkannt (durchgestrichenes Symbol)
#define BAT_MAX_VALID_V  4.6f

// --- WLAN / Uhrzeit (NTP) ---
// WLAN-, AP-, OTA- und NTP-Einstellungen stehen in config.h (Header-Datei).

// Laufzeitwerte: starten mit den Werten aus config.h und werden von der gespeicherten Konsolen-/Web-Konfiguration (NVS) ueberschrieben
static bool cfgOtaOn = OTA_ENABLE != 0;                                 // ota_enable: Firmware-Update per Browser/curl (nur mit ota_pass)
static String cfgOtaPass = OTA_PASS;                                     // ota_pass: Passwort (Benutzername admin), mindestens 4 Zeichen
#ifndef WIFI_KEEP
#define WIFI_KEEP 1                  // 1 = WLAN-Verbindung dauerhaft halten, 0 = nur zum Zeitabgleich (NTP) verbinden
#endif
static bool cfgWifiKeep = WIFI_KEEP != 0;                                 // wifi_keep
#ifndef AP_FALLBACK_TRIES
#define AP_FALLBACK_TRIES 3          // Notfall-AP nach so vielen erfolglosen Verbindungsrunden (0 = nur ohne WLAN-Daten)
#endif
static uint8_t cfgApTries = AP_FALLBACK_TRIES;                           // ap_fallback_tries
static bool cfgApOn = AP_ENABLE != 0;                                  // ap_enable: eigenen Access Point betreiben (AP+STA)
static String cfgApSsid = AP_SSID, cfgApPass = AP_PASS;         // ap_ssid / ap_pass (leer = offenes Netz, sonst 8..63 Zeichen)
static int cfgApChannel = AP_CHANNEL;                                  // ap_channel 1..13 (waehrend die STA verbunden ist, gilt deren Kanal)
static String cfgSsid = WIFI_SSID, cfgPass = WIFI_PASS, cfgSsid2 = WIFI_SSID2, cfgPass2 = WIFI_PASS2;   // aus config.h (leer = WLAN/Uhrzeit per NTP aus)
static String cfgNtp = NTP_SERVER, cfgTz = TIMEZONE;          // leer = kein Zeitabgleich
static String cfgObdNames = OBD_NAME_FILTER, cfgObdMac = OBD_MAC_ADDRESS;
static uint32_t cfgDemoMs = DEMO_DURATION_MS;
static float cfgDemoMaxKmh = DEMO_MAX_KMH;
static String cfgSource = "config.h";
static float cfgBattKwh = BATTERY_KWH, cfgConsKwh = CONSUMPTION_KWH100;   // 0 = Wert aus dem Fahrzeugprofil
// Restenergie (kWh) und Durchschnittsverbrauch (kWh/100 km) direkt aus dem Fahrzeug lesen.
// DID, Faktor und Offset sind fahrzeugabhaengig und per config.h, Konsole oder Web einstellbar (energy_* / cons_*).
// Ohne DID wird die Reichweite aus SOC x Kapazitaet bzw. dem Profilverbrauch geschaetzt.
struct DidCfg { String did = "", hdr = "17FC007B", rx = "17FE007B"; float scale = 1.0f, offset = 0.0f; int len = 2; bool sign = false; };
static DidCfg makeDid(const char *did, const char *hdr, const char *rx, float scale, float offset, int len, bool sign) {
  DidCfg c; c.did = did; c.hdr = hdr; c.rx = rx; c.scale = scale; c.offset = offset; c.len = len; c.sign = sign; return c;
}
static DidCfg cfgEnergy = makeDid(ENERGY_DID, ENERGY_HDR, ENERGY_RX, ENERGY_SCALE, ENERGY_OFFSET, ENERGY_LEN, ENERGY_SIGNED != 0);
static DidCfg cfgCons   = makeDid(CONS_DID, CONS_HDR, CONS_RX, CONS_SCALE, CONS_OFFSET, CONS_LEN, CONS_SIGNED != 0);
static DidCfg cfgOdo    = makeDid(ODO_DID, ODO_HDR, ODO_RX, ODO_SCALE, ODO_OFFSET, ODO_LEN, ODO_SIGNED != 0);

// --- Display-Pins (Waveshare ESP32-S3-Touch-LCD-3.49) ---
// !! Bitte mit dem Waveshare-Schaltplan / Demo-Code abgleichen !!
#define LCD_CS   9
#define LCD_SCK  10
#define LCD_D0   11
#define LCD_D1   12
#define LCD_D2   13
#define LCD_D3   14
#if BOARD_VERSION == 1
#define LCD_RST  21
#define LCD_BL   8
#define BL_INVERT 0
#define BL_FREQ  20000
#else
#define LCD_RST  GFX_NOT_DEFINED    // V2: Panel-Reset liegt am Expander (EXIO5)
#define LCD_BL   42
#define BL_INVERT 1
#define BL_FREQ  50000
#endif
// I2C: Touch (AXS15231B) auf eigenem Bus, RTC/Expander/Audio auf Bus B
#define TOUCH_ADDR 0x3B
#define TOUCH_SDA  17
#define TOUCH_SCL  18
#define RTC_SDA    47
#define RTC_SCL    48
#define BTN_PIN  0

#define COL_WHITE 0xFFFF
#define COL_BLACK 0x0000

#define W 172     // Panel nativ (hochkant)
#define H 640
#define LW 640    // Layout (quer)
#define LH 172

volatile int profIdx = 0;

// ============================================================
//  GETEILTE DATEN  (OBD-Task -> UI)
// ============================================================
struct Vehicle {
  volatile float speed = NAN, soc = NAN, tOut = NAN, tBat = NAN;
  volatile float energy = NAN, cons = NAN, odo = NAN;   // odo: Gesamtkilometer   // Restenergie (kWh) und Durchschnittsverbrauch (kWh/100 km) aus dem Fahrzeug
  volatile uint8_t state = 0;  // 0 Suche, 1 Verbinde, 2 Init, 3 Live, 4 Demo
} veh;

// ============================================================
//  DEBUG-AUSGABE  (Serial Monitor, 115200 Baud)
//  Level: 0 = aus | 1 = Verbindung, Fehler, Status | 2 = + ELM-Befehle, Messwerte
//         3 = + alle BLE-Geräte im Scan, jede einzelne Abfrage
//  Zur Laufzeit im Serial Monitor änderbar:  0..3 | s = Status | r = Reconnect | h = Hilfe
// ============================================================
#define DEBUG_LEVEL 0
static volatile int debugLevel = DEBUG_LEVEL;
static volatile bool forceReconnect = false;
static int cmdVariant = 0;                 // MEB: 0 = CAF1 + Klartext, 1 = CAF0 + Klartext, 2 = CAF0 + PCI-Byte + Auffuellen
static bool variantLocked = false;         // true, sobald eine Variante Antworten liefert
static int variantFail = 0, appliedProf = -1;
static bool tBatAltOn = false;             // Akkutemperatur ueber die Ersatzabfrage lesen
static int tBatFails = 0;
static bool usedCp = false;                // ATCP wurde gesetzt (Ersatzweg fuer 8-stellige Header)
static volatile uint32_t statusBigUntil = 0, statusBigFrom = 0;
static volatile uint8_t speedStyle = 0;                       // aktuelle Tacho-Ansicht (wird gespeichert)
static volatile uint8_t viewPage = 0;                            // aktuelle Seite (wird nicht gespeichert, Start immer mit dem Tacho)
static volatile uint8_t labelKind = 0;                           // 0 = Name der Tacho-Ansicht, 1 = Seitenname
static volatile uint32_t styleLabelUntil = 0;                    // Name der Tacho-Ansicht kurz einblenden (nach dem Wischen)
static volatile uint32_t profShowUntil = 0, profShowFrom = 0;   // Profilname gross einblenden (nach Umschalten)
static volatile bool statusBigHold = false;   // Statusfenster bleibt offen, bis auf das Display getippt wird   // grosse Statusanzeige (Doppel-Tipp)
static float adapterVolt = NAN;            // Bordspannung laut Adapter (ATRV)
static int bleRssi = 0;
static char elmVer[28] = "-", obdLastMsg[72] = "-";               // ELM-Version, letzte Fehlermeldung
static int8_t sigOk[7] = {-1, -1, -1, -1, -1, -1, -1};                        // zuletzt: 1 = ok, 0 = Fehler, -1 = noch nichts
static uint32_t connSince = 0;
static volatile bool obdPause = false, obdIdle = false;   // Abfrage-Task fuer Diagnose/Terminal anhalten
static bool termMode = false;
static String termLine;
static volatile bool timeSynced = false;
static float batRawV = NAN;                 // letzte Rohmessung der Akkuspannung
static float batVolt = NAN;                 // geglaettete Akkuspannung des Boards
static int batPct = -1;                     // Ladestand in %, -1 = nicht ermittelbar
static volatile uint8_t calStep = 0;       // Touch-Kalibrierung: 0 = aus, 1..3 = wartet auf Tipp auf das Zielkreuz
static volatile uint32_t calAskMs = 0;     // Zeitpunkt des letzten Schritts (Zeitabbruch)
static uint8_t blPct = 100;                 // Helligkeit in % (BL_MIN_PCT..100), aktuell
static uint8_t blSaved = 100;               // zuletzt gespeicherter Wert (im Flash)
static uint32_t blChangedAt = 0;            // Zeitpunkt der letzten Aenderung
static String rtcState = "nicht geprueft";

// WLAN-Status für die Debug-Ausgabe (wird vom wifiTimeTask gepflegt)
static String wifiState = "nicht gestartet", wifiIp = "-", wifiLastErr = "-", lastSyncStr = "-";
static int wifiRssi = 0;
static uint32_t wifiAttempts = 0, wifiOkCount = 0;
static char wifiSsidCur[40] = "";            // SSID des zuletzt verbundenen WLANs
static volatile bool apOk = false;           // eigener Access Point laeuft
static volatile bool apFallback = false;     // Notfall-AP: kein bekanntes WLAN erreichbar (oder gar keins konfiguriert)
static volatile uint8_t wifiFailStreak = 0;  // aufeinanderfolgende Verbindungsrunden ohne WLAN-Verbindung
static volatile bool wifiRetryNow = false;   // Konfiguration geaendert: sofort neu versuchen
static volatile bool wifiDrop = false;       // WLAN-Zugangsdaten geaendert: bestehende Verbindung trennen und mit den neuen Daten verbinden
static volatile bool webReload = false;      // Webserver neu aufbauen (OTA-/AP-Einstellungen geaendert)
static volatile bool wifiLinkedLast = false; // letzte Runde hatte eine WLAN-Verbindung
static inline bool apWanted() { return cfgApOn || apFallback; }   // eigener AP dauerhaft oder als Notfall
static volatile bool wifiActive = false;    // true, solange das WLAN gerade verbunden ist
static int wifiNetUsed = 0;                 // zuletzt erfolgreich genutztes Netz (1 oder 2, 0 = noch keins)

static void dbg(int lvl, const char *tag, const char *fmt, ...) {
  if (lvl > debugLevel) return;
  char msg[240];
  va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
  unsigned long ms = millis();
  Serial.printf("[%5lu.%03lu] [%-3s] %s\n", ms / 1000, ms % 1000, tag, msg);
}

static const char *fmtF(float v, char *b) {
  if (isnan(v)) strcpy(b, "--"); else snprintf(b, 12, "%.1f", v);
  return b;
}

// ============================================================
//  BLE / ELM327
// ============================================================
static NimBLEClient *client = nullptr;
static NimBLERemoteCharacteristic *rxChar = nullptr, *txChar = nullptr;
static String rxBuf;
static volatile bool gotPrompt = false;
static bool lastTimeout = false;
static String curHdr = "";
static String curProto = "";      // aktuell am Adapter eingestelltes Protokoll ("" = unbekannt)

// Statistik für die Debug-Ausgabe
static uint32_t connectAttempts = 0, reqOk = 0, reqFail = 0;
static String devName = "", devAddr = "", rxUuid = "", txUuid = "";
static const char *SIGNAMES[7] = {"speed", "soc", "tOut", "tBat", "kWh", "cons", "odo"};

class ClientCb : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient *) override { dbg(2, "BLE", "Callback: Link-Layer-Verbindung steht"); }
  void onDisconnect(NimBLEClient *, int reason) override {
    dbg(1, "BLE", "VERBINDUNG GETRENNT - Grund %d (%s)", reason, NimBLEUtils::returnCodeToString(reason));
  }
};
static ClientCb clientCb;

static void onNotify(NimBLERemoteCharacteristic *, uint8_t *d, size_t n, bool) {
  for (size_t i = 0; i < n; i++) {
    char c = (char)d[i];
    if (c == '>') gotPrompt = true; else rxBuf += c;
  }
}

// Sendet einen Befehl und wartet auf das ELM-Prompt '>'. Setzt lastTimeout.
static String elm(const String &cmd, uint32_t to = 1000, bool clean = true) {
  rxBuf = ""; gotPrompt = false;
  std::string s = std::string(cmd.c_str()) + "\r";
  txChar->writeValue(s, !txChar->canWriteNoResponse());
  uint32_t t = millis();
  while (!gotPrompt && millis() - t < to) vTaskDelay(pdMS_TO_TICKS(2));
  lastTimeout = !gotPrompt;
  String r = rxBuf;
  if (clean) { r.replace(" ", ""); r.replace("\r", ""); r.replace("\n", ""); r.toUpperCase(); }
  else { r.replace("\r", " | "); r.replace("\n", ""); r.trim(); }      // Rohansicht fuer Diagnose
  return r;
}

// Wie elm(), aber mit Debug-Ausgabe (für Init-/Konfigurationsbefehle)
static String elmv(const String &cmd, uint32_t to = 1000, bool needOk = false) {
  String r = elm(cmd, to);
  bool bad = lastTimeout || (needOk && r.indexOf("OK") < 0);
  dbg(bad ? 1 : 2, "ELM", "%s -> '%s'%s", cmd.c_str(), r.c_str(),
      lastTimeout ? "  [TIMEOUT]" : (bad ? "  [nicht mit OK bestaetigt]" : ""));
  return r;
}

static const char *describeErr(const String &r) {
  if (r.length() == 0) return "TIMEOUT - keine Antwort vom Adapter";
  if (r.indexOf("NODATA") >= 0) return "NO DATA - Steuergeraet antwortet nicht (Header/PID falsch oder Zuendung aus?)";
  if (r.indexOf("UNABLETOCONNECT") >= 0 || r.indexOf("BUSINIT") >= 0 || r.indexOf("CANERROR") >= 0)
    return "CAN-Bus nicht erreichbar (Zuendung an? Protokoll?)";
  if (r.indexOf("BUSBUSY") >= 0) return "Bus belegt";
  if (r.indexOf("SEARCHING") >= 0) return "Adapter sucht noch das Protokoll";
  if (r.indexOf("STOPPED") >= 0) return "Abfrage abgebrochen (STOPPED)";
  if (r.indexOf('?') >= 0) return "Befehl vom Adapter nicht verstanden";
  return "unerwartete Antwort (erwarteter Prefix nicht gefunden)";
}

static const char *shortErr(const String &r) {
  if (r.length() == 0) return L->errTimeout;
  if (r.indexOf("NODATA") >= 0) return L->errNoData;
  if (r.indexOf("CANERROR") >= 0 || r.indexOf("BUSINIT") >= 0 || r.indexOf("UNABLETOCONNECT") >= 0) return L->errCan;
  if (r.indexOf('?') >= 0) return L->errUnknownCmd;
  if (r.indexOf("7F22") >= 0) return L->errNegative;          // Steuergeraet kennt diese Abfrage nicht (7F 22 xx)
  return L->errUnexpected;
}

static void setHeader(const Sig &s) {
  String h = s.hdr ? s.hdr : "7DF";
  const char *want = (h.length() == 3 && String(PROFILES[profIdx].proto) == "7") ? "6" : PROFILES[profIdx].proto;   // 3-stellige Header = 11-Bit-CAN (MEB: Steuergeraet 746; EX30: Gateway/Standard-PIDs)
  if (curProto != want) {
    String pr = elmv(String("ATSP") + want, 1500, true);
    dbg(1, "ELM", "Protokollwechsel auf %s (%s) fuer Header %s: %s", want, String(want) == "7" ? "CAN 29 Bit" : "CAN 11 Bit", h.c_str(), pr.indexOf("OK") >= 0 ? "ok" : "FEHLER");
    curProto = want; curHdr = ""; usedCp = false;
  }
  if (h == curHdr) return;
  if (h.length() != 8 && usedCp) { elmv("ATCP00", 1000, true); usedCp = false; }
  String r = elmv("ATSH" + h, 1000, true);
  if (h.length() == 8 && r.indexOf("OK") < 0) {              // manche Adapter (ELM327 v1.4/1.5) nehmen keine 8 Stellen: Prioritaet separat setzen
    elmv(String("ATCP") + h.substring(0, 2), 1000, true);
    elmv(String("ATSH") + h.substring(2), 1000, true);
    usedCp = true;
  }
  if (s.rx && String(s.rx) == "*") {                          // alle Antwort-IDs durchlassen (Maske 0)
    static bool maskBad = false;
    if (!maskBad) {
      String a = elm("ATCM00000000"), b = elm("ATCF00000000");
      if (a.indexOf("OK") < 0 || b.indexOf("OK") < 0) { maskBad = true; dbg(1, "ELM", "Adapter kennt ATCM/ATCF nicht - Signale mit Antwort-ID '*' (z.B. Aussentemperatur) gehen evtl. nicht"); }
    }
    if (maskBad) elm("ATAR");
  }
  else if (s.rx) elmv(String("ATCRA") + s.rx, 1000, true);
  else elmv("ATAR", 1000, true);
  curHdr = h;
}

// Kommandotext je nach Variante: 2 = mit ISO-TP-PCI-Byte und Auffuellen auf 8 Byte (0x55), nur fuer MEB
static String buildCmd(const char *c) {
  String s = c;
  if (!PROFILES[profIdx].meb || cmdVariant != 2) return s;
  char pci[3];
  snprintf(pci, sizeof pci, "%02X", (int)(s.length() / 2));
  String out = String(pci) + s;
  while (out.length() < 16) out += "55";
  return out;
}

// Protokoll und Grundeinstellungen des gewaehlten Profils an den Adapter senden
static void elmApplyProfile() {
  const Profile &P = PROFILES[profIdx];
  elmv(String("ATSP") + P.proto, 1000, true);
  curProto = P.proto;
  cmdVariant = 0; variantLocked = false; variantFail = 0; usedCp = false; tBatAltOn = false; tBatFails = 0;
  elmv("ATCAF1", 1000, true);
  elmv("ATST64", 1000, true);
  curHdr = "";
  appliedProf = profIdx;
  dbg(1, "ELM", "Profil '%s': Protokoll %s (%s)", P.name, P.proto, String(P.proto) == "7" ? "CAN 29 Bit / 500 kBit" : "CAN 11 Bit / 500 kBit");
}

static float rawCfg(const uint8_t *d, const DidCfg &c) {
  float r;
  if (c.len == 1) r = c.sign ? (float)(int8_t)d[0] : (float)d[0];
  else if (c.len == 3) r = (float)(((uint32_t)d[0] << 16) | (d[1] << 8) | d[2]);
  else if (c.len == 4) r = (float)(((uint32_t)d[0] << 24) | (d[1] << 16) | (d[2] << 8) | d[3]);
  else { uint16_t u = (d[0] << 8) | d[1]; r = c.sign ? (float)(int16_t)u : (float)u; }
  return r * c.scale + c.offset;
}
static float fEnergyCfg(const uint8_t *d) { return rawCfg(d, cfgEnergy); }
static float fConsCfg(const uint8_t *d)   { return rawCfg(d, cfgCons); }
static float fOdoCfg(const uint8_t *d)    { return rawCfg(d, cfgOdo); }
// Baut aus einer DidCfg eine Abfrage (cmd z.B. "22XXXX", Antwort-Prefix "62XXXX"); cmd = nullptr, wenn keine DID gesetzt ist
static Sig buildSig(const DidCfg &c, ConvFn fn, char *cmdBuf, char *expBuf, char *hdrBuf, char *rxBuf) {
  Sig s = {nullptr, nullptr, nullptr, nullptr, fn};
  String d = c.did; d.trim(); d.toUpperCase();
  if (d.length() == 4) d = "22" + d;                        // nur die DID angegeben
  if (d.length() != 6 || !d.startsWith("22")) return s;
  snprintf(cmdBuf, 8, "%s", d.c_str());
  snprintf(expBuf, 8, "62%s", d.c_str() + 2);
  snprintf(hdrBuf, 12, "%s", c.hdr.c_str());
  snprintf(rxBuf, 12, "%s", c.rx.c_str());
  s.hdr = hdrBuf; s.rx = rxBuf; s.cmd = cmdBuf; s.expect = expBuf;
  return s;
}

static bool query(int idx, const Sig &s, float &out) {
  if (!s.cmd) return false;
  setHeader(s);
  uint32_t t = millis();
  String r = elm(buildCmd(s.cmd));
  uint32_t dt = millis() - t;
  int i = r.indexOf(s.expect);
  bool ok = (i >= 0);
  if (ok) {
    i += strlen(s.expect);
    uint8_t d[6] = {0};
    for (int k = 0; k < 6; k++) {
      if (i + 2 * k + 2 > (int)r.length()) break;
      d[k] = (uint8_t)strtol(r.substring(i + 2 * k, i + 2 * k + 2).c_str(), nullptr, 16);
    }
    out = s.fn(d);
    reqOk++;
  } else {
    reqFail++;
  }
  sigOk[idx] = ok ? 1 : 0;
  if (!ok) snprintf(obdLastMsg, sizeof obdLastMsg, "%s: %s %.10s", SIGNAMES[idx], shortErr(r), r.c_str());

  // Ausgabe: Erfolge bei Statuswechsel (Level 2) bzw. immer (Level 3);
  // Fehler beim ersten Mal, bei Statuswechsel und danach alle 10 s (gegen Spam)
  static bool seen[7] = {false}, lastOk[7] = {false};
  static uint32_t lastErrLog[7] = {0};
  const char *hdr = s.hdr ? s.hdr : "7DF";
  if (ok) {
    if (debugLevel >= 3 || !seen[idx] || !lastOk[idx])
      dbg(2, "OBD", "%-5s OK     %s [hdr %s] RX='%s' => %.1f (%lu ms)", SIGNAMES[idx], s.cmd, hdr, r.c_str(), out, (unsigned long)dt);
  } else if (debugLevel >= 3 || !seen[idx] || lastOk[idx] || millis() - lastErrLog[idx] > 10000) {
    dbg(1, "OBD", "%-5s FEHLER %s [hdr %s] %s | RX='%s' (%lu ms)", SIGNAMES[idx], s.cmd, hdr, describeErr(r), r.c_str(), (unsigned long)dt);
    lastErrLog[idx] = millis();
  }
  seen[idx] = true; lastOk[idx] = ok;
  return ok;
}

// Rang des BLE-Namens in der Liste cfgObdNames (0 = erster Eintrag = bevorzugt, -1 = kein Treffer).
// "VEEPEAK" passt auf "VEEPEAK-2003AC31". Stehen mehrere passende Geraete in Reichweite, gewinnt der niedrigste Rang.
static int nameRank(const std::string &n) {
  String s = n.c_str(); s.toUpperCase();
  String list = cfgObdNames; list.toUpperCase();
  int pos = 0, rank = 0;
  while (pos <= (int)list.length()) {
    int e = list.indexOf(',', pos);
    if (e < 0) e = list.length();
    String tok = list.substring(pos, e); tok.trim();
    if (tok.length()) {
      if (s.indexOf(tok) >= 0) return rank;
      rank++;
    }
    pos = e + 1;
  }
  return -1;
}

static bool hasElmService(const NimBLEAdvertisedDevice *d) {          // typische ELM327-BLE-Services: FFF0 (Veepeak, vLinker), FFE0, 18F0 (OBDLink)
  return d->isAdvertisingService(NimBLEUUID((uint16_t)0xFFF0)) || d->isAdvertisingService(NimBLEUUID((uint16_t)0xFFE0)) ||
         d->isAdvertisingService(NimBLEUUID((uint16_t)0x18F0));
}

static String propsOf(NimBLERemoteCharacteristic *ch) {
  String p;
  if (ch->canRead()) p += "R";
  if (ch->canWrite()) p += "W";
  if (ch->canWriteNoResponse()) p += "w";
  if (ch->canNotify()) p += "N";
  if (ch->canIndicate()) p += "I";
  return p;
}

static bool bleConnect() {
  veh.state = 0;
  connectAttempts++;
  dbg(1, "BLE", "--- Verbindungsversuch #%lu: Scan (5 s), Namensfilter='%s'%s%s ---", (unsigned long)connectAttempts,
      cfgObdNames.c_str(), cfgObdMac.length() ? ", MAC=" : "", cfgObdMac.c_str());

  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  if (apWanted() || cfgSsid.length()) { scan->setInterval(160); scan->setWindow(40); }      // mit AP: Scan nur ca. 25 % der Zeit, damit WLAN-Clients sich verbinden koennen
  NimBLEScanResults res = scan->getResults(5000, false);
  int n = res.getCount();
  dbg(1, "BLE", "Scan beendet: %d BLE-Geraete gefunden", n);

  const NimBLEAdvertisedDevice *target = nullptr;
  int bestRank = 1000;
  for (int i = 0; i < n; i++) {
    const NimBLEAdvertisedDevice *d = res.getDevice(i);
    std::string name = d->getName(), addr = d->getAddress().toString();
    bool byMac = cfgObdMac.length() && addr == std::string(cfgObdMac.c_str());
    int rank = byMac ? 0 : (cfgObdMac.length() ? -1 : nameRank(name));
    dbg(3, "BLE", "  [%2d] %s | RSSI %4d dBm | %s%s", i, addr.c_str(), d->getRSSI(),
        name.empty() ? "(kein Name)" : name.c_str(), rank >= 0 ? "   <== passt zum Filter" : "");
    if (rank >= 0 && rank < bestRank) { bestRank = rank; target = d; }
  }

  if (!target && !cfgObdMac.length()) {                       // kein Namenstreffer: Geraet mit ELM327-typischem Service nehmen
    for (int i = 0; i < n; i++) {
      const NimBLEAdvertisedDevice *d = res.getDevice(i);
      if (hasElmService(d)) {
        target = d;
        dbg(1, "BLE", "Kein Namenstreffer - nehme '%s' [%s] wegen ELM327-typischem Service (FFF0/FFE0/18F0)",
            d->getName().empty() ? "(kein Name)" : d->getName().c_str(), d->getAddress().toString().c_str());
        break;
      }
    }
  }

  if (!target) {
    dbg(1, "BLE", "FEHLER: Kein passender Adapter gefunden.");
    if (n > 0 && debugLevel == 2) {
      String names;
      for (int i = 0; i < n && i < 8; i++) {
        std::string nm = res.getDevice(i)->getName();
        names += nm.empty() ? "(ohne Name)" : nm.c_str();
        if (i < n - 1 && i < 7) names += ", ";
      }
      dbg(2, "BLE", "Gesehene Geraete: %s%s", names.c_str(), n > 8 ? ", ..." : "");
    }
    dbg(1, "BLE", "Tipps: Adapter eingesteckt/Zuendung an? Nicht gleichzeitig mit Handy-App verbunden? "
                  "Name des Adapters in obd_name / OBD_NAME_FILTER eingetragen? (Debug-Level 3 zeigt alle Geraete)");
    return false;
  }

  devName = target->getName().c_str();
  devAddr = target->getAddress().toString().c_str();
  veh.state = 1;
  dbg(1, "BLE", "Adapter gefunden: '%s' [%s], RSSI %d dBm - verbinde ...", devName.c_str(), devAddr.c_str(), target->getRSSI());

  if (!client) {
    client = NimBLEDevice::createClient();
    client->setClientCallbacks(&clientCb, false);
  }
  uint32_t tc = millis();
  if (!client->connect(target)) {
    int err = client->getLastError();
    dbg(1, "BLE", "FEHLER: Verbindungsaufbau fehlgeschlagen - Code %d (%s), nach %lu ms", err,
        NimBLEUtils::returnCodeToString(err), (unsigned long)(millis() - tc));
    return false;
  }
  dbg(1, "BLE", "VERBUNDEN in %lu ms (MTU %u) - Pairing/Bonding ist bei ELM327-BLE-Adaptern nicht noetig",
      (unsigned long)(millis() - tc), (unsigned)client->getMTU());

  // Notify- und Write-Characteristic automatisch finden (funktioniert mit FFF0/FFE0/18F0 Adaptern)
  rxChar = txChar = nullptr;
  int svcCount = 0;
  for (auto *svc : client->getServices(true)) {
    svcCount++;
    dbg(2, "BLE", "Service %s", svc->getUUID().toString().c_str());
    // Standarddienste (GAP, GATT, Geraeteinfo, Batterie) enthalten nie den ELM327-Datenkanal
    bool generic = svc->getUUID() == NimBLEUUID((uint16_t)0x1800) || svc->getUUID() == NimBLEUUID((uint16_t)0x1801) ||
                   svc->getUUID() == NimBLEUUID((uint16_t)0x180A) || svc->getUUID() == NimBLEUUID((uint16_t)0x180F);
    for (auto *ch : svc->getCharacteristics(true)) {
      dbg(2, "BLE", "   Characteristic %s [%s]%s", ch->getUUID().toString().c_str(), propsOf(ch).c_str(),
          generic ? " (uebersprungen)" : "");
      if (generic) continue;
      if (!rxChar && (ch->canNotify() || ch->canIndicate())) rxChar = ch;
      if (!txChar && (ch->canWrite() || ch->canWriteNoResponse())) txChar = ch;
    }
  }
  // Bekanntes Profil bevorzugen: Service FFF0 mit FFF1 (Notify) und FFF2 (Write) = Veepeak OBDCheck BLE, vLinker u.a.
  {
    NimBLERemoteService *vs = client->getService(NimBLEUUID((uint16_t)0xFFF0));
    if (vs) {
      NimBLERemoteCharacteristic *r = vs->getCharacteristic(NimBLEUUID((uint16_t)0xFFF1));
      NimBLERemoteCharacteristic *w = vs->getCharacteristic(NimBLEUUID((uint16_t)0xFFF2));
      if (r && w && (r->canNotify() || r->canIndicate()) && (w->canWrite() || w->canWriteNoResponse())) {
        rxChar = r; txChar = w;
        dbg(1, "BLE", "Standard-ELM327-Profil erkannt: Service FFF0, Notify FFF1, Write FFF2 (Veepeak OBDCheck BLE)");
      }
    }
  }
  if (svcCount == 0) dbg(1, "BLE", "FEHLER: Keine GATT-Services gefunden.");
  if (!rxChar) dbg(1, "BLE", "FEHLER: Keine Characteristic mit NOTIFY gefunden (RX) - Adapter evtl. nicht kompatibel.");
  if (!txChar) dbg(1, "BLE", "FEHLER: Keine beschreibbare Characteristic gefunden (TX) - Adapter evtl. nicht kompatibel.");
  if (!rxChar || !txChar) { client->disconnect(); return false; }

  rxUuid = rxChar->getUUID().toString().c_str();
  txUuid = txChar->getUUID().toString().c_str();
  dbg(1, "BLE", "Gewaehlt: RX(Notify)=%s  TX(Write%s)=%s", rxUuid.c_str(),
      txChar->canWriteNoResponse() ? " ohne Antwort" : "", txUuid.c_str());

  bool viaNotify = rxChar->canNotify();                      // sonst Indications
  if (!rxChar->subscribe(viaNotify, onNotify)) {
    dbg(1, "BLE", "FEHLER: %s-Abo (CCCD) fehlgeschlagen.", viaNotify ? "Notify" : "Indicate");
    client->disconnect();
    return false;
  }
  dbg(2, "BLE", "%s-Abo aktiv", viaNotify ? "Notify" : "Indicate");
  vTaskDelay(pdMS_TO_TICKS(300));                            // dem Adapter Zeit geben, bevor das erste Kommando kommt

  // ELM327 initialisieren
  veh.state = 2;
  curHdr = ""; curProto = "";
  dbg(1, "ELM", "Initialisiere Adapter ...");
  String z = elmv("ATZ", 2500);
  String e = elmv("ATE0");
  if (z.length() == 0 && e.length() == 0) {
    dbg(1, "ELM", "FEHLER: Adapter antwortet nicht auf AT-Befehle (kein ELM327 oder falsche Characteristic).");
    client->disconnect();
    return false;
  }
  if (z.indexOf("ELM") >= 0) dbg(1, "ELM", "Adapter meldet sich als: %s", z.c_str());
  { int zi = z.indexOf("ELM"); String zv = zi >= 0 ? z.substring(zi) : z; zv.toCharArray(elmVer, sizeof elmVer); }
  elmv("ATL0", 1000, true); elmv("ATS0", 1000, true); elmv("ATH0", 1000, true);
  elmApplyProfile();                  // Protokoll des Profils (z.B. 7 = CAN 29 Bit fuer VW MEB), CAF1, Timeout
  String proto = elmv("ATDP");
  String volt = elmv("ATRV");
  adapterVolt = volt.toFloat();
  connSince = millis();
  for (int i = 0; i < 7; i++) sigOk[i] = -1;
  strcpy(obdLastMsg, "-");
  dbg(1, "ELM", "Protokoll: %s | Bordspannung am OBD-Port: %s", proto.c_str(), volt.c_str());
  veh.state = 3;
  dbg(1, "OBD", "BEREIT - Fahrzeugabfragen starten (Profil: %s)", PROFILES[profIdx].name);
  return true;
}

static void rtcDump();
static void i2cRescan();

// ============================================================
//  KONFIGURATION (config.h, Konsole, Weboberflaeche)
//  Format: eine Einstellung pro Zeile "schluessel=wert", '#' oder ';' leitet einen Kommentar ein.
//  Schluessel: profile, language, wifi_ssid, wifi_pass, wifi_ssid2, wifi_pass2, ap_enable, ap_ssid, ap_pass, ap_channel, ota_enable, ota_pass, obd_name, obd_mac, battery_kwh, consumption_kwh100, ntp_server, timezone, demo_duration_ms, demo_max_kmh
//  Quellen (spaetere ueberschreiben fruehere): config.h (Programmcode) -> gespeicherte Konsolen-/Web-Konfiguration (NVS)
// ============================================================
static bool cfgPaste = false;
static String cfgPasteBuf, cfgLine;

static int applyConfigText(const String &text, const char *source) {
  int applied = 0, pos = 0;
  while (pos < (int)text.length()) {
    int e = text.indexOf('\n', pos);
    if (e < 0) e = text.length();
    String line = text.substring(pos, e);
    pos = e + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#' || line[0] == ';') continue;
    int eq = line.indexOf('=');
    if (eq <= 0) { dbg(1, "CFG", "%s: Zeile ohne '=' ignoriert", source); continue; }
    String key = line.substring(0, eq); key.trim(); key.toLowerCase();
    String val = line.substring(eq + 1); val.trim();
    int vl = val.length();
    if (vl >= 2 && ((val[0] == '"' && val[vl - 1] == '"') || (val[0] == '\'' && val[vl - 1] == '\''))) val = val.substring(1, vl - 1);

    bool ok = true;
    if (key == "wifi_ssid") cfgSsid = val;
    else if (key == "wifi_pass" || key == "wifi_password") cfgPass = val;
    else if (key == "wifi_ssid2") cfgSsid2 = val;
    else if (key == "wifi_pass2" || key == "wifi_password2") cfgPass2 = val;
    else if (key == "wifi_keep") { String v = val; v.trim(); v.toLowerCase(); if (v == "1" || v == "true" || v == "on" || v == "ja") cfgWifiKeep = true; else if (v == "0" || v == "false" || v == "off" || v == "nein") cfgWifiKeep = false; else ok = false; }
    else if (key == "ap_enable") { String v = val; v.trim(); v.toLowerCase(); if (v == "1" || v == "true" || v == "on" || v == "ja") cfgApOn = true; else if (v == "0" || v == "false" || v == "off" || v == "nein") cfgApOn = false; else ok = false; }
    else if (key == "ota_enable") { String v = val; v.trim(); v.toLowerCase(); if (v == "1" || v == "true" || v == "on" || v == "ja") cfgOtaOn = true; else if (v == "0" || v == "false" || v == "off" || v == "nein") cfgOtaOn = false; else ok = false; }
    else if (key == "ota_pass" || key == "ota_password") { if (val.length() == 0 || (val.length() >= 4 && val.length() <= 63)) cfgOtaPass = val; else ok = false; }
    else if (key == "ap_ssid") { if (val.length() >= 1 && val.length() <= 32) cfgApSsid = val; else ok = false; }
    else if (key == "ap_pass" || key == "ap_password") { if (val.length() == 0 || (val.length() >= 8 && val.length() <= 63)) cfgApPass = val; else ok = false; }
    else if (key == "ap_fallback_tries") { int v = val.toInt(); if (v >= 0 && v <= 20 && (v > 0 || val == "0")) cfgApTries = (uint8_t)v; else ok = false; }
    else if (key == "ap_channel") { int v = val.toInt(); if (v >= 1 && v <= 13) cfgApChannel = v; else ok = false; }
    else if (key == "obd_name") cfgObdNames = val;
    else if (key == "obd_mac") { cfgObdMac = val; cfgObdMac.toLowerCase(); }
    else if (key == "battery_kwh") { float v = val.toFloat(); if (v != 0 && (v < 10 || v > 150)) ok = false; else cfgBattKwh = v; }   // 0 = aus dem Fahrzeugprofil
    else if (key == "consumption_kwh100") { float v = val.toFloat(); if (v != 0 && (v < 5 || v > 40)) ok = false; else cfgConsKwh = v; }
    else if (key.startsWith("energy_") || key.startsWith("cons_") || key.startsWith("odo_")) {
      DidCfg &c = key.startsWith("energy_") ? cfgEnergy : key.startsWith("odo_") ? cfgOdo : cfgCons;
      String k = key.substring(key.indexOf('_') + 1);
      if (k == "did") c.did = val;
      else if (k == "hdr") c.hdr = val;
      else if (k == "rx") c.rx = val;
      else if (k == "scale") c.scale = val.toFloat();
      else if (k == "offset") c.offset = val.toFloat();
      else if (k == "len") { int v = val.toInt(); if (v == 1 || v == 2 || v == 3 || v == 4) c.len = v; else ok = false; }
      else if (k == "signed") c.sign = (val == "1" || val == "true");
      else ok = false;
    }
    else if (key == "profile") {                                   // Startprofil: Name (z.B. CUPRA BORN, VOLVO EX30) oder Nummer ab 1
      String v = val; v.trim(); v.toUpperCase(); v.replace('_', ' ');
      int found = -1;
      for (int i = 0; i < PROFILE_COUNT && found < 0; i++) if (v == PROFILES[i].name) found = i;
      for (int i = 0; i < PROFILE_COUNT && found < 0; i++) if (v.length() >= 3 && String(PROFILES[i].name).indexOf(v) >= 0) found = i;   // Teilname, z.B. "EX30"
      if (found < 0) { int n = v.toInt(); if (n >= 1 && n <= PROFILE_COUNT && String(n) == v) found = n - 1; }
      if (found < 0) ok = false; else profIdx = found;
    }
    else if (key == "language") { if (!setLanguage(val.c_str())) ok = false; }
    else if (key == "ntp_server") cfgNtp = val;
    else if (key == "timezone") cfgTz = val;
    else if (key == "demo_duration_ms" || key == "demo_duration") {   // Millisekunden; auch "4500ms", "4.5s" oder (Zahl unter 100) Sekunden
      String v = val; v.trim(); v.toLowerCase();
      bool sec = false;
      if (v.endsWith("ms")) v = v.substring(0, v.length() - 2);
      else if (v.endsWith("s")) { v = v.substring(0, v.length() - 1); sec = true; }
      v.trim(); v.replace(',', '.');
      float f = v.toFloat();
      if (!sec && f > 0 && f < 100) sec = true;
      long ms = lroundf(sec ? f * 1000.0f : f);
      if (ms < 0 || ms > 60000 || (v.length() == 0)) ok = false; else cfgDemoMs = (uint32_t)ms;
    }
    else if (key == "demo_max_kmh") { float v = val.toFloat(); if (v < 10.0f || v > MAX_SPEED_KMH) ok = false; else cfgDemoMaxKmh = v; }
    else { dbg(0, "CFG", "%s: unbekannter Schluessel '%s' ignoriert", source, key.c_str()); continue; }

    if (ok) { applied++; dbg(2, "CFG", "%s: '%s' gesetzt", source, key.c_str()); }
    else dbg(0, "CFG", "%s: ungueltiger Wert '%s' fuer '%s' - ignoriert", source, val.c_str(), key.c_str());
  }
  return applied;
}

// Konfiguration im Flash: im NVS-Speicher (Preferences, Namespace "obd"), in Stuecken zu je 900 Zeichen (Schluessel c0, c1, ...; Anzahl in cfgn).
// NVS gibt es auf jedem ESP32, es braucht keine Dateisystem-Partition.
#define CFG_NVS_CHUNK 900
#define CFG_NVS_MAX   6000
static void cfgNvsClear() {
  Preferences p;
  if (!p.begin("obd", false)) return;
  int n = p.getUChar("cfgn", 0);
  for (int i = 0; i < n; i++) p.remove((String("c") + i).c_str());
  p.remove("cfgn"); p.remove("cfg");
  p.end();
}

static bool cfgFromNvs(String &out) {
  Preferences p;
  if (!p.begin("obd", true)) return false;
  int n = p.getUChar("cfgn", 0);
  out = "";
  for (int i = 0; i < n; i++) out += p.getString((String("c") + i).c_str(), "");
  if (n == 0) out = p.getString("cfg", "");                      // aeltere Version (ein Stueck)
  p.end();
  return out.length() > 0;
}

static bool cfgFromFlash(String &out) {
  if (cfgFromNvs(out)) { dbg(0, "CFG", "Konfiguration aus dem NVS-Speicher gelesen (%u Zeichen)", (unsigned)out.length()); return true; }
  dbg(1, "CFG", "Keine Konsolen-Ueberschreibung im NVS-Speicher");
  return false;
}


static bool cfgWriteFlash(const String &text) {
  if (text.length() > CFG_NVS_MAX) { Serial.printf("[CFG] FEHLER: Konfiguration zu lang (%u Zeichen, max. %d)\n", (unsigned)text.length(), CFG_NVS_MAX); return false; }
  cfgNvsClear();
  Preferences p;
  if (!p.begin("obd", false)) { Serial.println("[CFG] FEHLER: NVS-Speicher nicht verfuegbar"); return false; }
  int n = 0;
  for (unsigned i = 0; i < text.length(); i += CFG_NVS_CHUNK, n++) {
    String part = text.substring(i, min((unsigned)text.length(), i + CFG_NVS_CHUNK));
    if (p.putString((String("c") + n).c_str(), part) != part.length()) { p.end(); Serial.printf("[CFG] FEHLER: NVS-Schreiben von Stueck %d fehlgeschlagen (Speicher voll?)\n", n); cfgNvsClear(); return false; }
  }
  p.putUChar("cfgn", (uint8_t)n);
  p.end();
  String back;
  bool ok = cfgFromNvs(back) && back == text;                  // Kontrolle durch Zuruecklesen
  Serial.printf("[CFG] Kontrolle nach dem Schreiben: %s (%u Zeichen in %d Stueck(en))\n", ok ? "OK" : "FEHLER - gespeicherte Daten weichen ab", (unsigned)text.length(), n);
  return ok;
}

static void loadConfig() {
  {                                                            // Diagnose: bleibt der NVS-Speicher zwischen Neustarts erhalten?
    Preferences p;
    if (p.begin("obd", false)) {
      uint32_t n = p.getUInt("bootn", 0) + 1; p.putUInt("bootn", n); p.end();
      nvs_stats_t st;
      if (nvs_get_stats(nullptr, &st) == ESP_OK)
        dbg(0, "CFG", "NVS: Startzaehler %lu (springt er immer auf 1, wird der Speicher beim Start/Flashen geloescht) | Eintraege belegt %u von %u, Namespaces %u",
            (unsigned long)n, (unsigned)st.used_entries, (unsigned)st.total_entries, (unsigned)st.namespace_count);
      else dbg(0, "CFG", "NVS: Startzaehler %lu", (unsigned long)n);
    } else dbg(0, "CFG", "NVS: Speicher nicht verfuegbar (Preferences.begin fehlgeschlagen)");
  }
  applyConfigText(String("profile=") + PROFILE_DEFAULT + "\nlanguage=" + LANGUAGE_DEFAULT + "\n", "config.h");   // Startprofil und Sprache aus config.h
  String t, src = "";
  if (cfgFromFlash(t)) {
    int a = applyConfigText(t, "Flash");
    src = "config.h + Konsole/Web";
    dbg(0, "CFG", "Konsolen-Ueberschreibung (NVS) aktiv: %d Wert(e) ueberschreiben config.h (Befehl x loescht sie)", a);
  }
  if (src.length()) cfgSource = src;
  else dbg(1, "CFG", "Keine Ueberschreibung (Konsole/Web) - es gelten die Werte aus config.h");
  dbg(0, "CFG", "Aktiv: Quelle %s | Demo %lu ms, max %.0f km/h | Profil %s | Sprache %s", cfgSource.c_str(), (unsigned long)cfgDemoMs, cfgDemoMaxKmh, PROFILES[profIdx].name, L->code);
  dbg(0, "CFG", "WLAN: Netz 1 %s, Netz 2 %s | NTP %s | eigener AP %s%s%s", cfgSsid.length() ? cfgSsid.c_str() : "-", cfgSsid2.length() ? cfgSsid2.c_str() : "-", cfgNtp.length() ? cfgNtp.c_str() : "-",
      cfgApOn ? "dauerhaft: " : "nur als Notfall (ohne WLAN-Daten sofort, sonst nach erfolglosen Runden): ", cfgApSsid.c_str(), cfgApOn ? "" : (String(" | Runden bis Notfall-AP: ") + (int)cfgApTries).c_str());
}

static void printConfig() {
  Serial.println("------------- KONFIGURATION -------------");
  Serial.printf("Quelle           : %s\n", cfgSource.c_str());
  Serial.printf("profile          : %s\n", PROFILES[profIdx].name);
  Serial.printf("language         : %s\n", L->code);
  Serial.printf("wifi_ssid        : %s\n", cfgSsid.length() ? cfgSsid.c_str() : "(leer = WLAN/Uhrzeit aus)");
  Serial.printf("wifi_pass        : %s\n", cfgPass.length() ? (String("(gesetzt, ") + cfgPass.length() + " Zeichen)").c_str() : "(leer)");
  Serial.printf("wifi_ssid2       : %s\n", cfgSsid2.length() ? cfgSsid2.c_str() : "(leer = kein zweites Netz)");
  Serial.printf("wifi_keep        : %s\n", cfgWifiKeep ? "ja (WLAN dauerhaft verbunden, Weboberflaeche im WLAN erreichbar)" : "nein (nur zum Zeitabgleich verbinden)");
  Serial.printf("ap_fallback_tries: %d (Notfall-AP nach so vielen erfolglosen Runden; 0 = nur ohne WLAN-Daten)\n", (int)cfgApTries);
  Serial.printf("ap_enable        : %s | ap_ssid %s | ap_pass %s | ap_channel %d\n", cfgApOn ? "ja (AP+STA)" : "nein", cfgApSsid.c_str(),
                cfgApPass.length() ? "(gesetzt)" : "(offen)", cfgApChannel);
  Serial.printf("ota_enable       : %s | ota_pass %s\n", cfgOtaOn ? "ja" : "nein", cfgOtaPass.length() ? "(gesetzt)" : "(leer - OTA bleibt gesperrt)");
  Serial.printf("wifi_pass2       : %s\n", cfgPass2.length() ? (String("(gesetzt, ") + cfgPass2.length() + " Zeichen)").c_str() : "(leer)");
  Serial.printf("obd_name         : %s\n", cfgObdNames.c_str());
  Serial.printf("obd_mac          : %s\n", cfgObdMac.length() ? cfgObdMac.c_str() : "(leer = nach Name suchen)");
  Serial.printf("battery_kwh      : %s\n", cfgBattKwh > 0 ? String(cfgBattKwh, 1).c_str() : "(aus Fahrzeugprofil)");
  Serial.printf("consumption_kwh100: %s\n", cfgConsKwh > 0 ? String(cfgConsKwh, 1).c_str() : "(aus Fahrzeugprofil)");
  Serial.printf("energy_did       : %s (Faktor %g, Offset %g, %d Byte)\n", cfgEnergy.did.length() ? cfgEnergy.did.c_str() : "(leer = Restenergie aus SOC)", cfgEnergy.scale, cfgEnergy.offset, cfgEnergy.len);
  Serial.printf("cons_did         : %s (Faktor %g, Offset %g, %d Byte)\n", cfgCons.did.length() ? cfgCons.did.c_str() : "(leer = Verbrauch aus Konfig/Profil)", cfgCons.scale, cfgCons.offset, cfgCons.len);
  Serial.printf("odo_did          : %s (Faktor %g, Offset %g, %d Byte)\n", cfgOdo.did.length() ? cfgOdo.did.c_str() : "(leer = Profil)", cfgOdo.scale, cfgOdo.offset, cfgOdo.len);
  Serial.printf("ntp_server       : %s\n", cfgNtp.length() ? cfgNtp.c_str() : "(leer = kein Zeitabgleich)");
  Serial.printf("timezone         : %s\n", cfgTz.c_str());
  Serial.printf("demo_duration_ms : %lu\n", (unsigned long)cfgDemoMs);
  Serial.printf("demo_max_kmh     : %.0f\n", cfgDemoMaxKmh);
  Serial.println("-----------------------------------------");
}

// Gibt die aktuelle Konfiguration im config.txt-Format aus (zum Sichern und spaeteren Einfuegen mit "w"). ACHTUNG: enthaelt Passwoerter.
static void printConfigExport() {
  Serial.println("------ KONFIGURATION (zum Kopieren; Einfuegen mit w) ------");
  Serial.printf("profile=%s\nlanguage=%s\n", PROFILES[profIdx].name, L->code);
  Serial.printf("wifi_ssid=%s\nwifi_pass=%s\nwifi_ssid2=%s\nwifi_pass2=%s\n", cfgSsid.c_str(), cfgPass.c_str(), cfgSsid2.c_str(), cfgPass2.c_str());
  Serial.printf("wifi_keep=%d\n", cfgWifiKeep ? 1 : 0);
  Serial.printf("ap_fallback_tries=%d\n", (int)cfgApTries);
  Serial.printf("ap_enable=%d\nap_ssid=%s\nap_pass=%s\nap_channel=%d\n", cfgApOn ? 1 : 0, cfgApSsid.c_str(), cfgApPass.c_str(), cfgApChannel);
  Serial.printf("ota_enable=%d\nota_pass=%s\n", cfgOtaOn ? 1 : 0, cfgOtaPass.c_str());
  Serial.printf("obd_name=%s\n", cfgObdNames.c_str());
  if (cfgObdMac.length()) Serial.printf("obd_mac=%s\n", cfgObdMac.c_str());
  if (cfgBattKwh > 0) Serial.printf("battery_kwh=%g\n", cfgBattKwh);
  if (cfgConsKwh > 0) Serial.printf("consumption_kwh100=%g\n", cfgConsKwh);
  struct { const char *n; DidCfg *c; } ds[3] = {{"energy", &cfgEnergy}, {"cons", &cfgCons}, {"odo", &cfgOdo}};
  for (auto &d : ds) {
    if (!d.c->did.length()) continue;
    Serial.printf("%s_did=%s\n%s_hdr=%s\n%s_rx=%s\n%s_scale=%g\n%s_offset=%g\n%s_len=%d\n%s_signed=%d\n", d.n, d.c->did.c_str(), d.n, d.c->hdr.c_str(),
                  d.n, d.c->rx.c_str(), d.n, d.c->scale, d.n, d.c->offset, d.n, d.c->len, d.n, d.c->sign ? 1 : 0);
  }
  Serial.printf("ntp_server=%s\ntimezone=%s\ndemo_duration_ms=%lu\ndemo_max_kmh=%.0f\n", cfgNtp.c_str(), cfgTz.c_str(), (unsigned long)cfgDemoMs, cfgDemoMaxKmh);
  Serial.println("-----------------------------------------------------------");
}

// Speicher-Test (Konsole: n): Partitionstabelle, Flash-Groesse und ein Schreib-/Lesetest direkt ueber die ESP-IDF mit Fehlernamen
static void nvsSelfTest() {
  Serial.println("------------ SPEICHER-TEST (n) ------------");
  Serial.printf("Flash-Chip: %u KB, Modus %u, Takt %u MHz | Sketch %u KB\n", (unsigned)(ESP.getFlashChipSize() / 1024), (unsigned)ESP.getFlashChipMode(),
                (unsigned)(ESP.getFlashChipSpeed() / 1000000), (unsigned)(ESP.getSketchSize() / 1024));
  esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
  int n = 0;
  for (; it; it = esp_partition_next(it)) {
    const esp_partition_t *pt = esp_partition_get(it);
    Serial.printf("  Partition %-10s Typ %d/%d  Adresse 0x%06lx  Groesse %lu KB\n", pt->label, (int)pt->type, (int)pt->subtype, (unsigned long)pt->address, (unsigned long)(pt->size / 1024));
    n++;
  }
  esp_partition_iterator_release(it);
  if (n == 0) Serial.println("  (keine Partitionen gefunden)");
  esp_err_t e = nvs_flash_init();
  Serial.printf("nvs_flash_init: %s\n", esp_err_to_name(e));
  nvs_handle_t h;
  e = nvs_open("obd", NVS_READWRITE, &h);
  Serial.printf("nvs_open(obd): %s\n", esp_err_to_name(e));
  if (e == ESP_OK) {
    uint32_t v = 0;
    esp_err_t g = nvs_get_u32(h, "selftest", &v);
    Serial.printf("Vorheriger Testwert: %s (%lu)\n", esp_err_to_name(g), (unsigned long)v);
    uint32_t nv = (g == ESP_OK) ? v + 1 : 1;
    e = nvs_set_u32(h, "selftest", nv);
    Serial.printf("nvs_set_u32: %s\n", esp_err_to_name(e));
    e = nvs_commit(h);
    Serial.printf("nvs_commit: %s -> Testwert jetzt %lu (nach einem Neustart muss er um 1 hoeher sein)\n", esp_err_to_name(e), (unsigned long)nv);
    nvs_close(h);
  }
  nvs_stats_t st;
  if (nvs_get_stats(nullptr, &st) == ESP_OK) Serial.printf("NVS: belegt %u von %u Eintraegen, Namespaces %u\n", (unsigned)st.used_entries, (unsigned)st.total_entries, (unsigned)st.namespace_count);
  Serial.println("-------------------------------------------");
}

static void printStatus() {
  bool c = client && client->isConnected();
  char b1[12], b2[12], b3[12], b4[12];
  Serial.println("---------------- STATUS ----------------");
  Serial.printf("Version       : %s\n", FW_VERSION);
  Serial.printf("Profil        : %s\n", PROFILES[profIdx].name);
  Serial.printf("Debug-Level   : %d\n", (int)debugLevel);
  Serial.printf("BLE           : %s\n", c ? "verbunden" : "NICHT verbunden");
  Serial.printf("Adapter       : %s [%s]\n", devName.length() ? devName.c_str() : "-", devAddr.length() ? devAddr.c_str() : "-");
  if (c) Serial.printf("RSSI          : %d dBm\n", client->getRssi());
  Serial.printf("RX / TX       : %s / %s\n", rxUuid.length() ? rxUuid.c_str() : "-", txUuid.length() ? txUuid.c_str() : "-");
  Serial.printf("Verb.-Versuche: %lu\n", (unsigned long)connectAttempts);
  {
    String bs;
    if (batPct >= 0) bs = String("ERKANNT - ") + batPct + " % (" + String(batVolt, 2) + " V)";
    else bs = String("NICHT erkannt (Rohmessung ") + String(batRawV, 2) + " V, gueltig " + String(BAT_MIN_VALID_V, 1) + "-" + String(BAT_MAX_VALID_V, 1) + " V)";
    Serial.printf("Board-Akku    : %s\n", bs.c_str());
    Serial.printf("Helligkeit    : %d %% (gespeichert: %d %%)\n", blPct, blSaved);
  }
  Serial.printf("Konfiguration : Quelle %s | Demo %lu ms, max %.0f km/h\n", cfgSource.c_str(), (unsigned long)cfgDemoMs, cfgDemoMaxKmh);
  Serial.printf("RTC           : %s\n", rtcState.c_str());
  Serial.printf("WLAN          : %s\n", wifiState.c_str());
  Serial.printf("WLAN-Netz     : %s (%s)\n", wifiSsidCur[0] ? wifiSsidCur : "-", wifiActive ? "aktiv" : "inaktiv");
  if (apWanted()) Serial.printf("Eigener AP    : %s%s '%s' | IP %s | Clients %d | Kanal %d\n", apOk ? "aktiv" : "NICHT aktiv", cfgApOn ? "" : " (Notfall: kein WLAN erreichbar)", cfgApSsid.c_str(),
                             apOk ? WiFi.softAPIP().toString().c_str() : "-", apOk ? (int)WiFi.softAPgetStationNum() : 0, cfgApChannel);
  if (cfgSsid.length() || cfgSsid2.length()) {
    Serial.printf("  Netz 1      : %s\n", cfgSsid.length() ? cfgSsid.c_str() : "(nicht konfiguriert)");
    Serial.printf("  Netz 2      : %s\n", cfgSsid2.length() ? cfgSsid2.c_str() : "(nicht konfiguriert)");
    Serial.printf("  Zuletzt     : %s | letzte IP %s | letzte Signalstaerke %d dBm\n", wifiNetUsed ? (String("Netz ") + wifiNetUsed).c_str() : "noch kein Netz genutzt", wifiIp.c_str(), wifiRssi);
    Serial.printf("  Versuche    : %lu (erfolgreich: %lu)\n", (unsigned long)wifiAttempts, (unsigned long)wifiOkCount);
    Serial.printf("  Letzter Fehler: %s\n", wifiLastErr.c_str());
  }
  Serial.printf("Uhrzeit       : %s | letzter Abgleich: %s\n", timeSynced ? "per NTP synchronisiert" : "nicht synchronisiert", lastSyncStr.c_str());
  Serial.printf("Anfragen      : ok=%lu fehler=%lu\n", (unsigned long)reqOk, (unsigned long)reqFail);
  Serial.printf("Werte         : speed=%s soc=%s tOut=%s tBat=%s\n", fmtF(veh.speed, b1), fmtF(veh.soc, b2),
                fmtF(veh.tOut, b3), fmtF(veh.tBat, b4));
  Serial.println("----------------------------------------");
}

static void printHelp() {
  Serial.println("Konsolen-Befehle: 0..3 Debug-Level | s Status | r BLE-Reconnect | k Konfiguration anzeigen | w Konfiguration einspielen | e Konfiguration exportieren | n Speichertest | x Konfiguration loeschen | m Touch-Kalibrierung | p Probe | t Terminal | h Hilfe");
  Serial.println("                  k Konfiguration zeigen | w Konfiguration schreiben (Ende: Zeile mit \".\") | x gespeicherte Konfiguration loeschen");
  Serial.println("                  c RTC-Diagnose | i I2C-Scan | p OBD-Diagnose (Probe) | t Adapter-Terminal (Ende: Zeile \".\")");
}

static void printBanner() {
  Serial.println();
  Serial.printf("=== ESPulse V%s - Debug-Konsole ===\n", FW_VERSION);
  Serial.printf("Profil: %s | Filter: '%s' | MAC: %s | Debug-Level: %d\n", PROFILES[profIdx].name,
                cfgObdNames.c_str(), cfgObdMac.length() ? cfgObdMac.c_str() : "(egal)", (int)debugLevel);
  printHelp();
}

static bool obdPauseBegin() {
  obdPause = true;
  uint32_t t0 = millis();
  while (!obdIdle && millis() - t0 < 4000) delay(10);
  return obdIdle;
}
static void obdPauseEnd() { curHdr = ""; curProto = ""; obdPause = false; }

static bool adapterReady() { return client && client->isConnected() && txChar; }

// Diagnose (Konsolenbefehl 'p'): zeigt rohe Antworten, welche Steuergeraete antworten und welche PIDs es gibt.
// Am Ende steht eine kompakte ZUSAMMENFASSUNG, die man einfach kopieren kann.
static void obdProbe() {
  if (!adapterReady()) { Serial.println("[PROBE] Kein Adapter verbunden."); return; }
  if (!obdPauseBegin()) { Serial.println("[PROBE] Abfrage-Task liess sich nicht anhalten."); return; }
  auto cmd = [](const char *c, uint32_t to) -> String {
    String r = elm(c, to, false);
    Serial.printf("  %-9s -> %s%s\n", c, r.length() ? r.c_str() : "(keine Antwort)", lastTimeout ? "  [TIMEOUT]" : "");
    return r;
  };
  String sum;
  auto note = [&](const String &t) { sum += t + "\n"; };
  auto cut = [](const String &t) { return t.length() > 110 ? t.substring(0, 110) + " ..." : t; };

  Serial.println("=============== OBD-DIAGNOSE ===============");
  Serial.println("Dauert ca. 40 s, die Anzeige steht solange. Fahrzeug dafuer einschalten (Zuendung an / READY).");
  String v = cmd("ATRV", 1500);
  float volt = v.toFloat();
  String id = cmd("ATI", 1500);
  note(String("Version: ") + FW_VERSION + " | Profil: " + PROFILES[profIdx].name);
  note("Bordspannung: " + v);
  note("Adapter: " + id);
  cmd("ATE0", 1000); cmd("ATL0", 1000); cmd("ATS1", 1000); cmd("ATH1", 1000);       // Header an: zeigt, wer antwortet

  Serial.println("-- Automatische Protokollsuche + Standardabfrage --");
  cmd("ATSP0", 1000);
  String r0 = cmd("0100", 12000);
  String dp = cmd("ATDP", 1500);
  note("Protokoll: " + dp);
  note("0100 (auto): " + cut(r0));
  bool stdOk = r0.indexOf("41 00") >= 0;
  if (stdOk) {
    Serial.println("-- Unterstuetzte Standard-PIDs (Mode 01) --");
    const char *pids[] = {"0120", "0140", "0160", "010D", "0146", "015B"};
    for (const char *pid : pids) note(String(pid) + ": " + cut(cmd(pid, 2000)));
  }

  Serial.println("-- MEB-Test (VW ID.3 / Cupra Born): Protokoll 7 = CAN 29 Bit, Header 17FC007B --");
  cmd("ATSP7", 1000); cmd("ATCAF1", 1000);
  String rh = cmd("ATSH17FC007B", 1000);
  note("MEB ATSH17FC007B: " + rh);
  if (rh.indexOf("OK") < 0) { cmd("ATCP17", 1000); cmd("ATSHFC007B", 1000); }
  cmd("ATCM00000000", 1000); cmd("ATCF00000000", 1000);                     // alle Antwort-IDs durchlassen
  note("MEB CAF1 22028C: " + cut(cmd("22028C", 2500)));
  note("MEB CAF1 22F40D: " + cut(cmd("22F40D", 2500)));
  cmd("ATCAF0", 1000);
  note("MEB CAF0 22028C: " + cut(cmd("22028C", 2500)));
  note("MEB CAF0 0322028C55555555: " + cut(cmd("0322028C55555555", 2500)));
  cmd("ATCAF1", 1000);
  cmd("ATSH00000746", 1000);
  note("MEB 746 222609: " + cut(cmd("222609", 2500)));
  cmd("ATCP00", 1000);

  Serial.println("-- Test an einzelnen Steuergeraeten (CAN 11 Bit, UDS: Fahrgestellnummer F190, an 7E0 auch Mode 01) --");
  cmd("ATSP6", 1000); cmd("ATCAF1", 1000);
  static const char *hdrs[] = {"7E0", "7E1", "7E2", "7E3", "7E4", "7E5", "7E6", "7E7", "710", "713", "714"};
  String answering;
  for (const char *h : hdrs) {
    elm(String("ATSH") + h, 1000, false);
    Serial.printf(" Adresse %s:\n", h);
    if (String(h) == "7E0") note(String("7E0 0100: ") + cut(cmd("0100", 1500)));
    String r = cmd("22F190", 1500);
    bool ans = r.length() && !lastTimeout && r.indexOf("NO DATA") < 0 && r.indexOf("UNABLE") < 0 && r.indexOf("ERROR") < 0;
    if (ans) { answering += String(h) + " "; note(String(h) + " 22F190: " + cut(r)); }
  }
  note("Antwortende Adressen (VIN-Test): " + (answering.length() ? answering : String("keine")));

  elm("ATCP00"); elm("ATSH7DF"); elm("ATAR"); elm("ATH0"); elm("ATS0"); elmApplyProfile();   // Normalbetrieb wiederherstellen
  Serial.println("---------------------------------------------");
  if (volt > 0 && volt < 13.0f) Serial.println("Hinweis: Bordspannung unter 13 V - das Fahrzeug ist vermutlich nicht eingeschaltet/READY oder schlaeft.");
  if (!stdOk) Serial.println("Hinweis: Auf 0100 antwortet kein Steuergeraet (Standard-OBD). Entweder ist das Fahrzeug aus bzw. schlaeft, oder es nutzt nur herstellerspezifische Abfragen (UDS).");
  Serial.println("----- ZUSAMMENFASSUNG (bitte diesen Block kopieren und senden) -----");
  {
    int pos = 0;
    while (pos < (int)sum.length()) {                          // zeilenweise, damit nichts abgeschnitten wird
      int e = sum.indexOf('\n', pos);
      if (e < 0) e = sum.length();
      Serial.println(sum.substring(pos, e));
      pos = e + 1;
      delay(5);
    }
  }
  Serial.println("--------------------------------------------------------------------");
  Serial.println("Abfragen laufen jetzt wieder.");
  Serial.println("=============================================");
  Serial.flush();
  obdPauseEnd();
}

static String cmdLine; static uint32_t cmdLastMs = 0;

static void runCommand(char c) {
  if (c >= '0' && c <= '3') { debugLevel = c - '0'; Serial.printf("[DBG] Debug-Level = %d\n", c - '0'); }
  else if (c == 's' || c == 'S') printStatus();
  else if (c == 'r' || c == 'R') { forceReconnect = true; Serial.println("[DBG] Reconnect angefordert"); }
  else if (c == 'k' || c == 'K') printConfig();
  else if (c == 'w' || c == 'W') {
    cfgPaste = true; cfgPasteBuf = ""; cfgLine = "";
    Serial.println("[CFG] Einfuegemodus: ersetzt die GESAMTE gespeicherte Konfiguration. Zeilen im Format schluessel=wert senden, beenden mit einer Zeile, die nur \".\" enthaelt.");
    Serial.println("[CFG] Einzelne Werte ergaenzen: einfach eine Zeile schluessel=wert senden (ohne w), die uebrige Konfiguration bleibt erhalten.");
    Serial.println("[CFG] Schluessel: profile, language, wifi_ssid, wifi_pass, wifi_ssid2, wifi_pass2, ap_enable, ap_ssid, ap_pass, ap_channel, ota_enable, ota_pass, obd_name, obd_mac, battery_kwh, consumption_kwh100, ntp_server, timezone, demo_duration_ms, demo_max_kmh, energy_*/cons_*/odo_* (did, hdr, rx, scale, offset, len, signed)");
    Serial.println("[CFG] Die komplette Konfiguration kann auf einmal eingefuegt werden (Kommentare und Leerzeilen werden uebersprungen).");
    Serial.println("[CFG] (Serial Monitor: Zeilenende \"Neue Zeile\" einstellen)");
  }
  else if (c == 'e' || c == 'E') printConfigExport();
  else if (c == 'n' || c == 'N') nvsSelfTest();
  else if (c == 'x' || c == 'X') {
    cfgNvsClear();
    Serial.println("[CFG] Gespeicherte Konfiguration geloescht (gilt ab dem naechsten Start)");
  }
  else if (c == 'm' || c == 'M') { calStep = 1; calAskMs = millis(); Serial.println("Touch-Kalibrierung gestartet: die drei Kreuze nacheinander antippen"); }
  else if (c == 'p' || c == 'P') obdProbe();
  else if (c == 't' || c == 'T') {
    if (!adapterReady()) Serial.println("[TERM] Kein Adapter verbunden.");
    else if (!obdPauseBegin()) Serial.println("[TERM] Abfrage-Task liess sich nicht anhalten.");
    else {
      termMode = true; termLine = "";
      Serial.println("[TERM] Terminalmodus: AT- und OBD-Befehle zeilenweise senden (z.B. ATRV, 0100, 010D), beenden mit einer Zeile \".\".");
      Serial.println("[TERM] (Serial Monitor: Zeilenende \"Neue Zeile\" einstellen)");
    }
  }
  else if (c == 'c' || c == 'C') rtcDump();
  else if (c == 'i' || c == 'I') i2cRescan();
  else if (c == 'h' || c == 'H' || c == '?') { printBanner(); }
}

// Schluessel einer Zeile "key=value" (klein geschrieben)
static String cfgKeyOf(const String &line) {
  int eq = line.indexOf('=');
  String k = eq > 0 ? line.substring(0, eq) : line;
  k.trim(); k.toLowerCase();
  return k;
}

// Fuegt Zeilen "key=value" in eine bestehende Konfiguration ein: vorhandene Schluessel werden ersetzt, neue angehaengt.
static String cfgMerge(const String &existing, const String &add) {
  String out; int pos = 0;
  while (pos < (int)existing.length()) {
    int e = existing.indexOf('\n', pos); if (e < 0) e = existing.length();
    String ln = existing.substring(pos, e); pos = e + 1; ln.trim();
    if (!ln.length()) continue;
    String k = cfgKeyOf(ln); bool replaced = false; int p2 = 0;
    while (p2 < (int)add.length() && !replaced) {
      int e2 = add.indexOf('\n', p2); if (e2 < 0) e2 = add.length();
      String al = add.substring(p2, e2); p2 = e2 + 1; al.trim();
      if (al.length() && cfgKeyOf(al) == k) replaced = true;
    }
    if (!replaced) out += ln + "\n";
  }
  out += add;
  return out;
}

static void cfgSetLine(String l) {
  l.trim();
  String key = cfgKeyOf(l);
  if (applyConfigText(l, "Konsole") < 1) { Serial.println("[CFG] Nicht gespeichert: Schluessel unbekannt oder Wert ungueltig (siehe Meldung darueber)"); return; }
  String existing; cfgFromNvs(existing);
  String merged = cfgMerge(existing, l + "\n");
  if (!cfgWriteFlash(merged)) { Serial.println("[CFG] FEHLER: Wert konnte nicht gespeichert werden"); return; }
  cfgSource = "config.h + Konsole";
  bool secret = key.indexOf("pass") >= 0;
  Serial.printf("[CFG] Gespeichert: %s=%s (Konfiguration jetzt %u Zeichen).\n", key.c_str(), secret ? "***" : l.substring(l.indexOf('=') + 1).c_str(), (unsigned)merged.length());
}

static void handleConsoleLine(String l) {
  l.trim();
  if (l.length() == 0) return;
  if (l.indexOf('=') > 0) { cfgSetLine(l); return; }
  if (l.length() == 1) { runCommand(l[0]); return; }
  Serial.printf("[CMD] Unbekannter Befehl '%s' - Einzelbuchstaben: h = Hilfe; Konfigurationswert: schluessel=wert\n", l.c_str());
}

static void serialCommands() {
  // Monitor neu geoeffnet? -> Banner und Status erneut ausgeben (sonst gehen die Startmeldungen verloren)
  static bool wasUp = false;
  bool up = (bool)Serial;
  if (up && !wasUp) { printBanner(); printStatus(); }
  wasUp = up;

  while (Serial.available()) {
    char c = (char)Serial.read();

    if (termMode) {                                            // Terminalmodus: Zeilen direkt an den Adapter senden
      if (c == '\r') continue;
      if (c != '\n') { termLine += c; continue; }
      String l = termLine; l.trim(); termLine = "";
      if (l.length() == 0) continue;
      if (l == "." || !adapterReady()) {
        termMode = false; obdPauseEnd();
        Serial.println(l == "." ? "[TERM] Terminalmodus beendet, Abfragen laufen wieder." : "[TERM] Adapter nicht mehr verbunden - Terminalmodus beendet.");
        continue;
      }
      String r = elm(l, 5000, false);
      Serial.printf("[TERM] > %s\n[TERM] < %s%s\n", l.c_str(), r.length() ? r.c_str() : "(keine Antwort)", lastTimeout ? "  [TIMEOUT]" : "");
      continue;
    }

    if (cfgPaste) {                                            // Einfuegemodus: Zeilen sammeln bis zu einer Zeile mit "."
      if (c == '\r') continue;
      if (c != '\n') { cfgLine += c; continue; }
      String l = cfgLine; l.trim(); cfgLine = "";
      if (l != ".") { if (l.length() && l[0] != '#' && l[0] != ';') cfgPasteBuf += l + "\n"; continue; }   // Kommentare/Leerzeilen sparen Platz
      cfgPaste = false;
      if (cfgWriteFlash(cfgPasteBuf)) {
        int a = applyConfigText(cfgPasteBuf, "Konsole");
        cfgSource = "config.h + Konsole";
        Serial.printf("[CFG] Gesamte Konfiguration ersetzt und gespeichert (%u Zeichen, %d Wert(e) uebernommen). WLAN/AP gelten ab dem naechsten Versuch, Demo-Werte ab dem naechsten Start.\n", (unsigned)cfgPasteBuf.length(), a);
        printConfig();                                          // zeigt, was tatsaechlich aktiv ist
      } else {
        Serial.println("[CFG] FEHLER: Konfiguration konnte nicht im NVS-Speicher abgelegt werden");
      }
      continue;
    }

    // Normalmodus: Zeile sammeln. "schluessel=wert" setzt/ergaenzt einen Wert (wird gespeichert), ein einzelner Buchstabe ist ein Befehl.
    if (c == '\r') continue;
    if (c != '\n') { cmdLine += c; cmdLastMs = millis(); continue; }
    String l = cmdLine; cmdLine = "";
    handleConsoleLine(l);
  }
  if (cmdLine.length() == 1 && millis() - cmdLastMs > 300) { String l = cmdLine; cmdLine = ""; handleConsoleLine(l); }   // Monitor ohne Zeilenende: Einzelbuchstabe nach kurzer Pause
}

static void obdTask(void *) {
  NimBLEDevice::init("OBD-Dash");
  dbg(1, "BLE", "NimBLE-Stack gestartet");
  int round = 0, fail = 0, noSigLogged = -1;
  uint32_t lastStatus = 0;
  for (;;) {
    if (forceReconnect) {
      forceReconnect = false;
      if (client && client->isConnected()) {
        dbg(1, "BLE", "Manueller Reconnect - trenne Verbindung");
        client->disconnect();
        vTaskDelay(pdMS_TO_TICKS(500));
      }
    }
    if (obdPause) { obdIdle = true; vTaskDelay(pdMS_TO_TICKS(20)); continue; }   // Diagnose/Terminal aktiv
    obdIdle = false;
    if (!client || !client->isConnected()) {
      veh.speed = NAN; veh.soc = NAN; veh.tOut = NAN; veh.tBat = NAN; veh.energy = NAN; veh.cons = NAN; veh.odo = NAN;
      if (!bleConnect()) {
        dbg(1, "BLE", "Neuer Versuch in 1 s ...");
        vTaskDelay(pdMS_TO_TICKS(1000));
      } else {
        fail = 0;
      }
      continue;
    }
    {
      static uint32_t lastAux = 0;                                 // fuer die grosse Statusanzeige: RSSI und Bordspannung auffrischen
      if (millis() - lastAux > 5000) {
        lastAux = millis();
        bleRssi = client->getRssi();
        float f = elm("ATRV", 1000).toFloat();
        if (f > 5.0f && f < 20.0f) adapterVolt = f;
      }
    }
    if (appliedProf != profIdx) elmApplyProfile();               // Profil per Taste gewechselt
    const Profile &P = PROFILES[profIdx];
    bool any = false, ok = false;
    float v;
    if (P.speed.cmd) { any = true; if (query(0, P.speed, v)) { veh.speed = v; ok = true; } }
    const Sig *s; volatile float *dst; int idx;
    static char eC[8], eE[8], eH[12], eR[12], cC[8], cE[8], cH[12], cR[12];
    static char oC[8], oE[8], oH[12], oR[12];
    static Sig sEnergy, sCons, sOdo; static String eKey, cKey, oKey;
    { String k1 = cfgEnergy.did + cfgEnergy.hdr + cfgEnergy.rx, k2 = cfgCons.did + cfgCons.hdr + cfgCons.rx;
      if (k1 != eKey) { eKey = k1; sEnergy = buildSig(cfgEnergy, fEnergyCfg, eC, eE, eH, eR); }
      if (k2 != cKey) { cKey = k2; sCons = buildSig(cfgCons, fConsCfg, cC, cE, cH, cR); }
      String k3 = cfgOdo.did + cfgOdo.hdr + cfgOdo.rx;
      if (k3 != oKey) { oKey = k3; sOdo = buildSig(cfgOdo, fOdoCfg, oC, oE, oH, oR); } }
    const Sig *odoSig = P.odo.cmd ? &P.odo : &sOdo;                 // Kilometerstand: Profil, sonst Konfiguration
    static Sig none = {nullptr, nullptr, nullptr, nullptr, nullptr};
    const Sig *tBatSig = (tBatAltOn && P.tBatAlt.cmd) ? &P.tBatAlt : &P.tBat;
    // Protokoll einer Abfrage: 3-stellige Header (oder keiner = Standard 7DF) liegen bei Protokoll "7"-Profilen auf 11-Bit-CAN ("6")
    auto protoOf = [&](const Sig &x) -> char {
      String h = x.hdr ? x.hdr : "7DF";
      return (h.length() == 3 && String(P.proto) == "7") ? '6' : P.proto[0];
    };
    const char prim = P.speed.cmd ? protoOf(P.speed) : 0;      // Protokoll der Geschwindigkeitsabfrage = Hauptprotokoll (schnell, jede Runde)
    auto isSlow = [&](const Sig &x) { return prim && x.cmd && protoOf(x) != prim; };   // andere Protokolle: gesammelt und selten (Umschalten kostet Zeit)
    switch (round++ % 5) {
      case 0:  s = &P.soc;  dst = &veh.soc;  idx = 1; break;
      case 1:  s = &P.tOut; dst = &veh.tOut; idx = 2; break;
      case 3:  s = &sEnergy; dst = &veh.energy; idx = 4; break;
      case 4:  s = &sCons;   dst = &veh.cons;   idx = 5; break;
      default: s = tBatSig; dst = &veh.tBat; idx = 3; break;
    }
    if (isSlow(*s)) s = &none;
    auto altCheck = [&](bool good) {
      if (good) { tBatFails = 0; return; }
      if (P.tBatAlt.cmd && ++tBatFails >= 4) {                  // Akkutemperatur: nach 4 Fehlschlaegen zwischen Haupt- und Ersatzabfrage wechseln
        tBatAltOn = !tBatAltOn; tBatFails = 0;
        dbg(1, "OBD", "Akkutemperatur: wechsle auf %s-Abfrage (%s)", tBatAltOn ? "Ersatz" : "Haupt", tBatAltOn ? P.tBatAlt.cmd : P.tBat.cmd);
      }
    };
    if (s->cmd) {
      if (idx < 4) any = true;
      if (query(idx, *s, v)) { *dst = v; ok = true; if (idx == 3) altCheck(true); }
      else if (idx == 3) altCheck(false);
    }
    {                                                           // seltene Abfragen auf dem anderen Protokoll, alle in einem Durchgang
      static uint32_t lastSlow = 0;
      struct SlowE { const Sig *s; volatile float *d; int idx; };
      SlowE se[6] = {{&P.soc, &veh.soc, 1}, {&P.tOut, &veh.tOut, 2}, {tBatSig, &veh.tBat, 3}, {&sEnergy, &veh.energy, 4}, {&sCons, &veh.cons, 5}, {odoSig, &veh.odo, 6}};
      bool anySlow = false, anyMissing = false;
      for (auto &e : se) if (isSlow(*e.s)) { anySlow = true; if (isnan(*e.d) && e.idx != 6) anyMissing = true; }
      if (anySlow && millis() - lastSlow > (anyMissing ? 6000u : 15000u)) {
        lastSlow = millis();
        for (auto &e : se) {
          if (!isSlow(*e.s)) continue;
          if (e.idx < 4) any = true;
          if (query(e.idx, *e.s, v)) { *e.d = v; ok = true; if (e.idx == 3) altCheck(true); }
          else if (e.idx == 3) altCheck(false);
        }
      }
    }
    if (odoSig->cmd && !isSlow(*odoSig)) {                       // Kilometerstand auf dem Hauptprotokoll: selten abfragen (aendert sich langsam)
      static uint32_t lastOdo = 0;
      if (millis() - lastOdo > (isnan(veh.odo) ? 5000u : 30000u)) {
        lastOdo = millis();
        if (query(6, *odoSig, v)) { veh.odo = v; ok = true; }
      }
    }
    if (!any) {
      if (noSigLogged != profIdx) {
        dbg(2, "OBD", "Profil '%s' definiert keine Abfragen (Platzhalter) - nichts zu tun", P.name);
        noSigLogged = profIdx;
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (ok) { variantLocked = true; variantFail = 0; }
    else if (P.meb && !variantLocked && ++variantFail >= 6) {    // MEB: ohne Antwort nacheinander andere Kommando-Varianten probieren
      variantFail = 0;
      cmdVariant = (cmdVariant + 1) % 3;
      curHdr = "";
      elmv(cmdVariant == 0 ? "ATCAF1" : "ATCAF0", 1000, true);
      dbg(1, "OBD", "Keine Antwort - wechsle Kommando-Variante auf %d (%s)", cmdVariant,
          cmdVariant == 0 ? "CAF1, Klartext" : cmdVariant == 1 ? "CAF0, Klartext" : "CAF0, mit PCI-Byte und Auffuellen");
    }
    fail = ok ? 0 : fail + 1;
    if (fail > 30) {
      dbg(1, "OBD", "30 Zyklen ohne gueltige Antwort - trenne Verbindung und starte neu");
      client->disconnect();
      fail = 0;
    }
    if (millis() - lastStatus > 10000) {
      lastStatus = millis();
      char b1[12], b2[12], b3[12], b4[12];
      dbg(1, "OBD", "Status: Profil %s | RSSI %d dBm | Anfragen ok=%lu fehler=%lu | speed=%s soc=%s tOut=%s tBat=%s | WLAN: %s",
          PROFILES[profIdx].name, client->getRssi(), (unsigned long)reqOk, (unsigned long)reqFail,
          fmtF(veh.speed, b1), fmtF(veh.soc, b2), fmtF(veh.tOut, b3), fmtF(veh.tBat, b4), wifiState.c_str());
    }
  }
}

// ============================================================
//  BOARD-FUNKTIONEN: Akku-Messung, RTC (PCF85063), Touch, Helligkeitsdialog
//  Quellen: Waveshare-Wiki (01_ADC_Test, 02_I2C_PCF85063) und V2-Pinbelegung
// ============================================================
static SemaphoreHandle_t i2cMux = nullptr;       // schuetzt I2C-Zugriffe aus mehreren Tasks
static volatile bool dimOpen = false;            // Helligkeitsdialog offen (modal)
static volatile uint32_t dimUntil = 0;           // schliesst, sobald millis() diesen Wert erreicht

static int i2cScan(TwoWire &w, const char *name) {
  int n = 0; String s;
  for (uint8_t a = 1; a < 127; a++) {
    w.beginTransmission(a);
    if (w.endTransmission() == 0) { char t[8]; snprintf(t, sizeof t, "0x%02X ", a); s += t; n++; }
  }
  dbg(2, "I2C", "%s: %d Geraet(e): %s", name, n, n ? s.c_str() : "-");
  return n;
}

// ---------------- Helligkeit (Backlight per PWM), in Prozent ----------------
// Das Backlight geht nie ganz aus: Mindesthelligkeit BL_MIN_PCT und PWM-Mindestwert BL_MIN_DUTY.
static void backlightApply(uint8_t pct) {
  float f = (pct - BL_MIN_PCT) / (100.0f - BL_MIN_PCT);                // Regler 0..100 % ueberstreicht genau den nutzbaren PWM-Bereich
  f = constrain(f, 0.0f, 1.0f);
  int duty = BL_MIN_DUTY + (int)lroundf((255 - BL_MIN_DUTY) * f * f);   // leicht gekruemmte Kennlinie (Augenempfindlichkeit)
  duty = constrain(duty, BL_MIN_DUTY, 255);
  if (BL_INVERT) duty = 255 - duty;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(LCD_BL, duty);
#else
  ledcWrite(0, duty);
#endif
}

static void backlightSet(int pct) {
  pct = constrain(pct, BL_MIN_PCT, 100);
  if (pct == blPct) return;
  blPct = (uint8_t)pct;
  blChangedAt = millis();
  backlightApply(blPct);
}

static void backlightBegin() {
  Preferences p;
  p.begin("obd", true);
  int v = p.getUChar("blp", 100);                          // zuletzt gespeicherte Helligkeit in %
  p.end();
  blPct = (uint8_t)constrain(v, BL_MIN_PCT, 100);
  blSaved = blPct;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(LCD_BL, BL_FREQ, 8);
#else
  ledcSetup(0, BL_FREQ, 8); ledcAttachPin(LCD_BL, 0);
#endif
  backlightApply(blPct);
  dbg(1, "BL", "Gespeicherte Helligkeit geladen: %d %%, Pin GPIO%d%s", blPct, LCD_BL, BL_INVERT ? ", invertiert" : "");
}

static void speedStyleLoad() {
  Preferences p;
  if (!p.begin("obd", true)) return;
  int v = p.getUChar("sty", 0);
  p.end();
  speedStyle = (uint8_t)((v >= 0 && v < SPEED_STYLE_COUNT) ? v : 0);
}
static void speedStyleSave() {
  Preferences p;
  if (!p.begin("obd", false)) { dbg(1, "UI", "FEHLER: Speicher (NVS) nicht verfuegbar - Tacho-Ansicht nicht gespeichert"); return; }
  p.putUChar("sty", speedStyle);
  p.end();
}

static void backlightSave() {
  if (blSaved == blPct) return;                            // nichts geaendert -> Flash schonen
  Preferences p;
  if (!p.begin("obd", false)) { dbg(1, "BL", "FEHLER: Speicher (NVS) nicht verfuegbar - Helligkeit nicht gespeichert"); return; }
  p.putUChar("blp", blPct);
  p.end();
  blSaved = blPct;
  dbg(1, "BL", "Helligkeit gespeichert: %d %%", blPct);
}

// Speichert auch dann, wenn das Schliessen des Dialogs nicht erkannt wurde: 1,5 s nach der letzten Aenderung
static void backlightSaveIfIdle() {
  if (blSaved != blPct && millis() - blChangedAt > 1500) backlightSave();
}

// ---------------- Touch (AXS15231B, I2C 0x3B) ----------------
static bool touchRead(uint16_t &x, uint16_t &y) {
  static const uint8_t cmd[8] = {0xB5, 0xAB, 0xA5, 0x5A, 0x00, 0x00, 0x00, 0x08};
  uint8_t b[8];
  bool ok = false;
  if (xSemaphoreTake(i2cMux, pdMS_TO_TICKS(20)) != pdTRUE) return false;
  Wire1.beginTransmission(TOUCH_ADDR);
  Wire1.write(cmd, sizeof cmd);
  if (Wire1.endTransmission() == 0 && Wire1.requestFrom((uint8_t)TOUCH_ADDR, (uint8_t)8) == 8) {
    for (int i = 0; i < 8; i++) b[i] = Wire1.read();
    ok = true;
  }
  xSemaphoreGive(i2cMux);
  if (!ok || b[1] == 0 || b[1] > 5) return false;         // b[1] = Anzahl Beruehrungspunkte
  x = ((uint16_t)(b[2] & 0x0F) << 8) | b[3];
  y = ((uint16_t)(b[4] & 0x0F) << 8) | b[5];
  return true;
}

// ---------------- Touch-Kalibrierung ----------------
// Drei Kreuze antippen (unten links, unten rechts, oben links). Daraus folgen waagerechte Achse, Spiegelung und Skalierung;
// gespeichert im Flash (NVS), damit keine Annahmen ueber die Touch-Ausrichtung noetig sind.
static const int CAL_PX[3] = {22, 618, 40};
static const int CAL_PY[3] = {161, 161, 20};
static int calRawX[3], calRawY[3];
static bool calOk = false;
static int calAx = 0;                          // 0 = Touch-X ist waagerecht, 1 = Touch-Y
static float calH0 = 0, calHs = 1, calV0 = 0, calVs = 1;   // logisch = Position(Ziel) + (roh - roh0) * Faktor

static void touchCalLoad() {
  Preferences p;
  if (!p.begin("obd", true)) return;
  if (p.getUChar("tc_ok", 0) == 1) {
    calAx = p.getUChar("tc_ax", 0); calH0 = p.getFloat("tc_h0", 0); calHs = p.getFloat("tc_hs", 1);
    calV0 = p.getFloat("tc_v0", 0); calVs = p.getFloat("tc_vs", 1);
    calOk = true;
  }
  p.end();
  dbg(1, "TCH", "Touch-Kalibrierung: %s", calOk ? "aus Flash geladen" : "keine (Standardannahmen, Konsole: m)");
}

static bool touchCalCompute() {
  int dh0 = abs(calRawX[0] - calRawX[1]), dh1 = abs(calRawY[0] - calRawY[1]);
  int ax = dh0 >= dh1 ? 0 : 1;
  float rh0 = ax == 0 ? calRawX[0] : calRawY[0], rh1 = ax == 0 ? calRawX[1] : calRawY[1];
  float rvA = ax == 0 ? calRawY[0] : calRawX[0], rvC = ax == 0 ? calRawY[2] : calRawX[2];
  if (fabsf(rh1 - rh0) < 100 || fabsf(rvC - rvA) < 30) {
    dbg(0, "TCH", "Kalibrierung unbrauchbar (Weg waagerecht %.0f, senkrecht %.0f) - bitte wiederholen (Konsole: m)", fabsf(rh1 - rh0), fabsf(rvC - rvA));
    return false;
  }
  calAx = ax; calH0 = rh0; calHs = (CAL_PX[1] - CAL_PX[0]) / (rh1 - rh0);
  calV0 = rvA; calVs = (CAL_PY[2] - CAL_PY[0]) / (rvC - rvA);
  calOk = true;
  Preferences p;
  if (p.begin("obd", false)) {
    p.putUChar("tc_ok", 1); p.putUChar("tc_ax", ax); p.putFloat("tc_h0", calH0); p.putFloat("tc_hs", calHs);
    p.putFloat("tc_v0", calV0); p.putFloat("tc_vs", calVs); p.end();
  }
  dbg(0, "TCH", "Kalibrierung gespeichert: waagerecht = Touch-%c, Faktor %.3f, senkrecht Faktor %.3f", ax == 0 ? 'X' : 'Y', calHs, calVs);
  return true;
}

// Rohwerte -> logische Position (lx 0..639, ly 0..171). Ohne Kalibrierung: Standardannahmen mit TAP_MIRROR_X/Y.
static void mapTouch(int rx, int ry, int hAxGuess, int &lx, int &ly);

// Native Panel-Koordinate (lange Achse 0..639) -> horizontale Position im Querformat-Layout
static int touchToLogicalX(uint16_t nativeLong) {
  int lx = FLIP_180 ? (LW - 1 - (int)nativeLong) : (int)nativeLong;
  return TOUCH_INVERT ? (LW - 1 - lx) : lx;
}

static void mapTouch(int rx, int ry, int hAxGuess, int &lx, int &ly) {
  if (calOk) {
    int rh = calAx == 0 ? rx : ry, rv = calAx == 0 ? ry : rx;
    lx = (int)lroundf(CAL_PX[0] + (rh - calH0) * calHs);
    ly = (int)lroundf(CAL_PY[0] + (rv - calV0) * calVs);
  } else {
    lx = touchToLogicalX(hAxGuess == 0 ? rx : ry);
    if (TAP_MIRROR_X) lx = LW - 1 - lx;
    int vv = hAxGuess == 0 ? ry : rx;
    ly = FLIP_180 ? (LH - 1 - vv) : vv;
    if (TOUCH_INVERT_Y) ly = LH - 1 - ly;
    if (TAP_MIRROR_Y) ly = LH - 1 - ly;
  }
}

// Helligkeit: Schieberegler im Dialog (Glühlampen-Symbol). Eigener Task mit 100 Hz.
// Filter: Median ueber 3 Messwerte, Ausreisser-Sperre.
static int stepPct(float raw, int cur) {
  float half = BRIGHT_STEP_PCT * 0.5f + 1.0f;               // Hysterese gegen Flackern
  if (fabsf(raw - cur) < half) return cur;
  int q = (int)lroundf(raw / BRIGHT_STEP_PCT) * BRIGHT_STEP_PCT;
  return constrain(q, BL_MIN_PCT, 100);                    // nie unter BL_MIN_PCT
}

static int med3(const int *h) { return max(min(h[0], h[1]), min(max(h[0], h[1]), h[2])); }

static void touchTask(void *) {
  bool down = false, touching = false, ignored = false, sliderGrab = false;
  uint32_t lastSeen = 0, tapStartMs = 0, lastTapMs = 0;
  int lastTapBand = 0;                                            // 1 = Statussymbol, 2 = Tacho (beide Tipps muessen im selben Bereich liegen)
  int maxMove = 0;
  int hx[3] = {0, 0, 0}, hy[3] = {0, 0, 0}, hn = 0, lastX = 0, lastY = 0;
  int sx = 0, sy = 0, startPct = 0, axis = -1;                  // axis: 0 = Touch-X, 1 = Touch-Y ist waagerecht (-1 = noch offen)
  int hAxLearned = -1;                                          // sicher erkannte waagerechte Achse (-1 = noch unbekannt); bleibt ueber alle Beruehrungen erhalten
  int maxSeenX = 0, maxSeenY = 0;                               // groesste bisher gemeldete Werte: die waagerechte Achse hat den groesseren Bereich (640 vs. 172)
  float fx = 0, fy = 0;
  for (;;) {
    uint16_t tx = 0, ty = 0;
    if (touchRead(tx, ty) && tx < 1000 && ty < 1000) {          // Rohwerte ausserhalb des Panels (z.B. 4095) verwerfen
      lastSeen = millis();
      if (!down) { down = true; hn = 0; touching = false; ignored = false; sliderGrab = false; axis = -1; tapStartMs = millis(); }
      if (hn >= 3 && (abs((int)tx - lastX) > 120 || abs((int)ty - lastY) > 120)) {   // unmoeglicher Sprung in 10 ms
        dbg(3, "TCH", "Ausreisser verworfen: x=%u y=%u", tx, ty);
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      lastX = tx; lastY = ty;
      hx[hn % 3] = tx; hy[hn % 3] = ty;
      hn++;
      if (hn >= 3) {
        int mx = med3(hx), my = med3(hy);                       // Median ueber die letzten 3 Messwerte
        maxSeenX = max(maxSeenX, mx); maxSeenY = max(maxSeenY, my);
        if (maxSeenX >= 180) hAxLearned = 0; else if (maxSeenY >= 180) hAxLearned = 1;   // nur die lange Panelachse (640) liefert Werte ueber 171
        if (!touching) {                                        // Startpunkt erst nach 3 stabilen Messwerten
          touching = true;
          fx = mx; fy = my; sx = mx; sy = my; startPct = blPct;
          tapStartMs = millis(); maxMove = 0;
          dbg(3, "TCH", "Touch Start: x=%d y=%d (max bisher x=%d y=%d), Start %d %%", mx, my, maxSeenX, maxSeenY, startPct);
        } else if (!ignored) {
          fx += (mx - fx) * 0.4f; fy += (my - fy) * 0.4f;       // Messrauschen glaetten
          int dX = (int)lroundf(fx) - sx, dY = (int)lroundf(fy) - sy;
          maxMove = max(maxMove, max(abs(dX), abs(dY)));
        }
        if (dimOpen) {                                          // Dialog offen (modal): jede Beruehrung steuert den Schieberegler ueber ihre waagerechte Position
          int hAx = (TOUCH_AXIS == 1) ? 0 : (TOUCH_AXIS == 2) ? 1 : (hAxLearned >= 0 ? hAxLearned : 1);
          int lx, ly;
          mapTouch(mx, my, hAx, lx, ly);
          if (!sliderGrab && lx >= DIM_SL_X0 - DIM_HIT_TOL && lx <= DIM_SL_X1 + DIM_HIT_TOL && (!calOk || abs(ly - DIM_SL_Y) <= DIM_HIT_TOL)) sliderGrab = true;   // nur Beruehrungen, die auf dem Regler beginnen
          if (!sliderGrab) { dbg(3, "TCH", "Regler: Beruehrung ausserhalb (lx=%d ly=%d) ignoriert", lx, ly); }
          else {
          float raw = BL_MIN_PCT + (lx - DIM_SL_X0) * (100.0f - BL_MIN_PCT) / (DIM_SL_X1 - DIM_SL_X0);
          backlightSet(stepPct(constrain(raw, (float)BL_MIN_PCT, 100.0f), blPct));
          dimUntil = millis() + DIM_CLOSE_MS;
          dbg(3, "TCH", "Regler: roh x=%d y=%d, lx=%d -> %d %%", mx, my, lx, (int)blPct);
          }
        }
      }
    } else if (down && millis() - lastSeen > 80) {
      if (!touching && !ignored && hn >= 1) {                   // sehr kurzer Tipp (weniger als 3 Messwerte): trotzdem als Tipp auswerten
        sx = lastX; sy = lastY; maxMove = 0; touching = true;
        maxSeenX = max(maxSeenX, sx); maxSeenY = max(maxSeenY, sy);
        if (maxSeenX >= 180) hAxLearned = 0; else if (maxSeenY >= 180) hAxLearned = 1;
        dbg(3, "TCH", "Kurzer Tipp mit %d Messwert(en): x=%d y=%d", hn, sx, sy);
      }
      if (calStep > 0) {                                                                    // Kalibrierung: Tipp auf das Zielkreuz aufnehmen
        if (touching && maxMove < 30) {
          calRawX[calStep - 1] = sx; calRawY[calStep - 1] = sy;
          dbg(1, "TCH", "Kalibrierung %d/3: roh x=%d y=%d", (int)calStep, sx, sy);
          calAskMs = millis();
          if (calStep >= 3) { calStep = 0; touchCalCompute(); } else calStep = calStep + 1;
        }
      }
      else if (dimOpen) { if (sliderGrab) dimUntil = millis() + DIM_CLOSE_MS; }                              // Loslassen: 2 s bis zum Schliessen
      else if (touching && !ignored && maxMove >= 20 && !statusBigHold) {                  // Wischen: senkrecht auf dem Tacho = Ansicht wechseln
        int hAx = (TOUCH_AXIS == 1) ? 0 : (TOUCH_AXIS == 2) ? 1 : (hAxLearned >= 0 ? hAxLearned : 1);
        int ex = (int)lroundf(fx), ey = (int)lroundf(fy);
        int lx, ly, lx1, ly1;
        mapTouch(sx, sy, hAx, lx, ly); mapTouch(ex, ey, hAx, lx1, ly1);
        int dh = lx1 - lx, dv = ly1 - ly;                                                    // dv > 0 = nach unten
        bool inSpeed = lx >= SPEED_TAP_X0 && lx <= SPEED_TAP_X1;
        dbg(1, "TCH", "Wischen: lx=%d, dh=%d, dv=%d, Tachobereich %s", lx, dh, dv, inSpeed ? "ja" : "nein");
        if (abs(dh) >= PAGE_SWIPE_PX && abs(dh) > 2 * abs(dv)) {                              // waagerecht: Seite wechseln (links wischen = naechste)
          viewPage = (uint8_t)((viewPage + (dh < 0 ? 1 : PAGE_COUNT - 1)) % PAGE_COUNT);
          labelKind = 1; styleLabelUntil = millis() + 1500;
          dbg(1, "TCH", "Wischen %s -> Seite %d von %d", dh < 0 ? "links" : "rechts", viewPage + 1, PAGE_COUNT);
        } else if (viewPage == 0 && inSpeed && abs(dv) >= SPEED_SWIPE_PX && abs(dv) > 2 * abs(dh)) {
          labelKind = 0;
          speedStyle = (uint8_t)((speedStyle + (dv < 0 ? 1 : SPEED_STYLE_COUNT - 1)) % SPEED_STYLE_COUNT);
          speedStyleSave();
          styleLabelUntil = millis() + 1500;
          dbg(1, "TCH", "Wischen %s auf dem Tacho -> Ansicht %d von %d", dv < 0 ? "hoch" : "runter", speedStyle + 1, SPEED_STYLE_COUNT);
        }
        lastTapMs = 0;
      }
      else if (touching && !ignored && maxMove < 20 && lastSeen - tapStartMs < 450) {     // kurzes Tippen, kaum Bewegung
        // Waagerechte Achse: vorgegeben, sonst gelernt (Werte ueber 171 gibt es nur auf der langen Achse), sonst Touch-Y (Panel 172 x 640)
        int hAx = (TOUCH_AXIS == 1) ? 0 : (TOUCH_AXIS == 2) ? 1 : (hAxLearned >= 0 ? hAxLearned : 1);
        int lx, ly;
        mapTouch(sx, sy, hAx, lx, ly);
        bool inBand = lx >= STATUS_TAP_X0 && lx <= STATUS_TAP_X1;
        bool inBulb = lx >= BULB_TAP_X0 && lx <= BULB_TAP_X1;
        if (calOk) { inBand = inBand && ly >= STATUS_TAP_Y0; inBulb = inBulb && ly >= BULB_TAP_Y0; }   // mit Kalibrierung ist "unten" sicher bekannt
        dbg(1, "TCH", "Tipp: roh x=%d y=%d -> lx=%d ly=%d%s | Status %s, Gluehlampe %s", sx, sy, lx, ly, calOk ? "" : " (ohne Kalibrierung)", inBand ? "ja" : "nein", inBulb ? "ja" : "nein");
        if (statusBigHold) {                                                               // Fenster offen: ein Tipp irgendwo schliesst es
          statusBigHold = false; statusBigUntil = millis() + 180; lastTapMs = 0;
          dbg(1, "TCH", "Tipp -> Statusfenster wird geschlossen");
        } else if (inBulb) {                                                               // Gluehlampe: ein Tipp oeffnet den Helligkeitsdialog
          lastTapMs = 0;
          dimUntil = millis() + DIM_CLOSE_MS; dimOpen = true;
          dbg(1, "TCH", "Tipp auf die Gluehlampe (x=%d) -> Helligkeitsdialog", lx);
        } else {
          int band = inBand ? 1 : 0;
          if (band == 0) lastTapMs = 0;
          else if (lastTapMs && lastTapBand == band && lastSeen - lastTapMs < 800) {      // zweiter Tipp im selben Bereich
            lastTapMs = 0;
            uint32_t tn = millis(); statusBigFrom = tn; statusBigUntil = tn + 0x7FFFFFFFu; statusBigHold = true;   // Status gross, offen bis zum naechsten Tipp
            dbg(1, "TCH", "Doppel-Tipp auf den Status (x=%d) -> Fenster", lx);
          } else { lastTapMs = lastSeen; lastTapBand = band; }
        }
      }
      down = touching = ignored = false; axis = -1; hn = 0;
    }
    if (calStep > 0 && !down && millis() - calAskMs > 30000) { calStep = 0; dbg(1, "TCH", "Kalibrierung abgebrochen (keine Eingabe)"); }
    if (dimOpen && !down && (int32_t)(millis() - dimUntil) >= 0) {   // 2 s nach dem Loslassen: Dialog schliessen, Helligkeit speichern
      dimOpen = false; backlightSave();
      dbg(1, "UI", "Helligkeitsdialog geschlossen (%d %%)", (int)blPct);
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ---------------- Akku des Boards (ADC1 Kanal 3 = GPIO4, VBAT/3) ----------------
static float batteryVoltage() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BAT_ADC_PIN);
  return (sum / 16.0f) * BAT_DIVIDER / 1000.0f;
}

// Typische Entladekennlinie einer Li-Ion/LiPo-Zelle (Ruhespannung -> Ladestand)
static int socFromVoltage(float v) {
  static const float V[] = {4.20f, 4.15f, 4.11f, 4.08f, 4.02f, 3.98f, 3.95f, 3.91f, 3.87f, 3.85f, 3.84f,
                            3.82f, 3.80f, 3.79f, 3.77f, 3.75f, 3.73f, 3.71f, 3.69f, 3.61f, 3.27f};
  static const int   P[] = {100, 95, 90, 85, 80, 75, 70, 65, 60, 55, 50, 45, 40, 35, 30, 25, 20, 15, 10, 5, 0};
  const int n = sizeof(V) / sizeof(V[0]);
  if (v >= V[0]) return 100;
  if (v <= V[n - 1]) return 0;
  for (int i = 0; i < n - 1; i++) {
    if (v <= V[i] && v > V[i + 1]) return P[i + 1] + (int)lroundf((v - V[i + 1]) / (V[i] - V[i + 1]) * (P[i] - P[i + 1]));
  }
  return 0;
}

static void batteryUpdate() {
  static uint32_t lastLog = 0;
  static bool first = true;
  float v = batteryVoltage();
  batRawV = v;
  if (v < BAT_MIN_VALID_V || v > BAT_MAX_VALID_V) {             // kein Akku angeschlossen / ungueltig
    if (batPct != -1 || first) dbg(1, "PWR", "Kein Akku erkannt (Messwert %.2f V)", v);
    batPct = -1; batVolt = NAN;
  } else {
    batVolt = isnan(batVolt) ? v : batVolt * 0.8f + v * 0.2f;   // glaetten
    int p = socFromVoltage(batVolt);
    if (batPct == -1) dbg(1, "PWR", "Akku erkannt: %.2f V -> %d %%", batVolt, p);
    batPct = p;
  }
  first = false;
  if (millis() - lastLog > 10000) {
    lastLog = millis();
    char b[12];
    dbg(2, "PWR", "Akku: %s V (roh %.2f V) -> %d %%", isnan(batVolt) ? "--" : (snprintf(b, sizeof b, "%.2f", batVolt), b), v, batPct);
  }
}

// ---------------- RTC PCF85063 (I2C 0x51) ----------------
#define PCF85063_ADDR 0x51
static TwoWire *rtcWire = nullptr;

static uint8_t bcd2dec(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }
static uint8_t dec2bcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

static int64_t daysFromCivil(int y, int m, int d) {            // Tage seit 1970-01-01 (proleptisch gregorianisch)
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static bool rtcProbe(TwoWire &w) {
  w.beginTransmission(PCF85063_ADDR);
  return w.endTransmission() == 0;
}

// RTC auf Bus B (47/48) und danach auf dem Touch-Bus (17/18) suchen
static bool rtcFind() {
  if (rtcWire) return true;
  if (rtcProbe(Wire)) rtcWire = &Wire;
  else if (rtcProbe(Wire1)) rtcWire = &Wire1;
  return rtcWire != nullptr;
}

// Liest die RTC (gespeichert in UTC). false = nicht lesbar oder Werte ungueltig. oscStopped = Oszillator war gestoppt
static bool rtcReadEpoch(time_t &epoch, bool &oscStopped) {
  oscStopped = false;
  if (!rtcWire) return false;
  uint8_t b[7] = {0};
  bool ok = false;
  if (xSemaphoreTake(i2cMux, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  rtcWire->beginTransmission(PCF85063_ADDR);
  rtcWire->write((uint8_t)0x04);
  if (rtcWire->endTransmission() == 0 && rtcWire->requestFrom((uint8_t)PCF85063_ADDR, (uint8_t)7) == 7) {
    for (int i = 0; i < 7; i++) b[i] = rtcWire->read();
    ok = true;
  }
  xSemaphoreGive(i2cMux);
  if (!ok) return false;
  oscStopped = (b[0] & 0x80) != 0;
  int sec = bcd2dec(b[0] & 0x7F), mn = bcd2dec(b[1] & 0x7F), hr = bcd2dec(b[2] & 0x3F);
  int day = bcd2dec(b[3] & 0x3F), mon = bcd2dec(b[5] & 0x1F), yr = 2000 + bcd2dec(b[6]);
  if (sec > 59 || mn > 59 || hr > 23 || day < 1 || day > 31 || mon < 1 || mon > 12) return false;
  epoch = (time_t)(daysFromCivil(yr, mon, day) * 86400LL + hr * 3600 + mn * 60 + sec);
  dbg(2, "RTC", "RTC gelesen (UTC): %04d-%02d-%02d %02d:%02d:%02d%s", yr, mon, day, hr, mn, sec, oscStopped ? "  [Oszillator war gestoppt!]" : "");
  return true;
}

// Stellt die RTC (UTC), liest sie zur Kontrolle zurueck und wiederholt bei Fehlern bis zu 3x
static bool rtcWriteEpoch(time_t epoch) {
  if (!rtcFind()) {
    rtcState = "nicht gefunden - kann nicht gestellt werden";
    dbg(0, "RTC", "FEHLER: PCF85063 nicht gefunden - RTC kann nicht gestellt werden (Taste 'i' zeigt alle I2C-Adressen)");
    return false;
  }
  struct tm t;
  gmtime_r(&epoch, &t);
  for (int attempt = 1; attempt <= 3; attempt++) {
    bool ok = false;
    if (xSemaphoreTake(i2cMux, pdMS_TO_TICKS(200)) == pdTRUE) {
      rtcWire->beginTransmission(PCF85063_ADDR);                // Control_1: 24h-Modus, nicht gestoppt
      rtcWire->write((uint8_t)0x00); rtcWire->write((uint8_t)0x00);
      bool a = rtcWire->endTransmission() == 0;
      rtcWire->beginTransmission(PCF85063_ADDR);
      rtcWire->write((uint8_t)0x04);
      rtcWire->write(dec2bcd(t.tm_sec));                        // Bit 7 = 0 -> Oszillator-Flag zuruecksetzen
      rtcWire->write(dec2bcd(t.tm_min));
      rtcWire->write(dec2bcd(t.tm_hour));
      rtcWire->write(dec2bcd(t.tm_mday));
      rtcWire->write((uint8_t)t.tm_wday);
      rtcWire->write(dec2bcd(t.tm_mon + 1));
      rtcWire->write(dec2bcd((t.tm_year + 1900) - 2000));
      ok = a && (rtcWire->endTransmission() == 0);
      xSemaphoreGive(i2cMux);
    }
    if (ok) {
      vTaskDelay(pdMS_TO_TICKS(30));
      time_t back = 0; bool osc = false;
      if (rtcReadEpoch(back, osc) && !osc && abs((int)(back - epoch)) <= 3) {
        rtcState = "per NTP gestellt und geprueft";
        dbg(0, "RTC", "RTC gestellt und geprueft (UTC): %04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
            t.tm_hour, t.tm_min, t.tm_sec);
        return true;
      }
      dbg(1, "RTC", "Rueckleseprobe fehlgeschlagen (Versuch %d, Oszillator-Flag %d)", attempt, (int)osc);
    } else {
      dbg(1, "RTC", "Schreiben fehlgeschlagen (Versuch %d)", attempt);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  rtcState = "Schreiben/Pruefen fehlgeschlagen";
  dbg(0, "RTC", "FEHLER: RTC konnte nicht gestellt werden (Schreiben oder Rueckleseprobe schlug 3x fehl)");
  return false;
}

// Beim Start: RTC suchen und, falls gueltig, als Systemzeit uebernehmen
static void rtcBegin() {
  setenv("TZ", cfgTz.c_str(), 1);
  tzset();
  if (!rtcFind()) {
    rtcState = "nicht gefunden (I2C-Pins pruefen)";
    dbg(0, "RTC", "FEHLER: PCF85063 (0x51) weder auf SDA%d/SCL%d noch auf SDA%d/SCL%d gefunden - Taste 'i' zeigt alle I2C-Adressen",
        RTC_SDA, RTC_SCL, TOUCH_SDA, TOUCH_SCL);
    return;
  }
  dbg(0, "RTC", "PCF85063 gefunden (Bus SDA%d/SCL%d)", rtcWire == &Wire ? RTC_SDA : TOUCH_SDA, rtcWire == &Wire ? RTC_SCL : TOUCH_SCL);
  time_t e = 0; bool osc = false;
  bool readOk = rtcReadEpoch(e, osc);
  if (readOk && !osc && e > 1700000000) {
    struct timeval tv = {e, 0};
    settimeofday(&tv, nullptr);
    struct tm t; gmtime_r(&e, &t);
    rtcState = "Zeit aus RTC uebernommen";
    dbg(0, "RTC", "Systemzeit aus der RTC gesetzt (UTC %04d-%02d-%02d %02d:%02d:%02d)", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
        t.tm_hour, t.tm_min, t.tm_sec);
  } else if (!readOk) {
    rtcState = "RTC nicht lesbar";
    dbg(0, "RTC", "FEHLER: RTC antwortet, aber die Zeitregister sind nicht lesbar/ungueltig");
  } else {
    rtcState = "RTC-Zeit ungueltig (Oszillator gestoppt) - warte auf WLAN";
    dbg(0, "RTC", "RTC-Zeit ungueltig: %s. Sie wird nach dem ersten WLAN-Abgleich gestellt.",
        osc ? "Oszillator war gestoppt (RTC hatte keine Spannung / noch nie gestellt)" : "Datum unplausibel");
  }
}

// Diagnose: Rohregister der RTC ausgeben (Konsolenbefehl 'c')
static void rtcDump() {
  Serial.println("------------------ RTC ------------------");
  Serial.printf("Zustand : %s\n", rtcState.c_str());
  if (!rtcFind()) {
    Serial.println("PCF85063 (0x51) nicht gefunden - Taste 'i' zeigt alle I2C-Adressen.");
    Serial.println("-----------------------------------------");
    return;
  }
  Serial.printf("Bus     : SDA%d/SCL%d\n", rtcWire == &Wire ? RTC_SDA : TOUCH_SDA, rtcWire == &Wire ? RTC_SCL : TOUCH_SCL);
  uint8_t b[11] = {0};
  bool ok = false;
  if (xSemaphoreTake(i2cMux, pdMS_TO_TICKS(200)) == pdTRUE) {
    rtcWire->beginTransmission(PCF85063_ADDR);
    rtcWire->write((uint8_t)0x00);
    if (rtcWire->endTransmission() == 0 && rtcWire->requestFrom((uint8_t)PCF85063_ADDR, (uint8_t)11) == 11) {
      for (int i = 0; i < 11; i++) b[i] = rtcWire->read();
      ok = true;
    }
    xSemaphoreGive(i2cMux);
  }
  if (!ok) { Serial.println("Lesen der Register fehlgeschlagen."); Serial.println("-----------------------------------------"); return; }
  Serial.print("Register 00..0A:");
  for (int i = 0; i < 11; i++) Serial.printf(" %02X", b[i]);
  Serial.println();
  Serial.printf("RTC (UTC): 20%02d-%02d-%02d %02d:%02d:%02d | Oszillator-Flag: %s\n", bcd2dec(b[10]), bcd2dec(b[9] & 0x1F),
                bcd2dec(b[7] & 0x3F), bcd2dec(b[6] & 0x3F), bcd2dec(b[5] & 0x7F), bcd2dec(b[4] & 0x7F),
                (b[4] & 0x80) ? "GESETZT (Zeit ungueltig, RTC hatte keine Spannung)" : "nicht gesetzt (Zeit gueltig)");
  time_t now = time(nullptr);
  struct tm u, l; gmtime_r(&now, &u); localtime_r(&now, &l);
  Serial.printf("System  : UTC %02d.%02d.%04d %02d:%02d:%02d | lokal %02d:%02d:%02d\n", u.tm_mday, u.tm_mon + 1, u.tm_year + 1900,
                u.tm_hour, u.tm_min, u.tm_sec, l.tm_hour, l.tm_min, l.tm_sec);
  Serial.println("-----------------------------------------");
}

// Diagnose: alle I2C-Adressen auf beiden Bussen ausgeben (Konsolenbefehl 'i')
static void i2cRescan() {
  TwoWire *buses[2] = {&Wire, &Wire1};
  const char *names[2] = {"Bus B (SDA47/SCL48)", "Touch-Bus (SDA17/SCL18)"};
  for (int k = 0; k < 2; k++) {
    Serial.printf("I2C %s:", names[k]);
    int n = 0;
    for (uint8_t a = 1; a < 127; a++) {
      buses[k]->beginTransmission(a);
      if (buses[k]->endTransmission() == 0) { Serial.printf(" 0x%02X", a); n++; }
    }
    Serial.println(n ? "" : " keine Geraete");
  }
  Serial.println("Erwartet: 0x20 (Expander), 0x51 (RTC), 0x3B (Touch), 0x6B (IMU), 0x18/0x40 (Audio)");
}

// ============================================================
//  UHRZEIT PER WLAN (NTP)
//  Beim Start verbindet sich das Gerät kurz mit dem Hotspot, holt Zeit/Datum
//  (inkl. Sommer-/Winterzeit) und schaltet WLAN danach wieder ab, damit
//  Bluetooth die volle Funkleistung hat. Ohne Erfolg: Wiederholung alle 30 s.
//  Nach erfolgreichem Abgleich wird alle 6 Stunden erneut synchronisiert.
// ============================================================
static const char *wifiStatusText(int st) {
  switch (st) {
    case WL_NO_SSID_AVAIL: return "SSID nicht gefunden (Hotspot an? 2,4 GHz?)";
    case WL_CONNECT_FAILED: return "Verbindung abgelehnt (Passwort falsch?)";
    case WL_DISCONNECTED:  return "nicht verbunden / Timeout";
    default:               return "Timeout";
  }
}

// Eigener Access Point (dauerhaft mit ap_enable=1, sonst als Notfall-AP): Der Modus bleibt AP+STA, nur die Station wird nach dem Zeitabgleich getrennt.
// Hinweis: Waehrend die Station verbunden ist, nutzt der AP den Kanal des verbundenen Netzes.
static void apEnsure() {
  if (!apWanted()) return;
  if (WiFi.getMode() != WIFI_AP_STA) WiFi.mode(WIFI_AP_STA);      // mit AP bleibt der Modus immer AP+STA: ein Moduswechsel startet den AP neu und trennt verbundene Clients
  WiFi.setSleep(false);                                            // Modem-Sleep aus: stabilere Verbindung fuer den AP
  if (!apOk || WiFi.softAPSSID() != cfgApSsid) {
    apOk = WiFi.softAP(cfgApSsid.c_str(), cfgApPass.length() ? cfgApPass.c_str() : nullptr, cfgApChannel);
    if (apOk) dbg(0, "WIFI", "Eigener AP '%s' gestartet (%s, IP %s, Kanal %d)", cfgApSsid.c_str(), cfgApPass.length() ? "WPA2" : "offen", WiFi.softAPIP().toString().c_str(), cfgApChannel);
    else dbg(0, "WIFI", "FEHLER: Eigener AP '%s' konnte nicht gestartet werden", cfgApSsid.c_str());
  }
}

static uint32_t timeNextTry = 0;    // naechster Zeitabgleich (millis)
static bool wifiIdle = false;       // wifi_keep=0: Station ist getrennt und wartet auf den naechsten Zeitabgleich

// Zeit per NTP ueber die bestehende Verbindung holen und die RTC stellen. true = Zeit erhalten.
static bool wifiSyncTime(int n) {
  struct tm ti;
  if (cfgNtp.length() == 0) { wifiLastErr = "Kein ntp_server konfiguriert"; return false; }
  dbg(1, "WIFI", "Hole Zeit von %s ...", cfgNtp.c_str());
  configTzTime(cfgTz.c_str(), cfgNtp.c_str());
  if (!getLocalTime(&ti, 10000)) {
    wifiLastErr = String("Netz ") + n + ": Keine NTP-Antwort (Hotspot ohne Internet?)";
    dbg(1, "WIFI", "FEHLER: %s", wifiLastErr.c_str());
    return false;
  }
  timeSynced = true;
  rtcWriteEpoch(time(nullptr));            // RTC nur bei erfolgreichem Abgleich aktualisieren
  wifiOkCount++;
  wifiLastErr = "-";
  char b[24];
  snprintf(b, sizeof b, "%02d.%02d.%04d %02d:%02d:%02d", ti.tm_mday, ti.tm_mon + 1, ti.tm_year + 1900, ti.tm_hour, ti.tm_min, ti.tm_sec);
  lastSyncStr = b;
  dbg(1, "WIFI", "Zeit synchronisiert ueber Netz %d: %s", n, b);
  return true;
}

// Verbindet mit Netz n (1 oder 2) und BEHAELT die Verbindung (Weboberflaeche auch im bekannten WLAN). true = verbunden.
static bool wifiConnect(int n, const String &ssid, const String &pass) {
  wifiAttempts++;
  wifiState = String("verbinde mit Netz ") + n + " ...";
  dbg(1, "WIFI", "Verbindungsversuch #%lu mit Netz %d '%s' ...", (unsigned long)wifiAttempts, n, ssid.c_str());
  if (apWanted()) apEnsure(); else WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);                                    // erneutes Verbinden steuert wifiTimeTask selbst
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) vTaskDelay(pdMS_TO_TICKS(250));
  if (WiFi.status() == WL_CONNECTED) {
    wifiIp = WiFi.localIP().toString();
    wifiRssi = WiFi.RSSI();
    wifiNetUsed = n;
    snprintf(wifiSsidCur, sizeof wifiSsidCur, "%s", ssid.c_str()); wifiActive = true;
    if (!apWanted()) WiFi.setSleep(true);
    MDNS.end();
    if (MDNS.begin("espulse")) MDNS.addService("http", "tcp", 80);
    dbg(0, "WIFI", "Verbunden mit '%s' (Netz %d), IP %s - Weboberflaeche: http://%s/ oder http://espulse.local/", ssid.c_str(), n, wifiIp.c_str(), wifiIp.c_str());
    dbg(1, "WIFI", "Verbindung nach %lu ms, %d dBm", (unsigned long)(millis() - t0), wifiRssi);
    return true;
  }
  int st = WiFi.status();
  wifiLastErr = String("Netz ") + n + ": " + wifiStatusText(st) + " (Status " + st + ")";
  dbg(1, "WIFI", "FEHLER: Verbindung zu Netz %d '%s' fehlgeschlagen - %s", n, ssid.c_str(), wifiStatusText(st));
  WiFi.disconnect(false, false);                                   // Station trennen; Modus (und AP) bleiben
  vTaskDelay(pdMS_TO_TICKS(200));
  return false;
}

// Notfall-AP wieder schliessen: erst wenn ein WLAN erreichbar war und zwei Minuten lang kein Geraet mehr am AP haengt
static uint32_t apLastClient = 0;
static void apFallbackWatch() {
  if (!apOk) return;
  if (WiFi.softAPgetStationNum() > 0) { apLastClient = millis(); return; }
  if (apFallback && !cfgApOn && wifiLinkedLast && millis() - apLastClient > 120000UL) {
    apFallback = false; apOk = false;
    WiFi.softAPdisconnect(true);                                   // nur den AP schliessen; die WLAN-Verbindung (Station) bleibt
    WiFi.mode(WIFI_STA);
    dbg(0, "WIFI", "WLAN erreichbar und kein Geraet am AP - Notfall-AP '%s' beendet", cfgApSsid.c_str());
  }
}
// Wartet ms Millisekunden; bricht ab, wenn die Konfiguration geaendert wurde (wifiRetryNow)
static void wifiWait(uint32_t ms) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms && !wifiRetryNow) { apFallbackWatch(); vTaskDelay(pdMS_TO_TICKS(250)); }
  wifiRetryNow = false;
}

static void wifiTimeTask(void *) {
  bool noSsidLogged = false;
  apLastClient = millis();
  for (;;) {
    if (cfgSsid.length() == 0 && cfgSsid2.length() == 0) {     // keine WLAN-Daten: Access Point sofort starten, Einrichtung ueber http://192.168.4.1/config
      if (!apFallback) apFallback = true;
      apEnsure();
      wifiState = String("eigener AP '") + cfgApSsid + "' (kein WLAN konfiguriert)";
      if (!noSsidLogged) { dbg(0, "WIFI", "Kein WLAN konfiguriert - eigener AP '%s' fuer die Einrichtung: http://192.168.4.1/config", cfgApSsid.c_str()); noSsidLogged = true; }
      wifiWait(3000);
      continue;
    }
    noSsidLogged = false;

    if (wifiActive && wifiDrop) {                                // neue WLAN-Daten gespeichert: Verbindung trennen, danach neu verbinden
      wifiDrop = false; wifiActive = false; wifiLinkedLast = false; MDNS.end();
      WiFi.disconnect(false, false);
      dbg(0, "WIFI", "WLAN-Daten geaendert - Verbindung wird neu aufgebaut");
      continue;
    }
    wifiDrop = false;
    if (wifiActive && WiFi.status() == WL_CONNECTED) {           // verbunden: Verbindung halten, Zeit von Zeit zu Zeit abgleichen
      wifiLinkedLast = true; wifiFailStreak = 0;
      wifiRssi = WiFi.RSSI();
      if ((int32_t)(millis() - timeNextTry) >= 0) {
        bool ok = cfgNtp.length() ? wifiSyncTime(wifiNetUsed) : true;
        timeNextTry = millis() + (ok ? 6UL * 3600UL * 1000UL : 300000UL);   // ok: in 6 h; sonst in 5 Minuten
      }
      if (!cfgWifiKeep && (int32_t)(millis() - timeNextTry) < 0) {   // nur zum Zeitabgleich verbunden: jetzt trennen
        dbg(1, "WIFI", "wifi_keep=0: Station wird getrennt, naechster Zeitabgleich in %lu s", (unsigned long)((timeNextTry - millis()) / 1000UL));
        wifiActive = false; wifiIdle = true; MDNS.end();
        if (apWanted()) WiFi.disconnect(false, false); else { WiFi.disconnect(true, true); apOk = false; }
        continue;
      }
      wifiState = String("verbunden mit '") + wifiSsidCur + "' (IP " + wifiIp + (timeSynced ? ", Zeit synchronisiert)" : ", Zeit noch nicht synchronisiert)");
      wifiWait(2000);
      continue;
    }
    if (wifiIdle && !cfgWifiKeep && (int32_t)(millis() - timeNextTry) < 0) {   // WLAN aus, bis der naechste Zeitabgleich ansteht
      wifiState = String("aus (nur zum Zeitabgleich, naechster Abgleich in ") + (unsigned long)((timeNextTry - millis()) / 60000UL) + " min)";
      wifiWait(5000);
      continue;
    }
    wifiIdle = false;
    if (wifiActive) {                                            // Verbindung verloren
      wifiActive = false; wifiLinkedLast = false; MDNS.end();
      dbg(0, "WIFI", "Verbindung zu '%s' verloren - neuer Verbindungsversuch", wifiSsidCur);
      WiFi.disconnect(false, false);
    }

    if (apWanted() && apOk && WiFi.softAPgetStationNum() > 0) {       // Client am AP verbunden: kein Verbindungsversuch jetzt (das Suchen nach dem Netz wuerde die Verbindung stoeren)
      wifiState = String("AP '") + cfgApSsid + "': Client verbunden - Verbindungsversuch wartet";
      apLastClient = millis();
      wifiWait(5000);
      continue;
    }
    bool linked = false;
    if (cfgSsid.length()) linked = wifiConnect(1, cfgSsid, cfgPass);
    if (!linked && cfgSsid2.length()) {                          // Netz 1 nicht erreicht -> Netz 2
      if (cfgSsid.length()) dbg(1, "WIFI", "Netz 1 hat nicht geklappt - versuche Netz 2 '%s'", cfgSsid2.c_str());
      linked = wifiConnect(2, cfgSsid2, cfgPass2);
    }
    wifiLinkedLast = linked;
    if (linked) {
      wifiFailStreak = 0; timeNextTry = millis();                // gleich Zeit abgleichen
      continue;
    }
    if (wifiFailStreak < 250) wifiFailStreak++;
    dbg(1, "WIFI", "Keine WLAN-Verbindung (Runde %d%s)", (int)wifiFailStreak, cfgApTries ? (String(" von ") + (int)cfgApTries).c_str() : "");
    if (cfgApTries > 0 && wifiFailStreak >= cfgApTries && !apFallback) {
      apFallback = true; apLastClient = millis();
      dbg(0, "WIFI", "Kein bekanntes WLAN nach %d Runden - eigener AP '%s' startet: http://192.168.4.1/config", (int)wifiFailStreak, cfgApSsid.c_str());
    }
    if (apWanted()) apEnsure(); else { WiFi.disconnect(true, true); apOk = false; }   // mit AP: Modus bleibt AP+STA
    wifiState = String(apWanted() ? "AP '" + cfgApSsid + "' aktiv, " : String("")) + "kein WLAN erreichbar, neuer Versuch";
    dbg(2, "WIFI", "%s", wifiState.c_str());
    wifiWait((cfgApTries && wifiFailStreak < cfgApTries) ? 10000UL : 30000UL);
  }
}

// ============================================================
//  FIRMWARE-UPDATE (OTA) per Browser oder curl
//  Aktiv mit ota_enable=1 und ota_pass (mind. 4 Zeichen) in der Konfiguration. Erreichbar, solange das WLAN laeuft:
//  am sinnvollsten ueber den eigenen Access Point (ap_enable=1): http://192.168.4.1/update (Benutzer admin).
//  Gesperrt, solange das Fahrzeug faehrt (Geschwindigkeit > 3 km/h). Fortschritt wird auf dem Display angezeigt.
// ============================================================
static volatile uint8_t otaState = 0;                 // 0 = aus, 1 = laeuft, 2 = fertig, 3 = Fehler
static volatile int otaPct = 0;
static volatile uint32_t otaStateMs = 0;
static String otaErr;
static size_t otaTotal = 0, otaWritten = 0;
static WebServer *otaSrv = nullptr;

static bool otaAuth() {
  if (otaSrv->authenticate("admin", cfgOtaPass.c_str())) return true;
  otaSrv->requestAuthentication();
  return false;
}

static void otaFail(const String &why) { otaErr = why; otaState = 3; otaStateMs = millis(); dbg(0, "OTA", "FEHLER: %s", why.c_str()); }

static void otaUploadHandler() {
  HTTPUpload &u = otaSrv->upload();
  if (u.status == UPLOAD_FILE_START) {
    otaErr = ""; otaWritten = 0; otaPct = 0;
    if (!otaSrv->authenticate("admin", cfgOtaPass.c_str())) { otaErr = "Anmeldung noetig"; return; }
    if (!isnan(veh.speed) && veh.speed > 3.0f) { otaErr = "Fahrzeug faehrt"; dbg(0, "OTA", "Update abgelehnt: Fahrzeug faehrt"); return; }
    otaTotal = otaSrv->clientContentLength();
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) { otaFail(String("Start: ") + Update.errorString()); return; }
    otaState = 1; otaStateMs = millis();
    dbg(0, "OTA", "Update gestartet: %s (%u Byte)", u.filename.c_str(), (unsigned)otaTotal);
  } else if (u.status == UPLOAD_FILE_WRITE) {
    if (otaErr.length() || otaState != 1) return;
    if (Update.write(u.buf, u.currentSize) != u.currentSize) { Update.abort(); otaFail(String("Schreiben: ") + Update.errorString()); return; }
    otaWritten += u.currentSize;
    { int pc = otaTotal ? (int)(otaWritten * 100 / otaTotal) : 0; otaPct = pc > 99 ? 99 : pc; }
  } else if (u.status == UPLOAD_FILE_END) {
    if (otaErr.length() || otaState != 1) return;
    if (Update.end(true)) { otaPct = 100; otaState = 2; otaStateMs = millis(); dbg(0, "OTA", "Update fertig (%u Byte) - Neustart", (unsigned)otaWritten); }
    else otaFail(String("Abschluss: ") + Update.errorString());
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    Update.abort(); otaFail("Upload abgebrochen");
  }
}

// ---- Statusseite im Web (nur lesen, ohne Anmeldung; Passwoerter werden nie ausgegeben) ----
static String jsonEsc(const String &in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    char ch = in[i];
    if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
    else if ((uint8_t)ch < 0x20) o += ' ';
    else o += ch;
  }
  return o;
}
static String jnum(float v, int dec) { return isnan(v) ? String("null") : String(v, dec); }

static String statusJson() {
  static const char *ST[] = { "Suche", "Verbinde", "Initialisiere", "Live", "Demo" };
  bool c = client && client->isConnected();
  int stIdx = veh.state < 5 ? veh.state : 0;
  String j = "{";
  j += "\"version\":\"" + String(FW_VERSION) + "\"";
  j += ",\"profil\":\"" + jsonEsc(PROFILES[profIdx].name) + "\"";
  j += ",\"uptime_s\":" + String((unsigned long)(millis() / 1000));
  j += ",\"heap_frei\":" + String((unsigned long)ESP.getFreeHeap());
  j += ",\"modus\":\"" + String(ST[stIdx]) + "\"";
  j += ",\"ble\":\"" + String(c ? "verbunden" : "nicht verbunden") + "\"";
  j += ",\"adapter\":\"" + jsonEsc(devName.length() ? devName : String("-")) + "\"";
  j += ",\"rssi\":" + (c ? String(client->getRssi()) : String("null"));
  j += ",\"anfragen_ok\":" + String((unsigned long)reqOk) + ",\"anfragen_fehler\":" + String((unsigned long)reqFail);
  j += ",\"speed\":" + jnum(veh.speed, 0) + ",\"soc\":" + jnum(veh.soc, 1);
  j += ",\"temp_aussen\":" + jnum(veh.tOut, 1) + ",\"temp_akku\":" + jnum(veh.tBat, 1);
  j += ",\"energie_kwh\":" + jnum(veh.energy, 1) + ",\"verbrauch\":" + jnum(veh.cons, 1) + ",\"odo\":" + jnum(veh.odo, 0);
  j += ",\"board_akku\":" + (batPct >= 0 ? String((int)batPct) : String("null"));
  j += ",\"helligkeit\":" + String((int)blPct);
  j += ",\"seite\":\"" + jsonEsc(String(L->pageName[viewPage < 4 ? viewPage : 0])) + "\"";
  j += ",\"wlan\":\"" + jsonEsc(wifiState) + "\"";
  j += ",\"wlan_ip\":\"" + (wifiActive ? wifiIp : String("-")) + "\"";
  j += ",\"wlan_netz\":\"" + jsonEsc(String(wifiSsidCur[0] ? wifiSsidCur : "-")) + "\"";
  j += ",\"ap\":\"" + String(apWanted() ? (apOk ? (cfgApOn ? "aktiv" : "aktiv (Notfall)") : "NICHT aktiv") : "aus") + "\"";
  j += ",\"ap_clients\":" + String(apWanted() && apOk ? (int)WiFi.softAPgetStationNum() : 0);
  j += ",\"zeit\":\"" + jsonEsc(rtcState) + "\"";
  j += ",\"zeit_sync\":\"" + String(timeSynced ? "per NTP synchronisiert" : "nicht synchronisiert") + "\"";
  j += ",\"letzter_abgleich\":\"" + jsonEsc(lastSyncStr) + "\"";
  j += ",\"konfig_quelle\":\"" + jsonEsc(cfgSource) + "\"";
  j += "}";
  return j;
}

#include "web_pages.h"    // STATUS_PAGE, CONSOLE_PAGE, CONFIG_PAGE

// ============================================================
//  KONFIGURATIONSSEITE IM WEB  (/config)
//  Zugriff: mit gesetztem ota_pass (Benutzer admin) von ueberall; ohne Passwort nur ueber den eigenen Access Point.
//  Schreibt dieselben Schluessel wie die Konsole (NVS-Override), Exportdatei im config.txt-Format.
// ============================================================
static const char *const CFG_KEYS[] = {
  "profile", "language", "battery_kwh", "consumption_kwh100", "obd_name", "obd_mac",
  "wifi_keep", "wifi_ssid", "wifi_pass", "wifi_ssid2", "wifi_pass2", "ntp_server", "timezone",
  "ap_enable", "ap_fallback_tries", "ap_ssid", "ap_pass", "ap_channel", "ota_enable", "ota_pass",
  "energy_did", "energy_hdr", "energy_rx", "energy_scale", "energy_offset", "energy_len", "energy_signed",
  "cons_did", "cons_hdr", "cons_rx", "cons_scale", "cons_offset", "cons_len", "cons_signed",
  "odo_did", "odo_hdr", "odo_rx", "odo_scale", "odo_offset", "odo_len", "odo_signed",
  "demo_duration_ms", "demo_max_kmh"
};
static const size_t CFG_KEY_COUNT = sizeof(CFG_KEYS) / sizeof(CFG_KEYS[0]);

static String fnum(float v) { char b[24]; snprintf(b, sizeof b, "%g", v); return String(b); }

static bool cfgAuth() {
  if (cfgOtaPass.length() >= 4) return otaAuth();                       // Passwort gesetzt: Anmeldung von ueberall
  if (apOk && otaSrv->client().localIP() == WiFi.softAPIP()) return true;   // ohne Passwort: nur ueber den eigenen Access Point
  otaSrv->send(403, "text/plain", "Ohne ota_pass nur ueber den eigenen Access Point erreichbar");
  return false;
}

static String cfgJson() {
  String j = "{\"v\":{";
  bool first = true;
  auto add = [&](const char *k, const String &raw) { if (!first) j += ','; first = false; j += '"'; j += k; j += "\":"; j += raw; };
  auto str = [&](const String &v) { return String("\"") + jsonEsc(v) + "\""; };
  add("profile", str(PROFILES[profIdx].name)); add("language", str(L->code));
  add("battery_kwh", fnum(cfgBattKwh)); add("consumption_kwh100", fnum(cfgConsKwh));
  add("obd_name", str(cfgObdNames)); add("obd_mac", str(cfgObdMac));
  add("wifi_keep", cfgWifiKeep ? "1" : "0"); add("wifi_ssid", str(cfgSsid)); add("wifi_ssid2", str(cfgSsid2));
  add("ntp_server", str(cfgNtp)); add("timezone", str(cfgTz));
  add("ap_enable", cfgApOn ? "1" : "0"); add("ap_fallback_tries", String((int)cfgApTries)); add("ap_ssid", str(cfgApSsid)); add("ap_channel", String(cfgApChannel));
  add("ota_enable", cfgOtaOn ? "1" : "0");
  struct { const char *n; DidCfg *c; } ds[3] = {{"energy", &cfgEnergy}, {"cons", &cfgCons}, {"odo", &cfgOdo}};
  for (auto &d : ds) {
    String n = d.n;
    add((n + "_did").c_str(), str(d.c->did)); add((n + "_hdr").c_str(), str(d.c->hdr)); add((n + "_rx").c_str(), str(d.c->rx));
    add((n + "_scale").c_str(), fnum(d.c->scale)); add((n + "_offset").c_str(), fnum(d.c->offset));
    add((n + "_len").c_str(), String(d.c->len)); add((n + "_signed").c_str(), d.c->sign ? "1" : "0");
  }
  add("demo_duration_ms", String((unsigned long)cfgDemoMs)); add("demo_max_kmh", fnum(cfgDemoMaxKmh));
  j += "},\"set\":{";
  j += String("\"wifi_pass\":") + (cfgPass.length() ? "true" : "false") + ",\"wifi_pass2\":" + (cfgPass2.length() ? "true" : "false") +
       ",\"ap_pass\":" + (cfgApPass.length() ? "true" : "false") + ",\"ota_pass\":" + (cfgOtaPass.length() ? "true" : "false");
  j += "},\"profiles\":[";
  for (int i = 0; i < PROFILE_COUNT; i++) { if (i) j += ','; j += str(PROFILES[i].name); }
  j += "],\"languages\":[";
  for (int i = 0; i < LANG_COUNT; i++) {
    String c = LANGS[i]->code, n = c == "de" ? "Deutsch" : c == "en" ? "English" : c;
    if (i) j += ',';
    j += String("{\"c\":") + str(c) + ",\"n\":" + str(n) + "}";
  }
  j += "],\"info\":{";
  j += String("\"version\":") + str(FW_VERSION) + ",\"source\":" + str(cfgSource) +
       ",\"ap\":" + str(apWanted() ? (apOk ? (cfgApOn ? "aktiv" : "aktiv (Notfall)") : "nicht aktiv") : "aus") +
       ",\"wlanIp\":" + str(wifiActive ? wifiIp : String("-")) + ",\"apOn\":" + (apWanted() ? "true" : "false") + ",\"fallback\":" + (apFallback ? "true" : "false") +
       ",\"noWifi\":" + ((cfgSsid.length() == 0 && cfgSsid2.length() == 0) ? "true" : "false") +
       ",\"heap\":" + String((unsigned long)ESP.getFreeHeap()) + ",\"up\":" + String((unsigned long)(millis() / 1000)) +
       ",\"maxSpeed\":" + fnum(MAX_SPEED_KMH) + "}}";
  return j;
}

static String cfgExportText() {
  String t = "# ESPulse Konfiguration (Export). Einspielen: Weboberflaeche /config -> Wartung -> Importieren, oder Konsole: w\n";
  auto line = [&](const char *k, const String &v) { t += k; t += '='; t += v; t += '\n'; };
  line("profile", PROFILES[profIdx].name); line("language", L->code);
  line("battery_kwh", fnum(cfgBattKwh)); line("consumption_kwh100", fnum(cfgConsKwh));
  line("obd_name", cfgObdNames); line("obd_mac", cfgObdMac);
  line("wifi_keep", cfgWifiKeep ? "1" : "0"); line("wifi_ssid", cfgSsid); line("wifi_pass", cfgPass); line("wifi_ssid2", cfgSsid2); line("wifi_pass2", cfgPass2);
  line("ntp_server", cfgNtp); line("timezone", cfgTz);
  line("ap_enable", cfgApOn ? "1" : "0"); line("ap_fallback_tries", String((int)cfgApTries)); line("ap_ssid", cfgApSsid); line("ap_pass", cfgApPass); line("ap_channel", String(cfgApChannel));
  line("ota_enable", cfgOtaOn ? "1" : "0"); line("ota_pass", cfgOtaPass);
  struct { const char *n; DidCfg *c; } ds[3] = {{"energy", &cfgEnergy}, {"cons", &cfgCons}, {"odo", &cfgOdo}};
  for (auto &d : ds) {
    String n = d.n;
    line((n + "_did").c_str(), d.c->did); line((n + "_hdr").c_str(), d.c->hdr); line((n + "_rx").c_str(), d.c->rx);
    line((n + "_scale").c_str(), fnum(d.c->scale)); line((n + "_offset").c_str(), fnum(d.c->offset));
    line((n + "_len").c_str(), String(d.c->len)); line((n + "_signed").c_str(), d.c->sign ? "1" : "0");
  }
  line("demo_duration_ms", String((unsigned long)cfgDemoMs)); line("demo_max_kmh", fnum(cfgDemoMaxKmh));
  return t;
}

static void cfgWebSave() {
  if (!cfgAuth()) return;
  String okText, failed;
  int saved = 0;
  bool needRestart = false, webChg = false, wifiChg = false;
  for (size_t i = 0; i < CFG_KEY_COUNT; i++) {
    const char *k = CFG_KEYS[i];
    if (!otaSrv->hasArg(k)) continue;
    String v = otaSrv->arg(k);
    v.replace("\r", " "); v.replace("\n", " ");                                // keine eingeschleusten Zeilen
    String line = String(k) + "=" + v;
    if (applyConfigText(line, "Web") == 1) {
      okText += line + "\n"; saved++;
      String ks = k;
      if (ks.startsWith("wifi_")) wifiChg = true;
      else if (ks != "ntp_server" && ks != "timezone") needRestart = true;
      if (ks.startsWith("ap_") || ks.startsWith("ota_")) webChg = true;
    } else {
      if (failed.length()) failed += ',';
      failed += String("\"") + k + "\"";
    }
  }
  if (saved) {
    String existing; cfgFromNvs(existing);
    if (!cfgWriteFlash(cfgMerge(existing, okText))) { otaSrv->send(500, "application/json", "{\"ok\":false,\"saved\":0,\"failed\":[\"Speichern im NVS fehlgeschlagen\"]}"); return; }
    cfgSource = "config.h + Web";
    dbg(0, "CFG", "Web: %d Einstellung(en) gespeichert", saved);
    wifiFailStreak = 0; wifiRetryNow = true;                                   // WLAN-Daten neu: sofort neu versuchen
    if (wifiChg) { wifiDrop = true; timeNextTry = millis(); wifiIdle = false; }
    if (webChg) webReload = true;
  }
  otaSrv->sendHeader("Cache-Control", "no-store");
  otaSrv->send(200, "application/json", String("{\"ok\":true,\"saved\":") + saved + ",\"failed\":[" + failed + "],\"restart\":" + (needRestart ? "true" : "false") + ",\"wifi\":" + (wifiChg ? "true" : "false") + "}");
}

static void cfgWebRoutes() {
  otaSrv->on("/config", HTTP_GET, []() { if (!cfgAuth()) return; otaSrv->send_P(200, "text/html", CONFIG_PAGE); });
  otaSrv->on("/config/get", HTTP_GET, []() { if (!cfgAuth()) return; otaSrv->sendHeader("Cache-Control", "no-store"); otaSrv->send(200, "application/json", cfgJson()); });
  otaSrv->on("/config/save", HTTP_POST, cfgWebSave);
  otaSrv->on("/config/export", HTTP_GET, []() {
    if (!cfgAuth()) return;
    otaSrv->sendHeader("Content-Disposition", "attachment; filename=ESPulse-config.txt");
    otaSrv->send(200, "text/plain; charset=utf-8", cfgExportText());
  });
  otaSrv->on("/config/restart", HTTP_POST, []() { if (!cfgAuth()) return; otaSrv->send(200, "text/plain", "OK"); delay(500); ESP.restart(); });
  otaSrv->on("/config/factory", HTTP_POST, []() {
    if (!cfgAuth()) return;
    cfgNvsClear();
    dbg(0, "CFG", "Web: gespeicherte Einstellungen geloescht - Neustart");
    otaSrv->send(200, "text/plain", "OK"); delay(500); ESP.restart();
  });
}

static void otaTask(void *) {
  bool started = false, warned = false;
  for (;;) {
    bool otaOk = cfgOtaOn && cfgOtaPass.length() >= 4;
    if (cfgOtaOn && !otaOk && !warned) { dbg(0, "OTA", "ota_enable=1, aber ota_pass fehlt (mind. 4 Zeichen) - OTA bleibt gesperrt"); warned = true; }
    if (started && webReload) { webReload = false; otaSrv->close(); delete otaSrv; otaSrv = nullptr; started = false; }   // OTA-/AP-Einstellungen geaendert: Server neu aufbauen
    bool wifiUp = WiFi.getMode() != WIFI_MODE_NULL;
    if (!otaOk && !apWanted() && !wifiActive) {                // weder OTA noch AP noch WLAN-Verbindung: kein Webserver
      if (started) { otaSrv->close(); delete otaSrv; otaSrv = nullptr; started = false; }
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (wifiUp && !started) {
      otaSrv = new WebServer(80);
      otaSrv->on("/", HTTP_GET, []() { otaSrv->send_P(200, "text/html", STATUS_PAGE); });
      cfgWebRoutes();
      otaSrv->on("/status.json", HTTP_GET, []() { otaSrv->sendHeader("Cache-Control", "no-store"); otaSrv->send(200, "application/json", statusJson()); });
      if (otaOk) {
      otaSrv->on("/update", HTTP_GET, []() {
        if (!otaAuth()) return;
        String h = F("<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>ESPulse</title></head><body style='font-family:sans-serif;max-width:480px;margin:2em auto'><h2>ESPulse Firmware-Update</h2><p>Aktuelle Version: V");
        h += FW_VERSION;
        h += F("</p><p>Datei: Sketch &rarr; Kompilierte Binärdatei exportieren (.bin, ohne bootloader/partitions)</p><input type=file id=f accept='.bin'> <button onclick='up()'>Hochladen</button><p><progress id=p value=0 max=100 style='width:100%'></progress></p><p id=s></p><script>function up(){var f=document.getElementById('f').files[0];if(!f)return;var d=new FormData();d.append('firmware',f);var x=new XMLHttpRequest();x.upload.onprogress=function(e){if(e.lengthComputable)document.getElementById('p').value=e.loaded*100/e.total};x.onload=function(){document.getElementById('s').textContent=x.responseText};x.onerror=function(){document.getElementById('s').textContent='Verbindung unterbrochen'};x.open('POST','/update');x.send(d)}</script></body></html>");
        otaSrv->send(200, "text/html", h);
      });
      otaSrv->on("/update", HTTP_POST, []() {
        if (!otaAuth()) return;
        if (otaErr.length()) { otaSrv->send(409, "text/plain", String("Fehler: ") + otaErr); return; }
        otaSrv->send(200, "text/plain", "OK - Update geschrieben, Neustart");
        delay(1500);
        ESP.restart();
      }, otaUploadHandler);
      otaSrv->on("/console", HTTP_GET, []() { if (!otaAuth()) return; otaSrv->send_P(200, "text/html", CONSOLE_PAGE); });
      otaSrv->on("/console/out", HTTP_GET, []() {
        if (!otaAuth()) return;
        static uint8_t cb[2048];
        uint32_t next = 0;
        size_t n = Serial.readOut((uint32_t)strtoul(otaSrv->arg("from").c_str(), nullptr, 10), cb, sizeof cb, next);
        String body; body.concat((const char *)cb, n);
        otaSrv->sendHeader("Cache-Control", "no-store");
        otaSrv->sendHeader("X-Pos", String((unsigned long)next));
        otaSrv->send(200, "text/plain; charset=utf-8", body);
      });
      otaSrv->on("/console/in", HTTP_POST, []() {
        if (!otaAuth()) return;
        String c = otaSrv->arg("c");
        c.replace("\r", "");
        while (c.endsWith("\n")) c.remove(c.length() - 1);
        if (c.length() == 0) { otaSrv->send(200, "text/plain", "leer"); return; }
        if (!Serial.pushInput(c)) { otaSrv->send(413, "text/plain", "Eingabe zu lang oder Puffer voll"); return; }
        Serial.echo(c);
        otaSrv->send(200, "text/plain", "OK");
      });
      }
      otaSrv->begin();
      started = true;
      dbg(1, "WEB", "Webserver bereit: http://<IP>/ (Status), /config (Einstellungen)%s%s%s", otaOk ? " und /update (Benutzer admin)" : "", apOk ? ", AP-IP " : "", apOk ? WiFi.softAPIP().toString().c_str() : "");
    } else if (!wifiUp && started) {
      otaSrv->close(); delete otaSrv; otaSrv = nullptr; started = false;
    }
    if (started) otaSrv->handleClient();
    if (otaState == 3 && millis() - otaStateMs > 5000) otaState = 0;
    vTaskDelay(pdMS_TO_TICKS(started ? 3 : 500));
  }
}

// ============================================================
//  DISPLAY
// ============================================================
Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
Arduino_GFX *panel = new Arduino_AXS15231B(bus, LCD_RST, 0, false, W, H);  // Parameter ggf. an Waveshare-Demo anpassen
Arduino_Canvas *gfx = new Arduino_Canvas(LW, LH, panel);                 // Frame im PSRAM -> flackerfrei

static inline uint16_t C(uint8_t r, uint8_t g, uint8_t b) { return gfx->color565(r, g, b); }
static uint16_t lerpC(uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2, float t) {
  t = constrain(t, 0.0f, 1.0f);
  return C(r1 + (r2 - r1) * t, g1 + (g2 - g1) * t, b1 + (b2 - b1) * t);
}
// Grün -> Gelb -> Pink/Rot
static uint16_t rampSpeed(float t) {
  return t < 0.6f ? lerpC(0, 230, 160, 255, 205, 0, t / 0.6f) : lerpC(255, 205, 0, 255, 50, 110, (t - 0.6f) / 0.4f);
}
// Eisblau -> Cyan -> Grün -> Orange -> Rot
static uint16_t rampTemp(float t) {
  if (t < 0.25f) return lerpC(80, 120, 255, 0, 220, 255, t / 0.25f);
  if (t < 0.5f)  return lerpC(0, 220, 255, 0, 230, 120, (t - 0.25f) / 0.25f);
  if (t < 0.75f) return lerpC(0, 230, 120, 255, 170, 0, (t - 0.5f) / 0.25f);
  return lerpC(255, 170, 0, 255, 50, 70, (t - 0.75f) / 0.25f);
}

static void txtC(const char *s, int cx, int cy, int size, uint16_t col) {
  gfx->setTextSize(size);
  gfx->setTextColor(col);
  gfx->setCursor(cx - (int)strlen(s) * 3 * size, cy - 4 * size);
  gfx->print(s);
}

// ---- Text mit "ß" (UTF-8) und Gradzeichen: eigene Glyphen, unabhaengig vom Zeichensatz der Bibliothek ----
static void txtDE(const char *s, int cx, int cy, int size, uint16_t col) {
  static const uint8_t SS[7] = {0x0C, 0x12, 0x12, 0x1C, 0x12, 0x12, 0x1C};   // 5x7 Pixel
  int n = 0;
  for (const uint8_t *p = (const uint8_t *)s; *p; p++) if ((*p & 0xC0) != 0x80) n++;   // Zeichen zaehlen
  int x = cx - n * 3 * size, y = cy - 4 * size;
  gfx->setTextSize(size);
  gfx->setTextColor(col);
  for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
    if (p[0] == 0xC3 && p[1] == 0x9F) {                                        // ß
      for (int r = 0; r < 7; r++)
        for (int c = 0; c < 5; c++)
          if (SS[r] & (1 << (4 - c))) gfx->fillRect(x + c * size, y + r * size, size, size, col);
      p++;
    } else {
      gfx->setCursor(x, y);
      gfx->print((char)*p);
    }
    x += 6 * size;
  }
}

// "°C" (Schriftgroesse 2), zentriert um cx
static void drawDegC(int cx, int cy, uint16_t col) {
  int x0 = cx - 10;
  gfx->drawCircle(x0 + 4, cy - 5, 3, col);
  gfx->setTextSize(2);
  gfx->setTextColor(col);
  gfx->setCursor(x0 + 8, cy - 8);
  gfx->print('C');
}

#define CARD_FILL C(13, 16, 36)    // Kartenhintergrund; Hintergrundfarbe der Anzeige ist C(8, 10, 24) = voll transparent
static void card(int x, int y, int w, int h, uint16_t accent) {
  gfx->fillRoundRect(x, y, w, h, 12, CARD_FILL);              // dezente, fast transparente Kartenfläche
  gfx->drawRoundRect(x, y, w, h, 12, accent);                 // 2 px Rahmen, Außenmaß bleibt w x h
  gfx->drawRoundRect(x + 1, y + 1, w - 2, h - 2, 11, accent);
}

static inline void polar(int cx, int cy, float r, float aDeg, int &x, int &y) {
  x = cx + (int)lroundf(r * cosf(aDeg * DEG_TO_RAD));
  y = cy + (int)lroundf(r * sinf(aDeg * DEG_TO_RAD));
}
static void arcSeg(int cx, int cy, float r0, float r1, float a0, float a1, uint16_t col) {
  int x0, y0, x1, y1, x2, y2, x3, y3;
  polar(cx, cy, r0, a0, x0, y0); polar(cx, cy, r1, a0, x1, y1);
  polar(cx, cy, r1, a1, x2, y2); polar(cx, cy, r0, a1, x3, y3);
  gfx->fillTriangle(x0, y0, x1, y1, x2, y2, col);
  gfx->fillTriangle(x0, y0, x2, y2, x3, y3, col);
}

// ---- Anzeige-Zustand (weich nachgeführt) ----
static float dSpeed = 0, dSoc = 0, dOut = 0, dBat = 0;
static float roadOffset = 0;
static bool haveSoc = false, haveOut = false, haveBat = false;

static void ease(float &cur, float target, bool &have) {
  if (isnan(target)) { have = false; return; }
  if (!have) { cur = target; have = true; return; }
  cur += (target - cur) * 0.2f;
}

// Layout (Querformat 640 x 172):
//   [Akku 12] [Reichweite 104] [      Tacho (Mitte, dominant)      ] [Außentemp 452] [Akkutemp 544]
#define CARD_Y 36
#define CARD_W 84
#define CARD_H 116   // alle vier Karten teilen sich CARD_W x CARD_H und CARD_Y
#define DIM    C(140, 150, 200)
#define INFO_COL C(185, 195, 235)   // einheitliche Textfarbe fuer Datum, Uhrzeit und Akku-Prozent
#define BORDER C(95, 108, 190)      // fester Kartenrahmen, ändert sich nie mit den Werten

// ---- Weiss-Matrix: Geschwindigkeit als weisse Punktmatrix (5x7 Punkte je Ziffer, bis 3 Stellen) ----
static const uint8_t MATRIX_DIGITS[10][7] = {
  {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
  {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E}, {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
  {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
  {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C} };
static void drawMatrixSpeed(int v, int cx, int cy) {
  const int pitch = 9, dr = 4, digitW = 5 * pitch, gap = 9;
  v = constrain(v, 0, 999);
  char b[4]; snprintf(b, sizeof b, "%d", v);
  int n = (int)strlen(b);
  int x0 = cx - (n * digitW + (n - 1) * gap) / 2 + pitch / 2, y0 = cy - (7 * pitch) / 2 + pitch / 2;
  const uint16_t on = C(235, 240, 255);
  for (int d = 0; d < n; d++) {                                     // nur die Ziffern selbst, aus Punkten; kein Feld, keine Hintergrundpunkte
    int dx = x0 + d * (digitW + gap);
    for (int row = 0; row < 7; row++) {
      uint8_t bits = MATRIX_DIGITS[b[d] - '0'][row];
      for (int col = 0; col < 5; col++)
        if (bits & (0x10 >> col)) gfx->fillCircle(dx + col * pitch, y0 + row * pitch, dr, on);
    }
  }
}

// ---- Tacho (Mitte, größtes Element) ----
static void drawSpeed(float kmh, float odo) {
  const int cx = LW / 2, cy = LH / 2;                              // Tacho mittig im Display (waagerecht und senkrecht)
  const float a0 = 135.0f, sweep = 270.0f;
  const uint8_t style = speedStyle;
  float frac = constrain(kmh / MAX_SPEED_KMH, 0.0f, 1.0f);
  const uint16_t blue = C(70, 140, 255);

  if (style == 0 || style == 1) {                                  // 0: Farbverlauf, 1: einfarbig blau
    for (float a = 0; a < sweep; a += 3.0f) arcSeg(cx, cy, 74, 82, a0 + a, a0 + a + 3.6f, C(30, 36, 70));
    for (float a = 0; a < sweep * frac; a += 3.0f) {
      float e = min(a + 3.6f, sweep * frac);
      arcSeg(cx, cy, 72, 84, a0 + a, a0 + e, style == 0 ? rampSpeed(a / sweep) : blue);
    }
    if (kmh >= 0.5f) {                                             // leuchtender Punkt (bei Stillstand ausgeblendet)
      int px, py; polar(cx, cy, 78, a0 + sweep * frac, px, py);
      gfx->fillCircle(px, py, 7, style == 0 ? rampSpeed(frac) : blue);
      gfx->fillCircle(px, py, 3, COL_WHITE);
    }
  } else if (style == 2) {                                         // duenne Einzelsegmente wie bei einem Zifferblatt
    const int ticks = 45;                                          // alle 6 Grad
    for (int i = 0; i <= ticks; i++) {
      float ang = a0 + sweep * i / ticks;
      bool lit = (float)i / ticks <= frac && kmh >= 0.5f;
      uint16_t col = lit ? rampSpeed((float)i / ticks) : C(40, 46, 88);
      arcSeg(cx, cy, 70, 84, ang - 0.9f, ang + 0.9f, col);                    // alle Striche gleich lang
    }
  }                                                                // 3 und 4: ohne Ring

  int v = (int)lroundf(kmh);
  if (style == 5) {                                                // Weiss-Matrix
    drawMatrixSpeed(v, cx, cy - 8);
    txtDE(L->kmh, cx, cy + 42, 2, DIM);
  } else {
  char b[8]; snprintf(b, sizeof b, "%d", v);
  const bool big = style >= 3;                                     // ohne Ring: groessere Ziffern
  txtC(b, cx, cy - (big ? 14 : 8), big ? 9 : 7, COL_WHITE);
  txtDE(L->kmh, cx, big ? cy + 46 : cy + 40, 2, DIM);
  }

  // Gesamtkilometer unten (in der Oeffnung des Rings)
  char ob[20];
  if (!isnan(odo) && odo >= 0) snprintf(ob, sizeof ob, "%ld %s", lroundf(odo), L->kmUnit);
  else snprintf(ob, sizeof ob, "-- %s", L->kmUnit);
  txtDE(ob, cx, 157, strlen(ob) <= 9 ? 2 : 1,
        isnan(odo) ? DIM : C(150, 158, 205));
}

// ---- Akku (links) ----
static void drawBattery(int x, float soc, bool ok, float t) {
  uint16_t acc = ok ? (soc <= 15 ? C(255, 60, 90) : soc <= 30 ? C(255, 170, 0) : C(0, 230, 140)) : C(90, 95, 130);
  card(x, CARD_Y, CARD_W, CARD_H, BORDER);
  txtDE(L->battery, x + CARD_W / 2, CARD_Y + 10, 1, DIM);
  const int bw = 28, bh = 58, bx = x + (CARD_W - bw) / 2, by = CARD_Y + 22;
  gfx->fillRoundRect(bx + 9, by - 5, 10, 6, 2, acc);
  gfx->drawRoundRect(bx, by, bw, bh, 6, acc);
  uint8_t ar = (acc >> 11) << 3, ag = ((acc >> 5) & 63) << 2, ab = (acc & 31) << 3;
  for (int i = 0; i < 10; i++) {
    int sy = by + bh - 3 - 4 - i * 5;
    bool lit = ok && soc > i * 10;
    uint16_t col = C(30, 36, 70);
    if (lit) {
      col = acc;
      if (soc <= (i + 1) * 10) {                                   // oberstes Segment pulsiert
        float p = 0.65f + 0.35f * sinf(t * 4.0f);
        col = lerpC(30, 36, 70, ar, ag, ab, p);
      }
    }
    gfx->fillRoundRect(bx + 4, sy, bw - 8, 4, 2, col);
  }
  char b[8];
  if (ok) snprintf(b, sizeof b, "%d%%", (int)lroundf(soc)); else strcpy(b, "--");
  txtC(b, x + CARD_W / 2, CARD_Y + 98, 2, ok ? COL_WHITE : C(90, 95, 130));
}

// ---- Reichweite (links) ----
static void drawRange(int x, float km, bool ok, float speed) {
  uint16_t acc = C(120, 110, 255);
  card(x, CARD_Y, CARD_W, CARD_H, BORDER);
  int mx = x + CARD_W / 2;
  txtDE(L->range, mx, CARD_Y + 10, 1, DIM);
  char b[8];
  if (ok) snprintf(b, sizeof b, "%d", (int)lroundf(km)); else strcpy(b, "--");
  txtC(b, mx, CARD_Y + 36, 3, COL_WHITE);
  txtDE(L->kmUnit, mx, CARD_Y + 58, 2, acc);

  // Straße mit animierten Strichen + Auto
  const int ry = CARD_Y + 92, rx0 = x + 6, rx1 = x + CARD_W - 6;
  gfx->fillRoundRect(rx0, ry - 10, rx1 - rx0, 20, 5, C(28, 32, 62));
  roadOffset += speed * 0.04f + 0.3f;
  int off = (int)roadOffset % 12;
  for (int xx = rx0 - off; xx < rx1; xx += 12) {
    int xs = max(xx, rx0 + 2), xe = min(xx + 6, rx1 - 2);
    if (xe > xs) gfx->fillRect(xs, ry + 5, xe - xs, 2, C(200, 200, 230));
  }
  int bounce = (int)(sinf(millis() * 0.02f) * (speed > 3 ? 1.0f : 0));
  gfx->fillRoundRect(mx - 14, ry - 7 + bounce, 28, 9, 4, acc);
  gfx->fillRoundRect(mx - 8, ry - 11 + bounce, 16, 6, 3, C(170, 160, 255));
  gfx->fillCircle(mx - 7, ry + 3 + bounce, 3, C(10, 12, 30));
  gfx->fillCircle(mx + 7, ry + 3 + bounce, 3, C(10, 12, 30));
}

// ---- Thermometer (rechts) ----
// ---- Frostwarnung: Eiskristall, pulsiert eisblau/weiss, solange die Aussentemperatur <= FROST_WARN_C liegt ----
static bool frostWarn() { return haveOut && dOut <= FROST_WARN_C; }
static void drawFrost(int cx, int cy, int r) {
  float ph = 0.5f + 0.5f * sinf(millis() * 0.006f);
  uint16_t col = lerpC(120, 200, 255, 235, 248, 255, ph);
  for (int a = 0; a < 180; a += 60) {                               // drei Hauptarme
    float ca = cosf(a * DEG_TO_RAD), sa = sinf(a * DEG_TO_RAD);
    gfx->drawLine(cx - (int)lroundf(r * ca), cy - (int)lroundf(r * sa), cx + (int)lroundf(r * ca), cy + (int)lroundf(r * sa), col);
    gfx->drawLine(cx - (int)lroundf(r * ca) + 1, cy - (int)lroundf(r * sa), cx + (int)lroundf(r * ca) + 1, cy + (int)lroundf(r * sa), col);
  }
  for (int a = 0; a < 360; a += 60) {                               // kleine Zacken an den Armspitzen
    float ca = cosf(a * DEG_TO_RAD), sa = sinf(a * DEG_TO_RAD);
    int bx = cx + (int)lroundf(r * 0.62f * ca), by = cy + (int)lroundf(r * 0.62f * sa);
    for (int d = -1; d <= 1; d += 2) {
      float a2 = (a + d * 50) * DEG_TO_RAD;
      gfx->drawLine(bx, by, bx + (int)lroundf(r * 0.32f * cosf(a2)), by + (int)lroundf(r * 0.32f * sinf(a2)), col);
    }
  }
}

static void drawThermo(int x, const char *label, float t, bool ok, float tmin, float tmax, bool frost = false) {
  float frac = ok ? constrain((t - tmin) / (tmax - tmin), 0.0f, 1.0f) : 0.0f;
  uint16_t col = ok ? rampTemp(frac) : C(90, 95, 130);
  card(x, CARD_Y, CARD_W, CARD_H, BORDER);
  txtDE(label, x + CARD_W / 2, CARD_Y + 10, 1, DIM);
  const int cx = x + 16, top = CARD_Y + 22, bot = CARD_Y + 76;
  gfx->fillRoundRect(cx - 5, top, 10, bot - top, 5, C(30, 36, 70));
  if (ok) {
    int fh = 4 + (int)((bot - top - 4) * frac);
    gfx->fillRoundRect(cx - 3, bot - fh, 6, fh + 4, 3, col);
  }
  gfx->fillCircle(cx, bot + 8, 10, C(30, 36, 70));
  gfx->fillCircle(cx, bot + 8, 7, col);
  for (int i = 0; i < 5; i++) {                                   // Skalenstriche
    int ty = top + 3 + i * ((bot - top - 6) / 4);
    gfx->drawFastHLine(cx + 8, ty, 4, C(90, 100, 150));
  }
  char b[8];
  if (ok) snprintf(b, sizeof b, "%d", (int)lroundf(t)); else strcpy(b, "--");
  txtC(b, x + 56, CARD_Y + 46, 2, ok ? COL_WHITE : C(90, 95, 130));
  drawDegC(x + 56, CARD_Y + 68, col);
  if (frost) drawFrost(x + 56, CARD_Y + 96, 11);                  // Frostwarnung unter dem Wert
}

// ---- Batteriesymbol des Boards (26x13 px): <=15 % rot, 16-30 % gelb, 31-100 % gruen, ohne Wert durchgestrichen ----
static void drawBoardBatteryIcon(int x, int y, int pct, bool ok) {
  const int w = 26, h = 13;
  uint16_t col = !ok ? C(120, 125, 150) : (pct <= 15 ? C(255, 60, 90) : (pct <= 30 ? C(255, 200, 0) : C(0, 230, 140)));
  gfx->drawRoundRect(x, y, w, h, 3, col);
  gfx->fillRect(x + w, y + 4, 2, h - 8, col);                  // Pluspol
  if (ok) {
    int fw = (pct * (w - 6)) / 100;
    if (pct > 0 && fw < 1) fw = 1;
    gfx->fillRect(x + 3, y + 3, fw, h - 6, col);
  } else {                                                      // durchgestrichen
    gfx->drawLine(x - 3, y + h + 3, x + w + 4, y - 3, C(255, 60, 90));
    gfx->drawLine(x - 3, y + h + 2, x + w + 4, y - 4, C(255, 60, 90));
  }
}

// ---- Datum (oben links), Uhrzeit + Board-Akku (oben rechts) ----
static void drawClock() {
  time_t now = time(nullptr);
  struct tm ti;
  bool ok = (now > 1700000000) && localtime_r(&now, &ti);     // erst gueltig, wenn aus RTC oder per NTP gesetzt
  char tb[8], db[20];
  if (ok) {
    bool colon = ((millis() / 500) % 2) == 0;                  // blinkender Doppelpunkt
    snprintf(tb, sizeof tb, "%02d%c%02d", ti.tm_hour, colon ? ':' : ' ', ti.tm_min);
    snprintf(db, sizeof db, "%s %02d.%02d.%04d", L->weekday[ti.tm_wday], ti.tm_mday, ti.tm_mon + 1, ti.tm_year + 1900);
  } else {
    strcpy(tb, "--:--"); strcpy(db, "--.--.----");
  }
  // Datum: Wochentag am Freitag/Samstag gruen, sonst wie der Rest
  if (ok) {
    char wd[3] = {db[0], db[1], 0};
    int x0 = 100 - (int)strlen(db) * 6;                        // zentriert um x=100 (Schriftgroesse 2 = 12 px je Zeichen)
    bool weekendStart = (ti.tm_wday == 5 || ti.tm_wday == 6);  // 5 = Freitag, 6 = Samstag
    gfx->setTextSize(2);
    gfx->setTextColor(weekendStart ? C(0, 230, 140) : INFO_COL);
    gfx->setCursor(x0, 6);
    gfx->print(wd);
    gfx->setTextColor(INFO_COL);
    gfx->setCursor(x0 + 24, 6);
    gfx->print(db + 2);
  } else {
    txtC(db, 100, 14, 2, INFO_COL);
  }
  txtC(tb, 488, 14, 2, INFO_COL);                                 // Uhrzeit, linksbuendig ab x=458

  bool bok = (batPct >= 0);
  drawBoardBatteryIcon(545, 8, batPct, bok);                   // Batteriesymbol hinter der Uhrzeit
  char pb[8];
  if (bok) snprintf(pb, sizeof pb, "%d%%", batPct); else strcpy(pb, "--");
  gfx->setTextSize(2);
  gfx->setTextColor(INFO_COL);
  gfx->setCursor(577, 6);
  gfx->print(pb);
}

// ---- Programmversion klein unten rechts ----
static void drawVersion() {
  char b[16];
  snprintf(b, sizeof b, "V%s", FW_VERSION);
  gfx->setTextSize(1);
  gfx->setTextColor(C(110, 120, 170));
  gfx->setCursor(BULB_X - 16 - (int)strlen(b) * 6, LH - 12);       // links neben der Gluehlampe
  gfx->print(b);
}

// ---- Gluehlampen-Symbol unten rechts (Tippen oeffnet den Helligkeitsdialog) ----
static void drawBulbShape(int cx, int cy, float sc, uint16_t glass, uint16_t base) {
  int r = (int)lroundf(5 * sc);
  gfx->fillCircle(cx, cy - (int)lroundf(2 * sc), r, glass);
  gfx->fillRect(cx - (int)lroundf(2 * sc), cy + (int)lroundf(3 * sc), (int)lroundf(5 * sc), max(1, (int)lroundf(1.5f * sc)), base);
  gfx->fillRect(cx - (int)lroundf(1 * sc), cy + (int)lroundf(5 * sc), (int)lroundf(3 * sc), max(1, (int)lroundf(1.5f * sc)), base);
}
static void drawBulbButton() {
  gfx->fillCircle(BULB_X, BULB_Y, 9, C(22, 26, 56));
  gfx->drawCircle(BULB_X, BULB_Y, 9, C(60, 68, 130));
  drawBulbShape(BULB_X, BULB_Y, 1.0f, C(255, 220, 80), C(150, 160, 200));
}

// ---- Helligkeitsdialog (modal): Schieberegler, schliesst 2 s nach dem Loslassen ----
static void drawBrightnessDialog() {
  if (!dimOpen) return;
  for (int y = 0; y < LH; y += 2) gfx->drawFastHLine(0, y, LW, C(0, 0, 0));      // Hintergrund abdunkeln (Zeilenraster)
  const int bx = DIM_BOX_X, by = DIM_BOX_Y, bw = DIM_BOX_W, bh = DIM_BOX_H;
  gfx->fillRoundRect(bx, by, bw, bh, 14, C(20, 24, 54));
  gfx->drawRoundRect(bx, by, bw, bh, 14, BORDER);
  gfx->drawRoundRect(bx + 1, by + 1, bw - 2, bh - 2, 13, BORDER);
  int pct = blPct;
  uint16_t sun = C(255, 220, 80);
  drawBulbShape(bx + 40, DIM_SL_Y, 2.4f, sun, C(150, 160, 200));
  int tw = DIM_SL_X1 - DIM_SL_X0;
  gfx->fillRoundRect(DIM_SL_X0, DIM_SL_Y - 5, tw, 10, 5, C(40, 46, 90));
  int kx = DIM_SL_X0 + (int)lroundf((pct - BL_MIN_PCT) * tw / (100.0f - BL_MIN_PCT));
  gfx->fillRoundRect(DIM_SL_X0, DIM_SL_Y - 5, max(4, kx - DIM_SL_X0), 10, 5, sun);
  gfx->fillCircle(kx, DIM_SL_Y, 13, COL_WHITE);
  gfx->fillCircle(kx, DIM_SL_Y, 9, sun);
  char b[8]; snprintf(b, sizeof b, "%d%%", pct);
  txtC(b, bx + bw - 56, DIM_SL_Y, 3, COL_WHITE);
}

// ---- Touch-Kalibrierung: schwarzer Schirm mit Zielkreuz ----
static void drawCalibration() {
  if (calStep == 0) return;
  int i = constrain((int)calStep - 1, 0, 2);
  int x = CAL_PX[i], y = CAL_PY[i];
  gfx->fillScreen(COL_BLACK);
  gfx->drawCircle(x, y, 14, C(255, 220, 80));
  gfx->drawFastHLine(x - 22, y, 45, COL_WHITE);
  gfx->drawFastVLine(x, y - 22, 45, COL_WHITE);
  char b[16]; snprintf(b, sizeof b, "TOUCH %d/3", (int)calStep);
  txtC(b, 320, 70, 4, COL_WHITE);
  txtC("TAP +", 320, 108, 2, C(255, 220, 80));
}

// ---- Statussymbol links unten ----
static void drawStatus(uint8_t s) {
  static const uint16_t cols[] = {0xFD20, 0xFD20, 0xFFE0, 0x07E0, 0x07FF};
  float pulse = (s == 3 || s == 4) ? 1.0f : (0.5f + 0.5f * sinf(millis() * 0.008f));
  gfx->fillCircle(STATUS_SYM_X, STATUS_SYM_Y, 9, C(22, 26, 56));                       // Statussymbol links unten (Doppel-Tipp oeffnet das Statusfenster)
  gfx->drawCircle(STATUS_SYM_X, STATUS_SYM_Y, 9, C(60, 68, 130));
  gfx->fillCircle(STATUS_SYM_X, STATUS_SYM_Y, 4 + (pulse > 0.8f ? 0 : 1), cols[s]);
}

// ---- Hintergrund mit leichtem Funkeln ----
static void drawBackground(float t) {
  gfx->fillScreen(C(0, 0, 0));                                  // tiefschwarzer Hintergrund mit funkelnden Sternen
  for (int i = 0; i < 20; i++) {
    int x = (i * 53 + 17) % LW, y = (i * 97 + 31) % LH;
    float p = 0.5f + 0.5f * sinf(t * 1.5f + i);
    gfx->drawPixel(x, y, lerpC(0, 0, 0, 150, 160, 220, p));
  }
}

// ============================================================
//  DEMO-DATEN
// ============================================================
// Einmaliger Durchlauf: f = 0..1 über die Demo-Dauer
static DemoVals demoValues(float f) {
  float s = sinf(PI * f);
  DemoVals d;
  d.speed = cfgDemoMaxKmh * s;
  d.soc   = 100.0f * (0.5f - 0.5f * cosf(2.0f * PI * f));
  d.tOut  = -10.0f + 45.0f * s;
  d.tBat  = 5.0f + 40.0f * s;
  return d;
}

// ============================================================
//  AUSGABE: Layout 640x172 (quer) -> native Panel-Lage 172x640 (hochkant)
//  Der Controller wird unverändert im Hochformat betrieben, die Drehung
//  passiert hier in Software.
// ============================================================
static uint16_t *rotBuf = nullptr;

static void pushFrame() {
  uint16_t *src = gfx->getFramebuffer();
  if (!rotBuf) rotBuf = (uint16_t *)ps_malloc((size_t)W * H * 2);
  if (!rotBuf) return;
  for (int y = 0; y < LH; y++) {
    const uint16_t *row = src + (size_t)y * LW;
    for (int x = 0; x < LW; x++) {
#if FLIP_180
      rotBuf[(size_t)(LW - 1 - x) * W + y] = row[x];             // 90° gegen den Uhrzeigersinn
#else
      rotBuf[(size_t)x * W + (LH - 1 - y)] = row[x];             // 90° im Uhrzeigersinn
#endif
    }
  }
  panel->draw16bitRGBBitmap(0, 0, rotBuf, W, H);
}

// ============================================================
//  START-ANIMATION MIT COPYRIGHT
//  Ablauf: Titel baut sich Buchstabe für Buchstabe auf (mit Lichtreflex),
//  Linie fährt auseinander, darunter blendet das Copyright ein.
//  (Die seitlichen Ringe sind auskommentiert.) BOOT-Taste überspringt die Animation.
// ============================================================
static uint32_t demoStart = 0;   // Startzeitpunkt der Demo (nach der Start-Animation)

static float clamp01(float x) { return x < 0 ? 0 : (x > 1 ? 1 : x); }
static float smooth01(float x) { x = clamp01(x); return x * x * (3.0f - 2.0f * x); }

// Farbe abdunkeln (k = 0..1), simuliert Einblenden/Ausblenden auf dem dunklen Hintergrund
static uint16_t fadeC(uint16_t c, float k) {
  k = clamp01(k);
  uint8_t r = ((c >> 11) & 31) * k, g = ((c >> 5) & 63) * k, b = (c & 31) * k;
  return (r << 11) | (g << 5) | b;
}

static void drawCopyrightIcon(int cx, int cy, uint16_t col) {
  gfx->drawCircle(cx, cy, 11, col);
  gfx->setTextSize(2);
  gfx->setTextColor(col);
  gfx->setCursor(cx - 5, cy - 7);
  gfx->print('C');
}

// Text mit Umlauten (UTF-8 im Quelltext -> Zeichensatz 437 der Standardschrift), Schriftgroesse 2 (12 px je Zeichen)
static int cpLen(const char *s) { int n = 0; for (const uint8_t *p = (const uint8_t *)s; *p; p++) if ((*p & 0xC0) != 0x80) n++; return n; }
static void cpPrint(const char *s) {
  for (const uint8_t *p = (const uint8_t *)s; *p; p++) {
    if (p[0] == 0xC3 && p[1]) {
      char c = '?';
      switch (p[1]) { case 0xA4: c = (char)0x84; break; case 0xB6: c = (char)0x94; break; case 0xBC: c = (char)0x81; break;
                      case 0x84: c = (char)0x8E; break; case 0x96: c = (char)0x99; break; case 0x9C: c = (char)0x9A; break; }
      gfx->print(c); p++;
    } else gfx->print((char)*p);
  }
}

static void splashScreen() {
#if SPLASH_DURATION_MS > 0
  const char *title = L->splashTitle;
  const int n = (int)strlen(title), cw = 24, x0 = LW / 2 - (n * cw) / 2;
  uint32_t start = millis();
  for (;;) {
    float t = (float)(millis() - start);
    if (t >= SPLASH_DURATION_MS || digitalRead(BTN_PIN) == LOW) break;
    float out = clamp01((SPLASH_DURATION_MS - t) / 500.0f);           // Ausblenden am Ende

    drawBackground(t / 1000.0f);

    // Titel: Buchstaben erscheinen nacheinander, Lichtreflex läuft darüber
    float shinePos = (t - 900.0f) / 90.0f;
    gfx->setTextSize(4);
    for (int i = 0; i < n; i++) {
      if (title[i] == ' ') continue;
      float a = smooth01((t - 100 - i * 70) / 220.0f);
      if (a <= 0) continue;
      float d = i - shinePos;
      float shine = expf(-d * d / 2.5f);
      uint16_t base = lerpC(0, 230, 200, 140, 110, 255, i / (float)(n - 1));
      uint8_t br = ((base >> 11) & 31) << 3, bg = ((base >> 5) & 63) << 2, bb = (base & 31) << 3;
      uint16_t col = lerpC(br, bg, bb, 255, 255, 255, shine * 0.85f);
      gfx->setTextColor(fadeC(col, a * out));
      gfx->setCursor(x0 + i * cw, 54 + (int)((1.0f - a) * 12.0f));
      gfx->print(title[i]);
    }

    // Linie fährt von der Mitte auseinander
    float lw = 300.0f * smooth01((t - 500) / 1000.0f);
    for (int x = (int)(LW / 2 - lw / 2); x < (int)(LW / 2 + lw / 2); x += 2) {
      float k = (x - (LW / 2 - 150)) / 300.0f;
      gfx->fillRect(x, 98, 2, 3, fadeC(lerpC(0, 230, 200, 140, 110, 255, k), out));
    }

    // Copyright direkt unter der Linie
    float ca = smooth01((t - 1200) / 700.0f) * out;
    int n2 = cpLen(COPYRIGHT_POST);
    int tw = 22 + 10 + n2 * 12, cx0 = LW / 2 - tw / 2;                       // Copyright-Zeichen + Abstand + Text (Schriftgröße 2)
    uint16_t cc = fadeC(C(170, 180, 230), ca);
    drawCopyrightIcon(cx0 + 11, 124, cc);
    gfx->setTextSize(2);
    gfx->setTextColor(cc);
    gfx->setCursor(cx0 + 32, 116);
    cpPrint(COPYRIGHT_POST);

    char vb[24];
    snprintf(vb, sizeof vb, "%s %s", L->versionWord, FW_VERSION);              // Programmversion unter dem Copyright
    txtC(vb, LW / 2, 150, 1, fadeC(C(130, 140, 190), ca));

    pushFrame();
    delay(5);
  }
#endif
  { uint32_t t0 = millis(); while (digitalRead(BTN_PIN) == LOW && millis() - t0 < 1000) delay(10); }  // Taste loslassen, sonst wechselt das Profil
  demoStart = millis();
}

#if BOARD_VERSION == 2
// V2 (noch ungetestet): TCA9554 (0x20, A2:A0 = 000) steuert Panel-Reset (EXIO5), Backlight-Enable (EXIO1)
// und die Systemspannung (EXIO6, haelt den Akkubetrieb am Leben)
static uint8_t tcaOut = 0;
static bool tcaWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(0x20);
  Wire.write(reg); Wire.write(val);
  return Wire.endTransmission() == 0;
}
static void v2PowerAndReset() {
  tcaOut = (1 << 6) | (1 << 5);                       // SYS_EN an, Reset hoch
  bool ok = tcaWrite(0x01, tcaOut) && tcaWrite(0x03, 0x9D);   // EXIO1, 5, 6 als Ausgang
  delay(30); tcaOut &= ~(1 << 5); tcaWrite(0x01, tcaOut);     // Reset-Puls 30/250/30 ms
  delay(250); tcaOut |= (1 << 5); tcaWrite(0x01, tcaOut);
  delay(30);
  dbg(1, "SYS", "V2: Expander %s", ok ? "initialisiert" : "NICHT erreichbar (Adresse 0x20?)");
}
static void v2BacklightEnable() { tcaOut |= (1 << 1); tcaWrite(0x01, tcaOut); }
#endif

static int lerpI(int a, int b, float k) { return a + (int)lroundf((b - a) * k); }

// ---- Profilname gross einblenden (nach dem Umschalten mit der BOOT-Taste) ----
static void drawProfileOverlay() {
  uint32_t now = millis(), until = profShowUntil, from = profShowFrom;
  if (until == 0 || (int32_t)(now - until) >= 0) return;
  int32_t el = (int32_t)(now - from), rem = (int32_t)(until - now);
  float k = smooth01(min(clamp01((el < 0 ? 0 : el) / 160.0f), clamp01(rem / 200.0f)));    // kurz ein- und ausblenden (Aufziehen)
  const int cw = 400, ch = 100, cx = LW / 2, cy = LH / 2;
  int w = lerpI(cw / 3, cw, k), h = lerpI(ch / 3, ch, k);
  gfx->fillRoundRect(cx - w / 2, cy - h / 2, w, h, 16, C(20, 24, 54));
  gfx->drawRoundRect(cx - w / 2, cy - h / 2, w, h, 16, C(120, 110, 255));
  gfx->drawRoundRect(cx - w / 2 + 1, cy - h / 2 + 1, w - 2, h - 2, 15, C(120, 110, 255));
  if (k < 0.95f) return;
  txtC(L->profileLabel, cx, cy - 26, 1, DIM);
  txtC(PROFILES[profIdx].name, cx, cy + 6, 4, COL_WHITE);
  char b[24]; snprintf(b, sizeof b, "CAN %s/500", String(PROFILES[profIdx].proto) == "7" ? "29" : "11");
  txtC(b, cx, cy + 34, 1, INFO_COL);
}

// ---- Name der Tacho-Ansicht, kurz oben mittig (nach dem Wischen) ----
static void drawStyleLabel() {
  uint32_t now = millis(), until = styleLabelUntil;
  if (until == 0 || (int32_t)(now - until) >= 0) return;
  char b[40];
  if (labelKind == 1) snprintf(b, sizeof b, "%d/%d  %s", viewPage + 1, PAGE_COUNT, L->pageName[viewPage % PAGE_COUNT]);
  else snprintf(b, sizeof b, "%d/%d  %s", speedStyle + 1, SPEED_STYLE_COUNT, L->styleName[speedStyle % SPEED_STYLE_COUNT]);
  int w = (int)strlen(b) * 12 + 36, h = 30, x = LW / 2 - w / 2, y = 6;
  gfx->fillRoundRect(x, y, w, h, 15, C(20, 24, 54));
  gfx->drawRoundRect(x, y, w, h, 15, BORDER);
  txtC(b, LW / 2, y + h / 2, 2, COL_WHITE);
}

// ---- Fahrtdaten (nur Live): Strecke, Zeit, Verbrauch seit Start, Verlauf der letzten 30 Minuten ----
static float tripDistKm = 0, tripE0 = NAN, tripEnergy = NAN;
static uint32_t tripStartMs = 0, tripMovMs = 0, tripLastMs = 0;
struct TripSmp { float d, e; };
static TripSmp curRing[19]; static int curN = 0;                 // alle 10 s: Strecke/Energie, daraus der aktuelle Verbrauch (letzte 3 min)
static float histCons[60], histSoc[60]; static int histN = 0;    // alle 30 s ein Punkt (aeltester links)
static float histPrevD = NAN, histPrevE = NAN;

static void tripUpdate(bool live, float speed, float energyKwh, float socNow, bool socOk) {
  uint32_t now = millis();
  if (!live) { tripLastMs = now; return; }
  if (tripStartMs == 0) { tripStartMs = now; tripLastMs = now; }
  uint32_t dt = now - tripLastMs; tripLastMs = now;
  if (dt > 2000) dt = 2000;                                      // Luecken (z.B. Dialoge) nicht aufsummieren
  float v = isnan(speed) ? 0.0f : speed;
  tripDistKm += v * dt / 3600000.0f;
  if (v >= 3.0f) tripMovMs += dt;
  if (!isnan(energyKwh)) {
    if (isnan(tripE0)) tripE0 = energyKwh;
    tripEnergy = energyKwh;
  }
  static uint32_t lastCur = 0, lastHist = 0;
  if (!isnan(energyKwh) && now - lastCur >= 10000) {
    lastCur = now;
    if (curN == 19) { memmove(curRing, curRing + 1, 18 * sizeof(TripSmp)); curN = 18; }
    curRing[curN++] = { tripDistKm, energyKwh };
  }
  if (now - lastHist >= HIST_STEP_MS) {
    lastHist = now;
    float c = NAN;
    if (!isnan(energyKwh) && !isnan(histPrevE) && tripDistKm - histPrevD >= 0.3f) c = (histPrevE - energyKwh) / (tripDistKm - histPrevD) * 100.0f;
    if (!isnan(c) && (c < -30.0f || c > 100.0f)) c = NAN;
    if (histN == 60) { memmove(histCons, histCons + 1, 59 * sizeof(float)); memmove(histSoc, histSoc + 1, 59 * sizeof(float)); histN = 59; }
    histCons[histN] = c; histSoc[histN] = socOk ? socNow : NAN; histN++;
    histPrevD = tripDistKm; histPrevE = energyKwh;
  }
}
static float tripCurrentCons() {                                 // Verbrauch ueber die letzten ~3 min, NAN bei zu wenig Strecke
  if (curN < 2) return NAN;
  float dd = curRing[curN - 1].d - curRing[0].d;
  if (dd < 0.5f) return NAN;
  float c = (curRing[0].e - curRing[curN - 1].e) / dd * 100.0f;
  return (c < -30.0f || c > 100.0f) ? NAN : c;
}
static float tripAvgCons() {                                     // seit Start
  if (isnan(tripE0) || isnan(tripEnergy) || tripDistKm < 2.0f) return NAN;
  float c = (tripE0 - tripEnergy) / tripDistKm * 100.0f;
  return (c < -30.0f || c > 100.0f) ? NAN : c;
}

static void pageCard(int x, int y, int w, int h, const char *title, const char *val, uint16_t vcol, const char *unit) {
  card(x, y, w, h, BORDER);
  txtC(title, x + w / 2, y + 16, 2, DIM);
  txtC(val, x + w / 2, y + 58, 4, vcol);
  if (unit && unit[0]) txtC(unit, x + w / 2, y + h - 18, (int)strlen(unit) * 12 > w - 10 ? 1 : 2, DIM);
}
static void fmtVal(char *b, size_t n, float v, int dec) { if (isnan(v)) strcpy(b, "--"); else snprintf(b, n, "%.*f", dec, v); }

static void drawPageConsumption(float consAvg, float energyKwh, float range) {
  const uint16_t green = C(40, 210, 140), amber = C(255, 220, 80), blue = C(70, 140, 255);
  char b[24], u[24];
  fmtVal(b, sizeof b, consAvg, 1);
  pageCard(12, CARD_Y, 190, CARD_H, L->pgAvg, b, COL_WHITE, "kWh/100km");
  float cur = tripCurrentCons();
  fmtVal(b, sizeof b, cur, 1);
  uint16_t cc = isnan(cur) || isnan(consAvg) ? DIM : (cur <= consAvg ? green : amber);
  card(224, CARD_Y, 192, CARD_H, BORDER);
  txtC(L->pgNow, 320, CARD_Y + 16, 2, DIM);
  txtC(b, 320, CARD_Y + 58, 4, cc);
  if (!isnan(cur) && !isnan(consAvg)) {                                     // Balken: aktuell gegen Schnitt (Mitte = Schnitt)
    int bw = 152, bx = 244, by = CARD_Y + 82;
    gfx->fillRoundRect(bx, by, bw, 8, 4, C(40, 46, 90));
    float f = constrain(cur / (consAvg * 2.0f), 0.0f, 1.0f);
    gfx->fillRoundRect(bx, by, max(4, (int)(bw * f)), 8, 4, cc);
    gfx->drawFastVLine(bx + bw / 2, by - 3, 14, COL_WHITE);
    txtC(cur <= consAvg ? L->pgBelow : L->pgAbove, 320, CARD_Y + 104, 1, DIM);
  }
  fmtVal(b, sizeof b, energyKwh, 1);
  if (!isnan(range)) snprintf(u, sizeof u, "kWh = %d km", (int)lroundf(range)); else strcpy(u, "kWh");
  pageCard(438, CARD_Y, 190, CARD_H, L->pgEnergy, b, blue, u);
}

static void drawPageTrip() {
  const uint16_t green = C(40, 210, 140), blue = C(70, 140, 255);
  char b[24];
  uint32_t el = tripStartMs ? (millis() - tripStartMs) / 1000 : 0;
  fmtVal(b, sizeof b, tripDistKm, 1);
  pageCard(12, CARD_Y, 150, CARD_H, L->pgDist, b, COL_WHITE, "km");
  snprintf(b, sizeof b, "%lu:%02lu", (unsigned long)(el / 3600), (unsigned long)((el / 60) % 60));
  pageCard(174, CARD_Y, 150, CARD_H, L->pgTime, b, COL_WHITE, "h:min");
  float avgSpd = tripMovMs > 20000 ? tripDistKm / (tripMovMs / 3600000.0f) : NAN;
  fmtVal(b, sizeof b, avgSpd, 0);
  pageCard(336, CARD_Y, 150, CARD_H, L->pgSpeed, b, blue, L->pgSpeedUnit);
  fmtVal(b, sizeof b, tripAvgCons(), 1);
  pageCard(498, CARD_Y, 130, CARD_H, L->pgCons, b, green, "kWh/100km");
}

static void plotSeries(const float *v, int n, int x1, int step, int ytop, int ybot, uint16_t col) {
  float lo = 1e9f, hi = -1e9f; int cnt = 0;
  for (int i = 0; i < n; i++) if (!isnan(v[i])) { lo = min(lo, v[i]); hi = max(hi, v[i]); cnt++; }
  if (cnt < 1) return;
  float span = hi - lo, minSpan = (col == C(40, 210, 140)) ? 10.0f : 2.0f;
  if (span < minSpan) { float mid = (hi + lo) / 2; lo = mid - minSpan / 2; hi = mid + minSpan / 2; span = minSpan; }
  int px = -1, py = 0;
  for (int i = 0; i < n; i++) {
    if (isnan(v[i])) { px = -1; continue; }
    int x = x1 - (n - 1 - i) * step, y = ybot - (int)lroundf((v[i] - lo) / span * (ybot - ytop));
    if (px >= 0) { gfx->drawLine(px, py, x, y, col); gfx->drawLine(px, py + 1, x, y + 1, col); }
    else gfx->fillCircle(x, y, 2, col);
    px = x; py = y;
  }
  if (px >= 0) gfx->fillCircle(px, py, 3, col);
}

static void drawPageHistory(float consNow, float socNow, bool socOk) {
  const uint16_t green = C(40, 210, 140), blue = C(70, 140, 255);
  card(12, CARD_Y, 440, CARD_H, BORDER);
  gfx->drawFastHLine(28, CARD_Y + 78, 408, C(40, 46, 90));
  gfx->drawFastHLine(28, CARD_Y + 46, 408, C(40, 46, 90));
  if (histN < 2) {
    txtC(L->pgCollect, 232, CARD_Y + 58, 2, DIM);
  } else {
    plotSeries(histSoc, histN, 436, 408 / 59, CARD_Y + 18, CARD_Y + 94, blue);
    plotSeries(histCons, histN, 436, 408 / 59, CARD_Y + 18, CARD_Y + 94, green);
  }
  gfx->setTextSize(1); gfx->setTextColor(DIM);
  gfx->setCursor(28, CARD_Y + 104); gfx->print("-30 min");
  gfx->setCursor(436 - (int)strlen(L->pgNowWord) * 6, CARD_Y + 104); gfx->print(L->pgNowWord);
  char b[24];
  fmtVal(b, sizeof b, consNow, 1);
  card(470, CARD_Y, 158, 54, BORDER);
  gfx->fillCircle(486, CARD_Y + 14, 5, green); gfx->setTextSize(1); gfx->setTextColor(DIM); gfx->setCursor(498, CARD_Y + 11); gfx->print(L->pgCons);
  txtC(b, 549, CARD_Y + 36, 3, COL_WHITE);
  if (socOk) snprintf(b, sizeof b, "%d%%", (int)lroundf(socNow)); else strcpy(b, "--");
  card(470, CARD_Y + 62, 158, 54, BORDER);
  gfx->fillCircle(486, CARD_Y + 76, 5, blue); gfx->setTextSize(1); gfx->setTextColor(DIM); gfx->setCursor(498, CARD_Y + 73); gfx->print(L->pgSoc);
  txtC(b, 549, CARD_Y + 98, 3, COL_WHITE);
}

// ---- Status gross (nach Doppel-Tipp): Details zur OBD-Adapter-Verbindung, danach wieder klein ----

static void drawStatusBig(uint8_t st) {
  static bool wasOpen = false;
  uint32_t now = millis(), until = statusBigUntil, from = statusBigFrom;
  if (until == 0 || (int32_t)(now - until) >= 0) {
    if (wasOpen) { wasOpen = false; dbg(1, "UI", "Status-Fenster geschlossen"); }
    return;
  }
  if (!wasOpen) { wasOpen = true; dbg(1, "UI", "Status-Fenster geoeffnet (Tipp zum Schliessen)"); }
  int32_t el = (int32_t)(now - from), rem = (int32_t)(until - now);      // el < 0, falls der Touch-Task gerade erst gesetzt hat
  float kin = clamp01((el < 0 ? 0 : el) / 180.0f), kout = clamp01(rem / 180.0f);
  float k = smooth01(min(kin, kout));                           // waechst aus dem Statussymbol heraus und schrumpft wieder zurueck
  int x = lerpI(STATUS_SYM_X - 10, 0, k), y = lerpI(STATUS_SYM_Y - 10, 0, k), w = lerpI(20, LW, k), h = lerpI(20, LH, k), r = lerpI(10, 8, k);   // waechst auf die gesamte Bildschirmgroesse
  gfx->fillRoundRect(x, y, w, h, r, C(20, 24, 54));
  gfx->drawRoundRect(x, y, w, h, r, BORDER);
  gfx->drawRoundRect(x + 1, y + 1, w - 2, h - 2, r - 1, BORDER);
  if (k < 0.97f) return;                                        // Inhalt erst zeigen, wenn das Feld voll aufgezogen ist

  static const uint16_t cols[] = {0xFD20, 0xFD20, 0xFFE0, 0x07E0, 0x07FF};
  bool conn = client && client->isConnected();
  const Profile &P = PROFILES[profIdx];
  int tx0 = 16, col2 = LW / 2 + 8;

  gfx->fillCircle(tx0 + 6, 18, 6, cols[st]);                    // Titelzeile: Punkt, Titel, Status
  gfx->setTextSize(2);
  gfx->setTextColor(COL_WHITE);
  gfx->setCursor(tx0 + 22, 10);
  gfx->print(L->stTitle);
  gfx->setTextColor(cols[st]);
  gfx->setTextColor(INFO_COL);                                  // Fahrzeugprofil in der Titelzeile
  gfx->setCursor(250, 10);
  gfx->print(P.name);
  gfx->setTextColor(cols[st]);
  gfx->setCursor(LW - 16 - (int)strlen(L->state[st]) * 12, 10);
  gfx->print(L->state[st]);

  char b[48], v1[12];
  auto sg = [](int8_t o) { return o < 0 ? "--" : (o ? L->stOk : L->stFail); };
  String dn = devName.length() ? devName : String("-"); if (dn.length() > 24) dn = dn.substring(0, 24);
  String da = devAddr.length() ? devAddr : String("-");
  float kw = cfgBattKwh > 0 ? cfgBattKwh : P.usableKwh, cs = cfgConsKwh > 0 ? cfgConsKwh : P.kwhPer100;
  bool le = !isnan(veh.energy), lc = !isnan(veh.cons);
  int ly = 36;
  auto line = [&](int cx, const char *t) { gfx->setTextSize(2); gfx->setTextColor(INFO_COL); gfx->setCursor(cx, ly); gfx->print(t); };
  auto next = [&]() { ly += 18; };

  // Linke Spalte: Adapter und Verbindung
  line(tx0, dn.c_str()); next();
  if (conn) snprintf(b, sizeof b, L->stSignal, bleRssi); else snprintf(b, sizeof b, "%s", L->stNotConnected);
  line(tx0, b); next();
  line(tx0, da.c_str()); next();
  snprintf(b, sizeof b, L->stElm, elmVer, isnan(adapterVolt) ? "--" : (snprintf(v1, sizeof v1, "%.1f", adapterVolt), v1)); line(tx0, b); next();
  snprintf(b, sizeof b, L->stCan, String(P.proto) == "7" ? "29" : "11", cmdVariant); line(tx0, b); next();
  unsigned long tot = reqOk + reqFail;
  snprintf(b, sizeof b, L->stRequests, (unsigned long)reqOk, tot ? (int)(100UL * reqOk / tot) : 0); line(tx0, b); next();
  unsigned long sec = conn ? (millis() - connSince) / 1000UL : 0;
  if (conn) snprintf(b, sizeof b, L->stSince, sec / 60, sec % 60, (unsigned long)connectAttempts);
  else      snprintf(b, sizeof b, L->stAttempt, (unsigned long)connectAttempts);
  line(tx0, b);

  // Rechte Spalte: Signale
  ly = 36;
  { char sd[20]; snprintf(sd, sizeof sd, "%.16s", wifiSsidCur);                     // WLAN: Name und aktiv/inaktiv
    if (wifiSsidCur[0]) snprintf(b, sizeof b, wifiActive ? L->stWifiOn : L->stWifiOff, sd); else snprintf(b, sizeof b, "%s", L->stWifiNone);
    line(col2, b); next(); }
  snprintf(b, sizeof b, "%-7s%s", L->stSpeed, sg(sigOk[0])); line(col2, b); next();
  snprintf(b, sizeof b, "%-7s%s", L->stSoc, sg(sigOk[1])); line(col2, b); next();
  snprintf(b, sizeof b, "%-7s%s", L->stOutside, sg(sigOk[2])); line(col2, b); next();
  snprintf(b, sizeof b, "%-7s%s", L->stBattTemp, sg(sigOk[3])); line(col2, b); next();
  snprintf(b, sizeof b, "%s %s %s", L->stEnergy, sg(sigOk[4]), le ? (snprintf(v1, sizeof v1, "%.1f", (float)veh.energy), v1) : "-"); line(col2, b); next();
  snprintf(b, sizeof b, "%s %s %s", L->stCons, sg(sigOk[5]), lc ? (snprintf(v1, sizeof v1, "%.1f", (float)veh.cons), v1) : "-"); line(col2, b);

  // Fusszeile: Reichweiten-Quelle und letzter Fehler
  gfx->setTextSize(1); gfx->setTextColor(INFO_COL);
  gfx->setCursor(tx0, LH - 10);
  gfx->printf(L->stFooter, (le || lc) ? L->stRangeVehicle : L->stRangeCalc, kw, cs, obdLastMsg);
}

// ============================================================
//  SETUP / LOOP
// ============================================================
// Version aus dem Kompilierdatum (__DATE__ = "Mmm dd yyyy"): zweistelliges Jahr . ISO-Kalenderwoche . Wochentag (01 = Montag ... 07 = Sonntag)
static void fwVersionInit() {
  static const char *MON = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *d = __DATE__;
  struct tm t = {};
  for (int m = 0; m < 12; m++) if (strncmp(d, MON + 3 * m, 3) == 0) t.tm_mon = m;
  t.tm_mday = atoi(d + 4);
  t.tm_year = atoi(d + 7) - 1900;
  t.tm_hour = 12;
  t.tm_isdst = -1;
  mktime(&t);                                   // setzt tm_wday / tm_yday
  strftime(FW_VERSION, sizeof FW_VERSION, "%g.%V.0%u", &t);
}

void setup() {
  fwVersionInit();
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxBufferSize(8192);   // muss vor begin() stehen: grosse Ausgaben (Diagnose, Status) passen komplett in den Puffer
#endif
  Serial.setRxBufferSize(8192);                // grosser Empfangspuffer: die komplette Konfiguration passt beim Einfuegen in einem Rutsch hinein
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0);       // nicht blockieren, wenn kein Monitor angeschlossen ist
#endif
  { uint32_t t0 = millis(); while (!Serial && millis() - t0 < 2000) delay(10); }
  printBanner();
  loadConfig();                                // config.h-Werte uebernehmen, gespeicherte Konsolen-/Web-Konfiguration (NVS) darueber legen
  pinMode(BTN_PIN, INPUT_PULLUP);
  i2cMux = xSemaphoreCreateMutex();
  Wire.begin(RTC_SDA, RTC_SCL, 400000);        // Bus B: RTC, Expander, Audio
  Wire1.begin(TOUCH_SDA, TOUCH_SCL, 400000);   // Touch-Controller
  i2cScan(Wire, "I2C Bus B (RTC)");
  i2cScan(Wire1, "I2C Touch-Bus");
#if BOARD_VERSION == 2
  v2PowerAndReset();                           // V2: Panel-Reset und Systemspannung ueber den Expander
#endif
  if (!gfx->begin()) Serial.println("Display-Init fehlgeschlagen (PSRAM aktiviert? Pins/Treiber pruefen)");
  gfx->fillScreen(COL_BLACK);
  pushFrame();                                 // schwarzes Bild, bevor das Backlight angeht
  speedStyleLoad();                            // zuletzt gewaehlte Tacho-Ansicht
  touchCalLoad();                              // Touch-Kalibrierung
  if (!calOk) { calStep = 1; calAskMs = millis(); }   // erster Start: drei Kreuze antippen (bricht nach 30 s ohne Eingabe ab)
  backlightBegin();                            // Helligkeit (zuletzt gespeicherter Wert) per PWM
#if BOARD_VERSION == 2
  v2BacklightEnable();
#endif
  analogReadResolution(12);
  analogSetPinAttenuation(BAT_ADC_PIN, ADC_11db);
  batteryUpdate();
  rtcBegin();                                  // RTC lesen -> Systemzeit (WLAN aktualisiert sie spaeter)
  xTaskCreatePinnedToCore(obdTask, "obd", 10240, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(wifiTimeTask, "wifi", 6144, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(otaTask, "ota", 8192, nullptr, 1, nullptr, 0);   // Webserver: Status-Seite (mit AP oder OTA) und Firmware-Update (nur mit ota_enable/ota_pass)
  xTaskCreatePinnedToCore(touchTask, "touch", 4096, nullptr, 2, nullptr, 0);   // Touch: Doppel-Tipps, Gluehlampe/Helligkeitsdialog
  splashScreen();          // danach beginnt die Demo
}

void loop() {
  serialCommands();
  static uint32_t lastBeat = 0;
  if (millis() - lastBeat > 5000) {
    lastBeat = millis();
    dbg(1, "SYS", "laeuft | BLE: %s | WLAN: %s | Zeit: %s | Debug-Level %d | h = Hilfe", (client && client->isConnected()) ? "verbunden" : "nicht verbunden",
        wifiState.c_str(), timeSynced ? "ok" : "nicht synchronisiert", (int)debugLevel);
  }
  // Profilwechsel per BOOT-Taste
  static bool lastBtn = true; static uint32_t lastChg = 0;
  bool b = digitalRead(BTN_PIN);
  if (!b && lastBtn && millis() - lastChg > 250) {
    profIdx = (profIdx + 1) % PROFILE_COUNT;
    lastChg = millis();
    dbg(1, "SYS", "Profil gewechselt: %s (Protokoll %s)", PROFILES[profIdx].name, PROFILES[profIdx].proto);
    profShowFrom = millis(); profShowUntil = millis() + 1600;
  }
  lastBtn = b;

  const Profile &P = PROFILES[profIdx];
  float t = millis() / 1000.0f;

  // Quelle wählen: einmalige Demo beim Start, danach echte Fahrzeugdaten
  float vSpeed, vSoc, vOut, vBat;
  uint8_t state;
  if (cfgDemoMs > 0 && millis() - demoStart < cfgDemoMs) {
    DemoVals d = demoValues((float)(millis() - demoStart) / cfgDemoMs);
    vSpeed = d.speed; vSoc = d.soc; vOut = d.tOut; vBat = d.tBat;
    state = 4;
  } else {
    vSpeed = veh.speed; vSoc = veh.soc; vOut = veh.tOut; vBat = veh.tBat;
    state = veh.state;
  }

  float spdTarget = isnan(vSpeed) ? 0.0f : vSpeed;
  if (state == 4) {                                // Demo: Werte direkt uebernehmen -> alle Werte werden durchlaufen
    dSpeed = spdTarget; dSoc = vSoc; dOut = vOut; dBat = vBat;
    haveSoc = haveOut = haveBat = true;
  } else {                                         // Live: weich nachfuehren
    dSpeed += (spdTarget - dSpeed) * 0.3f;
    ease(dSoc, vSoc, haveSoc);
    ease(dOut, vOut, haveOut);
    ease(dBat, vBat, haveBat);
  }

  // Reichweite lokal schätzen: SOC * nutzbare kWh / Verbrauch
  // Reichweite = Restenergie / Durchschnittsverbrauch. Beide Werte kommen aus dem Fahrzeug, sofern lesbar;
  // sonst Ersatz: Restenergie = SOC x Kapazitaet, Verbrauch = Konfigurations-/Profilwert.
  float kwh = cfgBattKwh > 0 ? cfgBattKwh : P.usableKwh, cons = cfgConsKwh > 0 ? cfgConsKwh : P.kwhPer100;
  float liveE = (state == 4) ? NAN : veh.energy, liveC = (state == 4) ? NAN : veh.cons;
  float energyKwh = (!isnan(liveE) && liveE > 0.1f && liveE < 200.0f) ? liveE : (haveSoc ? (dSoc / 100.0f) * kwh : NAN);
  float consUse   = (!isnan(liveC) && liveC > 3.0f && liveC < 60.0f) ? liveC : cons;
  float range = !isnan(energyKwh) ? energyKwh / (consUse / 100.0f) : NAN;

  if (otaState != 0) {                             // Firmware-Update: Fortschritt statt Dashboard
    gfx->fillScreen(COL_BLACK);
    txtC(L->otaTitle, 320, 40, 3, COL_WHITE);
    gfx->drawRoundRect(120, 76, 400, 22, 8, BORDER);
    gfx->fillRoundRect(124, 80, max(6, 392 * (int)otaPct / 100), 14, 6, otaState == 3 ? C(255, 70, 90) : C(40, 210, 140));
    char ob[48];
    if (otaState == 1) snprintf(ob, sizeof ob, "%d%%", (int)otaPct);
    else if (otaState == 2) snprintf(ob, sizeof ob, "%s", L->otaDone);
    else snprintf(ob, sizeof ob, "%s", L->otaFail);
    txtC(ob, 320, 124, 2, COL_WHITE);
    if (otaState == 3) { char eb[44]; snprintf(eb, sizeof eb, "%.40s", otaErr.c_str()); txtC(eb, 320, 150, 1, DIM); }
    pushFrame();
    delay(30);
    return;
  }
  backlightSaveIfIdle();                           // Helligkeit dauerhaft speichern
  static uint32_t lastBat = 0;
  if (millis() - lastBat > 2000) { lastBat = millis(); batteryUpdate(); }

  tripUpdate(state != 4, veh.speed, (state != 4) ? energyKwh : NAN, dSoc, haveSoc);
  drawBackground(t);
  if (viewPage != 0) {                                             // Seiten Verbrauch / Fahrt / Verlauf
    drawClock();
    if (viewPage == 1) drawPageConsumption(consUse, energyKwh, range);
    else if (viewPage == 2) drawPageTrip();
    else drawPageHistory(tripCurrentCons(), dSoc, haveSoc);
    gfx->setTextSize(2); gfx->setTextColor(INFO_COL);
    txtC(L->pageName[viewPage], 320, 14, 2, INFO_COL);
    drawStatus(state);
    drawBulbButton();
  } else {
  if (speedStyle != 4) drawClock();                                // Ansicht 4 (nur Geschwindigkeit): Uhrzeit, Datum und Display-Akku ausgeblendet
  const bool cards = speedStyle != 4;                              // Ansicht 4: Akku- und Temperaturinformationen ausgeblendet
  if (cards) {
    drawBattery(12, dSoc, haveSoc, t);
    drawRange(104, range, !isnan(range), dSpeed);
  }
  float dOdo = (state == 4) ? 12345.0f : veh.odo;                  // Demo: Beispielwert
  drawSpeed(dSpeed, dOdo);
  drawStatus(state);
  drawBulbButton();
  if (cards) {
    drawThermo(452, L->tempOut, dOut, haveOut, -20.0f, 40.0f, frostWarn());
    drawThermo(544, L->tempBat, dBat, haveBat, 0.0f, 50.0f);
  }
  if (!cards && frostWarn()) {                                      // Ansicht ohne Karten: Eiskristall mit Temperatur oben rechts
    char fb[8]; snprintf(fb, sizeof fb, "%d", (int)lroundf(dOut));
    drawFrost(610, 24, 12);
    txtC(fb, 576, 24, 2, C(170, 220, 255));
    drawDegC(576 + (int)strlen(fb) * 6 + 14, 33, C(170, 220, 255));
  }
  }                                                                // Ende Tacho-Seite
  drawStatusBig(state);
  drawProfileOverlay();
  drawStyleLabel();
  drawVersion();
  drawBrightnessDialog();                                          // modal: liegt ueber allem
  drawCalibration();

  pushFrame();
  delay(5);
}
