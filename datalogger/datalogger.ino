/*
  Arduino Nano — záznamník teploty a vlhkosti

  Hardware:
    DHT22 na D5, LCD 1602 I2C (PCF8574), SD SPI, DS1302,
    tlačítka na D9 a D11. DHT22 cte Adafruit DHT sensor library. D12 je volny.

  D11 je zároveň MOSI hardwarového SPI. Tlačítko na D11 proto zůstává
  a SD karta jede přes softwarové SPI na D6/D7/D8/D10.

  Vzorkování: jednou za hodinu. CSV na SD, soubor HUMILOG.CSV.
  Podrobnosti: README.md a WIRING.md ve stejné složce.
*/

// Softwarové SPI musí být zapnuté před #include <SdFat.h>
#define SPI_DRIVER_SELECT 2

#include <Arduino.h>
#include <math.h>
#include <Wire.h>
#include <EEPROM.h>
#include <DHT.h>
#include <LiquidCrystal_I2C.h>
#include <ThreeWire.h>
#include <RtcDS1302.h>
#include <SdFat.h>

// --- piny ---
static const uint8_t PIN_BTN_A = 9;    // rucni mereni / +1 pri nastaveni casu
static const uint8_t PIN_BTN_B = 11;   // akce / dalsi polozka pri nastaveni casu
static const uint8_t PIN_DHT22 = 5;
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
static const unsigned long STATUS_SHOW_MS = 3000;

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

DHT dht22(PIN_DHT22, DHT22);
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
bool haveReading = false;
float lastTemp = NAN;
float lastHum = NAN;
char tempTrend = ' ';
char humTrend = ' ';
RtcDateTime lastSampleTime(0);
uint16_t recordCount = 0;
uint8_t lastError = 0;  // 0 ok, 1 dht, 2 sd, 3 clock

unsigned long lastLcdMs = 0;
unsigned long lastDhtMs = 0;
unsigned long lastAutoDhtFailMs = 0;
bool autoDhtWaiting = false;
bool dhtFailAnnounced = false;
bool csvRenameAnnounced = false;
unsigned long statusUntilMs = 0;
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
    File existing = sd.open(LOG_NAME, FILE_READ);
    if (!existing) {
      sdOk = false;
      lastError = 2;
      return false;
    }
    char line[48];
    uint8_t n = 0;
    while (existing.available() && n < sizeof(line) - 1) {
      char c = (char)existing.read();
      if (c == '\n' || c == '\r') {
        break;
      }
      line[n++] = c;
    }
    line[n] = '\0';
    existing.close();
    // A 5-column file from the two-sensor sketch must be renamed first.
    if (strcmp(line, "datetime,temperature_c,humidity_pct") != 0) {
      lastError = 2;
      if (!csvRenameAnnounced) {
        Serial.println(F("CSV: prejmenujte HUMILOG.CSV"));
        csvRenameAnnounced = true;
      }
      return false;
    }
    return true;
  }
  File file = sd.open(LOG_NAME, FILE_WRITE);
  if (!file) {
    sdOk = false;
    lastError = 2;
    return false;
  }
  file.println(F("datetime,temperature_c,humidity_pct"));
  file.close();
  return true;
}

static bool appendLog(const RtcDateTime &dt, float tempC, float humPct) {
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
  file.print(tempC, 1);
  file.print(',');
  file.println(humPct, 1);
  file.close();
  return true;
}

static bool readDhtOnce(float &tempC, float &humPct) {
  // Adafruit returns NAN when the read or checksum fails.
  humPct = dht22.readHumidity();
  tempC = dht22.readTemperature();
  if (isnan(humPct) || isnan(tempC)) {
    return false;
  }
  if (humPct < 0.0f || humPct > 100.0f || tempC < -40.0f || tempC > 80.0f) {
    return false;
  }
  return true;
}

static bool readDht(float &tempC, float &humPct) {
  unsigned long nowMs = millis();
  if (lastDhtMs != 0 && (nowMs - lastDhtMs) < DHT_MIN_INTERVAL_MS) {
    delay(DHT_MIN_INTERVAL_MS - (nowMs - lastDhtMs));
  }
  lastDhtMs = millis();
  if (readDhtOnce(tempC, humPct)) {
    return true;
  }
  delay(DHT_MIN_INTERVAL_MS);
  lastDhtMs = millis();
  return readDhtOnce(tempC, humPct);
}

static void noteDhtFailure(bool announce) {
  lastError = 1;
  if (!haveReading) {
    lcdDirty = true;
  }
  if (announce && !dhtFailAnnounced) {
    Serial.println(F("DHT22: cteni selhalo"));
    dhtFailAnnounced = true;
  }
}

static bool takeSample(bool writeLog, bool announceFailure) {
  float tempC = NAN;
  float humPct = NAN;
  if (!readDht(tempC, humPct)) {
    noteDhtFailure(announceFailure);
    return false;
  }

  if (haveReading) {
    tempTrend = trendMark(lastTemp, tempC);
    humTrend = trendMark(lastHum, humPct);
  } else {
    tempTrend = ' ';
    humTrend = ' ';
  }
  lastTemp = tempC;
  lastHum = humPct;
  haveReading = true;
  lastError = 0;
  dhtFailAnnounced = false;

  RtcDateTime now = rtc.GetDateTime();
  lastSampleTime = now;

  Serial.print(F("DHT22 "));
  Serial.print(tempC, 1);
  Serial.print(F(" C, "));
  Serial.print(humPct, 1);
  Serial.println(F(" %"));

  if (writeLog) {
    if (!clockLooksSet(now)) {
      lastError = 3;
      clockOk = false;
      lcdDirty = true;
      Serial.println(F("RTC: nejdriv nastavte cas"));
      return false;
    }
    if (!appendLog(now, tempC, humPct)) {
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

static char trendMark(float previous, float current) {
  // Compare the one-decimal values shown on the LCD.
  long prevTenths = lroundf(previous * 10.0f);
  long nowTenths = lroundf(current * 10.0f);
  if (nowTenths > prevTenths) {
    return 1;  // custom up arrow
  }
  if (nowTenths < prevTenths) {
    return 2;  // custom down arrow
  }
  return ' ';
}

static void drawLast() {
  char line0[17];
  char line1[17];
  if (!haveReading) {
    if (lastError == 1) {
      lcdLineF(0, F("DHT22 chyba"));
    } else {
      lcdLineF(0, F("ceka se..."));
    }
  } else {
    char tbuf[8];
    char hbuf[8];
    dtostrf(lastTemp, 0, 1, tbuf);
    dtostrf(lastHum, 0, 1, hbuf);
    // HD44780 znak 0xDF je stupen. Sipky nahoru/dolu v ROM nejsou, jsou vlastni znaky 1 a 2.
    snprintf(line0, sizeof(line0), "%s%cC%c %s%%%c", tbuf, (char)0xDF, tempTrend, hbuf,
             humTrend);
    lcdLine(0, line0);
  }

  RtcDateTime now = rtc.GetDateTime();
  if (!clockLooksSet(now)) {
    lcdLineF(1, F("nastav cas"));
    return;
  }
  snprintf(line1, sizeof(line1), "%02u.%02u. %02u:%02u:%02u", now.Day(), now.Month(),
           now.Hour(), now.Minute(), now.Second());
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
  if (screen == SCREEN_STATUS && statusUntilMs != 0 &&
      (long)(millis() - statusUntilMs) >= 0) {
    screen = SCREEN_LAST;
    statusUntilMs = 0;
  }

  switch (screen) {
    case SCREEN_STATUS:
      drawStatus();
      break;
    case SCREEN_LAST:
    default:
      drawLast();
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
      setField = (SetField)((setField + 1) % SET_FIELD_COUNT);
      lcdDirty = true;
    }
    if (a == EV_LONG) {
      saveSetTime();
    }
    return;
  }

  if (b == EV_LONG) {
    beginSetTime();
    return;
  }

  if (b == EV_SHORT) {
    screen = SCREEN_STATUS;
    statusUntilMs = millis() + STATUS_SHOW_MS;
    lcdDirty = true;
  }

  if (a == EV_SHORT) {
    screen = SCREEN_LAST;
    statusUntilMs = 0;
    lcdLineF(0, F("MERIM..."));
    lcdLineF(1, F(""));
    dhtFailAnnounced = false;
    clockOk = clockLooksSet(rtc.GetDateTime());
    // Reading and trend arrows update even when the clock is unset.
    // takeSample writes the CSV row only when the clock is set.
    if (!takeSample(clockOk, true)) {
      if (lastError == 1) {
        autoDhtWaiting = true;
        lastAutoDhtFailMs = millis();
      }
    } else {
      autoDhtWaiting = false;
    }
    lcdDirty = true;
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
  if (alreadyLoggedThisHour(now)) {
    autoDhtWaiting = false;
    return;
  }
  if (autoDhtWaiting && (millis() - lastAutoDhtFailMs) < DHT_FAIL_RETRY_MS) {
    return;
  }
  if (!takeSample(true, true)) {
    if (lastError == 1) {
      autoDhtWaiting = true;
      lastAutoDhtFailMs = millis();
    }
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
  // Standard HD44780 ROM has no up/down arrows.
  uint8_t arrowUp[8] = {0b00100, 0b01110, 0b10101, 0b00100, 0b00100, 0b00100, 0b00100, 0b00000};
  uint8_t arrowDown[8] = {0b00100, 0b00100, 0b00100, 0b00100, 0b10101, 0b01110, 0b00100, 0b00000};
  lcd->createChar(1, arrowUp);
  lcd->createChar(2, arrowDown);
  lcdLineF(0, F("DATALOGGER"));
  char bootLine[17];
  snprintf(bootLine, sizeof(bootLine), "LCD 0x%02X", lcdAddr);
  lcdLine(1, bootLine);

  dht22.begin();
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

  lastDhtMs = millis() - DHT_MIN_INTERVAL_MS;
  if (!takeSample(false, true)) {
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
