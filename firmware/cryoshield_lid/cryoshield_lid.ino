/*
  CryoShield lid (cap) firmware  (ESP32, Arduino IDE)
  ------------------------------------------------------------
  What this program does, in plain words:
    1. Reads the chamber temperature from the DS18B20 sensor once a second.
    2. Runs the thermostat: the Peltier elements in the cap go ON above 6 °C
       and OFF below 3 °C. This works with or without a phone. The phone only watches.
    3. Keeps its own records: highest temperature, whether it ever went over
       25 °C (and when), whether it ever froze, and one reading every 5 minutes
       for the last 14 days.
    4. Estimates how much power-bank charge is left (measured with an INA219
       current sensor if you fitted one, otherwise estimated from how often the
       Peltier elements run).
    5. Shows everything on the OLED and beeps a buzzer if something is wrong.
    6. Shares all of this with the CryoShield app over Bluetooth Low Energy.

  There is no wax indicator, so this board is the ONLY record of whether the
  pen got too warm. If the board loses power it can't watch the temperature;
  the app warns about those unmonitored gaps.

  Libraries to install (Arduino IDE > Tools > Manage Libraries):
    - OneWire                (Paul Stoffregen)
    - DallasTemperature      (Miles Burton)
    - Adafruit SSD1306       (also installs Adafruit GFX)
    - Adafruit INA219
  Bluetooth and Preferences come with the ESP32 board package
  (Boards Manager > "esp32" by Espressif).

  The Bluetooth "protocol" (what each byte means) is written out in
  cryoshield/README.md. If you change it here, change the app too.
*/

#include <OneWire.h>
#include <DallasTemperature.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_INA219.h>
#include <Preferences.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// ===================== PINS (change to match your wiring) =====================
const int PIN_TEMP   = 4;   // DS18B20 data wire (needs a 4.7 kΩ resistor to 3.3 V)
// Peltier elements in the cap. List one pin per MOSFET. They all switch on and off together.
//   - If all elements share one MOSFET (wired in parallel), list just one pin: { 26 }
//   - With a MOSFET for each element (less current through each one):     { 26, 33 }
const int PELTIER_PINS[] = { 26, 33 };
const int NUM_PELTIER_PINS = sizeof(PELTIER_PINS) / sizeof(PELTIER_PINS[0]);
const int PIN_FAN    = 27;  // MOSFET for the heat-sink fan. Set to -1 if the fan is wired with the Peltiers
const int PIN_BUZZER = 25;  // ACTIVE buzzer (+ to this pin). Set to -1 if you have none
// The OLED and the INA219 share the I2C pins: SDA = 21, SCL = 22.

// ===================== SETTINGS =====================
const float COOL_ON_C   = 6.0;   // thermostat turns cooling on above this
const float COOL_OFF_C  = 3.0;   // ...and off below this
const float SAFE_LOW_C  = 2.0;   // Dupixent storage range is 2–8 °C
const float SAFE_HIGH_C = 8.0;
const float BREACH_C    = 25.0;  // never above 25 °C: going over starts the 14-day clock
const float FREEZE_C    = 0.0;   // never freeze

const float USABLE_WH     = 31.0; // 10,000 mAh x 3.7 V = 37 Wh, about 85% reaches the USB output
// Guesses used only when there is no INA219 to measure power. Change them after you
// measure your elements (volts x amps). Cooling power = elements x watts each + fan.
const int   NUM_PELTIERS    = 2;    // how many Peltier elements are in the cap
const float WATTS_PER_PELTIER = 3.5;
const float FAN_W           = 0.5;
const float EST_COOLING_W = NUM_PELTIERS * WATTS_PER_PELTIER + FAN_W;
const float EST_IDLE_W    = 0.5;  // guess: ESP32 + OLED + sensor only

const uint32_t LOG_EVERY_S  = 300;   // store one reading every 5 minutes
const int      HISTORY_LEN  = 4032;  // 14 days x 288 readings a day (8 KB of memory)
const uint32_t FAN_AFTER_MS = 60000; // keep the fan on 1 minute after the Peltiers stop

// ===================== BLUETOOTH IDs (must match the app) =====================
#define DEVICE_NAME  "CryoShield"
#define SERVICE_UUID "72a73460-37ee-423b-b6fe-5a91ea9f5070"
#define STATUS_UUID  "72a73460-37ee-423b-b6fe-5a91ea9f5071"  // lid -> phone, every 5 s
#define HISTORY_UUID "72a73460-37ee-423b-b6fe-5a91ea9f5072"  // lid -> phone, on request
#define COMMAND_UUID "72a73460-37ee-423b-b6fe-5a91ea9f5073"  // phone -> lid

// Power source codes (2 bits in the status flags)
enum { SRC_BATTERY = 0, SRC_WALL = 1, SRC_SOLAR = 2, SRC_UNKNOWN = 3 };

// ===================== HARDWARE OBJECTS =====================
OneWire oneWire(PIN_TEMP);
DallasTemperature sensors(&oneWire);
Adafruit_SSD1306 display(128, 64, &Wire, -1);
Adafruit_INA219 ina219;
Preferences prefs;  // small storage area in flash that survives power loss

// ===================== STATE =====================
float tempC = NAN;        // latest good temperature
bool  sensorOk = false;
int   badReads = 0;       // a few bad readings in a row = sensor error
bool  cooling = false;
bool  fanOn = false;
unsigned long lastCoolingMs = 0;

bool  displayOk = false;
bool  inaPresent = false;
float powerW = 0;         // power the lid is drawing right now
float whUsed = 0;         // energy taken from the power bank since it was last full
uint8_t powerSource = SRC_BATTERY;

// Records for the current pen (saved in flash)
float maxC = -100;        // -100 means "no reading yet"
float minC = 100;
bool  breach = false;     // ever above 25 °C
bool  froze = false;      // ever below 0 °C
uint32_t breachUnix = 0;  // when it went over 25 °C (0 = never, 1 = time unknown)
bool  breachNeedsTime = false;
uint32_t breachUptime = 0;

// Clock: the ESP32 has no real clock, so the phone tells it the time.
bool clockSet = false;
int64_t unixOffset = 0;   // unix time = uptime seconds + unixOffset

// History ring buffer: temperature x 100, one every 5 minutes. Oldest gets overwritten.
int16_t history[HISTORY_LEN];
int histHead = 0;         // where the next reading goes
int histCount = 0;
uint32_t lastLogUptime = 0;

// Bluetooth
BLEServer* server;
BLECharacteristic* statusChr;
BLECharacteristic* historyChr;
BLECharacteristic* commandChr;
volatile bool phoneConnected = false;
volatile bool restartAdvertising = false;
volatile bool cmdPending = false;
uint8_t cmdBuf[20];
volatile size_t cmdLen = 0;

// Buzzer
unsigned long buzzUntil = 0, lastBeep = 0;
unsigned long warmSinceMs = 0;  // when it went above 8 °C (0 = not warm)

uint32_t uptimeS() { return millis() / 1000; }

// ---- helpers to put numbers into a byte array (little-endian, the order the app expects) ----
void put16(uint8_t* p, int i, uint16_t v) { p[i] = v & 0xFF; p[i + 1] = v >> 8; }
void put32(uint8_t* p, int i, uint32_t v) { for (int k = 0; k < 4; k++) p[i + k] = (v >> (8 * k)) & 0xFF; }
uint16_t get16(const uint8_t* p, int i) { return p[i] | (p[i + 1] << 8); }
uint32_t get32(const uint8_t* p, int i) { return p[i] | (p[i + 1] << 8) | ((uint32_t)p[i + 2] << 16) | ((uint32_t)p[i + 3] << 24); }
int16_t toCenti(float c) { return (int16_t)lroundf(c * 100); }

// ===================== SAVING / LOADING =====================
void saveRecords() {
  prefs.putFloat("maxC", maxC);
  prefs.putFloat("minC", minC);
  prefs.putBool("breach", breach);
  prefs.putBool("froze", froze);
  prefs.putUInt("breachT", breachUnix);
  prefs.putUChar("src", powerSource);
}
void saveEnergy() { prefs.putFloat("whUsed", whUsed); }

void loadRecords() {
  maxC = prefs.getFloat("maxC", -100);
  minC = prefs.getFloat("minC", 100);
  breach = prefs.getBool("breach", false);
  froze = prefs.getBool("froze", false);
  breachUnix = prefs.getUInt("breachT", 0);
  powerSource = prefs.getUChar("src", SRC_BATTERY);
  whUsed = prefs.getFloat("whUsed", 0);
}

// ===================== BLUETOOTH CALLBACKS =====================
// These run in the Bluetooth task. Keep them tiny: just set flags for loop().
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* s) override { phoneConnected = true; }
  void onDisconnect(BLEServer* s) override { phoneConnected = false; restartAdvertising = true; }
};

class CommandCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    size_t n = c->getLength();
    if (n > sizeof(cmdBuf)) n = sizeof(cmdBuf);
    memcpy(cmdBuf, c->getData(), n);
    cmdLen = n;
    cmdPending = true;
  }
};

void setupBluetooth() {
  BLEDevice::init(DEVICE_NAME);
  server = BLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());
  BLEService* svc = server->createService(SERVICE_UUID);

  statusChr = svc->createCharacteristic(STATUS_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  statusChr->addDescriptor(new BLE2902());   // lets the phone switch notifications on

  historyChr = svc->createCharacteristic(HISTORY_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  historyChr->addDescriptor(new BLE2902());

  commandChr = svc->createCharacteristic(COMMAND_UUID,
      BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  commandChr->setCallbacks(new CommandCallbacks());

  svc->start();
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);  // the app looks for lids with this ID
  adv->setScanResponse(true);         // the name "CryoShield" goes in the scan response
  BLEDevice::startAdvertising();
}

// ===================== STATUS PACKET (16 bytes) =====================
uint8_t batteryPct() {
  float pct = 100.0 * (1.0 - whUsed / USABLE_WH);
  return (uint8_t)constrain(lroundf(pct), 0, 100);
}

void buildStatus(uint8_t* p) {
  uint8_t flags = 0;
  if (cooling)      flags |= 0x01;
  if (breach)       flags |= 0x02;
  if (!sensorOk)    flags |= 0x04;
  flags |= (powerSource & 3) << 3;
  if (clockSet)     flags |= 0x20;
  if (inaPresent)   flags |= 0x40;   // battery % is measured, not guessed
  if (froze)        flags |= 0x80;

  put16(p, 0, (uint16_t)(sensorOk ? toCenti(tempC) : INT16_MIN));
  p[2] = flags;
  p[3] = batteryPct();
  put16(p, 4, (uint16_t)min(65535.0f, powerW * 1000));
  put32(p, 6, uptimeS());
  put16(p, 10, (uint16_t)(maxC > -99 ? toCenti(maxC) : INT16_MIN));
  put32(p, 12, breachUnix);
}

void sendStatus() {
  uint8_t p[16];
  buildStatus(p);
  statusChr->setValue(p, sizeof(p));
  if (phoneConnected) statusChr->notify();
}

// Send the newest `want` history readings, oldest first.
//   First packet:  FF FF | count (2 bytes) | uptime of newest reading (4 bytes)
//   Then packets:  index of first reading (2 bytes) | up to 8 readings (2 bytes each)
void sendHistory(uint16_t want) {
  uint16_t n = min((int)want, histCount);
  uint8_t p[18];
  p[0] = 0xFF; p[1] = 0xFF;
  put16(p, 2, n);
  put32(p, 4, lastLogUptime);
  historyChr->setValue(p, 8);
  historyChr->notify();
  delay(15);  // small gaps so the phone doesn't drop packets

  int start = (histHead - n + HISTORY_LEN) % HISTORY_LEN;
  for (uint16_t i = 0; i < n; i += 8) {
    int count = min(8, n - i);
    put16(p, 0, i);
    for (int k = 0; k < count; k++) put16(p, 2 + 2 * k, (uint16_t)history[(start + i + k) % HISTORY_LEN]);
    historyChr->setValue(p, 2 + 2 * count);
    historyChr->notify();
    delay(15);
  }
}

// ===================== COMMANDS FROM THE PHONE =====================
void handleCommand() {
  uint8_t b[20];
  size_t n = cmdLen;
  memcpy(b, cmdBuf, n);
  cmdPending = false;
  if (n == 0) return;

  switch (b[0]) {
    case 0x01:  // set time: 01 + unix seconds (4 bytes)
      if (n >= 5) {
        unixOffset = (int64_t)get32(b, 1) - uptimeS();
        clockSet = true;
        if (breachNeedsTime) {   // we saw >25 °C before we knew the time: fill it in now
          breachUnix = (uint32_t)(unixOffset + breachUptime);
          breachNeedsTime = false;
          saveRecords();
        }
        Serial.println("Clock set by phone");
      }
      break;
    case 0x02:  // send history: 02 + how many readings (2 bytes)
      if (n >= 3) sendHistory(get16(b, 1));
      break;
    case 0x03:  // new pen loaded: clear this pen's records
      breach = false; froze = false; breachUnix = 0; breachNeedsTime = false;
      maxC = sensorOk ? tempC : -100;
      minC = sensorOk ? tempC : 100;
      saveRecords();
      Serial.println("New pen: records cleared");
      break;
    case 0x04:  // power source: 04 + code (0 battery, 1 wall, 2 solar)
      if (n >= 2) { powerSource = b[1] & 3; saveRecords(); }
      break;
    case 0x05:  // fresh, fully charged power bank plugged in
      whUsed = 0; saveEnergy();
      break;
    case 0x06:  // start the 14-day clock by hand (e.g. the pen may have got warm while unmonitored)
      if (!breach) {
        breach = true;
        if (clockSet) breachUnix = (uint32_t)(unixOffset + uptimeS());
        else { breachUnix = 1; breachNeedsTime = true; breachUptime = uptimeS(); }
        saveRecords();
        Serial.println("14-day clock started by phone");
      }
      break;
  }
  sendStatus();
}

// ===================== SENSOR, THERMOSTAT, POWER =====================
void readTemperature() {
  static bool requested = false;
  if (requested) {
    float c = sensors.getTempCByIndex(0);
    // -127 means "no sensor found"; exactly 85 is the sensor's power-on value, not a reading
    bool good = c != DEVICE_DISCONNECTED_C && c > -55 && c < 125 && c != 85.0;
    if (good) { tempC = c; badReads = 0; sensorOk = true; }
    else if (++badReads >= 3) sensorOk = false;
  }
  sensors.requestTemperatures();  // start the next reading (ready in ~750 ms)
  requested = true;
}

void runThermostat() {
  if (!sensorOk)                       cooling = false;  // safest choice: never run blind (could freeze the pen)
  else if (!cooling && tempC > COOL_ON_C)  cooling = true;
  else if (cooling && tempC < COOL_OFF_C)  cooling = false;
  for (int i = 0; i < NUM_PELTIER_PINS; i++) digitalWrite(PELTIER_PINS[i], cooling ? HIGH : LOW);

  if (cooling) lastCoolingMs = millis();
  fanOn = cooling || (lastCoolingMs && millis() - lastCoolingMs < FAN_AFTER_MS);
  if (PIN_FAN >= 0) digitalWrite(PIN_FAN, fanOn ? HIGH : LOW);
}

void updatePower(float dtSeconds) {
  if (inaPresent) powerW = ina219.getBusVoltage_V() * ina219.getCurrent_mA() / 1000.0;
  else            powerW = cooling ? EST_COOLING_W : EST_IDLE_W;
  if (powerW < 0) powerW = 0;
  // Only the power bank runs down. Wall and solar don't use up stored charge.
  if (powerSource == SRC_BATTERY || powerSource == SRC_UNKNOWN) whUsed += powerW * dtSeconds / 3600.0;
  if (whUsed > USABLE_WH) whUsed = USABLE_WH;
}

void updateRecords() {
  if (!sensorOk) return;
  bool changed = false;
  if (tempC > maxC) { maxC = tempC; }
  if (tempC < minC) { minC = tempC; }
  if (!breach && tempC > BREACH_C) {
    breach = true; changed = true;
    if (clockSet) breachUnix = (uint32_t)(unixOffset + uptimeS());
    else { breachUnix = 1; breachNeedsTime = true; breachUptime = uptimeS(); }
    Serial.println("!! Above 25 C: 14-day clock started");
  }
  if (!froze && tempC < FREEZE_C) { froze = true; changed = true; Serial.println("!! Below 0 C"); }
  if (changed) saveRecords();
}

void logHistory() {
  uint32_t now = uptimeS();
  if (now - lastLogUptime < LOG_EVERY_S && histCount > 0) return;
  history[histHead] = sensorOk ? toCenti(tempC) : INT16_MIN;  // INT16_MIN = "no reading"
  histHead = (histHead + 1) % HISTORY_LEN;
  if (histCount < HISTORY_LEN) histCount++;
  lastLogUptime = now;
  // Save energy and max/min every 5 minutes (not every second: flash wears out)
  saveEnergy();
  prefs.putFloat("maxC", maxC);
  prefs.putFloat("minC", minC);
}

// ===================== OLED + BUZZER =====================
const char* warningText() {
  if (!sensorOk)                return "SENSOR ERROR";
  if (froze)                    return "FROZE - CHECK PEN";
  if (breach)                   return "WAS >25C - 14 DAYS";
  if (tempC < SAFE_LOW_C)       return "TOO COLD";
  if (tempC > SAFE_HIGH_C)      return "WARM - COOLING";
  if (powerSource == SRC_BATTERY && batteryPct() < 20) return "LOW BATTERY";
  return "OK  2-8C";
}

void updateDisplay() {
  if (!displayOk) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(3);
  display.setCursor(0, 0);
  if (sensorOk) { display.print(tempC, 1); display.setTextSize(2); display.print(" C"); }
  else display.print("--.-");

  display.setTextSize(1);
  display.setCursor(0, 32);
  display.print(cooling ? "COOLING" : "IDLE   ");
  display.print("  BAT ");
  display.print(batteryPct());
  display.print("%");
  display.setCursor(0, 44);
  const char* srcName[] = {"Battery", "Wall", "Solar", "?"};
  display.print(srcName[powerSource & 3]);
  display.print(phoneConnected ? "   APP" : "      ");
  display.setCursor(0, 56);
  display.print(warningText());
  display.display();
}

void updateBuzzer() {
  if (PIN_BUZZER < 0) return;
  unsigned long now = millis();
  // "Warm" only counts after 30 minutes, so loading a room-temperature pen doesn't beep.
  if (sensorOk && tempC > SAFE_HIGH_C) { if (!warmSinceMs) warmSinceMs = now; }
  else warmSinceMs = 0;
  bool alarm = !sensorOk || (sensorOk && (tempC < SAFE_LOW_C || tempC > BREACH_C))
               || (warmSinceMs && now - warmSinceMs > 30UL * 60 * 1000);
  if (alarm && now - lastBeep > 30000) { lastBeep = now; buzzUntil = now + 200; }
  digitalWrite(PIN_BUZZER, now < buzzUntil ? HIGH : LOW);
}

// ===================== SETUP + LOOP =====================
void setup() {
  Serial.begin(115200);
  for (int i = 0; i < NUM_PELTIER_PINS; i++) { pinMode(PELTIER_PINS[i], OUTPUT); digitalWrite(PELTIER_PINS[i], LOW); }
  if (PIN_FAN >= 0)    { pinMode(PIN_FAN, OUTPUT);    digitalWrite(PIN_FAN, LOW); }
  if (PIN_BUZZER >= 0) { pinMode(PIN_BUZZER, OUTPUT); digitalWrite(PIN_BUZZER, LOW); }

  prefs.begin("cryo", false);
  loadRecords();

  sensors.begin();
  sensors.setWaitForConversion(false);  // don't freeze the program while the sensor measures

  Wire.begin();
  displayOk = display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  inaPresent = ina219.begin();
  Serial.printf("OLED %s, INA219 %s\n", displayOk ? "found" : "missing", inaPresent ? "found" : "missing (battery is estimated)");

  setupBluetooth();
  Serial.println("CryoShield lid ready, advertising as " DEVICE_NAME);
}

void loop() {
  static unsigned long lastSecond = 0, lastStatus = 0, lastAdvRestart = 0;
  static bool lastCooling = false;
  unsigned long now = millis();

  if (cmdPending) handleCommand();

  // After the phone disconnects, start advertising again so it can reconnect.
  if (restartAdvertising && now - lastAdvRestart > 500) {
    restartAdvertising = false; lastAdvRestart = now;
    BLEDevice::startAdvertising();
  }

  if (now - lastSecond >= 1000) {
    float dt = (now - lastSecond) / 1000.0;
    if (lastSecond == 0) dt = 1;
    lastSecond = now;
    readTemperature();
    runThermostat();
    updatePower(dt);
    updateRecords();
    logHistory();
    updateDisplay();
  }

  // Status to the phone every 5 s, or straight away when cooling switches.
  if (now - lastStatus >= 5000 || cooling != lastCooling) {
    lastStatus = now; lastCooling = cooling;
    sendStatus();
    Serial.printf("T=%.2f C  cooling=%d  bat=%d%%  %.2f W  phone=%d\n",
                  sensorOk ? tempC : NAN, cooling, batteryPct(), powerW, (int)phoneConnected);
  }

  updateBuzzer();
  delay(10);
}
