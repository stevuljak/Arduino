/*
  Arduino Nano — záznamník teploty a vlhkosti

  Hardware:
    DHT22 na D5, DHT11 na D12, LCD 1602 I2C (PCF8574), SD SPI, DS1302,
    tlačítka na D9 a D11. DHT11 cte vestaveny ctec s timeoutem.

  D11 je zároveň MOSI hardwarového SPI. Tlačítko na D11 proto zůstává
  a SD karta jede přes softwarové SPI na D6/D7/D8/D10.

  Vzorkování: jednou za hodinu. CSV na SD, soubor HUMILOG.CSV.
  Podrobnosti: README.md a WIRING.md ve stejné složce.
*/

// Softwarové SPI musí být zapnuté před #include <SdFat.h>
#define SPI_DRIVER_SELECT 2

#include <Arduino.h>
#include <Wire.h>
#include <EEPROM.h>
#include <Bonezegei_DHT22.h>
#include <LiquidCrystal_I2C.h>
#include <ThreeWire.h>
#include <RtcDS1302.h>
#include <SdFat.h>

// --- piny ---
static const uint8_t PIN_BTN_A = 9;    // dalsi obrazovka / +1 pri nastaveni casu
static const uint8_t PIN_BTN_B = 11;   // akce / dalsi polozka pri nastaveni casu
static const uint8_t PIN_DHT22 = 5;
static const uint8_t PIN_DHT11 = 12;
static const uint8_t PIN_RTC_DAT = 3;  // DS1302 DAT / IO
static const uint8_t PIN_RTC_CLK = 2;  // DS1302 CLK / SCLK
static const uint8_t PIN_RTC_RST = 4;  // DS1302 RST / CE
static const uint8_t PIN_SD_CS = 10;
static const uint8_t PIN_SD_MISO = 7;
static const uint8_t PIN_SD_MOSI = 8;
static const uint8_t PIN_SD_SCK = 6;
static const uint8_t PIN_LED = 13;

// LCD: vychozi 0x27, sketch zkusi i 0x3F
static const uint8_t LCD_ADDR_PRIMARY = 0x27;
static const uint8_t LCD_ADDR_ALT = 0x3F;

static const char LOG_NAME[] = "HUMILOG.CSV";
static const uint16_t SAMPLE_PERIOD_NOTE = 4400;  // ~6 mesicu hodinových záznamů

static const unsigned long DEBOUNCE_MS = 35;
static const unsigned long LONG_PRESS_MS = 900;
static const unsigned long LCD_REFRESH_MS = 500;
static const unsigned long DHT_MIN_INTERVAL_MS = 2500;
static const unsigned long DHT_FAIL_RETRY_MS = 30000;
static const unsigned long SD_RETRY_MS = 30000;

enum Screen : uint8_t {
  SCREEN_LAST = 0,
  SCREEN_STATUS = 1,
  SCREEN_CLOCK = 2,
  SCREEN_COUNT = 3
};

enum SetField : uint8_t {
  SET_YEAR = 0,
  SET_MONTH,
  SET_DAY,
  SET_HOUR,
  SET_MINUTE,
  SET_FIELD_COUNT
};

enum ButtonEvent : uint8_t { EV_NONE = 0, EV_SHORT, EV_LONG };

struct Button {
  uint8_t pin;
  bool stablePressed;
  bool lastRawPressed;
  bool longFired;
  unsigned long lastChangeMs;
  unsigned long pressedSinceMs;
};

Bonezegei_DHT22 dht22(PIN_DHT22);
ThreeWire rtcWire(PIN_RTC_DAT, PIN_RTC_CLK, PIN_RTC_RST);  // IO, SCLK, CE
RtcDS1302<ThreeWire> rtc(rtcWire);

LiquidCrystal_I2C lcd27(LCD_ADDR_PRIMARY, 16, 2);
LiquidCrystal_I2C lcd3f(LCD_ADDR_ALT, 16, 2);
LiquidCrystal_I2C *lcd = &lcd27;
uint8_t lcdAddr = LCD_ADDR_PRIMARY;

SoftSpiDriver<PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_SCK> softSpi;
#define SD_CONFIG SdSpiConfig(PIN_SD_CS, SHARED_SPI, SD_SCK_MHZ(0), &softSpi)
SdFat sd;

Button btnA = {PIN_BTN_A, false, false, false, 0, 0};
Button btnB = {PIN_BTN_B, false, false, false, 0, 0};

Screen screen = SCREEN_LAST;
bool settingTime = false;
SetField setField = SET_YEAR;
uint16_t setYear = 2026;
uint8_t setMonth = 1;
uint8_t setDay = 1;
uint8_t setHour = 0;
uint8_t setMinute = 0;

bool sdOk = false;
bool clockOk = false;
bool haveDht22 = false;
bool haveDht11 = false;
float lastTemp22 = NAN;
float lastHum22 = NAN;
float lastTemp11 = NAN;
float lastHum11 = NAN;
bool needLog22 = true;
bool needLog11 = true;
RtcDateTime lastSampleTime(0);
uint16_t recordCount = 0;
uint8_t lastError = 0;  // 0 ok, 1 dht, 2 sd, 3 clock

unsigned long lastLcdMs = 0;
unsigned long lastDht22Ms = 0;
unsigned long lastDht11Ms = 0;
unsigned long lastAutoDhtFailMs = 0;
bool autoDhtWaiting = false;
bool dht22FailAnnounced = false;
bool dht11FailAnnounced = false;
uint8_t trackedHour = 255;
uint8_t trackedDay = 0;
unsigned long lastSdRetryMs = 0;
unsigned long ledOffMs = 0;
bool lcdDirty = true;

static const uint8_t EEPROM_MAGIC = 0xA7;
static const int EEPROM_ADDR = 0;

struct PersistState {
  uint8_t magic;
  uint16_t year;
  uint8_t month;
  uint8_t day;
  uint8_t hour;
  uint16_t records;
};

// ---------------------------------------------------------------------------

static bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

static uint8_t daysInMonth(uint16_t year, uint8_t month) {
  static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) {
    return 31;
  }
  if (month == 2) {
    bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    return leap ? 29 : 28;
  }
  return days[month - 1];
}

static void clampSetDay() {
  uint8_t maxDay = daysInMonth(setYear, setMonth);
  if (setDay < 1) {
    setDay = 1;
  }
  if (setDay > maxDay) {
    setDay = maxDay;
  }
}

static bool clockLooksSet(const RtcDateTime &dt) {
  return dt.IsValid() && dt.Year() >= 2024 && dt.Year() <= 2099;
}

static void loadPersist(PersistState &st) {
  EEPROM.get(EEPROM_ADDR, st);
  if (st.magic != EEPROM_MAGIC) {
    st.magic = EEPROM_MAGIC;
    st.year = 0;
    st.month = 0;
    st.day = 0;
    st.hour = 0;
    st.records = 0;
  }
}

static void savePersist(const PersistState &st) {
  EEPROM.put(EEPROM_ADDR, st);
}

static bool alreadyLoggedThisHour(const RtcDateTime &now) {
  PersistState st;
  loadPersist(st);
  return st.year == now.Year() && st.month == now.Month() && st.day == now.Day() &&
         st.hour == now.Hour();
}

static void markLoggedThisHour(const RtcDateTime &now) {
  PersistState st;
  loadPersist(st);
  st.magic = EEPROM_MAGIC;
  st.year = now.Year();
  st.month = now.Month();
  st.day = now.Day();
  st.hour = now.Hour();
  if (st.records < 65000) {
    st.records++;
  }
  savePersist(st);
  recordCount = st.records;
}

static void lcdLine(uint8_t row, const char *text) {
  char buf[17];
  uint8_t i = 0;
  while (i < 16 && text[i] != '\0') {
    buf[i] = text[i];
    i++;
  }
  while (i < 16) {
    buf[i++] = ' ';
  }
  buf[16] = '\0';
  lcd->setCursor(0, row);
  lcd->print(buf);
}

static void lcdLineF(uint8_t row, const __FlashStringHelper *text) {
  char buf[17];
  strncpy_P(buf, (PGM_P)text, 16);
  buf[16] = '\0';
  lcdLine(row, buf);
}

static void formatDateTime(const RtcDateTime &dt, char *out, size_t outSize) {
  snprintf(out, outSize, "%04u-%02u-%02u %02u:%02u:%02u", dt.Year(), dt.Month(),
           dt.Day(), dt.Hour(), dt.Minute(), dt.Second());
}

static void pulseLed() {
  digitalWrite(PIN_LED, HIGH);
  ledOffMs = millis() + 120;
}

static bool mountSd() {
  sdOk = sd.begin(SD_CONFIG);
  lastSdRetryMs = millis();
  if (!sdOk) {
    lastError = 2;
  }
  return sdOk;
}

static bool ensureLogHeader() {
  if (!sdOk && !mountSd()) {
    return false;
  }
  if (sd.exists(LOG_NAME)) {
    return true;
  }
  File file = sd.open(LOG_NAME, FILE_WRITE);
  if (!file) {
    sdOk = false;
    lastError = 2;
    return false;
  }
  file.println(F("datetime,dht22_temperature_c,dht22_humidity_pct,dht11_temperature_c,dht11_humidity_pct"));
  file.close();
  return true;
}

static void printCsvValue(File &file, bool present, float value) {
  if (present) {
    file.print(value, 1);
  }
}

static bool appendLog(const RtcDateTime &dt, bool ok22, float temp22, float hum22,
                      bool ok11, float temp11, float hum11) {
  if (!ensureLogHeader()) {
    return false;
  }
  File file = sd.open(LOG_NAME, FILE_WRITE);
  if (!file) {
    sdOk = false;
    lastError = 2;
    return false;
  }
  char stamp[20];
  formatDateTime(dt, stamp, sizeof(stamp));
  file.print(stamp);
  file.print(',');
  printCsvValue(file, ok22, temp22);
  file.print(',');
  printCsvValue(file, ok22, hum22);
  file.print(',');
  printCsvValue(file, ok11, temp11);
  file.print(',');
  printCsvValue(file, ok11, hum11);
  file.println();
  file.close();
  return true;
}

static void waitSensorGap(unsigned long &lastMs) {
  unsigned long nowMs = millis();
  if (lastMs != 0 && (nowMs - lastMs) < DHT_MIN_INTERVAL_MS) {
    delay(DHT_MIN_INTERVAL_MS - (nowMs - lastMs));
  }
  lastMs = millis();
}

static bool readDht22Once(float &tempC, float &humPct) {
  // Bonezegei_DHT22::getData() returns 0 on timeout or bad checksum.
  // getTemperature()/getHumidity() keep the previous values, so a failed
  // read must not be treated as a new sample.
  if (!dht22.getData()) {
    return false;
  }
  humPct = dht22.getHumidity();
  tempC = dht22.getTemperature();
  if (humPct < 0.0f || humPct > 100.0f || tempC < -40.0f || tempC > 80.0f) {
    return false;
  }
  return true;
}

static bool waitPinLevel(uint8_t pin, uint8_t level, uint16_t timeoutUs) {
  uint32_t start = micros();
  while (digitalRead(pin) != level) {
    if ((uint16_t)(micros() - start) > timeoutUs) {
      return false;
    }
  }
  return true;
}

static bool readDht11Once(float &tempC, float &humPct) {
  // DHT11 frame: humidity integer, humidity decimal, temperature integer,
  // temperature decimal, checksum. Timeouts keep a missing sensor from
  // blocking the logger.
  uint8_t data[5] = {0, 0, 0, 0, 0};

  pinMode(PIN_DHT11, OUTPUT);
  digitalWrite(PIN_DHT11, LOW);
  delay(20);
  pinMode(PIN_DHT11, INPUT_PULLUP);
  delayMicroseconds(40);

  noInterrupts();
  bool ok = waitPinLevel(PIN_DHT11, LOW, 200) && waitPinLevel(PIN_DHT11, HIGH, 200) &&
            waitPinLevel(PIN_DHT11, LOW, 200);
  for (uint8_t i = 0; ok && i < 40; i++) {
    if (!waitPinLevel(PIN_DHT11, HIGH, 200)) {
      ok = false;
      break;
    }
    uint32_t highStart = micros();
    if (!waitPinLevel(PIN_DHT11, LOW, 200)) {
      ok = false;
      break;
    }
    uint16_t highUs = (uint16_t)(micros() - highStart);
    data[i / 8] <<= 1;
    if (highUs > 40) {
      data[i / 8] |= 1;
    }
  }
  interrupts();

  if (!ok) {
    return false;
  }
  uint8_t checksum = (uint8_t)(data[0] + data[1] + data[2] + data[3]);
  if (checksum != data[4]) {
    return false;
  }

  humPct = (float)data[0] + ((float)data[1] / 10.0f);
  tempC = (float)data[2] + ((float)(data[3] & 0x7F) / 10.0f);
  if (data[3] & 0x80) {
    tempC = -tempC;
  }
  if (humPct < 0.0f || humPct > 100.0f || tempC < 0.0f || tempC > 60.0f) {
    return false;
  }
  return true;
}

static bool readDht22(float &tempC, float &humPct) {
  waitSensorGap(lastDht22Ms);
  if (readDht22Once(tempC, humPct)) {
    return true;
  }
  waitSensorGap(lastDht22Ms);
  return readDht22Once(tempC, humPct);
}

static bool readDht11(float &tempC, float &humPct) {
  waitSensorGap(lastDht11Ms);
  if (readDht11Once(tempC, humPct)) {
    return true;
  }
  waitSensorGap(lastDht11Ms);
  return readDht11Once(tempC, humPct);
}

static void noteSensorFailure(const __FlashStringHelper *label, bool &announced,
                              bool announce) {
  lastError = 1;
  if (!haveDht22 && !haveDht11) {
    lcdDirty = true;
  }
  if (announce && !announced) {
    Serial.print(label);
    Serial.println(F(": cteni selhalo"));
    announced = true;
  }
}

static void printSensorLine(const __FlashStringHelper *label, float tempC, float humPct) {
  Serial.print(label);
  Serial.print(' ');
  Serial.print(tempC, 1);
  Serial.print(F(" C, "));
  Serial.print(humPct, 1);
  Serial.println(F(" %"));
}

static bool takeSample(bool writeLog, bool announceFailure) {
  float temp22 = NAN;
  float hum22 = NAN;
  float temp11 = NAN;
  float hum11 = NAN;
  bool ok22 = readDht22(temp22, hum22);
  bool ok11 = readDht11(temp11, hum11);

  if (ok22) {
    lastTemp22 = temp22;
    lastHum22 = hum22;
    haveDht22 = true;
    dht22FailAnnounced = false;
    needLog22 = false;
    printSensorLine(F("DHT22"), temp22, hum22);
  } else {
    noteSensorFailure(F("DHT22"), dht22FailAnnounced, announceFailure);
  }

  if (ok11) {
    lastTemp11 = temp11;
    lastHum11 = hum11;
    haveDht11 = true;
    dht11FailAnnounced = false;
    needLog11 = false;
    printSensorLine(F("DHT11"), temp11, hum11);
  } else {
    noteSensorFailure(F("DHT11"), dht11FailAnnounced, announceFailure);
  }

  if (!ok22 && !ok11) {
    return false;
  }

  lastError = (ok22 && ok11) ? 0 : 1;
  RtcDateTime now = rtc.GetDateTime();
  lastSampleTime = now;

  if (writeLog) {
    if (!clockLooksSet(now)) {
      lastError = 3;
      clockOk = false;
      lcdDirty = true;
      Serial.println(F("RTC: nejdriv nastavte cas"));
      return false;
    }
    if (!appendLog(now, ok22, temp22, hum22, ok11, temp11, hum11)) {
      lcdDirty = true;
      Serial.println(F("SD: zapis selhal"));
      return false;
    }
    if (!alreadyLoggedThisHour(now)) {
      markLoggedThisHour(now);
    }
    pulseLed();
    char stamp[20];
    formatDateTime(now, stamp, sizeof(stamp));
    Serial.print(F("Zapsano "));
    Serial.println(stamp);
  }

  lcdDirty = true;
  return true;
}

static bool sensorsStillNeeded() {
  return needLog22 || needLog11;
}

static void beginSetTime() {
  RtcDateTime now = rtc.GetDateTime();
  if (clockLooksSet(now)) {
    setYear = now.Year();
    setMonth = now.Month();
    setDay = now.Day();
    setHour = now.Hour();
    setMinute = now.Minute();
  } else {
    setYear = 2026;
    setMonth = 1;
    setDay = 1;
    setHour = 12;
    setMinute = 0;
  }
  setField = SET_YEAR;
  settingTime = true;
  lcdDirty = true;
}

static void saveSetTime() {
  clampSetDay();
  rtc.SetIsWriteProtected(false);
  rtc.SetIsRunning(true);
  rtc.SetDateTime(RtcDateTime(setYear, setMonth, setDay, setHour, setMinute, 0));
  clockOk = clockLooksSet(rtc.GetDateTime());
  settingTime = false;
  screen = SCREEN_CLOCK;
  lcdDirty = true;
  Serial.println(F("RTC: cas ulozen"));
}

static void incrementSetField() {
  switch (setField) {
    case SET_YEAR:
      setYear++;
      if (setYear > 2099) {
        setYear = 2024;
      }
      clampSetDay();
      break;
    case SET_MONTH:
      setMonth = (setMonth >= 12) ? 1 : (uint8_t)(setMonth + 1);
      clampSetDay();
      break;
    case SET_DAY: {
      uint8_t maxDay = daysInMonth(setYear, setMonth);
      setDay = (setDay >= maxDay) ? 1 : (uint8_t)(setDay + 1);
      break;
    }
    case SET_HOUR:
      setHour = (setHour >= 23) ? 0 : (uint8_t)(setHour + 1);
      break;
    case SET_MINUTE:
      setMinute = (setMinute >= 59) ? 0 : (uint8_t)(setMinute + 1);
      break;
    default:
      break;
  }
  lcdDirty = true;
}

static void drawSetTime() {
  char line0[17];
  char line1[17];
  const char *label = "ROK";
  switch (setField) {
    case SET_YEAR:
      label = "ROK";
      break;
    case SET_MONTH:
      label = "MESIC";
      break;
    case SET_DAY:
      label = "DEN";
      break;
    case SET_HOUR:
      label = "HODINA";
      break;
    case SET_MINUTE:
      label = "MINUTA";
      break;
    default:
      break;
  }
  snprintf(line0, sizeof(line0), "NASTAV %s", label);
  snprintf(line1, sizeof(line1), "%04u-%02u-%02u %02u:%02u", setYear, setMonth, setDay,
           setHour, setMinute);
  lcdLine(0, line0);
  lcdLine(1, line1);
}

static void formatSensorRow(char *out, size_t outSize, const char *tag, bool have,
                            float tempC, float humPct) {
  if (!have) {
    snprintf(out, outSize, "%s --.-C --%%", tag);
    return;
  }
  char tbuf[8];
  char hbuf[8];
  dtostrf(tempC, 0, 1, tbuf);
  dtostrf(humPct, 0, 0, hbuf);
  snprintf(out, outSize, "%s %sC %s%%", tag, tbuf, hbuf);
}

static void drawLast() {
  char line0[17];
  char line1[17];
  if (!haveDht22 && !haveDht11) {
    lcdLineF(0, F("POSLEDNI MERENI"));
    if (lastError == 1) {
      lcdLineF(1, F("cidla chyba"));
    } else {
      lcdLineF(1, F("ceka se..."));
    }
    return;
  }
  formatSensorRow(line0, sizeof(line0), "22", haveDht22, lastTemp22, lastHum22);
  formatSensorRow(line1, sizeof(line1), "11", haveDht11, lastTemp11, lastHum11);
  lcdLine(0, line0);
  lcdLine(1, line1);
}

static void drawStatus() {
  char line0[17];
  char line1[17];
  snprintf(line0, sizeof(line0), "SD %s RTC %s", sdOk ? "OK" : "NE", clockOk ? "OK" : "NE");
  if (lastError == 1) {
    snprintf(line1, sizeof(line1), "cidlo chyba n%u", recordCount);
  } else if (lastError == 2) {
    snprintf(line1, sizeof(line1), "SD chyba n%u", recordCount);
  } else if (!clockOk) {
    snprintf(line1, sizeof(line1), "nastav cas");
  } else {
    snprintf(line1, sizeof(line1), "zaznamu %u", recordCount);
  }
  lcdLine(0, line0);
  lcdLine(1, line1);
}

static void drawClock() {
  RtcDateTime now = rtc.GetDateTime();
  char line0[17];
  char line1[17];
  if (!clockLooksSet(now)) {
    lcdLineF(0, F("CAS NENI NASTAVEN"));
    lcdLineF(1, F("B: nastavit"));
    return;
  }
  snprintf(line0, sizeof(line0), "%04u-%02u-%02u", now.Year(), now.Month(), now.Day());
  snprintf(line1, sizeof(line1), "%02u:%02u:%02u", now.Hour(), now.Minute(), now.Second());
  lcdLine(0, line0);
  lcdLine(1, line1);
}

static void refreshLcd(bool force) {
  unsigned long nowMs = millis();
  if (!force && !lcdDirty && (nowMs - lastLcdMs) < LCD_REFRESH_MS) {
    return;
  }
  lastLcdMs = nowMs;
  lcdDirty = false;
  if (settingTime) {
    drawSetTime();
    return;
  }
  switch (screen) {
    case SCREEN_LAST:
      drawLast();
      break;
    case SCREEN_STATUS:
      drawStatus();
      break;
    case SCREEN_CLOCK:
      drawClock();
      break;
    default:
      break;
  }
}

static void updateButton(Button &btn) {
  bool rawPressed = digitalRead(btn.pin) == LOW;
  unsigned long nowMs = millis();
  if (rawPressed != btn.lastRawPressed) {
    btn.lastRawPressed = rawPressed;
    btn.lastChangeMs = nowMs;
  }
  if ((nowMs - btn.lastChangeMs) < DEBOUNCE_MS) {
    return;
  }
  if (rawPressed != btn.stablePressed) {
    btn.stablePressed = rawPressed;
    if (rawPressed) {
      btn.pressedSinceMs = nowMs;
      btn.longFired = false;
    }
  }
}

static ButtonEvent consumeEvent(Button &btn) {
  unsigned long nowMs = millis();
  if (btn.stablePressed && !btn.longFired && (nowMs - btn.pressedSinceMs) >= LONG_PRESS_MS) {
    btn.longFired = true;
    return EV_LONG;
  }
  if (!btn.stablePressed && btn.pressedSinceMs != 0) {
    unsigned long held = btn.lastChangeMs - btn.pressedSinceMs;
    btn.pressedSinceMs = 0;
    if (!btn.longFired && held >= DEBOUNCE_MS && held < LONG_PRESS_MS) {
      return EV_SHORT;
    }
  }
  return EV_NONE;
}

static void handleButtons() {
  updateButton(btnA);
  updateButton(btnB);
  ButtonEvent a = consumeEvent(btnA);
  ButtonEvent b = consumeEvent(btnB);

  if (settingTime) {
    if (a == EV_SHORT) {
      incrementSetField();
    }
    if (b == EV_SHORT) {
      if (setField + 1 >= SET_FIELD_COUNT) {
        saveSetTime();
      } else {
        setField = (SetField)(setField + 1);
        lcdDirty = true;
      }
    }
    if (b == EV_LONG || a == EV_LONG) {
      settingTime = false;
      lcdDirty = true;
    }
    return;
  }

  if (a == EV_SHORT) {
    screen = (Screen)((screen + 1) % SCREEN_COUNT);
    lcdDirty = true;
  }
  if (a == EV_LONG) {
    beginSetTime();
    return;
  }

  if (b == EV_LONG) {
    beginSetTime();
    return;
  }

  if (b == EV_SHORT) {
    if (screen == SCREEN_LAST) {
      lcdLineF(0, F("MERIM..."));
      lcdLineF(1, F(""));
      dht22FailAnnounced = false;
      dht11FailAnnounced = false;
      if (!takeSample(true, true)) {
        autoDhtWaiting = true;
        lastAutoDhtFailMs = millis();
        if (haveDht22 || haveDht11) {
          lcdDirty = true;
        }
      } else if (sensorsStillNeeded()) {
        autoDhtWaiting = true;
        lastAutoDhtFailMs = millis();
      } else {
        autoDhtWaiting = false;
      }
    } else if (screen == SCREEN_STATUS) {
      lcdLineF(0, F("SD: zkousim"));
      lcdLineF(1, F(""));
      mountSd();
      if (sdOk) {
        ensureLogHeader();
      }
      lcdDirty = true;
    } else if (screen == SCREEN_CLOCK) {
      beginSetTime();
    }
  }
}

static void maybeHourlySample() {
  if (settingTime) {
    return;
  }
  RtcDateTime now = rtc.GetDateTime();
  clockOk = clockLooksSet(now);
  if (!clockOk) {
    lastError = 3;
    return;
  }
  if (trackedHour != now.Hour() || trackedDay != now.Day()) {
    trackedHour = now.Hour();
    trackedDay = now.Day();
    if (alreadyLoggedThisHour(now)) {
      needLog22 = false;
      needLog11 = false;
    } else {
      needLog22 = true;
      needLog11 = true;
    }
    autoDhtWaiting = false;
  }

  bool hourOpen = !alreadyLoggedThisHour(now);
  if (!hourOpen && !sensorsStillNeeded()) {
    autoDhtWaiting = false;
    return;
  }
  if (autoDhtWaiting && (millis() - lastAutoDhtFailMs) < DHT_FAIL_RETRY_MS) {
    return;
  }

  bool wantLog = hourOpen || sensorsStillNeeded();
  if (!takeSample(wantLog, true)) {
    autoDhtWaiting = true;
    lastAutoDhtFailMs = millis();
    return;
  }
  if (sensorsStillNeeded()) {
    autoDhtWaiting = true;
    lastAutoDhtFailMs = millis();
    return;
  }
  autoDhtWaiting = false;
}

void setup() {
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);
  pinMode(PIN_BTN_A, INPUT_PULLUP);
  pinMode(PIN_BTN_B, INPUT_PULLUP);

  Serial.begin(9600);
  Serial.println(F("Nano datalogger"));
  Serial.print(F("Kapacita cca "));
  Serial.print(SAMPLE_PERIOD_NOTE);
  Serial.println(F(" hodinových zaznamu"));

  Wire.begin();
  if (i2cPresent(LCD_ADDR_PRIMARY)) {
    lcd = &lcd27;
    lcdAddr = LCD_ADDR_PRIMARY;
  } else if (i2cPresent(LCD_ADDR_ALT)) {
    lcd = &lcd3f;
    lcdAddr = LCD_ADDR_ALT;
  } else {
    lcd = &lcd27;
    lcdAddr = LCD_ADDR_PRIMARY;
    Serial.println(F("LCD: 0x27 ani 0x3F neodpovida"));
  }
  lcd->init();
  lcd->backlight();
  lcdLineF(0, F("DATALOGGER"));
  char bootLine[17];
  snprintf(bootLine, sizeof(bootLine), "LCD 0x%02X", lcdAddr);
  lcdLine(1, bootLine);

  dht22.begin();
  pinMode(PIN_DHT11, INPUT_PULLUP);
  rtc.Begin();
  rtc.SetIsWriteProtected(false);
  if (!rtc.GetIsRunning()) {
    rtc.SetIsRunning(true);
  }
  clockOk = clockLooksSet(rtc.GetDateTime());

  PersistState st;
  loadPersist(st);
  recordCount = st.records;

  delay(1500);
  mountSd();
  if (sdOk) {
    ensureLogHeader();
  }

  lastDht22Ms = millis() - DHT_MIN_INTERVAL_MS;
  lastDht11Ms = millis() - DHT_MIN_INTERVAL_MS;
  {
    RtcDateTime bootNow = rtc.GetDateTime();
    if (clockLooksSet(bootNow) && alreadyLoggedThisHour(bootNow)) {
      needLog22 = false;
      needLog11 = false;
      trackedHour = bootNow.Hour();
      trackedDay = bootNow.Day();
    }
  }
  if (!takeSample(false, true)) {
    autoDhtWaiting = true;
    lastAutoDhtFailMs = millis();
  } else if (needLog22 || needLog11) {
    autoDhtWaiting = true;
    lastAutoDhtFailMs = millis();
  }
  lcdDirty = true;
}

void loop() {
  handleButtons();

  if (ledOffMs != 0 && (long)(millis() - ledOffMs) >= 0) {
    digitalWrite(PIN_LED, LOW);
    ledOffMs = 0;
  }

  if (!sdOk && (millis() - lastSdRetryMs) >= SD_RETRY_MS) {
    mountSd();
    if (sdOk) {
      ensureLogHeader();
      lcdDirty = true;
    }
  }

  maybeHourlySample();
  refreshLcd(false);
}
