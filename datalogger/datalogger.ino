/*
  Arduino Nano — záznamník teploty a vlhkosti

  Hardware:
    DHT22 na D5, LCD 1602 I2C (PCF8574), SD SPI, DS1302,
    tlačítka na D9 a D11. DHT22 cte Adafruit DHT sensor library. D12 je volny.

  D11 je zároveň MOSI hardwarového SPI. Tlačítko na D11 proto zůstává
  a SD karta jede přes softwarové SPI na D6/D7/D8/D10.

  Vzorkování: DHT22 každých 5 minut. CSV ukládá hodinový průměr.
  Podrobnosti: README.md a WIRING.md ve stejné složce.
*/

// Softwarové SPI musí být zapnuté před #include <SdFat.h>
#define SPI_DRIVER_SELECT 2
#include <Arduino.h>
#include <new>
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

static const char LOG_NAME[] PROGMEM = "HUMILOG.CSV";
static const uint16_t SAMPLE_PERIOD_NOTE = 4400;  // ~6 mesicu hodinových záznamů

static const unsigned long DEBOUNCE_MS = 35;
static const unsigned long LONG_PRESS_MS = 900;
static const unsigned long LCD_REFRESH_MS = 500;
static const unsigned long DHT_MIN_INTERVAL_MS = 2500;
static const unsigned long DHT_FAIL_RETRY_MS = 30000;
static const float TEMP_OFFSET_C = -1.0f;
static const float HUM_OFFSET_PCT = -1.0f;
static const unsigned long SAMPLE_INTERVAL_MS = 5UL * 60UL * 1000UL;
static const uint8_t TREND_WINDOW = 4;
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

static uint8_t lcdMem[sizeof(LiquidCrystal_I2C)];
LiquidCrystal_I2C *lcd = nullptr;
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
int16_t trendTemp[TREND_WINDOW];
int16_t trendHum[TREND_WINDOW];
uint8_t trendCount = 0;
uint8_t trendNext = 0;
bool hourOpen = false;
uint16_t accYear = 0;
uint8_t accMonth = 0;
uint8_t accDay = 0;
uint8_t accHour = 0;
float sumTemp = 0;
float sumHum = 0;
uint8_t accCount = 0;
bool slotKnown = false;
uint16_t slotYear = 0;
uint8_t slotMonth = 0;
uint8_t slotDay = 0;
uint8_t slotHour = 0;
uint8_t slotIndex = 0;
bool slotHaveSuccess = false;
unsigned long nextNoClockSampleMs = 0;
struct HourAverage {
  uint16_t year;
  int16_t tempTenths;
  int16_t humTenths;
  uint8_t month;
  uint8_t day;
  uint8_t hour;
  uint8_t used;
};
HourAverage pendingAvg[2] = {{0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0}};
unsigned long lastAvgWriteFailMs = 0;
bool avgWriteWaiting = false;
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

static void logName(char *out, size_t outSize) {
  strncpy_P(out, LOG_NAME, outSize - 1);
  out[outSize - 1] = '\0';
}

static bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

static uint8_t daysInMonth(uint16_t year, uint8_t month) {
  static const uint8_t days[] PROGMEM = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) {
    return 31;
  }
  if (month == 2) {
    bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    return leap ? 29 : 28;
  }
  return pgm_read_byte(&days[month - 1]);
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
  char name[12];
  logName(name, sizeof(name));
  if (sd.exists(name)) {
    File existing = sd.open(name, FILE_READ);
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
  File file = sd.open(name, FILE_WRITE);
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
  char name[12];
  logName(name, sizeof(name));
  File file = sd.open(name, FILE_WRITE);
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
  // Apply calibration once, after a successful raw read.
  tempC += TEMP_OFFSET_C;
  humPct += HUM_OFFSET_PCT;
  if (humPct < 0.0f) {
    humPct = 0.0f;
  }
  if (humPct > 100.0f) {
    humPct = 100.0f;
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

static void rememberTrend(float tempC, float humPct) {
  trendTemp[trendNext] = (int16_t)lroundf(tempC * 10.0f);
  trendHum[trendNext] = (int16_t)lroundf(humPct * 10.0f);
  trendNext = (uint8_t)((trendNext + 1) % TREND_WINDOW);
  if (trendCount < TREND_WINDOW) {
    trendCount++;
  }
  if (trendCount < 2) {
    tempTrend = ' ';
    humTrend = ' ';
    return;
  }
  // Newest successful reading versus the oldest one still in the window of 4.
  uint8_t newest = (uint8_t)((trendNext + TREND_WINDOW - 1) % TREND_WINDOW);
  uint8_t oldest = (trendCount < TREND_WINDOW) ? 0 : trendNext;
  tempTrend = trendMark((float)trendTemp[oldest] / 10.0f, (float)trendTemp[newest] / 10.0f);
  humTrend = trendMark((float)trendHum[oldest] / 10.0f, (float)trendHum[newest] / 10.0f);
}

static bool sameHour(uint16_t year, uint8_t month, uint8_t day, uint8_t hour,
                     const RtcDateTime &dt) {
  return year == dt.Year() && month == dt.Month() && day == dt.Day() && hour == dt.Hour();
}

static bool hourAlreadyLogged(uint16_t year, uint8_t month, uint8_t day, uint8_t hour) {
  PersistState st;
  loadPersist(st);
  return st.year == year && st.month == month && st.day == day && st.hour == hour;
}

static void queueHourAverage() {
  if (!hourOpen || accCount == 0) {
    return;
  }
  if (hourAlreadyLogged(accYear, accMonth, accDay, accHour)) {
    return;
  }
  for (uint8_t i = 0; i < 2; i++) {
    if (pendingAvg[i].used && pendingAvg[i].year == accYear && pendingAvg[i].month == accMonth &&
        pendingAvg[i].day == accDay && pendingAvg[i].hour == accHour) {
      return;
    }
  }
  for (uint8_t i = 0; i < 2; i++) {
    if (!pendingAvg[i].used) {
      pendingAvg[i].used = 1;
      pendingAvg[i].year = accYear;
      pendingAvg[i].month = accMonth;
      pendingAvg[i].day = accDay;
      pendingAvg[i].hour = accHour;
      pendingAvg[i].tempTenths = (int16_t)lroundf((sumTemp / (float)accCount) * 10.0f);
      pendingAvg[i].humTenths = (int16_t)lroundf((sumHum / (float)accCount) * 10.0f);
      Serial.print(F("Prumer "));
      Serial.print(accCount);
      Serial.println(F(" mereni"));
      return;
    }
  }
  Serial.println(F("SD: prumer se nevejde do fronty"));
}

static void closeHourIfChanged(const RtcDateTime &now) {
  if (hourOpen && !sameHour(accYear, accMonth, accDay, accHour, now)) {
    queueHourAverage();
    hourOpen = false;
    accCount = 0;
    sumTemp = 0;
    sumHum = 0;
  }
  if (!hourOpen) {
    hourOpen = true;
    accYear = now.Year();
    accMonth = now.Month();
    accDay = now.Day();
    accHour = now.Hour();
    accCount = 0;
    sumTemp = 0;
    sumHum = 0;
  }
}

static void addScheduledReading(float tempC, float humPct) {
  if (accCount < 12) {
    sumTemp += tempC;
    sumHum += humPct;
    accCount++;
  }
}

static bool writeOnePendingAverage() {
  uint8_t index = 2;
  for (uint8_t i = 0; i < 2; i++) {
    if (pendingAvg[i].used) {
      index = i;
      break;
    }
  }
  if (index == 2) {
    return true;
  }
  HourAverage &avg = pendingAvg[index];
  if (hourAlreadyLogged(avg.year, avg.month, avg.day, avg.hour)) {
    avg.used = 0;
    return true;
  }
  // Timestamp is the averaged hour, at minute 0 and second 0.
  RtcDateTime stamp(avg.year, avg.month, avg.day, avg.hour, 0, 0);
  if (!appendLog(stamp, avg.tempTenths / 10.0f, avg.humTenths / 10.0f)) {
    Serial.println(F("SD: zapis prumeru selhal"));
    return false;
  }
  markLoggedThisHour(stamp);
  pulseLed();
  char text[20];
  formatDateTime(stamp, text, sizeof(text));
  Serial.print(F("Zapsan prumer "));
  Serial.print(text);
  Serial.print(F(" "));
  Serial.print(avg.tempTenths / 10.0f, 1);
  Serial.print(F(" C, "));
  Serial.print(avg.humTenths / 10.0f, 1);
  Serial.println(F(" %"));
  avg.used = 0;
  lastError = 0;
  return true;
}

static void maybeWriteAverages() {
  if (avgWriteWaiting && (millis() - lastAvgWriteFailMs) < SD_RETRY_MS) {
    return;
  }
  for (uint8_t n = 0; n < 2; n++) {
    if (!writeOnePendingAverage()) {
      avgWriteWaiting = true;
      lastAvgWriteFailMs = millis();
      lcdDirty = true;
      return;
    }
  }
  avgWriteWaiting = false;
}

static bool takeSample(bool writeLog, bool announceFailure) {
  float tempC = NAN;
  float humPct = NAN;
  if (!readDht(tempC, humPct)) {
    noteDhtFailure(announceFailure);
    return false;
  }

  rememberTrend(tempC, humPct);
  lastTemp = tempC;
  lastHum = humPct;
  haveReading = true;
  lastError = 0;
  dhtFailAnnounced = false;

  Serial.print(F("DHT22 "));
  Serial.print(tempC, 1);
  Serial.print(F(" C, "));
  Serial.print(humPct, 1);
  Serial.println(F(" %"));

  // CSV is written only as an hourly average, never from one reading.
  (void)writeLog;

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
    // Manual reading updates the LCD and the 4-sample trend only.
    // It is not added to the hourly average and does not write CSV.
    takeSample(false, true);
    lcdDirty = true;
  }
}

static bool currentSlotChanged(const RtcDateTime &now) {
  uint8_t index = (uint8_t)(now.Minute() / 5);
  return !slotKnown || slotYear != now.Year() || slotMonth != now.Month() ||
         slotDay != now.Day() || slotHour != now.Hour() || slotIndex != index;
}

static void rememberSlot(const RtcDateTime &now) {
  slotKnown = true;
  slotYear = now.Year();
  slotMonth = now.Month();
  slotDay = now.Day();
  slotHour = now.Hour();
  slotIndex = (uint8_t)(now.Minute() / 5);
}

static void maybeFiveMinuteSample() {
  if (settingTime) {
    return;
  }

  RtcDateTime now = rtc.GetDateTime();
  clockOk = clockLooksSet(now);

  if (clockOk) {
    closeHourIfChanged(now);
    maybeWriteAverages();
    if (currentSlotChanged(now)) {
      rememberSlot(now);
      slotHaveSuccess = false;
      autoDhtWaiting = false;
    }
    if (slotHaveSuccess) {
      return;
    }
  } else if (nextNoClockSampleMs != 0 && (long)(millis() - nextNoClockSampleMs) < 0) {
    return;
  }

  if (autoDhtWaiting && (millis() - lastAutoDhtFailMs) < DHT_FAIL_RETRY_MS) {
    return;
  }
  if (!takeSample(false, true)) {
    if (lastError == 1) {
      autoDhtWaiting = true;
      lastAutoDhtFailMs = millis();
    }
    return;
  }
  autoDhtWaiting = false;
  if (clockOk) {
    addScheduledReading(lastTemp, lastHum);
    slotHaveSuccess = true;
  } else {
    nextNoClockSampleMs = millis() + SAMPLE_INTERVAL_MS;
  }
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
    lcdAddr = LCD_ADDR_PRIMARY;
  } else if (i2cPresent(LCD_ADDR_ALT)) {
    lcdAddr = LCD_ADDR_ALT;
  } else {
    lcdAddr = LCD_ADDR_PRIMARY;
    Serial.println(F("LCD: 0x27 ani 0x3F neodpovida"));
  }
  lcd = new (lcdMem) LiquidCrystal_I2C(lcdAddr, 16, 2);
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
  } else if (!clockOk) {
    nextNoClockSampleMs = millis() + SAMPLE_INTERVAL_MS;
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

  maybeFiveMinuteSample();
  refreshLcd(false);
}
