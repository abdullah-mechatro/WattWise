/*
  WattWise meter: ESP32 + PZEM-004T v3 + 16x2 I2C LCD
  Libraries (Arduino Library Manager):
    "PZEM004Tv30" by Jakub Mandula
    "LiquidCrystal I2C" by Frank de Brabander
*/
#include <WiFi.h>
#include <Preferences.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <PZEM004Tv30.h>
#include <time.h>
#include <WebServer.h>
#include <sys/time.h>
#include "index.h"   // dashboard page (generated from index.html)

// ---------- SETTINGS: check these against your own bill ----------
const char* AP_SSID = "WattWise";        // the Wi-Fi name the ESP32 creates
const char* AP_PASS = "12345678";        // at least 8 characters
const bool  PROTECTED_CONSUMER = false;  // as printed on your bill
const float SANCTIONED_KW  = 1.0;        // "Load" on your bill
const float EXPECTED_UNITS = 250;        // your usual units per month
const float FPA_PER_UNIT   = 0.0;        // fuel adjustment, Rs/unit (changes monthly)
const float OTHER_PER_UNIT = 0.0;        // surcharges, Rs/unit
const float DUTY = 0.015;                // electricity duty
const float GST  = 0.18;                 // sales tax
const int   READING_DAY = 1;             // meter reading day, 1 to 28
// ------------------------------------------------------------------

PZEM004Tv30 pzem(Serial2, 16, 17);       // ESP32 RX=16, TX=17
LiquidCrystal_I2C lcd(0x27, 16, 2);      // try 0x3F if the screen stays blank
Preferences prefs;
WebServer server(80);
String apiJson = "{\"valid\":false}";

void sendLive() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", apiJson);
}
void setTimeApi() {   // the dashboard sends the phone's clock
  if (server.hasArg("t")) {
    struct timeval tv = {(time_t)server.arg("t").toInt(), 0};
    settimeofday(&tv, nullptr);
  }
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "text/plain", "ok");
}
void sendPage() { server.send_P(200, "text/html", INDEX_HTML); }

long  dayKey, cycKey;
float dayBase, cycBase;
time_t cycStartT;                        // when measuring began in this cycle

// Slab rates in Rs/unit (SRO 279(I)/2026). Update when NEPRA changes them.
float slabRate(float u) {
  if (u <= 100) return 22.44;
  if (u <= 200) return 28.91;
  if (u <= 300) return 33.10;
  if (u <= 400) return 36.46;
  if (u <= 500) return 38.95;
  if (u <= 600) return 40.22;
  if (u <= 700) return 41.85;
  return 47.20;
}

bool isProtected(float u) { return PROTECTED_CONSUMER && u <= 200; }

float energyCharge(float u) {
  if (isProtected(u))
    return u <= 100 ? u * 10.54 : 100 * 10.54 + (u - 100) * 13.01;
  return u * slabRate(u);                // all units at the slab reached
}

float fixedCharge(float u) {
  float perKw;
  if (isProtected(u))  perKw = u <= 100 ? 200 : 300;
  else if (u <= 100)   perKw = 275;
  else if (u <= 200)   perKw = 300;
  else if (u <= 300)   perKw = 350;
  else if (u <= 400)   perKw = 400;
  else if (u <= 500)   perKw = 500;
  else                 perKw = 675;
  return perKw * SANCTIONED_KW;
}

float withTax(float rs) { return rs * (1 + DUTY) * (1 + GST); }

float monthBill(float u) {
  return withTax(energyCharge(u) + fixedCharge(u) + u * (FPA_PER_UNIT + OTHER_PER_UNIT));
}

// Approximate cost of one more unit, used for "today" and "per hour"
float unitCost() {
  float u = EXPECTED_UNITS;
  float r = isProtected(u) ? (u <= 100 ? 10.54 : 13.01) : slabRate(u);
  return withTax(r + FPA_PER_UNIT + OTHER_PER_UNIT);
}

time_t cycleDate(struct tm t, int monthOffset) {
  t.tm_mon += monthOffset - (t.tm_mday < READING_DAY ? 1 : 0);
  t.tm_mday = READING_DAY;
  t.tm_hour = t.tm_min = t.tm_sec = 0;
  return mktime(&t);                     // mktime fixes month/year overflow
}

void save() {
  prefs.putLong("dk", dayKey);   prefs.putFloat("db", dayBase);
  prefs.putLong("ck", cycKey);   prefs.putFloat("cb", cycBase);
  prefs.putLong64("ct", cycStartT);
}

void show(const String& a, const String& b) {
  lcd.setCursor(0, 0); lcd.print((a + "                ").substring(0, 16));
  lcd.setCursor(0, 1); lcd.print((b + "                ").substring(0, 16));
}

void setup() {
  Serial.begin(115200);
  Wire.begin(21, 22);
  lcd.init(); lcd.backlight();
  show("WattWise", "CIRCUIT X");

  prefs.begin("ww", false);
  dayKey = prefs.getLong("dk", 0);  dayBase = prefs.getFloat("db", -1);
  cycKey = prefs.getLong("ck", 0);  cycBase = prefs.getFloat("cb", -1);
  cycStartT = prefs.getLong64("ct", 0);

  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);         // dashboard at http://192.168.4.1
  configTime(5 * 3600, 0, "pool.ntp.org");
  server.on("/", sendPage);
  server.on("/api/live", sendLive);
  server.on("/api/time", setTimeApi);
  server.begin();
  delay(2000);
}

void loop() {
  server.handleClient();
  static uint32_t lastRead = 0;
  if (millis() - lastRead < 1000) { delay(5); return; }
  lastRead = millis();

  float v = pzem.voltage(), i = pzem.current(), p = pzem.power();
  float e = pzem.energy(),  pf = pzem.pf(),     f = pzem.frequency();

  if (isnan(v) || isnan(i) || isnan(p) || isnan(e)) {
    apiJson = "{\"valid\":false}";
    show("No PZEM data", WiFi.softAPIP().toString());
    return;
  }

  struct tm t;
  bool timeOk = getLocalTime(&t, 10);
  bool changed = false;

  // First run, or PZEM energy counter was reset
  if (dayBase < 0 || e < dayBase) { dayBase = e; changed = true; }
  if (cycBase < 0 || e < cycBase) { cycBase = e; cycStartT = 0; changed = true; }

  if (timeOk) {
    time_t now = time(nullptr);
    long dk = (t.tm_year + 1900L) * 1000 + t.tm_yday;
    long ck = cycleDate(t, 0) / 86400;
    if (dk != dayKey) {
      if (dayKey != 0) dayBase = e;
      dayKey = dk; changed = true;
    }
    if (ck != cycKey) {
      if (cycKey != 0) { cycBase = e; cycStartT = 0; }
      cycKey = ck; changed = true;
    }
    if (cycStartT == 0) { cycStartT = now; changed = true; }
  }
  if (changed) save();

  float today = e - dayBase;
  float month = e - cycBase;

  char b[360];
  snprintf(b, sizeof b, "{\"valid\":true,\"id\":\"WATTWISE_001\",\"v\":%.1f,\"i\":%.3f,\"p\":%.1f,\"e\":%.3f,\"f\":%.1f,\"pf\":%.2f,\"today\":%.3f,\"month\":%.3f,\"rssi\":%d,\"heap\":%u,\"up\":%lu}",
           v, i, p, e, f, pf, today, month, WiFi.RSSI(), (unsigned)ESP.getFreeHeap(), millis() / 1000);
  apiJson = b;

  float projected = -1;                  // needs 1 hour of data
  if (timeOk && cycStartT > 0) {
    time_t now = time(nullptr);
    double measured = difftime(now, cycStartT);
    if (measured >= 3600)
      projected = month + month / measured * difftime(cycleDate(t, 1), now);
  }

  // Change screen every 3 seconds
  switch ((millis() / 3000) % 6) {
    case 0: show("V: " + String(v, 1) + " V",
                 "I: " + String(i, 2) + " A"); break;
    case 1: show("P: " + String(p, 0) + "W PF " + String(pf, 2),
                 "Live Rs" + String(p / 1000.0 * unitCost(), 1) + "/hr"); break;
    case 2: show("Today " + String(today, 2) + "kWh",
                 "Cost Rs " + String(today * unitCost(), 0)); break;
    case 3: show("Month " + String(month, 1) + "kWh",
                 "Bill Rs " + String(monthBill(month), 0)); break;
    case 5: show("WiFi: WattWise", WiFi.softAPIP().toString()); break;
    case 4: if (projected < 0) show("Month forecast", timeOk ? "Collecting..." : "Open dashboard");
            else show("Est " + String(projected, 0) + " units",
                      "Rs " + String(monthBill(projected), 0));
            break;
  }

  Serial.printf("V=%.1f I=%.3f P=%.1f E=%.3f F=%.1f PF=%.2f today=%.3f month=%.3f\n",
                v, i, p, e, f, pf, today, month);
}
